// SPDX-License-Identifier: BSD-2-Clause
package main

import (
	"fmt"
	"math"
	"slices"
	"strings"
)

type view struct {
	width, height, delay         int
	system                       string
	color, once, paused, rebuild bool
}

func bytesText(n float64) string {
	if n < 1024 {
		return fmt.Sprintf("%.0f B", n)
	}
	for _, unit := range []string{"KiB", "MiB", "GiB", "TiB", "PiB", "EiB"} {
		n /= 1024
		if n < 1024 {
			return fmt.Sprintf("%.2f %s", n, unit)
		}
	}
	return "-"
}

func (c counters) bytes(key string) string {
	if n, ok := c[key]; ok {
		return bytesText(float64(n))
	}
	return "-"
}

func (c counters) count(key string) string {
	value, ok := c[key]
	if !ok {
		return "-"
	}
	if value < 1000 {
		return fmt.Sprint(value)
	}
	n := float64(value)
	for _, unit := range "kMGTPE" {
		n /= 1000
		if n < 1000 {
			return fmt.Sprintf("%.2f%c", n, unit)
		}
	}
	return "-"
}

func (c counters) hits(prefix string) string {
	h, ok1 := c[prefix+"hits"]
	m, ok2 := c[prefix+"misses"]
	if !ok1 || !ok2 || (h == 0 && m == 0) {
		return "-"
	}
	return fmt.Sprintf("%.2f%%", 100*float64(h)/(float64(h)+float64(m)))
}

func (c counters) ratio(a, b string) string {
	n, ok := c[a]
	if !ok || c[b] == 0 {
		return "-"
	}
	return fmt.Sprintf("%.2fx", float64(n)/float64(c[b]))
}

func meter(width int, used, total uint64) string {
	if total == 0 {
		return "Capacity unavailable"
	}
	fraction := float64(used) / float64(total)
	length := width - 10
	fill := min(length, int(fraction*float64(length)+0.5))
	return fmt.Sprintf("[%s%s] %6.1f%%", strings.Repeat("#", fill), strings.Repeat(".", length-fill), 100*fraction)
}

func rateText(n float64) string {
	if n > 0 && n < 1 {
		return "<1 B/s"
	}
	return bytesText(n) + "/s"
}

const ioLabelWidth = 7

// The peak covers the full history even when only its newest bars fit.
func ioGraph(name string, points []float64, width, field, height int, color string) []string {
	barWidth := width - 2*field - ioLabelWidth
	now, peak := "-", "-"
	bars := make([]strings.Builder, height)
	if len(points) != 0 {
		high := slices.Max(points)
		now, peak = rateText(points[len(points)-1]), rateText(high)
		levels := []rune(" ▁▂▃▄▅▆▇█")
		for _, n := range points[max(0, len(points)-barWidth):] {
			// Stack eighths of a character from the bottom row up.
			units := 0
			if n > 0 {
				units = int(math.Ceil(n / high * float64(8*height)))
			}
			for r := height - 1; r >= 0; r-- {
				bars[r].WriteRune(levels[min(8, units)])
				units = max(0, units-8)
			}
		}
	}

	rows := make([]string, height)
	for r := range bars {
		label, current, high := "", "", ""
		if r == height/2 {
			label, current, high = name, now, peak
		}
		// Pad single-cell glyphs before adding ANSI sequences.
		row := fmt.Sprintf("%-*s%-*s%*s%*s", ioLabelWidth, label, barWidth, bars[r].String(), field, current, field, high)
		if color != "" {
			row = color + row + "\033[0m"
		}
		rows[r] = row
	}
	return rows
}

func (v view) ioRows(s snapshot, width, available int) []string {
	// Leave space for all samples when possible, and at least one space
	// before each rate even at 1023.99 MiB/s.
	field := min(20, max(14, (width-ioLabelWidth-historyLimit)/2))
	title := fmt.Sprintf("L2ARC I/O   %ds intervals", v.delay)
	if len(title) > width-2*field {
		title = fmt.Sprintf("L2ARC  %ds", v.delay)
	}
	var readColor, writeColor string
	if v.color {
		readColor, writeColor = "\033[36m", "\033[33m"
	}
	// Reserve the column heading and give both graphs the same height.
	height := min(3, max(1, (available-1)/2))
	rows := []string{fmt.Sprintf("%-*s%*s%*s", width-2*field, title, field, "Current", field, "Peak")}
	rows = append(rows, ioGraph("Read", s.reads, width, field, height, readColor)...)
	if height > 1 && available >= 2*height+2 {
		rows = append(rows, "")
	}
	return append(rows, ioGraph("Write", s.writes, width, field, height, writeColor)...)
}

