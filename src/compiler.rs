//! Compile and publish a PowerPC program, installed title or IOSU image without a frontend.
use crate::{
    analysis, bundle::Build, cache, cemu_patch, emit, iosu, mods, output, overrides, package, rpx,
    sha256, title,
};
use overrides::Coreinit;
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::path::{Path, PathBuf};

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

/// Patches, with the name of the file or the mod they come from.
pub type PatchFiles = Vec<(String, cemu_patch::Patch)>;

fn patch_source(file: &str) -> Result<String, String> {
    std::fs::read_to_string(file).map_err(|e| format!("{file}: {e}"))
}

/// `presets` are for the names that the file itself gives no value.
pub fn read_patch(
    file: &str,
    presets: &BTreeMap<String, String>,
) -> Result<cemu_patch::Patch, String> {
    cemu_patch::Patch::parse(file, &patch_source(file)?, presets)
}

/// Return the code hashes in application order. Match codeHash in platform/modstore.cpp.
fn load_mods(
    roots: &[PathBuf],
    title_id: u64,
    program: &Path,
    hooks: &mut BTreeSet<u32>,
    patches: &mut PatchFiles,
) -> Result<Vec<[u8; 32]>, String> {
    let mut found = Vec::new();
    for root in roots {
        found.extend(mods::discover_for_title(root, title_id));
    }
    found.sort_by(|a, b| a.priority.cmp(&b.priority).then_with(|| a.id.cmp(&b.id)));
    let mut discovered = Vec::new();
    let mut hashes = Vec::new();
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
        let mut code = Vec::new();
        for file in &m.patches {
            let file = file.to_str().ok_or("non-UTF-8 mod patch path")?;
            let source = patch_source(file)?;
            patch.join(cemu_patch::Patch::parse(file, &source, &m.presets)?);
            code.extend(sha256::digest(source.as_bytes()));
        }
        for hook in &m.code_hooks {
            code.extend(format!("{hook} ").as_bytes());
        }
        for (name, value) in &m.presets {
            code.extend(format!("{name} {value}\n").as_bytes());
        }
        hashes.push(sha256::digest(&code));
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
    Ok(hashes)
}

/// Inputs and translation policy shared by title and standalone builds.
/// By default a library caller builds just the bundle. The CLI also builds Cafe.
pub struct PowerPc {
    pub runtime: PathBuf,
    pub llvm: bool,
    pub trace_pc: bool,
    pub strict: bool,
    pub slot: Option<emit::Slot>,
    pub storage: Option<PathBuf>,
    pub system_libraries: Option<PathBuf>,
    pub mods_dirs: Vec<PathBuf>,
    pub hooks: BTreeSet<u32>,
    pub patches: PatchFiles,
    /// Infer from the OS title when absent. Some(None) disables coreinit.
    pub coreinit: Option<Option<Coreinit>>,
    pub real_gx2: Option<bool>,
    pub use_nand: bool,
    pub build: bool,
    pub keep: bool,
    pub skip_host: bool,
    /// Where to find the host for the generated launcher, independently of the bundle's location.
    pub build_root: Option<PathBuf>,
}

impl Default for PowerPc {
    fn default() -> Self {
        Self {
            runtime: package::runtime(),
            llvm: cfg!(all(
                any(target_arch = "x86_64", target_arch = "aarch64"),
                target_os = "linux"
            )),
            trace_pc: false,
            strict: false,
            slot: None,
            storage: None,
            system_libraries: None,
            mods_dirs: Vec::new(),
            hooks: BTreeSet::new(),
            patches: Vec::new(),
            coreinit: None,
            real_gx2: None,
            use_nand: false,
            build: true,
            keep: false,
            skip_host: true,
            build_root: None,
        }
    }
}

