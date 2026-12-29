// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int clamp(int n, int low, int high) {
	return n < low ? low : n > high ? high : n;
}

// Return formatted fields by value so a row can use several at once.
struct text { char str[SUMMARY_WIDTH + 1]; };

static struct text __attribute__((format(printf, 1, 2)))
format(const char *fmt, ...) {
	struct text t;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(t.str, sizeof(t.str), fmt, ap);
	va_end(ap);
	return t;
}

static void __attribute__((format(printf, 2, 3)))
row(struct screen *out, const char *fmt, ...) {
	if (out->count >= (int)(sizeof(out->lines) / sizeof(out->lines[0])))
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(out->lines[out->count++], sizeof(out->lines[0]), fmt, ap);
	va_end(ap);
}

static struct text scaled(double n, int base, const char *const units[]) {
	int i = 0;
	while (n >= base && units[i]) {
		n /= base;
		i++;
	}
	return units[i] ? format("%.*f%s", i ? 2 : 0, n, units[i]) : format("-");
}

static struct text bytes(double n) {
	static const char *const units[] = {" B", " KiB", " MiB", " GiB", " TiB", " PiB", " EiB", NULL};
	return scaled(n, 1024, units);
}

static struct text size_text(struct counter c) {
	return c.known ? bytes(c.value) : format("-");
}

static struct text count(struct counter c) {
	static const char *const units[] = {"", "k", "M", "G", "T", "P", "E", NULL};
	return c.known ? scaled(c.value, 1000, units) : format("-");
}

static struct text hits(struct counter h, struct counter m) {
	if (!h.known || !m.known || (!h.value && !m.value))
		return format("-");
	return format("%.2f%%", 100.0 * h.value / ((double)h.value + m.value));
}

static struct text ratio(struct counter a, struct counter b) {
	if (!a.known || !b.known || !b.value)
		return format("-");
	return format("%.2fx", (double)a.value / b.value);
}

static struct text pair(int width, const char *label, struct text value) {
	return format("%s%*s", label, width - (int)strlen(label), value.str);
}

static struct text hit_rate(int width, const struct snapshot *s, bool once, enum field h, enum field m) {
	struct text total = hits(s->stats[h], s->stats[m]);
	if (once)
		return pair(width, "Hit rate", total);
	struct text now = hits(s->interval[h], s->interval[m]);
	return pair(width, "Hit rate", format("Now %7s  Total %7s", now.str, total.str));
}

static struct text meter(int width, struct counter used, uint64_t total) {
	if (!used.known)
		return format("-");
	if (!total)
		return format("Capacity unavailable");
	double fraction = (double)used.value / total;
	struct text percent = format("%6.1f%%", 100 * fraction);
	int length = width - 3 - (int)strlen(percent.str);
	if (length < 1)
		return percent;
	int fill = fraction >= 1 ? length : (int)(fraction * length + 0.5);
	char bar[SUMMARY_WIDTH];
	memset(bar, '#', fill);
	memset(bar + fill, '.', length - fill);
	return format("[%.*s] %s", length, bar, percent.str);
}

static void panels(struct screen *out, const struct view *v, const struct snapshot *s, int width) {
	const struct counter *c = s->stats;
	bool wide = width >= 76;
	int w = wide ? (width - 4) / 2 : width;
	struct text panel[][2] = {
		{pair(w, "ARC / RAM", format("Free RAM %s", size_text(c[FREE_RAM]).str)), format("L2ARC / SSD")},
		{meter(w, c[SIZE], c[TARGET].value), meter(w, c[L2_ASIZE], s->capacity)},
		{pair(w, "Size", size_text(c[SIZE])), pair(w, "Size", size_text(c[L2_ASIZE]))},
		{pair(w, "Target", size_text(c[TARGET])),
		    pair(w, "Capacity", s->capacity ? bytes(s->capacity) : format("-"))},
		{hit_rate(w, s, v->once, HITS, MISSES), hit_rate(w, s, v->once, L2_HITS, L2_MISSES)},
		{pair(w, "Hits / misses", format("%s / %s", count(c[HITS]).str, count(c[MISSES]).str)),
		    pair(w, "Hits / misses", format("%s / %s", count(c[L2_HITS]).str, count(c[L2_MISSES]).str))},
		{pair(w, "Compression", ratio(c[UNCOMPRESSED], c[COMPRESSED])),
		    pair(w, "Compression", ratio(c[L2_SIZE], c[L2_ASIZE]))},
		{pair(w, "Logical size", size_text(c[UNCOMPRESSED])),
		    pair(w, "Logical size", size_text(c[L2_SIZE]))},
		{pair(w, "Demand data hits", hits(c[DEMAND_HITS], c[DEMAND_MISSES])),
		    pair(w, "L2-only headers", size_text(c[L2_HEADERS]))}
	};
	for (int side = 0; side < (wide ? 1 : 2); side++) {
		for (size_t i = 0; i < sizeof(panel) / sizeof(panel[0]); i++) {
			bool color = v->color && (i == 0 || i == 1 || i == 4);
			const char *green = color ? "\033[1;32m" : "";
			const char *cyan = color ? "\033[1;36m" : "";
			const char *end = color ? "\033[0m" : "";
			if (wide)
				row(out, "%s%-*s%s    %s%s%s", green, w, panel[i][0].str,
				    end, cyan, panel[i][1].str, end);
			else if (v->height >= 31 || i < 5 || i == 8)
				row(out, "%s%s%s", side ? cyan : green, panel[i][side].str, end);
		}
	}
}

