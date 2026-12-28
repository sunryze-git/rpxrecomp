//! C and LLVM IR source generation for an analyzed program.

use crate::analysis::{Function, Program};
use crate::output::Output;
use crate::overrides::Overrides;
use crate::ppc::{self, Flow, Insn, LOAD, SAVE};
use std::borrow::Cow;
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::fmt::Write as _;
use std::io;
use std::path::PathBuf;

const CHUNK_BYTES: usize = 1 << 20;
// A hook moves a function from IR to C. Restart the size budget at these guest
// address boundaries so that the move cannot shift every later compilation unit.
const IR_RANGE: u32 = 64 * 1024;

#[derive(Default)]
pub struct Options {
    pub runtime: PathBuf,
    pub trace_pc: bool,
    pub llvm: bool,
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
    /// Tests for a pending interrupt at loop back-edges, for a program that runs all of coreinit.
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

struct Emitter<'a> {
    program: &'a Program<'a>,
    import_prefix: &'a str,
    host_functions: &'a BTreeMap<u32, String>,
    save_points: &'a BTreeSet<u32>,
    jumps: GuestJumps,
    options: &'a Options,
    stats: Stats,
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
    fn find(program: &Program) -> GuestJumps {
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

/// A guest register a function keeps in a C local, as `ppc::translate` names them.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Local {
    R(u32),
    F(u32),
    Ps(u32),
    Cr(u32),
    Ctr,
    Ca,
    So,
}

/// A set of locals, one bit per `Local::index`.
type Locals = u128;

impl Local {
    const COUNT: u32 = 107;

    fn parse(name: &str) -> Option<Local> {
        let index = |prefix: &str, count: u32| {
            let digits = name.strip_prefix(prefix)?;
            let n: u32 = digits.parse().ok()?;
            (n < count && n.to_string() == digits).then_some(n)
        };
        match name {
            "ctr" => Some(Local::Ctr),
            "ca" => Some(Local::Ca),
            "so" => Some(Local::So),
            _ => index("ps", 32)
                .map(Local::Ps)
                .or_else(|| index("cr", 8).map(Local::Cr))
                .or_else(|| index("r", 32).map(Local::R))
                .or_else(|| index("f", 32).map(Local::F)),
        }
    }

    fn index(self) -> u32 {
        match self {
            Local::R(n) => n,
            Local::F(n) => 32 + n,
            Local::Ps(n) => 64 + n,
            Local::Cr(n) => 96 + n,
            Local::Ctr => 104,
            Local::Ca => 105,
            Local::So => 106,
        }
    }

    fn from_index(index: u32) -> Local {
        match index {
            0..32 => Local::R(index),
            32..64 => Local::F(index - 32),
            64..96 => Local::Ps(index - 64),
            96..104 => Local::Cr(index - 96),
            104 => Local::Ctr,
            105 => Local::Ca,
            _ => Local::So,
        }
    }

    fn all(set: Locals) -> impl Iterator<Item = Local> {
        (0..Local::COUNT)
            .filter(move |index| set >> index & 1 != 0)
            .map(Local::from_index)
    }

    fn name(self) -> String {
        match self {
            Local::R(n) => format!("r{n}"),
            Local::F(n) => format!("f{n}"),
            Local::Ps(n) => format!("ps{n}"),
            Local::Cr(n) => format!("cr{n}"),
            Local::Ctr => "ctr".into(),
            Local::Ca => "ca".into(),
            Local::So => "so".into(),
        }
    }

    fn field(self) -> String {
        match self {
            Local::R(n) => format!("c->r[{n}]"),
            Local::F(n) => format!("c->f[{n}]"),
            Local::Ps(n) => format!("c->p1[{n}]"),
            Local::Cr(n) => format!("c->cr[{n}]"),
            Local::Ctr => "c->ctr".into(),
            Local::Ca => "c->ca".into(),
            Local::So => "c->so".into(),
        }
    }

    fn c_type(self) -> &'static str {
        match self {
            Local::R(_) | Local::Ctr => "uint32_t",
            Local::F(_) | Local::Ps(_) => "double",
            Local::Cr(_) | Local::Ca | Local::So => "uint8_t",
        }
    }
}

/// The register names in C text, with their byte ranges. Member names after `->` or `.` are not
/// register names.
fn local_names(text: &str) -> impl Iterator<Item = (usize, usize, Local)> + '_ {
    let bytes = text.as_bytes();
    let mut start = 0;
    std::iter::from_fn(move || {
        while start < bytes.len() {
            if !(bytes[start].is_ascii_alphanumeric() || bytes[start] == b'_') {
                start += 1;
                continue;
            }
            let mut end = start;
            while end < bytes.len() && (bytes[end].is_ascii_alphanumeric() || bytes[end] == b'_') {
                end += 1;
            }
            let (from, before) = (start, &text[..start]);
            start = end;
            let member = before.ends_with("->") || before.ends_with('.');
            if member || !bytes[from].is_ascii_alphabetic() {
                continue;
            }
            if let Some(local) = Local::parse(&text[from..end]) {
                return Some((from, end, local));
            }
        }
        None
    })
}

/// The registers C text refers to, and those it may write: the targets of `=`, `--` and `&`.
fn locals_in(text: &str) -> (Locals, Locals) {
    let (mut used, mut written) = (0, 0);
    for (start, end, local) in local_names(text) {
        let bit = 1 << local.index();
        used |= bit;
        let (before, after) = (&text[..start], text[end..].trim_start());
        let assigned = after.starts_with('=') && !after.starts_with("==");
        let address = before.ends_with('&') && !before.ends_with("&&");
        if assigned || address || before.ends_with("--") {
            written |= bit;
        }
    }
    (used, written)
}

/// C text with the registers that are not in `locals` read and written in the context.
fn render(text: &str, locals: Locals) -> String {
    let mut out = String::with_capacity(text.len());
    let mut copied = 0;
    for (start, end, local) in local_names(text) {
        if locals >> local.index() & 1 == 0 {
            out.push_str(&text[copied..start]);
            out.push_str(&local.field());
            copied = end;
        }
    }
    out.push_str(&text[copied..]);
    out
}

/// The stores (`save`) or loads of a set of locals, as one C block.
fn sync(set: Locals, save: bool) -> String {
    if set == 0 {
        return String::new();
    }
    let mut text = String::from("{ ");
    for local in Local::all(set) {
        if save {
            write!(text, "{} = {}; ", local.field(), local.name()).unwrap();
        } else {
            write!(text, "{} = {}; ", local.name(), local.field()).unwrap();
        }
    }
    text.push('}');
    text
}

/// One instruction's C text, before the emitter fills in its stores and loads.
struct Line {
    addr: u32,
    text: String,
    /// The tail call or bad branch that follows when execution leaves the body.
    exit: Option<String>,
    successors: Vec<u32>,
    /// An unconditional call: every local matches the context after it.
    reloads: bool,
}

