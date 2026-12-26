// SPDX-License-Identifier: BSD-2-Clause
use std::io::{self, ErrorKind};
use std::time::{Duration, Instant};

pub const HISTORY: usize = 30;

#[derive(Default)]
pub struct Counters(Vec<(String, Option<u64>)>);

impl Counters {
    pub fn get(&self, key: &str) -> Option<u64> {
        // The last occurrence wins, even if it was malformed.
        self.0.iter().rev().find(|(k, _)| k == key)?.1
    }
}

#[derive(Default)]
pub struct Snapshot {
    pub clock: String,
    pub stats: Counters,
    pub reads: Vec<f64>,
    pub writes: Vec<f64>,
    pub capacity: Option<u64>,
    pub pools: String,
    pub smart: String,
}

#[derive(Default)]
pub struct Collector {
    pub data: Snapshot,
    pub previous: Option<Instant>,
    health_due: Option<Instant>,
    capacity_due: Option<Instant>,
    smart_due: Option<Instant>,
}

fn number(text: &str) -> Option<u64> {
    // Rust's unsigned parser also accepts a leading plus.
    if text.starts_with('+') {
        return None;
    }
    text.parse().ok()
}

fn arc(text: &str) -> Result<Counters, &'static str> {
    let mut stats = Counters::default();
    for line in text.lines() {
        if let Some((key, value)) = line
            .strip_prefix("kstat.zfs.misc.arcstats.")
            .and_then(|s| s.split_once(':'))
        {
            stats.0.push((key.into(), number(value.trim())));
        }
    }
    stats.get("size").ok_or("missing ARC counter size")?;
    stats.get("hits").ok_or("missing ARC counter hits")?;
    stats.get("misses").ok_or("missing ARC counter misses")?;
    Ok(stats)
}

// Only indented devices following a cache heading contribute, across all pools.
// A partial total would make the utilization bar misleading.
fn capacity(table: &str) -> Option<u64> {
    let mut total = 0_u64;
    let mut cache = false;
    for line in table.lines() {
        let mut fields = line.split_ascii_whitespace();
        let Some(name) = fields.next() else { continue };
        if !line.starts_with([' ', '\t']) {
            cache = name == "cache";
        } else if cache {
            total = total
                .checked_add(number(fields.next()?)?)?
                .checked_add(number(fields.next()?)?)?;
        }
    }
    (total > 0).then_some(total)
}

fn health(text: &str) -> String {
    let mut pools = Vec::new();
    for line in text.lines() {
        let mut fields = line.split_ascii_whitespace();
        if let (Some(pool), Some(state), None) = (fields.next(), fields.next(), fields.next()) {
            pools.push(format!("{pool} {state}"));
        }
    }
    if pools.is_empty() {
        "Pool status unavailable".into()
    } else {
        pools.join("   ")
    }
}

// smart supplies a whitespace-free token. We keep the C locale so strtod reads '.'.
fn celsius(token: &str) -> Option<f64> {
    // Exclude the extra hexadecimal and NaN payload syntax accepted by strtod.
    if token.is_empty() || token.contains(['x', 'X', '(']) {
        return None;
    }
    let text = std::ffi::CString::new(token).ok()?;
    let mut end = std::ptr::null_mut();
    // strtod returns a pointer into this NUL-terminated string.
    let value = unsafe { libc::strtod(text.as_ptr(), &mut end) };
    (end == text.as_ptr().wrapping_add(token.len()).cast_mut()).then_some(value)
}

