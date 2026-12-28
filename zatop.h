// SPDX-License-Identifier: BSD-2-Clause
#ifndef ZATOP_H
#define ZATOP_H

#include <sys/types.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

enum field {
	SIZE, TARGET, HITS, MISSES, COMPRESSED, UNCOMPRESSED, DEMAND_HITS,
	DEMAND_MISSES, L2_SIZE, L2_ASIZE, L2_HEADERS, L2_HITS, L2_MISSES,
	L2_READ, L2_WRITE, RESTORED, BUFFERS, LOWMEM, IO_ERRORS, CKSUM_ERRORS,
	NFIELDS
};

enum { SUMMARY_WIDTH = 104, HISTORY = 120, GRAPH_LABEL = 7, RATE_WIDTH = 14,
    MAX_WIDTH = GRAPH_LABEL + 2 * HISTORY + 2 * RATE_WIDTH };
struct counter { uint64_t value; bool known; };
struct graph { double points[HISTORY]; int count; };

struct snapshot {
	struct counter stats[NFIELDS], interval[NFIELDS];
	struct graph reads, writes;
	uint64_t capacity;
	char pools[SUMMARY_WIDTH + 2], smart[256];
	time_t at;
};

struct probe {
	double due;
	pid_t pending;
};

struct collector {
	struct snapshot data;
	const char *nvme;
	double previous;
	struct probe health, capacity, smart;
};

struct view {
	int width, height, delay;
	bool color, once, paused, rebuild;
	char system[64];
};

// Each sample can add four UTF-8 bytes beyond its two columns and a
// five-byte intensity change. Leave space for the row color and reset.
struct screen {
	char lines[40][MAX_WIDTH + 9 * HISTORY + 16];
	int count;
};

double monotime(void);
bool interrupted(void);
char *command(char *const argv[], pid_t *pending);
const char *sample(struct collector *);
void sample_optional(struct collector *);
void render(struct screen *, const struct view *, const struct snapshot *);

#endif
