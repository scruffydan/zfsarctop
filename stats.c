// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const names[NFIELDS] = {
	[SIZE] = "size", [TARGET] = "c", [HITS] = "hits", [MISSES] = "misses",
	[COMPRESSED] = "compressed_size", [UNCOMPRESSED] = "uncompressed_size",
	[DEMAND_HITS] = "demand_data_hits", [DEMAND_MISSES] = "demand_data_misses",
	[L2_SIZE] = "l2_size", [L2_ASIZE] = "l2_asize", [L2_HEADERS] = "l2_hdr_size",
	[L2_HITS] = "l2_hits", [L2_MISSES] = "l2_misses",
	[L2_READ] = "l2_read_bytes", [L2_WRITE] = "l2_write_bytes",
	[RESTORED] = "l2_rebuild_asize", [BUFFERS] = "l2_rebuild_bufs",
	[LOWMEM] = "l2_rebuild_lowmem", [IO_ERRORS] = "l2_rebuild_io_errors",
	[CKSUM_ERRORS] = "l2_rebuild_cksum_lb_errors"
};

static bool number(const char *str, uint64_t *out) {
	if (!str || *str < '0' || *str > '9')
		return false;
	char *end;
	errno = 0;
	unsigned long long n = strtoull(str, &end, 10);
	if (errno || end[strspn(end, " \t\r")] != '\0' || n > UINT64_MAX)
		return false;
	*out = n;
	return true;
}

static const char *parse_arc(char *text, struct counter *stats) {
	const char prefix[] = "kstat.zfs.misc.arcstats.";
	char *line;
	while ((line = strsep(&text, "\n"))) {
		if (strncmp(line, prefix, sizeof(prefix) - 1))
			continue;
		line += sizeof(prefix) - 1;
		char *key = strsep(&line, ":");
		if (!line)
			continue;
		line += strspn(line, " \t");
		for (int i = 0; i < NFIELDS; i++)
			if (!strcmp(key, names[i])) {
				stats[i].known = number(line, &stats[i].value);
				break;
			}
	}
	return !stats[SIZE].known ? "missing ARC counter size" :
	    !stats[HITS].known ? "missing ARC counter hits" :
	    !stats[MISSES].known ? "missing ARC counter misses" : NULL;
}

// Count only indented devices under cache headings across all pools.
static void cache_capacity(struct collector *c, char *text) {
	c->data.capacity = 0;
	uint64_t total = 0;
	bool cache = false;
	char *line;
	while ((line = strsep(&text, "\n"))) {
		bool indented = *line == ' ' || *line == '\t';
		char *save, *name = strtok_r(line, " \t", &save);
		if (!name)
			continue;
		if (!indented) {
			// A pool named "cache" has numeric alloc/free columns.
			char *alloc = strtok_r(NULL, " \t", &save);
			char *free_space = strtok_r(NULL, " \t", &save);
			cache = !strcmp(name, "cache") && alloc && !strcmp(alloc, "-") &&
			    free_space && !strcmp(free_space, "-");
			continue;
		}
		if (!cache)
			continue;
		uint64_t used, avail;
		if (!number(strtok_r(NULL, " \t", &save), &used) ||
		    !number(strtok_r(NULL, " \t", &save), &avail) ||
		    used > UINT64_MAX - avail || total > UINT64_MAX - (used + avail))
			return;
		total += used + avail;
	}
	c->data.capacity = total;
}

static void pool_health(struct collector *c, char *text) {
	struct snapshot *s = &c->data;
	size_t len = 0;
	char *line;
	while ((line = strsep(&text, "\n"))) {
		char *save, *name = strtok_r(line, " \t", &save);
		char *health = strtok_r(NULL, " \t", &save);
		if (!name || !health || strtok_r(NULL, " \t", &save))
			continue;
		int n = snprintf(s->pools + len, sizeof(s->pools) - len, "%s%s %s",
		    len ? "   " : "", name, health);
		if (n < 0 || (size_t)n >= sizeof(s->pools) - len)
			return;
		len += n;
	}
	if (!len)
		strcpy(s->pools, "Pool status unavailable");
}

