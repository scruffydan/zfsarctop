// SPDX-License-Identifier: BSD-2-Clause
// Live FreeBSD 15.2 check. Run with make test-tty on a host with ZFS loaded.
use std::fs::File;
use std::io::{Read, Write};
use std::mem::zeroed;
use std::os::fd::{AsRawFd, FromRawFd};
use std::os::unix::process::CommandExt;
use std::process::{Child, Command};
use std::time::{Duration, Instant};

struct Dashboard(Child);
impl Drop for Dashboard {
    fn drop(&mut self) {
        let _ = self.0.kill();
        let _ = self.0.wait();
    }
}

fn ready(master: &File, ms: i32) -> bool {
    let mut poll = libc::pollfd {
        fd: master.as_raw_fd(),
        events: libc::POLLIN,
        revents: 0,
    };
    let n = unsafe { libc::poll(&mut poll, 1, ms) };
    assert!(n >= 0);
    n == 1
}

fn read_until(master: &mut File, marker: &str) -> String {
    let deadline = Instant::now() + Duration::from_secs(15);
    let mut data = Vec::new();
    loop {
        let left = deadline.saturating_duration_since(Instant::now());
        assert!(
            !left.is_zero() && ready(master, left.as_millis() as i32),
            "waiting for {marker:?}"
        );
        let mut buf = [0; 4096];
        let n = master.read(&mut buf).unwrap();
        assert!(n > 0);
        data.extend_from_slice(&buf[..n]);
        if data.ends_with(marker.as_bytes()) {
            return String::from_utf8(data).unwrap();
        }
    }
}

#[test]
#[ignore]
fn flow_control_suspend_and_restore() {
    let (mut master, slave, saved, flags) = unsafe {
        let (mut m, mut s) = (-1, -1);
        let mut size = libc::winsize {
            ws_row: 24,
            ws_col: 80,
            ..zeroed()
        };
        assert_eq!(
            libc::openpty(
                &mut m,
                &mut s,
                std::ptr::null_mut(),
                std::ptr::null_mut(),
                &mut size
            ),
            0
        );
        let mut settings = zeroed();
        assert_eq!(libc::tcgetattr(s, &mut settings), 0);
        settings.c_iflag |= libc::IXON;
        settings.c_iflag &= !libc::IXANY;
        settings.c_cc[libc::VTIME] = 1;
        assert_eq!(libc::tcsetattr(s, libc::TCSANOW, &settings), 0);
        (
            File::from_raw_fd(m),
            File::from_raw_fd(s),
            settings,
            libc::fcntl(s, libc::F_GETFL),
        )
    };
    let mut command = Command::new("./zatop");
    command
        .args(["-d", "60"])
        .env("TERM", "xterm")
        .env("NO_COLOR", "1")
        .stdin(slave.try_clone().unwrap())
        .stdout(slave.try_clone().unwrap())
        .process_group(0);
    unsafe {
        command.pre_exec(|| {
            libc::signal(libc::SIGTSTP, libc::SIG_DFL);
            Ok(())
        });
    }
    let mut child = Dashboard(command.spawn().unwrap());
    let pid = child.0.id() as i32;
    let check = || unsafe {
        let fd = slave.as_raw_fd();
        let mut after = zeroed();
        assert_eq!(libc::tcgetattr(fd, &mut after), 0);
        assert_eq!(saved.c_lflag, after.c_lflag);
        assert_eq!(saved.c_iflag, after.c_iflag);
        assert_eq!(saved.c_cc, after.c_cc);
        assert_eq!(flags, libc::fcntl(fd, libc::F_GETFL));
    };
    let frame = "\x1b[J";
    let reset = "\x1b[?25h\x1b[?1049l";
    assert!(read_until(&mut master, frame).contains("Current"));
    master.write_all(&[saved.c_cc[libc::VSTOP], b'r']).unwrap();
    assert!(!ready(&master, 200));
    master.write_all(&[saved.c_cc[libc::VSTART]]).unwrap();
    assert!(read_until(&mut master, frame).contains("Persistent L2ARC"));
    master.write_all(b" ").unwrap();
    assert!(read_until(&mut master, frame).contains("PAUSED"));
    unsafe {
        assert_eq!(libc::kill(pid, libc::SIGTSTP), 0);
    }
    read_until(&mut master, reset);
    let deadline = Instant::now() + Duration::from_secs(3);
    let mut status = 0;
    while unsafe { libc::waitpid(pid, &mut status, libc::WUNTRACED | libc::WNOHANG) } == 0 {
        assert!(Instant::now() < deadline);
        std::thread::sleep(Duration::from_millis(10));
    }
    assert!(libc::WIFSTOPPED(status));
    check();
    unsafe {
        assert_eq!(libc::kill(pid, libc::SIGCONT), 0);
    }
    assert!(read_until(&mut master, frame).contains("PAUSED"));
    master.write_all(b"q").unwrap();
    read_until(&mut master, reset);
    let deadline = Instant::now() + Duration::from_secs(3);
    while child.0.try_wait().unwrap().is_none() {
        assert!(Instant::now() < deadline);
        std::thread::sleep(Duration::from_millis(10));
    }
    assert!(child.0.wait().unwrap().success());
    check();
}
