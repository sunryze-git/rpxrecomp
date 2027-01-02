//! Cemu patch groups applied to linked modules before control-flow analysis.

mod assembler;
mod expression;

use crate::rpx::{Rpx, Section};
use expression::{Place, Symbols};
use std::collections::{BTreeMap, HashMap};
use std::rc::Rc;

type Result<T, E = String> = std::result::Result<T, E>;

/// The patch files of a pack, or one file.
#[derive(Default)]
pub struct Patch {
    groups: Vec<Group>,
}

#[derive(Default)]
struct Group {
    file: String,
    name: String,
    presets: HashMap<String, String>,
    /// The presets of the whole file, which those of the group replace.
    common: Rc<HashMap<String, String>>,
    checksums: Vec<u32>,
    lines: Vec<(usize, String)>,
}

impl Group {
    fn error(&self, (n, line): (usize, &str), error: String) -> String {
        format!("{} [{}] line {n}: {line}: {error}", self.file, self.name)
    }
}

fn uncomment(line: &str) -> &str {
    let mut quoted = false;
    let mut chars = line.char_indices();
    while let Some((i, c)) = chars.next() {
        match c {
            '\\' if quoted => {
                chars.next();
            }
            '"' => quoted = !quoted,
            '#' | ';' if !quoted => return &line[..i],
            _ => {}
        }
    }
    line
}

fn hex(s: &str) -> Option<u32> {
    u32::from_str_radix(
        s.strip_prefix("0x")
            .or_else(|| s.strip_prefix("0X"))
            .unwrap_or(s),
        16,
    )
    .ok()
}

/// What is before and after the first `=` that is no part of a comparison.
fn assignment(line: &str) -> Option<(&str, &str)> {
    let at = line.match_indices('=').map(|(at, _)| at).find(|&at| {
        !line[..at].ends_with(['=', '!', '<', '>']) && !line[at + 1..].starts_with('=')
    })?;
    Some((line[..at].trim(), line[at + 1..].trim()))
}

impl Patch {
    /// `presets` are for the names that the file itself gives no value.
    pub fn parse(file: &str, source: &str, presets: &BTreeMap<String, String>) -> Result<Self> {
        let mut groups: Vec<Group> = Vec::new();
        // Those before the first group are for all groups of the file.
        let mut common = HashMap::new();
        for (i, raw) in source.trim_start_matches('\u{feff}').lines().enumerate() {
            let line = uncomment(raw).trim();
            let error = |text: &str| format!("{file} line {}: {line}: {text}", i + 1);
            if line.is_empty() {
                continue;
            }
            if line.starts_with('[') {
                let name = line
                    .strip_prefix('[')
                    .and_then(|s| s.strip_suffix(']'))
                    .map(str::trim)
                    .filter(|s| !s.is_empty() && !s.contains(['[', ']']))
                    .ok_or_else(|| error("invalid group header"))?;
                groups.push(Group {
                    file: file.into(),
                    name: name.into(),
                    ..Group::default()
                });
                continue;
            }
            let place = groups
                .last()
                .map_or(String::new(), |group| format!(" [{}]", group.name));
            let error = |text: &str| format!("{file}{place} line {}: {line}: {text}", i + 1);
            if let Some((key, value)) = assignment(line)
                && key.strip_prefix('$').is_some_and(preset_name)
            {
                let presets = groups
                    .last_mut()
                    .map_or(&mut common, |group| &mut group.presets);
                if value.is_empty() || presets.insert(key.to_string(), value.to_string()).is_some()
                {
                    return Err(error("invalid or duplicate preset"));
                }
                continue;
            }
            let group = groups.last_mut().ok_or_else(|| error("expected [group]"))?;
            match assignment(line) {
                Some((key, value)) if key.eq_ignore_ascii_case("moduleMatches") => {
                    for item in value.split(',') {
                        let checksum = hex(item.trim()).ok_or_else(|| error("invalid checksum"))?;
                        group.checksums.push(checksum);
                    }
                }
                // Otherwise a mistake here would only make the group match fewer modules.
                _ if line
                    .get(..13)
                    .is_some_and(|start| start.eq_ignore_ascii_case("moduleMatches")) =>
                {
                    return Err(error("expected moduleMatches = checksum"));
                }
                _ => group.lines.push((i + 1, line.into())),
            }
        }
        for (name, value) in presets {
            common.entry(name.clone()).or_insert_with(|| value.clone());
        }
        let common = Rc::new(common);
        for group in &mut groups {
            if group.checksums.is_empty() && !group.lines.is_empty() {
                return Err(format!("{file} [{}] missing moduleMatches", group.name));
            }
            group.common = common.clone();
        }
        Ok(Self { groups })
    }

    /// Adds another file of the same pack. All of them share their names.
    pub fn join(&mut self, other: Self) {
        self.groups.extend(other.groups);
    }

    /// All modules share an address space, including caves from earlier packs. Nothing is changed
    /// unless every line for them is understood.
    pub fn apply(&self, modules: &mut [(String, Rpx)]) -> Result<Vec<(String, String)>> {
        let mut end = modules
            .iter()
            .flat_map(|(_, r)| &r.sections)
            .filter(|s| s.is_loaded() && s.is_code())
            .map(|s| u64::from(s.addr) + u64::from(s.size))
            .max()
            .unwrap_or(0);
        let lowest = modules
            .iter()
            .flat_map(|(_, r)| &r.sections)
            .filter(|s| s.is_loaded() && s.is_code())
            .map(|s| s.addr)
            .min()
            .unwrap_or(0);
        let mut applied = Vec::new();
        let mut changes = Vec::new();
        for index in 0..modules.len() {
            let checksum = modules[index].1.patch_checksum;
            let groups: Vec<_> = self
                .groups
                .iter()
                .filter(|group| group.checksums.contains(&checksum))
                .collect();
            let mut layout = Layout {
                lowest,
                ..Layout::default()
            };
            for group in &groups {
                if let Some((base, size)) = layout.group(group, end)? {
                    free(modules, base, size)
                        .map_err(|e| format!("{} [{}] {e}", group.file, group.name))?;
                    layout.caves.push(Section::codecave(base, size));
                    end = u64::from(base) + u64::from(size);
                }
            }
            let module = &mut modules[index].1;
            for constant in &layout.constants {
                let place = Place {
                    group: constant.group,
                    pc: None,
                };
                layout
                    .symbols
                    .value(constant.value, place)
                    .map_err(|e| groups[constant.group].error(constant.line, e))?;
            }
            let mut writes = Vec::new();
            for write in &layout.writes {
                let bytes = encode(write, &layout.symbols).and_then(|bytes| {
                    // An alignment can need no bytes, and then its address can be the end of a section.
                    if !bytes.is_empty() {
                        let sections = module.sections.iter_mut().chain(&mut layout.caves);
                        target(sections, write.pc, bytes.len())?;
                    }
                    Ok(bytes)
                });
                let bytes = bytes.map_err(|e| groups[write.group].error(write.line, e))?;
                writes.push((write.pc, bytes));
            }
            changes.push((index, layout.caves, writes));
            applied.extend(
                groups
                    .iter()
                    .map(|group| (modules[index].0.clone(), group.name.clone())),
            );
        }
        for (index, mut caves, writes) in changes {
            let sections = &mut modules[index].1.sections;
            sections.append(&mut caves);
            for (pc, bytes) in writes.iter().filter(|(_, bytes)| !bytes.is_empty()) {
                target(sections.iter_mut(), *pc, bytes.len())?.copy_from_slice(bytes);
            }
        }
        Ok(applied)
    }
}

