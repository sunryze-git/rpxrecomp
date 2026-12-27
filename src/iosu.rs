//! IOSU processes recompiled from the retail `fw.img` body (rpxrecomp iosu).
//!
//! The body holds an ARM ELF at 0x604: one program header per segment, the owning process in
//! bits 20 and up of the segment flags, and a note (type 6) with each process's launch record.
//! Functions are found from the launch entries, calls, interworking veneers, jump tables and code
//! addresses in data and literal pools, and written as C over `ARMContext` (runtime/arm.h).

use crate::arm::{self, Code, Flow, Insn};
use crate::output::Output;
use std::cell::RefCell;
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::fmt::Write as _;
use std::path::Path;
use std::rc::Rc;

const ELF_OFFSET: usize = 0x604;
const CHUNK_BYTES: usize = 1 << 20;

pub const PROCESS_NAMES: [&str; 14] = [
    "KERNEL", "MCP", "BSP", "CRYPTO", "USB", "FS", "PAD", "NET", "ACP", "NSEC", "AUXIL", "NIM",
    "FPD", "TEST",
];

pub struct Segment {
    pub vaddr: u32,
    pub memsz: u32,
    pub flags: u32,
    pub file_offset: u32,
    pub data: Vec<u8>,
}

impl Segment {
    pub fn pid(&self) -> u32 {
        self.flags >> 20 & 0xFF
    }
    /// Readable and executable, not writable.
    pub fn is_code(&self) -> bool {
        self.flags & 7 == 5
    }
    fn holds(&self, addr: u32, len: u32) -> bool {
        addr >= self.vaddr && (addr - self.vaddr) as usize + len as usize <= self.data.len()
    }
}

#[derive(Clone, Copy, Debug, Default)]
pub struct Launch {
    pub pid: u32,
    pub entry: u32,
    pub priority: u32,
    pub stack_size: u32,
    pub stack_bottom: u32,
}

pub struct Image {
    pub fw_sha256: String,
    pub segments: Vec<Segment>,
    pub launches: Vec<Launch>,
}

fn be32(data: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_be_bytes(data.get(at..at + 4)?.try_into().ok()?))
}

fn be16(data: &[u8], at: usize) -> Option<u32> {
    Some(u16::from_be_bytes(data.get(at..at + 2)?.try_into().ok()?) as u32)
}

fn is_arm_elf(elf: &[u8]) -> bool {
    elf.get(..6) == Some(b"\x7fELF\x01\x02") && be16(elf, 0x12) == Some(40)
}

/// What a file without the program at `ELF_OFFSET` is. An `fw.img` has a 0x200-byte header before the
/// body, and its body is encrypted in a console's title.
fn not_a_body(file: &[u8]) -> &'static str {
    if !file.starts_with(b"\xEF\xA2\x82\xD9") {
        "not a decrypted fw.img body (no big-endian ARM ELF at 0x604)"
    } else if file.get(ELF_OFFSET + 0x200..).is_some_and(is_arm_elf) {
        "still has the 0x200-byte fw.img header; use the file without it"
    } else {
        "still encrypted; rpxrecomp needs the decrypted body of fw.img"
    }
}

impl Image {
    pub fn parse(file: &[u8]) -> Result<Image, String> {
        let elf = file
            .get(ELF_OFFSET..)
            .ok_or("too short for an fw.img body")?;
        if !is_arm_elf(elf) {
            return Err(not_a_body(file).into());
        }
        let bad = || "truncated ELF".to_string();
        let phoff = be32(elf, 0x1C).ok_or_else(bad)? as usize;
        let phentsize = be16(elf, 0x2A).ok_or_else(bad)? as usize;
        let phnum = be16(elf, 0x2C).ok_or_else(bad)? as usize;
        let mut image = Image {
            fw_sha256: crate::sha256::bytes(file),
            segments: Vec::new(),
            launches: Vec::new(),
        };
        for n in 0..phnum {
            let at = phoff + n * phentsize;
            let field = |i: usize| be32(elf, at + 4 * i).ok_or_else(bad);
            let (kind, offset, vaddr, filesz, memsz, flags) = (
                field(0)?,
                field(1)? as usize,
                field(2)?,
                field(4)? as usize,
                field(5)?,
                field(6)?,
            );
            let data = elf.get(offset..offset + filesz).ok_or_else(bad)?;
            match kind {
                1 => image.segments.push(Segment {
                    vaddr,
                    memsz,
                    flags,
                    file_offset: (ELF_OFFSET + offset) as u32,
                    data: data.to_vec(),
                }),
                4 => image.launches = launch_records(data),
                _ => {}
            }
        }
        Ok(image)
    }

    fn segment(&self, addr: u32, len: u32) -> Option<&Segment> {
        self.segments.iter().find(|s| s.holds(addr, len))
    }

    fn half(&self, addr: u32) -> Option<u32> {
        let s = self.segment(addr, 2).filter(|s| s.is_code())?;
        be16(&s.data, (addr - s.vaddr) as usize)
    }

    pub fn pid_of(&self, name: &str) -> Option<u32> {
        PROCESS_NAMES
            .iter()
            .position(|n| n.eq_ignore_ascii_case(name))
            .map(|p| p as u32)
    }
}

impl Code for Image {
    fn code_word(&self, addr: u32) -> Option<u32> {
        let s = self.segment(addr, 4).filter(|s| s.is_code())?;
        be32(&s.data, (addr - s.vaddr) as usize)
    }
}

/// The note's records: (key, value) pairs after a 12-byte header; key 0x0B starts a process.
fn launch_records(note: &[u8]) -> Vec<Launch> {
    let mut out: Vec<Launch> = Vec::new();
    let mut at = 12;
    while let (Some(key), Some(value)) = (be32(note, at), be32(note, at + 4)) {
        match (key, out.last_mut()) {
            (0x0B, _) => out.push(Launch {
                pid: value,
                ..Launch::default()
            }),
            (0x09, Some(l)) => l.entry = value,
            (0x7D, Some(l)) => l.priority = value,
            (0x7E, Some(l)) => l.stack_size = value,
            (0x7F, Some(l)) => l.stack_bottom = value,
            _ => {}
        }
        at += 8;
    }
    out.retain(|l| l.entry != 0 && l.pid != 0);
    out
}

