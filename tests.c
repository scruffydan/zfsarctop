// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); exit(1); \
} } while (0)

static char *arc, *table, *smart;
static int health_calls, capacity_calls, smart_calls;
static bool cancel_capacity;

static double now = 100;

double
monotime(void)
{
	return now;
}

static char *
fixture(const char *path)
{
	FILE *fp = fopen(path, "r");
	CHECK(fp);
	char *data = NULL;
	size_t size = 0;
	CHECK(getdelim(&data, &size, '\0', fp) > 0);
	CHECK(fclose(fp) == 0);
	return data;
}

// Supply the same data to the collector without requiring a pool or privileges.
char *
command(char *const argv[], pid_t *pending)
{
	const char *text;
	CHECK((pending != NULL) == (strcmp(argv[5], "kstat.zfs.misc.arcstats") != 0));
	if (!strcmp(argv[5], "kstat.zfs.misc.arcstats")) {
		now += 1.5;
		text = arc;
	} else if (!strcmp(argv[5], "iostat")) {
		capacity_calls++;
		if (cancel_capacity) {
			errno = EINTR;
			return NULL;
		}
		text = table;
	} else if (!strcmp(argv[5], "list")) {
		health_calls++;
		text = "tank\tONLINE\nother\tDEGRADED\n";
	} else {
		CHECK(!strcmp(argv[5], "logpage") && !strcmp(argv[8], "nvme0"));
		smart_calls++;
		text = smart;
	}
	if (!text) {
		errno = EIO;
		return NULL;
	}
	return strdup(text);
}

static const char *
find(const struct screen *out, const char *text)
{
	for (int i = 0; i < out->count; i++)
		if (strstr(out->lines[i], text))
			return out->lines[i];
	return NULL;
}

static int
columns(const char *p)
{
	int n = 0;
	for (; *p; p++) {
		if (*p == '\033') {
			p = strchr(p, 'm');
			CHECK(p);
		} else if ((*p & 0xc0) != 0x80)
			n++;
	}
	return n;
}

static void
test_sample(void)
{
	struct collector c = {.nvme = "nvme0"};
	struct snapshot *s = &c.data;
	CHECK(!sample(&c));
	CHECK(s->reads.count == 0 && s->writes.count == 0);
	CHECK(s->capacity == (128ULL << 30));
	CHECK(!strcmp(s->pools, "tank ONLINE   other DEGRADED"));
	CHECK(!strcmp(s->smart, "nvme0  31.9 C   Wear 2%   Spare 100%   Media errors 0"));
	CHECK(!sample(&c));
	CHECK(capacity_calls == 1 && smart_calls == 1);
	CHECK(s->reads.count == 1 && s->reads.points[0] == 0);

	// Suspend between the two zpool commands, then resume immediately.
	now += 10;
	cancel_capacity = true;
	CHECK(!sample(&c) && s->capacity == (128ULL << 30));
	CHECK(health_calls == 2 && capacity_calls == 2 && smart_calls == 1);
	cancel_capacity = false;
	c.previous = 0;
	CHECK(!sample(&c));
	CHECK(health_calls == 2 && capacity_calls == 3 && smart_calls == 1);

	char *saved = table;
	table = "cache 10 20\n  disk 10 20\ncache - -\n  a 3 4\n"
	    "logs\n  b 5 6\nother\ncache - -\n  c 7 8\n";
	c.capacity.due = 0;
	CHECK(!sample(&c) && s->capacity == 22);
	table = "cache - -\n  a 3 4\n  b - 6\n";
	c.capacity.due = 0;
	CHECK(!sample(&c) && !s->capacity);
	table = "cache - -\n  a 18446744073709551615 1\n";
	c.capacity.due = 0;
	CHECK(!sample(&c) && !s->capacity);
	table = saved;

	saved = smart;
	smart = NULL;
	c.smart.due = 0;
	CHECK(!sample(&c) && strstr(s->smart, "unavailable"));
	smart = saved;
	saved = arc;
	arc = "unexpected output";
	CHECK(sample(&c));
	arc = "kstat.zfs.misc.arcstats.size: -1\nkstat.zfs.misc.arcstats.hits: 0\n"
	    "kstat.zfs.misc.arcstats.misses: 4\n";
	CHECK(sample(&c));
	arc = NULL;
	CHECK(sample(&c));
	arc = saved;
}

