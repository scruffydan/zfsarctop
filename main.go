// SPDX-License-Identifier: BSD-2-Clause
package main

import (
	"errors"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"os/signal"
	"regexp"
	"runtime"
	"strings"
	"syscall"
	"time"
)

func stty(args ...string) (string, error) {
	cmd := exec.Command("stty", args...)
	cmd.Stdin = os.Stdin
	b, err := cmd.Output()
	return strings.TrimSpace(string(b)), err
}

func (v *view) resize() {
	size, _ := stty("size")
	var h, w int
	if n, _ := fmt.Sscan(size, &h, &w); n == 2 && h > 0 && w > 0 {
		v.height, v.width = h, w
	}
}

func monitor(c *collector, v view) error {
	signals := make(chan os.Signal, 8)
	signal.Notify(signals, os.Interrupt, syscall.SIGTERM, syscall.SIGHUP, syscall.SIGQUIT, syscall.SIGWINCH, syscall.SIGTSTP)
	defer signal.Stop(signals)
	saved, err := stty("-g")
	if err != nil {
		return fmt.Errorf("read terminal settings: %w", err)
	}
	enter := func() error {
		if _, err := stty("-echo", "-icanon", "min", "1", "time", "0"); err != nil {
			return fmt.Errorf("set terminal mode: %w", err)
		}
		fmt.Print("\033[?1049h\033[?25l")
		v.resize()
		return nil
	}
	leave := func() {
		if _, err := stty(saved); err != nil {
			fmt.Fprintln(os.Stderr, "zatop: could not restore terminal settings, run stty sane")
		}
		fmt.Print("\033[0m\033[?25h\033[?1049l")
	}
	defer leave()
	if err := enter(); err != nil {
		return err
	}
	keys := make(chan byte)
	go func() {
		defer close(keys)
		var buf [1]byte
		for {
			if _, err := os.Stdin.Read(buf[:]); err != nil {
				return
			}
			keys <- buf[0]
		}
	}()
	delay := time.Duration(v.delay) * time.Second
	ticks := time.NewTicker(delay)
	defer ticks.Stop()
	resume := func() error {
		// Do not average a rate over a pause or job suspension.
		c.stats = nil
		if err := c.sample(); err != nil {
			return err
		}
		ticks.Reset(delay)
		return nil
	}
	for {
		fmt.Print("\033[H", v.render(c.snapshot), "\033[K\033[J")
		select {
		case sig := <-signals:
			switch sig {
			case syscall.SIGWINCH:
				v.resize()
			case syscall.SIGTSTP:
				leave()
				if err := syscall.Kill(os.Getpid(), syscall.SIGSTOP); err != nil {
					return err
				}
				if err := enter(); err != nil {
					return err
				}
				if !v.paused {
					if err := resume(); err != nil {
						return err
					}
				}
			default:
				return nil
			}
		case key, ok := <-keys:
			if !ok {
				return nil
			}
			switch key {
			case 'q', 'Q':
				return nil
			case 'r', 'R':
				v.rebuild = !v.rebuild
			case ' ':
				v.paused = !v.paused
				if v.paused {
					ticks.Stop()
				} else if err := resume(); err != nil {
					return err
				}
			}
		case <-ticks.C:
			if !v.paused {
				if err := c.sample(); err != nil {
					return err
				}
			}
		}
	}
}

func run() error {
	v := view{width: 80, height: 24}
	c := collector{run: command}
	flag.BoolVar(&v.once, "1", false, "print a single plain-text report")
	flag.IntVar(&v.delay, "d", 2, "refresh interval in seconds (1-60)")
	flag.StringVar(&c.nvme, "n", "", "include SMART for a controller such as nvme0")
	flag.BoolVar(&v.rebuild, "r", false, "show persistent L2ARC rebuild counters")
	flag.Usage = func() {
		fmt.Fprintln(flag.CommandLine.Output(), "Usage: zatop [-1] [-h] [-r] [-d seconds] [-n controller]")
		flag.PrintDefaults()
		fmt.Fprintln(flag.CommandLine.Output(), "Keys: Space pause/resume, R toggle rebuild stats, Q quit")
	}
	flag.Parse()
	if flag.NArg() != 0 || v.delay < 1 || v.delay > 60 {
		return errors.New("expected an interval from 1 to 60 seconds and no positional arguments (see -h)")
	}
	if c.nvme != "" && !regexp.MustCompile("^nvme[0-9]+$").MatchString(c.nvme) {
		return errors.New("expected a controller name such as nvme0")
	}
	if runtime.GOOS != "freebsd" {
		return errors.New("live sampling requires FreeBSD with OpenZFS")
	}
	// Only execute base-system tools, including when reading SMART as root.
	if err := os.Setenv("PATH", "/sbin:/usr/sbin:/bin:/usr/bin"); err != nil {
		return err
	}
	release, _ := command("sysctl", "-n", "kern.osrelease")
	base, _, _ := strings.Cut(strings.TrimSpace(release), "-")
	v.system = "FreeBSD " + base
	v.color = os.Getenv("NO_COLOR") == ""
	for _, f := range []*os.File{os.Stdin, os.Stdout} {
		info, err := f.Stat()
		if err != nil || info.Mode()&os.ModeCharDevice == 0 {
			v.once = true
		}
	}
	if v.once || os.Getenv("TERM") == "dumb" {
		v.once = true
		v.color = false
	}
	if err := c.sample(); err != nil {
		return err
	}
	if v.once {
		fmt.Println(v.render(c.snapshot))
		return nil
	}
	return monitor(&c, v)
}

func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, "zatop:", err)
		os.Exit(1)
	}
}