pub struct Function {
    /// The entry address, with bit 0 set for Thumb.
    pub entry: u32,
    pub lines: BTreeMap<u32, Rc<Insn>>,
    pub labels: BTreeSet<u32>,
    /// Indirect jumps through a table: their case addresses, with mode bits.
    pub switches: HashMap<u32, Vec<u32>>,
    /// Indirect jumps right after `mov lr, pc`, which return to the next instruction.
    pub linked: BTreeSet<u32>,
}

pub struct Program<'a> {
    pub image: &'a Image,
    pids: BTreeSet<u32>,
    /// Decoded instructions, shared with the functions that hold them.
    cache: RefCell<HashMap<u32, Option<Rc<Insn>>>>,
    pub entries: BTreeSet<u32>,
    pub functions: Vec<Function>,
}

fn thumb_bit(key: u32) -> u32 {
    key & 1
}

fn arm_clobbers_flags(w: u32) -> bool {
    let extra_ldst = (w >> 25) & 7 == 0 && w & 0x90 == 0x90 && w & 0x60 != 0;
    let dp_sets = !extra_ldst && (w >> 26) & 3 == 0 && (w >> 20) & 1 != 0;
    let call =
        w & 0x0F00_0000 == 0x0B00_0000 || w & 0x0FFF_FFF0 == 0x012F_FF30 || w >> 25 == 0b1111_101;
    dp_sets || call
}

fn thumb_preserves_flags(h: u32) -> bool {
    matches!(
        h,
        0x4600..=0x46FF
            | 0x4800..=0xAFFF
            | 0xB000..=0xB0FF
            | 0xB400..=0xB5FF
            | 0xBC00..=0xBDFF
            | 0xD000..=0xDDFF
    )
}

pub fn function_name(key: u32) -> String {
    if key & 1 != 0 {
        format!("t_{:08X}", key & !1)
    } else {
        format!("a_{key:08X}")
    }
}

