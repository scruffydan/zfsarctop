// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Collect exited children and report whether any matching child is still alive.
static bool reap(pid_t target) {
	pid_t child;
	do {
		child = waitpid(target, NULL, WNOHANG);
	} while (child > 0 || (child == -1 && errno == EINTR));
	return child == 0;
}

// timeout can itself wait indefinitely for a child stuck in kernel I/O.
// Bound both the pipe read and the wait after EOF. Short waits also cover a
// signal arriving just after the interrupted() check.
static int read_output(int fd, FILE *fp, double deadline) {
	struct pollfd input = {.fd = fd, .events = POLLIN};
	while (!interrupted()) {
		if (monotime() >= deadline)
			return ETIMEDOUT;
		int ready = poll(&input, 1, 100);
		if (!ready || (ready < 0 && errno == EINTR))
			continue;
		if (ready < 0)
			return errno;
		char buf[4096];
		ssize_t n = read(fd, buf, sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return n == 0 ? 0 : errno;
		if (memchr(buf, '\0', n))
			return EIO;
		errno = 0;
		if (fwrite(buf, 1, n, fp) != (size_t)n || ferror(fp))
			return errno ? errno : EIO;
	}
	return EINTR;
}

static int capture(int fd, pid_t pid, char **text) {
	double deadline = monotime() + 5;
	size_t size = 0;
	FILE *fp = open_memstream(text, &size);
	if (!fp)
		return errno;
	int error = read_output(fd, fp, deadline);
	errno = 0;
	if (fclose(fp) != 0 && !error)
		error = errno ? errno : EIO;
	if (error)
		return error;

	while (!interrupted()) {
		int status;
		pid_t result = waitpid(pid, &status, WNOHANG);
		if (result == pid) {
			if (!WIFEXITED(status))
				return EIO;
			switch (WEXITSTATUS(status)) {
			case 0: return size ? 0 : EIO;
			case 124: return ETIMEDOUT;
			case 126: return EACCES;
			case 127: return ENOENT;
			default: return EIO;
			}
		}
		if (result < 0 && errno != EINTR)
			return errno;
		if (monotime() >= deadline)
			return ETIMEDOUT;
		usleep(1000);
	}
	return EINTR;
}

// Capture base-system commands without a shell, including for privileged SMART
// reads. The caller owns the returned buffer. A failed or empty result is NULL.
char *command(char *const argv[], pid_t *pending) {
	int fds[2];
	if (interrupted()) {
		errno = EINTR;
		return NULL;
	}
	// Collect late exits, but only skip a probe if its own group is stuck.
	reap(-1);
	if (pending && *pending) {
		if (reap(-*pending)) {
			errno = ETIMEDOUT;
			return NULL;
		}
		*pending = 0;
	}
	if (pipe(fds) == -1)
		return NULL;
	pid_t pid = fork();
	if (pid == 0) {
		// Keep tty signals away from both timeout and the command it runs.
		// Either side of fork may run first, so both establish the group.
		if (setpgid(0, 0) == -1)
			_exit(126);
		close(fds[0]);
		int null = open("/dev/null", O_RDWR);
		if (null == -1 || dup2(null, STDIN_FILENO) == -1 ||
		    dup2(fds[1], STDOUT_FILENO) == -1 || dup2(STDIN_FILENO, STDERR_FILENO) == -1)
			_exit(126);
		closefrom(STDERR_FILENO + 1);
		sigset_t empty;
		sigemptyset(&empty);
		sigprocmask(SIG_SETMASK, &empty, NULL);
		char *env[] = {"LC_ALL=C", "PATH=/sbin:/usr/sbin:/bin:/usr/bin", NULL};
		execve(argv[0], argv, env);
		_exit(errno == ENOENT ? 127 : 126);
	}
	if (pid < 0) {
		int error = errno;
		close(fds[1]);
		close(fds[0]);
		errno = error;
		return NULL;
	}
	close(fds[1]);

	// EACCES means the child already exec'd after setting its group.
	if (setpgid(pid, pid) == -1 && errno != EACCES && errno != ESRCH)
		kill(pid, SIGKILL);

	char *text = NULL;
	int error = capture(fds[0], pid, &text);
	close(fds[0]);
	if (!error && !interrupted())
		return text;
	free(text);
	// Only signal a group we still have a child in, then allow 0.5s to exit.
	for (int i = 0; reap(-pid); i++) {
		if (i == 50) {
			if (pending)
				*pending = pid;
			break;
		}
		if (!i)
			kill(-pid, SIGKILL);
		usleep(10000);
	}
	errno = interrupted() ? EINTR : error;
	return NULL;
}
