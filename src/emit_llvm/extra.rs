//! Lowers the instructions that `Op::decode` leaves.
use super::Builder;
use super::float::{FpValue, both, signs};
use super::memory::Form;
use crate::ir::{Address, Op};
use crate::ppc::{self, Insn};
use std::fmt::Write;

impl Builder {
    /// Lowers what `Op::decode` leaves. Returns None for an instruction that is not
    /// supported, before it writes any code.
    pub(super) fn extra(&mut self, pc: u32, i: Insn) -> Option<()> {
        let (d, a, b, x) = (i.d(), i.a(), i.b(), i.xo());
        let op = i.op();
        // The overflow forms, whose opcodes are 512 higher.
        if op == 31
            && x >= 512
            && matches!(
                x - 512,
                8 | 10 | 40 | 104 | 136 | 138 | 200 | 202 | 232 | 234 | 235 | 266 | 459 | 491
            )
        {
            self.set_overflow(x - 512, a, b);
            return self.extra(pc, Insn(i.0 & !0x400));
        }
        let g = |s: &mut Self, n: u32| s.read(4 * n, "i32");
        let fp = |s: &mut Self, n: u32| s.read(128 + 8 * n, "double");
        match op {
            10 | 11 | 31 if op != 31 || matches!(x, 0 | 32) => {
                let l = g(self, a);
                let r = match op {
                    10 => i.uimm().to_string(),
                    11 => i.simm().to_string(),
                    _ => g(self, b),
                };
                self.compare(i.crf(), &l, &r, op == 11 || op == 31 && x == 0);
            }
            12 | 13 | 8 => {
                let l = g(self, a);
                let v = if op == 8 {
                    self.value(format!("sub i32 {}, {l}", i.simm()))
                } else {
                    self.value(format!("add i32 {l}, {}", i.simm()))
                };
                let ca = if op == 8 {
                    self.value(format!("icmp uge i32 {}, {l}", i.simm()))
                } else {
                    self.value(format!("icmp ult i32 {v}, {l}"))
                };
                let ca = self.value(format!("zext i1 {ca} to i8"));
                self.write(710, "i8", &ca);
                self.write(4 * d, "i32", &v);
                if op == 13 {
                    self.compare(0, &v, "0", true);
                }
            }
            19 if x == 150 => self.code.push_str("  fence acquire\n"),
            19 if x == 0 => {
                let v = self.read(700 + a / 4, "i8");
                self.write(700 + d / 4, "i8", &v);
            }
            19 if x == 193 && a == b => {
                let off = 700 + d / 4;
                let cr = self.read(off, "i8");
                let v = self.value(format!("and i8 {cr}, {}", 15 ^ (8 >> (d % 4))));
                self.write(off, "i8", &v);
            }
            19 if matches!(x, 33 | 129 | 193 | 225 | 257 | 289 | 417 | 449) => {
                let l = self.cr_bit(a);
                let mut r = self.cr_bit(b);
                if matches!(x, 129 | 417) {
                    r = self.value(format!("xor i8 {r}, 1"));
                }
                let kind = match x {
                    129 | 225 | 257 => "and",
                    193 | 289 => "xor",
                    _ => "or",
                };
                let mut v = self.value(format!("{kind} i8 {l}, {r}"));
                if matches!(x, 33 | 225 | 289) {
                    v = self.value(format!("xor i8 {v}, 1"));
                }
                let bit = self.value(format!("shl i8 {v}, {}", 3 - d % 4));
                let off = 700 + d / 4;
                let cr = self.read(off, "i8");
                let rest = self.value(format!("and i8 {cr}, {}", 15 ^ (8 >> (d % 4))));
                let v = self.value(format!("or i8 {rest}, {bit}"));
                self.write(off, "i8", &v);
            }
            31 if x == 19 => {
                let mut v = "0".to_string();
                for field in 0..8 {
                    let cr = self.read(700 + field, "i8");
                    let cr = self.value(format!("zext i8 {cr} to i32"));
                    let cr = self.value(format!("shl i32 {cr}, {}", 28 - 4 * field));
                    v = self.value(format!("or i32 {v}, {cr}"));
                }
                self.write(4 * d, "i32", &v);
            }
            31 if x == 144 => {
                for field in (0..8).filter(|field| (i.0 >> 12) & (0x80 >> field) != 0) {
                    let v = g(self, d);
                    let v = self.value(format!("lshr i32 {v}, {}", 28 - 4 * field));
                    let v = self.value(format!("trunc i32 {v} to i8"));
                    let v = self.value(format!("and i8 {v}, 15"));
                    self.write(700 + field, "i8", &v);
                }
            }
            31 if x == 339 && i.spr() == 9 => {
                let v = self.read(644, "i32");
                self.write(4 * d, "i32", &v);
            }
            31 if x == 339 && i.spr() == 1 => {
                let mut v = "0".to_string();
                // SO, OV, CA and the string byte count
                for (off, shift) in [(708, 31), (709, 30), (710, 29), (711, 0)] {
                    let byte = self.read(off, "i8");
                    let byte = self.value(format!("zext i8 {byte} to i32"));
                    let byte = self.value(format!("shl i32 {byte}, {shift}"));
                    v = self.value(format!("or i32 {v}, {byte}"));
                }
                self.write(4 * d, "i32", &v);
            }
            31 if x == 467 && i.spr() == 1 => {
                let v = g(self, d);
                for (off, shift, mask) in [(708, 31, 1), (709, 30, 1), (710, 29, 1), (711, 0, 127)]
                {
                    let bits = self.value(format!("lshr i32 {v}, {shift}"));
                    let bits = self.value(format!("and i32 {bits}, {mask}"));
                    let byte = self.value(format!("trunc i32 {bits} to i8"));
                    self.write(off, "i8", &byte);
                }
            }
            3 => {
                let l = g(self, a);
                self.trap(pc, d, &l, &i.simm().to_string());
            }
            31 if x == 4 => {
                let l = g(self, a);
                let r = g(self, b);
                self.trap(pc, d, &l, &r);
            }
            31 if matches!(x, 597 | 725) => self.string(pc, i),
            // mcrxr moves SO, OV and CA to a condition field.
            31 if x == 512 => {
                let mut v = "0".to_string();
                for (off, shift) in [(708, 3), (709, 2), (710, 1)] {
                    let byte = self.read(off, "i8");
                    let byte = self.value(format!("shl i8 {byte}, {shift}"));
                    v = self.value(format!("or i8 {v}, {byte}"));
                    self.write(off, "i8", "0");
                }
                self.write(700 + i.crf(), "i8", &v);
            }
            31 if x == 339 && i.spr() == 1007 => {
                let p = self.ptr(688);
                let v = self.value(format!("load i32, ptr {p}"));
                self.write(4 * d, "i32", &v);
            }
            31 if x == 339 && i.spr() == 905 => {
                let v = self.value("call i32 @gather_status(ptr %c)".into());
                self.write(4 * d, "i32", &v);
            }
            // UHID2: its DMA queue length reads 0, since locked cache DMA completes at once here.
            // UMMCR0, UPMC1-4, USIA and UMMCR1: the performance monitor never runs.
            31 if x == 339 && matches!(i.spr(), 904 | 936..=942) => self.write(4 * d, "i32", "0"),
            // The GQRs and their user-mode copies, from 896.
            31 if matches!(x, 339 | 467) && matches!(i.spr(), 896..=903 | 912..=919) => {
                let gqr = self.ptr(652 + 4 * (i.spr() & 7));
                if x == 339 {
                    let v = self.value(format!("load i32, ptr {gqr}"));
                    self.write(4 * d, "i32", &v);
                } else {
                    let v = g(self, d);
                    writeln!(self.code, "  store i32 {v}, ptr {gqr}").unwrap();
                }
            }
            31 if x == 371 && matches!(i.spr(), 268 | 269) => {
                let mut v = self.value("call i64 @ppc_timebase() strictfp".into());
                if i.spr() == 269 {
                    v = self.value(format!("lshr i64 {v}, 32"));
                }
                let v = self.value(format!("trunc i64 {v} to i32"));
                self.write(4 * d, "i32", &v);
            }
            // dcbz, and dcbz_l under opcode 4
            4 | 31 if x == 1014 => {
                let raw = self.address(Address::Indexed(a, b));
                let ea = self.value(format!("call i32 @ir_core(ptr %c, i32 {raw}) strictfp"));
                let line = self.value(format!("and i32 {ea}, -32"));
                let ix = self.value(format!("zext i32 {line} to i64"));
                let p = self.value(format!("getelementptr i8, ptr %mem, i64 {ix}"));
                writeln!(
                    self.code,
                    "  store <32 x i8> zeroinitializer, ptr {p}, align 1"
                )
                .unwrap();
            }
            // Cache hints and flushes: the host keeps guest memory coherent.
            31 if matches!(x, 54 | 86 | 246 | 278 | 470 | 982) => {}
            31 if matches!(x, 598 | 854) => self.code.push_str("  fence seq_cst\n"),
            20 | 21 | 23 | 28 | 29 => {
                let l = g(self, d);
                let mut v = if op >= 28 {
                    self.value(format!("and i32 {l}, {}", i.uimm() << ((op & 1) * 16)))
                } else {
                    let n = if op == 23 { g(self, b) } else { b.to_string() };
                    let rot = self.value(format!(
                        "call i32 @llvm.fshl.i32(i32 {l}, i32 {l}, i32 {n})"
                    ));
                    self.value(format!("and i32 {rot}, {}", ppc::mask(i.c(), x & 31)))
                };
                if op == 20 {
                    let old = g(self, a);
                    let old = self.value(format!("and i32 {old}, {}", !ppc::mask(i.c(), x & 31)));
                    v = self.value(format!("or i32 {old}, {v}"));
                }
                self.write(a * 4, "i32", &v);
                if op >= 28 || i.rc() {
                    self.compare(0, &v, "0", true);
                }
            }
            31 if matches!(
                x,
                87 | 119 | 215 | 247 | 279 | 311 | 343 | 375 | 407 | 439 | 534 | 662 | 790 | 918
            ) =>
            {
                let form = match x {
                    343 | 375 => Form::Signed,
                    534 | 662 | 790 | 918 => Form::Reversed,
                    _ => Form::Plain,
                };
                self.memory(
                    pc,
                    Op::Memory {
                        addr: Address::Indexed(a, b),
                        reg: d,
                        store: matches!(x, 215 | 247 | 407 | 439 | 662 | 918),
                        width: match x {
                            87 | 119 | 215 | 247 => 8,
                            534 | 662 => 32,
                            _ => 16,
                        },
                        float: false,
                        update: matches!(x, 119 | 247 | 311 | 375 | 439).then_some(a),
                    },
                    form,
                );
            }
            31 if x == 983 => {
                let ea = self.address(Address::Indexed(a, b));
                let v = fp(self, d);
                let bits = self.value(format!("bitcast double {v} to i64"));
                let low = self.value(format!("and i64 {bits}, 4294967295"));
                writeln!(
                    self.code,
                    "  call void @ir_store(ptr %c, ptr %mem, i32 {ea}, i64 {low}, i32 32, i1 false) strictfp"
                )
                .unwrap();
            }
            31 if matches!(x, 11 | 75 | 459 | 491 | 266 | 40 | 104 | 235) => {
                let l = g(self, a);
                let r = g(self, b);
                let v = match x {
                    104 => self.value(format!("sub i32 0, {l}")),
                    266 => self.value(format!("add i32 {l}, {r}")),
                    40 => self.value(format!("sub i32 {r}, {l}")),
                    235 => self.value(format!("mul i32 {l}, {r}")),
                    11 | 75 => {
                        let ext = if x == 11 { "zext" } else { "sext" };
                        let l = self.value(format!("{ext} i32 {l} to i64"));
                        let r = self.value(format!("{ext} i32 {r} to i64"));
                        let v = self.value(format!("mul i64 {l}, {r}"));
                        let v = self.value(format!("lshr i64 {v}, 32"));
                        self.value(format!("trunc i64 {v} to i32"))
                    }
                    _ => {
                        let mut bad = self.value(format!("icmp eq i32 {r}, 0"));
                        if x == 491 {
                            let min = self.value(format!("icmp eq i32 {l}, -2147483648"));
                            let neg = self.value(format!("icmp eq i32 {r}, -1"));
                            let ov = self.value(format!("and i1 {min}, {neg}"));
                            bad = self.value(format!("or i1 {bad}, {ov}"));
                        }
                        let den = self.value(format!("select i1 {bad}, i32 1, i32 {r}"));
                        let q = self.value(format!(
                            "{} i32 {l}, {den}",
                            if x == 491 { "sdiv" } else { "udiv" }
                        ));
                        self.value(format!("select i1 {bad}, i32 0, i32 {q}"))
                    }
                };
                self.write(4 * d, "i32", &v);
                if i.rc() {
                    self.compare(0, &v, "0", true);
                }
            }
            // Without the overflow forms, whose opcodes are 512 higher.
            31 if matches!(x, 8 | 10 | 136 | 138 | 200 | 202 | 232 | 234) => {
                let mut l = g(self, a);
                let r = match x {
                    200 | 202 => "0".to_string(),
                    232 | 234 => "-1".to_string(),
                    _ => g(self, b),
                };
                let (v, ca) = match x {
                    8 => (
                        self.value(format!("sub i32 {r}, {l}")),
                        self.value(format!("icmp uge i32 {r}, {l}")),
                    ),
                    10 => {
                        let v = self.value(format!("add i32 {l}, {r}"));
                        let ca = self.value(format!("icmp ult i32 {v}, {l}"));
                        (v, ca)
                    }
                    _ => {
                        if matches!(x, 136 | 200 | 232) {
                            l = self.value(format!("xor i32 {l}, -1"));
                        }
                        let l = self.value(format!("zext i32 {l} to i64"));
                        let r = self.value(format!("zext i32 {r} to i64"));
                        let ca = self.read(710, "i8");
                        let ca = self.value(format!("zext i8 {ca} to i64"));
                        let sum = self.value(format!("add i64 {l}, {r}"));
                        let sum = self.value(format!("add i64 {sum}, {ca}"));
                        let v = self.value(format!("trunc i64 {sum} to i32"));
                        let ca = self.value(format!("icmp ugt i64 {sum}, 4294967295"));
                        (v, ca)
                    }
                };
                let ca = self.value(format!("zext i1 {ca} to i8"));
                self.write(710, "i8", &ca);
                self.write(4 * d, "i32", &v);
                if i.rc() {
                    self.compare(0, &v, "0", true);
                }
            }
            31 if matches!(
                x,
                24 | 26 | 28 | 60 | 124 | 284 | 316 | 412 | 444 | 476 | 536 | 792 | 824 | 922 | 954
            ) =>
            {
                let l = g(self, d);
                let v = match x {
                    26 => self.value(format!("call i32 @llvm.ctlz.i32(i32 {l}, i1 false)")),
                    922 | 954 => {
                        let w = if x == 922 { 16 } else { 8 };
                        let v = self.value(format!("trunc i32 {l} to i{w}"));
                        self.value(format!("sext i{w} {v} to i32"))
                    }
                    24 | 536 => {
                        let r = g(self, b);
                        let n = self.value(format!("and i32 {r}, 63"));
                        let n = self.value(format!("zext i32 {n} to i64"));
                        let l = self.value(format!("zext i32 {l} to i64"));
                        let v = self.value(format!(
                            "{} i64 {l}, {n}",
                            if x == 24 { "shl" } else { "lshr" }
                        ));
                        self.value(format!("trunc i64 {v} to i32"))
                    }
                    792 => {
                        // The low half keeps the bits shifted out. From 32 on, it also gets copies of the sign.
                        let r = g(self, b);
                        let n = self.value(format!("and i32 {r}, 63"));
                        let n = self.value(format!("zext i32 {n} to i64"));
                        let wide = self.value(format!("zext i32 {l} to i64"));
                        let wide = self.value(format!("shl i64 {wide}, 32"));
                        let wide = self.value(format!("ashr i64 {wide}, {n}"));
                        let low = self.value(format!("trunc i64 {wide} to i32"));
                        let bits = self.value(format!("icmp ne i32 {low}, 0"));
                        let neg = self.value(format!("icmp slt i32 {l}, 0"));
                        let ca = self.value(format!("and i1 {neg}, {bits}"));
                        let ca = self.value(format!("zext i1 {ca} to i8"));
                        self.write(710, "i8", &ca);
                        let v = self.value(format!("lshr i64 {wide}, 32"));
                        self.value(format!("trunc i64 {v} to i32"))
                    }
                    824 => {
                        let neg = self.value(format!("icmp slt i32 {l}, 0"));
                        let low = self.value(format!("and i32 {l}, {}", (1u32 << b) - 1));
                        let bits = self.value(format!("icmp ne i32 {low}, 0"));
                        let ca = self.value(format!("and i1 {neg}, {bits}"));
                        let ca = self.value(format!("zext i1 {ca} to i8"));
                        self.write(710, "i8", &ca);
                        self.value(format!("ashr i32 {l}, {b}"))
                    }
                    _ => {
                        let mut r = g(self, b);
                        if matches!(x, 60 | 412) {
                            r = self.value(format!("xor i32 {r}, -1"));
                        }
                        let kind = match x {
                            28 | 60 | 476 => "and",
                            284 | 316 => "xor",
                            _ => "or",
                        };
                        let v = self.value(format!("{kind} i32 {l}, {r}"));
                        if matches!(x, 124 | 284 | 476) {
                            self.value(format!("xor i32 {v}, -1"))
                        } else {
                            v
                        }
                    }
                };
                self.write(4 * a, "i32", &v);
                if i.rc() {
                    self.compare(0, &v, "0", true);
                }
            }
            42 | 43 | 46 | 47 | 56 | 57 | 60 | 61 => {
                let disp = if op >= 56 {
                    ((i.0 << 20) as i32 >> 20) as u32
                } else {
                    i.simm()
                };
                let addr = match a {
                    0 if disp >= 0xffffff00 => Address::AbsCore(disp),
                    0 => Address::AbsNormal(disp),
                    1 => Address::StackR1(disp),
                    _ => Address::RegDisp(a, disp),
                };
                if op < 44 {
                    self.memory(
                        pc,
                        Op::Memory {
                            addr,
                            reg: d,
                            store: false,
                            width: 16,
                            float: false,
                            update: (op == 43).then_some(a),
                        },
                        Form::Signed,
                    );
                } else if op < 48 {
                    self.multiple(pc, addr, d, op == 47);
                } else {
                    let raw = self.address(addr);
                    let update = op & 1 != 0;
                    if op >= 60 {
                        self.psq_store(addr, &raw, i.0, update);
                    }
                    let ea = if a == 1 || op >= 60 && !update {
                        raw.clone()
                    } else {
                        self.value(format!("call i32 @ir_core(ptr %c, i32 {raw}) strictfp"))
                    };
                    if op < 60 {
                        self.psq_load(d, &ea, i.0);
                    }
                    if update {
                        self.write(4 * a, "i32", if a == 0 { &ea } else { &raw });
                    }
                }
            }
            63 if matches!(x, 0 | 32) && !i.rc() => {
                let v = if let Some([l, r]) = self.singles([128 + 8 * a, 128 + 8 * b]) {
                    let denormal = self.flushes([&l, &r]).unwrap_or("false".into());
                    self.value(format!(
                        "call i32 @single_compare(ptr %c, float {}, float {}, i1 {denormal}) strictfp",
                        l.value, r.value
                    ))
                } else {
                    let l = self.arithmetic(128 + 8 * a);
                    let r = self.arithmetic(128 + 8 * b);
                    self.value(format!(
                        "call i32 @ir_compare(ptr %c, double {l}, double {r}) strictfp"
                    ))
                };
                let v = self.value(format!("trunc i32 {v} to i8"));
                self.write(700 + i.crf(), "i8", &v);
            }
            // mcrfs clears the exception bits that it copies.
            63 if x == 64 => {
                let shift = 28 - 4 * (i.0 >> 18 & 7);
                let p = self.ptr(684);
                let old = self.value(format!("load i32, ptr {p}"));
                let v = self.value(format!("lshr i32 {old}, {shift}"));
                let v = self.value(format!("trunc i32 {v} to i8"));
                let v = self.value(format!("and i8 {v}, 15"));
                writeln!(
                    self.code,
                    "  call void @ir_fpscr(ptr %c, i32 {}, i32 0, i32 0) strictfp",
                    0x9ff8_0700u32 & (0xf << shift)
                )
                .unwrap();
                self.mode_changes();
                self.write(700 + i.crf(), "i8", &v);
            }
            63 if x == 583 => {
                let p = self.ptr(684);
                let v = self.value(format!("load i32, ptr {p}"));
                let v = self.value(format!("zext i32 {v} to i64"));
                let v = self.value(format!("or i64 {v}, -2251799813685248"));
                let v = self.value(format!("bitcast i64 {v} to double"));
                self.write(128 + 8 * d, "double", &v);
            }
            63 if matches!(x, 40 | 72 | 136 | 264) && !i.rc() => {
                let v = self.read_fp(128 + 8 * b);
                let v = self.signed(v, x);
                self.write_fp(128 + 8 * d, v);
            }
            59 if x & 31 == 18
                && !i.rc()
                && let Some(operands) = self.operands([128 + 8 * a, 128 + 8 * b]) =>
            {
                let v = self.single_op("divide", &operands);
                self.write_single(d, v);
            }
            59 if matches!(x & 31, 28..=31)
                && !i.rc()
                && let Some([l, m, mut r]) = self.operands([a, i.c(), b].map(|n| 128 + 8 * n)) =>
            {
                if x & 1 == 0 {
                    r = self.negated("", r);
                }
                let v = self.single_op("fma", &[l, m, r]);
                let v = if x & 2 != 0 {
                    self.value(format!("fneg float {v}"))
                } else {
                    v
                };
                self.write_single(d, v);
            }
            59 | 63 if matches!(x & 31, 18 | 28..=31) && !i.rc() => {
                let l = self.arithmetic(128 + 8 * a);
                let mut r = self.arithmetic(128 + 8 * b);
                let negate = x & 31 != 18 && x & 2 != 0;
                let v = if x & 31 == 18 {
                    self.value(format!(
                        "call double @ir_div(ptr %c, double {l}, double {r}) strictfp"
                    ))
                } else {
                    let m = self.arithmetic(128 + 8 * i.c());
                    if x & 1 == 0 {
                        r = self.value(format!("fneg double {r}"));
                    }
                    if op == 59 {
                        let mut v = self.value(format!(
                            "call float @fused_single(ptr %c, double {l}, double {m}, double {r}) strictfp"
                        ));
                        // The console negates what it has rounded.
                        if negate {
                            v = self.value(format!("fneg float {v}"));
                        }
                        self.write_single(d, v);
                        return Some(());
                    }
                    self.value(format!(
                        "call double @fused(double {l}, double {m}, double {r}) strictfp"
                    ))
                };
                if op == 59 {
                    let v = self.round(&v);
                    self.write_single(d, v);
                } else {
                    let v = if negate {
                        self.value(format!("fneg double {v}"))
                    } else {
                        v
                    };
                    self.write(128 + 8 * d, "double", &v);
                }
            }
            // fres
            59 if x & 31 == 24 && !i.rc() => {
                let r = self.arithmetic(128 + 8 * b);
                let v = self.value(format!(
                    "call double @estimate(ptr %c, double {r}, i1 false) strictfp"
                ));
                let v = self.round(&v);
                self.write_single(d, v);
            }
            59 | 63 if x & 31 == 22 => {
                let r = self.arithmetic(128 + 8 * b);
                let v = self.value(format!(r#"call double @llvm.experimental.constrained.sqrt.f64(double {r}, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp"#));
                if op == 59 {
                    let v = self.round(&v);
                    self.write_single(d, v);
                } else {
                    self.write(128 + 8 * d, "double", &v);
                }
            }
            // frsqrte
            63 if x & 31 == 26 && !i.rc() => {
                let r = self.arithmetic(128 + 8 * b);
                let v = self.value(format!(
                    "call double @estimate(ptr %c, double {r}, i1 true) strictfp"
                ));
                self.write(128 + 8 * d, "double", &v);
            }
            // ps_cmp: the first two compare lane 0, the others lane 1. FPSCR and SO stay.
            4 if matches!(x, 0 | 32 | 64 | 96) => {
                let lane = if x < 64 { 128 } else { 384 };
                let l = self.arithmetic(lane + 8 * a);
                let r = self.arithmetic(lane + 8 * b);
                let mut v = "1".to_string();
                for (predicate, bit) in [("oeq", 2), ("ogt", 4), ("olt", 8)] {
                    let test = self.value(format!("fcmp {predicate} double {l}, {r}"));
                    v = self.value(format!("select i1 {test}, i8 {bit}, i8 {v}"));
                }
                self.write(700 + i.crf(), "i8", &v);
            }
            // Indexed quantized loads and stores. The helpers take W and the GQR number where
            // psq_l and psq_st have them.
            4 if matches!(x & 63, 6 | 7 | 38 | 39) => {
                let store = x & 1 != 0;
                let update = x & 32 != 0;
                let word = (if store { 60 } else { 56 }) << 26
                    | d << 21
                    | (i.0 >> 10 & 1) << 15
                    | (i.0 >> 7 & 7) << 12;
                let addr = Address::Indexed(a, b);
                let raw = self.address(addr);
                if store {
                    self.psq_store(addr, &raw, word, update);
                } else {
                    let ea = self.value(format!("call i32 @ir_core(ptr %c, i32 {raw}) strictfp"));
                    self.psq_load(d, &ea, word);
                }
                if update {
                    self.write(4 * a, "i32", &raw);
                }
            }
            4 if matches!(x, 528 | 560 | 592 | 624) && !i.rc() => {
                let l = self.read_fp(128 + 8 * a + if x & 64 != 0 { 256 } else { 0 });
                let r = self.read_fp(128 + 8 * b + if x & 32 != 0 { 256 } else { 0 });
                self.write_fp(128 + 8 * d, l);
                self.write_fp(384 + 8 * d, r);
            }
            4 if x == 72 && !i.rc() => {
                let lanes = self.read_lanes(b);
                for (off, v) in [128, 384].into_iter().zip(lanes) {
                    self.write_fp(off + 8 * d, v);
                }
            }
            4 if matches!(x, 40 | 136 | 264) && !i.rc() => {
                let lanes = self.read_lanes(b);
                if lanes.iter().all(|v| matches!(v, FpValue::Double(_))) {
                    let mut v = self.read_pair(b);
                    let (magnitude, negate) = signs(x);
                    if magnitude {
                        v = self.value(format!(
                            "call <2 x double> @llvm.fabs.v2f64(<2 x double> {v})"
                        ));
                    }
                    if negate {
                        v = self.value(format!("fneg <2 x double> {v}"));
                    }
                    self.write_pair(d, &v);
                } else {
                    let lanes = lanes.map(|v| self.signed(v, x));
                    for (off, v) in both(d).into_iter().zip(lanes) {
                        self.write_fp(off, v);
                    }
                }
            }
            4 if matches!(x & 31, 12..=15 | 18 | 28..=31)
                && !i.rc()
                && self.single_pair(i).is_some() => {}
            4 if matches!(x & 31, 12..=15 | 18 | 24 | 26 | 28..=31) && !i.rc() => {
                let v = match x & 31 {
                    18 => {
                        let l = self.arithmetic_pair(a);
                        let r = self.arithmetic_pair(b);
                        self.constrained_pair("fdiv", &[&l, &r])
                    }
                    // ps_res and ps_rsqrte
                    kind @ (24 | 26) => {
                        let r = self.arithmetic_pair(b);
                        self.value(format!(
                            "call <2 x double> @estimate_pair(ptr %c, <2 x double> {r}, i1 {}) strictfp",
                            kind == 26
                        ))
                    }
                    kind => {
                        let l = self.arithmetic_pair(a);
                        let m = if kind < 16 {
                            self.splat(128 + 8 * i.c() + 256 * (kind & 1))
                        } else {
                            self.arithmetic_pair(i.c())
                        };
                        if kind < 14 {
                            self.constrained_pair("fmul", &[&l, &m])
                        } else {
                            let mut r = self.arithmetic_pair(b);
                            if matches!(kind, 28 | 30) {
                                r = self.value(format!("fneg <2 x double> {r}"));
                            }
                            let mut v = self.value(format!("call <2 x float> @fused_single_pair(ptr %c, <2 x double> {l}, <2 x double> {m}, <2 x double> {r}) strictfp"));
                            // The console negates what it has rounded.
                            if kind >= 30 {
                                v = self.value(format!("fneg <2 x float> {v}"));
                            }
                            self.write_single_pair(d, &v);
                            return Some(());
                        }
                    }
                };
                self.write_rounded_pair(d, &v);
            }
            _ => return None,
        }
        Some(())
    }
}
