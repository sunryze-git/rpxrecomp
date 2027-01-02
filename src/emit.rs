//! LLVM IR generation for an analyzed program.

use crate::analysis::{Function, Program};
use crate::emit_llvm::{self, Body, Chunk};
use crate::output::Output;
use crate::overrides::Overrides;
use crate::parallel::in_order;
use crate::ppc::{self, Flow, Insn};
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write as _;
use std::io;
use std::path::PathBuf;

const CHUNK_BYTES: usize = 4 << 20;
// Start a file at each of these guest address boundaries, so that a function that a patch or a hook makes
// longer cannot shift every later file, which the object cache would then miss.
const IR_RANGE: u32 = 64 * 1024;

#[derive(Default)]
pub struct Options {
    pub runtime: PathBuf,
    pub trace_pc: bool,
    /// What `OSGetTitleID` returns unless `RECOMP_TITLE_ID` overrides it.
    pub title_id: u64,
    /// Only for a freshly generated, private game build.
    pub cache_objects: bool,
    /// Hashes of the code mods compiled into this title, in application order.
    pub code_mods: Vec<[u8; 32]>,
    /// The executable's path, relative to the output directory.
    pub app: String,
    /// The guest process the program runs as; root for root.rpx and the master otherwise.
    pub slot: Option<Slot>,
    /// Tests for a pending interrupt at loop back-edges, as coreinit's scheduler needs.
    pub interrupt_tests: bool,
    /// Reject incomplete translations before publishing generated files.
    pub strict: bool,
}

/// The guest processes one host process can hold. Each has its own 4 GiB guest address space at
/// `(slot + 1) << 32`, which the generated code has as a constant.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Slot {
    Root,
    Master,
    Hbm,
    Error,
    Overlay,
}

impl Slot {
    pub fn parse(text: &str) -> Option<Slot> {
        match text {
            "root" => Some(Slot::Root),
            "master" => Some(Slot::Master),
            "hbm" => Some(Slot::Hbm),
            "error" => Some(Slot::Error),
            "overlay" => Some(Slot::Overlay),
            _ => None,
        }
    }

    pub fn mem_base(self) -> u64 {
        (self as u64 + 1) << 32
    }
}

#[derive(Default)]
pub struct Stats {
    pub instructions: usize,
    /// Untranslated instructions by (primary opcode, extended opcode).
    pub unsupported: BTreeMap<(u32, u32), usize>,
    pub bad_branches: usize,
}

/// One recompiled executable or library. Import indices are numbered across all modules.
pub struct Module<'a> {
    pub name: String,
    pub program: Program<'a>,
    pub import_base: usize,
    pub overrides: Overrides,
}

/// The program's guest setjmp functions and the functions that may longjmp, by entry. See "Guest
/// setjmp and longjmp" in docs/internals.md.
#[derive(Default)]
struct GuestJumps {
    setjmps: BTreeSet<u32>,
    longjmps: BTreeSet<u32>,
}

impl GuestJumps {
    /// A setjmp is a leaf that stores r1 and LR, through mflr, into the buffer at r3. A longjmp
    /// takes r1 from memory other than the stack.
    fn find(program: &Program<'_>) -> GuestJumps {
        let mut jumps = GuestJumps::default();
        for function in &program.functions {
            let code = || {
                function
                    .body
                    .iter()
                    .map(|&addr| (addr, program.word(addr).unwrap()))
            };
            if code().any(|(_, word)| ppc::loads_stack_pointer(word)) {
                jumps.longjmps.insert(function.entry);
            }
            let leaf = code().all(|(addr, word)| {
                !matches!(
                    ppc::flow(word, addr),
                    Flow::Call(_) | Flow::CondCall(_) | Flow::IndirectCall
                )
            });
            let stored: BTreeSet<u32> = code().filter_map(|(_, w)| ppc::stores_to_r3(w)).collect();
            let link = code()
                .filter_map(|(_, w)| ppc::mflr(w))
                .any(|r| stored.contains(&r));
            if leaf && link && stored.contains(&1) {
                jumps.setjmps.insert(function.entry);
            }
        }
        jumps
    }
}

impl Stats {
    fn count(&mut self, instructions: usize, body: &Body) {
        self.instructions += instructions;
        self.bad_branches += body.bad_branches();
        for &word in body.unsupported() {
            let insn = Insn(word);
            *self.unsupported.entry((insn.op(), insn.xo())).or_default() += 1;
        }
    }
}

/// The bundle's file name for a program named `stem`. The generated Makefile and its recipes expand
/// the name, so each ASCII byte that make or the shell could act on is written as `_` and two hex digits.
pub fn bundle_name(stem: &str) -> String {
    let mut name = String::new();
    for c in stem.chars() {
        if c.is_ascii_alphanumeric() || "._-+@,".contains(c) || !c.is_ascii() {
            name.push(c);
        } else {
            write!(name, "_{:02x}", c as u32).unwrap();
        }
    }
    name
}

