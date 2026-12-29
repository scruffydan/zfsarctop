// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/utsname.h>
#ifdef __FreeBSD__
#include <sys/procctl.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#endif
#include <err.h>
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t quit, suspend_requested;

double monotime(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void handle_signal(int sig) {
	if (sig == SIGTSTP)
		suspend_requested = 1;
	else if (sig != SIGWINCH)
		quit = sig;
}

static bool can_suspend(void) {
#ifdef __FreeBSD__
	// FreeBSD can honor a self-sent SIGTSTP even in a new session with
	// no job-control parent. Only stop if a shell can resume the group.
	int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
	struct kinfo_proc proc;
	size_t len = sizeof(proc);
	return sysctl(mib, 4, &proc, &len, NULL, 0) == 0 &&
	    len == sizeof(proc) && proc.ki_jobc > 0;
#else
	return true;
#endif
}

static bool suspend_monitor(void) {
	struct sigaction old, action = {.sa_handler = SIG_DFL};
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGTSTP, &action, &old) == -1)
		return false;
	// Coalesce Ctrl-Z presses received while restoring the terminal.
	suspend_requested = 0;
	int result = quit ? 0 : raise(SIGTSTP);
	return sigaction(SIGTSTP, &old, NULL) == 0 && result == 0;
}

bool interrupted(void) {
	return quit || suspend_requested;
}

static void leave(const struct termios *saved, const sigset_t *blocked) {
	// A second Ctrl-Z must not interrupt the reset before the shell takes over.
	sigset_t previous;
	bool masked = sigprocmask(SIG_BLOCK, blocked, &previous) == 0;
	// Even with signals blocked, the tty can discard queued output on Ctrl-C.
	struct termios mode;
	if (tcgetattr(STDIN_FILENO, &mode) == 0) {
		mode.c_lflag |= NOFLSH;
		(void)tcsetattr(STDIN_FILENO, TCSANOW, &mode);
	}
	if (ferror(stdout))
		(void)tcdrain(STDOUT_FILENO);
	clearerr(stdout);
	fputs("\033[0m\033[?25h\033[?1049l", stdout);
	fflush(stdout);
	if (tcsetattr(STDIN_FILENO, TCSADRAIN, saved) == -1 &&
	    tcsetattr(STDIN_FILENO, TCSANOW, saved) == -1)
		warnx("could not restore terminal settings, run stty sane");
	if (masked)
		sigprocmask(SIG_SETMASK, &previous, NULL);
}

static const char *enter(const struct termios *saved, const sigset_t *blocked) {
	struct termios mode = *saved;
	mode.c_lflag &= ~(ECHO | ICANON);
	// A terminal signal may flush pending input after pselect reports it.
	mode.c_cc[VMIN] = mode.c_cc[VTIME] = 0;
	if (tcsetattr(STDIN_FILENO, TCSADRAIN, &mode) == -1)
		return "cannot set terminal mode";
	if (fputs("\033[?1049h\033[?25l", stdout) == EOF || fflush(stdout) == EOF) {
		leave(saved, blocked);
		return "cannot write dashboard";
	}
	return NULL;
}

static bool display(const struct view *v, const struct snapshot *s) {
	struct screen screen;
	render(&screen, v, s);
	if (interrupted())
		return false;
	for (int i = 0; i < screen.count; i++) {
		// A full row leaves the cursor on its last cell. Erase before writing.
		const char *move = i ? "\r\n" : "\033[H";
		const char *erase = i == screen.count - 1 ? "\033[J" : "\033[K";
		const char *line = screen.lines[i];
		if ((v->once ? puts(line) : printf("%s%s%s", move, erase, line)) < 0)
			return false;
	}
	while (v->once && screen.next_device < s->ndevices) {
		screen.count = 0;
		device_rows(&screen, s, v->width, SCREEN_ROWS, true, screen.next_device);
		if (!screen.count || interrupted())
			return false;
		for (int i = 0; i < screen.count; i++)
			if (puts(screen.lines[i]) < 0)
				return false;
	}
	return fflush(stdout) == 0;
}

