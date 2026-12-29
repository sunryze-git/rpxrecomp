//! Builds a bundle in a private directory and moves the finished files to the output, so a failed,
//! interrupted or concurrent build never leaves a partial bundle or generated code there.

use crate::output;
use std::fs::{self, File};
use std::io;
use std::os::unix::fs::DirBuilderExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};

const PREFIX: &str = ".rpxrecomp-build-";

pub struct Build {
    /// Where to generate and compile: the output itself when intermediates are kept.
    pub dir: PathBuf,
    output: PathBuf,
    /// Locked while the private directory is in use.
    private: Option<File>,
}

impl Build {
    pub fn new(output: PathBuf, keep: bool) -> io::Result<Self> {
        fs::create_dir_all(&output)?;
        if keep {
            return Ok(Self {
                dir: output.clone(),
                output,
                private: None,
            });
        }
        static NEXT: AtomicU64 = AtomicU64::new(0);
        let n = NEXT.fetch_add(1, Ordering::Relaxed);
        let guard = File::open(&output)?;
        guard.lock()?;
        remove_abandoned(&output)?;
        let dir = output.join(format!("{PREFIX}{}-{n}", std::process::id()));
        fs::DirBuilder::new().mode(0o700).create(&dir)?;
        let private = File::open(&dir)?;
        private.lock()?;
        Ok(Self {
            dir,
            output,
            private: Some(private),
        })
    }

    pub fn output(&self) -> &Path {
        &self.output
    }

    /// The directory below the output that holds the generated files and their records.
    fn records(&self, title: bool) -> PathBuf {
        self.output.join(if title { "build" } else { "" })
    }

    /// Fails before a long build if finishing it would replace a file the recompiler did not make.
    pub fn check(&self, name: &str, title: bool, inputs: &[PathBuf]) -> io::Result<()> {
        if self.private.is_none() {
            return Ok(());
        }
        let up = if title { "../" } else { "" };
        let records = self.records(title);
        let owned = output::Output::new(&records, inputs)?;
        for suffix in ["", ".so.build.json", ".dll", ".so"] {
            owned.check(&format!("{up}{name}{suffix}"))?;
        }
        Ok(())
    }

    /// Moves the finished bundle to the output, its library last.
    pub fn publish(self, name: &str, title: bool, inputs: &[PathBuf]) -> io::Result<()> {
        if self.private.is_none() {
            return Ok(());
        }
        let files: Vec<String> = [".sources", "", ".so.build.json", ".dll", ".so"]
            .iter()
            .map(|suffix| format!("{name}{suffix}"))
            .filter(|file| self.dir.join(file).is_file())
            .collect();
        let guard = File::open(&self.output)?;
        guard.lock()?;
        self.check(name, title, inputs)?;
        output::publish(&self.dir, &self.output, &self.records(title), &files)
    }
}

impl Drop for Build {
    fn drop(&mut self) {
        if self.private.is_some() {
            let _ = fs::remove_dir_all(&self.dir);
        }
    }
}