// Encode arbitrary input stems as safe, unambiguous Make and IR identifiers.
pub(crate) fn module_names(modules: &[Module<'_>]) -> Vec<String> {
    let mut seen = BTreeSet::new();
    modules
        .iter()
        .map(|module| {
            let mut stem = String::from("mod_");
            for byte in module.name.bytes() {
                if byte.is_ascii_alphanumeric() {
                    stem.push(byte as char);
                } else {
                    write!(stem, "_{byte:02x}").unwrap();
                }
            }
            let mut name = stem.clone();
            let mut n = 0;
            while !seen.insert(name.to_ascii_lowercase()) {
                n += 1;
                name = format!("{stem}__{n}");
            }
            name
        })
        .collect()
}

pub fn write(
    modules: &[Module<'_>],
    mut output: Output<'_>,
    options: &Options,
) -> io::Result<Stats> {
    let name = options.app.strip_prefix("../").unwrap_or(&options.app);
    if bundle_name(name) != name {
        return Err(io::Error::other(format!(
            "{:?}: not a bundle name",
            options.app
        )));
    }
    output.check(&options.app)?;
    output.check(&format!("{}.so", options.app))?;
    output.check(&format!("{}.so.build.json", options.app))?;
    let mut stats = Stats::default();
    let mut hooks = BTreeSet::new();
    let mut rules = String::from(".DEFAULT_GOAL := all\n");
    if options.cache_objects
        && let Ok(version) = crate::sha256::file(std::path::Path::new("/proc/self/exe"))
    {
        writeln!(
            rules,
            "RPX_CACHE_BUILD := {:016x}-{version}",
            options.title_id
        )
        .unwrap();
    }
    if options.title_id != 0 {
        rules.push_str("export RPX_CODE_MODS :=");
        for hash in &options.code_mods {
            rules.push(' ');
            for byte in hash {
                write!(rules, "{byte:02x}").unwrap();
            }
        }
        rules.push('\n');
    }
    let slot = options
        .slot
        .unwrap_or(if modules[0].name.eq_ignore_ascii_case("root") {
            Slot::Root
        } else {
            Slot::Master
        });
    // GX2 writes commands through the write-gather pipe that TCL sets up.
    let gather_pipe = modules
        .iter()
        .skip(1)
        .any(|m| m.name.eq_ignore_ascii_case("tcl"));
    let header = emit_llvm::header(gather_pipe);
    let threads = crate::build_jobs();
    for (module, name) in modules.iter().zip(module_names(modules)) {
        let overrides = &module.overrides;
        let jumps = GuestJumps::find(&module.program);
        let import_prefix = format!("{name}_");
        let lowering = emit_llvm::Module {
            program: &module.program,
            polls: options.interrupt_tests,
            trace_pc: options.trace_pc,
            import_prefix: &import_prefix,
            special_memory: special_memory(module),
            host_functions: &overrides.functions,
            hooks: &overrides.hooks,
            save_points: &overrides.save_points,
            setjmps: &jumps.setjmps,
            longjmps: &jumps.longjmps,
        };
        let mut chunks = Vec::<Chunk>::new();
        let functions = &module.program.functions;
        let lower = |f: &Function| emit_llvm::lower(&lowering, f);
        let bodies = in_order(threads, functions, lower, |_| false);
        for (function, body) in functions.iter().zip(bodies) {
            let addr = function.entry;
            if overrides.hooks.contains(&addr) && !overrides.functions.contains_key(&addr) {
                hooks.insert(addr);
            }
            stats.count(function.body.len(), &body);
            if chunks.last().is_none_or(|chunk| {
                chunk.bytes >= CHUNK_BYTES || chunk.start() / IR_RANGE != addr / IR_RANGE
            }) {
                chunks.push(Chunk::default());
            }
            chunks.last_mut().unwrap().add(addr, body);
        }
        let direct = Chunk::direct_entries(&chunks);
        // In batches, so that only a few finished files are in memory.
        for batch in chunks.chunks(threads) {
            let render = |chunk: &Chunk| format!("{header}{}", chunk.finish(&direct));
            let texts = in_order(threads, batch, render, |_| false);
            for (chunk, text) in batch.iter().zip(texts) {
                let stem = format!("{name}_{:08x}", chunk.start());
                output.code(&stem, text.as_bytes())?;
            }
        }
    }
    let text = crate::emit_tables::write(modules, &hooks, options.title_id);
    output.code("recomp_tables", text.as_bytes())?;
    // In a file of its own, so that no function has the base of guest memory as an immediate.
    output.code("recomp_memory", crate::emit_tables::MEMORY.as_bytes())?;
    let runtime = output.runtime(&options.runtime)?;
    let makefile = format!(
        "RUNTIME := {}\nAPP := {}\nMEM_BASE := {:#x}\n{rules}",
        runtime,
        options.app,
        slot.mem_base()
    );
    if options.strict && (stats.bad_branches != 0 || !stats.unsupported.is_empty()) {
        let unsupported: usize = stats.unsupported.values().sum();
        return Err(io::Error::other(format!(
            "--strict: incomplete translation (0 skipped relocations, {} bad branches, {unsupported} unsupported instructions)",
            stats.bad_branches
        )));
    }
    output.makefile(&makefile, "recomp")?;
    Ok(stats)
}

/// Whether the code of a module uses memory that is not plain: GX2 stores to the gather pipe, and coreinit
/// names its per-core words by their addresses. Code that did so unnoticed would fault.
fn special_memory(module: &Module<'_>) -> bool {
    let core_word = |&pc: &u32| {
        let i = Insn(
            module
                .program
                .word(pc)
                .expect("function bodies hold only mapped instructions"),
        );
        matches!(i.op(), 32..=55) && i.a() == 0 && i.simm() >= 0xffff_ff00
    };
    module.name.eq_ignore_ascii_case("gx2")
        || module
            .program
            .functions
            .iter()
            .any(|f| f.body.iter().any(core_word))
}

/// Analyzes a standalone RPX image and returns its function entry addresses and their IR, which needs
/// `emit_llvm::header` before it.
pub fn emit_image(rpx: &crate::rpx::Rpx) -> (Vec<u32>, String) {
    let program = Program::analyze(rpx, &BTreeSet::new());
    let jumps = GuestJumps::find(&program);
    let module = emit_llvm::Module {
        program: &program,
        polls: false,
        trace_pc: false,
        import_prefix: "",
        special_memory: true,
        host_functions: &BTreeMap::new(),
        hooks: &BTreeSet::new(),
        save_points: &BTreeSet::new(),
        setjmps: &jumps.setjmps,
        longjmps: &jumps.longjmps,
    };
    let mut chunk = Chunk::default();
    for function in &program.functions {
        chunk.add(function.entry, emit_llvm::lower(&module, function));
    }
    let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
    let entries = program.functions.iter().map(|f| f.entry).collect();
    (entries, chunk.finish(&direct))
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use crate::rpx::Rpx;
    use crate::tests::run_ir;
    use std::fs;
    use std::process::Command;

    /// A program and how to lower it.
    pub(crate) struct Image {
        pub rpx: Rpx,
        pub polls: bool,
        pub prefix: &'static str,
        pub special_memory: bool,
        pub hosts: BTreeMap<u32, String>,
        pub hooks: BTreeSet<u32>,
        pub save_points: BTreeSet<u32>,
    }

    impl Image {
        /// A program that starts at its first word.
        pub fn new(base: u32, words: &[u32]) -> Image {
            Image::from(Rpx::from_code(base, base, words))
        }

        pub fn from(rpx: Rpx) -> Image {
            Image {
                rpx,
                polls: false,
                prefix: "",
                special_memory: true,
                hosts: BTreeMap::new(),
                hooks: BTreeSet::new(),
                save_points: BTreeSet::new(),
            }
        }

        pub fn polling(mut self) -> Image {
            self.polls = true;
            self
        }

        /// The lowered functions in the order of their addresses.
        pub fn bodies(&self) -> Vec<(u32, Body)> {
            let program = Program::analyze(&self.rpx, &self.hosts.keys().copied().collect());
            let jumps = GuestJumps::find(&program);
            let module = emit_llvm::Module {
                program: &program,
                polls: self.polls,
                trace_pc: false,
                import_prefix: self.prefix,
                special_memory: self.special_memory,
                host_functions: &self.hosts,
                hooks: &self.hooks,
                save_points: &self.save_points,
                setjmps: &jumps.setjmps,
                longjmps: &jumps.longjmps,
            };
            let functions = program.functions.iter();
            functions
                .map(|f| (f.entry, emit_llvm::lower(&module, f)))
                .collect()
        }

        /// The functions except those that `omit` names, as if they were in another file.
        pub fn chunk(&self, omit: &[u32]) -> Chunk {
            let mut chunk = Chunk::default();
            for (entry, body) in self.bodies() {
                if !omit.contains(&entry) {
                    chunk.add(entry, body);
                }
            }
            chunk
        }

        /// Its functions, without the helpers that they call.
        pub fn code(&self) -> String {
            let chunk = self.chunk(&[]);
            let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
            chunk.finish(&direct)
        }

        pub fn ir(&self) -> String {
            emit_llvm::header(false) + &self.code()
        }

        /// Runs it with a C++ program.
        pub fn run(&self, source: &str) {
            run_ir(&self.ir(), source);
        }
    }

    fn module<'a>(name: &str, rpx: &'a Rpx, overrides: Overrides) -> Module<'a> {
        Module {
            name: name.into(),
            program: Program::analyze(rpx, &overrides.entries()),
            import_base: 0,
            overrides,
        }
    }

    #[test]
    fn modules_that_use_special_memory_test_their_addresses() {
        const PLAIN: [u32; 2] = [0x8064_0000, BLR]; // lwz r3, 0(r4)
        const CORE_WORD: [u32; 2] = [0x8060_ffe0, BLR]; // lwz r3, 0xffffffe0
        for (name, words, special) in [
            ("game", PLAIN, false),
            ("game", CORE_WORD, true),
            ("gx2", PLAIN, true),
            ("GX2", PLAIN, true),
        ] {
            let rpx = Rpx::from_code(0x1000, 0x1000, &words);
            let module = module(name, &rpx, Overrides::default());
            assert_eq!(special_memory(&module), special, "{name} {words:x?}");
        }
    }

    fn options() -> Options {
        Options {
            runtime: PathBuf::from(concat!(env!("CARGO_MANIFEST_DIR"), "/runtime")),
            app: "app".into(),
            ..Options::default()
        }
    }

    fn write_to(
        dir: &std::path::Path,
        modules: &[Module<'_>],
        options: &Options,
    ) -> io::Result<Stats> {
        write(modules, Output::new(dir, &[]).unwrap(), options)
    }

    fn done(command: &mut Command) {
        let out = command.output().unwrap();
        assert!(
            out.status.success(),
            "{command:?}\n{}",
            String::from_utf8_lossy(&out.stderr)
        );
    }

    fn make(dir: &std::path::Path, target: &str) {
        done(
            Command::new("make")
                .env_remove("MAKEFLAGS")
                .current_dir(dir)
                .args(["-j4", target]),
        );
    }

    fn staging(name: &str) -> crate::title::Staging {
        crate::title::Staging::new(&std::env::temp_dir().join(name)).unwrap()
    }

    const BLR: u32 = 0x4E80_0020;

    fn bl(from: u32, to: u32) -> u32 {
        0x4800_0001 | to.wrapping_sub(from) & 0x03FF_FFFC
    }

    fn addi(d: u32, a: u32, imm: u32) -> u32 {
        14 << 26 | d << 21 | a << 16 | imm
    }

    /// Callers of a hook, a host function and a longjmp function, and callers through CTR and LR. The
    /// interpreter runs the same program and gives the hook and the host function the same effects.
    #[test]
    fn calls_match_the_interpreter() {
        const BASE: u32 = 0x1000;
        let mut words = Vec::new();
        let mut entries = Vec::new();
        let mut add = |body: &dyn Fn(u32) -> Vec<u32>| {
            let entry = BASE + 4 * words.len() as u32;
            words.extend(body(entry));
            entries.push(entry);
            entry
        };
        // addi r3, r3, 1
        let hooked = add(&|_| vec![addi(3, 3, 1), BLR]);
        let host = add(&|_| vec![BLR]);
        // mflr r5; stw r5, 0(r3); stw r1, 4(r3); li r3, 0
        let setjmp = add(&|_| vec![0x7CA8_02A6, 0x90A3_0000, 0x9023_0004, addi(3, 0, 0), BLR]);
        // cmpwi r7, 0; beqlr; lwz r6, 0(r9); mtlr r6; lwz r1, 4(r9); li r3, 1
        let longjmp = add(&|_| {
            vec![
                0x2C07_0000,
                0x4D82_0020,
                0x80C9_0000,
                0x7CC8_03A6,
                0x8029_0004,
                addi(3, 0, 1),
                BLR,
            ]
        });
        // Changes registers on both sides of the call, so that there are some to keep.
        let around = |target: u32, call: u32| {
            move |entry: u32| {
                vec![
                    0x7F48_02A6, // mflr r26
                    addi(3, 3, 5),
                    addi(4, 4, 7),
                    addi(31, 31, 1),
                    0x2C03_0000, // cmpwi r3, 0
                    if call == 0 {
                        bl(entry + 20, target)
                    } else {
                        call | target.wrapping_sub(entry + 20) & 0xFFFC
                    },
                    0x7CA3_2214, // add r5, r3, r4
                    0x7CC5_FA14, // add r6, r5, r31
                    0x7CE8_02A6, // mflr r7
                    0x7F48_03A6, // mtlr r26
                    BLR,
                ]
            }
        };
        let mut run = Vec::new();
        // bl and bnel
        for target in [hooked, host] {
            for call in [0, 0x4082_0001] {
                run.push(add(&around(target, call)));
            }
        }
        // mflr r26; addi r31, r31, 5; addi r4, r4, 3; bl longjmp; addi r30, r30, 1; add r5, r3, r4; mtlr r26
        let inner = add(&|entry| {
            vec![
                0x7F48_02A6,
                addi(31, 31, 5),
                addi(4, 4, 3),
                bl(entry + 12, longjmp),
                addi(30, 30, 1),
                0x7CA3_2214,
                0x7F48_03A6,
                BLR,
            ]
        });
        // mflr r28; addi r29, r29, 1; bl inner; add r29, r29, r31; mtlr r28
        let middle = add(&|entry| {
            vec![
                0x7F88_02A6,
                addi(29, 29, 1),
                bl(entry + 8, inner),
                0x7FBD_FA14,
                0x7F88_03A6,
                BLR,
            ]
        });
        // mflr r27; li r9, 0x3000; li r3, 0x3000; bl setjmp; cmpwi r3, 0; bne +8; bl middle;
        // add r20, r31, r4; mtlr r27
        run.push(add(&|entry| {
            vec![
                0x7F68_02A6,
                addi(9, 0, 0x3000),
                addi(3, 0, 0x3000),
                bl(entry + 12, setjmp),
                0x2C03_0000,
                0x4082_0008,
                bl(entry + 24, middle),
                0x7E9F_2214,
                0x7F68_03A6,
                BLR,
            ]
        }));
        // mflr r8; add r9, r9, r8; addi r10, r10, 1
        let target = add(&|_| vec![0x7D08_02A6, 0x7D29_4214, addi(10, 10, 1), BLR]);
        let (mtctr, mtlr) = (0x7D89_03A6, 0x7D88_03A6); // from r12
        for (mt, call) in [
            (mtctr, 0x4E80_0421), // bctrl
            (mtctr, 0x4D82_0421), // beqctrl
            (mtctr, 0x4C82_0421), // bnectrl
            (mtlr, 0x4E80_0021),  // blrl
            (mtlr, 0x4D82_0021),  // beqlrl
            (mtlr, 0x4C82_0021),  // bnelrl
            (mtlr, 0x4E00_0021),  // bdnzlrl
            (mtlr, 0x4C02_0021),  // bdnzflrl
        ] {
            run.push(add(&|_| {
                vec![
                    0x7F48_02A6, // mflr r26
                    addi(12, 0, target),
                    mt,
                    0x2C03_0000, // cmpwi r3, 0
                    call,
                    0x7D68_02A6, // mflr r11
                    0x7CE9_02A6, // mfctr r7
                    0x7CA9_5214, // add r5, r9, r10
                    0x7F48_03A6, // mtlr r26
                    BLR,
                ]
            }));
        }
        let mut rpx = Rpx::from_code(BASE, BASE, &words);
        rpx.functions.extend(entries);
        let image = Image {
            hosts: BTreeMap::from([(host, "test_host".to_string())]),
            hooks: BTreeSet::from([hooked]),
            ..Image::from(rpx)
        };
        let list = |values: &[u32]| values.iter().map(|v| format!("{v}u,")).collect::<String>();
        let run: String = run
            .iter()
            .map(|entry| format!("{{{entry}, fn_{entry:08X}}},"))
            .collect();
        image.run(&format!(
            r#"
#define REF_MEM_MASK 0xFFFFFFFFu
#include "ppc_reference.h"
static const uint32_t words[] = {{{}}};
static const struct {{ uint32_t entry; ppc_func_t *fn; }} runs[] = {{{run}}};
extern "C" ppc_func_t *hook_slot_{hooked:08X};
static void clobber(PPCContext *c, uint32_t n) {{
    c->r[3] += n; c->r[4] ^= n; c->r[29] += 2 * n; c->r[30] -= n; c->r[31] += 3 * n;
    c->cr[0] ^= 6; c->ctr += n;
}}
static void hook(PPCContext *c) {{ clobber(c, 0x100); fn_orig_{hooked:08X}(c); }}
extern "C" void host_test_host(PPCContext *c) {{ clobber(c, 0x1000); }}
extern "C" ppc_func_t *ppc_lookup(uint32_t addr) {{ return addr == {target} ? fn_{target:08X} : nullptr; }}
extern "C" ppc_func_t *ppc_lookup_slow(uint32_t addr) {{ return ppc_lookup(addr); }}
int main() {{
    uint8_t *mem = map_guest_memory(), *ref_mem = map_memory(nullptr);
    hook_slot_{hooked:08X} = hook;
    for (auto [entry, fn] : runs) {{
        // r3 takes each branch of the conditional calls, r7 of the longjmp and of bdnz.
        for (int r3 : {{-5, 0, 3}}) for (int r7 : {{0, 1}}) {{
            PPCContext c = {{}};
            for (unsigned i = 0; i < 32; i++) c.r[i] = 0x10 * i;
            c.r[1] = 0x8000;
            c.r[3] = r3;
            c.r[7] = r7;
            c.ctr = 1 + r7;
            c.lr = SENTINEL_LR;
            RefCpu ref = {{}};
            ref.ctx = c;
            RefCpu *peers[] = {{&ref}};
            fn(&c);
            for (uint32_t pc = entry; pc != SENTINEL_LR;) {{
                if (pc == {host}) {{ clobber(&ref.ctx, 0x1000); pc = ref.ctx.lr; continue; }}
                if (pc == {hooked}) clobber(&ref.ctx, 0x100);
                pc = ref_step(&ref, peers, 1, ref_mem, words[(pc - {BASE}) / 4], pc);
            }}
            if (memcmp(c.r, ref.ctx.r, sizeof c.r) || memcmp(c.cr, ref.ctx.cr, sizeof c.cr) || c.lr != ref.ctx.lr ||
                c.ctr != ref.ctx.ctr || memcmp(mem + 0x3000, ref_mem + 0x3000, 8) || live_guest_jumps()) {{
                fprintf(stderr, "%x with r3 %d and r7 %d differs: lr %x %x, ctr %x %x\n", entry, r3, r7, c.lr,
                        ref.ctx.lr, c.ctr, ref.ctx.ctr);
                for (unsigned i = 0; i < 32; i++) fprintf(stderr, "r%u %x %x\n", i, c.r[i], ref.ctx.r[i]);
                return 1;
            }}
        }}
    }}
}}
"#,
            list(&words)
        ));
    }

    #[test]
    fn a_hook_leaves_later_ir_ranges_unchanged() {
        let mut rpx = Rpx::from_code(0xfff8, 0xfff8, &[BLR; 4]);
        rpx.functions.extend([0xfffc, 0x10000, 0x10004]);
        let generate = |hooks| {
            let overrides = Overrides {
                hooks,
                ..Default::default()
            };
            let scratch = staging("ranges");
            write_to(
                &scratch.path,
                &[module("main", &rpx, overrides)],
                &options(),
            )
            .unwrap();
            ["0000fff8", "00010000"].map(|start| {
                fs::read_to_string(scratch.path.join(format!("mod_main_{start}.ll"))).unwrap()
            })
        };
        let [first, later] = generate(BTreeSet::new());
        let [hooked, unchanged] = generate(BTreeSet::from([0xfff8]));
        assert!(later.contains("@fn_00010004("));
        assert_ne!(first, hooked);
        assert_eq!(later, unchanged);
    }

    #[test]
    fn module_objects_survive_unrelated_import_changes() {
        let scratch = staging("modules");
        let mut main = Rpx::from_code(0x1000, 0x1000, &[BLR]);
        let mut lib = Rpx::from_code(0x2000, 0x2000, &[0x4800_0000]);
        let import = || crate::rpx::Import {
            lib: "test".into(),
            name: "call".into(),
            addr: 0x3000,
            is_func: true,
        };
        lib.imports.push(import());
        lib.import_branches.insert(0x2000, 0);
        let build = |main: &Rpx| {
            let mut modules = [("main", main), ("gx2", &lib)]
                .map(|(name, rpx)| module(name, rpx, Overrides::default()));
            modules[1].import_base = main.imports.len();
            write_to(&scratch.path, &modules, &options()).unwrap();
            make(&scratch.path, "app.so");
            assert!(scratch.path.join("app.so.build.json").is_file());
            fs::metadata(scratch.path.join("mod_gx2_00002000.o"))
                .unwrap()
                .modified()
                .unwrap()
        };
        let before = build(&main);
        main.imports.push(import());
        assert_eq!(before, build(&main));
        let run_make = || {
            make(&scratch.path, "app");
            fs::read_to_string(scratch.path.join(".rpxrecomp-files")).unwrap()
        };
        let manifest_once = run_make();
        assert_eq!(manifest_once, run_make());
    }

    /// Loads a built bundle as the host does and reads its tables through runtime/recomp_abi.h.
    #[test]
    fn a_bundle_exports_its_tables() {
        // A guest file can put any bytes in its names.
        let name = "x\\\n\"\r\t??/ */ @LEVEL@ \u{1}7\u{7f}é\u{2028}";
        // bl 0x1008; b 0x4000 (an import); blr...
        let mut main = Rpx::from_code(
            0x1000,
            0x1000,
            &[0x4800_0009, 0x4800_2FFC, BLR, BLR, BLR, BLR],
        );
        main.stack_size = 0x1234;
        main.imports.push(crate::rpx::Import {
            lib: "lib".into(),
            name: name.into(),
            addr: 0x4000,
            is_func: true,
        });
        main.import_branches.insert(0x1004, 0);
        // The file has 0 where a relocation wrote 5.
        main.add_data(0x1000_0000, &[7, 5]);
        main.sections[1].file_section_index = Some(4);
        main.sections[1].raw_data = [0, 0, 0, 7, 0, 0, 0, 0].into();
        let overrides = Overrides {
            // One is host code and one has no function, so neither can be hooked.
            hooks: BTreeSet::from([0x1014, 0x100c, 0x1010, 0x2000]),
            functions: BTreeMap::from([(0x1010, "test".into())]),
            ..Overrides::default()
        };
        let scratch = staging("tables");
        let options = Options {
            title_id: 0x0005_0000_1010_1234,
            ..options()
        };
        write_to(&scratch.path, &[module("main", &main, overrides)], &options).unwrap();
        make(&scratch.path, "app.so");
        let bytes: String = name.bytes().map(|byte| format!("{byte},")).collect();
        let source = scratch.path.join("main.cpp");
        fs::write(
            &source,
            format!(
                r#"
#include "ir_host.h"
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
static unsigned imported, hosted;
extern "C" void hle_dispatch(PPCContext *c, uint32_t import) {{ imported += import == 0; }}
extern "C" void host_test(PPCContext *c) {{ hosted++; }}
static const unsigned char name[] = {{{bytes}0}};
int main(int, char **argv) {{
    void *so = dlopen(argv[1], RTLD_NOW);
    if (!so) return fprintf(stderr, "%s\n", dlerror());
    auto b = (const RecompBundle *)dlsym(so, "recomp_bundle");
    assert(b->abi_version == RECOMP_ABI_VERSION && b->mem_base == PPC_DEFAULT_MEM_BASE * 2);
    assert(b->module_count == 1 && !strcmp(b->modules[0].name, "main") && b->modules[0].entry == 0x1000);
    assert(b->import_count == 1 && !strcmp(b->imports[0].lib, "lib") && !memcmp(b->imports[0].name, name, sizeof name));
    assert(b->imports[0].addr == 0x4000 && b->imports[0].is_func == 1);
    assert(b->func_count == 5 && b->hook_count == 2 && b->hooks[0].addr == 0x100c && b->hooks[1].addr == 0x1014);
    assert(*b->hooks[0].slot == b->hooks[0].orig);
    assert(b->section_count == 2 && b->sections[1].addr == 0x10000000 && b->sections[1].data_size == 8);
    assert(b->sections[0].file_section_index == -1 && b->sections[1].file_section_index == 4);
    // The code has no file section, so all of it is in the byte table before the data's byte.
    const RecompFixup &last = b->fixups[b->fixup_count - 1];
    assert(last.section == 1 && last.offset == 7 && last.size == 1 && b->fixup_bytes[last.data_offset] == 5);
    assert(!b->links && !b->link_count && !b->exports && !b->export_count);
    assert(b->entry == 0x1000 && b->stack_size == 0x1234 && b->title_id == 0x0005000010101234);
    assert(b->code_table && b->code_base && b->code_size && b->reserve_versions && b->gather_pipes);
#if defined(__x86_64__)
    auto level = (const unsigned *)dlsym(so, "recomp_x86_level");
#else
    auto level = (const unsigned *)dlsym(so, "recomp_arm64_level");
#endif
    assert(level && *level >= 1 && *level <= 3);
    assert(strlen((const char *)dlsym(so, "recomp_build_id")) == 64);
    PPCContext c = {{}};
    for (uint32_t i = 0; i < b->func_count; i++) b->funcs[i].fn(&c);
    assert(imported == 1 && hosted == 1 && c.lr == 0x1004);
    static unsigned hooks;
    *b->hooks[0].slot = [](PPCContext *) {{ hooks++; }};
    b->funcs[2].fn(&c);
    assert(b->funcs[2].addr == 0x100c && hooks == 1);
}}
"#
            ),
        )
        .unwrap();
        let tests = concat!(env!("CARGO_MANIFEST_DIR"), "/tests");
        done(
            Command::new("c++")
                .current_dir(&scratch.path)
                .args(["-std=c++20", "-w", "-rdynamic", "-I", tests, "main.cpp"])
                .args([&format!("{tests}/ir_host.cpp"), "-o", "test"]),
        );
        done(Command::new(scratch.path.join("test")).arg(scratch.path.join("app.so")));
    }

    #[test]
    fn a_makefile_is_not_written_for_an_app_name_that_make_would_expand() {
        let rpx = Rpx::from_code(0x1000, 0x1000, &[BLR]);
        let modules = [module("main", &rpx, Overrides::default())];
        let scratch = staging("app");
        let options = Options {
            app: "../$(shell id)".into(),
            ..options()
        };
        assert!(write_to(&scratch.path, &modules, &options).is_err());
        assert!(!scratch.path.join("Makefile").exists());
    }

    #[test]
    fn module_names_dedupe_case_insensitively() {
        let rpx = Rpx::from_code(0x1000, 0x1000, &[BLR]);
        let modules = ["Main", "main"].map(|name| module(name, &rpx, Overrides::default()));
        assert_eq!(module_names(&modules), ["mod_Main", "mod_main__1"]);
    }

    #[test]
    fn function_starts_at_its_entry_when_code_precedes_it() {
        // 0x1000: addi r3,r3,1; blr; 0x1008 (entry): li r3,5; b 0x1000
        let words = [addi(3, 3, 1), BLR, addi(3, 0, 5), 0x4BFF_FFF4];
        Image::from(Rpx::from_code(0x1000, 0x1008, &words))
            .run("int main() { PPCContext c = {}; fn_00001008(&c); return c.r[3] != 6; }");
    }

    #[test]
    fn calls_and_tail_branches_to_an_overridden_function_reach_its_host_function() {
        // 0x1000 (entry): bl 0x1008; b 0x1008; 0x1008: li r3,1; blr
        let mut image = Image::new(0x1000, &[0x4800_0009, 0x4800_0004, addi(3, 0, 1), BLR]);
        image.hosts.insert(0x1008, "OSPanic".into());
        image.run(
            "static unsigned calls;
            extern \"C\" void host_OSPanic(PPCContext *c) { calls++; c->r[4] += c->lr; }
            int main() {
                PPCContext c = {};
                fn_00001000(&c);
                return calls != 2 || c.r[3] || c.r[4] != 2 * 0x1004;
            }",
        );
    }

    #[test]
    fn each_call_to_a_save_point_resumes_after_itself() {
        // 0x1000 (entry): mflr r31; addi r3,r3,1; bl 0x1020; addi r3,r3,10; bl 0x1020; addi r3,r3,100;
        // mtlr r31; blr; 0x1020: blr
        let words = [
            0x7FE8_02A6,
            addi(3, 3, 1),
            0x4800_0019,
            addi(3, 3, 10),
            0x4800_0011,
            addi(3, 3, 100),
            0x7FE8_03A6,
            BLR,
            BLR,
        ];
        let mut image = Image::new(0x1000, &words);
        image.save_points.insert(0x1020);
        image.hosts.insert(0x1020, "save".into());
        image.run(
            "static jmp_buf *points[4];
            static unsigned saves, calls, unwound;
            extern \"C\" void ppc_save_point(PPCContext *c, jmp_buf *point, uintptr_t frame) {
                if (frame < (uintptr_t)point) abort();
                points[saves++] = point;
            }
            extern \"C\" void ppc_unwound(uintptr_t below) { unwound++; }
            extern \"C\" void host_save(PPCContext *c) {
                if (++calls != 2) return;
                // The second call resumes the first.
                c->r[3] = 1000;
                ppc_jump(c, points[0]);
            }
            int main() {
                PPCContext c = {};
                c.lr = 0xABC0;
                fn_00001000(&c);
                return c.r[3] != 1110 || c.lr != 0xABC0 || saves != 3 || calls != 3 || !unwound ||
                       points[0] == points[1] || points[1] != points[2];
            }",
        );
    }

    #[test]
    fn a_loop_keeps_its_registers_across_a_call_that_changes_them() {
        // 0x1000 (entry): mflr r31; li r3,1; 0x1008: bl 0x101C; addi r3,r3,1; bdnz 0x1008; mtlr r31; blr
        // 0x101C: blr
        let words = [
            0x7FE8_02A6,
            addi(3, 0, 1),
            0x4800_0015,
            addi(3, 3, 1),
            0x4200_FFF8,
            0x7FE8_03A6,
            BLR,
            BLR,
        ];
        let mut image = Image::new(0x1000, &words);
        image.hosts.insert(0x101C, "change".into());
        image.run(
            "static unsigned calls;
            extern \"C\" void host_change(PPCContext *c) { c->r[3] *= 3; if (calls++ == 1) c->ctr = 1; }
            int main() {
                PPCContext c = {};
                c.ctr = 9;
                fn_00001000(&c);
                return calls != 2 || c.r[3] != 13 || c.ctr != 0;
            }",
        );
    }

    #[test]
    fn imported_tail_transfers_poll_for_interrupts() {
        let mut rpx = Rpx::from_code(0x1000, 0x1000, &[0x4800_0010]);
        rpx.import_branches.insert(0x1000, 0);
        let image = Image::from(rpx).polling();
        image.run(
            "static unsigned interrupts;
            extern \"C\" void ppc_interrupt(PPCContext *c, uint32_t pc) { c->attention = 0; interrupts++; }
            extern \"C\" void imp_0(PPCContext *c) { if (interrupts != 1) abort(); c->r[3] = 5; }
            int main() {
                PPCContext c = {};
                c.attention = 1;
                fn_00001000(&c);
                return c.r[3] != 5;
            }",
        );
        let silent = Image {
            polls: false,
            ..image
        };
        assert!(!silent.code().contains("@ppc_interrupt"));
    }

    #[test]
    fn a_busy_reservation_poll_can_wait_and_still_take_interrupts() {
        // lwarx r3,0,r4, cmpwi r3,0, bne back, stwcx. r5,0,r4, bne back, blr
        let words = [
            0x7C60_2028,
            0x2C03_0000,
            0x4082_FFF8,
            0x7CA0_212D,
            0x4082_FFF0,
            BLR,
        ];
        assert!(!Image::new(0x1000, &words).code().contains("@ir_spin("));
        Image::new(0x1000, &words).polling().run(
            r#"
#include <unistd.h>
static unsigned interrupts, waits;
extern "C" void ppc_interrupt(PPCContext *c, uint32_t pc) {
    if (pc != 0x1008 || c->r[3] != 7 || c->cr[0] != 4) abort();
    c->attention = 0;
    ++interrupts;
}
// Replaces the C library's.
extern "C" int sched_yield() noexcept {
    if (++waits == 2) st32(16, 0);
    return 0;
}
int main() {
    map_guest_memory();
    PPCContext c = {};
    c.attention = 1;
    c.r[4] = 16;
    c.r[5] = 9;
    st32(16, 7);
    alarm(5);
    fn_00001000(&c);
    return interrupts != 1 || waits != 2 || c.r[3] != 0 || c.cr[0] != 2 || ld32(16) != 9;
}
"#,
        );
    }

    /// Recompiled code and the host's helpers (runtime/ppc.h) claim the same granules, and a claim holds off
    /// the other until the word has changed. The first write to the word faults, and the handler tries
    /// to store from the other side at that moment.
    #[test]
    fn recompiled_and_host_reservations_exclude_each_other() {
        // lwarx r3,0,r4; blr; stwcx. r5,0,r4; blr
        let mut rpx = Rpx::from_code(0x1000, 0x1000, &[0x7C60_2028, BLR, 0x7CA0_212D, BLR]);
        rpx.functions.push(0x1008);
        Image::from(rpx).run(
            r#"
#include <signal.h>
#include <sys/mman.h>
enum { WORD = 0x10000 };
static int recompiled_store(PPCContext *c, uint32_t value) {
    c->r[4] = WORD;
    c->r[5] = value;
    fn_00001008(c);
    return c->cr[0] >> 1 & 1;
}
static uint32_t recompiled_load(PPCContext *c) {
    c->r[4] = WORD;
    fn_00001000(c);
    return c->r[3];
}
static PPCContext contender;
static bool contender_is_host;
static unsigned contended;
static void contend(int, siginfo_t *info, void *) {
    if (info->si_addr != MEM(WORD)) abort();
    if (contender_is_host ? stwcx_(&contender, WORD, 6) : recompiled_store(&contender, 6)) abort();
    mprotect(MEM(WORD), 4096, PROT_READ | PROT_WRITE);
    contended++;
}
int main() {
    map_guest_memory();
    struct sigaction action = {};
    action.sa_sigaction = contend;
    action.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &action, nullptr);
    for (bool host : {false, true}) {
        PPCContext c = {};
        st32(WORD, 4);
        // A store of the same value from the other side ends a reservation.
        if ((host ? lwarx_(&c, WORD) : recompiled_load(&c)) != 4) return 1;
        if ((host ? recompiled_load(&contender) : lwarx_(&contender, WORD)) != 4) return 2;
        if (!(host ? recompiled_store(&contender, 4) : stwcx_(&contender, WORD, 4))) return 3;
        if (host ? stwcx_(&c, WORD, 5) : recompiled_store(&c, 5)) return 4;
        if (ld32(WORD) != 4) return 5;

        host ? lwarx_(&c, WORD) : recompiled_load(&c);
        host ? recompiled_load(&contender) : lwarx_(&contender, WORD);
        contender_is_host = !host;
        contended = 0;
        mprotect(MEM(WORD), 4096, PROT_READ);
        if (!(host ? stwcx_(&c, WORD, 5) : recompiled_store(&c, 5))) return 6;
        if (contended != 1 || ld32(WORD) != 5) return 7;
    }
}
"#,
        );
    }

    /// The start of a program with three functions on the word at r4 and another thread's turn on that word.
    const RESERVATIONS: &str = r#"
