//! Guest operations for the experimental backend. Unknown effects force whole-function fallback.
use crate::analysis::Program;
use crate::overrides::Overrides;
use crate::ppc::{self, Flow, Insn};
use std::collections::{BTreeSet, HashMap};

#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Address {
    AbsCore(u32),
    AbsNormal(u32),
    StackR1(u32),
    RegDisp(u32, u32),
    Indexed(u32, u32),
}
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Binary {
    Add,
    Sub,
    Mul,
    And,
    Or,
    Xor,
}
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Operand {
    Reg(u32),
    Imm(u32),
}
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Op {
    Alu(Binary, u32, Operand, Operand),
    Rotate {
        dst: u32,
        src: u32,
        shift: u32,
        mask: u32,
    },
    Memory {
        addr: Address,
        reg: u32,
        store: bool,
        width: u32,
        float: bool,
        update: Option<u32>,
    },
    Float {
        kind: Binary,
        dst: u32,
        left: u32,
        right: u32,
        single: bool,
        paired: bool,
    },
    Select {
        dst: u32,
        test: u32,
        yes: u32,
        no: u32,
        paired: bool,
    },
    PairSum {
        dst: u32,
        left: u32,
        right: u32,
        copy: u32,
        sum_lane: u32,
    },
    Round(u32, u32),
    Convert(u32, u32, bool),
    Fpscr {
        mask: u32,
        source: Operand,
        set_bit: bool,
    },
    Reservation(Address, u32, bool),
    Overflow(Binary, u32, u32, u32, bool),
    Link(u32, bool),
    Mtctr(u32),
    Bdnz(u32),
    Return,
    Branch(Flow),
    Syscall,
    Unknown,
}

