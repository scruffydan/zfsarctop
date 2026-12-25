# ZFS ARC Top

`zatop` is a read-only terminal monitor for FreeBSD OpenZFS. See how often RAM and SSD
cache serve reads, how much memory L2ARC-only headers use, and how much data
ZFS recovered from persistent cache after a reboot.

The dashboard refreshes every two seconds. This example uses synthetic data.

```text
zatop  12:00:00                                                     FreeBSD 15.2
tank ONLINE
--------------------------------------------------------------------------------
ARC / RAM                                 L2ARC / SSD
[#####################.......]   75.0%    [##############..............]   50.0%
Size                         12.00 GiB    Size                         64.00 GiB
Target                       16.00 GiB    Capacity                    128.00 GiB
Hit rate                        98.50%    Hit rate                        25.00%
Hits / misses           98.50k / 1.50k    Hits / misses              600 / 1.80k
Compression                      1.50x    Compression                      1.50x
Logical size                 15.00 GiB    Logical size                 96.00 GiB
Demand data hits                94.00%    L2-only headers              48.00 MiB
--------------------------------------------------------------------------------
L2ARC I/O   2s intervals                             Current                Peak
            █▂         ▅▂
Read       ▄██▄       ▄██▁     ▁                  1.00 MiB/s          8.00 MiB/s
         ▃▆████▆▃   ▃▆████▃   ▃█▆▃  ▃

               █▅
Write    ▁  ▄▇▄██▇▁       ▁                       2.00 MiB/s          8.00 MiB/s
       ▃▆█▆▆███████▆▃ ▃ ▃▆█▃   ▆▃▆▃ ▆
nvme0  31.9 C   Wear 2%   Spare 100%   Media errors 0
--------------------------------------------------------------------------------
Space pause   R rebuild stats   Q quit
```

## Install on FreeBSD

The live dashboard has been tested on FreeBSD 15.2 with OpenZFS. Run
privileged commands as root or with your usual privilege tool.

### Download the amd64 binary

Download `zatop-freebsd-amd64.tar.gz` and `SHA256SUMS` from the
[latest release](https://github.com/scruffydan/zfsarctop/releases/latest).
Save both files in a new directory. From that directory, verify the archive,
extract it and print a single report. You don't need Go for this method.

```sh
sha256sum -c SHA256SUMS &&
tar -xzf zatop-freebsd-amd64.tar.gz &&
./zatop -1
```

To install the verified binary and manual, run these commands from the
extraction directory.

```sh
sudo install -d /usr/local/bin /usr/local/share/man/man1
sudo install -m 0555 zatop /usr/local/bin/zatop
sudo install -m 0444 zatop.1 /usr/local/share/man/man1/zatop.1
zatop
```

### Build from source

Build with Go 1.22 or newer and FreeBSD make. The executable uses base system
commands and has no third-party Go dependencies.

```sh
sudo pkg install go git
git clone https://github.com/scruffydan/zfsarctop.git
cd zfsarctop
make
make test
./zatop -1
```

The last command prints a single report. Check the pool names and cache
sizes against `zpool status` and `zpool iostat -v`. Then install the program
and manual under `/usr/local`.

```sh
sudo make install
zatop
man 1 zatop
```

For a user-only install, run `make install PREFIX="$HOME/.local"` instead.
Start it with `~/.local/bin/zatop`.

## Controls and options

| Key | Action |
| --- | --- |
| **Space** | Pause or resume sampling |
| **R** | Switch between I/O activity and rebuild statistics |
| **Q** | Quit and restore the terminal |

```sh
zatop -d 5         # refresh every five seconds
zatop -1           # print a plain-text snapshot
zatop -1 -r        # print persistent cache rebuild counters
zatop -n nvme0     # include this controller's SMART readings
NO_COLOR=1 zatop   # disable color
```

Use `nvmecontrol devlist` to identify a controller. The optional SMART display
needs permission to read its health log. If access fails, the dashboard
continues without those readings. The program never invokes sudo.

## Reading the display

- ARC and L2ARC counters cover the whole host. Each hit rate uses that cache's
  own cumulative hits and misses. A 25% L2ARC hit rate means one in four L2ARC
  lookups succeeded.
- The ARC bar compares size with the adaptive RAM target. The L2ARC bar uses
  allocated bytes and combined cache device capacity across imported pools.
  L2-only header memory excludes headers shared with ARC.
- The cyan **Read** and yellow **Write** graphs show L2ARC traffic. The
  newest interval is on the right. Blank spaces mark idle intervals. Each graph
  uses three rows and shrinks to two or one in shorter terminals. Taller bars
  indicate higher rates. Use a UTF-8 terminal for the graphs.
- **Current** is the rate since the previous sample. Each graph scales to
  its own **Peak** over the last 30 intervals (about a minute by default).
  Narrow windows hide older bars without changing the peak. A dash means
  no rate is available yet. A single report (`-1`) shows cumulative bytes.
- Pool health and cache capacity refresh every ten seconds at most. SMART
  readings refresh at most once a minute and cover only the selected controller.

## Update or uninstall

From the checkout, use the same prefix you installed with.

```sh
git pull --ff-only
make
make test
sudo make install
```

To remove the installed program and manual, run `sudo make uninstall`.

## Development

`make test` runs Go tests and vet without a live pool. Fixtures in
`testdata/` contain synthetic examples. To cross-compile for FreeBSD on x86-64
and stage the files without installing on the build machine, use a clean
checkout and run the following commands.

```sh
GOOS=freebsd GOARCH=amd64 CGO_ENABLED=0 make
make install DESTDIR="$PWD/stage" PREFIX=/usr/local
```

## Preparing a download

The **FreeBSD downloads** workflow runs tests and builds a FreeBSD/amd64
archive. A manual run produces a workflow artifact called `freebsd-amd64`.
Unzip it to get `zatop-freebsd-amd64.tar.gz` and `SHA256SUMS`.

Pushing a tag such as `v0.1.0` also prepares a **draft** GitHub release with
both files. A hyphenated tag marks the draft as a prerelease.
Review the draft and test the build on FreeBSD before publishing.

## License

[BSD 2-Clause](LICENSE)
