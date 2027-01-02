//! Lowers loads and stores.
use super::Builder;
use super::context::{Boundary, Effects};
use crate::ir::{Address, Op};
use crate::ppc::Insn;
use std::fmt::Write;

/// How a loaded or stored integer differs from a plain big-endian one.
#[derive(Clone, Copy, PartialEq)]
pub(super) enum Form {
    Plain,
    Signed,
    Reversed,
}

impl Builder {
    pub(super) fn address(&mut self, addr: Address) -> String {
        let (a, rhs) = match addr {
            Address::AbsCore(v) | Address::AbsNormal(v) => return v.to_string(),
            Address::StackR1(d) => (1, d.to_string()),
            Address::RegDisp(a, d) => (a, d.to_string()),
            Address::Indexed(a, b) => (a, self.read(b * 4, "i32")),
        };
        if a == 0 {
            return rhs;
        }
        let l = self.read(a * 4, "i32");
        self.value(format!("add i32 {l}, {rhs}"))
    }
    /// Map the initial address once, as in lmw/stmw. Keep wrapping, per-core
    /// remapping and individual gather checks in the cold implementation.
    pub(super) fn multiple(&mut self, pc: u32, addr: Address, first: u32, store: bool) {
        let ea = self.address(addr);
        let boundary = Boundary::Helper(Effects::transfer(u128::from(u32::MAX << first), store));
        self.boundary(false, boundary);
        if self.checked {
            let limit = 0xfc2a0000u32 - 4 * (32 - first);
            let high = self.value(format!("icmp ugt i32 {ea}, {limit}"));
            writeln!(
                self.code,
                "  br i1 {high}, label %slow{pc}, label %fast{pc}, !prof !0\nslow{pc}:"
            )
            .unwrap();
            let mapped = if matches!(addr, Address::StackR1(_)) {
                ea.clone()
            } else {
                self.value(format!("call i32 @ir_core(ptr %c, i32 {ea}) strictfp"))
            };
            writeln!(self.code,"  call void @ir_multiple(ptr %c, i32 {mapped}, i32 {first}, i32 {}) strictfp\n  br label %done{pc}\nfast{pc}:",u8::from(store)).unwrap();
        }
        let ix = self.value(format!("zext i32 {ea} to i64"));
        let base = self.value(format!("getelementptr i8, ptr %mem, i64 {ix}"));
        let mut reg = first;
        while reg < 32 {
            let (t, intrinsic, len) = if reg <= 28 {
                ("<4 x i32>", "v4i32", 4)
            } else {
                ("i32", "i32", 1)
            };
            let ctx = self.ptr(4 * reg);
            let mem = self.value(format!(
                "getelementptr i8, ptr {base}, i64 {}",
                4 * (reg - first)
            ));
            let (from, to) = if store { (ctx, mem) } else { (mem, ctx) };
            let v = self.value(format!("load {t}, ptr {from}, align 1"));
            let v = self.value(format!("call {t} @llvm.bswap.{intrinsic}({t} {v})"));
            writeln!(self.code, "  store {t} {v}, ptr {to}, align 1").unwrap();
            reg += len;
        }
        if self.checked {
            writeln!(self.code, "  br label %done{pc}\ndone{pc}:").unwrap();
        }
        self.boundary(true, boundary);
    }
    /// lswi and stswi: `count` bytes to or from the registers from `first`, four in each.
    pub(super) fn string(&mut self, pc: u32, i: Insn) {
        let (first, store) = (i.d(), i.xo() == 725);
        let count = if i.b() == 0 { 32 } else { i.b() };
        let ea = if i.a() == 0 {
            "0".to_string()
        } else {
            let base = self.read(4 * i.a(), "i32");
            self.value(format!("call i32 @ir_core(ptr %c, i32 {base}) strictfp"))
        };
        let registers = (0..count.div_ceil(4)).fold(0u128, |m, n| m | 1 << ((first + n) & 31));
        let boundary = Boundary::Helper(Effects::transfer(registers, store));
        self.boundary(false, boundary);
        let high = self.value(format!("icmp ugt i32 {ea}, {}", 0xfc2a0000u32 - count));
        writeln!(
            self.code,
            "  br i1 {high}, label %slow{pc}, label %fast{pc}, !prof !0\nslow{pc}:\n  \
             call void @ir_string(ptr %c, i32 {first}, i32 {ea}, i32 {count}, i32 {}) strictfp\n  \
             br label %done{pc}\nfast{pc}:",
            u8::from(store)
        )
        .unwrap();
        let ix = self.value(format!("zext i32 {ea} to i64"));
        let base = self.value(format!("getelementptr i8, ptr %mem, i64 {ix}"));
        for at in (0..count).step_by(4) {
            let register = self.ptr(4 * ((first + at / 4) & 31));
            let word = self.value(format!("getelementptr i8, ptr {base}, i64 {at}"));
            if at + 4 <= count {
                let (from, to) = if store {
                    (register, word)
                } else {
                    (word, register)
                };
                let v = self.value(format!("load i32, ptr {from}, align 1"));
                let v = self.value(format!("call i32 @llvm.bswap.i32(i32 {v})"));
                writeln!(self.code, "  store i32 {v}, ptr {to}, align 1").unwrap();
                continue;
            }
            // The last register holds the rest in its upper bytes, and a load clears the others.
            let mut v = if store {
                self.value(format!("load i32, ptr {register}"))
            } else {
                "0".to_string()
            };
            for byte in 0..count - at {
                let shift = 24 - 8 * byte;
                let p = self.value(format!("getelementptr i8, ptr {word}, i64 {byte}"));
                if store {
                    let part = self.value(format!("lshr i32 {v}, {shift}"));
                    let part = self.value(format!("trunc i32 {part} to i8"));
                    writeln!(self.code, "  store i8 {part}, ptr {p}").unwrap();
                } else {
                    let part = self.value(format!("load i8, ptr {p}"));
                    let part = self.value(format!("zext i8 {part} to i32"));
                    let part = self.value(format!("shl i32 {part}, {shift}"));
                    v = self.value(format!("or i32 {v}, {part}"));
                }
            }
            if !store {
                writeln!(self.code, "  store i32 {v}, ptr {register}").unwrap();
            }
        }
        writeln!(self.code, "  br label %done{pc}\ndone{pc}:").unwrap();
        self.boundary(true, boundary);
    }
    // An unchanged base dominates every use up to the next label, transfer,
    // reload or register definition. D-form offsets are signed 16-bit. Reject
    // low bases as well for non-stack accesses that can wrap into the core page.
    pub(super) fn store_guard(&mut self, addr: Address, ea: &str, update: Option<u32>) -> String {
        if !self.checked {
            return "false".into();
        }
        let base = match addr {
            Address::StackR1(_) if update.is_none() => 1,
            Address::RegDisp(n, _) if update.is_none() => n,
            _ => return self.value(format!("icmp uge i32 {ea}, 4230610944")),
        };
        if let Some(test) = self.guards.get(&base) {
            return test.clone();
        }
        let r = self.read(base * 4, "i32");
        let test = if base == 1 {
            let start = 0xfc2a0000u32 - 0x20000;
            let rel = self.value(format!("sub i32 {r}, {start}"));
            self.value(format!("icmp ult i32 {rel}, {}", 0x60000 + 2 * 0x20000))
        } else {
            let rel = self.value(format!("sub i32 {r}, 32768"));
            self.value(format!("icmp uge i32 {rel}, {}", 0xfc2a0000u32 - 65536))
        };
        self.guards.insert(base, test.clone());
        test
    }
    fn host_pointer(&mut self, ea: &str) -> String {
        let ix = self.value(format!("zext i32 {ea} to i64"));
        self.value(format!("getelementptr i8, ptr %mem, i64 {ix}"))
    }
    pub(super) fn memory(&mut self, pc: u32, op: Op, form: Form) {
        let Op::Memory {
            addr,
            reg,
            store,
            width,
            float,
            update,
        } = op
        else {
            unreachable!("not a memory operation: {op:?}")
        };
        let stack = matches!(addr, Address::StackR1(_));
        let displaced = match addr {
            Address::StackR1(d) => Some((1, d)),
            Address::RegDisp(n, d) => Some((n, d)),
            _ => None,
        }
        .filter(|_| !self.checked && update.is_none());
        // The address, and the displacement that the host's instruction adds to it. A sum past either end of
        // guest memory faults, as no guest address near them is mapped (reserve_guest_memory in
        // runtime/core.cpp).
        let (ea, displacement) = match displaced {
            Some((base, d)) => (self.read(base * 4, "i32"), d as i32),
            None => (self.address(addr), 0),
        };
        let off = if float { 128 + 8 * reg } else { 4 * reg };
        let ty = if float { "double" } else { "i32" };
        let mut bits = String::new();
        if store {
            let v = if float && width == 32 {
                let v = self.read_fp(off);
                self.single_bits(v)
            } else {
                self.read(off, ty)
            };
            bits = match (float, width) {
                (true, 64) => self.value(format!("bitcast double {v} to i64")),
                (false, 8 | 16) => self.value(format!("trunc i32 {v} to i{width}")),
                _ => v,
            };
            if form == Form::Reversed {
                bits = self.value(format!(
                    "call i{width} @llvm.bswap.i{width}(i{width} {bits})"
                ));
            }
        }
        let mapped = if !self.checked {
            ea.clone()
        } else if store {
            let high = self.store_guard(addr, &ea, update);
            writeln!(
                self.code,
                "  br i1 {high}, label %slow{pc}, label %fast{pc}, !prof !0\nslow{pc}:"
            )
            .unwrap();
            if self.cold_stores || (stack && update.is_none()) {
                let kind = if stack { "stack" } else { "cold" };
                writeln!(
                    self.code,
                    "  call preserve_allcc void @{kind}_store{width}(ptr %c, i32 {ea}, i{width} {bits}) strictfp"
                )
            } else {
                let wide = if width == 64 {
                    bits.clone()
                } else {
                    self.value(format!("zext i{width} {bits} to i64"))
                };
                writeln!(
                    self.code,
                    "  call void @ir_store(ptr %c, ptr %mem, i32 {ea}, i64 {wide}, i32 {width}, i1 {stack}) strictfp"
                )
            }
            .unwrap();
            writeln!(self.code, "  br label %done{pc}\nfast{pc}:").unwrap();
            ea.clone()
        } else if matches!(addr, Address::StackR1(_) | Address::AbsNormal(_)) {
            ea.clone()
        } else {
            self.value(format!("call i32 @ir_core(ptr %c, i32 {ea}) strictfp"))
        };
        let mut p = self.host_pointer(&mapped);
        if displacement != 0 {
            p = self.value(format!("getelementptr i8, ptr {p}, i64 {displacement}"));
        }
        if !store {
            bits = self.value(format!("load i{width}, ptr {p}, align 1"));
        }
        // A reversed load is already in host order.
        if width != 8 && (store || form != Form::Reversed) {
            bits = self.value(format!(
                "call i{width} @llvm.bswap.i{width}(i{width} {bits})"
            ));
        }
        if store {
            writeln!(
                self.code,
                "  store{} i{width} {bits}, ptr {p}, align 1",
                // Other cores, the GPU and IOS can see each store outside the stack, in this order.
                if stack { "" } else { " volatile" }
            )
            .unwrap();
            if self.checked {
                writeln!(self.code, "  br label %done{pc}\ndone{pc}:").unwrap();
            }
        } else {
            if float && width == 32 {
                let single = self.value(format!("bitcast i32 {bits} to float"));
                self.write_both(reg, single, true);
            } else {
                let v = match (float, width) {
                    (true, 64) => self.value(format!("bitcast i64 {bits} to double")),
                    (false, 8 | 16) => {
                        let extend = if form == Form::Signed { "sext" } else { "zext" };
                        self.value(format!("{extend} i{width} {bits} to i32"))
                    }
                    _ => bits,
                };
                self.write(off, ty, &v);
            }
        }
        if let Some(a) = update {
            // Without a base register, C maps the constant before it writes it back.
            let ea = if matches!(addr, Address::AbsCore(_)) {
                self.value(format!("call i32 @ir_core(ptr %c, i32 {ea}) strictfp"))
            } else {
                ea
            };
            self.write(a * 4, "i32", &ea);
        }
    }
}
