//! The instructions of a patch file. encodings.txt has the words that devkitPPC's assembler gives.

use super::expression::{Place, Symbols};
use super::{Result, operands};

/// The operands of an instruction, one letter each:
///
/// - `D` `A` `B`: a register r0 to r31 in bits 21, 16 and 11 of the word. `T` is one in both `D` and `B`.
/// - `d` `a` `b` `c`: a register f0 to f31 in bits 21, 16, 11 and 6.
/// - `s` `u` `n`: a signed, an unsigned and a negated 16-bit value. `m`: `displacement(register)`.
/// - `K` `k`: a condition register for a comparison and for a branch. It can be left out for cr0.
/// - `x` `y` `z`: a bit of the condition registers, such as `4*cr1+eq`, in bits 21, 16 and 11.
/// - `H` `M` `E`: a shift, and the first and the last bit of a mask.
/// - `L` `R` `C` `Z`: the count of `slwi`, `srwi`, `clrlwi` and `clrrwi`.
/// - `j` `J`: the target of a branch with a reach of 32 KB and of 32 MB.
type Form = &'static str;

const D: u32 = 1 << 26;
const fn x31(xo: u32) -> u32 {
    (31 * D) | (xo << 1)
}
const fn single(xo: u32) -> u32 {
    (59 * D) | (xo << 1)
}
const fn double(xo: u32) -> u32 {
    (63 * D) | (xo << 1)
}
const fn cr(xo: u32) -> u32 {
    (19 * D) | (xo << 1)
}

const RLWINM: u32 = 21 * D;

/// Name, word without its operands, and operands.
const PLAIN: &[(&str, u32, Form)] = &[
    ("nop", 24 * D, ""),
    ("li", 14 * D, "Ds"),
    ("lis", 15 * D, "Ds"),
    ("addi", 14 * D, "DAs"),
    ("addis", 15 * D, "DAs"),
    ("subi", 14 * D, "DAn"),
    ("addic", 12 * D, "DAs"),
    ("addic.", 13 * D, "DAs"),
    ("mulli", 7 * D, "DAs"),
    ("ori", 24 * D, "ADu"),
    ("oris", 25 * D, "ADu"),
    ("xori", 26 * D, "ADu"),
    ("xoris", 27 * D, "ADu"),
    ("andi.", 28 * D, "ADu"),
    ("andis.", 29 * D, "ADu"),
    ("cmpwi", 11 * D, "KAs"),
    ("cmplwi", 10 * D, "KAu"),
    ("cmpw", x31(0), "KAB"),
    ("cmplw", x31(32), "KAB"),
    ("fcmpu", double(0), "Kab"),
    ("mflr", x31(339) | (8 << 16), "D"),
    ("mtlr", x31(467) | (8 << 16), "D"),
    ("mfctr", x31(339) | (9 << 16), "D"),
    ("mtctr", x31(467) | (9 << 16), "D"),
    ("crxor", cr(193), "xyz"),
    ("cror", cr(449), "xyz"),
    ("creqv", cr(289), "xyz"),
    ("lwz", 32 * D, "Dm"),
    ("lwzu", 33 * D, "Dm"),
    ("lbz", 34 * D, "Dm"),
    ("lbzu", 35 * D, "Dm"),
    ("stw", 36 * D, "Dm"),
    ("stwu", 37 * D, "Dm"),
    ("stb", 38 * D, "Dm"),
    ("stbu", 39 * D, "Dm"),
    ("lhz", 40 * D, "Dm"),
    ("lhzu", 41 * D, "Dm"),
    ("lha", 42 * D, "Dm"),
    ("lhau", 43 * D, "Dm"),
    ("sth", 44 * D, "Dm"),
    ("sthu", 45 * D, "Dm"),
    ("lmw", 46 * D, "Dm"),
    ("stmw", 47 * D, "Dm"),
    ("lfs", 48 * D, "dm"),
    ("lfsu", 49 * D, "dm"),
    ("lfd", 50 * D, "dm"),
    ("lfdu", 51 * D, "dm"),
    ("stfs", 52 * D, "dm"),
    ("stfsu", 53 * D, "dm"),
    ("stfd", 54 * D, "dm"),
    ("stfdu", 55 * D, "dm"),
    ("lwzx", x31(23), "DAB"),
    ("lbzx", x31(87), "DAB"),
    ("lhzx", x31(279), "DAB"),
    ("lhax", x31(343), "DAB"),
    ("stwx", x31(151), "DAB"),
    ("stbx", x31(215), "DAB"),
    ("sthx", x31(407), "DAB"),
    ("lfsx", x31(535), "dAB"),
    ("lfdx", x31(599), "dAB"),
    ("stfsx", x31(663), "dAB"),
    ("stfdx", x31(727), "dAB"),
    ("b", 18 * D, "J"),
    ("bl", (18 * D) | 1, "J"),
    // The compiler turns every direct branch into a call or a jump, so an absolute one can be relative.
    // Its own reach ends below the code of a game.
    ("ba", 18 * D, "J"),
    ("bla", (18 * D) | 1, "J"),
    ("blr", cr(16) | (20 << 21), ""),
    ("blrl", cr(16) | (20 << 21) | 1, ""),
    ("bctr", cr(528) | (20 << 21), ""),
    ("bctrl", cr(528) | (20 << 21) | 1, ""),
];

