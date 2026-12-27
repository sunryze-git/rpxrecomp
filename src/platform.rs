//! Operations on an installed console, shared by Cafe and the command line.
//! The compiler also accepts standalone inputs without a console or a runtime build.

use crate::{compiler::PowerPc, nand, overrides::Coreinit, package, title};
use std::env;
use std::path::{Path, PathBuf};

pub struct Console {
    pub nand: PathBuf,
    /// The directory holding root, iosu and bundles, separate from persistent storage.
    pub output: PathBuf,
    pub mods: PathBuf,
}

fn variable(name: &str) -> Option<PathBuf> {
    env::var_os(name)
        .filter(|s| !s.is_empty())
        .map(PathBuf::from)
}

/// The source build tree, or the writable cache of a packaged installation.
pub fn build_root() -> Result<PathBuf, String> {
    if let Some(path) = variable("CAFE_BUILD_ROOT") {
        return Ok(path);
    }
    if package::root().is_none() {
        return Ok(PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("build/recomp"));
    }
    let cache = variable("XDG_CACHE_HOME")
        .filter(|p| p.is_absolute())
        .or_else(|| {
            variable("HOME")
                .filter(|p| p.is_absolute())
                .map(|p| p.join(".cache"))
        })
        .ok_or("cannot find the cache directory; set CAFE_BUILD_ROOT")?;
    Ok(cache.join("rpxrecomp/recomp"))
}

impl Console {
    pub fn open(nand: Option<PathBuf>, output: Option<PathBuf>) -> Result<Self, String> {
        let nand = nand
            .or_else(|| variable("RECOMP_NAND"))
            .map_or_else(nand::default_root, Ok)?;
        let output = output.map_or_else(build_root, Ok)?;
        let mods = variable("RECOMP_MODS_DIR").unwrap_or_else(|| nand.join("mods"));
        Ok(Self { nand, output, mods })
    }

    pub fn install(&self, source: &Path) -> Result<nand::Installation, String> {
        nand::install_title(source, &self.nand)
    }

    /// Rebuild the base game, overlaying its installed update and enabled code mods.
    /// This never rebuilds a frontend or writes a private copy of the console storage.
    pub fn build_game(&self, id: u64) -> Result<(), String> {
        if id >> 32 != 0x0005_0000 {
            return Err(format!("{id:016x}: expected a game ID"));
        }
        let storage = self.nand.join("mlc");
        let directory = storage.join(format!("usr/title/00050000/{:08x}", id as u32));
        let title = title::Title::open(&directory)?;
        if title.id != id {
            return Err(format!(
                "{}: expected {id:016x}, found {:016x}",
                directory.display(),
                title.id
            ));
        }
        let compiler = PowerPc {
            storage: Some(storage),
            mods_dirs: self
                .mods
                .is_dir()
                .then(|| self.mods.clone())
                .into_iter()
                .collect(),
            coreinit: Some(Some(Coreinit::All)),
            real_gx2: Some(true),
            use_nand: true,
            ..PowerPc::default()
        };
        compiler.title(&title, Some(self.output.join(format!("bundles/{id:016x}"))))
    }
}
