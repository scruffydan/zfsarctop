// SPDX-License-Identifier: BSD-2-Clause
use crate::terminal::interrupted;
use std::io::{self, ErrorKind, Read};
use std::os::unix::process::CommandExt;
use std::process::{Command, Stdio};

pub fn setup() -> crate::Result<()> {
    unsafe {
        // Some launchers ignore SIGCHLD. We need the probe's exit status.
        if libc::signal(libc::SIGCHLD, libc::SIG_DFL) == libc::SIG_ERR {
            return Err("cannot reset SIGCHLD");
        }
        // If we kill timeout and its child together, adopt the child ourselves.
        if libc::procctl(
            libc::P_PID,
            0,
            libc::PROC_REAP_ACQUIRE,
            std::ptr::null_mut(),
        ) < 0
            && io::Error::last_os_error().raw_os_error() != Some(libc::EBUSY)
        {
            return Err("cannot acquire child reaper");
        }
    }
    Ok(())
}

pub fn run(args: &[&str]) -> io::Result<String> {
    if interrupted() {
        return Err(ErrorKind::Interrupted.into());
    }
    // Run only absolute base-system paths, including for privileged SMART reads.
    let mut command = Command::new("/usr/bin/timeout");
    command
        .args(["-s", "KILL", "4"])
        .args(args)
        .env_clear()
        .env("LC_ALL", "C")
        .env("PATH", "/sbin:/usr/sbin:/bin:/usr/bin")
        .process_group(0)
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .stdout(Stdio::piped());
    // The child may inherit blocked signals. Only async-signal-safe operations here.
    unsafe {
        command.pre_exec(|| {
            let mut empty = std::mem::zeroed();
            libc::sigemptyset(&mut empty);
            if libc::sigprocmask(libc::SIG_SETMASK, &empty, std::ptr::null_mut()) < 0 {
                return Err(io::Error::last_os_error());
            }
            Ok(())
        });
    }
    let mut child = command.spawn()?;
    let mut pipe = child.stdout.take().unwrap();
    let mut data = Vec::new();
    let mut buf = [0; 8192];
    // read_to_end would silently retry interrupted reads until the timeout.
    let result = loop {
        if interrupted() {
            break Err(ErrorKind::Interrupted);
        }
        match pipe.read(&mut buf) {
            Ok(0) => break Ok(()),
            Ok(n) => data.extend_from_slice(&buf[..n]),
            Err(e) if e.kind() == ErrorKind::Interrupted => continue,
            Err(e) => break Err(e.kind()),
        }
    };
    drop(pipe);
    if result.is_err() || interrupted() {
        // The unreaped leader still owns this pid. Reap the whole group before
        // returning control to the shell, even on a second interrupt.
        let group = -(child.id() as i32);
        unsafe {
            libc::kill(group, libc::SIGKILL);
        }
        child.wait()?;
        while unsafe { libc::waitpid(group, std::ptr::null_mut(), 0) } > 0
            || io::Error::last_os_error().kind() == ErrorKind::Interrupted
        {}
        return Err(result.err().unwrap_or(ErrorKind::Interrupted).into());
    }
    let status = child.wait()?;
    if interrupted() {
        return Err(ErrorKind::Interrupted.into());
    }
    match status.code() {
        Some(0) if !data.is_empty() && !data.contains(&0) => {
            String::from_utf8(data).map_err(|_| ErrorKind::InvalidData.into())
        }
        Some(124) => Err(ErrorKind::TimedOut.into()),
        Some(126) => Err(ErrorKind::PermissionDenied.into()),
        Some(127) => Err(ErrorKind::NotFound.into()),
        _ => Err(ErrorKind::Other.into()),
    }
}