/// The same for those that also set a condition register if their name ends in a dot.
const RECORDING: &[(&str, u32, Form)] = &[
    ("add", x31(266), "DAB"),
    ("subf", x31(40), "DAB"),
    ("sub", x31(40), "DBA"),
    ("mullw", x31(235), "DAB"),
    ("mulhw", x31(75), "DAB"),
    ("mulhwu", x31(11), "DAB"),
    ("divw", x31(491), "DAB"),
    ("divwu", x31(459), "DAB"),
    ("neg", x31(104), "DA"),
    ("and", x31(28), "ADB"),
    ("andc", x31(60), "ADB"),
    ("or", x31(444), "ADB"),
    ("nor", x31(124), "ADB"),
    ("xor", x31(316), "ADB"),
    ("mr", x31(444), "AT"),
    ("not", x31(124), "AT"),
    ("slw", x31(24), "ADB"),
    ("srw", x31(536), "ADB"),
    ("sraw", x31(792), "ADB"),
    ("srawi", x31(824), "ADH"),
    ("extsb", x31(954), "AD"),
    ("extsh", x31(922), "AD"),
    ("cntlzw", x31(26), "AD"),
    ("rlwinm", RLWINM, "ADHME"),
    ("rlwimi", 20 * D, "ADHME"),
    ("slwi", RLWINM, "ADL"),
    ("srwi", RLWINM, "ADR"),
    ("clrlwi", RLWINM, "ADC"),
    ("clrrwi", RLWINM, "ADZ"),
    ("fadds", single(21), "dab"),
    ("fsubs", single(20), "dab"),
    ("fmuls", single(25), "dac"),
    ("fdivs", single(18), "dab"),
    ("fmadds", single(29), "dacb"),
    ("fmsubs", single(28), "dacb"),
    ("fnmadds", single(31), "dacb"),
    ("fnmsubs", single(30), "dacb"),
    ("fadd", double(21), "dab"),
    ("fsub", double(20), "dab"),
    ("fmul", double(25), "dac"),
    ("fdiv", double(18), "dab"),
    ("fmadd", double(29), "dacb"),
    ("fmsub", double(28), "dacb"),
    ("fnmadd", double(31), "dacb"),
    ("fnmsub", double(30), "dacb"),
    ("fsel", double(23), "dacb"),
    ("fmr", double(72), "db"),
    ("fneg", double(40), "db"),
    ("fabs", double(264), "db"),
    ("frsp", double(12), "db"),
    ("fctiw", double(14), "db"),
    ("fctiwz", double(15), "db"),
];

/// Conditional branches: `b`, one of these, and `lr` for a return.
const CONDITIONS: &[(&str, u32)] = &[
    ("lt", 12 << 21),
    ("gt", (12 << 21) | (1 << 16)),
    ("eq", (12 << 21) | (2 << 16)),
    ("ge", 4 << 21),
    ("le", (4 << 21) | (1 << 16)),
    ("ne", (4 << 21) | (2 << 16)),
    ("dnz", 16 << 21),
    ("dz", 18 << 21),
];