impl Emitter<'_> {
    /// What a backward branch at `addr` runs before it jumps: a compiler barrier, so that loops
    /// read guest memory again, and with interrupt tests the host's check for a pending interrupt,
    /// which takes every register from the context and may resume with all of them changed.
    fn back_edge(&self, addr: u32) -> String {
        if self.options.interrupt_tests {
            format!(
                "ppc_barrier(); if (ppc_attention(c)) {{ {SAVE} ppc_interrupt(c, {addr:#x}); {LOAD} }} "
            )
        } else {
            "ppc_barrier(); ".into()
        }
    }

    fn reservation_poll(&self, function: &Function, target: u32, addr: u32) -> bool {
        let Some(bytes @ (8 | 12 | 16)) = addr.checked_sub(target) else {
            return false;
        };
        // Entering the loop in the middle could bypass the load or comparison.
        let mut words = [0; 5];
        let code = &mut words[..=bytes as usize / 4];
        for (pc, word) in (target..=addr).step_by(4).zip(code.iter_mut()) {
            if pc != target && (pc == function.entry || function.labels.contains(&pc)) {
                return false;
            }
            let Some(insn) = self.program.word(pc) else {
                return false;
            };
            *word = insn;
        }
        ppc::polls_reserved_word(code)
    }

    fn jump(&mut self, function: &Function, addr: u32, target: u32) -> String {
        if let Some(import) = self.program.rpx.import_branches.get(&addr) {
            let poll = if self.options.interrupt_tests {
                self.back_edge(addr)
            } else {
                String::new()
            };
            return format!("{poll}{SAVE} TAIL imp_{}{import}(c);", self.import_prefix);
        }
        let barrier = if target <= addr {
            self.back_edge(addr)
        } else {
            String::new()
        };
        if function.labels.contains(&target) {
            let wait =
                if self.options.interrupt_tests && self.reservation_poll(function, target, addr) {
                    "ppc_spin_wait(); "
                } else {
                    ""
                };
            format!("{barrier}{wait}goto L_{target:08X};")
        } else if self.program.entries.contains(&target) {
            format!("{barrier}{SAVE} TAIL fn_{target:08X}(c);")
        } else {
            self.stats.bad_branches += 1;
            format!("{SAVE} ppc_bad_branch(c, {addr:#x}, {target:#x}); return;")
        }
    }

    fn invoke(&self, addr: u32, callee: &str) -> String {
        if let Some(&pad) = self.program.rpx.landing_pads.get(&addr) {
            format!(
                "{SAVE} if (ppc_guest_invoke(c, {callee}, {pad:#x})) {{ TAIL fn_{pad:08X}(c); }} {LOAD}"
            )
        } else {
            format!("{SAVE} {callee}(c); {LOAD}")
        }
    }

    /// A direct call, after its LR update and any condition side effects.
    fn call(&mut self, addr: u32, target: u32) -> String {
        let next = addr + 4;
        if let Some(import) = self.program.rpx.import_branches.get(&addr) {
            self.invoke(addr, &format!("imp_{}{import}", self.import_prefix))
        } else if target == next {
            String::new()
        } else if self.save_points.contains(&target) {
            format!(
                "{SAVE} if (!ppc_setjmp(c, ppc_jb_{addr:08X})) {{ ppc_save_point(c, &ppc_jb_{addr:08X}, ppc_scope.frame); fn_{target:08X}(c); }} {LOAD}"
            )
        } else if self.jumps.setjmps.contains(&target) {
            format!(
                "{SAVE} if (!ppc_setjmp(c, ppc_jb_{addr:08X})) {{ ppc_guest_setjmp(c, &ppc_jb_{addr:08X}, __builtin_frame_address(0)); fn_{target:08X}(c); }} {LOAD}"
            )
        } else if self.program.entries.contains(&target) {
            self.invoke(addr, &format!("fn_{target:08X}"))
        } else {
            self.stats.bad_branches += 1;
            format!("{SAVE} ppc_bad_branch(c, {addr:#x}, {target:#x});")
        }
    }

    fn switch(&self, function: &Function, addr: u32, cases: &[u32]) -> String {
        let mut text = String::from("switch (ctr) {");
        for &case in cases.iter().filter(|case| function.labels.contains(case)) {
            let barrier = if case <= addr {
                self.back_edge(addr)
            } else {
                String::new()
            };
            write!(text, " case {case:#x}: {barrier}goto L_{case:08X};").unwrap();
        }
        write!(text, " default: {} }}", self.indirect_jump(addr)).unwrap();
        text
    }

    fn indirect_jump(&self, addr: u32) -> String {
        if self.options.interrupt_tests {
            // Capture the target before the handler can change CTR.
            let poll = self.back_edge(addr);
            format!(
                "{{ uint32_t target = ctr; if (target <= {addr:#x}u) {{ {poll}}} {SAVE} TAIL ppc_lookup(target)(c); }}"
            )
        } else {
            format!("{SAVE} TAIL ppc_lookup(ctr)(c);")
        }
    }

    fn llvm(&self, f: &Function, hooks: &BTreeSet<u32>) -> Option<crate::emit_llvm::Body> {
        let entry = f.entry;
        if self.options.trace_pc
            || self.host_functions.contains_key(&entry)
            || self.jumps.longjmps.contains(&entry)
            || self.jumps.setjmps.contains(&entry)
            || self.save_points.contains(&entry)
            || (!self.program.rpx.landing_pads.is_empty()
                && f.body
                    .last()
                    .and_then(|pc| self.program.word(pc.wrapping_sub(4)))
                    == Some(0x7C21_5214))
        {
            return None;
        }
        // A caller of a setjmp or save point keeps the jump buffer in its C frame.
        let can_call = |target: u32| {
            !self.save_points.contains(&target) && !self.jumps.setjmps.contains(&target)
        };
        // A leaf copied into its caller would bypass the function that replaces or checks it.
        let can_specialize = |target: u32| {
            can_call(target)
                && !hooks.contains(&target)
                && !self.host_functions.contains_key(&target)
                && !self.jumps.longjmps.contains(&target)
        };
        crate::emit_llvm::lower(
            self.program,
            f,
            self.options.interrupt_tests,
            self.import_prefix,
            can_call,
            can_specialize,
        )
    }

    /// Writes the function. The registers it uses in loops live in locals, loaded at entry and
    /// after each call; before each call and exit, the locals that may have changed are stored.
    /// Other registers are read and written in the context, which costs less where each use
    /// runs once. A function with a save point or a guest setjmp call keeps its jump buffers in its
    /// frame, and its tail calls become plain calls, since a function that calls setjmp cannot
    /// make one. A function that may longjmp keeps the LR and r1 it was entered with, and its tail
    /// transfers become calls that check them on return: the function it transfers to, such as
    /// a final blr that is an entry of its own, starts from the restored LR and r1.
    fn function(&mut self, function: &Function, out: &mut String, hooked: bool) {
        if let Some(host) = self.host_functions.get(&function.entry) {
            writeln!(
                out,
                "void fn_{:08X}(PPCContext *restrict c) {{ host_{host}(c); }}\n",
                function.entry
            )
            .unwrap();
            return;
        }
        let mut lines = self.body(function);
        if self.jumps.longjmps.contains(&function.entry) {
            for line in &mut lines {
                line.text = checked_tails(&line.text);
                line.exit = line.exit.as_deref().map(checked_tails);
            }
        }
        let saves = lines.iter().any(|line| line.text.contains("_setjmp("));
        if saves {
            for line in &mut lines {
                line.text = line.text.replace("TAIL ", "return ");
                line.exit = line
                    .exit
                    .as_ref()
                    .map(|exit| exit.replace("TAIL ", "return "));
            }
        }
        let index: HashMap<u32, usize> = lines
            .iter()
            .enumerate()
            .map(|(n, line)| (line.addr, n))
            .collect();
        let accesses: Vec<(Locals, Locals)> = lines
            .iter()
            .map(|line| {
                locals_in(&format!(
                    "{} {}",
                    line.text,
                    line.exit.as_deref().unwrap_or("")
                ))
            })
            .collect();

        // Code is in address order, so a backward branch closes a loop over the lines between.
        let mut in_loop = vec![false; lines.len()];
        for (n, line) in lines.iter().enumerate() {
            for successor in &line.successors {
                let target = index[successor];
                if target <= n {
                    in_loop[target..=n].fill(true);
                }
            }
        }
        let locals = (0..lines.len())
            .filter(|&n| in_loop[n])
            .fold(0, |set, n| set | accesses[n].0);
        let written: Vec<Locals> = accesses
            .iter()
            .map(|(_, written)| written & locals)
            .collect();

        // Locals that may differ from the context on entry to each line.
        let mut dirty: Vec<Locals> = vec![0; lines.len()];
        let mut pending: Vec<usize> = (0..lines.len()).collect();
        while let Some(n) = pending.pop() {
            let out = if lines[n].reloads {
                0
            } else {
                dirty[n] | written[n]
            };
            for successor in &lines[n].successors {
                let next = index[successor];
                if dirty[next] | out != dirty[next] {
                    dirty[next] |= out;
                    pending.push(next);
                }
            }
        }

        let addr = function.entry;
        let prefix = if hooked { "fn_orig" } else { "fn" };
        writeln!(out, "void {prefix}_{addr:08X}(PPCContext *restrict c) {{").unwrap();
        let has_buffer = |line: &&Line| {
            line.text.contains("ppc_save_point") || line.text.contains("ppc_guest_setjmp")
        };
        let buffers: Vec<u32> = lines
            .iter()
            .filter(has_buffer)
            .map(|line| line.addr)
            .collect();
        if !buffers.is_empty() {
            writeln!(
                out,
                "  PPCJumpScope ppc_scope __attribute__((cleanup(ppc_scope_end))) = \
                 {{ c, (uintptr_t)__builtin_frame_address(0) }};"
            )
            .unwrap();
        }
        for addr in buffers {
            writeln!(out, "  jmp_buf ppc_jb_{addr:08X};").unwrap();
        }
        if self.jumps.longjmps.contains(&function.entry) {
            writeln!(
                out,
                "  const uint32_t ppc_entry_lr = c->lr, ppc_entry_r1 = c->r[1];"
            )
            .unwrap();
        }
        for local in Local::all(locals) {
            writeln!(
                out,
                "  {} {} = {};",
                local.c_type(),
                local.name(),
                local.field()
            )
            .unwrap();
        }
        // Code is emitted in address order, which can put a backward branch target first.
        let entry_is_first = function.body.first() == Some(&function.entry);
        if !entry_is_first {
            writeln!(out, "  goto L_{:08X};", function.entry).unwrap();
        }
        let load = sync(locals, false);
        for (n, line) in lines.iter().enumerate() {
            let addr = line.addr;
            if function.labels.contains(&addr) || (addr == function.entry && !entry_is_first) {
                writeln!(out, "L_{addr:08X}:;").unwrap();
            }
            let pc = if self.options.trace_pc {
                format!("c->pc = {addr:#x}; ")
            } else {
                String::new()
            };
            let save = if line.text.contains(SAVE) {
                sync(dirty[n] | written[n], true)
            } else {
                String::new()
            };
            let text = render(&fill(&line.text, &save, &load), locals);
            writeln!(out, "  /* {addr:08X} */ {pc}{text}").unwrap();
            if let Some(exit) = &line.exit {
                let save = sync(
                    if line.reloads {
                        0
                    } else {
                        dirty[n] | written[n]
                    },
                    true,
                );
                writeln!(out, "  {}", render(&fill(exit, &save, &load), locals)).unwrap();
            }
        }
        out.push_str("}\n\n");
        if hooked {
            writeln!(
                out,
                "ppc_func_t *hook_slot_{addr:08X} = fn_orig_{addr:08X};"
            )
            .unwrap();
            writeln!(
                out,
                "void fn_{addr:08X}(PPCContext *restrict c) {{ TAIL hook_slot_{addr:08X}(c); }}\n"
            )
            .unwrap();
        }
    }

    fn body(&mut self, function: &Function) -> Vec<Line> {
        let mut lines = Vec::new();
        let ret = if self.jumps.longjmps.contains(&function.entry) {
            format!("{SAVE} ppc_guest_return(c, ppc_entry_lr, ppc_entry_r1); return;")
        } else {
            format!("{SAVE} return;")
        };
        for &addr in &function.body {
            let word = self.program.word(addr).unwrap();
            let next = addr + 4;
            let insn = Insn(word);
            let guard = |body: String| match ppc::branch_condition(insn) {
                Some(condition) => format!("if ({condition}) {{ {body} }}"),
                None => body,
            };
            // A call sets LR whether or not its condition holds.
            let link = format!("c->lr = {next:#x};");
            let linked = |body: String| {
                // Even when both paths lead to the next instruction, BO may decrement CTR.
                if body.is_empty() && insn.op() == 16 && insn.bo() & 4 == 0 {
                    format!("{link} --ctr;")
                } else if body.is_empty() {
                    link.clone()
                } else {
                    format!("{link} {}", guard(body))
                }
            };
            let mut falls_through = true;
            let mut successors = Vec::new();
            let flow = ppc::flow(word, addr);
            let text = match flow {
                Flow::Next => ppc::translate(word, addr).unwrap_or_else(|| {
                    falls_through = false;
                    let extended = if matches!(insn.op(), 4 | 19 | 31 | 59 | 63) {
                        (word >> 1) & 0x3FF
                    } else {
                        0
                    };
                    *self
                        .stats
                        .unsupported
                        .entry((insn.op(), extended))
                        .or_default() += 1;
                    format!("{SAVE} ppc_unsupported(c, {addr:#x}, {word:#x}u); return;")
                }),
                Flow::Jump(target) | Flow::CondJump(target) => {
                    falls_through = matches!(flow, Flow::CondJump(_));
                    let text = self.jump(function, addr, target);
                    if text.contains("goto L_") {
                        successors.push(target);
                    }
                    guard(text)
                }
                Flow::Call(target) | Flow::CondCall(target) => linked(self.call(addr, target)),
                // mtlr of a function's address before a blr goes to that function, not back.
                Flow::Return | Flow::CondReturn
                    if let Some(target) = self.program.lr_entry(function, addr) =>
                {
                    falls_through = matches!(flow, Flow::CondReturn);
                    let text = self.jump(function, addr, target);
                    if text.contains("goto L_") {
                        successors.push(target);
                    }
                    guard(text)
                }
                Flow::Return => {
                    falls_through = false;
                    // GCC's __builtin_eh_return adjusts the restored stack by r10.
                    if !self.program.rpx.landing_pads.is_empty()
                        && function.body.contains(&addr.wrapping_sub(4))
                        && self.program.word(addr.wrapping_sub(4)) == Some(0x7C21_5214)
                    {
                        format!("{SAVE} ppc_guest_longjmp(c); return;")
                    } else {
                        ret.clone()
                    }
                }
                Flow::CondReturn => guard(ret.clone()),
                Flow::IndirectJump => {
                    falls_through = false;
                    match self.program.switches.get(&addr) {
                        Some(cases) => {
                            successors
                                .extend(cases.iter().filter(|case| function.labels.contains(case)));
                            self.switch(function, addr, cases)
                        }
                        None => self.indirect_jump(addr),
                    }
                }
                Flow::CondIndirectJump => guard(self.indirect_jump(addr)),
                Flow::IndirectCall if insn.0 >> 1 & 0x3FF == 16 => format!(
                    "{{ uint32_t target = c->lr; {} }}",
                    linked(self.invoke(addr, "ppc_lookup(target)"))
                ),
                Flow::IndirectCall => linked(self.invoke(addr, "ppc_lookup(ctr)")),
            };
            let reloads = matches!(flow, Flow::Call(_) | Flow::IndirectCall)
                && ppc::branch_condition(insn).is_none()
                && text.contains(LOAD);
            let mut exit = None;
            if falls_through {
                if function.body.contains(&next) {
                    successors.push(next);
                } else if self.program.entries.contains(&next) {
                    exit = Some(format!("{SAVE} TAIL fn_{next:08X}(c);"));
                } else {
                    self.stats.bad_branches += 1;
                    exit = Some(format!("{SAVE} ppc_bad_branch(c, {addr:#x}, {next:#x});"));
                }
            }
            self.stats.instructions += 1;
            lines.push(Line {
                addr,
                text,
                exit,
                successors,
                reloads,
            });
        }
        lines
    }
}

