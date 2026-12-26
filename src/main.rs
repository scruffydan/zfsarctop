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
        // Accept grouped short flags and the original Go -flag=value forms.
        let arg = arg.strip_prefix('-').ok_or(USAGE)?;
        let mut flags = arg.strip_prefix('-').unwrap_or(arg).chars();
        if flags.as_str().is_empty() {
            return Err(USAGE);
        }
        while let Some(flag) = flags.next() {
            let rest = flags.as_str();
            match flag {
                'h' => return Ok(None), // Help ends parsing immediately, including for --help.
                '1' | 'r' => {
                    let target = if flag == '1' {
                        &mut view.once
                    } else {
                        &mut view.rebuild
                    };
                    *target = true;
                    if let Some(value) = rest.strip_prefix('=') {
                        *target = match value {
                            "1" | "t" | "T" | "true" | "True" | "TRUE" => true,
                            "0" | "f" | "F" | "false" | "False" | "FALSE" => false,
                            _ => return Err(USAGE),
                        };
                        break;
                    }
                }
                'd' | 'n' => {
                    let arg = if rest.is_empty() {
                        args.next().ok_or(USAGE)?
                    } else {
                        rest.into()
                    };
                    let value = arg.strip_prefix('=').unwrap_or(&arg);
                    if flag == 'd' {
                        view.delay = match value.trim_start().parse() {
                            Ok(n @ 1..=60) => n,
                            _ => return Err("expected an interval from 1 to 60 seconds"),
                        };
                    } else {
                        let digits = value.strip_prefix("nvme").unwrap_or_default();
                        if digits.is_empty() || !digits.bytes().all(|b| b.is_ascii_digit()) {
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
    probe::setup()?;
    let signals = terminal::Signals::install(v.once)?;
    let mut c = Collector::default();
    if !v.once {
        return terminal::monitor(&signals, &mut v, &mut c, nvme.as_deref());
    }
    let result = c.sample(nvme.as_deref(), probe::run);
    let report = result.map(|()| v.render(&c.data));
    terminal::propagate_interrupt();
    let result = terminal::write(&report?);
    terminal::propagate_interrupt();
    result.map_err(|_| "cannot write report")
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
