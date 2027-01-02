//! Function discovery: entry points, jump tables and per-function instruction sets.

use crate::ppc::{self, Flow};
use crate::rpx::{Rpx, SHT_PROGBITS};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::ops::Range;

pub struct Function {
    pub entry: u32,
    /// Instruction addresses reachable from the entry, in address order.
    pub body: BTreeSet<u32>,
    /// Branch targets inside the body.
    pub labels: BTreeSet<u32>,
}

/// The words of the code sections, one section after another.
struct Code {
    /// Each section's address and the indices of its words.
    sections: Vec<(u32, Range<usize>)>,
    words: Vec<u32>,
}

impl Code {
    fn new(rpx: &Rpx) -> Code {
        let mut code = Code {
            sections: Vec::new(),
            words: Vec::new(),
        };
        for section in rpx.sections.iter().filter(|s| s.is_code()) {
            let start = code.words.len();
            let addr = section.addr.next_multiple_of(4);
            let aligned = section.data.get((addr - section.addr) as usize..);
            let words = aligned.unwrap_or_default().as_chunks::<4>().0;
            code.words
                .extend(words.iter().map(|word| u32::from_be_bytes(*word)));
            code.sections.push((addr, start..code.words.len()));
        }
        code
    }

    fn index(&self, addr: u32) -> Option<usize> {
        if addr & 3 != 0 {
            return None;
        }
        self.sections.iter().find_map(|(start, words)| {
            let at = words.start + (addr.checked_sub(*start)? / 4) as usize;
            (at < words.end).then_some(at)
        })
    }

    /// Each word's address and value, in the order of the indices.
    fn iter(&self) -> impl Iterator<Item = (u32, u32)> + '_ {
        self.sections.iter().flat_map(|(start, words)| {
            let words = self.words[words.clone()].iter().enumerate();
            words.map(move |(n, &word)| (start + 4 * n as u32, word))
        })
    }
}

pub struct Program<'a> {
    pub rpx: &'a Rpx,
    code: Code,
    pub entries: BTreeSet<u32>,
    /// Address of a `bctr` to its possible destinations.
    pub switches: HashMap<u32, Vec<u32>>,
    pub functions: Vec<Function>,
}

impl<'a> Program<'a> {
    pub fn word(&self, addr: u32) -> Option<u32> {
        self.code.index(addr).map(|at| self.code.words[at])
    }

    fn data_word(&self, addr: u32) -> Option<u32> {
        if addr & 3 != 0 {
            return None;
        }
        let section = self
            .rpx
            .sections
            .iter()
            .find(|s| s.is_loaded() && s.kind == SHT_PROGBITS && s.contains(addr))?;
        let at = (addr - section.addr) as usize;
        let bytes = section.data.get(at..at + 4)?;
        Some(u32::from_be_bytes(bytes.try_into().unwrap()))
    }

