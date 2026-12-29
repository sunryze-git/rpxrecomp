//! ARMv5TE and Thumb instructions for the big-endian ARM926EJ-S.
//! Decode into local SSA operations and a separate control transfer. Bit 0
//! of branch targets selects Thumb state. Reads of PC are constants.

use std::fmt::Write as _;

#[derive(Clone, Debug, PartialEq)]
pub enum Flow {
    Next,
    /// A branch; the target carries its mode in bit 0.
    Jump(u32),
    CondJump(u32),
    /// A call that returns to the next instruction.
    Call(u32),
    CondCall(u32),
    /// Leaves the function through the link register, its value in `target` when the instruction loads it.
    Return,
    CondReturn,
    /// Continues at the address in `target`, with its mode in bit 0 when `interworks`.
    Indirect {
        interworks: bool,
    },
    CondIndirect {
        interworks: bool,
    },
    /// Calls the address in `target` (BLX register), returning to the next instruction.
    IndirectCall,
    CondIndirectCall,
    /// An instruction the translator does not handle; reports a fault if reached.
    Stop,
}

#[derive(Clone, Debug)]
pub struct Insn {
    pub len: u32,
    /// Canonical mnemonic, without condition or flag suffixes, for checks against a disassembler.
    pub mnemonic: &'static str,
    pub cond: Option<u32>,
    pub ops: Ops,
    pub target: Option<Value>,
    pub flow: Flow,
    /// The literal a PC-relative load reads, so the analysis can find code addresses in it.
    pub literal: Option<u32>,
    /// The instruction is `mov lr, pc` (or the like): an indirect jump right after it is a call.
    pub links_next: bool,
    /// Registers the instruction pops from the stack.
    pub popped: u32,
    /// The register a BX jumps through.
    pub branch_reg: Option<u32>,
    /// The register a literal load writes.
    pub literal_reg: Option<u32>,
}

/// Reads a word of read-only code; PC-relative loads from it become constants.
pub trait Code {
    fn code_word(&self, addr: u32) -> Option<u32>;
}

fn sext(value: u32, bits: u32) -> u32 {
    let shift = 32 - bits;
    (((value << shift) as i32) >> shift) as u32
}

// ARMContext starts with 16 registers followed by five 32-bit flags.
const N: u32 = 16;
const Z: u32 = 17;
const C: u32 = 18;
const V: u32 = 19;
const Q: u32 = 20;

pub const HEADER: &str = r#"@ios_mem_base = internal constant i64 34359738368
declare i16 @llvm.bswap.i16(i16)
declare i32 @llvm.bswap.i32(i32)
declare i32 @llvm.fshr.i32(i32, i32, i32)
declare i32 @llvm.ctlz.i32(i32, i1 immarg)
declare i32 @llvm.sadd.sat.i32(i32, i32)
declare i32 @llvm.ssub.sat.i32(i32, i32)
declare void @ios_syscall(ptr, i32)
declare void @arm_call(ptr, i32)
declare void @arm_bad_branch(ptr, i32, i32) cold noreturn
declare void @arm_unsupported(ptr, i32, i32) cold noreturn
"#;

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Value {
    Imm(u32),
    Temp(u32),
}
use Value::*;

impl std::fmt::Display for Value {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Imm(n) => write!(f, "{n}"),
            Temp(n) => write!(f, "%v{n}"),
        }
    }
}

