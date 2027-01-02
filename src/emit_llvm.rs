//! Lowers PowerPC functions to textual LLVM IR, which is the same for every target (@arm64 in llvm_helpers.ll).
mod calls;
mod context;
mod extra;
mod float;
mod flow;
mod integer;
mod memory;
mod output;
#[cfg(test)]
mod tests;

pub use output::{Body, Chunk, DirectEntries};

use crate::analysis::{Function, Program};
use crate::ir::{Binary, Op, Operand};
use crate::ppc::{self, Flow, Insn};
use context::{Boundary, Effects, FP_ARGUMENTS, Narrow, SyncPoint, load, slot, ty};
use float::{
    FpValue, Singles, lanes, live_at_labels, offsets, replaced_lanes, singles_at_labels,
    wanted_lanes,
};
use flow::{Access, Step};
use integer::mnemonic;
use std::cell::RefCell;
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::fmt::Write;

pub fn header(gather: bool) -> String {
    let mut ir = String::from(include_str!("llvm_helpers.ll"));
    ir.push_str(if gather {
        include_str!("llvm_gather.ll")
    } else {
        concat!(
            "define internal i1 @try_gather(i32, i64, i32) alwaysinline { ret i1 false }\n",
            "define internal i32 @gather_status(ptr) alwaysinline { ret i32 0 }\n"
        )
    });
    for op in ["fadd", "fsub", "fmul", "fdiv"] {
        ir.push_str(&include_str!("llvm_arithmetic.ll").replace("OP", op));
    }
    // Stores that miss the fast path. One helper per width and address kind keeps the call
    // sites small. Stack addresses are never remapped, but can target the gather pipe.
    for width in [8, 16, 32, 64] {
        let wide = if width == 64 { "bitcast" } else { "zext" };
        for (kind, mapped) in [("cold", false), ("stack", true)] {
            write!(
                ir,
                r#"
define internal preserve_allcc void @{kind}_store{width}(ptr noalias %c, i32 %ea, i{width} %v) cold noinline "target-features"="-vzeroupper" {{
  %mem = load ptr, ptr @ir_mem_base
  %w = {wide} i{width} %v to i64
  call void @ir_store(ptr %c, ptr %mem, i32 %ea, i64 %w, i32 {width}, i1 {mapped})
  ret void
}}
"#
            )
            .unwrap();
        }
    }
    ir
}

#[derive(Default)]
struct Builder {
    pending_fp: BTreeMap<u32, FpValue>,
    /// Doubles of this block as singles, and whether that changed them, by their lanes.
    narrowed: BTreeMap<[u32; 2], (String, String)>,
    replaced: u64,
    singles: Singles,
    /// Lanes whose slot lacks the double of their single.
    stale: u64,
    entry_singles: BTreeMap<u32, Singles>,
    /// The FP lanes whose value matters at each label.
    entry_live: BTreeMap<u32, u64>,
    /// Lanes that ever hold a single, each in a local of its own.
    float_slots: u64,
    /// Lanes that ever have their single, and whether the double has to stand in for it, in locals: %n and %x.
    carried_slots: u64,
    guards: BTreeMap<u32, String>,
    cold_stores: bool,
    /// The code here rarely runs.
    cold: bool,
    /// See Module::special_memory.
    checked: bool,
    code: String,
    next: u32,
    refs: BTreeSet<String>,
    /// Host functions, which are not in the bundle.
    hosts: BTreeSet<String>,
    regs: BTreeMap<u32, bool>,
    reads: BTreeMap<u32, usize>,
    events: Vec<SyncPoint>,
    effects: Effects,
    defined: u128,
    past_entry_block: bool,
    tail: bool,
    fp: bool,
    pairs: bool,
    steps: Vec<Step>,
    /// Allocations of the entry block.
    prelude: String,
    /// The frame holds jump buffers, so tail calls are plain calls and each exit drops its records.
    scope: bool,
    /// LR and r1 on entry to a function that may longjmp.
    longjmp: Option<(String, String)>,
    bad_branches: usize,
    unsupported: Vec<u32>,
}

