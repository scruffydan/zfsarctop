// SPDX-License-Identifier: BSD-2-Clause
// Live FreeBSD check. Exercise the real dashboard in a disposable terminal.
#include <sys/types.h>
#include <sys/wait.h>
#include <err.h>
#include <fcntl.h>
#include <libutil.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static long long now_ms(void) {
	struct timespec t;
	if (clock_gettime(CLOCK_MONOTONIC, &t))
		err(1, "clock_gettime");
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

// Keep enough bytes to recognize an escape sequence split across reads.
static bool read_until(int master, const char *marker, long long deadline) {
	struct pollfd output = {.fd = master, .events = POLLIN};
	char buf[4096];
	size_t used = 0, overlap = strlen(marker) - 1;
	for (;;) {
		long long left = deadline - now_ms();
		if (left <= 0 || poll(&output, 1, (int)left) <= 0)
			return false;
		ssize_t n = read(master, buf + used, sizeof(buf) - used - 1);
		if (n <= 0)
			return false;
		used += n;
		buf[used] = 0;
		if (strstr(buf, marker))
			return true;
		if (used > overlap) {
			memmove(buf, buf + used - overlap, overlap);
			used = overlap;
		}
	}
}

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

	if (!read_until(master, "\033[J", now_ms() + 15000))
		goto stalled;
	// Stop output with Ctrl-S, or fill the unread pty with repeated redraws.
	char keys[100];
	memset(keys, 'r', sizeof(keys));
	if (!full)
		keys[0] = saved.c_cc[VSTOP];
	int count = full ? sizeof(keys) : 2;
	if (write(master, keys, count) != count)
		goto stalled;
	usleep(200000);
	if (write(master, "q", 1) != 1)
		goto stalled;
	long long deadline = now_ms() + 2000;
	// Only the full-buffer case should force an exit without a reader.
	if (!full && !read_until(master, "\033[?25h\033[?1049l", deadline))
		goto stalled;
	while (now_ms() < deadline) {
		if (waitpid(pid, &status, WNOHANG) == pid)
			goto exited;
		usleep(50000);
	}
stalled:
	kill(pid, SIGKILL);
	waitpid(pid, NULL, 0);
	errx(1, "dashboard stalled with %s output", full ? "full" : "paused");
exited:
	if (status || tcgetattr(slave, &after) || saved.c_lflag != after.c_lflag ||
	    saved.c_iflag != after.c_iflag || flags != fcntl(slave, F_GETFL))
		errx(1, "dashboard failed or terminal settings changed");
	close(master);
	close(slave);
}

int main(void) {
	check_output(0);
	check_output(1);
	puts("terminal tests passed");
	return 0;
}
