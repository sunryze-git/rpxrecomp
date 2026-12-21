//! Private AOT compilation cache directory layout shared with the `cafe` runtime.

use std::env;
use std::path::PathBuf;

pub const ABI_VERSION: u32 = 5;

/// Returns the root of the private AOT cache:
/// `$RECOMP_CACHE_DIR`, or `$XDG_CACHE_HOME/rpxrecomp`, or `$HOME/.cache/rpxrecomp`
/// (`%LOCALAPPDATA%\rpxrecomp\cache` on Windows).
pub fn root_dir() -> Result<PathBuf, String> {
    if let Ok(dir) = env::var("RECOMP_CACHE_DIR") {
        if !dir.is_empty() {
            return Ok(PathBuf::from(dir));
        }
    }
    #[cfg(windows)]
    {
        if let Ok(local) = env::var("LOCALAPPDATA") {
            if !local.is_empty() {
                return Ok(PathBuf::from(local).join("rpxrecomp").join("cache"));
            }
        }
    }
    #[cfg(not(windows))]
    {
        if let Ok(xdg) = env::var("XDG_CACHE_HOME") {
            if !xdg.is_empty() {
                return Ok(PathBuf::from(xdg).join("rpxrecomp"));
            }
        }
        if let Ok(home) = env::var("HOME") {
            if !home.is_empty() {
                return Ok(PathBuf::from(home).join(".cache").join("rpxrecomp"));
            }
        }
    }
    Err("cannot determine private cache directory (set RECOMP_CACHE_DIR)".into())
}

/// Computes the cache key for a program from its primary RPX SHA-256 and runtime ABI version.
pub fn program_key(rpx_sha256: &str) -> String {
    crate::sha256::bytes(format!("{rpx_sha256}:abi{ABI_VERSION}").as_bytes())
}

/// Returns the private cache directory for a program with the given primary RPX SHA-256.
pub fn program_dir(rpx_sha256: &str) -> Result<PathBuf, String> {
    Ok(root_dir()?.join("programs").join(program_key(rpx_sha256)))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn program_key_is_deterministic_and_distinct() {
        let a = program_key("aaaa");
        let b = program_key("bbbb");
        assert_eq!(a.len(), 64);
        assert_eq!(a, program_key("aaaa"));
        assert_ne!(a, b);
    }
}