impl Builder {
    fn reset_block_facts(&mut self) {
        self.pending_fp.clear();
        self.narrowed.clear();
        self.guards.clear();
    }
    /// Starts a block that more than one branch can lead to.
    fn enter(&mut self, pc: u32) {
        self.singles = self.entry_singles.get(&pc).copied().unwrap_or_default();
        self.stale = self.singles.lanes();
    }
    /// What is known of the FP lanes where a path splits off, for `resume_fp` on the other one.
    fn fp_state(&self) -> (Singles, u64) {
        (self.singles, self.stale)
    }
    fn resume_fp(&mut self, (singles, stale): (Singles, u64)) {
        self.reset_block_facts();
        (self.singles, self.stale) = (singles, stale);
    }
    fn sync(&mut self, reload: bool) {
        self.boundary(reload, Boundary::Full);
    }
    fn boundary(&mut self, reload: bool, boundary: Boundary) {
        self.boundary_with(reload, boundary, BTreeMap::new());
    }
    fn boundary_with(
        &mut self,
        reload: bool,
        boundary: Boundary,
        singles: BTreeMap<u32, Option<Narrow>>,
    ) {
        // The registers that a helper transfers are integers.
        if !matches!(boundary, Boundary::Helper(_)) {
            self.flush(!0);
            self.singles = Singles::default();
        }
        self.reset_block_facts();
        if let Boundary::Helper(e) = boundary {
            self.effects.inputs |= e.inputs & !self.defined;
            self.effects.clobbers |= e.clobbers;
            if !self.past_entry_block {
                self.defined |= e.clobbers;
            }
        }
        self.access(Access::Event(self.events.len()));
        self.events.push(SyncPoint {
            at: self.code.len(),
            reload,
            boundary,
            singles,
        });
    }
    fn access(&mut self, access: Access) {
        if let Some(step) = self.steps.last_mut() {
            step.accesses.push(access);
        }
    }
    /// A path of this instruction joins that skipped its synchronization points.
    fn join(&mut self) {
        self.access(Access::Join);
    }
    fn promoted(&self) -> BTreeSet<u32> {
        // Large register files create long live ranges through every exceptional
        // edge. Leave overflow slots in the context and let GVN reuse local loads.
        let in_loops = self.loop_slots();
        let mut promoted: BTreeSet<u32> = self
            .regs
            .keys()
            .copied()
            .filter(|&off| in_loops & slot(off) != 0)
            .collect();
        // Two lanes share one host register, and without calls only the cold
        // interrupt edges save them.
        let calls = self.events.iter().any(|point| {
            !matches!(
                point.boundary,
                Boundary::Entry | Boundary::Return | Boundary::Poll { .. }
            )
        });
        let keep_fp = self.pairs && !calls;
        let large_fp = self.regs.keys().filter(|&&off| ty(off) == "double").count() > 8;
        for float in [false, true] {
            let mut group: Vec<_> = self
                .regs
                .keys()
                .copied()
                .filter(|&off| (ty(off) == "double") == float)
                .collect();
            if group.len() > 8 && !(float && keep_fp) {
                group.sort_by_key(|off| {
                    std::cmp::Reverse(self.reads.get(off).copied().unwrap_or_default())
                });
                // Even one function-wide FP live range can spill at every
                // helper edge. Block-local FP forwarding still applies.
                group.truncate(if large_fp { 0 } else { 4 });
            }
            promoted.extend(group);
        }
        promoted
    }
    fn read(&mut self, offset: u32, t: &str) -> String {
        if t == "double" && (self.pending_fp.contains_key(&offset) || self.singles.holds(offset)) {
            return self.read_double(offset);
        }
        assert_eq!(ty(offset), t);
        self.effects.inputs |= slot(offset) & !self.defined;
        *self.reads.entry(offset).or_default() += 1;
        self.access(Access::Read(slot(offset)));
        self.regs.entry(offset).or_default();
        let v = self.value(load(offset, 'r'));
        // Repeat the fact for a value that arrives in a register instead.
        if matches!(offset, 708..=710) {
            return self.value(format!("and i8 {v}, 1"));
        }
        v
    }
    fn write(&mut self, offset: u32, t: &str, v: &str) {
        if t == "double" {
            self.write_fp(offset, FpValue::Double(v.into()));
        } else {
            self.write_slot(offset, t, v);
        }
    }
    fn write_slot(&mut self, offset: u32, t: &str, v: &str) {
        assert_eq!(ty(offset), t);
        if offset < 128 {
            self.guards.remove(&(offset / 4));
        }
        self.written(offset);
        writeln!(self.code, "  store {t} {v}, ptr %r{offset}").unwrap();
    }
    fn written(&mut self, offset: u32) {
        self.regs.insert(offset, true);
        self.access(Access::Write(slot(offset)));
        self.effects.clobbers |= slot(offset);
        if !self.past_entry_block {
            self.defined |= slot(offset);
        }
    }
    fn value(&mut self, expr: String) -> String {
        self.next += 1;
        let v = format!("%v{}", self.next);
        writeln!(self.code, "  {v} = {expr}").unwrap();
        v
    }
    fn ptr(&mut self, offset: u32) -> String {
        self.value(format!("getelementptr i8, ptr %c, i64 {offset}"))
    }
    fn arg(&mut self, v: Operand) -> String {
        match v {
            Operand::Reg(n) => self.read(n * 4, "i32"),
            Operand::Imm(n) => n.to_string(),
        }
    }
}

