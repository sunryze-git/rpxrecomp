//! Static recompiler for Wii U RPX/RPL executables (C and LLVM IR) and IOSU ARM firmware.

use rpxrecomp::{
    analysis, bundle::Build, cache, cemu_patch, emit, iosu, mods, nand, output, overrides, package,
    rpx, run_make, sha256, title,
};

use overrides::Coreinit;
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::path::{Path, PathBuf};
use std::process::ExitCode;

const USAGE: &str = "usage: rpxrecomp <title-dir> [-o <output-dir>] [--mods-dir <dir> ...] [--storage <dir>] [--no-build | --keep-build] [--nand]
       rpxrecomp <program.rpx> [library.rpl ...] [-o <output-dir>] [--no-build | --keep-build]
options for both: [--runtime <dir>] [--system-libs <dir>] [--trace-pc] [--strict] [--backend c|llvm] [--coreinit <export,...> | all | none] [--gx2 real|hle] [--slot <process>]
                  [--hook <hex-addr> ...] [--hooks <file> ...] [--patch <file> ...]
       rpxrecomp nand init | install | migrate | verify | upgrade
       rpxrecomp iosu <fw-body.bin> -o <output-dir> [--process <name> ...] [--runtime <dir>] [--no-build | --keep-build]
                      [--listing <file>]
       rpxrecomp checksum <module.rpx|.rpl> ...
       rpxrecomp program <title-dir>
       rpxrecomp mod <mod-dir>
Defaults: --backend llvm on x86-64 and ARM64 Linux, c elsewhere; titles with an OS title use --gx2 real --coreinit all; iosu defaults to MCP, ACP, FPD, AUXIL.
Without -o, the bundle goes to the cache, where cafe lists it, and a title uses the NAND.
--nand leaves out vol (use with rpxrecomp nand); --keep-build keeps the generated C and objects in the output.";

const DEFAULT_IOSU_PROCESSES: [&str; 4] = ["MCP", "ACP", "FPD", "AUXIL"];

/// Place each module once. Bind imported data after all the exports have final addresses.
fn load(
    inputs: &[PathBuf],
    coreinit: Option<&Coreinit>,
    mut discovered: HashMap<PathBuf, rpx::Rpx>,
) -> Result<Vec<(String, rpx::Rpx)>, String> {
    let mut modules: Vec<(String, rpx::Rpx)> = Vec::new();
    let mut placed = Placed::default();
    let mut shifts = Vec::new();
    let mut data_exports = rpx::DataExports::new();
    let mut tls_modules = 0;
    for (index, input) in inputs.iter().enumerate() {
        let mut module = match discovered.remove(input) {
            Some(module) => module,
            None => rpx::Rpx::read(input)?,
        };
        let name = title::stem(input);
        let shift = if let Some((_, main)) = modules.first() {
            // All guest threads start with the main executable's r13 and r2.
            module.sda_base = main.sda_base;
            module.sda2_base = main.sda2_base;
            placed.shift_for(&module, index)?
        } else {
            rpx::Shift::default()
        };
        shifts.push(
            module
                .place(shift)
                .map_err(|e| format!("{}: {e}", input.display()))?,
        );
        placed.add(&module);
        module.tls_index = tls_modules;
        tls_modules += module.has_tls() as u32;
        let bound = |export: &rpx::Export| match coreinit {
            Some(coreinit) if is_coreinit(&name) => coreinit.binds(&export.name),
            _ => true,
        };
        for export in module.exports.iter().filter(|e| !e.is_func && bound(e)) {
            data_exports.insert((name.to_lowercase(), export.name.clone()), export.addr);
        }
        modules.push((name, module));
    }
    for ((input, (_, module)), shifts) in inputs.iter().zip(&mut modules).zip(shifts) {
        module
            .link(&shifts, &data_exports)
            .map_err(|e| format!("{}: {e}", input.display()))?;
    }
    Ok(modules)
}

fn is_coreinit(module: &str) -> bool {
    module.eq_ignore_ascii_case("coreinit")
}

/// The highest code and data addresses the modules placed so far occupy.
#[derive(Default)]
struct Placed {
    code_end: u32,
    data_end: u32,
}