// Bits 0..95 are GPR, FPR and paired lane 1. Special registers follow.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct RegSet(pub u128);
const CTR: u128 = 1 << 96;
const FPSCR: u128 = 1 << 97;
const LR: u128 = 1 << 98;
const SO: u128 = 1 << 99;
const OV: u128 = 1 << 100;
const CR0: u128 = 1 << 101;
const RESERVATION: u128 = 1 << 109;
#[derive(Clone, Copy, Debug)]
pub struct Instruction {
    pub op: Op,
    pub reads: RegSet,
    pub writes: RegSet,
}
impl Instruction {
    pub fn decode(word: u32, pc: u32) -> Self {
        use Binary::*;
        use Operand::*;
        let i = Insn(word);
        let (d, a, b, x) = (i.d(), i.a(), i.b(), i.xo());
        let base = if a == 0 { Imm(0) } else { Reg(a) };
        let op = match i.op() {
            7 => Op::Alu(Mul, d, Reg(a), Imm(i.simm())),
            14 | 15 => Op::Alu(
                Add,
                d,
                base,
                Imm(if i.op() == 14 {
                    i.simm()
                } else {
                    i.uimm() << 16
                }),
            ),
            21 if !i.rc() => Op::Rotate {
                dst: a,
                src: d,
                shift: b,
                mask: ppc::mask(i.c(), x & 31),
            },
            24..=27 => Op::Alu(
                if i.op() < 26 { Or } else { Xor },
                a,
                Reg(d),
                Imm(i.uimm() << ((i.op() & 1) * 16)),
            ),
            31 if !i.rc() && matches!(x, 266 | 40 | 235) => {
                if x == 40 {
                    Op::Alu(Sub, d, Reg(b), Reg(a))
                } else {
                    Op::Alu(if x == 266 { Add } else { Mul }, d, Reg(a), Reg(b))
                }
            }
            31 if !i.rc() && matches!(x, 28 | 316 | 444) => Op::Alu(
                match x {
                    28 => And,
                    316 => Xor,
                    _ => Or,
                },
                a,
                Reg(d),
                Reg(b),
            ),
            31 if matches!(x, 778 | 552 | 747) => Op::Overflow(
                match x {
                    778 => Add,
                    552 => Sub,
                    _ => Mul,
                },
                d,
                a,
                b,
                i.rc(),
            ),
            31 if matches!(x, 339 | 467) && i.spr() == 8 => Op::Link(d, x == 467),
            31 if matches!(x, 20 | 150) => Op::Reservation(Address::Indexed(a, b), d, x == 150),
            31 if x == 467 && i.spr() == 9 => Op::Mtctr(d),
            32..=41 | 44 | 45 | 48..=55 | 31
                if i.op() != 31
                    || matches!(
                        x,
                        23 | 55 | 151 | 183 | 535 | 567 | 599 | 631 | 663 | 695 | 727 | 759
                    ) =>
            {
                let disp = i.simm();
                let (addr, code) = if i.op() == 31 {
                    (Address::Indexed(a, b), 32 + (x - 23) / 32)
                } else {
                    (
                        match a {
                            0 if disp >= 0xffffff00 => Address::AbsCore(disp),
                            0 => Address::AbsNormal(disp),
                            1 => Address::StackR1(disp),
                            _ => Address::RegDisp(a, disp),
                        },
                        i.op(),
                    )
                };
                Op::Memory {
                    addr,
                    reg: d,
                    store: code & 4 != 0,
                    width: match code & !1 {
                        34 | 38 => 8,
                        40 | 44 => 16,
                        50 | 54 => 64,
                        _ => 32,
                    },
                    float: code >= 48,
                    update: (code & 1 != 0).then_some(a),
                }
            }
            4 | 59 | 63 if !i.rc() && matches!(x & 31, 20 | 21 | 25) => Op::Float {
                kind: match x & 31 {
                    20 => Sub,
                    21 => Add,
                    _ => Mul,
                },
                dst: d,
                left: a,
                right: if x & 31 == 25 { i.c() } else { b },
                single: i.op() != 63,
                paired: i.op() == 4,
            },
            4 | 63 if !i.rc() && x & 31 == 23 => Op::Select {
                dst: d,
                test: a,
                yes: i.c(),
                no: b,
                paired: i.op() == 4,
            },
            4 if !i.rc() && matches!(x & 31, 10 | 11) => Op::PairSum {
                dst: d,
                left: a,
                right: b,
                copy: i.c(),
                sum_lane: x & 1,
            },
            63 if !i.rc() && x == 12 => Op::Round(d, b),
            63 if !i.rc() && matches!(x, 14 | 15) => Op::Convert(d, b, x == 15),
            63 if !i.rc() && matches!(x, 38 | 70 | 134 | 711) => {
                let shift = 28 - 4 * i.crf();
                let mask = match x {
                    134 => 15 << shift,
                    711 => (0..8)
                        .filter(|n| word & (1 << (17 + n)) != 0)
                        .fold(0, |m, n| m | (15 << (4 * n))),
                    _ => 0x80000000 >> d,
                };
                Op::Fpscr {
                    mask,
                    source: match x {
                        711 => Reg(b),
                        134 => Imm((word >> 12 & 15) << shift),
                        _ => Imm(0),
                    },
                    set_bit: x == 38,
                }
            }
            17 => Op::Syscall,
            _ => match ppc::flow(word, pc) {
                Flow::Next => Op::Unknown,
                Flow::Return if word == 0x4e800020 => Op::Return,
                Flow::CondJump(t) if i.bo() == 16 => Op::Bdnz(t),
                flow => Op::Branch(flow),
            },
        };
        let r = |n: u32| 1u128 << n;
        let f = |n| r(32 + n);
        let pair = |n| f(n) | r(64 + n);
        let arg = |v| if let Reg(n) = v { r(n) } else { 0 };
        let (reads, writes) = match op {
            Op::Alu(_, dst, l, h) => (arg(l) | arg(h), r(dst)),
            Op::Rotate { src, dst, .. } => (r(src), r(dst)),
            Op::Memory {
                addr,
                reg,
                store,
                float,
                width,
                update,
            } => {
                let ea = match addr {
                    Address::StackR1(_) => r(1),
                    Address::RegDisp(n, _) => r(n),
                    Address::Indexed(n, m) => arg(if n == 0 { Imm(0) } else { Reg(n) }) | r(m),
                    _ => 0,
                };
                let data = if !float {
                    r(reg)
                } else if !store && width == 32 {
                    pair(reg)
                } else {
                    f(reg)
                };
                (
                    ea | if store { data } else { 0 },
                    update.map_or(0, r) | if store { 0 } else { data },
                )
            }
            Op::Float {
                dst,
                left,
                right,
                single,
                paired,
                ..
            } => (
                FPSCR
                    | if paired {
                        pair(left) | pair(right)
                    } else {
                        f(left) | f(right)
                    },
                if single { pair(dst) } else { f(dst) },
            ),
            Op::Select {
                dst,
                test,
                yes,
                no,
                paired,
            } => {
                if paired {
                    (pair(test) | pair(yes) | pair(no), pair(dst))
                } else {
                    (f(test) | f(yes) | f(no), f(dst))
                }
            }
            Op::PairSum {
                dst,
                left,
                right,
                copy,
                sum_lane,
            } => (
                FPSCR | f(left) | r(64 + right) | r(32 + copy + 32 * (1 - sum_lane)),
                pair(dst),
            ),
            Op::Round(d, b) => (FPSCR | f(b), pair(d)),
            Op::Convert(d, b, _) => (FPSCR | f(b), f(d)),
            Op::Fpscr { source, .. } => (FPSCR | (arg(source) << 32), FPSCR),
            Op::Overflow(_, d, a, b, record) => (
                r(a) | r(b) | SO,
                r(d) | SO | OV | if record { CR0 } else { 0 },
            ),
            Op::Reservation(Address::Indexed(a, b), d, store) => {
                let ea = r(b) | if a == 0 { 0 } else { r(a) };
                if store {
                    (ea | r(d) | RESERVATION | SO, CR0 | RESERVATION)
                } else {
                    (ea, r(d) | RESERVATION)
                }
            }
            Op::Link(n, true) => (r(n), LR),
            Op::Link(n, false) => (LR, r(n)),
            Op::Mtctr(n) => (r(n), CTR),
            Op::Bdnz(_) => (CTR, CTR),
            Op::Return => (LR, 0),
            _ => (u128::MAX, u128::MAX),
        };
        Self {
            op,
            reads: RegSet(reads),
            writes: RegSet(writes),
        }
    }
}

