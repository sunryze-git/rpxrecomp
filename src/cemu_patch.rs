//! Cemu patch groups applied to linked modules before control-flow analysis.

use crate::rpx::{Rpx, Section};
use std::collections::HashMap;

type Result<T, E = String> = std::result::Result<T, E>;

pub struct Patch(Vec<Group>);

#[derive(Default)]
struct Group {
    name: String,
    checksums: Vec<u32>,
    lines: Vec<(usize, String)>,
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

impl Patch {
    pub fn parse(source: &str) -> Result<Self> {
        let mut groups = Vec::new();
        for (i, raw) in source.trim_start_matches('\u{feff}').lines().enumerate() {
            let line = uncomment(raw).trim();
            let n = i + 1;
            if line.is_empty() {
                continue;
            }
            if line.starts_with('[') {
                let name = line
                    .strip_prefix('[')
                    .and_then(|s| s.strip_suffix(']'))
                    .map(str::trim)
                    .filter(|s| !s.is_empty() && !s.contains(['[', ']']))
                    .ok_or_else(|| format!("line {n}: invalid group header"))?;
                groups.push(Group {
                    name: name.into(),
                    ..Group::default()
                });
                continue;
            }
            let group = groups
                .last_mut()
                .ok_or_else(|| format!("line {n}: expected [group]"))?;
            if let Some((key, value)) = line.split_once('=')
                && key.trim() == "moduleMatches"
            {
                for item in value.split(',') {
                    group.checksums.push(hex(item.trim()).ok_or_else(|| {
                        format!("line {n}: invalid moduleMatches checksum {item}")
                    })?);
                }
            } else {
                group.lines.push((n, line.into()));
            }
        }
        for g in &groups {
            if g.checksums.is_empty() && g.lines.iter().any(|(_, s)| !s.starts_with('$')) {
                return Err(format!("[{}] missing moduleMatches", g.name));
            }
        }
        Ok(Self(groups))
    }

