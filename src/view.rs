// SPDX-License-Identifier: BSD-2-Clause
use crate::stats::{HISTORY, Snapshot};

#[derive(Default)]
pub struct View {
    pub width: usize,
    pub height: usize,
    pub delay: u64,
    pub system: String,
    pub once: bool,
    pub paused: bool,
    pub rebuild: bool,
    pub color: bool,
}

fn scaled(mut n: f64, base: f64, units: &[&str]) -> String {
    for (i, unit) in units.iter().enumerate() {
        if n < base {
            return if i == 0 {
                format!("{n:.0}{unit}")
            } else {
                format!("{n:.2}{unit}")
            };
        }
        n /= base;
    }
    "-".into()
}

fn bytes(n: f64) -> String {
    scaled(
        n,
        1024.0,
        &[" B", " KiB", " MiB", " GiB", " TiB", " PiB", " EiB"],
    )
}

fn size(n: Option<u64>) -> String {
    n.map_or_else(|| "-".into(), |n| bytes(n as f64))
}

fn count(n: Option<u64>) -> String {
    n.map_or_else(
        || "-".into(),
        |n| scaled(n as f64, 1000.0, &["", "k", "M", "G", "T", "P", "E"]),
    )
}

fn hits(h: Option<u64>, m: Option<u64>) -> String {
    match (h, m) {
        (Some(h), Some(m)) if h != 0 || m != 0 => {
            format!("{:.2}%", 100.0 * h as f64 / (h as f64 + m as f64))
        }
        _ => "-".into(),
    }
}

fn ratio(a: Option<u64>, b: Option<u64>) -> String {
    match (a, b) {
        (Some(a), Some(b)) if b != 0 => format!("{:.2}x", a as f64 / b as f64),
        _ => "-".into(),
    }
}

fn meter(width: usize, used: Option<u64>, total: Option<u64>) -> String {
    let Some(used) = used else { return "-".into() };
    let Some(total) = total.filter(|&n| n > 0) else {
        return "Capacity unavailable".into();
    };
    let fraction = used as f64 / total as f64;
    let length = width - 10;
    let fill = ((fraction * length as f64).round() as usize).min(length);
    format!(
        "[{}{}] {:6.1}%",
        "#".repeat(fill),
        ".".repeat(length - fill),
        fraction * 100.0
    )
}

fn pair(width: usize, label: &str, value: &str) -> String {
    format!("{label}{value:>n$}", n = width - label.len())
}

fn paint(enabled: bool, style: &str, text: String) -> String {
    if enabled {
        format!("\x1b[{style}m{text}\x1b[0m")
    } else {
        text
    }
}

fn speed(n: f64) -> String {
    if n > 0.0 && n < 1.0 {
        "<1 B/s".into()
    } else {
        format!("{}/s", bytes(n))
    }
}

fn wrap(mut text: &str, width: usize) -> Vec<String> {
    let mut lines = Vec::new();
    while text.len() > width {
        let end = text.floor_char_boundary(width);
        let split = text[..end].rfind(' ').filter(|&i| i != 0).unwrap_or(end);
        lines.push(text[..split].to_string());
        text = text[split..].trim_start();
    }
    if !text.is_empty() {
        lines.push(text.into());
    }
    lines
}

impl View {
    fn panels(&self, s: &Snapshot, width: usize, rows: &mut Vec<String>) {
        let wide = width >= 76;
        let w = if wide { (width - 4) / 2 } else { width };
        let get = |k: &str| s.stats.get(k).copied();
        let field = |label, value: String| pair(w, label, &value);
        let totals = |h, m| {
            field(
                "Hits / misses",
                format!("{} / {}", count(get(h)), count(get(m))),
            )
        };
        let panels = [
            ("ARC / RAM".into(), "L2ARC / SSD".into()),
            (
                meter(w, get("size"), get("c")),
                meter(w, get("l2_asize"), s.capacity),
            ),
            (
                field("Size", size(get("size"))),
                field("Size", size(get("l2_asize"))),
            ),
            (
                field("Target", size(get("c"))),
                field("Capacity", size(s.capacity)),
            ),
            (
                field("Hit rate", hits(get("hits"), get("misses"))),
                field("Hit rate", hits(get("l2_hits"), get("l2_misses"))),
            ),
            (totals("hits", "misses"), totals("l2_hits", "l2_misses")),
            (
                field(
                    "Compression",
                    ratio(get("uncompressed_size"), get("compressed_size")),
                ),
                field("Compression", ratio(get("l2_size"), get("l2_asize"))),
            ),
            (
                field("Logical size", size(get("uncompressed_size"))),
                field("Logical size", size(get("l2_size"))),
            ),
            (
                field(
                    "Demand data hits",
                    hits(get("demand_data_hits"), get("demand_data_misses")),
                ),
                field("L2-only headers", size(get("l2_hdr_size"))),
            ),
        ];
        let mut lower = Vec::new();
        for (i, (a, b)) in panels.into_iter().enumerate() {
            let highlight = self.color && matches!(i, 0 | 1 | 4);
            let left = paint(highlight, "1;32", if wide { format!("{a:<w$}") } else { a });
            let right = paint(highlight, "1;36", b);
            if wide {
                rows.push(format!("{left}    {right}"));
            } else if self.height >= 31 || i < 5 || i == 8 {
                rows.push(left);
                lower.push(right);
            }
        }
        rows.extend(lower);
    }

