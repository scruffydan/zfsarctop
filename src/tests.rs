// SPDX-License-Identifier: BSD-2-Clause
use super::*;
use crate::{View, options, probe};

const ARC: &str = include_str!("../testdata/arcstats");
const TABLE: &str = include_str!("../testdata/iostat");
const SMART: &str = include_str!("../testdata/smart");

fn fixture(args: &[&str]) -> io::Result<String> {
    Ok(match args {
        ["/sbin/sysctl", "kstat.zfs.misc.arcstats"] => ARC,
        ["/sbin/zpool", "list", "-H", "-o", "name,health"] => "tank\tONLINE\nother\tDEGRADED\n",
        ["/sbin/zpool", "iostat", "-pv"] => TABLE,
        ["/sbin/nvmecontrol", "logpage", "-p", "2", "nvme0"] => SMART,
        _ => panic!("unexpected probe {args:?}"),
    }
    .into())
}

#[test]
fn command_line() {
    let parse = |args: &str| options(args.split_whitespace().map(String::from));
    for args in [
        "-1rd5 -nnvme0",
        "-1 -r -d=5 -n=nvme0",
        "--1 --r --d 5 --n nvme0 --",
    ] {
        let (v, nvme) = parse(args).unwrap().unwrap();
        assert!(v.once && v.rebuild && v.delay == 5);
        assert_eq!(nvme.as_deref(), Some("nvme0"));
    }
    for args in [
        "-d0",
        "-d61",
        "-d",
        "-n",
        "-n nvme",
        "-n nvme1ns1",
        "-n /dev/nvme0",
        "-- arg",
        "-d1x",
        "-x",
    ] {
        assert!(parse(args).is_err(), "{args}");
    }
    assert!(parse("--help").unwrap().is_none());
}

#[test]
fn probe_output_and_status() {
    let output = probe::run(&[
        "/bin/sh",
        "-c",
        "echo diagnostic >&2; printf '%s %s' \"$LC_ALL\" \"$PATH\"",
    ])
    .unwrap();
    assert_eq!(output, "C /sbin:/usr/sbin:/bin:/usr/bin");
    for (cmd, error) in [
        ("echo partial; exit 124", ErrorKind::TimedOut),
        ("echo partial; kill -KILL $$", ErrorKind::Other),
        ("exit 0", ErrorKind::Other),
    ] {
        assert_eq!(
            probe::run(&["/bin/sh", "-c", cmd]).unwrap_err().kind(),
            error
        );
    }
    assert_eq!(
        probe::run(&["/no/such/probe"]).unwrap_err().kind(),
        ErrorKind::NotFound
    );
}

#[test]
fn interrupted_probe() {
    // Isolate the signal handlers and the reaper from the parallel test harness.
    if std::env::var_os("ZATOP_TEST_CHILD").is_none() {
        let status = std::process::Command::new(std::env::current_exe().unwrap())
            .args(["--exact", "stats::tests::interrupted_probe"])
            .env("ZATOP_TEST_CHILD", "1")
            .status()
            .unwrap();
        assert!(status.success());
        return;
    }
    probe::setup().unwrap();
    let _signals = crate::terminal::Signals::install(true).unwrap();
    let script = format!(
        "kill -TERM {}; while :; do echo partial; done",
        std::process::id()
    );
    let result = probe::run(&["/bin/sh", "-c", &script]);
    assert_eq!(result.unwrap_err().kind(), ErrorKind::Interrupted);
    // Even the grandchild should be gone, with no zombie awaiting collection.
    assert_eq!(
        unsafe { libc::waitpid(-1, std::ptr::null_mut(), libc::WNOHANG) },
        -1
    );
    assert_eq!(
        io::Error::last_os_error().raw_os_error(),
        Some(libc::ECHILD)
    );
}

#[test]
fn invalid_or_incomplete_data() {
    assert!(arc("unrecognized").is_err());
    let duplicate = format!("{ARC}\nkstat.zfs.misc.arcstats.hits: invalid");
    assert!(arc(&duplicate).is_err());
    assert!(smart("nvme0", "Temperature: 300 K, 26.85bad C").contains("unavailable"));
    assert!(smart("nvme0", "Temperature: 270 K, -3.15 C").contains("-3.1 C"));
    for invalid in ["-1", "+1", "18446744073709551616", "4 B"] {
        assert!(arc(&ARC.replace("12884901888", invalid)).is_err());
    }
    assert_eq!(capacity(&TABLE.repeat(2)), Some(256 << 30));
    assert_eq!(
        capacity("cache\n  a 3 4\nlogs\n  b 5 6\nother\ncache\n  c 7 8"),
        Some(22)
    );
    assert_eq!(capacity("cache\n  a 3 4\n  b - 6"), None);
    assert_eq!(capacity("cache\n  a 18446744073709551615 1"), None);
    assert!(smart("nvme0", " Temperature: 0\n Available spare: 0").contains("unavailable"));
}

