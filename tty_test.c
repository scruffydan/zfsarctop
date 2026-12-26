// SPDX-License-Identifier: BSD-2-Clause
// Live FreeBSD check. Exercise the real dashboard in a disposable terminal.
#include <sys/types.h>
#include <sys/wait.h>
#include <err.h>
#include <fcntl.h>
#include <libutil.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static void check_output(int full) {
	int master, slave, status;
	struct winsize size = {.ws_row = 24, .ws_col = 80};
	struct termios saved, after;
	if (openpty(&master, &slave, NULL, NULL, &size) || tcgetattr(slave, &saved))
		err(1, "openpty");
	saved.c_iflag |= IXON;
	saved.c_iflag &= ~IXANY;
	if (tcsetattr(slave, TCSANOW, &saved))
		err(1, "tcsetattr");
	int flags = fcntl(slave, F_GETFL);
	if (flags == -1)
		err(1, "F_GETFL");
	pid_t pid = fork();
	if (pid < 0)
		err(1, "fork");
	if (!pid) {
		close(master);
		if (setenv("TERM", "xterm", 1))
			_exit(1);
		if (dup2(slave, STDIN_FILENO) < 0 || dup2(slave, STDOUT_FILENO) < 0)
			_exit(1);
		close(slave);
		execl("./zatop", "zatop", "-d", "60", NULL);
		_exit(1);
	}

	char buf[16384] = {0};
	size_t used = 0;
	struct pollfd output = {.fd = master, .events = POLLIN};
	while (!strstr(buf, "\033[J")) {
		if (poll(&output, 1, 15000) <= 0)
			goto stalled;
		ssize_t n = read(master, buf + used, sizeof(buf) - used - 1);
		if (n <= 0)
			goto stalled;
		used += n;
	}
	// Stop output with Ctrl-S, or fill the unread pty with repeated redraws.
	memset(buf, 'r', 100);
	if (!full)
		buf[0] = saved.c_cc[VSTOP];
	int keys = full ? 100 : 2;
	if (write(master, buf, keys) != keys)
		goto stalled;
	usleep(200000);
	if (write(master, "q", 1) != 1)
		goto stalled;
	used = 0;
	for (int i = 0; i < 40; i++) {
		// Drain resumed output during shutdown. Only the full-buffer case
		// should force the dashboard to exit without a reader.
		if (full)
			usleep(50000);
		else if (poll(&output, 1, 50) > 0) {
			ssize_t n = read(master, buf + used, sizeof(buf) - used - 1);
			if (n > 0)
				used += n;
		}
		if (waitpid(pid, &status, WNOHANG) == pid)
			goto exited;
	}
stalled:
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	errx(1, "dashboard stalled with %s output", full ? "full" : "paused");
exited:
	if (status || tcgetattr(slave, &after) || saved.c_lflag != after.c_lflag ||
	    saved.c_iflag != after.c_iflag || flags != fcntl(slave, F_GETFL))
		errx(1, "dashboard failed or terminal settings changed");
	if (!full) {
		while (poll(&output, 1, 100) > 0) {
			ssize_t n = read(master, buf + used, sizeof(buf) - used - 1);
			if (n <= 0)
				break;
			used += n;
		}
		buf[used] = 0;
		if (!strstr(buf, "\033[?25h\033[?1049l"))
			errx(1, "cursor or screen not restored after Ctrl-S");
	}
	close(master);
	close(slave);
}

int main(void) {
	check_output(0);
	check_output(1);
	puts("terminal tests passed");
	return 0;
}