impl<'a> Program<'a> {
    pub fn analyze(image: &'a Image, pids: &BTreeSet<u32>) -> Program<'a> {
        let mut program = Program {
            image,
            pids: pids.clone(),
            cache: RefCell::new(HashMap::new()),
            entries: BTreeSet::new(),
            functions: Vec::new(),
        };
        let mut entries: BTreeSet<u32> = image
            .launches
            .iter()
            .filter(|l| pids.contains(&l.pid))
            .map(|l| l.entry)
            .collect();
        entries.retain(|&e| program.decode(e).is_some());
        program.add_data_pointers(&mut entries);
        let mut pending = entries.clone();
        let mut owners = HashMap::new();
        let mut functions = BTreeMap::new();
        while let Some(entry) = pending.pop_first() {
            let (mut found, mut pointers) = (BTreeSet::new(), BTreeSet::new());
            let f = program.trace(entry, &entries, &owners, &mut found, &mut pointers);
            for &addr in f.lines.keys() {
                owners.insert(addr | thumb_bit(entry), entry);
            }
            functions.insert(entry, f);
            found.extend(
                pointers
                    .into_iter()
                    .filter(|&e| !entries.contains(&e) && program.plausible(e)),
            );
            for key in found {
                if entries.contains(&key) || program.decode(key).is_none() {
                    continue;
                }
                entries.insert(key);
                pending.insert(key);
                // A new entry can split only the function that previously owned this instruction.
                if let Some(&owner) = owners.get(&key) {
                    let old = functions.remove(&owner).unwrap();
                    for &addr in old.lines.keys() {
                        owners.remove(&(addr | thumb_bit(owner)));
                    }
                    pending.insert(owner);
                }
            }
        }
        program.functions = functions.into_values().collect();
        program.entries = entries;
        program
    }

    fn in_code(&self, addr: u32) -> bool {
        self.image
            .segment(addr, 2)
            .is_some_and(|s| s.is_code() && self.pids.contains(&s.pid()))
    }

    pub fn decode(&self, key: u32) -> Option<Rc<Insn>> {
        if let Some(insn) = self.cache.borrow().get(&key) {
            return insn.clone();
        }
        let addr = key & !1;
        let insn = if !self.in_code(addr) {
            None
        } else if key & 1 != 0 {
            self.image
                .half(addr)
                .map(|half| arm::thumb(half, self.image.half(addr + 2), addr, self.image))
        } else if addr & 3 == 0 {
            self.image
                .code_word(addr)
                .map(|word| arm::arm(word, addr, self.image))
        } else {
            None
        }
        .map(Rc::new);
        self.cache.borrow_mut().insert(key, insn.clone());
        insn
    }

    /// A code address found as data starts a function if its first instructions decode, the first
    /// of them unconditional.
    fn plausible(&self, key: u32) -> bool {
        let mut at = key;
        for n in 0..4 {
            match self.decode(at) {
                Some(insn) if insn.mnemonic != "unsupported" && (n > 0 || insn.cond.is_none()) => {
                    if matches!(
                        insn.flow,
                        Flow::Return | Flow::Jump(_) | Flow::Indirect { .. }
                    ) {
                        return true;
                    }
                    at += insn.len;
                }
                _ => return false,
            }
        }
        true
    }

    /// Words in the processes' data that point into their code: Thumb with bit 0 set, ARM aligned.
    fn add_data_pointers(&self, entries: &mut BTreeSet<u32>) {
        for s in self
            .image
            .segments
            .iter()
            .filter(|s| !s.is_code() && self.pids.contains(&s.pid()))
        {
            for at in (0..s.data.len().saturating_sub(3)).step_by(4) {
                let value = be32(&s.data, at).unwrap();
                if self.in_code(value & !1)
                    && (value & 1 != 0 || value & 3 == 0)
                    && !entries.contains(&value)
                    && self.plausible(value)
                {
                    entries.insert(value);
                }
            }
        }
    }

    /// The cases of `add pc, pc, rI, lsl #2` (a table of branches after it) or
    /// `ldr pc, [pc, rI, lsl #2]` (a table of addresses), from the `cmp rI, #n` guarding it.
    fn arm_switch(&self, addr: u32) -> Option<Vec<u32>> {
        let word = self.image.code_word(addr)?;
        let index = word & 0xF;
        let branches = word & 0x0FFF_FFF0 == 0x008F_F100;
        let addresses = word & 0x0FFF_FFF0 == 0x079F_F100;
        if !branches && !addresses {
            return None;
        }
        let count = (1..=4).find_map(|back| {
            let at = addr.checked_sub(4 * back)?;
            let w = self.image.code_word(at)?;
            if w & 0x0FFF_F000 != 0x0350_0000 | index << 16 {
                return None;
            }
            let imm = (w & 0xFF).rotate_right((w >> 8 & 0xF) * 2);
            self.arm_switch_guard(at, addr, imm)
        })?;
        let table = addr + 8;
        (0..count)
            .map(|n| {
                if branches {
                    Some(table + 4 * n)
                } else {
                    self.image.code_word(table + 4 * n)
                }
            })
            .collect()
    }

    /// Case count from an ARM `cmp` at `cmp_addr` if a bounds branch (`bhi`/`bhs`) or predicated
    /// switch dispatch (`addls`/`addlo`/`ldrls`/`ldrlo`) consumes its flags before they are clobbered.
    fn arm_switch_guard(&self, cmp_addr: u32, dispatch: u32, imm: u32) -> Option<u32> {
        let mut cur = cmp_addr + 4;
        while cur <= dispatch {
            let w = self.image.code_word(cur)?;
            let cond = w >> 28;
            if cur == dispatch {
                return match cond {
                    9 => Some(imm + 1),
                    3 => (imm > 0).then_some(imm),
                    _ => None,
                };
            }
            if w & 0x0F00_0000 == 0x0A00_0000 {
                match cond {
                    8 => return Some(imm + 1),
                    2 => return (imm > 0).then_some(imm),
                    _ => {}
                }
            }
            if arm_clobbers_flags(w) {
                return None;
            }
            cur += 4;
        }
        None
    }

    /// The cases of a Thumb `lsl rS, rI, #2; ldr rT, =table; ldr rX, [rS, rT]; mov pc, rX`, from
    /// the `cmp rI, #n` guarding it. The jump stays in Thumb state.
    fn thumb_switch(&self, addr: u32) -> Option<Vec<u32>> {
        let jump = self.image.half(addr)?;
        if jump & 0xFF87 != 0x4687 {
            return None;
        }
        let target = jump >> 3 & 0xF;
        let load = self.image.half(addr - 2)?;
        if load & 0xFE00 != 0x5800 || load & 7 != target {
            return None;
        }
        let (a, b) = (load >> 3 & 7, load >> 6 & 7);
        let earlier: Vec<u32> = (2..=12)
            .map_while(|back| self.image.half(addr - 2 * back))
            .collect();
        let (base, table) = earlier.iter().enumerate().find_map(|(n, &h)| {
            let reg = h >> 8 & 7;
            let at = ((addr - 2 * (n as u32 + 2) + 4) & !3) + (h & 0xFF) * 4;
            (h & 0xF800 == 0x4800 && (reg == a || reg == b))
                .then(|| (reg, self.image.code_word(at)))
        })?;
        let scaled = if base == a { b } else { a };
        let index = earlier
            .iter()
            .find_map(|&h| (h & 0xFFC0 == 0x0080 && h & 7 == scaled).then_some(h >> 3 & 7))?;
        let count = (2..=12).find_map(|back| {
            let at = addr.checked_sub(2 * back)?;
            let h = self.image.half(at)?;
            if h & 0xF800 != 0x2800 || h >> 8 & 7 != index {
                return None;
            }
            self.thumb_switch_guard(at, addr, h & 0xFF)
        })?;
        let table = table?;
        (0..count)
            .map(|n| self.word(table + 4 * n).map(|case| case | 1))
            .collect()
    }

    /// Case count from a Thumb `cmp` at `cmp_addr` if a bounds branch (`bhi`/`bls`/`bhs`/`blo`)
    /// consumes its flags before any intervening instruction clobbers them.
    fn thumb_switch_guard(&self, cmp_addr: u32, dispatch: u32, imm: u32) -> Option<u32> {
        let mut cur = cmp_addr + 2;
        while cur < dispatch {
            let h = self.image.half(cur)?;
            if h & 0xF000 == 0xD000 {
                match (h >> 8) & 0xF {
                    8 | 9 => return Some(imm + 1),
                    2 | 3 => return (imm > 0).then_some(imm),
                    _ => {}
                }
            }
            if !thumb_preserves_flags(h) {
                return None;
            }
            cur += 2;
        }
        None
    }

    /// A word of any segment of the image.
    fn word(&self, addr: u32) -> Option<u32> {
        let s = self.image.segment(addr, 4)?;
        be32(&s.data, (addr - s.vaddr) as usize)
    }

    /// Traces the function at `entry`, adding the code it calls or jumps to outside itself to
    /// `found`, and code addresses its literals hold to `pointers`.
    fn trace(
        &self,
        entry: u32,
        entries: &BTreeSet<u32>,
        owners: &HashMap<u32, u32>,
        found: &mut BTreeSet<u32>,
        pointers: &mut BTreeSet<u32>,
    ) -> Function {
        let mode = thumb_bit(entry);
        let mut f = Function {
            entry,
            lines: BTreeMap::new(),
            labels: BTreeSet::new(),
            switches: HashMap::new(),
            linked: BTreeSet::new(),
        };
        let mut pending = vec![entry & !1];
        // Where control continues inside the function; other targets are tail calls.
        let follow =
            |target: u32, f: &mut Function, pending: &mut Vec<u32>, found: &mut BTreeSet<u32>| {
                if thumb_bit(target) == mode && (target == entry || !entries.contains(&target)) {
                    f.labels.insert(target & !1);
                    pending.push(target & !1);
                } else {
                    found.insert(target);
                }
            };
        while let Some(start) = pending.pop() {
            let mut addr = start;
            loop {
                let key = addr | mode;
                if f.lines.contains_key(&addr) || (key != entry && entries.contains(&key)) {
                    break;
                }
                if owners.contains_key(&key) {
                    found.insert(key);
                    break;
                }
                let Some(insn) = self.decode(key) else { break };
                if let Some(value) = insn.literal {
                    if self.in_code(value & !1) && (value & 1 != 0 || value & 3 == 0) {
                        pointers.insert(value);
                    }
                }
                let next = addr + insn.len;
                let flow = insn.flow.clone();
                f.lines.insert(addr, insn);
                match flow {
                    Flow::Next | Flow::CondReturn | Flow::CondIndirectCall => {}
                    Flow::Jump(t) => {
                        follow(t, &mut f, &mut pending, found);
                        break;
                    }
                    Flow::CondJump(t) => follow(t, &mut f, &mut pending, found),
                    Flow::Call(t) | Flow::CondCall(t) => {
                        found.insert(t);
                    }
                    Flow::IndirectCall => {}
                    Flow::Return | Flow::Stop => break,
                    Flow::Indirect { .. } | Flow::CondIndirect { .. } => {
                        let conditional = matches!(flow, Flow::CondIndirect { .. });
                        let literal = f.lines[&addr].literal;
                        if let Some(target) = literal {
                            found.insert(target);
                        }
                        let cases = if mode == 0 {
                            self.arm_switch(addr)
                        } else {
                            self.thumb_switch(addr)
                        };
                        if let Some(cases) = cases {
                            for &case in &cases {
                                follow(case, &mut f, &mut pending, found);
                            }
                            f.switches.insert(addr, cases);
                        } else if self
                            .decode(key.wrapping_sub(if mode != 0 { 2 } else { 4 }))
                            .is_some_and(|prev| prev.links_next)
                        {
                            f.linked.insert(addr);
                            addr = next;
                            continue;
                        }
                        if !conditional {
                            break;
                        }
                    }
                }
                addr = next;
            }
        }
        f.labels.retain(|label| f.lines.contains_key(label));
        // Resolve BX only after all incoming edges, including backward ones, are known.
        let branches: Vec<_> = f
            .lines
            .iter()
            .filter_map(|(&addr, insn)| Some((addr, insn.branch_reg?)))
            .collect();
        for (addr, r) in branches {
            if r == 14 {
                continue;
            }
            // A literal can be one of several incoming values. Discover its target even when the
            // entry starts conditionally, but only fold the branch with a proven definition.
            let step = if mode != 0 { 2 } else { 4 };
            for back in 1..=4 {
                if let Some(prev) = self.decode((addr | mode).wrapping_sub(step * back))
                    && prev.literal_reg == Some(r)
                    && let Some(target) = prev.literal
                {
                    found.insert(target);
                }
            }
            let mut cursor = addr;
            let written = format!("c->r[{r}] =");
            let saved_lr = format!("c->r[{r}] = c->r[14];");
            for (&at, prev) in f.lines.range(..addr).rev().take(4) {
                if cursor == entry & !1
                    || f.labels.contains(&cursor)
                    || at + prev.len != cursor
                    || prev.flow != Flow::Next
                    || prev.cond.is_some()
                {
                    break;
                }
                if prev.popped >> r & 1 != 0 || prev.text == saved_lr {
                    // A linked call resumes at the next instruction, so it is not a return.
                    if f.linked.contains(&addr) {
                        break;
                    }
                    let branch = Rc::make_mut(f.lines.get_mut(&addr).unwrap());
                    branch.flow = match branch.flow {
                        Flow::Indirect { .. } => Flow::Return,
                        Flow::CondIndirect { .. } => Flow::CondReturn,
                        _ => break,
                    };
                    break;
                }
                if prev.literal_reg == Some(r) {
                    if let Some(target) = prev.literal {
                        found.insert(target);
                        Rc::make_mut(f.lines.get_mut(&addr).unwrap()).literal = Some(target);
                    }
                    break;
                }
                if prev.text.contains(&written) {
                    break;
                }
                cursor = at;
            }
        }
        f
    }
}

struct Emitter<'a> {
    program: &'a Program<'a>,
    bad_branches: usize,
}

