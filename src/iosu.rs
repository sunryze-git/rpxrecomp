//! IOSU processes recompiled from the retail `fw.img` body (rpxrecomp iosu).
//!
//! The body holds an ARM ELF at 0x604: one program header per segment, the owning process in
//! bits 20 and up of the segment flags, and a note (type 6) with each process's launch record.
//! Functions are found from the launch entries, calls, interworking veneers, jump tables and code
//! addresses in data and literal pools, and written as C over `ARMContext` (runtime/arm.h).

use crate::arm::{self, Code, Flow, Insn};
use std::cell::RefCell;
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::fmt::Write as _;
use std::fs;
use std::path::{Path, PathBuf};

const ELF_OFFSET: usize = 0x604;
const CHUNK_BYTES: usize = 1 << 20;
/// Retail MCP's ES ticket check (Thumb entry at 0x05023D70). It checks real tickets in
/// `slc/rights` first; if none exist it returns -262152 (`0xfffbfff8`), which the wrapper hands
/// to `iosu_mcp_ticket_fallback` so NANDs without a ticket store still boot without a gdb hack.
const MCP_TICKET_CHECK: u32 = 0x0502_3D71;

pub const PROCESS_NAMES: [&str; 14] = [
    "KERNEL", "MCP", "BSP", "CRYPTO", "USB", "FS", "PAD", "NET", "ACP", "NSEC", "AUXIL", "NIM",
    "FPD", "TEST",
];

pub struct Segment {
    pub vaddr: u32,
    pub memsz: u32,
    pub flags: u32,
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
    pub segments: Vec<Segment>,
    pub launches: Vec<Launch>,
}

fn be32(data: &[u8], at: usize) -> Option<u32> {
    Some(u32::from_be_bytes(data.get(at..at + 4)?.try_into().ok()?))
}

fn be16(data: &[u8], at: usize) -> Option<u32> {
    Some(u16::from_be_bytes(data.get(at..at + 2)?.try_into().ok()?) as u32)
}

