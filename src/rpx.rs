//! RPX/RPL loading: section inflation, symbols, imports and relocation.

use std::collections::HashMap;
use std::io::Read;
use std::path::Path;

pub const SHT_PROGBITS: u32 = 1;
pub const SHT_SYMTAB: u32 = 2;
const SHT_STRTAB: u32 = 3;
pub const SHT_RELA: u32 = 4;
pub const SHT_NOBITS: u32 = 8;
const SHT_RPL_EXPORTS: u32 = 0x8000_0001;
pub const SHT_RPL_IMPORTS: u32 = 0x8000_0002;
const SHT_RPL_FILEINFO: u32 = 0x8000_0004;
pub const SHF_ALLOC: u32 = 2;
pub const SHF_EXECINSTR: u32 = 4;
const SHF_RPL_TLS: u32 = 0x0400_0000;
const SHF_RPL_ZLIB: u32 = 0x0800_0000;

const STB_WEAK: u8 = 2;
const STT_TLS: u8 = 6;

const R_PPC_NONE: u8 = 0;
const R_PPC_ADDR32: u8 = 1;
const R_PPC_ADDR16_LO: u8 = 4;
const R_PPC_ADDR16_HI: u8 = 5;
const R_PPC_ADDR16_HA: u8 = 6;
const R_PPC_REL24: u8 = 10;
const R_PPC_REL14: u8 = 11;
const R_PPC_DTPMOD32: u8 = 68;
const R_PPC_DTPREL32: u8 = 78;
const R_PPC_EMB_SDA21: u8 = 109;
const R_PPC_GHS_REL16_HI: u8 = 252;
const R_PPC_GHS_REL16_LO: u8 = 253;

pub struct Section {
    pub name: String,
    pub kind: u32,
    pub flags: u32,
    pub addr: u32,
    pub size: u32,
    pub data: Vec<u8>,
    pub raw_data: Vec<u8>,
    pub file_section_index: Option<u32>,
    link: u32,
    info: u32,
}

impl Section {
    pub(crate) fn codecave(addr: u32, size: u32) -> Self {
        Self {
            name: ".codecave".into(),
            kind: SHT_PROGBITS,
            flags: SHF_ALLOC | SHF_EXECINSTR,
            addr,
            size,
            data: vec![0; size as usize],
            raw_data: Vec::new(),
            file_section_index: None,
            link: 0,
            info: 0,
        }
    }

    fn import_library(&self) -> Option<&str> {
        (self.kind == SHT_RPL_IMPORTS).then(|| {
            self.name
                .trim_start_matches(".fimport_")
                .trim_start_matches(".dimport_")
                .trim_end_matches(".rpl")
        })
    }

    pub fn contains(&self, addr: u32) -> bool {
        addr >= self.addr && addr - self.addr < self.size
    }

    /// The initial contents of the module's thread-local variables.
    fn is_tls(&self) -> bool {
        self.is_loaded() && self.flags & SHF_RPL_TLS != 0
    }

    pub fn is_code(&self) -> bool {
        self.kind == SHT_PROGBITS && self.flags & SHF_EXECINSTR != 0
    }

    pub fn is_loaded(&self) -> bool {
        self.flags & SHF_ALLOC != 0
            && self.size != 0
            && matches!(self.kind, SHT_PROGBITS | SHT_NOBITS | SHT_RPL_IMPORTS)
    }
}

pub struct Import {
    pub lib: String,
    pub name: String,
    pub addr: u32,
    pub is_func: bool,
}

pub struct Export {
    pub name: String,
    pub addr: u32,
    pub is_func: bool,
}

/// Addresses of other modules' data exports, by (library, symbol), used to link data imports.
pub type DataExports = HashMap<(String, String), u32>;

/// How far a module's sections move from their link addresses, so several modules fit in
/// one address space. Code, data and the import and export tables move separately.
#[derive(Clone, Copy, Default)]
pub struct Shift {
    pub code: u32,
    pub data: u32,
    pub tables: u32,
}

impl Shift {
    fn of(&self, section: &Section) -> u32 {
        if section.addr == 0 {
            0
        } else if section.addr >= 0xC000_0000 {
            self.tables
        } else if section.kind == SHT_PROGBITS && section.flags & SHF_EXECINSTR != 0 {
            self.code
        } else {
            self.data
        }
    }
}

pub struct Rpx {
    pub entry: u32,
    pub exports: Vec<Export>,
    pub sections: Vec<Section>,
    pub imports: Vec<Import>,
    /// Branch instruction address to import index.
    pub import_branches: HashMap<u32, usize>,
    /// Absolute addresses stored in the image by relocations, and R_PPC_ADDR16_LO ones outside code.
    pub data_pointers: Vec<u32>,
    /// Addresses materialized by instructions with R_PPC_ADDR16_LO.
    pub code_pointers: Vec<u32>,
    /// Defined STT_FUNC symbols, retained by devkitPPC.
    pub functions: Vec<u32>,
    /// Places of split REL32 words in read-only data.
    pub relative_words: Vec<u32>,
    /// Calls covered by GCC exception handling, mapped to their landing pads.
    pub landing_pads: HashMap<u32, u32>,
    pub sda_base: u32,
    pub sda2_base: u32,
    pub stack_size: u32,
    /// The Cafe SDK version the program was built with, as in 21211 for 2.12.11.
    pub sdk_version: u32,
    /// Cemu's checksum of the file, which its graphic packs name in `moduleMatches`.
    pub patch_checksum: u32,
    /// SHA-256 of the original RPX/RPL file bytes, or empty for synthetic in-memory images.
    pub sha256: String,
    /// The module's number among those with thread-local variables. The runtime counts them in the
    /// same order.
    pub tls_index: u32,
    pub skipped_relocs: HashMap<u8, usize>,
}

fn be16(d: &[u8], o: usize) -> u32 {
    u32::from(u16::from_be_bytes([d[o], d[o + 1]]))
}

fn be32(d: &[u8], o: usize) -> u32 {
    u32::from_be_bytes([d[o], d[o + 1], d[o + 2], d[o + 3]])
}

fn cstr(table: &[u8], offset: usize) -> String {
    let tail = table.get(offset..).unwrap_or(&[]);
    let end = tail.iter().position(|&b| b == 0).unwrap_or(tail.len());
    String::from_utf8_lossy(&tail[..end]).into_owned()
}

