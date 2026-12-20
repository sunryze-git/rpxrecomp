//! Textual LLVM backend for x86-64 Linux. Reject an entire function before publishing any IR.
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
    ir
}

pub struct Body {
    code: String,
    refs: BTreeSet<String>,
    calls: Vec<(usize, u32)>,
    tail: bool,
    fp: bool,
}
#[derive(Default)]
pub struct Chunk {
    pub bytes: usize,
    bodies: BTreeMap<u32, Body>,
}
impl Chunk {
    pub fn add(&mut self, entry: u32, body: Body) {
        self.bytes += body.code.len();
        self.bodies.insert(entry, body);
    }

    /// Resolve bl after fallback decisions for the whole module. A function with
    /// musttail exits needs the same single-argument signature as its tail targets.
    pub fn direct_entries(chunks: &[Self]) -> BTreeSet<u32> {
        let mut available = BTreeSet::new();
        let mut called = BTreeSet::new();
        for chunk in chunks {
            for (&entry, body) in &chunk.bodies {
                if !body.tail {
                    available.insert(entry);
                }
                called.extend(body.calls.iter().map(|&(_, t)| t));
            }
        }
        available.retain(|t| called.contains(t));
        available
    }
    pub fn finish(self, direct: &BTreeSet<u32>) -> String {
        let mut code = String::with_capacity(self.bytes);
        let mut refs = BTreeSet::new();
        let mut defs = BTreeSet::new();
        let mut external = BTreeSet::new();
        for (entry, body) in self.bodies {
            defs.insert(format!("fn_{entry:08X}"));
            refs.extend(body.refs);
            let attr = if body.fp { " strictfp" } else { "" };
            writeln!(code,"define hidden void @fn_{entry:08X}(ptr noalias %c){attr} {{\n  %mem = load ptr, ptr @ir_mem_base").unwrap();
            if direct.contains(&entry) {
                writeln!(code,"  tail call void @direct_{entry:08X}(ptr %c, ptr %mem){attr}\n  ret void\n}}\ndefine hidden void @direct_{entry:08X}(ptr noalias %c, ptr %mem){attr} {{").unwrap();
            }
            let mut prev = 0;
            let append = |code: &mut String, s: &str| {
                if body.fp {
                    code.push_str(s)
                } else {
                    code.push_str(&s.replace(" strictfp", ""))
                }
            };
            for (pos, t) in body.calls {
                append(&mut code, &body.code[prev..pos]);
                prev = pos;
                if direct.contains(&t) {
                    external.insert(t);
                    writeln!(code, "  call void @direct_{t:08X}(ptr %c, ptr %mem){attr}").unwrap();
                } else {
                    refs.insert(format!("fn_{t:08X}"));
                    writeln!(code, "  call void @fn_{t:08X}(ptr %c){attr}").unwrap();
                }
            }
            append(&mut code, &body.code[prev..]);
        }
        for name in refs.difference(&defs) {
            writeln!(code, "declare hidden void @{name}(ptr)").unwrap();
        }
        for t in external {
            if !defs.contains(&format!("fn_{t:08X}")) {
                writeln!(code, "declare hidden void @direct_{t:08X}(ptr, ptr)").unwrap();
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
    rounded: Option<(String, String)>,
    code: String,
    next: u32,
    refs: BTreeSet<String>,
    regs: BTreeMap<u32, bool>,
    reads: BTreeMap<u32, usize>,
    // Calls and exits need only the registers modified since the last reload.
    dirty: BTreeSet<u32>,
    joins: bool,
    events: Vec<(usize, bool, BTreeSet<u32>, bool)>,
    direct: BTreeMap<usize, u32>,
    tail: bool,
    fp: bool,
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
            let f = self.value(format!("bitcast i32 {bits} to float"));
            return self.value(format!("call double @llvm.experimental.constrained.fpext.f64.f32(float {f}, metadata !\"fpexcept.ignore\") strictfp"));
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
        self.reset_block_facts();
        self.events
            .push((self.code.len(), reload, self.dirty.clone(), self.joins));
        if reload {
            self.dirty.clear();
            self.joins = false;
        }
    }
    fn finish(mut self, helpers: String) -> Body {
        let mut out = String::new();
        let mut calls = Vec::new();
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
        let mut prev = 0;
        for (event, (at, reload, dirty, joins)) in self.events.into_iter().enumerate() {
            out.push_str(&self.code[prev..at]);
            prev = at;
            for &off in &promoted {
                let written = self.regs[&off];
                if !reload && !(written && (joins || dirty.contains(&off))) {
                    continue;
                }
                let (src, dst) = if reload { ('p', 'r') } else { ('r', 'p') };
                self.next += 1;
                let n = self.next;
                let t = ty(off);
                writeln!(
                    out,
                    "  %v{n} = load {t}, ptr %{src}{off}\n  store {t} %v{n}, ptr %{dst}{off}"
                )
                .unwrap();
            }
            if let Some(&target) = self.direct.get(&event) {
                calls.push((out.len(), target));
            }
        }
        out.push_str(&self.code[prev..]);
        out.push_str("}\n");
        out.push_str(&helpers);
        Body {
            code: out,
            refs: self.refs,
            calls,
            tail: self.tail,
            fp: self.fp,
        }
    }
    fn read(&mut self, offset: u32, t: &str) -> String {
        if let Some(v) = self.pending_fp.get(&offset).cloned() {
            return self.materialize(v);
        }
        if offset >= 648 && offset < 700 {
            let p = self.ptr(offset);
            return self.value(format!("load {t}, ptr {p}"));
        }
        assert_eq!(ty(offset), t);
        *self.reads.entry(offset).or_default() += 1;
        self.regs.entry(offset).or_default();
        self.value(format!("load {t}, ptr %r{offset}"))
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
        self.dirty.insert(offset);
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
        let p = self.ptr(712);
        let att = self.value(format!("load atomic i8, ptr {p} monotonic, align 1"));
        let test = self.value(format!("icmp ne i8 {att}, 0"));
        writeln!(
            self.code,
            "  br i1 {test}, label %interrupt{pc}, label %resume{pc}, !prof !0\ninterrupt{pc}:"
        )
        .unwrap();
        self.sync(false);
        writeln!(
            self.code,
            "  call void @ppc_interrupt(ptr %c, i32 {pc}) strictfp"
        )
        .unwrap();
        self.sync(true);
        writeln!(self.code, "  br label %resume{pc}\nresume{pc}:").unwrap();
        self.joins = true;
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
        self.sync(false);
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
        self.sync(true);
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
            19 if x == 150 => self
                .code
                .push_str("  call void asm sideeffect \"\", \"~{memory}\"()\n"),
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
                    self.sync(false);
                    writeln!(
                        self.code,
                        "  call void @ir_quant(ptr %c, ptr %mem, i32 {ea}, i32 {}) strictfp",
                        i.0
                    )
                    .unwrap();
                    self.sync(true);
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
                    let v=self.value(format!("call double @llvm.experimental.constrained.fma.f64(double {l}, double {m}, double {r}, metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp"));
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
        let ret = match leaf.live_out.as_slice() {
            [] => "void".to_string(),
            [one] => ty(*one).to_string(),
            [a, b] => format!("{{{},{}}}", ty(*a), ty(*b)),
            _ => unreachable!(),
        };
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
            let wide = if width == 64 {
                bits.clone()
            } else {
                self.value(format!("zext i{width} {bits} to i64"))
            };
            let path = if stack && update.is_none() {
                "preserve_allcc void @stack_store"
            } else {
                "void @ir_store"
            };
            writeln!(self.code,"  call {path}(ptr %c, ptr %mem, i32 {ea}, i64 {wide}, i32 {width}, i1 {}) strictfp\n  br label %done{pc}\nfast{pc}:",stack as u8).unwrap();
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
    let mut helpers = String::new();
    b.sync(true);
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
        if label || matches!(op, Op::Branch(_) | Op::Bdnz(_) | Op::Return) {
            b.reset_block_facts();
        }
        if label {
            if fall.is_some() {
                writeln!(b.code, "  br label %L{pc}").unwrap()
            }
            writeln!(b.code, "L{pc}:").unwrap();
            b.joins = true;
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
                let ctr = b.read(644, "i32");
                b.sync(false);
                let target = b.value(format!("call ptr @ir_lookup(i32 {ctr}) strictfp"));
                writeln!(b.code, "  call void {target}(ptr %c) strictfp").unwrap();
                b.sync(true);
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
                    b.sync(false);
                    if let Some(name) = import {
                        writeln!(b.code, "  call void @{name}(ptr %c) strictfp").unwrap();
                        b.refs.insert(name);
                    } else {
                        b.direct.insert(b.events.len() - 1, t);
                    }
                    b.sync(true);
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
                    b.sync(false);
                    b.code.push_str("  ret void\n")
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
    Some(b.finish(helpers))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::rpx::Rpx;
    use std::process::Command;

    #[test]
    #[ignore = "requires Linux x86-64 and clang, run by check-ppc-diff-llvm"]
    fn llvm_edges() {
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("llvm-edges")).unwrap();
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
        ] {
            let mut rpx = Rpx::from_code(entry, entry, &words);
            if entry == 0x6000 {
                rpx.import_branches.insert(0x600c, 0);
            }
            let program = Program::analyze(&rpx, &Default::default());
            let f = &program.functions[0];
            let body = lower(&program, f, true, "", |_| true).unwrap();
            if entry == 0xd000 {
                assert!(body.code.contains("call fastcc {double,double}"))
            }
            if entry == 0xf000 {
                assert!(!body.code.contains("@widen(") && !body.code.contains("@cut("))
            }
            if entry == 0x2000 {
                assert!(!body.code.contains("~{memory}"));
                assert!(body.code.contains("load atomic"));
            }
            if entry == 0x3000 {
                assert!(lower(&program, f, true, "", |_| false).is_none());
            }
            if entry == 0x5000 {
                assert!(body.code.contains("call fastcc {i32,i32}"))
            }
            let mut chunk = Chunk::default();
            chunk.add(entry, body);
            ir.push_str(&chunk.finish(&BTreeSet::new()));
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
        assert!(text.contains("  call void @direct_0000A008(ptr %c, ptr %mem)"));
        assert!(!text.contains("strictfp"));
        ir.push_str(&text);
        let ll = scratch.path.join("edges.ll");
        let exe = scratch.path.join("edges");
        std::fs::write(&ll, ir).unwrap();
        assert!(
            Command::new("clang")
                .args([
                    "-O2",
                    "-frounding-math",
                    "-ffp-contract=off",
                    "-Iruntime",
                    "tests/llvm_edges.c"
                ])
                .arg(ll)
                .arg("-lm")
                .arg("-o")
                .arg(&exe)
                .status()
                .unwrap()
                .success()
        );
        assert!(Command::new(exe).status().unwrap().success());
    }
}