fn smart(controller: &str, text: &str) -> String {
    // Indented keys in Critical Warning State are flags, not measurements.
    let value = |name: &str| {
        text.lines()
            .find_map(|line| line.strip_prefix(name))
            .and_then(|s| s.split_ascii_whitespace().next())
    };
    let temp = text
        .lines()
        .find_map(|line| line.strip_prefix("Temperature:"))
        .and_then(|s| s.split_once(" K, "))
        .and_then(|(_, c)| c.split_whitespace().next())
        .and_then(celsius);
    let wear = value("Percentage used:");
    let errors = value("Media errors:");
    if temp.is_none() && wear.is_none() && errors.is_none() {
        return format!("{controller}  SMART unavailable (check device and permissions)");
    }
    let percent = |v: Option<&str>| v.map_or_else(|| "-".into(), |v| format!("{v}%"));
    let temp = temp.map_or_else(|| "-".into(), |v| format!("{v:.1} C"));
    format!(
        "{controller}  {temp}   Wear {}   Spare {}   Media errors {}",
        percent(wear),
        percent(value("Available spare:")),
        errors.unwrap_or("-")
    )
}

fn rate(points: &mut Vec<f64>, old: Option<u64>, new: Option<u64>, seconds: f64) {
    let delta = new.zip(old).and_then(|(n, o)| n.checked_sub(o));
    let Some(delta) = delta.filter(|_| seconds > 0.0) else {
        points.clear();
        return;
    };
    if points.len() == HISTORY {
        points.remove(0);
    }
    points.push(delta as f64 / seconds);
}

fn local_time() -> String {
    unsafe {
        let now = libc::time(std::ptr::null_mut());
        let mut t = std::mem::zeroed();
        libc::localtime_r(&now, &mut t);
        format!("{:02}:{:02}:{:02}", t.tm_hour, t.tm_min, t.tm_sec)
    }
}

impl Collector {
    pub fn sample(
        &mut self,
        nvme: Option<&str>,
        mut probe: impl FnMut(&[&str]) -> io::Result<String>,
    ) -> Result<(), &'static str> {
        let raw = probe(&["/sbin/sysctl", "kstat.zfs.misc.arcstats"]);
        let raw = raw.map_err(|e| match e.kind() {
            ErrorKind::Interrupted => "reading ARC counters interrupted",
            ErrorKind::TimedOut => "reading ARC counters timed out",
            ErrorKind::NotFound => "cannot find /usr/bin/timeout or /sbin/sysctl",
            ErrorKind::PermissionDenied => "cannot execute /usr/bin/timeout or /sbin/sysctl",
            _ => "cannot read ARC counters (is ZFS loaded?)",
        })?;
        let next = arc(&raw)?;
        let now = Instant::now();
        let seconds = self
            .previous
            .replace(now)
            .map_or(0.0, |t| (now - t).as_secs_f64());
        let s = &mut self.data;
        for (points, key) in [
            (&mut s.reads, "l2_read_bytes"),
            (&mut s.writes, "l2_write_bytes"),
        ] {
            rate(points, s.stats.get(key), next.get(key), seconds);
        }
        s.stats = next;
        s.clock = local_time();

        // A canceled probe keeps its last value and stays due on resume.
        let mut refresh = |due: &mut Option<Instant>, interval, args: &[&str]| {
            let now = Instant::now();
            if due.is_some_and(|t| now < t) {
                return None;
            }
            let result = probe(args);
            if matches!(&result, Err(e) if e.kind() == ErrorKind::Interrupted) {
                return None;
            }
            *due = Some(now + Duration::from_secs(interval));
            Some(result.unwrap_or_default())
        };
        let list = &["/sbin/zpool", "list", "-H", "-o", "name,health"];
        if let Some(text) = refresh(&mut self.health_due, 10, list) {
            s.pools = health(&text);
        }
        let iostat = &["/sbin/zpool", "iostat", "-pv"];
        if let Some(text) = refresh(&mut self.capacity_due, 10, iostat) {
            s.capacity = capacity(&text);
        }
        if let Some(device) = nvme {
            let log = &["/sbin/nvmecontrol", "logpage", "-p", "2", device];
            if let Some(text) = refresh(&mut self.smart_due, 60, log) {
                s.smart = smart(device, &text);
            }
        }
        Ok(())
    }
}

#[cfg(test)]
#[path = "tests.rs"]
mod tests;