/// What lowering needs to know about the functions of a module besides their code.
pub struct Module<'a> {
    pub program: &'a Program<'a>,
    /// Test for a pending interrupt on each backward branch.
    pub polls: bool,
    /// Keep the address of the running instruction in the context.
    pub trace_pc: bool,
    pub import_prefix: &'a str,
    /// Test each address for the gather pipe and the per-core words, which are not plain memory. In
    /// other code, an access to them faults.
    pub special_memory: bool,
    /// Functions that call a host function instead of their own code.
    pub host_functions: &'a BTreeMap<u32, String>,
    pub hooks: &'a BTreeSet<u32>,
    pub save_points: &'a BTreeSet<u32>,
    pub setjmps: &'a BTreeSet<u32>,
    pub longjmps: &'a BTreeSet<u32>,
}
impl Module<'_> {
    /// The runtime function that records the jump buffer of a call to `target`.
    fn jump_record(&self, target: u32) -> Option<&'static str> {
        if self.save_points.contains(&target) {
            Some("ppc_save_point")
        } else if self.setjmps.contains(&target) {
            Some("ppc_guest_setjmp")
        } else {
            None
        }
    }
    /// GCC's __builtin_eh_return adjusts the restored stack by r10, right before it returns.
    fn is_eh_return(&self, f: &Function, pc: u32) -> bool {
        !self.program.rpx.landing_pads.is_empty()
            && f.body.contains(&pc.wrapping_sub(4))
            && self.program.word(pc.wrapping_sub(4)) == Some(0x7c21_5214)
    }
}

/// The instruction without its record bit, and whether that bit copies FPSCR's summary to CR1.
fn split_fp_record(i: Insn) -> (Insn, bool) {
    let records = match i.op() {
        59 | 63 => i.rc(),
        // The bit is reserved in the compares, indexed loads and stores and dcbz_l.
        4 => {
            i.rc()
                && !matches!(i.xo(), 0 | 32 | 64 | 96 | 1014)
                && !matches!(i.xo() & 63, 6 | 7 | 38 | 39)
        }
        _ => false,
    };
    (if records { Insn(i.0 & !1) } else { i }, records)
}

/// Whether an instruction that does not branch has a translation. The program ends at any other.
pub fn supports(word: u32) -> bool {
    let (i, _) = split_fp_record(Insn(word));
    Op::decode(i.0, 0) != Op::Unknown || extra_lowers(i)
}

fn extra_lowers(i: Insn) -> bool {
    // The answer takes lowering the instruction, and programs repeat their words.
    thread_local!(static ANSWERS: RefCell<HashMap<u32, bool>> = Default::default());
    ANSWERS.with_borrow_mut(|answers| {
        let lowers = || Builder::default().extra(0, i).is_some();
        *answers.entry(i.0).or_insert_with(lowers)
    })
}