static struct text rate_text(double n) {
	return n > 0 && n < 1 ? format("<1 B/s") : format("%s/s", bytes(n).str);
}

static void graph(struct screen *out, const struct graph *g, const char *name,
    int bars, int step, int padding, int height, const char *color) {
	static const char *const levels[] = {" ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
	int visible = g->count < bars ? g->count : bars;
	// Leave missing intervals blank on the left if only one counter reset.
	int label = GRAPH_LABEL + step * (bars - visible);
	double peak = 0;
	// The scale includes older samples hidden by a narrow terminal.
	for (int i = 0; i < g->count; i++)
		peak = fmax(peak, g->points[i]);

	struct text current = g->count ? rate_text(g->points[g->count - 1]) : format("-");
	struct text high = g->count ? rate_text(peak) : format("-");
	for (int r = 0; r < height; r++) {
		char chart[sizeof(out->lines[0])] = "", *p = chart;
		bool dim = false;
		for (int i = g->count - visible; i < g->count; i++) {
			// Reserve the lowest block for zero so every sample shares a baseline.
			int units = g->points[i] == 0 ? 1 :
			    clamp((int)ceil(g->points[i] / peak * 8 * height), 2, 8 * height);
			int level = clamp(units - 8 * (height - r - 1), 0, 8);
			bool idle = *color && r == height - 1 && g->points[i] == 0;
			if (idle != dim) {
				p = stpcpy(p, idle ? "\033[2m" : "\033[22m");
				dim = idle;
			}
			for (int j = 0; j < step; j++)
				p = stpcpy(p, levels[level]);
		}
		if (dim)
			strcpy(p, "\033[22m");
		bool middle = r == height / 2;
		row(out, "%s%-*s%s%*s%*s%*s%s", color, label, middle ? name : "",
		    chart, padding, "", RATE_WIDTH, middle ? current.str : "",
		    RATE_WIDTH, middle ? high.str : "", *color ? "\033[0m" : "");
	}
}

static void io_rows(struct screen *out, const struct view *v, const struct snapshot *s,
    int width, int available) {
	// Double bars only with room for at least 30 samples and both histories.
	int count = s->reads.count > s->writes.count ? s->reads.count : s->writes.count;
	int title_width = width - 2 * RATE_WIDTH;
	int columns = title_width - GRAPH_LABEL;
	int step = columns >= 60 && columns >= 2 * count ? 2 : 1;
	int bars = clamp(count, 0, columns / step);
	int padding = columns - step * bars;
	struct text title = format("L2ARC I/O   %ds intervals", v->delay);
	if ((int)strlen(title.str) > title_width)
		title = format("L2ARC  %ds", v->delay);
	row(out, "%-*s%*s%*s", title_width, title.str, RATE_WIDTH, "Current", RATE_WIDTH, "Peak");
	int height = clamp((available - 1) / 2, 1, 3);
	graph(out, &s->reads, "Read", bars, step, padding, height, v->color ? "\033[36m" : "");
	if (height > 1 && available >= 2 * height + 2)
		row(out, "%s", "");
	graph(out, &s->writes, "Write", bars, step, padding, height, v->color ? "\033[33m" : "");
}

// Wrap once so the graph can use the space left over by drive health.
static int wrap(struct text *rows, int limit, const char *p, int width) {
	int count = 0;
	while (*p) {
		if (count >= limit)
			return -1;
		int n = clamp(strlen(p), 0, width);
		while (n && p[n] && p[n] != ' ')
			n--;
		if (!n)
			n = width;
		rows[count++] = format("%.*s", n, p);
		p += n;
		p += strspn(p, " ");
	}
	return count;
}

// The text report has no terminal height limit.
bool print_report(FILE *fp, const struct screen *out, const struct snapshot *s) {
	for (int i = 0; i < out->count; i++)
		if (fprintf(fp, "%s\n", out->lines[i]) < 0)
			return false;
	for (size_t i = 0; i < s->ndevices; i++)
		if (fprintf(fp, "%s  %s\n", s->devices[i].name, s->devices[i].smart) < 0)
			return false;
	return fflush(fp) == 0;
}

static int device_rows(struct text *rows, const struct snapshot *s, int width, int space) {
	int count = 0;
	for (size_t i = 0; i < s->ndevices; i++) {
		const struct cache_device *d = &s->devices[i];
		char text[sizeof(d->name) + sizeof(d->smart) + 2];
		snprintf(text, sizeof(text), "%s  %s", d->name, d->smart);
		// Reserve one row for the hint while there are more drives.
		int limit = space - count - (i + 1 < s->ndevices);
		int n = wrap(rows + count, limit, text, width);
		if (n < 0) {
			rows[count] = format("Use -1 for all L2ARC drive health");
			return count + 1;
		}
		count += n;
	}
	return count;
}

void render(struct screen *out, const struct view *v, const struct snapshot *s) {
	out->count = 0;
	int w = v->width > SUMMARY_WIDTH ? SUMMARY_WIDTH : v->width;
	if (w < 40) {
		row(out, "Widen terminal or use -1");
		return;
	}
	int width = v->once || v->rebuild ? w : clamp(v->width, w, MAX_WIDTH);
	char rule[MAX_WIDTH + 1], clock[16];
	memset(rule, '-', width);
	rule[width] = '\0';
	strftime(clock, sizeof(clock), "%H:%M:%S", localtime(&s->at));
	row(out, "zatop  %s%*s", clock, w - 15, v->paused ? "PAUSED" : v->system);
	bool truncated = (int)strlen(s->pools) > w;
	row(out, "%.*s%s", truncated ? w - 3 : w, s->pools, truncated ? "..." : "");
	row(out, "%s", rule);
	panels(out, v, s, w);
	row(out, "%s", rule);
	const struct counter *c = s->stats;
	int height = clamp(v->height, 0, SCREEN_ROWS);
	// Leave three rows for I/O and one for keys. The separator is optional.
	int space = height - out->count - 4;
	if (v->rebuild) {
		row(out, "Persistent L2ARC / rebuild counters");
		row(out, "%s", pair(w, "Restored", size_text(c[RESTORED])).str);
		row(out, "%s", pair(w, "Buffers", count(c[BUFFERS])).str);
		row(out, "%s", pair(w, "Low memory aborts", count(c[LOWMEM])).str);
		row(out, "%s", pair(w, "I/O errors", count(c[IO_ERRORS])).str);
		row(out, "%s", pair(w, "Log checksum errors", count(c[CKSUM_ERRORS])).str);
	} else if (v->once) {
		row(out, "L2ARC I/O totals");
		row(out, "%s", pair(w, "Read", size_text(c[L2_READ])).str);
		row(out, "%s", pair(w, "Write", size_text(c[L2_WRITE])).str);
	}
	if (v->once || !v->rebuild) {
		struct text health[SCREEN_ROWS];
		int n = v->once || !s->ndevices ? wrap(health, SCREEN_ROWS, s->smart, w) :
		    device_rows(health, s, w, space);
		if (!v->once)
			io_rows(out, v, s, width, space + 2 - n);
		for (int i = 0; i < n; i++)
			row(out, "%s", health[i].str);
	}
	if (v->once)
		return;
	const char *bold = v->color ? "\033[1m" : "", *end = v->color ? "\033[0m" : "";
	if (out->count < height - 1)
		row(out, "%s", rule);
	row(out, "%sSpace%s %s   %sR%s %s   %sQ%s quit", bold, end,
	    v->paused ? "resume" : "pause", bold, end, v->rebuild ? "I/O" : "rebuild stats", bold, end);
	if (out->count > v->height) {
		out->count = 0;
		row(out, "Resize terminal or use -1");
	}
}
