//! Writes lowered functions as LLVM IR, and passes registers directly between functions that call each other.
use super::Builder;
use super::context::{Boundary, Effects, load, slot, ty};
use super::float::offsets;
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write;

pub struct Body {
    pub(super) builder: Builder,
    pub(super) promoted: BTreeSet<u32>,
    /// A few instructions that only enter and return.
    pub(super) small: bool,
    /// The function goes through a slot, so that a hook can replace it.
    pub(super) hooked: bool,
}
impl Body {
    pub fn bad_branches(&self) -> usize {
        self.builder.bad_branches
    }
    /// The instructions that end the program if it reaches them.
    pub fn unsupported(&self) -> &[u32] {
        &self.builder.unsupported
    }
    fn render(&self, direct: &DirectEntries, my_sig: Option<&DirectSig>) -> Rendered {
        let b = &self.builder;
        let mut refs = b.refs.clone();
        let mut direct_refs = BTreeSet::new();
        // What a strictfp function is inlined into must be strictfp too.
        let fp = b.fp
            || b.events.iter().any(|point| {
                matches!(point.boundary, Boundary::Direct(t)
                    if direct.inline.get(&t).is_some_and(|callee| callee.fp))
            });
        let attr = if fp { " strictfp" } else { "" };
        let mut r = Render {
            out: b.prelude.clone(),
            next: b.next,
            regs: &b.regs,
            promoted: &self.promoted,
        };
        if b.scope {
            r.out
                .push_str("  %frame = call ptr @llvm.frameaddress.p0(i32 0)\n");
        }
        for off in offsets(b.float_slots) {
            writeln!(r.out, "  %s{off} = alloca float").unwrap();
        }
        for &off in b.regs.keys() {
            if !self.promoted.contains(&off) {
                writeln!(r.out, "  %r{off} = getelementptr i8, ptr %c, i64 {off}").unwrap();
                continue;
            }
            writeln!(
                r.out,
                "  %r{off} = alloca {}\n  %p{off} = getelementptr i8, ptr %c, i64 {off}",
                ty(off)
            )
            .unwrap();
        }
        let (in_mask, out_mask) = my_sig.map_or((0, 0), |s| (s.in_mask, s.out_mask));
        let mut written_mask = b
            .regs
            .iter()
            .filter(|(_, w)| **w)
            .fold(in_mask, |m, (&o, _)| m | slot(o));
        for point in &b.events {
            if let Boundary::Direct(t) = point.boundary
                && let Some(sig) = direct.sigs.get(&t)
            {
                written_mask |= sig.out_mask;
            }
        }
        let mut prev = 0;
        let mut dirty = 0u128;
        let mut returned = None;
        for point in &b.events {
            dirty |= point.dirty;
            r.out.push_str(&b.code[prev..point.at]);
            prev = point.at;
            let reload = point.reload;
            match point.boundary {
                Boundary::Entry => {
                    for &off in &self.promoted {
                        if in_mask & slot(off) != 0 {
                            r.store(off, &format!("%in{off}"));
                            dirty |= slot(off);
                        } else {
                            r.copy(off, &load(off, 'p'), 'r');
                        }
                    }
                    for &off in my_sig.iter().flat_map(|sig| &sig.in_regs) {
                        if !self.promoted.contains(&off) {
                            r.store(off, &format!("%in{off}"));
                        }
                    }
                }
                Boundary::Return => {
                    r.save(dirty & written_mask & !out_mask, false);
                    r.ret(my_sig);
                }
                Boundary::Direct(t) => match (direct.sigs.get(&t), reload) {
                    (Some(sig), false) => {
                        direct_refs.insert(t);
                        let flush = dirty & sig.effects.inputs & !sig.in_mask;
                        dirty &= !flush;
                        r.save(flush & written_mask, false);
                        returned = r.call(t, sig, attr);
                    }
                    (Some(sig), true) => {
                        let clobbered = sig.effects.clobbers & !sig.out_mask;
                        dirty &= !clobbered;
                        r.reload(clobbered);
                        if let Some(returned) = returned.take() {
                            r.unpack(sig, &returned);
                            for &off in sig.out_regs.iter().filter(|o| self.promoted.contains(o)) {
                                dirty |= slot(off);
                            }
                        }
                    }
                    (None, false) => {
                        r.save(dirty & written_mask, false);
                        dirty = 0;
                        refs.insert(format!("fn_{t:08X}"));
                        writeln!(r.out, "  call void @fn_{t:08X}(ptr %c){attr}").unwrap();
                    }
                    (None, true) => {
                        dirty = 0;
                        r.reload(u128::MAX);
                    }
                },
                Boundary::Full | Boundary::Helper(_) => {
                    let effects = match point.boundary {
                        Boundary::Helper(e) => e,
                        _ => Effects::ALL,
                    };
                    let mask = if reload {
                        effects.clobbers
                    } else {
                        dirty & effects.inputs
                    };
                    dirty &= !mask;
                    if reload {
                        r.reload(mask);
                    } else {
                        r.save(mask & written_mask, true);
                    }
                }
            }
        }
        r.out.push_str(&b.code[prev..]);
        r.out.push_str("}\n");
        Rendered {
            code: if fp {
                r.out
            } else {
                r.out.replace(" strictfp", "")
            },
            refs,
            direct_refs,
            fp,
        }
    }
}