// SSA names are local to a function. Instructions record their operations before
// analysis, then emit with the function's current numbering.
#[derive(Clone, Debug)]
enum Op {
    Read(u32),
    Write(u32, Value),
    Binary(&'static str, u32, Value, Value),
    Cast(&'static str, u32, Value, u32),
    Select(Value, Value, Value),
    Load(Value, u32),
    Store(Value, u32, Value),
    Intrinsic(&'static str, Value, Value),
    Syscall(u32),
    Unsupported(u32, u32),
}

#[derive(Default, Clone, Debug)]
pub struct Ops(Vec<Op>);

impl Ops {
    fn push(&mut self, op: Op) -> Value {
        let value = Temp(self.0.len() as u32);
        self.0.push(op);
        value
    }
    fn read(&mut self, r: u32) -> Value {
        self.push(Op::Read(r))
    }
    fn reg(&mut self, r: u32, pc: u32) -> Value {
        if r == 15 { Imm(pc) } else { self.read(r) }
    }
    fn write(&mut self, r: u32, v: Value) {
        self.push(Op::Write(r, v));
    }
    fn bin(&mut self, op: &'static str, a: Value, b: Value) -> Value {
        self.push(Op::Binary(op, 32, a, b))
    }
    fn wide(&mut self, op: &'static str, a: Value, b: Value) -> Value {
        self.push(Op::Binary(op, 64, a, b))
    }
    fn cast(&mut self, op: &'static str, from: u32, v: Value, to: u32) -> Value {
        self.push(Op::Cast(op, from, v, to))
    }
    fn extend(&mut self, v: Value, signed: bool) -> Value {
        self.cast(if signed { "sext" } else { "zext" }, 32, v, 64)
    }
    fn low(&mut self, v: Value) -> Value {
        self.cast("trunc", 64, v, 32)
    }
    fn select(&mut self, cond: Value, a: Value, b: Value) -> Value {
        self.push(Op::Select(cond, a, b))
    }
    fn load(&mut self, a: Value, bits: u32, signed: bool) -> Value {
        let v = self.push(Op::Load(a, bits));
        if bits == 32 {
            v
        } else {
            self.cast(if signed { "sext" } else { "zext" }, bits, v, 32)
        }
    }
    fn store(&mut self, a: Value, bits: u32, v: Value) {
        let v = if bits == 32 {
            v
        } else {
            self.cast("trunc", 32, v, bits)
        };
        self.push(Op::Store(a, bits, v));
    }
    pub fn writes(&self, r: u32) -> bool {
        self.0
            .iter()
            .any(|op| matches!(op, Op::Write(rd, _) if *rd == r))
    }
    pub fn saves_lr(&self, r: u32) -> bool {
        matches!(self.0.as_slice(), [Op::Read(14), Op::Write(rd, Temp(0))] if *rd == r)
    }
    pub fn traps(&self) -> bool {
        matches!(self.0.last(), Some(Op::Unsupported(..)))
    }

    fn emit(&self, out: &mut String, base: u32) {
        let val = |v| match v {
            Temp(i) => Temp(base + i),
            imm => imm,
        };
        for (i, op) in self.0.iter().enumerate() {
            let id = base + i as u32;
            let dst = Temp(id);
            let line = match *op {
                Op::Read(r) => writeln!(
                    out,
                    "  %p{id} = getelementptr i32, ptr %c, i32 {r}\n  {dst} = load i32, ptr %p{id}"
                ),
                Op::Write(r, v) => writeln!(
                    out,
                    "  %p{id} = getelementptr i32, ptr %c, i32 {r}\n  store i32 {}, ptr %p{id}",
                    val(v)
                ),
                Op::Binary(op, bits, a, b) => {
                    writeln!(out, "  {dst} = {op} i{bits} {}, {}", val(a), val(b))
                }
                Op::Cast(op, from, v, to) => {
                    writeln!(out, "  {dst} = {op} i{from} {} to i{to}", val(v))
                }
                Op::Select(cond, a, b) => writeln!(
                    out,
                    "  {dst} = select i1 {}, i32 {}, i32 {}",
                    val(cond),
                    val(a),
                    val(b)
                ),
                Op::Load(a, bits) | Op::Store(a, bits, _) => {
                    writeln!(out,"  %base{id} = load i64, ptr @ios_mem_base\n  %off{id} = zext i32 {} to i64\n  %addr{id} = add i64 %base{id}, %off{id}\n  %p{id} = inttoptr i64 %addr{id} to ptr",val(a)).unwrap();
                    if let Op::Store(_, _, v) = *op {
                        let v = val(v);
                        if bits != 8 {
                            writeln!(
                                out,
                                "  {dst} = call i{bits} @llvm.bswap.i{bits}(i{bits} {v})"
                            )
                            .unwrap();
                        }
                        writeln!(
                            out,
                            "  store i{bits} {}, ptr %p{id}, align 1",
                            if bits == 8 { v } else { dst }
                        )
                    } else if bits == 8 {
                        writeln!(out, "  {dst} = load i8, ptr %p{id}, align 1")
                    } else {
                        writeln!(
                            out,
                            "  %raw{id} = load i{bits}, ptr %p{id}, align 1\n  {dst} = call i{bits} @llvm.bswap.i{bits}(i{bits} %raw{id})"
                        )
                    }
                }
                Op::Intrinsic("ctlz", a, _) => writeln!(
                    out,
                    "  {dst} = call i32 @llvm.ctlz.i32(i32 {}, i1 false)",
                    val(a)
                ),
                Op::Intrinsic("fshr", a, b) => writeln!(
                    out,
                    "  {dst} = call i32 @llvm.fshr.i32(i32 {0}, i32 {0}, i32 {1})",
                    val(a),
                    val(b)
                ),
                Op::Intrinsic(name, a, b) => writeln!(
                    out,
                    "  {dst} = call i32 @llvm.{name}.i32(i32 {}, i32 {})",
                    val(a),
                    val(b)
                ),
                Op::Syscall(n) => writeln!(out, "  call void @ios_syscall(ptr %c, i32 {n})"),
                Op::Unsupported(addr, word) => writeln!(
                    out,
                    "  call void @arm_unsupported(ptr %c, i32 {addr}, i32 {word})\n  unreachable"
                ),
            };
            line.unwrap();
        }
    }
    fn len(&self) -> u32 {
        self.0.len() as u32
    }
    fn bit(&mut self, a: Value, n: u32) -> Value {
        let x = self.bin("lshr", a, Imm(n));
        self.bin("and", x, Imm(1))
    }
    fn nz(&mut self, r: Value) {
        let n = self.bin("lshr", r, Imm(31));
        let z = self.bin("icmp eq", r, Imm(0));
        let z = self.cast("zext", 1, z, 32);
        self.write(N, n);
        self.write(Z, z);
    }
    fn overflow(&mut self, a: Value, b: Value, r: Value) -> Value {
        let x = self.bin("xor", a, r);
        let y = self.bin("xor", b, r);
        let both = self.bin("and", x, y);
        self.bin("lshr", both, Imm(31))
    }
    fn add(&mut self, a: Value, b: Value, carry: Value, set: bool) -> Value {
        if !set {
            let sum = self.bin("add", a, b);
            return if carry == Imm(0) {
                sum
            } else {
                self.bin("add", sum, carry)
            };
        }
        let x = self.extend(a, false);
        let y = self.extend(b, false);
        let c = self.extend(carry, false);
        let sum = self.wide("add", x, y);
        let sum = self.wide("add", sum, c);
        let r = self.low(sum);
        self.nz(r);
        let hi = self.wide("lshr", sum, Imm(32));
        let hi = self.low(hi);
        self.write(C, hi);
        let v = self.overflow(a, b, r);
        self.write(V, v);
        r
    }
    fn alu(&mut self, op: u32, a: Value, b: Value, set: bool) -> Value {
        let inverted = |s: &mut Self, x| s.bin("xor", x, Imm(u32::MAX));
        let r = match op {
            0 | 8 => self.bin("and", a, b),
            1 | 9 => self.bin("xor", a, b),
            2..=7 | 10 | 11 => {
                let (a, b) = if matches!(op, 3 | 7) { (b, a) } else { (a, b) };
                let sub = matches!(op, 2 | 3 | 6 | 7 | 10);
                let b = if sub { inverted(self, b) } else { b };
                let c = if matches!(op, 5..=7) {
                    self.read(C)
                } else {
                    Imm(sub as u32)
                };
                return self.add(a, b, c, set);
            }
            12 => self.bin("or", a, b),
            13 => b,
            14 => {
                let inv = inverted(self, b);
                self.bin("and", a, inv)
            }
            15 => inverted(self, b),
            _ => unreachable!(),
        };
        if set {
            self.nz(r);
        }
        r
    }
    // Mask every variable shift before executing it. The architectural result
    // and carry still distinguish 0, 32, and larger register amounts.
    fn shift(&mut self, kind: u32, v: Value, n: Value, carry: bool) -> Value {
        if n == Imm(0) {
            return v;
        }
        let masked = self.bin("and", n, Imm(31));
        let r = if kind == 3 {
            self.push(Op::Intrinsic("fshr", v, masked))
        } else {
            let shifted = self.bin(["shl", "lshr", "ashr"][kind as usize], v, masked);
            let small = self.bin("icmp ult", n, Imm(32));
            let high = if kind == 2 {
                self.bin("ashr", v, Imm(31))
            } else {
                Imm(0)
            };
            self.select(small, shifted, high)
        };
        if carry {
            let idx = if kind == 0 {
                self.bin("sub", Imm(32), n)
            } else {
                self.bin("sub", n, Imm(1))
            };
            let idx = self.bin("and", idx, Imm(31));
            let shifted = self.bin("lshr", v, idx);
            let mut cy = self.bin("and", shifted, Imm(1));
            if kind != 3 {
                let valid = self.bin("icmp ule", n, Imm(32));
                let high = if kind == 2 {
                    self.bin("lshr", v, Imm(31))
                } else {
                    Imm(0)
                };
                cy = self.select(valid, cy, high);
            }
            let zero = self.bin("icmp eq", n, Imm(0));
            let old = self.read(C);
            let cy = self.select(zero, old, cy);
            self.write(C, cy);
        }
        r
    }
    fn shifter(&mut self, word: u32, addr: u32, carry: bool) -> Value {
        if word >> 25 & 1 != 0 {
            let rotate = (word >> 8 & 15) * 2;
            let value = (word & 255).rotate_right(rotate);
            if carry && rotate != 0 {
                self.write(C, Imm(value >> 31));
            }
            return Imm(value);
        }
        let by_reg = word & 16 != 0;
        let pc = addr.wrapping_add(if by_reg { 12 } else { 8 });
        let v = self.reg(word & 15, pc);
        let k = word >> 5 & 3;
        let n = word >> 7 & 31;
        if by_reg {
            let rs = self.reg(word >> 8 & 15, pc);
            let amount = self.bin("and", rs, Imm(255));
            return self.shift(k, v, amount, carry);
        }
        if k == 3 && n == 0 {
            let old = self.read(C);
            let hi = self.bin("shl", old, Imm(31));
            let lo = self.bin("lshr", v, Imm(1));
            if carry {
                let cy = self.bin("and", v, Imm(1));
                self.write(C, cy);
            }
            return self.bin("or", hi, lo);
        }
        self.shift(k, v, Imm(if k != 0 && n == 0 { 32 } else { n }), carry)
    }
}

struct Builder {
    insn: Insn,
}

impl Builder {
    fn new(len: u32, mnemonic: &'static str) -> Builder {
        Builder {
            insn: Insn {
                len,
                mnemonic,
                cond: None,
                ops: Ops::default(),
                target: None,
                flow: Flow::Next,
                literal: None,
                links_next: false,
                popped: 0,
                branch_reg: None,
                literal_reg: None,
            },
        }
    }
    fn flow(mut self, flow: Flow) -> Builder {
        self.insn.flow = flow;
        self
    }
    fn done(self) -> Insn {
        self.insn
    }
    fn result(mut self, rd: u32, v: Value) -> Self {
        if rd == 15 {
            self.insn.target = Some(v);
        } else {
            self.insn.ops.write(rd, v);
        }
        self
    }
}

fn unsupported(len: u32, addr: u32, word: u32) -> Insn {
    let mut b = Builder::new(len, "unsupported");
    b.insn.ops.push(Op::Unsupported(addr, word));
    b.flow(Flow::Stop).done()
}

const DP_NAMES: [&str; 16] = [
    "and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc", "tst", "teq", "cmp", "cmn", "orr",
    "mov", "bic", "mvn",
];

fn data_processing(word: u32, addr: u32) -> Insn {
    let op = word >> 21 & 15;
    let set = word >> 20 & 1 != 0;
    let rn = word >> 16 & 15;
    let rd = word >> 12 & 15;
    let immediate = word >> 25 & 1 != 0;
    let compare = (8..=11).contains(&op);
    let logical = matches!(op, 0 | 1 | 8 | 9 | 12..=15);
    let mut b = Builder::new(4, DP_NAMES[op as usize]);
    let s = &mut b.insn.ops;
    let operand = s.shifter(word, addr, set && logical);
    let pc = addr.wrapping_add(if !immediate && word & 16 != 0 { 12 } else { 8 });
    let a = if matches!(op, 13 | 15) {
        Imm(0)
    } else {
        s.reg(rn, pc)
    };
    let r = s.alu(op, a, operand, set);
    if compare {
        return b.done();
    }
    if rd == 15 {
        if set {
            return unsupported(4, addr, word);
        }
        let flow = if op == 13 && !immediate && word & 0xfff == 14 {
            Flow::Return
        } else {
            Flow::Indirect { interworks: false }
        };
        return b.result(rd, r).flow(flow).done();
    }
    b.insn.links_next = op == 13 && !immediate && word & 0xfff == 15 && rd == 14 && !set;
    b.result(rd, r).done()
}

impl Ops {
    fn long_product(
        &mut self,
        word: u32,
        a: Value,
        b: Value,
        signed: bool,
        accumulate: bool,
        set: bool,
    ) {
        let hi = word >> 16 & 15;
        let lo = word >> 12 & 15;
        let a = self.extend(a, signed);
        let b = self.extend(b, signed);
        let mut p = self.wide("mul", a, b);
        if accumulate {
            let h = self.read(hi);
            let l = self.read(lo);
            let h = self.extend(h, false);
            let l = self.extend(l, false);
            let h = self.wide("shl", h, Imm(32));
            let sum = self.wide("or", h, l);
            p = self.wide("add", p, sum);
        }
        let l = self.low(p);
        let h = self.wide("lshr", p, Imm(32));
        let h = self.low(h);
        self.write(lo, l);
        self.write(hi, h);
        if set {
            let n = self.bin("lshr", h, Imm(31));
            let z = self.wide("icmp eq", p, Imm(0));
            let z = self.cast("zext", 1, z, 32);
            self.write(N, n);
            self.write(Z, z);
        }
    }
    fn qadd(&mut self, a: Value, b: Value, sub: bool, saturate: bool) -> Value {
        let r = self.bin(if sub { "sub" } else { "add" }, a, b);
        let rhs = if sub {
            self.bin("xor", b, Imm(u32::MAX))
        } else {
            b
        };
        let overflow = self.overflow(a, rhs, r);
        let old = self.read(Q);
        let q = self.bin("or", old, overflow);
        self.write(Q, q);
        if saturate {
            self.push(Op::Intrinsic(
                if sub { "ssub.sat" } else { "sadd.sat" },
                a,
                b,
            ))
        } else {
            r
        }
    }
    fn half(&mut self, r: u32, top: bool) -> Value {
        let v = self.read(r);
        if top {
            self.bin("ashr", v, Imm(16))
        } else {
            let v = self.cast("trunc", 32, v, 16);
            self.cast("sext", 16, v, 32)
        }
    }
    fn set_flags(&mut self, v: Value) {
        for r in N..=Q {
            let bit = self.bit(v, 31 - (r - N));
            self.write(r, bit);
        }
    }
}

fn multiply(word: u32) -> Insn {
    let set = word >> 20 & 1 != 0;
    let accumulate = word >> 21 & 1 != 0;
    let signed = word >> 22 & 1 != 0;
    let long = word >> 23 & 1 != 0;
    let name = if long {
        ["umull", "umlal", "smull", "smlal"][(word >> 21 & 3) as usize]
    } else if accumulate {
        "mla"
    } else {
        "mul"
    };
    let mut b = Builder::new(4, name);
    let s = &mut b.insn.ops;
    let a = s.read(word & 15);
    let m = s.read(word >> 8 & 15);
    if long {
        s.long_product(word, a, m, signed, accumulate, set);
    } else {
        let mut p = s.bin("mul", a, m);
        if accumulate {
            let n = s.read(word >> 12 & 15);
            p = s.bin("add", p, n);
        }
        s.write(word >> 16 & 15, p);
        if set {
            s.nz(p);
        }
    }
    b.done()
}

fn dsp_multiply(word: u32) -> Insn {
    let rd = word >> 16 & 15;
    let rn = word >> 12 & 15;
    let x = word & 32 != 0;
    let y = word & 64 != 0;
    let op = word >> 21 & 3;
    let name = match op {
        0 => "smla",
        1 if x => "smulw",
        1 => "smlaw",
        2 => "smlal",
        _ => "smul",
    };
    let mut b = Builder::new(4, name);
    let s = &mut b.insn.ops;
    let a = if op == 1 {
        s.read(word & 15)
    } else {
        s.half(word & 15, x)
    };
    let m = s.half(word >> 8 & 15, y);
    if op == 2 {
        s.long_product(word, a, m, true, true, false);
        return b.done();
    }
    let mut p = if op == 1 {
        let a = s.extend(a, true);
        let m = s.extend(m, true);
        let p = s.wide("mul", a, m);
        let p = s.wide("ashr", p, Imm(16));
        s.low(p)
    } else {
        s.bin("mul", a, m)
    };
    if op == 0 || op == 1 && !x {
        let n = s.read(rn);
        p = s.qadd(p, n, false, false);
    }
    s.write(rd, p);
    b.done()
}

// Snapshot both the address and the store operands before writeback. On loads
// the destination wins when it aliases the base.
fn single(word: u32, addr: u32, extra: bool, code: Option<&dyn Code>) -> Insn {
    let pre = word >> 24 & 1 != 0;
    let up = word >> 23 & 1 != 0;
    let writeback = word >> 21 & 1 != 0 || !pre;
    let load = word >> 20 & 1 != 0;
    let rn = word >> 16 & 15;
    let rd = word >> 12 & 15;
    let pc = addr.wrapping_add(8);
    let register = if extra {
        word >> 22 & 1 == 0
    } else {
        word >> 25 & 1 != 0
    };
    let (name, bits, signed, load) = if extra {
        match (load, word >> 5 & 3) {
            (true, 1) => ("ldrh", 16, false, true),
            (true, 2) => ("ldrsb", 8, true, true),
            (true, 3) => ("ldrsh", 16, true, true),
            (false, 1) => ("strh", 16, false, false),
            (false, 2) => ("ldrd", 64, false, true),
            (false, 3) => ("strd", 64, false, false),
            _ => return unsupported(4, addr, word),
        }
    } else {
        let byte = word >> 22 & 1 != 0;
        let name = match (load, byte) {
            (true, true) => "ldrb",
            (true, false) => "ldr",
            (false, true) => "strb",
            _ => "str",
        };
        (name, if byte { 8 } else { 32 }, false, load)
    };
    if extra && (load && rd == 15 || bits == 64 && (rd & 1 != 0 || rd == 14))
        || !extra && register && word & 16 != 0
    {
        return unsupported(4, addr, word);
    }
    let mut b = Builder::new(4, name);
    let imm = if extra {
        (word >> 4 & 0xf0) | (word & 15)
    } else {
        word & 0xfff
    };
    if !register
        && rn == 15
        && pre
        && !writeback
        && load
        && bits == 32
        && let Some(value) = code.and_then(|c| {
            c.code_word(if up {
                pc.wrapping_add(imm)
            } else {
                pc.wrapping_sub(imm)
            })
        })
    {
        b.insn.literal = Some(value);
        b.insn.literal_reg = Some(rd);
        if rd == 15 {
            b.insn.flow = Flow::Indirect { interworks: true };
        }
        return b.result(rd, Imm(value)).done();
    }
    let s = &mut b.insn.ops;
    let base = s.reg(rn, pc);
    let off = if !register {
        Imm(imm)
    } else if extra {
        s.reg(word & 15, pc)
    } else {
        s.shifter(word & !0x0200_0000, addr, false)
    };
    let end = s.bin(if up { "add" } else { "sub" }, base, off);
    let a = if pre { end } else { base };
    let size = bits.min(32);
    let mut values = Vec::new();
    for i in 0..if bits == 64 { 2 } else { 1 } {
        let at = if i == 0 { a } else { s.bin("add", a, Imm(4)) };
        if load {
            values.push(s.load(at, size, signed));
        } else {
            let v = s.reg(rd + i, addr.wrapping_add(12));
            s.store(at, size, v);
        }
    }
    if writeback && rn != 15 {
        s.write(rn, end);
    }
    for (i, v) in values.into_iter().enumerate() {
        b = b.result(rd + i as u32, v);
    }
    let pop = !extra && rn == 13 && !pre && up && !register && imm == 4;
    if load && rd == 15 {
        b.insn.flow = if pop {
            Flow::Return
        } else {
            Flow::Indirect { interworks: true }
        };
    } else if load && pop {
        b.insn.popped = 1 << rd;
    }
    b.done()
}

impl Ops {
    fn block(
        &mut self,
        rn: u32,
        mask: u32,
        load: bool,
        pre: bool,
        up: bool,
        writeback: bool,
        pc: u32,
    ) -> Option<Value> {
        let bytes = 4 * mask.count_ones();
        let base = self.read(rn);
        let end = self.bin(if up { "add" } else { "sub" }, base, Imm(bytes));
        let start = if up { base } else { end };
        let mut target = None;
        for (i, r) in (0..16).filter(|r| mask >> r & 1 != 0).enumerate() {
            let offset = 4 * (i as u32 + u32::from(pre == up));
            let a = self.bin("add", start, Imm(offset));
            if load {
                let v = self.load(a, 32, false);
                if r == 15 {
                    target = Some(v);
                } else {
                    self.write(r, v);
                }
            } else {
                let v = self.reg(r, pc);
                self.store(a, 32, v);
            }
        }
        if writeback && (!load || mask >> rn & 1 == 0) {
            self.write(rn, end);
        }
        target
    }
}

fn block_transfer(word: u32, addr: u32) -> Insn {
    let pre = word >> 24 & 1 != 0;
    let up = word >> 23 & 1 != 0;
    let user = word >> 22 & 1 != 0;
    let writeback = word >> 21 & 1 != 0;
    let load = word >> 20 & 1 != 0;
    let rn = word >> 16 & 15;
    let mask = word & 0xffff;
    if mask == 0 || rn == 15 || user && load && mask & 0x8000 != 0 {
        return unsupported(4, addr, word);
    }
    let mut b = Builder::new(4, if load { "ldm" } else { "stm" });
    b.insn.target = b
        .insn
        .ops
        .block(rn, mask, load, pre, up, writeback, addr.wrapping_add(12));
    let pop = load && rn == 13 && writeback && up && !pre;
    if pop {
        b.insn.popped = mask & 0x7fff;
    }
    if b.insn.target.is_some() {
        b.insn.flow = if pop || mask & 0x2000 != 0 {
            Flow::Return
        } else {
            Flow::Indirect { interworks: true }
        };
    }
    b.done()
}

fn misc(word: u32, addr: u32) -> Option<Insn> {
    let rd = word >> 12 & 15;
    let rm = word & 15;
    let mut b = Builder::new(4, "mrs");
    let s = &mut b.insn.ops;
    if word & 0x0fbf_0fff == 0x010f_0000 {
        if word >> 22 & 1 != 0 {
            return Some(unsupported(4, addr, word));
        }
        let mut value = Imm(16);
        for r in N..=Q {
            let v = s.read(r);
            let shifted = s.bin("shl", v, Imm(31 - (r - N)));
            value = s.bin("or", value, shifted);
        }
        s.write(rd, value);
    } else if word & 0x0fb0_fff0 == 0x0120_f000 {
        if word >> 22 & 1 != 0 {
            return Some(unsupported(4, addr, word));
        }
        b.insn.mnemonic = "msr";
        if word >> 19 & 1 != 0 {
            let v = s.read(rm);
            s.set_flags(v);
        }
    } else if matches!(word & 0x0fff_fff0, 0x012f_ff10 | 0x012f_ff30) {
        b.insn.target = Some(s.reg(rm, addr.wrapping_add(8)));
        if word & 32 != 0 {
            b.insn.mnemonic = "blx";
            b.insn.flow = Flow::IndirectCall;
        } else {
            b.insn.mnemonic = "bx";
            b.insn.branch_reg = Some(rm);
            b.insn.flow = if rm == 14 {
                Flow::Return
            } else {
                Flow::Indirect { interworks: true }
            };
        }
    } else if word & 0x0fff_0ff0 == 0x016f_0f10 {
        b.insn.mnemonic = "clz";
        let v = s.read(rm);
        let r = s.push(Op::Intrinsic("ctlz", v, Imm(0)));
        s.write(rd, r);
    } else if word & 0x0f90_00f0 == 0x0100_0050 {
        let op = word >> 21 & 3;
        b.insn.mnemonic = ["qadd", "qsub", "qdadd", "qdsub"][op as usize];
        let m = s.read(rm);
        let n = s.read(word >> 16 & 15);
        let n = if op >= 2 {
            s.qadd(n, n, false, true)
        } else {
            n
        };
        let r = s.qadd(m, n, op & 1 != 0, true);
        s.write(rd, r);
    } else if word & 0x0f90_0090 == 0x0100_0080 {
        return Some(dsp_multiply(word));
    } else {
        return None;
    }
    Some(b.done())
}

/// The ARM instruction `word` at `addr`.
pub fn arm(word: u32, addr: u32, code: &dyn Code) -> Insn {
    let cond = word >> 28;
    if cond == 0xF {
        // Unconditional space: BLX (immediate) and PLD.
        if word >> 25 & 7 == 5 {
            let target = addr
                .wrapping_add(8)
                .wrapping_add(sext(word & 0xFF_FFFF, 24) << 2)
                .wrapping_add(word >> 23 & 2);
            return Builder::new(4, "blx").flow(Flow::Call(target | 1)).done();
        }
        if word & 0x0D70_F000 == 0x0550_F000 {
            return Builder::new(4, "pld").done();
        }
        return unsupported(4, addr, word);
    }
    // IOSU's syscalls are permanently undefined instructions with the number in bits 8-15.
    if word & 0xFFF0_00FF == 0xE7F0_00F0 {
        let number = word >> 8 & 0xFFF;
        let mut b = Builder::new(4, "udf");
        b.insn.ops.push(Op::Syscall(number));
        return b.done();
    }
    let mut insn = match word >> 25 & 7 {
        0 => {
            if word & 0x0FC0_00F0 == 0x0000_0090 || word & 0x0F80_00F0 == 0x0080_0090 {
                multiply(word)
            } else if word & 0x0FB0_0FF0 == 0x0100_0090 {
                let byte = word >> 22 & 1 != 0;
                let (rn, rd, rm) = (word >> 16 & 0xF, word >> 12 & 0xF, word & 0xF);
                let mut b = Builder::new(4, if byte { "swpb" } else { "swp" });
                let s = &mut b.insn.ops;
                let bits = if byte { 8 } else { 32 };
                let a = s.read(rn);
                let v = s.load(a, bits, false);
                let m = s.read(rm);
                s.store(a, bits, m);
                s.write(rd, v);
                b.done()
            } else if word & 0x90 == 0x90 && word & 0x60 != 0 {
                single(word, addr, true, None)
            } else if word & 0x0190_0000 == 0x0100_0000 {
                misc(word, addr).unwrap_or_else(|| unsupported(4, addr, word))
            } else {
                data_processing(word, addr)
            }
        }
        1 => {
            if word & 0x0190_0000 == 0x0100_0000 {
                if word & 0x0FB0_F000 == 0x0320_F000 {
                    let fields = word >> 16 & 0xF;
                    let value = (word & 0xFF).rotate_right((word >> 8 & 0xF) * 2);
                    let mut b = Builder::new(4, "msr");
                    if fields & 8 != 0 && word >> 22 & 1 == 0 {
                        b.insn.ops.set_flags(Imm(value));
                    }
                    b.done()
                } else {
                    unsupported(4, addr, word)
                }
            } else {
                data_processing(word, addr)
            }
        }
        2 | 3 => single(word, addr, false, Some(code)),
        4 => block_transfer(word, addr),
        5 => {
            let target = addr
                .wrapping_add(8)
                .wrapping_add(sext(word & 0xFF_FFFF, 24) << 2);
            if word >> 24 & 1 != 0 {
                Builder::new(4, "bl").flow(Flow::Call(target)).done()
            } else {
                Builder::new(4, "b").flow(Flow::Jump(target)).done()
            }
        }
        _ => unsupported(4, addr, word),
    };
    if cond != 0xE {
        insn.cond = Some(cond);
        insn.flow = match insn.flow {
            Flow::Jump(t) => Flow::CondJump(t),
            Flow::Call(t) => Flow::CondCall(t),
            Flow::Return => Flow::CondReturn,
            Flow::Indirect { interworks } => Flow::CondIndirect { interworks },
            Flow::IndirectCall => Flow::CondIndirectCall,
            other => other,
        };
        // A conditional instruction the translator does not handle reports itself only when it
        // runs; the code after it stays reachable.
        if insn.flow == Flow::Stop {
            insn.flow = Flow::Next;
        }
    }
    insn
}

fn thumb_alu(op: u32, rd: u32, rm: u32) -> Insn {
    let name = [
        "and", "eor", "lsl", "lsr", "asr", "adc", "sbc", "ror", "tst", "rsb", "cmp", "cmn", "orr",
        "mul", "bic", "mvn",
    ][op as usize];
    let mut b = Builder::new(2, name);
    let s = &mut b.insn.ops;
    let d = s.read(rd);
    let m = s.read(rm);
    let r = match op {
        2..=4 | 7 => {
            let n = s.bin("and", m, Imm(255));
            let r = s.shift(if op == 7 { 3 } else { op - 2 }, d, n, true);
            s.nz(r);
            r
        }
        9 => s.alu(2, Imm(0), m, true),
        13 => {
            let v = s.bin("mul", d, m);
            s.nz(v);
            v
        }
        _ => s.alu(op, d, m, true),
    };
    if !matches!(op, 8 | 10 | 11) {
        s.write(rd, r);
    }
    b.done()
}

fn thumb_memory(op: u32, rd: u32, rn: u32, offset: Option<u32>, imm: u32) -> Insn {
    let name = [
        "str", "strh", "strb", "ldrsb", "ldr", "ldrh", "ldrb", "ldrsh",
    ][op as usize];
    let bits = [32, 16, 8, 8, 32, 16, 8, 16][op as usize];
    let mut b = Builder::new(2, name);
    let s = &mut b.insn.ops;
    let base = s.read(rn);
    let off = if let Some(r) = offset {
        s.read(r)
    } else {
        Imm(imm)
    };
    let a = s.bin("add", base, off);
    if op < 3 {
        let v = s.read(rd);
        s.store(a, bits, v);
    } else {
        let v = s.load(a, bits, matches!(op, 3 | 7));
        s.write(rd, v);
    }
    b.done()
}

/// The Thumb instruction at `addr`, with the next halfword for BL and BLX.
pub fn thumb(half: u32, next: Option<u32>, addr: u32, code: &dyn Code) -> Insn {
    let pc = addr.wrapping_add(4);
    let lo = |shift: u32| half >> shift & 7;
    let group = half >> 11;
    let (rd, rn) = (lo(0), lo(3));
    match group {
        0..=2 => {
            let n = half >> 6 & 31;
            let name = if group == 0 && n == 0 {
                "mov"
            } else {
                ["lsl", "lsr", "asr"][group as usize]
            };
            let mut b = Builder::new(2, name);
            let s = &mut b.insn.ops;
            let m = s.read(rn);
            let r = s.shift(
                group,
                m,
                Imm(if group != 0 && n == 0 { 32 } else { n }),
                true,
            );
            s.nz(r);
            b.result(rd, r).done()
        }
        3..=7 => {
            let (op, rd, rn) = if group == 3 {
                (if half & 512 != 0 { 2 } else { 4 }, rd, rn)
            } else {
                ([13, 10, 4, 2][(group - 4) as usize], lo(8), lo(8))
            };
            let mut b = Builder::new(2, DP_NAMES[op as usize]);
            let s = &mut b.insn.ops;
            let a = s.read(rn);
            let m = if group != 3 {
                Imm(half & 255)
            } else if half & 1024 != 0 {
                Imm(lo(6))
            } else {
                s.read(lo(6))
            };
            let r = s.alu(op, a, m, true);
            if op != 10 {
                s.write(rd, r);
            }
            b.done()
        }
        8 => {
            if half & 1024 == 0 {
                return thumb_alu(half >> 6 & 15, rd, rn);
            }
            let op = half >> 8 & 3;
            let rd = rd | (half >> 4 & 8);
            let rm = half >> 3 & 15;
            let mut b = Builder::new(2, ["add", "cmp", "mov", "bx"][op as usize]);
            let s = &mut b.insn.ops;
            let m = s.reg(rm, pc);
            if op == 3 {
                if rm == 15 && half & 128 == 0 {
                    // BX PC switches back to ARM at the next word.
                    return b.flow(Flow::Jump(pc & !3)).done();
                }
                b.insn.target = Some(m);
                if half & 128 != 0 {
                    b.insn.mnemonic = "blx";
                    return b.flow(Flow::IndirectCall).done();
                }
                if rm == 14 {
                    return b.flow(Flow::Return).done();
                }
                b.insn.branch_reg = Some(rm);
                return b.flow(Flow::Indirect { interworks: true }).done();
            }
            let r = if op == 2 {
                b.insn.links_next = rd == 14 && rm == 15;
                if rd == 15 && rm == 14 {
                    let r = s.bin("or", m, Imm(1));
                    return b.result(rd, r).flow(Flow::Return).done();
                }
                m
            } else {
                let a = s.reg(rd, pc);
                if op == 1 {
                    s.alu(10, a, m, true);
                    return b.done();
                }
                s.bin("add", a, m)
            };
            if rd == 15 {
                b.insn.flow = Flow::Indirect { interworks: false };
            }
            b.result(rd, r).done()
        }
        9 => {
            let at = (pc & !3).wrapping_add((half & 255) * 4);
            let mut b = Builder::new(2, "ldr");
            let v = if let Some(value) = code.code_word(at) {
                b.insn.literal = Some(value);
                b.insn.literal_reg = Some(lo(8));
                Imm(value)
            } else {
                b.insn.ops.load(Imm(at), 32, false)
            };
            b.result(lo(8), v).done()
        }
        10 | 11 => thumb_memory(half >> 9 & 7, rd, rn, Some(lo(6)), 0),
        12..=17 => {
            let (op, scale) =
                [(0, 4), (4, 4), (2, 1), (6, 1), (1, 2), (5, 2)][(group - 12) as usize];
            thumb_memory(op, rd, rn, None, (half >> 6 & 31) * scale)
        }
        18 | 19 => thumb_memory(
            if group == 18 { 0 } else { 4 },
            lo(8),
            13,
            None,
            (half & 255) * 4,
        ),
        20 | 21 => {
            let mut b = Builder::new(2, "add");
            let s = &mut b.insn.ops;
            let imm = (half & 255) * 4;
            let v = if group == 20 {
                Imm((pc & !3).wrapping_add(imm))
            } else {
                let sp = s.read(13);
                s.bin("add", sp, Imm(imm))
            };
            b.result(lo(8), v).done()
        }
        22 | 23 => match half >> 8 & 15 {
            0 => {
                let sub = half & 128 != 0;
                let mut b = Builder::new(2, if sub { "sub" } else { "add" });
                let s = &mut b.insn.ops;
                let sp = s.read(13);
                let r = s.bin(b.insn.mnemonic, sp, Imm((half & 127) * 4));
                b.result(13, r).done()
            }
            4 | 5 | 12 | 13 => {
                let pop = half & 2048 != 0;
                let mask = (half & 255) | ((half >> 8 & 1) << if pop { 15 } else { 14 });
                let mut b = Builder::new(2, if pop { "pop" } else { "push" });
                b.insn.target = b.insn.ops.block(13, mask, pop, !pop, pop, true, pc);
                if pop {
                    b.insn.popped = mask & 0x7fff;
                }
                if b.insn.target.is_some() {
                    b.insn.flow = Flow::Return;
                }
                b.done()
            }
            _ => unsupported(2, addr, half),
        },
        24 | 25 => {
            let mask = half & 255;
            if mask == 0 {
                return unsupported(2, addr, half);
            }
            let load = group == 25;
            let mut b = Builder::new(2, if load { "ldm" } else { "stm" });
            b.insn.ops.block(lo(8), mask, load, false, true, true, pc);
            b.done()
        }
        0x1A | 0x1B => {
            let cond = half >> 8 & 0xF;
            // The kernel's SVC vector returns at once from `svc 0xAB`, ARM semihosting
            // (0x0812dd24); any other SVC stops the thread.
            if half == 0xDFAB {
                return Builder::new(2, "svc").done();
            }
            if cond >= 0xE {
                return unsupported(2, addr, half);
            }
            let target = pc.wrapping_add(sext(half & 0xFF, 8) << 1);
            let mut insn = Builder::new(2, "b").flow(Flow::CondJump(target | 1)).done();
            insn.cond = Some(cond);
            insn
        }
        0x1C => Builder::new(2, "b")
            .flow(Flow::Jump(pc.wrapping_add(sext(half & 0x7FF, 11) << 1) | 1))
            .done(),
        0x1E => {
            let Some(second) = next.filter(|n| n >> 11 == 0x1F || n >> 11 == 0x1D) else {
                return unsupported(2, addr, half);
            };
            let offset = (sext(half & 0x7FF, 11) << 12).wrapping_add((second & 0x7FF) << 1);
            let target = pc.wrapping_add(offset);
            if second >> 11 == 0x1F {
                Builder::new(4, "bl").flow(Flow::Call(target | 1)).done()
            } else {
                Builder::new(4, "blx").flow(Flow::Call(target & !3)).done()
            }
        }
        _ => unsupported(2, addr, half),
    }
}

impl Ops {
    // Odd condition codes negate the preceding even condition.
    pub fn condition(&mut self, cond: u32) -> Value {
        let positive = match cond >> 1 {
            0 => self.read(Z),
            1 => self.read(C),
            2 => self.read(N),
            3 => self.read(V),
            4 => {
                let c = self.read(C);
                let z = self.read(Z);
                let nz = self.bin("xor", z, Imm(1));
                self.bin("and", c, nz)
            }
            5 | 6 => {
                let n = self.read(N);
                let v = self.read(V);
                let lt = self.bin("xor", n, v);
                let le = if cond >> 1 == 6 {
                    let z = self.read(Z);
                    self.bin("or", lt, z)
                } else {
                    lt
                };
                self.bin("xor", le, Imm(1))
            }
            _ => unreachable!(),
        };
        self.bin(
            if cond & 1 == 0 { "icmp ne" } else { "icmp eq" },
            positive,
            Imm(0),
        )
    }
    pub fn append(&self, out: &mut String, next: &mut u32, result: Option<Value>) -> Option<Value> {
        let base = *next;
        self.emit(out, base);
        *next += self.len();
        result.map(|v| match v {
            Temp(i) => Temp(base + i),
            imm => imm,
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    struct NoCode;
    impl Code for NoCode {
        fn code_word(&self, _: u32) -> Option<u32> {
            None
        }
    }

    #[test]
    fn syscall_stubs_call_the_kernel() {
        let insn = arm(0xE7F0_33F0, 0x1000, &NoCode);
        assert!(matches!(insn.ops.0.as_slice(), [Op::Syscall(0x33)]));
        assert_eq!(arm(0xE12F_FF1E, 0x1004, &NoCode).flow, Flow::Return);
    }

    #[test]
    fn branches_carry_their_mode() {
        // bl 0x2000 from 0x1000; blx to Thumb with the H bit.
        assert_eq!(arm(0xEB00_03FE, 0x1000, &NoCode).flow, Flow::Call(0x2000));
        assert_eq!(arm(0xFB00_03FE, 0x1000, &NoCode).flow, Flow::Call(0x2003));
        // Thumb bl and blx pairs: target 0x1004 + 0x1000.
        assert_eq!(
            thumb(0xF001, Some(0xF800), 0x1000, &NoCode).flow,
            Flow::Call(0x2005)
        );
        assert_eq!(
            thumb(0xF001, Some(0xE800), 0x1000, &NoCode).flow,
            Flow::Call(0x2004)
        );
        // bx pc in a veneer at 0x1002 continues in ARM at 0x1004.
        assert_eq!(
            thumb(0x4778, None, 0x1002, &NoCode).flow,
            Flow::Jump(0x1004)
        );
    }

    #[test]
    fn conditions_wrap_the_instruction() {
        // addne r0, r1, #1
        let insn = arm(0x1281_0001, 0, &NoCode);
        assert_eq!(insn.cond, Some(1));
        assert!(insn.ops.writes(0));
        // pop {r4, pc}
        assert_eq!(thumb(0xBD10, None, 0, &NoCode).flow, Flow::Return);
        // ldmfd sp!, {r4, pc}
        assert_eq!(arm(0xE8BD_8010, 0, &NoCode).flow, Flow::Return);
        // ldmdb fp, {r4-r11, sp, pc}
        assert_eq!(arm(0xE91B_AFF0, 0, &NoCode).flow, Flow::Return);
        // svc 0xAB
        assert_eq!(thumb(0xDFAB, None, 0, &NoCode).ops.len(), 0);
        assert_eq!(thumb(0xDFAB, None, 0, &NoCode).flow, Flow::Next);
        // ldm r0, {r4, pc}
        assert_eq!(
            arm(0xE890_8010, 0, &NoCode).flow,
            Flow::Indirect { interworks: true }
        );
    }

    #[test]
    fn literal_loads_from_code_are_constants() {
        struct Literal;
        impl Code for Literal {
            fn code_word(&self, addr: u32) -> Option<u32> {
                (addr == 0x1010).then_some(0xE500_0001)
            }
        }
        // ldr r0, [pc, #8] at 0x1000 (ARM, pc = 0x1008) and ldr r1, [pc, #12] at 0x1002 (Thumb).
        let insn = arm(0xE59F_0008, 0x1000, &Literal);
        assert_eq!(insn.literal, Some(0xe5000001));
        assert!(matches!(
            insn.ops.0.as_slice(),
            [Op::Write(0, Imm(0xe5000001))]
        ));
        assert!(matches!(
            thumb(0x4903, None, 0x1002, &Literal).ops.0.as_slice(),
            [Op::Write(1, Imm(0xe5000001))]
        ));
    }
}