/// Removes the directories of builds that were killed. The caller holds the output's lock.
fn remove_abandoned(output: &Path) -> io::Result<()> {
    for entry in fs::read_dir(output)? {
        let entry = entry?;
        if entry.file_name().to_string_lossy().starts_with(PREFIX)
            && entry.file_type()?.is_dir()
            && File::open(entry.path())?.try_lock().is_ok()
        {
            fs::remove_dir_all(entry.path())?;
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::title::Staging;
    use std::os::unix::fs::PermissionsExt;

    fn scratch() -> Staging {
        Staging::new(&std::env::temp_dir().join("bundle")).unwrap()
    }

    fn names(dir: &Path) -> Vec<String> {
        let mut names: Vec<_> = fs::read_dir(dir)
            .unwrap()
            .map(|e| e.unwrap().file_name().into_string().unwrap())
            .collect();
        names.sort();
        names
    }

    fn finish(output: &Path, contents: &str) -> io::Result<()> {
        let build = Build::new(output.to_owned(), false)?;
        for file in ["demo", "demo.so", "demo.sources", "code_000.ll"] {
            fs::write(build.dir.join(file), contents)?;
        }
        build.publish("demo", true, &[])
    }

    #[test]
    fn a_build_publishes_only_its_bundle_and_replaces_the_last_one() {
        let scratch = scratch();
        for contents in ["first", "second"] {
            finish(&scratch.path, contents).unwrap();
            assert_eq!(
                names(&scratch.path),
                ["build", "demo", "demo.so", "demo.sources"]
            );
            assert_eq!(
                fs::read_to_string(scratch.path.join("demo.so")).unwrap(),
                contents
            );
        }
    }

    #[test]
    fn an_unfinished_build_is_private_and_leaves_the_last_bundle() {
        let scratch = scratch();
        finish(&scratch.path, "first").unwrap();
        let build = Build::new(scratch.path.clone(), false).unwrap();
        let mode = build.dir.metadata().unwrap().permissions().mode();
        assert_eq!(mode & 0o777, 0o700);
        fs::write(build.dir.join("demo.so"), "partial").unwrap();
        drop(build);
        assert_eq!(
            names(&scratch.path),
            ["build", "demo", "demo.so", "demo.sources"]
        );
        assert_eq!(
            fs::read_to_string(scratch.path.join("demo.so")).unwrap(),
            "first"
        );
    }

    #[test]
    fn overlapping_title_builds_publish_matching_reports_and_libraries() {
        let scratch = scratch();
        // Cafe and the CLI can both start before either publishes its result.
        let stage = |version: &str| {
            let build = Build::new(scratch.path.clone(), false).unwrap();
            build.check("demo", true, &[]).unwrap();
            for file in ["demo.so", "demo.sources", "demo.so.build.json"] {
                fs::write(build.dir.join(file), version).unwrap();
            }
            build
        };
        let cafe = stage("cafe");
        let cli = stage("cli");
        for (build, version) in [(cli, "cli"), (cafe, "cafe")] {
            build.publish("demo", true, &[]).unwrap();
            for file in ["demo.so", "demo.sources", "demo.so.build.json"] {
                assert_eq!(
                    fs::read_to_string(scratch.path.join(file)).unwrap(),
                    version
                );
            }
        }
    }

    #[test]
    fn only_abandoned_builds_are_removed() {
        let scratch = scratch();
        let killed = scratch.path.join(format!("{PREFIX}1-0"));
        fs::create_dir(&killed).unwrap();
        fs::write(killed.join("code_000.ll"), "generated").unwrap();
        let running = Build::new(scratch.path.clone(), false).unwrap();
        assert!(!killed.exists());
        let other = Build::new(scratch.path.clone(), false).unwrap();
        assert!(running.dir.is_dir() && other.dir.is_dir() && running.dir != other.dir);
    }

    #[test]
    fn files_of_the_user_are_never_replaced() {
        let scratch = scratch();
        fs::write(scratch.path.join("demo.so"), "handwritten").unwrap();
        assert!(finish(&scratch.path, "generated").is_err());
        let build = Build::new(scratch.path.clone(), false).unwrap();
        assert!(build.check("demo", true, &[]).is_err());
        drop(build);
        assert_eq!(
            fs::read_to_string(scratch.path.join("demo.so")).unwrap(),
            "handwritten"
        );
        assert_eq!(names(&scratch.path), ["build", "demo.so"]);
    }

    #[test]
    fn intermediates_of_a_kept_build_are_removed_unless_modified() {
        let scratch = scratch();
        let records = scratch.path.join("build");
        let mut kept = output::Output::new(&records, &[]).unwrap();
        kept.code("code_000", b"generated").unwrap();
        kept.code("code_001", b"generated").unwrap();
        kept.makefile("RUNTIME := .\n", "recomp").unwrap();
        fs::write(records.join("code_001.ll"), "handwritten").unwrap();
        finish(&scratch.path, "new").unwrap();
        assert_eq!(names(&records), [".rpxrecomp-files", "code_001.ll"]);
    }
}
