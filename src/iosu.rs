//! IOSU processes recompiled from the retail `fw.img` body (rpxrecomp iosu).
//!
//! The body holds an ARM ELF at 0x604: one program header per segment, the owning process in
//! bits 20 and up of the segment flags, and a note (type 6) with each process's launch record.
//! Functions are found from the launch entries, calls, interworking veneers, jump tables and code
//! addresses in data and literal pools, and lowered to LLVM IR over `ARMContext` (runtime/arm.h).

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
            for (&at, prev) in f.lines.range(..addr).rev().take(4) {
                if cursor == entry & !1
                    || f.labels.contains(&cursor)
                    || at + prev.len != cursor
                    || prev.flow != Flow::Next
                    || prev.cond.is_some()
                {
                    break;
                }
                if prev.popped >> r & 1 != 0 || prev.ops.saves_lr(r) {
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
                if prev.ops.writes(r) {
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
    references: BTreeSet<u32>,
}

impl<'a> Emitter<'a> {
    fn new(program: &'a Program<'a>) -> Self {
        Self {
            program,
            bad_branches: 0,
            references: BTreeSet::new(),
        }
    }
    fn bad(&mut self, addr: u32, target: u32) -> String {
        self.bad_branches += 1;
        format!("  call void @arm_bad_branch(ptr %c, i32 {addr}, i32 {target})\n  unreachable")
    }
    fn transfer(&mut self, f: &Function, addr: u32, target: u32) -> String {
        if thumb_bit(target) == thumb_bit(f.entry)
            && f.labels.contains(&(target & !1))
            && (target == f.entry || !self.program.entries.contains(&target))
        {
            format!("  br label %L{:08X}", target & !1)
        } else if self.program.entries.contains(&target) {
            self.references.insert(target);
            format!(
                "  musttail call void @{}_body(ptr %c, i32 %return_address)\n  ret void",
                function_name(target)
            )
        } else {
            self.bad(addr, target)
        }
    }

    // A linked jump must have the expected LR on entry as well as the
    // expected PC on return. A mismatched return unwinds through the caller.
    fn call(out: &mut String, addr: u32, ret: u32, callee: &str, linked: bool) {
        if linked {
            writeln!(out,"  %link{addr} = load i32, ptr %lr\n  %linked{addr} = icmp eq i32 %link{addr}, {ret}").unwrap();
        } else {
            writeln!(out, "  store i32 {ret}, ptr %lr").unwrap();
        }
        writeln!(out,"  call void {callee}\n  %returned{addr} = load i32, ptr %pc\n  %match{addr} = icmp eq i32 %returned{addr}, {ret}").unwrap();
        let ok = if linked {
            writeln!(out, "  %resume{addr} = and i1 %match{addr}, %linked{addr}").unwrap();
            "resume"
        } else {
            "match"
        };
        writeln!(out, "  br i1 %{ok}{addr}, label %next{addr}, label %exit").unwrap();
    }

    fn function(&mut self, f: &Function, out: &mut String) {
        let mode = thumb_bit(f.entry);
        let name = function_name(f.entry);
        writeln!(
            out,
            "define hidden void @{name}(ptr noalias %c) {{
  %lr = getelementptr i32, ptr %c, i32 14
  %saved = load i32, ptr %lr
  tail call void @{name}_body(ptr %c, i32 %saved)
  ret void
}}
define hidden void @{name}_body(ptr noalias %c, i32 %return_address) {{
  %lr = getelementptr i32, ptr %c, i32 14
  %pc = getelementptr i32, ptr %c, i32 15"
        )
        .unwrap();
        if f.lines.is_empty() {
            out.push_str("  ret void\n}\n");
            return;
        }
        writeln!(out, "  br label %L{:08X}", f.entry & !1).unwrap();
        let mut next = 0;
        for (&addr, insn) in &f.lines {
            writeln!(out, "L{addr:08X}:").unwrap();
            if let Some(cond) = insn.cond {
                let mut guard = arm::Ops::default();
                let test = guard.condition(cond);
                let test = guard.append(out, &mut next, Some(test)).unwrap();
                writeln!(
                    out,
                    "  br i1 {test}, label %run{addr}, label %next{addr}\nrun{addr}:"
                )
                .unwrap();
            }
            let target = insn.ops.append(out, &mut next, insn.target);
            let ret = (addr + insn.len) | mode;
            let mut resumes = false;
            match insn.flow {
                Flow::Next if !insn.ops.traps() => {
                    writeln!(out, "  br label %next{addr}").unwrap();
                    resumes = true;
                }
                Flow::Next | Flow::Stop => {}
                Flow::Jump(t) | Flow::CondJump(t) => {
                    writeln!(out, "{}", self.transfer(f, addr, t)).unwrap()
                }
                Flow::Call(t) | Flow::CondCall(t) => {
                    if self.program.entries.contains(&t) {
                        self.references.insert(t);
                        Self::call(
                            out,
                            addr,
                            ret,
                            &format!("@{}(ptr %c)", function_name(t)),
                            false,
                        );
                        resumes = true;
                    } else {
                        writeln!(out, "{}", self.bad(addr, t)).unwrap();
                    }
                }
                Flow::Return | Flow::CondReturn => {
                    writeln!(out, "  store i32 {}, ptr %pc\n  ret void", target.unwrap()).unwrap()
                }
                Flow::IndirectCall | Flow::CondIndirectCall => {
                    Self::call(
                        out,
                        addr,
                        ret,
                        &format!("@arm_call(ptr %c, i32 {})", target.unwrap()),
                        false,
                    );
                    resumes = true;
                }
                Flow::Indirect { interworks } | Flow::CondIndirect { interworks } => {
                    let raw = target.unwrap();
                    let t = if interworks {
                        raw.to_string()
                    } else {
                        let (op, mask) = if mode != 0 { ("or", 1) } else { ("and", -4) };
                        writeln!(out, "  %dest{addr} = {op} i32 {raw}, {mask}").unwrap();
                        format!("%dest{addr}")
                    };
                    if let Some(cases) = f.switches.get(&addr) {
                        let cases = cases.iter().copied().collect::<BTreeSet<_>>();
                        writeln!(out, "  switch i32 {t}, label %bad{addr} [").unwrap();
                        for case in &cases {
                            writeln!(out, "    i32 {case}, label %case{addr}_{case}").unwrap();
                        }
                        writeln!(out,"  ]\nbad{addr}:\n  call void @arm_bad_branch(ptr %c, i32 {addr}, i32 {raw})\n  unreachable").unwrap();
                        for case in cases {
                            writeln!(out, "case{addr}_{case}:\n{}", self.transfer(f, addr, case))
                                .unwrap();
                        }
                    } else if f.linked.contains(&addr) {
                        Self::call(out, addr, ret, &format!("@arm_call(ptr %c, i32 {t})"), true);
                        resumes = true;
                    } else if let Some(dest) = insn.literal {
                        writeln!(out, "{}", self.transfer(f, addr, dest)).unwrap();
                    } else {
                        if insn.branch_reg.is_some() {
                            writeln!(
                                out,
                                "  %current{addr} = load i32, ptr %lr
  %saved{addr} = icmp eq i32 {raw}, %return_address
  %same{addr} = icmp eq i32 {raw}, %current{addr}
  %return{addr} = or i1 %saved{addr}, %same{addr}
  br i1 %return{addr}, label %ret{addr}, label %call{addr}
ret{addr}:
  store i32 {raw}, ptr %pc
  ret void
call{addr}:"
                            )
                            .unwrap();
                        }
                        writeln!(out, "  call void @arm_call(ptr %c, i32 {t})\n  ret void")
                            .unwrap();
                    }
                }
            }
            if resumes || insn.cond.is_some() {
                writeln!(out, "next{addr}:").unwrap();
                if f.lines.contains_key(&(ret & !1)) {
                    writeln!(out, "  br label %L{:08X}", ret & !1).unwrap();
                } else if self.program.entries.contains(&ret) {
                    writeln!(out, "{}", self.transfer(f, addr, ret)).unwrap();
                } else {
                    out.push_str("  ret void\n");
                }
            }
        }
        out.push_str("exit:\n  ret void\n}\n");
    }
    fn finish_chunk(&mut self, chunk: &mut String, defined: &BTreeSet<u32>) {
        for &entry in self.references.difference(defined) {
            let name = function_name(entry);
            writeln!(
                chunk,
                "declare hidden void @{name}(ptr)\ndeclare hidden void @{name}_body(ptr, i32)"
            )
            .unwrap();
        }
        self.references.clear();
    }
}

pub struct Stats {
    pub functions: usize,
    pub instructions: usize,
    pub switches: usize,
    pub bad_branches: usize,
    pub unsupported: usize,
}

/// Writes code_*.ll, a Makefile and iosu_tables.ll,
/// which has the file offsets of the processes' segments and of CRYPTO's read-only data in fw.img.
pub fn write(
    image: &Image,
    pids: &BTreeSet<u32>,
    mut output: Output<'_>,
    runtime: &Path,
) -> std::io::Result<Stats> {
    output.check("iosu.so")?;
    output.check("iosu.dll")?;
    let program = Program::analyze(image, pids);
    let mut emitter = Emitter::new(&program);
    let mut files = Vec::new();
    let mut defined = BTreeSet::new();
    let mut chunk = String::from(arm::HEADER);
    let mut stats = Stats {
        functions: program.functions.len(),
        instructions: 0,
        switches: 0,
        bad_branches: 0,
        unsupported: 0,
    };
    for (index, f) in program.functions.iter().enumerate() {
        stats.instructions += f.lines.len();
        stats.switches += f.switches.len();
        stats.unsupported += f
            .lines
            .values()
            .filter(|i| i.mnemonic == "unsupported")
            .count();
        emitter.function(f, &mut chunk);
        defined.insert(f.entry);
        if chunk.len() >= CHUNK_BYTES || index + 1 == program.functions.len() {
            emitter.finish_chunk(&mut chunk, &defined);
            let stem = format!("code_{:03}", files.len());
            output.check(&format!("{stem}.o"))?;
            let file = format!("{stem}.ll");
            output.write(&file, chunk.as_bytes())?;
            files.push(file);
            defined.clear();
            chunk.clear();
            chunk.push_str(arm::HEADER);
        }
    }
    stats.bad_branches = emitter.bad_branches;
    let mut tables = String::from(
        "%Segment = type { i32, i32, i32, i32, i32 }
%Process = type { i32, ptr, i32, i32, i32, i32 }
%Func = type { i32, ptr }
%Bundle = type { i32, ptr, ptr, i32, ptr, i32, ptr, i32 }
",
    );
    // CRYPTO's read-only data accompanies the selected processes for /dev/crypto.
    let crypto = image.pid_of("CRYPTO");
    let segments = image
        .segments
        .iter()
        .filter(|s| pids.contains(&s.pid()) || Some(s.pid()) == crypto && s.flags & 7 == 4);
    let segments = segments
        .map(|s| {
            format!(
                "%Segment {{ i32 {}, i32 {}, i32 {}, i32 {}, i32 {} }}",
                s.vaddr,
                s.memsz,
                s.flags,
                s.data.len(),
                s.file_offset
            )
        })
        .collect::<Vec<_>>();
    let mut processes = Vec::new();
    for l in image.launches.iter().filter(|l| pids.contains(&l.pid)) {
        let name = PROCESS_NAMES[l.pid as usize];
        let index = processes.len();
        writeln!(
            tables,
            "@name{index} = private constant [{} x i8] c\"{name}\\00\"",
            name.len() + 1
        )
        .unwrap();
        processes.push(format!(
            "%Process {{ i32 {}, ptr @name{}, i32 {}, i32 {}, i32 {}, i32 {} }}",
            l.pid, index, l.entry, l.priority, l.stack_size, l.stack_bottom
        ));
    }
    let mut funcs = Vec::new();
    for &entry in &program.entries {
        let name = function_name(entry);
        writeln!(tables, "declare hidden void @{name}(ptr)").unwrap();
        funcs.push(format!("%Func {{ i32 {entry}, ptr @{name} }}"));
    }
    for (name, ty, rows) in [
        ("segments", "Segment", &segments),
        ("processes", "Process", &processes),
        ("funcs", "Func", &funcs),
    ] {
        writeln!(
            tables,
            "@{name} = private constant [{} x %{ty}] [{}]",
            rows.len(),
            rows.join(",\n")
        )
        .unwrap();
    }
    let version = include_str!("../runtime/iosu_abi.h")
        .split_once("#define IOSU_ABI_VERSION ")
        .unwrap()
        .1
        .split_whitespace()
        .next()
        .unwrap();
    let build_id = format!("{:_<64}", "IOSU_BUILD_ID");
    writeln!(tables,"@fw = private constant [{} x i8] c\"{}\\00\"
@iosu_build_id = constant [65 x i8] c\"{build_id}\\00\"
@iosu_bundle = constant %Bundle {{ i32 {version}, ptr @fw, ptr @processes, i32 {}, ptr @segments, i32 {}, ptr @funcs, i32 {} }}",image.fw_sha256.len()+1,image.fw_sha256,processes.len(),segments.len(),funcs.len()).unwrap();
    output.write("iosu_tables.ll", tables.as_bytes())?;
    let runtime = output.runtime(runtime)?;
    output.makefile(
        &format!("RUNTIME := {runtime}\nLLVM_CODE := {}\n", files.join(" ")),
        "iosu",
    )?;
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
        assert!(dir.join("code_001.ll").exists());
        generate(BTreeSet::from([1]));
        let makefile = fs::read_to_string(dir.join("Makefile")).unwrap();
        assert!(
            makefile.contains("LLVM_CODE := code_000.ll\n"),
            "{makefile}"
        );
        crate::run_make(dir, "all").unwrap();
        crate::run_make(dir, "clean-intermediates").unwrap();
        assert!(dir.join("iosu.so").exists());
        for name in [
            "code_000.o",
            "code_000.ll",
            "iosu_tables.ll",
            "iosu_tables.o",
            "Makefile",
        ] {
            assert!(!dir.join(name).exists(), "{name}");
        }
        for file in sentinels {
            assert_eq!(fs::read_to_string(dir.join(file)).unwrap(), "keep");
        }
        let mut output = Output::new(dir, &[firmware]).unwrap();
        assert!(output.write("firmware.bin", b"oops").is_err());
    }

    #[test]
    fn add_pc_tables_become_switches() {
        // CMP and ADDLS select one of two branches. Default and cases write distinct values.
        let img = image(
            &[
                0xE350_0001,
                0x908F_F100,
                0xEA00_0001,
                0xEA00_0002,
                0xEA00_0003,
                0xE3A0_1009,
                0xE12F_FF1E,
                0xE3A0_100A,
                0xE12F_FF1E,
                0xE3A0_100B,
                0xE12F_FF1E,
            ],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        let f = &program.functions[0];
        assert_eq!(f.switches[&0x1004], vec![0x100C, 0x1010]);
        let mut emitter = Emitter::new(&program);
        let mut out = String::new();
        emitter.function(f, &mut out);
        assert!(
            out.contains("switch i32")
                && out.contains("i32 4108, label %case")
                && out.contains("i32 4112, label %case"),
            "{out}"
        );
        execute(
            &program,
            TRAP,
            &[
                (0x1000, &[(0, 0), (14, 5)], &[(15, 5), (1, 10)]),
                (0x1000, &[(0, 1), (14, 6)], &[(15, 6), (1, 11)]),
                (0x1000, &[(0, 2), (14, 7)], &[(15, 7), (1, 9)]),
            ],
        );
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
            execute(
                &program,
                "store i32 %t, ptr %c ret void",
                &[
                    (0x1000, &[(1, 0x4000), (14, 0x3000)], &[(0, 0x4000)]),
                    (
                        0x1000,
                        &[(1, 0x4000), (14, 0x3000), (17, 1)],
                        if expected == 0x3000 {
                            &[(15, 0x3000), (0, 0)]
                        } else {
                            &[(0, 0x2000), (15, 0)]
                        },
                    ),
                ],
            );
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
        let mut emitter = Emitter::new(&program);
        let mut out = String::new();
        emitter.function(&program.functions[1], &mut out);
        assert!(
            out.contains("musttail call void @a_00001010_body(ptr %c, i32 %return_address)"),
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
        execute(
            &program,
            TRAP,
            &[
                (0x1000, &[(14, 0x3000)], &[(15, 0x3000), (14, 0x1008)]),
                (0x1010, &[(0, 2_000_000)], &[(0, 0)]),
            ],
        );
    }

    // Link the translated functions with a separate IR test driver. Each case
    // starts with a zeroed ARMContext and checks architectural register values.
    type Case<'a> = (u32, &'a [(u32, u32)], &'a [(u32, u32)]);
    fn execute(program: &Program, indirect: &str, cases: &[Case<'_>]) {
        use std::process::Command;
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("iosu-ir")).unwrap();
        let dir = &scratch.path;
        let mut emitter = Emitter::new(program);
        let mut ir = String::from(arm::HEADER);
        for f in &program.functions {
            emitter.function(f, &mut ir);
        }
        fs::write(dir.join("code.ll"), ir).unwrap();
        let mut driver = format!(
            "declare ptr @mmap(ptr, i64, i32, i32, i32, i64)
declare i32 @alarm(i32)
declare void @llvm.trap()
define void @arm_bad_branch(ptr %c, i32 %addr, i32 %t) {{ call void @llvm.trap() unreachable }}
define void @arm_unsupported(ptr %c, i32 %addr, i32 %w) {{ call void @llvm.trap() unreachable }}
define void @arm_call(ptr %c, i32 %t) {{ {indirect} }}
"
        );
        for &entry in &program.entries {
            writeln!(driver, "declare void @{}(ptr)", function_name(entry)).unwrap();
        }
        driver.push_str("define i32 @main() {
  call i32 @alarm(i32 5)
  %mem = call ptr @mmap(ptr inttoptr (i64 34359738368 to ptr), i64 65536, i32 3, i32 1048610, i32 -1, i64 0)
  %mapped = icmp eq ptr %mem, inttoptr (i64 34359738368 to ptr)
  br i1 %mapped, label %start, label %fail
fail:
  ret i32 255
start:
  %c = alloca [24 x i32], align 8
");
        for r in 0..21 {
            writeln!(driver, "  %r{r} = getelementptr i32, ptr %c, i32 {r}").unwrap();
        }
        let mut check = 0;
        for &(entry, inputs, expected) in cases {
            driver.push_str("  store [24 x i32] zeroinitializer, ptr %c\n");
            for (r, v) in inputs {
                writeln!(driver, "  store i32 {v}, ptr %r{r}").unwrap();
            }
            writeln!(driver, "  call void @{}(ptr %c)", function_name(entry)).unwrap();
            for (r, v) in expected {
                check += 1;
                writeln!(
                    driver,
                    "  %v{check} = load i32, ptr %r{r}
  %ok{check} = icmp eq i32 %v{check}, {v}
  br i1 %ok{check}, label %pass{check}, label %err{check}
err{check}:
  ret i32 {check}
pass{check}:"
                )
                .unwrap();
            }
        }
        driver.push_str("  ret i32 0\n}\n");
        fs::write(dir.join("driver.ll"), driver).unwrap();
        let status = Command::new("clang")
            .current_dir(dir)
            .args([
                "-O1",
                "-Wno-override-module",
                "-x",
                "ir",
                "code.ll",
                "driver.ll",
                "-o",
                "test",
            ])
            .status()
            .unwrap();
        assert!(status.success());
        let status = Command::new(dir.join("test")).status().unwrap();
        assert!(status.success(), "IR check failed: {status}");
    }

    const TRAP: &str = "call void @llvm.trap() unreachable";

    #[test]
    fn register_shifts_use_the_low_byte_and_preserve_carry_at_zero() {
        // MOVS r0, r1, <shift> r2. Each column is (result, carry).
        let mut img = image(
            &[
                0xe1b00211, 0xe12fff1e, 0xe1b00231, 0xe12fff1e, 0xe1b00251, 0xe12fff1e, 0xe1b00271,
                0xe12fff1e,
            ],
            &[],
        );
        for entry in [0x1008, 0x1010, 0x1018] {
            img.launches.push(Launch {
                pid: 10,
                entry,
                ..Launch::default()
            });
        }
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        let x = 0x80000001;
        let rows = [
            (0, [(x, 1); 4]),
            (
                1,
                [(2, 1), (0x40000000, 1), (0xc0000000, 1), (0xc0000000, 1)],
            ),
            (31, [(0x80000000, 0), (1, 0), (u32::MAX, 0), (3, 0)]),
            (32, [(0, 1), (0, 1), (u32::MAX, 1), (x, 1)]),
            (33, [(0, 0), (0, 0), (u32::MAX, 1), (0xc0000000, 1)]),
            (255, [(0, 0), (0, 0), (u32::MAX, 1), (3, 0)]),
            (256, [(x, 1); 4]),
        ];
        let mut states = Vec::new();
        for (amount, results) in rows {
            for (k, (value, carry)) in results.into_iter().enumerate() {
                states.push((
                    0x1000 + 8 * k as u32,
                    [(1, x), (2, amount), (18, 1)],
                    [(0, value), (18, carry)],
                ));
            }
        }
        let cases = states
            .iter()
            .map(|(entry, input, expected)| (*entry, input.as_slice(), expected.as_slice()))
            .collect::<Vec<_>>();
        execute(&program, TRAP, &cases);
    }

    #[test]
    fn arithmetic_shifts_saturation_and_unaligned_memory() {
        // ADDS, MOVS with a register LSL, QADD, STR, LDRSB, LDRH, BX LR.
        let img = image(
            &[
                0xe0910002, 0xe1b03411, 0xe1025051, 0xe5865001, 0xe1d670d1, 0xe1d680b3, 0xe12fff1e,
            ],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        execute(
            &program,
            TRAP,
            &[
                (
                    0x1000,
                    &[(1, 0x7fffffff), (2, 1), (4, 32), (6, 0x2000)],
                    &[
                        (0, 0x80000000),
                        (3, 0),
                        (5, 0x7fffffff),
                        (7, 127),
                        (8, 65535),
                        (16, 0),
                        (17, 1),
                        (18, 1),
                        (19, 1),
                        (20, 1),
                    ],
                ),
                (
                    0x1000,
                    &[(1, 0x80000000), (2, 0xffffffff), (4, 33), (6, 0x2000)],
                    &[
                        (0, 0x7fffffff),
                        (3, 0),
                        (5, 0x80000000),
                        (7, 0xffffff80),
                        (8, 0),
                        (18, 0),
                        (19, 1),
                        (20, 1),
                    ],
                ),
            ],
        );
    }

    #[test]
    fn thumb_shift_carry_and_conditional_return() {
        // LSLS r0,r1,#1; ADCS r0,r2; BX LR.
        let mut img = image(&[], &[0x0048, 0x4150, 0x4770]);
        img.launches[0].entry = 0x1001;
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        execute(
            &program,
            TRAP,
            &[(
                0x1001,
                &[(1, 0x80000001), (2, 4), (14, 0x5001)],
                &[(0, 7), (15, 0x5001), (18, 0)],
            )],
        );
        let img = image(&[0x012fff1e, 0xe3a0002a, 0xe12fff1e], &[]);
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        execute(
            &program,
            TRAP,
            &[
                (0x1000, &[(17, 1), (14, 9)], &[(0, 0), (15, 9)]),
                (0x1000, &[], &[(0, 42)]),
            ],
        );
    }

    #[test]
    fn mismatched_return_skips_the_callers_continuation() {
        // The callee replaces LR, so the caller must not execute MOV r0,#42.
        let img = image(
            &[0xeb000001, 0xe3a0002a, 0xe12fff1e, 0xe3a0e080, 0xe12fff1e],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        execute(&program, TRAP, &[(0x1000, &[], &[(0, 0), (15, 128)])]);
    }

    #[test]
    fn false_predicates_skip_unsupported_instructions_and_bad_branches() {
        // EQ guards an unsupported coprocessor instruction and an out-of-image branch.
        let img = image(&[0x0e000000, 0x0a000100, 0xe3a0002a, 0xe12fff1e], &[]);
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert!(program.functions[0].lines[&0x1000].ops.traps());
        execute(&program, TRAP, &[(0x1000, &[(14, 8)], &[(0, 42), (15, 8)])]);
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
        execute(
            &program,
            " %ok = icmp eq i32 %t, 4132
            br i1 %ok, label %call, label %fail
            fail: call void @llvm.trap() unreachable
            call: call void @a_00001024(ptr %c) ret void",
            &[(
                0x1000,
                &[(13, 0x8000), (14, 0x3000)],
                &[(0, 42), (15, 0x3000), (13, 0x8000)],
            )],
        );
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
