//! Static recompiler library shared by the rpxrecomp CLI and test generators.

pub mod analysis;
pub mod arm;
pub mod bundle;
pub mod cache;
pub mod cemu_patch;
pub mod compiler;
pub mod emit;
pub mod emit_llvm;
mod emit_tables;
mod exception;
pub mod iosu;
pub mod ir;
pub mod mods;
pub mod nand;
pub mod nus;
pub mod output;
pub mod overrides;
pub mod package;
mod parallel;
pub mod platform;
pub mod ppc;
pub mod rpx;
mod sha1;
pub mod sha256;
pub mod title;

use std::os::unix::process::CommandExt;
use std::path::Path;
use std::process::Command;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

static INTERRUPTED: AtomicBool = AtomicBool::new(false);

/// Makes the signals that stop a build end it with an error, so that its files are removed.
pub fn handle_interrupts() {
    extern "C" fn interrupt(_: libc::c_int) {
        INTERRUPTED.store(true, Ordering::Relaxed);
    }
    let handler = interrupt as extern "C" fn(libc::c_int);
    for signal in [libc::SIGINT, libc::SIGTERM, libc::SIGHUP] {
        // SAFETY: the handler only stores to an atomic.
        unsafe { libc::signal(signal, handler as libc::sighandler_t) };
    }
}

fn interrupted() -> bool {
    INTERRUPTED.load(Ordering::Relaxed)
}

// Peak compile RSS measured at ~624 MiB for host C++, more than for generated code; budget 1 GiB/job.
const KIB_PER_JOB: u64 = 1024 * 1024;

fn parse_meminfo_kib(text: &str) -> Option<u64> {
    let mut total = None;
    for line in text.lines() {
        let mut parts = line.split_whitespace();
        match parts.next() {
            Some("MemAvailable:") => {
                if let Some(value) = parts.next().and_then(|v| v.parse().ok()) {
                    return Some(value);
                }
            }
            Some("MemTotal:") => total = parts.next().and_then(|v| v.parse().ok()),
            _ => {}
        }
    }
    total
}

fn cap_jobs(cpus: usize, mem_kib: Option<u64>) -> usize {
    let cpus = cpus.max(1);
    match mem_kib {
        Some(kib) if kib > 0 => cpus.min((kib / KIB_PER_JOB).max(1) as usize),
        _ => cpus,
    }
}

fn build_jobs() -> usize {
    if let Ok(text) = std::env::var("JOBS")
        && let Ok(n) = text.trim().parse::<usize>()
        && n > 0
    {
        return n;
    }
    let cpus = std::thread::available_parallelism().map_or(4, |n| n.get());
    let mem_kib = std::fs::read_to_string("/proc/meminfo")
        .ok()
        .as_deref()
        .and_then(parse_meminfo_kib);
    cap_jobs(cpus, mem_kib)
}

pub fn run_make(dir: &Path, target: &str) -> Result<(), String> {
    make_bundle(dir, target, false, None)
}

fn make_bundle(
    dir: &Path,
    target: &str,
    skip_host: bool,
    build_root: Option<&Path>,
) -> Result<(), String> {
    let jobs = build_jobs();
    let mut command = Command::new("make");
    if let Some(root) = build_root {
        // Make changes directory before resolving the host path for the launcher.
        let root = std::path::absolute(root).map_err(|e| format!("{}: {e}", root.display()))?;
        command.env("CAFE_BUILD_ROOT", root);
    }
    if skip_host {
        command.env("RPX_SKIP_HOST", "1");
    }
    if let Some(root) = package::root() {
        // A package brings its own compiler and has no sources for the host.
        let path = package::tools_path(&root, std::env::var_os("PATH"));
        command
            .env("PATH", path)
            .env("RPX_SKIP_HOST", "1")
            .env("CAFE", package::program(&root));
    }
    let mut make = command
        .arg("-C")
        .arg(dir)
        .args(["-f", "Makefile", target])
        .arg(format!("JOBS={jobs}"))
        .arg(format!("-j{jobs}"))
        // Its own group, so that stopping it stops the compilers too.
        .process_group(0)
        .spawn()
        .map_err(|e| format!("make: {e}"))?;
    let status = loop {
        if interrupted() {
            // SAFETY: make has not been waited for, so its ID is still its own.
            unsafe { libc::kill(-(make.id() as libc::pid_t), libc::SIGTERM) };
            let _ = make.wait();
            return Err("build interrupted".into());
        }
        match make.try_wait().map_err(|e| format!("make: {e}"))? {
            Some(status) => break status,
            None => std::thread::sleep(Duration::from_millis(20)),
        }
    };
    if !status.success() {
        return Err(format!("make: {status}"));
    }
    Ok(())
}