/// Cemu's `patchCRC` (src/Cafe/OS/RPL/rpl.cpp): a CRC-32 over the section table indices, then each
/// section's header fields and data. Cemu hashes the integers as little-endian host words, the raw
/// flags with the compression bit, and a compressed section's inflated size and data.
fn patch_checksum(
    file: &[u8],
    shoff: usize,
    shentsize: usize,
    shstrndx: usize,
    sections: &[Section],
) -> u32 {
    let index = |found: Option<usize>| found.map_or(-1, |i| i as i32);
    let symtab = index(sections.iter().rposition(|s| s.kind == SHT_SYMTAB));
    let strtab =
        index((0..sections.len()).find(|&i| sections[i].kind == SHT_STRTAB && i != shstrndx));
    let mut crc = flate2::Crc::new();
    crc.update(b"\x7fRPX");
    for value in [sections.len() as i32, symtab, strtab, shstrndx as i32] {
        crc.update(&value.to_le_bytes());
    }
    for (i, section) in sections.iter().enumerate() {
        let h = shoff + i * shentsize;
        let flags = be32(file, h + 8);
        let (size, data) = if section.kind == SHT_NOBITS {
            (be32(file, h + 20), &[][..])
        } else if flags & SHF_RPL_ZLIB != 0 {
            (section.size, section.data.as_slice())
        } else {
            let (offset, size) = (be32(file, h + 16) as usize, be32(file, h + 20));
            (
                size,
                file.get(offset..offset + size as usize).unwrap_or(&[]),
            )
        };
        for word in [
            be32(file, h),
            section.kind,
            flags,
            be32(file, h + 12),
            size,
            be32(file, h + 32),
        ] {
            crc.update(&word.to_le_bytes());
        }
        crc.update(data);
    }
    crc.sum()
}

#[derive(Default)]
struct Symbol {
    value: u32,
    import: Option<usize>,
    undefined: bool,
    /// The offset of one of the module's own thread-local variables.
    thread_local: bool,
}

impl Rpx {
    pub fn read(path: &Path) -> Result<Rpx, String> {
        let file = std::fs::read(path).map_err(|e| format!("{}: {e}", path.display()))?;
        Self::parse(&file).map_err(|e| format!("{}: {e}", path.display()))
    }

    /// A library can have an import section with only a section symbol and no imports.
    pub fn discover_imports(&mut self) -> Result<(), String> {
        self.read_symbols(&[], &DataExports::new())?;
        Ok(())
    }

    /// Inflate once at link addresses. Discovery and placement both use these sections.
    fn parse(file: &[u8]) -> Result<Rpx, String> {
        if file.len() < 0x34 || &file[..4] != b"\x7fELF" || file[4] != 1 || file[5] != 2 {
            return Err("not a 32-bit big-endian ELF".into());
        }
        if be16(file, 0x12) != 20 {
            return Err("not a PowerPC ELF".into());
        }
        let entry = be32(file, 0x18);
        let shoff = be32(file, 0x20) as usize;
        let shentsize = be16(file, 0x2E) as usize;
        let shnum = be16(file, 0x30) as usize;
        let shstrndx = be16(file, 0x32) as usize;

        // No Wii U RPX/RPL section or combined inflated image exceeds 256 MiB.
        const MAX_SECTION_BYTES: u32 = 256 * 1024 * 1024;
        const MAX_TOTAL_INFLATED_BYTES: usize = 256 * 1024 * 1024;
        let mut total_inflated: usize = 0;
        for i in 0..shnum {
            let h = shoff + i * shentsize;
            if h + 40 > file.len() {
                return Err("section header out of range".into());
            }
            let kind = be32(file, h + 4);
            let flags = be32(file, h + 8);
            let offset = be32(file, h + 16) as usize;
            let size = be32(file, h + 20);
            if kind != SHT_NOBITS && offset != 0 && size != 0 && flags & SHF_RPL_ZLIB != 0 {
                let raw = file
                    .get(offset..offset + size as usize)
                    .ok_or("section data out of range")?;
                if raw.len() < 4 {
                    return Err(format!("section {i}: compressed data is too short"));
                }
                let declared = be32(raw, 0);
                if declared > MAX_SECTION_BYTES {
                    return Err(format!(
                        "section {i}: inflated size {declared} exceeds limit"
                    ));
                }
                total_inflated = total_inflated.saturating_add(declared as usize);
                if total_inflated > MAX_TOTAL_INFLATED_BYTES {
                    return Err(format!(
                        "section {i}: total inflated size exceeds limit ({MAX_TOTAL_INFLATED_BYTES} bytes)"
                    ));
                }
            }
        }

        let mut sections = Vec::with_capacity(shnum);
        let mut name_offsets = Vec::with_capacity(shnum);
        for i in 0..shnum {
            let h = shoff + i * shentsize;
            let kind = be32(file, h + 4);
            let flags = be32(file, h + 8);
            if kind == SHT_RPL_IMPORTS && flags & SHF_RPL_TLS != 0 {
                // It would count as a thread-local block of this module's own.
                return Err(format!(
                    "section {i}: importing thread-local variables is not supported"
                ));
            }
            let offset = be32(file, h + 16) as usize;
            let size = be32(file, h + 20);
            let mut data = Vec::new();
            let mut mem_size = size;
            if kind != SHT_NOBITS && offset != 0 && size != 0 {
                let raw = file
                    .get(offset..offset + size as usize)
                    .ok_or("section data out of range")?;
                if flags & SHF_RPL_ZLIB != 0 {
                    mem_size = be32(raw, 0);
                    flate2::read::ZlibDecoder::new(&raw[4..])
                        .take(u64::from(mem_size) + 1)
                        .read_to_end(&mut data)
                        .map_err(|e| format!("section {i}: inflate failed: {e}"))?;
                    if data.len() != mem_size as usize {
                        return Err(format!("section {i}: inflated size mismatch"));
                    }
                } else {
                    data = raw.to_vec();
                }
            }
            let addr = be32(file, h + 12);
            if flags & SHF_ALLOC != 0 && addr.checked_add(mem_size).is_none() {
                return Err(format!("section {i}: address range overflows 32 bits"));
            }
            name_offsets.push(be32(file, h) as usize);
            sections.push(Section {
                name: String::new(),
                kind,
                flags: flags & !SHF_RPL_ZLIB,
                addr,
                size: mem_size,
                raw_data: data.clone(),
                data,
                file_section_index: Some(i as u32),
                link: be32(file, h + 24),
                info: be32(file, h + 28),
            });
        }
        let shstrtab = sections.get(shstrndx).ok_or("bad shstrndx")?.data.clone();
        for (section, offset) in sections.iter_mut().zip(name_offsets) {
            section.name = cstr(&shstrtab, offset);
        }
        let info = sections
            .iter()
            .find(|s| s.kind == SHT_RPL_FILEINFO && s.data.len() >= 0x30)
            .map(|s| s.data.as_slice())
            .ok_or("missing RPL file info section")?;
        let (sda_base, sda2_base, stack_size) =
            (be32(info, 0x24), be32(info, 0x28), be32(info, 0x2C));
        let sdk_version = if info.len() >= 0x54 {
            be32(info, 0x50)
        } else {
            0
        };
        let patch_checksum = patch_checksum(file, shoff, shentsize, shstrndx, &sections);

        Ok(Rpx {
            entry,
            exports: Vec::new(),
            sda_base,
            sda2_base,
            stack_size,
            sdk_version,
            patch_checksum,
            sha256: crate::sha256::bytes(file),
            tls_index: 0,
            sections,
            imports: Vec::new(),
            import_branches: HashMap::new(),
            data_pointers: Vec::new(),
            code_pointers: Vec::new(),
            functions: Vec::new(),
            relative_words: Vec::new(),
            landing_pads: HashMap::new(),
            skipped_relocs: HashMap::new(),
        })
    }

