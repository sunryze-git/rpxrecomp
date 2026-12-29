//! Files belonging to one generated build.

use crate::title::Staging;
use std::collections::{BTreeMap, HashSet};
use std::fmt::Write as _;
use std::fs;
use std::io;
use std::os::unix::fs::MetadataExt;
use std::path::{Path, PathBuf};

const MANIFEST: &str = ".rpxrecomp-files";
const RUNTIME_LINK: &str = ".rpxrecomp-runtime";
const HEADER: &str = "# rpxrecomp generated files v1";

/// What tells a generated file from a changed one: its size and time. Not its device, which Btrfs can number
/// differently at each boot, or its inode, which a restored copy does not keep.
fn identity(meta: &fs::Metadata) -> String {
    format!("{}:{}.{:09}", meta.len(), meta.mtime(), meta.mtime_nsec())
}

/// Earlier versions recorded the device and the inode before the rest.
fn without_place(stamp: &str) -> &str {
    match stamp.splitn(3, ':').nth(2) {
        Some(rest) if rest.contains(':') => rest,
        _ => stamp,
    }
}

fn conflict(path: &Path) -> io::Error {
    io::Error::other(format!(
        "{} was changed or was not made by Cafe, so it was not replaced. Move it to another folder and try again",
        path.display()
    ))
}

pub struct Output<'a> {
    dir: &'a Path,
    inputs: HashSet<(u64, u64)>,
    owned: BTreeMap<String, String>,
    staging: Staging,
    pending: Vec<String>,
    code: Vec<String>,
}

impl<'a> Output<'a> {
    pub fn new(dir: &'a Path, inputs: &[PathBuf]) -> io::Result<Self> {
        fs::create_dir_all(dir)?;
        let inputs: HashSet<_> = inputs
            .iter()
            .map(|p| {
                let meta = p.metadata()?;
                Ok((meta.dev(), meta.ino()))
            })
            .collect::<io::Result<_>>()?;
        let mut owned = BTreeMap::new();
        let manifest = dir.join(MANIFEST);
        if manifest.try_exists()? {
            let meta = manifest.symlink_metadata()?;
            if !meta.is_file() || meta.nlink() != 1 || inputs.contains(&(meta.dev(), meta.ino())) {
                return Err(conflict(&manifest));
            }
            let text = fs::read_to_string(&manifest)?;
            let mut lines = text.lines();
            if lines.next() != Some(HEADER) {
                return Err(conflict(&manifest));
            }
            for line in lines {
                let (stamp, name) = line.split_once('\t').ok_or_else(|| conflict(&manifest))?;
                owned.insert(name.to_owned(), without_place(stamp).to_owned());
            }
        } else if manifest.is_symlink() {
            return Err(conflict(&manifest));
        }
        let output = Self {
            dir,
            inputs,
            owned,
            staging: Staging::new(&manifest)?,
            pending: Vec::new(),
            code: Vec::new(),
        };
        output.check("Makefile")?;
        Ok(output)
    }

    pub fn check(&self, name: &str) -> io::Result<()> {
        let path = self.dir.join(name);
        if name.contains(['\n', '\r', '\t']) {
            return Err(conflict(&path));
        }
        match path.symlink_metadata() {
            Ok(meta) => {
                let owned = self
                    .owned
                    .get(name)
                    .is_some_and(|stamp| *stamp == identity(&meta));
                if !owned
                    || !meta.is_file()
                    || meta.nlink() != 1
                    || self.inputs.contains(&(meta.dev(), meta.ino()))
                {
                    return Err(conflict(&path));
                }
            }
            Err(e) if e.kind() != io::ErrorKind::NotFound => return Err(e),
            _ => {}
        }
        Ok(())
    }

