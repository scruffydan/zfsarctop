// SPDX-License-Identifier: BSD-2-Clause
mod probe;
mod stats;
mod terminal;
mod view;

use stats::Collector;
use std::{
    env,
    io::{self, IsTerminal},
    process::ExitCode,
};
use view::View;

const USAGE: &str = "Usage: zatop [-1] [-h] [-r] [-d seconds] [-n controller]
  -1  print a single plain-text report
  -d  refresh interval in seconds (1-60, default 2)
  -n  include SMART for a controller such as nvme0
  -r  show persistent L2ARC rebuild counters
Keys: Space pause/resume, R toggle rebuild stats, Q quit";

type Result<T> = std::result::Result<T, &'static str>;

fn options(mut args: impl Iterator<Item = String>) -> Result<Option<(View, Option<String>)>> {
    let mut view = View {
        width: 80,
        height: 24,
        delay: 2,
        ..View::default()
    };
    let mut nvme = None;
    while let Some(arg) = args.next() {
        if arg == "--" {
            if args.next().is_some() {
                return Err(USAGE);
            }
            break;
        }
        if arg == "--help" {
            return Ok(None);
        }
        let flags = arg
            .strip_prefix("--")
            .or_else(|| arg.strip_prefix('-'))
            .filter(|s| !s.is_empty())
            .ok_or(USAGE)?;
        let mut flags = flags.chars();
        while let Some(flag) = flags.next() {
            match flag {
                'h' => return Ok(None),
                '1' | 'r' => {
                    let target = if flag == '1' {
                        &mut view.once
                    } else {
                        &mut view.rebuild
                    };
                    *target = true;
                    if let Some(value) = flags.as_str().strip_prefix('=') {
                        *target = match value {
                            "1" | "t" | "T" | "true" | "True" | "TRUE" => true,
                            "0" | "f" | "F" | "false" | "False" | "FALSE" => false,
                            _ => return Err(USAGE),
                        };
                        break;
                    }
                }
                'd' | 'n' => {
                    let value = if flags.as_str().is_empty() {
                        args.next().ok_or(USAGE)?
                    } else {
                        flags.as_str().to_owned()
                    };
                    let value = value.strip_prefix('=').unwrap_or(&value);
                    if flag == 'd' {
                        view.delay = value
                            .trim_start()
                            .parse()
                            .ok()
                            .filter(|v| (1..=60).contains(v))
                            .ok_or("expected an interval from 1 to 60 seconds")?;
                    } else {
                        if !value
                            .strip_prefix("nvme")
                            .is_some_and(|n| !n.is_empty() && n.bytes().all(|b| b.is_ascii_digit()))
                        {
                            return Err("expected a controller name such as nvme0");
                        }
                        nvme = Some(value.into());
                    }
                    break;
                }
                _ => return Err(USAGE),
            }
        }
    }
    Ok(Some((view, nvme)))
}

fn run() -> Result<()> {
    let args = env::args_os()
        .skip(1)
        .map(|arg| arg.to_string_lossy().into_owned());
    let Some((mut v, nvme)) = options(args)? else {
        return terminal::write(&format!("{USAGE}\n")).map_err(|_| "cannot write help");
    };
    v.system = terminal::system()?;
    v.once |= !io::stdin().is_terminal()
        || !io::stdout().is_terminal()
        || env::var_os("TERM").is_some_and(|t| t == "dumb");
    v.color = !v.once && env::var_os("NO_COLOR").is_none_or(|s| s.is_empty());
    let mut collector = Collector::default();
    probe::setup()?;
    let signals = terminal::Signals::install(v.once)?;
    if v.once {
        let report = collector
            .sample(nvme.as_deref(), probe::run)
            .and_then(|()| {
                let report = v.render(&collector.data);
                terminal::propagate_interrupt();
                terminal::write(&report).map_err(|_| "cannot write report")
            });
        terminal::propagate_interrupt();
        report
    } else {
        terminal::monitor(&signals, &mut v, &mut collector, nvme.as_deref())
    }
}

fn main() -> ExitCode {
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(error) => {
            eprintln!("zatop: {error}");
            ExitCode::FAILURE
        }
    }
}
