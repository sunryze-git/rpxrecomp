//! Function discovery: entry points, jump tables and per-function instruction sets.

use crate::ppc::{self, Flow};
use crate::rpx::{Rpx, SHT_PROGBITS, Section};
use std::collections::{BTreeMap, BTreeSet, HashMap};

pub struct Function {
    pub entry: u32,
    /// Instruction addresses reachable from the entry, in address order.
    pub body: BTreeSet<u32>,
    /// Branch targets inside the body.
    pub labels: BTreeSet<u32>,
}

pub struct Program<'a> {
    pub rpx: &'a Rpx,
    pub entries: BTreeSet<u32>,
    /// Address of a `bctr` to the jump table entries that follow it.
    pub switches: HashMap<u32, Vec<u32>>,
    pub functions: Vec<Function>,
}

impl<'a> Program<'a> {
    pub fn word(&self, addr: u32) -> Option<u32> {
        self.word_in(addr, Section::is_code)
    }

    fn data_word(&self, addr: u32) -> Option<u32> {
        self.word_in(addr, |s| s.is_loaded() && s.kind == SHT_PROGBITS)
    }

    fn word_in(&self, addr: u32, holds: impl Fn(&Section) -> bool) -> Option<u32> {
        if addr & 3 != 0 {
            return None;
        }
        let section = self
            .rpx
            .sections
            .iter()
            .find(|s| holds(s) && s.contains(addr))?;
        let at = (addr - section.addr) as usize;
        let bytes = section.data.get(at..at + 4)?;
        Some(u32::from_be_bytes(bytes.try_into().unwrap()))
    }