fn find(name: &str) -> Option<(u32, Form)> {
    let entry = |table: &[(&str, u32, Form)], name: &str| {
        table
            .iter()
            .find(|entry| entry.0 == name)
            .map(|&(_, word, form)| (word, form))
    };
    if let Some(found) = entry(PLAIN, name).or_else(|| entry(RECORDING, name)) {
        return Some(found);
    }
    if let Some(found) = name
        .strip_suffix('.')
        .and_then(|name| entry(RECORDING, name))
    {
        return Some((found.0 | 1, found.1));
    }
    conditional(name)
}

/// The branches that take a hint.
fn conditional(name: &str) -> Option<(u32, Form)> {
    let condition = name.strip_prefix('b')?;
    let (condition, returns) = match condition.strip_suffix("lr") {
        Some(condition) => (condition, true),
        None => (condition, false),
    };
    let &(name, bits) = CONDITIONS.iter().find(|entry| entry.0 == condition)?;
    let counts = name.starts_with('d');
    Some(match (returns, counts) {
        (false, false) => ((16 * D) | bits, "kj"),
        (false, true) => ((16 * D) | bits, "j"),
        (true, false) => (cr(16) | bits, "k"),
        (true, true) => (cr(16) | bits, ""),
    })
}

fn register(text: &str, prefix: &str, count: u32) -> Result<u32> {
    text.get(..prefix.len())
        .filter(|start| start.eq_ignore_ascii_case(prefix))
        .map(|_| &text[prefix.len()..])
        .filter(|number| number.bytes().all(|c| c.is_ascii_digit()))
        .and_then(|number| number.parse().ok())
        .filter(|&number| number < count)
        .ok_or_else(|| {
            format!(
                "{text:?} is not a register {prefix}0 to {prefix}{}",
                count - 1
            )
        })
}

/// A bit of the condition registers: its number, `eq`, or `4*cr1+eq`.
fn condition_bit(text: &str) -> Result<u32> {
    let text = text.to_ascii_lowercase();
    let mut bit = 0;
    for part in text.split('+').map(str::trim) {
        bit +=
            match part {
                "lt" => 0,
                "gt" => 1,
                "eq" => 2,
                "so" | "un" => 3,
                _ => match part.strip_prefix("4*") {
                    Some(field) => 4 * register(field.trim(), "cr", 8)?,
                    None => part.parse().ok().filter(|&n| n < 32).ok_or_else(|| {
                        format!("{part:?} is not a bit of the condition registers")
                    })?,
                },
            };
    }
    if bit < 32 {
        Ok(bit)
    } else {
        Err(format!("{text:?} is not a bit of the condition registers"))
    }
}

