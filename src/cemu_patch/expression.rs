//! Names and arithmetic of a patch file. As in Cemu, every value is a double and only its use cuts it to
//! an integer, so `1080/2160*100` is 50 in an `.int` too.

use std::collections::HashMap;

use super::{Result, hex};

#[derive(Clone, Copy)]
enum Definition<'a> {
    /// A label before the line that decides its address.
    Pending,
    Address(u32),
    /// An expression, and the group whose presets it reads.
    Constant(&'a str, usize),
}

/// What the groups of a pack that match one module define. They share all names but their presets. A name gets
/// its value once and keeps it, so that an expression means the same wherever it is read.
#[derive(Default)]
pub struct Symbols<'a> {
    /// The presets of each group, and those of its file that they replace.
    pub presets: Vec<[&'a HashMap<String, String>; 2]>,
    /// Where the added code of a group is that counts its addresses from zero, and its size.
    pub caves: HashMap<usize, (u32, u32)>,
    names: HashMap<&'a str, Definition<'a>>,
}

/// Where an expression is: the group it is in, and the address that `.` stands for.
#[derive(Clone, Copy)]
pub struct Place {
    pub group: usize,
    pub pc: Option<u32>,
}

impl<'a> Symbols<'a> {
    fn define(&mut self, name: &'a str, definition: Definition<'a>) -> Result<()> {
        match self.names.insert(name, definition) {
            Some(_) => Err(format!("{name} is defined twice")),
            None => Ok(()),
        }
    }

    pub fn label(&mut self, name: &'a str) -> Result<()> {
        self.define(name, Definition::Pending)
    }

    /// Gives a label its address.
    pub fn settle(&mut self, name: &'a str, address: u32) {
        self.names.insert(name, Definition::Address(address));
    }

    pub fn constant(&mut self, name: &'a str, value: &'a str, group: usize) -> Result<()> {
        self.define(name, Definition::Constant(value, group))
    }

    fn preset(&self, name: &str, group: usize) -> Option<&'a str> {
        let [own, common] = self.presets[group];
        own.get(name)
            .or_else(|| common.get(name))
            .map(String::as_str)
    }

    /// Follows presets that only name another one, or a register. One has the same value at every line, so it
    /// cannot use the current address.
    pub fn resolve(&self, mut text: &'a str, group: usize) -> Result<&'a str> {
        let count: usize = self.presets[group]
            .iter()
            .map(|presets| presets.len())
            .sum();
        for _ in 0..=count {
            let Some(next) = self.preset(text, group) else {
                return Ok(text);
            };
            text = next;
            let word = |c: char| c.is_ascii_alphanumeric() || matches!(c, '_' | '.');
            if text.split(|c| !word(c)).any(|word| word == ".") {
                return Err(format!("there is no current address in a preset: {text}"));
            }
        }
        Err(format!("preset cycle at {text}"))
    }

    pub fn value(&self, text: &'a str, place: Place) -> Result<f64> {
        Expression {
            symbols: self,
            place,
            done: HashMap::new(),
            modifier: None,
        }
        .complete(text, 0)
    }

    pub fn integer(&self, text: &'a str, place: Place) -> Result<i64> {
        let value = self.value(text, place)?.trunc();
        if value.abs() >= 2f64.powi(53) {
            return Err(format!("value out of range: {text}"));
        }
        Ok(value as i64)
    }

    pub fn address(&self, text: &'a str, place: Place) -> Result<u32> {
        let address = u32::try_from(self.integer(text, place)?)
            .map_err(|_out_of_range| format!("address out of range: {text}"))?;
        Ok(self.relocate(address, place.group))
    }

    /// The older format counts the addresses of added code from zero.
    fn relocate(&self, address: u32, group: usize) -> u32 {
        match self.caves.get(&group) {
            Some(&(base, size)) if address < size => base + address,
            _ => address,
        }
    }
}

struct Expression<'s, 'a> {
    symbols: &'s Symbols<'a>,
    place: Place,
    /// Values already worked out, so that a chain of names cannot take exponential time. None marks
    /// one that is being worked out.
    done: HashMap<(&'a str, usize), Option<f64>>,
    modifier: Option<&'a str>,
}

const OPERATORS: [(&str, u8); 10] = [
    ("==", 1),
    ("!=", 1),
    ("<=", 1),
    (">=", 1),
    ("<", 1),
    (">", 1),
    ("+", 2),
    ("-", 2),
    ("*", 3),
    ("/", 3),
];

impl<'a> Expression<'_, 'a> {
    fn complete(&mut self, mut text: &'a str, depth: usize) -> Result<f64> {
        let outer = self.modifier.take();
        let mut value = self.parse(&mut text, 0, depth)?;
        if !text.is_empty() {
            return Err(format!("unexpected {text:?} in an expression"));
        }
        // As in Cemu, `name@ha+4` is the high half of `name+4`.
        if let Some(modifier) = std::mem::replace(&mut self.modifier, outer) {
            if !(0.0..4294967296.0).contains(&value) {
                return Err("address out of range".into());
            }
            let address = value as u32;
            value = f64::from(match modifier.to_ascii_lowercase().as_str() {
                "l" | "lo" => address & 0xFFFF,
                "h" | "hi" => address >> 16,
                "ha" => address.wrapping_add(0x8000) >> 16,
                _ => return Err(format!("unknown modifier @{modifier}")),
            });
        }
        if !value.is_finite() {
            return Err("the value is not a finite number".into());
        }
        Ok(value)
    }