static const char *run(struct collector *c, struct view *v) {
	// One-shot reports only catch quit signals to clean up running probes.
	const int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGWINCH, SIGTSTP, SIGPIPE};
	sigset_t blocked, original, waiting, active;
	struct sigaction old, action = {.sa_handler = handle_signal};
	sigemptyset(&action.sa_mask);
	sigemptyset(&blocked);
	if (sigprocmask(SIG_BLOCK, NULL, &waiting) == -1)
		err(1, "sigprocmask");
	for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
		int sig = signals[i];
		if (v->once && (sig == SIGWINCH || sig == SIGTSTP || sig == SIGPIPE))
			continue;
		// Preserve signals ignored by nohup or the launching shell.
		if (sigaction(sig, NULL, &old) == -1 ||
		    (old.sa_handler != SIG_IGN && sigaction(sig, &action, NULL) == -1))
			err(1, "sigaction");
		sigaddset(&blocked, sig);
		sigdelset(&waiting, sig);
	}
	setvbuf(stdout, NULL, _IOFBF, 16384);
	if (v->once) {
		const char *error = sample(c);
		if (error || interrupted())
			return error;
		return display(v, &c->data) ? NULL : "cannot write report";
	}
	struct termios saved;
	if (tcgetattr(STDIN_FILENO, &saved) == -1)
		return quit ? NULL : "cannot set terminal mode";
	// Defer resizes until pselect, but let quit and suspend interrupt probes.
	active = waiting;
	sigaddset(&active, SIGWINCH);
	if (sigprocmask(SIG_SETMASK, &active, &original) == -1)
		return "cannot block terminal signals";

	const char *error = NULL;
	bool entered = false, retry_optional = false;
	double next = 0;
	while (!quit) {
		if (suspend_requested) {
			if (!can_suspend()) {
				clearerr(stdout);
				suspend_requested = 0;
				continue;
			}
			if (entered)
				leave(&saved, &blocked);
			entered = false;
			next = 0;
			if (!quit && !suspend_monitor()) {
				error = "cannot suspend dashboard";
				break;
			}
			continue;
		}
		if (!entered) {
			error = enter(&saved, &blocked);
			if (error && interrupted()) {
				error = NULL;
				continue;
			}
			if (error)
				break;
			entered = true;
		}
		if (!v->paused && monotime() >= next) {
			// Start a new rate history after pause or suspension.
			if (!next) {
				c->previous = 0;
				retry_optional = false;
				next = monotime();
			}
			if (retry_optional)
				sample_optional(c);
			else
				error = sample(c);
			if (interrupted()) {
				// An ignored Ctrl-Z must not add another ARC interval.
				retry_optional = !error;
				error = NULL;
				continue;
			}
			retry_optional = false;
			if (error)
				break;
			next += v->delay;
			if (next < monotime())
				next = monotime() + v->delay;
		}
		struct winsize ws;
		if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col && ws.ws_row) {
			v->width = ws.ws_col;
			v->height = ws.ws_row;
		}
		// An interrupted frame falls through to the signal check below.
		if (!display(v, &c->data) && !interrupted()) {
			error = "cannot write dashboard";
			break;
		}

		double remaining = fmax(0, next - monotime());
		struct timespec timeout = {.tv_sec = (time_t)remaining};
		timeout.tv_nsec = (long)((remaining - timeout.tv_sec) * 1e9);
		fd_set input;
		FD_ZERO(&input);
		FD_SET(STDIN_FILENO, &input);
		// Avoid losing a signal between the flag check and an indefinite wait.
		sigprocmask(SIG_BLOCK, &blocked, NULL);
		int ready = interrupted() ? 0 :
		    pselect(1, &input, NULL, NULL, v->paused ? NULL : &timeout, &waiting);
		int wait_error = errno;
		sigprocmask(SIG_SETMASK, &active, NULL);
		if (interrupted() || !ready || (ready < 0 && wait_error == EINTR))
			continue;
		if (ready < 0) {
			error = "cannot wait for input";
			break;
		}
		char key;
		ssize_t n = read(STDIN_FILENO, &key, 1);
		if (interrupted())
			continue;
		if (n != 1 || key == 'q' || key == 'Q')
			break;
		if (key == 'r' || key == 'R')
			v->rebuild = !v->rebuild;
		if (key == ' ') {
			v->paused = !v->paused;
			next = 0;
		}
	}
	if (entered)
		leave(&saved, &blocked);
	sigprocmask(SIG_SETMASK, &original, NULL);
	return error;
}