static void smart_summary(struct collector *c, char *text) {
	struct snapshot *s = &c->data;
	if (!text && errno == ETIMEDOUT) {
		snprintf(s->smart, sizeof(s->smart), "%s  SMART probe timed out", c->nvme);
		return;
	}
	char temp[32] = "-";
	char *wear = NULL, *spare = NULL, *errors = NULL, *line;
	while ((line = strsep(&text, "\n"))) {
		// Indented critical warning flags are not measurements.
		char *key = strsep(&line, ":");
		if (!line)
			continue;
		line += strspn(line, " \t");
		if (strcmp(key, "Temperature") == 0) {
			double celsius;
			if (sscanf(line, "%*f K, %lf C", &celsius) == 1)
				snprintf(temp, sizeof(temp), "%.1f C", celsius);
			continue;
		}
		line[strcspn(line, " \t\r")] = '\0';
		if (strcmp(key, "Percentage used") == 0)
			wear = line;
		else if (strcmp(key, "Available spare") == 0)
			spare = line;
		else if (strcmp(key, "Media errors") == 0)
			errors = line;
	}
	if (!strcmp(temp, "-") && !wear && !errors)
		snprintf(s->smart, sizeof(s->smart),
		    "%s  SMART unavailable (check device and permissions)", c->nvme);
	else
		snprintf(s->smart, sizeof(s->smart), "%s  %s   Wear %s%s   Spare %s%s   Media errors %s",
		    c->nvme, temp, wear ? wear : "-", wear ? "%" : "",
		    spare ? spare : "-", spare ? "%" : "", errors ? errors : "-");
}

static void rate(struct graph *g, struct counter delta, double seconds) {
	if (!delta.known) {
		g->count = 0;
		return;
	}
	if (g->count == HISTORY) {
		g->count--;
		memmove(g->points, g->points + 1, g->count * sizeof(double));
	}
	g->points[g->count++] = delta.value / seconds;
}

// Limit each probe independently, without shell expansion.
#define PROBE(...) (char *[]){"/usr/bin/timeout", "-s", "KILL", "4", __VA_ARGS__, NULL}

const char *sample(struct collector *c) {
	struct snapshot *s = &c->data;
	struct counter next[NFIELDS] = {0};
	char *raw = command(PROBE("/sbin/sysctl", "kstat.zfs.misc.arcstats"), NULL);
	if (!raw) {
		switch (errno) {
		case EINTR: return "reading ARC counters interrupted";
		case ETIMEDOUT: return "reading ARC counters timed out";
		case ENOENT: return "cannot find /usr/bin/timeout or /sbin/sysctl";
		case EACCES: return "cannot execute /usr/bin/timeout or /sbin/sysctl";
		case EAGAIN: case ENOMEM: case EMFILE: case ENFILE:
			return "insufficient resources to read ARC counters";
		default: return "cannot read ARC counters (is ZFS loaded?)";
		}
	}
	const char *error = parse_arc(raw, next);
	free(raw);
	if (error)
		return error;

	double now = monotime();
	double elapsed = c->previous ? now - c->previous : 0;
	for (int i = 0; i < NFIELDS; i++) {
		struct counter old = s->stats[i];
		bool valid = elapsed > 0 && old.known && next[i].known && next[i].value >= old.value;
		s->interval[i] = (struct counter){valid ? next[i].value - old.value : 0, valid};
		s->stats[i] = next[i];
	}
	rate(&s->reads, s->interval[L2_READ], elapsed);
	rate(&s->writes, s->interval[L2_WRITE], elapsed);
	c->previous = now;
	s->at = time(NULL);
	sample_optional(c);
	return NULL;
}

void sample_optional(struct collector *c) {
	// Interrupted probes keep their last reading and stay due for retry.
	const struct {
		struct probe *state;
		int interval;
		void (*parse)(struct collector *, char *);
		char **argv;
	} probes[] = {
		{&c->health, 10, pool_health, PROBE("/sbin/zpool", "list", "-H", "-o", "name,health")},
		{&c->capacity, 10, cache_capacity, PROBE("/sbin/zpool", "iostat", "-pv")},
		{&c->smart, 60, smart_summary, c->nvme ?
		    PROBE("/sbin/nvmecontrol", "logpage", "-p", "2", (char *)c->nvme) : NULL}
	};
	for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
		struct probe *state = probes[i].state;
		double now = monotime();
		if (!probes[i].argv || now < state->due)
			continue;
		char *raw = command(probes[i].argv, &state->pending);
		if (!raw && errno == EINTR)
			break;
		probes[i].parse(c, raw);
		free(raw);
		state->due = now + probes[i].interval;
	}
}
