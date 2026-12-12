//! Static recompiler library shared by the rpxrecomp CLI and test generators.

pub mod analysis;
pub mod arm;
pub mod emit;
mod exception;
pub mod iosu;
pub mod nand;
pub mod output;
pub mod overrides;
pub mod ppc;
pub mod rpx;
pub mod title;

use std::path::Path;
use std::process::Command;

pub fn run_make(dir: &Path, target: &str) -> Result<(), String> {
    let jobs = std::thread::available_parallelism().map_or(4, |n| n.get());
    let status = Command::new("make")
        .arg("-C")
        .arg(dir)
        .args(["-f", "Makefile", target])
        .arg(format!("-j{jobs}"))
        .status()
        .map_err(|e| format!("make: {e}"))?;
    if !status.success() {
        return Err(format!("make: {status}"));
    }
    Ok(())
}

#[cfg(test)]
pub(crate) mod tests {
    use crate::title;
    use std::process::Command;

    pub(crate) fn run_c(source: &str) {
        let scratch = title::Staging::new(&std::env::temp_dir().join("test")).unwrap();
        let file = scratch.path.join("test.c");
        let binary = scratch.path.join("test");
        std::fs::write(&file, source).unwrap();
        assert!(
            Command::new("cc")
                .args(["-std=gnu2x", "-O1", "-w", "-I"])
                .arg(concat!(env!("CARGO_MANIFEST_DIR"), "/runtime"))
                .arg(file)
                .arg("-o")
                .arg(&binary)
                .arg("-lm")
                .status()
                .unwrap()
                .success()
        );
        assert!(Command::new(binary).status().unwrap().success());
    }
}