/// Acyclic leaf with a register-only calling convention. Count the two pointer
/// arguments against the integer budget and return at most two scalar values.
pub struct Leaf {
    pub live_in: Vec<u32>,
    pub live_out: Vec<u32>,
    pub ops: Vec<(u32, Insn, Op)>,
    pub fp: bool,
}

impl Leaf {
    pub fn analyze(program: &Program<'_>, entry: u32) -> Option<Self> {
        let n = program
            .functions
            .binary_search_by_key(&entry, |f| f.entry)
            .ok()?;
        let f = &program.functions[n];
        if f.body.first() != Some(&entry) || f.body.len() > 24 {
            return None;
        }
        let mut inputs = 0u128;
        let mut outputs = 0u128;
        let mut ops = Vec::new();
        let mut branches = false;
        let mut fp = false;
        for &pc in &f.body {
            if program.rpx.import_branches.contains_key(&pc) {
                return None;
            }
            let i = Insn(program.word(pc)?);
            let insn = Instruction::decode(i.0, pc);
            if matches!(insn.op, Op::Return)
                && !program.rpx.landing_pads.is_empty()
                && program.word(pc.wrapping_sub(4)) == Some(0x7c215214)
            {
                return None;
            }
            let (reads, writes) = match insn.op {
                Op::Return => (0, 0),
                Op::Alu(..)
                | Op::Rotate { .. }
                | Op::Memory { .. }
                | Op::Float { .. }
                | Op::Round(..) => {
                    fp |= matches!(
                        insn.op,
                        Op::Float { .. } | Op::Round(..) | Op::Memory { float: true, .. }
                    );
                    (insn.reads.0 & !FPSCR, insn.writes.0)
                }
                Op::Branch(Flow::CondReturn) if i.bo() & 4 != 0 => {
                    branches = true;
                    (CR0 << (i.bi() / 4), 0)
                }
                Op::Unknown if i.op() == 63 && matches!(i.xo(), 40 | 72 | 264) && !i.rc() => {
                    fp = true;
                    (1u128 << (32 + i.b()), 1u128 << (32 + i.d()))
                }
                Op::Unknown
                    if matches!(i.op(), 59 | 63) && matches!(i.xo() & 31, 28..=31) && !i.rc() =>
                {
                    fp = true;
                    let src = (1u128 << i.a()) | (1u128 << i.b()) | (1u128 << i.c());
                    let dst = if i.op() == 59 { (1u128 << 32) | 1 } else { 1 };
                    (src << 32, dst << (32 + i.d()))
                }
                Op::Branch(Flow::CondJump(t) | Flow::Jump(t))
                    if t > pc && f.body.contains(&t) && (i.op() == 18 || i.bo() & 4 != 0) =>
                {
                    branches = true;
                    (
                        if i.op() == 16 && i.bo() & 16 == 0 {
                            CR0 << (i.bi() / 4)
                        } else {
                            0
                        },
                        0,
                    )
                }
                Op::Unknown
                    if matches!(i.op(), 10 | 11) || i.op() == 31 && matches!(i.xo(), 0 | 32) =>
                {
                    let rhs = if i.op() == 31 { 1 << i.b() } else { 0 };
                    (SO | (1 << i.a()) | rhs, CR0 << i.crf())
                }
                _ => return None,
            };
            if !matches!(insn.op, Op::Return | Op::Branch(Flow::Jump(_)))
                && !f.body.contains(&pc.checked_add(4)?)
            {
                return None;
            }
            inputs |= reads & !outputs;
            outputs |= writes;
            if outputs.count_ones() > 2 {
                return None;
            }
            ops.push((pc, i, insn.op));
        }
        // A skipped definition leaves the incoming value intact.
        if branches {
            inputs |= outputs
        }
        let offsets = |mask: u128| {
            (0..109)
                .filter(|n| mask & (1 << n) != 0)
                .map(|n| match n {
                    0..32 => 4 * n,
                    32..96 => 128 + 8 * (n - 32),
                    99 => 708,
                    101..109 => 700 + n - 101,
                    _ => unreachable!(),
                })
                .collect::<Vec<_>>()
        };
        let live_in = offsets(inputs);
        let floats = live_in
            .iter()
            .filter(|&&off| (128..640).contains(&off))
            .count();
        if floats > 4 || live_in.len() - floats > 4 {
            return None;
        }
        Some(Self {
            live_in,
            live_out: offsets(outputs),
            ops,
            fp,
        })
    }
}