impl PowerPc {
    fn options(&self, output: Option<&Path>) -> Result<emit::Options, String> {
        if (self.keep || !self.build) && output.is_none() {
            return Err("--no-build and --keep-build need -o <output-dir>".into());
        }
        Ok(emit::Options {
            runtime: self.runtime.clone(),
            // Only C records the addresses.
            llvm: self.llvm && !self.trace_pc,
            trace_pc: self.trace_pc,
            strict: self.strict,
            slot: self.slot,
            app: "app".into(),
            ..Default::default()
        })
    }

    /// Build a title opened by the caller. Cached builds never put saves in the cache.
    pub fn title(self, title: &title::Title, output: Option<PathBuf>) -> Result<(), String> {
        let mut options = self.options(output.as_deref())?;
        let use_nand = self.use_nand || output.is_none();
        let output = output.map_or_else(|| cache::title_dir(title.id), Ok)?;
        let storage = self
            .storage
            .or_else(|| title.content.parent().and_then(title::storage_of));
        let storage = storage.as_deref();
        let system_libraries = self
            .system_libraries
            .or_else(|| storage.and_then(title::system_libraries_of));
        let system_libraries = system_libraries.as_deref();
        let has_real_gx2 = system_libraries
            .is_some_and(|d| d.join("gx2.rpl").is_file() && d.join("tcl.rpl").is_file());
        options.real_gx2 = self.real_gx2.unwrap_or(has_real_gx2);
        let coreinit = match self.coreinit {
            Some(explicit) => explicit,
            None if options.real_gx2
                && system_libraries.is_some_and(|d| d.join("coreinit.rpl").is_file()) =>
            {
                Some(Coreinit::All)
            }
            None => None,
        };
        options.interrupt_tests = matches!(coreinit, Some(Coreinit::All));

        let coreinit = coreinit.as_ref();
        let mut hooks = self.hooks;
        let mut patches = self.patches;
        println!("{}: title {:016x}", title.name, title.id);
        options.code_mods = load_mods(
            &self.mods_dirs,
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
                println!(
                    "warning: no OS title found, so its system libraries will not be recompiled"
                )
            }
        }
        if storage.is_none() && !use_nand {
            println!(
                "warning: no console storage found, so vol will hold only the title's content"
            );
        }
        options.title_id = title.id;
        options.cache_objects = self.build && !self.keep && title.id >> 32 == 0x0005_0000;
        let name = emit::bundle_name(&title.name);
        options.app = format!("../{name}");
        let target = new_build(&output, self.keep || !self.build)?;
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
            let created = title::make_vol(title, storage, &vol)
                .map_err(|e| format!("{}: {e}", vol.display()))?;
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

        if !self.build {
            println!("build with: make -C {} -f Makefile -j", sources.display());
            return Ok(());
        }
        finish(
            target,
            "build",
            &name,
            &inputs,
            self.skip_host,
            self.build_root.as_deref(),
        )?;
        println!("run with: {}", output.join(&name).display());
        Ok(())
    }

    /// Build a standalone RPX followed by its RPLs, in load order.
    pub fn program(self, mut inputs: Vec<PathBuf>, output: Option<PathBuf>) -> Result<(), String> {
        let mut options = self.options(output.as_deref())?;
        if !self.mods_dirs.is_empty() {
            return Err("--mods-dir requires a title directory".into());
        }
        if inputs.is_empty() {
            return Err("missing RPX program".into());
        }
        let output = output.map_or_else(|| cache::program_dir(&inputs[0]), Ok)?;
        options.real_gx2 = self.real_gx2.unwrap_or(false);
        let coreinit = self.coreinit.flatten();
        options.interrupt_tests = matches!(coreinit, Some(Coreinit::All));
        if coreinit.is_some() || options.real_gx2 {
            let dir = self
                .system_libraries
                .or_else(|| inputs[0].parent().map(Path::to_path_buf))
                .unwrap_or_default();
            if options.real_gx2 {
                title::add_graphics(&mut inputs, &dir)?;
            }
            if coreinit.is_some() {
                inputs.push(title::coreinit(&dir)?);
            }
        }
        let target = new_build(&output, self.keep || !self.build)?;
        check(&target, &options.app, false, &inputs)?;
        recompile(
            &inputs,
            &target.dir,
            &options,
            coreinit.as_ref(),
            &self.hooks,
            &self.patches,
            HashMap::new(),
            inputs.len(),
        )?;
        if !self.build {
            println!("build with: make -C {} -f Makefile -j", output.display());
            return Ok(());
        }
        finish(
            target,
            "",
            &options.app,
            &inputs,
            self.skip_host,
            self.build_root.as_deref(),
        )?;
        println!("run with: {}", output.join(&options.app).display());
        Ok(())
    }
}

