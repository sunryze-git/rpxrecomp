//! Cemu patch groups applied to linked modules before control-flow analysis.

use crate::rpx::{Rpx, Section};
use std::collections::HashMap;

type Result<T, E = String> = std::result::Result<T, E>;

pub struct Patch {
    presets: HashMap<String, String>,
    groups: Vec<Group>,
}

#[derive(Default)]
struct Group {
    name: String,
    presets: HashMap<String, String>,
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
        let mut presets = HashMap::new();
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
            if let Some((key, value)) = line.split_once('=')
                && let Some(name) = key.trim().strip_prefix('$')
                && identifier(name)
            {
                let vars = groups.last_mut().map_or(&mut presets, |g| &mut g.presets);
                if value.trim().is_empty()
                    || vars
                        .insert(key.trim().into(), value.trim().into())
                        .is_some()
                {
                    return Err(format!("line {n}: invalid or duplicate preset {key}"));
                }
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
            if g.checksums.is_empty() && !g.lines.is_empty() {
                return Err(format!("[{}] missing moduleMatches", g.name));
            }
        }
        Ok(Self { groups, presets })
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
            for group in self
                .groups
                .iter()
                .filter(|g| g.checksums.contains(&checksum))
            {
                let mut layout = Layout::default();
                for (name, value) in self.presets.iter().chain(&group.presets) {
                    layout.symbols.vars.insert(name, value);
                }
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
            ".string" => u32::try_from(string(self.symbols.sub(value)?)?.len())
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
    fn sub<'a>(&'a self, mut s: &'a str) -> Result<&'a str> {
        for _ in 0..=self.vars.len() {
            let Some(&next) = self.vars.get(s) else {
                return Ok(s);
            };
            s = next;
        }
        Err(format!("preset cycle at {s}"))
    }

    fn address(&self, s: &str) -> Result<u32> {
        u32::try_from(self.number(s)?).map_err(|_| format!("address out of range: {s}"))
    }

    fn number(&self, s: &str) -> Result<i64> {
        self.evaluate(s)
    }

    fn evaluate<T: Scalar>(&self, s: &str) -> Result<T> {
        Expression {
            symbols: self,
            presets: HashMap::new(),
        }
        .complete(s, 0)
    }
}

// Arithmetic depends on the directive, even for literals nested inside presets.
trait Scalar: Copy + From<u32> + From<i32> + std::str::FromStr {
    fn validate(self) -> Result<Self> {
        Ok(self)
    }
    fn binary(self, op: u8, rhs: Self) -> Result<Self>;
    fn modifier(self, suffix: &str) -> Result<Self>;
}

impl Scalar for i64 {
    fn binary(self, op: u8, rhs: Self) -> Result<Self> {
        match op {
            b'+' => self.checked_add(rhs),
            b'-' => self.checked_sub(rhs),
            b'*' => self.checked_mul(rhs),
            b'/' if rhs == 0 => return Err("division by zero".into()),
            _ => self.checked_div(rhs),
        }
        .ok_or_else(|| "expression overflow".into())
    }

    fn modifier(self, suffix: &str) -> Result<Self> {
        let a = u32::try_from(self).map_err(|_| "address out of range")?;
        Ok(i64::from(match suffix {
            "l" => a & 65535,
            "h" => a >> 16,
            "ha" => a.wrapping_add(32768) >> 16,
            _ => return Err(format!("unknown modifier @{suffix}")),
        }))
    }
}

impl Scalar for f64 {
    fn validate(self) -> Result<Self> {
        if self.is_finite() {
            Ok(self)
        } else {
            Err("non-finite float".into())
        }
    }

    fn binary(self, op: u8, rhs: Self) -> Result<Self> {
        let value = match op {
            b'+' => self + rhs,
            b'-' => self - rhs,
            b'*' => self * rhs,
            b'/' if rhs == 0.0 => return Err("division by zero".into()),
            _ => self / rhs,
        };
        value.validate()
    }

    fn modifier(self, _: &str) -> Result<Self> {
        Err("address modifier requires an integer".into())
    }
}

struct Expression<'a, T> {
    symbols: &'a Symbols<'a>,
    // None marks a preset currently being evaluated. Cache completed subexpressions
    // so repeated references in a chain cannot cause exponential expansion.
    presets: HashMap<&'a str, Option<T>>,
}

impl<'a, T: Scalar> Expression<'a, T> {
    fn complete(&mut self, mut text: &'a str, depth: usize) -> Result<T> {
        let value = self.parse(&mut text, 0, depth)?;
        if !text.is_empty() {
            return Err(format!("unexpected expression suffix {text:?}"));
        }
        Ok(value)
    }

