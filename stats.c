// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <ctype.h>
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

bool number(const char *str, uint64_t *out) {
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

// Reuse unchanged readings and invalidate them on a membership change.
static bool cache_device(struct collector *c, size_t i, const char *name) {
	struct snapshot *s = &c->data;
	if (!strncmp(name, "/dev/", 5))
		name += 5;
	if (!*name || strlen(name) >= sizeof(s->devices->name))
		name = "(unknown)";
	for (const unsigned char *p = (const unsigned char *)name; *p; p++)
		if (!isprint(*p)) {
			name = "(unknown)";
			break;
		}
	if (i >= s->ndevices) {
		struct cache_device *next = reallocarray(s->devices, i + 1, sizeof(*next));
		if (!next)
			return false;
		s->devices = next;
	} else if (!strcmp(s->devices[i].name, name))
		return true;
	s->devices[i] = (struct cache_device){0};
	strcpy(s->devices[i].name, name);
	c->next_smart = 0;
	return true;
}

// The six trailing columns of zpool iostat -pvP are fixed. Work backwards
// so a space in a device name cannot redirect a probe to a shorter name.
static char *pop_column(char *start, char **end) {
	char *p = *end;
	while (p > start && isblank((unsigned char)p[-1]))
		p--;
	*p = '\0';
	while (p > start && !isblank((unsigned char)p[-1]))
		p--;
	*end = p;
	return p;
}

static void cache_capacity(struct collector *c, char *text) {
	struct snapshot *s = &c->data;
	size_t count = 0;
	bool complete = text != NULL, valid = true, cache = false;
	uint64_t total = 0;
	char *line;
	while ((line = strsep(&text, "\n"))) {
		if (!*line)
			continue;
		if (!isblank((unsigned char)*line)) {
			// A pool named "cache" has numeric alloc/free columns.
			char *save, *name = strtok_r(line, " \t", &save);
			char *alloc = strtok_r(NULL, " \t", &save);
			char *avail = strtok_r(NULL, " \t", &save);
			cache = !strcmp(name, "cache") && alloc && !strcmp(alloc, "-") &&
			    avail && !strcmp(avail, "-");
			continue;
		}
		if (!cache)
			continue;
		line += strspn(line, " \t");
		if (!*line)
			continue;
		char *end = line + strlen(line);
		for (int i = 0; i < 4; i++)
			pop_column(line, &end);
		char *avail = pop_column(line, &end);
		char *alloc = pop_column(line, &end);
		while (end > line && isblank((unsigned char)end[-1]))
			end--;
		*end = '\0';
		if (!c->nvme && complete)
			complete = cache_device(c, count++, line);
		uint64_t used, free_space;
		if (!number(alloc, &used) || !number(avail, &free_space) ||
		    used > UINT64_MAX - free_space || total > UINT64_MAX - (used + free_space))
			valid = false;
		else
			total += used + free_space;
	}
	s->capacity = valid ? total : 0;
	if (c->nvme)
		return;
	strcpy(s->smart, complete ? "" : "L2ARC device list unavailable");
	if (!complete || !count) {
		free(s->devices);
		s->devices = NULL;
		count = 0;
	}
	if (count != s->ndevices)
		c->next_smart = 0;
	s->ndevices = count;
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

const char *sample(struct collector *c) {
	struct snapshot *s = &c->data;
	struct counter next[NFIELDS] = {0};
	char *raw = command(PROBE("/sbin/sysctl", "kstat.zfs.misc.arcstats"));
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
		double *due;
		int interval;
		void (*parse)(struct collector *, char *);
		char **argv;
	} probes[] = {
		{&c->next_health, 10, pool_health, PROBE("/sbin/zpool", "list", "-H", "-o", "name,health")},
		{&c->next_capacity, 10, cache_capacity, PROBE("/sbin/zpool", "iostat", "-pvP")},
	};
	for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
		double now = monotime();
		if (now < *probes[i].due)
			continue;
		char *raw = command(probes[i].argv);
		if (!raw && errno == EINTR)
			return;
		probes[i].parse(c, raw);
		free(raw);
		*probes[i].due = now + probes[i].interval;
	}
	double now = monotime();
	if (now >= c->next_smart && (c->nvme || c->data.ndevices) && sample_smart(c))
		c->next_smart = now + 60;
}