#[cfg(test)]
pub(crate) mod tests {
    use super::{cap_jobs, parse_meminfo_kib};
    use crate::title;
    use std::process::Command;

    #[test]
    fn meminfo_prefers_available_over_total() {
        let sample = "MemTotal:       32768000 kB\nMemFree:         1000000 kB\nMemAvailable:    6291456 kB\n";
        assert_eq!(parse_meminfo_kib(sample), Some(6_291_456));
    }

    #[test]
    fn meminfo_falls_back_to_total() {
        let sample = "MemTotal:        4194304 kB\nMemFree:         1000000 kB\n";
        assert_eq!(parse_meminfo_kib(sample), Some(4_194_304));
        assert_eq!(parse_meminfo_kib("Buffers: 1234 kB\n"), None);
    }

    #[test]
    fn jobs_capped_by_ram_and_cpu() {
        assert_eq!(cap_jobs(16, Some(6 * 1024 * 1024)), 6);
        assert_eq!(cap_jobs(4, Some(32 * 1024 * 1024)), 4);
        assert_eq!(cap_jobs(16, Some(512 * 1024)), 1);
        assert_eq!(cap_jobs(8, None), 8);
    }

    /// Builds `ir` as bundles are built, links it with tests/ir_host.cpp and the C++ `source`, which can call
    /// every fn_ function of the IR, and runs the program. `march` is empty for this machine's best level.
    pub(crate) fn run_ir_at(march: &str, ir: &str, source: &str) {
        const ROOT: &str = env!("CARGO_MANIFEST_DIR");
        let scratch = title::Staging::new(&std::env::temp_dir().join("ir")).unwrap();
        let dir = &scratch.path;
        std::fs::write(dir.join("code.ll"), ir).unwrap();
        let mut text = String::from("#include \"ir_host.h\"\nextern \"C\" {\n");
        for line in ir.lines().filter(|line| line.starts_with("define ")) {
            let name = line.split_once('@').unwrap().1.split_once('(').unwrap().0;
            if name.starts_with("fn_") {
                text += &format!("void {name}(PPCContext *c);\n");
            }
        }
        text += "}\n";
        text += source;
        std::fs::write(dir.join("main.cpp"), text).unwrap();
        let run = |command: &mut Command| {
            let out = command.current_dir(dir).output().unwrap();
            assert!(
                out.status.success(),
                "{command:?}: {}\n{}",
                out.status,
                String::from_utf8_lossy(&out.stderr)
            );
        };
        let mut make = Command::new("make");
        make.env_remove("MAKEFLAGS").args([
            "-f",
            &format!("{ROOT}/runtime/recomp.mk"),
            &format!("RUNTIME={ROOT}/runtime"),
            "RPX_INNER=1",
            "code.o",
        ]);
        if !march.is_empty() {
            make.arg(format!("MARCH=-march={march}"));
        }
        run(&mut make);
        run(Command::new("c++")
            .args([
                "-std=c++20",
                "-O1",
                "-w",
                "-frounding-math",
                "-ffp-contract=off",
            ])
            .arg(format!("-I{ROOT}/tests"))
            .args(["main.cpp", &format!("{ROOT}/tests/ir_host.cpp"), "code.o"])
            .args(["-pthread", "-o", "test"]));
        run(Command::new("timeout").arg("60").arg(dir.join("test")));
    }

    pub(crate) fn run_ir(ir: &str, source: &str) {
        run_ir_at("", ir, source);
    }
}