    /// `host_entries` are addresses the host calls or replaces, which must start functions even
    /// when the code reaches them only by branching.
    pub fn analyze(rpx: &'a Rpx, host_entries: &BTreeSet<u32>) -> Program<'a> {
        let mut program = Program {
            rpx,
            code: Code::new(rpx),
            entries: BTreeSet::new(),
            switches: HashMap::new(),
            functions: Vec::new(),
        };
        let inline_tables = program.find_switches();
        program.seed_entries(host_entries, &inline_tables);
        program.split_functions();
        program
    }

    /// Makes functions of the entries and of the labels that functions share, so that each
    /// instruction ends up in one function.
    fn split_functions(&mut self) {
        let reach = loop {
            let reach = self.reach();
            let shared = reach.shared_labels();
            if shared.is_empty() {
                break reach;
            }
            self.entries.extend(shared);
        };
        // Without shared labels no code is shared: falling into a function's code from above
        // means a branch reaches it too, at a label.
        let mut functions: BTreeMap<u32, (BTreeSet<u32>, BTreeSet<u32>)> = self
            .entries
            .iter()
            .map(|&entry| (entry, Default::default()))
            .collect();
        for ((addr, _), &owner) in self.code.iter().zip(&reach.owners) {
            match owner {
                Owner::Unreached => {}
                Owner::One(entry) => {
                    functions.get_mut(&entry).unwrap().0.insert(addr);
                }
                Owner::Shared => unreachable!("shared code without a shared label"),
            }
        }
        for &(from, to) in &reach.branches {
            if let Owner::One(entry) = reach.owner(from)
                && reach.owner(to) == Owner::One(entry)
            {
                functions.get_mut(&entry).unwrap().1.insert(to);
            }
        }
        self.functions = functions
            .into_iter()
            .map(|(entry, (body, labels))| Function {
                entry,
                body,
                labels,
            })
            .collect();
    }

    /// GHS switches jump into a table of `b` instructions placed right after the `bctr`; GCC
    /// switches add an offset from a table in data to the table's address.
    fn find_switches(&mut self) -> BTreeSet<u32> {
        // Only instructions materialize a table base: a vtable can point to a branch thunk that
        // follows a virtual tail call.
        let table_bases: BTreeSet<u32> = self.rpx.code_pointers.iter().copied().collect();
        let tables = self.relative_tables(&table_bases);
        let mut inline_tables = BTreeSet::new();
        let mut matched = BTreeSet::new();
        let sites: Vec<u32> = self
            .code
            .iter()
            .filter(|&(_, w)| w == ppc::BCTR)
            .map(|(a, _)| a)
            .collect();
        let functions: BTreeSet<u32> = self
            .rpx
            .exports
            .iter()
            .map(|e| e.addr)
            .chain(self.rpx.functions.iter().copied())
            .collect();
        for site in sites {
            let table = site + 4;
            let mut cases = Vec::new();
            if table_bases.contains(&table)
                && !functions.contains(&table)
                && let Some(index) = self.computes_table(site, table)
            {
                let limit = self.switch_bound(site, index).unwrap_or(u32::MAX);
                while (cases.len() as u32) < limit {
                    let addr = table + 4 * cases.len() as u32;
                    match self.word(addr).map(|w| ppc::flow(w, addr)) {
                        Some(Flow::Jump(_)) => cases.push(addr),
                        _ => break,
                    }
                }
            }
            if !cases.is_empty() {
                inline_tables.insert(table);
            } else if let Some((base, index)) = self.offset_table_base(site) {
                if let Some(targets) = tables.get(&base) {
                    matched.insert(base);
                    cases = targets.clone();
                } else if let Some(reg) = index {
                    cases = self.offset_table_cases(site, base, reg).unwrap_or_default();
                }
            }
            if !cases.is_empty() {
                self.switches.insert(site, cases);
            }
        }
        // GCC can hoist the indexed address out of the dispatch block. Keep those
        // destinations callable through the normal indirect branch lookup.
        for (base, targets) in tables {
            if !matched.contains(&base) {
                self.entries.extend(targets);
            }
        }
        inline_tables
    }

    /// GHS moves an inline table's address, plus the scaled index, to CTR before its `bctr`. A
    /// virtual tail call loads its target instead, and the branch thunk after it is referenced
    /// from elsewhere. Returns the address and register of the scaled index when found.
    fn computes_table(&self, site: u32, table: u32) -> Option<Option<(u32, u32)>> {
        self.fall_through(site, 16)
            .find(|&(_, word)| word & 0xFC1F_FFFF == 0x7C09_03A6)
            .and_then(|(at, mtctr)| self.holds(at, mtctr >> 21 & 31, table, 8))
    }

    /// Whether `reg` at `addr` is `value` plus an index, from the additions, `lis`, `ori`, `mr` and
    /// stack spills before it. Returns `Some(index)` where `index` is the `(addr, reg)` of the
    /// scaled index operand when present.
    fn holds(&self, addr: u32, reg: u32, value: u32, depth: u32) -> Option<Option<(u32, u32)>> {
        let depth = depth.checked_sub(1)?;
        for (at, word) in self.fall_through(addr, 256) {
            let (op, d, a, b, imm) = (
                word >> 26,
                word >> 21 & 31,
                word >> 16 & 31,
                word >> 11 & 31,
                word & 0xFFFF,
            );
            match op {
                12..=14 if d == reg => {
                    let rest = value.wrapping_sub(imm as i16 as u32);
                    // addi with rA 0 adds to zero; addic adds to r0. An index folded into
                    // addi/addic can also complete the remaining low half after addis.
                    return if rest == 0 {
                        Some((!(op == 14 && a == 0)).then_some((at, a)))
                    } else if !(op == 14 && a == 0) {
                        self.holds(at, a, rest, depth)
                    } else {
                        None
                    };
                }
                // addis on the scaled index can complete the address.
                15 if d == reg => {
                    let rest = value.wrapping_sub(imm << 16);
                    return if rest == 0 {
                        Some((a != 0).then_some((at, a)))
                    } else if a != 0 {
                        self.holds(at, a, rest, depth)
                    } else {
                        None
                    };
                }
                24 if a == reg && imm == 0 && d == reg => {}
                24 if a == reg => {
                    return (imm & !value == 0)
                        .then(|| self.holds(at, d, value & !imm, depth))
                        .flatten();
                }
                31 if word & 0xFC00_03FE == 0x7C00_0214 && d == reg => {
                    return if self.holds(at, a, value, depth).is_some() {
                        Some(Some((at, b)))
                    } else if self.holds(at, b, value, depth).is_some() {
                        Some(Some((at, a)))
                    } else {
                        None
                    };
                }
                31 if word & 0x7FE == 444 << 1 && a == reg && d == b => {
                    return self.holds(at, d, value, depth);
                }
                32 if d == reg && a == 1 => {
                    return self
                        .spilled_register(at, imm)
                        .and_then(|(store, src)| self.holds(store, src, value, depth));
                }
                _ if ppc::gpr_writes(word) & 1 << reg != 0 => return None,
                _ => {}
            }
        }
        None
    }

    /// The `stw rS, offset(r1)` that last wrote the 4-byte stack slot at `offset`, stopping if
    /// `r1` changes or another store can overwrite that slot.
    fn spilled_register(&self, addr: u32, offset: u32) -> Option<(u32, u32)> {
        let slot = i32::from(offset as i16);
        for (store, word) in self.fall_through(addr, 256) {
            let (op, d, a) = (word >> 26, word >> 21 & 31, word >> 16 & 31);
            if op == 36 && a == 1 && word & 0xFFFF == offset {
                return Some((store, d));
            }
            if ppc::gpr_writes(word) & 1 << 1 != 0 {
                return None;
            }
            let clobbers = match op {
                36..=39 | 44 | 45 | 47 | 52..=55 | 60 | 61 if a == 1 => {
                    let (start, width) = match op {
                        38 | 39 => (i32::from((word & 0xFFFF) as i16), 1),
                        44 | 45 => (i32::from((word & 0xFFFF) as i16), 2),
                        36 | 37 | 52 | 53 => (i32::from((word & 0xFFFF) as i16), 4),
                        54 | 55 => (i32::from((word & 0xFFFF) as i16), 8),
                        47 => (i32::from((word & 0xFFFF) as i16), 4 * (32 - d as i32)),
                        60 | 61 => ((((word & 0xFFF) << 20) as i32) >> 20, 8),
                        _ => unreachable!("opcode {op} has no width"),
                    };
                    start < slot + 4 && start + width > slot
                }
                // Indexed, string, or cache stores can alias any stack slot.
                31 => matches!(
                    word >> 1 & 0x3FF,
                    150 | 151
                        | 183
                        | 215
                        | 247
                        | 407
                        | 439
                        | 661
                        | 662
                        | 663
                        | 695
                        | 725
                        | 727
                        | 759
                        | 918
                        | 983
                        | 1014
                ),
                4 => matches!(word >> 1 & 63, 7 | 39),
                _ => false,
            };
            if clobbers {
                return None;
            }
        }
        None
    }

    /// The instructions that run before `addr` when it is reached in address order, nearest
    /// first. Conditional branches and returns fall through, so code before a switch's guard is
    /// included.
    fn fall_through(&self, addr: u32, limit: u32) -> impl Iterator<Item = (u32, u32)> + '_ {
        (1..=limit)
            .map_while(move |back| {
                let at = addr.checked_sub(4 * back)?;
                Some((at, self.word(at)?))
            })
            .take_while(|&(at, word)| {
                matches!(
                    ppc::flow(word, at),
                    Flow::Next | Flow::CondJump(_) | Flow::CondReturn
                )
            })
    }

    /// elf2rpl preserves the extent of a table even when the bound is implicit.
    /// Adjacent tables each have a separate reference to their base.
    fn relative_tables(&self, bases: &BTreeSet<u32>) -> BTreeMap<u32, Vec<u32>> {
        let mut tables = BTreeMap::new();
        let mut words = self.rpx.relative_words.as_slice();
        while let Some((&base, rest)) = words.split_first() {
            let mut n = 1;
            for &addr in rest {
                if addr != base.wrapping_add(4 * n as u32) || bases.contains(&addr) {
                    break;
                }
                n += 1;
            }
            let (table, remaining) = words.split_at(n);
            words = remaining;
            if n < 2 || !bases.contains(&base) {
                continue;
            }
            let cases: Option<BTreeSet<_>> = table
                .iter()
                .map(|&addr| {
                    let target = base.wrapping_add(self.data_word(addr)?);
                    self.word(target).map(|_| target)
                })
                .collect();
            if let Some(cases) = cases {
                tables.insert(base, cases.into_iter().collect());
            }
        }
        tables
    }

    /// `lwzx rX, rBase, rI; add rT, rX, rBase; mtctr rT; bctr`, or lwz
    /// through an already indexed pointer.
    fn offset_table_base(&self, site: u32) -> Option<(u32, Option<u32>)> {
        let mtctr = self.word(site.checked_sub(4)?)?;
        let add = self.word(site.checked_sub(8)?)?;
        let load = self.word(site.checked_sub(12)?)?;
        let is_mtctr = mtctr & 0xFC1F_FFFF == 0x7C09_03A6;
        let is_add = add & 0xFC00_07FF == 0x7C00_0214 && add >> 21 & 31 == mtctr >> 21 & 31;
        if !is_mtctr || !is_add {
            return None;
        }
        let (loaded, left, right) = (load >> 21 & 31, add >> 16 & 31, add >> 11 & 31);
        let base = if left == loaded { right } else { left };
        if loaded != left && loaded != right || loaded == base {
            return None;
        }
        let index = if load & 0xFC00_07FF == 0x7C00_002E {
            let (la, lb) = (load >> 16 & 31, load >> 11 & 31);
            if base == la {
                Some(lb)
            } else if base == lb && la != 0 {
                Some(la)
            } else {
                None
            }
        } else {
            None
        };
        if index.is_none()
            && !(load >> 26 == 32 && load & 0xFFFF == 0 && !self.rpx.relative_words.is_empty())
        {
            return None;
        }
        Some((self.register_value(site - 12, base)?, index))
    }