static int usage(int status) {
	fputs("Usage: zatop [-1] [-h] [-r] [-d seconds] [-n controller]\n"
	    "  -1  print a single plain-text report\n"
	    "  -d  refresh interval in seconds (1-60, default 2)\n"
	    "  -n  show only this controller (default: detect L2ARC devices)\n"
	    "  -r  show persistent L2ARC rebuild counters\n"
	    "Keys: Space pause/resume, R toggle rebuild stats, Q quit\n", status ? stderr : stdout);
	return status;
}

int main(int argc, char **argv) {
	struct view v = {.width = 80, .height = 24, .delay = 2};
	struct collector c = {0};
	// Accept either one or two dashes and explicit boolean values.
	static const struct option options[] = {
		{"1", optional_argument, NULL, '1'}, {"r", optional_argument, NULL, 'r'},
		{"d", required_argument, NULL, 'd'}, {"n", required_argument, NULL, 'n'},
		{"h", no_argument, NULL, 'h'}, {"help", no_argument, NULL, 'h'}, {0}
	};
	int opt, index = -1;
	while ((opt = getopt_long_only(argc, argv, "+1hrd:n:", options, &index)) != -1) {
		// The parser leaves '=' intact in groups (-1d=5) and separate values (-d =5).
		if ((opt == 'd' || opt == 'n') && optarg[0] == '=' &&
		    (index < 0 || optarg == argv[optind - 1]))
			optarg++;
		index = -1;
		switch (opt) {
		case 'h': return usage(0);
		case '1':
		case 'r': {
			bool *flag = opt == '1' ? &v.once : &v.rebuild;
			if (!optarg || !strcmp(optarg, "1") || !strcmp(optarg, "t") || !strcmp(optarg, "T") ||
			    !strcmp(optarg, "true") || !strcmp(optarg, "True") || !strcmp(optarg, "TRUE"))
				*flag = true;
			else if (!strcmp(optarg, "0") || !strcmp(optarg, "f") || !strcmp(optarg, "F") ||
			    !strcmp(optarg, "false") || !strcmp(optarg, "False") || !strcmp(optarg, "FALSE"))
				*flag = false;
			else
				errx(1, "expected true or false for -%c", opt);
			break;
		}
		case 'd': {
			char *end;
			long delay = strtol(optarg, &end, 10);
			if (*end || delay < 1 || delay > 60)
				errx(1, "expected an interval from 1 to 60 seconds");
			v.delay = (int)delay;
			break;
		}
		case 'n':
			if (strncmp(optarg, "nvme", 4) || !optarg[4] ||
			    optarg[4 + strspn(optarg + 4, "0123456789")])
				errx(1, "expected a controller name such as nvme0");
			c.nvme = optarg;
			break;
		default: return usage(1);
		}
	}
	if (optind != argc)
		return usage(1);
	struct utsname host;
	if (uname(&host) || strcmp(host.sysname, "FreeBSD"))
		errx(1, "live sampling requires FreeBSD with OpenZFS");
	host.release[strcspn(host.release, "-")] = '\0';
	snprintf(v.system, sizeof(v.system), "FreeBSD %.16s", host.release);
	const char *term = getenv("TERM"), *no_color = getenv("NO_COLOR");
	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || (term && !strcmp(term, "dumb")))
		v.once = true;
	v.color = !v.once && (!no_color || !*no_color);

	// Probes need waitpid status even if the launcher auto-reaps children.
	if (signal(SIGCHLD, SIG_DFL) == SIG_ERR)
		err(1, "SIGCHLD");
#ifdef __FreeBSD__
	// Adopt any orphaned probes before propagating a report interrupt.
	if (procctl(P_PID, 0, PROC_REAP_ACQUIRE, NULL) == -1 && errno != EBUSY)
		err(1, "cannot acquire child reaper");
#endif
	const char *error = run(&c, &v);
	free(c.data.devices);
	if (v.once && quit) {
		int sig = quit;
		signal(sig, SIG_DFL);
		raise(sig);
		return 128 + sig;
	}
	if (error)
		errx(1, "%s", error);
	return 0;
}
