//! Static recompiler from Wii U RPX executables to C.

mod analysis;
mod arm;
mod emit;
mod iosu;
mod nand;
mod output;
mod overrides;
mod ppc;
mod rpx;
mod title;

use overrides::Coreinit;
use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::process::{Command, ExitCode};

const USAGE: &str = "usage: rpxrecomp <title-dir> -o <output-dir> [--storage <dir>] [--system-libs <dir>] [--no-build] [--nand] [--clean]
       rpxrecomp <program.rpx> [library.rpl ...] -o <output-dir> [--no-build] [--clean]
options for both: [--runtime <dir>] [--trace-pc] [--coreinit <export,...> | all | none] [--gx2 real|hle] [--slot <process>]
       rpxrecomp nand init | migrate | verify | upgrade
       rpxrecomp iosu <fw-body.bin> -o <output-dir> [--process <name> ...] [--runtime <dir>] [--no-build] [--clean]
                      [--listing <file>]
Defaults: titles with an OS title use --gx2 real --coreinit all; iosu defaults to MCP, ACP, FPD, AUXIL.
--nand leaves out vol (use with rpxrecomp nand); --clean removes intermediate C/object files after linking.";

const DEFAULT_IOSU_PROCESSES: [&str; 4] = ["MCP", "ACP", "FPD", "AUXIL"];

/// Rounds up to a multiple of `align`, a power of two.
fn align_up(value: u32, align: u32) -> u32 {
    (value + align - 1) & !(align - 1)
}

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
    for (index, input) in inputs.iter().enumerate() {
        let mut module = match discovered.remove(input) {
            Some(module) => module,
            None => rpx::Rpx::read(input)?,
        };
        let name = input
            .file_stem()
            .unwrap_or_default()
            .to_string_lossy()
            .into_owned();
        let shift = if let Some((_, main)) = modules.first() {
            // All guest threads start with the main executable's r13 and r2.
            module.sda_base = main.sda_base;
            module.sda2_base = main.sda2_base;
            placed.shift_for(&module, index)
        } else {
            rpx::Shift::default()
        };
        shifts.push(
            module
                .place(shift)
                .map_err(|e| format!("{}: {e}", input.display()))?,
        );
        placed.add(&module);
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
            let (low, high) = module.extent(code);
            if low != u32::MAX {
                *end = (*end).max(high);
            }
        }
    }

    /// The shift that puts a module's code and data after those placed so far. A kind of section
    /// that no module has yet stays at its link address, as the first module's does.
    fn shift_for(&self, linked: &rpx::Rpx, index: usize) -> rpx::Shift {
        let (code_start, _) = linked.extent(true);
        let (data_start, _) = linked.extent(false);
        let after = |end: u32, align: u32, start: u32| match end {
            0 => 0,
            _ => align_up(end, align).wrapping_sub(start),
        };
        rpx::Shift {
            code: after(self.code_end, 0x10_0000, code_start),
            data: after(self.data_end, 0x1_0000, data_start),
            // Import tables of up to 63 libraries fit below the runtime's host addresses at 0xC8000000.
            tables: index as u32 * 0x0020_0000,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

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

    #[test]
    fn meminfo_prefers_available_over_total() {
        let sample = "MemTotal:       32768000 kB\nMemFree:         1000000 kB\nMemAvailable:    6291456 kB\n";
        assert_eq!(parse_meminfo_kib(sample), Some(6_291_456));
    }

    #[test]
    fn meminfo_falls_back_to_total() {
        let sample = "MemTotal:        4194304 kB\nMemFree:         1000000 kB\n";
        assert_eq!(parse_meminfo_kib(sample), Some(4_194_304));
        assert_eq!(parse_meminfo_kib("Buffers: 1234 kB\n"), None);
    }

    #[test]
    fn jobs_capped_by_ram_and_cpu() {
        assert_eq!(cap_jobs(16, Some(6 * 1024 * 1024)), 6);
        assert_eq!(cap_jobs(4, Some(32 * 1024 * 1024)), 4);
        assert_eq!(cap_jobs(16, Some(512 * 1024)), 1);
        assert_eq!(cap_jobs(8, None), 8);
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
        let shift = placed.shift_for(&next, 2);
        // Code ends at 0x02000400 in the first module, which the data-only one leaves alone.
        assert_eq!(shift.code, 0x0210_0000 - 0x0200_0000);
        assert_eq!(shift.tables, 0x0040_0000);
        let mut with_data = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        with_data.add_data(0x1000_0000, &[0; 4]);
        // Data ends at 0x10010004 in the second one.
        assert_eq!(placed.shift_for(&with_data, 2).data, 0x1002_0000 - 0x1000_0000);
    }

    #[test]
    fn a_kind_no_earlier_module_has_stays_at_its_link_address() {
        let mut next = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        next.add_data(0x1000_0000, &[0; 4]);
        let code_only = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        let mut placed = Placed::default();
        placed.add(&code_only);
        let shift = placed.shift_for(&next, 1);
        assert_eq!(shift.code, 0x0210_0000 - 0x0200_0000);
        assert_eq!(shift.data, 0);
        let mut data_only = rpx::Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4E80_0020]);
        data_only.sections.remove(0);
        data_only.add_data(0x1000_0000, &[0; 4]);
        let mut placed = Placed::default();
        placed.add(&data_only);
        let shift = placed.shift_for(&next, 1);
        assert_eq!(shift.code, 0);
        assert_eq!(shift.data, 0x1001_0000 - 0x1000_0000);
    }
}