// Propagate independent reasons over reverse direct edges. Imports and unknown indirect
// destinations are possible suspension points, never evidence of an actual blocking call.
pub fn suspension(
    program: &Program<'_>,
    overrides: &Overrides,
    setjmps: &BTreeSet<u32>,
    polls: bool,
) -> [usize; 7] {
    use Flow::*;
    const SAVE: u8 = 1;
    const JMP: u8 = 2;
    const HOST: u8 = 4;
    const INDIRECT: u8 = 8;
    const INTERRUPT: u8 = 16;
    let mut callers = HashMap::<u32, Vec<u32>>::new();
    let mut reasons = HashMap::new();
    let mut queue = Vec::new();
    for f in &program.functions {
        let mut bits = 0;
        if overrides.save_points.contains(&f.entry) {
            bits |= SAVE
        }
        if setjmps.contains(&f.entry) {
            bits |= JMP
        }
        if overrides.functions.contains_key(&f.entry) {
            bits |= HOST
        } else {
            for &pc in &f.body {
                let word = program.word(pc).unwrap();
                let flow = ppc::flow(word, pc);
                let next = pc.wrapping_add(4);
                if !matches!(flow, Jump(_) | Return | IndirectJump)
                    && !f.body.contains(&next)
                    && program.entries.contains(&next)
                {
                    callers.entry(next).or_default().push(f.entry);
                }
                if let Some(&pad) = program.rpx.landing_pads.get(&pc) {
                    callers.entry(pad).or_default().push(f.entry);
                }
                if word >> 26 == 17 {
                    bits |= HOST
                }
                if program.rpx.import_branches.contains_key(&pc) {
                    bits |= HOST;
                    if polls && matches!(flow, Jump(_) | CondJump(_)) {
                        bits |= INTERRUPT
                    }
                    continue;
                }
                match flow {
                    Jump(t) | CondJump(t) => {
                        if polls && t <= pc {
                            bits |= INTERRUPT
                        }
                        if !f.labels.contains(&t) {
                            callers.entry(t).or_default().push(f.entry)
                        }
                    }
                    Call(t) | CondCall(t) if t != pc + 4 => {
                        callers.entry(t).or_default().push(f.entry)
                    }
                    IndirectCall => bits |= INDIRECT,
                    IndirectJump | CondIndirectJump => {
                        bits |= INDIRECT;
                        if polls {
                            bits |= INTERRUPT
                        }
                    }
                    Return | CondReturn => {
                        if let Some(t) = program.lr_entry(f, pc) {
                            callers.entry(t).or_default().push(f.entry);
                            if polls && t <= pc {
                                bits |= INTERRUPT
                            }
                        }
                    }
                    _ => {}
                }
            }
        }
        reasons.insert(f.entry, bits);
        if bits != 0 {
            queue.push(f.entry)
        }
    }
    while let Some(target) = queue.pop() {
        let bits = reasons[&target];
        for caller in callers.get(&target).into_iter().flatten() {
            let old = reasons.get_mut(caller).unwrap();
            if *old | bits != *old {
                *old |= bits;
                queue.push(*caller)
            }
        }
    }
    [
        SAVE,
        JMP,
        HOST,
        INDIRECT,
        INTERRUPT,
        SAVE | JMP | HOST | INDIRECT,
        31,
    ]
    .map(|mask| reasons.values().filter(|&&v| v & mask != 0).count())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn suspension_includes_fallthrough_and_transitive_callers() {
        let rpx = crate::rpx::Rpx::from_code(
            0x1000,
            0x1000,
            &[0x48000009, 0x4e800020, 0x60000000, 0x44000002, 0x4e800020],
        );
        let program = Program::analyze(&rpx, &BTreeSet::from([0x100c]));
        let reach = suspension(&program, &Overrides::default(), &BTreeSet::new(), false);
        assert_eq!(reach, [0, 0, 3, 0, 0, 3, 3]);
    }

    #[test]
    fn addresses_and_aliases() {
        for (a, addr) in [
            (0, Address::AbsCore(u32::MAX)),
            (1, Address::StackR1(u32::MAX)),
            (3, Address::RegDisp(3, u32::MAX)),
        ] {
            let i = Instruction::decode((48 << 26) | (2 << 21) | (a << 16) | 65535, 0);
            assert!(matches!(i.op,Op::Memory{addr:x,..} if x==addr));
            assert_eq!(i.writes.0, 1 << 34 | 1 << 66);
            assert_eq!(i.reads.0, if a == 0 { 0 } else { 1 << a });
        }
    }
}