static void
test_rates(void)
{
	struct collector c = {0};
	struct snapshot *s = &c.data;
	CHECK(!sample(&c));
	s->stats[L2_READ].value -= 3072;
	CHECK(!sample(&c));
	CHECK(s->reads.count == 1 && s->reads.points[0] == 2048);
	for (int i = 0; i < HISTORY; i++)
		CHECK(!sample(&c));
	CHECK(s->reads.count == HISTORY && s->reads.points[0] == 0);
	s->stats[L2_READ].value++;
	s->stats[L2_WRITE].known = false;
	CHECK(!sample(&c) && !s->reads.count && !s->writes.count);
	CHECK(!sample(&c) && s->reads.count);
	c.previous = 0;
	CHECK(!sample(&c) && !s->reads.count && !s->writes.count);
}

static void
test_hit_rates(void)
{
	struct collector c = {0};
	struct snapshot *s = &c.data;
	struct view v = {.width = 76, .height = 18, .delay = 2};
	struct screen out;
	CHECK(!sample(&c));
	render(&out, &v, s);
	CHECK(find(&out, "Now       -  Total  98.50%") && find(&out, "Now       -  Total  25.00%"));

	// Different activity in each cache, with unchanged cumulative readings.
	s->stats[HITS].value -= 3;
	s->stats[MISSES].value--;
	s->stats[L2_HITS].value--;
	s->stats[L2_MISSES].value -= 4;
	CHECK(!sample(&c));
	render(&out, &v, s);
	CHECK(find(&out, "Now  75.00%  Total  98.50%") && find(&out, "Now  20.00%  Total  25.00%"));
	CHECK(!sample(&c));
	render(&out, &v, s);
	CHECK(find(&out, "Now       -  Total  98.50%") && find(&out, "Now       -  Total  25.00%"));

	// A reset or missing counter invalidates the pair even if the other grew.
	s->stats[HITS].value++;
	s->stats[MISSES].value--;
	s->stats[L2_HITS].value--;
	s->stats[L2_MISSES].known = false;
	CHECK(!sample(&c));
	render(&out, &v, s);
	CHECK(find(&out, "Now       -  Total  98.50%") && find(&out, "Now       -  Total  25.00%"));

	s->stats[HITS].value--;
	s->stats[L2_MISSES].value--;
	CHECK(!sample(&c));
	render(&out, &v, s);
	CHECK(find(&out, "Now 100.00%") && find(&out, "Now   0.00%"));
	c.previous = 0;
	s->stats[HITS].value--;
	CHECK(!sample(&c));
	render(&out, &v, s);
	CHECK(find(&out, "Now       -  Total  98.50%"));
}