fn run() -> Result<(), String> {
    let mut inputs = Vec::new();
    let mut output = None;
    let mut storage = None;
    let mut system_libraries = None;
    let mut build = true;
    let mut clean = false;
    let mut use_nand = false;
    let mut coreinit_arg: Option<Option<Coreinit>> = None;
    let mut gx2_arg: Option<bool> = None;
    let mut options = emit::Options {
        runtime: PathBuf::from(concat!(env!("CARGO_MANIFEST_DIR"), "/runtime")),
        trace_pc: false,
        title_id: 0,
        app: "app".into(),
        slot: None,
        interrupt_tests: false,
        real_gx2: false,
    };
    let mut args = std::env::args().skip(1).peekable();
    if args.next_if(|arg| arg == "nand").is_some() {
        return nand::run(args.collect());
    }
    if args.next_if(|arg| arg == "iosu").is_some() {
        return recompile_iosu(args.collect());
    }
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "-o" => output = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--runtime" => options.runtime = PathBuf::from(args.next().ok_or(USAGE)?),
            "--trace-pc" => options.trace_pc = true,
            "--slot" => {
                let name = args.next().ok_or(USAGE)?;
                options.slot = Some(emit::Slot::parse(&name).ok_or(USAGE)?);
            }
            "--storage" => storage = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--system-libs" => system_libraries = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--no-build" => build = false,
            "--clean" => clean = true,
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
    let output = output.ok_or(USAGE)?;
    match inputs.as_slice() {
        [] => Err(USAGE.into()),
        [dir] if dir.is_dir() => {
            let title = title::Title::open(dir)?;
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
                clean,
                use_nand,
                coreinit.as_ref(),
            )
        }
        _ => {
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
            recompile(
                &inputs,
                &output,
                &options,
                coreinit.as_ref(),
                HashMap::new(),
                inputs.len(),
            )?;
            if !build {
                println!("build with: make -C {} -f Makefile -j", output.display());
                return Ok(());
            }
            run_make(&output, "all")?;
            if clean {
                run_make(&output, "clean-intermediates")?;
            }
            println!("run with: {}", output.join(&options.app).display());
            Ok(())
        }
    }
}

// Peak compile RSS measured at ~576 MiB for generated C and ~624 MiB for host C++; budget 1 GiB/job.
const KIB_PER_JOB: u64 = 1024 * 1024;

fn parse_meminfo_kib(text: &str) -> Option<u64> {
    let mut total = None;
    for line in text.lines() {
        let mut parts = line.split_whitespace();
        match parts.next() {
            Some("MemAvailable:") => return parts.next()?.parse().ok(),
            Some("MemTotal:") => total = parts.next().and_then(|v| v.parse().ok()),
            _ => {}
        }
    }
    total
}

fn cap_jobs(cpus: usize, mem_kib: Option<u64>) -> usize {
    let cpus = cpus.max(1);
    match mem_kib {
        Some(kib) if kib > 0 => cpus.min((kib / KIB_PER_JOB).max(1) as usize),
        _ => cpus,
    }
}

fn build_jobs() -> usize {
    if let Ok(text) = std::env::var("JOBS")
        && let Ok(n) = text.trim().parse::<usize>()
        && n > 0
    {
        return n;
    }
    let cpus = std::thread::available_parallelism().map_or(4, |n| n.get());
    let mem_kib = std::fs::read_to_string("/proc/meminfo")
        .ok()
        .as_deref()
        .and_then(parse_meminfo_kib);
    cap_jobs(cpus, mem_kib)
}