/// Turns each `TAIL callee(c);` into a call followed by a longjmp function's return check.
fn checked_tails(text: &str) -> String {
    let mut out = String::new();
    let mut rest = text;
    while let Some(start) = rest.find("TAIL ") {
        out.push_str(&rest[..start]);
        rest = &rest[start + "TAIL ".len()..];
        let end = rest.find("(c);").unwrap() + "(c);".len();
        out.push_str(&rest[..end]);
        out.push_str(" ppc_guest_return(c, ppc_entry_lr, ppc_entry_r1); return;");
        rest = &rest[end..];
    }
    out.push_str(rest);
    out
}

/// Replaces the SAVE and LOAD markers in an instruction's text.
fn fill<'a>(text: &'a str, save: &str, load: &str) -> Cow<'a, str> {
    if !text.contains(SAVE) && !text.contains(LOAD) {
        return Cow::Borrowed(text);
    }
    let save = if save.is_empty() {
        String::new()
    } else {
        format!("{save} ")
    };
    Cow::Owned(text.replace(&format!("{SAVE} "), &save).replace(LOAD, load))
}

/// A C string literal of `text`, which can come from a file. Three octal digits stand for every byte
/// that could end the literal or its line, splice lines or start a trigraph.
fn c_string(text: &str) -> String {
    let mut literal = String::from("\"");
    for byte in text.bytes() {
        if matches!(byte, b' '..=b'~') && !matches!(byte, b'\\' | b'"' | b'?') {
            literal.push(byte as char);
        } else {
            write!(literal, "\\{byte:03o}").unwrap();
        }
    }
    literal.push('"');
    literal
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

// Encode arbitrary input stems as safe, unambiguous Make and C identifiers.
fn module_names(modules: &[Module]) -> Vec<String> {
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

/// The `RECOMP_ABI_VERSION` of the headers this translator was built with.
fn source_abi() -> &'static str {
    let header = include_str!("../runtime/recomp_abi.h");
    let version = header.split_once("#define RECOMP_ABI_VERSION ").unwrap().1;
    version.lines().next().unwrap()
}

fn tables<'a>(modules: &'a [Module<'a>], hooks: &BTreeSet<u32>, title_id: u64) -> String {
    let main = modules[0].program.rpx;
    // This file holds the bundle's state that ppc.h declares.
    let mut text = format!(
        "#define PPC_BUNDLE_STATE 1\n#define RECOMP_SOURCE_ABI {}\n#include \"recomp_funcs.h\"\n#include \"recomp_abi.h\"\n\n",
        source_abi()
    );
    let imports = || {
        modules.iter().enumerate().flat_map(|(module, m)| {
            m.program
                .rpx
                .imports
                .iter()
                .enumerate()
                .map(move |(n, i)| (m.import_base + n, module, i))
        })
    };

    let names = module_names(modules);
    let symbol = |index: usize, module: usize| {
        format!(
            "imp_{}_{}",
            names[module],
            index - modules[module].import_base
        )
    };
    for (index, module, _) in imports() {
        let name = symbol(index, module);
        writeln!(
            text,
            "void {name}(PPCContext *c) {{ hle_dispatch(c, {index}); }}"
        )
        .unwrap();
    }
    text.push_str("\nstatic const RecompImport recomp_imports[] = {\n");
    for (index, module, import) in imports() {
        let name = symbol(index, module);
        writeln!(
            text,
            "  {{ {module}, {}, {}, {:#x}, {}, {name} }},",
            c_string(&import.lib),
            c_string(&import.name),
            import.addr,
            import.is_func as u32
        )
        .unwrap();
    }
    text.push_str("};\n\n");

    text.push_str("static const RecompFunc recomp_funcs[] = {\n");
    let mut function_count = 0;
    for function in modules.iter().flat_map(|m| &m.program.functions) {
        writeln!(text, "  {{ {0:#x}, fn_{0:08X} }},", function.entry).unwrap();
        function_count += 1;
    }
    text.push_str("};\n\n");

    if !hooks.is_empty() {
        text.push_str("static const RecompHook recomp_hooks[] = {\n");
        for addr in hooks {
            writeln!(
                text,
                "  {{ {addr:#x}, fn_orig_{addr:08X}, &hook_slot_{addr:08X} }},"
            )
            .unwrap();
        }
        text.push_str("};\n\n");
    }

    text.push_str("static const RecompModule recomp_modules[] = {\n");
    for module in modules {
        writeln!(
            text,
            "  {{ {}, {:#x}, {} }},",
            c_string(&module.name),
            module.overrides.start.unwrap_or(module.program.rpx.entry),
            c_string(&module.program.rpx.sha256)
        )
        .unwrap();
    }
    text.push_str("};\n\n");

    text.push_str("static const RecompExport recomp_exports[] = {\n");
    let mut export_count = 0;
    for (index, module) in modules.iter().enumerate() {
        let bound = module
            .program
            .rpx
            .exports
            .iter()
            .filter(|e| module.overrides.binds(&e.name));
        for export in bound {
            writeln!(
                text,
                "  {{ {index}, {}, {:#x}, {} }},",
                c_string(&export.name),
                export.addr,
                export.is_func as u32
            )
            .unwrap();
            export_count += 1;
        }
    }
    // An empty initializer list is not valid C, so there is always a terminating entry.
    text.push_str("  { 0, 0, 0, 0 },\n};\n\n");

    let mut rows = String::new();
    let mut fixups: Vec<(u32, u32, u32, u32)> = Vec::new();
    let mut fixup_bytes: Vec<u8> = Vec::new();
    let mut count = 0u32;
    for (module_index, module) in modules.iter().enumerate() {
        for section in module.program.rpx.sections.iter().filter(|s| s.is_loaded()) {
            let file_idx = section.file_section_index.map_or(-1i32, |i| i as i32);
            let mut i = 0;
            while i < section.data.len() {
                let base_byte = if file_idx >= 0 {
                    section.raw_data.get(i).copied().unwrap_or(0)
                } else {
                    0
                };
                if section.data[i] != base_byte {
                    let start = i;
                    while i < section.data.len() {
                        let b = if file_idx >= 0 {
                            section.raw_data.get(i).copied().unwrap_or(0)
                        } else {
                            0
                        };
                        if section.data[i] == b {
                            break;
                        }
                        i += 1;
                    }
                    let data_offset = fixup_bytes.len() as u32;
                    fixup_bytes.extend_from_slice(&section.data[start..i]);
                    fixups.push((count, start as u32, (i - start) as u32, data_offset));
                } else {
                    i += 1;
                }
            }
            writeln!(
                rows,
                "  {{ {}, {module_index}, {:#x}, {:#x}, {:#x}, {file_idx}, {:#x} }},",
                c_string(&section.name),
                section.addr,
                section.size,
                section.flags,
                section.data.len()
            )
            .unwrap();
            count += 1;
        }
    }
    writeln!(
        text,
        "\nstatic const RecompSection recomp_sections[] = {{\n{rows}}};\n"
    )
    .unwrap();
    text.push_str("static const RecompFixup recomp_fixups[] = {\n");
    for &(sec, off, len, data_off) in &fixups {
        writeln!(text, "  {{ {sec}, {off:#x}, {len:#x}, {data_off:#x} }},").unwrap();
    }
    text.push_str("  { 0, 0, 0, 0 },\n};\n\n");
    text.push_str("static const uint8_t recomp_fixup_bytes[] = {\n");
    for chunk in fixup_bytes.chunks(16) {
        text.push_str("  ");
        for &b in chunk {
            write!(text, "{b:#04x}, ").unwrap();
        }
        text.push('\n');
    }
    text.push_str("  0,\n};\n\n");
    text.push_str("static const RecompLink recomp_links[] = {\n");
    let links: Vec<_> = modules.iter().flat_map(|m| &m.overrides.links).collect();
    for (name, addr) in &links {
        writeln!(text, "  {{ {}, {addr:#x} }},", c_string(name)).unwrap();
    }
    text.push_str("  { 0, 0 },\n};\n\n");

    // Each bundle has its own code table, which the runtime fills in through the descriptor.
    text.push_str(
        "__attribute__((visibility(\"hidden\"))) ppc_func_t **ppc_code_table;\n\
         __attribute__((visibility(\"hidden\"))) uint32_t ppc_code_base, ppc_code_size;\n\n",
    );
    let fields = [
        ("abi_version", "RECOMP_ABI_VERSION".to_string()),
        ("modules", "recomp_modules".into()),
        ("module_count", modules.len().to_string()),
        ("exports", "recomp_exports".into()),
        ("export_count", export_count.to_string()),
        ("imports", "recomp_imports".into()),
        ("import_count", imports().count().to_string()),
        ("funcs", "recomp_funcs".into()),
        ("func_count", function_count.to_string()),
        (
            "hooks",
            if hooks.is_empty() {
                "NULL"
            } else {
                "recomp_hooks"
            }
            .into(),
        ),
        ("hook_count", hooks.len().to_string()),
        ("sections", "recomp_sections".into()),
        ("section_count", count.to_string()),
        ("fixups", "recomp_fixups".into()),
        ("fixup_count", fixups.len().to_string()),
        ("fixup_bytes", "recomp_fixup_bytes".into()),
        ("links", "recomp_links".into()),
        ("link_count", links.len().to_string()),
        ("entry", format!("{:#x}", main.entry)),
        ("sda_base", format!("{:#x}", main.sda_base)),
        ("sda2_base", format!("{:#x}", main.sda2_base)),
        ("stack_size", format!("{:#x}", main.stack_size)),
        ("sdk_version", main.sdk_version.to_string()),
        ("title_id", format!("{title_id:#x}ull")),
        ("mem_base", "PPC_MEM_BASE".into()),
        ("code_table", "&ppc_code_table".into()),
        ("code_base", "&ppc_code_base".into()),
        ("code_size", "&ppc_code_size".into()),
        ("forget_jumps", "ppc_forget_jumps".into()),
        ("reserve_versions", "ppc_reserve_versions".into()),
    ];
    text.push_str("RECOMP_EXPORT const RecompBundle recomp_bundle = {\n");
    for (field, value) in fields {
        writeln!(text, "  .{field} = {value},").unwrap();
    }
    text.push_str("};\n");
    text.push_str(
        "#ifdef RECOMP_X86_LEVEL\nRECOMP_EXPORT const unsigned recomp_x86_level = \
         RECOMP_X86_LEVEL;\n#endif\n\
         #ifdef RECOMP_ARM64_LEVEL\nRECOMP_EXPORT const unsigned recomp_arm64_level = \
         RECOMP_ARM64_LEVEL;\n#endif\n\
         #ifdef RECOMP_BUILD_ID\nRECOMP_EXPORT const char recomp_build_id[] = \
         RECOMP_BUILD_ID;\n#endif\n",
    );
    text
}

pub fn write(modules: &[Module], mut output: Output<'_>, options: &Options) -> io::Result<Stats> {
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
    let mut header = String::from("#pragma once\n");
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
    if options.llvm {
        let gather = if gather_pipe {
            "#define PPC_GATHER_PIPE 1\n"
        } else {
            ""
        };
        output.named_chunk(
            "llvm_bridge",
            format!("{gather}#include \"llvm_bridge.h\"\n").as_bytes(),
        )?;
        rules.push_str("export RPX_LLVM := 1\nllvm_bridge.o: $(RUNTIME)/llvm_bridge.h\n");
    }
    let mut headers = Vec::new();
    for (module, name) in modules.iter().zip(module_names(modules)) {
        let mut chunk = String::new();
        let mut n = 0;
        let mut flush = |chunk: &mut String| -> io::Result<()> {
            let text = format!("#include \"{name}.h\"\n\n{chunk}");
            let stem = format!("{name}_{n:03}");
            output.named_chunk(&stem, text.as_bytes())?;
            writeln!(rules, "{stem}.o: {name}.h").unwrap();
            chunk.clear();
            n += 1;
            Ok(())
        };
        let mut emitter = Emitter {
            program: &module.program,
            import_prefix: &format!("{name}_"),
            host_functions: &module.overrides.functions,
            save_points: &module.overrides.save_points,
            jumps: GuestJumps::find(&module.program),
            options,
            stats: Stats::default(),
        };
        let mut ir = Vec::<crate::emit_llvm::Chunk>::new();
        let mut count = 0;
        for function in &module.program.functions {
            let addr = function.entry;
            let hooked = module.overrides.hooks.contains(&addr)
                && !module.overrides.functions.contains_key(&addr);
            if hooked {
                hooks.insert(addr);
            }
            if options.llvm
                && !hooked
                && let Some(body) = emitter.llvm(function, &module.overrides.hooks)
            {
                if ir.last().is_none_or(|chunk| {
                    chunk.bytes >= 4 * CHUNK_BYTES || chunk.start() / IR_RANGE != addr / IR_RANGE
                }) {
                    ir.push(Default::default());
                }
                ir.last_mut().unwrap().add(addr, body);
                count += 1;
                emitter.stats.instructions += function.body.len();
            } else {
                emitter.function(function, &mut chunk, hooked);
            }
            if chunk.len() >= CHUNK_BYTES {
                flush(&mut chunk)?;
            }
        }
        if !chunk.is_empty() {
            flush(&mut chunk)?;
        }
        if options.llvm {
            eprintln!(
                "{name}: LLVM {count}/{} functions",
                module.program.functions.len()
            );
            let direct = crate::emit_llvm::Chunk::direct_entries(&ir);
            for chunk in ir {
                let stem = format!("{name}_ir_{:08x}", chunk.start());
                let text = format!(
                    "{}{}",
                    crate::emit_llvm::header(gather_pipe),
                    chunk.finish(&direct)
                );
                output.check(&format!("{stem}.o"))?;
                output.write(&format!("{stem}.ll"), text.as_bytes())?;
                writeln!(rules, "LLVM_CODE += {stem}.ll").unwrap();
            }
        }
        // Direct calls stay inside one module. Only the tables need all declarations.
        let mut declarations = String::from("#pragma once\n");
        if gather_pipe {
            declarations.push_str("#define PPC_GATHER_PIPE 1\n");
        }
        declarations.push_str("#include \"ppc.h\"\n#pragma GCC visibility push(hidden)\n");
        for function in &module.program.functions {
            let addr = function.entry;
            writeln!(declarations, "void fn_{addr:08X}(PPCContext *c);").unwrap();
        }
        for index in 0..module.program.rpx.imports.len() {
            writeln!(declarations, "void imp_{name}_{index}(PPCContext *c);").unwrap();
        }
        declarations.push_str("#pragma GCC visibility pop\n");
        for host in module.overrides.functions.values() {
            writeln!(declarations, "void host_{host}(PPCContext *c);").unwrap();
        }
        output.write(&format!("{name}.h"), declarations.as_bytes())?;
        writeln!(header, "#include \"{name}.h\"").unwrap();
        headers.push(format!("{name}.h"));
        stats.instructions += emitter.stats.instructions;
        stats.bad_branches += emitter.stats.bad_branches;
        for (key, count) in emitter.stats.unsupported {
            *stats.unsupported.entry(key).or_default() += count;
        }
    }
    // Only the tables refer to the originals and slots. Keep other C chunks'
    // declarations unchanged when an existing function gets a hook.
    for addr in &hooks {
        writeln!(header, "void fn_orig_{addr:08X}(PPCContext *c);").unwrap();
        writeln!(header, "extern ppc_func_t *hook_slot_{addr:08X};").unwrap();
    }
    writeln!(rules, "MODULE_HEADERS := {}", headers.join(" ")).unwrap();
    output.write("recomp_funcs.h", header.as_bytes())?;

    let text = tables(modules, &hooks, options.title_id);
    output.write("recomp_tables.c", text.as_bytes())?;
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

/// Analyzes a standalone RPX image and returns its function entry addresses, emitted C bodies and the
/// functions lowered into `llvm`.
pub fn emit_mixed(
    rpx: &crate::rpx::Rpx,
    llvm: Option<&mut String>,
) -> (Vec<u32>, String, BTreeSet<u32>) {
    let mut lowered = BTreeSet::new();
    let mut chunk = crate::emit_llvm::Chunk::default();
    let program = Program::analyze(rpx, &BTreeSet::new());
    let options = Options::default();
    let host_functions = BTreeMap::new();
    let save_points = BTreeSet::new();
    let mut emitter = Emitter {
        program: &program,
        import_prefix: "",
        host_functions: &host_functions,
        save_points: &save_points,
        jumps: GuestJumps::find(&program),
        options: &options,
        stats: Stats::default(),
    };
    let mut out = String::new();
    let mut entries = Vec::with_capacity(program.functions.len());
    for function in &program.functions {
        entries.push(function.entry);
        if llvm.is_some()
            && let Some(body) = emitter.llvm(function, &BTreeSet::new())
        {
            chunk.add(function.entry, body);
            lowered.insert(function.entry);
        } else {
            emitter.function(function, &mut out, false);
        }
    }
    if let Some(ir) = llvm {
        let direct = crate::emit_llvm::Chunk::direct_entries(std::slice::from_ref(&chunk));
        ir.push_str(&chunk.finish(&direct));
    }
    (entries, out, lowered)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::rpx::Rpx;
    use std::fs;

    fn emit_all(rpx: &Rpx) -> String {
        emit_with(rpx, &BTreeMap::new(), &BTreeSet::new(), false)
    }

    fn emit_with_hosts(rpx: &Rpx, host_functions: &BTreeMap<u32, String>) -> String {
        emit_with(rpx, host_functions, &BTreeSet::new(), false)
    }

    fn emit_with(
        rpx: &Rpx,
        host_functions: &BTreeMap<u32, String>,
        save_points: &BTreeSet<u32>,
        interrupt_tests: bool,
    ) -> String {
        let program = Program::analyze(rpx, &host_functions.keys().copied().collect());
        let options = Options {
            interrupt_tests,
            ..Options::default()
        };
        let mut emitter = Emitter {
            program: &program,
            import_prefix: "",
            host_functions,
            save_points,
            jumps: GuestJumps::find(&program),
            options: &options,
            stats: Stats::default(),
        };
        let mut out = String::new();
        for function in &program.functions {
            emitter.function(function, &mut out, false);
        }
        out
    }

    /// Callers of a hook, a host function and a longjmp function, callers through CTR and LR, and
    /// the two kinds of caller that need a jump buffer in their frame. Entries are in the order of the addresses.
    mod calls {
        use super::*;

        pub const BASE: u32 = 0x1000;
        const BLR: u32 = 0x4E80_0020;

        fn bl(from: u32, to: u32) -> u32 {
            0x4800_0001 | to.wrapping_sub(from) & 0x03FF_FFFC
        }

        fn addi(d: u32, a: u32, imm: u32) -> u32 {
            14 << 26 | d << 21 | a << 16 | imm
        }

        pub struct Guest {
            pub rpx: Rpx,
            pub hooked: u32,
            pub host: u32,
            pub save_point: u32,
            /// Callers that the LLVM backend has to take.
            pub lowered: Vec<u32>,
            /// Callers that stay in C for their jump buffer.
            pub buffered: Vec<u32>,
            /// The functions the harness runs.
            pub run: Vec<u32>,
        }

        pub fn guest() -> Guest {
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
            let save_point = add(&|_| vec![BLR]);
            // Changes registers on both sides of the call, so both backends have some to keep.
            let around = |target: u32, call: u32| {
                move |entry: u32| {
                    vec![
                        addi(3, 3, 5),
                        addi(4, 4, 7),
                        addi(31, 31, 1),
                        0x2C03_0000, // cmpwi r3, 0
                        if call == 0 {
                            bl(entry + 16, target)
                        } else {
                            call | target.wrapping_sub(entry + 16) & 0xFFFC
                        },
                        0x7CA3_2214, // add r5, r3, r4
                        0x7CC5_FA14, // add r6, r5, r31
                        0x7CE8_02A6, // mflr r7
                        BLR,
                    ]
                }
            };
            let mut lowered = Vec::new();
            // bl and bnel
            for target in [hooked, host] {
                for call in [0, 0x4082_0001] {
                    lowered.push(add(&around(target, call)));
                }
            }
            // addi r31, r31, 5; addi r4, r4, 3; bl longjmp; addi r30, r30, 1; add r5, r3, r4
            let inner = add(&|entry| {
                vec![
                    addi(31, 31, 5),
                    addi(4, 4, 3),
                    bl(entry + 8, longjmp),
                    addi(30, 30, 1),
                    0x7CA3_2214,
                    BLR,
                ]
            });
            // addi r29, r29, 1; bl inner; add r29, r29, r31
            let middle =
                add(&|entry| vec![addi(29, 29, 1), bl(entry + 4, inner), 0x7FBD_FA14, BLR]);
            lowered.extend([inner, middle]);
            // li r9, 0x3000; li r3, 0x3000; bl setjmp; cmpwi r3, 0; bne +8; bl middle; add r20, r31, r4
            let outer = add(&|entry| {
                vec![
                    addi(9, 0, 0x3000),
                    addi(3, 0, 0x3000),
                    bl(entry + 8, setjmp),
                    0x2C03_0000,
                    0x4082_0008,
                    bl(entry + 20, middle),
                    0x7E9F_2214,
                    BLR,
                ]
            });
            let saver = add(&|entry| vec![bl(entry, save_point), BLR]);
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
                lowered.push(add(&|_| {
                    vec![
                        addi(12, 0, target),
                        mt,
                        0x2C03_0000, // cmpwi r3, 0
                        call,
                        0x7D68_02A6, // mflr r11
                        0x7CE9_02A6, // mfctr r7
                        0x7CA9_5214, // add r5, r9, r10
                        BLR,
                    ]
                }));
            }
            let mut rpx = Rpx::from_code(BASE, BASE, &words);
            rpx.functions.extend(entries);
            let mut run = lowered.clone();
            run.push(outer);
            Guest {
                rpx,
                hooked,
                host,
                save_point,
                lowered,
                buffered: vec![outer, saver],
                run,
            }
        }

        pub fn translate(guest: &Guest, llvm: bool) -> crate::title::Staging {
            let options = Options {
                runtime: PathBuf::from(concat!(env!("CARGO_MANIFEST_DIR"), "/runtime")),
                app: "app".into(),
                llvm,
                ..Options::default()
            };
            let module = Module {
                name: "main".into(),
                program: Program::analyze(&guest.rpx, &BTreeSet::from([guest.host])),
                import_base: 0,
                overrides: Overrides {
                    hooks: BTreeSet::from([guest.hooked]),
                    functions: BTreeMap::from([(guest.host, "test_host".to_string())]),
                    save_points: BTreeSet::from([guest.save_point]),
                    ..Default::default()
                },
            };
            let scratch = crate::title::Staging::new(&std::env::temp_dir().join("calls")).unwrap();
            write(
                &[module],
                Output::new(&scratch.path, &[]).unwrap(),
                &options,
            )
            .unwrap();
            scratch
        }

        /// The generated files with this extension, joined.
        pub fn sources(dir: &std::path::Path, extension: &str) -> String {
            fs::read_dir(dir)
                .unwrap()
                .map(|file| file.unwrap().path())
                .filter(|path| path.extension().is_some_and(|e| e == extension))
                .map(|path| fs::read_to_string(path).unwrap())
                .collect()
        }
    }

    #[test]
    fn only_callers_with_a_jump_buffer_stay_in_c() {
        let guest = calls::guest();
        let scratch = calls::translate(&guest, true);
        let ir = calls::sources(&scratch.path, "ll");
        let c = calls::sources(&scratch.path, "c");
        for &entry in &guest.lowered {
            assert!(
                ir.contains(&format!("define hidden void @fn_{entry:08X}(")),
                "fn_{entry:08X}\n{c}"
            );
        }
        for &entry in &guest.buffered {
            assert!(
                c.contains(&format!("void fn_{entry:08X}(PPCContext *restrict c) {{")),
                "fn_{entry:08X}"
            );
        }
    }

    /// Runs the callers above as both backends build them and compares the registers they leave.
    #[test]
    #[ignore = "requires Linux and clang, run by check-ppc-diff-llvm"]
    fn llvm_edges_calls() {
        let guest = calls::guest();
        let run = |llvm: bool| {
            let scratch = calls::translate(&guest, llvm);
            let dir = &scratch.path;
            let done = |command: &mut std::process::Command| {
                let out = command.current_dir(dir).output().unwrap();
                assert!(
                    out.status.success(),
                    "{}",
                    String::from_utf8_lossy(&out.stderr)
                );
                String::from_utf8(out.stdout).unwrap()
            };
            done(
                std::process::Command::new("make")
                    .env_remove("MAKEFLAGS")
                    .args(["-j4", "app.so"]),
            );
            let mut lookup = String::new();
            let mut scenarios = String::new();
            let mut declared = String::new();
            for function in &Program::analyze(&guest.rpx, &BTreeSet::new()).functions {
                let entry = function.entry;
                writeln!(declared, "void fn_{entry:08X}(PPCContext *);").unwrap();
                writeln!(lookup, "case {entry:#x}: return fn_{entry:08X};").unwrap();
            }
            for &entry in &guest.run {
                // r3 takes each branch of the conditional calls, r7 of the longjmp and of bdnz.
                writeln!(
                    scenarios,
                    "for (int ri = 0; ri < 3; ri++) {{ int r3 = ri == 0 ? -5 : ri == 1 ? 0 : 3; \
                     for (int r7 = 0; r7 < 2; r7++) run(fn_{entry:08X}, {entry:#x}, r3, r7); }}"
                )
                .unwrap();
            }
            let hooked = guest.hooked;
            fs::write(
                dir.join("harness.c"),
                format!(
                    r#"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "ppc.h"
{declared}
extern ppc_func_t *hook_slot_{hooked:08X};
void fn_orig_{hooked:08X}(PPCContext *);
static void clobber(PPCContext *c, uint32_t n) {{
    c->r[3] += n; c->r[4] ^= n; c->r[29] += 2 * n; c->r[30] -= n; c->r[31] += 3 * n;
    c->cr[0] ^= 6; c->ctr += n;
}}
static void hook(PPCContext *c) {{ clobber(c, 0x100); fn_orig_{hooked:08X}(c); }}
void host_test_host(PPCContext *c) {{ clobber(c, 0x1000); }}
ppc_func_t *ppc_lookup_slow(uint32_t addr) {{
    switch (addr) {{ {lookup} }}
    abort();
}}
void ppc_unwound(uintptr_t below) {{}}
// No caller of the save point runs.
void ppc_save_point(PPCContext *c, jmp_buf *point, uintptr_t frame) {{ abort(); }}
void ppc_unsupported(PPCContext *c, uint32_t addr, uint32_t word) {{ abort(); }}
void ppc_bad_branch(PPCContext *c, uint32_t addr, uint32_t target) {{ abort(); }}
static void run(ppc_func_t *fn, uint32_t entry, int r3, int r7) {{
    PPCContext c;
    memset(&c, 0, sizeof c);
    for (unsigned i = 0; i < 32; i++) c.r[i] = 0x10 * i;
    c.r[1] = 0x8000;
    c.r[3] = r3;
    c.r[7] = r7;
    c.ctr = 1 + r7;
    c.lr = 0x1234;
    fn(&c);
    printf("%x %d %d:", entry, r3, r7);
    for (unsigned i = 0; i < 32; i++) printf(" %x", c.r[i]);
    for (unsigned i = 0; i < 8; i++) printf(" %x", c.cr[i]);
    printf(" %x %x\n", c.lr, c.ctr);
}}
int main(void) {{
    for (uint64_t slot = 1; slot <= 2; slot++)
        if (mmap((void *)(slot << 32), 1 << 16, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)(slot << 32))
            return 1;
    hook_slot_{hooked:08X} = hook;
    {scenarios}
    return 0;
}}
"#
                ),
            )
            .unwrap();
            let objects: Vec<_> = fs::read_dir(dir)
                .unwrap()
                .map(|file| file.unwrap().path())
                .filter(|path| path.extension().is_some_and(|e| e == "o"))
                .collect();
            done(
                std::process::Command::new("cc")
                    .args([
                        "-std=gnu2x",
                        "-w",
                        "-I",
                        concat!(env!("CARGO_MANIFEST_DIR"), "/runtime"),
                    ])
                    .arg("harness.c")
                    .args(objects)
                    .args(["-lm", "-o", "harness"]),
            );
            done(&mut std::process::Command::new(dir.join("harness")))
        };
        assert_eq!(run(true), run(false));
    }

    #[test]
    fn a_hook_leaves_later_ir_ranges_unchanged() {
        let mut rpx = Rpx::from_code(0xfff8, 0xfff8, &[0x4E80_0020; 4]);
        rpx.functions.extend([0xfffc, 0x10000, 0x10004]);
        let options = Options {
            runtime: PathBuf::from("runtime"),
            app: "app".into(),
            llvm: true,
            ..Options::default()
        };
        let generate = |hooks| {
            let module = Module {
                name: "main".into(),
                program: Program::analyze(&rpx, &BTreeSet::new()),
                import_base: 0,
                overrides: Overrides {
                    hooks,
                    ..Default::default()
                },
            };
            let scratch = crate::title::Staging::new(&std::env::temp_dir().join("ranges")).unwrap();
            write(
                &[module],
                Output::new(&scratch.path, &[]).unwrap(),
                &options,
            )
            .unwrap();
            let later = fs::read_to_string(scratch.path.join("mod_main_ir_00010000.ll")).unwrap();
            assert!(later.contains("@fn_00010004("));
            (later, scratch.path.join("mod_main_000.c").exists())
        };
        let (before, had_c) = generate(BTreeSet::new());
        let (after, has_c) = generate(BTreeSet::from([0xfff8]));
        assert!(!had_c && has_c);
        assert_eq!(before, after);
    }

    #[test]
    fn module_objects_survive_unrelated_import_changes() {
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("modules")).unwrap();
        let options = Options {
            runtime: PathBuf::from("runtime"),
            app: "app".into(),
            ..Options::default()
        };
        let mut main = Rpx::from_code(0x1000, 0x1000, &[0x4E80_0020]);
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
            let modules = [("main", main, 0), ("gx2", &lib, main.imports.len())].map(
                |(name, rpx, import_base)| Module {
                    name: name.into(),
                    program: Program::analyze(rpx, &BTreeSet::new()),
                    import_base,
                    overrides: Overrides::default(),
                },
            );
            write(&modules, Output::new(&scratch.path, &[]).unwrap(), &options).unwrap();
            let result = std::process::Command::new("make")
                .current_dir(&scratch.path)
                .args(["-j2", "app.so"])
                .output()
                .unwrap();
            assert!(
                result.status.success(),
                "{}",
                String::from_utf8_lossy(&result.stderr)
            );
            assert!(scratch.path.join("app.so.build.json").is_file());
            fs::metadata(scratch.path.join("mod_gx2_000.o"))
                .unwrap()
                .modified()
                .unwrap()
        };
        let before = build(&main);
        main.imports.push(import());
        assert_eq!(before, build(&main));
        let run_make = || {
            let result = std::process::Command::new("make")
                .current_dir(&scratch.path)
                .args(["-j2", "app"])
                .output()
                .unwrap();
            assert!(
                result.status.success(),
                "{}",
                String::from_utf8_lossy(&result.stderr)
            );
            fs::read_to_string(scratch.path.join(".rpxrecomp-files")).unwrap()
        };
        let manifest_once = run_make();
        assert_eq!(manifest_once, run_make());
        let tables = fs::read_to_string(scratch.path.join("recomp_tables.c")).unwrap();
        assert!(tables.contains("imp_mod_gx2_0(PPCContext *c) { hle_dispatch(c, 1); }"));
    }

    #[test]
    fn a_c_string_holds_any_bytes_and_stays_on_one_line() {
        // A backslash before a newline splices the lines of a C file.
        let text = "x\\\n\"\r\t??/ */ \u{1}7\u{7f}é\u{2028}";
        let literal = c_string(text);
        assert!(
            literal.bytes().all(|byte| (b' '..=b'~').contains(&byte)),
            "{literal}"
        );
        let bytes: Vec<String> = text.bytes().map(|byte| byte.to_string()).collect();
        crate::tests::run_c(&format!(
            "#include <string.h>\nstatic const unsigned char bytes[] = {{{}, 0}};\n\
             static const char text[] = {literal};\n\
             int main(void) {{ return sizeof text != sizeof bytes || memcmp(text, bytes, sizeof bytes); }}\n",
            bytes.join(",")
        ));
    }

    #[test]
    fn a_makefile_is_not_written_for_an_app_name_that_make_would_expand() {
        let rpx = Rpx::from_code(0x1000, 0x1000, &[0x4E80_0020]);
        let modules = [Module {
            name: "main".into(),
            program: Program::analyze(&rpx, &BTreeSet::new()),
            import_base: 0,
            overrides: Overrides::default(),
        }];
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("app")).unwrap();
        let options = Options {
            runtime: PathBuf::from("runtime"),
            app: "../$(shell id)".into(),
            ..Options::default()
        };
        let output = Output::new(&scratch.path, &[]).unwrap();
        assert!(write(&modules, output, &options).is_err());
        assert!(!scratch.path.join("Makefile").exists());
    }

    #[test]
    fn module_names_dedupe_case_insensitively() {
        let rpx = Rpx::from_code(0x1000, 0x1000, &[0x4E80_0020]);
        let modules = ["Main", "main"].map(|name| Module {
            name: name.into(),
            program: Program::analyze(&rpx, &BTreeSet::new()),
            import_base: 0,
            overrides: Overrides::default(),
        });
        assert_eq!(module_names(&modules), ["mod_Main", "mod_main__1"]);
    }

    #[test]
    fn sources_of_another_abi_do_not_compile() {
        let rpx = Rpx::from_code(0x1000, 0x1000, &[0x4E80_0020]);
        let modules = [Module {
            name: "main".into(),
            program: Program::analyze(&rpx, &BTreeSet::new()),
            import_base: 0,
            overrides: Overrides::default(),
        }];
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("abi")).unwrap();
        fs::write(
            scratch.path.join("recomp_funcs.h"),
            "#include \"ppc.h\"\nvoid fn_00001000(PPCContext *c);\n",
        )
        .unwrap();
        let compile = |text: &str| {
            fs::write(scratch.path.join("tables.c"), text).unwrap();
            let out = std::process::Command::new("cc")
                .current_dir(&scratch.path)
                .args(["-std=gnu2x", "-w", "-fsyntax-only", "-I"])
                .arg(concat!(env!("CARGO_MANIFEST_DIR"), "/runtime"))
                .arg("tables.c")
                .output()
                .unwrap();
            (out.status.success(), String::from_utf8(out.stderr).unwrap())
        };
        let text = tables(&modules, &BTreeSet::new(), 0);
        let (built, errors) = compile(&text);
        assert!(built, "{errors}");
        let line = format!("#define RECOMP_SOURCE_ABI {}\n", source_abi());
        assert!(text.contains(&line));
        // Sources from before version 7 name none.
        for other in ["", "#define RECOMP_SOURCE_ABI 6\n"] {
            let (built, errors) = compile(&text.replace(&line, other));
            assert!(
                !built && errors.contains("Translate the program again"),
                "{errors}"
            );
        }
    }

    #[test]
    fn hooks_export_only_emitted_guest_functions() {
        let rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x4800_0009,
                0x4E80_0020,
                0x4E80_0020,
                0x4E80_0020,
                0x4E80_0020,
                0x4E80_0020,
            ],
        );
        let overrides = Overrides {
            hooks: BTreeSet::from([0x1014, 0x100c, 0x1010, 0x2000]),
            functions: BTreeMap::from([(0x1010, "test".into())]),
            ..Overrides::default()
        };
        let modules = [Module {
            name: "main".into(),
            program: Program::analyze(&rpx, &overrides.entries()),
            import_base: 0,
            overrides,
        }];
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("hooks")).unwrap();
        let options = Options {
            runtime: PathBuf::from("runtime"),
            app: "app".into(),
            ..Options::default()
        };
        write(&modules, Output::new(&scratch.path, &[]).unwrap(), &options).unwrap();
        let read = |name| fs::read_to_string(scratch.path.join(name)).unwrap();
        assert!(
            std::process::Command::new("cc")
                .current_dir(&scratch.path)
                .args(["-std=gnu2x", "-O1", "-w", "-shared", "-fPIC", "-I"])
                .arg(concat!(env!("CARGO_MANIFEST_DIR"), "/runtime"))
                .args(["mod_main_000.c", "recomp_tables.c", "-o", "hooks.so",])
                .status()
                .unwrap()
                .success()
        );
        let code = read("mod_main_000.c");
        let header = read("recomp_funcs.h");
        assert!(!read("mod_main.h").contains("hook_slot_"));
        let tables = read("recomp_tables.c");
        assert!(code.contains("fn_00001008(c);"));
        assert!(!code.contains("hook_slot_00001008"));
        assert!(!code.contains("hook_slot_00001010"));
        assert!(code.contains("void fn_orig_0000100C(PPCContext *restrict c) {"));
        assert!(code.contains("ppc_func_t *hook_slot_0000100C = fn_orig_0000100C;"));
        assert!(
            code.contains(
                "void fn_0000100C(PPCContext *restrict c) { TAIL hook_slot_0000100C(c); }"
            )
        );
        assert!(header.contains("void fn_orig_0000100C(PPCContext *c);"));
        assert!(header.contains("extern ppc_func_t *hook_slot_0000100C;"));
        assert!(tables.contains(".hooks = recomp_hooks,"));
        assert!(tables.contains(".hook_count = 2,"));
        assert!(tables.contains(
            "{ 0x100c, fn_orig_0000100C, &hook_slot_0000100C },
  { 0x1014, fn_orig_00001014, &hook_slot_00001014 },"
        ));
    }

    #[test]
    fn tables_export_the_compiled_cpu_level() {
        let rpx = Rpx::from_code(0x1000, 0x1000, &[0x4E80_0020]);
        let modules = [Module {
            name: "main".into(),
            program: Program::analyze(&rpx, &BTreeSet::new()),
            import_base: 0,
            overrides: Overrides::default(),
        }];
        let text = tables(&modules, &BTreeSet::new(), 0);
        assert!(text.contains(".hooks = NULL,"));
        assert!(text.contains(".hook_count = 0,"));
        assert!(!text.contains("hook_slot_"));
        for arch in ["x86", "arm64"] {
            let level = format!("RECOMP_{}_LEVEL", arch.to_uppercase());
            assert!(text.contains(&format!(
                "#ifdef {level}\nRECOMP_EXPORT const unsigned recomp_{arch}_level = {level};\n#endif"
            )));
        }
    }

    #[test]
    fn function_starts_at_its_entry_when_code_precedes_it() {
        // 0x1000: blr, 0x1004 (entry): b 0x1000
        let out = emit_all(&Rpx::from_code(0x1000, 0x1004, &[0x4E80_0020, 0x4BFF_FFFC]));
        let jump = out.find("goto L_00001004;").expect("jump to the entry");
        assert!(jump < out.find("L_00001000:").unwrap());
        assert!(out.contains("L_00001004:"));
    }

    #[test]
    fn overridden_function_calls_its_host_function() {
        // 0x1000 (entry): bl 0x1008, 0x1004: blr, 0x1008: li r3, 1; blr
        let rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[0x4800_0009, 0x4E80_0020, 0x3860_0001, 0x4E80_0020],
        );
        let hosts = BTreeMap::from([(0x1008, "OSPanic".to_string())]);
        let out = emit_with_hosts(&rpx, &hosts);
        assert!(out.contains("void fn_00001008(PPCContext *restrict c) { host_OSPanic(c); }"));
        assert!(!out.contains("0x1u"));
        assert!(out.contains("c->lr = 0x1004; fn_00001008(c);"));
    }

    #[test]
    fn tail_branch_to_an_overridden_function_calls_its_host_function() {
        // 0x1000 (entry): b 0x1004, 0x1004: li r3, 1; blr
        let rpx = Rpx::from_code(0x1000, 0x1000, &[0x4800_0004, 0x3860_0001, 0x4E80_0020]);
        let hosts = BTreeMap::from([(0x1004, "OSPanic".to_string())]);
        let out = emit_with_hosts(&rpx, &hosts);
        assert!(out.contains("void fn_00001004(PPCContext *restrict c) { host_OSPanic(c); }"));
        assert!(out.contains("TAIL fn_00001004(c);"));
        assert!(!out.contains("0x1u"));
    }

    #[test]
    fn calls_and_tail_calls_use_function_names() {
        // 0x1000 (entry): bl 0x1008, 0x1004: b 0x1008, 0x1008: blr
        let out = emit_all(&Rpx::from_code(
            0x1000,
            0x1000,
            &[0x4800_0009, 0x4800_0004, 0x4E80_0020],
        ));
        assert!(out.contains("c->lr = 0x1004; fn_00001008(c);"));
        assert!(out.contains("TAIL fn_00001008(c);"));
    }

    #[test]
    fn calls_to_a_save_point_resume_after_the_call() {
        // 0x1000 (entry): bl 0x1008, 0x1004: b 0x1008, 0x1008: blr
        let out = emit_with(
            &Rpx::from_code(0x1000, 0x1000, &[0x4800_0009, 0x4800_0004, 0x4E80_0020]),
            &BTreeMap::new(),
            &BTreeSet::from([0x1008]),
            false,
        );
        let entry =
            &out[out.find("void fn_00001000").unwrap()..out.find("void fn_00001008").unwrap()];
        assert!(entry.contains("jmp_buf ppc_jb_00001000;"));
        assert!(entry.contains("PPCJumpScope ppc_scope __attribute__((cleanup(ppc_scope_end)))"));
        assert!(entry.contains(
            "c->lr = 0x1004; if (!ppc_setjmp(c, ppc_jb_00001000)) { ppc_save_point(c, &ppc_jb_00001000, ppc_scope.frame); fn_00001008(c); }"
        ));
        assert!(entry.contains("return fn_00001008(c);") && !entry.contains("TAIL"));
        let callee = &out[out.find("void fn_00001008").unwrap()..];
        assert!(!callee.contains("ppc_jb"));
    }

    #[test]
    fn each_call_to_a_save_point_has_its_own_jump_buffer() {
        // 0x1000 (entry): bl 0x100C; 0x1004: bl 0x100C; 0x1008: b 0x100C; 0x100C: blr
        let out = emit_with(
            &Rpx::from_code(
                0x1000,
                0x1000,
                &[0x4800_000D, 0x4800_0009, 0x4800_0004, 0x4E80_0020],
            ),
            &BTreeMap::new(),
            &BTreeSet::from([0x100C]),
            false,
        );
        let entry =
            &out[out.find("void fn_00001000").unwrap()..out.find("void fn_0000100C").unwrap()];
        for site in ["00001000", "00001004"] {
            assert!(
                entry.contains(&format!("jmp_buf ppc_jb_{site};")),
                "{entry}"
            );
            assert!(entry.contains(&format!(
                "if (!ppc_setjmp(c, ppc_jb_{site})) {{ ppc_save_point(c, &ppc_jb_{site}, ppc_scope.frame);"
            )));
        }
        assert!(!entry.contains("ppc_jb)") && !entry.contains("ppc_jb;"));
    }

    #[test]
    fn loop_registers_are_stored_before_calls_and_loaded_after() {
        // 0x1000 (entry): li r3, 1; 0x1004: bl 0x1014; addi r3, r3, 1; bdnz 0x1004; blr
        // 0x1014: blr
        let out = emit_all(&Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x3860_0001,
                0x4800_0011,
                0x3863_0001,
                0x4200_FFF8,
                0x4E80_0020,
                0x4E80_0020,
            ],
        ));
        assert!(out.contains("uint32_t r3 = c->r[3];"));
        assert!(out.contains(
            "c->lr = 0x1008; { c->r[3] = r3; c->ctr = ctr; } fn_00001014(c); { r3 = c->r[3]; ctr = c->ctr; }"
        ));
        assert!(out.contains("r3 = r3 + 0x1u;"));
        assert!(out.contains("if (--ctr != 0) { ppc_barrier(); goto L_00001004; }"));
        assert!(out.contains("{ c->r[3] = r3; c->ctr = ctr; } return;"));
        assert!(!out.contains("@"));
    }

    #[test]
    fn back_edges_test_for_interrupts_with_every_register_in_the_context() {
        // 0x1000 (entry): li r3, 1; 0x1004: addi r3, r3, 1; bdnz 0x1004; blr
        let rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[0x3860_0001, 0x3863_0001, 0x4200_FFFC, 0x4E80_0020],
        );
        let out = emit_with(&rpx, &BTreeMap::new(), &BTreeSet::new(), true);
        assert!(out.contains(
            "if (--ctr != 0) { ppc_barrier(); if (ppc_attention(c)) { { c->r[3] = r3; c->ctr = ctr; } ppc_interrupt(c, 0x1008); { r3 = c->r[3]; ctr = c->ctr; } } goto L_00001004; }"
        ));
        assert!(!emit_all(&rpx).contains("ppc_attention"));
    }

    #[test]
    fn imported_tail_transfers_poll_for_interrupts() {
        let mut rpx = Rpx::from_code(0x1000, 0x1000, &[0x4800_0010]);
        rpx.import_branches.insert(0x1000, 0);
        let out = emit_with(&rpx, &BTreeMap::new(), &BTreeSet::new(), true);
        assert!(out.find("ppc_attention(c)").unwrap() < out.find("TAIL imp_0(c)").unwrap());
        assert!(!emit_all(&rpx).contains("ppc_attention"));
    }

    #[test]
    fn a_busy_reservation_poll_can_wait_and_still_take_interrupts() {
        // lwarx r3,0,r4, cmpwi r3,0, bne back, stwcx. r5,0,r4, bne back, blr
        let rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x7C60_2028,
                0x2C03_0000,
                0x4082_FFF8,
                0x7CA0_212D,
                0x4082_FFF0,
                0x4E80_0020,
            ],
        );
        let out = emit_with(&rpx, &BTreeMap::new(), &BTreeSet::new(), true);
        assert_eq!(out.matches("ppc_spin_wait(").count(), 1, "{out}");
        assert!(!emit_all(&rpx).contains("ppc_spin_wait("));
        crate::tests::run_c(&format!(
            r#"
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>
static uint32_t mem[16];
#define PPC_MEM_BASE ((uintptr_t)mem)
#define sched_yield wait_for_release
#include "ppc.h"
uint32_t ppc_reserve_versions[PPC_RESERVE_SLOTS];
static unsigned interrupts, waits;
void ppc_interrupt(PPCContext *c, uint32_t pc) {{
    if (pc != 0x1008 || c->r[3] != 7 || c->cr[0] != 4) abort();
    c->attention = 0;
    ++interrupts;
}}
int wait_for_release(void) {{
    if (++waits == 2) st32(16, 0);
    return 0;
}}
#ifndef __linux__
#define ppc_spin_wait() wait_for_release()
#endif
{out}
int main(void) {{
    PPCContext c = {{ .attention = 1 }};
    c.r[4] = 16;
    c.r[5] = 9;
    st32(16, 7);
    alarm(2);
    fn_00001000(&c);
    return interrupts != 1 || waits != 2 || c.r[3] != 0 || c.cr[0] != 2 || ld32(16) != 9;
}}
"#
        ));
    }

    #[test]
    fn only_short_loops_testing_the_reserved_word_for_zero_wait() {
        let waits = |load, cmp, branch| {
            // The first two instructions form the address before the reservation load.
            let rpx = Rpx::from_code(
                0x1000,
                0x1000,
                &[0x3C80_0001, 0x3884_0004, load, cmp, branch, 0x4E80_0020],
            );
            emit_with(&rpx, &BTreeMap::new(), &BTreeSet::new(), true).contains("ppc_spin_wait(")
        };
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
        let waits = |words: &[u32]| {
            let rpx = Rpx::from_code(0x1000, 0x1000, words);
            emit_with(&rpx, &BTreeMap::new(), &BTreeSet::new(), true).contains("ppc_spin_wait(")
        };
        // stw r6,0(r7) before lwarx is observable on every iteration.
        assert!(!waits(&[
            0x90C7_0000,
            0x7C60_2028,
            0x2C03_0000,
            0x4082_FFF4,
            0x4E80_0020,
        ]));
        // A branch into the comparison can bypass the load.
        assert!(!waits(&[
            0x4182_0008,
            0x7C60_2028,
            0x2C03_0000,
            0x4082_FFF8,
            0x4E80_0020,
        ]));
        // Loading over either address register can advance to another word.
        for load in [0x7C60_1828, 0x7C63_2028] {
            assert!(!waits(&[load, 0x2C03_0000, 0x4082_FFF8, 0x4E80_0020]));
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
        let out = emit_with(&rpx, &BTreeMap::new(), &BTreeSet::new(), true);
        assert_eq!(out.matches("ppc_attention(c)").count(), 1, "{out}");
        assert!(!emit_all(&rpx).contains("ppc_attention"));
        crate::tests::run_c(&format!(
            r#"
#include <stdlib.h>
#include <unistd.h>
#define PPC_MEM_BASE 0ull
#include "ppc.h"
void fn_00001008(PPCContext *);
void fn_0000100C(PPCContext *);
void ppc_interrupt(PPCContext *c, uint32_t pc) {{
    exit(pc != 0x100c || c->lr != 0x1004 || c->ctr != 1 || c->r[3] != 1);
}}
{out}
int main(void) {{
    PPCContext c = {{ .ctr = 2, .attention = 1 }};
    alarm(2);
    fn_00001000(&c);
    return 1;
}}
"#
        ));
    }

    #[test]
    fn switches_through_a_table_of_offsets_go_to_their_cases() {
        // 0x1000 (entry): lis r10, 0x1000; stw r10, 8(r1); cmplwi r3, 2; bgt 0x1028 or bgtlr
        // 0x1010: lwz r10, 8(r1); slwi r9, r3, 2; lwzx r9, r10, r9; add r9, r9, r10; mtctr r9; bctr
        // 0x1028: blr; 0x102C: li r3, 5; blr; 0x1034: li r3, 6; blr
        // 0x10000000: offsets of 0x1034, 0x102C and 0x1034 from the table
        for guard in [0x4181_001C, 0x4D81_0020] {
            let mut rpx = Rpx::from_code(
                0x1000,
                0x1000,
                &[
                    0x3D40_1000,
                    0x9141_0008,
                    0x2803_0002,
                    guard,
                    0x8141_0008,
                    0x5469_103A,
                    0x7D2A_482E,
                    0x7D29_5214,
                    0x7D29_03A6,
                    ppc::BCTR,
                    0x4E80_0020,
                    0x3860_0005,
                    0x4E80_0020,
                    0x3860_0006,
                    0x4E80_0020,
                ],
            );
            rpx.add_data(0x1000_0000, &[0xF000_1034, 0xF000_102C, 0xF000_1034]);
            let out = emit_all(&rpx);
            assert!(out.contains(
                "switch (c->ctr) { case 0x102c: goto L_0000102C; case 0x1034: goto L_00001034; default:"
            ));
        }
    }

    #[test]
    fn a_guard_on_the_less_than_bit_gives_one_case_per_immediate() {
        // The offset table of the test above, with cmplwi r3, 4; bge 0x1028, and a fifth word that
        // is not an offset to code.
        let mut rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x3D40_1000,
                0x9141_0008,
                0x2803_0004,
                0x4080_001C,
                0x8141_0008,
                0x5469_103A,
                0x7D2A_482E,
                0x7D29_5214,
                0x7D29_03A6,
                ppc::BCTR,
                0x4E80_0020,
                0x3860_0005,
                0x4E80_0020,
                0x3860_0006,
                0x4E80_0020,
            ],
        );
        rpx.add_data(
            0x1000_0000,
            &[0xF000_1034, 0xF000_102C, 0xF000_1034, 0xF000_102C, 0],
        );
        let out = emit_all(&rpx);
        assert!(out.contains(
            "switch (c->ctr) { case 0x102c: goto L_0000102C; case 0x1034: goto L_00001034; default:"
        ));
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
                0x4E80_0020,
            ],
        );
        rpx.code_pointers.push(0x1020);
        let out = emit_all(&rpx);
        assert!(out.contains("case 0x102c:"), "{out}");
        assert!(!out.contains("case 0x1030:"), "{out}");
    }

    #[test]
    fn registers_outside_loops_stay_in_the_context() {
        // 0x1000 (entry): li r3, 1; addi r3, r3, 1; blr
        let out = emit_all(&Rpx::from_code(
            0x1000,
            0x1000,
            &[0x3860_0001, 0x3863_0001, 0x4E80_0020],
        ));
        assert!(out.contains("c->r[3] = c->r[3] + 0x1u;"));
        assert!(out.contains("/* 00001008 */ return;"));
    }

    #[test]
    fn locals_skip_members_and_other_names() {
        let (used, written) =
            locals_in("c->ctr = ctr; f64_bits(f31); ps0 = cr7; addc_(&ca, r32, r0 == 1); --ctr");
        let names = |set| Local::all(set).map(Local::name).collect::<Vec<_>>();
        assert_eq!(names(used), ["r0", "f31", "ps0", "cr7", "ctr", "ca"]);
        assert_eq!(names(written), ["ps0", "ctr", "ca"]);
    }

    #[test]
    fn only_changed_registers_are_stored() {
        // 0x1000 (entry): bl 0x1014; mr r3, r31; bl 0x1014; bdnz 0x1000; blr; 0x1014: blr
        let out = emit_all(&Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x4800_0015,
                0x7FE3_FB78,
                0x4800_000D,
                0x4200_FFF4,
                0x4E80_0020,
                0x4E80_0020,
            ],
        ));
        assert!(out.contains(
            "/* 00001000 */ c->lr = 0x1004; { c->ctr = ctr; } fn_00001014(c); { r3 = c->r[3]; r31 = c->r[31]; ctr = c->ctr; }"
        ));
        assert!(out.contains("/* 00001008 */ c->lr = 0x100c; { c->r[3] = r3; } fn_00001014(c);"));
        assert!(out.contains("/* 00001010 */ { c->ctr = ctr; } return;"));
    }

    #[test]
    fn conditional_calls_set_lr_whether_or_not_they_call() {
        // 0x1000 (entry): beql 0x1010; bnectrl; bnelrl; blr; 0x1010: blr
        let out = emit_all(&Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x4182_0011,
                0x4C82_0421,
                0x4C82_0021,
                0x4E80_0020,
                0x4E80_0020,
            ],
        ));
        assert!(out.contains("c->lr = 0x1004; if ((c->cr[0] & 2)) { fn_00001010(c);  }"));
        assert!(out.contains("c->lr = 0x1008; if (!(c->cr[0] & 2)) { ppc_lookup(c->ctr)(c);  }"));
        assert!(out.contains(
            "{ uint32_t target = c->lr; c->lr = 0x100c; if (!(c->cr[0] & 2)) { ppc_lookup(target)(c);  } }"
        ));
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
        let epilogue = [0x3821_0010, 0x8001_0004, 0x7C08_03A6, 0x4E80_0020];
        let mut words = Vec::new();
        words.extend(prologue);
        words.extend([0x3860_0100, 0x4800_0031, 0x2C03_0000, 0x4082_0010]);
        words.extend([0x3860_0100, 0x4800_0035, 0x3860_0063]);
        words.extend(epilogue);
        words.extend([0x6000_0000, 0x6000_0000]);
        words.extend([
            0x7C08_02A6,
            0x9003_0000,
            0x9023_0004,
            0x3860_0000,
            0x4E80_0020,
        ]);
        words.extend(prologue);
        words.extend([0x3880_0007, 0x4800_001D, 0x3860_0037]);
        words.extend(epilogue);
        words.push(0x6000_0000);
        words.extend([
            0x8003_0000,
            0x7C08_03A6,
            0x8023_0004,
            0x7C83_2378,
            0x4E80_0020,
        ]);
        Rpx::from_code(0x1000, 0x1000, &words)
    }

    #[test]
    fn guest_setjmp_and_longjmp_are_found() {
        let rpx = setjmp_program();
        let program = Program::analyze(&rpx, &BTreeSet::new());
        let jumps = GuestJumps::find(&program);
        assert_eq!(jumps.setjmps, BTreeSet::from([0x1040]));
        assert_eq!(jumps.longjmps, BTreeSet::from([0x1080]));
        let out = emit_all(&rpx);
        assert!(out.contains("jmp_buf ppc_jb_00001010;"));
        assert!(out.contains("PPCJumpScope ppc_scope __attribute__((cleanup(ppc_scope_end)))"));
        assert!(out.contains(
            "c->lr = 0x1014; if (!ppc_setjmp(c, ppc_jb_00001010)) { ppc_guest_setjmp(c, &ppc_jb_00001010, __builtin_frame_address(0)); fn_00001040(c); }"
        ));
        let longjmp = &out[out.find("void fn_00001080").unwrap()..];
        assert!(longjmp.contains("const uint32_t ppc_entry_lr = c->lr, ppc_entry_r1 = c->r[1];"));
        assert!(longjmp.contains("ppc_guest_return(c, ppc_entry_lr, ppc_entry_r1); return;"));
    }

    #[test]
    fn guest_longjmp_resumes_after_its_setjmp() {
        run_setjmp_program(&setjmp_program(), RUN_TWICE);
    }

    /// The longjmp's final blr is a function of its own, as when another call targets it, or the
    /// end of a chain of tail transfers.
    #[test]
    fn guest_longjmp_resumes_through_tail_transfers() {
        for (entries, next) in [(&[0x1090][..], 0x1090), (&[0x108C, 0x1090], 0x108C)] {
            let mut rpx = setjmp_program();
            rpx.functions.extend(entries);
            let out = emit_all(&rpx);
            let longjmp = &out[out.find("void fn_00001080").unwrap()..];
            assert!(longjmp.contains(&format!(
                "fn_{next:08X}(c); ppc_guest_return(c, ppc_entry_lr, ppc_entry_r1); return;"
            )));
            run_setjmp_program(&rpx, RUN_TWICE);
        }
    }

    /// Runs the program of `setjmp_program` twice, so the second setjmp replaces the first one's
    /// record.
    const RUN_TWICE: &str = "int main(void) {\n  PPCContext ctx = {0}, *c = &ctx;\n  for (int n = 0; n < 2; n++) {\n\
         c->r[1] = 0x800; c->lr = 0xABC0;\n  fn_00001000(c);\n\
         if (c->r[3] != 7 || c->r[1] != 0x800 || c->lr != 0xABC0 || ppc_thread_records.count) return 1;\n\
         }\n  return 0;\n}\n";

    fn run_setjmp_program(rpx: &Rpx, main: &str) {
        let program = Program::analyze(rpx, &BTreeSet::new());
        let mut source = String::from(
            "#include <stdint.h>\nstatic uint8_t g_mem[0x1000];\n#define PPC_MEM_BASE ((uintptr_t)g_mem)\n\
             #define PPC_BUNDLE_STATE 1\n#include \"ppc.h\"\n\
             ppc_func_t **ppc_code_table;\nuint32_t ppc_code_base, ppc_code_size;\n\
             void ppc_unwound(uintptr_t below) {}\n",
        );
        for function in &program.functions {
            writeln!(source, "void fn_{:08X}(PPCContext *c);", function.entry).unwrap();
        }
        source.push_str(&emit_all(rpx));
        source.push_str(main);
        crate::tests::run_c(&source);
    }

    /// Functions 0x40 apart, from 0x1000: `returner` calls setjmp(0x100) and returns, setjmp,
    /// longjmp, `outer` calls `inner`, and `inner` calls longjmp(0x100) with that stale buffer.
    fn stale_setjmp_program() -> Rpx {
        // mflr r0; stwu r1,-16(r1); stw r0,20(r1) ... lwz r0,20(r1); mtlr r0; addi r1,r1,16; blr
        let framed = |at: u32, target: u32, r3: Option<u32>| {
            let mut code = vec![0x7C08_02A6, 0x9421_FFF0, 0x9001_0014];
            code.extend(r3.map(|value| 0x3860_0000 | value));
            let from = at + 4 * code.len() as u32;
            code.push(0x4800_0001 | (target.wrapping_sub(from) & 0x03FF_FFFC));
            code.extend([0x8001_0014, 0x7C08_03A6, 0x3821_0010, 0x4E80_0020]);
            code
        };
        let functions = [
            framed(0x1000, 0x1040, Some(0x100)),
            vec![
                0x7C08_02A6,
                0x9003_0000,
                0x9023_0004,
                0x3860_0000,
                0x4E80_0020,
            ],
            vec![
                0x8003_0000,
                0x7C08_03A6,
                0x8023_0004,
                0x3860_0001,
                0x4E80_0020,
            ],
            framed(0x10C0, 0x1100, None),
            framed(0x1100, 0x1080, Some(0x100)),
        ];
        let mut words = vec![0x6000_0000; 0x10 * functions.len()];
        for (n, code) in functions.iter().enumerate() {
            words[0x10 * n..][..code.len()].copy_from_slice(code);
        }
        let mut rpx = Rpx::from_code(0x1000, 0x1000, &words);
        rpx.code_pointers.extend([0x1040, 0x1080, 0x10C0, 0x1100]);
        rpx
    }

    #[test]
    fn a_longjmp_cannot_resume_a_setjmp_function_that_returned() {
        run_setjmp_program(
            &stale_setjmp_program(),
            "int main(void) {\n  PPCContext ctx = {0}, *c = &ctx;\n  c->r[1] = 0x800; c->lr = 0xABC0;\n\
             fn_00001000(c);\n  if (ppc_thread_records.count) return 1;\n  c->lr = 0xABC4;\n\
             fn_000010C0(c);\n  return 0;\n}\n",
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
                0x4E80_0020,
                0x7C88_02A6,
                0x3860_0005,
                0x3D80_0000,
                load,
                0x7D88_03A6,
                0x4E80_0020,
                0x7C88_03A6,
                0x3860_002A,
                0x4E80_0020,
            ],
        );
        rpx.code_pointers.push(0x1028);
        rpx
    }

    #[test]
    fn a_blr_to_a_constant_function_address_runs_that_function() {
        // addi r12,r12,0x1028 and ori r12,r12,0x1028
        for load in [0x398C_1028, 0x618C_1028] {
            let out = emit_all(&lr_branch_program(load));
            let inner =
                &out[out.find("void fn_00001010").unwrap()..out.find("void fn_00001028").unwrap()];
            assert!(
                inner.contains("/* 00001024 */ TAIL fn_00001028(c);"),
                "{inner}"
            );
            crate::tests::run_c(&format!(
                "#define PPC_MEM_BASE 0ull\n#include \"ppc.h\"\nvoid fn_00001010(PPCContext *);\n\
                 void fn_00001028(PPCContext *);\n{out}\
                 int main(void) {{\n  PPCContext c = {{ .lr = 0xABC0 }};\n  fn_00001000(&c);\n\
                 return c.r[3] != 42 || c.lr != 0xABC0;\n}}\n"
            ));
        }
        // 0x1024: beqlr
        let mut rpx = lr_branch_program(0x398C_1028);
        rpx.sections[0].data[0x24..0x28].copy_from_slice(&0x4D82_0020u32.to_be_bytes());
        let out = emit_all(&rpx);
        assert!(out.contains("/* 00001024 */ if ((c->cr[0] & 2)) { TAIL fn_00001028(c); }"));
    }

    #[test]
    fn a_blr_returns_unless_lr_is_a_constant_function_address() {
        let returns = |rpx: &Rpx| {
            let out = emit_all(rpx);
            let inner =
                &out[out.find("void fn_00001010").unwrap()..out.find("void fn_00001028").unwrap()];
            inner.contains("/* 00001024 */ return;")
        };
        // add r12,r12,r3: not a constant.
        assert!(returns(&lr_branch_program(0x7D8C_1A14)));
        // addi r12,r12,0x1030: inside the target function, not an entry.
        assert!(returns(&lr_branch_program(0x398C_1030)));
        let patched = |at: usize, words: &[u32]| {
            let mut rpx = lr_branch_program(0x398C_1028);
            let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_be_bytes()).collect();
            rpx.sections[0].data[at..at + bytes.len()].copy_from_slice(&bytes);
            rpx
        };
        // 0x1014: beq 0x1020, so the mtlr can be reached with another r12.
        assert!(returns(&patched(0x14, &[0x4182_000C])));
        // 0x1014: lis r12,0; addi r12,r12,0x1028; mtlr r12; bl 0x1028; blr. The call sets LR.
        assert!(returns(&patched(
            0x14,
            &[0x3D80_0000, 0x398C_1028, 0x7D88_03A6, 0x4800_0009]
        )));
    }

    #[test]
    fn slots_have_their_own_guest_space() {
        assert_eq!(Slot::parse("root").map(Slot::mem_base), Some(0x1_0000_0000));
        assert_eq!(
            Slot::parse("master").map(Slot::mem_base),
            Some(0x2_0000_0000)
        );
        assert_eq!(
            Slot::parse("overlay").map(Slot::mem_base),
            Some(0x5_0000_0000)
        );
        assert_eq!(Slot::parse("game"), None);
    }
}
