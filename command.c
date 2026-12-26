// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

// Capture base-system commands without a shell, including for privileged SMART
// reads. The caller owns the returned buffer. A failed or empty result is NULL.
char *command(char *const argv[]) {
	int fds[2];
	if (interrupted()) {
		errno = EINTR;
		return NULL;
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
	close(fds[1]);
	if (pid < 0) {
		close(fds[0]);
		return NULL;
	}

	// EACCES means the child already exec'd after setting its group.
	if (setpgid(pid, pid) == -1 && errno != EACCES && errno != ESRCH)
		kill(pid, SIGKILL);

	char *text = NULL;
	size_t size = 0;
	FILE *fp = fdopen(fds[0], "r");
	bool ok = fp && !interrupted() && getdelim(&text, &size, '\0', fp) > 0 &&
	    feof(fp) && !ferror(fp);
	if (fp)
		fclose(fp);
	else
		close(fds[0]);
	int status;
	pid_t result;
	do {
		if (interrupted())
			kill(-pid, SIGKILL);
		result = waitpid(pid, &status, 0);
	} while (result == -1 && errno == EINTR);
	int code = result > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	if (ok && code == 0 && !interrupted())
		return text;
	free(text);
	if (interrupted()) {
		// After timeout exits, only signal a group we still have a child in.
		do {
			result = waitpid(-pid, NULL, WNOHANG);
			if (result == 0) {
				kill(-pid, SIGKILL);
				result = waitpid(-pid, NULL, 0);
			}
		} while (result > 0 || errno == EINTR);
		errno = EINTR;
	} else if (result > 0) {
		switch (code) {
		case 124: errno = ETIMEDOUT; break;
		case 126: errno = EACCES; break;
		case 127: errno = ENOENT; break;
		default: errno = EIO; break;
		}
	}
	return NULL;
}