static void
test_graphs(void)
{
	struct view v = {.delay = 2, .width = 80, .height = 18};
	struct snapshot s = {
		.reads = {{0, 1, 1024, 512, 0.25}, 5},
		.writes = {{1, 0, 0, 1, 0}, 5}
	};
	struct screen out;
	render(&out, &v, &s);
	const char *line = find(&out, "▁▂█▄▂");
	CHECK(line && strstr(line, "1.00 KiB/s") && strstr(line, "<1 B/s"));
	line = find(&out, "█▁▁█▁");
	CHECK(line && strstr(line, "0 B/s"));
	v.color = true;
	v.width = 94;
	render(&out, &v, &s);
	CHECK(find(&out, "█\033[2m▁▁\033[22m█\033[2m▁\033[22m"));
	v.width = 95;
	render(&out, &v, &s);
	CHECK(find(&out, "██\033[2m▁▁▁▁\033[22m██\033[2m▁▁\033[22m"));
	v.color = false;
	render(&out, &v, &s);
	CHECK(find(&out, "▁▁▂▂██▄▄▂▂") && !find(&out, "\033"));
	// At 104 columns the plot fits 34 double bars or 69 single bars.
	v.width = 104;
	s.reads.count = 34;
	render(&out, &v, &s);
	CHECK(find(&out, "██▁▁▁▁██▁▁"));
	s.reads.count = 35;
	render(&out, &v, &s);
	CHECK(find(&out, "█▁▁█▁"));
	s.reads = (struct graph){{1}, 69};
	render(&out, &v, &s);
	CHECK(find(&out, "Read   █"));
	s.reads.count++;
	render(&out, &v, &s);
	CHECK(find(&out, "Read   ▁"));
	v.width++;
	render(&out, &v, &s);
	CHECK(find(&out, "Read   █"));
	s.reads = (struct graph){{8192}, HISTORY};
	s.writes = (struct graph){{1, 2}, 2};
	v.width = 40;
	v.height = 21;
	render(&out, &v, &s);
	CHECK(find(&out, "8.00 KiB/s") && find(&out, "▄█") && find(&out, "2 B/s"));

	v.width = 80;
	v.height = 24;
	s.reads = (struct graph){{0, 1, 12, 24}, 4};
	s.writes = (struct graph){{0, 0}, 2};
	render(&out, &v, &s);
	int mid = 0;
	while (mid < out.count && strncmp(out.lines[mid], "Read", 4))
		mid++;
	CHECK(mid > 0 && mid + 5 < out.count);
	CHECK(strstr(out.lines[mid - 1], "   █") && strstr(out.lines[mid], "Read     ▄█"));
	CHECK(strstr(out.lines[mid + 1], "▁▂██") && !*out.lines[mid + 2]);
	CHECK(strstr(out.lines[mid + 4], "Write") && strstr(out.lines[mid + 4], "0 B/s"));
	// Two write samples after a reset align with the last two of four reads.
	CHECK(strstr(out.lines[mid + 5], "▁▁ ") == out.lines[mid + 5] + 9);

	s.reads = s.writes = (struct graph){{0, 1}, 2};
	const int sizes[][3] = {{80,18,1}, {80,20,2}, {80,22,3}, {80,24,3}, {40,24,2}};
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		v.width = sizes[i][0];
		v.height = sizes[i][1];
		render(&out, &v, &s);
		int bars = 0, baselines = 0;
		for (int j = 0; j < out.count; j++) {
			bars += strstr(out.lines[j], "█") != NULL;
			baselines += strstr(out.lines[j], "▁█") != NULL;
		}
		CHECK(baselines == 2);
		CHECK(bars == 2 * sizes[i][2] && out.count <= v.height);
	}

	// Alternating idle and active writes maximize intensity changes in a row.
	for (int i = 0; i < HISTORY; i++) {
		s.reads.points[i] = 1023.99 * 1024 * 1024;
		s.writes.points[i] = i % 2 ? 0 : s.reads.points[i];
	}
	s.reads.count = s.writes.count = HISTORY;
	v.delay = 60;
	for (v.width = 40; v.width <= MAX_WIDTH; v.width++) {
		v.height = v.width < 76 ? 21 : 18;
		for (int color = 0; color <= 1; color++) {
			v.color = color;
			render(&out, &v, &s);
			CHECK(find(&out, "Current") && find(&out, "1023.99 MiB/s"));
			CHECK(!!find(&out, "\033[36m") == color && !!find(&out, "\033[33m") == color);
			for (int i = 0; i < out.count; i++) {
				CHECK(columns(out.lines[i]) <= v.width);
				if (strstr(out.lines[i], "█") || strstr(out.lines[i], "Current"))
					CHECK(columns(out.lines[i]) == v.width);
			}
		}
	}
}

