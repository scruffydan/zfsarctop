// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

bool
interrupted(void)
{
	return false;
}

int
main(int argc, char **argv)
{
	if (argc == 2) {
		// A tty-generated Ctrl-Z must not stop the probe alongside zatop.
		if (getpgrp() != getpid())
			return 1;
		fputs("diagnostic", stderr);
		fputs("probe", stdout);
		return !strcmp(argv[1], "timeout") ? 124 : 0;
	}
	char *out = command((char *[]){argv[0], "probe", NULL});
	if (!out || strcmp(out, "probe")) {
		fprintf(stderr, "probe was not isolated or output was not captured\n");
		free(out);
		return 1;
	}
	free(out);
	out = command((char *[]){argv[0], "timeout", NULL});
	if (out || errno != ETIMEDOUT) {
		fprintf(stderr, "timed-out probe returned partial data or wrong error\n");
		free(out);
		return 1;
	}
	puts("command tests passed");
	return 0;
}