impl Emitter<'_> {
    fn transfer(&mut self, f: &Function, addr: u32, target: u32) -> String {
        if thumb_bit(target) == thumb_bit(f.entry)
            && f.labels.contains(&(target & !1))
            && (target == f.entry || !self.program.entries.contains(&target))
        {
            format!("goto L_{:08X};", target & !1)
        } else if self.program.entries.contains(&target) {
            format!(
                "__attribute__((musttail)) return {}_body(c, return_address);",
                function_name(target)
            )
        } else {
            self.bad_branches += 1;
            format!("arm_bad_branch(c, {addr:#x}, {target:#x});")
        }
    }

    fn call(&mut self, addr: u32, target: u32, ret: u32) -> String {
        if self.program.entries.contains(&target) {
            format!(
                "c->r[14] = {ret:#x}u; {}(c); if (c->r[15] != {ret:#x}u) return;",
                function_name(target)
            )
        } else {
            self.bad_branches += 1;
            format!("arm_bad_branch(c, {addr:#x}, {target:#x});")
        }
    }

    fn function(&mut self, f: &Function, out: &mut String) {
        let mode = thumb_bit(f.entry);
        let name = function_name(f.entry);
        // A split block shares the original return address even after BL has changed LR.
        writeln!(out, "void {name}_body(ARMContext *restrict c, uint32_t return_address) {{\n    uint32_t t; (void)t;").unwrap();
        if f.lines.contains_key(&(f.entry & !1)) && f.entry & !1 != *f.lines.keys().next().unwrap()
        {
            writeln!(out, "    goto L_{:08X};", f.entry & !1).unwrap();
        }
        for (&addr, insn) in &f.lines {
            if f.labels.contains(&addr)
                || (addr == f.entry & !1 && f.entry & !1 != *f.lines.keys().next().unwrap())
            {
                writeln!(out, "L_{addr:08X}:;").unwrap();
            }
            let ret = (addr + insn.len) | mode;
            // Without interworking, a write to PC stays in the current state.
            let indirect = |interworks: bool| {
                if interworks {
                    "t"
                } else if mode != 0 {
                    "t | 1"
                } else {
                    "t & ~3u"
                }
            };
            let action = match &insn.flow {
                Flow::Next | Flow::Stop => String::new(),
                Flow::Jump(t) | Flow::CondJump(t) => self.transfer(f, addr, *t),
                Flow::Call(t) | Flow::CondCall(t) => self.call(addr, *t, ret),
                Flow::Return | Flow::CondReturn => "c->r[15] = t; return;".into(),
                Flow::IndirectCall | Flow::CondIndirectCall => {
                    format!(
                        "c->r[14] = {ret:#x}u; arm_call(c, t); if (c->r[15] != {ret:#x}u) return;"
                    )
                }
                Flow::Indirect { interworks } | Flow::CondIndirect { interworks } => {
                    if let Some(cases) = f.switches.get(&addr) {
                        let mut text = format!("switch ({}) {{", indirect(*interworks));
                        for case in cases.iter().collect::<BTreeSet<_>>() {
                            write!(text, " case {case:#x}u: {}", self.transfer(f, addr, *case))
                                .unwrap();
                        }
                        write!(text, " default: arm_bad_branch(c, {addr:#x}, t); }}").unwrap();
                        text
                    } else if f.linked.contains(&addr) {
                        format!(
                            "int linked = c->r[14] == {ret:#x}u; arm_call(c, {}); if (!linked || c->r[15] != {ret:#x}u) return;",
                            indirect(*interworks)
                        )
                    } else if let Some(target) = insn.literal {
                        self.transfer(f, addr, target)
                    } else if insn.branch_reg.is_some() {
                        "if (t == return_address || t == c->r[14]) { c->r[15] = t; return; } arm_call(c, t); return;".into()
                    } else {
                        format!("arm_call(c, {}); return;", indirect(*interworks))
                    }
                }
            };
            let body = format!(
                "{}{}{}",
                insn.text,
                if insn.text.is_empty() || action.is_empty() {
                    ""
                } else {
                    " "
                },
                action
            );
            let line = arm::guarded(insn, &body);
            if !line.is_empty() {
                writeln!(out, "    {line}").unwrap();
            }
            let falls_through = matches!(
                insn.flow,
                Flow::Next
                    | Flow::CondJump(_)
                    | Flow::Call(_)
                    | Flow::CondCall(_)
                    | Flow::CondReturn
                    | Flow::CondIndirect { .. }
                    | Flow::IndirectCall
                    | Flow::CondIndirectCall
            ) || f.linked.contains(&addr);
            if falls_through
                && !f.lines.contains_key(&(ret & !1))
                && self.program.entries.contains(&ret)
            {
                writeln!(out, "    {}", self.transfer(f, addr, ret)).unwrap();
            }
        }
        writeln!(
            out,
            "}}\nvoid {name}(ARMContext *restrict c) {{ {name}_body(c, c->r[14]); }}\n"
        )
        .unwrap();
    }
}