static void
test_display(void)
{
	struct view v = {.delay = 2, .width = 80, .height = 24, .system = "FreeBSD 15.2"};
	struct collector c = {.nvme = "nvme0"};
	struct snapshot *s = &c.data;
	struct screen out;
	CHECK(!sample(&c));
	s->reads = (struct graph){{1024 * 1024}, 1};
	render(&out, &v, s);
	const char *values[] = {"98.50%", "25.00%", "48.00 MiB", "75.0%", "50.0%",
	    "1.00 MiB/s", "96.00 GiB", "1.50x", "31.9 C"};
	for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++)
		CHECK(find(&out, values[i]));
	const char *line = find(&out, "Write");
	CHECK(line && strchr(line, '-') && !strstr(line, "0 B/s"));
	v.once = true;
	render(&out, &v, s);
	CHECK(!find(&out, "\033") && !find(&out, "/s") && find(&out, "4.00 KiB"));
	CHECK(!find(&out, "Now") && find(&out, "98.50%") && find(&out, "25.00%"));
	v.rebuild = true;
	render(&out, &v, s);
	CHECK(find(&out, "40.00 GiB") && find(&out, "31.9 C") && !find(&out, "I/O totals"));
	v.once = false;
	for (v.width = 40; v.width <= MAX_WIDTH + 1; v.width++) {
		for (int rebuild = 0; rebuild <= 1; rebuild++) {
			v.rebuild = rebuild;
			render(&out, &v, s);
			CHECK(find(&out, "L2-only headers"));
			CHECK(find(&out, "Now") && find(&out, "Total  25.00%"));
			CHECK(rebuild ? find(&out, "40.00 GiB") : find(&out, "31.9 C"));
			if (v.width >= MAX_WIDTH) {
				const char *rate = find(&out, "Hit rate");
				const char *detail = find(&out, rebuild ? "Restored" : "Current");
				CHECK(rate && columns(rate) == SUMMARY_WIDTH);
				CHECK(detail && columns(detail) == (rebuild ? SUMMARY_WIDTH : MAX_WIDTH));
			}
			for (int i = 0; i < out.count; i++)
				CHECK(columns(out.lines[i]) <= v.width);
		}
	}
	v.rebuild = false;
	v.color = true;
	render(&out, &v, s);
	CHECK(find(&out, "\033[1mSpace\033[0m pause   \033[1mR\033[0m rebuild stats   \033[1mQ\033[0m quit"));
	v.color = false;
	v.paused = v.rebuild = true;
	render(&out, &v, s);
	CHECK(find(&out, "Space resume   R I/O   Q quit"));
	s->stats[HITS].value = s->stats[MISSES].value = 0;
	s->stats[L2_HEADERS].known = false;
	render(&out, &v, s);
	const char *rate = find(&out, "Hit rate"), *headers = find(&out, "L2-only headers");
	CHECK(rate && strstr(rate, "Total       -") && headers && headers[strlen(headers) - 1] == '-');
	s->stats[MISSES].value = 20;
	s->stats[L2_ASIZE] = (struct counter){0};
	render(&out, &v, s);
	CHECK(find(&out, " 0.00%"));
	const char *bar = find(&out, "75.0%");
	CHECK(bar && bar[strlen(bar) - 1] == '-');
	s->stats[L2_ASIZE].known = true;
	render(&out, &v, s);
	bar = find(&out, "75.0%");
	CHECK(bar && strstr(bar, " 0.0%"));

	// A target reduction can temporarily leave the ARC far above target.
	v.width = 76;
	s->stats[TARGET].value = 64ULL << 20;
	render(&out, &v, s);
	bar = find(&out, "19200.0%");
	CHECK(bar && columns(bar) == v.width);
}

int
main(void)
{
	arc = fixture("testdata/arcstats");
	table = fixture("testdata/iostat");
	smart = fixture("testdata/smart");
	test_sample();
	test_rates();
	test_hit_rates();
	test_graphs();
	test_display();
	free(arc);
	free(table);
	free(smart);
	puts("zatop tests passed");
	return 0;
}