    fn code_addresses(&self) -> impl Iterator<Item = (u32, u32)> + '_ {
        self.rpx
            .sections
            .iter()
            .filter(|s| s.is_code())
            .flat_map(|s| {
                let words = s.data.as_chunks::<4>().0.iter().enumerate();
                words.map(move |(n, bytes)| (s.addr + 4 * n as u32, u32::from_be_bytes(*bytes)))
            })
    }

    /// `host_entries` are addresses the host calls or replaces, which must start functions even
    /// when the code reaches them only by branching.
    pub fn analyze(rpx: &'a Rpx, host_entries: &BTreeSet<u32>) -> Program<'a> {
        let mut program = Program {
            rpx,
            entries: BTreeSet::new(),
            switches: HashMap::new(),
            functions: Vec::new(),
        };
        program.find_switches();
        program.seed_entries(host_entries);
        loop {
            program.functions = program.entries.iter().map(|&e| program.trace(e)).collect();
            let shared = program.shared_labels();
            if shared.is_empty() {
                break;
            }
            program.entries.extend(shared);
        }
        program
    }

    /// GHS switches jump into a table of `b` instructions placed right after the `bctr`; GCC
    /// switches add an offset from a table in data to the table's address.
    fn find_switches(&mut self) {
        // Only instructions materialize a table base: a vtable can point to a branch thunk that
        // follows a virtual tail call.
        let table_bases: BTreeSet<u32> = self.rpx.code_pointers.iter().copied().collect();
        let sites: Vec<u32> = self
            .code_addresses()
            .filter(|&(_, w)| w == ppc::BCTR)
            .map(|(a, _)| a)
            .collect();
        let exports: BTreeSet<u32> = self.rpx.exports.iter().map(|e| e.addr).collect();
        for site in sites {
            let table = site + 4;
            let mut cases = Vec::new();
            if table_bases.contains(&table) && !exports.contains(&table) {
                let limit = self.switch_bound(site).unwrap_or(u32::MAX);
                while (cases.len() as u32) < limit {
                    let addr = table + 4 * cases.len() as u32;
                    match self.word(addr).map(|w| ppc::flow(w, addr)) {
                        Some(Flow::Jump(_)) => cases.push(addr),
                        _ => break,
                    }
                }
            }
            if cases.is_empty() {
                cases = self.offset_table_cases(site).unwrap_or_default();
            }
            if !cases.is_empty() {
                self.switches.insert(site, cases);
            }
        }
    }

    /// The cases of `lwzx rX, rBase, rI; add rT, rX, rBase; mtctr rT; bctr`, where rBase holds a
    /// table of offsets from itself (Health and Safety Information's printf, 0x0200F370). Every
    /// case has to land in code near the `bctr`, since `register_value` follows no branches.
    fn offset_table_cases(&self, site: u32) -> Option<Vec<u32>> {
        let mtctr = self.word(site.checked_sub(4)?)?;
        let add = self.word(site.checked_sub(8)?)?;
        let load = self.word(site.checked_sub(12)?)?;
        let is_mtctr = mtctr & 0xFC1F_FFFF == 0x7C09_03A6;
        let is_add = add & 0xFC00_07FF == 0x7C00_0214 && add >> 21 & 31 == mtctr >> 21 & 31;
        if !is_mtctr || !is_add || load & 0xFC00_07FF != 0x7C00_002E {
            return None;
        }
        let (loaded, left, right) = (load >> 21 & 31, add >> 16 & 31, add >> 11 & 31);
        let base = if left == loaded { right } else { left };
        if loaded != left && loaded != right || base != load >> 16 & 31 && base != load >> 11 & 31 {
            return None;
        }
        let table = self.register_value(site - 12, base)?;
        let count = self.switch_bound(site)?;
        let cases: Option<BTreeSet<u32>> = (0..count)
            .map(|n| {
                let case = table.wrapping_add(self.data_word(table.wrapping_add(4 * n))?);
                (self.word(case).is_some() && case.abs_diff(site) < 0x1_0000).then_some(case)
            })
            .collect();
        Some(cases?.into_iter().collect())
    }

    /// The constant in `reg` before `addr`, from the `lis`, `addi`, `ori` and `mr` before it in
    /// address order, and through `lwz reg, d(r1)` from the last `stw` to that stack slot.
    fn register_value(&self, addr: u32, reg: u32) -> Option<u32> {
        let mut at = addr;
        for _ in 0..4096 {
            at = at.checked_sub(4)?;
            let word = self.word(at)?;
            let (op, d, a, imm) = (word >> 26, word >> 21 & 31, word >> 16 & 31, word & 0xFFFF);
            match op {
                14 | 15 if d == reg => {
                    let imm = if op == 14 {
                        imm as i16 as u32
                    } else {
                        imm << 16
                    };
                    let source = if a == 0 {
                        0
                    } else {
                        self.register_value(at, a)?
                    };
                    return Some(source.wrapping_add(imm));
                }
                24 if a == reg => return Some(self.register_value(at, d)? | imm),
                31 if word & 0x7FF == 444 << 1 && a == reg && d == word >> 11 & 31 => {
                    return self.register_value(at, d);
                }
                32 if d == reg => {
                    return if a == 1 {
                        self.stored_value(at, imm)
                    } else {
                        None
                    };
                }
                _ => {}
            }
        }
        None
    }

    fn stored_value(&self, addr: u32, offset: u32) -> Option<u32> {
        let mut at = addr;
        for _ in 0..4096 {
            at = at.checked_sub(4)?;
            let word = self.word(at)?;
            if word >> 26 == 36 && word >> 16 & 31 == 1 && word & 0xFFFF == offset {
                return self.register_value(at, word >> 21 & 31);
            }
        }
        None
    }

    /// The case count from the `cmplwi rX, N` guarding a switch. A guard is followed by a branch or
    /// return on the compare's own field that leaves the cases when the compare is above them:
    /// `bge` (less-than clear) leaves N cases, `bgt` (greater-than set) N + 1. Any other condition,
    /// a counter or an unconditional branch is not a guard.
    fn switch_bound(&self, site: u32) -> Option<u32> {
        (1..=16).find_map(|back| {
            let addr = site.checked_sub(4 * back)?;
            let word = self.word(addr)?;
            let next = self.word(addr + 4)?;
            let branch = next >> 26 == 16 || next >> 26 == 19 && next >> 1 & 0x3FF == 16;
            let compare = word >> 26 == 10 && word & 0x0020_0000 == 0;
            if !compare || !branch || (next >> 18) & 7 != (word >> 23) & 7 {
                return None;
            }
            // BO bit 0x10 ignores the condition and 0x04 clear decrements the counter.
            let bo = next >> 21 & 31;
            let on_true = bo & 8 != 0;
            match ((next >> 16) & 3, bo & 0x14 == 0x04) {
                (0, true) if !on_true => Some(word & 0xFFFF),
                (1, true) if on_true => Some((word & 0xFFFF) + 1),
                _ => None,
            }
        })
    }

    fn seed_entries(&mut self, host_entries: &BTreeSet<u32>) {
        let mut entries = host_entries.clone();
        entries.insert(self.rpx.entry);
        for (addr, word) in self.code_addresses() {
            if let Flow::Call(target) | Flow::CondCall(target) = ppc::flow(word, addr)
                && target != addr + 4
                && !self.rpx.import_branches.contains_key(&addr)
            {
                entries.insert(target);
            }
        }
        let switch_tables: BTreeSet<u32> = self.switches.keys().map(|site| site + 4).collect();
        entries.extend(
            self.rpx
                .data_pointers
                .iter()
                .chain(&self.rpx.code_pointers)
                .filter(|target| !switch_tables.contains(target)),
        );
        entries.retain(|&addr| self.word(addr).is_some());
        self.entries = entries;
    }

    fn trace(&self, entry: u32) -> Function {
        let mut body = BTreeSet::new();
        let mut labels = BTreeSet::new();
        let mut pending = vec![entry];
        while let Some(start) = pending.pop() {
            let mut addr = start;
            loop {
                if addr != entry && self.entries.contains(&addr) {
                    break;
                }
                let Some(word) = self.word(addr) else { break };
                if !body.insert(addr) {
                    break;
                }
                let mut jump = |target: u32| {
                    if target == entry || !self.entries.contains(&target) {
                        labels.insert(target);
                        pending.push(target);
                    }
                };
                let imported = self.rpx.import_branches.contains_key(&addr);
                match ppc::flow(word, addr) {
                    Flow::Jump(target) => {
                        if !imported {
                            jump(target);
                        }
                        break;
                    }
                    Flow::CondJump(target) => {
                        if !imported {
                            jump(target);
                        }
                    }
                    Flow::IndirectJump => {
                        for &case in self.switches.get(&addr).into_iter().flatten() {
                            jump(case);
                        }
                        break;
                    }
                    Flow::Return => break,
                    Flow::Next if ppc::translate(word, addr).is_none() => break,
                    _ => {}
                }
                addr += 4;
            }
        }
        labels.retain(|label| body.contains(label));
        Function {
            entry,
            body,
            labels,
        }
    }

    /// Labels whose code is also part of another function. Promoting them to
    /// functions keeps each instruction in one function.
    fn shared_labels(&self) -> Vec<u32> {
        let mut owners: BTreeMap<u32, u32> = BTreeMap::new();
        for function in &self.functions {
            for &addr in &function.body {
                *owners.entry(addr).or_default() += 1;
            }
        }
        let mut shared = BTreeSet::new();
        for function in &self.functions {
            shared.extend(function.labels.iter().filter(|label| owners[label] > 1));
        }
        shared.into_iter().collect()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The bound found for a `bctr` that follows `words`.
    fn bound(words: &[u32]) -> Option<u32> {
        let mut code = words.to_vec();
        code.push(ppc::BCTR);
        let rpx = Rpx::from_code(0x1000, 0x1000, &code);
        let program = Program {
            rpx: &rpx,
            entries: BTreeSet::new(),
            switches: HashMap::new(),
            functions: Vec::new(),
        };
        program.switch_bound(0x1000 + 4 * words.len() as u32)
    }

    #[test]
    fn only_the_branches_that_leave_the_cases_bound_a_switch() {
        const CMPLWI_4: u32 = 0x2803_0004;
        for (name, branch, expected) in [
            ("bge", 0x4080_0008, Some(4)),
            ("bge+", 0x40A0_0008, Some(4)),
            ("bgt", 0x4181_0008, Some(5)),
            ("bgelr", 0x4C80_0020, Some(4)),
            ("bgtlr", 0x4D81_0020, Some(5)),
            ("blt", 0x4180_0008, None),
            ("ble", 0x4081_0008, None),
            ("bne", 0x4082_0008, None),
            ("beq", 0x4182_0008, None),
            ("bge cr1", 0x4084_0008, None),
            ("bdnz", 0x4200_0008, None),
            ("b always", 0x4280_0008, None),
            ("bltlr", 0x4D80_0020, None),
            ("blelr", 0x4C81_0020, None),
            ("blr", 0x4E80_0020, None),
            ("bdnzlr", 0x4E00_0020, None),
        ] {
            assert_eq!(bound(&[CMPLWI_4, branch]), expected, "{name}");
        }
    }

    #[test]
    fn a_later_branch_that_is_no_guard_does_not_hide_the_guard() {
        // cmplwi r3, 2; bgt; cmplwi r4, 1; bltlr; cmplwi r4, 10; blelr
        assert_eq!(bound(&[0x2803_0002, 0x4181_0010, 0x2804_0001, 0x4D80_0020]), Some(3));
        assert_eq!(bound(&[0x2803_0002, 0x4181_0010, 0x2804_000A, 0x4C81_0020]), Some(3));
    }
}