pub struct Stats {
    pub functions: usize,
    pub instructions: usize,
    pub switches: usize,
    pub bad_branches: usize,
    pub unsupported: usize,
}

/// Writes the C for `pids` into `out`: code_*.c, decls.h, a Makefile and iosu_tables.c,
/// which has the file offsets of the processes' segments and of CRYPTO's read-only data in fw.img.
pub fn write(
    image: &Image,
    pids: &BTreeSet<u32>,
    mut output: Output<'_>,
    runtime: &Path,
) -> std::io::Result<Stats> {
    output.check("iosu.so")?;
    let program = Program::analyze(image, pids);
    let mut emitter = Emitter {
        program: &program,
        bad_branches: 0,
    };
    let mut decls = String::from(
        "#pragma once\n#include \"arm.h\"\n#define HIDDEN __attribute__((visibility(\"hidden\")))\n",
    );
    for &entry in &program.entries {
        writeln!(
            decls,
            "HIDDEN void {}(ARMContext *restrict c);",
            function_name(entry)
        )
        .unwrap();
        writeln!(
            decls,
            "HIDDEN void {}_body(ARMContext *restrict c, uint32_t return_address);",
            function_name(entry)
        )
        .unwrap();
    }
    output.write("decls.h", decls.as_bytes())?;
    let mut chunk = String::new();
    let header = "#include \"decls.h\"\n\n";
    let mut stats = Stats {
        functions: program.functions.len(),
        instructions: 0,
        switches: 0,
        bad_branches: 0,
        unsupported: 0,
    };
    for f in &program.functions {
        stats.instructions += f.lines.len();
        stats.switches += f.switches.len();
        stats.unsupported += f
            .lines
            .values()
            .filter(|i| i.mnemonic == "unsupported")
            .count();
        emitter.function(f, &mut chunk);
        if chunk.len() >= CHUNK_BYTES {
            output.chunk(format!("{header}{chunk}").as_bytes())?;
            chunk.clear();
        }
    }
    if !chunk.is_empty() {
        output.chunk(format!("{header}{chunk}").as_bytes())?;
    }
    stats.bad_branches = emitter.bad_branches;

    let mut tables = String::from("#include \"decls.h\"\n#include \"iosu_abi.h\"\n\n");
    // CRYPTO's read-only data goes along for the host's /dev/crypto, which reads the root key there.
    let crypto = image.pid_of("CRYPTO");
    let segments: Vec<(usize, &Segment)> = image
        .segments
        .iter()
        .enumerate()
        .filter(|(_, s)| pids.contains(&s.pid()) || (Some(s.pid()) == crypto && s.flags & 7 == 4))
        .collect();
    tables.push_str("\nstatic const IosuSegment segments[] = {\n");
    for (_, s) in &segments {
        writeln!(
            tables,
            "    {{{:#x}, {:#x}, {:#x}, {:#x}, {:#x}}},",
            s.vaddr,
            s.memsz,
            s.flags,
            s.data.len(),
            s.file_offset
        )
        .unwrap();
    }
    tables.push_str("};\n\nstatic const IosuProcess processes[] = {\n");
    let launches: Vec<&Launch> = image
        .launches
        .iter()
        .filter(|l| pids.contains(&l.pid))
        .collect();
    for l in &launches {
        writeln!(
            tables,
            "    {{{}, \"{}\", {:#x}, {}, {:#x}, {:#x}}},",
            l.pid, PROCESS_NAMES[l.pid as usize], l.entry, l.priority, l.stack_size, l.stack_bottom
        )
        .unwrap();
    }
    tables.push_str("};\n\nstatic const IosuFunc funcs[] = {\n");
    for &entry in &program.entries {
        writeln!(tables, "    {{{entry:#x}, {}}},", function_name(entry)).unwrap();
    }
    writeln!(
        tables,
        "}};\n\n#ifdef IOSU_BUILD_ID\nIOSU_EXPORT const char iosu_build_id[] = IOSU_BUILD_ID;\n#endif\n\
         IOSU_EXPORT const IosuBundle iosu_bundle = {{\n    IOSU_ABI_VERSION, \"{}\", processes, {}, segments, {}, funcs, {},\n}};",
        image.fw_sha256,
        launches.len(),
        segments.len(),
        program.entries.len()
    )
    .unwrap();
    output.write("iosu_tables.c", tables.as_bytes())?;
    let runtime = output.runtime(runtime)?;
    output.makefile(&format!("RUNTIME := {runtime}\n"), "iosu")?;
    Ok(stats)
}

