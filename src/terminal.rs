// SPDX-License-Identifier: BSD-2-Clause
use crate::{Collector, Result, View, probe};
use libc::{
    SIGHUP, SIGINT, SIGPIPE, SIGQUIT, SIGTERM, SIGTSTP, SIGWINCH, STDIN_FILENO, STDOUT_FILENO,
};
use std::ffi::CStr;
use std::io;
use std::mem::{size_of, zeroed};
use std::ptr::{null, null_mut};
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering::Relaxed};
use std::time::{Duration, Instant};

static QUIT: AtomicI32 = AtomicI32::new(0);
static SUSPEND: AtomicBool = AtomicBool::new(false);

extern "C" fn handle(sig: i32) {
    match sig {
        SIGTSTP => SUSPEND.store(true, Relaxed),
        SIGWINCH => (),
        _ => QUIT.store(sig, Relaxed),
    }
}

pub fn interrupted() -> bool {
    QUIT.load(Relaxed) != 0 || SUSPEND.load(Relaxed)
}

pub fn propagate_interrupt() {
    let sig = QUIT.load(Relaxed);
    if sig != 0 {
        unsafe {
            libc::signal(sig, libc::SIG_DFL);
            libc::raise(sig);
        }
        std::process::exit(128 + sig);
    }
}

pub fn system() -> Result<String> {
    unsafe {
        let mut host = zeroed();
        if libc::uname(&mut host) != 0 || CStr::from_ptr(host.sysname.as_ptr()) != c"FreeBSD" {
            return Err("live sampling requires FreeBSD with OpenZFS");
        }
        let release = CStr::from_ptr(host.release.as_ptr()).to_string_lossy();
        Ok(format!(
            "FreeBSD {:.16}",
            release.split('-').next().unwrap()
        ))
    }
}

pub struct Signals {
    blocked: libc::sigset_t,
    waiting: libc::sigset_t,
    original: libc::sigset_t,
}

impl Signals {
    pub fn install(once: bool) -> Result<Self> {
        unsafe {
            let mut original = zeroed();
            if libc::sigprocmask(libc::SIG_BLOCK, null(), &mut original) < 0 {
                return Err("cannot read signal mask");
            }
            let mut waiting = original;
            let mut blocked = original;
            let mut action: libc::sigaction = zeroed();
            action.sa_sigaction = handle as *const () as usize;
            libc::sigemptyset(&mut action.sa_mask);
            for sig in [SIGINT, SIGQUIT, SIGHUP, SIGTERM, SIGTSTP, SIGWINCH, SIGPIPE] {
                if once && matches!(sig, SIGTSTP | SIGWINCH | SIGPIPE) {
                    continue;
                }
                let mut old: libc::sigaction = zeroed();
                if libc::sigaction(sig, null(), &mut old) < 0
                    || (old.sa_sigaction != libc::SIG_IGN
                        && libc::sigaction(sig, &action, null_mut()) < 0)
                {
                    return Err("cannot install signal handler");
                }
                libc::sigaddset(&mut blocked, sig);
                libc::sigdelset(&mut waiting, sig);
            }
            // Hold resize notifications until ppoll, including while paused.
            if !once {
                let mut active = waiting;
                libc::sigaddset(&mut active, SIGWINCH);
                if libc::sigprocmask(libc::SIG_SETMASK, &active, null_mut()) < 0 {
                    return Err("cannot block terminal signals");
                }
            }
            Ok(Self {
                blocked,
                waiting,
                original,
            })
        }
    }

    fn masked<T>(&self, f: impl FnOnce() -> T) -> T {
        unsafe {
            let mut previous = zeroed();
            libc::sigprocmask(libc::SIG_SETMASK, &self.blocked, &mut previous);
            let result = f();
            libc::sigprocmask(libc::SIG_SETMASK, &previous, null_mut());
            result
        }
    }

    fn key(&self, deadline: Option<Instant>) -> Result<Option<u8>> {
        let timeout = deadline.map(|t| {
            let left = t.saturating_duration_since(Instant::now());
            libc::timespec {
                tv_sec: left.as_secs() as _,
                tv_nsec: left.subsec_nanos() as _,
            }
        });
        let mut input = libc::pollfd {
            fd: STDIN_FILENO,
            events: libc::POLLIN,
            revents: 0,
        };
        // Atomically unblock at the wait so a signal can't strand a paused view.
        let ready = self.masked(|| {
            if interrupted() {
                return Ok(false);
            }
            let n = unsafe {
                libc::ppoll(
                    &mut input,
                    1,
                    timeout.as_ref().map_or(null(), |t| t),
                    &self.waiting,
                )
            };
            if n < 0 && io::Error::last_os_error().kind() != io::ErrorKind::Interrupted {
                return Err("cannot wait for input");
            }
            Ok(n > 0)
        })?;
        if !ready || interrupted() {
            return Ok(None);
        }
        let mut key = 0u8;
        let n = unsafe { libc::read(STDIN_FILENO, (&mut key as *mut u8).cast(), 1) };
        Ok(Some(if n == 1 { key } else { b'q' }))
    }
}

impl Drop for Signals {
    fn drop(&mut self) {
        unsafe {
            libc::sigprocmask(libc::SIG_SETMASK, &self.original, null_mut());
        }
    }
}