/// Checks that added code overlaps no section.
fn free(modules: &[(String, Rpx)], base: u32, size: u32) -> Result<()> {
    let end = u64::from(base) + u64::from(size);
    for (name, module) in modules {
        for section in module
            .sections
            .iter()
            .filter(|s| s.is_loaded() && s.size != 0)
        {
            let start = u64::from(section.addr);
            let section_end = start + u64::from(section.size);
            if u64::from(base) < section_end && end > start {
                return Err(format!(
                    "added code {base:#x}..{end:#x} overlaps {name} section {} ({start:#x}..{section_end:#x})",
                    section.name
                ));
            }
        }
    }
    Ok(())
}

fn target<'s>(
    mut sections: impl Iterator<Item = &'s mut Section>,
    pc: u32,
    len: usize,
) -> Result<&'s mut [u8]> {
    let section = sections
        .find(|s| s.is_loaded() && s.contains(pc))
        .ok_or_else(|| format!("unmapped address {pc:#x}"))?;
    let offset = (pc - section.addr) as usize;
    let end = offset + len;
    let size = section.size as usize;
    let name = &section.name;
    section
        .data
        .get_mut(offset..end)
        .filter(|_| end <= size)
        .ok_or_else(|| format!("write at {pc:#x} exceeds backed section {name}"))
}

/// A line that puts something at an address.
struct Write<'a> {
    group: usize,
    /// The number and the text of the whole line, for an error.
    line: (usize, &'a str),
    pc: u32,
    text: &'a str,
}

/// A name for a value. Each is checked, so that one that nothing uses cannot hide a mistake.
struct Constant<'a> {
    group: usize,
    line: (usize, &'a str),
    value: &'a str,
}

/// The groups that match one module, laid out one after the other.
#[derive(Default)]
struct Layout<'a> {
    /// The lowest address of any code.
    lowest: u32,
    symbols: Symbols<'a>,
    constants: Vec<Constant<'a>>,
    writes: Vec<Write<'a>>,
    caves: Vec<Section>,
}

/// Where the lines of a group go.
#[derive(Default)]
struct Cursor<'a> {
    next: Option<u32>,
    base: Option<u32>,
    cave: u32,
    in_cave: bool,
    /// Labels that wait for the next line, which can go to an aligned address.
    labels: Vec<&'a str>,
}

const OVERFLOW: &str = "patch address overflow";

/// Added code starts on a page of its own.
fn page(end: u64) -> Result<u32> {
    u32::try_from((end + 4095) & !4095).map_err(|_too_large| OVERFLOW.into())
}

fn preset_name(s: &str) -> bool {
    !s.is_empty() && s.chars().all(|c| c.is_ascii_alphanumeric() || c == '_')
}

fn identifier(s: &str) -> bool {
    s.starts_with(|c: char| c.is_ascii_alphabetic() || c == '_')
        && s.chars()
            .all(|c| c.is_ascii_alphanumeric() || matches!(c, '_' | '.'))
}

impl<'a> Layout<'a> {
    /// Returns the address and the size of the code that the group adds.
    fn group(&mut self, group: &'a Group, end: u64) -> Result<Option<(u32, u32)>> {
        let index = self.symbols.presets.len();
        self.symbols.presets.push([&group.presets, &group.common]);
        // A constant can be an address in the added code, so where that is comes first.
        let (sizes, lines): (Vec<_>, Vec<_>) = group.lines.iter().partition(|(_, line)| {
            assignment(line).is_some_and(|(key, _)| key.eq_ignore_ascii_case("codeCaveSize"))
        });
        for (n, line) in sizes {
            self.cave(line, index, end)
                .map_err(|e| group.error((*n, line), e))?;
        }
        let mut cursor = Cursor::default();
        for (n, line) in lines {
            self.line(line, *n, index, end, &mut cursor)
                .map_err(|e| group.error((*n, line), e))?;
        }
        let next = cursor.next.unwrap_or_default();
        self.settle(&mut cursor, next);
        Ok(match self.symbols.caves.get(&index) {
            Some(&cave) => Some(cave),
            None => cursor.base.map(|base| (base, cursor.cave - base)),
        }
        .filter(|&(_, size)| size != 0))
    }

    fn line(
        &mut self,
        line: &'a str,
        n: usize,
        group: usize,
        end: u64,
        cursor: &mut Cursor<'a>,
    ) -> Result<()> {
        let place = Place { group, pc: None };
        let mut text = line;
        let mut explicit = None;
        if let Some((key, value)) = assignment(line) {
            if key.eq_ignore_ascii_case(".origin") {
                self.settle(cursor, cursor.next.unwrap_or_default());
                cursor.in_cave = value.eq_ignore_ascii_case("codecave");
                cursor.next = Some(if !cursor.in_cave {
                    self.symbols.address(value, place)?
                } else if self.symbols.caves.contains_key(&group) {
                    return Err("codeCaveSize and .origin = codecave cannot be combined".into());
                } else {
                    if cursor.base.is_none() {
                        cursor.cave = page(end)?;
                        cursor.base = Some(cursor.cave);
                    }
                    cursor.cave
                });
                return Ok(());
            }
            if identifier(key) {
                self.constants.push(Constant {
                    group,
                    line: (n, line),
                    value,
                });
                return self.symbols.constant(key, value, group);
            }
            if key.starts_with(|c: char| c.is_ascii_digit() || matches!(c, '$' | '(')) {
                explicit = Some(self.symbols.address(key, place)?);
                text = value;
            }
        }
        if let Some(label) = text.strip_suffix(':').map(str::trim_end)
            && !label.contains('"')
        {
            if !identifier(label) {
                return Err("invalid label".into());
            }
            match explicit {
                Some(address) => {
                    self.symbols.label(label)?;
                    self.symbols.settle(label, address);
                }
                None => {
                    let next = cursor
                        .next
                        .ok_or("expected an address or .origin before a label")?;
                    self.symbols.label(label)?;
                    cursor.labels.push(label);
                    // No line is aligned to more than 8, so none can move it.
                    if next % 8 == 0 {
                        self.settle(cursor, next);
                    }
                }
            }
            return Ok(());
        }
        let start = explicit
            .or(cursor.next)
            .ok_or("expected an address or .origin")?;
        let (size, align) = self.size(text, start, group)?;
        // As in Cemu, a line moves to a multiple of its size, except one with its own address.
        let pc = match explicit {
            Some(address) => address,
            None => start.checked_next_multiple_of(align).ok_or(OVERFLOW)?,
        };
        self.writes.push(Write {
            group,
            line: (n, line),
            pc,
            text,
        });
        if explicit.is_none() {
            self.settle(cursor, pc);
            let next = pc.checked_add(size).ok_or(OVERFLOW)?;
            cursor.next = Some(next);
            if cursor.in_cave {
                cursor.cave = next;
            }
        }
        Ok(())
    }