    /// All modules share an address space, including caves from earlier patch files.
    pub fn apply(&self, modules: &mut [(String, Rpx)]) -> Result<Vec<(String, String)>> {
        let mut end = modules
            .iter()
            .flat_map(|(_, r)| &r.sections)
            .filter(|s| s.is_loaded() && s.is_code())
            .map(|s| u64::from(s.addr) + u64::from(s.size))
            .max()
            .unwrap_or(0);
        let mut applied = Vec::new();
        for index in 0..modules.len() {
            let checksum = modules[index].1.patch_checksum;
            for group in self.0.iter().filter(|g| g.checksums.contains(&checksum)) {
                let mut layout = Layout::default();
                for (n, line) in &group.lines {
                    layout.line(line, *n, end).map_err(|e| {
                        format!("{} [{}] line {n}: {e}", modules[index].0, group.name)
                    })?;
                }
                if let Some(base) = layout.base {
                    let size = layout.cave - base;
                    if size != 0 {
                        let cave_start = u64::from(base);
                        let cave_end = cave_start + u64::from(size);
                        for (other_name, other_rpx) in modules.iter() {
                            for s in &other_rpx.sections {
                                if !s.is_loaded() || s.size == 0 {
                                    continue;
                                }
                                let sec_start = u64::from(s.addr);
                                let sec_end = sec_start + u64::from(s.size);
                                if cave_start < sec_end && cave_end > sec_start {
                                    return Err(format!(
                                        "{} [{}]: codecave {base:#x}..{cave_end:#x} overlaps {other_name} section {} ({sec_start:#x}..{sec_end:#x})",
                                        modules[index].0, group.name, s.name
                                    ));
                                }
                            }
                        }
                        modules[index].1.sections.push(Section::codecave(base, size));
                        end = cave_end;
                    }
                }
                for (n, pc, text) in layout.writes {
                    encode(text, pc, &layout.symbols)
                        .and_then(|data| write(&mut modules[index].1, pc, &data))
                        .map_err(|e| {
                            format!("{} [{}] line {n}: {e}", modules[index].0, group.name)
                        })?;
                }
                applied.push((modules[index].0.clone(), group.name.clone()));
            }
        }
        Ok(applied)
    }
}

fn write(rpx: &mut Rpx, pc: u32, data: &[u8]) -> Result<()> {
    let section = rpx
        .sections
        .iter_mut()
        .find(|s| s.is_loaded() && s.contains(pc))
        .ok_or_else(|| format!("unmapped address {pc:#x}"))?;
    let offset = (pc - section.addr) as usize;
    let end = offset + data.len();
    let dst = section
        .data
        .get_mut(offset..end)
        .filter(|_| end <= section.size as usize)
        .ok_or_else(|| format!("write at {pc:#x} exceeds backed section {}", section.name))?;
    dst.copy_from_slice(data);
    Ok(())
}

#[derive(Default)]
struct Layout<'a> {
    symbols: Symbols<'a>,
    writes: Vec<(usize, u32, &'a str)>,
    cursor: Option<u32>,
    base: Option<u32>,
    cave: u32,
    in_cave: bool,
}

fn identifier(s: &str) -> bool {
    s.starts_with(|c: char| c.is_ascii_alphabetic() || c == '_')
        && s.chars().all(|c| c.is_ascii_alphanumeric() || c == '_')
}

impl<'a> Layout<'a> {
    fn line(&mut self, line: &'a str, n: usize, end: u64) -> Result<()> {
        let mut text = line;
        let mut explicit = None;
        if let Some((key, value)) = line.split_once('=')
            && !key.contains('"')
        {
            let key = key.trim();
            let value = value.trim();
            if key == ".origin" {
                self.in_cave = value == "codecave";
                self.cursor = Some(if self.in_cave {
                    if self.base.is_none() {
                        self.cave = u32::try_from((end + 4095) & !4095)
                            .map_err(|_| "codecave address overflow")?;
                        self.base = Some(self.cave);
                    }
                    self.cave
                } else {
                    self.symbols.address(value)?
                });
                return Ok(());
            }
            if let Some(var) = key.strip_prefix('$') {
                if !identifier(var)
                    || value.is_empty()
                    || self.symbols.vars.insert(key, value).is_some()
                {
                    return Err(format!("invalid or duplicate preset {key}"));
                }
                return Ok(());
            }
            explicit = Some(self.symbols.address(key)?);
            text = value;
        }
        let pc = explicit
            .or(self.cursor)
            .ok_or("expected address or .origin")?;
        if let Some(label) = text.strip_suffix(':') {
            if !identifier(label) || self.symbols.labels.insert(label, pc).is_some() {
                return Err(format!("invalid or duplicate label {label}"));
            }
            return Ok(());
        }
        let (op, value) = parts(text);
        let size = match op {
            ".byte" => 1,
            ".short" => 2,
            ".double" => 8,
            ".string" => u32::try_from(string(self.symbols.sub(value))?.len())
                .map_err(|_| "string too long")?,
            _ => 4,
        };
        let next = pc.checked_add(size).ok_or("patch address overflow")?;
        self.writes.push((n, pc, text));
        if explicit.is_none() {
            self.cursor = Some(next);
            if self.in_cave {
                self.cave = next;
            }
        }
        Ok(())
    }
}

#[derive(Default)]
struct Symbols<'a> {
    vars: HashMap<&'a str, &'a str>,
    labels: HashMap<&'a str, u32>,
}

impl Symbols<'_> {
    fn sub<'a>(&'a self, s: &'a str) -> &'a str {
        self.vars.get(s).copied().unwrap_or(s)
    }

    fn address(&self, s: &str) -> Result<u32> {
        u32::try_from(self.number(s)?).map_err(|_| format!("address out of range: {s}"))
    }

    fn number(&self, s: &str) -> Result<i64> {
        let mut total = 0i64;
        let mut rest = s.trim();
        loop {
            let negative = rest.starts_with('-');
            rest = rest.strip_prefix(['+', '-']).unwrap_or(rest).trim_start();
            let i = rest.find(['+', '-']).unwrap_or(rest.len());
            let atom = rest[..i].trim();
            let (name, suffix) = atom.split_once('@').unwrap_or((atom, ""));
            let value = self.sub(name);
            let v = if let Some(addr) = self.labels.get(value) {
                i64::from(*addr)
            } else if value.starts_with("0x") || value.starts_with("0X") {
                i64::from(hex(value).ok_or_else(|| format!("invalid hex {value}"))?)
            } else {
                value
                    .parse::<i64>()
                    .map_err(|_| format!("unknown label or invalid value {value:?}"))?
            };
            let v = match suffix {
                "" => v,
                "l" | "h" | "ha" => {
                    let a = u32::try_from(v).map_err(|_| "address out of range")?;
                    i64::from(match suffix {
                        "l" => a & 65535,
                        "h" => a >> 16,
                        _ => a.wrapping_add(32768) >> 16,
                    })
                }
                _ => return Err(format!("unknown modifier @{suffix}")),
            };
            total = if negative {
                total.checked_sub(v)
            } else {
                total.checked_add(v)
            }
            .ok_or("expression overflow")?;
            rest = &rest[i..];
            if rest.is_empty() {
                return Ok(total);
            }
        }
    }
}