func pair(width int, label, value string) string {
	return label + strings.Repeat(" ", max(1, width-len(label)-len(value))) + value
}

func (v view) panels(s snapshot, width int) []string {
	c := s.stats
	wide := width >= 76
	w := width
	if wide {
		w = (width - 4) / 2
	}
	capacity := "-"
	if s.capacity > 0 {
		capacity = bytesText(float64(s.capacity))
	}
	rows := [][2]string{
		{"ARC / RAM", "L2ARC / SSD"},
		{meter(w, c["size"], c["c"]), meter(w, c["l2_asize"], s.capacity)},
		{pair(w, "Size", c.bytes("size")), pair(w, "Size", c.bytes("l2_asize"))},
		{pair(w, "Target", c.bytes("c")), pair(w, "Capacity", capacity)},
		{pair(w, "Hit rate", c.hits("")), pair(w, "Hit rate", c.hits("l2_"))},
		{pair(w, "Hits / misses", c.count("hits")+" / "+c.count("misses")), pair(w, "Hits / misses", c.count("l2_hits")+" / "+c.count("l2_misses"))},
		{pair(w, "Compression", c.ratio("uncompressed_size", "compressed_size")), pair(w, "Compression", c.ratio("l2_size", "l2_asize"))},
		{pair(w, "Logical size", c.bytes("uncompressed_size")), pair(w, "Logical size", c.bytes("l2_size"))},
		{pair(w, "Demand data hits", c.hits("demand_data_")), pair(w, "L2-only headers", c.bytes("l2_hdr_size"))},
	}
	var left, right []string
	for i, row := range rows {
		a, b := row[0], row[1]
		if wide {
			a = fmt.Sprintf("%-*s", w, a)
		}
		if v.color && (i == 0 || i == 1 || i == 4) {
			a = "\033[1;32m" + a + "\033[0m"
			b = "\033[1;36m" + b + "\033[0m"
		}
		if wide {
			left = append(left, a+"    "+b)
		} else if v.height >= 31 || i < 5 || i == 8 {
			left = append(left, a)
			right = append(right, b)
		}
	}
	if !wide {
		left = append(left, right...)
	}
	return left
}

func (v view) render(s snapshot) string {
	w := min(v.width, 104)
	if w < 40 {
		return "Widen terminal or use -1"
	}
	title := v.system
	if v.paused {
		title = "PAUSED"
	}
	pools := s.pools
	if len(pools) > w {
		pools = pools[:w-3] + "..."
	}
	rule := strings.Repeat("-", w)
	lines := []string{pair(w, "zatop  "+s.at.Format("15:04:05"), title), pools, rule}
	lines = append(lines, v.panels(s, w)...)
	lines = append(lines, rule)
	c := s.stats
	if v.rebuild {
		lines = append(lines, "Persistent L2ARC / rebuild counters",
			pair(w, "Restored", c.bytes("l2_rebuild_asize")),
			pair(w, "Buffers", c.count("l2_rebuild_bufs")),
			pair(w, "Low memory aborts", c.count("l2_rebuild_lowmem")),
			pair(w, "I/O errors", c.count("l2_rebuild_io_errors")),
			pair(w, "Log checksum errors", c.count("l2_rebuild_cksum_lb_errors")))
	} else {
		var smart []string
		text := s.smart
		for len(text) > w {
			split := strings.LastIndexByte(text[:w], ' ')
			if split <= 0 {
				split = w
			}
			smart = append(smart, text[:split])
			text = strings.TrimSpace(text[split:])
		}
		if text != "" {
			smart = append(smart, text)
		}
		if v.once {
			lines = append(lines, "L2ARC I/O totals", pair(w, "Read", c.bytes("l2_read_bytes")), pair(w, "Write", c.bytes("l2_write_bytes")))
		} else {
			available := v.height - len(lines) - len(smart) - 2 // footer and rule
			lines = append(lines, v.ioRows(s, w, available)...)
		}
		lines = append(lines, smart...)
	}
	if v.once {
		return strings.Join(lines, "\n")
	}
	action, mode := "pause", "rebuild stats"
	if v.paused {
		action = "resume"
	}
	if v.rebuild {
		mode = "I/O"
	}
	key := func(name string) string {
		if v.color {
			return "\033[1m" + name + "\033[0m"
		}
		return name
	}
	lines = append(lines, rule, key("Space")+" "+action+"   "+key("R")+" "+mode+"   "+key("Q")+" quit")
	if len(lines) > v.height {
		return "Resize terminal or use -1"
	}
	return strings.Join(lines, "\033[K\r\n")
}