    /// Gives the waiting labels their address.
    fn settle(&mut self, cursor: &mut Cursor<'a>, address: u32) {
        for label in cursor.labels.drain(..) {
            self.symbols.settle(label, address);
        }
    }

    /// Makes room for the added code of a group that names its size.
    fn cave(&mut self, line: &'a str, group: usize, end: u64) -> Result<()> {
        let (_, value) = assignment(line).ok_or("expected a size")?;
        let size = self.symbols.address(value, Place { group, pc: None })?;
        if size > 0x0100_0000 || self.symbols.caves.contains_key(&group) {
            return Err("invalid codeCaveSize".into());
        }
        let base = page(end)?;
        base.checked_add(size).ok_or(OVERFLOW)?;
        // An address below the size counts from the base, so no real address can be that low.
        if self.lowest < size {
            return Err("codeCaveSize reaches the addresses of the game".into());
        }
        self.symbols.caves.insert(group, (base, size));
        Ok(())
    }

    /// The number of bytes that a line takes at an address, and its alignment.
    fn size(&self, text: &'a str, pc: u32, group: usize) -> Result<(u32, u32)> {
        let (op, args) = parts(text);
        let Some(data) = Data::find(op) else {
            return Ok((4, 4));
        };
        if data == Data::Align {
            return Ok((padding(args, pc, &self.symbols, group)?, 1));
        }
        let mut size = 0;
        for item in operands(args) {
            size += if data == Data::Byte && item.starts_with('"') {
                string(item)?.len()
            } else {
                data.size() as usize
            };
        }
        Ok((
            u32::try_from(size).map_err(|_too_large| "too much data")?,
            data.size(),
        ))
    }
}

#[derive(Clone, Copy, PartialEq)]
enum Data {
    Float,
    Double,
    Word,
    Half,
    Byte,
    Align,
}

impl Data {
    fn find(op: &str) -> Option<Self> {
        Some(match op.to_ascii_lowercase().as_str() {
            ".float" => Self::Float,
            ".double" => Self::Double,
            ".int" | ".uint" | ".ptr" | ".long" | ".u32" => Self::Word,
            ".short" | ".word" | ".u16" => Self::Half,
            ".byte" | ".string" | ".char" | ".u8" => Self::Byte,
            ".align" => Self::Align,
            _ => return None,
        })
    }

    fn size(self) -> u32 {
        match self {
            Self::Double => 8,
            Self::Float | Self::Word => 4,
            Self::Half => 2,
            Self::Byte | Self::Align => 1,
        }
    }
}

/// The bytes up to a multiple of what `.align` names.
fn padding<'a>(args: &'a str, pc: u32, symbols: &Symbols<'a>, group: usize) -> Result<u32> {
    let align = symbols.integer(args, Place { group, pc: None })?;
    match u32::try_from(align) {
        // At the end of the address space the next multiple is 2^32.
        Ok(align @ 1..=255) => {
            Ok((u64::from(pc).next_multiple_of(align.into()) - u64::from(pc)) as u32)
        }
        _ => Err("an alignment is a number from 1 to 255".into()),
    }
}

fn parts(text: &str) -> (&str, &str) {
    let (op, args) = text.split_once(char::is_whitespace).unwrap_or((text, ""));
    (op, args.trim())
}

/// Splits at the commas outside of strings. An empty text has no operands.
fn operands(args: &str) -> Vec<&str> {
    let (mut quoted, mut escaped) = (false, false);
    let split = args.split(|c| {
        let ends = c == ',' && !quoted;
        quoted ^= c == '"' && !escaped;
        escaped = c == '\\' && !escaped;
        ends
    });
    if args.is_empty() {
        Vec::new()
    } else {
        split.map(str::trim).collect()
    }
}

fn string(value: &str) -> Result<Vec<u8>> {
    let body = value
        .strip_prefix('"')
        .and_then(|v| v.strip_suffix('"'))
        .ok_or("expected quoted string")?;
    let mut bytes = body.bytes();
    let mut out = Vec::new();
    while let Some(b) = bytes.next() {
        out.push(match b {
            b'"' => return Err("unexpected quote".into()),
            b'\\' => match bytes.next() {
                Some(b'n') => b'\n',
                Some(b't') => b'\t',
                Some(b'r') => b'\r',
                Some(b'0') => 0,
                Some(c @ (b'"' | b'\\')) => c,
                _ => return Err("invalid string escape".into()),
            },
            _ => b,
        });
    }
    out.push(0);
    Ok(out)
}