/// Lowers a function. A function that calls a setjmp or a save point keeps the jump buffers in its
/// frame, and one that may longjmp checks where it returns to: neither can make a tail call.
/// See "Guest setjmp and longjmp" in docs/internals.md.
pub fn lower(module: &Module<'_>, f: &Function) -> Body {
    let (program, polls, prefix) = (module.program, module.polls, module.import_prefix);
    let entry = f.entry;
    let mut b = Builder::default();
    if let Some(host) = module.host_functions.get(&entry) {
        writeln!(
            b.code,
            "  musttail call void @host_{host}(ptr %c)\n  ret void"
        )
        .unwrap();
        b.hosts.insert(format!("host_{host}"));
        b.tail = true;
        b.effects = Effects::ALL;
        return Body {
            entry,
            builder: b,
            promoted: BTreeSet::new(),
            small: false,
            hooked: false,
        };
    }
    assert!(
        f.body.contains(&entry),
        "{entry:08X} is outside its function"
    );
    b.cold_stores =
        !prefix.eq_ignore_ascii_case("mod_gx2_") && !prefix.eq_ignore_ascii_case("gx2_");
    b.checked = module.special_memory;
    b.scope = f.body.iter().any(|&pc| {
        !program.rpx.import_branches.contains_key(&pc)
            && matches!(ppc::flow(program.word(pc).unwrap(), pc),
                Flow::Call(t) | Flow::CondCall(t) if t != pc + 4 && module.jump_record(t).is_some())
    });
    let wanted = wanted_lanes(program, f);
    b.carried_slots = wanted[&entry] & lanes(FP_ARGUMENTS);
    let arguments = offsets(b.carried_slots).map(|off| (off, None)).collect();
    b.boundary_with(true, Boundary::Entry, arguments);
    if module.longjmps.contains(&entry) {
        b.longjmp = Some((b.read(640, "i32"), b.read(4, "i32")));
    }
    writeln!(b.code, "  br label %L{entry}").unwrap();
    let replaced = replaced_lanes(program, f);
    b.entry_singles = singles_at_labels(program, f, &wanted);
    b.entry_live = live_at_labels(program, f);
    let mut fall = None;
    // Whether an lwarx led straight here through instructions that only use registers.
    let mut reserved = false;
    for &pc in &f.body {
        let (i, records) = split_fp_record(Insn(program.word(pc).unwrap()));
        b.replaced = replaced.get(&pc).copied().unwrap_or_default();
        let op = Op::decode(i.0, pc);
        b.fp |= matches!(i.op(), 4 | 48..=63) || matches!(op, Op::Memory { float: true, .. });
        let next = pc + 4;
        let label = pc == entry || f.labels.contains(&pc);
        debug_assert!(fall.is_none_or(|prev| prev == pc));
        let transfer = matches!(op, Op::Branch(_) | Op::Bdnz(_) | Op::Return);
        if label || transfer {
            b.past_entry_block |= pc != entry || transfer;
            b.reset_block_facts();
        }
        if label {
            if fall.is_some() {
                b.flush_for(pc);
                b.reset_block_facts();
                writeln!(b.code, "  br label %L{pc}").unwrap();
            }
            writeln!(b.code, "L{pc}:").unwrap();
            b.enter(pc);
            reserved = false;
        } else if fall.is_none() {
            // Only reached if an instruction that never continues did.
            writeln!(b.code, "after{pc}:").unwrap();
            b.singles = Singles::default();
            b.stale = 0;
        }
        fall = Some(next);
        b.steps.push(Step {
            pc,
            accesses: Vec::new(),
            next: Vec::new(),
        });
        if module.trace_pc {
            let p = b.ptr(648);
            writeln!(b.code, "  store volatile i32 {pc}, ptr {p}").unwrap();
        }
        let import = program
            .rpx
            .import_branches
            .get(&pc)
            .map(|id| format!("imp_{prefix}{id}"));
        let before = b.singles;
        match op {
            Op::Alu(..) | Op::Rotate { .. } | Op::Memory { .. } => b.integer(pc, op),
            Op::Float { .. }
            | Op::Select { .. }
            | Op::PairSum { .. }
            | Op::Round(..)
            | Op::Convert(..) => b.float(op),
            Op::Fpscr {
                mask,
                source,
                set_bit,
            } => {
                let v = match source {
                    Operand::Imm(n) => n.to_string(),
                    Operand::Reg(n) => {
                        let v = b.read(128 + 8 * n, "double");
                        let bits = b.value(format!("bitcast double {v} to i64"));
                        b.value(format!("trunc i64 {bits} to i32"))
                    }
                };
                writeln!(
                    b.code,
                    "  call void @ir_fpscr(ptr %c, i32 {mask}, i32 {v}, i32 {}) strictfp",
                    u8::from(set_bit)
                )
                .unwrap();
                b.mode_changes();
            }
            Op::Branch(Flow::IndirectCall) => {
                // bclrl goes to the LR from before the call sets it.
                let lr = (i.xo() == 16).then(|| b.read(640, "i32"));
                b.write(640, "i32", &next.to_string());
                let pred = b.cond(i);
                if let Some(ref test) = pred {
                    b.flush(!0);
                    writeln!(
                        b.code,
                        "  br i1 {test}, label %call{pc}, label %skip{pc}\ncall{pc}:"
                    )
                    .unwrap();
                }
                b.effects = Effects::ALL;
                let address = lr.unwrap_or_else(|| b.read(644, "i32"));
                b.sync(false);
                let target = b.value(format!("call ptr @ir_lookup(i32 {address}) strictfp"));
                if let Some(&pad) = program.rpx.landing_pads.get(&pc) {
                    b.invoke(pc, &target, pad);
                } else {
                    writeln!(b.code, "  call void {target}(ptr %c) strictfp").unwrap();
                    b.sync(true);
                }
                if pred.is_some() {
                    writeln!(b.code, "  br label %skip{pc}\nskip{pc}:").unwrap();
                    b.join();
                }
            }
            Op::Branch(Flow::IndirectJump) => {
                if let Some(cases) = program.switches.get(&pc) {
                    let ctr = b.read(644, "i32");
                    let unique: BTreeSet<u32> = cases
                        .iter()
                        .copied()
                        .filter(|c| f.labels.contains(c) && f.body.contains(c))
                        .collect();
                    for &case in &unique {
                        b.flush_for(case);
                    }
                    writeln!(b.code, "  switch i32 {ctr}, label %def{pc} [").unwrap();
                    let mut backward = Vec::new();
                    for &case in &unique {
                        if polls && case <= pc {
                            writeln!(b.code, "    i32 {case}, label %swb{pc}_{case}").unwrap();
                            backward.push(case);
                        } else {
                            writeln!(b.code, "    i32 {case}, label %L{case}").unwrap();
                        }
                    }
                    b.code.push_str("  ]\n");
                    for case in backward {
                        writeln!(b.code, "swb{pc}_{case}:").unwrap();
                        b.poll_label(pc, &format!("_{case}"), Some(case));
                        writeln!(b.code, "  br label %L{case}").unwrap();
                    }
                    writeln!(b.code, "def{pc}:").unwrap();
                    if polls {
                        let back = b.value(format!("icmp ule i32 {ctr}, {pc}"));
                        writeln!(
                            b.code,
                            "  br i1 {back}, label %dpoll{pc}, label %dgo{pc}, !prof !0\ndpoll{pc}:"
                        )
                        .unwrap();
                        b.poll_label(pc, "_def", None);
                        writeln!(b.code, "  br label %dgo{pc}\ndgo{pc}:").unwrap();
                    }
                    b.effects = Effects::ALL;
                    b.sync(false);
                    let target = b.value(format!("call ptr @ir_lookup(i32 {ctr}) strictfp"));
                    writeln!(b.code, "  call void {target}(ptr %c) strictfp").unwrap();
                    b.sync(true);
                    b.return_to_caller();
                    b.join();
                } else {
                    b.tail_indirect(pc, polls);
                }
                fall = None;
            }
            Op::Branch(Flow::CondIndirectJump) => {
                let pred = b.cond(i);
                if let Some(ref test) = pred {
                    writeln!(
                        b.code,
                        "  br i1 {test}, label %taken{pc}, label %skip{pc}\ntaken{pc}:"
                    )
                    .unwrap();
                }
                let before = b.fp_state();
                b.tail_indirect(pc, polls);
                if pred.is_some() {
                    writeln!(b.code, "skip{pc}:").unwrap();
                    b.join();
                    b.resume_fp(before);
                } else {
                    fall = None;
                }
            }
            Op::Reservation(addr, d, store) => {
                let ea = b.address(addr);
                if store {
                    let v = b.read(4 * d, "i32");
                    let compare = if reserved { "_value" } else { "" };
                    let eq = b.value(format!(
                        "call i8 @ir_conditional{compare}(ptr %c, ptr %mem, i32 {ea}, i32 {v}) strictfp"
                    ));
                    let so = b.read(708, "i8");
                    let cr = b.value(format!("or i8 {eq}, {so}"));
                    b.write(700, "i8", &cr);
                } else {
                    let v = b.value(format!(
                        "call i32 @ir_reserve(ptr %c, ptr %mem, i32 {ea}) strictfp"
                    ));
                    b.write(4 * d, "i32", &v);
                }
            }
            Op::Link(n, set) => {
                let (src, dst) = if set { (4 * n, 640) } else { (640, 4 * n) };
                let v = b.read(src, "i32");
                b.write(dst, "i32", &v);
            }
            Op::Overflow(kind, d, a, r, record) => {
                let (a, r) = if kind == Binary::Sub { (r, a) } else { (a, r) };
                let l = b.read(a * 4, "i32");
                let r = b.read(r * 4, "i32");
                let pair = b.value(format!(
                    "call {{i32,i1}} @llvm.s{}.with.overflow.i32(i32 {l}, i32 {r})",
                    mnemonic(kind)
                ));
                let v = b.value(format!("extractvalue {{i32,i1}} {pair}, 0"));
                let flag = b.value(format!("extractvalue {{i32,i1}} {pair}, 1"));
                let ov = b.value(format!("zext i1 {flag} to i8"));
                let so = b.read(708, "i8");
                let so = b.value(format!("or i8 {so}, {ov}"));
                b.write(709, "i8", &ov);
                b.write(708, "i8", &so);
                b.write(4 * d, "i32", &v);
                if record {
                    let neg = b.value(format!("icmp slt i32 {v}, 0"));
                    let zero = b.value(format!("icmp eq i32 {v}, 0"));
                    let cr = b.value(format!("select i1 {neg}, i8 8, i8 4"));
                    let cr = b.value(format!("select i1 {zero}, i8 2, i8 {cr}"));
                    let cr = b.value(format!("or i8 {cr}, {so}"));
                    b.write(700, "i8", &cr);
                }
            }
            Op::Mtctr(n) => {
                let v = b.read(n * 4, "i32");
                b.write(644, "i32", &v);
            }
            Op::Branch(Flow::Call(t) | Flow::CondCall(t)) => {
                b.write(640, "i32", &next.to_string());
                let pred = b.cond(i);
                if import.is_some() || t != next {
                    if let Some(ref test) = pred {
                        b.flush(!0);
                        writeln!(
                            b.code,
                            "  br i1 {test}, label %call{pc}, label %skip{pc}\ncall{pc}:"
                        )
                        .unwrap();
                    }
                    let pad = program.rpx.landing_pads.get(&pc);
                    if let Some(name) = import {
                        if let Some(&pad) = pad {
                            b.invoke(pc, &format!("@{name}"), pad);
                        } else {
                            b.runtime_call(format!("@{name}(ptr %c)"));
                        }
                        b.refs.insert(name);
                    } else if let Some(record) = module.jump_record(t) {
                        b.call_setjmp(pc, record, t);
                    } else if !program.entries.contains(&t) {
                        b.bad_branch(pc, t);
                    } else if let Some(&pad) = pad {
                        let name = format!("fn_{t:08X}");
                        b.invoke(pc, &format!("@{name}"), pad);
                        b.refs.insert(name);
                    } else {
                        // Where the call is skipped, the locals are not written.
                        let carried = before.past_call(wanted[&next]);
                        b.call_direct(t, if pred.is_some() { 0 } else { carried });
                    }
                    if pred.is_some() {
                        writeln!(b.code, "  br label %skip{pc}\nskip{pc}:").unwrap();
                        b.join();
                    }
                }
            }
            Op::Bdnz(_)
            | Op::Return
            | Op::Branch(Flow::Jump(_) | Flow::CondJump(_) | Flow::Return | Flow::CondReturn) => {
                let pred = b.cond(i);
                if let Some(ref test) = pred {
                    writeln!(
                        b.code,
                        "  br i1 {test}, label %taken{pc}, label %skip{pc}\ntaken{pc}:"
                    )
                    .unwrap();
                }
                let before = b.fp_state();
                let target = match ppc::flow(i.0, pc) {
                    Flow::Jump(t) | Flow::CondJump(t) => Some(t),
                    // mtlr of a function's address before a blr goes to that function, not back.
                    _ => program.lr_entry(f, pc),
                };
                if let Some(name) = import {
                    if polls {
                        b.poll(pc, None);
                    }
                    b.tail(name);
                } else if let Some(t) = target {
                    if t <= pc {
                        let memory = f.body.range(t..=pc).any(|&a| {
                            !matches!(
                                Op::decode(program.word(a).unwrap(), a),
                                Op::Alu(..) | Op::Rotate { .. } | Op::Bdnz(_) | Op::Mtctr(_)
                            )
                        });
                        if memory {
                            b.code
                                .push_str("  call void asm sideeffect \"\", \"~{memory}\"()\n");
                        }
                        if polls {
                            b.poll(
                                pc,
                                Some(t).filter(|t| f.labels.contains(t) && f.body.contains(t)),
                            );
                            if matches!(pc - t, 8 | 12 | 16)
                                && f.labels.contains(&t)
                                && (t..=pc).step_by(4).all(|a| {
                                    f.body.contains(&a)
                                        && (a == t || a != entry && !f.labels.contains(&a))
                                })
                            {
                                let words: Vec<_> = (t..=pc)
                                    .step_by(4)
                                    .map(|a| program.word(a).unwrap())
                                    .collect();
                                if ppc::polls_reserved_word(&words) {
                                    b.code.push_str("  call void @ir_spin() strictfp\n");
                                }
                            }
                        }
                    }
                    if f.labels.contains(&t) && f.body.contains(&t) {
                        b.flush_for(t);
                        writeln!(b.code, "  br label %L{t}").unwrap();
                    } else if program.entries.contains(&t) {
                        b.tail(format!("fn_{t:08X}"));
                    } else {
                        b.bad_branch(pc, t);
                        b.code.push_str("  unreachable\n");
                    }
                } else if pred.is_none() && module.is_eh_return(f, pc) {
                    b.tail = true;
                    b.sync(false);
                    b.code
                        .push_str("  call void @ppc_guest_longjmp(ptr %c) strictfp\n");
                    b.end_scope();
                } else {
                    b.return_to_caller();
                }
                if pred.is_some() {
                    writeln!(b.code, "skip{pc}:").unwrap();
                    b.join();
                    b.resume_fp(before);
                } else {
                    fall = None;
                }
            }
            Op::Syscall => b.runtime_call(format!("@ppc_syscall(ptr %c, i32 {pc})")),
            Op::Unknown => {
                if b.extra(pc, i).is_none() {
                    b.unsupported.push(i.0);
                    b.stop(
                        pc,
                        format!("@ppc_unsupported(ptr %c, i32 {pc}, i32 {})", i.0),
                    );
                }
            }
            Op::Branch(Flow::Next) => unreachable!("not a branch"),
        }
        if let Op::Branch(Flow::Call(_) | Flow::CondCall(_) | Flow::IndirectCall) = op {
            for off in offsets(before.past_call(wanted[&next]) & !b.singles.narrow()) {
                b.carry(off);
            }
        }
        if !transfer {
            b.singles.learn_doubles(before, i, op);
        }
        let inside = |t: &u32| f.body.contains(t) && (*t == next || f.labels.contains(t));
        let follows: Vec<u32> = match ppc::flow(i.0, pc) {
            Flow::Jump(t) | Flow::CondJump(t) => vec![t],
            Flow::Return | Flow::CondReturn => program.lr_entry(f, pc).into_iter().collect(),
            Flow::IndirectJump => program.switches.get(&pc).cloned().unwrap_or_default(),
            Flow::Next
            | Flow::Call(_)
            | Flow::CondCall(_)
            | Flow::CondIndirectJump
            | Flow::IndirectCall => vec![],
        };
        let after = (fall.is_some() && f.body.contains(&next)).then_some(next);
        b.steps.last_mut().unwrap().next =
            follows.into_iter().filter(inside).chain(after).collect();
        reserved = match op {
            Op::Reservation(_, _, store) => !store,
            _ => reserved && op.only_registers(i),
        };
        if records {
            let fpscr = b.ptr(684);
            let v = b.value(format!("load i32, ptr {fpscr}"));
            let v = b.value(format!("lshr i32 {v}, 28"));
            let v = b.value(format!("trunc i32 {v} to i8"));
            b.write(701, "i8", &v);
        }
        if fall.is_some() && !f.body.contains(&next) {
            if program.entries.contains(&next) {
                b.tail(format!("fn_{next:08X}"));
            } else {
                b.bad_branch(pc, next);
                b.code.push_str("  unreachable\n");
            }
            fall = None;
        }
    }
    Body {
        entry,
        promoted: b.promoted(),
        small: f.body.len() <= 24
            && b.events
                .iter()
                .all(|p| matches!(p.boundary, Boundary::Entry | Boundary::Return)),
        builder: b,
        hooked: module.hooks.contains(&entry),
    }
}