pub fn assemble(
    name: &str,
    args: &str,
    pc: u32,
    symbols: &Symbols<'_>,
    group: usize,
) -> Result<u32> {
    if pc & 3 != 0 {
        return Err(format!("unaligned instruction at {pc:#x}"));
    }
    let place = Place {
        group,
        pc: Some(pc),
    };
    let lower = name.to_ascii_lowercase();
    let hint = lower.strip_suffix(['+', '-']);
    let (base, form) = hint
        .map_or_else(|| find(&lower), conditional)
        .ok_or_else(|| format!("unknown instruction {name}"))?;
    let mut form = form;
    let operands = operands(args);
    if operands.len() + 1 == form.len() && form.starts_with(['K', 'k']) {
        form = &form[1..];
    }
    if operands.len() != form.len() {
        return Err(format!(
            "{name} takes {} operands, not {}",
            form.len(),
            operands.len()
        ));
    }

    let mut word = base;
    let mut backward = false;
    for (kind, written) in form.chars().zip(operands) {
        let text = symbols.resolve(written, group)?;
        let count = || {
            symbols
                .integer(text, place)
                .ok()
                .and_then(|n| u32::try_from(n).ok())
                .filter(|&n| n < 32)
                .ok_or_else(|| format!("{text:?} is not a number from 0 to 31"))
        };
        let immediate = |written, signed: bool, negate: bool| -> Result<u32> {
            let text = symbols.resolve(written, group)?;
            let value = symbols.integer(text, place)?;
            let value = if negate { -value } else { value };
            // A signed field also takes any 16 bits, but not a decimal number that they would make negative.
            let bits = !text.bytes().all(|c| c.is_ascii_digit()) || text != written;
            let range = match (signed, bits && !negate) {
                (false, _) => 0..=0xFFFF,
                (true, true) => -0x8000..=0xFFFF,
                (true, false) => -0x8000..=0x7FFF,
            };
            if !range.contains(&value) {
                return Err(format!("{text:?} does not fit in 16 bits"));
            }
            Ok(value as u32 & 0xFFFF)
        };
        word |= match kind {
            'D' => register(text, "r", 32)? << 21,
            'A' => register(text, "r", 32)? << 16,
            'B' => register(text, "r", 32)? << 11,
            'T' => register(text, "r", 32)? * (1 << 21 | 1 << 11),
            'd' => register(text, "f", 32)? << 21,
            'a' => register(text, "f", 32)? << 16,
            'b' => register(text, "f", 32)? << 11,
            'c' => register(text, "f", 32)? << 6,
            's' => immediate(written, true, false)?,
            'u' => immediate(written, false, false)?,
            'n' => immediate(written, true, true)?,
            'm' => {
                let (displacement, register_name) = text
                    .strip_suffix(')')
                    .and_then(|text| text.rsplit_once('('))
                    .ok_or("expected displacement(register)")?;
                let base = register(symbols.resolve(register_name.trim(), group)?, "r", 32)?;
                base << 16 | immediate(displacement.trim(), true, false)?
            }
            'K' => register(text, "cr", 8)? << 23,
            'k' => register(text, "cr", 8)? << 18,
            'x' => condition_bit(text)? << 21,
            'y' => condition_bit(text)? << 16,
            'z' => condition_bit(text)? << 11,
            'H' => count()? << 11,
            'M' => count()? << 6,
            'E' => count()? << 1,
            'L' => count().map(|n| n << 11 | (31 - n) << 1)?,
            'R' => count().map(|n| ((32 - n) & 31) << 11 | n << 6 | 31 << 1)?,
            'C' => count().map(|n| n << 6 | 31 << 1)?,
            'Z' => count().map(|n| (31 - n) << 1)?,
            _ => {
                let target = symbols.address(text, place)?;
                let delta = i64::from(target) - i64::from(pc);
                let reach = if kind == 'j' { 1 << 15 } else { 1 << 25 };
                if delta & 3 != 0 {
                    return Err(format!("branch to unaligned address {target:#x}"));
                }
                if !(-reach..reach).contains(&delta) {
                    return Err(format!(
                        "branch from {pc:#x} to {target:#x} is out of reach"
                    ));
                }
                backward = delta < 0;
                delta as u32 & (2 * reach as u32 - 4)
            }
        };
    }
    let (target, base) = (word >> 21 & 31, word >> 16 & 31);
    let invalid = match word >> 26 {
        33 | 35 | 41 | 43 => base == 0 || base == target,
        37 | 39 | 45 | 49 | 51 | 53 | 55 => base == 0,
        _ => false,
    };
    if invalid {
        return Err(format!("{name} cannot use r{base} as its base here"));
    }
    // The hint bit reverses the processor's guess, which is to take a branch that goes back.
    if hint.is_some() && lower.ends_with('+') != backward {
        word |= 1 << 21;
    }
    Ok(word)
}

/// Every name that `assemble` knows, without hints.
#[cfg(test)]
pub fn names() -> impl Iterator<Item = String> {
    let plain = PLAIN
        .iter()
        .chain(RECORDING)
        .map(|entry| entry.0.to_string());
    let recording = RECORDING.iter().map(|entry| format!("{}.", entry.0));
    let branches = CONDITIONS
        .iter()
        .flat_map(|(name, _)| [format!("b{name}"), format!("b{name}lr")]);
    plain.chain(recording).chain(branches)
}