    /// Export addresses are needed before any module's data imports can be bound.
    pub fn place(&mut self, shift: Shift) -> Result<Vec<u32>, String> {
        let shifts: Vec<u32> = self.sections.iter().map(|s| shift.of(s)).collect();
        for (section, delta) in self.sections.iter_mut().zip(&shifts) {
            section.addr = section.addr.wrapping_add(*delta);
        }
        self.entry = self.entry.wrapping_add(shift.code);
        if self.sections.iter().any(|s| {
            s.kind == SHT_RELA
                && self
                    .sections
                    .get(s.info as usize)
                    .is_some_and(|target| target.kind == SHT_RPL_EXPORTS)
        }) {
            let symbols = self.read_symbols(&shifts, &DataExports::new())?;
            self.relocate(&symbols, &shifts, true)?;
        }
        self.read_exports();
        Ok(shifts)
    }

    pub fn link(&mut self, shifts: &[u32], data_exports: &DataExports) -> Result<(), String> {
        let symbols = self.read_symbols(shifts, data_exports)?;
        self.relocate(&symbols, shifts, false)?;
        self.landing_pads = crate::exception::landing_pads(&self.sections);
        Ok(())
    }

    /// Export tables: a count, a signature, then (address, name offset) pairs.
    fn read_exports(&mut self) {
        for section in self.sections.iter().filter(|s| s.kind == SHT_RPL_EXPORTS) {
            let data = &section.data;
            if data.len() < 8 {
                continue;
            }
            let count = be32(data, 0) as usize;
            for n in 0..count {
                let at = 8 + 8 * n;
                if at + 8 > data.len() {
                    break;
                }
                let name = cstr(data, be32(data, at + 4) as usize);
                // nsysuvd exports this BSS counter in .fexports. Root increments it at 0x02002040.
                let is_func = section.name == ".fexports" && name != "UVD_RootRun";
                self.exports.push(Export {
                    name,
                    addr: be32(data, at),
                    is_func,
                });
            }
        }
    }

    pub fn has_tls(&self) -> bool {
        self.sections.iter().any(Section::is_tls)
    }

    /// Lowest and highest-plus-one addresses of the loaded code, or of the loaded data.
    pub fn extent(&self, code: bool) -> (u32, u32) {
        let mut low = u32::MAX;
        let mut high = 0;
        for section in self
            .sections
            .iter()
            .filter(|s| s.is_loaded() && s.addr < 0xC000_0000)
        {
            if section.is_code() == code {
                low = low.min(section.addr);
                high = high.max(section.addr.saturating_add(section.size));
            }
        }
        (low, high)
    }

    fn read_symbols(
        &mut self,
        shifts: &[u32],
        data_exports: &DataExports,
    ) -> Result<Vec<Symbol>, String> {
        let Some(symtab) = self.sections.iter().find(|s| s.kind == SHT_SYMTAB) else {
            return Ok(Vec::new());
        };
        let strtab = &self
            .sections
            .get(symtab.link as usize)
            .ok_or("bad symtab link")?
            .data;
        let mut symbols = Vec::new();
        let mut imports = Vec::new();
        self.functions.clear();
        for raw in symtab.data.as_chunks::<16>().0 {
            let kind = raw[12] & 0xF;
            let shndx = be16(raw, 14) as usize;
            let name_offset = be32(raw, 0) as usize;
            let named = strtab.get(name_offset).is_some_and(|&b| b != 0);
            // A stripped title keeps its weak references without their names.
            let undefined = shndx == 0 && (named || raw[12] >> 4 == STB_WEAK);
            let shift = match kind {
                STT_TLS => 0, // an offset into the module's thread-local block
                _ => shifts.get(shndx).copied().unwrap_or(0),
            };
            let value = be32(raw, 4).wrapping_add(shift);
            if kind == 2 && self.sections.get(shndx).is_some_and(Section::is_code) {
                self.functions.push(value);
            }
            let mut import = None;
            if let Some(section) = self.sections.get(shndx)
                && let Some(lib) = section.import_library()
                && matches!(kind, 1 | 2)
                && named
            {
                let name = cstr(strtab, name_offset);
                // A variable another loaded module exports is linked to it directly: the code
                // addresses the variable itself, so it cannot go through an import slot.
                let is_func = kind == 2 && !(lib == "nsysuvd" && name == "UVD_RootRun");
                if !is_func
                    && let Some(&addr) = data_exports.get(&(lib.to_lowercase(), name.clone()))
                {
                    symbols.push(Symbol {
                        value: addr,
                        ..Symbol::default()
                    });
                    continue;
                }
                import = Some(imports.len());
                imports.push(Import {
                    lib: lib.to_string(),
                    name,
                    addr: value,
                    is_func,
                });
            }
            symbols.push(Symbol {
                value,
                import,
                undefined,
                thread_local: kind == STT_TLS
                    && self.sections.get(shndx).is_some_and(Section::is_tls),
            });
        }
        self.imports = imports;
        Ok(symbols)
    }

