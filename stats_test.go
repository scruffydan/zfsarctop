// SPDX-License-Identifier: BSD-2-Clause
package main

import (
	"errors"
	"os"
	"regexp"
	"strings"
	"testing"
	"time"
	"unicode/utf8"
)

func fixture(t *testing.T, name string) string {
	t.Helper()
	b, err := os.ReadFile("testdata/" + name)
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

func TestCapacity(t *testing.T) {
	table := fixture(t, "iostat")
	if n := cacheCapacity(table + table); n != 256<<30 {
		t.Fatalf("combined cache size %d", n)
	}
	if n := cacheCapacity(strings.ReplaceAll(table, "cache", "logs")); n != 0 {
		t.Errorf("counted log device: %d", n)
	}
	if n := cacheCapacity(strings.ReplaceAll(table, "gpt/fast    68719476736", "gpt/fast    -")); n != 0 {
		t.Errorf("unexpected capacity: %d", n)
	}
}

func TestSample(t *testing.T) {
	inputs := map[string]string{
		"kstat.zfs.misc.arcstats": fixture(t, "arcstats"),
		"iostat":                  fixture(t, "iostat"),
		"list":                    "tank\tONLINE\nother\tDEGRADED\n",
		"logpage":                 fixture(t, "smart"),
	}
	calls := map[string]int{}
	c := collector{nvme: "nvme0", run: func(name string, args ...string) (string, error) {
		key := args[0]
		calls[key]++
		text, ok := inputs[key]
		if !ok {
			return "", errors.New("unavailable")
		}
		return text, nil
	}}
	if err := c.sample(); err != nil {
		t.Fatal(err)
	}
	if len(c.reads) != 0 || len(c.writes) != 0 {
		t.Error("first sample produced a rate")
	}
	if c.capacity != 128<<30 || !strings.Contains(c.pools, "other DEGRADED") {
		t.Errorf("pool info %d %s", c.capacity, c.pools)
	}
	if !strings.Contains(c.smart, "31.9 C   Wear 2%   Spare 100%   Media errors 0") {
		t.Error(c.smart)
	}
	if err := c.sample(); err != nil {
		t.Fatal(err)
	}
	if calls["iostat"] != 1 || calls["logpage"] != 1 || len(c.reads) != 1 || c.reads[0] != 0 {
		t.Errorf("unexpected samples %v: %v", calls, c.reads)
	}
	delete(inputs, "logpage")
	c.nextSMART = time.Time{}
	if err := c.sample(); err != nil || !strings.Contains(c.smart, "unavailable") {
		t.Errorf("SMART permission failure: %q, %v", c.smart, err)
	}
	inputs["kstat.zfs.misc.arcstats"] = "unexpected output"
	if err := c.sample(); err == nil {
		t.Error("malformed counters accepted")
	}
	delete(inputs, "kstat.zfs.misc.arcstats")
	if err := c.sample(); err == nil {
		t.Error("sysctl failure ignored")
	}
}

func TestRates(t *testing.T) {
	a := counters{"bytes": 1024}
	b := counters{"bytes": 4096}
	points := rates(nil, a, b, "bytes", 1.5)
	if len(points) != 1 || points[0] != 2048 {
		t.Fatal(points)
	}
	for range 45 {
		points = rates(points, a, b, "bytes", 1.5)
	}
	if len(points) != 30 {
		t.Fatal(len(points))
	}
	for _, reset := range [][]float64{
		rates(points, b, a, "bytes", 1), rates(points, b, nil, "bytes", 1), rates(points, a, b, "bytes", 0),
	} {
		if len(reset) > 0 {
			t.Errorf("kept invalid history %v", reset)
		}
	}
}

func TestIOGraphs(t *testing.T) {
	v := view{delay: 2}
	s := snapshot{reads: []float64{0, 1, 1024, 512, 0.25}, writes: []float64{0, 0}}
	rows := v.ioRows(s, 80, 3)
	if !strings.Contains(rows[1], "▁█▄▁") || !strings.HasSuffix(rows[1], "1.00 KiB/s") || !strings.Contains(rows[1], "<1 B/s") {
		t.Errorf("low activity, peak or current rate lost: %q", rows[1])
	}
	if strings.Join(strings.Fields(rows[2]), " ") != "Write 0 B/s 0 B/s" {
		t.Errorf("idle row: %q", rows[2])
	}
	s.writes = []float64{1, 0, 0, 1, 0}
	if row := v.ioRows(s, 80, 3)[2]; !strings.Contains(row, "█  █ ") || !strings.Contains(row, "0 B/s") {
		t.Errorf("idle intervals should leave gaps: %q", row)
	}
	s.writes = nil
	if row := v.ioRows(s, 80, 3)[2]; strings.Join(strings.Fields(row), " ") != "Write - -" {
		t.Errorf("an absent rate should not look idle: %q", row)
	}
	// The highest read falls outside the visible bars but is still in history.
	s.reads = append([]float64{8192}, make([]float64, 29)...)
	s.writes = []float64{1, 2}
	rows = v.ioRows(s, 40, 3)
	if !strings.HasSuffix(rows[1], "8.00 KiB/s") || !strings.Contains(rows[2], "▄█") || !strings.HasSuffix(rows[2], "2 B/s") {
		t.Errorf("incorrect independent peaks: %q", rows)
	}
	s.reads = rates(s.reads, counters{"read": 0}, counters{"read": 1}, "read", 1)
	if row := v.ioRows(s, 40, 3)[1]; !strings.HasSuffix(row, "1 B/s") || !strings.Contains(row, "█") || strings.Count(row, "1 B/s") != 2 {
		t.Errorf("expired peak: %q", row)
	}
}

func TestTallIOGraphs(t *testing.T) {
	s := snapshot{reads: []float64{0, 1, 12, 24}, writes: []float64{0, 0}}
	rows := (view{delay: 2}).ioRows(s, 80, 8)
	for i, want := range []string{"   █", "  ▄█", " ▁██"} {
		if got := string([]rune(rows[i+1])[ioLabelWidth : ioLabelWidth+4]); got != want {
			t.Errorf("read bars on row %d = %q, want %q", i, got, want)
		}
	}
	if !strings.HasPrefix(rows[2], "Read") || rows[4] != "" || !strings.HasPrefix(rows[6], "Write") {
		t.Errorf("graph labels or spacing: %q", rows)
	}
	if got := strings.Join(strings.Fields(strings.Join(rows[5:], " ")), " "); got != "Write 0 B/s 0 B/s" {
		t.Errorf("idle graph: %q", got)
	}
}

func TestGraphHeight(t *testing.T) {
	s := snapshot{reads: []float64{1}, writes: []float64{1}}
	for _, tc := range []struct{ width, height, bars int }{
		{80, 18, 1}, {80, 20, 2}, {80, 22, 3}, {80, 24, 3}, {40, 24, 2},
	} {
		v := view{width: tc.width, height: tc.height}
		screen := v.render(s)
		if strings.Count(screen, "█") != 2*tc.bars || strings.Count(screen, "\n") >= tc.height {
			t.Errorf("unexpected graph height at %dx%d: %s", tc.width, tc.height, screen)
		}
	}
}

func TestFooterKeys(t *testing.T) {
	v := view{width: 40, height: 24, color: true}
	if !strings.HasSuffix(v.render(snapshot{}), "\033[1mSpace\033[0m pause   \033[1mR\033[0m rebuild stats   \033[1mQ\033[0m quit") {
		t.Error("only the shortcut keys should be bold")
	}
	v.paused, v.rebuild, v.color = true, true, false
	if !strings.HasSuffix(v.render(snapshot{}), "Space resume   R I/O   Q quit") {
		t.Error("expected plain shortcuts for the paused rebuild view with NO_COLOR")
	}
}

func TestIOColumns(t *testing.T) {
	ansi := regexp.MustCompile("\033\\[[0-9;]*m")
	points := make([]float64, 30)
	for i := range points {
		points[i] = 1023.99 * 1024 * 1024
	}
	s := snapshot{reads: points, writes: points}
	for w := 40; w <= 104; w++ {
		v := view{delay: 60}
		plain := v.ioRows(s, w, 3)
		v.color = true
		colored := v.ioRows(s, w, 3)
		for i, line := range plain {
			if utf8.RuneCountInString(line) != w || ansi.ReplaceAllString(colored[i], "") != line {
				t.Fatalf("column mismatch at width %d: %q", w, colored[i])
			}
		}
		if !strings.HasPrefix(colored[1], "\033[36m") || !strings.HasPrefix(colored[2], "\033[33m") {
			t.Fatal("missing read or write color")
		}
	}
}

func TestDisplay(t *testing.T) {
	c := parseARC(fixture(t, "arcstats"))
	s := snapshot{stats: c, capacity: 128 << 30, pools: "tank ONLINE", smart: "nvme0  " + smartSummary(fixture(t, "smart")), reads: []float64{1024 * 1024}}
	v := view{system: "FreeBSD 15.2", width: 80, height: 24, delay: 2}
	live := v.render(s)
	for _, value := range []string{"98.50%", "25.00%", "48.00 MiB", "75.0%", "50.0%", "1.00 MiB/s", "96.00 GiB", "1.50x"} {
		if !strings.Contains(live, value) {
			t.Errorf("missing %q in %s", value, live)
		}
	}
	v.once = true
	plain := v.render(s)
	if strings.Contains(plain, "\033") || strings.Contains(plain, "/s") || !strings.Contains(plain, "4.00 KiB") {
		t.Fatal(plain)
	}
	v.once = false
	for _, width := range []int{40, 60, 76, 80, 120} {
		v.width = width
		for _, rebuild := range []bool{false, true} {
			v.rebuild = rebuild
			screen := v.render(s)
			if !strings.Contains(screen, "L2-only headers") || (rebuild && !strings.Contains(screen, "40.00 GiB")) {
				t.Fatal(screen)
			}
			for _, line := range strings.Split(screen, "\033[K\r\n") {
				if utf8.RuneCountInString(line) > width {
					t.Errorf("overflow at %d: %q", width, line)
				}
			}
		}
	}
}

func TestUnknownCounters(t *testing.T) {
	c := counters{"hits": 0, "misses": 0}
	if c.hits("") != "-" || c.bytes("l2_hdr_size") != "-" || c.ratio("size", "c") != "-" {
		t.Error("missing data displayed as zero")
	}
	c["misses"] = 20
	if c.hits("") != "0.00%" {
		t.Error("measured zero unavailable")
	}
}
