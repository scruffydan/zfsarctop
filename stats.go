// SPDX-License-Identifier: BSD-2-Clause
package main

import (
	"context"
	"fmt"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"time"
)

type counters map[string]uint64

func parseARC(text string) counters {
	c := make(counters)
	for _, line := range strings.Split(text, "\n") {
		key, val, ok := strings.Cut(line, ":")
		if !ok || !strings.HasPrefix(key, "kstat.zfs.misc.arcstats.") {
			continue
		}
		n, err := strconv.ParseUint(strings.TrimSpace(val), 10, 64)
		if err == nil {
			c[strings.TrimPrefix(key, "kstat.zfs.misc.arcstats.")] = n
		}
	}
	return c
}

// ARC counters are host-wide. Count only devices beneath cache headings,
// across every pool. The first iostat report's bandwidth isn't a live rate.
func cacheCapacity(table string) uint64 {
	var total uint64
	inCache := false
	for _, line := range strings.Split(table, "\n") {
		f := strings.Fields(line)
		if len(f) == 0 {
			continue
		}
		if line[0] != ' ' && line[0] != '\t' {
			inCache = f[0] == "cache"
			continue
		}
		if !inCache || len(f) < 3 {
			continue
		}
		used, err1 := strconv.ParseUint(f[1], 10, 64)
		free, err2 := strconv.ParseUint(f[2], 10, 64)
		if err1 != nil || err2 != nil {
			return 0
		}
		total += used + free
	}
	return total
}

func poolHealth(text string) string {
	var pools []string
	for _, line := range strings.Split(text, "\n") {
		if f := strings.Fields(line); len(f) == 2 {
			pools = append(pools, f[0]+" "+f[1])
		}
	}
	if len(pools) == 0 {
		return "Pool status unavailable"
	}
	return strings.Join(pools, "   ")
}

func smartSummary(text string) string {
	temp, wear, spare, errors := "-", "-", "-", "-"
	for _, line := range strings.Split(text, "\n") {
		// The indented values in Critical Warning State are flags.
		key, val, _ := strings.Cut(line, ":")
		val = strings.TrimSpace(val)
		switch key {
		case "Temperature":
			var kelvin, celsius float64
			if n, _ := fmt.Sscanf(val, "%f K, %f C", &kelvin, &celsius); n == 2 {
				temp = fmt.Sprintf("%.1f C", celsius)
			}
		case "Percentage used":
			wear = val + "%"
		case "Available spare":
			spare = val + "%"
		case "Media errors":
			errors = val
		}
	}
	if temp == "-" && wear == "-" && errors == "-" {
		return "SMART unavailable (check device and permissions)"
	}
	return fmt.Sprintf("%s   Wear %s   Spare %s   Media errors %s", temp, wear, spare, errors)
}

type snapshot struct {
	at            time.Time
	stats         counters
	capacity      uint64
	pools, smart  string
	reads, writes []float64
}

const historyLimit = 30

func rates(history []float64, old, next counters, key string, seconds float64) []float64 {
	a, ok1 := old[key]
	b, ok2 := next[key]
	if !ok1 || !ok2 || seconds <= 0 || b < a {
		return nil
	}
	if len(history) == historyLimit {
		history = history[1:]
	}
	return append(history, float64(b-a)/seconds)
}

type collector struct {
	run                 func(string, ...string) (string, error)
	nvme                string
	nextPool, nextSMART time.Time
	snapshot
}

func command(name string, args ...string) (string, error) {
	ctx, cancel := context.WithTimeout(context.Background(), 4*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, name, args...)
	cmd.Env = []string{"LC_ALL=C", "PATH=" + os.Getenv("PATH")}
	b, err := cmd.Output()
	if err != nil {
		return "", err
	}
	return string(b), nil
}

func (c *collector) sample() error {
	raw, err := c.run("sysctl", "kstat.zfs.misc.arcstats")
	if err != nil {
		return fmt.Errorf("cannot read ARC counters (is ZFS loaded?): %w", err)
	}
	next := parseARC(raw)
	for _, name := range []string{"size", "hits", "misses"} {
		if _, ok := next[name]; !ok {
			return fmt.Errorf("missing ARC counter %s", name)
		}
	}
	now := time.Now()
	elapsed := now.Sub(c.at).Seconds()
	c.reads = rates(c.reads, c.stats, next, "l2_read_bytes", elapsed)
	c.writes = rates(c.writes, c.stats, next, "l2_write_bytes", elapsed)
	c.at, c.stats = now, next
	if !now.Before(c.nextPool) {
		health, _ := c.run("zpool", "list", "-H", "-o", "name,health")
		table, _ := c.run("zpool", "iostat", "-pv")
		c.pools, c.capacity = poolHealth(health), cacheCapacity(table)
		c.nextPool = now.Add(10 * time.Second)
	}
	if c.nvme != "" && !now.Before(c.nextSMART) {
		data, _ := c.run("nvmecontrol", "logpage", "-p", "2", c.nvme)
		c.smart = c.nvme + "  " + smartSummary(data)
		c.nextSMART = now.Add(time.Minute)
	}
	return nil
}