    fn parse(&mut self, text: &mut &'a str, min: u8, depth: usize) -> Result<f64> {
        if depth >= 64 {
            return Err("expression nesting too deep".into());
        }
        *text = text.trim_start();
        let mut lhs = if let Some(rest) = text.strip_prefix('(') {
            *text = rest;
            let value = self.parse(text, 0, depth + 1)?;
            *text = text
                .strip_prefix(')')
                .ok_or("missing closing parenthesis")?;
            value
        } else if let Some(rest) = text.strip_prefix(['+', '-']) {
            let sign = if text.starts_with('-') { -1.0 } else { 1.0 };
            *text = rest;
            sign * self.parse(text, 4, depth + 1)?
        } else {
            self.atom(text, depth)?
        };
        if let Some(rest) = text.strip_prefix('@') {
            let end = rest
                .find(|c: char| !c.is_ascii_alphabetic())
                .unwrap_or(rest.len());
            if self
                .modifier
                .replace(&rest[..end])
                .is_some_and(|old| old != &rest[..end])
            {
                return Err("two different modifiers in an expression".into());
            }
            *text = &rest[end..];
        }
        loop {
            *text = text.trim_start();
            let Some(&(op, precedence)) = OPERATORS.iter().find(|(op, _)| text.starts_with(op))
            else {
                return Ok(lhs);
            };
            if precedence < min {
                return Ok(lhs);
            }
            *text = &text[op.len()..];
            let rhs = self.parse(text, precedence + 1, depth + 1)?;
            lhs = match op {
                "+" => lhs + rhs,
                "-" => lhs - rhs,
                "*" => lhs * rhs,
                "/" if rhs == 0.0 => return Err("division by zero".into()),
                "/" => lhs / rhs,
                // Close enough for a rounded 16/9 to be the same, as in Cemu.
                "==" => f64::from((lhs - rhs).abs() <= 1e-10),
                "!=" => f64::from((lhs - rhs).abs() > 1e-10),
                "<=" => f64::from(lhs <= rhs),
                ">=" => f64::from(lhs >= rhs),
                "<" => f64::from(lhs < rhs),
                _ => f64::from(lhs > rhs),
            };
        }
    }

    fn atom(&mut self, text: &mut &'a str, depth: usize) -> Result<f64> {
        let input = *text;
        let number = input.starts_with(|c: char| c.is_ascii_digit())
            || input.starts_with('.') && input[1..].starts_with(|c: char| c.is_ascii_digit());
        let decimal = number && !input.starts_with("0x") && !input.starts_with("0X");
        let end = input
            .char_indices()
            .find(|&(i, c)| {
                !(c.is_ascii_alphanumeric()
                    || matches!(c, '_' | '.' | '$')
                    || decimal && matches!(c, '+' | '-') && input[..i].ends_with(['e', 'E']))
            })
            .map_or(input.len(), |(i, _)| i);
        let atom = &input[..end];
        *text = &input[end..];
        if atom == "." {
            return self
                .place
                .pc
                .map(f64::from)
                .ok_or_else(|| "there is no current address".into());
        }
        if let Some(preset) = self.symbols.preset(atom, self.place.group) {
            return self.nested(atom, preset, self.place.group, depth);
        }
        match self.symbols.names.get(atom) {
            Some(Definition::Pending) => {
                return Err(format!("the address of {atom:?} depends on the next line"));
            }
            Some(&Definition::Address(address)) => return Ok(address.into()),
            Some(&Definition::Constant(value, group)) => {
                let value = self.nested(atom, value, group, depth)?;
                // In the older format a constant can be an address in the added code.
                return Ok(match self.symbols.caves.get(&group) {
                    Some(&(base, size)) if (0.0..f64::from(size)).contains(&value) => {
                        value + f64::from(base)
                    }
                    _ => value,
                });
            }
            None => {}
        }
        let value = if number && !decimal {
            hex(atom).map(f64::from)
        } else {
            atom.parse().ok().filter(|_| number)
        };
        value.ok_or_else(|| format!("unknown name or invalid value {atom:?}"))
    }

    fn nested(&mut self, name: &'a str, value: &'a str, group: usize, depth: usize) -> Result<f64> {
        if let Some(&done) = self.done.get(&(name, group)) {
            return done.ok_or_else(|| format!("preset cycle at {name}"));
        }
        self.done.insert((name, group), None);
        // `.` in a constant would depend on who reads it.
        let place = std::mem::replace(&mut self.place, Place { group, pc: None });
        let result = self.complete(value, depth + 1);
        self.place = place;
        let result = result?;
        self.done.insert((name, group), Some(result));
        Ok(result)
    }
}