struct Rendered {
    code: String,
    refs: BTreeSet<String>,
    direct_refs: BTreeSet<u32>,
    fp: bool,
}

#[derive(Clone, Default)]
pub(super) struct DirectSig {
    pub(super) effects: Effects,
    pub(super) in_regs: Vec<u32>,
    pub(super) out_regs: Vec<u32>,
    in_mask: u128,
    out_mask: u128,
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
            for off in FP_IN {
                if effects.inputs & slot(off) != 0 {
                    in_regs.push(off);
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
        match self.out_regs[..] {
            [] => "void".to_string(),
            [one] => ty(one).to_string(),
            [a, b] => format!("{{{},{}}}", ty(a), ty(b)),
            _ => unreachable!("more than two results: {:?}", self.out_regs),
        }
    }

    /// Whether all that the function may read or change travels in the call.
    fn carries_all(&self) -> bool {
        self.effects.inputs & !self.in_mask == 0 && self.effects.clobbers & !self.out_mask == 0
    }

    /// The direct entry's `define` line after its linkage.
    fn definition(&self, entry: u32, inline: bool, fp: bool) -> String {
        let inline = if inline { " alwaysinline" } else { "" };
        let attr = if fp { " strictfp" } else { "" };
        let (ret, params) = (self.ret_ty(), self.param_defs());
        format!("fastcc {ret} @direct_{entry:08X}({params}){inline}{attr} {{")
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

/// Writes a body's text around its synchronization points, numbering values after lowering's.
struct Render<'a> {
    out: String,
    next: u32,
    regs: &'a BTreeMap<u32, bool>,
    promoted: &'a BTreeSet<u32>,
}

impl<'a> Render<'a> {
    fn number(&mut self) -> u32 {
        self.next += 1;
        self.next
    }

    /// The slot's local, or its place in the context.
    fn pointer(&mut self, off: u32) -> String {
        if self.regs.contains_key(&off) {
            return format!("%r{off}");
        }
        let n = self.number();
        writeln!(self.out, "  %v{n} = getelementptr i8, ptr %c, i64 {off}").unwrap();
        format!("%v{n}")
    }

    pub(super) fn load(&mut self, off: u32) -> String {
        let from = self.pointer(off);
        let (n, t) = (self.number(), ty(off));
        writeln!(self.out, "  %v{n} = load {t}, ptr {from}").unwrap();
        format!("%v{n}")
    }

    fn store(&mut self, off: u32, value: &str) {
        let to = self.pointer(off);
        writeln!(self.out, "  store {} {value}, ptr {to}", ty(off)).unwrap();
    }

    fn promoted_in(&self, mask: u128) -> impl Iterator<Item = u32> + use<'a> {
        let promoted = self.promoted.iter().copied();
        promoted.filter(move |&off| mask & slot(off) != 0)
    }

    fn copy(&mut self, off: u32, read: &str, to: char) {
        let (n, t) = (self.number(), ty(off));
        writeln!(
            self.out,
            "  %v{n} = {read}\n  store {t} %v{n}, ptr %{to}{off}"
        )
        .unwrap();
    }

    /// Writes the promoted registers in `mask` back to the context. `ranged` repeats what is
    /// known of each value.
    fn save(&mut self, mask: u128, ranged: bool) {
        for off in self.promoted_in(mask) {
            let read = if ranged {
                load(off, 'r')
            } else {
                format!("load {}, ptr %r{off}", ty(off))
            };
            self.copy(off, &read, 'p');
        }
    }

    /// Reads the promoted registers in `mask` from the context.
    fn reload(&mut self, mask: u128) {
        for off in self.promoted_in(mask) {
            self.copy(off, &load(off, 'p'), 'r');
        }
    }

    /// Calls a direct entry and returns the value that holds its results, if it has any.
    fn call(&mut self, target: u32, sig: &DirectSig, attr: &str) -> Option<String> {
        let mut args = String::from("ptr %c, ptr %mem");
        for &off in &sig.in_regs {
            let value = self.load(off);
            write!(args, ", {} {value}", ty(off)).unwrap();
        }
        let ret = sig.ret_ty();
        let call = format!("call fastcc {ret} @direct_{target:08X}({args}){attr}");
        if sig.out_regs.is_empty() {
            writeln!(self.out, "  {call}").unwrap();
            return None;
        }
        let n = self.number();
        writeln!(self.out, "  %v{n} = {call}").unwrap();
        Some(format!("%v{n}"))
    }

    /// Stores the results of a call in their slots.
    fn unpack(&mut self, sig: &DirectSig, returned: &str) {
        let ret = sig.ret_ty();
        for (k, &off) in sig.out_regs.iter().enumerate() {
            let value = if sig.out_regs.len() == 1 {
                returned.to_string()
            } else {
                let n = self.number();
                writeln!(self.out, "  %v{n} = extractvalue {ret} {returned}, {k}").unwrap();
                format!("%v{n}")
            };
            self.store(off, &value);
        }
    }

    fn ret(&mut self, sig: Option<&DirectSig>) {
        let Some(sig) = sig.filter(|sig| !sig.out_regs.is_empty()) else {
            self.out.push_str("  ret void\n");
            return;
        };
        let ret = sig.ret_ty();
        let mut result = "poison".to_string();
        for (k, &off) in sig.out_regs.iter().enumerate() {
            let value = self.load(off);
            result = if sig.out_regs.len() == 1 {
                value
            } else {
                let (n, t) = (self.number(), ty(off));
                writeln!(
                    self.out,
                    "  %v{n} = insertvalue {ret} {result}, {t} {value}, {k}"
                )
                .unwrap();
                format!("%v{n}")
            };
        }
        writeln!(self.out, "  ret {ret} {result}").unwrap();
    }
}

pub struct DirectEntries {
    pub(super) sigs: BTreeMap<u32, DirectSig>,
    /// The entries that each file calling them defines too, for LLVM to inline.
    inline: BTreeMap<u32, Rendered>,
}

#[derive(Default)]
pub struct Chunk {
    pub bytes: usize,
    pub(super) bodies: BTreeMap<u32, Body>,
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
        self.bytes += b.code.len() + 48 * b.regs.len() + 20 * body.promoted.len() + 60 * transfers;
        self.bodies.insert(entry, body);
    }

