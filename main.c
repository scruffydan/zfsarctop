// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/utsname.h>
#ifdef __FreeBSD__
#include <sys/sysctl.h>
#include <sys/user.h>
#endif
#include <errno.h>
#include <math.h>
#include <poll.h>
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
	// Finish the bounded reset even if quit arrives during suspension.
	sigset_t previous;
	bool masked = sigprocmask(SIG_BLOCK, blocked, &previous) == 0;
	if (tcsetattr(STDIN_FILENO, TCSANOW, saved) == -1)
		fprintf(stderr, "zatop: could not restore terminal settings, run stty sane\n");
	// A stopped terminal or full pty must not hold up shutdown.
	struct pollfd output = {.fd = STDOUT_FILENO, .events = POLLOUT};
	if (poll(&output, 1, 100) > 0 && (output.revents & POLLOUT)) {
		static const char reset[] = "\033[0m\033[?25h\033[?1049l";
		(void)write(STDOUT_FILENO, reset, sizeof(reset) - 1);
	}
	if (masked)
		sigprocmask(SIG_SETMASK, &previous, NULL);
}

static bool enter(const struct termios *saved, const sigset_t *blocked) {
	struct termios mode = *saved;
	mode.c_lflag &= ~(ECHO | ICANON);
	// A terminal signal may flush pending input after pselect reports it.
	mode.c_cc[VMIN] = mode.c_cc[VTIME] = 0;
	if (tcsetattr(STDIN_FILENO, TCSANOW, &mode) == -1)
		return false;
	static const char start[] = "\033[?1049h\033[?25l";
	if (write(STDOUT_FILENO, start, sizeof(start) - 1) != sizeof(start) - 1) {
		// A partial write may already have selected the alternate screen.
		leave(saved, blocked);
		return false;
	}
	return true;
}

static bool display(const struct view *v, const struct snapshot *s) {
	struct screen screen;
	render(&screen, v, s);
	// Keep each frame local. A stdio flush at exit can retry an interrupted
	// terminal write and hang indefinitely when the reader has stopped.
	char frame[16384];
	size_t len = 0;
	for (int i = 0; i < screen.count; i++) {
		const char *prefix = v->once ? "" : i ? "\033[K\r\n" : "\033[H";
		const char *suffix = v->once ? "\n" : i == screen.count - 1 ? "\033[K\033[J" : "";
		int n = snprintf(frame + len, sizeof(frame) - len, "%s%s%s",
		    prefix, screen.lines[i], suffix);
		if (n < 0 || (size_t)n >= sizeof(frame) - len)
			return false;
		len += n;
	}
	size_t sent = 0;
	while (sent < len && !interrupted()) {
		ssize_t n = write(STDOUT_FILENO, frame + sent, len - sent);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		sent += n;
	}
	return sent == len;
}

