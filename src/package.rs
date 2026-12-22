//! Where a packaged recompiler finds its files (runtime/package.h describes the package).

use std::env;
use std::ffi::OsString;
use std::path::{Path, PathBuf};

/// The package that holds this program, or none for a build from source.
pub fn root() -> Option<PathBuf> {
    find(env::var_os("CAFE_PACKAGE_ROOT"), env::current_exe().ok())
}

fn find(named: Option<OsString>, exe: Option<PathBuf>) -> Option<PathBuf> {
    if let Some(root) = named.filter(|root| !root.is_empty()) {
        return Some(root.into());
    }
    let exe = exe?;
    let bin = exe.parent()?;
    let root = bin.parent()?;
    (bin.ends_with("bin")
        && root.join("scripts/setup.sh").is_file()
        && root.join("runtime/recomp.mk").is_file()
        && !root.join("Cargo.toml").exists())
    .then(|| root.to_owned())
}

/// The runtime's headers and build rules.
pub fn runtime() -> PathBuf {
    root().map_or_else(
        || PathBuf::from(concat!(env!("CARGO_MANIFEST_DIR"), "/runtime")),
        |root| root.join("runtime"),
    )
}

/// The program that runs a build. The package can be gone when it is run, but its image stays.
pub(crate) fn program(root: &Path) -> PathBuf {
    env::var_os("APPIMAGE").map_or_else(|| root.join("bin/cafe"), PathBuf::from)
}

/// `path` with the package's own tools first.
pub(crate) fn tools_path(root: &Path, path: Option<OsString>) -> OsString {
    let tools = root.join("toolchain/bin");
    let mut all = tools.clone().into_os_string();
    let old = path.unwrap_or_else(|| "/usr/bin:/bin".into());
    if env::split_paths(&old).next().as_ref() == Some(&tools) {
        return old;
    }
    all.push(":");
    all.push(old);
    all
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::title::Staging;
    use std::fs;

    #[test]
    fn a_package_is_named_or_recognized_by_its_files() {
        let scratch = Staging::new(&env::temp_dir().join("package")).unwrap();
        let root = scratch.path.join("a package");
        let exe = Some(root.join("bin/rpxrecomp"));
        for dir in ["bin", "scripts", "runtime"] {
            fs::create_dir_all(root.join(dir)).unwrap();
        }
        assert_eq!(find(None, exe.clone()), None);
        fs::write(root.join("scripts/setup.sh"), "").unwrap();
        fs::write(root.join("runtime/recomp.mk"), "").unwrap();
        assert_eq!(find(None, exe.clone()), Some(root.clone()));
        assert_eq!(find(Some("".into()), exe.clone()), Some(root.clone()));
        assert_eq!(
            find(Some("/other".into()), exe.clone()),
            Some("/other".into())
        );
        assert_eq!(find(None, Some(root.join("release/rpxrecomp"))), None);
        // A source tree has these files too.
        fs::write(root.join("Cargo.toml"), "").unwrap();
        assert_eq!(find(None, exe), None);
    }

    #[test]
    fn the_tools_of_the_package_come_first_once() {
        let path = |old: &str| tools_path(Path::new("/a b"), Some(old.into()));
        assert_eq!(path("/usr/bin"), "/a b/toolchain/bin:/usr/bin");
        assert_eq!(
            path("/a b/toolchain/bin:/usr/bin"),
            "/a b/toolchain/bin:/usr/bin"
        );
    }
}