fn run_make(dir: &Path, target: &str) -> Result<(), String> {
    let jobs = build_jobs();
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

/// Recompiles IOSU processes from a decrypted `fw.img` body into `output`, and builds iosu.so there.
fn recompile_iosu(args: Vec<String>) -> Result<(), String> {
    let mut args = args.into_iter();
    let (mut input, mut output, mut listing) = (None, None, None);
    let mut runtime = PathBuf::from(concat!(env!("CARGO_MANIFEST_DIR"), "/runtime"));
    let mut names = Vec::new();
    let mut build = true;
    let mut clean = false;
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "-o" => output = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--process" => names.push(args.next().ok_or(USAGE)?),
            "--runtime" => runtime = PathBuf::from(args.next().ok_or(USAGE)?),
            "--listing" => listing = Some(PathBuf::from(args.next().ok_or(USAGE)?)),
            "--no-build" => build = false,
            "--clean" => clean = true,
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
        pids.insert(image.pid_of(name).ok_or_else(|| format!("no IOSU process {name}"))?);
    }
    if let Some(path) = listing {
        let text = iosu::listing(&image, &pids);
        return std::fs::write(&path, text).map_err(|e| format!("{}: {e}", path.display()));
    }
    let output = output.ok_or(USAGE)?;
    let files = output::Output::new(&output, &[input]).map_err(|e| e.to_string())?;
    let stats = iosu::write(&image, &pids, files, &runtime).map_err(|e| e.to_string())?;
    println!(
        "{} functions, {} instructions, {} jump tables, {} unsupported instructions, {} bad branches",
        stats.functions, stats.instructions, stats.switches, stats.unsupported, stats.bad_branches
    );
    if !build {
        println!("build with: make -C {} -f Makefile -j", output.display());
        return Ok(());
    }
    run_make(&output, "all")?;
    if clean {
        run_make(&output, "clean-intermediates")?;
    }
    Ok(())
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
    clean: bool,
    use_nand: bool,
    coreinit: Option<&Coreinit>,
) -> Result<(), String> {
    println!("{}: title {:016x}", title.name, title.id);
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
        None if coreinit.is_some() => return Err("--coreinit needs the OS title".into()),
        None => {
            println!("warning: no OS title found, so its system libraries will not be recompiled")
        }
    }
    if storage.is_none() && !use_nand {
        println!("warning: no console storage found, so vol will hold only the title's content");
    }
    options.title_id = title.id;
    options.app = format!("../{}", title.name);
    let sources = output.join("build");
    recompile(
        &inputs,
        &sources,
        &options,
        coreinit,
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
    run_make(&sources, "all")?;
    if clean {
        run_make(&sources, "clean-intermediates")?;
    }
    println!("run with: {}", output.join(&title.name).display());
    Ok(())
}

/// Recompiles the modules. With `coreinit`, the module named coreinit gets its host overrides and
/// imports bind only to the exports of it that `coreinit` names.
fn recompile(
    inputs: &[PathBuf],
    output: &Path,
    options: &emit::Options,
    coreinit: Option<&Coreinit>,
    discovered: HashMap<PathBuf, rpx::Rpx>,
    first_system_module: usize,
) -> Result<(), String> {
    if inputs.len() > 64 {
        return Err("at most 64 modules".into());
    }

    let loaded = load(inputs, coreinit, discovered)?;
    let mut modules = Vec::new();
    let mut import_base = 0;
    for (index, (name, rpx)) in loaded.iter().enumerate() {
        let overrides = match coreinit {
            _ if index >= first_system_module && name.eq_ignore_ascii_case("snd_core") => {
                overrides::Overrides::snd_core(rpx)?
            }
            _ if options.real_gx2 && name.eq_ignore_ascii_case("tcl") => {
                overrides::Overrides::tcl(rpx)?
            }
            Some(coreinit) if is_coreinit(name) => overrides::Overrides::coreinit(rpx, coreinit)?,
            _ => overrides::Overrides::default(),
        };
        let program = analysis::Program::analyze(rpx, &overrides.entries());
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
        modules.push(emit::Module {
            name: name.clone(),
            program,
            import_base,
            overrides,
        });
        import_base += rpx.imports.len();
    }
    let files = output::Output::new(output, inputs).map_err(|e| e.to_string())?;
    let stats = emit::write(&modules, files, options).map_err(|e| e.to_string())?;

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
    match run() {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("{message}");
            ExitCode::FAILURE
        }
    }
}
