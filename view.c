// SPDX-License-Identifier: BSD-2-Clause
#include "zatop.h"

#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int
clamp(int n, int low, int high)
{
	return n < low ? low : n > high ? high : n;
}

// Return formatted fields by value so a row can use several at once.
struct text { char str[128]; };

static struct text __attribute__((format(printf, 1, 2)))
format(const char *fmt, ...)
{
	struct text t;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(t.str, sizeof(t.str), fmt, ap);
	va_end(ap);
	return t;
}

static void __attribute__((format(printf, 2, 3)))
row(struct screen *out, const char *fmt, ...)
{
	if (out->count >= (int)(sizeof(out->lines) / sizeof(out->lines[0])))
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(out->lines[out->count++], sizeof(out->lines[0]), fmt, ap);
	va_end(ap);
}

static struct text
bytes(double n)
{
	const char *units[] = {"KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
	if (n < 1024)
		return format("%.0f B", n);
	for (int i = 0; i < 6; i++) {
		n /= 1024;
		if (n < 1024)
			return format("%.2f %s", n, units[i]);
	}
	return format("-");
}

static struct text
size_text(struct counter c)
{
	return c.known ? bytes(c.value) : format("-");
}

static struct text
count(struct counter c)
{
	if (!c.known)
		return format("-");
	if (c.value < 1000)
		return format("%" PRIu64, c.value);
	double n = c.value;
	for (const char *u = "kMGTPE"; *u; u++) {
		n /= 1000;
		if (n < 1000)
			return format("%.2f%c", n, *u);
	}
	return format("-");
}

static struct text
hits(struct counter h, struct counter m)
{
	if (!h.known || !m.known || (!h.value && !m.value))
		return format("-");
	return format("%.2f%%", 100.0 * h.value / ((double)h.value + m.value));
}

static struct text
ratio(struct counter a, struct counter b)
{
	if (!a.known || !b.known || !b.value)
		return format("-");
	return format("%.2fx", (double)a.value / b.value);
}

static struct text
pair(int width, const char *label, struct text value)
{
	int space = width - (int)strlen(label);
	return format("%s%*s", label, space, value.str);
}

static struct text
meter(int width, struct counter used, uint64_t total)
{
	if (!used.known)
		return format("-");
	if (!total)
		return format("Capacity unavailable");
	double fraction = (double)used.value / total;
	int length = width - 10;
	int fill = fraction >= 1 ? length : (int)(fraction * length + 0.5);
	char bar[MAX_WIDTH];
	memset(bar, '#', fill);
	memset(bar + fill, '.', length - fill);
	return format("[%.*s] %6.1f%%", length, bar, 100 * fraction);
}

static void
panels(struct screen *out, const struct view *v, const struct snapshot *s, int width)
{
	const struct counter *c = s->stats;
	bool wide = width >= 76;
	int w = wide ? (width - 4) / 2 : width;
	struct text panel[][2] = {
		{format("ARC / RAM"), format("L2ARC / SSD")},
		{meter(w, c[SIZE], c[TARGET].value),
		    meter(w, c[L2_ASIZE], s->capacity)},
		{pair(w, "Size", size_text(c[SIZE])), pair(w, "Size", size_text(c[L2_ASIZE]))},
		{pair(w, "Target", size_text(c[TARGET])),
		    pair(w, "Capacity", s->capacity ? bytes(s->capacity) : format("-"))},
		{pair(w, "Hit rate", hits(c[HITS], c[MISSES])),
		    pair(w, "Hit rate", hits(c[L2_HITS], c[L2_MISSES]))},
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

static struct text
rate_text(double n)
{
	return n > 0 && n < 1 ? format("<1 B/s") : format("%s/s", bytes(n).str);
}

enum { LABEL = 7 };

static void
graph(struct screen *out, const struct graph *g, const char *name,
    int width, int field, int height, const char *color)
{
	static const char *const levels[] = {" ", "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█"};
	int bars = width - 2 * field - LABEL;
	int first = g->count > bars ? g->count - bars : 0;
	double peak = 0;
	// The scale includes older samples hidden by a narrow terminal.
	for (int i = 0; i < g->count; i++)
		if (g->points[i] > peak)
			peak = g->points[i];

	for (int r = 0; r < height; r++) {
		char chart[3 * HISTORY + 1] = "";
		for (int i = first; i < g->count; i++) {
			int units = peak ? (int)ceil(g->points[i] / peak * 8 * height) : 0;
			int level = clamp(units - 8 * (height - r - 1), 0, 8);
			strcat(chart, levels[level]);
		}
		bool middle = r == height / 2;
		struct text current = format("-"), high = format("-");
		if (middle && g->count) {
			current = rate_text(g->points[g->count - 1]);
			high = rate_text(peak);
		}
		int padding = bars - (g->count - first);
		row(out, "%s%-*s%s%*s%*s%*s%s", color, LABEL, middle ? name : "",
		    chart, padding, "", field, middle ? current.str : "",
		    field, middle ? high.str : "", *color ? "\033[0m" : "");
	}
}

static void
io_rows(struct screen *out, const struct view *v, const struct snapshot *s,
    int width, int available)
{
	int field = clamp((width - LABEL - HISTORY) / 2, 14, 20);
	int title_width = width - 2 * field;
	struct text title = format("L2ARC I/O   %ds intervals", v->delay);
	if ((int)strlen(title.str) > title_width)
		title = format("L2ARC  %ds", v->delay);
	row(out, "%-*s%*s%*s", title_width, title.str, field, "Current", field, "Peak");
	int height = clamp((available - 1) / 2, 1, 3);
	graph(out, &s->reads, "Read", width, field, height, v->color ? "\033[36m" : "");
	if (height > 1 && available >= 2 * height + 2)
		row(out, "%s", "");
	graph(out, &s->writes, "Write", width, field, height, v->color ? "\033[33m" : "");
}

static int
smart_rows(struct screen *out, const char *p, int width)
{
	int count = 0;
	while ((int)strlen(p) > width) {
		int n = width;
		while (n && p[n] != ' ')
			n--;
		if (!n)
			n = width;
		if (out)
			row(out, "%.*s", n, p);
		count++;
		p += n;
		p += strspn(p, " ");
	}
	if (*p && out)
		row(out, "%s", p);
	return count + (*p != '\0');
}

void
render(struct screen *out, const struct view *v, const struct snapshot *s)
{
	out->count = 0;
	int w = v->width > MAX_WIDTH ? MAX_WIDTH : v->width;
	if (w < 40) {
		row(out, "Widen terminal or use -1");
		return;
	}
	char rule[MAX_WIDTH + 1], clock[16];
	memset(rule, '-', w);
	rule[w] = '\0';
	strftime(clock, sizeof(clock), "%H:%M:%S", localtime(&s->at));
	row(out, "zatop  %s%*s", clock, w - 15, v->paused ? "PAUSED" : v->system);
	if ((int)strlen(s->pools) > w)
		row(out, "%.*s...", w - 3, s->pools);
	else
		row(out, "%s", s->pools);
	row(out, "%s", rule);
	panels(out, v, s, w);
	row(out, "%s", rule);
	const struct counter *c = s->stats;
	if (v->rebuild) {
		row(out, "Persistent L2ARC / rebuild counters");
		row(out, "%s", pair(w, "Restored", size_text(c[RESTORED])).str);
		row(out, "%s", pair(w, "Buffers", count(c[BUFFERS])).str);
		row(out, "%s", pair(w, "Low memory aborts", count(c[LOWMEM])).str);
		row(out, "%s", pair(w, "I/O errors", count(c[IO_ERRORS])).str);
		row(out, "%s", pair(w, "Log checksum errors", count(c[CKSUM_ERRORS])).str);
	} else {
		if (v->once) {
			row(out, "L2ARC I/O totals");
			row(out, "%s", pair(w, "Read", size_text(c[L2_READ])).str);
			row(out, "%s", pair(w, "Write", size_text(c[L2_WRITE])).str);
		} else {
			int smart = smart_rows(NULL, s->smart, w);
			io_rows(out, v, s, w, v->height - out->count - smart - 2);
		}
		smart_rows(out, s->smart, w);
	}
	if (v->once)
		return;
	const char *bold = v->color ? "\033[1m" : "", *end = v->color ? "\033[0m" : "";
	row(out, "%s", rule);
	row(out, "%sSpace%s %s   %sR%s %s   %sQ%s quit", bold, end,
	    v->paused ? "resume" : "pause", bold, end, v->rebuild ? "I/O" : "rebuild stats", bold, end);
	if (out->count > v->height) {
		out->count = 0;
		row(out, "Resize terminal or use -1");
	}
}