    fn relocate(
        &mut self,
        symbols: &[Symbol],
        shifts: &[u32],
        exports_only: bool,
    ) -> Result<(), String> {
        for index in 0..self.sections.len() {
            if self.sections[index].kind != SHT_RELA {
                continue;
            }
            let target = self.sections[index].info as usize;
            if target >= self.sections.len() {
                return Err("relocation section targets a missing section".into());
            }
            if (self.sections[target].kind == SHT_RPL_EXPORTS) != exports_only {
                continue;
            }
            let relocs = std::mem::take(&mut self.sections[index].data);
            let mut halves = Vec::new();
            for raw in relocs.as_chunks::<12>().0 {
                let offset = be32(raw, 0).wrapping_add(shifts[target]);
                let info = be32(raw, 4);
                let addend = be32(raw, 8);
                let kind = (info & 0xFF) as u8;
                let symbol = symbols
                    .get((info >> 8) as usize)
                    .ok_or("bad relocation symbol")?;
                let value = symbol.value.wrapping_add(addend);
                let section = &mut self.sections[target];
                if !section.contains(offset) {
                    return Err(format!(
                        "relocation at {offset:08X} is outside {}",
                        section.name
                    ));
                }
                let at = (offset - section.addr) as usize;
                let width = match kind {
                    R_PPC_ADDR32 | R_PPC_REL24 | R_PPC_REL14 | R_PPC_EMB_SDA21 | R_PPC_DTPMOD32
                    | R_PPC_DTPREL32 => 4,
                    R_PPC_ADDR16_LO | R_PPC_ADDR16_HI | R_PPC_ADDR16_HA | R_PPC_GHS_REL16_HI
                    | R_PPC_GHS_REL16_LO => 2,
                    _ => 0,
                };
                if width > 0 && at + width > section.data.len() {
                    return Err(format!(
                        "relocation at {offset:08X} is outside the data of {}",
                        section.name
                    ));
                }
                let data = &mut section.data;
                if matches!(kind, R_PPC_REL24 | R_PPC_REL14 | R_PPC_EMB_SDA21) && offset & 3 != 0 {
                    return Err(format!("unaligned instruction relocation at {offset:08X}"));
                }
                match kind {
                    R_PPC_NONE => {}
                    R_PPC_ADDR32 => {
                        data[at..at + 4].copy_from_slice(&value.to_be_bytes());
                        self.data_pointers.push(value);
                    }
                    // Another module's variable, or an address, would give a pair for the wrong one.
                    R_PPC_DTPMOD32 | R_PPC_DTPREL32 if !symbol.thread_local => {
                        return Err(format!(
                            "the thread-local reference at {offset:08X} is not to a variable of its own module"
                        ));
                    }
                    // The pair __tls_get_addr takes: the module's number and an offset into its block.
                    R_PPC_DTPMOD32 => {
                        data[at..at + 4].copy_from_slice(&self.tls_index.to_be_bytes());
                    }
                    R_PPC_DTPREL32 => data[at..at + 4].copy_from_slice(&value.to_be_bytes()),
                    R_PPC_ADDR16_LO => {
                        data[at..at + 2].copy_from_slice(&(value as u16).to_be_bytes());
                        if section.is_code() {
                            self.code_pointers.push(value);
                        } else {
                            self.data_pointers.push(value);
                        }
                    }
                    R_PPC_ADDR16_HI => {
                        data[at..at + 2].copy_from_slice(&((value >> 16) as u16).to_be_bytes());
                    }
                    R_PPC_ADDR16_HA => {
                        let high = (value.wrapping_add(0x8000) >> 16) as u16;
                        data[at..at + 2].copy_from_slice(&high.to_be_bytes());
                    }
                    // elf2rpl splits REL32 into two halfwords with their own places and addends.
                    R_PPC_GHS_REL16_HI | R_PPC_GHS_REL16_LO => {
                        let delta = value.wrapping_sub(offset);
                        let half = if kind == R_PPC_GHS_REL16_HI {
                            delta >> 16
                        } else {
                            delta
                        };
                        data[at..at + 2].copy_from_slice(&(half as u16).to_be_bytes());
                        if section.name == ".rodata" {
                            halves.push((offset, kind, delta));
                        }
                    }
                    R_PPC_REL24 | R_PPC_REL14 => {
                        if let Some(import) = symbol.import {
                            self.import_branches.insert(offset, import);
                            continue;
                        }
                        let (name, limit) = if kind == R_PPC_REL24 {
                            ("REL24", 0x0200_0000i32)
                        } else {
                            ("REL14", 0x8000i32)
                        };
                        let word = be32(data, at);
                        let delta = value.wrapping_sub(offset);
                        let mask = (limit as u32 * 2 - 1) & !3;
                        // An undefined symbol can denote a null call (the Menu's $UNDEF).
                        // Encode zero absolutely so it cannot wrap to a different function.
                        if symbol.undefined && symbol.value == 0 && value == 0 {
                            let absolute = (word & !mask) | 2;
                            data[at..at + 4].copy_from_slice(&absolute.to_be_bytes());
                            continue;
                        }
                        if value & 3 != 0 || !(-limit..limit).contains(&(delta as i32)) {
                            return Err(format!(
                                "{name} at {offset:08X}: target {value:08X} is unaligned or out of range"
                            ));
                        }
                        let word = (word & !(mask | 2)) | (delta & mask);
                        data[at..at + 4].copy_from_slice(&word.to_be_bytes());
                    }
                    // The instruction addresses small data through r13 or r2, whichever base the
                    // target lies within 32 KiB of; r0 means an absolute address.
                    R_PPC_EMB_SDA21 => {
                        let near = |base: u32| {
                            let delta = value.wrapping_sub(base) as i32;
                            (base != 0 && (-0x8000..0x8000).contains(&delta)).then_some(delta)
                        };
                        let (reg, offset) = match (near(self.sda_base), near(self.sda2_base)) {
                            (Some(delta), _) => (13, delta as u32),
                            (None, Some(delta)) => (2, delta as u32),
                            _ if i16::try_from(value as i32).is_ok() => (0, value),
                            _ => {
                                return Err(format!(
                                    "SDA21 at {offset:08X}: target {value:08X} is out of range of r13={:08X}, r2={:08X} and zero",
                                    self.sda_base, self.sda2_base
                                ));
                            }
                        };
                        let word = be32(data, at);
                        let word = (word & 0xFFE0_0000) | (reg << 16) | (offset & 0xFFFF);
                        data[at..at + 4].copy_from_slice(&word.to_be_bytes());
                    }
                    other => *self.skipped_relocs.entry(other).or_default() += 1,
                }
            }
            halves.sort_unstable();
            for pair in halves.windows(2) {
                let (at, kind, delta) = pair[0];
                if kind == R_PPC_GHS_REL16_HI
                    && at & 3 == 0
                    && pair[1] == (at + 2, R_PPC_GHS_REL16_LO, delta)
                {
                    self.relative_words.push(at);
                }
            }
        }
        Ok(())
    }
}