    /// Without relocations, require a guard and destinations close to the dispatch.
    fn offset_table_cases(&self, site: u32, table: u32, index: u32) -> Option<Vec<u32>> {
        let count = self.switch_bound(site, Some((site - 12, index)))?;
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

    /// The function a `blr` at `addr` in `function` branches to when LR holds the constant entry
    /// of one: `mtlr` of a `lis`, `addi`, `addis` or `ori` result in the code that always runs
    /// right before it.
    pub fn lr_entry(&self, function: &Function, addr: u32) -> Option<u32> {
        let mut code = self.straight_line(function, addr);
        let reg = code.find_map(|(_, word)| ppc::mtlr(word))?;
        let target = constant(&mut code, reg)?;
        self.entries.contains(&target).then_some(target)
    }

    /// The instructions before `addr` that reach it only by falling through, nearest first. It
    /// ends at a label, the entry or a call.
    fn straight_line<'b>(
        &'b self,
        function: &'b Function,
        addr: u32,
    ) -> impl Iterator<Item = (u32, u32)> + 'b {
        let mut at = addr;
        std::iter::from_fn(move || {
            if at == function.entry || function.labels.contains(&at) {
                return None;
            }
            at = at.checked_sub(4).filter(|at| function.body.contains(at))?;
            let word = self.word(at)?;
            let falls_through = matches!(
                ppc::flow(word, at),
                Flow::Next | Flow::CondJump(_) | Flow::CondReturn | Flow::CondIndirectJump
            );
            falls_through.then_some((at, word))
        })
        .fuse()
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
    /// a counter or an unconditional branch is not a guard. When `index` is given, the compared
    /// register must feed that switch index.
    fn switch_bound(&self, site: u32, index: Option<(u32, u32)>) -> Option<u32> {
        (1..=16).find_map(|back| {
            let addr = site.checked_sub(4 * back)?;
            let word = self.word(addr)?;
            let next = self.word(addr + 4)?;
            let branch = next >> 26 == 16 || next >> 26 == 19 && next >> 1 & 0x3FF == 16;
            let compare = word >> 26 == 10 && word & 0x0020_0000 == 0;
            if !compare || !branch || (next >> 18) & 7 != (word >> 23) & 7 {
                return None;
            }
            if let Some((index_at, index_reg)) = index
                && !self.guards_index(index_at, index_reg, addr, word >> 16 & 31, 4)
            {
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

    /// Whether `cmp_reg` at `guard` feeds the switch index `reg` used at `index_at`.
    fn guards_index(
        &self,
        index_at: u32,
        mut reg: u32,
        guard: u32,
        mut cmp_reg: u32,
        depth: u8,
    ) -> bool {
        let mut passed_guard = guard > index_at;
        let mut clobbered = 0u32;
        for (at, word) in self.fall_through(guard.max(index_at), 32) {
            if at >= index_at {
                clobbered |= ppc::gpr_writes(word);
                if at == index_at && reg == cmp_reg {
                    return clobbered & (1 << cmp_reg) == 0;
                }
                continue;
            }
            if at == guard {
                if reg == cmp_reg {
                    return true;
                }
                passed_guard = true;
                continue;
            }
            let writes = ppc::gpr_writes(word);
            // Follow stack spill reloads (`lwz reg, d(r1)`) back to the stored register.
            if depth > 0 && word >> 26 == 32 && word >> 21 & 31 == reg && word >> 16 & 31 == 1 {
                if let Some((store_at, src)) = self.spilled_register(at, word & 0xFFFF) {
                    return self.guards_index(store_at, src, guard, cmp_reg, depth - 1);
                }
                return false;
            }
            if let Some(src) = index_source(word, reg) {
                reg = src;
                if passed_guard && reg == cmp_reg {
                    return true;
                }
            } else if writes & (1 << reg) != 0 {
                return false;
            }
            if passed_guard {
                if let Some(src) = copy_source(word, cmp_reg) {
                    cmp_reg = src;
                    if reg == cmp_reg {
                        return true;
                    }
                } else if writes & (1 << cmp_reg) != 0 {
                    return false;
                }
            }
        }
        false
    }

    fn seed_entries(&mut self, host_entries: &BTreeSet<u32>, inline_tables: &BTreeSet<u32>) {
        let mut entries = std::mem::take(&mut self.entries);
        entries.extend(host_entries);
        entries.insert(self.rpx.entry);
        entries.extend(&self.rpx.functions);
        entries.extend(
            self.rpx
                .exports
                .iter()
                .filter(|e| e.is_func)
                .map(|e| e.addr),
        );
        entries.extend(self.rpx.landing_pads.values());
        for (addr, word) in self.code.iter() {
            if let Flow::Call(target) | Flow::CondCall(target) = ppc::flow(word, addr)
                && target != addr + 4
                && !self.rpx.import_branches.contains_key(&addr)
            {
                entries.insert(target);
            }
        }
        entries.extend(&self.rpx.data_pointers);
        entries.extend(
            self.rpx
                .code_pointers
                .iter()
                .filter(|target| !inline_tables.contains(target)),
        );
        entries.retain(|&addr| self.word(addr).is_some());
        self.entries = entries;
    }

    /// Passes `jump` each address the instruction `word` at `addr` branches to inside its function
    /// and returns whether the next instruction can run after it.
    fn step(&self, addr: u32, word: u32, mut jump: impl FnMut(u32)) -> bool {
        #[cfg(test)]
        tests::STEPS.set(tests::STEPS.get() + 1);
        let imported = self.rpx.import_branches.contains_key(&addr);
        match ppc::flow(word, addr) {
            Flow::Jump(target) => {
                if !imported {
                    jump(target);
                }
                false
            }
            Flow::CondJump(target) => {
                if !imported {
                    jump(target);
                }
                true
            }
            Flow::IndirectJump => {
                self.switches
                    .get(&addr)
                    .into_iter()
                    .flatten()
                    .copied()
                    .for_each(jump);
                false
            }
            Flow::Return => false,
            Flow::Next => crate::emit_llvm::supports(word),
            _ => true,
        }
    }

    /// Follows every entry's code up to the other entries. What follows an address does not depend
    /// on the function, except that one can pass its own entry, which it has already visited. So
    /// all that follows shared code is shared too, and a walk can stop there: no address is
    /// followed more than twice.
    fn reach(&self) -> Reach<'_> {
        let mut reach = Reach {
            code: &self.code,
            owners: vec![Owner::Unreached; self.code.words.len()],
            branches: Vec::new(),
        };
        let mut is_entry = vec![false; self.code.words.len()];
        for &entry in &self.entries {
            is_entry[self.code.index(entry).unwrap()] = true;
        }
        for &entry in &self.entries {
            let mut pending = vec![entry];
            while let Some(start) = pending.pop() {
                let mut addr = start;
                while let Some(at) = self.code.index(addr) {
                    if addr != entry && is_entry[at] {
                        break;
                    }
                    reach.owners[at] = match reach.owners[at] {
                        Owner::Unreached => Owner::One(entry),
                        Owner::One(other) if other != entry => Owner::Shared,
                        _ => break,
                    };
                    let falls_through = self.step(addr, self.code.words[at], |target| {
                        reach.branches.push((addr, target));
                        pending.push(target);
                    });
                    if !falls_through {
                        break;
                    }
                    addr += 4;
                }
            }
        }
        reach
    }
}

#[derive(Clone, Copy, PartialEq)]
enum Owner {
    Unreached,
    /// The only entry that reaches the word.
    One(u32),
    Shared,
}

/// The code a program's entries reach.
struct Reach<'a> {
    code: &'a Code,
    /// Who reaches each word of the code.
    owners: Vec<Owner>,
    /// Branches inside functions: the address of each and its target.
    branches: Vec<(u32, u32)>,
}

impl Reach<'_> {
    fn owner(&self, addr: u32) -> Owner {
        let at = self.code.index(addr);
        at.map_or(Owner::Unreached, |at| self.owners[at])
    }

    /// Labels whose code is also part of another function. Promoting them to
    /// functions keeps each instruction in one function. A label branched to only from
    /// shared code waits for a later round, since promoting the shared code's own entry
    /// may leave it with one owner.
    fn shared_labels(&self) -> BTreeSet<u32> {
        let mut shared = BTreeSet::new();
        let mut entered = BTreeSet::new();
        for (from, to) in &self.branches {
            if self.owner(*to) == Owner::Shared {
                shared.insert(*to);
                if self.owner(*from) != Owner::Shared {
                    entered.insert(*to);
                }
            }
        }
        if entered.is_empty() { shared } else { entered }
    }
}

/// The value `reg` holds after `code`, nearest instruction first, when the last write to it is a
/// `li`, `lis`, `addi`, `addis` or `ori` of another constant.
fn constant(code: &mut impl Iterator<Item = (u32, u32)>, reg: u32) -> Option<u32> {
    let (_, word) = code.find(|&(_, word)| ppc::gpr_writes(word) & 1 << reg != 0)?;
    let (op, d, a, imm) = (word >> 26, word >> 21 & 31, word >> 16 & 31, word & 0xFFFF);
    match op {
        14 | 15 if d == reg => {
            let imm = if op == 14 {
                imm as i16 as u32
            } else {
                imm << 16
            };
            let source = if a == 0 { 0 } else { constant(code, a)? };
            Some(source.wrapping_add(imm))
        }
        24 if a == reg => Some(constant(code, d)? | imm),
        _ => None,
    }
}

/// The register `word` copies into `reg` without changing its value (`mr`, zero-immediate `addi`/`ori`).
fn copy_source(word: u32, reg: u32) -> Option<u32> {
    let (op, d, a, b, imm) = (
        word >> 26,
        word >> 21 & 31,
        word >> 16 & 31,
        word >> 11 & 31,
        word & 0xFFFF,
    );
    match op {
        14 if d == reg && a != 0 && imm == 0 => Some(a),
        24 if a == reg && imm == 0 => Some(d),
        31 if a == reg && word & 0x7FE == 444 << 1 && d == b => Some(d),
        _ => None,
    }
}

/// The register `word` derives `reg` from when scaling, masking or copying a switch index.
fn index_source(word: u32, reg: u32) -> Option<u32> {
    let (op, d, a, b, imm) = (
        word >> 26,
        word >> 21 & 31,
        word >> 16 & 31,
        word >> 11 & 31,
        word & 0xFFFF,
    );
    match op {
        // rlwinm (slwi, clrlwi), andi.
        21 | 28 if a == reg => Some(d),
        // ori rA, rS, 0 (mr)
        24 if a == reg && imm == 0 => Some(d),
        // mulli rD, rA, imm
        7 if d == reg => Some(a),
        // addic/addic./addi/addis with zero immediate (copy)
        12..=15 if d == reg && imm == 0 && !(matches!(op, 14 | 15) && a == 0) => Some(a),
        // mr (or rA, rS, rS), extsb, extsh
        31 if a == reg
            && (word & 0x7FE == 444 << 1 && d == b || matches!(word >> 1 & 0x3FF, 922 | 954)) =>
        {
            Some(d)
        }
        // add rD, rA, rA (doubling)
        31 if word & 0xFC00_03FE == 0x7C00_0214 && d == reg && a == b => Some(a),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::rpx::Export;

    /// The bound found for a `bctr` that follows `words`.
    fn bound(words: &[u32]) -> Option<u32> {
        let mut code = words.to_vec();
        code.push(ppc::BCTR);
        let rpx = Rpx::from_code(0x1000, 0x1000, &code);
        let program = unsplit(&rpx, &BTreeSet::new(), &HashMap::new());
        program.switch_bound(0x1000 + 4 * words.len() as u32, None)
    }

    #[test]
    fn branch_thunks_after_tail_calls_are_not_tables() {
        let mut rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[0x7C69_03A6, ppc::BCTR, 0x4800_0004, 0x4E80_0020],
        );
        rpx.code_pointers.push(0x1008);
        rpx.functions.push(0x1008);
        let program = Program::analyze(&rpx, &BTreeSet::new());
        assert!(program.switches.is_empty());
        assert!(program.entries.contains(&0x1008));
    }

    #[test]
    fn function_exports_are_entries() {
        let ret = 0x4E80_0020;
        let mut rpx = Rpx::from_code(0x1000, 0x1000, &[ret, 0x3860_002A, ret]);
        for (addr, is_func) in [(0x1004, true), (0x1008, false)] {
            rpx.exports.push(Export {
                name: format!("export_{addr:x}"),
                addr,
                is_func,
            });
        }
        let program = Program::analyze(&rpx, &BTreeSet::new());
        assert!(program.entries.contains(&0x1004));
        assert!(!program.entries.contains(&0x1008));
    }

    /// Both GHS dispatch forms: `lis; slwi; addic; add` and `slwi; addis` on the index; `addi`.
    #[test]
    fn ghs_dispatches_jump_into_the_table_after_the_bctr() {
        let ret = 0x4E80_0020;
        let lis_addic_add = [
            0x2803_0002, // cmplwi r3, 2
            0x4181_0028, // bgt 0x102C
            0x3C00_0000, // lis r0, 0x1020@ha
            0x5463_103A, // slwi r3, r3, 2
            0x3000_1020, // addic r0, r0, 0x1020@l
            0x7C03_0214, // add r0, r3, r0
            0x7C09_03A6, // mtctr r0
            ppc::BCTR,
            0x4800_000C,
            0x4800_0008,
            0x4800_0004,
            ret,
        ];
        let addis_addi = [
            0x2803_0002, // cmplwi r3, 2
            0x4181_0024, // bgt 0x1028
            0x5463_103A, // slwi r3, r3, 2
            0x3D83_0000, // addis r12, r3, 0x101C@ha
            0x398C_101C, // addi r12, r12, 0x101C@l
            0x7D89_03A6, // mtctr r12
            ppc::BCTR,
            0x4800_000C,
            0x4800_0008,
            0x4800_0004,
            ret,
        ];
        for (words, site) in [(&lis_addic_add[..], 0x101C), (&addis_addi[..], 0x1018)] {
            let table = site + 4;
            let mut rpx = Rpx::from_code(0x1000, 0x1000, words);
            rpx.code_pointers.push(table);
            let program = Program::analyze(&rpx, &BTreeSet::new());
            assert_eq!(program.switches[&site], [table, table + 4, table + 8]);
            assert!(!program.entries.contains(&table));
        }
    }

    fn d_form(op: u32, d: u32, a: u32, imm: u32) -> u32 {
        op << 26 | d << 21 | a << 16 | imm & 0xFFFF
    }

    /// The high half `addi` needs to add `low(table)` to.
    fn ha(table: u32) -> u32 {
        (table + 0x8000) >> 16
    }

    fn low(table: u32) -> u32 {
        table & 0xFFFF
    }

    const BGT: u32 = 0x4181_0000;
    const CMPLWI_R3_2: u32 = 0x2803_0002;
    const SLWI_R3_R3_2: u32 = 0x5463_103A;
    const SLWI_R0_R3_2: u32 = 0x5460_103A;
    const ADD_R0_R3_R0: u32 = 0x7C03_0214;
    const ADD_R12_R12_R0: u32 = 0x7D8C_0214;
    const MTCTR_R0: u32 = 0x7C09_03A6;
    const MTCTR_R12: u32 = 0x7D89_03A6;

    /// The words before a `bctr`, made for `table`, followed by the `bctr`, three cases and a
    /// `blr` that BGT branches to. Returns the code and the address it starts at.
    fn switch_code(table: u32, words: fn(u32) -> Vec<u32>) -> (u32, Vec<u32>) {
        let mut code = words(table);
        let base = table - 4 * (code.len() as u32 + 1);
        for (n, word) in code.iter_mut().enumerate() {
            if *word == BGT {
                *word |= table + 12 - (base + 4 * n as u32);
            }
        }
        code.extend([
            ppc::BCTR,
            0x4800_000C,
            0x4800_0008,
            0x4800_0004,
            0x4E80_0020,
        ]);
        (base, code)
    }

    /// Dispatch forms whose table address has a nonzero high half, with the high half anywhere
    /// on the path to the `bctr`.
    #[test]
    fn dispatches_that_build_the_table_address_are_switches() {
        let forms: [(&str, u32, fn(u32) -> Vec<u32>); 12] = [
            ("lis; addi of a negative low half", 0x0200_8020, |t| {
                let addi = d_form(14, 12, 12, low(t));
                let lis = d_form(15, 12, 0, ha(t));
                vec![
                    CMPLWI_R3_2,
                    BGT,
                    lis,
                    SLWI_R0_R3_2,
                    addi,
                    ADD_R12_R12_R0,
                    MTCTR_R12,
                ]
            }),
            ("lis; addic", 0x0200_8020, |t| {
                let addic = d_form(12, 0, 0, low(t));
                let lis = d_form(15, 0, 0, ha(t));
                vec![
                    CMPLWI_R3_2,
                    BGT,
                    lis,
                    SLWI_R3_R3_2,
                    addic,
                    ADD_R0_R3_R0,
                    MTCTR_R0,
                ]
            }),
            ("lis; addic.", 0x0200_8020, |t| {
                let addic = d_form(13, 0, 0, low(t));
                let lis = d_form(15, 0, 0, ha(t));
                vec![
                    CMPLWI_R3_2,
                    BGT,
                    lis,
                    SLWI_R3_R3_2,
                    addic,
                    ADD_R0_R3_R0,
                    MTCTR_R0,
                ]
            }),
            ("lis; ori of the unadjusted halves", 0x0200_8020, |t| {
                let ori = d_form(24, 0, 0, low(t));
                let lis = d_form(15, 0, 0, t >> 16);
                vec![
                    CMPLWI_R3_2,
                    BGT,
                    lis,
                    SLWI_R3_R3_2,
                    ori,
                    ADD_R0_R3_R0,
                    MTCTR_R0,
                ]
            }),
            ("lis before the guard", 0x0200_8020, |t| {
                let addi = d_form(14, 12, 12, low(t));
                let lis = d_form(15, 12, 0, ha(t));
                vec![
                    lis,
                    CMPLWI_R3_2,
                    BGT,
                    SLWI_R0_R3_2,
                    addi,
                    ADD_R12_R12_R0,
                    MTCTR_R12,
                ]
            }),
            ("lis before a conditional return guard", 0x0200_8020, |t| {
                let addi = d_form(14, 12, 12, low(t));
                let lis = d_form(15, 12, 0, ha(t));
                vec![
                    lis,
                    CMPLWI_R3_2,
                    0x4D81_0020, // bgtlr
                    SLWI_R0_R3_2,
                    addi,
                    ADD_R12_R12_R0,
                    MTCTR_R12,
                ]
            }),
            ("low half before addis", 0x0200_8020, |t| {
                let addi = d_form(14, 12, 3, low(t));
                let addis = d_form(15, 12, 12, ha(t));
                vec![CMPLWI_R3_2, BGT, SLWI_R3_R3_2, addi, addis, MTCTR_R12]
            }),
            ("unrelated lswi between halves", 0x0200_8020, |t| {
                let addi = d_form(14, 12, 12, low(t));
                let lis = d_form(15, 12, 0, ha(t));
                vec![
                    CMPLWI_R3_2,
                    BGT,
                    lis,
                    0x7CA6_24AA, // lswi r5, r6, 4
                    SLWI_R0_R3_2,
                    addi,
                    ADD_R12_R12_R0,
                    MTCTR_R12,
                ]
            }),
            (
                "spilled across a non-overlapping stack store",
                0x0200_8020,
                |t| {
                    let addi = d_form(14, 12, 12, low(t));
                    let lis = d_form(15, 12, 0, ha(t));
                    vec![
                        CMPLWI_R3_2,
                        BGT,
                        lis,
                        addi,
                        0x9181_0008, // stw r12, 8(r1)
                        0x9081_000C, // stw r4, 12(r1)
                        SLWI_R0_R3_2,
                        0x8181_0008, // lwz r12, 8(r1)
                        ADD_R12_R12_R0,
                        MTCTR_R12,
                    ]
                },
            ),
            ("lis far before the bctr", 0x0200_8020, |t| {
                let mut code = vec![d_form(15, 12, 0, ha(t))];
                code.extend((0..20).map(|n| d_form(14, 4, 0, n)));
                let addi = d_form(14, 12, 12, low(t));
                code.extend([
                    CMPLWI_R3_2,
                    BGT,
                    SLWI_R0_R3_2,
                    addi,
                    ADD_R12_R12_R0,
                    MTCTR_R12,
                ]);
                code
            }),
            ("lis of a table with a zero low half", 0x0201_0000, |t| {
                let lis = d_form(15, 0, 0, t >> 16);
                vec![CMPLWI_R3_2, BGT, lis, SLWI_R3_R3_2, ADD_R0_R3_R0, MTCTR_R0]
            }),
            ("addis on the index", 0x0201_0000, |t| {
                let addis = d_form(15, 12, 3, t >> 16);
                vec![CMPLWI_R3_2, BGT, SLWI_R3_R3_2, addis, MTCTR_R12]
            }),
        ];
        for (name, table, words) in forms {
            let (base, code) = switch_code(table, words);
            let mut rpx = Rpx::from_code(base, base, &code);
            rpx.code_pointers.push(table);
            let program = Program::analyze(&rpx, &BTreeSet::new());
            let cases = program.switches.get(&(table - 4));
            assert_eq!(cases, Some(&vec![table, table + 4, table + 8]), "{name}");
            assert!(!program.entries.contains(&table), "{name}");
        }
    }

    /// A virtual tail call whose target is loaded, after code that builds the address of the
    /// branch thunk following it in another register or in the target register before the load.
    #[test]
    fn tail_calls_after_the_thunk_address_are_not_switches() {
        let forms: [(&str, fn(u32) -> Vec<u32>); 4] = [
            ("argument register", |t| {
                let lis = d_form(15, 4, 0, ha(t));
                let addi = d_form(14, 4, 4, low(t));
                // lwz r12, 4(r3); lwz r0, 12(r12)
                vec![lis, addi, 0x8183_0004, 0x800C_000C, MTCTR_R0]
            }),
            ("overwritten target register", |t| {
                let lis = d_form(15, 0, 0, ha(t));
                let addic = d_form(12, 0, 0, low(t));
                vec![lis, addic, 0x8183_0004, 0x800C_000C, MTCTR_R0]
            }),
            ("stale stack spill across r1 change", |t| {
                let lis = d_form(15, 0, 0, ha(t));
                let addi = d_form(14, 0, 0, low(t));
                // stw r0, 8(r1); addi r1, r1, 16; lwz r0, 8(r1)
                vec![lis, addi, 0x9001_0008, 0x3821_0010, 0x8001_0008, MTCTR_R0]
            }),
            ("stale stack spill across overlapping store", |t| {
                let lis = d_form(15, 0, 0, ha(t));
                let addi = d_form(14, 0, 0, low(t));
                // stw r0, 8(r1); stb r4, 10(r1); lwz r0, 8(r1)
                vec![lis, addi, 0x9001_0008, 0x9881_000A, 0x8001_0008, MTCTR_R0]
            }),
        ];
        for (name, words) in forms {
            let table = 0x0200_8020;
            let (base, code) = switch_code(table, words);
            let mut rpx = Rpx::from_code(base, base, &code);
            rpx.code_pointers.push(table);
            let program = Program::analyze(&rpx, &BTreeSet::new());
            assert!(program.switches.is_empty(), "{name}");
            assert!(program.entries.contains(&table), "{name}");
        }
    }

    /// A data reference to an inline table still makes it callable.
    #[test]
    fn inline_tables_referenced_from_data_stay_entries() {
        let mut rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x2803_0001, // cmplwi r3, 1
                0x4181_0020, // bgt 0x1024
                0x3C00_0000, // lis r0, 0x1020@ha
                0x5463_103A, // slwi r3, r3, 2
                0x3000_1020, // addic r0, r0, 0x1020@l
                0x7C03_0214, // add r0, r3, r0
                0x7C09_03A6, // mtctr r0
                ppc::BCTR,
                0x4800_0008,
                0x4800_0004,
                0x4E80_0020,
            ],
        );
        rpx.code_pointers.push(0x1020);
        rpx.data_pointers.push(0x1020);
        let program = Program::analyze(&rpx, &BTreeSet::new());
        assert_eq!(program.switches[&0x101C], [0x1020, 0x1024]);
        assert!(program.entries.contains(&0x1020));
    }

    /// Branch thunks after a virtual tail call, whose addresses another function materializes,
    /// are functions even without symbols.
    #[test]
    fn code_referenced_thunks_after_tail_calls_are_functions() {
        let single = [
            0x3C60_0000, // lis r3, 0x101C@ha
            0x3863_101C, // addi r3, r3, 0x101C@l
            0x4E80_0020, // blr
            0x8583_0010, // lwzu r12, 16(r3)
            0x800C_000C, // lwz r0, 12(r12)
            0x7C09_03A6, // mtctr r0
            ppc::BCTR,
            0x4BFF_FFF0, // b 0x100C
        ];
        let double = [
            0x3C60_0000, // lis r3, 0x1028@ha
            0x3863_1028, // addi r3, r3, 0x1028@l
            0x3C80_0000, // lis r4, 0x102C@ha
            0x3884_102C, // addi r4, r4, 0x102C@l
            0x4E80_0020, // blr
            0x8183_0004, // lwz r12, 4(r3)
            0x800C_000C, // lwz r0, 12(r12)
            0x7C09_03A6, // mtctr r0
            0x3880_0003, // li r4, 3
            ppc::BCTR,
            0x4BFF_FFEC, // b 0x1014
            0x4BFF_FFE8, // b 0x1014
        ];
        for (words, thunks) in [
            (&single[..], &[0x101C][..]),
            (&double[..], &[0x1028, 0x102C]),
        ] {
            let mut rpx = Rpx::from_code(0x1000, 0x1000, words);
            rpx.code_pointers.extend(thunks);
            let program = Program::analyze(&rpx, &BTreeSet::new());
            assert!(program.switches.is_empty());
            for thunk in thunks {
                assert!(program.entries.contains(thunk), "{thunk:X}");
            }
        }
    }

    /// Two functions branch to 0x1010, whose code branches on to 0x101C: only 0x1010 becomes a
    /// function, so a longjmp there keeps its own return.
    #[test]
    fn labels_reached_only_inside_shared_code_stay_labels() {
        let mut rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x4800_0010, // 0x1000: b 0x1010
                0x6000_0000,
                0x4800_0008, // 0x1008: b 0x1010
                0x6000_0000,
                0x2C03_0000, // 0x1010: cmpwi r3,0
                0x4182_0008, // beq 0x101C
                0x3860_0001, // li r3,1
                0x4E80_0020, // 0x101C: blr
            ],
        );
        rpx.functions.push(0x1008);
        let program = Program::analyze(&rpx, &BTreeSet::new());
        assert_eq!(program.entries, BTreeSet::from([0x1000, 0x1008, 0x1010]));
        let shared = program
            .functions
            .iter()
            .find(|f| f.entry == 0x1010)
            .unwrap();
        assert!(shared.body.contains(&0x101C));
    }

    #[test]
    fn adjacent_relative_tables_have_independent_bases_and_bounds() {
        for load in [0x7D2A_482E, 0x8128_0000] {
            // lwzx r9,r10,r9 or lwz r9,0(r8)
            let mut rpx = Rpx::from_code(
                0x1000,
                0x1000,
                &[
                    0x3D40_1000,
                    load,
                    0x7D29_5214,
                    0x7D29_03A6,
                    ppc::BCTR,
                    0x4E80_0020,
                    0x4E80_0020,
                    0x4E80_0020,
                    0x4E80_0020,
                ],
            );
            let base = 0x1000_0000;
            rpx.add_data(base, &[0xF000_1014, 0xF000_1018, 0xF000_1014, 0xF000_1018]);
            rpx.relative_words
                .extend([base, base + 4, base + 8, base + 12]);
            rpx.code_pointers.extend([base, base + 8, 0x1014]);
            let program = Program::analyze(&rpx, &BTreeSet::new());
            assert_eq!(program.switches[&0x1010], [0x1014, 0x1018]);
            assert!(program.entries.contains(&0x1014));
            assert!(program.entries.contains(&0x101C));
            assert!(program.entries.contains(&0x1020));
        }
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
        assert_eq!(
            bound(&[0x2803_0002, 0x4181_0010, 0x2804_0001, 0x4D80_0020]),
            Some(3)
        );
        assert_eq!(
            bound(&[0x2803_0002, 0x4181_0010, 0x2804_000A, 0x4C81_0020]),
            Some(3)
        );
    }

    #[test]
    fn bounds_check_on_another_register_does_not_truncate_inline_switch() {
        const CMPLWI_R4_0: u32 = 0x2804_0000;
        let forms: [(&str, u32, fn(u32) -> Vec<u32>); 8] = [
            ("lis; slwi; addic; add", 0x0200_8020, |t| {
                let lis = d_form(15, 0, 0, ha(t));
                let addic = d_form(12, 0, 0, low(t));
                vec![
                    CMPLWI_R3_2,
                    BGT,
                    CMPLWI_R4_0,
                    BGT,
                    lis,
                    SLWI_R3_R3_2,
                    addic,
                    ADD_R0_R3_R0,
                    MTCTR_R0,
                ]
            }),
            ("slwi into r0; add", 0x0200_8020, |t| {
                let lis = d_form(15, 12, 0, ha(t));
                let addi = d_form(14, 12, 12, low(t));
                vec![
                    CMPLWI_R3_2,
                    BGT,
                    CMPLWI_R4_0,
                    BGT,
                    lis,
                    SLWI_R0_R3_2,
                    addi,
                    ADD_R12_R12_R0,
                    MTCTR_R12,
                ]
            }),
            ("addis; addi with zero high half", 0x1028, |t| {
                let addis = d_form(15, 12, 3, ha(t));
                let addi = d_form(14, 12, 12, low(t));
                vec![
                    CMPLWI_R3_2,
                    BGT,
                    CMPLWI_R4_0,
                    BGT,
                    SLWI_R3_R3_2,
                    addis,
                    addi,
                    MTCTR_R12,
                ]
            }),
            ("hoisted slwi before guard", 0x0200_8020, |t| {
                let lis = d_form(15, 12, 0, ha(t));
                let addi = d_form(14, 12, 12, low(t));
                vec![
                    SLWI_R0_R3_2,
                    CMPLWI_R3_2,
                    BGT,
                    CMPLWI_R4_0,
                    BGT,
                    lis,
                    addi,
                    ADD_R12_R12_R0,
                    MTCTR_R12,
                ]
            }),
            ("spilled index reload keeps guard", 0x0200_8020, |t| {
                let lis = d_form(15, 12, 0, ha(t));
                let addi = d_form(14, 12, 12, low(t));
                vec![
                    CMPLWI_R3_2,
                    BGT,
                    0x9061_0008, // stw r3, 8(r1)
                    0x8121_0008, // lwz r9, 8(r1)
                    0x5520_103A, // slwi r0, r9, 2
                    lis,
                    addi,
                    ADD_R12_R12_R0,
                    MTCTR_R12,
                ]
            }),
            (
                "copy into compared register keeps guard",
                0x0200_8020,
                |t| {
                    let lis = d_form(15, 12, 0, ha(t));
                    let addi = d_form(14, 12, 12, low(t));
                    vec![
                        0x7C64_1B78, // mr r4, r3
                        0x2804_0002, // cmplwi r4, 2
                        BGT,
                        SLWI_R0_R3_2,
                        lis,
                        addi,
                        ADD_R12_R12_R0,
                        MTCTR_R12,
                    ]
                },
            ),
            (
                "copy into compared register with hoisted in-place scale",
                0x0200_8020,
                |t| {
                    let lis = d_form(15, 12, 0, ha(t));
                    let addi = d_form(14, 12, 12, low(t));
                    vec![
                        0x7C64_1B78, // mr r4, r3
                        SLWI_R3_R3_2,
                        0x2804_0002, // cmplwi r4, 2
                        BGT,
                        lis,
                        addi,
                        0x7D8C_1A14, // add r12, r12, r3
                        MTCTR_R12,
                    ]
                },
            ),
            (
                "overwritten index ignores earlier guard",
                0x0200_8020,
                |t| {
                    let lis = d_form(15, 0, 0, ha(t));
                    let addic = d_form(12, 0, 0, low(t));
                    vec![
                        0x2803_0000, // cmplwi r3, 0
                        BGT,
                        0x8065_0000, // lwz r3, 0(r5)
                        lis,
                        SLWI_R3_R3_2,
                        addic,
                        ADD_R0_R3_R0,
                        MTCTR_R0,
                    ]
                },
            ),
        ];
        for (name, table, words) in forms {
            let (base, mut code) = switch_code(table, words);
            // Put a fourth branch after the three cases for the guarded forms so falling back to
            // an unbounded scan would over-collect it.
            if name != "overwritten index ignores earlier guard" {
                let blr = code.pop().unwrap();
                code.push(0x4800_0004);
                code.push(blr);
            }
            let mut rpx = Rpx::from_code(base, base, &code);
            rpx.code_pointers.push(table);
            let program = Program::analyze(&rpx, &BTreeSet::new());
            let cases = program.switches.get(&(table - 4));
            assert_eq!(cases, Some(&vec![table, table + 4, table + 8]), "{name}");
        }
    }

    #[test]
    fn bounds_check_on_another_register_does_not_truncate_offset_table() {
        let mut rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x2803_0002, // 0x1000: cmplwi r3, 2
                0x4181_0024, // 0x1004: bgt 0x1028
                0x2804_0000, // 0x1008: cmplwi r4, 0
                0x4181_001C, // 0x100C: bgt 0x1028
                0x5469_103A, // 0x1010: slwi r9, r3, 2
                0x3D40_1000, // 0x1014: lis r10, 0x1000
                0x7D2A_482E, // 0x1018: lwzx r9, r10, r9
                0x7D29_5214, // 0x101C: add r9, r9, r10
                0x7D29_03A6, // 0x1020: mtctr r9
                ppc::BCTR,   // 0x1024: bctr
                0x4E80_0020, // 0x1028: blr
                0x4E80_0020, // 0x102C: blr
                0x4E80_0020, // 0x1030: blr
            ],
        );
        let base = 0x1000_0000;
        rpx.add_data(base, &[0xF000_1028, 0xF000_102C, 0xF000_1030]);
        let program = Program::analyze(&rpx, &BTreeSet::new());
        assert_eq!(program.switches[&0x1024], [0x1028, 0x102C, 0x1030]);
    }

    thread_local! {
        /// Instructions `Program::step` has followed on this thread.
        pub static STEPS: std::cell::Cell<usize> = const { std::cell::Cell::new(0) };
    }

    type Traced = (u32, BTreeSet<u32>, BTreeSet<u32>);

    /// What `split_functions` must produce, from complete traces of every function each round.
    fn split_by_tracing(program: &mut Program<'_>) -> (Vec<Traced>, usize) {
        let mut rounds = 0;
        loop {
            rounds += 1;
            let functions: Vec<Traced> = program
                .entries
                .iter()
                .map(|&entry| trace_alone(program, entry))
                .collect();
            let mut owners = BTreeMap::<u32, u32>::new();
            for addr in functions.iter().flat_map(|(_, body, _)| body) {
                *owners.entry(*addr).or_default() += 1;
            }
            let (mut shared, mut entered) = (BTreeSet::new(), BTreeSet::new());
            for (_, body, labels) in &functions {
                let is_shared = |label: &u32| labels.contains(label) && owners[label] > 1;
                shared.extend(labels.iter().copied().filter(is_shared));
                for &addr in body.iter().filter(|addr| owners[addr] == 1) {
                    entered.extend(targets(program, addr).into_iter().filter(is_shared));
                }
            }
            if shared.is_empty() {
                return (functions, rounds);
            }
            program
                .entries
                .extend(if entered.is_empty() { shared } else { entered });
        }
    }

    fn trace_alone(program: &Program<'_>, entry: u32) -> Traced {
        let (mut body, mut labels) = (BTreeSet::new(), BTreeSet::new());
        let mut pending = vec![entry];
        while let Some(addr) = pending.pop() {
            let Some(word) = program.word(addr) else {
                continue;
            };
            if addr != entry && program.entries.contains(&addr) || !body.insert(addr) {
                continue;
            }
            for target in targets(program, addr) {
                if target == entry || !program.entries.contains(&target) {
                    labels.insert(target);
                    pending.push(target);
                }
            }
            let ends = match ppc::flow(word, addr) {
                Flow::Jump(_) | Flow::IndirectJump | Flow::Return => true,
                Flow::Next => !crate::emit_llvm::supports(word),
                _ => false,
            };
            if !ends {
                pending.push(addr + 4);
            }
        }
        labels.retain(|label| body.contains(label));
        (entry, body, labels)
    }

    fn targets(program: &Program<'_>, addr: u32) -> Vec<u32> {
        if program.rpx.import_branches.contains_key(&addr) {
            return Vec::new();
        }
        match ppc::flow(program.word(addr).unwrap(), addr) {
            Flow::Jump(target) | Flow::CondJump(target) => vec![target],
            Flow::IndirectJump => program.switches.get(&addr).cloned().unwrap_or_default(),
            _ => Vec::new(),
        }
    }

    fn unsplit<'a>(
        rpx: &'a Rpx,
        entries: &BTreeSet<u32>,
        switches: &HashMap<u32, Vec<u32>>,
    ) -> Program<'a> {
        Program {
            rpx,
            code: Code::new(rpx),
            entries: entries.clone(),
            switches: switches.clone(),
            functions: Vec::new(),
        }
    }

    fn branch(from: u32, to: u32) -> u32 {
        0x4800_0000 | to.wrapping_sub(from) & 0x03FF_FFFC
    }

    #[test]
    fn code_in_an_unaligned_section_is_found() {
        const BLR: u32 = 0x4E80_0020;
        let mut rpx = Rpx::from_code(0x1001, 0x1004, &[0]);
        rpx.sections[0].data = [&[0; 3][..], &BLR.to_be_bytes()].concat();
        rpx.sections[0].size = 7;
        let program = Program::analyze(&rpx, &BTreeSet::new());
        assert_eq!(program.word(0x1004), Some(BLR));
        assert_eq!(program.functions[0].body, BTreeSet::from([0x1004]));
    }

    /// Dense random branches cover shared tails, loops to an entry, nested shared labels and code
    /// that falls into another function's.
    #[test]
    fn functions_match_complete_traces_on_generated_programs() {
        const BASE: u32 = 0x1000;
        let mut split = 0;
        let mut repeated = 0;
        let mut kept = 0;
        for seed in 0..4000u64 {
            let mut state = seed;
            // splitmix64
            let mut random = |limit: u32| {
                state = state.wrapping_add(0x9E37_79B9_7F4A_7C15);
                let mut z = state;
                z = (z ^ z >> 30).wrapping_mul(0xBF58_476D_1CE4_E5B9);
                z = (z ^ z >> 27).wrapping_mul(0x94D0_49BB_1331_11EB);
                ((z ^ z >> 31) % u64::from(limit)) as u32
            };
            let len = 4 + random(60);
            let mut words = Vec::new();
            let mut switches = HashMap::new();
            let mut imported = Vec::new();
            for n in 0..len {
                let addr = BASE + 4 * n;
                // Up to two words outside the section on either side.
                let mut target = || (BASE + 4 * random(len + 4)).wrapping_sub(8);
                let (to, case) = (target(), target());
                words.push(match random(16) {
                    0..=2 => branch(addr, to),
                    3..=6 => 0x4182_0000 | to.wrapping_sub(addr) & 0xFFFC, // beq
                    7 => 0x4E80_0020,                                      // blr
                    8 => 0x4D82_0020,                                      // beqlr
                    9 => {
                        if random(4) != 0 {
                            switches.insert(addr, vec![to, case, to]);
                        }
                        ppc::BCTR
                    }
                    10 => 0,                    // not an instruction
                    11 => branch(addr, to) | 1, // bl
                    _ => 0x3863_0001,           // addi r3,r3,1
                });
                // Only direct branches carry the relocations that import a function.
                if matches!(words[n as usize] >> 26, 16 | 18) && random(12) == 0 {
                    imported.push(addr);
                }
            }
            let entries: BTreeSet<u32> =
                (0..1 + random(8)).map(|_| BASE + 4 * random(len)).collect();
            let mut rpx = Rpx::from_code(BASE, BASE, &words);
            rpx.import_branches
                .extend(imported.into_iter().map(|addr| (addr, 0)));

            let mut expected = unsplit(&rpx, &entries, &switches);
            let (functions, rounds) = split_by_tracing(&mut expected);
            let mut program = unsplit(&rpx, &entries, &switches);
            program.split_functions();
            assert_eq!(program.entries, expected.entries, "seed {seed}");
            let actual: Vec<Traced> = program
                .functions
                .into_iter()
                .map(|f| (f.entry, f.body, f.labels))
                .collect();
            assert_eq!(actual, functions, "seed {seed}");
            split += usize::from(rounds > 1);
            repeated += usize::from(rounds > 2);
            kept += usize::from(
                functions
                    .iter()
                    .any(|(entry, _, labels)| labels.contains(entry)),
            );
        }
        // The generator reaches the interesting cases.
        assert!(
            split > 1000 && repeated > 100 && kept > 100,
            "{split} {repeated} {kept}"
        );
    }

    /// 1,024 functions of one branch each to the same 1,024 instructions.
    #[test]
    fn shared_code_is_not_followed_once_per_function() {
        let (count, common) = (1024, 0x1000 + 4 * 1024);
        let mut words: Vec<u32> = (0..count).map(|n| branch(0x1000 + 4 * n, common)).collect();
        words.extend((1..count).map(|_| 0x3863_0001));
        words.push(0x4E80_0020);
        let rpx = Rpx::from_code(0x1000, 0x1000, &words);
        let entries = (0..count).map(|n| 0x1000 + 4 * n).collect();
        let mut program = unsplit(&rpx, &entries, &HashMap::new());
        STEPS.set(0);
        program.split_functions();
        // At most two functions follow an address in each of the two rounds.
        assert!(STEPS.get() <= 2 * 2 * words.len(), "{} steps", STEPS.get());
        assert_eq!(program.functions.len(), 1025);
    }

    /// An epilogue two functions branch to becomes a function, with what follows it.
    #[test]
    fn a_shared_epilogue_that_restores_the_stack_is_one_function() {
        let mut rpx = Rpx::from_code(
            0x1000,
            0x1000,
            &[
                0x4800_0010, // 0x1000: b 0x1010
                0x6000_0000,
                0x4182_0008, // 0x1008: beq 0x1010
                0x3860_0001, // li r3,1, and into 0x1010
                0x8001_0014, // 0x1010: lwz r0,20(r1)
                0x7C08_03A6, // mtlr r0
                0x3821_0010, // addi r1,r1,16
                0x4E80_0020, // blr
            ],
        );
        rpx.functions.push(0x1008);
        let program = Program::analyze(&rpx, &BTreeSet::new());
        assert_eq!(program.entries, BTreeSet::from([0x1000, 0x1008, 0x1010]));
        let bodies: Vec<Vec<u32>> = program
            .functions
            .iter()
            .map(|f| f.body.iter().copied().collect())
            .collect();
        assert_eq!(bodies[0], [0x1000]);
        assert_eq!(bodies[1], [0x1008, 0x100C]);
        assert_eq!(bodies[2], [0x1010, 0x1014, 0x1018, 0x101C]);
    }
}