    fn graphs(&self, s: &Snapshot, width: usize, available: usize, rows: &mut Vec<String>) {
        const LEVELS: [char; 9] = [' ', '▁', '▂', '▃', '▄', '▅', '▆', '▇', '█'];
        let field = ((width - 7 - HISTORY) / 2).clamp(14, 20);
        let title_width = width - 2 * field;
        let bars = title_width - 7;
        let mut title = format!("L2ARC I/O   {}s intervals", self.delay);
        if title.len() > title_width {
            title = format!("L2ARC  {}s", self.delay);
        }
        rows.push(format!(
            "{title:<title_width$}{:>field$}{:>field$}",
            "Current", "Peak"
        ));
        let height = (available.saturating_sub(1) / 2).clamp(1, 3);
        for (name, points, color) in [("Read", &s.reads, "36"), ("Write", &s.writes, "33")] {
            if name == "Write" && height > 1 && available >= 2 * height + 2 {
                rows.push(String::new());
            }
            // Scale over the full history, even when only the newest bars fit.
            let peak = points.iter().copied().reduce(f64::max);
            let current = points.last().copied().map_or_else(|| "-".into(), speed);
            let high = peak.map_or_else(|| "-".into(), speed);
            let visible = &points[points.len().saturating_sub(bars)..];
            for r in (0..height).rev() {
                let mut chart = String::new();
                for &n in visible {
                    let units = if n > 0.0 {
                        (n / peak.unwrap() * (8 * height) as f64).ceil() as usize
                    } else {
                        0
                    };
                    chart.push(LEVELS[units.saturating_sub(r * 8).min(8)]);
                }
                let (label, now, max) = if r == (height - 1) / 2 {
                    (name, current.as_str(), high.as_str())
                } else {
                    ("", "", "")
                };
                let line = format!("{label:<7}{chart:<bars$}{now:>field$}{max:>field$}");
                rows.push(paint(self.color, color, line));
            }
        }
    }

    pub fn render(&self, s: &Snapshot) -> String {
        let w = self.width.min(104);
        if w < 40 {
            return "Widen terminal or use -1".into();
        }
        let title = if self.paused { "PAUSED" } else { &self.system };
        let pools = if s.pools.chars().count() > w {
            format!("{:.n$}...", s.pools, n = w - 3)
        } else {
            s.pools.clone()
        };
        let rule = "-".repeat(w);
        let mut rows = vec![
            pair(w, &format!("zatop  {}", s.clock), title),
            pools,
            rule.clone(),
        ];
        self.panels(s, w, &mut rows);
        rows.push(rule.clone());
        let get = |key: &str| s.stats.get(key).copied();
        if self.rebuild {
            rows.push("Persistent L2ARC / rebuild counters".into());
            rows.push(pair(w, "Restored", &size(get("l2_rebuild_asize"))));
            for (label, key) in [
                ("Buffers", "l2_rebuild_bufs"),
                ("Low memory aborts", "l2_rebuild_lowmem"),
                ("I/O errors", "l2_rebuild_io_errors"),
                ("Log checksum errors", "l2_rebuild_cksum_lb_errors"),
            ] {
                rows.push(pair(w, label, &count(get(key))));
            }
        } else {
            let smart = wrap(&s.smart, w);
            if self.once {
                rows.push("L2ARC I/O totals".into());
                rows.push(pair(w, "Read", &size(get("l2_read_bytes"))));
                rows.push(pair(w, "Write", &size(get("l2_write_bytes"))));
            } else {
                let available = self.height.saturating_sub(rows.len() + smart.len() + 2);
                self.graphs(s, w, available, &mut rows);
            }
            rows.extend(smart);
        }
        if self.once {
            return rows.join("\n") + "\n";
        }
        let key = |k: &str| paint(self.color, "1", k.into());
        let action = if self.paused { "resume" } else { "pause" };
        let mode = if self.rebuild { "I/O" } else { "rebuild stats" };
        rows.push(rule);
        rows.push(format!(
            "{} {action}   {} {mode}   {} quit",
            key("Space"),
            key("R"),
            key("Q")
        ));
        if rows.len() > self.height {
            return "Resize terminal or use -1".into();
        }
        rows.join("\x1b[K\r\n")
    }
}
