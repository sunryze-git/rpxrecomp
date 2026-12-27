//! Command-line frontend for the recompiler and console tools.
mod commands;

use rpxrecomp::{
    compiler::{self, PatchFiles, PowerPc, read_patch},
    emit, mods, nand,
    overrides::Coreinit,
    package, rpx, title,
};
use std::collections::{BTreeMap, BTreeSet};
use std::path::{Path, PathBuf};
use std::process::ExitCode;

const USAGE: &str = "usage: rpxrecomp <title-dir> [-o <output-dir>] [--mods-dir <dir> ...] [--storage <dir>] [--no-build | --keep-build] [--nand]
       rpxrecomp <program.rpx> [library.rpl ...] [-o <output-dir>] [--no-build | --keep-build]
options for both: [--no-host] [--runtime <dir>] [--system-libs <dir>] [--trace-pc] [--strict] [--backend c|llvm] [--coreinit <export,...> | all | none] [--gx2 real|hle] [--slot <process>]
                  [--hook <hex-addr> ...] [--hooks <file> ...] [--patch <file> ...]
       rpxrecomp setup [setup.sh options]
       rpxrecomp title list [--json] | build <game-id> | import <title-dir> [--nand <dir>] [--out <build-root>]
       rpxrecomp console status | settings | backup | mods | cache (see console --help)
       rpxrecomp run [bundle | --prepare-shaders <bundle> [workers]]
       rpxrecomp nand init | install | migrate | verify | upgrade | backups | restore-save
       rpxrecomp iosu <fw-body.bin> -o <output-dir> [--process <name> ...] [--runtime <dir>] [--no-build | --keep-build]
                      [--listing <file>]
       rpxrecomp checksum <module.rpx|.rpl> ...
       rpxrecomp program <title-dir>
       rpxrecomp mod <mod-dir>