#[test]
fn optional_probes_retry_independently() {
    let mut c = Collector::default();
    let nvme = Some("nvme0");
    c.sample(nvme, fixture).unwrap();
    assert_eq!(c.data.pools, "tank ONLINE   other DEGRADED");
    assert_eq!(
        c.data.smart,
        "nvme0  31.9 C   Wear 2%   Spare 100%   Media errors 0"
    );
    assert!(c.data.reads.is_empty());
    c.health_due = None;
    c.capacity_due = None;
    c.sample(nvme, |args| match args[1] {
        "iostat" => Err(ErrorKind::Interrupted.into()),
        "logpage" => panic!("early SMART poll"),
        _ => fixture(args),
    })
    .unwrap();
    assert_eq!(c.data.capacity, Some(128 << 30));
    assert_eq!(c.data.reads, [0.0]);
    c.previous = None;
    c.sample(nvme, |args| match args[1] {
        "iostat" => Err(ErrorKind::PermissionDenied.into()),
        "list" | "logpage" => panic!("early refresh"),
        _ => fixture(args),
    })
    .unwrap();
    assert_eq!(c.data.capacity, None);
    assert!(c.data.reads.is_empty() && c.data.writes.is_empty());
    c.smart_due = None;
    c.sample(nvme, |args| {
        if args[1] == "logpage" {
            Err(ErrorKind::PermissionDenied.into())
        } else {
            fixture(args)
        }
    })
    .unwrap();
    assert!(c.data.smart.contains("SMART unavailable"));
    assert!(
        c.sample(nvme, |_| Err(ErrorKind::TimedOut.into()))
            .unwrap_err()
            .contains("timed out")
    );
}

#[test]
fn rate_history() {
    let mut points = Vec::new();
    rate(&mut points, Some(1024), Some(4096), 1.5);
    assert_eq!(points, [2048.0]);
    for _ in 0..HISTORY {
        rate(&mut points, Some(10), Some(10), 1.0);
    }
    assert_eq!(points, [0.0; HISTORY]);
    for (new, seconds) in [(None, 1.0), (Some(1), 1.0), (Some(4), 0.0)] {
        points.push(1.0);
        rate(&mut points, Some(2), new, seconds);
        assert!(points.is_empty());
    }
}

#[test]
fn dashboard_and_reports() {
    let mut c = Collector::default();
    c.sample(Some("nvme0"), fixture).unwrap();
    let s = &mut c.data;
    s.reads = vec![1048576.0];
    let mut v = View {
        width: 80,
        height: 24,
        delay: 2,
        ..View::default()
    };
    let live = v.render(s);
    for value in [
        "98.50%",
        "25.00%",
        "48.00 MiB",
        "75.0%",
        "50.0%",
        "1.00 MiB/s",
        "96.00 GiB",
        "1.50x",
        "31.9 C",
    ] {
        assert!(live.contains(value), "{live}");
    }
    v.once = true;
    let plain = v.render(s);
    assert!(plain.contains("4.00 KiB"));
    assert!(!plain.contains("/s") && !plain.contains('\x1b'));
    v.once = false;
    for width in 40..=105 {
        v.width = width;
        for rebuild in [false, true] {
            v.rebuild = rebuild;
            let screen = v.render(s);
            assert!(screen.contains("L2-only headers"));
            assert!(screen.contains(if rebuild { "40.00 GiB" } else { "31.9 C" }));
            assert!(
                screen
                    .split("\x1b[K\r\n")
                    .all(|l| l.chars().count() <= width),
                "{screen}"
            );
        }
    }
    v.paused = true;
    assert!(v.render(s).ends_with("Space resume   R I/O   Q quit"));
    let zeros = "kstat.zfs.misc.arcstats.size: 1\nkstat.zfs.misc.arcstats.hits: 0\nkstat.zfs.misc.arcstats.misses: 0";
    s.stats = arc(zeros).unwrap();
    let screen = v.render(s);
    assert!(
        screen
            .lines()
            .any(|l| l.starts_with("Hit rate") && l.contains('-'))
    );
    assert!(
        screen
            .lines()
            .any(|l| l.contains("L2-only headers") && l.contains('-'))
    );
    s.stats = arc(&zeros.replace("misses: 0", "misses: 20")).unwrap();
    assert!(v.render(s).contains(" 0.00%"));
}

#[test]
fn graph_scale_gaps_and_dimensions() {
    let mut s = Snapshot {
        reads: vec![0., 1., 1024., 512., 0.25],
        writes: vec![1., 0., 0., 1., 0.],
        ..Snapshot::default()
    };
    let mut v = View {
        width: 80,
        height: 18,
        delay: 60,
        ..View::default()
    };
    let screen = v.render(&s);
    for value in ["▁█▄▁", "1.00 KiB/s", "<1 B/s", "█  █ ", "0 B/s"] {
        assert!(screen.contains(value), "{screen}");
    }
    s.reads = vec![0.; HISTORY];
    s.reads[0] = 8192.;
    s.writes = vec![1., 2.];
    v.width = 40;
    v.height = 21;
    let screen = v.render(&s);
    assert!(screen.contains("8.00 KiB/s") && screen.contains("▄█"));
    s.reads = vec![0., 1., 12., 24.];
    v.width = 80;
    v.height = 24;
    assert!(v.render(&s).contains("Read     ▄█"));
    s.reads = vec![1.];
    s.writes = vec![1.];
    for (w, h, bars) in [(80, 18, 1), (80, 20, 2), (80, 22, 3), (40, 24, 2)] {
        v.width = w;
        v.height = h;
        assert_eq!(v.render(&s).matches('█').count(), bars * 2);
    }
    s.reads = vec![1023.99 * 1024. * 1024.; HISTORY];
    for width in 40..=104 {
        v.width = width;
        v.color = true;
        let screen = v.render(&s);
        assert!(
            screen.contains("\x1b[36m")
                && screen.contains("\x1b[33m")
                && screen.contains("1023.99 MiB/s")
        );
        for line in screen.split("\x1b[K\r\n").filter(|l| l.contains('█')) {
            assert_eq!(line[5..line.len() - 4].chars().count(), width);
        }
    }
}
