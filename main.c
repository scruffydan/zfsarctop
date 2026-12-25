// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/utsname.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t quit, suspend_requested;

double
monotime(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void
handle_signal(int sig)
{
	if (sig == SIGTSTP)
		suspend_requested = 1;
	else if (sig != SIGWINCH)
		quit = 1;
}

static bool
enter(const struct termios *saved)
{
	struct termios mode = *saved;
	mode.c_lflag &= ~(ECHO | ICANON);
	mode.c_cc[VMIN] = 1;
	mode.c_cc[VTIME] = 0;
	if (tcsetattr(STDIN_FILENO, TCSANOW, &mode) == -1)
		return false;
	fputs("\033[?1049h\033[?25l", stdout);
	return true;
}

static void
leave(const struct termios *saved)
{
	if (tcsetattr(STDIN_FILENO, TCSANOW, saved) == -1)
		fprintf(stderr, "zatop: could not restore terminal settings, run stty sane\n");
	fputs("\033[0m\033[?25h\033[?1049l", stdout);
	fflush(stdout);
}

static bool
display(const struct view *v, const struct snapshot *s)
{
	struct screen screen;
	render(&screen, v, s);
	if (!v->once)
		fputs("\033[H", stdout);
	for (int i = 0; i < screen.count; i++) {
		if (i)
			fputs(v->once ? "\n" : "\033[K\r\n", stdout);
		fputs(screen.lines[i], stdout);
	}
	fputs(v->once ? "\n" : "\033[K\033[J", stdout);
	return fflush(stdout) == 0 && !ferror(stdout);
}

static const char *
monitor(struct collector *c, struct view *v)
{
	// Unblock handled signals atomically with the wait, so a resize or quit
	// just before a paused wait cannot be missed. Never do I/O in a handler.
	const int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGWINCH, SIGTSTP, SIGPIPE};
	struct sigaction action = {.sa_handler = handle_signal};
	sigset_t blocked, original;
	sigemptyset(&action.sa_mask);
	sigemptyset(&blocked);
	for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
		sigaddset(&blocked, signals[i]);
		if (sigaction(signals[i], &action, NULL) == -1)
			return "cannot install signal handler";
	}
	if (sigprocmask(SIG_BLOCK, &blocked, &original) == -1)
		return "cannot block terminal signals";

	struct termios saved;
	if (tcgetattr(STDIN_FILENO, &saved) == -1 || !enter(&saved))
		return "cannot set terminal mode";
	const char *error = NULL;
	double next = monotime() + v->delay;
	while (!quit) {
		if (suspend_requested) {
			suspend_requested = 0;
			leave(&saved);
			if (raise(SIGSTOP) || !enter(&saved))
				return "cannot resume terminal";
			if (!v->paused) {
				c->previous = 0;
				next = monotime();
			}
		}
		if (!v->paused && monotime() >= next) {
			error = sample(c);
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
			error = "cannot write dashboard";
			break;
		}

		double remaining = next - monotime();
		if (remaining < 0)
			remaining = 0;
		struct timespec timeout = {.tv_sec = (time_t)remaining};
		timeout.tv_nsec = (long)((remaining - timeout.tv_sec) * 1e9);
		fd_set input;
		FD_ZERO(&input);
		FD_SET(STDIN_FILENO, &input);
		int ready = pselect(1, &input, NULL, NULL, v->paused ? NULL : &timeout, &original);
		if (ready < 0 && errno != EINTR) {
			error = "cannot wait for input";
			break;
		}
		if (ready <= 0)
			continue;
		char key;
		if (read(STDIN_FILENO, &key, 1) != 1 || key == 'q' || key == 'Q')
			break;
		if (key == 'r' || key == 'R')
			v->rebuild = !v->rebuild;
		if (key == ' ') {
			v->paused = !v->paused;
			if (!v->paused) {
				// Discard the interval spanning a pause.
				c->previous = 0;
				next = monotime();
			}
		}
	}
	leave(&saved);
	sigprocmask(SIG_SETMASK, &original, NULL);
	return error;
}

static void
usage(FILE *stream)
{
	fputs("Usage: zatop [-1] [-h] [-r] [-d seconds] [-n controller]\n"
	    "  -1  print a single plain-text report\n"
	    "  -d  refresh interval in seconds (1-60, default 2)\n"
	    "  -n  include SMART for a controller such as nvme0\n"
	    "  -r  show persistent L2ARC rebuild counters\n"
	    "Keys: Space pause/resume, R toggle rebuild stats, Q quit\n", stream);
}

int
main(int argc, char **argv)
{
	struct view v = {.width = 80, .height = 24, .delay = 2};
	struct collector c = {0};
	if (argc == 2 && !strcmp(argv[1], "--help")) {
		usage(stdout);
		return 0;
	}
	int opt;
	while ((opt = getopt(argc, argv, "1hrd:n:")) != -1) {
		// Also accept the previous -d=5 and -n=nvme0 forms.
		if ((opt == 'd' || opt == 'n') && optarg[0] == '=')
			optarg++;
		switch (opt) {
		case '1': v.once = true; break;
		case 'h': usage(stdout); return 0;
		case 'r': v.rebuild = true; break;
		case 'd': {
			char *end;
			long delay = strtol(optarg, &end, 10);
			if (*end || delay < 1 || delay > 60) {
				fprintf(stderr, "zatop: expected an interval from 1 to 60 seconds\n");
				return 1;
			}
			v.delay = (int)delay;
			break;
		}
		case 'n':
			if (strncmp(optarg, "nvme", 4) || !optarg[4] ||
			    optarg[4 + strspn(optarg + 4, "0123456789")]) {
				fprintf(stderr, "zatop: expected a controller name such as nvme0\n");
				return 1;
			}
			c.nvme = optarg;
			break;
		default: usage(stderr); return 1;
		}
	}
	if (optind != argc) {
		usage(stderr);
		return 1;
	}
	struct utsname host;
	if (uname(&host) || strcmp(host.sysname, "FreeBSD")) {
		fprintf(stderr, "zatop: live sampling requires FreeBSD with OpenZFS\n");
		return 1;
	}
	host.release[strcspn(host.release, "-")] = '\0';
	snprintf(v.system, sizeof(v.system), "FreeBSD %.16s", host.release);
	const char *term = getenv("TERM"), *no_color = getenv("NO_COLOR");
	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || (term && !strcmp(term, "dumb")))
		v.once = true;
	v.color = !v.once && (!no_color || !*no_color);

	const char *error = sample(&c);
	if (!error) {
		if (!v.once)
			error = monitor(&c, &v);
		else if (!display(&v, &c.data))
			error = "cannot write report";
	}
	if (error)
		fprintf(stderr, "zatop: %s\n", error);
	return error != NULL;
}