Defaults: --backend llvm on x86-64 and ARM64 Linux, c elsewhere; titles with an OS title use --gx2 real --coreinit all; iosu defaults to MCP, ACP, FPD, AUXIL.
Without -o, the bundle goes to the cache, where cafe lists it, and a title uses the NAND.
--nand leaves out vol (use with rpxrecomp nand); --keep-build keeps the generated C and objects in the output.";

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn title_cli_reports_a_missing_discovered_patch() {
        let root = std::env::temp_dir().join(format!("rpx-title-mods-{}", std::process::id()));
        let code = root.join("code");
        let pack = root.join("mods/pack");
        std::fs::create_dir_all(&code).unwrap();
        std::fs::create_dir_all(&pack).unwrap();
        std::fs::write(
            code.join("app.xml"),
            "<title_id>0000000000000001</title_id>",
        )
        .unwrap();
        std::fs::write(code.join("test.rpx"), []).unwrap();
        std::fs::write(
            pack.join("mod.toml"),
            "[mod]\ntitle_ids=0000000000000001\npatches='missing.txt'",
        )
        .unwrap();
        let args = [
            root.to_str().unwrap(),
            "-o",
            root.join("out").to_str().unwrap(),
            "--mods-dir",
            root.join("absent").to_str().unwrap(),
            "--mods-dir",
            root.join("mods").to_str().unwrap(),
        ]
        .map(String::from);
        let err = run(args.into_iter()).unwrap_err();
        std::fs::remove_dir_all(&root).unwrap();
        assert!(
            err.contains(pack.join("missing.txt").to_str().unwrap()),
            "{err}"
        );
    }

    /// An RPX with one blr, as little as `Rpx::read` takes.
    fn minimal_rpx() -> Vec<u8> {
        let names = b"\0.text\0.info\0.shstrtab\0";
        let blr = 0x4E80_0020u32.to_be_bytes();
        let info = [0; 0x60];
        // Name offset, type, flags, address and data of each section.
        let sections: [(u32, u32, u32, u32, &[u8]); 4] = [
            (0, 0, 0, 0, &[]),
            (1, 1, 6, 0x0200_0000, &blr),
            (7, 0x8000_0004, 0, 0, &info),
            (13, 3, 0, 0, names),
        ];
        let mut file = vec![0; 0x34];
        file[..6].copy_from_slice(b"\x7fELF\x01\x02");
        file[0x12..0x14].copy_from_slice(&20u16.to_be_bytes());
        file[0x18..0x1C].copy_from_slice(&0x0200_0000u32.to_be_bytes());
        let mut table = Vec::new();
        for (name, kind, flags, addr, data) in sections {
            let offset = if data.is_empty() {
                0
            } else {
                file.len() as u32
            };
            file.extend_from_slice(data);
            for word in [
                name,
                kind,
                flags,
                addr,
                offset,
                data.len() as u32,
                0,
                0,
                4,
                0,
            ] {
                table.extend(word.to_be_bytes());
            }
        }
        let headers = file.len() as u32;
        file[0x20..0x24].copy_from_slice(&headers.to_be_bytes());
        file.extend(table);
        for (at, value) in [(0x2E, 40u16), (0x30, 4), (0x32, 3)] {
            file[at..at + 2].copy_from_slice(&value.to_be_bytes());
        }
        file
    }

    #[test]
    fn library_builds_a_native_program_without_a_host_makefile() {
        use std::fs;
        let root = std::env::temp_dir().join(format!("rpx-library-{}", std::process::id()));
        let runtime = root.join("runtime");
        fs::create_dir_all(&runtime).unwrap();
        for file in ["ppc.h", "recomp_abi.h", "recomp.mk", "bundle_build.py"] {
            fs::copy(package::runtime().join(file), runtime.join(file)).unwrap();
        }
        let input = root.join("test.rpx");
        fs::write(&input, minimal_rpx()).unwrap();
        let output = root.join("bundle");
        PowerPc {
            llvm: false,
            runtime,
            ..Default::default()
        }
        .program(vec![input], Some(output.clone()))
        .unwrap();
        assert_eq!(&fs::read(output.join("app.so")).unwrap()[..4], b"\x7fELF");
        assert!(output.join("app.sources").is_file());
        let second = root.join("command-line");
        run([
            root.join("test.rpx").to_str().unwrap(),
            "--backend",
            "c",
            "--runtime",
            root.join("runtime").to_str().unwrap(),
            "-o",
            second.to_str().unwrap(),
            "--no-host",
        ]
        .map(str::to_owned)
        .into_iter())
        .unwrap();
        assert!(second.join("app.so").is_file());
        assert!(!output.join("Makefile").exists());
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn a_program_file_name_adds_no_make_or_shell_text() {
        let root = std::env::temp_dir().join(format!("rpx-program-name-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let runtime = concat!(env!("CARGO_MANIFEST_DIR"), "/runtime");
        for (n, (name, app)) in [
            ("Plain_game-1.v2+@,é", "Plain_game-1.v2+@,é"),
            (
                "g$(shell touch made);`id`",
                "g_24_28shell_20touch_20made_29_3b_60id_60",
            ),
            (
                "My Game (it's)#:&=%",
                "My_20Game_20_28it_27s_29_23_3a_26_3d_25",
            ),
        ]
        .into_iter()
        .enumerate()
        {
            let title = root.join(format!("title{n}"));
            let out = root.join(format!("out{n}"));
            std::fs::create_dir_all(title.join("code")).unwrap();
            std::fs::write(
                title.join("code/app.xml"),
                "<title_id>0000000000000001</title_id>",
            )
            .unwrap();
            std::fs::write(title.join(format!("code/{name}.rpx")), minimal_rpx()).unwrap();
            let args = [
                title.to_str().unwrap(),
                "-o",
                out.to_str().unwrap(),
                "--runtime",
                runtime,
                "--backend",
                "c",
                "--nand",
                "--no-build",
            ];
            run(args.into_iter().map(String::from)).unwrap();
            let makefile = std::fs::read_to_string(out.join("build/Makefile")).unwrap();
            assert!(
                makefile.contains(&format!("\nAPP := ../{app}\n")),
                "{makefile}"
            );
            assert!(out.join(format!("build/../{app}.sources")).is_file());
        }
        std::fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn strict_rejects_unsupported_instructions() {
        // Replace the blr word in minimal_rpx() with an invalid opcode word (0x0000_0000).
        let mut bad_rpx = minimal_rpx();
        let blr = 0x4E80_0020u32.to_be_bytes();
        let pos = bad_rpx
            .windows(4)
            .position(|w| w == blr)
            .expect("blr in minimal_rpx");
        bad_rpx[pos..pos + 4].copy_from_slice(&0u32.to_be_bytes());

        let root = std::env::temp_dir().join(format!("rpx-strict-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        let good_input = root.join("good.rpx");
        let bad_input = root.join("bad.rpx");
        let out = root.join("out");
        std::fs::write(&good_input, minimal_rpx()).unwrap();
        std::fs::write(&bad_input, &bad_rpx).unwrap();
        let runtime = concat!(env!("CARGO_MANIFEST_DIR"), "/runtime");

        // First produce a valid standalone bundle into `out`.
        let good_args = [
            good_input.to_str().unwrap(),
            "-o",
            out.to_str().unwrap(),
            "--runtime",
            runtime,
            "--backend",
            "c",
            "--no-build",
        ];
        run(good_args.into_iter().map(String::from)).unwrap();
        let makefile_before = std::fs::read(out.join("Makefile")).unwrap();
        let sources_before = std::fs::read(out.join("app.sources")).unwrap();

        // A failing --strict run into the same directory must not clobber Makefile or .sources.
        let bad_args = [
            bad_input.to_str().unwrap(),
            "-o",
            out.to_str().unwrap(),
            "--runtime",
            runtime,
            "--backend",
            "c",
            "--no-build",
            "--strict",
        ];
        let err = run(bad_args.into_iter().map(String::from)).unwrap_err();
        assert!(err.contains("--strict: incomplete translation"), "{err}");
        assert_eq!(
            std::fs::read(out.join("Makefile")).unwrap(),
            makefile_before
        );
        assert_eq!(
            std::fs::read(out.join("app.sources")).unwrap(),
            sources_before
        );

        // --help and -h exit cleanly.
        run(["--help"].into_iter().map(String::from)).unwrap();
        run(["-h"].into_iter().map(String::from)).unwrap();
        std::fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn describes_a_mod_as_it_is_read() {
        let root = std::env::temp_dir().join(format!("rpx-describe-mod-{}", std::process::id()));
        std::fs::create_dir_all(root.join("sub")).unwrap();
        let hash = "Ab".repeat(32);
        let manifest = format!(
            "[mod]\nid=a-mod\nversion=1.2.0\nname='A # mod' # note\nenabled=false\n\
             title_ids=[0x000500001234ABCD, 0005000012340000]\nprograms={hash}\nplugin=sub\\p.so\n\
             patches=./sub/p.txt\ncode_hooks=0x2000000\n[data_patches]\n1000=u8:1\n1001=ff\n[presets]\n$fps=120"
        );
        std::fs::write(root.join("mod.toml"), manifest).unwrap();
        let patch = root.join("sub/p.txt");
        std::fs::write(&patch, "[p]\nmoduleMatches=0\n0x1000 = .int $fps").unwrap();
        let text = describe_mod(&root);
        std::fs::write(&patch, "[p]\n0x1000 = nop").unwrap();
        let bad_patch = describe_mod(&root);
        std::fs::write(root.join("mod.toml"), "[mod]\nid=A").unwrap();
        let bad_manifest = describe_mod(&root);
        std::fs::remove_dir_all(&root).unwrap();
        let hash = hash.to_lowercase();
        let expected = format!(
            "id\ta-mod\nversion\t1.2.0\nname\tA # mod\nenabled\tfalse\npriority\t0\nrefresh_hz\t0\n\
             title_id\t000500001234abcd\ntitle_id\t0005000012340000\nprogram\t{hash}\nplugin\tsub/p.so\n\
             patch\tsub/p.txt\ncode_hook\t02000000\ndata_patch\t00001000\ndata_patch\t00001001\npreset\t$fps 120\n"
        );
        assert_eq!(text.unwrap(), expected);
        assert!(bad_patch.unwrap_err().contains("missing moduleMatches"));
        assert!(
            bad_manifest
                .unwrap_err()
                .ends_with("mod.toml: invalid id at line 2")
        );
    }

    #[test]
    fn mods_dir_requires_a_value_and_title_input() {
        for (args, reason) in [
            (vec!["--mods-dir"], "requires a directory"),
            (
                vec!["--mods-dir", "mods", "game.rpx", "-o", "out"],
                "title directory",
            ),
        ] {
            let err = run(args.into_iter().map(String::from)).unwrap_err();
            assert!(err.contains(reason), "{err}");
        }
    }

    #[test]
    fn patch_options_read_each_file_and_report_errors() {
        let mut patches = Vec::new();
        let path = std::env::temp_dir().join(format!("rpx-patches-{}", std::process::id()));
        let file = path.to_str().unwrap();
        for value in [1, 2] {
            std::fs::write(
                &path,
                format!("[test]\nmoduleMatches=0\n0x1000 = .uint {value}"),
            )
            .unwrap();
            add_patch(&mut patches, Some(file)).unwrap();
        }
        let mut modules = [("test".into(), rpx::Rpx::from_code(0x1000, 0x1000, &[0]))];
        for (_, patch) in patches.iter() {
            patch.apply(&mut modules).unwrap();
        }
        assert_eq!(modules[0].1.sections[0].data, [0, 0, 0, 2]);
        let repeated = ["--patch", file, "--patch"].into_iter().map(String::from);
        assert_eq!(run(repeated).unwrap_err(), "--patch requires a file");
        std::fs::write(&path, "invalid").unwrap();
        assert!(
            add_patch(&mut patches, Some(file))
                .unwrap_err()
                .contains(file)
        );
        std::fs::remove_file(&path).unwrap();
        assert!(
            add_patch(&mut patches, Some(file))
                .unwrap_err()
                .contains(file)
        );
        assert!(add_patch(&mut patches, None).is_err());
    }

    #[test]
    fn hook_options_merge_addresses_and_report_bad_lines() {
        let file = std::env::temp_dir().join(format!("rpx-hooks-{}", std::process::id()));
        let path = file.to_str().unwrap();
        let mut hooks = BTreeSet::new();
        add_hooks(&mut hooks, "--hook", "0xAB").unwrap();
        add_hooks(&mut hooks, "--hook", "ff").unwrap();
        std::fs::write(&file, "# comment\n  \n ab # duplicate\n0x1234\n").unwrap();
        add_hooks(&mut hooks, "--hooks", path).unwrap();
        assert_eq!(hooks, [0xab, 0xff, 0x1234].into());
        std::fs::write(&file, "\nxyz").unwrap();
        let err = add_hooks(&mut hooks, "--hooks", path).unwrap_err();
        assert!(err.contains(&format!("{path}:2")) && err.contains("xyz"));
        std::fs::remove_file(&file).unwrap();
        assert!(
            add_hooks(&mut hooks, "--hooks", path)
                .unwrap_err()
                .contains(path)
        );
        for bad in ["0x", "no", "100000000", "+1"] {
            assert!(add_hooks(&mut hooks, "--hook", bad).is_err());
        }
    }
}
fn add_hooks(hooks: &mut BTreeSet<u32>, flag: &str, value: &str) -> Result<(), String> {
    let mut insert = |text: &str| {
        hooks.insert(mods::address(text)?);
        Ok::<_, String>(())
    };
    if flag == "--hook" {
        return insert(value).map_err(|e| format!("{flag}: {e}"));
    }
    let contents = std::fs::read_to_string(value).map_err(|e| format!("{flag} {value}: {e}"))?;
    for (i, line) in contents.lines().enumerate() {
        let text = line.split('#').next().unwrap().trim();
        if !text.is_empty() {
            insert(text).map_err(|e| format!("{value}:{}: {e}", i + 1))?;
        }
    }
    Ok(())
}

fn add_patch(patches: &mut PatchFiles, file: Option<&str>) -> Result<(), String> {
    let file = file.ok_or("--patch requires a file")?;
    patches.push((file.into(), read_patch(file, &BTreeMap::new())?));
    Ok(())
}

fn run(args: impl Iterator<Item = String>) -> Result<(), String> {
    let mut args = args.peekable();
    if args.next_if(|arg| arg == "title").is_some() {
        return commands::title(args);
    }
    if args.next_if(|arg| arg == "setup").is_some() {
        return commands::setup(args);
    }
    if args.next_if(|arg| arg == "run").is_some() {
        return commands::run_helper("runtime", args);
    }
    if args.next_if(|arg| arg == "console").is_some() {
        return commands::run_helper("services", args);
    }
    if args.next_if(|arg| arg == "nand").is_some() {
        return nand::run(args.collect());
    }
    if args.next_if(|arg| arg == "iosu").is_some() {
        rpxrecomp::handle_interrupts();
        return recompile_iosu(args.collect());
    }
    if args.next_if(|arg| arg == "checksum").is_some() {
        return print_checksums(args.collect());
    }
    if args.next_if(|arg| arg == "program").is_some() {
        let (Some(dir), None) = (args.next(), args.next()) else {
            return Err(USAGE.into());
        };
        println!("{}", title::Title::open(Path::new(&dir))?.program.display());
        return Ok(());
    }
    if args.next_if(|arg| arg == "mod").is_some() {
        let (Some(dir), None) = (args.next(), args.next()) else {
            return Err(USAGE.into());
        };
        print!("{}", describe_mod(Path::new(&dir))?);
        return Ok(());
    }
    let mut inputs = Vec::new();
    let mut output = None;
    let mut options = PowerPc {
        skip_host: false,
        ..Default::default()
    };
    rpxrecomp::handle_interrupts();
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "-o" => output = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--runtime" => options.runtime = PathBuf::from(args.next().ok_or(USAGE)?),
            "--mods-dir" => options.mods_dirs.push(PathBuf::from(
                args.next()
                    .filter(|s| !s.is_empty() && !s.starts_with('-'))
                    .ok_or("--mods-dir requires a directory")?,
            )),
            "--patch" => add_patch(&mut options.patches, args.next().as_deref())?,
            "--hook" | "--hooks" => {
                add_hooks(&mut options.hooks, &arg, &args.next().ok_or(USAGE)?)?
            }
            "--backend" => {
                options.llvm = match args.next().as_deref() {
                    Some("c") => false,
                    Some("llvm") => true,
                    _ => return Err("--backend requires c or llvm".into()),
                }
            }
            "-h" | "--help" => {
                println!("{USAGE}");
                return Ok(());
            }
            "--trace-pc" => options.trace_pc = true,
            "--strict" => options.strict = true,
            "--slot" => {
                let name = args.next().ok_or(USAGE)?;
                options.slot = Some(emit::Slot::parse(&name).ok_or(USAGE)?);
            }
            "--storage" => options.storage = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--system-libs" => {
                options.system_libraries = Some(PathBuf::from(args.next().ok_or(USAGE)?))
            }
            "--no-host" => options.skip_host = true,
            "--no-build" => options.build = false,
            "--keep-build" => options.keep = true,
            "--nand" => options.use_nand = true,
            "--gx2" => {
                options.real_gx2 = Some(match args.next().as_deref() {
                    Some("hle") => false,
                    Some("real") => true,
                    _ => return Err("--gx2 expects hle or real".into()),
                })
            }
            "--coreinit" => {
                let value = args.next().ok_or(USAGE)?;
                options.coreinit = Some(if value == "none" {
                    None
                } else {
                    Some(Coreinit::parse(&value))
                });
            }
            _ if !arg.starts_with('-') => inputs.push(PathBuf::from(arg)),
            _ => return Err(USAGE.into()),
        }
    }

    match inputs.as_slice() {
        [] => Err(USAGE.into()),
        [dir] if dir.is_dir() => options.title(&title::Title::open(dir)?, output),
        _ => options.program(inputs, output),
    }
}

/// What a mod's manifest says, as lines of a key, a tab and a value. A list has a line for each item.
fn describe_mod(dir: &Path) -> Result<String, String> {
    let m = mods::read(dir)?;
    let inside = |path: &Path| path.strip_prefix(dir).unwrap().display().to_string();
    let mut lines = vec![
        ("id", m.package),
        ("version", m.version),
        ("name", m.name),
        ("enabled", m.enabled.to_string()),
        ("priority", m.priority.to_string()),
        ("refresh_hz", m.refresh_hz.to_string()),
    ];
    lines.extend(
        m.title_ids
            .iter()
            .map(|id| ("title_id", format!("{id:016x}"))),
    );
    lines.extend(m.programs.into_iter().map(|hash| ("program", hash)));
    lines.extend(m.plugin_path.iter().map(|path| ("plugin", inside(path))));
    for path in &m.patches {
        read_patch(path.to_str().ok_or("non-UTF-8 mod patch path")?, &m.presets)?;
        lines.push(("patch", inside(path)));
    }
    lines.extend(
        m.code_hooks
            .iter()
            .map(|addr| ("code_hook", format!("{addr:08x}"))),
    );
    lines.extend(
        m.data_patches
            .iter()
            .map(|addr| ("data_patch", format!("{addr:08x}"))),
    );
    lines.extend(
        m.presets
            .iter()
            .map(|(name, value)| ("preset", format!("{name} {value}"))),
    );
    Ok(lines
        .iter()
        .map(|(key, value)| format!("{key}\t{value}\n"))
        .collect())
}

/// Prints the checksum Cemu's graphic packs name in `moduleMatches`, for each module.
fn print_checksums(paths: Vec<String>) -> Result<(), String> {
    if paths.is_empty() {
        return Err(USAGE.into());
    }
    for path in paths {
        let module = rpx::Rpx::read(Path::new(&path))?;
        println!("{:#010x} {path}", module.patch_checksum);
    }
    Ok(())
}

/// Recompiles IOSU processes from a decrypted `fw.img` body into `output`, and builds iosu.so there.
fn recompile_iosu(args: Vec<String>) -> Result<(), String> {
    let mut args = args.into_iter();
    let (mut input, mut output, mut listing) = (None, None, None);
    let mut runtime = package::runtime();
    let mut names = Vec::new();
    let mut build = true;
    let mut keep = false;
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "-o" => output = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--process" => names.push(args.next().ok_or(USAGE)?),
            "--runtime" => runtime = PathBuf::from(args.next().ok_or(USAGE)?),
            "--listing" => listing = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--no-build" => build = false,
            "--keep-build" => keep = true,
            _ if !arg.starts_with('-') && input.is_none() => input = Some(PathBuf::from(arg)),
            _ => return Err(USAGE.into()),
        }
    }
    let input = input.ok_or(USAGE)?;

    let destination = match listing {
        Some(path) => compiler::IosuOutput::Listing(path),
        None => compiler::IosuOutput::Bundle {
            output: output.ok_or(USAGE)?,
            build,
            keep,
        },
    };
    compiler::iosu(input, &runtime, names, destination)
}
fn main() -> ExitCode {
    match run(std::env::args().skip(1)) {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("{message}");
            ExitCode::FAILURE
        }
    }
}
