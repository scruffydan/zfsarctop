// SPDX-License-Identifier: BSD-2-Clause
package main

import (
	"errors"
	"os"
	"strings"
	"testing"
	"time"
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
	if graph([]float64{0, 0}, 2) != ".." || graph([]float64{0, 1, 2}, 2) != "+@" {
		t.Fatal("bad scaling")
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
				if len(line) > width {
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