static const char *run(struct collector *c, struct view *v) {
	// Defer resizes until pselect, but allow quit and suspend to interrupt
	// slow probes and terminal writes. Block all handled signals between
	// checking the flags and waiting, even when paused indefinitely.
	const int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGWINCH, SIGTSTP, SIGPIPE};
	sigset_t blocked, original, waiting, active;
	struct sigaction old, action = {.sa_handler = handle_signal};
	sigemptyset(&action.sa_mask);
	sigemptyset(&blocked);
	for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
		int sig = signals[i];
		if (v->once && (sig == SIGWINCH || sig == SIGTSTP || sig == SIGPIPE))
			continue;
		// Preserve signals ignored by nohup or the launching shell.
		if (sigaction(sig, NULL, &old) == -1 ||
		    (old.sa_handler != SIG_IGN && sigaction(sig, &action, NULL) == -1))
			return "cannot install signal handler";
		sigaddset(&blocked, sig);
	}
	if (v->once) {
		const char *error = sample(c);
		if (error)
			return error;
		return display(v, &c->data) ? NULL : "cannot write report";
	}
	struct termios saved;
	if (tcgetattr(STDIN_FILENO, &saved) == -1)
		return quit ? NULL : "cannot set terminal mode";
	if (sigprocmask(SIG_BLOCK, &blocked, &original) == -1)
		return "cannot block terminal signals";

	waiting = original;
	for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++)
		sigdelset(&waiting, signals[i]);
	active = waiting;
	sigaddset(&active, SIGWINCH);
	sigprocmask(SIG_SETMASK, &active, NULL);

	const char *error = NULL;
	bool entered = false;
	double next = 0;
	while (!quit) {
		if (suspend_requested) {
			if (!can_suspend()) {
				suspend_requested = 0;
				continue;
			}
			if (entered)
				leave(&saved, &blocked);
			entered = false;
			next = 0;
			if (!suspend_monitor()) {
				error = "cannot suspend dashboard";
				break;
			}
			continue;
		}
		if (!entered && !enter(&saved, &blocked)) {
			if (interrupted())
				continue;
			error = "cannot set terminal mode";
			break;
		}
		entered = true;
		if (!v->paused && monotime() >= next) {
			// Start a new rate history after pause or suspension.
			if (!next) {
				c->previous = 0;
				next = monotime();
			}
			error = sample(c);
			if (interrupted()) {
				error = NULL;
				continue;
			}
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
		if (!display(v, &c->data)) {
			if (interrupted())
				continue;
			error = "cannot write dashboard";
			break;
		}

		double remaining = fmax(0, next - monotime());
		struct timespec timeout = {.tv_sec = (time_t)remaining};
		timeout.tv_nsec = (long)((remaining - timeout.tv_sec) * 1e9);
		fd_set input;
		FD_ZERO(&input);
		FD_SET(STDIN_FILENO, &input);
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
	    "  -n  include SMART for a controller such as nvme0\n"
	    "  -r  show persistent L2ARC rebuild counters\n"
	    "Keys: Space pause/resume, R toggle rebuild stats, Q quit\n", status ? stderr : stdout);
	return status;
}

static int fail(const char *reason) {
	fprintf(stderr, "zatop: %s\n", reason);
	return 1;
}

int main(int argc, char **argv) {
	struct view v = {.width = 80, .height = 24, .delay = 2};
	struct collector c = {0};
	if (argc == 2 && !strcmp(argv[1], "--help"))
		return usage(0);
	int opt;
	while ((opt = getopt(argc, argv, "1hrd:n:")) != -1) {
		// Also accept the previous -d=5 and -n=nvme0 forms.
		if ((opt == 'd' || opt == 'n') && optarg[0] == '=')
			optarg++;
		switch (opt) {
		case '1': v.once = true; break;
		case 'h': return usage(0);
		case 'r': v.rebuild = true; break;
		case 'd': {
			char *end;
			long delay = strtol(optarg, &end, 10);
			if (*end || delay < 1 || delay > 60)
				return fail("expected an interval from 1 to 60 seconds");
			v.delay = (int)delay;
			break;
		}
		case 'n':
			if (strncmp(optarg, "nvme", 4) || !optarg[4] ||
			    optarg[4 + strspn(optarg + 4, "0123456789")])
				return fail("expected a controller name such as nvme0");
			c.nvme = optarg;
			break;
		default: return usage(1);
		}
	}
	if (optind != argc)
		return usage(1);
	struct utsname host;
	if (uname(&host) || strcmp(host.sysname, "FreeBSD"))
		return fail("live sampling requires FreeBSD with OpenZFS");
	host.release[strcspn(host.release, "-")] = '\0';
	snprintf(v.system, sizeof(v.system), "FreeBSD %.16s", host.release);
	const char *term = getenv("TERM"), *no_color = getenv("NO_COLOR");
	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || (term && !strcmp(term, "dumb")))
		v.once = true;
	v.color = !v.once && (!no_color || !*no_color);

	// Probes need waitpid status even if the launcher auto-reaps children.
	if (signal(SIGCHLD, SIG_DFL) == SIG_ERR) {
		perror("zatop: SIGCHLD");
		return 1;
	}
	const char *error = run(&c, &v);
	// Reap the isolated probe group before propagating a report interrupt.
	if (v.once && quit) {
		int sig = quit;
		signal(sig, SIG_DFL);
		raise(sig);
		return 128 + sig;
	}
	return error ? fail(error) : 0;
}
