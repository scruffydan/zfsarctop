# ZFS ARC Top

`zatop` is a read-only terminal monitor for OpenZFS on FreeBSD. Compare the
latest and cumulative hit rates for the RAM cache (ARC) and SSD cache (L2ARC)
side by side. Monitor L2ARC reads, writes, drive health and header memory
use. See how much cache ZFS restored after a reboot.

[Download for FreeBSD/amd64](https://github.com/scruffydan/zfsarctop/releases/latest) ·
[Install](#install-on-freebsd) · [Controls](#controls-and-options) ·
[Reading the display](#reading-the-display) ·
[Build from source](#build-from-source)

![zatop showing free RAM, ARC and L2ARC hit rates, I/O graphs, and health readings for NVMe and SATA cache drives](docs/zatop.png)

In this example, **8.50 GiB** of RAM is free. ARC served **75%** of lookups
in the last two seconds and **98.5%** overall. L2ARC served **20%** of its
own lookups in that interval and **25%** overall. Below the graphs,
`gpt/fast` shows NVMe health and `ada2p1` shows SATA SMART readings.

## Install on FreeBSD

Use `zatop` on FreeBSD 15.2 with OpenZFS. The prebuilt executable needs no
extra runtime packages. Check that `uname -m` prints `amd64`. For other
architectures, [build from source](#build-from-source).

### Download and verify

Run these commands in a Bourne-compatible shell such as `sh` or `zsh`.
They create a new directory under your home directory, download the latest
stable release, check the SHA-256 checksum and print a single report.

```sh
base=https://github.com/scruffydan/zfsarctop/releases/latest/download
work=$(mktemp -d "$HOME/zatop.XXXXXXXX") &&
cd "$work" &&
fetch -o zatop-freebsd-amd64.tar.gz "$base/zatop-freebsd-amd64.tar.gz" &&
fetch -o SHA256SUMS "$base/SHA256SUMS" &&
sha256sum -c SHA256SUMS &&
tar -xzf zatop-freebsd-amd64.tar.gz &&
./zatop -1
```

Look for `zatop-freebsd-amd64.tar.gz: OK` and the report. If the check fails,
stop and download both files from the same release. To try the live dashboard,
run `./zatop` and press **Q** to quit.

Choose one installation method below from the directory containing the
verified executable.

### Install for your account

```sh
mkdir -p "$HOME/bin"
install -m 0555 zatop "$HOME/bin/zatop"
"$HOME/bin/zatop"
```

If `$HOME/bin` is on your `PATH`, you can run `zatop` from any directory.

### Install system-wide

Run the install commands as root or with your usual privilege tool.

```sh
sudo install -d /usr/local/bin /usr/local/share/man/man1
sudo install -m 0555 zatop /usr/local/bin/zatop
sudo install -m 0444 zatop.1 /usr/local/share/man/man1/zatop.1
man 1 zatop
```

## Controls and options

Run `zatop` in a UTF-8 terminal. The dashboard refreshes every two seconds.
At 76 columns or wider, the caches appear side by side. At 40 to 75 columns,
they stack vertically. Use `zatop -1` for a plain-text report in a small
window or a script.

| Key | Action |
| --- | --- |
| **Space** | Pause or resume sampling |
| **R** | Switch between I/O activity and rebuild statistics |
| **Ctrl-Z** | Suspend under a job-control shell. Use `fg` to resume. |
| **Q** | Quit and restore the terminal |

Like FreeBSD `top`, zatop expects a terminal with blocking output. Quitting
or suspending can wait for queued output to drain. If Ctrl-S pauses output,
press Ctrl-Q to resume. Use Space to pause sampling.

If a launcher sets standard output to nonblocking mode, a full terminal
queue can cause the dashboard to exit with a write error.

Probes run one at a time with a four-second timeout each. Several slow
drives can delay a refresh and keyboard input. A probe stuck in kernel I/O
can still delay a refresh. If you interrupt a probe, `zatop` signals its
process group and waits briefly for cleanup. A stuck process may outlive
the dashboard.

```sh
zatop -d 5         # refresh every five seconds
zatop -1           # print a plain-text snapshot
zatop -1 -r        # print persistent cache rebuild counters
zatop -n nvme0     # show SMART only for this controller
NO_COLOR=1 zatop   # disable color
```

The refresh interval (`-d`) accepts whole seconds from 1 to 60. You can
group short flags (`-1r`), use two dashes (`--1 --r`), or supply explicit
values (`-1=true --r=false`). The last value for each option wins.

## Reading the display

### L2ARC drive health

By default, `zatop` lists only L2ARC devices across imported pools. It checks
the cache list every 10 seconds and refreshes SMART readings every minute
or when the list changes. Use `zatop -1` to see every device if the dashboard
runs out of space.

- **NVMe** uses FreeBSD's built-in `nvmecontrol` for controller temperature,
  wear (percentage used), available spare and media errors. Devices on the
  same controller share these readings.
- **SATA** uses `/usr/local/sbin/smartctl` for SMART status, temperature and
  reallocated sectors when the drive reports those attributes. If you see
  **Install smartmontools for SATA health**, run `pkg install smartmontools`
  as root. NVMe monitoring needs no extra package.

`zatop` resolves partitions and labels through FreeBSD GEOM. If it cannot
identify one backing disk or read its health log, the device stays listed
with a message. Some USB bridges do not pass SMART data through. The program
never invokes sudo.

To override discovery, use `nvmecontrol devlist` to find the controller and
run `zatop -n nvme0`. This also works for a controller outside L2ARC.

### Hit rates

Each cache has its own host-wide counters. Its hit rate is the number of
hits divided by the sum of its hits and misses.

| Field | What it measures |
| --- | --- |
| **Now** | Hit rate since the previous sample. |
| **Total** | Hit rate since the counters were last reset. |
| **Hits / misses** | The cumulative counts behind **Total**. |

**Now** shows a dash on the first sample, after resuming, when a cache had
no lookups, or when a counter reset. If lookups occurred and all missed,
the rate is **0.00%**.

If the ARC size, hit count or miss count is unavailable, `zatop` exits with
an error. Other missing counters show a dash (`-`) for the affected values.
If the size is known but the target or capacity is missing, the bar
shows `Capacity unavailable`.

With `-1`, redirected input or output, or `TERM=dumb`, `zatop` prints one
report with cumulative hit rates. It shows L2ARC byte totals by default.
Use `-1 -r` to see rebuild counters instead. Both reports include all L2ARC
devices by default. On the live dashboard, press **R** to return from
rebuild counters to I/O and SMART readings.

### Capacity and activity

- **Free RAM** in the ARC heading uses the same free-page count as **Free**
  in FreeBSD `top`. It excludes inactive pages and memory held by ARC.
- The ARC bar compares size with the adaptive RAM target. The L2ARC bar uses
  allocated bytes and combined cache device capacity across imported pools.
  L2-only header memory excludes headers shared with ARC.
- The cyan **Read** and yellow **Write** graphs show L2ARC traffic. The
  newest interval is on the right. The lowest block (`▁`) means `0 B/s`.
  It appears dimmer on terminals that support faint text when color is on.
  Any traffic rises above it. Unsampled intervals stay blank. At 95 columns
  or wider, bars span two columns while both histories fit. They narrow to
  one column before older samples scroll off. Each graph uses up to three rows.
  The newest samples stay aligned even if one counter resets.
- **Current** is the rate since the previous sample. Each graph scales to
  its own **Peak** over up to 120 intervals (four minutes by default).
  The summary stays within 104 columns. The graphs can use up to 275 columns.
  A 104-column terminal shows up to 69 intervals. At 155 columns all 120 fit.
  Narrow windows hide older bars without changing the peak. A dash means
  no rate is available yet.
- Pool health and cache capacity refresh every ten seconds at most.

## Update or uninstall

For a binary update, quit `zatop`, [download and verify](#download-and-verify)
the new release, then repeat the installation method you used above.

To uninstall a user copy, remove `$HOME/bin/zatop`. For a system-wide binary
install, remove `/usr/local/bin/zatop` and `/usr/local/share/man/man1/zatop.1`.

## Build from source

FreeBSD's base C compiler and `make` are enough to build `zatop`. The
monitor uses the base system's `sysctl`, `zpool`, `timeout` and `nvmecontrol`
commands. Only SATA health readings require `smartmontools`.

Clone the [repository](https://github.com/scruffydan/zfsarctop) with Git
or download and unpack the source ZIP from GitHub's **Code** menu. Run
these commands in the directory containing the `Makefile`.

```sh
make test
make
./zatop -1
sudo make install
```

For a user-only install, replace `sudo make install` with
`make install PREFIX="$HOME/.local"`. Start it with `~/.local/bin/zatop`.

To update, run `git pull --ff-only` in a Git checkout or unpack a fresh
source archive. Repeat the build and installation steps. To uninstall, run
`sudo make uninstall` or `make uninstall PREFIX="$HOME/.local"`, matching your
original installation.

## Development

`make test` checks probe isolation, the collector and the dashboard on
FreeBSD or Linux without a live pool. Fixtures in `testdata/` contain
synthetic examples. Live sampling requires FreeBSD with OpenZFS.
On FreeBSD with ZFS loaded, `make test-tty` checks flow control and
terminal restoration in a disposable pseudoterminal.

For a small, stripped executable, run the following in a clean FreeBSD
checkout. The second command stages the executable and manual under
`stage/` without installing them system-wide.

```sh
make CFLAGS=-Os LDFLAGS=-s
make install DESTDIR="$PWD/stage" PREFIX=/usr/local
```

### Preparing a download

The [FreeBSD downloads workflow](.github/workflows/release.yml) runs the
tests with sanitizers on Linux. It verifies the FreeBSD 15.2 base archive
against a pinned SHA-256 digest, then uses its headers and libraries with
Clang and LLD to cross-compile the stripped FreeBSD/amd64 executable.
A manual run produces a workflow artifact called `freebsd-amd64`.
Unzip it to get `zatop-freebsd-amd64.tar.gz` and `SHA256SUMS`.

Pushing a tag such as `v0.1.0` also prepares a **draft** GitHub release with
both files. A hyphenated tag marks the draft as a prerelease.
Review the draft and test the build on FreeBSD before publishing.

## License

[BSD 2-Clause](LICENSE)