#include <signal.h>
#include <sys/mman.h>
enum { WORD = 0x10000, OTHER = 0x20000 };
static bool call(void (*fn)(PPCContext *), uint32_t value) {
    PPCContext c = {};
    c.r[4] = WORD;
    c.r[5] = value;
    c.r[7] = OTHER;
    fn(&c);
    return c.cr[0] & 2;
}
static bool take(uint32_t value) { return call(fn_00001000, value); }
static bool load_between(uint32_t value) { return call(fn_00001014, value); }
static bool swap(uint32_t value) { return call(fn_00001024, value); }
static void (*volatile turn)();
static unsigned turns;
// Runs the turn at the first access to a protected page, which then goes on.
static void on_fault(int, siginfo_t *info, void *) {
    if (!turn || (info->si_addr != MEM(WORD) && info->si_addr != MEM(OTHER))) abort();
    void (*now)() = turn;
    turn = nullptr;
    now();
    turns++;
    mprotect(MEM(WORD), 4096, PROT_READ | PROT_WRITE);
    mprotect(MEM(OTHER), 4096, PROT_READ | PROT_WRITE);
}
static void stop_at(uint32_t page, int allowed, void (*then)()) {
    turn = then;
    mprotect(MEM(page), 4096, allowed);
}
static void start() {
    map_guest_memory();
    struct sigaction action = {};
    action.sa_sigaction = on_fault;
    action.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &action, nullptr);
    alarm(20);
}
"#;

    fn run_reservations(test: &str) {
        let take = [0x7C60_2028, 0x2C03_0000, 0x4082_0008, 0x7CA0_212D, BLR]; // lwarx, cmpwi, bne, stwcx.
        let load_between = [0x7C60_2028, 0x80C7_0000, 0x7CA0_212D, BLR]; // lwarx, lwz r6,0(r7), stwcx.
        let swap = [0x7C60_2028, 0x7CA0_212D, BLR]; // lwarx, stwcx.
        let words = [&take[..], &load_between, &swap].concat();
        let mut rpx = Rpx::from_code(0x1000, 0x1000, &words);
        rpx.functions.extend([0x1014, 0x1024]);
        Image::from(rpx).run(&format!("{RESERVATIONS}{test}"));
    }

    /// If each lock another core took and gave back canceled a reservation, a core that works between its
    /// locks would hardly get one from cores that only poll it.
    #[test]
    fn a_free_lock_is_taken_whatever_other_cores_did_with_it() {
        run_reservations(
            r#"
static void lock_and_unlock() {
    mprotect(MEM(WORD), 4096, PROT_READ | PROT_WRITE);
    if (!take(1) || take(1) || !swap(0)) abort();
}
int main() {
    start();
    // After lwarx read the slot and before it reads the word.
    stop_at(WORD, PROT_NONE, lock_and_unlock);
    if (!take(2) || turns != 1 || ld32(WORD) != 2) return 1;
    st32(WORD, 0);
    // In the middle of stwcx.
    stop_at(WORD, PROT_READ, lock_and_unlock);
    if (!take(3) || turns != 2 || ld32(WORD) != 3) return 2;
    // A taken lock stays taken.
    st32(WORD, 0);
    stop_at(WORD, PROT_READ, [] {
        mprotect(MEM(WORD), 4096, PROT_READ | PROT_WRITE);
        if (!take(1)) abort();
    });
    return take(4) || turns != 3 || ld32(WORD) != 1;
}
"#,
        );
    }

    /// What was loaded after lwarx may be out of date once another core has stored, even the same value
    /// (the next node of a list whose first node was removed and added again).
    #[test]
    fn a_store_cancels_a_reservation_with_a_load_after_it() {
        run_reservations(
            r#"
static PPCContext host;
int main() {
    start();
    if (!load_between(0)) return 1;
    stop_at(OTHER, PROT_NONE, [] { if (!swap(1) || !swap(0)) abort(); });
    if (load_between(5) || turns != 1 || ld32(WORD) != 0) return 2;
    stop_at(OTHER, PROT_NONE, [] {
        lwarx_(&host, WORD);
        if (!stwcx_(&host, WORD, 0)) abort();
    });
    if (load_between(5) || turns != 2 || ld32(WORD) != 0) return 3;
    // The other core is in the middle of its stwcx. for all of this sequence.
    stop_at(WORD, PROT_READ, [] {
        mprotect(MEM(WORD), 4096, PROT_READ | PROT_WRITE);
        if (load_between(5)) abort();
        lwarx_(&host, WORD);
        if (stwcx_(&host, WORD, 5)) abort();
    });
    if (!swap(0) || turns != 3 || ld32(WORD) != 0) return 4;
    return !load_between(5) || ld32(WORD) != 5;
}
"#,
        );
    }

    /// Without the wait, another core could store between the check of the version and the store.
    #[test]
    fn a_store_waits_for_one_that_has_checked_its_version() {
        run_reservations(
            r#"
#include <atomic>
#include <thread>
static std::atomic<bool> claimed, waited;
static PPCContext first;
// Replaces the C library's.
extern "C" int sched_yield() noexcept {
    waited = true;
    return 0;
}
int main() {
    start();
    for (bool from_host : {false, true}) {
        claimed = waited = false;
        st32(WORD, 0);
        // A store that does not wait faults here on its own thread, without a turn to take.
        std::thread other([] {
            while (!claimed) {}
            if (take(1)) abort();
        });
        stop_at(WORD, PROT_READ, [] {
            claimed = true;
            while (!waited) {}
        });
        if (from_host) {
            lwarx_(&first, WORD);
            if (!stwcx_(&first, WORD, 5)) return 1;
        } else if (!load_between(5)) return 2;
        other.join();
        if (ld32(WORD) != 5 || *reserve_slot_(WORD) & (PPC_RESERVE_STORED - 1)) return 3;
    }
    return turns != 2;
}
"#,
        );
    }

    #[test]
    fn only_a_straight_path_through_registers_compares_the_value_alone() {
        let strict = |between: &[u32]| {
            let words = [&[0x7C60_2028], between, &[0x7CA0_212D, BLR, BLR]].concat(); // lwarx, stwcx.
            let code = Image::new(0x1000, &words).code();
            let value = code.contains("call i8 @ir_conditional_value(");
            assert_ne!(value, code.contains("call i8 @ir_conditional("));
            !value
        };
        assert!(!strict(&[]));
        assert!(!strict(&[0x38A3_0001])); // addi r5,r3,1
        assert!(!strict(&[0x2C03_0000, 0x4082_000C])); // cmpwi r3,0; bne to the second blr
        assert!(strict(&[0x80C7_0000])); // lwz r6,0(r7)
        assert!(strict(&[0x90C7_0000])); // stw r6,0(r7)
        assert!(strict(&[0x7CC0_382E])); // lwzx r6,0,r7
        assert!(strict(&[0xBBC7_0000])); // lmw r30,0(r7)
        assert!(strict(&[0xE0C7_0000])); // psq_l f6,0(r7)
        assert!(strict(&[0x4800_000D])); // bl to the second blr
        assert!(strict(&[0x4082_0004, 0x3884_0000, 0x4082_FFFC])); // bne back to the addi
    }

    fn waits(words: &[u32]) -> bool {
        Image::new(0x1000, words)
            .polling()
            .code()
            .contains("call void @ir_spin()")
    }

    #[test]
    fn only_short_loops_testing_the_reserved_word_for_zero_wait() {
        // The first two instructions form the address before the reservation load.
        let waits = |load, cmp, branch| waits(&[0x3C80_0001, 0x3884_0004, load, cmp, branch, BLR]);
        let load = 0x7C60_2028;
        let cmp = 0x2C03_0000;
        let branch = 0x4082_FFF0;
        assert!(waits(load, cmp, branch));
        assert!(!waits(0x8064_0000, cmp, branch)); // lwz
        assert!(!waits(load, 0x2C06_0000, branch)); // different register
        assert!(!waits(load, 0x2C03_0001, branch)); // nonzero immediate
        assert!(!waits(load, cmp, 0x4182_FFF0)); // beq
        assert!(!waits(load, cmp, 0x4086_FFF0)); // different condition field
        assert!(!waits(load, cmp, 0x4002_FFF0)); // also decrements CTR
        assert!(!waits(load, cmp, 0x4082_FFF1)); // bnel (LK=1)
        assert!(!waits(load, cmp, 0x4082_FFFC)); // skips the load
    }

    #[test]
    fn a_poll_cannot_do_other_work_or_skip_the_reservation() {
        // stw r6,0(r7) before lwarx is observable on every iteration.
        assert!(!waits(&[
            0x90C7_0000,
            0x7C60_2028,
            0x2C03_0000,
            0x4082_FFF4,
            BLR,
        ]));
        // A branch into the comparison can bypass the load.
        assert!(!waits(&[
            0x4182_0008,
            0x7C60_2028,
            0x2C03_0000,
            0x4082_FFF8,
            BLR,
        ]));
        // Loading over either address register can advance to another word.
        for load in [0x7C60_1828, 0x7C63_2028] {
            assert!(!waits(&[load, 0x2C03_0000, 0x4082_FFF8, BLR]));
        }
    }

    #[test]
    fn linked_fallthrough_decrements_ctr_and_a_tail_cycle_takes_attention() {
        // bdnzl .+4, mfctr r3, then two entries branching to each other.
        let mut rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[0x4200_0005, 0x7C69_02A6, 0x4800_0004, 0x4BFF_FFFC],
        );
        rpx.data_pointers.extend([0x1008, 0x100C]);
        Image::from(rpx).polling().run(
            r#"
#include <unistd.h>
extern "C" void ppc_interrupt(PPCContext *c, uint32_t pc) {
    _exit(pc != 0x100c || c->lr != 0x1004 || c->ctr != 1 || c->r[3] != 1);
}
int main() {
    PPCContext c = {};
    c.ctr = 2;
    c.attention = 1;
    alarm(5);
    fn_00001000(&c);
    return 1;
}
"#,
        );
    }

    /// Runs a switch on r3 through a table of offsets at 0x10000000, and checks the r3 that each index gives.
    fn run_offset_switch(rpx: Rpx, table: &[u32], results: &[u32]) {
        let list = |values: &[u32]| values.iter().map(|v| format!("{v}u,")).collect::<String>();
        Image::from(rpx).run(&format!(
            "int main() {{
                map_guest_memory();
                uint32_t at = 0x10000000, index = 0;
                for (uint32_t word : {{{}}}) st32(at, word), at += 4;
                // No case goes through ppc_lookup, which stops the program.
                for (uint32_t result : {{{}}}) {{
                    PPCContext c = {{}};
                    c.r[1] = 0x8000;
                    c.r[3] = index++;
                    fn_00001000(&c);
                    if (c.r[3] != result) return index;
                }}
            }}",
            list(table),
            list(results)
        ));
    }

    #[test]
    fn switches_through_a_table_of_offsets_go_to_their_cases() {
        // 0x1000 (entry): lis r10, 0x1000; stw r10, 8(r1); cmplwi r3, 2; bgt 0x1028 or bgtlr
        // 0x1010: lwz r10, 8(r1); slwi r9, r3, 2; lwzx r9, r10, r9; add r9, r9, r10; mtctr r9; bctr
        // 0x1028: blr; 0x102C: li r3, 5; blr; 0x1034: li r3, 6; blr
        let program = |compare, guard| {
            Rpx::from_code(
                0x1000,
                0x1000,
                &[
                    0x3D40_1000,
                    0x9141_0008,
                    compare,
                    guard,
                    0x8141_0008,
                    0x5469_103A,
                    0x7D2A_482E,
                    0x7D29_5214,
                    0x7D29_03A6,
                    ppc::BCTR,
                    BLR,
                    addi(3, 0, 5),
                    BLR,
                    addi(3, 0, 6),
                    BLR,
                ],
            )
        };
        // Offsets of 0x1034, 0x102C and 0x1034 from the table
        let table = [0xF000_1034, 0xF000_102C, 0xF000_1034, 0xF000_102C, 0];
        for guard in [0x4181_001C, 0x4D81_0020] {
            let mut rpx = program(0x2803_0002, guard);
            rpx.add_data(0x1000_0000, &table[..3]);
            run_offset_switch(rpx, &table[..3], &[6, 5, 6, 3]);
        }
        // cmplwi r3, 4; bge 0x1028 gives one case per immediate. The fifth word is no offset to code.
        let mut rpx = program(0x2803_0004, 0x4080_001C);
        rpx.add_data(0x1000_0000, &table);
        run_offset_switch(rpx, &table, &[6, 5, 6, 5, 4]);
    }

    #[test]
    fn a_data_referenced_thunk_after_a_virtual_tail_call_is_a_function() {
        // lwz r12,76(r3); lwz r0,492(r12); mtctr r0; bctr; b 0x1000
        let mut rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x8183_004C,
                0x800C_01EC,
                0x7C09_03A6,
                ppc::BCTR,
                0x4BFF_FFF0,
            ],
        );
        rpx.data_pointers.push(0x1010);
        let program = Program::analyze(&rpx, &BTreeSet::new());
        assert!(program.entries.contains(&0x1010));
        assert!(program.switches.is_empty());
    }

    #[test]
    fn a_guard_on_the_less_than_bit_excludes_the_branch_after_the_table() {
        // 0x1000: cmplwi r3, 4; bge 0x1034; lis r0, 0x1020@ha; slwi r3, r3, 2;
        // addic r0, r0, 0x1020@l; add r0, r3, r0; mtctr r0; bctr
        // 0x1020: b 0x1034 (five times); 0x1034: blr
        let mut rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x2803_0004,
                0x4080_0030,
                0x3C00_0000,
                0x5463_103A,
                0x3000_1020,
                0x7C03_0214,
                0x7C09_03A6,
                ppc::BCTR,
                0x4800_0014,
                0x4800_0010,
                0x4800_000C,
                0x4800_0008,
                0x4800_0004,
                BLR,
            ],
        );
        rpx.code_pointers.push(0x1020);
        let program = Program::analyze(&rpx, &BTreeSet::new());
        assert_eq!(program.switches[&0x101C], [0x1020, 0x1024, 0x1028, 0x102C]);
    }

    /// A program that calls setjmp(0x100) and, when it returns 0, a function that calls
    /// longjmp(0x100, 7) from a frame of its own. It returns what the setjmp returned last.
    /// 0x1000 (entry): prologue; li r3,0x100; bl setjmp; cmpwi r3,0; bne 0x1028; li r3,0x100;
    ///   bl thrower; li r3,99; 0x1028: epilogue; blr
    /// 0x1040 setjmp: mflr r0; stw r0,0(r3); stw r1,4(r3); li r3,0; blr
    /// 0x1054 thrower: prologue; li r4,7; bl longjmp; li r3,55; epilogue; blr
    /// 0x1080 longjmp: lwz r0,0(r3); mtlr r0; lwz r1,4(r3); mr r3,r4; blr
    fn setjmp_program() -> Rpx {
        let prologue = [0x7C08_02A6, 0x9001_0004, 0x9421_FFF0];
        let epilogue = [0x3821_0010, 0x8001_0004, 0x7C08_03A6, BLR];
        let mut words = Vec::new();
        words.extend(prologue);
        words.extend([0x3860_0100, 0x4800_0031, 0x2C03_0000, 0x4082_0010]);
        words.extend([0x3860_0100, 0x4800_0035, 0x3860_0063]);
        words.extend(epilogue);
        words.extend([0x6000_0000, 0x6000_0000]);
        words.extend([0x7C08_02A6, 0x9003_0000, 0x9023_0004, 0x3860_0000, BLR]);
        words.extend(prologue);
        words.extend([0x3880_0007, 0x4800_001D, 0x3860_0037]);
        words.extend(epilogue);
        words.push(0x6000_0000);
        words.extend([0x8003_0000, 0x7C08_03A6, 0x8023_0004, 0x7C83_2378, BLR]);
        Rpx::from_code(0x1000, 0x1000, &words)
    }

    #[test]
    fn guest_setjmp_and_longjmp_are_found() {
        let rpx = setjmp_program();
        let program = Program::analyze(&rpx, &BTreeSet::new());
        let jumps = GuestJumps::find(&program);
        assert_eq!(jumps.setjmps, BTreeSet::from([0x1040]));
        assert_eq!(jumps.longjmps, BTreeSet::from([0x1080]));
    }

    /// The longjmp's final blr is part of it, a function of its own, as when another call targets it, or
    /// the end of a chain of tail transfers.
    #[test]
    fn guest_longjmp_resumes_after_its_setjmp() {
        for entries in [&[][..], &[0x1090], &[0x108C, 0x1090]] {
            let mut rpx = setjmp_program();
            rpx.functions.extend(entries);
            // The second setjmp replaces the first one's record.
            Image::from(rpx).run(
                "int main() {
                    map_guest_memory();
                    PPCContext c = {};
                    for (int n = 0; n < 2; n++) {
                        c.r[1] = 0x800;
                        c.lr = 0xABC0;
                        fn_00001000(&c);
                        if (c.r[3] != 7 || c.r[1] != 0x800 || c.lr != 0xABC0 || live_guest_jumps()) return 1;
                    }
                }",
            );
        }
    }

    #[test]
    fn only_an_unconditional_exception_return_goes_to_the_landing_pad() {
        // r3 = 1 after the call or 2 at its landing pad, 0x1014. The callee takes that address in LR and
        // returns normally if r5 is 0, or as GCC's unwinder does.
        let (add_r1_r1_r10, blr) = (0x7C21_5214, 0x4E80_0020);
        let mut rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x7F48_02A6,
                bl(0x1004, 0x1020),
                addi(3, 0, 1),
                0x7F48_03A6,
                blr,
                addi(3, 0, 2),
                0x7F48_03A6,
                blr,
                0x7C88_03A6, // mtlr r4
                0x2C05_0000, // cmpwi r5, 0
                add_r1_r1_r10,
                0x4D82_0020, // beqlr
                add_r1_r1_r10,
                blr,
            ],
        );
        rpx.landing_pads.insert(0x1004, 0x1014);
        Image::from(rpx).run(
            "int main() {
    for (uint32_t unwinds : {0u, 1u}) {
        PPCContext c = {};
        c.r[1] = 0x8000, c.r[4] = 0x1014, c.r[5] = unwinds;
        fn_00001000(&c);
        if (c.r[3] != 1 + unwinds) return 1 + unwinds;
    }
    return live_guest_jumps() != 0;
}",
        );
    }

    /// Functions 0x40 apart, from 0x1000: `returner` calls setjmp(0x100) and returns, setjmp,
    /// longjmp, `outer` calls `inner`, and `inner` calls longjmp(0x100) with that stale buffer.
    #[test]
    fn a_longjmp_cannot_resume_a_setjmp_function_that_returned() {
        // mflr r0; stwu r1,-16(r1); stw r0,20(r1) ... lwz r0,20(r1); mtlr r0; addi r1,r1,16; blr
        let framed = |at: u32, target: u32, r3: Option<u32>| {
            let mut code = vec![0x7C08_02A6, 0x9421_FFF0, 0x9001_0014];
            code.extend(r3.map(|value| 0x3860_0000 | value));
            let from = at + 4 * code.len() as u32;
            code.push(bl(from, target));
            code.extend([0x8001_0014, 0x7C08_03A6, 0x3821_0010, BLR]);
            code
        };
        let functions = [
            framed(0x1000, 0x1040, Some(0x100)),
            vec![0x7C08_02A6, 0x9003_0000, 0x9023_0004, 0x3860_0000, BLR],
            vec![0x8003_0000, 0x7C08_03A6, 0x8023_0004, 0x3860_0001, BLR],
            framed(0x10C0, 0x1100, None),
            framed(0x1100, 0x1080, Some(0x100)),
        ];
        let mut words = vec![0x6000_0000; 0x10 * functions.len()];
        for (n, code) in functions.iter().enumerate() {
            words[0x10 * n..][..code.len()].copy_from_slice(code);
        }
        let mut rpx = Rpx::from_code(0x1000, 0x1000, &words);
        rpx.code_pointers.extend([0x1040, 0x1080, 0x10C0, 0x1100]);
        Image::from(rpx).run(
            "int main() {
                map_guest_memory();
                PPCContext c = {};
                c.r[1] = 0x800;
                c.lr = 0xABC0;
                fn_00001000(&c);
                if (live_guest_jumps()) return 1;
                c.lr = 0xABC4;
                fn_000010C0(&c);
            }",
        );
    }

    /// 0x1000 (entry): mflr r30; bl 0x1010; mtlr r30; blr
    /// 0x1010: mflr r4; li r3,5; lis r12,0; `load`; mtlr r12; blr
    /// 0x1028: mtlr r4; li r3,42; blr, a function a relocation points to
    fn lr_branch_program(load: u32) -> Rpx {
        let mut rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x7FC8_02A6,
                0x4800_000D,
                0x7FC8_03A6,
                BLR,
                0x7C88_02A6,
                0x3860_0005,
                0x3D80_0000,
                load,
                0x7D88_03A6,
                BLR,
                0x7C88_03A6,
                0x3860_002A,
                BLR,
            ],
        );
        rpx.code_pointers.push(0x1028);
        rpx
    }

    const LR_BRANCH: &str = "musttail call void @fn_00001028(";

    #[test]
    fn a_blr_to_a_constant_function_address_runs_that_function() {
        // addi r12,r12,0x1028 and ori r12,r12,0x1028
        for load in [0x398C_1028, 0x618C_1028] {
            let image = Image::from(lr_branch_program(load));
            assert!(image.code().contains(LR_BRANCH));
            image.run(
                "int main() {
                    PPCContext c = {};
                    c.lr = 0xABC0;
                    fn_00001000(&c);
                    return c.r[3] != 42 || c.lr != 0xABC0;
                }",
            );
        }
    }

    #[test]
    fn a_blr_returns_unless_lr_is_a_constant_function_address() {
        let returns = |rpx: Rpx| !Image::from(rpx).code().contains(LR_BRANCH);
        // add r12,r12,r3: not a constant.
        assert!(returns(lr_branch_program(0x7D8C_1A14)));
        // addi r12,r12,0x1030: inside the target function, not an entry.
        assert!(returns(lr_branch_program(0x398C_1030)));
        let patched = |at: usize, words: &[u32]| {
            let mut rpx = lr_branch_program(0x398C_1028);
            let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_be_bytes()).collect();
            rpx.sections[0].data[at..at + bytes.len()].copy_from_slice(&bytes);
            rpx
        };
        // 0x1014: beq 0x1020, so the mtlr can be reached with another r12.
        assert!(returns(patched(0x14, &[0x4182_000C])));
        // 0x1014: lis r12,0; addi r12,r12,0x1028; mtlr r12; bl 0x1028; blr. The call sets LR.
        assert!(returns(patched(
            0x14,
            &[0x3D80_0000, 0x398C_1028, 0x7D88_03A6, 0x4800_0009]
        )));
    }

    #[test]
    fn slots_have_their_own_guest_space() {
        let base = |name| Slot::parse(name).map(Slot::mem_base);
        assert_eq!(base("root"), Some(0x1_0000_0000));
        assert_eq!(base("master"), Some(0x2_0000_0000));
        assert_eq!(base("overlay"), Some(0x5_0000_0000));
        assert_eq!(base("game"), None);
    }
}
