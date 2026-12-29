// SPDX-License-Identifier: BSD-2-Clause
#ifndef ZATOP_H
#define ZATOP_H

#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <time.h>

enum field {
	SIZE, TARGET, FREE_RAM, HITS, MISSES, COMPRESSED, UNCOMPRESSED, DEMAND_HITS,
	DEMAND_MISSES, L2_SIZE, L2_ASIZE, L2_HEADERS, L2_HITS, L2_MISSES,
	L2_READ, L2_WRITE, RESTORED, BUFFERS, LOWMEM, IO_ERRORS, CKSUM_ERRORS,
	NFIELDS
};

enum { SCREEN_ROWS = 40, SUMMARY_WIDTH = 104, HISTORY = 120, GRAPH_LABEL = 7, RATE_WIDTH = 14,
    MAX_WIDTH = GRAPH_LABEL + 2 * HISTORY + 2 * RATE_WIDTH };
struct counter { uint64_t value; bool known; };
struct graph { double points[HISTORY]; int count; };

struct cache_device {
	char name[256], disk[32], controller[32], smart[256];
};

struct snapshot {
	struct counter stats[NFIELDS], interval[NFIELDS];
	struct graph reads, writes;
	uint64_t capacity;
	char pools[SUMMARY_WIDTH + 2], smart[256];
	struct cache_device *devices;
	size_t ndevices;
	time_t at;
};

struct collector {
	struct snapshot data;
	const char *nvme;
	double previous, next_health, next_capacity, next_smart;
};

struct view {
	int width, height, delay;
	bool color, once, paused, rebuild;
	char system[64];
};

// Each sample can add four UTF-8 bytes beyond its two columns and a
// five-byte intensity change. Leave space for the row color and reset.
struct screen {
	char lines[SCREEN_ROWS][MAX_WIDTH + 9 * HISTORY + 16];
	int count;
};

double monotime(void);
bool interrupted(void);
char *command_status(char *const argv[], int *);
static inline char *command(char *const argv[]) {
	return command_status(argv, NULL);
}
#define PROBE(...) (char *[]){"/usr/bin/timeout", "-s", "KILL", "4", __VA_ARGS__, NULL}
bool number(const char *, uint64_t *);
bool device_unit(const char *, const char *);
bool sample_smart(struct collector *);
const char *sample(struct collector *);
void sample_optional(struct collector *);
bool print_report(FILE *, const struct screen *, const struct snapshot *);
void render(struct screen *, const struct view *, const struct snapshot *);

#endif