    /// Preserve timestamps so make only recompiles changed sources.
    pub fn write(&mut self, name: &str, contents: &[u8]) -> io::Result<()> {
        self.check(name)?;
        let path = self.dir.join(name);
        if fs::read(&path).as_deref().ok() != Some(contents) {
            let staged = self.staging.path.join(name);
            fs::write(&staged, contents)?;
            self.owned
                .insert(name.to_owned(), identity(&staged.metadata()?));
            self.pending.push(name.to_owned());
        }
        Ok(())
    }

    /// Writes an IR file that the Makefile compiles.
    pub fn code(&mut self, stem: &str, contents: &[u8]) -> io::Result<()> {
        let file = format!("{stem}.ll");
        self.check(&format!("{stem}.o"))?;
        self.check(&format!("{stem}.obj"))?;
        self.write(&file, contents)?;
        self.code.push(file);
        Ok(())
    }

    /// How the Makefile names the runtime's directory: by a link beside it when make cannot take the path,
    /// or when a package is mounted elsewhere each time, which must not change the Makefile of a kept build.
    /// A package's launcher can name it by a link, which stays as it is.
    pub fn runtime(&mut self, runtime: &Path) -> io::Result<String> {
        let packaged = crate::package::root().is_some();
        let runtime = if packaged {
            std::path::absolute(runtime)?
        } else {
            fs::canonicalize(runtime)?
        };
        let plain = |c: char| c.is_ascii_alphanumeric() || "/._-+@,".contains(c);
        match runtime.to_str() {
            Some(path) if path.chars().all(plain) && !packaged => {
                return Ok(path.to_owned());
            }
            _ => {}
        }
        let link = self.dir.join(RUNTIME_LINK);
        match link.symlink_metadata() {
            Ok(meta)
                if meta.is_symlink()
                    && meta.nlink() == 1
                    && self.owned.get(RUNTIME_LINK) == Some(&identity(&meta)) => {}
            Ok(_) => return Err(conflict(&link)),
            Err(e) if e.kind() != io::ErrorKind::NotFound => return Err(e),
            Err(_) => {}
        }
        let staged = self.staging.path.join(RUNTIME_LINK);
        std::os::unix::fs::symlink(&runtime, &staged)?;
        self.owned.insert(
            RUNTIME_LINK.to_owned(),
            identity(&staged.symlink_metadata()?),
        );
        self.pending.push(RUNTIME_LINK.to_owned());
        Ok(RUNTIME_LINK.to_owned())
    }

    pub fn makefile(mut self, settings: &str, kind: &str) -> io::Result<()> {
        let text = format!(
            "# Generated by rpxrecomp\n{settings}CODE := {}\n{OWNERSHIP_RULES}include $(RUNTIME)/{kind}.mk\n",
            self.code.join(" ")
        );
        self.write("Makefile", text.as_bytes())?;
        let mut manifest = format!("{HEADER}\n");
        for (file, stamp) in self.owned {
            writeln!(manifest, "{stamp}\t{file}").unwrap();
        }
        fs::write(self.staging.path.join(MANIFEST), manifest)?;
        // Check every destination before publishing any source, including the Makefile.
        for name in self.pending.iter().map(String::as_str).chain([MANIFEST]) {
            fs::rename(self.staging.path.join(name), self.dir.join(name))?;
        }
        Ok(())
    }
}

/// Moves finished files into `to`, in order, and records them in `records` as make does. The files a
/// kept build generated there are removed, unless they were modified. The caller has checked `files`.
pub(crate) fn publish(from: &Path, to: &Path, records: &Path, files: &[String]) -> io::Result<()> {
    let old = Output::new(records, &[])?;
    let targets: Vec<PathBuf> = files.iter().map(|file| to.join(file)).collect();
    for (file, stamp) in &old.owned {
        let path = records.join(file);
        let path = file.strip_prefix("../").map_or(path, |name| to.join(name));
        if !targets.contains(&path)
            && path
                .symlink_metadata()
                .is_ok_and(|meta| identity(&meta) == *stamp)
        {
            fs::remove_file(&path)?;
        }
    }
    let up = if records == to { "" } else { "../" };
    let mut manifest = format!("{HEADER}\n");
    for file in files {
        let stamp = identity(&from.join(file).metadata()?);
        writeln!(manifest, "{stamp}\t{up}{file}").unwrap();
    }
    fs::write(old.staging.path.join(MANIFEST), manifest)?;
    fs::rename(old.staging.path.join(MANIFEST), records.join(MANIFEST))?;
    for (file, target) in files.iter().zip(targets) {
        fs::rename(from.join(file), target)?;
    }
    Ok(())
}

