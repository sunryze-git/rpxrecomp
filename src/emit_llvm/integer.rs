//! Lowers integer arithmetic, comparisons and the condition register.
use super::Builder;
use super::memory::Form;
use crate::ir::{Binary, Op};
use crate::ppc::Insn;

impl Builder {
    pub(super) fn compare(&mut self, field: u32, l: &str, r: &str, signed: bool) {
        let pred = if signed { "slt" } else { "ult" };
        let lt = self.value(format!("icmp {pred} i32 {l}, {r}"));
        let eq = self.value(format!("icmp eq i32 {l}, {r}"));
        let v = self.value(format!("select i1 {lt}, i8 8, i8 4"));
        let v = self.value(format!("select i1 {eq}, i8 2, i8 {v}"));
        let so = self.read(708, "i8");
        let v = self.value(format!("or i8 {v}, {so}"));
        self.write(700 + field, "i8", &v);
    }
    pub(super) fn cr_bit(&mut self, bit: u32) -> String {
        let cr = self.read(700 + bit / 4, "i8");
        let v = self.value(format!("lshr i8 {cr}, {}", 3 - bit % 4));
        self.value(format!("and i8 {v}, 1"))
    }
    pub(super) fn cond(&mut self, i: Insn) -> Option<String> {
        if i.op() == 18 {
            return None;
        }
        let bo = i.bo();
        let mut pred = None;
        if bo & 4 == 0 {
            let ctr = self.read(644, "i32");
            let v = self.value(format!("sub i32 {ctr}, 1"));
            self.write(644, "i32", &v);
            pred = Some(self.value(format!(
                "icmp {} i32 {v}, 0",
                if bo & 2 == 0 { "ne" } else { "eq" }
            )));
        }
        if bo & 16 == 0 {
            let cr = self.read(700 + i.bi() / 4, "i8");
            let bit = self.value(format!("and i8 {cr}, {}", 8 >> (i.bi() % 4)));
            let test = self.value(format!(
                "icmp {} i8 {bit}, 0",
                if bo & 8 == 0 { "eq" } else { "ne" }
            ));
            pred = Some(if let Some(p) = pred {
                self.value(format!("and i1 {p}, {test}"))
            } else {
                test
            });
        }
        pred
    }
    /// OV and SO for the overflow form of the instruction with the extended opcode `x`.
    pub(super) fn set_overflow(&mut self, x: u32, a: u32, b: u32) {
        let l = self.read(4 * a, "i32");
        let is_min = |s: &mut Self| s.value(format!("icmp eq i32 {l}, -2147483648"));
        let overflow = match x {
            104 => is_min(self),
            459 | 491 => {
                let r = self.read(4 * b, "i32");
                let zero = self.value(format!("icmp eq i32 {r}, 0"));
                if x == 459 {
                    zero
                } else {
                    let min = is_min(self);
                    let negative = self.value(format!("icmp eq i32 {r}, -1"));
                    let wraps = self.value(format!("and i1 {min}, {negative}"));
                    self.value(format!("or i1 {zero}, {wraps}"))
                }
            }
            _ => {
                let l = if matches!(x, 8 | 40 | 136 | 200 | 232) {
                    self.value(format!("xor i32 {l}, -1"))
                } else {
                    l
                };
                let r = match x {
                    200 | 202 => "0".to_string(),
                    232 | 234 => "-1".to_string(),
                    _ => self.read(4 * b, "i32"),
                };
                let l = self.value(format!("sext i32 {l} to i64"));
                let r = self.value(format!("sext i32 {r} to i64"));
                let wide = if x == 235 {
                    self.value(format!("mul i64 {l}, {r}"))
                } else {
                    let carry = match x {
                        8 | 40 => "1".to_string(),
                        10 | 266 => "0".to_string(),
                        _ => {
                            let ca = self.read(710, "i8");
                            self.value(format!("zext i8 {ca} to i64"))
                        }
                    };
                    let sum = self.value(format!("add i64 {l}, {r}"));
                    self.value(format!("add i64 {sum}, {carry}"))
                };
                let low = self.value(format!("trunc i64 {wide} to i32"));
                let low = self.value(format!("sext i32 {low} to i64"));
                self.value(format!("icmp ne i64 {low}, {wide}"))
            }
        };
        let ov = self.value(format!("zext i1 {overflow} to i8"));
        let so = self.read(708, "i8");
        let so = self.value(format!("or i8 {so}, {ov}"));
        self.write(709, "i8", &ov);
        self.write(708, "i8", &so);
    }
    pub(super) fn integer(&mut self, pc: u32, op: Op) {
        match op {
            Op::Alu(kind, d, l, r) => {
                let l = self.arg(l);
                let r = self.arg(r);
                let v = self.value(format!("{} i32 {l}, {r}", mnemonic(kind)));
                self.write(d * 4, "i32", &v);
            }
            Op::Rotate {
                dst,
                src,
                shift,
                mask,
            } => {
                let v = self.read(src * 4, "i32");
                let v = self.value(format!(
                    "call i32 @llvm.fshl.i32(i32 {v}, i32 {v}, i32 {shift})"
                ));
                let v = self.value(format!("and i32 {v}, {mask}"));
                self.write(dst * 4, "i32", &v);
            }
            Op::Memory { .. } => self.memory(pc, op, Form::Plain),
            _ => unreachable!("not an integer operation: {op:?}"),
        }
    }
}

pub(super) fn mnemonic(kind: Binary) -> &'static str {
    match kind {
        Binary::Add => "add",
        Binary::Sub => "sub",
        Binary::Mul => "mul",
        Binary::And => "and",
        Binary::Or => "or",
        Binary::Xor => "xor",
    }
}
