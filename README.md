# ZFS ARC Top

`zatop` is a read-only terminal monitor for OpenZFS on FreeBSD. It shows how
often reads hit the RAM cache (ARC) or SSD cache (L2ARC), how much memory
L2ARC-only headers use, and how much cache ZFS restored after a reboot.

[Download for FreeBSD/amd64](https://github.com/scruffydan/zfsarctop/releases/latest) ·
[Install](#install-on-freebsd) · [Controls](#controls-and-options) ·
[Build from source](#build-from-source)

![Sample zatop dashboard with ARC and L2ARC usage, hit rates, and color graphs of read and write throughput](docs/zatop.png)

The C dashboard adds **Now** beside the cumulative hit rates shown above.

## Install on FreeBSD

The C build uses FreeBSD 14.4 system libraries. We tested it with OpenZFS
on FreeBSD 14.4 and 15.2 in amd64 virtual machines. Check that `uname -m`
prints `amd64`.
You can try it without root access. On older releases, [build from
source](#build-from-source) to use the libraries on your system.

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

```sh
zatop -d 5         # refresh every five seconds
zatop -1           # print a plain-text snapshot
zatop -1 -r        # print persistent cache rebuild counters
zatop -n nvme0     # include this controller's SMART readings
NO_COLOR=1 zatop   # disable color
```

You can group short flags (`-1r`) or use two dashes (`--1 --r`).
For compatibility with the Go version, `zatop -1=true --r=false --d=5 --n=nvme0`
also works. The last value for each option wins.

Use `nvmecontrol devlist` to identify a controller. The optional SMART display
needs permission to read its health log. If access fails, the dashboard
continues without those readings. The program never invokes sudo.

## Reading the display

- **Hit rate** shows the percentage of lookups that succeeded in each cache
  across the whole host. **Now** covers the latest sampling interval and
  **Total** uses cumulative hits and misses. For example, a 25% L2ARC hit rate
  means one in four L2ARC lookups succeeded.
- **Now** shows a dash on the first sample, after resuming, or when there were
  no lookups or a counter was missing or reset. A single report (`-1`) shows
  only the cumulative hit rate.
- The ARC bar compares size with the adaptive RAM target. The L2ARC bar uses
  allocated bytes and combined cache device capacity across imported pools.
  L2-only header memory excludes headers shared with ARC.
- The cyan **Read** and yellow **Write** graphs show L2ARC traffic. The
  newest interval is on the right. Blank spaces mark idle intervals. Each graph
  uses three rows and shrinks to two or one in shorter terminals. Taller bars
  indicate higher rates.
- **Current** is the rate since the previous sample. Each graph scales to
  its own **Peak** over the last 30 intervals (about a minute by default).
  Narrow windows hide older bars without changing the peak. A dash means
  no rate is available yet. A single report (`-1`) shows cumulative bytes.
- Pool health and cache capacity refresh every ten seconds at most. SMART
  readings refresh at most once a minute and cover only the selected controller.

## Update or uninstall

For a binary update, quit `zatop`, [download and verify](#download-and-verify)
the new release, then repeat the installation method you used above.

To uninstall a user copy, remove `$HOME/bin/zatop`. For a system-wide binary
install, remove `/usr/local/bin/zatop` and `/usr/local/share/man/man1/zatop.1`.

## Build from source

Build with FreeBSD's base C compiler and make. The monitor uses the base
system's `sysctl`, `zpool`, `timeout` and optional `nvmecontrol` commands.
Git is only needed to clone and update the checkout.

```sh
sudo pkg install git
git clone https://github.com/scruffydan/zfsarctop.git
cd zfsarctop
make test
make
./zatop -1
sudo make install
```

For a user-only install, replace `sudo make install` with
`make install PREFIX="$HOME/.local"`. Start it with `~/.local/bin/zatop`.

To update a source installation, run `git pull --ff-only`, `make test`, `make`
and the same install command from the checkout. To uninstall, run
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
tests with sanitizers on Linux. It verifies the FreeBSD 14.4 base archive
against a pinned SHA-256 digest, then uses its headers and libraries with
Clang and LLD to cross-compile the stripped FreeBSD/amd64 executable.
A manual run produces a workflow artifact called `freebsd-amd64`.
Unzip it to get `zatop-freebsd-amd64.tar.gz` and `SHA256SUMS`.

Pushing a tag such as `v0.1.0` also prepares a **draft** GitHub release with
both files. A hyphenated tag marks the draft as a prerelease.
Review the draft and test the build on FreeBSD before publishing.

## License

[BSD 2-Clause](LICENSE)