impl Placed {
    fn add(&mut self, module: &rpx::Rpx) {
        // A module without sections of a kind reports the extent (u32::MAX, 0).
        for (code, end) in [(true, &mut self.code_end), (false, &mut self.data_end)] {
            *end = (*end).max(module.extent(code).1);
        }
    }

    /// The shift that puts a module's code and data after those placed so far. A kind of section
    /// that no module has yet stays at its link address, as the first module's does.
    fn shift_for(&self, linked: &rpx::Rpx, index: usize) -> Result<rpx::Shift, String> {
        let (code_start, code_end) = linked.extent(true);
        let (data_start, data_end) = linked.extent(false);
        let after = |end: u32, align: u32, start: u32, mod_end: u32| -> Result<u32, String> {
            if end == 0 || mod_end == 0 {
                return Ok(0);
            }
            let aligned = end
                .checked_next_multiple_of(align)
                .ok_or_else(|| format!("placed address {end:#x} overflows alignment {align:#x}"))?;
            let span = mod_end.saturating_sub(start);
            aligned.checked_add(span).ok_or_else(|| {
                format!("placed module end overflows 32 bits at {aligned:#x} + {span:#x}")
            })?;
            Ok(aligned.wrapping_sub(start))
        };
        Ok(rpx::Shift {
            code: after(self.code_end, 0x10_0000, code_start, code_end)?,
            data: after(self.data_end, 0x1_0000, data_start, data_end)?,
            // Import tables of up to 63 libraries fit below the runtime's host addresses at 0xC8000000.
            tables: index as u32 * 0x0020_0000,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn modules_with_thread_local_variables_are_numbered_in_input_order() {
        // The size of each module's thread-local section. An empty one does not count.
        let modules = [None, Some(8), Some(0), None, Some(4), Some(8)];
        let inputs: Vec<PathBuf> = (0..modules.len())
            .map(|n| format!("m{n}.rpl").into())
            .collect();
        let mut discovered = HashMap::new();
        for (input, tls) in inputs.iter().zip(modules) {
            let mut module = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0]);
            if let Some(size) = tls {
                let section = &mut module.sections[0];
                section.flags = 0x0400_0003;
                section.size = size;
                section.data = vec![0; size as usize];
            }
            discovered.insert(input.clone(), module);
        }
        let loaded = load(&inputs, None, discovered).unwrap();
        let numbers: Vec<_> = loaded
            .iter()
            .map(|(_, module)| module.has_tls().then_some(module.tls_index))
            .collect();
        assert_eq!(numbers, [None, Some(0), None, None, Some(1), Some(2)]);
    }

    #[test]
    fn mod_hooks_merge_and_mod_patches_precede_explicit_files() {
        let root = std::env::temp_dir().join(format!("rpx-cli-mods-{}", std::process::id()));
        let dir = root.join("pack");
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(
            dir.join("mod.toml"),
            "[mod]\ntitle_ids=0000000000000001\npatches=['a','b']\ncode_hooks=[1000,1004]",
        )
        .unwrap();
        for (name, value) in [("a", 1), ("b", 2), ("explicit", 3)] {
            std::fs::write(
                dir.join(name),
                format!("[g]\nmoduleMatches=0\n0x1000=.uint {value}"),
            )
            .unwrap();
        }
        let mut hooks = BTreeSet::from([0x1004, 0x1008]);
        let mut patches = Vec::new();
        add_patch(&mut patches, dir.join("explicit").to_str()).unwrap();
        let program = root.join("game.rpx");
        std::fs::write(&program, b"abc").unwrap();
        for (id, programs, hook) in [
            ("same", sha256::bytes(b"abc"), "100c"),
            ("another", sha256::bytes(b"abd"), "1010"),
        ] {
            let dir = root.join(id);
            std::fs::create_dir_all(&dir).unwrap();
            let manifest = format!(
                "[mod]\ntitle_ids=0000000000000001\nprograms={programs}\ncode_hooks={hook}"
            );
            std::fs::write(dir.join("mod.toml"), manifest).unwrap();
        }
        let roots = std::slice::from_ref(&root);
        load_mods(roots, 1, &program, &mut hooks, &mut patches).unwrap();
        std::fs::remove_dir_all(root).unwrap();
        assert_eq!(hooks, BTreeSet::from([0x1000, 0x1004, 0x1008, 0x100c]));
        let mut modules = [("test".into(), rpx::Rpx::from_code(0x1000, 0x1000, &[0]))];
        let mut values = Vec::new();
        for (_, patch) in patches {
            patch.apply(&mut modules).unwrap();
            values.push(modules[0].1.sections[0].data[3]);
        }
        // The two files of the mod are one patch.
        assert_eq!(values, [2, 3]);
    }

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
    fn strict_rejects_unsupported_instructions_and_shift_rejects_overflow() {
        let placed = Placed {
            code_end: 0xFFFF_F800,
            data_end: 0,
        };
        let dummy = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        let err = placed
            .shift_for(&dummy, 1)
            .err()
            .expect("expected overflow");
        assert!(err.contains("overflows"), "{err}");

        let near_end = Placed {
            code_end: 0xFFE0_0000,
            data_end: 0,
        };
        let mut huge_span = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        huge_span.sections[0].size = 0x0030_0000;
        let err = near_end
            .shift_for(&huge_span, 1)
            .err()
            .expect("expected module end overflow");
        assert!(err.contains("placed module end overflows"), "{err}");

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

    #[test]
    fn a_module_without_a_kind_of_section_keeps_the_earlier_ends() {
        let mut code_only = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020; 0x100]);
        code_only.add_data(0x1000_0000, &[0; 0x4000]);
        let mut data_only = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        data_only.sections.remove(0);
        data_only.add_data(0x1001_0000, &[0; 4]);
        let mut placed = Placed::default();
        placed.add(&code_only);
        placed.add(&data_only);
        let next = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        let shift = placed.shift_for(&next, 2).unwrap();
        // Code ends at 0x02000400 in the first module, which the data-only one leaves alone.
        assert_eq!(shift.code, 0x0210_0000 - 0x0200_0000);
        assert_eq!(shift.tables, 0x0040_0000);
        let mut with_data = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        with_data.add_data(0x1000_0000, &[0; 4]);
        // Data ends at 0x10010004 in the second one.
        assert_eq!(
            placed.shift_for(&with_data, 2).unwrap().data,
            0x1002_0000 - 0x1000_0000
        );
    }