// Match identity() for files created by make, including manual builds after --no-build.
// uutils 0.10 rounds %.9Y through a float. %y preserves all nine fractional digits.
const OWNERSHIP_RULES: &str = r#"define RPX_STAMP
info=$$(LC_ALL=C stat -c '%s:%Y %y' -- "$(1)") && \
    fraction=$${info##*.} && \
    printf '%s.%s\t%s\n' "$${info%% *}" "$${fraction%% *}" "$(1)"
endef
RPX_RECORD = $(call RPX_STAMP,$@) >> .rpxrecomp-files
define RPX_CLEAN
set -e; for file in $(1); do \
    test -e "$$file" || continue; \
    stamp=$$($(call RPX_STAMP,$$file)); \
    if grep -Fqx -- "$$stamp" .rpxrecomp-files; then rm -f -- "$$file"; fi; \
done
endef
"#;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn make_builds_with_a_runtime_whose_path_has_spaces() {
        let scratch = Staging::new(&std::env::temp_dir().join("runtime")).unwrap();
        let output = scratch.path.join("an output");
        for place in ["first place", "it's $(another) #place"] {
            let runtime = scratch.path.join(place);
            fs::create_dir(&runtime).unwrap();
            let rules = format!("all: $(RUNTIME)/test.mk\n\t@cp $< copy\n# {place}\n");
            fs::write(runtime.join("test.mk"), rules).unwrap();
            // The next build follows a runtime that moved, without a change to its Makefile.
            let mut out = Output::new(&output, &[]).unwrap();
            let name = out.runtime(&runtime).unwrap();
            out.makefile(&format!("RUNTIME := {name}\n"), "test")
                .unwrap();
            crate::run_make(&output, "all").unwrap();
            assert!(
                fs::read_to_string(output.join("copy"))
                    .unwrap()
                    .contains(place)
            );
        }
        let mut out = Output::new(&output, &[]).unwrap();
        assert_eq!(out.runtime(Path::new("/")).unwrap(), "/");
        fs::remove_file(output.join(RUNTIME_LINK)).unwrap();
        fs::write(output.join(RUNTIME_LINK), "handwritten").unwrap();
        assert!(out.runtime(&scratch.path.join("first place")).is_err());
    }

    /// With a runtime reached by a link, HOST names the output directory.
    #[test]
    fn the_output_directory_name_stays_out_of_the_shell_when_make_builds_the_host() {
        let scratch = Staging::new(&std::env::temp_dir().join("host")).unwrap();
        let runtime = scratch.path.join("a runtime");
        fs::create_dir(&runtime).unwrap();
        let rules = Path::new(env!("CARGO_MANIFEST_DIR")).join("runtime");
        for file in ["recomp.mk", "march.mk", "target.mk"] {
            fs::copy(rules.join(file), runtime.join(file)).unwrap();
        }
        for file in ["recomp_abi.h", "ppc.h"] {
            fs::write(runtime.join(file), "").unwrap();
        }
        fs::write(runtime.join("host.mk"), "all:\n\t@touch built\n").unwrap();
        for name in ["x$(touch${IFS}made);$(shell touch expanded)", "it's"] {
            let output = scratch.path.join(name);
            let mut out = Output::new(&output, &[]).unwrap();
            let runtime = out.runtime(&runtime).unwrap();
            out.makefile(
                &format!("RUNTIME := {runtime}\nMEM_BASE := 0x1\n"),
                "recomp",
            )
            .unwrap();
            crate::run_make(&output, "host").unwrap();
            assert!(output.join("built").exists(), "{name}");
            assert!(!output.join("made").exists() && !output.join("expanded").exists());
        }
    }

    /// The host's own rules and the script that runs the program take it as it is too.
    #[test]
    fn the_output_directory_name_stays_out_of_the_shell_in_the_host_build_and_the_run_script() {
        use std::os::unix::fs::PermissionsExt;
        let scratch = Staging::new(&std::env::temp_dir().join("host")).unwrap();
        let runtime = scratch.path.join("a runtime");
        let tools = scratch.path.join("tools");
        fs::create_dir(&runtime).unwrap();
        fs::create_dir(&tools).unwrap();
        let rules = Path::new(env!("CARGO_MANIFEST_DIR")).join("runtime");
        for file in [
            "recomp.mk",
            "march.mk",
            "target.mk",
            "host.mk",
            "texel-shaders.mk",
        ] {
            fs::copy(rules.join(file), runtime.join(file)).unwrap();
        }
        fs::create_dir(scratch.path.join("scripts")).unwrap();
        fs::write(scratch.path.join("scripts/compile-texel-shaders.cpp"), "").unwrap();
        for file in [
            "recomp_abi.h",
            "ppc.h",
            "gx2_shader.cpp",
            "gx2_shader_vk.cpp",
            "gx2_vk_texel.cpp",
            "gx2_vk_texel_shaders.h",
        ] {
            fs::write(runtime.join(file), "").unwrap();
        }
        let script = |path: &Path, text: &str| {
            fs::write(path, format!("#!/bin/sh\n{text}\n")).unwrap();
            fs::set_permissions(path, fs::Permissions::from_mode(0o755)).unwrap();
        };
        // In place of CMake, which would link the host.
        script(&tools.join("cmake"), "touch linked");
        // Each output is a script, as make runs the shader compiler that it builds.
        let compiler = r##"if [ "$1" = -dumpmachine ]; then echo "$(uname -m)-linux-gnu"; exit; fi
while [ "$1" != -o ]; do shift; done
echo '#!/bin/sh' >"$2" && chmod +x "$2""##;
        script(&tools.join("compiler"), compiler);
        let path = format!("{}:{}", tools.display(), std::env::var("PATH").unwrap());
        for name in ["x$(touch${IFS}made)", "it's"] {
            let output = scratch.path.join(name);
            let mut out = Output::new(&output, &[]).unwrap();
            let runtime = out.runtime(&runtime).unwrap();
            out.makefile(
                &format!("RUNTIME := {runtime}\nMEM_BASE := 0x1\n"),
                "recomp",
            )
            .unwrap();
            let make = |arguments: &[&str]| {
                let mut command = std::process::Command::new("make");
                command
                    .arg("-C")
                    .arg(&output)
                    .args(["-f", "Makefile", "CXX=compiler"])
                    .args(arguments);
                assert!(
                    command.env("PATH", &path).status().unwrap().success(),
                    "{name}: {arguments:?}"
                );
            };
            make(&["host"]);
            assert!(output.join("linked").exists(), "{name}");
            assert!(
                output.join("build/recomp/host/gx2_texel_spv.inc").exists(),
                "{name}"
            );
            script(&output.join("build/recomp/host/cafe"), "touch ran");
            make(&["-o", "app.so", "app"]);
            let run = std::process::Command::new("./app")
                .current_dir(&output)
                .status()
                .unwrap();
            assert!(run.success() && output.join("ran").exists(), "{name}");
            assert!(!output.join("made").exists(), "{name}");
        }
    }

    #[test]
    fn runtime_link_is_owned_and_published_with_the_makefile() {
        let scratch = Staging::new(&std::env::temp_dir().join("runtime")).unwrap();
        let dir = &scratch.path;
        let link = dir.join(RUNTIME_LINK);
        let runtime = dir.join("new runtime");
        fs::create_dir(&runtime).unwrap();
        std::os::unix::fs::symlink("user link", &link).unwrap();
        let mut out = Output::new(dir, &[]).unwrap();
        assert!(out.runtime(&runtime).is_err());
        assert_eq!(fs::read_link(&link).unwrap(), Path::new("user link"));

        fs::remove_file(&link).unwrap();
        let mut out = Output::new(dir, &[]).unwrap();
        out.runtime(&runtime).unwrap();
        fs::write(dir.join("Makefile"), "unowned").unwrap();
        assert!(out.makefile("", "test").is_err());
        assert!(!link.is_symlink());
    }

    #[test]
    fn handwritten_outputs_and_legacy_makefiles_are_never_claimed() {
        for name in ["Makefile", "code_000.ll", "code_000.o", "iosu.so", MANIFEST] {
            let scratch = Staging::new(&std::env::temp_dir().join("output")).unwrap();
            let path = scratch.path.join(name);
            fs::write(&path, "handwritten").unwrap();
            let generate = || -> io::Result<()> {
                let mut out = Output::new(&scratch.path, &[])?;
                out.check("iosu.so")?;
                out.code("code_000", b"generated")?;
                out.makefile("RUNTIME := .\n", "iosu")
            };
            assert!(generate().is_err(), "{name}");
            assert_eq!(fs::read_to_string(&path).unwrap(), "handwritten");
            assert_eq!(fs::read_dir(&scratch.path).unwrap().count(), 1);
        }
    }

    #[test]
    fn a_modified_generated_source_is_preserved() {
        let scratch = Staging::new(&std::env::temp_dir().join("output")).unwrap();
        let generate = || -> io::Result<()> {
            let mut out = Output::new(&scratch.path, &[])?;
            out.code("code_000", b"generated")?;
            out.makefile("RUNTIME := .\n", "iosu")
        };
        generate().unwrap();
        generate().unwrap();
        let path = scratch.path.join("code_000.ll");
        fs::write(&path, "handwritten").unwrap();
        assert!(generate().is_err());
        assert_eq!(fs::read_to_string(&path).unwrap(), "handwritten");
    }

    /// Btrfs can give its disk another device number at each boot, and a restored copy has other inodes.
    #[test]
    fn generated_files_stay_owned_on_another_device_and_in_a_copy() {
        let scratch = Staging::new(&std::env::temp_dir().join("moved")).unwrap();
        let generate = |dir: &Path, text: &[u8]| -> io::Result<()> {
            let mut out = Output::new(dir, &[])?;
            out.code("code_000", text)?;
            out.makefile("RUNTIME := .\n", "iosu")
        };
        let first = scratch.path.join("first");
        generate(&first, b"generated").unwrap();
        // As earlier versions recorded it: the device and the inode come first.
        let manifest = first.join(MANIFEST);
        let text = fs::read_to_string(&manifest).unwrap();
        let (header, records) = text.split_once('\n').unwrap();
        let records: String = records
            .lines()
            .map(|line| {
                let (stamp, name) = line.split_once('\t').unwrap();
                let content = stamp.rsplitn(3, ':').take(2).collect::<Vec<_>>();
                format!("62:7:{}:{}\t{name}\n", content[1], content[0])
            })
            .collect();
        fs::write(&manifest, format!("{header}\n{records}")).unwrap();
        let copy = scratch.path.join("copy");
        let copied = std::process::Command::new("cp")
            .arg("-a")
            .arg(&first)
            .arg(&copy)
            .status();
        assert!(copied.unwrap().success());
        for dir in [&first, &copy] {
            generate(dir, b"another").unwrap();
            generate(dir, b"generated").unwrap();
            let path = dir.join("code_000.ll");
            fs::write(&path, "handmade!").unwrap();
            assert!(generate(dir, b"another").is_err());
            assert_eq!(fs::read_to_string(&path).unwrap(), "handmade!");
        }
    }

    #[test]
    fn a_generated_file_without_a_record_with_a_second_name_or_as_an_input_is_kept() {
        let scratch = Staging::new(&std::env::temp_dir().join("kept")).unwrap();
        for case in ["replaced", "input", "second name", "no record"] {
            let dir = scratch.path.join(case);
            let path = dir.join("code_000.ll");
            let generate = |text: &[u8], inputs: &[PathBuf]| -> io::Result<()> {
                let mut out = Output::new(&dir, inputs)?;
                out.code("code_000", text)?;
                out.makefile("RUNTIME := .\n", "iosu")
            };
            generate(b"generated", &[]).unwrap();
            let mut inputs = Vec::new();
            match case {
                "input" => inputs.push(path.clone()),
                "second name" => fs::hard_link(&path, dir.join("second")).unwrap(),
                "no record" => {
                    let manifest = dir.join(MANIFEST);
                    let text = fs::read_to_string(&manifest).unwrap();
                    let others: Vec<_> = text
                        .lines()
                        .filter(|line| !line.ends_with("\tcode_000.ll"))
                        .collect();
                    assert_eq!(others.len() + 1, text.lines().count());
                    fs::write(&manifest, others.join("\n") + "\n").unwrap();
                }
                _ => {}
            }
            let result = generate(b"another", &inputs);
            if case == "replaced" {
                result.unwrap();
                assert_eq!(fs::read_to_string(&path).unwrap(), "another");
                continue;
            }
            let error = result.unwrap_err().to_string();
            assert!(error.starts_with(path.to_str().unwrap()), "{case}: {error}");
            assert_eq!(fs::read_to_string(&path).unwrap(), "generated", "{case}");
        }
    }

    #[test]
    fn make_records_exact_nanoseconds_and_preserves_newer_files() {
        use std::time::{Duration, UNIX_EPOCH};

        let scratch = Staging::new(&std::env::temp_dir().join("stamp")).unwrap();
        let dir = &scratch.path;
        fs::write(
            dir.join("Makefile"),
            format!("{OWNERSHIP_RULES}object:\n\t@$(RPX_RECORD)\nclean:\n\t@$(call RPX_CLEAN,object)\n.PHONY: object clean\n"),
        )
        .unwrap();
        let path = dir.join("object");
        let file = fs::File::create(&path).unwrap();
        let time = UNIX_EPOCH + Duration::new(1_700_000_000, 123_456_789);
        file.set_modified(time).unwrap();
        crate::run_make(dir, "object").unwrap();
        let recorded = file.metadata().unwrap();
        assert_eq!(
            fs::read_to_string(dir.join(MANIFEST)).unwrap(),
            format!("{}\tobject\n", identity(&recorded))
        );
        file.set_modified(time + Duration::from_nanos(1)).unwrap();
        if file.metadata().unwrap().modified().unwrap() == recorded.modified().unwrap() {
            // Some filesystems store timestamps at a coarser resolution.
            file.set_modified(time + Duration::from_secs(2)).unwrap();
        }
        crate::run_make(dir, "clean").unwrap();
        assert!(path.exists());
    }

    #[test]
    fn declaring_an_object_is_not_evidence_that_make_created_it() {
        let scratch = Staging::new(&std::env::temp_dir().join("output")).unwrap();
        let mut out = Output::new(&scratch.path, &[]).unwrap();
        out.code("code_000", b"generated").unwrap();
        out.makefile("RUNTIME := .\n", "iosu").unwrap();
        let path = scratch.path.join("code_000.o");
        fs::write(&path, "handwritten").unwrap();
        let mut out = Output::new(&scratch.path, &[]).unwrap();
        assert!(out.code("code_000", b"generated").is_err());
        assert_eq!(fs::read_to_string(&path).unwrap(), "handwritten");
    }
}