impl Rpx {
    /// A program made of one code section, with its entry point at `entry`.
    pub fn from_code(base: u32, entry: u32, words: &[u32]) -> Rpx {
        let data: Vec<u8> = words.iter().flat_map(|w| w.to_be_bytes()).collect();
        Rpx {
            entry,
            exports: Vec::new(),
            sda_base: 0,
            sda2_base: 0,
            stack_size: 0,
            sdk_version: 0,
            patch_checksum: 0,
            sha256: String::new(),
            tls_index: 0,
            sections: vec![Section {
                name: ".text".into(),
                kind: SHT_PROGBITS,
                flags: SHF_ALLOC | SHF_EXECINSTR,
                addr: base,
                size: data.len() as u32,
                raw_data: Vec::new(),
                data,
                file_section_index: None,
                link: 0,
                info: 0,
            }],
            imports: Vec::new(),
            import_branches: HashMap::new(),
            data_pointers: Vec::new(),
            code_pointers: Vec::new(),
            functions: Vec::new(),
            relative_words: Vec::new(),
            landing_pads: HashMap::new(),
            skipped_relocs: HashMap::new(),
        }
    }

    /// Adds a data section of `words` at `base`.
    pub fn add_data(&mut self, base: u32, words: &[u32]) {
        let data: Vec<u8> = words.iter().flat_map(|w| w.to_be_bytes()).collect();
        self.sections.push(Section {
            name: ".data".into(),
            kind: SHT_PROGBITS,
            flags: SHF_ALLOC,
            addr: base,
            size: data.len() as u32,
            raw_data: Vec::new(),
            data,
            file_section_index: None,
            link: 0,
            info: 0,
        });
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    #[test]
    fn a_compressed_section_shorter_than_its_size_field_is_an_error() {
        // A file header, two bytes of section data, then the headers of the string table and the
        // compressed section.
        let mut file = vec![0u8; 0x34];
        file[..6].copy_from_slice(b"\x7fELF\x01\x02");
        file[0x12..0x14].copy_from_slice(&20u16.to_be_bytes());
        file[0x20..0x24].copy_from_slice(&0x36u32.to_be_bytes());
        file[0x2E..0x30].copy_from_slice(&40u16.to_be_bytes());
        file[0x30..0x32].copy_from_slice(&2u16.to_be_bytes());
        file.extend([0x78, 0x9C]);
        file.extend([0u8; 40]);
        let mut compressed = [0u8; 40];
        compressed[4..8].copy_from_slice(&SHT_PROGBITS.to_be_bytes());
        compressed[8..12].copy_from_slice(&SHF_RPL_ZLIB.to_be_bytes());
        compressed[16..20].copy_from_slice(&0x34u32.to_be_bytes());
        compressed[20..24].copy_from_slice(&2u32.to_be_bytes());
        file.extend(compressed);
        let error = Rpx::parse(&file).err();
        assert!(error.is_some_and(|e| e.contains("section 1")));
    }

    fn relocation(kind: u8, offset: u32) -> Vec<u8> {
        [offset, u32::from(kind), 0]
            .iter()
            .flat_map(|w| w.to_be_bytes())
            .collect()
    }

    fn relocated_word(kind: u8, value: u32, base: u32, base2: u32) -> Result<u32, String> {
        let addr = 0x0200_0000;
        let mut rpx = Rpx::from_code(addr, addr, &[0]);
        rpx.sda_base = base;
        rpx.sda2_base = base2;
        rpx.sections.push(Section {
            name: ".rela.text".into(),
            kind: SHT_RELA,
            flags: 0,
            addr: 0,
            size: 12,
            data: relocation(kind, addr),
            raw_data: Vec::new(),
            file_section_index: None,
            link: 0,
            info: 0,
        });
        rpx.relocate(
            &[Symbol {
                value,
                ..Symbol::default()
            }],
            &[0, 0],
            false,
        )?;
        Ok(be32(&rpx.sections[0].data, 0))
    }

    #[test]
    fn thread_local_relocations_hold_the_module_number_and_the_block_offset() {
        let mut rpx = Rpx::from_code(0x0200_0000, 0x0200_0000, &[0, 0]);
        rpx.tls_index = 3;
        // A thread-local symbol at offset 0x20, which moving the module must not change.
        let mut symbols = vec![0u8; 32];
        symbols[16 + 4..16 + 8].copy_from_slice(&0x20u32.to_be_bytes());
        symbols[16 + 12] = STT_TLS;
        symbols[16 + 15] = 1; // the .tdata section
        let mut relocations = relocation(R_PPC_DTPMOD32, 0x0200_0000);
        relocations.extend(relocation(R_PPC_DTPREL32, 0x0200_0004));
        for at in [6, 18] {
            relocations[at] = 1;
        }
        for (name, kind, flags, data) in [
            (
                ".tdata",
                SHT_PROGBITS,
                SHF_ALLOC | SHF_RPL_TLS,
                vec![0; 0x24],
            ),
            (".symtab", SHT_SYMTAB, 0, symbols),
            (".rela", SHT_RELA, 0, relocations),
        ] {
            rpx.sections.push(Section {
                name: name.into(),
                kind,
                flags,
                addr: 0,
                size: data.len() as u32,
                data,
                raw_data: Vec::new(),
                file_section_index: None,
                link: 0,
                info: 0,
            });
        }
        let shifts = rpx
            .place(Shift {
                code: 0x10_0000,
                data: 0x2_0000,
                tables: 0,
            })
            .unwrap();
        rpx.link(&shifts, &DataExports::new()).unwrap();
        assert_eq!(rpx.sections[0].data, [0, 0, 0, 3, 0, 0, 0, 0x20]);
        assert!(rpx.skipped_relocs.is_empty());
    }

    #[test]
    fn thread_local_references_only_reach_the_modules_own_variables() {
        // Imported symbols of two kinds, an undefined one, and the thread-local section itself.
        for (kind, shndx) in [(STT_TLS, 1u16), (1, 1), (STT_TLS, 0), (3, 5)] {
            for exported in [false, true] {
                let mut rpx = Rpx::from_code(0x0200_0000, 0x0200_0000, &[0, 0]);
                let mut symbols = vec![0u8; 32];
                symbols[16..20].copy_from_slice(&1u32.to_be_bytes());
                symbols[16 + 12] = kind;
                symbols[16 + 14..].copy_from_slice(&shndx.to_be_bytes());
                let mut relocations = relocation(R_PPC_DTPMOD32, 0x0200_0000);
                relocations[6] = 1;
                for (name, kind, flags, link, data) in [
                    (".dimport_other.rpl", SHT_RPL_IMPORTS, 0, 0, vec![0; 8]),
                    (".symtab", SHT_SYMTAB, 0, 3, symbols),
                    (".strtab", 3, 0, 0, b"\0item\0".to_vec()),
                    (".rela", SHT_RELA, 0, 0, relocations),
                    (
                        ".tdata",
                        SHT_PROGBITS,
                        SHF_ALLOC | SHF_RPL_TLS,
                        0,
                        vec![0; 8],
                    ),
                ] {
                    rpx.sections.push(Section {
                        name: name.into(),
                        kind,
                        flags,
                        addr: 0,
                        size: data.len() as u32,
                        data,
                        raw_data: Vec::new(),
                        file_section_index: None,
                        link,
                        info: 0,
                    });
                }
                let mut exports = DataExports::new();
                if exported {
                    exports.insert(("other".into(), "item".into()), 0x1000_0000);
                }
                let error = rpx.link(&[0; 6], &exports).unwrap_err();
                assert!(
                    error.contains("thread-local reference at 02000000"),
                    "{error}"
                );
            }
        }
    }

    #[test]
    fn split_relative_offsets_follow_code_and_data_when_rebased() {
        let mut rpx = Rpx::from_code(0x0200_0000, 0x0200_0000, &[0]);
        rpx.add_data(0x1000_0000, &[0]);
        let mut data = relocation(R_PPC_GHS_REL16_HI, 0x1000_0000);
        data.extend(relocation(R_PPC_GHS_REL16_LO, 0x1000_0002));
        data[8..12].copy_from_slice(&0xABCDu32.to_be_bytes());
        data[20..24].copy_from_slice(&0xABCFu32.to_be_bytes());
        rpx.sections.push(Section {
            name: ".rela.data".into(),
            kind: SHT_RELA,
            flags: 0,
            addr: 0,
            size: 24,
            data,
            raw_data: Vec::new(),
            file_section_index: None,
            link: 0,
            info: 1,
        });
        let shifts = rpx
            .place(Shift {
                code: 0x10_0000,
                data: 0x2_0000,
                tables: 0,
            })
            .unwrap();
        rpx.relocate(
            &[Symbol {
                value: rpx.entry,
                ..Symbol::default()
            }],
            &shifts,
            false,
        )
        .unwrap();
        assert_eq!(be32(&rpx.sections[1].data, 0), 0xF20E_ABCD);
        assert!(rpx.skipped_relocs.is_empty());
    }

    #[test]
    fn relative_branches_require_an_aligned_signed_displacement() {
        for (kind, limit) in [(R_PPC_REL14, 0x8000u32), (R_PPC_REL24, 0x0200_0000)] {
            let pc = 0x0200_0000u32;
            let branch = |target| relocated_word(kind, target, 0, 0);
            assert_eq!(branch(pc - limit).unwrap(), limit);
            assert_eq!(branch(pc + limit - 4).unwrap(), limit - 4);
            assert!(branch(pc + limit).is_err());
            assert!(branch((pc - limit).wrapping_sub(4)).is_err());
            assert!(branch(pc + 2).is_err());
        }
    }

    #[test]
    fn undefined_null_call_uses_an_absolute_branch_and_retains_link() {
        let addr = 0x0260_E840;
        let mut rpx = Rpx::from_code(addr, addr, &[0x499F_17C1]);
        rpx.sections.push(Section {
            name: ".rela.text".into(),
            kind: SHT_RELA,
            flags: 0,
            addr: 0,
            size: 12,
            data: relocation(R_PPC_REL24, addr),
            raw_data: Vec::new(),
            file_section_index: None,
            link: 0,
            info: 0,
        });
        rpx.relocate(
            &[Symbol {
                undefined: true,
                ..Symbol::default()
            }],
            &[0, 0],
            false,
        )
        .unwrap();
        let word = be32(&rpx.sections[0].data, 0);
        assert_eq!(crate::ppc::flow(word, addr), crate::ppc::Flow::Call(0));
    }

    #[test]
    fn a_call_to_an_unnamed_symbol_is_null_only_for_a_weak_reference() {
        let addr = 0x02AA_0000; // too far from 0 for a relative branch
        for (binding, weak) in [(0, false), (STB_WEAK, true)] {
            let mut rpx = Rpx::from_code(addr, addr, &[0x4800_0001]);
            let mut symbols = vec![0u8; 32];
            symbols[16 + 12] = binding << 4;
            let mut relocations = relocation(R_PPC_REL24, addr);
            relocations[6] = 1;
            for (name, kind, link, data) in [
                (".symtab", SHT_SYMTAB, 2, symbols),
                (".strtab", SHT_STRTAB, 0, vec![0]),
                (".rela.text", SHT_RELA, 0, relocations),
            ] {
                rpx.sections.push(Section {
                    name: name.into(),
                    kind,
                    flags: 0,
                    addr: 0,
                    size: data.len() as u32,
                    data,
                    raw_data: Vec::new(),
                    file_section_index: None,
                    link,
                    info: 0,
                });
            }
            let linked = rpx.link(&[0; 4], &DataExports::new());
            assert_eq!(linked.is_ok(), weak, "{linked:?}");
            if weak {
                let word = be32(&rpx.sections[0].data, 0);
                assert_eq!(crate::ppc::flow(word, addr), crate::ppc::Flow::Call(0));
            }
        }
    }

    #[test]
    fn sda_offsets_must_fit_the_selected_runtime_register() {
        let load = |target| relocated_word(R_PPC_EMB_SDA21, target, 0x1000_0000, 0x2000_0000);
        assert_eq!(load(0x0FFF_8000).unwrap(), 0xD8000);
        assert_eq!(load(0x1000_7FFF).unwrap(), 0xD7FFF);
        assert_eq!(load(0x2000_0004).unwrap(), 0x20004);
        assert_eq!(load(0xFFFF_8000).unwrap(), 0x8000);
        assert_eq!(load(0x7FFF).unwrap(), 0x7FFF);
        for value in [0x0FFF_7FFF, 0x1000_8000, 0x1001_0004, 0x8000, 0xFFFF_7FFF] {
            assert!(load(value).unwrap_err().contains("SDA21"));
        }
    }

    #[test]
    fn a_relocation_past_the_end_of_a_sections_data_is_an_error() {
        let symbols = [Symbol {
            value: 0x1234,
            ..Symbol::default()
        }];
        // (target section data, relocation offset)
        for (kind, offset) in [(SHT_PROGBITS, 0x1006), (SHT_NOBITS, 0x2000)] {
            let mut rpx = Rpx::from_code(0x1000, 0x1000, &[0, 0]);
            let target = if kind == SHT_NOBITS {
                rpx.sections.push(Section {
                    name: ".bss".into(),
                    kind,
                    flags: SHF_ALLOC,
                    addr: 0x2000,
                    size: 8,
                    data: Vec::new(),
                    raw_data: Vec::new(),
                    file_section_index: None,
                    link: 0,
                    info: 0,
                });
                1
            } else {
                0
            };
            rpx.sections.push(Section {
                name: ".rela".into(),
                kind: SHT_RELA,
                flags: 0,
                addr: 0,
                size: 12,
                data: relocation(R_PPC_ADDR32, offset),
                raw_data: Vec::new(),
                file_section_index: None,
                link: 0,
                info: target,
            });
            let shifts = vec![0; rpx.sections.len()];
            let error = rpx.relocate(&symbols, &shifts, false).err();
            assert!(
                error.is_some_and(|e| e.contains("relocation at")),
                "section kind {kind}"
            );
        }
    }

    /// A file from section headers as (name offset, type, flags, address, data, alignment). A
    /// NOBITS section claims 0x40 bytes and stores none.
    fn elf(headers: &[(u32, u32, u32, u32, &[u8], u32)], shstrndx: u16) -> Vec<u8> {
        let mut file = vec![0u8; 0x34];
        file[..6].copy_from_slice(b"\x7fELF\x01\x02");
        file[0x12..0x14].copy_from_slice(&20u16.to_be_bytes());
        let mut table = Vec::new();
        for &(name, kind, flags, addr, data, align) in headers {
            let (offset, size) = match kind {
                SHT_NOBITS => (0, 0x40),
                _ if data.is_empty() => (0, 0),
                _ => (file.len() as u32, data.len() as u32),
            };
            file.extend(data);
            for word in [name, kind, flags, addr, offset, size, 0, 0, align, 0] {
                table.extend(word.to_be_bytes());
            }
        }
        let shoff = file.len() as u32;
        file.extend(table);
        file[0x20..0x24].copy_from_slice(&shoff.to_be_bytes());
        file[0x2E..0x30].copy_from_slice(&40u16.to_be_bytes());
        file[0x30..0x32].copy_from_slice(&(headers.len() as u16).to_be_bytes());
        file[0x32..0x34].copy_from_slice(&shstrndx.to_be_bytes());
        file
    }

    #[test]
    fn thread_local_import_sections_are_refused() {
        for (flags, refused) in [(SHF_ALLOC, false), (SHF_ALLOC | SHF_RPL_TLS, true)] {
            let file = elf(
                &[
                    (0, SHT_RPL_IMPORTS, flags, 0xC000_0000, &[0; 8], 4),
                    (0, SHT_RPL_FILEINFO, 0, 0, &[0; 0x60], 4),
                    (0, SHT_STRTAB, 0, 0, b"\0", 1),
                ],
                2,
            );
            let error = Rpx::parse(&file).err();
            assert_eq!(error.is_some_and(|e| e.contains("thread-local")), refused);
        }
    }

    #[test]
    fn patch_checksum_hashes_cemus_fields_in_order() {
        use std::io::Write;
        let text: Vec<u8> = (0..32).collect();
        let mut encoder = flate2::write::ZlibEncoder::new(Vec::new(), flate2::Compression::best());
        encoder.write_all(&text).unwrap();
        let mut compressed = (text.len() as u32).to_be_bytes().to_vec();
        compressed.extend(encoder.finish().unwrap());
        let shstrtab = b"\0.text\0";
        let strtab = b"\0main\0";
        let symtab = [0u8; 16];
        let fileinfo = [0u8; 0x60];
        let headers: [(u32, u32, u32, u32, &[u8], u32); 7] = [
            (0, 0, 0, 0, &[], 0),
            (
                1,
                SHT_PROGBITS,
                SHF_ALLOC | SHF_EXECINSTR | SHF_RPL_ZLIB,
                0x0200_0000,
                &compressed,
                32,
            ),
            (0, SHT_NOBITS, SHF_ALLOC, 0x1000_0000, &[], 64),
            (0, SHT_SYMTAB, 0, 0, &symtab, 4),
            (0, SHT_STRTAB, 0, 0, shstrtab, 1),
            (0, SHT_STRTAB, 0, 0, strtab, 1),
            (0, SHT_RPL_FILEINFO, 0, 0, &fileinfo, 4),
        ];
        let rpx = Rpx::parse(&elf(&headers, 4)).unwrap();

        // The section count, the last symbol table, the first string table that does not hold
        // section names, and the one that does.
        let mut expected = b"\x7fRPX".to_vec();
        for value in [7i32, 3, 5, 4] {
            expected.extend(value.to_le_bytes());
        }
        for &(name, kind, flags, addr, data, align) in &headers {
            let (size, data) = match kind {
                SHT_NOBITS => (0x40, &[][..]),
                _ if flags & SHF_RPL_ZLIB != 0 => (text.len() as u32, &text[..]),
                _ => (data.len() as u32, data),
            };
            for word in [name, kind, flags, addr, size, align] {
                expected.extend(word.to_le_bytes());
            }
            expected.extend(data);
        }
        let mut crc = flate2::Crc::new();
        crc.update(&expected);
        assert_eq!(rpx.patch_checksum, crc.sum());
    }

    #[test]
    fn relocations_that_write_nothing_are_ignored_in_a_bss() {
        let symbols = [Symbol {
            value: 0x1234,
            ..Symbol::default()
        }];
        for kind in [R_PPC_NONE, 200] {
            let mut rpx = Rpx::from_code(0x1000, 0x1000, &[0, 0]);
            rpx.sections.push(Section {
                name: ".bss".into(),
                kind: SHT_NOBITS,
                flags: SHF_ALLOC,
                addr: 0x2000,
                size: 8,
                data: Vec::new(),
                raw_data: Vec::new(),
                file_section_index: None,
                link: 0,
                info: 0,
            });
            rpx.sections.push(Section {
                name: ".rela".into(),
                kind: SHT_RELA,
                flags: 0,
                addr: 0,
                size: 12,
                data: relocation(kind, 0x2004),
                raw_data: Vec::new(),
                file_section_index: None,
                link: 0,
                info: 1,
            });
            assert!(
                rpx.relocate(&symbols, &[0, 0, 0], false).is_ok(),
                "relocation kind {kind}"
            );
        }
    }

    fn elf_with_sections(sections: &[(u32, u32, u32, u32, &[u8])]) -> Vec<u8> {
        let mut file = vec![0; 0x34];
        file[..6].copy_from_slice(b"\x7fELF\x01\x02");
        file[0x12..0x14].copy_from_slice(&20u16.to_be_bytes());
        file[0x18..0x1C].copy_from_slice(&0x0200_0000u32.to_be_bytes());
        let mut table = Vec::new();
        for &(name, kind, flags, addr, data) in sections {
            let offset = if data.is_empty() || kind == SHT_NOBITS {
                0
            } else {
                file.len() as u32
            };
            let size = if kind == SHT_NOBITS {
                addr.wrapping_neg().max(0x2000)
            } else {
                data.len() as u32
            };
            if kind != SHT_NOBITS {
                file.extend_from_slice(data);
            }
            // The last section holds both section and symbol names.
            let link = if kind == SHT_SYMTAB {
                sections.len() as u32 - 1
            } else {
                0
            };
            for word in [name, kind, flags, addr, offset, size, link, 0, 4, 0] {
                table.extend(word.to_be_bytes());
            }
        }
        let headers = file.len() as u32;
        file[0x20..0x24].copy_from_slice(&headers.to_be_bytes());
        file.extend(table);
        let count = sections.len() as u16;
        for (at, value) in [(0x2E, 40u16), (0x30, count), (0x32, count - 1)] {
            file[at..at + 2].copy_from_slice(&value.to_be_bytes());
        }
        file
    }

    pub(crate) fn module_with_import(library: &str) -> Vec<u8> {
        let names = format!("\0init\0.fimport_{library}\0");
        let mut symbols = [0; 32];
        symbols[19] = 1; // name: init
        symbols[28] = 0x12; // global function
        symbols[31] = 1; // import section
        elf_with_sections(&[
            (0, 0, 0, 0, &[]),
            (6, SHT_RPL_IMPORTS, 0, 0, &[0; 8]),
            (0, SHT_SYMTAB, 0, 0, &symbols),
            (0, SHT_RPL_FILEINFO, 0, 0, &[0; 0x60]),
            (0, SHT_STRTAB, 0, 0, names.as_bytes()),
        ])
    }

    /// A single return instruction and the export tables needed to exercise a title build.
    pub(crate) fn module_with_exports(exports: &[Export]) -> Vec<u8> {
        let table = |functions| {
            let entries: Vec<_> = exports.iter().filter(|e| e.is_func == functions).collect();
            let mut data = vec![0; 8 + 8 * entries.len()];
            data[..4].copy_from_slice(&(entries.len() as u32).to_be_bytes());
            for (i, export) in entries.into_iter().enumerate() {
                let at = 8 + 8 * i;
                let name = data.len() as u32;
                data[at..at + 4].copy_from_slice(&export.addr.to_be_bytes());
                data[at + 4..at + 8].copy_from_slice(&name.to_be_bytes());
                data.extend(export.name.as_bytes());
                data.push(0);
            }
            data
        };
        elf_with_sections(&[
            (0, 0, 0, 0, &[]),
            (
                1,
                SHT_PROGBITS,
                6,
                0x0200_0000,
                &0x4e80_0020u32.to_be_bytes(),
            ),
            (0, SHT_RPL_FILEINFO, 0, 0, &[0; 0x60]),
            (7, SHT_RPL_EXPORTS, 0, 0, &table(true)),
            (17, SHT_RPL_EXPORTS, 0, 0, &table(false)),
            (0, SHT_STRTAB, 0, 0, b"\0.text\0.fexports\0.dexports\0"),
        ])
    }

    #[test]
    fn compressed_section_rejects_oversized_and_bomb_inputs() {
        use flate2::{Compression, write::ZlibEncoder};
        use std::io::Write;
        let names = b"\0.text\0.shstrtab\0";

        // Declared size above the 256 MiB cap is rejected before inflating.
        let mut huge = Vec::new();
        huge.extend_from_slice(&0x2000_0000u32.to_be_bytes());
        let mut enc = ZlibEncoder::new(&mut huge, Compression::fast());
        enc.write_all(&[0u8; 16]).unwrap();
        enc.finish().unwrap();
        let file = elf_with_sections(&[
            (0, 0, 0, 0, &[]),
            (
                1,
                SHT_PROGBITS,
                SHF_ALLOC | SHF_EXECINSTR | SHF_RPL_ZLIB,
                0x0200_0000,
                &huge,
            ),
            (7, SHT_STRTAB, 0, 0, names),
        ]);
        let err = Rpx::parse(&file).err().expect("expected oversized error");
        assert!(err.contains("exceeds limit"), "{err}");

        // Stream that expands past its declared size stops at mem_size + 1 and errors.
        let mut bomb = Vec::new();
        bomb.extend_from_slice(&16u32.to_be_bytes());
        let mut enc = ZlibEncoder::new(&mut bomb, Compression::best());
        enc.write_all(&vec![0u8; 64 * 1024]).unwrap();
        enc.finish().unwrap();
        let file = elf_with_sections(&[
            (0, 0, 0, 0, &[]),
            (
                1,
                SHT_PROGBITS,
                SHF_ALLOC | SHF_EXECINSTR | SHF_RPL_ZLIB,
                0x0200_0000,
                &bomb,
            ),
            (7, SHT_STRTAB, 0, 0, names),
        ]);
        let err = Rpx::parse(&file).err().expect("expected bomb error");
        assert!(err.contains("inflated size mismatch"), "{err}");

        // Multiple sections claiming 100 MiB each exceed the 256 MiB total inflated cap before inflating.
        let mut big = Vec::new();
        big.extend_from_slice(&(100u32 * 1024 * 1024).to_be_bytes());
        let mut enc = ZlibEncoder::new(&mut big, Compression::fast());
        enc.write_all(&[0u8; 8]).unwrap();
        enc.finish().unwrap();
        let file = elf_with_sections(&[
            (0, 0, 0, 0, &[]),
            (1, SHT_PROGBITS, SHF_ALLOC | SHF_RPL_ZLIB, 0x1000_0000, &big),
            (1, SHT_PROGBITS, SHF_ALLOC | SHF_RPL_ZLIB, 0x2000_0000, &big),
            (1, SHT_PROGBITS, SHF_ALLOC | SHF_RPL_ZLIB, 0x3000_0000, &big),
            (7, SHT_STRTAB, 0, 0, names),
        ]);
        let err = Rpx::parse(&file).err().expect("expected total cap error");
        assert!(err.contains("total inflated size exceeds limit"), "{err}");
    }

    #[test]
    fn loaded_section_rejects_u32_address_overflow() {
        let names = b"\0.bss\0.shstrtab\0";
        let file = elf_with_sections(&[
            (0, 0, 0, 0, &[]),
            (1, SHT_NOBITS, SHF_ALLOC, 0xFFFF_F000, &[]),
            (6, SHT_STRTAB, 0, 0, names),
        ]);
        let err = Rpx::parse(&file).err().expect("expected overflow error");
        assert!(err.contains("overflows 32 bits"), "{err}");
    }
}