    #[test]
    fn a_kind_no_earlier_module_has_stays_at_its_link_address() {
        let mut next = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        next.add_data(0x1000_0000, &[0; 4]);
        let code_only = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        let mut placed = Placed::default();
        placed.add(&code_only);
        let shift = placed.shift_for(&next, 1).unwrap();
        assert_eq!(shift.code, 0x0210_0000 - 0x0200_0000);
        assert_eq!(shift.data, 0);
        let mut data_only = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        data_only.sections.remove(0);
        data_only.add_data(0x1000_0000, &[0; 4]);
        let mut placed = Placed::default();
        placed.add(&data_only);
        let shift = placed.shift_for(&next, 1).unwrap();
        assert_eq!(shift.code, 0);
        assert_eq!(shift.data, 0x1001_0000 - 0x1000_0000);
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

/// Patches, with the name of the file or the mod they come from.
type PatchFiles = Vec<(String, cemu_patch::Patch)>;

/// `presets` are for the names that the file itself gives no value.
fn read_patch(file: &str, presets: &BTreeMap<String, String>) -> Result<cemu_patch::Patch, String> {
    let source = std::fs::read_to_string(file).map_err(|e| format!("{file}: {e}"))?;
    cemu_patch::Patch::parse(file, &source, presets)
}

fn add_patch(patches: &mut PatchFiles, file: Option<&str>) -> Result<(), String> {
    let file = file.ok_or("--patch requires a file")?;
    patches.push((file.into(), read_patch(file, &BTreeMap::new())?));
    Ok(())
}

fn load_mods(
    roots: &[PathBuf],
    title_id: u64,
    program: &Path,
    hooks: &mut BTreeSet<u32>,
    patches: &mut PatchFiles,
) -> Result<(), String> {
    let mut found = Vec::new();
    for root in roots {
        found.extend(mods::discover_for_title(root, title_id));
    }
    found.sort_by(|a, b| a.priority.cmp(&b.priority).then_with(|| a.id.cmp(&b.id)));
    let mut discovered = Vec::new();
    let mut hash = None;
    for m in found {
        if m.patches.is_empty() && m.code_hooks.is_empty() {
            continue;
        }
        if !m.programs.is_empty() {
            if hash.is_none() {
                let sum =
                    sha256::file(program).map_err(|e| format!("{}: {e}", program.display()))?;
                hash = Some(sum);
            }
            if !m.programs.iter().any(|p| Some(p) == hash.as_ref()) {
                println!(
                    "mod {}: skipped, made for another version of this title",
                    m.id
                );
                continue;
            }
        }
        let mut patch = cemu_patch::Patch::default();
        for file in &m.patches {
            let file = file.to_str().ok_or("non-UTF-8 mod patch path")?;
            patch.join(read_patch(file, &m.presets)?);
        }
        if !m.patches.is_empty() {
            discovered.push((format!("mod {}", m.id), patch));
        }
        println!(
            "mod {}: {} hooks, {} patch files",
            m.id,
            m.code_hooks.len(),
            m.patches.len()
        );
        hooks.extend(m.code_hooks);
    }
    patches.splice(..0, discovered);
    Ok(())
}

fn run(args: impl Iterator<Item = String>) -> Result<(), String> {
    let mut patches = Vec::new();
    let mut hooks = BTreeSet::new();
    let mut mods_dirs = Vec::new();
    let mut inputs = Vec::new();
    let mut output = None;
    let mut storage = None;
    let mut system_libraries = None;
    let mut build = true;
    let mut keep = false;
    let mut use_nand = false;
    let mut coreinit_arg: Option<Option<Coreinit>> = None;
    let mut gx2_arg: Option<bool> = None;
    let mut options = emit::Options {
        runtime: package::runtime(),
        trace_pc: false,
        // The LLVM backend builds only Linux programs, for these two.
        llvm: cfg!(all(
            any(target_arch = "x86_64", target_arch = "aarch64"),
            target_os = "linux"
        )),
        title_id: 0,
        app: "app".into(),
        slot: None,
        interrupt_tests: false,
        real_gx2: false,
        strict: false,
    };
    let mut args = args.peekable();
    if args.next_if(|arg| arg == "nand").is_some() {
        return nand::run(args.collect());
    }
    if args.next_if(|arg| arg == "iosu").is_some() {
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
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "-o" => output = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--runtime" => options.runtime = PathBuf::from(args.next().ok_or(USAGE)?),
            "--mods-dir" => mods_dirs.push(PathBuf::from(
                args.next()
                    .filter(|s| !s.is_empty() && !s.starts_with('-'))
                    .ok_or("--mods-dir requires a directory")?,
            )),
            "--patch" => add_patch(&mut patches, args.next().as_deref())?,
            "--hook" | "--hooks" => add_hooks(&mut hooks, &arg, &args.next().ok_or(USAGE)?)?,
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
            "--storage" => storage = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--system-libs" => system_libraries = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--no-build" => build = false,
            "--keep-build" => keep = true,
            "--nand" => use_nand = true,
            "--gx2" => {
                gx2_arg = Some(match args.next().as_deref() {
                    Some("hle") => false,
                    Some("real") => true,
                    _ => return Err("--gx2 expects hle or real".into()),
                })
            }
            "--coreinit" => {
                let value = args.next().ok_or(USAGE)?;
                coreinit_arg = Some(if value == "none" {
                    None
                } else {
                    Some(Coreinit::parse(&value))
                });
            }
            _ if !arg.starts_with('-') => inputs.push(PathBuf::from(arg)),
            _ => return Err(USAGE.into()),
        }
    }
    // Only C records the addresses.
    options.llvm &= !options.trace_pc;
    keep |= !build;
    if keep && output.is_none() {
        return Err("--no-build and --keep-build need -o <output-dir>".into());
    }
    match inputs.as_slice() {
        [] => Err(USAGE.into()),
        [dir] if dir.is_dir() => {
            let title = title::Title::open(dir)?;
            // The cache may be deleted at any time, so no vol with saves goes there.
            use_nand |= output.is_none();
            let output = output.map_or_else(|| cache::title_dir(title.id), Ok)?;
            let storage = storage.or_else(|| title::storage_of(dir));
            let system_libraries = system_libraries
                .or_else(|| storage.as_deref().and_then(title::system_libraries_of));
            let has_real_gx2 = system_libraries
                .as_deref()
                .is_some_and(|d| d.join("gx2.rpl").is_file() && d.join("tcl.rpl").is_file());
            options.real_gx2 = gx2_arg.unwrap_or(has_real_gx2);
            let coreinit = match coreinit_arg {
                Some(explicit) => explicit,
                None if options.real_gx2
                    && system_libraries
                        .as_deref()
                        .is_some_and(|d| d.join("coreinit.rpl").is_file()) =>
                {
                    Some(Coreinit::All)
                }
                None => None,
            };
            options.interrupt_tests = matches!(coreinit, Some(Coreinit::All));
            recompile_title(
                &title,
                storage.as_deref(),
                system_libraries.as_deref(),
                &output,
                options,
                build,
                keep,
                use_nand,
                &mods_dirs,
                hooks,
                patches,
                coreinit.as_ref(),
            )
        }
        _ if !mods_dirs.is_empty() => Err("--mods-dir requires a title directory".into()),
        _ => {
            let output = output.map_or_else(|| cache::program_dir(&inputs[0]), Ok)?;
            options.real_gx2 = gx2_arg.unwrap_or(false);
            let coreinit = coreinit_arg.flatten();
            options.interrupt_tests = matches!(coreinit, Some(Coreinit::All));
            if coreinit.is_some() || options.real_gx2 {
                let dir = system_libraries
                    .or_else(|| inputs[0].parent().map(Path::to_path_buf))
                    .unwrap_or_default();
                if options.real_gx2 {
                    title::add_graphics(&mut inputs, &dir)?;
                }
                if coreinit.is_some() {
                    inputs.push(title::coreinit(&dir)?);
                }
            }
            let target = new_build(&output, keep)?;
            check(&target, &options.app, false, &inputs)?;
            recompile(
                &inputs,
                &target.dir,
                &options,
                coreinit.as_ref(),
                &hooks,
                &patches,
                HashMap::new(),
                inputs.len(),
            )?;
            if !build {
                println!("build with: make -C {} -f Makefile -j", output.display());
                return Ok(());
            }
            finish(target, "", &options.app, &inputs)?;
            println!("run with: {}", output.join(&options.app).display());
            Ok(())
        }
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
    if names.is_empty() {
        names = DEFAULT_IOSU_PROCESSES.iter().map(|s| (*s).into()).collect();
    }
    let file = std::fs::read(&input).map_err(|e| format!("{}: {e}", input.display()))?;
    let image = iosu::Image::parse(&file).map_err(|e| format!("{}: {e}", input.display()))?;
    let mut pids = std::collections::BTreeSet::new();
    for name in &names {
        pids.insert(
            image
                .pid_of(name)
                .ok_or_else(|| format!("no IOSU process {name}"))?,
        );
    }
    if let Some(path) = listing {
        let text = iosu::listing(&image, &pids);
        return std::fs::write(&path, text).map_err(|e| format!("{}: {e}", path.display()));
    }
    let output = output.ok_or(USAGE)?;
    let inputs = [input];
    let target = new_build(&output, keep || !build)?;
    check(&target, "iosu", false, &inputs)?;
    let files = output::Output::new(&target.dir, &inputs).map_err(|e| e.to_string())?;
    let stats = iosu::write(&image, &pids, files, &runtime).map_err(|e| e.to_string())?;
    write_sources(
        &target.dir.join("iosu"),
        [image.fw_sha256.as_str()].into_iter().zip(&inputs),
    )?;
    println!(
        "{} functions, {} instructions, {} jump tables, {} unsupported instructions, {} bad branches",
        stats.functions, stats.instructions, stats.switches, stats.unsupported, stats.bad_branches
    );
    if !build {
        println!("build with: make -C {} -f Makefile -j", output.display());
        return Ok(());
    }
    finish(target, "", "iosu", &inputs)
}

fn new_build(output: &Path, keep: bool) -> Result<Build, String> {
    Build::new(output.to_owned(), keep).map_err(|e| format!("{}: {e}", output.display()))
}

fn check(target: &Build, name: &str, title: bool, inputs: &[PathBuf]) -> Result<(), String> {
    target.check(name, title, inputs).map_err(|e| e.to_string())
}

/// Compiles the sources generated in `sources` below the build and publishes the bundle.
fn finish(target: Build, sources: &str, name: &str, inputs: &[PathBuf]) -> Result<(), String> {
    let sources_dir = target.dir.join(sources);
    // A host that does not build must not cost the finished bundle. IOSU's Makefile has no host.
    if name != "iosu" && std::env::var_os("RPX_SKIP_HOST").is_none() && package::root().is_none() {
        run_make(&sources_dir, "host")?;
    }
    run_make(&sources_dir, "all")?;
    let output = target.output().to_owned();
    target
        .publish(name, !sources.is_empty(), inputs)
        .map_err(|e| format!("{}: {e}", output.display()))
}

/// Recompiles a title into `output/build`, builds `output/<name>` and gives it a `vol` directory.
#[allow(clippy::too_many_arguments)]
fn recompile_title(
    title: &title::Title,
    storage: Option<&Path>,
    system_libraries: Option<&Path>,
    output: &Path,
    mut options: emit::Options,
    build: bool,
    keep: bool,
    use_nand: bool,
    mods_dirs: &[PathBuf],
    mut hooks: BTreeSet<u32>,
    mut patches: PatchFiles,
    coreinit: Option<&Coreinit>,
) -> Result<(), String> {
    println!("{}: title {:016x}", title.name, title.id);
    load_mods(
        mods_dirs,
        title.id,
        &title.program,
        &mut hooks,
        &mut patches,
    )?;
    let mut discovered = HashMap::new();
    let mut inputs = vec![title.program.clone()];
    inputs.extend(title.libraries.iter().cloned());
    let first_system_module = inputs.len();
    match system_libraries {
        Some(dir) => {
            let all_of_coreinit = matches!(coreinit, Some(Coreinit::All));
            inputs.extend(title::system_libraries(
                dir,
                title,
                all_of_coreinit,
                &mut discovered,
            )?);
            if options.real_gx2 {
                title::add_graphics(&mut inputs, dir)?;
            }
            if coreinit.is_some() {
                inputs.push(title::coreinit(dir)?);
            }
        }
        None if options.real_gx2 => {
            return Err("--gx2 real needs the OS title or --system-libs".into());
        }
        None if coreinit.is_some() => {
            return Err("--coreinit needs the OS title or --system-libs".into());
        }
        None => {
            println!("warning: no OS title found, so its system libraries will not be recompiled")
        }
    }
    if storage.is_none() && !use_nand {
        println!("warning: no console storage found, so vol will hold only the title's content");
    }
    options.title_id = title.id;
    let name = emit::bundle_name(&title.name);
    options.app = format!("../{name}");
    let target = new_build(output, keep)?;
    check(&target, &name, true, &inputs)?;
    let sources = target.dir.join("build");
    recompile(
        &inputs,
        &sources,
        &options,
        coreinit,
        &hooks,
        &patches,
        discovered,
        first_system_module,
    )?;

    if use_nand {
        println!("no vol: run with RECOMP_NAND, or with the NAND made by rpxrecomp nand init");
    } else {
        let vol = output.join("vol");
        let created =
            title::make_vol(title, storage, &vol).map_err(|e| format!("{}: {e}", vol.display()))?;
        println!(
            "{} {}",
            if created {
                "wrote"
            } else {
                "kept the existing"
            },
            vol.display()
        );
    }

    if !build {
        println!("build with: make -C {} -f Makefile -j", sources.display());
        return Ok(());
    }
    finish(target, "build", &name, &inputs)?;
    println!("run with: {}", output.join(&name).display());
    Ok(())
}

/// Records where a bundle's original files are, in the format of sha256sum, as `<bundle>.sources`.
/// The bundle holds only their hashes, and the runtime reads their data when the program starts.
fn write_sources<'a>(
    bundle: &Path,
    files: impl Iterator<Item = (&'a str, &'a PathBuf)>,
) -> Result<(), String> {
    let mut text = Vec::new();
    for (hash, file) in files {
        let path = std::fs::canonicalize(file).map_err(|e| format!("{}: {e}", file.display()))?;
        text.extend_from_slice(format!("{hash}  ").as_bytes());
        text.extend_from_slice(path.as_os_str().as_encoded_bytes());
        text.push(b'\n');
    }
    // The name may hold dots, so the extension is added to it.
    let mut path = bundle.as_os_str().to_owned();
    path.push(".sources");
    std::fs::write(&path, text).map_err(|e| format!("{}: {e}", Path::new(&path).display()))
}

/// Recompiles the modules. With `coreinit`, the module named coreinit gets its host overrides and
/// imports bind only to the exports of it that `coreinit` names.
#[allow(clippy::too_many_arguments)]
fn recompile(
    inputs: &[PathBuf],
    output: &Path,
    options: &emit::Options,
    coreinit: Option<&Coreinit>,
    hooks: &BTreeSet<u32>,
    patches: &[(String, cemu_patch::Patch)],
    discovered: HashMap<PathBuf, rpx::Rpx>,
    first_system_module: usize,
) -> Result<(), String> {
    if inputs.len() > 64 {
        return Err("at most 64 modules".into());
    }

    let mut loaded = load(inputs, coreinit, discovered)?;
    for (file, patch) in patches {
        let applied = patch.apply(&mut loaded)?;
        if applied.is_empty() {
            println!("warning: {file}: no patch groups matched any loaded module");
        } else {
            for (module, group) in applied {
                println!("patched {module} [{group}]");
            }
        }
    }
    let mut modules = Vec::new();
    let mut import_base = 0;
    let mut skipped_relocs = 0usize;
    for (index, (name, rpx)) in loaded.iter().enumerate() {
        let mut overrides = match coreinit {
            _ if index >= first_system_module && name.eq_ignore_ascii_case("snd_core") => {
                overrides::Overrides::snd_core(rpx)?
            }
            _ if options.real_gx2 && name.eq_ignore_ascii_case("tcl") => {
                overrides::Overrides::tcl(rpx)?
            }
            Some(coreinit) if is_coreinit(name) => overrides::Overrides::coreinit(rpx, coreinit)?,
            _ => overrides::Overrides::default(),
        };
        if index == 0 {
            overrides.hooks.extend(hooks);
        }
        let program = analysis::Program::analyze(rpx, &overrides.entries());
        for &addr in &overrides.hooks {
            if overrides.functions.contains_key(&addr) {
                println!("warning: {name}: --hook {addr:#010x} ignored (host-overridden function)");
            } else if !program.functions.iter().any(|f| f.entry == addr) {
                println!(
                    "warning: {name}: --hook {addr:#010x} ignored (not an emitted guest function)"
                );
            }
        }
        println!(
            "{name}: {} functions, {} jump tables, {} imports, {} exports",
            program.functions.len(),
            program.switches.len(),
            rpx.imports.len(),
            rpx.exports.len()
        );
        for (kind, count) in &rpx.skipped_relocs {
            println!("warning: {name}: skipped {count} relocations of type {kind}");
        }
        skipped_relocs += rpx.skipped_relocs.values().sum::<usize>();
        modules.push(emit::Module {
            name: name.clone(),
            program,
            import_base,
            overrides,
        });
        import_base += rpx.imports.len();
    }
    if options.strict && skipped_relocs != 0 {
        return Err(format!(
            "--strict: incomplete translation ({skipped_relocs} skipped relocations, 0 bad branches, 0 unsupported instructions)"
        ));
    }
    let files = output::Output::new(output, inputs).map_err(|e| e.to_string())?;
    let stats = emit::write(&modules, files, options).map_err(|e| e.to_string())?;
    let hashes = loaded.iter().map(|(_, rpx)| rpx.sha256.as_str());
    write_sources(&output.join(&options.app), hashes.zip(inputs))?;

    println!("{} instructions", stats.instructions);
    if stats.bad_branches != 0 {
        println!(
            "warning: {} branches leave the known code",
            stats.bad_branches
        );
    }
    for ((op, extended), count) in &stats.unsupported {
        println!("warning: {count} unsupported instructions with opcode {op}/{extended}");
    }
    Ok(())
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
