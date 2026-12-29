//! PowerPC (Espresso) instruction fields and control flow.

fn sext(value: u32, bits: u32) -> u32 {
    let shift = 32 - bits;
    (((value << shift) as i32) >> shift) as u32
}

#[derive(Clone, Copy)]
pub struct Insn(pub u32);

impl Insn {
    pub fn op(self) -> u32 {
        self.0 >> 26
    }
    pub(crate) fn d(self) -> u32 {
        (self.0 >> 21) & 31
    }
    pub(crate) fn a(self) -> u32 {
        (self.0 >> 16) & 31
    }
    pub(crate) fn b(self) -> u32 {
        (self.0 >> 11) & 31
    }
    pub(crate) fn c(self) -> u32 {
        (self.0 >> 6) & 31
    }
    pub(crate) fn xo(self) -> u32 {
        (self.0 >> 1) & 0x3FF
    }
    pub(crate) fn rc(self) -> bool {
        self.0 & 1 != 0
    }
    pub(crate) fn simm(self) -> u32 {
        sext(self.0 & 0xFFFF, 16)
    }
    pub(crate) fn uimm(self) -> u32 {
        self.0 & 0xFFFF
    }
    pub(crate) fn crf(self) -> u32 {
        (self.0 >> 23) & 7
    }
    pub(crate) fn spr(self) -> u32 {
        ((self.0 >> 16) & 31) | ((self.0 >> 6) & 0x3E0)
    }
    pub fn bo(self) -> u32 {
        self.d()
    }
    pub fn bi(self) -> u32 {
        self.a()
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Flow {
    Next,
    Jump(u32),
    CondJump(u32),
    Call(u32),
    CondCall(u32),
    Return,
    CondReturn,
    /// bctr
    IndirectJump,
    CondIndirectJump,
    /// bctrl, blrl and their conditional forms
    IndirectCall,
}

pub const BCTR: u32 = 0x4E80_0420;

pub fn flow(word: u32, addr: u32) -> Flow {
    let insn = Insn(word);
    let always = insn.bo() & 0x14 == 0x14;
    let link = word & 1 != 0;
    let base = if word & 2 != 0 { 0 } else { addr };
    match insn.op() {
        18 => {
            let target = base.wrapping_add(sext(word & 0x03FF_FFFC, 26));
            if link {
                Flow::Call(target)
            } else {
                Flow::Jump(target)
            }
        }
        16 => {
            let target = base.wrapping_add(sext(word & 0xFFFC, 16));
            match (always, link) {
                (true, true) => Flow::Call(target),
                (true, false) => Flow::Jump(target),
                (false, true) => Flow::CondCall(target),
                (false, false) => Flow::CondJump(target),
            }
        }
        19 if insn.xo() == 16 || insn.xo() == 528 => match (link, insn.xo() == 16, always) {
            (true, _, _) => Flow::IndirectCall,
            (false, true, true) => Flow::Return,
            (false, true, false) => Flow::CondReturn,
            (false, false, true) => Flow::IndirectJump,
            (false, false, false) => Flow::CondIndirectJump,
        },
        _ => Flow::Next,
    }
}

/// A load-reserve followed by a comparison with zero and a branch while the word is busy.
pub fn polls_reserved_word(code: &[u32]) -> bool {
    let [setup @ .., load, compare, branch] = code else {
        return false;
    };
    let (load, compare, branch) = (Insn(*load), Insn(*compare), Insn(*branch));
    // Some loops form a constant address with li/lis and an optional addi before lwarx.
    let fixed_address = if setup.is_empty() {
        load.d() != load.b() && (load.a() == 0 || load.a() != load.d())
    } else {
        load.a() == 0
            && setup.iter().enumerate().all(|(index, &word)| {
                let insn = Insn(word);
                insn.d() == load.b()
                    && insn.a() == if index == 0 { 0 } else { load.b() }
                    && matches!((index, insn.op()), (0, 14 | 15) | (1, 14))
            })
    };
    load.op() == 31
        && load.xo() == 20
        && fixed_address
        && matches!(compare.op(), 10 | 11)
        && compare.a() == load.d()
        && compare.uimm() == 0
        && branch.op() == 16
        && !branch.rc()
        && branch.bo() & 0x1C == 4
        && branch.bi() == 4 * compare.crf() + 2
}

/// The register `mflr rD` copies LR into.
pub fn mflr(word: u32) -> Option<u32> {
    (word & 0xFC1F_FFFF == 0x7C08_02A6).then_some(Insn(word).d())
}

/// The register `mtlr rS` copies into LR.
pub fn mtlr(word: u32) -> Option<u32> {
    (word & 0xFC1F_FFFF == 0x7C08_03A6).then_some(Insn(word).d())
}

/// The register `stw rS, d(r3)` stores into the buffer r3 points to.
pub fn stores_to_r3(word: u32) -> Option<u32> {
    let insn = Insn(word);
    (insn.op() == 36 && insn.a() == 3).then_some(insn.d())
}

/// `lwz r1, d(rA)` with a base other than r1: the stack pointer comes from memory, as in longjmp.
/// Epilogues take it from the stack itself.
pub fn loads_stack_pointer(word: u32) -> bool {
    let insn = Insn(word);
    insn.op() == 32 && insn.d() == 1 && insn.a() > 1
}

/// The general-purpose registers an instruction can write, as a mask with bit n for rn. An
/// unknown opcode writes all of them, but an unknown form of opcode 31 only rD and of opcode 4 none.
pub fn gpr_writes(word: u32) -> u32 {
    let insn = Insn(word);
    let (d, a) = (1 << insn.d(), 1 << insn.a());
    match insn.op() {
        3 | 10 | 11 | 16 | 18 | 19 => 0,
        7 | 8 | 12..=15 | 32 | 34 | 40 | 42 => d,
        // Loads with update also write their base.
        33 | 35 | 41 | 43 => d | a,
        20 | 21 | 23..=29 => a,
        // Stores and floating-point accesses with update write only their base.
        37 | 39 | 45 | 49 | 51 | 53 | 55 | 57 | 61 => a,
        36 | 38 | 44 | 47 | 48 | 50 | 52 | 54 | 56 | 59 | 60 | 63 => 0,
        46 => u32::MAX << insn.d(),
        4 if matches!(insn.xo() & 63, 38 | 39) => a,
        4 => 0,
        31 => match insn.xo() {
            0 | 4 | 32 | 54 | 86 | 144 | 146 | 150 | 151 | 210 | 215 | 242 | 246 | 278 | 306
            | 407 | 438 | 467 | 470 | 512 | 535 | 566 | 598 | 599 | 661 | 662 | 663 | 725 | 727
            | 854 | 918 | 982 | 983 | 1014 => 0,
            24 | 26 | 28 | 60 | 124 | 183 | 247 | 284 | 316 | 412 | 439 | 444 | 476 | 536 | 567
            | 631 | 695 | 759 | 792 | 824 | 922 | 954 => a,
            55 | 119 | 311 | 375 => d | a,
            533 => u32::MAX,
            597 => {
                let bytes = if insn.b() == 0 { 32 } else { insn.b() };
                (0..bytes.div_ceil(4)).fold(0, |mask, i| mask | 1 << ((insn.d() + i) & 31))
            }
            _ => d,
        },
        _ => u32::MAX,
    }
}

pub(crate) fn mask(mb: u32, me: u32) -> u32 {
    let head = 0xFFFF_FFFFu32 >> mb;
    let tail = 0xFFFF_FFFFu32 << (31 - me);
    if mb <= me { head & tail } else { head | tail }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_calls_displacement_is_not_a_condition() {
        // bl 0x24678f8 from 0x205da00: its displacement bits must not be read as BO and BI.
        let word = 0x4840_9EF9;
        assert_eq!(flow(word, 0x0205_DA00), Flow::Call(0x0246_78F8));
    }

    #[test]
    fn conditional_branches_and_returns_have_their_flow() {
        assert_eq!(flow(0x4200_FFF0, 0x1010), Flow::CondJump(0x1000)); // bdnz
        assert_eq!(flow(0x4E80_0020, 0), Flow::Return);
    }

    #[test]
    fn rotate_masks_wrap() {
        assert_eq!(mask(0, 31), 0xFFFF_FFFF);
        assert_eq!(mask(24, 31), 0x0000_00FF);
        assert_eq!(mask(30, 1), 0xC000_0003);
    }

    #[test]
    fn gpr_writes_follow_the_written_fields() {
        assert_eq!(gpr_writes(0x8583_0010), 1 << 12 | 1 << 3); // lwzu r12, 16(r3)
        assert_eq!(gpr_writes(0x9421_FFF0), 1 << 1); // stwu r1, -16(r1)
        assert_eq!(gpr_writes(0x9001_0008), 0); // stw r0, 8(r1)
        assert_eq!(gpr_writes(0x5460_103A), 1); // slwi r0, r3, 2
        assert_eq!(gpr_writes(0x7C83_2378), 1 << 3); // mr r3, r4
        assert_eq!(gpr_writes(0x7C08_02A6), 1); // mflr r0
        assert_eq!(gpr_writes(0xBB61_000C), 0xF800_0000); // lmw r27, 12(r1)
        assert_eq!(gpr_writes(0x7CA6_24AA), 1 << 5); // lswi r5, r6, 4
        assert_eq!(gpr_writes(0x7FC6_64AA), 1 << 30 | 1 << 31 | 1); // lswi r30, r6, 12
        assert_eq!(gpr_writes(0x7F86_04AA), 0xF000_000F); // lswi r28, r6, 0 (32 bytes)
    }
}