    /// Resolve bl after lowering the whole module. A function with
    /// musttail exits needs the same single-argument signature as its tail targets.
    pub fn direct_entries(chunks: &[Self]) -> DirectEntries {
        let mut callers = BTreeMap::<u32, Vec<u32>>::new();
        let mut summaries = BTreeMap::new();
        let mut local_regs = BTreeMap::<u32, (u128, u128)>::new();
        for chunk in chunks {
            for (&entry, body) in &chunk.bodies {
                let b = &body.builder;
                if !b.tail && !body.hooked {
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
        // targets (hooks, tail transfers) can observe and change any slot.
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
        let mut direct = DirectEntries {
            sigs,
            inline: BTreeMap::new(),
        };
        for (&entry, body) in chunks.iter().flat_map(|chunk| &chunk.bodies) {
            // Inlining a function that passes values through the context grows the code.
            if body.small
                && let Some(sig) = direct.sigs.get(&entry)
                && sig.carries_all()
            {
                let rendered = body.render(&direct, Some(sig));
                direct.inline.insert(entry, rendered);
            }
        }
        direct
    }
    pub fn finish(&self, direct: &DirectEntries) -> String {
        let mut code = String::with_capacity(self.bytes);
        let mut refs = BTreeSet::new();
        let mut defs = BTreeSet::new();
        let mut external = BTreeSet::new();
        let mut hosts = BTreeSet::new();
        for (&entry, body) in &self.bodies {
            let my_sig = direct.sigs.get(&entry);
            let scope = body.builder.scope;
            let mut prefix = "fn";
            if body.hooked {
                prefix = "fn_orig";
                writeln!(
                    code,
                    "@hook_slot_{entry:08X} = hidden global ptr @fn_orig_{entry:08X}\n\
                     define hidden void @fn_{entry:08X}(ptr noalias %c) {{\n  \
                     %hook = load ptr, ptr @hook_slot_{entry:08X}\n  \
                     musttail call void %hook(ptr %c)\n  ret void\n}}"
                )
                .unwrap();
            }
            hosts.extend(body.builder.hosts.iter().cloned());
            let body = body.render(direct, my_sig);
            defs.insert(format!("fn_{entry:08X}"));
            refs.extend(body.refs);
            external.extend(body.direct_refs);
            let attr = if body.fp { " strictfp" } else { "" };
            let inline = if scope { " noinline" } else { "" };
            writeln!(code,"define hidden void @{prefix}_{entry:08X}(ptr noalias %c){inline}{attr} {{\n  %mem = load ptr, ptr @ir_mem_base").unwrap();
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
                let inline = direct.inline.contains_key(&entry);
                let definition = sig.definition(entry, inline, body.fp);
                writeln!(code, "define hidden {definition}").unwrap();
            }
            code.push_str(&body.code);
        }
        for name in hosts {
            writeln!(code, "declare void @{name}(ptr)").unwrap();
        }
        for name in refs.difference(&defs) {
            writeln!(code, "declare hidden void @{name}(ptr)").unwrap();
        }
        for t in external {
            if !defs.contains(&format!("fn_{t:08X}")) {
                let sig = &direct.sigs[&t];
                if let Some(callee) = direct.inline.get(&t) {
                    let definition = sig.definition(t, true, callee.fp);
                    writeln!(code, "define available_externally hidden {definition}").unwrap();
                    code.push_str(&callee.code);
                    continue;
                }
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
