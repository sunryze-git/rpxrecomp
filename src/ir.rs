//! The instructions that have a decoded form. The emitter reads the rest from their words.
use crate::ppc::{self, Flow, Insn};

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

impl Op {
    pub fn decode(word: u32, pc: u32) -> Op {
        use Binary::*;
        use Operand::*;
        let i = Insn(word);
        let (d, a, b, x) = (i.d(), i.a(), i.b(), i.xo());
        let base = if a == 0 { Imm(0) } else { Reg(a) };
        match i.op() {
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
        }
    }

    /// Whether going on past the operation leaves guest memory alone and calls nothing. Cache hints and
    /// barriers count, as they move no data a guest can see.
    pub(crate) fn only_registers(self, i: Insn) -> bool {
        match self {
            Op::Alu(..)
            | Op::Rotate { .. }
            | Op::Overflow(..)
            | Op::Link(..)
            | Op::Mtctr(_)
            | Op::Bdnz(_)
            | Op::Branch(Flow::CondJump(_) | Flow::CondReturn) => true,
            Op::Unknown => match i.op() {
                // Compares, carrying and record forms, and rotates.
                8 | 10..=13 | 20 | 21 | 23 | 28 | 29 => true,
                // isync
                19 => i.xo() == 150,
                // Compares, andc, dcbst, sync and eieio.
                31 => matches!(i.xo(), 0 | 32 | 60 | 54 | 598 | 854),
                _ => false,
            },
            _ => false,
        }
    }

    /// The FP registers the operation writes: lane 0 in the low half, lane 1 in the high half.
    pub fn fp_writes(self) -> u64 {
        let lane = |n: u32| 1u64 << n;
        let pair = |n: u32| lane(n) | lane(32 + n);
        match self {
            Op::Memory {
                reg,
                store: false,
                float: true,
                width,
                ..
            } => {
                if width == 32 {
                    pair(reg)
                } else {
                    lane(reg)
                }
            }
            Op::Float { dst, single, .. } => {
                if single {
                    pair(dst)
                } else {
                    lane(dst)
                }
            }
            Op::Select { dst, paired, .. } => {
                if paired {
                    pair(dst)
                } else {
                    lane(dst)
                }
            }
            Op::PairSum { dst, .. } | Op::Round(dst, _) => pair(dst),
            Op::Convert(dst, ..) => lane(dst),
            _ => 0,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn addresses_and_aliases() {
        for (a, addr) in [
            (0, Address::AbsCore(u32::MAX)),
            (1, Address::StackR1(u32::MAX)),
            (3, Address::RegDisp(3, u32::MAX)),
        ] {
            let op = Op::decode((48 << 26) | (2 << 21) | (a << 16) | 65535, 0);
            assert!(matches!(op,Op::Memory{addr:x,..} if x==addr));
            assert_eq!(op.fp_writes(), 1 << 2 | 1 << 34);
        }
    }
}
