//! Where builds without `-o` go. `cafe` lists the programs it finds there (runtime/core.cpp).
//!
//! Each title or program has one entry, which every build replaces, so nothing is chosen by options
//! or versions. The host checks the ABI, build ID, CPU level and original files when it loads one.

use crate::sha256;
use std::env;
use std::path::{Path, PathBuf};

/// `$XDG_CACHE_HOME/rpxrecomp/programs`, or the same under `~/.cache`, as in runtime/platform_posix.cpp.
fn programs_dir(xdg: Option<PathBuf>, home: Option<PathBuf>) -> Result<PathBuf, String> {
    let cache = xdg.filter(|dir| dir.is_absolute()).or_else(|| {
        home.filter(|dir| dir.is_absolute())
            .map(|dir| dir.join(".cache"))
    });
    Ok(cache
        .ok_or("cannot find the cache directory: set XDG_CACHE_HOME, or name an output with -o")?
        .join("rpxrecomp/programs"))
}

fn entry(name: &str) -> Result<PathBuf, String> {
    let variable = |name| env::var_os(name).map(PathBuf::from);
    Ok(programs_dir(variable("XDG_CACHE_HOME"), variable("HOME"))?.join(name))
}

pub fn title_dir(id: u64) -> Result<PathBuf, String> {
    entry(&format!("{id:016x}"))
}

/// A bare RPX has no title ID, so its path names the entry.
pub fn program_dir(rpx: &Path) -> Result<PathBuf, String> {
    let path = std::fs::canonicalize(rpx).map_err(|e| format!("{}: {e}", rpx.display()))?;
    entry(&program_name(&path))
}

fn program_name(path: &Path) -> String {
    // Make recipes can name this directory, so it takes nothing from the file that a shell would run.
    let stem = path
        .file_stem()
        .unwrap_or_default()
        .to_string_lossy()
        .replace(|c: char| c.is_control() || "$`;&|<>".contains(c), "_");
    let hash = sha256::bytes(path.as_os_str().as_encoded_bytes());
    format!("{stem}-{}", &hash[..16])
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_program_entry_name_holds_no_shell_text() {
        let name = program_name(Path::new("/a/x$(id);`id`&|<>\n.rpx"));
        assert!(
            !name.contains(['$', '`', ';', '&', '|', '<', '>', '\n']),
            "{name}"
        );
        assert!(program_name(Path::new("/a/My Game (1).v2.rpx")).starts_with("My Game (1).v2-"));
    }

    #[test]
    fn relative_and_missing_directories_are_not_used() {
        let dir = |xdg: Option<&str>, home: Option<&str>| {
            programs_dir(xdg.map(Into::into), home.map(Into::into))
        };
        let home = Ok("/home/a/.cache/rpxrecomp/programs".into());
        assert_eq!(
            dir(Some("/c"), Some("/home/a")),
            Ok("/c/rpxrecomp/programs".into())
        );
        assert_eq!(dir(Some("c"), Some("/home/a")), home);
        assert_eq!(dir(Some(""), Some("/home/a")), home);
        assert!(dir(None, Some("home")).is_err() && dir(None, None).is_err());
    }

    #[test]
    fn programs_with_the_same_file_name_have_their_own_entries() {
        let a = program_name(Path::new("/a/app.rpx"));
        assert!(a.starts_with("app-") && a == program_name(Path::new("/a/app.rpx")));
        assert_ne!(a, program_name(Path::new("/b/app.rpx")));
    }
}