pub enum IosuOutput {
    Listing(PathBuf),
    Bundle {
        output: PathBuf,
        build: bool,
        keep: bool,
    },
}

/// Translate the selected IOSU processes. An empty list selects the system defaults.
pub fn iosu(
    input: PathBuf,
    runtime: &Path,
    mut names: Vec<String>,
    destination: IosuOutput,
) -> Result<(), String> {
    if names.is_empty() {
        names = DEFAULT_IOSU_PROCESSES.iter().map(|s| (*s).into()).collect();
    }
    let file = std::fs::read(&input).map_err(|e| format!("{}: {e}", input.display()))?;
    let image = iosu::Image::parse(&file).map_err(|e| format!("{}: {e}", input.display()))?;
    let mut pids = BTreeSet::new();
    for name in &names {
        pids.insert(
            image
                .pid_of(name)
                .ok_or_else(|| format!("no IOSU process {name}"))?,
        );
    }

    let (output, build, keep) = match destination {
        IosuOutput::Listing(path) => {
            let text = iosu::listing(&image, &pids);
            return std::fs::write(&path, text).map_err(|e| format!("{}: {e}", path.display()));
        }
        IosuOutput::Bundle {
            output,
            build,
            keep,
        } => (output, build, keep),
    };
    let inputs = [input];
    let target = new_build(&output, keep || !build)?;
    check(&target, "iosu", false, &inputs)?;
    let files = output::Output::new(&target.dir, &inputs).map_err(|e| e.to_string())?;
    let stats = iosu::write(&image, &pids, files, runtime).map_err(|e| e.to_string())?;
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
    // The MinGW rules can still build the import library when the host has not been built yet.
    finish(target, "", "iosu", &inputs, false, None)
}

fn new_build(output: &Path, keep: bool) -> Result<Build, String> {
    Build::new(output.to_owned(), keep).map_err(|e| format!("{}: {e}", output.display()))
}

fn check(target: &Build, name: &str, title: bool, inputs: &[PathBuf]) -> Result<(), String> {
    target.check(name, title, inputs).map_err(|e| e.to_string())
}

/// Compiles the sources generated in `sources` below the build and publishes the bundle.
fn finish(
    target: Build,
    sources: &str,
    name: &str,
    inputs: &[PathBuf],
    skip_host: bool,
    build_root: Option<&Path>,
) -> Result<(), String> {
    let sources_dir = target.dir.join(sources);
    // A host that does not build must not cost the finished bundle. IOSU's Makefile has no host.
    if name != "iosu"
        && !skip_host
        && std::env::var_os("RPX_SKIP_HOST").is_none()
        && package::root().is_none()
    {
        crate::make_bundle(&sources_dir, "host", false, build_root)?;
    }
    crate::make_bundle(&sources_dir, "all", skip_host, build_root)?;
    let output = target.output().to_owned();
    target
        .publish(name, !sources.is_empty(), inputs)
        .map_err(|e| format!("{}: {e}", output.display()))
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
        let file = dir.join("explicit");
        let file = file.to_str().unwrap();
        patches.push((file.into(), read_patch(file, &BTreeMap::new()).unwrap()));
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
    fn shift_rejects_overflow() {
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