fn encode(write: &Write<'_>, symbols: &Symbols<'_>) -> Result<Vec<u8>> {
    let &Write {
        group, pc, text, ..
    } = write;
    let place = Place {
        group,
        pc: Some(pc),
    };
    let word = |text| {
        let value = symbols.integer(text, place)?;
        match i32::try_from(value)
            .map(|value| value as u32)
            .or_else(|_| u32::try_from(value))
        {
            Ok(value) => Ok(value.to_be_bytes().to_vec()),
            Err(_) => Err(format!("{text} does not fit in 32 bits")),
        }
    };
    if text.starts_with(|c: char| c.is_ascii_digit() || matches!(c, '$' | '(')) {
        return word(text);
    }
    let (op, args) = parts(text);
    let Some(data) = Data::find(op) else {
        return Ok(assembler::assemble(op, args, pc, symbols, group)?
            .to_be_bytes()
            .to_vec());
    };
    if data == Data::Align {
        return Ok(vec![0; padding(args, pc, symbols, group)? as usize]);
    }
    let items = operands(args);
    if items.is_empty() {
        return Err(format!("{op} needs a value"));
    }
    let mut bytes = Vec::new();
    for item in items {
        let small = |bits: u32| {
            let value = symbols.integer(item, place)?;
            if value < -(1 << (bits - 1)) || value >= 1 << bits {
                return Err(format!("{item} does not fit in {bits} bits"));
            }
            Ok(value)
        };
        bytes.extend(match data {
            Data::Byte if item.starts_with('"') => string(item)?,
            Data::Byte => vec![small(8)? as u8],
            Data::Half => (small(16)? as u16).to_be_bytes().to_vec(),
            Data::Double => symbols.value(item, place)?.to_be_bytes().to_vec(),
            Data::Float => {
                let value = symbols.value(item, place)? as f32;
                if !value.is_finite() {
                    return Err(format!("{item} does not fit in a float"));
                }
                value.to_be_bytes().to_vec()
            }
            _ => word(item)?,
        });
    }
    Ok(bytes)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{emit, ppc};

    fn apply(source: &str, rpx: &mut Rpx) -> Result<(), String> {
        let patch = read("test.asm", source)?;
        let mut modules = [("test".into(), std::mem::replace(rpx, image()))];
        let result = patch.apply(&mut modules).map(|_| ());
        let [(_, module)] = modules;
        *rpx = module;
        result
    }

    fn read(file: &str, source: &str) -> Result<Patch> {
        Patch::parse(file, source, &BTreeMap::new())
    }

    fn image() -> Rpx {
        Rpx::from_code(0x1000, 0x1000, &[0; 16])
    }
    fn patch(body: &str, rpx: &mut Rpx) -> Result<(), String> {
        apply(&format!("[test]\nmoduleMatches=0\n{body}"), rpx)
    }

    #[test]
    fn matches_original_checksum_and_skips_other_groups() {
        let mut r = image();
        r.patch_checksum = 0xabcd;
        apply("[skip]\nmoduleMatches=dead\n0x1 = unsupported\n[hit]\nmoduleMatches=0x12, ABCD\n0x1000 = 0x60000000",&mut r).unwrap();
        assert_eq!(&r.sections[0].data[..4], &0x60000000u32.to_be_bytes());
        for body in ["0x1000 = nop", ".origin = codecave"] {
            assert!(
                apply(&format!("[bad]\n{body}"), &mut r)
                    .unwrap_err()
                    .contains("moduleMatches")
            );
        }
    }

    #[test]
    fn directives_and_presets_are_big_endian() {
        let mut r = image();
        patch(
            r#"$v = 7
.origin = 0x1000
.int -2
.uint 0xfedcba98
.short 0x1234
.byte $v + 1
.float 1.5
.double -2
.string "a#;=\n\t\"\\", $v ; comment
.byte $v # comment"#,
            &mut r,
        )
        .unwrap();
        // Each value is at a multiple of its size, as in Cemu.
        let expected = b"\xff\xff\xff\xfe\xfe\xdc\xba\x98\x12\x34\x08\0\x3f\xc0\0\0\xc0\0\0\0\0\0\0\0a#;=\n\t\"\\\0\x07\x07";
        assert_eq!(&r.sections[0].data[..expected.len()], expected);
    }

    #[test]
    fn encodes_register_fields_immediates_and_branches() {
        let mut r = image();
        patch("$v=0x12348000\n.origin=0x1000\nstart:\nbeq end\nmflr r5\nmtlr r5\nlis r3,$v@ha\nlwz r4,$v@l(r3)\nfmuls f1,f2,f3\nmr r4,r5\nend:\nbne start",&mut r).unwrap();
        let words: Vec<_> = r.sections[0]
            .data
            .as_chunks::<4>()
            .0
            .iter()
            .map(|&b| u32::from_be_bytes(b))
            .collect();
        assert_eq!(ppc::mflr(words[1]), Some(5));
        assert_eq!(ppc::mtlr(words[2]), Some(5));
        assert_eq!(
            &words[..8],
            &[
                0x4182001c, 0x7ca802a6, 0x7ca803a6, 0x3c601235, 0x80838000, 0xec2200f2, 0x7ca42b78,
                0x4082ffe4
            ]
        );
    }

    #[test]
    fn cave_branches_survive_analysis_and_emission() {
        let mut r = image();
        r.add_data(0x2800, &[0]);
        patch(
            "0x1000 = b _cave\n0x1004 = blr\n.origin=codecave\n_cave:\nli r3,42\nb 0x1004",
            &mut r,
        )
        .unwrap();
        let cave = &r.sections[2];
        assert!(cave.is_loaded() && cave.is_code());
        assert_eq!(cave.addr, 0x2000);
        assert_eq!(cave.data, [0x38, 0x60, 0, 42, 0x4b, 0xff, 0xf0, 0]);
        assert_eq!(&r.sections[0].data[..4], &[0x48, 0, 0x10, 0]);
        let (entries, ir) = emit::emit_image(&r);
        assert_eq!(entries, [0x1000]);
        crate::tests::run_ir(
            &(crate::emit_llvm::header(false) + &ir),
            "int main() { PPCContext c = {}; fn_00001000(&c); return c.r[3] != 42; }",
        );
    }

    #[test]
    fn cave_stays_in_code_region_and_rejects_section_overlap() {
        let mut r = Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4e80_0020; 16]);
        r.add_data(0x1000_0000, &[0; 0x100]);
        patch(
            "0x02000000 = bl _cave\n.origin=codecave\n_cave:\nblr",
            &mut r,
        )
        .unwrap();
        let cave = &r.sections[2];
        assert_eq!(cave.addr, 0x0200_1000);
        assert!(cave.addr < 0x1000_0000);

        let mut tight = Rpx::from_code(0x0200_0000, 0x0200_0000, &[0x4e80_0020; 16]);
        tight.add_data(0x0200_1000, &[0; 0x100]);
        let err = patch(".origin=codecave\nblr", &mut tight).unwrap_err();
        assert!(err.contains("overlaps"), "{err}");
    }

    #[test]
    fn caves_do_not_overlap_other_modules_or_earlier_files() {
        let mut modules = [
            ("main".into(), image()),
            ("library".into(), Rpx::from_code(0x9000, 0x9000, &[0])),
        ];
        let patch = read("test.asm", "[all]\nmoduleMatches=0\n.origin=codecave\nblr").unwrap();
        patch.apply(&mut modules).unwrap();
        patch.apply(&mut modules).unwrap();
        assert_eq!(modules[0].1.sections[1].addr, 0xa000);
        assert_eq!(modules[1].1.sections[1].addr, 0xb000);
        assert_eq!(modules[0].1.sections[2].addr, 0xc000);
        assert_eq!(modules[1].1.sections[2].addr, 0xd000);
    }

    #[test]
    fn a_decimal_offset_is_not_made_negative() {
        for offset in ["65535", " 65535 ", "32768"] {
            let body = format!("0x1000=lwz r3,{offset}(r4)");
            let error = patch(&body, &mut image()).unwrap_err();
            assert!(error.contains("does not fit"), "{error}");
        }
        let mut r = image();
        patch(
            "$x=65535\n0x1000=lwz r3,$x(r4)\n0x1004=lwz r3,0xFFFF(r4)",
            &mut r,
        )
        .unwrap();
        assert_eq!([word(&r, 0x1000), word(&r, 0x1004)], [0x8064_FFFF; 2]);
    }

    #[test]
    fn a_choice_gives_a_value_where_the_file_has_none() {
        let source = "$a=1\n[g]\nmoduleMatches=0\n$b=2\n0x1000 = .int $a, $b, $c*2\n0x100C = li r3,$d\n0x1010 = li r3,$65535";
        let chosen = [
            ("$a", "9"),
            ("$b", "9"),
            ("$c", "1.5"),
            ("$d", "65535"),
            ("$65535", "65535"),
        ]
        .map(|(name, value)| (name.to_string(), value.to_string()));
        let patch = Patch::parse("test.asm", source, &chosen.into()).unwrap();
        let mut modules = [("test".into(), image())];
        patch.apply(&mut modules).unwrap();
        let words = [0, 4, 8, 12, 16].map(|at| word(&modules[0].1, 0x1000 + at));
        assert_eq!(words, [1, 2, 3, 0x3860_FFFF, 0x3860_FFFF]);
        assert!(
            read("test.asm", source)
                .unwrap()
                .apply(&mut modules)
                .unwrap_err()
                .contains("$c")
        );
    }

    #[test]
    fn inherited_presets_use_local_overrides_and_context_arithmetic() {
        let mut r = image();
        apply(
            "$w=2560
$h=1080
$a=16
$b=$a*2
[one]
moduleMatches=0
.origin=0x1000
.float ($w/$h)/(16/9)
.int -($b+2*3)/2
.double 1e-2 + 1/2
[two]
moduleMatches=0
$a=4
.origin=0x1000+($b*2)
.uint $b+1
.short +($a*3)
.byte 7/2",
            &mut r,
        )
        .unwrap();
        let data = &r.sections[0].data;
        assert_eq!(&data[..4], &(4f32 / 3.).to_be_bytes());
        assert_eq!(&data[4..8], &(-19i32).to_be_bytes());
        assert_eq!(&data[8..16], &0.51f64.to_be_bytes());
        assert_eq!(&data[16..23], &[0, 0, 0, 9, 0, 12, 3]);
    }

    #[test]
    fn compare_fields_and_link_and_count_branches() {
        let mut r = image();
        patch(
            ".origin=0x1000
start:
cmpwi cr2,r3,-1
cmplwi cr7,r4,5
cmpw cr1,r5,r6
bctrl
blrl
bdnz start+4
lwz r3,(2+3)*4(r1)",
            &mut r,
        )
        .unwrap();
        let words = [
            0x2d03ffffu32,
            0x2b840005,
            0x7c853000,
            0x4e800421,
            0x4e800021,
            0x4200fff0,
            0x80610014,
        ];
        assert_eq!(
            &r.sections[0].data[..28],
            words.map(u32::to_be_bytes).as_flattened()
        );
    }

    #[test]
    fn chained_operands_keep_bit_patterns_and_signed_zero() {
        let mut r = image();
        patch(
            "$a=0x12348000
$b=$a@l
$c=$b
$reg=r3
$d=$reg
.origin=0x1000
li $d,$c
.float -0.0
.double -(0/2)",
            &mut r,
        )
        .unwrap();
        assert_eq!(
            &r.sections[0].data[..16],
            &[
                0x38, 0x60, 0x80, 0, 0x80, 0, 0, 0, 0x80, 0, 0, 0, 0, 0, 0, 0
            ]
        );
    }

    #[test]
    fn rejects_cycles_duplicates_and_bad_expressions() {
        assert!(
            patch("$a=$b\n$b=$a\n0x1000=.int $a", &mut image())
                .unwrap_err()
                .contains("cycle")
        );
        assert!(read("test.asm", "$a=1\n$a=2\n[g]").is_err());
        for body in [
            "$a=1\n$a=2",
            "0x1000=.float 1/0",
            "0x1000=.double 1e309",
            "0x1000=.float 1e40",
            "0x1000=.int 1/(2-2)",
            "0x1000=.int 9223372036854775807*2",
            "0x1000=cmpwi cr8,r1,1",
            "0x1000=cmpw cr+1,r1,r2",
            "0x1000=bdnz 0x9000",
            "0x1000=bdnz 0x1002",
        ] {
            assert!(patch(body, &mut image()).is_err(), "{body}");
        }
    }

    #[test]
    fn rejects_bad_writes_and_operands() {
        for body in [
            "0x103e = .uint 4",
            "0x1040 = nop",
            "nop",
            "0x1000 = bad",
            "0x1000 = b absent",
            "0x1000 = b 0x1002",
            "0x1000 = bl 0x2001000",
            "0x1000 = bge 0x9000",
            "0x1000 = li r0,32768",
            "0x1000 = ori r1,r2,-1",
            "0x1000 = .byte 256",
            "0x1000 = .string \"bad",
            "0x1000 = lwz r32,0(r1)",
        ] {
            assert!(patch(body, &mut image()).is_err(), "{body}");
        }
        let mut r = image();
        r.sections[0].data.clear();
        assert!(patch("0x1000 = nop", &mut r).is_err());
    }

    /// `word text`, for an instruction that can be at any address.
    fn encodings() -> impl Iterator<Item = (u32, &'static str)> {
        include_str!("cemu_patch/encodings.txt")
            .lines()
            .map(|line| {
                let (word, text) = line.split_once(' ').unwrap();
                (u32::from_str_radix(word, 16).unwrap(), text)
            })
    }

    fn assemble(text: &str) -> Result<u32> {
        let (op, args) = parts(text);
        let mut symbols = Symbols::default();
        let none = HashMap::new();
        symbols.presets.push([&none, &none]);
        assembler::assemble(op, args, 0x0400_0000, &symbols, 0)
    }

    #[test]
    fn instructions_have_the_words_of_the_devkitppc_assembler() {
        let mut names = std::collections::BTreeSet::new();
        for (word, text) in encodings() {
            assert_eq!(
                assemble(text).map(|w| format!("{w:08x}")),
                Ok(format!("{word:08x}")),
                "{text}"
            );
            assert_eq!(assemble(&text.to_ascii_uppercase()), Ok(word), "{text}");
            names.insert(parts(text).0);
        }
        for name in assembler::names() {
            // An absolute branch is encoded as a relative one.
            assert!(
                matches!(name.as_str(), "ba" | "bla") || names.contains(name.as_str()),
                "{name}"
            );
        }
        for (text, same) in [
            ("ba .+8", "b .+8"),
            ("bla .-8", "bl .-8"),
            ("fcmpu f1,f2", "fcmpu cr0,f1,f2"),
            ("lwz r3, 0xFFF8(r4)", "lwz r3,-8(r4)"),
            ("lwz r3, (2+3)*4(r1)", "lwz r3,20(r1)"),
        ] {
            assert_eq!(assemble(text).unwrap(), assemble(same).unwrap(), "{text}");
        }
    }

    /// Runs where devkitPPC is installed, to check the list itself.
    #[test]
    fn the_devkitppc_assembler_still_gives_the_same_words() {
        let dir = std::env::temp_dir().join(format!("rpx-encodings-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let source: String = encodings().map(|(_, text)| format!("\t{text}\n")).collect();
        std::fs::write(dir.join("list.s"), source).unwrap();
        let run = |program: &str, args: &[&str]| {
            std::process::Command::new(program)
                .args(args)
                .current_dir(&dir)
                .status()
        };
        let assembled = run(
            "powerpc-eabi-as",
            &["-m750cl", "-mregnames", "-o", "list.o", "list.s"],
        );
        match assembled {
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => {
                // NotFound can also mean the assembler's interpreter is missing.
                let path = std::env::var_os("PATH").unwrap_or_default();
                let exe = format!("powerpc-eabi-as{}", std::env::consts::EXE_SUFFIX);
                assert!(
                    !std::env::split_paths(&path).any(|dir| dir.join(&exe).is_file()),
                    "powerpc-eabi-as is on PATH but could not start: {error}"
                );
                println!("skipped: powerpc-eabi-as is not installed");
            }
            result => {
                assert!(result.expect("could not run powerpc-eabi-as").success());
                let copy = ["-O", "binary", "-j", ".text", "list.o", "list.bin"];
                assert!(run("powerpc-eabi-objcopy", &copy).unwrap().success());
                let words = std::fs::read(dir.join("list.bin")).unwrap();
                let expected: Vec<u8> = encodings()
                    .flat_map(|(word, _)| word.to_be_bytes())
                    .collect();
                assert!(words == expected);
            }
        }
        std::fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn the_compiler_translates_every_instruction() {
        for (word, text) in encodings() {
            let next = matches!(ppc::flow(word, 0x0400_0000), ppc::Flow::Next);
            assert!(!next || crate::emit_llvm::supports(word), "{text}");
        }
    }

    #[test]
    fn refuses_operands_that_do_not_exist_or_fit() {
        for text in [
            "add r1,r2",
            "add r1,r2,r3,r4",
            "add r1,r2,r32",
            "add r1,r2,f3",
            "add r1,r2,3",
            "add+ r1,r2,r3",
            "crxor+ 0,0,0",
            "blr+",
            "bctr-",
            "lwzu r3,4(r3)",
            "lwzu r3,4(r0)",
            "stwu r3,4(r0)",
            "lfsu f3,4(r0)",
            "nop r1",
            "li r3,-32769",
            "li r3,32768",
            "li r3,0x10000",
            "ori r3,r3,65536",
            "subi r3,r3,32769",
            "cmpwi cr8,r3,0",
            "slwi r3,r3,32",
            "srwi r3,r3,-1",
            "rlwinm r3,r3,0,0,32",
            "crxor 32,0,0",
            "crxor 4*cr8+eq,0,0",
            "crxor 4*cr7+eq+lt+31,0,0",
            "lwz r3,8",
            "lwz r3,8(f1)",
            "lwz r3,8(r1) r2",
            "blr. ",
            "beq .+32768",
            "beq .-32772",
            "b .+33554432",
            "bla .-33554436",
            "b .+2",
            "blt cr8,.+8",
            "fmr f1,f2,f3",
            "lwzz r3,8(r1)",
        ] {
            assert!(assemble(text).is_err(), "{text}");
        }
    }

    fn word(rpx: &Rpx, addr: u32) -> u32 {
        let section = rpx.sections.iter().find(|s| s.contains(addr)).unwrap();
        let at = (addr - section.addr) as usize;
        u32::from_be_bytes(section.data[at..at + 4].try_into().unwrap())
    }

    #[test]
    fn groups_and_files_of_a_pack_share_names() {
        let shared = "[code]\nmoduleMatches=1,2\n.origin=codecave\n_shared:\nlis r3,_value@ha+4\nblr\nstep = $n*2";
        let hooks = "[v1]\nmoduleMatches=1\n0x1000 = bla _shared\n0x1004 = .int step\n_value = 0x10007FFE\n[v2]\nmoduleMatches=2\n0x1008 = ba _shared\n_value = 0x20000000";
        let mut pack = read("a.asm", &format!("$n=4\n{shared}")).unwrap();
        pack.join(read("b.asm", &format!("$n=5\n{hooks}")).unwrap());
        for (checksum, at, branch, high) in [
            (1, 0x1000, 0x4800_1001, 0x3C60_1001),
            (2, 0x1008, 0x4800_0FF8, 0x3C60_2000),
        ] {
            let mut modules = [("test".into(), image())];
            modules[0].1.patch_checksum = checksum;
            assert_eq!(pack.apply(&mut modules).unwrap().len(), 2);
            assert_eq!(word(&modules[0].1, at), branch);
            // The modifier is for the whole expression, and a preset belongs to its file.
            assert_eq!(word(&modules[0].1, 0x2000), high);
            assert_eq!(
                word(&modules[0].1, 0x1004),
                if checksum == 1 { 8 } else { 0 }
            );
        }
        for second in ["_shared = 4", "0x1000 = _shared:"] {
            let twice = format!("{shared}\n[again]\nmoduleMatches=1\n{second}");
            let mut modules = [("test".into(), image())];
            modules[0].1.patch_checksum = 1;
            let error = read("a.asm", &twice)
                .unwrap()
                .apply(&mut modules)
                .unwrap_err();
            assert!(
                error.contains("a.asm [again] line 10") && error.contains("defined twice"),
                "{error}"
            );
        }
    }

    #[test]
    fn older_packs_count_added_code_from_zero() {
        let mut r = image();
        patch(
            "codeCaveSize = 0x20\n_fps = 0x00000000\n_float = 0x00000010\n_data = 0x1020
0x00000000 = lis r3,_float@h
0x00000004 = lfs f1,_float@l(r3)
0x00000008 = blr
0x00000010 = .float 60
0x1000 = bla _fps
0x1004 = .uint _data, _float, 0
0x1010 = 1
0x1014 = .int 0x1F",
            &mut r,
        )
        .unwrap();
        assert_eq!((r.sections[1].addr, r.sections[1].size), (0x2000, 0x20));
        assert_eq!(word(&r, 0x1000), 0x4800_1001);
        assert_eq!([word(&r, 0x1004), word(&r, 0x1008)], [0x1020, 0x2010]);
        // Only a name or an address is in the added code, not every small number.
        assert_eq!(
            [0x100C, 0x1010, 0x1014].map(|at| word(&r, at)),
            [0, 1, 0x1F]
        );
        assert_eq!(
            [word(&r, 0x2000), word(&r, 0x2004)],
            [0x3C60_0000, 0xC023_2010]
        );
        assert_eq!(word(&r, 0x2010), 60f32.to_bits());
        for body in [
            "codeCaveSize=0x20\n.origin=codecave\nnop",
            "codeCaveSize=4\n0x4=nop",
            "codeCaveSize=-1",
        ] {
            assert!(patch(body, &mut image()).is_err(), "{body}");
        }
    }

    #[test]
    fn the_end_of_the_address_space_is_no_place_for_more() {
        let last = || Rpx::from_code(0xFFFF_F000, 0xFFFF_F000, &[0; 0x400]);
        let mut r = last();
        patch("0xFFFFFFFC = nop", &mut r).unwrap();
        assert_eq!(word(&r, 0xFFFF_FFFC), 0x6000_0000);
        for body in [
            ".origin=0xFFFFFFFF\n.align 4",
            ".origin=0xFFFFFFFF\nnop",
            ".origin=codecave\nnop",
            "codeCaveSize=4\n0=nop",
        ] {
            let error = patch(body, &mut last()).unwrap_err();
            assert!(error.contains("overflow"), "{error}");
        }
        let mut before = Rpx::from_code(0xFFFF_E000, 0xFFFF_E000, &[0; 0x400]);
        let error = patch("codeCaveSize=8192\n0x1000=blr", &mut before).unwrap_err();
        assert!(error.contains("overflow"), "{error}");
    }

    #[test]
    fn labels_stick_to_the_aligned_line_after_them() {
        let mut r = image();
        patch(
            ".origin=0x1000\nstart:\n.byte 1\ncode:\nnop\n.byte 2,3\nend:\n.align 8\nafter:\n.uint start,code,end,after\nlast:\n.origin=0x1030\nb last\nb .",
            &mut r,
        )
        .unwrap();
        assert_eq!(word(&r, 0x1000), 0x0100_0000);
        assert_eq!(
            [word(&r, 0x1004), word(&r, 0x1008)],
            [0x6000_0000, 0x0203_0000]
        );
        let labels = [0x1010, 0x1014, 0x1018, 0x101C].map(|at| word(&r, at));
        assert_eq!(labels, [0x1000, 0x1004, 0x100A, 0x1010]);
        assert_eq!(
            [word(&r, 0x1030), word(&r, 0x1034)],
            [0x4BFF_FFF0, 0x4800_0000]
        );
    }

    #[test]
    fn a_label_has_no_address_before_the_line_that_can_move_it() {
        let mut r = image();
        for (before, line) in [
            (".byte 1", "(here+8) = .byte 7"),
            (".byte 1\nother=here", "(other+8) = .byte 7"),
            ("nop", ".align here"),
        ] {
            let body = format!(".origin=0x1000\n{before}\nhere:\n{line}\nnop");
            let error = patch(&body, &mut r).unwrap_err();
            assert!(error.contains("\"here\""), "{error}");
        }
        let body =
            ".origin=0x1000\nhere:\n(here+8) = .byte 7\n.byte 1\nthere:\nnop\n(there+8) = .byte 9";
        patch(body, &mut r).unwrap();
        let words = [4, 8, 12].map(|at| word(&r, 0x1000 + at));
        assert_eq!(words, [0x6000_0000, 0x0700_0000, 0x0900_0000]);
    }

    #[test]
    fn the_size_of_the_added_code_counts_for_the_whole_group() {
        let lines = ["codeCaveSize=8", "k=4", "(k+0)=.byte 7", "0x1008=.int k"];
        for at in 0..lines.len() {
            let mut lines = lines.to_vec();
            lines[..=at].rotate_left(1);
            let mut r = image();
            patch(&lines.join("\n"), &mut r).unwrap();
            let cave = r.sections[1].addr;
            assert_eq!(word(&r, cave + 4), 0x0700_0000, "{lines:?}");
            assert_eq!(word(&r, 0x1008), cave + 4, "{lines:?}");
        }
        for body in ["codeCaveSize=8\nk=4\ncodeCaveSize=8", "codeCaveSize=0x1001"] {
            let error = patch(body, &mut image()).unwrap_err();
            assert!(error.contains(": codeCaveSize"), "{error}");
        }
    }

    #[test]
    fn a_name_is_only_defined_once() {
        for second in ["a=2", "a:", "0x1004=a:"] {
            let body = format!(".origin=0x1001\na:\n{second}\nnop");
            let error = patch(&body, &mut image()).unwrap_err();
            assert!(
                error.contains(&format!("line 5: {second}: a is defined twice")),
                "{error}"
            );
        }
        for value in [".", ".+4", "(.)"] {
            let body = format!("$x={value}\n.origin=0x1000\nli r3,$x");
            let error = patch(&body, &mut image()).unwrap_err();
            assert!(error.contains("no current address"), "{error}");
        }
    }

    /// Random lines, the same ones in each run.
    struct Lines(u64);

    impl Lines {
        fn below(&mut self, n: usize) -> usize {
            self.0 ^= self.0 << 13;
            self.0 ^= self.0 >> 7;
            self.0 ^= self.0 << 17;
            (self.0 >> 11) as usize % n
        }

        fn pick<'a>(&mut self, words: &'a str) -> &'a str {
            let count = words.split(' ').count();
            words.split(' ').nth(self.below(count)).unwrap()
        }

        fn value(&mut self, depth: usize) -> String {
            if depth == 0 || self.below(3) == 0 {
                return self
                    .pick("a b c $x $y 0 4 8 0x1000 0x1008 1.5 a@ha b@l -1")
                    .into();
            }
            let (left, right) = (self.value(depth - 1), self.value(depth - 1));
            format!("({left}{}{right})", self.pick("+ - * / == != <= >= < >"))
        }

        fn line(&mut self) -> String {
            let name = self.pick("a b c $x $y");
            let value = self.value(2);
            match self.below(12) {
                0 => ".origin=codecave".into(),
                1 => format!(".origin=0x{:x}", 0x1000 + self.below(64)),
                2 => format!("codeCaveSize={}", self.pick("8 0x20 $x 0x4000")),
                3 | 4 => format!("{}:", self.pick("a b c")),
                5 => format!("{name}={value}"),
                6 => format!(".align {}", self.pick("1 4 8 16 a")),
                7 => self
                    .pick(".byte;1 .double;1 nop b;. ( = $x==1 0x1000=a: .string;\"=;\" é=1")
                    .replace(';', " "),
                8 => format!("li r3,{value}"),
                9 => format!("({value})=.byte 7"),
                10 => format!(".int {value}+."),
                _ => value,
            }
        }
    }

    /// A patch is applied as a whole or refused with its place, and an expression has one value at every line.
    #[test]
    fn random_patches_are_applied_whole_and_read_names_alike() {
        let blank = || Rpx::from_code(0x1000, 0x1000, &[0; 0x80]);
        let mut random = Lines(0x9E37_79B9_7F4A_7C15);
        let (mut applied, mut compared) = (0, 0);
        for _ in 0..100_000 {
            let probe = random.value(2);
            let mut lines: Vec<_> = (0..random.below(6)).map(|_| random.line()).collect();
            lines.insert(
                random.below(lines.len() + 1),
                format!("0x1180=.int {probe}"),
            );
            lines.push(format!("0x11F0=.int {probe}\n({probe})=.byte 0x55"));
            lines.insert(random.below(lines.len()), "[b]\nmoduleMatches=0".into());
            let source = format!("[a]\nmoduleMatches=0\n{}", lines.join("\n"));
            let mut r = blank();
            if let Err(error) = apply(&source, &mut r) {
                assert!(error.starts_with("test.asm "), "{error}\n{source}");
                assert_eq!(
                    (r.sections.len(), &r.sections[0].data),
                    (1, &blank().sections[0].data)
                );
                continue;
            }
            applied += 1;
            let value = word(&r, 0x1180);
            let written = r.sections.iter().find(|s| s.contains(value));
            // A small number can also be an address in the added code, and the byte can hit a probe.
            if value < 0x1000 || matches!(value, 0x1180..=0x1183 | 0x11F0..=0x11F3) {
                continue;
            }
            assert_eq!(value, word(&r, 0x11F0), "{source}");
            let written = written.map(|s| s.data[(value - s.addr) as usize]);
            assert_eq!(written, Some(0x55), "{source}");
            compared += 1;
        }
        assert!(applied > 1000 && compared > 500, "{applied} {compared}");
    }

    #[test]
    fn a_mistake_in_one_module_leaves_all_unchanged() {
        let mut modules = [("a".to_string(), image()), ("b".to_string(), image())];
        modules[1].1.patch_checksum = 1;
        let source = "[a]\nmoduleMatches=0\n0x1000=nop\n.origin=codecave\nnop\n[b]\nmoduleMatches=1\n0x1000=";
        let apply = |line: &str, modules: &mut _| {
            read("test.asm", &format!("{source}{line}"))
                .unwrap()
                .apply(modules)
        };
        assert!(apply("bad", &mut modules).is_err());
        for (_, module) in &modules {
            assert_eq!((module.sections.len(), word(module, 0x1000)), (1, 0));
        }
        apply("nop", &mut modules).unwrap();
        let sections = modules.each_ref().map(|(_, module)| module.sections.len());
        assert_eq!(sections, [2, 1]);
        assert_eq!(word(&modules[1].1, 0x1000), 0x6000_0000);
    }

    #[test]
    fn an_alignment_can_end_the_added_code() {
        let mut r = image();
        patch(".origin=codecave\nnop\n.align 4\nend:\n.align 4", &mut r).unwrap();
        assert_eq!(r.sections[1].size, 4);
    }

    #[test]
    fn a_mistake_in_a_setting_names_its_group() {
        for line in [
            "moduleMatches=xyz",
            "moduleMatches==0",
            "modulematches 0",
            "$x=2",
            "$y=",
        ] {
            let source = format!("[one]\nmoduleMatches=0\n[two]\n$x=1\n{line}");
            let error = read("test.asm", &source).err().unwrap();
            assert!(
                error.starts_with(&format!("test.asm [two] line 5: {line}: ")),
                "{error}"
            );
        }
    }

    #[test]
    fn a_line_that_is_not_understood_changes_nothing_and_is_named() {
        for (line, reason) in [
            ("0x1004 = lwzz r3,8(r1)", "unknown instruction lwzz"),
            ("0x1004 = bl _gone", "\"_gone\""),
            ("0x1004 = li r3,70000", "does not fit"),
            ("0x1004 = .int 1 2", "unexpected"),
            ("0x1004 = nop nop", "takes 0 operands"),
            ("0x9000 = nop", "unmapped address 0x9000"),
            ("0x103E = .uint 4", "exceeds"),
            (".callback entry _start", "unknown instruction .callback"),
            ("_a: nop", ""),
            ("unused = missing", "\"missing\""),
            ("start:", "defined twice"),
            (".align 4096", "from 1 to 255"),
        ] {
            let mut r = image();
            let error = patch(
                &format!("0x1000 = nop\n.origin=0x1008\nstart:\n{line}\nend:"),
                &mut r,
            )
            .unwrap_err();
            assert!(
                error.starts_with(&format!("test.asm [test] line 6: {line}: ")),
                "{error}"
            );
            assert!(error.contains(reason), "{error}");
            assert!(
                r.sections.len() == 1 && r.sections[0].data.iter().all(|&byte| byte == 0),
                "{line}"
            );
        }
    }

    #[test]
    fn values_are_only_cut_where_they_are_used() {
        let mut r = image();
        patch(
            "$2on=1\n.origin=0x1000\n.int 1080/2160*100, ($2on==1)*0x4182000C + ($2on!=1)*5, 7-2-1\n.int (3>2)+(3>=3)+(2<3)+(2<=2)+(2<1)\n.long 0xFFFFFFFF\n.ptr -1\n.byte 0xFF, -128\n.short 65535\n(1==1)*2 + (1<=0)\n$2on==1\n(0x1028+(1==1)*4)=.int 3",
            &mut r,
        )
        .unwrap();
        let words = [0, 4, 8, 12, 16, 20, 24, 28, 32, 44].map(|at| word(&r, 0x1000 + at));
        assert_eq!(
            words,
            [
                50,
                0x4182_000C,
                4,
                4,
                u32::MAX,
                u32::MAX,
                0xFF80_FFFF,
                2,
                1,
                3
            ]
        );
        for body in [
            ".int 4294967296",
            ".short 65536",
            ".byte -129",
            ".int 1 = 1",
            ".int 1@xy",
            ".int 1@h+1@l",
            ".int .5.5",
            ".int nan",
            ".float inf",
            ".align 0",
            ".align 256",
            ".int",
        ] {
            assert!(
                patch(&format!("0x1000 = {body}"), &mut image()).is_err(),
                "{body}"
            );
        }
    }
}
