//! Textual LLVM backend for x86-64 and ARM64 Linux, which get the same IR (@arm64 in llvm_helpers.ll). Reject an entire function before publishing any IR.
use crate::analysis::{Function, Program};
use crate::ir::{Address, Binary, Instruction, Leaf, Op, Operand};
use crate::ppc::{self, Flow, Insn};
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write;

pub fn header(gather: bool) -> String {
    let mut ir = String::from(include_str!("llvm_helpers.ll"));
    ir.push_str(if gather {
        include_str!("llvm_gather.ll")
    } else {
        "define internal i1 @try_gather(i32, i64, i32) alwaysinline { ret i1 false }\n"
    });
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

// Only slots cached by the emitter participate. FPSCR, GQR and reservation
// state are always accessed through the context.
fn slot(off: u32) -> u128 {
    1 << match off {
        0..128 => off / 4,
        128..640 => 32 + (off - 128) / 8,
        640 | 644 => 96 + (off - 640) / 4,
        700..=711 => 98 + off - 700,
        _ => unreachable!("uncached context offset {off}"),
    }
}

#[derive(Clone, Copy, Default, PartialEq, Eq)]
struct Effects {
    inputs: u128,
    clobbers: u128,
}
impl Effects {
    const ALL: Self = Self {
        inputs: !0,
        clobbers: !0,
    };
    fn transfer(mask: u128, store: bool) -> Self {
        if store {
            Self {
                inputs: mask,
                clobbers: 0,
            }
        } else {
            Self {
                inputs: 0,
                clobbers: mask,
            }
        }
    }
}

#[derive(Clone, Copy)]
enum Boundary {
    Entry,
    Return,
    Full,
    Helper(Effects),
    Direct(u32),
}

/// How a loaded or stored integer differs from a plain big-endian one.
#[derive(Clone, Copy, PartialEq)]
enum Form {
    Plain,
    Signed,
    Reversed,
}

struct SyncPoint {
    at: usize,
    reload: bool,
    dirty: u128,
    boundary: Boundary,
}

pub struct Body {
    builder: Builder,
    helpers: String,
    promoted: BTreeSet<u32>,
}

struct Rendered {
    code: String,
    refs: BTreeSet<String>,
    direct_refs: BTreeSet<u32>,
    fp: bool,
}

#[derive(Clone, Default)]
struct DirectSig {
    effects: Effects,
    in_regs: Vec<u32>,
    out_regs: Vec<u32>,
    in_mask: u128,
    out_mask: u128,
}

/// The type a function returns these registers in.
fn return_type(registers: &[u32]) -> String {
    match registers {
        [] => "void".to_string(),
        [one] => ty(*one).to_string(),
        [a, b] => format!("{{{},{}}}", ty(*a), ty(*b)),
        _ => unreachable!(),
    }
}

/// Writes the promoted registers in `mask` from their local slots back to the context.
fn save_registers(out: &mut String, next: &mut u32, promoted: &BTreeSet<u32>, mask: u128) {
    for &off in promoted.iter().filter(|&&off| mask & slot(off) != 0) {
        *next += 1;
        let (n, t) = (*next, ty(off));
        writeln!(
            out,
            "  %v{n} = load {t}, ptr %r{off}\n  store {t} %v{n}, ptr %p{off}"
        )
        .unwrap();
    }
}

/// Reads the promoted registers in `mask` from the context into their local slots.
fn reload_registers(out: &mut String, next: &mut u32, promoted: &BTreeSet<u32>, mask: u128) {
    for &off in promoted.iter().filter(|&&off| mask & slot(off) != 0) {
        *next += 1;
        let (n, t) = (*next, ty(off));
        writeln!(
            out,
            "  %v{n} = {}\n  store {t} %v{n}, ptr %r{off}",
            load(off, 'p')
        )
        .unwrap();
    }
}

impl DirectSig {
    fn from_effects(effects: Effects, local_regs: u128, local_written: u128) -> Self {
        const INT_IN: [u32; 9] = [12, 16, 20, 24, 4, 28, 32, 36, 40];
        const FP_IN: [u32; 4] = [136, 144, 152, 160];
        const OUT: [u32; 4] = [12, 16, 136, 144];
        let all = effects == Effects::ALL;
        let mut in_regs = Vec::new();
        for off in INT_IN {
            if in_regs.len() == 4 {
                break;
            }
            if effects.inputs & slot(off) != 0 && (!all || local_regs & slot(off) != 0) {
                in_regs.push(off);
            }
        }
        if !all {
            let mut fp_count = 0;
            for off in FP_IN {
                if fp_count == 4 {
                    break;
                }
                if effects.inputs & slot(off) != 0 {
                    in_regs.push(off);
                    fp_count += 1;
                }
            }
        }
        let mut out_regs = Vec::new();
        for off in OUT {
            if out_regs.len() == 2 {
                break;
            }
            if all && ty(off) == "double" {
                continue;
            }
            if effects.clobbers & slot(off) != 0 && (!all || local_written & slot(off) != 0) {
                out_regs.push(off);
            }
        }
        let in_mask = in_regs.iter().fold(0u128, |m, &o| m | slot(o));
        let out_mask = out_regs.iter().fold(0u128, |m, &o| m | slot(o));
        Self {
            effects,
            in_regs,
            out_regs,
            in_mask,
            out_mask,
        }
    }

    fn ret_ty(&self) -> String {
        return_type(&self.out_regs)
    }

    fn param_types(&self) -> String {
        let mut s = String::from("ptr, ptr");
        for &off in &self.in_regs {
            write!(s, ", {}", ty(off)).unwrap();
        }
        s
    }

    fn param_defs(&self) -> String {
        let mut s = String::from("ptr noalias %c, ptr %mem");
        for &off in &self.in_regs {
            write!(s, ", {} %in{off}", ty(off)).unwrap();
        }
        s
    }
}

#[derive(Default)]
pub struct DirectEntries(BTreeMap<u32, DirectSig>);

#[derive(Default)]
pub struct Chunk {
    pub bytes: usize,
    bodies: BTreeMap<u32, Body>,
}
impl Chunk {
    pub(crate) fn start(&self) -> u32 {
        *self.bodies.keys().next().expect("nonempty IR chunk")
    }

    pub fn add(&mut self, entry: u32, body: Body) {
        // Chunking precedes call resolution. Budget for the context pointers
        // and load/store pairs that will be inserted when rendering the body.
        let b = &body.builder;
        let written = body.promoted.iter().filter(|off| b.regs[off]).count();
        let transfers: usize = b
            .events
            .iter()
            .map(|point| {
                if point.reload {
                    body.promoted.len()
                } else {
                    written
                }
            })
            .sum();
        self.bytes += b.code.len()
            + body.helpers.len()
            + 48 * b.regs.len()
            + 20 * body.promoted.len()
            + 60 * transfers;
        self.bodies.insert(entry, body);
    }

    /// Resolve bl after fallback decisions for the whole module. A function with
    /// musttail exits needs the same single-argument signature as its tail targets.
    pub fn direct_entries(chunks: &[Self]) -> DirectEntries {
        let mut callers = BTreeMap::<u32, Vec<u32>>::new();
        let mut summaries = BTreeMap::new();
        let mut local_regs = BTreeMap::<u32, (u128, u128)>::new();
        for chunk in chunks {
            for (&entry, body) in &chunk.bodies {
                let b = &body.builder;
                if !b.tail {
                    let mut effects = b.effects;
                    // A conditional definition may pass the old value through.
                    effects.inputs |= effects.clobbers & !b.defined;
                    summaries.insert(entry, effects);
                    let mut regs = 0u128;
                    let mut written = 0u128;
                    for (&off, &w) in &b.regs {
                        regs |= slot(off);
                        if w {
                            written |= slot(off);
                        }
                    }
                    local_regs.insert(entry, (regs, written));
                }
                for point in &b.events {
                    if let Boundary::Direct(t) = point.boundary
                        && !point.reload
                    {
                        callers.entry(t).or_default().push(entry);
                    }
                }
            }
        }
        // Propagate to a fixed point, including recursive components. Missing
        // targets (C fallback, tail transfers) can observe and change any slot.
        let mut work: Vec<_> = callers.keys().copied().collect();
        while let Some(t) = work.pop() {
            let callee = summaries.get(&t).copied().unwrap_or(Effects::ALL);
            for caller in &callers[&t] {
                let Some(local) = summaries.get_mut(caller) else {
                    continue;
                };
                let old = *local;
                // The call itself can be conditional.
                local.inputs |= callee.inputs | callee.clobbers;
                local.clobbers |= callee.clobbers;
                if old != *local && callers.contains_key(caller) {
                    work.push(*caller);
                }
            }
        }
        summaries.retain(|t, _| callers.contains_key(t));
        let sigs = summaries
            .into_iter()
            .map(|(entry, effects)| {
                let (regs, written) = local_regs.get(&entry).copied().unwrap_or_default();
                (entry, DirectSig::from_effects(effects, regs, written))
            })
            .collect();
        DirectEntries(sigs)
    }
    pub fn finish(self, direct: &DirectEntries) -> String {
        let mut code = String::with_capacity(self.bytes);
        let mut refs = BTreeSet::new();
        let mut defs = BTreeSet::new();
        let mut external = BTreeSet::new();
        for (entry, body) in self.bodies {
            let my_sig = direct.0.get(&entry);
            let body = body
                .builder
                .finish(body.helpers, body.promoted, direct, my_sig);
            defs.insert(format!("fn_{entry:08X}"));
            refs.extend(body.refs);
            external.extend(body.direct_refs);
            let attr = if body.fp { " strictfp" } else { "" };
            writeln!(code,"define hidden void @fn_{entry:08X}(ptr noalias %c){attr} {{\n  %mem = load ptr, ptr @ir_mem_base").unwrap();
            if let Some(sig) = my_sig {
                let mut args = String::from("ptr %c, ptr %mem");
                for &off in &sig.in_regs {
                    let t = ty(off);
                    writeln!(code, "  %wp{off} = getelementptr i8, ptr %c, i64 {off}\n  %wa{off} = load {t}, ptr %wp{off}").unwrap();
                    write!(args, ", {t} %wa{off}").unwrap();
                }
                let ret_ty = sig.ret_ty();
                if sig.out_regs.is_empty() {
                    writeln!(
                        code,
                        "  tail call fastcc void @direct_{entry:08X}({args}){attr}\n  ret void\n}}"
                    )
                    .unwrap();
                } else {
                    writeln!(
                        code,
                        "  %wret = call fastcc {ret_ty} @direct_{entry:08X}({args}){attr}"
                    )
                    .unwrap();
                    for (k, &off) in sig.out_regs.iter().enumerate() {
                        let t = ty(off);
                        let val = if sig.out_regs.len() == 1 {
                            "%wret".to_string()
                        } else {
                            writeln!(code, "  %wr{k} = extractvalue {ret_ty} %wret, {k}").unwrap();
                            format!("%wr{k}")
                        };
                        writeln!(code, "  %wo{off} = getelementptr i8, ptr %c, i64 {off}\n  store {t} {val}, ptr %wo{off}").unwrap();
                    }
                    code.push_str("  ret void\n}\n");
                }
                writeln!(
                    code,
                    "define hidden fastcc {ret_ty} @direct_{entry:08X}({}){attr} {{",
                    sig.param_defs()
                )
                .unwrap();
            }
            if body.fp {
                code.push_str(&body.code);
            } else {
                code.push_str(&body.code.replace(" strictfp", ""));
            }
        }
        for name in refs.difference(&defs) {
            writeln!(code, "declare hidden void @{name}(ptr)").unwrap();
        }
        for t in external {
            if !defs.contains(&format!("fn_{t:08X}")) {
                let sig = &direct.0[&t];
                writeln!(
                    code,
                    "declare hidden fastcc {} @direct_{t:08X}({})",
                    sig.ret_ty(),
                    sig.param_types()
                )
                .unwrap();
            }
        }
        code
    }
}
#[derive(Clone)]
enum FpValue {
    Double(String),
    // Retain the actual rounded float. Re-narrowing after a change to NI
    // could flush a denormal, and a raw lfs may still be a signaling NaN.
    Rounded { wide: String, single: String },
    // wide is there when the slot needed the double too.
    Loaded { bits: String, wide: Option<String> },
}
#[derive(Default)]
struct Builder {
    pending_fp: BTreeMap<u32, FpValue>,
    replaced: u64,
    guards: BTreeMap<u32, String>,
    cold_stores: bool,
    rounded: Option<(String, String)>,
    code: String,
    next: u32,
    refs: BTreeSet<String>,
    regs: BTreeMap<u32, bool>,
    reads: BTreeMap<u32, usize>,
    // Calls and exits need only the registers modified since the last reload.
    dirty: u128,
    joins: bool,
    events: Vec<SyncPoint>,
    effects: Effects,
    defined: u128,
    past_entry_block: bool,
    tail: bool,
    fp: bool,
    pairs: bool,
    polls: usize,
}
// A read of a context slot, with what every writer guarantees about the byte.
fn load(off: u32, ptr: char) -> String {
    let range = match off {
        700..=707 => ", !range !2",
        708..=710 => ", !range !1",
        _ => "",
    };
    format!("load {}, ptr %{ptr}{off}{range}", ty(off))
}
fn ty(off: u32) -> &'static str {
    match off {
        128..640 => "double",
        700..=711 => "i8",
        _ => "i32",
    }
}
impl Builder {
    fn materialize(&mut self, v: FpValue) -> String {
        match v {
            FpValue::Double(v)
            | FpValue::Rounded { wide: v, .. }
            | FpValue::Loaded { wide: Some(v), .. } => v,
            FpValue::Loaded { bits, wide: None } => {
                self.value(format!("call double @widen(i32 {bits}) strictfp"))
            }
        }
    }
    fn reset_block_facts(&mut self) {
        self.pending_fp.clear();
        self.guards.clear();
        self.rounded = None;
    }
    fn replaced(&self, off: u32) -> bool {
        self.replaced & (1 << ((off - 128) / 8)) != 0
    }
    // Arithmetic quiets signaling NaNs itself. Never replace the original
    // bits in pending_fp: a later stfd or lane move may still observe them.
    fn arithmetic(&mut self, off: u32) -> String {
        if let Some(FpValue::Loaded { bits, .. }) = self.pending_fp.get(&off) {
            let call = format!("call double @extend(i32 {bits}) strictfp");
            return self.value(call);
        }
        self.read(off, "double")
    }
    fn single_bits(&mut self, v: FpValue) -> String {
        match v {
            FpValue::Loaded { bits, .. } => bits,
            FpValue::Rounded { single, .. } => self.value(format!("bitcast float {single} to i32")),
            FpValue::Double(v) => self.value(format!("call i32 @cut(double {v}) strictfp")),
        }
    }
    fn sync(&mut self, reload: bool) {
        self.boundary(reload, Boundary::Full);
    }
    fn boundary(&mut self, reload: bool, boundary: Boundary) {
        self.reset_block_facts();
        if let Boundary::Helper(e) = boundary {
            self.effects.inputs |= e.inputs & !self.defined;
            self.effects.clobbers |= e.clobbers;
            if !self.past_entry_block {
                self.defined |= e.clobbers;
            }
        }
        self.events.push(SyncPoint {
            at: self.code.len(),
            reload,
            boundary,
            dirty: if self.joins { !0 } else { self.dirty },
        });
        self.dirty = 0;
        self.joins = false;
    }
    fn promoted(&self) -> BTreeSet<u32> {
        // Large register files create long live ranges through every exceptional
        // edge. Leave overflow slots in the context and let GVN reuse local loads.
        let mut promoted = BTreeSet::new();
        // Two lanes share one host register, and without calls only the cold
        // interrupt edges save them.
        let calls = self
            .events
            .iter()
            .filter(|point| !matches!(point.boundary, Boundary::Entry | Boundary::Return))
            .count()
            > 2 * self.polls;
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
    fn finish(
        mut self,
        helpers: String,
        promoted: BTreeSet<u32>,
        direct: &DirectEntries,
        my_sig: Option<&DirectSig>,
    ) -> Rendered {
        let mut out = String::new();
        let mut direct_refs = BTreeSet::new();
        let attr = if self.fp { " strictfp" } else { "" };
        for &off in self.regs.keys() {
            if !promoted.contains(&off) {
                writeln!(out, "  %r{off} = getelementptr i8, ptr %c, i64 {off}").unwrap();
                continue;
            }
            writeln!(
                out,
                "  %r{off} = alloca {}\n  %p{off} = getelementptr i8, ptr %c, i64 {off}",
                ty(off)
            )
            .unwrap();
        }
        let mut written_mask = self
            .regs
            .iter()
            .filter(|(_, w)| **w)
            .fold(0u128, |m, (&o, _)| m | slot(o));
        if let Some(sig) = my_sig {
            written_mask |= sig.in_mask;
        }
        for point in &self.events {
            if let Boundary::Direct(t) = point.boundary
                && let Some(sig) = direct.0.get(&t)
            {
                written_mask |= sig.out_mask;
            }
        }
        let load_slot = |out: &mut String, next: &mut u32, regs: &BTreeMap<u32, bool>, off: u32| {
            let t = ty(off);
            if regs.contains_key(&off) {
                *next += 1;
                let n = *next;
                writeln!(out, "  %v{n} = load {t}, ptr %r{off}").unwrap();
                format!("%v{n}")
            } else {
                *next += 1;
                let p = *next;
                *next += 1;
                let v = *next;
                writeln!(
                    out,
                    "  %v{p} = getelementptr i8, ptr %c, i64 {off}\n  %v{v} = load {t}, ptr %v{p}"
                )
                .unwrap();
                format!("%v{v}")
            }
        };
        let store_slot =
            |out: &mut String, next: &mut u32, regs: &BTreeMap<u32, bool>, off: u32, val: &str| {
                let t = ty(off);
                if regs.contains_key(&off) {
                    writeln!(out, "  store {t} {val}, ptr %r{off}").unwrap();
                } else {
                    *next += 1;
                    let p = *next;
                    writeln!(
                    out,
                    "  %v{p} = getelementptr i8, ptr %c, i64 {off}\n  store {t} {val}, ptr %v{p}"
                )
                .unwrap();
                }
            };
        let mut prev = 0;
        let mut dirty = 0u128;
        let mut pending_ret: Option<(u32, String)> = None;
        for SyncPoint {
            at,
            reload,
            dirty: changed,
            boundary,
        } in self.events
        {
            dirty |= changed;
            out.push_str(&self.code[prev..at]);
            prev = at;
            match boundary {
                Boundary::Entry => {
                    let in_mask = my_sig.map_or(0, |s| s.in_mask);
                    for &off in &promoted {
                        let t = ty(off);
                        if in_mask & slot(off) != 0 {
                            writeln!(out, "  store {t} %in{off}, ptr %r{off}").unwrap();
                            dirty |= slot(off);
                        } else {
                            self.next += 1;
                            let n = self.next;
                            writeln!(
                                out,
                                "  %v{n} = {}\n  store {t} %v{n}, ptr %r{off}",
                                load(off, 'p')
                            )
                            .unwrap();
                        }
                    }
                    if let Some(sig) = my_sig {
                        for &off in &sig.in_regs {
                            if !promoted.contains(&off) {
                                store_slot(
                                    &mut out,
                                    &mut self.next,
                                    &self.regs,
                                    off,
                                    &format!("%in{off}"),
                                );
                            }
                        }
                    }
                }
                Boundary::Return => {
                    let out_mask = my_sig.map_or(0, |s| s.out_mask);
                    save_registers(
                        &mut out,
                        &mut self.next,
                        &promoted,
                        dirty & written_mask & !out_mask,
                    );
                    if let Some(sig) = my_sig
                        && !sig.out_regs.is_empty()
                    {
                        let ret_ty = sig.ret_ty();
                        let mut acc = "poison".to_string();
                        for (k, &off) in sig.out_regs.iter().enumerate() {
                            let val = load_slot(&mut out, &mut self.next, &self.regs, off);
                            if sig.out_regs.len() == 1 {
                                acc = val;
                            } else {
                                self.next += 1;
                                let n = self.next;
                                writeln!(
                                    out,
                                    "  %v{n} = insertvalue {ret_ty} {acc}, {} {val}, {k}",
                                    ty(off)
                                )
                                .unwrap();
                                acc = format!("%v{n}");
                            }
                        }
                        writeln!(out, "  ret {ret_ty} {acc}").unwrap();
                    } else {
                        out.push_str("  ret void\n");
                    }
                }
                Boundary::Direct(t) if !reload => {
                    if let Some(sig) = direct.0.get(&t) {
                        direct_refs.insert(t);
                        let flush_mask = dirty & sig.effects.inputs & !sig.in_mask;
                        dirty &= !flush_mask;
                        save_registers(
                            &mut out,
                            &mut self.next,
                            &promoted,
                            flush_mask & written_mask,
                        );
                        let mut args = String::from("ptr %c, ptr %mem");
                        for &off in &sig.in_regs {
                            let val = load_slot(&mut out, &mut self.next, &self.regs, off);
                            write!(args, ", {} {val}", ty(off)).unwrap();
                        }
                        let ret_ty = sig.ret_ty();
                        if sig.out_regs.is_empty() {
                            writeln!(out, "  call fastcc void @direct_{t:08X}({args}){attr}")
                                .unwrap();
                        } else {
                            self.next += 1;
                            let n = self.next;
                            writeln!(
                                out,
                                "  %v{n} = call fastcc {ret_ty} @direct_{t:08X}({args}){attr}"
                            )
                            .unwrap();
                            pending_ret = Some((t, format!("%v{n}")));
                        }
                    } else {
                        save_registers(&mut out, &mut self.next, &promoted, dirty & written_mask);
                        dirty = 0;
                        self.refs.insert(format!("fn_{t:08X}"));
                        writeln!(out, "  call void @fn_{t:08X}(ptr %c){attr}").unwrap();
                    }
                }
                Boundary::Direct(t) => {
                    if let Some(sig) = direct.0.get(&t) {
                        let reload_mask = sig.effects.clobbers & !sig.out_mask;
                        dirty &= !reload_mask;
                        reload_registers(&mut out, &mut self.next, &promoted, reload_mask);
                        if let Some((ret_target, ret_val)) = pending_ret.take() {
                            debug_assert_eq!(ret_target, t);
                            let ret_ty = sig.ret_ty();
                            for (k, &off) in sig.out_regs.iter().enumerate() {
                                let val = if sig.out_regs.len() == 1 {
                                    ret_val.clone()
                                } else {
                                    self.next += 1;
                                    let n = self.next;
                                    writeln!(out, "  %v{n} = extractvalue {ret_ty} {ret_val}, {k}")
                                        .unwrap();
                                    format!("%v{n}")
                                };
                                store_slot(&mut out, &mut self.next, &self.regs, off, &val);
                                if promoted.contains(&off) {
                                    dirty |= slot(off);
                                }
                            }
                        }
                    } else {
                        dirty = 0;
                        reload_registers(&mut out, &mut self.next, &promoted, u128::MAX);
                    }
                }
                Boundary::Full | Boundary::Helper(_) => {
                    let effects = match boundary {
                        Boundary::Helper(e) => e,
                        _ => Effects::ALL,
                    };
                    let mask = if reload {
                        effects.clobbers
                    } else {
                        dirty & effects.inputs
                    };
                    dirty &= !mask;
                    for &off in &promoted {
                        if mask & slot(off) == 0 || (!reload && written_mask & slot(off) == 0) {
                            continue;
                        }
                        let (src, dst) = if reload { ('p', 'r') } else { ('r', 'p') };
                        self.next += 1;
                        let n = self.next;
                        let t = ty(off);
                        writeln!(
                            out,
                            "  %v{n} = {}\n  store {t} %v{n}, ptr %{dst}{off}",
                            load(off, src)
                        )
                        .unwrap();
                    }
                }
            }
        }
        out.push_str(&self.code[prev..]);
        out.push_str("}\n");
        out.push_str(&helpers);
        Rendered {
            code: out,
            refs: self.refs,
            direct_refs,
            fp: self.fp,
        }
    }
    fn read(&mut self, offset: u32, t: &str) -> String {
        if let Some(v) = self.pending_fp.get(&offset).cloned() {
            return self.materialize(v);
        }
        assert_eq!(ty(offset), t);
        self.effects.inputs |= slot(offset) & !self.defined;
        *self.reads.entry(offset).or_default() += 1;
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
            let v = match &self.rounded {
                Some((wide, single)) if wide == v => FpValue::Rounded {
                    wide: wide.clone(),
                    single: single.clone(),
                },
                _ => FpValue::Double(v.into()),
            };
            self.write_fp(offset, v);
        } else {
            self.write_slot(offset, t, v)
        }
    }
    fn write_fp(&mut self, offset: u32, mut v: FpValue) {
        if !self.replaced(offset) {
            let double = self.materialize(v.clone());
            self.write_slot(offset, "double", &double);
            if let FpValue::Loaded { wide, .. } = &mut v {
                *wide = Some(double);
            }
        }
        self.pending_fp.insert(offset, v);
    }
    fn read_fp(&mut self, offset: u32) -> FpValue {
        match self.pending_fp.get(&offset) {
            Some(v) => v.clone(),
            None => FpValue::Double(self.read(offset, "double")),
        }
    }
    fn vector(&mut self, t: &str, lanes: [&str; 2]) -> String {
        let low = self.value(format!(
            "insertelement <2 x {t}> poison, {t} {}, i32 0",
            lanes[0]
        ));
        self.value(format!(
            "insertelement <2 x {t}> {low}, {t} {}, i32 1",
            lanes[1]
        ))
    }
    fn lanes(&mut self, t: &str, v: &str) -> [String; 2] {
        [0, 1].map(|n| self.value(format!("extractelement <2 x {t}> {v}, i32 {n}")))
    }
    fn read_lanes(&mut self, reg: u32) -> [FpValue; 2] {
        [128, 384].map(|off| self.read_fp(off + 8 * reg))
    }
    /// Two lanes as doubles. `helper` widens singles that only exist as bits.
    fn doubles(&mut self, lanes: [FpValue; 2], helper: &str) -> String {
        if let [
            FpValue::Loaded {
                bits: a,
                wide: None,
            },
            FpValue::Loaded {
                bits: b,
                wide: None,
            },
        ] = &lanes
        {
            let bits = self.vector("i32", [a, b]);
            return self.value(format!(
                "call <2 x double> @{helper}(<2 x i32> {bits}) strictfp"
            ));
        }
        let [a, b] = lanes.map(|v| self.materialize(v));
        self.vector("double", [&a, &b])
    }
    fn read_pair(&mut self, reg: u32) -> String {
        let lanes = self.read_lanes(reg);
        self.doubles(lanes, "widen_pair")
    }
    /// For operands that only arithmetic reads, as in `arithmetic`.
    fn arithmetic_pair(&mut self, reg: u32) -> String {
        let lanes = self.read_lanes(reg);
        self.doubles(lanes, "extend_pair")
    }
    /// One lane of a register in both lanes.
    fn splat(&mut self, off: u32) -> String {
        let v = self.arithmetic(off);
        self.vector("double", [&v, &v])
    }
    fn constrained_pair(&mut self, name: &str, args: &[&str]) -> String {
        let args: String = args.iter().map(|v| format!("<2 x double> {v}, ")).collect();
        self.value(format!("call <2 x double> @llvm.experimental.constrained.{name}.v2f64({args}metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp"))
    }
    fn write_pair(&mut self, reg: u32, v: &str) {
        for (off, v) in [128, 384].into_iter().zip(self.lanes("double", v)) {
            self.write_fp(off + 8 * reg, FpValue::Double(v));
        }
    }
    fn narrow_pair(&mut self, v: &str) -> String {
        self.value(format!("call <2 x float> @llvm.experimental.constrained.fptrunc.v2f32.v2f64(<2 x double> {v}, metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp"))
    }
    fn write_rounded_pair(&mut self, reg: u32, v: &str) {
        self.pairs = true;
        let f = self.narrow_pair(v);
        let wide = self.value(format!("call <2 x double> @llvm.experimental.constrained.fpext.v2f64.v2f32(<2 x float> {f}, metadata !\"fpexcept.ignore\") strictfp"));
        let singles = self.lanes("float", &f);
        let wides = self.lanes("double", &wide);
        for (off, (wide, single)) in [128, 384].into_iter().zip(wides.into_iter().zip(singles)) {
            self.write_fp(off + 8 * reg, FpValue::Rounded { wide, single });
        }
    }
    fn psq_load(&mut self, reg: u32, ea: &str, word: u32) {
        let bits = self.value(format!(
            "call <2 x i32> @psq_load(ptr %c, ptr %mem, i32 {ea}, i32 {word}) strictfp"
        ));
        let [low, high] = [128 + 8 * reg, 384 + 8 * reg];
        if word & 0x8000 != 0 {
            let bits = self.value(format!("extractelement <2 x i32> {bits}, i32 0"));
            self.write_fp(low, FpValue::Loaded { bits, wide: None });
            let one = || "1.0".to_string();
            self.write_fp(
                high,
                FpValue::Rounded {
                    wide: one(),
                    single: one(),
                },
            );
            return;
        }
        let singles = self.lanes("i32", &bits);
        let wide = if self.replaced(low) && self.replaced(high) {
            [None, None]
        } else {
            let v = self.value(format!(
                "call <2 x double> @widen_pair(<2 x i32> {bits}) strictfp"
            ));
            self.lanes("double", &v).map(Some)
        };
        for (off, (bits, wide)) in [low, high].into_iter().zip(singles.into_iter().zip(wide)) {
            self.write_fp(off, FpValue::Loaded { bits, wide });
        }
    }
    fn psq_store(&mut self, addr: Address, ea: &str, word: u32, update: bool) {
        let reg = Insn(word).d();
        let mut slow = match addr {
            Address::StackR1(_) | Address::RegDisp(..) if !update => {
                self.store_guard(addr, ea, None)
            }
            // Also when only the second single reaches the gather pipe.
            _ => self.value(format!("icmp uge i32 {ea}, {}", 0xfc2a0000u32 - 7)),
        };
        let stack = matches!(addr, Address::StackR1(_));
        let (name, t, v, bits) = if word & 0x8000 != 0 {
            let v = self.read_fp(128 + 8 * reg);
            let double = self.materialize(v.clone());
            let out = if let FpValue::Double(v) = v {
                self.value(format!("call i32 @psq_single(double {v}) strictfp"))
            } else {
                let bits = self.single_bits(v);
                self.value(format!("call i32 @psq_flush(i32 {bits})"))
            };
            ("one", ["double", "i32"], double, out)
        } else {
            let lanes = self.read_lanes(reg);
            let v = self.doubles(lanes.clone(), "widen_pair");
            let bits = if let [
                FpValue::Rounded { single: a, .. },
                FpValue::Rounded { single: b, .. },
            ] = &lanes
            {
                let f = self.vector("float", [a, b]);
                self.value(format!("bitcast <2 x float> {f} to <2 x i32>"))
            } else if lanes.iter().any(|v| matches!(v, FpValue::Double(_))) {
                let f = self.narrow_pair(&v);
                let loss = self.value(format!(
                    "call i1 @inexact_pair(<2 x double> {v}, <2 x float> {f}) strictfp"
                ));
                slow = self.value(format!("or i1 {slow}, {loss}"));
                self.value(format!("bitcast <2 x float> {f} to <2 x i32>"))
            } else {
                let [a, b] = lanes.map(|v| self.single_bits(v));
                self.vector("i32", [&a, &b])
            };
            ("pair", ["<2 x double>", "<2 x i32>"], v, bits)
        };
        writeln!(
            self.code,
            "  call void @psq_store_{name}(ptr %c, ptr %mem, i32 {ea}, {} {v}, {} {bits}, i32 {word}, i1 {slow}, i1 {stack}, i1 {}) strictfp",
            t[0], t[1], self.cold_stores
        )
        .unwrap();
    }
    fn write_slot(&mut self, offset: u32, t: &str, v: &str) {
        assert_eq!(ty(offset), t);
        if offset < 128 {
            self.guards.remove(&(offset / 4));
        }
        self.regs.insert(offset, true);
        self.dirty |= slot(offset);
        self.effects.clobbers |= slot(offset);
        if !self.past_entry_block {
            self.defined |= slot(offset);
        }
        writeln!(self.code, "  store {t} {v}, ptr %r{offset}").unwrap();
    }
    fn compare(&mut self, field: u32, l: &str, r: &str, signed: bool) {
        let pred = if signed { "slt" } else { "ult" };
        let lt = self.value(format!("icmp {pred} i32 {l}, {r}"));
        let eq = self.value(format!("icmp eq i32 {l}, {r}"));
        let v = self.value(format!("select i1 {lt}, i8 8, i8 4"));
        let v = self.value(format!("select i1 {eq}, i8 2, i8 {v}"));
        let so = self.read(708, "i8");
        let v = self.value(format!("or i8 {v}, {so}"));
        self.write(700 + field, "i8", &v);
    }
    fn cr_bit(&mut self, bit: u32) -> String {
        let cr = self.read(700 + bit / 4, "i8");
        let v = self.value(format!("lshr i8 {cr}, {}", 3 - bit % 4));
        self.value(format!("and i8 {v}, 1"))
    }
    fn cond(&mut self, i: Insn) -> Option<String> {
        if i.op() == 18 {
            return None;
        }
        let bo = i.bo();
        let mut pred = None;
        if bo & 4 == 0 {
            let ctr = self.read(644, "i32");
            let v = self.value(format!("sub i32 {ctr}, 1"));
            self.write(644, "i32", &v);
            pred = Some(self.value(format!(
                "icmp {} i32 {v}, 0",
                if bo & 2 == 0 { "ne" } else { "eq" }
            )));
        }
        if bo & 16 == 0 {
            let cr = self.read(700 + i.bi() / 4, "i8");
            let bit = self.value(format!("and i8 {cr}, {}", 8 >> (i.bi() % 4)));
            let test = self.value(format!(
                "icmp {} i8 {bit}, 0",
                if bo & 8 == 0 { "eq" } else { "ne" }
            ));
            pred = Some(if let Some(p) = pred {
                self.value(format!("and i1 {p}, {test}"))
            } else {
                test
            });
        }
        pred
    }
    fn poll(&mut self, pc: u32) {
        self.poll_label(pc, "");
    }
    fn poll_label(&mut self, pc: u32, tag: &str) {
        self.effects = Effects::ALL;
        self.polls += 1;
        let p = self.ptr(712);
        let att = self.value(format!("load atomic i8, ptr {p} monotonic, align 1"));
        let test = self.value(format!("icmp ne i8 {att}, 0"));
        writeln!(
            self.code,
            "  br i1 {test}, label %interrupt{pc}{tag}, label %resume{pc}{tag}, !prof !0\ninterrupt{pc}{tag}:"
        )
        .unwrap();
        self.sync(false);
        writeln!(
            self.code,
            "  call void @ppc_interrupt(ptr %c, i32 {pc}) strictfp"
        )
        .unwrap();
        self.sync(true);
        writeln!(self.code, "  br label %resume{pc}{tag}\nresume{pc}{tag}:").unwrap();
        self.joins = true;
    }
    /// Leaves for the function whose address is in CTR.
    fn tail_indirect(&mut self, pc: u32, polls: bool) {
        let ctr = self.read(644, "i32");
        if polls {
            let back = self.value(format!("icmp ule i32 {ctr}, {pc}"));
            writeln!(
                self.code,
                "  br i1 {back}, label %ipoll{pc}, label %igo{pc}, !prof !0\nipoll{pc}:"
            )
            .unwrap();
            self.poll_label(pc, "_i");
            writeln!(self.code, "  br label %igo{pc}\nigo{pc}:").unwrap();
        }
        self.tail = true;
        self.effects = Effects::ALL;
        self.sync(false);
        let target = self.value(format!("call ptr @ir_lookup(i32 {ctr}) strictfp"));
        writeln!(
            self.code,
            "  musttail call void {target}(ptr %c) strictfp\n  ret void"
        )
        .unwrap();
    }
    fn tail(&mut self, name: String) {
        self.tail = true;
        self.sync(false);
        writeln!(
            self.code,
            "  musttail call void @{name}(ptr %c) strictfp\n  ret void"
        )
        .unwrap();
        self.refs.insert(name);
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
    fn round(&mut self, v: &str) -> String {
        let f=self.value(format!("call float @llvm.experimental.constrained.fptrunc.f32.f64(double {v}, metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp"));
        let wide=self.value(format!("call double @llvm.experimental.constrained.fpext.f64.f32(float {f}, metadata !\"fpexcept.ignore\") strictfp"));
        self.rounded = Some((wide.clone(), f));
        wide
    }
    fn address(&mut self, addr: Address) -> String {
        let (a, rhs) = match addr {
            Address::AbsCore(v) | Address::AbsNormal(v) => return v.to_string(),
            Address::StackR1(d) => (1, d.to_string()),
            Address::RegDisp(a, d) => (a, d.to_string()),
            Address::Indexed(a, b) => (a, self.read(b * 4, "i32")),
        };
        if a == 0 {
            return rhs;
        }
        let l = self.read(a * 4, "i32");
        self.value(format!("add i32 {l}, {rhs}"))
    }
    /// Map the initial address once, as in lmw/stmw. Keep wrapping, per-core
    /// remapping and individual gather checks in the cold implementation.
    fn multiple(&mut self, pc: u32, addr: Address, first: u32, store: bool) {
        let ea = self.address(addr);
        let boundary = Boundary::Helper(Effects::transfer((u32::MAX << first) as u128, store));
        self.boundary(false, boundary);
        let limit = 0xfc2a0000u32 - 4 * (32 - first);
        let high = self.value(format!("icmp ugt i32 {ea}, {limit}"));
        writeln!(
            self.code,
            "  br i1 {high}, label %slow{pc}, label %fast{pc}, !prof !0\nslow{pc}:"
        )
        .unwrap();
        let mapped = if matches!(addr, Address::StackR1(_)) {
            ea.clone()
        } else {
            self.value(format!("call i32 @ir_core(ptr %c, i32 {ea}) strictfp"))
        };
        writeln!(self.code,"  call void @ir_multiple(ptr %c, i32 {mapped}, i32 {first}, i32 {}) strictfp\n  br label %done{pc}\nfast{pc}:",store as u8).unwrap();
        let ix = self.value(format!("zext i32 {ea} to i64"));
        let base = self.value(format!("getelementptr i8, ptr %mem, i64 {ix}"));
        let mut reg = first;
        while reg < 32 {
            let (t, intrinsic, len) = if reg <= 28 {
                ("<4 x i32>", "v4i32", 4)
            } else {
                ("i32", "i32", 1)
            };
            let ctx = self.ptr(4 * reg);
            let mem = self.value(format!(
                "getelementptr i8, ptr {base}, i64 {}",
                4 * (reg - first)
            ));
            let (from, to) = if store { (ctx, mem) } else { (mem, ctx) };
            let v = self.value(format!("load {t}, ptr {from}, align 1"));
            let v = self.value(format!("call {t} @llvm.bswap.{intrinsic}({t} {v})"));
            writeln!(self.code, "  store {t} {v}, ptr {to}, align 1").unwrap();
            reg += len;
        }
        writeln!(self.code, "  br label %done{pc}\ndone{pc}:").unwrap();
        self.boundary(true, boundary);
    }
    fn extra(&mut self, pc: u32, i: Insn) -> Option<()> {
        let (d, a, b, x) = (i.d(), i.a(), i.b(), i.xo());
        let op = i.op();
        let g = |s: &mut Self, n: u32| s.read(4 * n, "i32");
        let fp = |s: &mut Self, n: u32| s.read(128 + 8 * n, "double");
        match op {
            10 | 11 | 31 if op != 31 || matches!(x, 0 | 32) => {
                let l = g(self, a);
                let r = match op {
                    10 => i.uimm().to_string(),
                    11 => i.simm().to_string(),
                    _ => g(self, b),
                };
                self.compare(i.crf(), &l, &r, op == 11 || op == 31 && x == 0)
            }
            12 | 13 | 8 => {
                let l = g(self, a);
                let v = if op == 8 {
                    self.value(format!("sub i32 {}, {l}", i.simm()))
                } else {
                    self.value(format!("add i32 {l}, {}", i.simm()))
                };
                let ca = if op == 8 {
                    self.value(format!("icmp uge i32 {}, {l}", i.simm()))
                } else {
                    self.value(format!("icmp ult i32 {v}, {l}"))
                };
                let ca = self.value(format!("zext i1 {ca} to i8"));
                self.write(710, "i8", &ca);
                self.write(4 * d, "i32", &v);
                if op == 13 {
                    self.compare(0, &v, "0", true)
                }
            }
            19 if x == 150 => self.code.push_str("  fence acquire\n"),
            19 if x == 0 => {
                let v = self.read(700 + a / 4, "i8");
                self.write(700 + d / 4, "i8", &v);
            }
            19 if x == 193 && a == b => {
                let off = 700 + d / 4;
                let cr = self.read(off, "i8");
                let v = self.value(format!("and i8 {cr}, {}", 15 ^ (8 >> (d % 4))));
                self.write(off, "i8", &v);
            }
            19 if matches!(x, 33 | 129 | 193 | 225 | 257 | 289 | 417 | 449) => {
                let l = self.cr_bit(a);
                let mut r = self.cr_bit(b);
                if matches!(x, 129 | 417) {
                    r = self.value(format!("xor i8 {r}, 1"));
                }
                let kind = match x {
                    129 | 225 | 257 => "and",
                    193 | 289 => "xor",
                    _ => "or",
                };
                let mut v = self.value(format!("{kind} i8 {l}, {r}"));
                if matches!(x, 33 | 225 | 289) {
                    v = self.value(format!("xor i8 {v}, 1"));
                }
                let bit = self.value(format!("shl i8 {v}, {}", 3 - d % 4));
                let off = 700 + d / 4;
                let cr = self.read(off, "i8");
                let rest = self.value(format!("and i8 {cr}, {}", 15 ^ (8 >> (d % 4))));
                let v = self.value(format!("or i8 {rest}, {bit}"));
                self.write(off, "i8", &v);
            }
            31 if x == 19 => {
                let mut v = "0".to_string();
                for field in 0..8 {
                    let cr = self.read(700 + field, "i8");
                    let cr = self.value(format!("zext i8 {cr} to i32"));
                    let cr = self.value(format!("shl i32 {cr}, {}", 28 - 4 * field));
                    v = self.value(format!("or i32 {v}, {cr}"));
                }
                self.write(4 * d, "i32", &v);
            }
            31 if x == 144 => {
                for field in (0..8).filter(|field| (i.0 >> 12) & (0x80 >> field) != 0) {
                    let v = g(self, d);
                    let v = self.value(format!("lshr i32 {v}, {}", 28 - 4 * field));
                    let v = self.value(format!("trunc i32 {v} to i8"));
                    let v = self.value(format!("and i8 {v}, 15"));
                    self.write(700 + field, "i8", &v);
                }
            }
            31 if x == 339 && i.spr() == 9 => {
                let v = self.read(644, "i32");
                self.write(4 * d, "i32", &v);
            }
            31 if x == 339 && i.spr() == 1 => {
                let mut v = "0".to_string();
                // SO, OV, CA and the string byte count
                for (off, shift) in [(708, 31), (709, 30), (710, 29), (711, 0)] {
                    let byte = self.read(off, "i8");
                    let byte = self.value(format!("zext i8 {byte} to i32"));
                    let byte = self.value(format!("shl i32 {byte}, {shift}"));
                    v = self.value(format!("or i32 {v}, {byte}"));
                }
                self.write(4 * d, "i32", &v);
            }
            31 if x == 467 && i.spr() == 1 => {
                let v = g(self, d);
                for (off, shift, mask) in [(708, 31, 1), (709, 30, 1), (710, 29, 1), (711, 0, 127)]
                {
                    let bits = self.value(format!("lshr i32 {v}, {shift}"));
                    let bits = self.value(format!("and i32 {bits}, {mask}"));
                    let byte = self.value(format!("trunc i32 {bits} to i8"));
                    self.write(off, "i8", &byte);
                }
            }
            // The GQRs and their user-mode copies, from 896.
            31 if matches!(x, 339 | 467) && matches!(i.spr(), 896..=903 | 912..=919) => {
                let gqr = self.ptr(652 + 4 * (i.spr() & 7));
                if x == 339 {
                    let v = self.value(format!("load i32, ptr {gqr}"));
                    self.write(4 * d, "i32", &v);
                } else {
                    let v = g(self, d);
                    writeln!(self.code, "  store i32 {v}, ptr {gqr}").unwrap();
                }
            }
            31 if x == 371 && matches!(i.spr(), 268 | 269) => {
                let mut v = self.value("call i64 @ppc_timebase() strictfp".into());
                if i.spr() == 269 {
                    v = self.value(format!("lshr i64 {v}, 32"));
                }
                let v = self.value(format!("trunc i64 {v} to i32"));
                self.write(4 * d, "i32", &v);
            }
            // dcbz, and dcbz_l under opcode 4
            4 | 31 if x == 1014 => {
                let raw = self.address(Address::Indexed(a, b));
                let ea = self.value(format!("call i32 @ir_core(ptr %c, i32 {raw}) strictfp"));
                let line = self.value(format!("and i32 {ea}, -32"));
                let ix = self.value(format!("zext i32 {line} to i64"));
                let p = self.value(format!("getelementptr i8, ptr %mem, i64 {ix}"));
                writeln!(
                    self.code,
                    "  store <32 x i8> zeroinitializer, ptr {p}, align 1"
                )
                .unwrap();
            }
            // Cache hints and flushes: the host keeps guest memory coherent.
            31 if matches!(x, 54 | 86 | 246 | 278 | 470 | 982) => {}
            31 if matches!(x, 598 | 854) => self.code.push_str("  fence seq_cst\n"),
            20 | 21 | 23 | 28 | 29 => {
                let l = g(self, d);
                let mut v = if op >= 28 {
                    self.value(format!("and i32 {l}, {}", i.uimm() << ((op & 1) * 16)))
                } else {
                    let n = if op == 23 { g(self, b) } else { b.to_string() };
                    let rot = self.value(format!(
                        "call i32 @llvm.fshl.i32(i32 {l}, i32 {l}, i32 {n})"
                    ));
                    self.value(format!("and i32 {rot}, {}", ppc::mask(i.c(), x & 31)))
                };
                if op == 20 {
                    let old = g(self, a);
                    let old = self.value(format!("and i32 {old}, {}", !ppc::mask(i.c(), x & 31)));
                    v = self.value(format!("or i32 {old}, {v}"));
                }
                self.write(a * 4, "i32", &v);
                if op >= 28 || i.rc() {
                    self.compare(0, &v, "0", true)
                }
            }
            31 if matches!(
                x,
                87 | 119 | 215 | 247 | 279 | 311 | 343 | 375 | 407 | 439 | 534 | 662 | 790 | 918
            ) =>
            {
                let form = match x {
                    343 | 375 => Form::Signed,
                    534 | 662 | 790 | 918 => Form::Reversed,
                    _ => Form::Plain,
                };
                self.memory(
                    pc,
                    Op::Memory {
                        addr: Address::Indexed(a, b),
                        reg: d,
                        store: matches!(x, 215 | 247 | 407 | 439 | 662 | 918),
                        width: match x {
                            87 | 119 | 215 | 247 => 8,
                            534 | 662 => 32,
                            _ => 16,
                        },
                        float: false,
                        update: matches!(x, 119 | 247 | 311 | 375 | 439).then_some(a),
                    },
                    form,
                );
            }
            31 if x == 983 => {
                let ea = self.address(Address::Indexed(a, b));
                let v = fp(self, d);
                let bits = self.value(format!("bitcast double {v} to i64"));
                let low = self.value(format!("and i64 {bits}, 4294967295"));
                writeln!(
                    self.code,
                    "  call void @ir_store(ptr %c, ptr %mem, i32 {ea}, i64 {low}, i32 32, i1 false) strictfp"
                )
                .unwrap();
            }
            31 if matches!(x, 11 | 75 | 459 | 491 | 266 | 40 | 104 | 235) => {
                let l = g(self, a);
                let r = g(self, b);
                let v = match x {
                    104 => self.value(format!("sub i32 0, {l}")),
                    266 => self.value(format!("add i32 {l}, {r}")),
                    40 => self.value(format!("sub i32 {r}, {l}")),
                    235 => self.value(format!("mul i32 {l}, {r}")),
                    11 | 75 => {
                        let ext = if x == 11 { "zext" } else { "sext" };
                        let l = self.value(format!("{ext} i32 {l} to i64"));
                        let r = self.value(format!("{ext} i32 {r} to i64"));
                        let v = self.value(format!("mul i64 {l}, {r}"));
                        let v = self.value(format!("lshr i64 {v}, 32"));
                        self.value(format!("trunc i64 {v} to i32"))
                    }
                    _ => {
                        let mut bad = self.value(format!("icmp eq i32 {r}, 0"));
                        if x == 491 {
                            let min = self.value(format!("icmp eq i32 {l}, -2147483648"));
                            let neg = self.value(format!("icmp eq i32 {r}, -1"));
                            let ov = self.value(format!("and i1 {min}, {neg}"));
                            bad = self.value(format!("or i1 {bad}, {ov}"));
                        }
                        let den = self.value(format!("select i1 {bad}, i32 1, i32 {r}"));
                        let q = self.value(format!(
                            "{} i32 {l}, {den}",
                            if x == 491 { "sdiv" } else { "udiv" }
                        ));
                        self.value(format!("select i1 {bad}, i32 0, i32 {q}"))
                    }
                };
                self.write(4 * d, "i32", &v);
                if i.rc() {
                    self.compare(0, &v, "0", true)
                }
            }
            // Without the overflow forms, whose opcodes are 512 higher.
            31 if matches!(x, 8 | 10 | 136 | 138 | 200 | 202 | 232 | 234) => {
                let mut l = g(self, a);
                let r = match x {
                    200 | 202 => "0".to_string(),
                    232 | 234 => "-1".to_string(),
                    _ => g(self, b),
                };
                let (v, ca) = match x {
                    8 => (
                        self.value(format!("sub i32 {r}, {l}")),
                        self.value(format!("icmp uge i32 {r}, {l}")),
                    ),
                    10 => {
                        let v = self.value(format!("add i32 {l}, {r}"));
                        let ca = self.value(format!("icmp ult i32 {v}, {l}"));
                        (v, ca)
                    }
                    _ => {
                        if matches!(x, 136 | 200 | 232) {
                            l = self.value(format!("xor i32 {l}, -1"));
                        }
                        let l = self.value(format!("zext i32 {l} to i64"));
                        let r = self.value(format!("zext i32 {r} to i64"));
                        let ca = self.read(710, "i8");
                        let ca = self.value(format!("zext i8 {ca} to i64"));
                        let sum = self.value(format!("add i64 {l}, {r}"));
                        let sum = self.value(format!("add i64 {sum}, {ca}"));
                        let v = self.value(format!("trunc i64 {sum} to i32"));
                        let ca = self.value(format!("icmp ugt i64 {sum}, 4294967295"));
                        (v, ca)
                    }
                };
                let ca = self.value(format!("zext i1 {ca} to i8"));
                self.write(710, "i8", &ca);
                self.write(4 * d, "i32", &v);
                if i.rc() {
                    self.compare(0, &v, "0", true)
                }
            }
            31 if matches!(
                x,
                24 | 26 | 28 | 60 | 124 | 284 | 316 | 412 | 444 | 476 | 536 | 792 | 824 | 922 | 954
            ) =>
            {
                let l = g(self, d);
                let v = match x {
                    26 => self.value(format!("call i32 @llvm.ctlz.i32(i32 {l}, i1 false)")),
                    922 | 954 => {
                        let w = if x == 922 { 16 } else { 8 };
                        let v = self.value(format!("trunc i32 {l} to i{w}"));
                        self.value(format!("sext i{w} {v} to i32"))
                    }
                    24 | 536 => {
                        let r = g(self, b);
                        let n = self.value(format!("and i32 {r}, 63"));
                        let n = self.value(format!("zext i32 {n} to i64"));
                        let l = self.value(format!("zext i32 {l} to i64"));
                        let v = self.value(format!(
                            "{} i64 {l}, {n}",
                            if x == 24 { "shl" } else { "lshr" }
                        ));
                        self.value(format!("trunc i64 {v} to i32"))
                    }
                    792 => {
                        // The low half keeps the bits shifted out. From 32 on, it also gets copies of the sign.
                        let r = g(self, b);
                        let n = self.value(format!("and i32 {r}, 63"));
                        let n = self.value(format!("zext i32 {n} to i64"));
                        let wide = self.value(format!("zext i32 {l} to i64"));
                        let wide = self.value(format!("shl i64 {wide}, 32"));
                        let wide = self.value(format!("ashr i64 {wide}, {n}"));
                        let low = self.value(format!("trunc i64 {wide} to i32"));
                        let bits = self.value(format!("icmp ne i32 {low}, 0"));
                        let neg = self.value(format!("icmp slt i32 {l}, 0"));
                        let ca = self.value(format!("and i1 {neg}, {bits}"));
                        let ca = self.value(format!("zext i1 {ca} to i8"));
                        self.write(710, "i8", &ca);
                        let v = self.value(format!("lshr i64 {wide}, 32"));
                        self.value(format!("trunc i64 {v} to i32"))
                    }
                    824 => {
                        let neg = self.value(format!("icmp slt i32 {l}, 0"));
                        let low = self.value(format!("and i32 {l}, {}", (1u32 << b) - 1));
                        let bits = self.value(format!("icmp ne i32 {low}, 0"));
                        let ca = self.value(format!("and i1 {neg}, {bits}"));
                        let ca = self.value(format!("zext i1 {ca} to i8"));
                        self.write(710, "i8", &ca);
                        self.value(format!("ashr i32 {l}, {b}"))
                    }
                    _ => {
                        let mut r = g(self, b);
                        if matches!(x, 60 | 412) {
                            r = self.value(format!("xor i32 {r}, -1"))
                        }
                        let kind = match x {
                            28 | 60 | 476 => "and",
                            284 | 316 => "xor",
                            _ => "or",
                        };
                        let v = self.value(format!("{kind} i32 {l}, {r}"));
                        if matches!(x, 124 | 284 | 476) {
                            self.value(format!("xor i32 {v}, -1"))
                        } else {
                            v
                        }
                    }
                };
                self.write(4 * a, "i32", &v);
                if i.rc() {
                    self.compare(0, &v, "0", true)
                }
            }
            42 | 43 | 46 | 47 | 56 | 57 | 60 | 61 => {
                let disp = if op >= 56 {
                    ((i.0 << 20) as i32 >> 20) as u32
                } else {
                    i.simm()
                };
                let addr = match a {
                    0 if disp >= 0xffffff00 => Address::AbsCore(disp),
                    0 => Address::AbsNormal(disp),
                    1 => Address::StackR1(disp),
                    _ => Address::RegDisp(a, disp),
                };
                if op < 44 {
                    self.memory(
                        pc,
                        Op::Memory {
                            addr,
                            reg: d,
                            store: false,
                            width: 16,
                            float: false,
                            update: (op == 43).then_some(a),
                        },
                        Form::Signed,
                    );
                } else if op < 48 {
                    self.multiple(pc, addr, d, op == 47);
                } else {
                    let raw = self.address(addr);
                    let update = op & 1 != 0;
                    if op >= 60 {
                        self.psq_store(addr, &raw, i.0, update);
                    }
                    let ea = if a == 1 || op >= 60 && !update {
                        raw.clone()
                    } else {
                        self.value(format!("call i32 @ir_core(ptr %c, i32 {raw}) strictfp"))
                    };
                    if op < 60 {
                        self.psq_load(d, &ea, i.0);
                    }
                    if update {
                        self.write(4 * a, "i32", if a == 0 { &ea } else { &raw })
                    }
                }
            }
            63 if matches!(x, 0 | 32) && !i.rc() => {
                let l = self.arithmetic(128 + 8 * a);
                let r = self.arithmetic(128 + 8 * b);
                let v = self.value(format!(
                    "call i32 @ir_compare(ptr %c, double {l}, double {r}) strictfp"
                ));
                let v = self.value(format!("trunc i32 {v} to i8"));
                self.write(700 + i.crf(), "i8", &v);
            }
            63 if matches!(x, 40 | 72 | 136 | 264) && !i.rc() => {
                let mut v = fp(self, b);
                if matches!(x, 136 | 264) {
                    v = self.value(format!("call double @llvm.fabs.f64(double {v})"));
                }
                if matches!(x, 40 | 136) {
                    v = self.value(format!("fneg double {v}"));
                }
                self.write(128 + 8 * d, "double", &v);
            }
            59 | 63 if matches!(x & 31, 18 | 28..=31) && !i.rc() => {
                let l = self.arithmetic(128 + 8 * a);
                let mut r = self.arithmetic(128 + 8 * b);
                let mut v = if x & 31 == 18 {
                    self.value(format!(
                        "call double @ir_div(ptr %c, double {l}, double {r}) strictfp"
                    ))
                } else {
                    let m = self.arithmetic(128 + 8 * i.c());
                    if x & 1 == 0 {
                        r = self.value(format!("fneg double {r}"))
                    }
                    let v = self.value(format!(
                        "call double @fused(double {l}, double {m}, double {r}) strictfp"
                    ));
                    if x & 2 != 0 {
                        self.value(format!("fneg double {v}"))
                    } else {
                        v
                    }
                };
                if op == 59 {
                    v = self.round(&v);
                    self.write(384 + 8 * d, "double", &v)
                }
                self.write(128 + 8 * d, "double", &v);
            }
            59 if x & 31 == 24 && !i.rc() => {
                let r = self.arithmetic(128 + 8 * b);
                let v = self.value(format!(r#"call double @llvm.experimental.constrained.fdiv.f64(double 1.0, double {r}, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp"#));
                let v = self.round(&v);
                self.write(384 + 8 * d, "double", &v);
                self.write(128 + 8 * d, "double", &v);
            }
            63 if x & 31 == 26 && !i.rc() => {
                let r = self.arithmetic(128 + 8 * b);
                let v = self.value(format!(r#"call double @llvm.experimental.constrained.sqrt.f64(double {r}, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp"#));
                let v = self.value(format!(r#"call double @llvm.experimental.constrained.fdiv.f64(double 1.0, double {v}, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp"#));
                self.write(128 + 8 * d, "double", &v);
            }
            // ps_cmp: the first two compare lane 0, the others lane 1. FPSCR and SO stay.
            4 if matches!(x, 0 | 32 | 64 | 96) => {
                let lane = if x < 64 { 128 } else { 384 };
                let l = self.arithmetic(lane + 8 * a);
                let r = self.arithmetic(lane + 8 * b);
                let mut v = "1".to_string();
                for (predicate, bit) in [("oeq", 2), ("ogt", 4), ("olt", 8)] {
                    let test = self.value(format!("fcmp {predicate} double {l}, {r}"));
                    v = self.value(format!("select i1 {test}, i8 {bit}, i8 {v}"));
                }
                self.write(700 + i.crf(), "i8", &v);
            }
            // Indexed quantized loads and stores. The helpers take W and the GQR number where
            // psq_l and psq_st have them.
            4 if matches!(x & 63, 6 | 7 | 38 | 39) => {
                let store = x & 1 != 0;
                let update = x & 32 != 0;
                let word = (if store { 60 } else { 56 }) << 26
                    | d << 21
                    | (i.0 >> 10 & 1) << 15
                    | (i.0 >> 7 & 7) << 12;
                let addr = Address::Indexed(a, b);
                let raw = self.address(addr);
                if store {
                    self.psq_store(addr, &raw, word, update);
                } else {
                    let ea = self.value(format!("call i32 @ir_core(ptr %c, i32 {raw}) strictfp"));
                    self.psq_load(d, &ea, word);
                }
                if update {
                    self.write(4 * a, "i32", &raw);
                }
            }
            4 if matches!(x, 528 | 560 | 592 | 624) && !i.rc() => {
                let l = self.read_fp(128 + 8 * a + if x & 64 != 0 { 256 } else { 0 });
                let r = self.read_fp(128 + 8 * b + if x & 32 != 0 { 256 } else { 0 });
                self.write_fp(128 + 8 * d, l);
                self.write_fp(384 + 8 * d, r);
            }
            4 if x == 72 && !i.rc() => {
                let lanes = self.read_lanes(b);
                for (off, v) in [128, 384].into_iter().zip(lanes) {
                    self.write_fp(off + 8 * d, v);
                }
            }
            4 if matches!(x, 40 | 136 | 264) && !i.rc() => {
                let mut v = self.read_pair(b);
                if x != 40 {
                    v = self.value(format!(
                        "call <2 x double> @llvm.fabs.v2f64(<2 x double> {v})"
                    ));
                }
                if x != 264 {
                    v = self.value(format!("fneg <2 x double> {v}"));
                }
                self.write_pair(d, &v);
            }
            4 if matches!(x & 31, 12..=15 | 18 | 24 | 26 | 28..=31) && !i.rc() => {
                let v = match x & 31 {
                    18 => {
                        let l = self.arithmetic_pair(a);
                        let r = self.arithmetic_pair(b);
                        self.constrained_pair("fdiv", &[&l, &r])
                    }
                    kind @ (24 | 26) => {
                        let mut r = self.arithmetic_pair(b);
                        if kind == 26 {
                            r = self.constrained_pair("sqrt", &[&r]);
                        }
                        self.constrained_pair("fdiv", &["<double 1.0, double 1.0>", &r])
                    }
                    kind => {
                        let l = self.arithmetic_pair(a);
                        let m = if kind < 16 {
                            self.splat(128 + 8 * i.c() + 256 * (kind & 1))
                        } else {
                            self.arithmetic_pair(i.c())
                        };
                        if kind < 14 {
                            self.constrained_pair("fmul", &[&l, &m])
                        } else {
                            let mut r = self.arithmetic_pair(b);
                            if matches!(kind, 28 | 30) {
                                r = self.value(format!("fneg <2 x double> {r}"));
                            }
                            let v = self.value(format!("call <2 x double> @fused_pair(<2 x double> {l}, <2 x double> {m}, <2 x double> {r}) strictfp"));
                            if kind >= 30 {
                                self.value(format!("fneg <2 x double> {v}"))
                            } else {
                                v
                            }
                        }
                    }
                };
                self.write_rounded_pair(d, &v);
            }
            _ => return None,
        }
        Some(())
    }
    fn integer(&mut self, pc: u32, op: Op) {
        match op {
            Op::Alu(kind, d, l, r) => {
                let l = self.arg(l);
                let r = self.arg(r);
                let v = self.value(format!("{} i32 {l}, {r}", mnemonic(kind)));
                self.write(d * 4, "i32", &v);
            }
            Op::Rotate {
                dst,
                src,
                shift,
                mask,
            } => {
                let v = self.read(src * 4, "i32");
                let v = self.value(format!(
                    "call i32 @llvm.fshl.i32(i32 {v}, i32 {v}, i32 {shift})"
                ));
                let v = self.value(format!("and i32 {v}, {mask}"));
                self.write(dst * 4, "i32", &v);
            }
            Op::Memory { .. } => self.memory(pc, op, Form::Plain),
            _ => unreachable!(),
        }
    }
    fn float(&mut self, op: Op) {
        match op {
            Op::Float {
                kind,
                dst,
                left,
                right,
                single,
                paired: false,
            } => {
                let l = self.arithmetic(128 + 8 * left);
                let r = self.arithmetic(128 + 8 * right);
                let v=self.value(format!("call double @llvm.experimental.constrained.f{}.f64(double {l}, double {r}, metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp",mnemonic(kind)));
                let v = if single { self.round(&v) } else { v };
                self.write(128 + 8 * dst, "double", &v);
                if single {
                    self.write(384 + 8 * dst, "double", &v)
                }
            }
            Op::Float {
                kind,
                dst,
                left,
                right,
                ..
            } => {
                let l = self.arithmetic_pair(left);
                let r = self.arithmetic_pair(right);
                let v = self.constrained_pair(&format!("f{}", mnemonic(kind)), &[&l, &r]);
                self.write_rounded_pair(dst, &v);
            }
            Op::Select {
                dst,
                test,
                yes,
                no,
                paired: false,
            } => {
                let test = self.arithmetic(128 + 8 * test);
                let yes = self.read(128 + 8 * yes, "double");
                let no = self.read(128 + 8 * no, "double");
                let ge = self.value(format!("fcmp oge double {test}, 0.0"));
                let v = self.value(format!("select i1 {ge}, double {yes}, double {no}"));
                self.write(128 + 8 * dst, "double", &v);
            }
            Op::Select {
                dst, test, yes, no, ..
            } => {
                let test = self.arithmetic_pair(test);
                let yes = self.read_pair(yes);
                let no = self.read_pair(no);
                let ge = self.value(format!("fcmp oge <2 x double> {test}, zeroinitializer"));
                let v = self.value(format!(
                    "select <2 x i1> {ge}, <2 x double> {yes}, <2 x double> {no}"
                ));
                self.write_pair(dst, &v);
            }
            Op::PairSum {
                dst,
                left,
                right,
                copy,
                sum_lane,
            } => {
                // Both input lanes can alias the destination.
                let a = self.arithmetic(128 + 8 * left);
                let b = self.arithmetic(384 + 8 * right);
                let other = 128 + 256 * (1 - sum_lane);
                let c = self.read(other + 8 * copy, "double");
                let sum = self.value(format!(r#"call double @llvm.experimental.constrained.fadd.f64(double {a}, double {b}, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp"#));
                let v = self.vector(
                    "double",
                    if sum_lane == 0 {
                        [&sum, &c]
                    } else {
                        [&c, &sum]
                    },
                );
                self.write_rounded_pair(dst, &v);
            }
            Op::Round(d, s) | Op::Convert(d, s, _) => {
                let v = self.read(128 + 8 * s, "double");
                let v = if let Op::Convert(_, _, z) = op {
                    self.value(format!(
                        "call double @ir_convert(double {v}, i32 {}) strictfp",
                        z as u8
                    ))
                } else {
                    let v = self.round(&v);
                    self.write(384 + 8 * d, "double", &v);
                    v
                };
                self.write(128 + 8 * d, "double", &v);
            }
            _ => unreachable!(),
        }
    }
    fn specialize(&mut self, leaf: Leaf, name: &str, helpers: &mut String) {
        let mut callee = Builder::default();
        self.fp |= leaf.fp;
        let attr = if leaf.fp { " strictfp" } else { "" };
        let stores = leaf
            .ops
            .iter()
            .any(|(_, _, op)| matches!(op, Op::Memory { store: true, .. }));
        let mut params = String::from(if stores {
            "ptr noalias %c, ptr %mem"
        } else {
            "ptr noalias %c, ptr noalias %mem"
        });
        let mut args = String::from("ptr %c, ptr %mem");
        for &off in &leaf.live_in {
            let t = ty(off);
            write!(params, ", {t} %in{off}").unwrap();
            write!(args, ", {t} {}", self.read(off, t)).unwrap();
            callee.write_slot(off, t, &format!("%in{off}"));
        }
        writeln!(callee.code, "  br label %L{}", leaf.ops[0].0).unwrap();
        for (pc, i, op) in leaf.ops {
            // Each instruction starts a block, so no local facts cross a join.
            callee.reset_block_facts();
            writeln!(callee.code, "L{pc}:").unwrap();
            match op {
                Op::Return => {
                    callee.code.push_str("  br label %exit\n");
                    continue;
                }
                Op::Branch(Flow::CondReturn) => {
                    let test = callee.cond(i).unwrap();
                    writeln!(
                        callee.code,
                        "  br i1 {test}, label %exit, label %L{}",
                        pc + 4
                    )
                    .unwrap();
                    continue;
                }
                Op::Branch(Flow::Jump(t) | Flow::CondJump(t)) => {
                    if let Some(test) = callee.cond(i) {
                        writeln!(
                            callee.code,
                            "  br i1 {test}, label %L{t}, label %L{}",
                            pc + 4
                        )
                        .unwrap();
                    } else {
                        writeln!(callee.code, "  br label %L{t}").unwrap()
                    }
                    continue;
                }
                Op::Unknown => callee.extra(pc, i).unwrap(),
                Op::Float { .. } | Op::Round(..) => callee.float(op),
                _ => callee.integer(pc, op),
            }
            writeln!(callee.code, "  br label %L{}", pc + 4).unwrap();
        }
        callee.reset_block_facts();
        callee.code.push_str("exit:\n");
        let ret = return_type(&leaf.live_out);
        writeln!(
            helpers,
            "define internal fastcc {ret} @{name}({params}){attr} {{"
        )
        .unwrap();
        for off in callee.regs.keys() {
            writeln!(helpers, "  %r{off} = alloca {}", ty(*off)).unwrap()
        }
        let call = format!("call fastcc {ret} @{name}({args}) strictfp");
        let mut result = "poison".to_string();
        if leaf.live_out.is_empty() {
            writeln!(self.code, "  {call}").unwrap();
            result.clear();
        } else {
            let value = self.value(call);
            for (k, &off) in leaf.live_out.iter().enumerate() {
                let t = ty(off);
                let v = callee.read(off, t);
                let part = if leaf.live_out.len() == 1 {
                    result = v;
                    value.clone()
                } else {
                    result = callee.value(format!("insertvalue {ret} {result}, {t} {v}, {k}"));
                    self.value(format!("extractvalue {ret} {value}, {k}"))
                };
                self.write(off, t, &part);
            }
        }
        writeln!(helpers, "{}  ret {ret} {result}\n}}", callee.code).unwrap();
    }
    // An unchanged base dominates every use up to the next label, transfer,
    // reload or register definition. D-form offsets are signed 16-bit. Reject
    // low bases as well for non-stack accesses that can wrap into the core page.
    fn store_guard(&mut self, addr: Address, ea: &str, update: Option<u32>) -> String {
        let base = match addr {
            Address::StackR1(_) if update.is_none() => 1,
            Address::RegDisp(n, _) if update.is_none() => n,
            _ => return self.value(format!("icmp uge i32 {ea}, 4230610944")),
        };
        if let Some(test) = self.guards.get(&base) {
            return test.clone();
        }
        let r = self.read(base * 4, "i32");
        let test = if base == 1 {
            let start = 0xfc2a0000u32 - 0x20000;
            let rel = self.value(format!("sub i32 {r}, {start}"));
            self.value(format!("icmp ult i32 {rel}, {}", 0x60000 + 2 * 0x20000))
        } else {
            let rel = self.value(format!("sub i32 {r}, 32768"));
            self.value(format!("icmp uge i32 {rel}, {}", 0xfc2a0000u32 - 65536))
        };
        self.guards.insert(base, test.clone());
        test
    }
    fn memory(&mut self, pc: u32, op: Op, form: Form) {
        let Op::Memory {
            addr,
            reg,
            store,
            width,
            float,
            update,
        } = op
        else {
            unreachable!()
        };
        let ea = self.address(addr);
        let stack = matches!(addr, Address::StackR1(_));
        let off = if float { 128 + 8 * reg } else { 4 * reg };
        let ty = if float { "double" } else { "i32" };
        let mut bits = String::new();
        if store {
            let v = if float && width == 32 {
                let v = self.read_fp(off);
                self.single_bits(v)
            } else {
                self.read(off, ty)
            };
            bits = match (float, width) {
                (true, 64) => self.value(format!("bitcast double {v} to i64")),
                (false, 8 | 16) => self.value(format!("trunc i32 {v} to i{width}")),
                _ => v,
            };
            if form == Form::Reversed {
                bits = self.value(format!(
                    "call i{width} @llvm.bswap.i{width}(i{width} {bits})"
                ));
            }
        }
        let mapped = if store {
            let high = self.store_guard(addr, &ea, update);
            writeln!(
                self.code,
                "  br i1 {high}, label %slow{pc}, label %fast{pc}, !prof !0\nslow{pc}:"
            )
            .unwrap();
            if self.cold_stores || (stack && update.is_none()) {
                let kind = if stack { "stack" } else { "cold" };
                writeln!(
                    self.code,
                    "  call preserve_allcc void @{kind}_store{width}(ptr %c, i32 {ea}, i{width} {bits}) strictfp"
                )
            } else {
                let wide = if width == 64 {
                    bits.clone()
                } else {
                    self.value(format!("zext i{width} {bits} to i64"))
                };
                writeln!(
                    self.code,
                    "  call void @ir_store(ptr %c, ptr %mem, i32 {ea}, i64 {wide}, i32 {width}, i1 {stack}) strictfp"
                )
            }
            .unwrap();
            writeln!(self.code, "  br label %done{pc}\nfast{pc}:").unwrap();
            ea.clone()
        } else if matches!(addr, Address::StackR1(_) | Address::AbsNormal(_)) {
            ea.clone()
        } else {
            self.value(format!("call i32 @ir_core(ptr %c, i32 {ea}) strictfp"))
        };
        let ix = self.value(format!("zext i32 {mapped} to i64"));
        let p = self.value(format!("getelementptr i8, ptr %mem, i64 {ix}"));
        if !store {
            bits = self.value(format!("load i{width}, ptr {p}, align 1"))
        }
        // A reversed load is already in host order.
        if width != 8 && (store || form != Form::Reversed) {
            bits = self.value(format!(
                "call i{width} @llvm.bswap.i{width}(i{width} {bits})"
            ))
        }
        if store {
            writeln!(
                self.code,
                "  store i{width} {bits}, ptr {p}, align 1\n  br label %done{pc}\ndone{pc}:"
            )
            .unwrap();
        } else {
            if float && width == 32 {
                let mut v = FpValue::Loaded { bits, wide: None };
                if !self.replaced(off) || !self.replaced(off + 256) {
                    let double = self.materialize(v.clone());
                    if let FpValue::Loaded { wide, .. } = &mut v {
                        *wide = Some(double);
                    }
                }
                self.write_fp(off, v.clone());
                self.write_fp(off + 256, v);
            } else {
                let v = match (float, width) {
                    (true, 64) => self.value(format!("bitcast i64 {bits} to double")),
                    (false, 8 | 16) => {
                        let extend = if form == Form::Signed { "sext" } else { "zext" };
                        self.value(format!("{extend} i{width} {bits} to i32"))
                    }
                    _ => bits,
                };
                self.write(off, ty, &v);
            }
        }
        if let Some(a) = update {
            // Without a base register, C maps the constant before it writes it back.
            let ea = if matches!(addr, Address::AbsCore(_)) {
                self.value(format!("call i32 @ir_core(ptr %c, i32 {ea}) strictfp"))
            } else {
                ea
            };
            self.write(a * 4, "i32", &ea)
        }
    }
}

fn mnemonic(kind: Binary) -> &'static str {
    match kind {
        Binary::Add => "add",
        Binary::Sub => "sub",
        Binary::Mul => "mul",
        Binary::And => "and",
        Binary::Or => "or",
        Binary::Xor => "xor",
    }
}

// Which FP lanes will be replaced before any control transfer or helper
// observing the full context? A local read still gets the SSA value.
fn replaced_lanes(program: &Program<'_>, f: &Function) -> BTreeMap<u32, u64> {
    let mut later = 0;
    let mut out = BTreeMap::new();
    for &pc in f.body.iter().rev() {
        let i = Insn(program.word(pc).unwrap());
        let insn = Instruction::decode(i.0, pc);
        let writes = match insn.op {
            Op::Return | Op::Branch(_) | Op::Bdnz(_) | Op::Syscall => {
                later = 0;
                0
            }
            Op::Unknown => match i.op() {
                46 | 47 => {
                    later = 0;
                    0
                }
                // ps_cmp, dcbz_l and the indexed quantized stores write no FP register.
                4 if matches!(i.xo(), 0 | 32 | 64 | 96 | 1014) || matches!(i.xo() & 63, 7 | 39) => {
                    0
                }
                4 | 56 | 57 | 59 => (1u64 << i.d()) | (1u64 << (i.d() + 32)),
                63 if !matches!(i.xo(), 0 | 32) => 1u64 << i.d(),
                _ => 0,
            },
            _ => (insn.writes.0 >> 32) as u64,
        };
        if later & writes != 0 {
            out.insert(pc, later & writes);
        }
        later |= writes;
        if pc == f.entry || f.labels.contains(&pc) {
            later = 0
        }
    }
    out
}

pub fn lower(
    program: &Program<'_>,
    f: &Function,
    polls: bool,
    prefix: &str,
    can_call: impl Fn(u32) -> bool,
    can_specialize: impl Fn(u32) -> bool,
) -> Option<Body> {
    let entry = f.entry;
    if !f.body.contains(&entry) {
        return None;
    }
    let mut b = Builder::default();
    b.cold_stores =
        !prefix.eq_ignore_ascii_case("mod_gx2_") && !prefix.eq_ignore_ascii_case("gx2_");
    let mut helpers = String::new();
    b.boundary(true, Boundary::Entry);
    writeln!(b.code, "  br label %L{entry}").unwrap();
    let replaced = replaced_lanes(program, f);
    let mut fall = None;
    for &pc in &f.body {
        let i = Insn(program.word(pc)?);
        b.replaced = replaced.get(&pc).copied().unwrap_or_default();
        let op = Instruction::decode(i.0, pc).op;
        b.fp |= matches!(i.op(), 4 | 48..=63) || matches!(op, Op::Memory { float: true, .. });
        let next = pc + 4;
        let label = pc == entry || f.labels.contains(&pc);
        if let Some(prev) = fall
            && prev != pc
        {
            return None;
        }
        let transfer = matches!(op, Op::Branch(_) | Op::Bdnz(_) | Op::Return);
        if label || transfer {
            b.past_entry_block |= pc != entry || transfer;
            b.reset_block_facts();
        }
        if label {
            if fall.is_some() {
                writeln!(b.code, "  br label %L{pc}").unwrap()
            }
            writeln!(b.code, "L{pc}:").unwrap();
            // The entry also joins when lower blocks come first: the arguments passed in
            // registers are dirty there, whatever those blocks stored.
            b.joins = f.body.first() != Some(&pc) || f.labels.contains(&pc);
        } else if fall.is_none() {
            return None;
        }
        fall = Some(next);
        let import = program
            .rpx
            .import_branches
            .get(&pc)
            .map(|id| format!("imp_{prefix}{id}"));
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
                    set_bit as u8
                )
                .unwrap();
            }
            Op::Branch(Flow::IndirectCall) => {
                if program.rpx.landing_pads.contains_key(&pc) {
                    return None;
                }
                // bclrl goes to the LR from before the call sets it.
                let lr = (i.xo() == 16).then(|| b.read(640, "i32"));
                b.write(640, "i32", &next.to_string());
                let pred = b.cond(i);
                if let Some(ref test) = pred {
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
                writeln!(b.code, "  call void {target}(ptr %c) strictfp").unwrap();
                b.sync(true);
                if pred.is_some() {
                    writeln!(b.code, "  br label %skip{pc}\nskip{pc}:").unwrap();
                    b.joins = true;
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
                        b.poll_label(pc, &format!("_{case}"));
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
                        b.poll_label(pc, "_def");
                        writeln!(b.code, "  br label %dgo{pc}\ndgo{pc}:").unwrap();
                    }
                    b.effects = Effects::ALL;
                    b.sync(false);
                    let target = b.value(format!("call ptr @ir_lookup(i32 {ctr}) strictfp"));
                    writeln!(b.code, "  call void {target}(ptr %c) strictfp").unwrap();
                    b.sync(true);
                    b.boundary(false, Boundary::Return);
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
                b.tail_indirect(pc, polls);
                if pred.is_some() {
                    writeln!(b.code, "skip{pc}:").unwrap();
                    b.joins = true;
                } else {
                    fall = None;
                }
            }
            Op::Reservation(addr, d, store) => {
                let ea = b.address(addr);
                if store {
                    let v = b.read(4 * d, "i32");
                    let eq = b.value(format!(
                        "call i8 @ir_conditional(ptr %c, ptr %mem, i32 {ea}, i32 {v}) strictfp"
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
            Op::Branch(Flow::Call(t))
                if import.is_none()
                    && t != next
                    && can_specialize(t)
                    && program.entries.contains(&t)
                    && !program.rpx.landing_pads.contains_key(&pc)
                    && let Some(leaf) = Leaf::analyze(program, t) =>
            {
                b.write(640, "i32", &next.to_string());
                b.specialize(leaf, &format!("leaf_{entry}_{pc}"), &mut helpers);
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
                b.write(644, "i32", &v)
            }
            Op::Branch(Flow::Call(t) | Flow::CondCall(t)) => {
                if program.rpx.landing_pads.contains_key(&pc) {
                    return None;
                }
                b.write(640, "i32", &next.to_string());
                let pred = b.cond(i);
                if import.is_some() || t != next {
                    if import.is_none() && (!can_call(t) || !program.entries.contains(&t)) {
                        return None;
                    }
                    if let Some(ref test) = pred {
                        writeln!(
                            b.code,
                            "  br i1 {test}, label %call{pc}, label %skip{pc}\ncall{pc}:"
                        )
                        .unwrap()
                    }
                    let boundary = if import.is_some() {
                        b.effects = Effects::ALL;
                        Boundary::Full
                    } else {
                        Boundary::Direct(t)
                    };
                    b.boundary(false, boundary);
                    if let Some(name) = import {
                        writeln!(b.code, "  call void @{name}(ptr %c) strictfp").unwrap();
                        b.refs.insert(name);
                    }
                    b.boundary(true, boundary);
                    if pred.is_some() {
                        writeln!(b.code, "  br label %skip{pc}\nskip{pc}:").unwrap();
                        b.joins = true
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
                    .unwrap()
                }
                let target = match ppc::flow(i.0, pc) {
                    Flow::Jump(t) | Flow::CondJump(t) => Some(t),
                    _ => {
                        if !program.rpx.landing_pads.is_empty()
                            && program.word(pc.wrapping_sub(4)) == Some(0x7c215214)
                        {
                            return None;
                        }
                        program.lr_entry(f, pc)
                    }
                };
                if let Some(name) = import {
                    if polls {
                        b.poll(pc)
                    }
                    b.tail(name);
                } else if let Some(t) = target {
                    if t <= pc {
                        let memory = f.body.range(t..=pc).any(|&a| {
                            !matches!(
                                Instruction::decode(program.word(a).unwrap(), a).op,
                                Op::Alu(..) | Op::Rotate { .. } | Op::Bdnz(_) | Op::Mtctr(_)
                            )
                        });
                        if memory {
                            b.code
                                .push_str("  call void asm sideeffect \"\", \"~{memory}\"()\n")
                        }
                        if polls {
                            b.poll(pc);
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
                                    b.code.push_str("  call void @ir_spin() strictfp\n")
                                }
                            }
                        }
                    }
                    if f.labels.contains(&t) && f.body.contains(&t) {
                        writeln!(b.code, "  br label %L{t}").unwrap()
                    } else if program.entries.contains(&t) {
                        b.tail(format!("fn_{t:08X}"))
                    } else {
                        return None;
                    }
                } else {
                    b.boundary(false, Boundary::Return);
                }
                if pred.is_some() {
                    writeln!(b.code, "skip{pc}:").unwrap();
                    b.joins = true
                } else {
                    fall = None
                }
            }
            Op::Unknown => b.extra(pc, i)?,
            _ => return None,
        }
        if fall.is_some() && !f.body.contains(&next) {
            if !program.entries.contains(&next) {
                return None;
            }
            b.tail(format!("fn_{next:08X}"));
            fall = None;
        }
    }
    Some(Body {
        promoted: b.promoted(),
        builder: b,
        helpers,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::rpx::Rpx;
    use std::process::Command;

    // The middle function only calls the inner function. The latter reads
    // r3 and conditionally overwrites r4. Neither may touch the caller's r7.
    const NESTED: &[u32] = &[
        0x38630001, 0x38800011, 0x38e00021, 0x48000011, 0x39040001, 0x39270001, 0x4e800020,
        0x48000009, 0x4e800020, 0x2c030000, 0x41820008, 0x38800009, 0x38a00003, 0x4e800020,
    ];

    #[test]
    fn recursive_call_effects() {
        // Two mutually recursive functions. Each reads and writes a different
        // GPR before its call. A third caller must see both sets of effects.
        let rpx = Rpx::from_code(
            0x13000,
            0x13000,
            &[
                0x48000009, 0x4e800020, 0x38630001, 0x48000009, 0x4e800020, 0x38840001, 0x4bfffff1,
                0x4e800020,
            ],
        );
        let program = Program::analyze(&rpx, &Default::default());
        let mut chunk = Chunk::default();
        for f in &program.functions {
            chunk.add(
                f.entry,
                lower(&program, f, true, "", |_| true, |_| true).unwrap(),
            );
        }
        let direct = Chunk::direct_entries(&[chunk]);
        for target in [0x13008, 0x13014] {
            let sig = &direct.0[&target];
            let e = sig.effects;
            assert_eq!(e.inputs & 0xffff_ffff, slot(12) | slot(16));
            assert_eq!(e.clobbers, slot(12) | slot(16) | slot(640));
            assert_eq!(sig.in_regs, vec![12, 16]);
            assert_eq!(sig.out_regs, vec![12, 16]);
        }
    }

    #[test]
    fn cross_chunk_liveness() {
        let rpx = Rpx::from_code(0x11000, 0x11000, NESTED);
        let program = Program::analyze(&rpx, &Default::default());
        let mut chunks = Vec::new();
        for f in &program.functions {
            let mut chunk = Chunk::default();
            chunk.add(
                f.entry,
                lower(&program, f, true, "", |_| true, |_| true).unwrap(),
            );
            chunks.push(chunk);
        }
        assert_eq!(chunks.len(), 3);
        let resolved = Chunk::direct_entries(&chunks);
        let middle = &resolved.0[&0x1101c];
        assert_ne!(middle.effects.inputs & slot(12), 0);
        assert_ne!(middle.effects.inputs & slot(16), 0);
        assert_ne!(middle.effects.clobbers & slot(16), 0);
        assert_eq!(
            (middle.effects.inputs | middle.effects.clobbers) & slot(28),
            0
        );
        assert_eq!(middle.in_regs, vec![12, 16, 20]);
        assert_eq!(middle.out_regs, vec![16]);
        // Omitting the innermost definition simulates a C fallback.
        let fallback = Chunk::direct_entries(&chunks[..2]);
        assert!(fallback.0[&0x1101c].effects == Effects::ALL);
        let text = chunks.remove(0).finish(&resolved);
        let (before, after) = text.split_once("call fastcc i32 @direct_0001101C").unwrap();
        // r4 (%p16) is passed and returned in registers: only its entry load touches %p16 before the call.
        assert_eq!(before.matches(", ptr %p16\n").count(), 1);
        assert_eq!(before.matches(", ptr %p28\n").count(), 1);
        assert_eq!(text.matches("load i32, ptr %p28\n").count(), 1);
        assert!(after.contains(", ptr %p28\n"));
        // Verify callee-side flushing when a register-passed input reaches a C fallback.
        let rpx_fb = Rpx::from_code(
            0x14000,
            0x14000,
            &[
                0x3860002a, // li r3, 42
                0x48000009, // bl 0x1400c
                0x4e800020, // blr
                0x38830001, // addi r4, r3, 1 (reads r3 locally, does not write r3)
                0x48000009, // bl 0x14018 (omitted -> C fallback)
                0x4e800020, // blr
                0x4e800421, // 0x14018: bctrl (non-leaf omitted target)
                0x4e800020,
            ],
        );
        let prog_fb = Program::analyze(&rpx_fb, &Default::default());
        let mut fb_chunks = Vec::new();
        for f in &prog_fb.functions {
            if f.entry == 0x14018 {
                continue;
            }
            let mut c = Chunk::default();
            c.add(
                f.entry,
                lower(&prog_fb, f, true, "", |_| true, |_| true).unwrap(),
            );
            fb_chunks.push(c);
        }
        let fb_direct = Chunk::direct_entries(&fb_chunks);
        // 0x1400c reads r3 locally, so r3 is passed in a register even with C fallback.
        assert!(fb_direct.0[&0x1400c].in_regs.contains(&12));
        let callee_ir = fb_chunks.remove(1).finish(&fb_direct);
        let (before_fb, _) = callee_ir.split_once("call void @fn_00014018").unwrap();
        // r3 was never written locally, yet must be flushed to %p12 before the C fallback.
        assert!(before_fb.contains("store i32") && before_fb.contains(", ptr %p12\n"));
    }

    /// A block below the entry leaves nothing dirty behind it, but the entry itself still holds
    /// the arguments its caller passed in registers.
    #[test]
    fn entry_above_other_blocks_flushes_register_arguments() {
        let words = [
            0x3860_002a, // 0x15000: li r3, 42
            0x4800_0011, // bl 0x15014
            0x4e80_0020, // blr
            0x4800_001d, // 0x1500c: bl 0x15028
            0x4e80_0020, // blr
            0x3883_0001, // 0x15014: addi r4, r3, 1
            0x4800_0011, // bl 0x15028
            0x2c03_0000, // cmpwi r3, 0
            0x4182_ffec, // beq 0x1500c
            0x4e80_0020, // blr
            0x4e80_0421, // 0x15028: bctrl (omitted, as for a C fallback)
            0x4e80_0020, // blr
        ];
        let rpx = Rpx::from_code(0x15000, 0x15000, &words);
        let program = Program::analyze(&rpx, &Default::default());
        let f = program
            .functions
            .iter()
            .find(|f| f.entry == 0x15014)
            .unwrap();
        assert_eq!(f.body.first(), Some(&0x1500c));
        assert!(!f.labels.contains(&f.entry));
        let mut chunk = Chunk::default();
        for f in program.functions.iter().filter(|f| f.entry != 0x15028) {
            chunk.add(
                f.entry,
                lower(&program, f, true, "", |_| true, |_| true).unwrap(),
            );
        }
        let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
        assert!(direct.0[&0x15014].in_regs.contains(&12));
        let text = chunk.finish(&direct);
        let (_, body) = text.split_once("@direct_00015014(ptr noalias %c").unwrap();
        let (_, entry) = body.split_once(&format!("\nL{}:\n", 0x15014)).unwrap();
        let (before_call, _) = entry.split_once("call void @fn_00015028").unwrap();
        assert!(
            before_call.contains(", ptr %p12\n"),
            "r3 not stored:\n{before_call}"
        );
    }

    #[test]
    fn switches_and_indirect_jumps_lower_to_llvm() {
        // GHS-style inline jump table with the cases 0x1020 and 0x1024.
        let sw_words = [
            0x2803_0001, // 0x1000: cmplwi r3, 1
            0x4181_0020, // 0x1004: bgt 0x1024
            0x3C00_0000, // 0x1008: lis r0, 0x1020@ha
            0x5463_103A, // 0x100c: slwi r3, r3, 2
            0x3000_1020, // 0x1010: addic r0, r0, 0x1020@l
            0x7C03_0214, // 0x1014: add r0, r3, r0
            0x7C09_03A6, // 0x1018: mtctr r0
            ppc::BCTR,   // 0x101c: bctr
            0x4800_0008, // 0x1020: b 0x1028
            0x4800_0004, // 0x1024: b 0x1028
            0x4E80_0020, // 0x1028: blr
        ];
        let mut rpx = Rpx::from_code(0x1000, 0x1000, &sw_words);
        rpx.code_pointers.push(0x1020);
        let program = Program::analyze(&rpx, &Default::default());
        assert_eq!(program.switches[&0x101c], [0x1020, 0x1024]);
        let mut chunk = Chunk::default();
        let f = program
            .functions
            .iter()
            .find(|f| f.entry == 0x1000)
            .unwrap();
        let body = lower(&program, f, true, "", |_| true, |_| true).unwrap();
        assert!(!body.builder.tail);
        chunk.add(f.entry, body);
        let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
        let text = chunk.finish(&direct);
        assert!(text.contains("switch i32 "));
        assert!(text.contains("i32 4128, label %L4128"));
        assert!(text.contains("i32 4132, label %L4132"));
        assert!(text.contains("call ptr @ir_lookup(i32 "));

        // Non-switch bctr tail thunk: mtctr r3; bctr
        let rpx_tail = Rpx::from_code(0x2000, 0x2000, &[0x7c6903a6, ppc::BCTR]);
        let prog_tail = Program::analyze(&rpx_tail, &Default::default());
        assert!(prog_tail.switches.is_empty());
        let mut tchunk = Chunk::default();
        let tf = &prog_tail.functions[0];
        let tbody = lower(&prog_tail, tf, true, "", |_| true, |_| true).unwrap();
        assert!(tbody.builder.tail);
        tchunk.add(tf.entry, tbody);
        let tdirect = Chunk::direct_entries(std::slice::from_ref(&tchunk));
        assert!(!tdirect.0.contains_key(&0x2000));
        let ttext = tchunk.finish(&tdirect);
        assert!(ttext.contains("musttail call void "));
    }

    /// Whether a function with only this instruction and a return stays out of C.
    fn lowers(word: u32) -> bool {
        let rpx = Rpx::from_code(0x1000, 0x1000, &[word, 0x4e800020]);
        let program = Program::analyze(&rpx, &Default::default());
        lower(
            &program,
            &program.functions[0],
            true,
            "",
            |_| true,
            |_| true,
        )
        .is_some()
    }
    fn x_form(op: u32, d: u32, a: u32, b: u32, xo: u32) -> u32 {
        op << 26 | d << 21 | a << 16 | b << 11 | xo << 1
    }
    const LOGIC: [u32; 4] = [124, 284, 412, 476]; // nor, eqv, orc, nand
    const CARRY: [u32; 8] = [8, 10, 136, 138, 200, 202, 232, 234];
    const CR_LOGIC: [u32; 8] = [33, 129, 193, 225, 257, 289, 417, 449];
    // lhax, lhaux, lwbrx, lhbrx, stwbrx, sthbrx
    const INDEXED: [u32; 6] = [343, 375, 534, 790, 662, 918];

    /// mtspr or mfspr of `spr` (XO 467 or 339), and mftb (XO 371).
    fn spr_form(d: u32, spr: u32, xo: u32) -> u32 {
        x_form(31, d, spr & 31, spr >> 5, xo)
    }

    #[test]
    fn time_base_special_registers_and_quantized_instructions_do_not_fall_back_to_c() {
        let mut words = vec![
            spr_form(3, 268, 371),     // mftb
            spr_form(3, 269, 371),     // mftbu
            spr_form(3, 1, 339),       // mfxer
            spr_form(3, 1, 467),       // mtxer
            x_form(31, 0, 3, 4, 1014), // dcbz
            x_form(4, 0, 3, 4, 1014),  // dcbz_l
            x_form(59, 1, 0, 2, 24),   // fres
            x_form(63, 1, 0, 2, 26),   // frsqrte
        ];
        for spr in [896, 903, 912, 919] {
            words.extend([spr_form(3, spr, 339), spr_form(3, spr, 467)]);
        }
        // ps_cmpu0, ps_cmpo0, ps_cmpu1 and ps_cmpo1
        words.extend([0, 32, 64, 96].map(|xo| x_form(4, 4, 1, 2, xo)));
        // psq_lx, psq_stx, psq_lux and psq_stux
        words.extend([6, 7, 38, 39].map(|xo| x_form(4, 1, 3, 4, xo)));
        for word in words {
            assert!(lowers(word), "{word:08x}");
        }
    }

    #[test]
    fn common_instructions_do_not_fall_back_to_c() {
        for xo in LOGIC.into_iter().chain(CARRY).chain([792]) {
            for record in [0, 1] {
                assert!(
                    lowers(x_form(31, 3, 4, 5, xo) | record),
                    "{xo}, record {record}"
                );
            }
        }
        for xo in CR_LOGIC.into_iter().chain([0]) {
            assert!(lowers(x_form(19, 9, 14, 27, xo)), "CR {xo}");
        }
        // The cache hints, sync, eieio and mfcr
        for xo in INDEXED
            .into_iter()
            .chain([54, 86, 246, 278, 470, 982, 598, 854, 19])
        {
            assert!(lowers(x_form(31, 6, 3, 4, xo)), "{xo}");
        }
        for mask in 0..256 {
            assert!(
                lowers(x_form(31, 3, 0, 0, 144) | mask << 12),
                "mtcrf {mask:#x}"
            );
        }
        assert!(lowers(0xacc30006)); // lhau r6, 6(r3)
        assert!(lowers(0x7ca902a6)); // mfctr r5
        assert!(lowers(x_form(63, 1, 0, 2, 136))); // fnabs f1, f2
        // The overflow forms, and the record form that copies FPSCR, stay in C.
        for xo in CARRY {
            assert!(!lowers(x_form(31, 3, 4, 5, xo + 512)), "{xo}");
        }
        assert!(!lowers(x_form(63, 1, 0, 2, 136) | 1));
    }

    #[test]
    fn function_that_saves_cr_keeps_register_arguments() {
        let words = [
            0x48000009, // bl 0x1008
            0x4e800020, // blr
            0x9421fff0, // stwu r1, -16(r1)
            0x7d800026, // mfcr r12
            0x91810008, // stw r12, 8(r1)
            0x7c843014, // addc r4, r4, r6
            0x7c632914, // adde r3, r3, r5
            0x7c6318f8, // not r3, r3
            0x2d030000, // cmpwi cr2, r3, 0
            0x40880008, // bge cr2, 0x102c
            0x7c8420f8, // not r4, r4
            0x60000000, // nop
            0x81810008, // lwz r12, 8(r1)
            0x7d820120, // mtcrf 0x20, r12
            0x38210010, // addi r1, r1, 16
            0x4e800020, // blr
        ];
        let rpx = Rpx::from_code(0x1000, 0x1000, &words);
        let program = Program::analyze(&rpx, &Default::default());
        let mut chunk = Chunk::default();
        for f in &program.functions {
            chunk.add(
                f.entry,
                lower(&program, f, true, "", |_| true, |_| true).unwrap(),
            );
        }
        let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
        let sig = &direct.0[&0x1008];
        assert!(sig.in_regs.starts_with(&[12, 16, 20, 24]) && sig.out_regs == [12, 16]);
        assert!(
            chunk
                .finish(&direct)
                .contains("call fastcc {i32,i32} @direct_00001008(")
        );
    }

    /// Both backends' barriers must reach the machine code, on x86-64 and on ARM64.
    #[test]
    #[ignore = "requires clang, run by check-ppc-diff-llvm"]
    fn llvm_edges_guest_barriers() {
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("barriers")).unwrap();
        let assembly = |target: &str, language: &str, source: &str| {
            let file = scratch.path.join("source");
            std::fs::write(&file, source).unwrap();
            let out = Command::new("clang")
                .args([
                    target,
                    "-O2",
                    "-Wno-override-module",
                    "-S",
                    "-o",
                    "-",
                    "-x",
                    language,
                ])
                .arg(&file)
                .output()
                .unwrap();
            assert!(
                out.status.success(),
                "{}",
                String::from_utf8_lossy(&out.stderr)
            );
            String::from_utf8(out.stdout).unwrap()
        };
        const ARM: &str = "--target=aarch64-linux-gnu";
        const X86: &str = "--target=x86_64-linux-gnu";
        let (sync, eieio, isync) = (0x7c0004ac, 0x7c0006ac, 0x4c00012c);
        let helpers: String = include_str!("../runtime/ppc.h")
            .lines()
            .filter(|line| {
                ["sync", "eieio", "isync"]
                    .iter()
                    .any(|n| line.contains(&format!("void ppc_{n}(")))
            })
            .map(|line| format!("{line}\n"))
            .collect();
        let c = |word| {
            format!(
                "{helpers}void f(void) {{ {} }}\n",
                ppc::translate(word, 0).unwrap()
            )
        };
        assert!(assembly(ARM, "c", &c(sync)).contains("dmb\tish\n"));
        assert!(assembly(ARM, "c", &c(eieio)).contains("dmb\tish\n"));
        assert!(assembly(ARM, "c", &c(isync)).contains("dmb\tishld\n"));
        for word in [sync, eieio] {
            let x86 = assembly(X86, "c", &c(word));
            assert!(x86.contains("mfence") || x86.contains("lock"), "{x86}");
        }

        let llvm = |word| {
            let mut ir = header(true);
            add_function(&mut ir, 0x1000, &[word, 0x4e800020], "");
            ir
        };
        let arm = |word| function(&assembly(ARM, "ir", &llvm(word)), "fn_00001000").to_string();
        assert!(arm(isync).contains("dmb\tishld\n"));
        for word in [sync, eieio] {
            assert!(arm(word).contains("dmb\tish\n"));
            let x86 = assembly(X86, "ir", &llvm(word));
            let x86 = function(&x86, "fn_00001000");
            assert!(x86.contains("mfence") || x86.contains("lock"), "{x86}");
        }
    }

    /// The functions that tests/llvm_edges.c calls.
    fn edges() -> String {
        let mut ir = header(true);
        let blr = 0x4e800020;
        for (entry, words) in [
            (0x1000, vec![0x90830004, 0x80a30004, blr]),
            (0x2000, vec![0x38630001, 0x4200fffc, blr]),
            (0x3000, vec![0x48000009, blr, 0x38630007, blr]),
            (0x4000, vec![0x4e800421, blr]),
            // fctiw f1, f2
            (0x17000, vec![0xfc20101c, blr]),
            // Both sides of the diamond feed a two-result specialized call.
            (
                0x5000,
                vec![
                    0x2c030000, 0x4182000c, 0x38630002, 0x4800000c, 0x38600005, 0x48000004,
                    0x48000009, blr, 0x38a30007, 0x38c50001, blr,
                ],
            ),
            // Skip unreachable words before a tail transfer to an import.
            (0x6000, vec![0x4800000c, 0, 0, 0x48000000]),
            // Seven words exercise one vector and three scalar lanes.
            (0x7000, vec![0xbf230000, 0x4e800020]),
            (0x8000, vec![0xbb230000, 0x4e800020]),
            // psq_st f2, 0(r3) with both lanes and GQR0.
            (0x9000, vec![0xf0430000, blr]),
            // lfs, raw stfs, frsp, stfs, stfd. Preserve both lanes across raw observations.
            (
                0xb000,
                vec![
                    0xc0230000, 0xd0230004, 0xfc400818, 0xd0430008, 0xd8230010, blr,
                ],
            ),
            // stwu r1,-16(r1) followed by two frame-relative stores.
            (0xc000, vec![0x9421fff0, 0x90810010, 0x90a10014, blr]),
            // A branch skips the single result on one path.
            (0xd000, vec![0x48000009, blr, 0x41820008, 0xec22182a, blr]),
            (
                0xe000,
                vec![0x90830000, 0x90a30004, 0x38630008, 0x90830000, blr],
            ),
            // A temporary lfs consumed exclusively by arithmetic.
            (0xf000, vec![0xc0230000, 0xec21182a, 0xd0230004, blr]),
            // ps_sel, fsel, ps_sum0 and ps_sum1 with overlapping operands.
            (
                0x10000,
                vec![0x102208ee, 0xfc8220ee, 0x10a53154, 0x10e739d6, blr],
            ),
            // Store, overwrite and reload the same pair and GPR range.
            (
                0x12000,
                vec![
                    0x38e00021, 0xc0430000, 0xf0430008, 0xc0430004, 0xe0430008, 0x3be0002a,
                    0xbfe30010, 0x3be00000, 0xbbe30010, 0x393f0001, blr,
                ],
            ),
            // stb, sth, stw and stfd through r3, then the matching loads.
            (
                0x13000,
                vec![
                    0x98830000, 0xb0830002, 0x90830004, 0xd8430008, 0x88a30000, 0xa0c30002,
                    0x80e30004, 0xc8630008, blr,
                ],
            ),
            // The same stores through r1.
            (
                0x14000,
                vec![0x98810000, 0xb0810002, 0x90810004, 0xd8410008, blr],
            ),
            // stbu r4, sthu r4 and stfdu f2, each to -16(r1).
            (0x16000, vec![0x9c81fff0, 0xb481fff0, 0xdc41fff0, blr]),
            // cmpwi r3, 0; r4 = 1, 2 or 3 for less, equal or greater; r5 = 1 if bso.
            (
                0x15000,
                vec![
                    0x2c030000, 0x38800001, 0x41800010, 0x38800002, 0x41820008, 0x38800003,
                    0x38a00001, 0x41830008, 0x38a00000, blr,
                ],
            ),
        ] {
            let mut rpx = Rpx::from_code(entry, entry, &words);
            if entry == 0x6000 {
                rpx.import_branches.insert(0x600c, 0);
            }
            let program = Program::analyze(&rpx, &Default::default());
            let f = &program.functions[0];
            let body = lower(&program, f, true, "", |_| true, |_| true).unwrap();
            if entry == 0xd000 {
                assert!(body.builder.code.contains("call fastcc {double,double}"))
            }
            if entry == 0xf000 {
                assert!(
                    !body.builder.code.contains("@widen(") && !body.builder.code.contains("@cut(")
                )
            }
            if entry == 0x2000 {
                assert!(!body.builder.code.contains("~{memory}"));
                assert!(body.builder.code.contains("load atomic"));
            }
            if entry == 0x3000 {
                assert!(lower(&program, f, true, "", |_| false, |_| false).is_none());
            }
            if entry == 0x5000 {
                assert!(body.builder.code.contains("call fastcc {i32,i32}"))
            }
            let mut chunk = Chunk::default();
            chunk.add(entry, body);
            ir.push_str(&chunk.finish(&DirectEntries::default()));
        }
        // Three results exceed the return budget. Exercise a direct bl through
        // the two-argument entry, with the canonical entry still callable.
        let rpx = Rpx::from_code(
            0xa000,
            0xa000,
            &[0x48000009, blr, 0x2c030000, 0x80830000, 0x38a00001, blr],
        );
        let program = Program::analyze(&rpx, &Default::default());
        let mut chunk = Chunk::default();
        for f in &program.functions {
            chunk.add(
                f.entry,
                lower(&program, f, true, "", |_| true, |_| true).unwrap(),
            );
        }
        let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
        let text = chunk.finish(&direct);
        assert!(text.contains("call fastcc i32 @direct_0000A008(ptr %c, ptr %mem, i32"));
        assert!(!text.contains("strictfp"));
        ir.push_str(&text);
        let rpx = Rpx::from_code(0x11000, 0x11000, NESTED);
        let program = Program::analyze(&rpx, &Default::default());
        let mut chunk = Chunk::default();
        for f in &program.functions {
            chunk.add(
                f.entry,
                lower(&program, f, true, "", |_| true, |_| true).unwrap(),
            );
        }
        let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
        ir.push_str(&chunk.finish(&direct));
        ir
    }

    /// f1 = f2 op f3 and f4, for the operations that take whole pairs.
    fn paired(xo: u32) -> u32 {
        4 << 26 | 1 << 21 | 2 << 16 | 4 << 11 | 3 << 6 | xo << 1
    }
    const PSQ_L: u32 = 0xe0230000; // psq_l f1, 0(r3), 0, qr0
    const PSQ_ST: u32 = 0xf0230000; // psq_st f1, 0(r3), 0, qr0

    /// Each function works on one pair, with the x86-64 and ARM64 instructions that do so at once.
    fn pairs() -> Vec<(
        u32,
        Vec<u32>,
        &'static [&'static str],
        &'static [&'static str],
    )> {
        const ROUND: [&str; 2] = ["vcvtpd2ps\t", "vcvtps2pd\t"];
        let blr = 0x4e800020;
        vec![
            (
                0x30000,
                vec![paired(21), blr],
                &["vaddpd\t", ROUND[0], ROUND[1]],
                &["fadd\tv", "fcvtn\tv", "fcvtl\tv"],
            ),
            (
                0x31000,
                vec![paired(20), blr],
                &["vsubpd\t", ROUND[0]],
                &["fsub\tv", "fcvtn\tv"],
            ),
            (
                0x32000,
                vec![paired(25), blr],
                &["vmulpd\t", ROUND[0]],
                &["fmul\tv", "fcvtn\tv"],
            ),
            (
                0x33000,
                vec![paired(12), blr],
                &["vmulpd\t", ROUND[0]],
                &["fmul\tv", "fcvtn\tv"],
            ),
            (
                0x34000,
                vec![paired(13), blr],
                &["vmulpd\t", ROUND[0]],
                &["fmul\tv", "fcvtn\tv"],
            ),
            (
                0x35000,
                vec![paired(18), blr],
                &["vdivpd\t", ROUND[0]],
                &["fdiv\tv", "fcvtn\tv"],
            ),
            (
                0x36000,
                vec![paired(26), blr],
                &["vsqrtpd\t", "vdivpd\t"],
                &["fsqrt\tv", "fdiv\tv"],
            ),
            (
                0x37000,
                vec![paired(29), blr],
                &["vfmadd", ROUND[0]],
                &["fmla\tv", "fcvtn\tv"],
            ),
            (
                0x38000,
                vec![paired(14), blr],
                &["vfmadd", ROUND[0]],
                &["fmla\tv", "fcvtn\tv"],
            ),
            (
                0x39000,
                vec![paired(15), blr],
                &["vfmadd", ROUND[0]],
                &["fmla\tv", "fcvtn\tv"],
            ),
            (
                0x3a000,
                vec![paired(28), blr],
                &["vfmsub", ROUND[0]],
                &["fneg\tv", "fmla\tv"],
            ),
            // The negation of the result comes after the operation, which rounds.
            (
                0x3b000,
                vec![paired(31), blr],
                &["vfmadd", "vxorp", ROUND[0]],
                &["fmla\tv", "fneg\tv", "fcvtn\tv"],
            ),
            (
                0x3c000,
                vec![paired(30), blr],
                &["vfmsub", "vxorp", ROUND[0]],
                &["fneg\tv", "fmla\tv", "fneg\tv", "fcvtn\tv"],
            ),
            (
                0x3d000,
                vec![paired(23), blr],
                &["vblendvpd\t"],
                &["fcmge\tv", "bsl\t"],
            ),
            (0x3e000, vec![0x10202050, blr], &["vxorp"], &["fneg\tv"]),
            (0x3f000, vec![0x10202210, blr], &["vandp"], &["fabs\tv"]),
            // psq_l f1; ps_add f1, f1, f1; psq_st f1. The store reuses the rounded singles.
            (
                0x40000,
                vec![PSQ_L, 0x1021082a, PSQ_ST, blr],
                &["vpshufb\t", ROUND[1], "vaddpd\t", ROUND[0], "vpshufb\t"],
                &["rev32\tv", "fcvtl\tv", "fadd\tv", "fcvtn\tv", "rev32\tv"],
            ),
        ]
    }
    fn add_function(ir: &mut String, entry: u32, words: &[u32], prefix: &str) {
        let rpx = Rpx::from_code(entry, entry, words);
        let program = Program::analyze(&rpx, &Default::default());
        let mut chunk = Chunk::default();
        chunk.add(
            entry,
            lower(
                &program,
                &program.functions[0],
                true,
                prefix,
                |_| true,
                |_| true,
            )
            .unwrap(),
        );
        ir.push_str(&chunk.finish(&DirectEntries::default()));
    }
    fn function<'a>(asm: &'a str, name: &str) -> &'a str {
        let (_, body) = asm
            .split_once(&format!("\n{name}:"))
            .unwrap_or_else(|| panic!("no {name}"));
        body.split_once(".size").unwrap().0
    }
    /// The instructions appear in this order, and none of `scalar` appears.
    fn assert_paired(body: &str, instructions: &[&str], scalar: &[&str]) {
        let mut rest = body;
        for instruction in instructions {
            let at = rest
                .find(instruction)
                .unwrap_or_else(|| panic!("no {instruction}:\n{body}"));
            rest = &rest[at + instruction.len()..];
        }
        for instruction in scalar {
            assert!(!body.contains(instruction), "{instruction}:\n{body}");
        }
    }

    /// ARM64 code from the rule that builds bundles, which has to give the IR its ARM64 paths.
    #[test]
    #[ignore = "requires clang, run by check-ppc-diff-llvm"]
    fn llvm_edges_arm64() {
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("llvm-arm64")).unwrap();
        let mut ir = edges();
        for (entry, words) in [
            // fmadd f1, f2, f3, f4; fneg f5, f1
            (0x20000, vec![0xfc2220fa, 0xfca00850, 0x4e800020]),
            // fnmadd f1, f2, f3, f4
            (0x21000, vec![0xfc2220fe, 0x4e800020]),
            // fnmsub f1, f2, f3, f4
            (0x25000, vec![0xfc2220fc, 0x4e800020]),
            // lfs f1, 0(r3); fadds f1, f1, f2
            (0x22000, vec![0xc0230000, 0xec21102a, 0x4e800020]),
            // cntlzw r3, r3; rotlwi r4, r4, 5; isync
            (
                0x23000,
                vec![0x7c630034, 0x5484283e, 0x4c00012c, 0x4e800020],
            ),
            // lwarx r4, 0, r3; stwcx. r4, 0, r3
            (0x24000, vec![0x7c801828, 0x7c80192d, 0x4e800020]),
        ] {
            add_function(&mut ir, entry, &words, "");
        }
        for (entry, words, ..) in pairs() {
            add_function(&mut ir, entry, &words, "");
        }
        std::fs::write(scratch.path.join("edges.ll"), ir).unwrap();
        let runtime = concat!(env!("CARGO_MANIFEST_DIR"), "/runtime");
        let out = Command::new("make")
            .current_dir(&scratch.path)
            .env_remove("MAKEFLAGS")
            .args([
                "-s",
                "-f",
                &format!("{runtime}/recomp.mk"),
                &format!("RUNTIME={runtime}"),
            ])
            // With -S, clang has no use for the rule's -c.
            // Native Linux Clang may outline atomics. Inspect the Armv8-A LL/SC sequence here.
            .arg("OPT=-O2 -S -mno-outline-atomics -Wno-unused-command-line-argument")
            .args([
                "TARGET_MACHINE=aarch64-linux-gnu",
                "MARCH=-march=armv8-a",
                "RPX_INNER=1",
                "edges.o",
            ])
            .output()
            .unwrap();
        let errors = String::from_utf8_lossy(&out.stderr);
        assert!(out.status.success() && errors.is_empty(), "{errors}");
        let asm = std::fs::read_to_string(scratch.path.join("edges.o")).unwrap();
        let body = |name: &str| function(&asm, name);
        // preserve_allcc: the vector registers that a C function may overwrite are saved whole.
        for helper in ["cold_nan", "cold_cut", "cold_store32", "cold_psq_store"] {
            assert!(
                body(helper).contains("stp\tq"),
                "{helper}:\n{}",
                body(helper)
            );
        }
        // fnmadd rounds after the negation; keep the negation after the fused op on both fnmadd and fnmsub.
        for function in ["fn_00020000", "fn_00021000"] {
            let body = body(function);
            let fma = body
                .find("fmadd\t")
                .unwrap_or_else(|| panic!("no fmadd:\n{body}"));
            let neg = body
                .find("fneg\t")
                .unwrap_or_else(|| panic!("no fneg:\n{body}"));
            assert!(fma < neg, "{body}");
            assert!(!body.contains("fnmadd"), "{body}");
        }
        {
            let body = body("fn_00025000");
            // AArch64 fnmsub computes a*b - c, then fneg negates after rounding.
            let fma = body
                .find("fnmsub\t")
                .or_else(|| body.find("fmsub\t"))
                .unwrap_or_else(|| panic!("no fused sub:\n{body}"));
            let neg = body
                .find("fneg\t")
                .unwrap_or_else(|| panic!("no fneg:\n{body}"));
            assert!(fma < neg, "{body}");
        }
        assert!(body("fn_00022000").contains("cold_denormal"));
        for (entry, _, _, instructions) in pairs() {
            let body = body(&format!("fn_{entry:08X}"));
            assert_paired(
                body,
                instructions,
                &["fcvt\t", "fmadd", "fmsub", "fnm", "bl\tfma", "bl\tsqrt"],
            );
        }
        // A pair with a denormal or a NaN takes the slow path.
        let load = body("fn_00040000");
        assert!(
            load.contains("cmhi\tv") && load.contains("cold_widen_pair"),
            "{load}"
        );
        for (function, instructions) in [
            ("fn_00001000", &["rev\t"][..]),
            ("fn_00010000", &["fadd\t", "fcvtn\t"]),
            ("fn_00023000", &["clz\t", "ror\t", "dmb\tishld"]),
            ("fn_00024000", &["ldar\t", "ldaxr\t", "stlxr\t"]),
        ] {
            for instruction in instructions {
                assert!(
                    body(function).contains(instruction),
                    "{instruction}:\n{}",
                    body(function)
                );
            }
        }
    }

    // Use the same ARM64 paths as recomp.mk when linking a native test executable.
    fn native_ir(ir: String) -> String {
        if cfg!(target_arch = "aarch64") {
            ir.replacen(
                "@arm64 = internal unnamed_addr constant i1 false",
                "@arm64 = internal unnamed_addr constant i1 true",
                1,
            )
            .replace("\"target-features\"=\"-vzeroupper\"", "")
        } else {
            ir
        }
    }

    #[test]
    #[ignore = "requires Linux and clang, run by check-ppc-diff-llvm"]
    fn llvm_edges() {
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("llvm-edges")).unwrap();
        let mut ir = edges();
        for (entry, words, ..) in pairs() {
            add_function(&mut ir, entry, &words, "");
        }
        #[cfg(target_arch = "x86_64")]
        ir.push_str(
            r#"
define hidden i32 @check_preserve_all_ymm(ptr noalias %c, ptr %mem, ptr %in, ptr %out, i32 %ea) strictfp {
  %v0 = load <4 x double>, ptr %in, align 32
  %v1 = call <4 x double> asm sideeffect "", "=x,0"(<4 x double> %v0)
  %a = call preserve_allcc double @cold_nan(i32 2139095041) strictfp
  %v2 = call <4 x double> asm sideeffect "", "=x,0"(<4 x double> %v1)
  %b = call preserve_allcc i32 @cold_cut(double 0x3FF0000000000001) strictfp
  %v3 = call <4 x double> asm sideeffect "", "=x,0"(<4 x double> %v2)
  call preserve_allcc void @cold_store32(ptr %c, i32 %ea, i32 3735928559)
  %v4 = call <4 x double> asm sideeffect "", "=x,0"(<4 x double> %v3)
  store <4 x double> %v4, ptr %out, align 32
  %ab = bitcast double %a to i64
  %at = trunc i64 %ab to i32
  %res = xor i32 %at, %b
  ret i32 %res
}
"#,
        );
        let ll = scratch.path.join("edges.ll");
        let exe = scratch.path.join("edges");
        std::fs::write(&ll, native_ir(ir)).unwrap();
        let mut cmd = Command::new("clang");
        cmd.args([
            "-O2",
            "-frounding-math",
            "-ffp-contract=off",
            "-Wno-override-module",
            "-Iruntime",
        ]);
        #[cfg(target_arch = "x86_64")]
        if std::arch::is_x86_feature_detected!("avx2") {
            cmd.arg("-march=x86-64-v3");
        }
        assert!(
            cmd.arg("tests/llvm_edges.c")
                .arg(&ll)
                .arg("-lm")
                .arg("-o")
                .arg(&exe)
                .status()
                .unwrap()
                .success()
        );
        assert!(Command::new(exe).status().unwrap().success());
        #[cfg(target_arch = "x86_64")]
        check_x86_assembly(&ll);
    }

    #[cfg(target_arch = "x86_64")]
    fn check_x86_assembly(ll: &std::path::Path) {
        let asm = Command::new("clang")
            .args([
                "-O2",
                "-march=x86-64-v3",
                "-Wno-override-module",
                "-fPIC",
                "-x",
                "ir",
                "-S",
                "-o",
                "-",
            ])
            .arg(ll)
            .output()
            .unwrap();
        assert!(
            asm.status.success(),
            "{}",
            String::from_utf8_lossy(&asm.stderr)
        );
        let asm_text = String::from_utf8(asm.stdout).unwrap();
        for (entry, _, instructions, _) in pairs() {
            let body = function(&asm_text, &format!("fn_{entry:08X}"));
            assert_paired(
                body,
                instructions,
                &[
                    "addsd", "mulsd", "divsd", "sqrtsd", "sd2ss", "ss2sd", "call",
                ][..if entry == 0x40000 { 6 } else { 7 }],
            );
        }
        for helper in [
            "cold_nan:",
            "cold_cut:",
            "cold_store32:",
            "stack_store32:",
            "cold_psq_store:",
            "cold_psq_load:",
        ] {
            let body = asm_text
                .split_once(helper)
                .unwrap_or_else(|| panic!("missing {helper} in x86-64-v3 assembly"))
                .1
                .split_once(".size")
                .unwrap()
                .0;
            assert!(
                !body.contains("vzeroupper"),
                "{helper} emitted vzeroupper under preserve_allcc:\n{body}"
            );
        }
    }

    /// What comes before the code of both backends in llvm_edges_paired_singles.
    const PAIRS_TEST: &str = r##"#include <stdbool.h>
#include <sys/mman.h>
#define PPC_MEM_BASE 0x200000000ull
#define PPC_GATHER_PIPE 1
#define PPC_BUNDLE_STATE 1
#include "llvm_bridge.h"

// Compilers fold arithmetic on the 1.0 that W sets, and give a zero the sign that rounding to nearest does.
static void psq_l_hidden(double *ps0, double *ps1, uint32_t ea, uint32_t one, uint32_t gqr) {
    psq_l_(ps0, ps1, ea, one, gqr);
    __asm__("" : "+m"(*ps1));
}
#define psq_l_ psq_l_hidden

typedef struct { ppc_func_t *llvm, *c; } Pair;
extern const Pair programs[];
extern const unsigned count;
extern const Pair reg_wrap, reg_ni_denorm, reg_nan_bits, reg_interrupt, reg_psq_r0_update;

static struct { uint32_t ea, value, size; } gathered[2][256];
static unsigned gathers[2], side;
void ppc_gather_store(uint32_t ea, uint64_t value, unsigned size) {
    if (gathers[side] == 256) abort();
    gathered[side][gathers[side]].ea = ea;
    gathered[side][gathers[side]].size = size;
    gathered[side][gathers[side]++].value = (uint32_t)value;
}
static bool interrupt_check;
static double interrupt_seen[2];
void ppc_interrupt(PPCContext *c, uint32_t pc) {
    c->attention = 0;
    if (interrupt_check) {
        interrupt_seen[0] = c->f[1];
        interrupt_seen[1] = c->p1[1];
        c->f[1] = 7.5;
        c->p1[1] = -3.25;
    }
}
ppc_func_t *ppc_lookup_slow(uint32_t addr) { abort(); }
void ppc_unwound(uintptr_t below) {}
void ppc_unsupported(PPCContext *c, uint32_t addr, uint32_t word) { abort(); }

static uint32_t random_state = 1;
static uint32_t next(void) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    return random_state ^= random_state << 5;
}
// Integer loads would turn a NaN that may differ into a number, so their rounds start without any.
static bool numbers;
static uint32_t any_single(void) {
    static const uint32_t edges[] = {0, 0x80000000, 1, 0x80000001, 0x7fffff, 0x800000, 0x80800000, 0x3f800000,
        0xbf800000, 0x3f800001, 0x7f7fffff, 0x7f800000, 0xff800000, 0x7fc00000, 0x7f800001, 0xffc01234};
    const uint32_t kind = next() % 4;
    // Mostly numbers of similar size, so that results are finite and round.
    return kind == 0 ? edges[next() % 16] : kind == 1 ? next() : (next() & 0x81ffffff) | 0x3e000000;
}
static uint32_t single(void) {
    uint32_t bits;
    do bits = any_single();
    while (numbers && (bits & 0x7fffffff) > 0x7f800000);
    return bits;
}
// Which NaN arithmetic returns for two of them depends on the compiler.
static bool same_single(uint32_t a, uint32_t b) {
    return a == b || ((a & 0x7fffffff) > 0x7f800000 && (b & 0x7fffffff) > 0x7f800000);
}
static bool same_double(double a, double b) { return f64_bits(a) == f64_bits(b) || (a != a && b != b); }

int main(void) {
    enum { WINDOW = 64 };
    // Ordinary, up to and inside the gather pipe, after it, and the per-core page.
    static const uint32_t bases[] = {0x4000, 0x4002, 0xfc29ffdc, 0xfc2a0000, 0xfc300000, 0xfffffee0, 0xffffff20};
    uint8_t *mem = mmap((void *)PPC_MEM_BASE, 1ull << 32, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (mem != (void *)PPC_MEM_BASE) return 1;
    for (unsigned n = 0; n < count; n++) {
        for (unsigned round = 0; round < 140; round++) {
            PPCContext start = {.core = 1, .attention = round % 3 == 0, .fpscr = round % 8};
            start.r[3] = bases[round % 7];
            start.r[10] = 4 * (next() % 4);
            static const uint32_t types[] = {0, 4, 5, 6, 7};
            start.gqr[2] = (next() & 0x3f003f00) | types[next() % 5] << 16 | types[next() % 5];
            numbers = start.gqr[2] >> 16 & 4;
            for (unsigned i = 1; i < 6; i++) {
                const bool raw = next() % 8 == 0;
                const double any = bits_f64((uint64_t)next() << 32 | next());
                start.f[i] = raw && (any == any || !numbers) ? any : f32_load_(single());
                start.p1[i] = raw ? 1.0 + 0x1p-30 : f32_load_(single());
            }
            uint8_t *windows[] = {mem + start.r[3] - WINDOW, mem + ppc_ea(&start, 0xffffff00)};
            uint32_t before[WINDOW], after[2][2][WINDOW];
            for (unsigned i = 0; i < WINDOW; i++) before[i] = __builtin_bswap32(single());
            PPCContext end[2];
            for (side = 0; side < 2; side++) {
                gathers[side] = 0;
                for (unsigned w = 0; w < 2; w++) memcpy(windows[w], before, sizeof before);
                end[side] = start;
                ppc_apply_rounding(start.fpscr);
                (side ? programs[n].c : programs[n].llvm)(&end[side]);
                ppc_apply_rounding(0);
                for (unsigned w = 0; w < 2; w++) memcpy(after[side][w], windows[w], sizeof before);
            }
            bool ok = end[0].r[3] == end[1].r[3] && end[0].fpscr == end[1].fpscr && gathers[0] == gathers[1] &&
                      !memcmp(end[0].cr, end[1].cr, sizeof end[0].cr);
            for (unsigned i = 0; i < 32; i++) {
                ok &= same_double(end[0].f[i], end[1].f[i]) && same_double(end[0].p1[i], end[1].p1[i]);
            }
            for (unsigned i = 0; i < 2 * WINDOW; i++) {
                const uint32_t a = after[0][i / WINDOW][i % WINDOW], b = after[1][i / WINDOW][i % WINDOW];
                ok &= a == b || same_single(__builtin_bswap32(a), __builtin_bswap32(b));
            }
            for (unsigned i = 0; ok && i < gathers[0]; i++) {
                ok &= gathered[0][i].ea == gathered[1][i].ea && gathered[0][i].size == gathered[1][i].size &&
                       same_single(gathered[0][i].value, gathered[1][i].value);
            }
            if (!ok) {
                fprintf(stderr, "program %u round %u differs\n", n, round);
                for (unsigned i = 1; i < 6; i++) {
                    fprintf(stderr, "f%u llvm %a %a c %a %a\n", i, end[0].f[i], end[0].p1[i], end[1].f[i], end[1].p1[i]);
                }
                for (unsigned i = 0; i < 2 * WINDOW; i++) {
                    const uint32_t a = after[0][i / WINDOW][i % WINDOW], b = after[1][i / WINDOW][i % WINDOW];
                    if (a != b) fprintf(stderr, "word %u llvm %08x c %08x\n", i, __builtin_bswap32(a), __builtin_bswap32(b));
                }
                return 1;
            }
        }
    }
    // Deterministic regressions: 4 GiB stack wrap, FPSCR.NI denormal load, exact-bit NaN moves/signs/stores,
    // and promoted FP lane sync across an interrupt.
    {
        // 1. 4 GiB wrap on W=0 stack psq_st at ea = 0xfffffffc (r1 = 0xfffffef0, d = 0x10c).
        PPCContext end[2];
        uint32_t words[2][2];
        for (side = 0; side < 2; side++) {
            memset(mem + 0xfffffff8, 0, 8);
            memset(mem, 0, 8);
            end[side] = (PPCContext){.core = 3};
            end[side].r[1] = 0xfffffef0u;
            end[side].f[1] = 1.0;
            end[side].p1[1] = 2.0;
            (side ? reg_wrap.c : reg_wrap.llvm)(&end[side]);
            memcpy(&words[side][0], mem + 0xfffffffc, 4);
            memcpy(&words[side][1], mem, 4);
        }
        if (words[0][0] != words[1][0] || words[0][1] != words[1][1] ||
            __builtin_bswap32(words[0][0]) != 0x3f800000u || __builtin_bswap32(words[0][1]) != 0x40000000u) {
            fprintf(stderr, "4 GiB wrap regression failed\n");
            return 1;
        }
    }
    {
        // 2. FPSCR.NI set: psq_l of single denormal 0x00000001 must keep 2^-149, not flush to 0.
        PPCContext end[2];
        for (side = 0; side < 2; side++) {
            uint32_t raw[2] = {__builtin_bswap32(0x00000001u), __builtin_bswap32(0x80000001u)};
            memcpy(mem + 0x4000, raw, sizeof raw);
            end[side] = (PPCContext){.core = 1, .fpscr = 4};
            end[side].r[3] = 0x4000;
            ppc_apply_rounding(4);
            (side ? reg_ni_denorm.c : reg_ni_denorm.llvm)(&end[side]);
            ppc_apply_rounding(0);
        }
        if (f64_bits(end[0].f[1]) != f64_bits(end[1].f[1]) || f64_bits(end[0].p1[1]) != f64_bits(end[1].p1[1]) ||
            end[0].f[1] != 0x1p-149 || end[0].p1[1] != -0x1p-149) {
            fprintf(stderr, "NI denormal regression failed: %a %a vs %a %a\n",
                    end[0].f[1], end[0].p1[1], end[1].f[1], end[1].p1[1]);
            return 1;
        }
    }
    {
        // 3. Exact-bit NaN preservation across ps_mr, ps_neg, ps_abs, ps_nabs, ps_merge01, and psq_st.
        PPCContext end[2];
        uint32_t stored[2][2];
        for (side = 0; side < 2; side++) {
            memset(mem + 0x4000, 0, 8);
            end[side] = (PPCContext){.core = 1};
            end[side].r[3] = 0x4000;
            end[side].f[1] = f32_load_(0x7fc01234u);
            end[side].p1[1] = f32_load_(0xffc05678u);
            (side ? reg_nan_bits.c : reg_nan_bits.llvm)(&end[side]);
            memcpy(stored[side], mem + 0x4000, 8);
        }
        for (unsigned i = 1; i <= 6; i++) {
            if (f64_bits(end[0].f[i]) != f64_bits(end[1].f[i]) ||
                f64_bits(end[0].p1[i]) != f64_bits(end[1].p1[i])) {
                fprintf(stderr, "exact-bit NaN f%u differs: %016llx/%016llx vs %016llx/%016llx\n", i,
                        (unsigned long long)f64_bits(end[0].f[i]), (unsigned long long)f64_bits(end[0].p1[i]),
                        (unsigned long long)f64_bits(end[1].f[i]), (unsigned long long)f64_bits(end[1].p1[i]));
                return 1;
            }
        }
        if (stored[0][0] != stored[1][0] || stored[0][1] != stored[1][1]) {
            fprintf(stderr, "exact-bit NaN store differs\n");
            return 1;
        }
    }
    {
        // 4. Promoted FP lanes must flush before ppc_interrupt and reload after it modifies them.
        interrupt_check = true;
        interrupt_seen[0] = interrupt_seen[1] = 0.0;
        PPCContext ctx = {.core = 1, .attention = 1};
        ctx.f[1] = 2.0;
        ctx.p1[1] = 4.0;
        ctx.f[2] = 1.5;
        ctx.p1[2] = 0.5;
        reg_interrupt.llvm(&ctx);
        interrupt_check = false;
        if (ctx.attention != 0 || interrupt_seen[0] != 3.5 || interrupt_seen[1] != 4.5 ||
            ctx.f[1] != 9.0 || ctx.p1[1] != -2.75) {
            fprintf(stderr, "interrupt sync regression failed: seen (%a,%a) end (%a,%a)\n",
                    interrupt_seen[0], interrupt_seen[1], ctx.f[1], ctx.p1[1]);
            return 1;
        }
    }
    {
        // 5. psq_lux / psq_stux with rA == 0 write back EA into r0, matching the C backend.
        PPCContext end[2];
        uint32_t words[2][2];
        for (side = 0; side < 2; side++) {
            PPCContext ctx = {.core = 1};
            ctx.r[0] = 0x12345678;
            ctx.r[3] = 0x00102000;
            ctx.f[2] = 3.25;
            ctx.p1[2] = -1.5;
            uint32_t seed[2] = {__builtin_bswap32(0x3fc00000u), __builtin_bswap32(0xc0200000u)};
            memcpy(mem + ctx.r[3], seed, sizeof seed);
            (side ? reg_psq_r0_update.c : reg_psq_r0_update.llvm)(&ctx);
            memcpy(words[side], mem + ctx.r[3], sizeof words[side]);
            end[side] = ctx;
        }
        if (end[0].r[0] != end[1].r[0] || end[0].r[0] != 0x00102000 ||
            !same_double(end[0].f[1], end[1].f[1]) || !same_double(end[0].p1[1], end[1].p1[1]) ||
            words[0][0] != words[1][0] || words[0][1] != words[1][1]) {
            fprintf(stderr, "psq r0 update regression failed: r0=%08x/%08x\n", end[0].r[0], end[1].r[0]);
            return 1;
        }
    }
    return 0;
}
"##;

    /// Runs random paired-single code from both backends on the same registers and memory.
    #[test]
    #[ignore = "requires Linux and clang, run by check-ppc-diff-llvm"]
    fn llvm_edges_paired_singles() {
        const PROGRAMS: u32 = 240;
        const C_CODE: u32 = 0x100_0000;
        let mut seed = 0x9e37_79b9u32;
        let mut below = |n: u32| {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            (seed >> 8) % n
        };
        let mut ir = header(true);
        let mut c = String::from(PAIRS_TEST);
        let mut table = String::new();
        for n in 0..PROGRAMS {
            // li r5, 3; mtctr r5. Half of the programs are loops.
            let looped = n % 2 != 0;
            let mut words = if looped {
                vec![0x38a00003, 0x7ca903a6]
            } else {
                vec![]
            };
            let length = 2 + below(12);
            for _ in 0..length {
                // Few registers, so that the operands overlap.
                let mut reg = || 1 + below(5);
                let (d, a, b, m) = (reg(), reg(), reg(), reg());
                let load =
                    d << 21 | 3 << 16 | below(2) << 15 | below(2) * 2 << 12 | (below(16) * 4);
                words.push(match below(21) {
                    0..=2 => 56 << 26 | load,
                    3 | 4 => 60 << 26 | load,
                    // psq_lu and psq_stu by 8
                    5 => (57 + 4 * below(2)) << 26 | load & !0xfff | 8,
                    6 => (48 + 4 * below(2)) << 26 | d << 21 | 3 << 16 | (below(16) * 4),
                    7 => 59 << 26 | d << 21 | a << 16 | b << 11 | 21 << 1,
                    // mtfsb0 and mtfsb1 of NI and both rounding bits
                    8 => 63 << 26 | (29 + below(3)) << 21 | [38, 70][below(2) as usize] << 1,
                    9 | 10 => {
                        let xo = [40, 72, 136, 264, 528, 560, 592, 624][below(8) as usize];
                        let a = if xo < 528 { 0 } else { a };
                        4 << 26 | d << 21 | a << 16 | b << 11 | xo << 1
                    }
                    11 => {
                        // psq_lx, psq_stx and, from r3 only, their update forms
                        let xo = [6, 7, 38, 39][below(4) as usize];
                        let (a, b) = if xo < 32 && below(2) == 0 {
                            (0, 3)
                        } else {
                            (3, 10)
                        };
                        x_form(4, d, a, b, xo) | below(2) << 10 | (below(2) * 2) << 7
                    }
                    // ps_cmp into any field
                    12 => x_form(4, 4 * below(8), a, b, 32 * below(4)),
                    13 => x_form(59, d, 0, b, 24), // fres
                    14 => x_form(63, d, 0, b, 26), // frsqrte
                    _ => {
                        let xo = [
                            10, 11, 12, 13, 14, 15, 18, 20, 21, 23, 24, 25, 26, 28, 29, 30, 31,
                        ][below(17) as usize];
                        4 << 26 | d << 21 | a << 16 | b << 11 | m << 6 | xo << 1
                    }
                });
            }
            if looped {
                words.push(0x42000000 | (length * 4).wrapping_neg() & 0xfffc);
            }
            words.push(0x4e800020);
            let entry = 0x10000 + 0x100 * n;
            add_function(&mut ir, entry, &words, ["", "gx2_"][(n / 2 % 2) as usize]);
            let copy = entry + C_CODE;
            let (_, code, _) = crate::emit::emit_mixed(&Rpx::from_code(copy, copy, &words), None);
            c.push_str(&format!("void fn_{entry:08X}(PPCContext *);\n{code}\n"));
            table.push_str(&format!("{{fn_{entry:08X}, fn_{copy:08X}}},\n"));
        }
        c.push_str(&format!(
            "const Pair programs[] = {{\n{table}}};\nconst unsigned count = {PROGRAMS};\n"
        ));
        // Deterministic regressions: 4 GiB wrap, FPSCR.NI denormal, exact-bit NaN moves/signs/stores, interrupt sync.
        let mut add_reg = |name: &str, entry: u32, words: &[u32]| {
            add_function(&mut ir, entry, words, "");
            let copy = entry + C_CODE;
            let (_, code, _) = crate::emit::emit_mixed(&Rpx::from_code(copy, copy, words), None);
            c.push_str(&format!("void fn_{entry:08X}(PPCContext *);\n{code}\n"));
            c.push_str(&format!(
                "const Pair {name} = {{fn_{entry:08X}, fn_{copy:08X}}};\n"
            ));
        };
        // psq_st f1, 0x10c(r1), 0, qr0; blr
        add_reg(
            "reg_wrap",
            0x50000,
            &[60 << 26 | 1 << 21 | 1 << 16 | 0x10c, 0x4e800020],
        );
        // psq_l f1, 0(r3), 0, qr0; ps_mr f1, f1; blr
        add_reg(
            "reg_ni_denorm",
            0x50100,
            &[
                56 << 26 | 1 << 21 | 3 << 16,
                4 << 26 | 1 << 21 | 1 << 11 | 72 << 1,
                0x4e800020,
            ],
        );
        // ps_mr f2, f1; ps_neg f3, f1; ps_abs f4, f1; ps_nabs f5, f1; ps_merge01 f6, f3, f4; psq_st f6, 0(r3), 0, qr0; blr
        add_reg(
            "reg_nan_bits",
            0x50200,
            &[
                4 << 26 | 2 << 21 | 1 << 11 | 72 << 1,
                4 << 26 | 3 << 21 | 1 << 11 | 40 << 1,
                4 << 26 | 4 << 21 | 1 << 11 | 264 << 1,
                4 << 26 | 5 << 21 | 1 << 11 | 136 << 1,
                4 << 26 | 6 << 21 | 3 << 16 | 4 << 11 | 560 << 1,
                60 << 26 | 6 << 21 | 3 << 16,
                0x4e800020,
            ],
        );
        // li r5, 2; mtctr r5; loop: ps_add f1, f1, f2; bdnz loop; blr (attention fires on back-edge after first ps_add)
        add_reg(
            "reg_interrupt",
            0x50300,
            &[
                0x38a00002,
                0x7ca903a6,
                4 << 26 | 1 << 21 | 1 << 16 | 2 << 11 | 21 << 1,
                0x4200fffc,
                0x4e800020,
            ],
        );
        // psq_lux f1, r0, r3, 0, qr0; psq_stux f2, r0, r3, 0, qr0; blr
        add_reg(
            "reg_psq_r0_update",
            0x50400,
            &[x_form(4, 1, 0, 3, 38), x_form(4, 2, 0, 3, 39), 0x4e800020],
        );
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("llvm-pairs")).unwrap();
        let [ll, source, exe] =
            ["pairs.ll", "pairs.c", "pairs"].map(|name| scratch.path.join(name));
        std::fs::write(&ll, native_ir(ir)).unwrap();
        std::fs::write(&source, c).unwrap();
        let mut cmd = Command::new("clang");
        cmd.args([
            "-O2",
            "-w",
            "-frounding-math",
            "-ffp-contract=off",
            "-fno-strict-aliasing",
            "-Iruntime",
        ]);
        #[cfg(target_arch = "x86_64")]
        if std::arch::is_x86_feature_detected!("avx2") {
            cmd.arg("-march=x86-64-v3");
        }
        let built = cmd
            .args([&source, &ll])
            .arg("-lm")
            .arg("-o")
            .arg(&exe)
            .status()
            .unwrap();
        assert!(built.success());
        let out = Command::new(&exe).output().unwrap();
        assert!(
            out.status.success(),
            "{}: {}",
            out.status,
            String::from_utf8_lossy(&out.stderr)
        );
        // On AVX2 hosts also verify the baseline x86-64 codegen path (libm fma fallback).
        #[cfg(target_arch = "x86_64")]
        if std::arch::is_x86_feature_detected!("avx2") {
            let base_exe = scratch.path.join("pairs-base");
            let built = Command::new("clang")
                .args([
                    "-O2",
                    "-march=x86-64",
                    "-w",
                    "-frounding-math",
                    "-ffp-contract=off",
                    "-fno-strict-aliasing",
                    "-Iruntime",
                ])
                .args([&source, &ll])
                .arg("-lm")
                .arg("-o")
                .arg(&base_exe)
                .status()
                .unwrap();
            assert!(built.success());
            let out = Command::new(&base_exe).output().unwrap();
            assert!(
                out.status.success(),
                "{}: {}",
                out.status,
                String::from_utf8_lossy(&out.stderr)
            );
        }
    }

    /// What comes before the code of both backends in llvm_edges_integer.
    const INTEGER_TEST: &str = r##"#include <stdbool.h>
#include <sys/mman.h>
#define PPC_MEM_BASE 0x200000000ull
#define PPC_GATHER_PIPE 1
#define PPC_BUNDLE_STATE 1
#include "llvm_bridge.h"

typedef struct { ppc_func_t *llvm, *c; } Pair;
extern const Pair programs[];
extern const unsigned count;

typedef struct {
    PPCContext c;
    uint8_t near[1024], core[1024];
    struct { uint32_t ea, value, size; } gathered[64];
    unsigned gathers;
} State;
static State states[2], *state;
void ppc_gather_store(uint32_t ea, uint64_t value, unsigned size) {
    if (state->gathers == 64) abort();
    state->gathered[state->gathers].ea = ea;
    state->gathered[state->gathers].size = size;
    state->gathered[state->gathers++].value = size == 2 ? (uint16_t)value : (uint32_t)value;
}
// Only the LLVM code tests for interrupts. It loads its registers again after one, which shows any it did not store.
void ppc_interrupt(PPCContext *c, uint32_t pc) { c->attention = 0; }
static uint64_t ticks;
uint64_t ppc_timebase(void) { return ticks += 0x123456789; }
ppc_func_t *ppc_lookup_slow(uint32_t addr) { abort(); }
void ppc_unwound(uintptr_t below) {}
void ppc_unsupported(PPCContext *c, uint32_t addr, uint32_t word) { abort(); }

static uint32_t random_state = 1;
static uint32_t next(void) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    return random_state ^= random_state << 5;
}
static uint32_t word(void) {
    static const uint32_t edges[] = {0, 1, 15, 31, 32, 33, 63, 64, 0x7fffffff, 0x80000000, 0xfffffffe, 0xffffffff};
    return next() % 2 ? edges[next() % 12] : next();
}

int main(void) {
    // Ordinary, up to and inside the gather pipe, after it, and up to and inside the per-core page.
    static const uint32_t bases[] = {0x4000, 0xfc29ffe0, 0xfc2a0000, 0xfc2fffe0, 0xfc300000, 0xfffffee0, 0xffffff20};
    uint8_t *mem = mmap((void *)PPC_MEM_BASE, 1ull << 32, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (mem != (void *)PPC_MEM_BASE) return 1;
    for (unsigned n = 0; n < count; n++) {
        for (unsigned round = 0; round < 280; round++) {
            PPCContext start;
            memset(&start, 0, sizeof start);
            start.core = round % 4;
            start.attention = round % 3 == 0;
            start.so = next() & 1;
            start.ca = next() & 1;
            start.ov = next() & 1;
            start.xer_count = next() & 127;
            for (unsigned i = 0; i < 8; i++) start.gqr[i] = next();
            for (unsigned i = 0; i < 32; i++) start.r[i] = word();
            for (unsigned i = 0; i < 8; i++) start.cr[i] = next() & 15;
            for (unsigned i = 1; i < 6; i++) start.f[i] = bits_f64((uint64_t)word() << 32 | word());
            start.ctr = word();
            start.r[3] = bases[round % 7];
            start.r[10] = 4 * (next() % 3);
            // Random programs move r3 up, and past the end of the address space it starts again at 0.
            const uint32_t near = start.r[3] - 256;
            uint8_t before[2048];
            for (unsigned i = 0; i < sizeof before; i++) before[i] = next();
            memset(states, 0, sizeof states);
            for (unsigned side = 0; side < 2; side++) {
                state = &states[side];
                memcpy(&state->c, &start, sizeof start);
                for (unsigned i = 0; i < 1024; i++) mem[(uint32_t)(near + i)] = before[i];
                memcpy(mem + PPC_CORE_AREA, before + 1024, 1024);
                ticks = 0;
                (side ? programs[n].c : programs[n].llvm)(&state->c);
                state->c.attention = 0;
                for (unsigned i = 0; i < 1024; i++) state->near[i] = mem[(uint32_t)(near + i)];
                memcpy(state->core, mem + PPC_CORE_AREA, 1024);
            }
            if (memcmp(&states[0], &states[1], sizeof states[0])) {
                fprintf(stderr, "program %u round %u differs\n", n, round);
                for (unsigned i = 0; i < sizeof states[0] / 4; i++) {
                    uint32_t a, b;
                    memcpy(&a, (const uint8_t *)&states[0] + 4 * i, 4);
                    memcpy(&b, (const uint8_t *)&states[1] + 4 * i, 4);
                    if (a != b) fprintf(stderr, "offset %u llvm %08x c %08x\n", 4 * i, a, b);
                }
                return 1;
            }
        }
    }
    return 0;
}
"##;

    /// Runs random integer, CR and load and store code from both backends on the same registers and memory.
    #[test]
    #[ignore = "requires Linux and clang, run by check-ppc-diff-llvm"]
    fn llvm_edges_integer() {
        const C_CODE: u32 = 0x100_0000;
        let mut seed = 0x9e37_79b9u32;
        let mut below = |n: u32| {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            (seed >> 8) % n
        };
        let (load, store) = (|xo| x_form(31, 6, 3, 10, xo), |xo| x_form(31, 5, 3, 10, xo));
        let blr = 0x4e800020;
        // One of each memory access by itself, then forms that write the base or have none.
        let mut programs: Vec<Vec<u32>> =
            INDEXED[..4].iter().map(|&xo| vec![load(xo), blr]).collect();
        programs.extend(INDEXED[4..].iter().map(|&xo| vec![store(xo), blr]));
        programs.extend([
            vec![0xacc30006, blr],                // lhau r6, 6(r3)
            vec![0xac630006, blr],                // lhau r3, 6(r3)
            vec![0xacc0ff40, blr],                // lhau r6, -192(0)
            vec![0xacc04010, blr],                // lhau r6, 0x4010(0)
            vec![x_form(31, 3, 3, 10, 375), blr], // lhaux r3, r3, r10
            vec![x_form(31, 6, 0, 3, 375), blr],  // lhaux r6, 0, r3
            vec![x_form(31, 3, 0, 3, 534), blr],  // lwbrx r3, 0, r3
            vec![x_form(31, 5, 0, 3, 662), blr],  // stwbrx r5, 0, r3
        ]);
        // mfxer after writes of XER that the function still holds in locals: mtxer, and addo.
        programs.extend([
            vec![spr_form(4, 1, 467), spr_form(5, 1, 339), blr],
            vec![x_form(31, 4, 5, 6, 778), spr_form(7, 1, 339), blr],
        ]);
        for n in 0..240 {
            // li r11, 3; mtctr r11. Half of the programs are loops.
            let looped = n % 2 != 0;
            let mut words = if looped {
                vec![0x39600003, 0x7d6903a6]
            } else {
                vec![]
            };
            let length = 2 + below(12);
            for _ in 0..length {
                // Few registers, so that the operands overlap.
                let mut reg = || 4 + below(5);
                let (d, a, b) = (reg(), reg(), reg());
                let record = below(2);
                words.push(match below(17) {
                    0..=2 => x_form(31, d, a, b, CARRY[below(8) as usize]) | record,
                    3 => x_form(31, d, a, b, LOGIC[below(4) as usize]) | record,
                    4 => x_form(31, d, a, b, 792) | record,
                    5 | 6 => x_form(
                        19,
                        below(32),
                        below(32),
                        below(32),
                        CR_LOGIC[below(8) as usize],
                    ),
                    7 => x_form(19, 4 * below(8), 4 * below(8), 0, 0),
                    8 => x_form(31, d, 0, 0, 144) | below(256) << 12,
                    9 => [x_form(31, d, 0, 0, 19), 0x7c0902a6 | d << 21][below(2) as usize],
                    10 => x_form(31, d, 3, 10, INDEXED[below(6) as usize]),
                    11 => spr_form(d, 268 + below(2), 371), // mftb, mftbu
                    12 => spr_form(d, 1, [339, 467][below(2) as usize]), // XER
                    13 => {
                        // The GQRs and their user-mode copies
                        let spr = 896 + 16 * below(2) + below(8);
                        spr_form(d, spr, [339, 467][below(2) as usize])
                    }
                    14 => {
                        // dcbz and dcbz_l
                        let (a, b) = [(3, 10), (0, 3), (10, 3)][below(3) as usize];
                        x_form([31, 4][below(2) as usize], 0, a, b, 1014)
                    }
                    _ => [
                        43 << 26 | d << 21 | 3 << 16 | 2 * below(4),
                        x_form(63, 1 + below(5), 0, 1 + below(5), 136),
                        x_form(31, 0, 3, 10, 54),
                        x_form(31, 0, 0, 0, 598),
                    ][below(4) as usize],
                });
            }
            if looped {
                words.push(0x42000000 | (length * 4).wrapping_neg() & 0xfffc);
            }
            words.push(blr);
            programs.push(words);
        }
        let mut ir = header(true);
        let mut c = String::from(INTEGER_TEST);
        let mut table = String::new();
        for (n, words) in programs.iter().enumerate() {
            let entry = 0x10000 + 0x100 * n as u32;
            add_function(&mut ir, entry, words, ["", "gx2_"][n / 2 % 2]);
            let copy = entry + C_CODE;
            let (_, code, _) = crate::emit::emit_mixed(&Rpx::from_code(copy, copy, words), None);
            c.push_str(&format!("void fn_{entry:08X}(PPCContext *);\n{code}\n"));
            table.push_str(&format!("{{fn_{entry:08X}, fn_{copy:08X}}},\n"));
        }
        c.push_str(&format!(
            "const Pair programs[] = {{\n{table}}};\nconst unsigned count = {};\n",
            programs.len()
        ));
        let scratch =
            crate::title::Staging::new(&std::env::temp_dir().join("llvm-integer")).unwrap();
        let [ll, source, exe] =
            ["integer.ll", "integer.c", "integer"].map(|name| scratch.path.join(name));
        std::fs::write(&ll, native_ir(ir)).unwrap();
        std::fs::write(&source, c).unwrap();
        let built = Command::new("clang")
            .args([
                "-O2",
                "-w",
                "-frounding-math",
                "-ffp-contract=off",
                "-fno-strict-aliasing",
                "-Iruntime",
            ])
            .args([&source, &ll])
            .arg("-lm")
            .arg("-o")
            .arg(&exe)
            .status()
            .unwrap();
        assert!(built.success());
        let out = Command::new(&exe).output().unwrap();
        assert!(
            out.status.success(),
            "{}: {}",
            out.status,
            String::from_utf8_lossy(&out.stderr)
        );
    }
}