/// Every instruction the analysis reached: address (bit 0 for Thumb), length and mnemonic, for a
/// check against a disassembler.
pub fn listing(image: &Image, pids: &BTreeSet<u32>) -> String {
    let program = Program::analyze(image, pids);
    let mut seen = BTreeMap::new();
    for f in &program.functions {
        for (&addr, insn) in &f.lines {
            seen.insert(addr | thumb_bit(f.entry), (insn.len, insn.mnemonic));
        }
    }
    let mut out = String::new();
    for (key, (len, mnemonic)) in seen {
        writeln!(out, "{key:08x} {len} {mnemonic}").unwrap();
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;

    #[test]
    fn names_what_a_wrong_firmware_file_is() {
        let elf = {
            let mut elf = vec![0; 0x20];
            elf[..6].copy_from_slice(b"\x7fELF\x01\x02");
            elf[0x13] = 40;
            elf
        };
        let file = |magic: &[u8], at: usize| {
            let mut file = vec![0; 0x900];
            file[..magic.len()].copy_from_slice(magic);
            file[at..at + elf.len()].copy_from_slice(&elf);
            file
        };
        let header = b"\xEF\xA2\x82\xD9";
        let reason = |file: &[u8]| Image::parse(file).err().unwrap_or_default();
        assert!(reason(&file(header, 0x700)).contains("encrypted"));
        assert!(reason(&file(header, ELF_OFFSET + 0x200)).contains("header"));
        assert!(reason(&file(b"", 0)).contains("not a decrypted fw.img body"));
        assert_eq!(reason(&file(b"", ELF_OFFSET)), "");
    }

    #[test]
    fn launch_records_follow_their_pid() {
        let mut note = vec![0u8; 12];
        for (key, value) in [
            (0x0Bu32, 10u32),
            (0x09, 0xE500_D720),
            (0x7D, 70),
            (0x7E, 0x4000),
            (0x7F, 0xE506_A900),
            (0x80, 0),
        ] {
            note.extend(key.to_be_bytes());
            note.extend(value.to_be_bytes());
        }
        let records = launch_records(&note);
        assert_eq!(records.len(), 1);
        let l = records[0];
        assert_eq!(
            (l.pid, l.entry, l.priority, l.stack_size, l.stack_bottom),
            (10, 0xE500_D720, 70, 0x4000, 0xE506_A900)
        );
    }

    fn image(code: &[u32], thumb: &[u16]) -> Image {
        let mut data: Vec<u8> = code.iter().flat_map(|w| w.to_be_bytes()).collect();
        data.extend(thumb.iter().flat_map(|h| h.to_be_bytes()));
        Image {
            fw_sha256: String::new(),
            segments: vec![Segment {
                vaddr: 0x1000,
                memsz: data.len() as u32,
                flags: 0xA0_0005,
                file_offset: 0,
                data,
            }],
            launches: vec![Launch {
                pid: 10,
                entry: 0x1000,
                priority: 70,
                stack_size: 0x1000,
                stack_bottom: 0x8000,
            }],
        }
    }

    #[test]
    fn repeated_data_pointers_keep_launch_entries_and_both_instruction_modes() {
        // A conditional first instruction is valid at launch but not as a guessed entry.
        let mut img = image(&[0x01A0_0000, 0xE12F_FF1E, 0xE12F_FF1E], &[0x3001, 0x4770]);
        let data = [0x1000u32, 0x1008, 0x100d, 0x1002, 0x2000]
            .into_iter()
            .flat_map(u32::to_be_bytes)
            .collect::<Vec<_>>()
            .repeat(64);
        img.segments.push(Segment {
            vaddr: 0x2000,
            memsz: data.len() as u32,
            flags: 0xA0_0006,
            file_offset: 0,
            data,
        });
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(program.entries, BTreeSet::from([0x1000, 0x1008, 0x100d]));
        for f in &program.functions {
            let first = &f.lines[&(f.entry & !1)];
            assert!(Rc::ptr_eq(first, &program.decode(f.entry).unwrap()));
        }
    }

    #[test]
    fn calls_and_veneers_start_functions() {
        // 0x1000: blx 0x100C (Thumb); bx lr; nop. 0x100C: Thumb `bl 0x1014`; bx lr.
        // 0x1012: pad. 0x1014: veneer `bx pc; nop` into ARM at 0x1018: syscall stub.
        let img = image(
            &[0xFA00_0001, 0xE12F_FF1E, 0xE1A0_0000],
            &[
                0xF000, 0xF802, 0x4770, 0x46C0, 0x4778, 0x46C0, 0xE7F0, 0x33F0, 0xE12F, 0xFF1E,
            ],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(
            program.entries,
            BTreeSet::from([0x1000, 0x100D, 0x1015, 0x1018])
        );
    }

    #[test]
    fn a_smaller_process_selection_links_only_its_own_chunks_and_cleans_only_its_files() {
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("iosu")).unwrap();
        let dir = &scratch.path;
        let firmware = dir.join("firmware.bin");
        let sentinels = [
            "firmware.bin",
            "notes.c",
            "other.o",
            "local.S",
            "code_local.c",
            "sec_keep",
        ];
        for file in sentinels {
            fs::write(dir.join(file), "keep").unwrap();
        }
        let runtime = Path::new(concat!(env!("CARGO_MANIFEST_DIR"), "/runtime"));
        let mut code = vec![0xE1A0_0000; 50000];
        code.push(0xE12F_FF1E);
        let mut img = image(&code, &[]);
        img.segments.push(Segment {
            vaddr: 0x80000,
            memsz: 4,
            flags: 0x100005,
            file_offset: 0,
            data: 0xE12F_FF1Eu32.to_be_bytes().into(),
        });
        img.launches.push(Launch {
            pid: 1,
            entry: 0x80000,
            ..Launch::default()
        });
        let generate = |pids: BTreeSet<u32>| {
            let output = Output::new(dir, std::slice::from_ref(&firmware)).unwrap();
            write(&img, &pids, output, runtime).unwrap();
        };
        generate(BTreeSet::from([1, 10]));
        assert!(dir.join("code_001.c").exists());
        generate(BTreeSet::from([1]));
        let makefile = fs::read_to_string(dir.join("Makefile")).unwrap();
        assert!(makefile.contains("CODE := code_000.c\n"), "{makefile}");
        crate::run_make(dir, "all").unwrap();
        crate::run_make(dir, "clean-intermediates").unwrap();
        assert!(dir.join("iosu.so").exists());
        assert!(!dir.join("code_000.o").exists());
        for file in sentinels {
            assert_eq!(fs::read_to_string(dir.join(file)).unwrap(), "keep");
        }
        let mut output = Output::new(dir, &[firmware]).unwrap();
        assert!(output.write("firmware.bin", b"oops").is_err());
    }

    #[test]
    fn add_pc_tables_become_switches() {
        // cmp r0, #1; addls pc, pc, r0, lsl #2; b default; b case0; b case1; case0/1/default: bx lr
        let img = image(
            &[
                0xE350_0001,
                0x908F_F100,
                0xEA00_0001,
                0xEA00_0000,
                0xEAFF_FFFF,
                0xE12F_FF1E,
            ],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        let f = &program.functions[0];
        assert_eq!(f.switches[&0x1004], vec![0x100C, 0x1010]);
        let mut emitter = Emitter {
            program: &program,
            bad_branches: 0,
        };
        let mut out = String::new();
        emitter.function(f, &mut out);
        assert!(out.contains("switch (t & ~3u) { case 0x100cu: goto L_0000100C; case 0x1010u: goto L_00001010; default:"), "{out}");
        assert_eq!(emitter.bad_branches, 0);
    }

    #[test]
    fn an_unrelated_zero_compare_does_not_bound_a_switch() {
        // cmp r0, #2; bhi default; cmp r0, #0; moveq r1, #9; add pc, pc, r0, lsl #2; four branches
        let img = image(
            &[
                0xE350_0002,
                0x8A00_0003,
                0xE350_0000,
                0x03A0_1009,
                0xE08F_F100,
                0xEA00_0003,
                0xEA00_0000,
                0xEA00_0000,
                0xEA00_0000,
            ],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(
            program.arm_switch(0x1010),
            Some(vec![0x1018, 0x101C, 0x1020])
        );

        // Unrelated movhi after cmp r0, #0 is not a branch or dispatch, so it must not bound the switch.
        let img = image(
            &[
                0xE350_0002,
                0x8A00_0003,
                0xE350_0000,
                0x83A0_1009,
                0xE08F_F100,
                0xEA00_0003,
                0xEA00_0000,
                0xEA00_0000,
                0xEA00_0000,
            ],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(
            program.arm_switch(0x1010),
            Some(vec![0x1018, 0x101C, 0x1020])
        );

        // Intervening flag-preserving nop between cmp and bhi.
        let img = image(
            &[
                0xE350_0002,
                0xE1A0_0000,
                0x8A00_0003,
                0xE08F_F100,
                0xEA00_0003,
                0xEA00_0000,
                0xEA00_0000,
                0xEA00_0000,
            ],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(
            program.arm_switch(0x100C),
            Some(vec![0x1014, 0x1018, 0x101C])
        );

        // Exclusive ARM bounds: cmp r0, #3; bhs default (3 cases) and cmp r0, #3; addlo pc, pc, r0, lsl #2.
        let img = image(
            &[
                0xE350_0003,
                0x2A00_0003,
                0xE08F_F100,
                0xEA00_0003,
                0xEA00_0000,
                0xEA00_0000,
                0xEA00_0000,
            ],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(
            program.arm_switch(0x1008),
            Some(vec![0x1010, 0x1014, 0x1018])
        );

        let img = image(
            &[
                0xE350_0003,
                0x308F_F100,
                0xEA00_0003,
                0xEA00_0000,
                0xEA00_0000,
                0xEA00_0000,
            ],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(
            program.arm_switch(0x1004),
            Some(vec![0x100C, 0x1010, 0x1014])
        );

        // Thumb: cmp r0, #2; bhi; cmp r0, #0; beq; lsl r1, r0, #2; ldr r2, =table; ldr r3, [r1, r2]; mov pc, r3
        let img = image(
            &[],
            &[
                0x2802, 0xD805, 0x2800, 0xD000, 0x0081, 0x4A01, 0x588B, 0x469F, 0x0000, 0x1014,
                0x0000, 0x1020, 0x0000, 0x1022, 0x0000, 0x1024,
            ],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(
            program.thumb_switch(0x100E),
            Some(vec![0x1021, 0x1023, 0x1025])
        );

        // An ldrh, which keeps the flags, between cmp and bhi.
        let img = image(
            &[
                0xE350_0002,
                0xE1D1_20B0, // ldrh r2, [r1]
                0x8A00_0003,
                0xE08F_F100,
                0xEA00_0003,
                0xEA00_0000,
                0xEA00_0000,
                0xEA00_0000,
            ],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(
            program.arm_switch(0x100C),
            Some(vec![0x1014, 0x1018, 0x101C])
        );

        // Thumb exclusive bound with intervening flag-preserving add r4, sp, #0: cmp r0, #3; add r4, sp, #0; bhs default
        let img = image(
            &[],
            &[
                0x2803, 0xAC00, 0xD204, 0x0081, 0x4A01, 0x588B, 0x469F, 0x0000, 0x0000, 0x1014,
                0x0000, 0x1020, 0x0000, 0x1022, 0x0000, 0x1024,
            ],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(
            program.thumb_switch(0x100C),
            Some(vec![0x1021, 0x1023, 0x1025])
        );
    }

    #[test]
    fn only_unconditional_literal_loads_name_branch_targets() {
        // ldr{ne} r1, [pc, #4]; bx r1; nop; .word 0x2000
        for (load, target) in [(0xE59F_1004, Some(0x2000)), (0x159F_1004, None)] {
            let img = image(&[load, 0xE12F_FF11, 0xE1A0_0000, 0x2000], &[]);
            let program = Program::analyze(&img, &BTreeSet::from([10]));
            assert_eq!(
                program.functions[0].lines[&0x1004].literal, target,
                "load {load:08X}"
            );
        }
    }

    #[test]
    fn a_join_uses_the_live_branch_register_on_both_paths() {
        // bne skip, then either ldr r1, =0x2000 or mov r1, lr. skip: bx r1.
        for (definition, expected) in [(0xE59F_1000, 0x2000), (0xE1A0_100E, 0x3000)] {
            let img = image(&[0x1A00_0000, definition, 0xE12F_FF11, 0x2000], &[]);
            let program = Program::analyze(&img, &BTreeSet::from([10]));
            let f = &program.functions[0];
            assert_eq!(f.lines[&0x1008].literal, None);
            assert!(matches!(f.lines[&0x1008].flow, Flow::Indirect { .. }));
            let mut emitter = Emitter {
                program: &program,
                bad_branches: 0,
            };
            let mut out = String::new();
            emitter.function(f, &mut out);
            crate::tests::run_c(&format!(
                r#"
#include "arm.h"
void arm_call(ARMContext *c, uint32_t target) {{ c->r[0] = target; }}
{out}
int main(void) {{
    ARMContext c = {{0}};
    c.r[1] = 0x4000;
    c.r[14] = 0x3000;
    a_00001000(&c);
    if (c.r[0] != 0x4000) return 1;
    c.z = 1;
    c.r[0] = 0;
    a_00001000(&c);
    return (c.r[0] | c.r[15]) != {expected};
}}
"#
            ));
        }
    }

    #[test]
    fn a_new_entry_splits_shared_code_and_fallthrough_transfers_to_it() {
        // The first entry branches into the second one's tail, then a call discovers that entry.
        let mut img = image(
            &[
                0xEA00_0002,
                0xEB00_0001,
                0xE1A0_0000,
                0xE1A0_0000,
                0xE12F_FF1E,
            ],
            &[],
        );
        img.launches.push(Launch {
            pid: 10,
            entry: 0x1004,
            ..Launch::default()
        });
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(program.entries, BTreeSet::from([0x1000, 0x1004, 0x1010]));
        assert_eq!(
            program
                .functions
                .iter()
                .map(|f| f.lines.len())
                .sum::<usize>(),
            5
        );
        let mut emitter = Emitter {
            program: &program,
            bad_branches: 0,
        };
        let mut out = String::new();
        emitter.function(&program.functions[1], &mut out);
        assert!(
            out.contains("musttail)) return a_00001010_body(c, return_address);"),
            "{out}"
        );
        assert_eq!(emitter.bad_branches, 0);
    }

    #[test]
    fn functions_share_decoded_instructions_and_a_split_starts_from_the_original() {
        // mov r4, lr; bx r4 folds into a return until the call after it makes bx r4 an entry.
        let mut img = image(&[0xE1A0_400E, 0xE12F_FF14, 0xEBFF_FFFD, 0xE12F_FF1E], &[]);
        img.launches.push(Launch {
            pid: 10,
            entry: 0x1008,
            ..Launch::default()
        });
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(program.entries, BTreeSet::from([0x1000, 0x1004, 0x1008]));
        for f in &program.functions {
            for (&addr, insn) in &f.lines {
                assert!(
                    Rc::ptr_eq(insn, &program.decode(addr).unwrap()),
                    "{addr:#x}"
                );
            }
        }
        let split = &program.functions[1].lines[&0x1004];
        assert_eq!(split.flow, Flow::Indirect { interworks: true });
    }

    #[test]
    fn a_saved_return_survives_a_call_and_a_split_and_tail_loops_use_constant_stack() {
        // mov r4, lr; bl child; bx r4; child: bx lr. Then a two-entry countdown loop.
        let mut img = image(
            &[
                0xE1A0_400E,
                0xEB00_0000,
                0xE12F_FF14,
                0xE12F_FF1E,
                0xE250_0001,
                0x1AFF_FFFD,
                0xE12F_FF1E,
            ],
            &[],
        );
        for entry in [0x1008, 0x1010, 0x1014] {
            img.launches.push(Launch {
                pid: 10,
                entry,
                ..Launch::default()
            });
        }
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        let mut out = emit_all(&program, "#include <stdlib.h>\n#include <unistd.h>\n");
        out.push_str(
            r#"
void arm_call(ARMContext *c, uint32_t target) { abort(); }
int main(void) {
    ARMContext c = {0};
    c.r[14] = 0x3000;
    a_00001000(&c);
    if (c.r[15] != 0x3000 || c.r[14] != 0x1008) return 1;
    alarm(3);
    c.r[0] = 2000000;
    a_00001010(&c);
    return c.r[0] != 0;
}
"#,
        );
        crate::tests::run_c(&out);
    }

    /// Every function of the program as C, after the includes.
    fn emit_all(program: &Program, includes: &str) -> String {
        let mut emitter = Emitter {
            program,
            bad_branches: 0,
        };
        let mut out = format!("#include \"arm.h\"\n{includes}");
        for &entry in &program.entries {
            let name = function_name(entry);
            writeln!(
                out,
                "void {name}(ARMContext *); void {name}_body(ARMContext *, uint32_t);"
            )
            .unwrap();
        }
        for f in &program.functions {
            emitter.function(f, &mut out);
        }
        out
    }

    // push {lr}; <define r3>; mov lr, pc; bx r3; add r0, r0, #1; pop {pc}. callee: mov r0, #41; bx lr.
    fn linked_bx(define: &[u32]) -> Image {
        let mut code = vec![0xE92D_4000];
        code.extend(define);
        code.extend([
            0xE1A0_E00F,
            0xE12F_FF13,
            0xE280_0001,
            0xE8BD_8000,
            0x1000 + 4 * (define.len() as u32 + 6),
            0xE3A0_0029,
            0xE12F_FF1E,
        ]);
        image(&code, &[])
    }

    #[test]
    fn a_linked_bx_stays_a_call_when_its_register_was_popped_or_copied_from_lr() {
        // ldr r3, =callee; push {r3}; pop {r3}, then mov r3, lr.
        for define in [&[0xE59F_3014, 0xE92D_0008, 0xE8BD_0008][..], &[0xE1A0_300E]] {
            let img = linked_bx(define);
            let program = Program::analyze(&img, &BTreeSet::from([10]));
            let f = &program.functions[0];
            let bx = 0x1000 + 4 * (define.len() as u32 + 2);
            assert!(
                matches!(f.lines[&bx].flow, Flow::Indirect { .. }),
                "{define:08X?}"
            );
            assert!(f.linked.contains(&bx), "{define:08X?}");
        }
    }

    #[test]
    fn a_linked_bx_to_a_popped_literal_calls_and_resumes() {
        let img = linked_bx(&[0xE59F_3014, 0xE92D_0008, 0xE8BD_0008]);
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert!(program.entries.contains(&0x1024));
        let mut out = emit_all(&program, "#include <sys/mman.h>\n");
        out.push_str(
            r#"
void arm_call(ARMContext *c, uint32_t target) { if (target != 0x1024u) __builtin_trap(); a_00001024(c); }
int main(void) {
    if (mmap((void *)IOS_MEM_BASE, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED) return 9;
    ARMContext c = {0};
    c.r[13] = 0x8000;
    c.r[14] = 0x3000;
    a_00001000(&c);
    return c.r[0] != 42 || c.r[15] != 0x3000 || c.r[13] != 0x8000;
}
"#,
        );
        crate::tests::run_c(&out);
    }

    #[test]
    fn a_join_discovers_conditional_literal_targets_without_folding_the_jump() {
        let img = image(
            &[
                0x1A00_0000,
                0xE59F_1000,
                0xE12F_FF11,
                0x1010,
                0x13A0_0001,
                0xE12F_FF1E,
            ],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert!(program.entries.contains(&0x1010));
        assert_eq!(program.functions[0].lines[&0x1008].literal, None);
    }
}
