//! Operations on an installed console, shared by Cafe and the command line.
//! The compiler also accepts standalone inputs without a console or a runtime build.

use crate::{compiler::PowerPc, nand, package, title};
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
            build_root: Some(self.output.clone()),
            mods_dirs: vec![self.mods.clone()],
            use_nand: true,
            ..PowerPc::default()
        };
        compiler.title(&title, Some(self.output.join(format!("bundles/{id:016x}"))))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::overrides::tests::{coreinit_exports, tcl_exports};
    use crate::rpx::tests::module_with_exports;
    use std::fs;

    #[test]
    fn build_an_installed_game_with_its_update_into_a_separate_build_root() {
        let scratch = title::Staging::new(&env::temp_dir().join("console")).unwrap();
        let console = Console {
            nand: scratch.path.join("nand"),
            output: scratch.path.join("build tree"),
            mods: scratch.path.join("mods"),
        };
        let games = console.nand.join("mlc/usr/title");
        let base = games.join("00050000/12345678/code");
        let update = games.join("0005000e/12345678/code");
        let system = console.nand.join("slc/title/00050010/1000400a/code");
        for folder in [&base, &update, &system] {
            fs::create_dir_all(folder).unwrap();
        }
        let program = module_with_exports(&[]);
        fs::write(base.join("game.rpx"), b"superseded").unwrap();
        fs::write(update.join("game.rpx"), &program).unwrap();
        fs::write(system.join("gx2.rpl"), &program).unwrap();
        for (name, module) in [("coreinit", coreinit_exports()), ("tcl", tcl_exports())] {
            fs::write(
                system.join(format!("{name}.rpl")),
                module_with_exports(&module.exports),
            )
            .unwrap();
        }

        fs::write(&console.mods, "").unwrap();
        let error = console.build_game(0x0005_0000_1234_5678).unwrap_err();
        assert!(
            error.contains("the mods folder ") && error.contains(" cannot be read"),
            "{error}"
        );
        fs::remove_file(&console.mods).unwrap();

        console.build_game(0x0005_0000_1234_5678).unwrap();
        let bundle = console.output.join("bundles/0005000012345678");
        assert!(
            fs::read(bundle.join("game.so"))
                .unwrap()
                .starts_with(b"\x7fELF")
        );
        let sources = fs::read_to_string(bundle.join("game.sources")).unwrap();
        assert!(
            sources
                .lines()
                .next()
                .unwrap()
                .ends_with("0005000e/12345678/code/game.rpx")
        );
        for name in ["gx2.rpl", "tcl.rpl", "coreinit.rpl"] {
            assert!(sources.lines().any(|line| line.ends_with(name)));
        }
        let launcher = fs::read_to_string(bundle.join("game")).unwrap();
        assert!(launcher.contains(console.output.join("host/cafe").to_str().unwrap()));
        assert!(!console.output.join("host").exists() && !bundle.join("vol").exists());
    }
}