    fn parse(&mut self, text: &mut &'a str, min: u8, depth: usize) -> Result<T> {
        if depth >= 64 {
            return Err("expression nesting too deep".into());
        }
        *text = text.trim_start();
        let mut lhs = if let Some(rest) = text.strip_prefix('(') {
            *text = rest;
            let v = self.parse(text, 0, depth + 1)?;
            *text = text
                .strip_prefix(')')
                .ok_or("missing closing parenthesis")?;
            v
        } else if let Some(rest) = text.strip_prefix(['+', '-']) {
            let neg = text.starts_with('-');
            *text = rest;
            let v = self.parse(text, 3, depth + 1)?;
            if neg { v.binary(b'*', T::from(-1))? } else { v }
        } else {
            self.atom(text, depth)?
        };
        if let Some(rest) = text.strip_prefix('@') {
            let end = rest
                .find(|c: char| !c.is_ascii_alphabetic())
                .unwrap_or(rest.len());
            lhs = lhs.modifier(&rest[..end])?;
            *text = &rest[end..];
        }
        loop {
            *text = text.trim_start();
            let Some(&op) = text.as_bytes().first() else {
                break;
            };
            let precedence = match op {
                b'+' | b'-' => 1,
                b'*' | b'/' => 2,
                _ => break,
            };
            if precedence < min {
                break;
            }
            *text = &text[1..];
            let rhs = self.parse(text, precedence + 1, depth + 1)?;
            lhs = lhs.binary(op, rhs)?;
        }
        Ok(lhs)
    }

    fn atom(&mut self, text: &mut &'a str, depth: usize) -> Result<T> {
        let input = *text;
        let mut end = 0;
        for (i, c) in input.char_indices() {
            if !(c.is_ascii_alphanumeric()
                || matches!(c, '_' | '.' | '$')
                || (matches!(c, '+' | '-')
                    && input[..i].ends_with(['e', 'E'])
                    && input.starts_with(|c: char| c.is_ascii_digit() || c == '.')
                    && !input.starts_with("0x")
                    && !input.starts_with("0X")))
            {
                break;
            }
            end = i + 1;
        }
        let atom = &input[..end];
        *text = &input[end..];
        if let Some(&expr) = self.symbols.vars.get(atom) {
            if let Some(cached) = self.presets.get(atom) {
                return cached.ok_or_else(|| format!("preset cycle at {atom}"));
            }
            self.presets.insert(atom, None);
            let value = self.complete(expr, depth + 1)?;
            self.presets.insert(atom, Some(value));
            return Ok(value);
        }
        if let Some(&addr) = self.symbols.labels.get(atom) {
            return Ok(T::from(addr));
        }
        if atom.starts_with("0x") || atom.starts_with("0X") {
            return hex(atom)
                .map(T::from)
                .ok_or_else(|| format!("invalid hex {atom}"));
        }
        let value = atom
            .parse::<T>()
            .map_err(|_| format!("unknown label or invalid value {atom:?}"))?;
        value.validate()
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
    let range = || format!("value out of range for {op}: {args}");
    let word = match op {
        ".string" => return string(s.sub(args)?),
        ".float" => {
            let v = s.evaluate::<f64>(args)? as f32;
            if !v.is_finite() {
                return Err(range());
            }
            v.to_bits()
        }
        ".double" => return Ok(s.evaluate::<f64>(args)?.to_be_bytes().to_vec()),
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
    let r = |v: &str| reg(s.sub(v)?, 'r');
    let f = |v: &str| reg(s.sub(v)?, 'f');
    let imm = |v: &str, signed: bool| -> Result<u32> {
        let n = s.number(v)?;
        let raw = s.sub(v)?;
        let bits = raw.contains('@') || raw.starts_with("0x") || raw.starts_with("0X");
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
        ("bctrl", [""]) => 0x4e800421,
        ("blrl", [""]) => 0x4e800021,
        ("b" | "bl" | "bdnz" | "beq" | "bne" | "blt" | "bgt" | "ble" | "bge", [target]) => {
            let delta = i64::from(s.address(target)?) - i64::from(pc);
            let (base, bits) = match op {
                "b" => (0x48000000, 26),
                "bl" => (0x48000001, 26),
                "bdnz" => (0x42000000, 16),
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
                .and_then(|m| m.rsplit_once('('))
                .ok_or("expected displacement(register)")?;
            let d = if code >= 48 { f(d)? } else { r(d)? };
            code << 26 | d << 21 | r(a.trim())? << 16 | imm(disp.trim(), true)?
        }
        ("cmpwi" | "cmplwi" | "cmpw", [fields @ .., a, b]) => {
            let cr = match fields {
                [] => 0,
                [field] => field
                    .strip_prefix("cr")
                    .filter(|n| n.len() == 1)
                    .and_then(|n| n.parse::<u32>().ok())
                    .filter(|&n| n < 8)
                    .ok_or_else(|| format!("invalid condition register {field}"))?,
                _ => return Err(format!("invalid operands for {op}")),
            };
            let comparison = match op {
                "cmpwi" => 11 << 26 | imm(b, true)?,
                "cmplwi" => 10 << 26 | imm(b, false)?,
                _ => 0x7c000000 | r(b)? << 11,
            };
            comparison | cr << 23 | r(a)? << 16
        }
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
        let (_, c, _) = emit::emit_mixed(&r, None);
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
        assert!(Patch::parse("$a=1\n$a=2\n[g]").is_err());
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
}