fn parts(text: &str) -> (&str, &str) {
    let (op, args) = text.split_once(char::is_whitespace).unwrap_or((text, ""));
    (op, args.trim())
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

fn encode(text: &str, pc: u32, s: &Symbols) -> Result<Vec<u8>> {
    let (op, args) = parts(text);
    let value = s.sub(args);
    let range = || format!("value out of range for {op}: {args}");
    let word = match op {
        ".string" => return string(value),
        ".float" => value.parse::<f32>().map_err(|_| range())?.to_bits(),
        ".double" => {
            return Ok(value
                .parse::<f64>()
                .map_err(|_| range())?
                .to_be_bytes()
                .to_vec());
        }
        ".int" => i32::try_from(s.number(args)?).map_err(|_| range())? as u32,
        ".uint" => s.address(args)?,
        ".byte" | ".short" => {
            let v = s.number(args)?;
            if op == ".byte" && (-128..=255).contains(&v) {
                return Ok(vec![v as u8]);
            }
            if op == ".short" && (-32768..=65535).contains(&v) {
                return Ok((v as u16).to_be_bytes().to_vec());
            }
            return Err(range());
        }
        _ if text.starts_with("0x") || text.starts_with("0X") || text.starts_with('$') => {
            s.address(text)?
        }
        _ => assemble(op, args, pc, s)?,
    };
    Ok(word.to_be_bytes().to_vec())
}

fn reg(s: &str, prefix: char) -> Result<u32> {
    s.strip_prefix(prefix)
        .and_then(|n| n.parse().ok())
        .filter(|&n| n < 32)
        .ok_or_else(|| format!("invalid {prefix} register {s:?}"))
}

fn assemble(op: &str, args: &str, pc: u32, s: &Symbols) -> Result<u32> {
    if pc & 3 != 0 {
        return Err(format!("unaligned instruction at {pc:#x}"));
    }
    let r = |v: &str| reg(s.sub(v), 'r');
    let f = |v: &str| reg(s.sub(v), 'f');
    let imm = |v: &str, signed: bool| -> Result<u32> {
        let n = s.number(v)?;
        let bits = v.contains('@') || s.sub(v).starts_with("0x") || s.sub(v).starts_with("0X");
        let range = if !signed {
            0..=65535
        } else if bits {
            -32768..=65535
        } else {
            -32768..=32767
        };
        if !range.contains(&n) {
            return Err(format!("immediate out of range: {v}"));
        }
        Ok(n as u32 & 65535)
    };
    let operands: Vec<_> = args.split(',').map(str::trim).collect();
    let word = match (op, operands.as_slice()) {
        ("nop", [""]) => 0x60000000,
        ("blr", [""]) => 0x4e800020,
        ("bctr", [""]) => 0x4e800420,
        ("b" | "bl" | "beq" | "bne" | "blt" | "bgt" | "ble" | "bge", [target]) => {
            let delta = i64::from(s.address(target)?) - i64::from(pc);
            let (base, bits) = match op {
                "b" => (0x48000000, 26),
                "bl" => (0x48000001, 26),
                "beq" => (0x41820000, 16),
                "bne" => (0x40820000, 16),
                "blt" => (0x41800000, 16),
                "bgt" => (0x41810000, 16),
                "ble" => (0x40810000, 16),
                _ => (0x40800000, 16),
            };
            let limit = 1i64 << (bits - 1);
            if delta & 3 != 0 {
                return Err(format!("unaligned branch target {target}"));
            }
            if !(-limit..limit).contains(&delta) {
                return Err(format!("branch from {pc:#x} to {target} out of range"));
            }
            base | (delta as u32 & ((1 << bits) - 4))
        }
        ("li" | "lis", [d, v]) => {
            (if op == "li" { 14 } else { 15 }) << 26 | r(d)? << 21 | imm(v, true)?
        }
        ("addi" | "addis", [d, a, v]) => {
            (if op == "addi" { 14 } else { 15 }) << 26 | r(d)? << 21 | r(a)? << 16 | imm(v, true)?
        }
        ("ori" | "oris", [a, d, v]) => {
            (if op == "ori" { 24 } else { 25 }) << 26 | r(d)? << 21 | r(a)? << 16 | imm(v, false)?
        }
        ("mr", [a, d]) => 0x7c000378 | r(d)? << 21 | r(a)? << 16 | r(d)? << 11,
        ("mflr" | "mtlr" | "mtctr", [d]) => {
            let base = match op {
                "mflr" => 0x7c0802a6,
                "mtlr" => 0x7c0803a6,
                _ => 0x7c0903a6,
            };
            base | r(d)? << 21
        }
        ("lwz" | "stw" | "stwu" | "lfs" | "stfs" | "lfd" | "stfd", [d, mem]) => {
            let code = match op {
                "lwz" => 32,
                "stw" => 36,
                "stwu" => 37,
                "lfs" => 48,
                "lfd" => 50,
                "stfs" => 52,
                _ => 54,
            };
            let (disp, a) = mem
                .strip_suffix(')')
                .and_then(|m| m.split_once('('))
                .ok_or("expected displacement(register)")?;
            let d = if code >= 48 { f(d)? } else { r(d)? };
            code << 26 | d << 21 | r(a.trim())? << 16 | imm(disp.trim(), true)?
        }
        ("cmpwi" | "cmplwi", [a, v]) => {
            (if op == "cmpwi" { 11 } else { 10 }) << 26 | r(a)? << 16 | imm(v, op == "cmpwi")?
        }
        ("cmpw", [a, b]) => 0x7c000000 | r(a)? << 16 | r(b)? << 11,
        ("fmr", [d, b]) => 0xfc000090 | f(d)? << 21 | f(b)? << 11,
        ("fmuls" | "fadds" | "fsubs" | "fdivs", [d, a, b]) => {
            let tail = match op {
                "fmuls" => 50 | f(b)? << 6,
                "fadds" => 42 | f(b)? << 11,
                "fsubs" => 40 | f(b)? << 11,
                _ => 36 | f(b)? << 11,
            };
            0xec000000 | f(d)? << 21 | f(a)? << 16 | tail
        }
        _ => {
            return Err(format!(
                "unknown instruction or invalid operands: {op} {args}"
            ));
        }
    };
    Ok(word)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{emit, ppc};

    fn apply(source: &str, rpx: &mut Rpx) -> Result<(), String> {
        let patch = Patch::parse(source)?;
        let mut modules = [("test".into(), std::mem::replace(rpx, image()))];
        let result = patch.apply(&mut modules).map(|_| ());
        let [(_, module)] = modules;
        *rpx = module;
        result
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
.string "a#;=\n\t\"\\" ; comment
.byte $v # comment"#,
            &mut r,
        )
        .unwrap();
        let expected=b"\xff\xff\xff\xfe\xfe\xdc\xba\x98\x12\x34\x08\x3f\xc0\0\0\xc0\0\0\0\0\0\0\0a#;=\n\t\"\\\0\x07";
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
        let (_, c) = emit::emit_program(&r);
        assert!(c.contains("00002000") && c.contains("0x2a"), "{c}");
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
        let patch = Patch::parse("[all]\nmoduleMatches=0\n.origin=codecave\nblr").unwrap();
        patch.apply(&mut modules).unwrap();
        patch.apply(&mut modules).unwrap();
        assert_eq!(modules[0].1.sections[1].addr, 0xa000);
        assert_eq!(modules[1].1.sections[1].addr, 0xb000);
        assert_eq!(modules[0].1.sections[2].addr, 0xc000);
        assert_eq!(modules[1].1.sections[2].addr, 0xd000);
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
}