// A self-sent SIGTSTP can stop an orphaned group on FreeBSD. Only suspend
// when a process outside this group in the same session can resume us.
fn can_suspend() -> bool {
    unsafe {
        let mib = [
            libc::CTL_KERN,
            libc::KERN_PROC,
            libc::KERN_PROC_PID,
            libc::getpid(),
        ];
        let mut info: libc::kinfo_proc = zeroed();
        let mut length = size_of::<libc::kinfo_proc>();
        libc::sysctl(
            mib.as_ptr(),
            4,
            (&mut info as *mut libc::kinfo_proc).cast(),
            &mut length,
            null(),
            0,
        ) == 0
            && length == size_of::<libc::kinfo_proc>()
            && info.ki_jobc > 0
    }
}

fn suspend() -> Result<()> {
    unsafe {
        let mut old = zeroed();
        let mut action: libc::sigaction = zeroed();
        action.sa_sigaction = libc::SIG_DFL;
        if libc::sigaction(SIGTSTP, &action, &mut old) < 0 {
            return Err("cannot suspend dashboard");
        }
        SUSPEND.store(false, Relaxed);
        let ok = QUIT.load(Relaxed) != 0 || libc::raise(SIGTSTP) == 0;
        if libc::sigaction(SIGTSTP, &old, null_mut()) < 0 || !ok {
            return Err("cannot suspend dashboard");
        }
    }
    Ok(())
}

// Use blocking writes without stdio's line buffering or automatic EINTR retry.
pub fn write(text: &str) -> Result<()> {
    let mut bytes = text.as_bytes();
    while !bytes.is_empty() {
        let n = unsafe { libc::write(STDOUT_FILENO, bytes.as_ptr().cast(), bytes.len()) };
        if n <= 0 {
            return Err("cannot write dashboard");
        }
        bytes = &bytes[n as usize..];
    }
    Ok(())
}

struct Terminal<'a> {
    saved: libc::termios,
    signals: &'a Signals,
}

impl<'a> Terminal<'a> {
    fn enter(signals: &'a Signals) -> Result<Self> {
        unsafe {
            let mut saved = zeroed();
            if libc::tcgetattr(STDIN_FILENO, &mut saved) < 0 {
                return Err("cannot read terminal settings");
            }
            let mut mode = saved;
            mode.c_lflag &= !(libc::ECHO | libc::ICANON);
            // A tty signal can flush the key after ppoll reports it ready.
            mode.c_cc[libc::VMIN] = 0;
            mode.c_cc[libc::VTIME] = 0;
            if libc::tcsetattr(STDIN_FILENO, libc::TCSADRAIN, &mode) < 0 {
                return Err("cannot set terminal mode");
            }
            let guard = Self { saved, signals };
            write("\x1b[?1049h\x1b[?25l")?;
            Ok(guard)
        }
    }
}

impl Drop for Terminal<'_> {
    fn drop(&mut self) {
        self.signals.masked(|| unsafe {
            // Blocking signals alone doesn't prevent Ctrl-C/Z flushing queued output.
            let mut mode = zeroed();
            if libc::tcgetattr(STDIN_FILENO, &mut mode) == 0 {
                mode.c_lflag |= libc::NOFLSH;
                libc::tcsetattr(STDIN_FILENO, libc::TCSANOW, &mode);
            }
            libc::tcdrain(STDOUT_FILENO);
            let _ = write("\x1b[0m\x1b[?25h\x1b[?1049l");
            if libc::tcsetattr(STDIN_FILENO, libc::TCSADRAIN, &self.saved) < 0
                && libc::tcsetattr(STDIN_FILENO, libc::TCSANOW, &self.saved) < 0
            {
                eprintln!("zatop: could not restore terminal settings, run stty sane");
            }
        });
    }
}

fn resize(v: &mut View) {
    unsafe {
        let mut size: libc::winsize = zeroed();
        if libc::ioctl(STDIN_FILENO, libc::TIOCGWINSZ, &mut size) == 0
            && size.ws_col > 0
            && size.ws_row > 0
        {
            v.width = size.ws_col.into();
            v.height = size.ws_row.into();
        }
    }
}

pub fn monitor(
    signals: &Signals,
    v: &mut View,
    c: &mut Collector,
    nvme: Option<&str>,
) -> Result<()> {
    let delay = Duration::from_secs(v.delay);
    let mut screen = None;
    let mut next = None;
    while QUIT.load(Relaxed) == 0 {
        if SUSPEND.load(Relaxed) {
            if can_suspend() {
                drop(screen.take());
                next = None;
                suspend()?;
            } else {
                SUSPEND.store(false, Relaxed);
            }
            continue;
        }
        if screen.is_none() {
            let result = Terminal::enter(signals);
            if interrupted() {
                continue;
            }
            screen = Some(result?);
        }
        let now = Instant::now();
        if !v.paused && next.is_none_or(|t| now >= t) {
            if next.is_none() {
                c.previous = None;
            }
            let result = c.sample(nvme, probe::run);
            if interrupted() {
                continue;
            }
            result?;
            let target = next.unwrap_or(now) + delay;
            let after = Instant::now();
            next = Some(if target < after {
                after + delay
            } else {
                target
            });
        }
        resize(v);
        let frame = format!("\x1b[H{}\x1b[K\x1b[J", v.render(&c.data));
        if interrupted() {
            continue;
        }
        let result = write(&frame);
        if interrupted() {
            continue;
        }
        result?;
        let key = signals.key(next)?;
        if interrupted() {
            continue;
        }
        match key {
            Some(b'q' | b'Q') => break,
            Some(b'r' | b'R') => v.rebuild = !v.rebuild,
            Some(b' ') => {
                v.paused = !v.paused;
                next = None;
            }
            _ => (),
        }
    }
    Ok(())
}
