// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#ifdef __FreeBSD__
#include <sys/procctl.h>
#endif
#include <sys/wait.h>
#include <err.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t cancelled;
static int clock_speed = 1;

double
monotime(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (ts.tv_sec + ts.tv_nsec / 1e9) * clock_speed;
}

static void
cancel(int sig)
{
	cancelled = sig;
}

bool
interrupted(void)
{
	return cancelled != 0;
}

// A stalled SMART group must not block a separate pool health check.
static void
test_pending_group(char *program)
{
	pid_t child = fork();
	if (child < 0)
		err(1, "fork");
	if (!child) {
		alarm(5);
		pause();
		_exit(1);
	}
	if (setpgid(child, child))
		err(1, "setpgid");
	pid_t smart = child, health = 0;
	char *probe[] = {program, "probe", NULL};
	if (command(probe, &smart) || errno != ETIMEDOUT)
		errx(1, "started another probe in spite of a stalled group");
	char *out = command(probe, &health);
	if (!out || strcmp(out, "probe"))
		errx(1, "stalled group blocked an unrelated probe");
	free(out);
	if (kill(child, SIGKILL) || waitpid(child, NULL, 0) != child)
		err(1, "clean up stalled group");
	out = command(probe, &smart);
	if (!out || strcmp(out, "probe"))
		errx(1, "probe did not resume after its group exited");
	free(out);
}

int
main(int argc, char **argv)
{
	if (argc > 1) {
		// A tty-generated Ctrl-Z must not stop the probe alongside zatop.
		if (getpgrp() != getpid())
			return 1;
		if (!strcmp(argv[1], "signal"))
			raise(SIGKILL);
		if (!strcmp(argv[1], "interrupt")) {
			// Never signal an unsuspecting shell if invoked directly.
			pid_t parent = getppid();
			if (argc != 3 || parent <= 1 || strtol(argv[2], NULL, 10) != parent)
				return 1;
			// Simulate timeout and a still-running child in its group.
			pid_t child = fork();
			if (child < 0)
				return 1;
			alarm(5);
			if (child)
				kill(parent, SIGUSR1);
			pause();
			return 1;
		}
		fputs("diagnostic", stderr);
		fputs("probe", stdout);
		if (!strcmp(argv[1], "stall") || !strcmp(argv[1], "stall-after-eof")) {
			fflush(stdout);
			if (!strcmp(argv[1], "stall-after-eof"))
				close(STDOUT_FILENO);
			sleep(3);
		}
		return !strcmp(argv[1], "timeout") ? 124 : 0;
	}
	char *out = command((char *[]){argv[0], "probe", NULL}, NULL);
	if (!out || strcmp(out, "probe")) {
		fprintf(stderr, "probe was not isolated or output was not captured\n");
		free(out);
		return 1;
	}
	free(out);
	out = command((char *[]){argv[0], "timeout", NULL}, NULL);
	if (out || errno != ETIMEDOUT) {
		fprintf(stderr, "timed-out probe returned partial data or wrong error\n");
		free(out);
		return 1;
	}
	errno = EACCES;
	out = command((char *[]){argv[0], "signal", NULL}, NULL);
	if (out || errno != EIO) {
		fprintf(stderr, "signal-killed probe returned a stale error\n");
		free(out);
		return 1;
	}
	// Exercise the parent's deadline independently of the timeout utility.
	clock_speed = 20;
	pid_t pending = 0;
	for (int eof = 0; eof <= 1; eof++) {
		out = command((char *[]){argv[0], eof ? "stall-after-eof" : "stall", NULL}, &pending);
		if (out || errno != ETIMEDOUT || waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD)
			errx(1, "stalled probe leaked output, a child or the wrong error");
	}
	clock_speed = 1;
	test_pending_group(argv[0]);
#ifdef __FreeBSD__
	// Only FreeBSD adopts the grandchild in this test.
	if (procctl(P_PID, 0, PROC_REAP_ACQUIRE, NULL) == -1 && errno != EBUSY)
		err(1, "procctl");
#endif
	struct sigaction action = {.sa_handler = cancel};
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGUSR1, &action, NULL) == -1)
		err(1, "sigaction");
	char pid[32];
	snprintf(pid, sizeof(pid), "%ld", (long)getpid());
	out = command((char *[]){argv[0], "interrupt", pid, NULL}, NULL);
	if (out || errno != EINTR || waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD)
		errx(1, "interrupted probe left children or returned the wrong error");
	puts("command tests passed");
	return 0;
}
