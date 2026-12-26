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
            let body = body.builder.finish(body.helpers, body.promoted, direct, my_sig);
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
                    writeln!(code, "  tail call fastcc void @direct_{entry:08X}({args}){attr}\n  ret void\n}}").unwrap();
                } else {
                    writeln!(code, "  %wret = call fastcc {ret_ty} @direct_{entry:08X}({args}){attr}").unwrap();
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
    Loaded(String),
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
            FpValue::Double(v) | FpValue::Rounded { wide: v, .. } => v,
            FpValue::Loaded(bits) => self.value(format!("call double @widen(i32 {bits}) strictfp")),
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
        if let Some(FpValue::Loaded(bits)) = self.pending_fp.get(&off) {
            let call = format!("call double @extend(i32 {bits}) strictfp");
            return self.value(call);
        }
        self.read(off, "double")
    }
    fn single_bits(&mut self, off: u32) -> String {
        match self.pending_fp.get(&off) {
            Some(FpValue::Loaded(bits)) => bits.clone(),
            Some(FpValue::Rounded { single, .. }) => {
                self.value(format!("bitcast float {single} to i32"))
            }
            _ => {
                let v = self.read(off, "double");
                self.value(format!("call i32 @cut(double {v}) strictfp"))
            }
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
        let large_fp = self.regs.keys().filter(|&&off| ty(off) == "double").count() > 8;
        for float in [false, true] {
            let mut group: Vec<_> = self
                .regs
                .keys()
                .copied()
                .filter(|&off| (ty(off) == "double") == float)
                .collect();
            if group.len() > 8 {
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
                                store_slot(&mut out, &mut self.next, &self.regs, off, &format!("%in{off}"));
                            }
                        }
                    }
                }
                Boundary::Return => {
                    let out_mask = my_sig.map_or(0, |s| s.out_mask);
                    save_registers(&mut out, &mut self.next, &promoted, dirty & written_mask & !out_mask);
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
                        save_registers(&mut out, &mut self.next, &promoted, flush_mask & written_mask);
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
                                    writeln!(
                                        out,
                                        "  %v{n} = extractvalue {ret_ty} {ret_val}, {k}"
                                    )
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
            let value = match &self.rounded {
                Some((wide, single)) if wide == v => FpValue::Rounded {
                    wide: wide.clone(),
                    single: single.clone(),
                },
                _ => FpValue::Double(v.into()),
            };
            if !self.replaced(offset) {
                self.write_slot(offset, t, v);
            }
            self.pending_fp.insert(offset, value);
        } else {
            self.write_slot(offset, t, v)
        }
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
            19 if x == 193 && a == b => {
                let off = 700 + d / 4;
                let cr = self.read(off, "i8");
                let v = self.value(format!("and i8 {cr}, {}", 15 ^ (8 >> (d % 4))));
                self.write(off, "i8", &v);
            }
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
            31 if matches!(x, 87 | 119 | 215 | 247 | 279 | 311 | 407 | 439) => {
                self.memory(
                    pc,
                    Op::Memory {
                        addr: Address::Indexed(a, b),
                        reg: d,
                        store: matches!(x, 215 | 247 | 407 | 439),
                        width: if x < 256 { 8 } else { 16 },
                        float: false,
                        update: (x & 32 != 0).then_some(a),
                    },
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
            31 if matches!(x, 24 | 26 | 28 | 60 | 316 | 444 | 536 | 824 | 922 | 954) => {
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
                        if x == 60 {
                            r = self.value(format!("xor i32 {r}, -1"))
                        }
                        let kind = match x {
                            28 | 60 => "and",
                            316 => "xor",
                            _ => "or",
                        };
                        self.value(format!("{kind} i32 {l}, {r}"))
                    }
                };
                self.write(4 * a, "i32", &v);
                if i.rc() {
                    self.compare(0, &v, "0", true)
                }
            }
            42 | 46 | 47 | 56 | 57 | 60 | 61 => {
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
                            update: None,
                        },
                    );
                    let v = g(self, d);
                    let v = self.value(format!("trunc i32 {v} to i16"));
                    let v = self.value(format!("sext i16 {v} to i32"));
                    self.write(4 * d, "i32", &v);
                } else if op < 48 {
                    self.multiple(pc, addr, d, op == 47);
                } else {
                    let raw = self.address(addr);
                    let ea = if a == 1 {
                        raw.clone()
                    } else {
                        self.value(format!("call i32 @ir_core(ptr %c, i32 {raw}) strictfp"))
                    };
                    let lanes = slot(128 + 8 * d) | slot(384 + 8 * d);
                    let boundary = Boundary::Helper(Effects::transfer(lanes, op >= 60));
                    self.boundary(false, boundary);
                    writeln!(
                        self.code,
                        "  call void @ir_quant(ptr %c, ptr %mem, i32 {ea}, i32 {}) strictfp",
                        i.0
                    )
                    .unwrap();
                    self.boundary(true, boundary);
                    if op & 1 != 0 {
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
            63 if matches!(x, 40 | 72 | 264) && !i.rc() => {
                let v = fp(self, b);
                let v = match x {
                    40 => self.value(format!("fneg double {v}")),
                    264 => self.value(format!("call double @llvm.fabs.f64(double {v})")),
                    _ => v,
                };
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
            4 if matches!(x, 528 | 560 | 592 | 624) && !i.rc() => {
                let l = self.read(128 + 8 * a + if x & 64 != 0 { 256 } else { 0 }, "double");
                let r = self.read(128 + 8 * b + if x & 32 != 0 { 256 } else { 0 }, "double");
                self.write(128 + 8 * d, "double", &l);
                self.write(384 + 8 * d, "double", &r);
            }
            4 if matches!(x & 31, 12 | 13) && !i.rc() => {
                let m = self.read(128 + 8 * i.c() + 256 * (x & 1), "double");
                for off in [128, 384] {
                    let l = self.read(off + 8 * a, "double");
                    let v=self.value(format!("call double @llvm.experimental.constrained.fmul.f64(double {l}, double {m}, metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp"));
                    let v = self.round(&v);
                    self.write(off + 8 * d, "double", &v);
                }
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
            Op::Memory { .. } => self.memory(pc, op),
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
                paired,
            } => {
                for lane in 0..=u32::from(paired) {
                    let off = 128 + lane * 256;
                    let l = self.arithmetic(off + 8 * left);
                    let r = self.arithmetic(off + 8 * right);
                    let v=self.value(format!("call double @llvm.experimental.constrained.f{}.f64(double {l}, double {r}, metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp",mnemonic(kind)));
                    let v = if single { self.round(&v) } else { v };
                    self.write(off + 8 * dst, "double", &v);
                    if single && !paired {
                        self.write(384 + 8 * dst, "double", &v)
                    }
                }
            }
            Op::Select {
                dst,
                test,
                yes,
                no,
                paired,
            } => {
                for lane in 0..=u32::from(paired) {
                    let off = 128 + 256 * lane;
                    let test = self.arithmetic(off + 8 * test);
                    let yes = self.read(off + 8 * yes, "double");
                    let no = self.read(off + 8 * no, "double");
                    let ge = self.value(format!("fcmp oge double {test}, 0.0"));
                    let v = self.value(format!("select i1 {ge}, double {yes}, double {no}"));
                    self.write(off + 8 * dst, "double", &v);
                }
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
                let sum = self.round(&sum);
                self.write(128 + 256 * sum_lane + 8 * dst, "double", &sum);
                let c = self.round(&c);
                self.write(other + 8 * dst, "double", &c);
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
    fn memory(&mut self, pc: u32, op: Op) {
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
                self.single_bits(off)
            } else {
                self.read(off, ty)
            };
            bits = match (float, width) {
                (true, 64) => self.value(format!("bitcast double {v} to i64")),
                (false, 8 | 16) => self.value(format!("trunc i32 {v} to i{width}")),
                _ => v,
            };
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
        if width != 8 {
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
                if !self.replaced(off) || !self.replaced(off + 256) {
                    let v = self.materialize(FpValue::Loaded(bits.clone()));
                    for lane in [off, off + 256] {
                        if !self.replaced(lane) {
                            self.write_slot(lane, "double", &v)
                        }
                    }
                }
                self.pending_fp.insert(off, FpValue::Loaded(bits.clone()));
                self.pending_fp.insert(off + 256, FpValue::Loaded(bits));
            } else {
                let v = match (float, width) {
                    (true, 64) => self.value(format!("bitcast i64 {bits} to double")),
                    (false, 8 | 16) => self.value(format!("zext i{width} {bits} to i32")),
                    _ => bits,
                };
                self.write(off, ty, &v);
            }
        }
        if let Some(a) = update {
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
                46 | 47 | 56 | 57 | 60 | 61 => {
                    later = 0;
                    0
                }
                4 | 59 => (1u64 << i.d()) | (1u64 << (i.d() + 32)),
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
    eligible: impl Fn(u32) -> bool,
) -> Option<Body> {
    let entry = f.entry;
    if !f.body.contains(&entry) {
        return None;
    }
    let mut b = Builder::default();
    b.cold_stores = !prefix.eq_ignore_ascii_case("mod_gx2_") && !prefix.eq_ignore_ascii_case("gx2_");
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
                if i.0 != 0x4e800421 || program.rpx.landing_pads.contains_key(&pc) {
                    return None;
                }
                b.write(640, "i32", &(pc + 4).to_string());
                b.effects = Effects::ALL;
                let ctr = b.read(644, "i32");
                b.sync(false);
                let target = b.value(format!("call ptr @ir_lookup(i32 {ctr}) strictfp"));
                writeln!(b.code, "  call void {target}(ptr %c) strictfp").unwrap();
                b.sync(true);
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
                    && eligible(t)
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
                    if import.is_none() && (!eligible(t) || !program.entries.contains(&t)) {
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
            chunk.add(f.entry, lower(&program, f, true, "", |_| true).unwrap());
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
            chunk.add(f.entry, lower(&program, f, true, "", |_| true).unwrap());
            chunks.push(chunk);
        }
        assert_eq!(chunks.len(), 3);
        let resolved = Chunk::direct_entries(&chunks);
        let middle = &resolved.0[&0x1101c];
        assert_ne!(middle.effects.inputs & slot(12), 0);
        assert_ne!(middle.effects.inputs & slot(16), 0);
        assert_ne!(middle.effects.clobbers & slot(16), 0);
        assert_eq!((middle.effects.inputs | middle.effects.clobbers) & slot(28), 0);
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
            c.add(f.entry, lower(&prog_fb, f, true, "", |_| true).unwrap());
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
        let f = program.functions.iter().find(|f| f.entry == 0x15014).unwrap();
        assert_eq!(f.body.first(), Some(&0x1500c));
        assert!(!f.labels.contains(&f.entry));
        let mut chunk = Chunk::default();
        for f in program.functions.iter().filter(|f| f.entry != 0x15028) {
            chunk.add(f.entry, lower(&program, f, true, "", |_| true).unwrap());
        }
        let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
        assert!(direct.0[&0x15014].in_regs.contains(&12));
        let text = chunk.finish(&direct);
        let (_, body) = text.split_once("@direct_00015014(ptr noalias %c").unwrap();
        let (_, entry) = body.split_once(&format!("\nL{}:\n", 0x15014)).unwrap();
        let (before_call, _) = entry.split_once("call void @fn_00015028").unwrap();
        assert!(before_call.contains(", ptr %p12\n"), "r3 not stored:\n{before_call}");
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
        let f = program.functions.iter().find(|f| f.entry == 0x1000).unwrap();
        let body = lower(&program, f, true, "", |_| true).unwrap();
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
        let tbody = lower(&prog_tail, tf, true, "", |_| true).unwrap();
        assert!(tbody.builder.tail);
        tchunk.add(tf.entry, tbody);
        let tdirect = Chunk::direct_entries(std::slice::from_ref(&tchunk));
        assert!(!tdirect.0.contains_key(&0x2000));
        let ttext = tchunk.finish(&tdirect);
        assert!(ttext.contains("musttail call void "));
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
                .args([target, "-O2", "-Wno-override-module", "-S", "-o", "-", "-x", language])
                .arg(&file)
                .output()
                .unwrap();
            assert!(out.status.success(), "{}", String::from_utf8_lossy(&out.stderr));
            String::from_utf8(out.stdout).unwrap()
        };
        const ARM: &str = "--target=aarch64-linux-gnu";
        const X86: &str = "--target=x86_64-linux-gnu";
        let (sync, eieio, isync) = (0x7c0004ac, 0x7c0006ac, 0x4c00012c);
        let helpers: String = include_str!("../runtime/ppc.h")
            .lines()
            .filter(|line| ["sync", "eieio", "isync"].iter().any(|n| line.contains(&format!("void ppc_{n}("))))
            .map(|line| format!("{line}\n"))
            .collect();
        let c = |word| format!("{helpers}void f(void) {{ {} }}\n", ppc::translate(word, 0).unwrap());
        assert!(assembly(ARM, "c", &c(sync)).contains("dmb\tish\n"));
        assert!(assembly(ARM, "c", &c(eieio)).contains("dmb\tish\n"));
        assert!(assembly(ARM, "c", &c(isync)).contains("dmb\tishld\n"));
        for word in [sync, eieio] {
            let x86 = assembly(X86, "c", &c(word));
            assert!(x86.contains("mfence") || x86.contains("lock"), "{x86}");
        }

        let rpx = Rpx::from_code(0x1000, 0x1000, &[isync, 0x4e800020]);
        let program = Program::analyze(&rpx, &Default::default());
        let mut chunk = Chunk::default();
        let body = lower(&program, &program.functions[0], true, "", |_| true).unwrap();
        chunk.add(0x1000, body);
        let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
        let ir = header(true) + &chunk.finish(&direct);
        assert!(assembly(ARM, "ir", &ir).contains("dmb\tishld\n"));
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
            (0x14000, vec![0x98810000, 0xb0810002, 0x90810004, 0xd8410008, blr]),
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
            let body = lower(&program, f, true, "", |_| true).unwrap();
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
                assert!(lower(&program, f, true, "", |_| false).is_none());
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
            chunk.add(f.entry, lower(&program, f, true, "", |_| true).unwrap());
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
            chunk.add(f.entry, lower(&program, f, true, "", |_| true).unwrap());
        }
        let direct = Chunk::direct_entries(std::slice::from_ref(&chunk));
        ir.push_str(&chunk.finish(&direct));
        ir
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
            (0x23000, vec![0x7c630034, 0x5484283e, 0x4c00012c, 0x4e800020]),
            // lwarx r4, 0, r3; stwcx. r4, 0, r3
            (0x24000, vec![0x7c801828, 0x7c80192d, 0x4e800020]),
        ] {
            let rpx = Rpx::from_code(entry, entry, &words);
            let program = Program::analyze(&rpx, &Default::default());
            let mut chunk = Chunk::default();
            chunk.add(entry, lower(&program, &program.functions[0], true, "", |_| true).unwrap());
            ir.push_str(&chunk.finish(&DirectEntries::default()));
        }
        std::fs::write(scratch.path.join("edges.ll"), ir).unwrap();
        let runtime = concat!(env!("CARGO_MANIFEST_DIR"), "/runtime");
        let out = Command::new("make")
            .current_dir(&scratch.path)
            .env_remove("MAKEFLAGS")
            .args(["-s", "-f", &format!("{runtime}/recomp.mk"), &format!("RUNTIME={runtime}")])
            // With -S, clang has no use for the rule's -c.
            .arg("OPT=-O2 -S -Wno-unused-command-line-argument")
            .args(["TARGET_MACHINE=aarch64-linux-gnu", "MARCH=-march=armv8-a", "RPX_INNER=1", "edges.o"])
            .output()
            .unwrap();
        let errors = String::from_utf8_lossy(&out.stderr);
        assert!(out.status.success() && errors.is_empty(), "{errors}");
        let asm = std::fs::read_to_string(scratch.path.join("edges.o")).unwrap();
        let body = |name: &str| {
            let (_, body) = asm.split_once(&format!("\n{name}:")).unwrap_or_else(|| panic!("no {name}"));
            body.split_once(".size").unwrap().0
        };
        // preserve_allcc: the vector registers that a C function may overwrite are saved whole.
        for helper in ["cold_nan", "cold_cut", "cold_store32"] {
            assert!(body(helper).contains("stp\tq"), "{helper}:\n{}", body(helper));
        }
        // fnmadd rounds after the negation; keep the negation after the fused op on both fnmadd and fnmsub.
        for function in ["fn_00020000", "fn_00021000"] {
            let body = body(function);
            let fma = body.find("fmadd\t").unwrap_or_else(|| panic!("no fmadd:\n{body}"));
            let neg = body.find("fneg\t").unwrap_or_else(|| panic!("no fneg:\n{body}"));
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
            let neg = body.find("fneg\t").unwrap_or_else(|| panic!("no fneg:\n{body}"));
            assert!(fma < neg, "{body}");
        }
        assert!(body("fn_00022000").contains("cold_denormal"));
        for (function, instructions) in [
            ("fn_00001000", &["rev\t"][..]),
            ("fn_00010000", &["fadd\t", "fcvt\t"]),
            ("fn_00023000", &["clz\t", "ror\t", "dmb\tishld"]),
            ("fn_00024000", &["ldar\t", "ldaxr\t", "stlxr\t"]),
        ] {
            for instruction in instructions {
                assert!(body(function).contains(instruction), "{instruction}:\n{}", body(function));
            }
        }
    }

    #[test]
    #[ignore = "requires Linux x86-64 and clang, run by check-ppc-diff-llvm"]
    fn llvm_edges() {
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("llvm-edges")).unwrap();
        let mut ir = edges();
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
        std::fs::write(&ll, ir).unwrap();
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
            .arg(&ll)
            .output()
            .unwrap();
        assert!(asm.status.success(), "{}", String::from_utf8_lossy(&asm.stderr));
        let asm_text = String::from_utf8(asm.stdout).unwrap();
        for helper in ["cold_nan:", "cold_cut:", "cold_store32:", "stack_store32:"] {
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
}