impl Image {
    pub fn parse(file: &[u8]) -> Result<Image, String> {
        let elf = file.get(ELF_OFFSET..).ok_or("too short for an fw.img body")?;
        if elf.get(..6) != Some(b"\x7fELF\x01\x02") || be16(elf, 0x12) != Some(40) {
            return Err("no big-endian ARM ELF at 0x604".into());
        }
        let bad = || "truncated ELF".to_string();
        let phoff = be32(elf, 0x1C).ok_or_else(bad)? as usize;
        let phentsize = be16(elf, 0x2A).ok_or_else(bad)? as usize;
        let phnum = be16(elf, 0x2C).ok_or_else(bad)? as usize;
        let mut image = Image { segments: Vec::new(), launches: Vec::new() };
        for n in 0..phnum {
            let at = phoff + n * phentsize;
            let field = |i: usize| be32(elf, at + 4 * i).ok_or_else(bad);
            let (kind, offset, vaddr, filesz, memsz, flags) =
                (field(0)?, field(1)? as usize, field(2)?, field(4)? as usize, field(5)?, field(6)?);
            let data = elf.get(offset..offset + filesz).ok_or_else(bad)?;
            match kind {
                1 => image.segments.push(Segment { vaddr, memsz, flags, data: data.to_vec() }),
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
        PROCESS_NAMES.iter().position(|n| n.eq_ignore_ascii_case(name)).map(|p| p as u32)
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
            (0x0B, _) => out.push(Launch { pid: value, ..Launch::default() }),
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
    pub lines: BTreeMap<u32, Insn>,
    pub labels: BTreeSet<u32>,
    /// Indirect jumps through a table: their case addresses, with mode bits.
    pub switches: HashMap<u32, Vec<u32>>,
    /// Indirect jumps right after `mov lr, pc`, which return to the next instruction.
    pub linked: BTreeSet<u32>,
}

pub struct Program<'a> {
    pub image: &'a Image,
    pids: BTreeSet<u32>,
    cache: RefCell<HashMap<u32, Option<Insn>>>,
    pub entries: BTreeSet<u32>,
    pub functions: Vec<Function>,
}

fn thumb_bit(key: u32) -> u32 {
    key & 1
}

pub fn function_name(key: u32) -> String {
    if key & 1 != 0 { format!("t_{:08X}", key & !1) } else { format!("a_{key:08X}") }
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
        let mut entries: BTreeSet<u32> =
            image.launches.iter().filter(|l| pids.contains(&l.pid)).map(|l| l.entry).collect();
        entries.extend(program.data_pointers());
        entries.retain(|&e| program.decode(e).is_some());
        loop {
            let (mut found, mut pointers) = (BTreeSet::new(), BTreeSet::new());
            let functions: Vec<Function> =
                entries.iter().map(|&e| program.trace(e, &entries, &mut found, &mut pointers)).collect();
            found.retain(|&e| program.decode(e).is_some());
            found.extend(pointers.into_iter().filter(|&e| program.plausible(e)));
            found.retain(|e| !entries.contains(e));
            if found.is_empty() {
                program.functions = functions;
                break;
            }
            entries.extend(found);
        }
        program.entries = entries;
        program
    }

    fn in_code(&self, addr: u32) -> bool {
        self.image
            .segment(addr, 2)
            .is_some_and(|s| s.is_code() && self.pids.contains(&s.pid()))
    }

    pub fn decode(&self, key: u32) -> Option<Insn> {
        if let Some(insn) = self.cache.borrow().get(&key) {
            return insn.clone();
        }
        let addr = key & !1;
        let insn = if !self.in_code(addr) {
            None
        } else if key & 1 != 0 {
            self.image.half(addr).map(|half| arm::thumb(half, self.image.half(addr + 2), addr, self.image))
        } else if addr & 3 == 0 {
            self.image.code_word(addr).map(|word| arm::arm(word, addr, self.image))
        } else {
            None
        };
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
                    if matches!(insn.flow, Flow::Return | Flow::Jump(_) | Flow::Indirect { .. }) {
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
    fn data_pointers(&self) -> BTreeSet<u32> {
        let mut out = BTreeSet::new();
        for s in self.image.segments.iter().filter(|s| !s.is_code() && self.pids.contains(&s.pid())) {
            for at in (0..s.data.len().saturating_sub(3)).step_by(4) {
                let value = be32(&s.data, at).unwrap();
                if self.in_code(value & !1) && (value & 1 != 0 || value & 3 == 0) && self.plausible(value) {
                    out.insert(value);
                }
            }
        }
        out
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
            let w = self.image.code_word(addr.checked_sub(4 * back)?)?;
            (w & 0x0FFF_F000 == 0x0350_0000 | index << 16).then(|| (w & 0xFF).rotate_right((w >> 8 & 0xF) * 2) + 1)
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

    /// Traces the function at `entry`, adding the code it calls or jumps to outside itself to
    /// `found`, and code addresses its literals hold to `pointers`.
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
        let earlier: Vec<u32> = (2..=12).map_while(|back| self.image.half(addr - 2 * back)).collect();
        let (base, table) = earlier.iter().enumerate().find_map(|(n, &h)| {
            let reg = h >> 8 & 7;
            let at = ((addr - 2 * (n as u32 + 2) + 4) & !3) + (h & 0xFF) * 4;
            (h & 0xF800 == 0x4800 && (reg == a || reg == b)).then(|| (reg, self.image.code_word(at)))
        })?;
        let scaled = if base == a { b } else { a };
        let index = earlier.iter().find_map(|&h| (h & 0xFFC0 == 0x0080 && h & 7 == scaled).then_some(h >> 3 & 7))?;
        let count = earlier.iter().find_map(|&h| (h & 0xF800 == 0x2800 && h >> 8 & 7 == index).then_some((h & 0xFF) + 1))?;
        let table = table?;
        (0..count).map(|n| self.word(table + 4 * n).map(|case| case | 1)).collect()
    }

    /// A word of any segment of the image.
    fn word(&self, addr: u32) -> Option<u32> {
        let s = self.image.segment(addr, 4)?;
        be32(&s.data, (addr - s.vaddr) as usize)
    }

    fn trace(&self, entry: u32, entries: &BTreeSet<u32>, found: &mut BTreeSet<u32>, pointers: &mut BTreeSet<u32>) -> Function {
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
        let follow = |target: u32, f: &mut Function, pending: &mut Vec<u32>, found: &mut BTreeSet<u32>| {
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
                if f.lines.contains_key(&addr) {
                    break;
                }
                let Some(insn) = self.decode(addr | mode) else { break };
                if let Some(value) = insn.literal {
                    if self.in_code(value & !1) && (value & 1 != 0 || value & 3 == 0) {
                        pointers.insert(value);
                    }
                }
                let step = if mode != 0 { 2 } else { 4 };
                let previous = f.lines.get(&addr.wrapping_sub(step));
                let previous_links = previous.is_some_and(|p| p.links_next);
                let mut insn = insn;
                // Code built for interworking returns with `pop {rX}; bx rX` (with a frame
                // pointer, `pop {r1-r3}; mov fp, r2; mov sp, r3; bx r1`) or `mov rX, lr; ...;
                // bx rX`, and veneers jump with `ldr rX, =target; bx rX`.
                if let Some(r) = insn.branch_reg {
                    let written = format!("c->r[{r}] =");
                    let source = (1..=4)
                        .map_while(|back| f.lines.get(&addr.wrapping_sub(step * back)))
                        .find(|p| p.popped >> r & 1 != 0 || p.literal_reg == Some(r) || p.text.contains(&written));
                    let saved_lr = format!("c->r[{r}] = c->r[14];");
                    match source {
                        Some(p) if p.popped >> r & 1 != 0 || p.text == saved_lr => {
                            insn.flow = match insn.flow {
                                Flow::Indirect { .. } => Flow::Return,
                                Flow::CondIndirect { .. } => Flow::CondReturn,
                                other => other,
                            }
                        }
                        // A conditional load may not have run.
                        Some(p) if p.literal_reg == Some(r) && p.cond.is_none() => insn.literal = p.literal,
                        _ => {}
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
                        let cases = if mode == 0 { self.arm_switch(addr) } else { self.thumb_switch(addr) };
                        if let Some(cases) = cases {
                            for &case in &cases {
                                follow(case, &mut f, &mut pending, found);
                            }
                            f.switches.insert(addr, cases);
                        } else if previous_links {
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
        f
    }
}

struct Emitter<'a> {
    program: &'a Program<'a>,
    bad_branches: usize,
}

impl Emitter<'_> {
    fn transfer(&mut self, f: &Function, addr: u32, target: u32) -> String {
        if thumb_bit(target) == thumb_bit(f.entry) && f.labels.contains(&(target & !1)) && (target == f.entry || !self.program.entries.contains(&target)) {
            format!("goto L_{:08X};", target & !1)
        } else if self.program.entries.contains(&target) {
            format!("{}(c); return;", function_name(target))
        } else {
            self.bad_branches += 1;
            format!("arm_bad_branch(c, {addr:#x}, {target:#x});")
        }
    }

    fn call(&mut self, addr: u32, target: u32, ret: u32) -> String {
        if self.program.entries.contains(&target) {
            format!("c->r[14] = {ret:#x}u; {}(c); if (c->r[15] != {ret:#x}u) return;", function_name(target))
        } else {
            self.bad_branches += 1;
            format!("arm_bad_branch(c, {addr:#x}, {target:#x});")
        }
    }

    fn function(&mut self, f: &Function, out: &mut String) {
        let mode = thumb_bit(f.entry);
        let wrap_ticket = f.entry == MCP_TICKET_CHECK;
        let name = function_name(f.entry);
        if wrap_ticket {
            writeln!(out, "static void {name}_body(ARMContext *restrict c) {{\n    uint32_t t; (void)t;").unwrap();
        } else {
            writeln!(out, "void {name}(ARMContext *restrict c) {{\n    uint32_t t; (void)t;").unwrap();
        }
        if f.lines.contains_key(&(f.entry & !1)) && f.entry & !1 != *f.lines.keys().next().unwrap() {
            writeln!(out, "    goto L_{:08X};", f.entry & !1).unwrap();
        }
        for (&addr, insn) in &f.lines {
            if f.labels.contains(&addr) || (addr == f.entry & !1 && f.entry & !1 != *f.lines.keys().next().unwrap()) {
                writeln!(out, "L_{addr:08X}:;").unwrap();
            }
            let ret = (addr + insn.len) | mode;
            // Without interworking, a write to PC stays in the current state.
            let indirect = |interworks: bool| if interworks { "t" } else if mode != 0 { "t | 1" } else { "t & ~3u" };
            let action = match &insn.flow {
                Flow::Next | Flow::Stop => String::new(),
                Flow::Jump(t) | Flow::CondJump(t) => self.transfer(f, addr, *t),
                Flow::Call(t) | Flow::CondCall(t) => self.call(addr, *t, ret),
                Flow::Return | Flow::CondReturn => "c->r[15] = t; return;".into(),
                Flow::IndirectCall | Flow::CondIndirectCall => {
                    format!("c->r[14] = {ret:#x}u; arm_call(c, t); if (c->r[15] != {ret:#x}u) return;")
                }
                Flow::Indirect { interworks } | Flow::CondIndirect { interworks } => {
                    if let Some(cases) = f.switches.get(&addr) {
                        let mut text = format!("switch ({}) {{", indirect(*interworks));
                        for case in cases.iter().collect::<BTreeSet<_>>() {
                            write!(text, " case {case:#x}u: {}", self.transfer(f, addr, *case)).unwrap();
                        }
                        write!(text, " default: arm_bad_branch(c, {addr:#x}, t); }}").unwrap();
                        text
                    } else if f.linked.contains(&addr) {
                        format!("arm_call(c, {}); if (c->r[15] != {ret:#x}u) return;", indirect(*interworks))
                    } else if let Some(target) = insn.literal {
                        self.transfer(f, addr, target)
                    } else {
                        format!("arm_call(c, {}); return;", indirect(*interworks))
                    }
                }
            };
            let body = format!("{}{}{}", insn.text, if insn.text.is_empty() || action.is_empty() { "" } else { " " }, action);
            let line = arm::guarded(insn, &body);
            if !line.is_empty() {
                writeln!(out, "    {line}").unwrap();
            }
        }
        writeln!(out, "}}\n").unwrap();
        if wrap_ticket {
            writeln!(
                out,
                "void {name}(ARMContext *restrict c) {{\n    uint32_t ret = c->r[14];\n    {name}_body(c);\n    if (c->r[15] == ret) iosu_mcp_ticket_fallback(c);\n}}\n"
            )
            .unwrap();
        }
    }
}

pub struct Stats {
    pub functions: usize,
    pub instructions: usize,
    pub switches: usize,
    pub bad_branches: usize,
    pub unsupported: usize,
}

/// Writes the C for `pids` into `out`: code_*.c, decls.h, iosu_tables.c, iosu_image.S with the
/// processes' segments and CRYPTO's read-only data, and a Makefile.
pub fn write(image: &Image, pids: &BTreeSet<u32>, out: &Path, runtime: &Path) -> Result<Stats, String> {
    let program = Program::analyze(image, pids);
    fs::create_dir_all(out).map_err(|e| format!("{}: {e}", out.display()))?;
    let write_file = |name: &str, text: &[u8]| -> Result<(), String> {
        let path = out.join(name);
        if fs::read(&path).ok().as_deref() == Some(text) {
            return Ok(());
        }
        fs::write(&path, text).map_err(|e| format!("{}: {e}", path.display()))
    };
    let mut emitter = Emitter { program: &program, bad_branches: 0 };
    let mut decls = String::from("#pragma once\n#include \"arm.h\"\n#define HIDDEN __attribute__((visibility(\"hidden\")))\n");
    for &entry in &program.entries {
        writeln!(decls, "HIDDEN void {}(ARMContext *restrict c);", function_name(entry)).unwrap();
    }
    write_file("decls.h", decls.as_bytes())?;
    let mut chunk = String::new();
    let mut chunks = 0;
    let header = "#include \"decls.h\"\n\n";
    let mut stats = Stats { functions: program.functions.len(), instructions: 0, switches: 0, bad_branches: 0, unsupported: 0 };
    for f in &program.functions {
        stats.instructions += f.lines.len();
        stats.switches += f.switches.len();
        stats.unsupported += f.lines.values().filter(|i| i.mnemonic == "unsupported").count();
        emitter.function(f, &mut chunk);
        if chunk.len() >= CHUNK_BYTES {
            write_file(&format!("code_{chunks:03}.c"), format!("{header}{chunk}").as_bytes())?;
            chunks += 1;
            chunk.clear();
        }
    }
    if !chunk.is_empty() {
        write_file(&format!("code_{chunks:03}.c"), format!("{header}{chunk}").as_bytes())?;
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
    let mut asm = String::new();
    for (n, s) in &segments {
        if !s.data.is_empty() {
            let file = format!("seg_{n:02}.bin");
            write_file(&file, &s.data)?;
            writeln!(asm, ".section .rodata\n.global seg_{n:02}\n.hidden seg_{n:02}\nseg_{n:02}: .incbin \"{file}\"").unwrap();
            writeln!(tables, "extern const uint8_t seg_{n:02}[];").unwrap();
        }
    }
    asm.push_str(".section .note.GNU-stack,\"\",@progbits\n");
    write_file("iosu_image.S", asm.as_bytes())?;
    tables.push_str("\nstatic const IosuSegment segments[] = {\n");
    for (n, s) in &segments {
        let data = if s.data.is_empty() { "0".to_string() } else { format!("seg_{n:02}") };
        writeln!(tables, "    {{{:#x}, {:#x}, {:#x}, {:#x}, {data}}},", s.vaddr, s.memsz, s.flags, s.data.len()).unwrap();
    }
    tables.push_str("};\n\nstatic const IosuProcess processes[] = {\n");
    let launches: Vec<&Launch> = image.launches.iter().filter(|l| pids.contains(&l.pid)).collect();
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
        "}};\n\n__attribute__((visibility(\"default\"))) const IosuBundle iosu_bundle = {{\n    IOSU_ABI_VERSION, processes, {}, segments, {}, funcs, {},\n}};",
        launches.len(),
        segments.len(),
        program.entries.len()
    )
    .unwrap();
    write_file("iosu_tables.c", tables.as_bytes())?;
    let runtime = fs::canonicalize(runtime).unwrap_or_else(|_| PathBuf::from(runtime));
    write_file("Makefile", format!("RUNTIME := {}\ninclude $(RUNTIME)/iosu.mk\n", runtime.display()).as_bytes())?;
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

    #[test]
    fn launch_records_follow_their_pid() {
        let mut note = vec![0u8; 12];
        for (key, value) in [(0x0Bu32, 10u32), (0x09, 0xE500_D720), (0x7D, 70), (0x7E, 0x4000), (0x7F, 0xE506_A900), (0x80, 0)] {
            note.extend(key.to_be_bytes());
            note.extend(value.to_be_bytes());
        }
        let records = launch_records(&note);
        assert_eq!(records.len(), 1);
        let l = records[0];
        assert_eq!((l.pid, l.entry, l.priority, l.stack_size, l.stack_bottom), (10, 0xE500_D720, 70, 0x4000, 0xE506_A900));
    }

    fn image(code: &[u32], thumb: &[u16]) -> Image {
        let mut data: Vec<u8> = code.iter().flat_map(|w| w.to_be_bytes()).collect();
        data.extend(thumb.iter().flat_map(|h| h.to_be_bytes()));
        Image {
            segments: vec![Segment { vaddr: 0x1000, memsz: data.len() as u32, flags: 0xA0_0005, data }],
            launches: vec![Launch { pid: 10, entry: 0x1000, priority: 70, stack_size: 0x1000, stack_bottom: 0x8000 }],
        }
    }

    #[test]
    fn calls_and_veneers_start_functions() {
        // 0x1000: blx 0x100C (Thumb); bx lr; nop. 0x100C: Thumb `bl 0x1014`; bx lr.
        // 0x1012: pad. 0x1014: veneer `bx pc; nop` into ARM at 0x1018: syscall stub.
        let img = image(
            &[0xFA00_0001, 0xE12F_FF1E, 0xE1A0_0000],
            &[0xF000, 0xF802, 0x4770, 0x46C0, 0x4778, 0x46C0, 0xE7F0, 0x33F0, 0xE12F, 0xFF1E],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        assert_eq!(program.entries, BTreeSet::from([0x1000, 0x100D, 0x1015, 0x1018]));
    }

    #[test]
    fn add_pc_tables_become_switches() {
        // cmp r0, #1; addls pc, pc, r0, lsl #2; b default; b case0; b case1; case0/1/default: bx lr
        let img = image(
            &[0xE350_0001, 0x908F_F100, 0xEA00_0001, 0xEA00_0000, 0xEAFF_FFFF, 0xE12F_FF1E],
            &[],
        );
        let program = Program::analyze(&img, &BTreeSet::from([10]));
        let f = &program.functions[0];
        assert_eq!(f.switches[&0x1004], vec![0x100C, 0x1010]);
        let mut emitter = Emitter { program: &program, bad_branches: 0 };
        let mut out = String::new();
        emitter.function(f, &mut out);
        assert!(out.contains("switch (t & ~3u) { case 0x100cu: goto L_0000100C; case 0x1010u: goto L_00001010; default:"), "{out}");
        assert_eq!(emitter.bad_branches, 0);
    }

    #[test]
    fn only_unconditional_literal_loads_name_branch_targets() {
        // ldr{ne} r1, [pc, #4]; bx r1; nop; .word 0x2000
        for (load, target) in [(0xE59F_1004, Some(0x2000)), (0x159F_1004, None)] {
            let img = image(&[load, 0xE12F_FF11, 0xE1A0_0000, 0x2000], &[]);
            let program = Program::analyze(&img, &BTreeSet::from([10]));
            assert_eq!(program.functions[0].lines[&0x1004].literal, target, "load {load:08X}");
        }
    }

    #[test]
    fn mcp_ticket_check_wraps_with_runtime_fallback() {
        // Thumb `bx lr` at MCP_TICKET_CHECK (0x05023D70, Thumb bit set -> 0x05023D71).
        let data = 0x4770u16.to_be_bytes().to_vec();
        let img = Image {
            segments: vec![Segment { vaddr: 0x0502_3D70, memsz: 2, flags: 0x10_0005, data }],
            launches: vec![Launch { pid: 1, entry: MCP_TICKET_CHECK, priority: 70, stack_size: 0x1000, stack_bottom: 0x8000 }],
        };
        let program = Program::analyze(&img, &BTreeSet::from([1]));
        let mut emitter = Emitter { program: &program, bad_branches: 0 };
        let mut out = String::new();
        emitter.function(&program.functions[0], &mut out);
        assert!(out.contains("static void t_05023D70_body(ARMContext *restrict c)"), "{out}");
        assert!(out.contains("if (c->r[15] == ret) iosu_mcp_ticket_fallback(c);"), "{out}");
    }
}
