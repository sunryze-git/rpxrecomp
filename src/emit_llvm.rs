//! Textual LLVM backend for x86-64 Linux. Reject an entire function before publishing any IR.
use crate::analysis::{Function, Program};
use crate::ir::{Address, Binary, Instruction, Leaf, Op, Operand};
use crate::ppc::Flow;
use std::fmt::Write;

pub const HEADER: &str = include_str!("llvm_helpers.ll");

#[derive(Default)]
struct Builder {
    code: String,
    next: u32,
}
impl Builder {
    fn value(&mut self, expr: String) -> String {
        self.next += 1;
        let v = format!("%v{}", self.next);
        writeln!(self.code, "  {v} = {expr}").unwrap();
        v
    }
    fn ptr(&mut self, offset: u32) -> String {
        self.value(format!("getelementptr i8, ptr %c, i64 {offset}"))
    }
    fn read(&mut self, offset: u32, ty: &str) -> String {
        let p = self.ptr(offset);
        self.value(format!("load {ty}, ptr {p}"))
    }
    fn write(&mut self, offset: u32, ty: &str, v: &str) {
        let p = self.ptr(offset);
        writeln!(self.code, "  store {ty} {v}, ptr {p}").unwrap();
    }
    fn arg(&mut self, v: Operand) -> String {
        match v {
            Operand::Reg(n) => self.read(n * 4, "i32"),
            Operand::Imm(n) => n.to_string(),
        }
    }
    fn round(&mut self, v: &str) -> String {
        let f=self.value(format!("call float @llvm.experimental.constrained.fptrunc.f32.f64(double {v}, metadata !\"round.dynamic\", metadata !\"fpexcept.strict\") strictfp"));
        self.value(format!("call double @llvm.experimental.constrained.fpext.f64.f32(float {f}, metadata !\"fpexcept.strict\") strictfp"))
    }
    fn address(&mut self, addr: Address) -> String {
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
    fn memory(&mut self, pc: u32, op: Op) {
        let Op::Memory {
            addr,
            reg,
            store,
            width,
            float,
            update,
        } = op
        else {
            unreachable!()
        };
        let ea = self.address(addr);
        let stack = matches!(addr, Address::StackR1(_));
        let off = if float { 128 + 8 * reg } else { 4 * reg };
        let ty = if float { "double" } else { "i32" };
        let mut bits = String::new();
        if store {
            let v = self.read(off, ty);
            bits = match (float, width) {
                (true, 32) => self.value(format!("call i32 @cut(double {v}) strictfp")),
                (true, 64) => self.value(format!("bitcast double {v} to i64")),
                (false, 8 | 16) => self.value(format!("trunc i32 {v} to i{width}")),
                _ => v,
            };
        }
        let mut mapped = ea.clone();
        if store || !matches!(addr, Address::StackR1(_) | Address::AbsNormal(_)) {
            let threshold = if store { 0xfc2a0000u32 } else { 0xffffff00 };
            let high = self.value(format!("icmp uge i32 {ea}, {threshold}"));
            writeln!(
                self.code,
                "  br i1 {high}, label %slow{pc}, label %fast{pc}, !prof !0\nslow{pc}:"
            )
            .unwrap();
            if store {
                let wide = if width == 64 {
                    bits.clone()
                } else {
                    self.value(format!("zext i{width} {bits} to i64"))
                };
                writeln!(self.code,"  call void @ir_store(ptr %c, i32 {ea}, i64 {wide}, i32 {width}, i32 {}) strictfp\n  br label %done{pc}\nfast{pc}:",stack as u8).unwrap();
            } else {
                let core = self.value(format!("call i32 @ir_core(ptr %c, i32 {ea}) strictfp"));
                writeln!(
                    self.code,
                    "  br label %join{pc}\nfast{pc}:\n  br label %join{pc}\njoin{pc}:"
                )
                .unwrap();
                mapped = self.value(format!(
                    "phi i32 [ {core}, %slow{pc} ], [ {ea}, %fast{pc} ]"
                ));
            }
        }
        let ix = self.value(format!("zext i32 {mapped} to i64"));
        let p = self.value(format!("getelementptr i8, ptr %mem, i64 {ix}"));
        if !store {
            bits = self.value(format!("load i{width}, ptr {p}, align 1"))
        }
        if width != 8 {
            bits = self.value(format!(
                "call i{width} @llvm.bswap.i{width}(i{width} {bits})"
            ))
        }
        if store {
            writeln!(
                self.code,
                "  store i{width} {bits}, ptr {p}, align 1\n  br label %done{pc}\ndone{pc}:"
            )
            .unwrap();
        } else {
            let v = match (float, width) {
                (true, 32) => self.value(format!("call double @widen(i32 {bits}) strictfp")),
                (true, 64) => self.value(format!("bitcast i64 {bits} to double")),
                (false, 8 | 16) => self.value(format!("zext i{width} {bits} to i32")),
                _ => bits,
            };
            self.write(off, ty, &v);
            if float && width == 32 {
                self.write(off + 256, ty, &v)
            }
        }
        if let Some(a) = update {
            self.write(a * 4, "i32", &ea)
        }
    }
}

fn mnemonic(kind: Binary) -> &'static str {
    match kind {
        Binary::Add => "add",
        Binary::Sub => "sub",
        Binary::Mul => "mul",
        Binary::And => "and",
        Binary::Or => "or",
        Binary::Xor => "xor",
    }
}

pub fn lower(
    program: &Program<'_>,
    f: &Function,
    polls: bool,
    eligible: impl Fn(u32) -> bool,
) -> Option<String> {
    let entry = f.entry;
    let last = *f.body.last()?;
    if f.body.first() != Some(&entry)
        || (last - entry) / 4 + 1 != f.body.len() as u32
        || program.word(last)? != 0x4e800020
        || program.lr_entry(f, last).is_some()
    {
        return None;
    }
    let mut ops = Vec::new();
    for &pc in &f.body {
        if program.rpx.import_branches.contains_key(&pc) {
            return None;
        }
        let op = Instruction::decode(program.word(pc)?, pc).op;
        match op {
            Op::Branch(Flow::IndirectCall)
                if program.word(pc)? == 0x4e800421
                    && !program.rpx.landing_pads.contains_key(&pc) =>
            {
                ops.push((pc, op))
            }
            Op::Branch(Flow::Call(t))
                if t != pc + 4
                    && eligible(t)
                    && program.entries.contains(&t)
                    && !program.rpx.landing_pads.contains_key(&pc) =>
            {
                ops.push((pc, op))
            }
            Op::Branch(_) | Op::Unknown | Op::Syscall => return None,
            Op::Bdnz(t) if t > pc || !f.labels.contains(&t) => return None,
            Op::Return if pc != last => return None,
            _ => ops.push((pc, op)),
        }
    }
    let mut b = Builder::default();
    writeln!(b.code,"define hidden void @fn_{entry:08X}(ptr %c) strictfp {{\n  %base = load ptr, ptr @ir_mem_base\n  tail call fastcc void @body_{entry:08X}(ptr %c, ptr %base) strictfp\n  ret void\n}}\ndefine internal fastcc void @body_{entry:08X}(ptr %c, ptr %mem) strictfp {{").unwrap();
    let mut helpers = String::new();
    for &(pc, op) in &ops {
        if f.labels.contains(&pc) {
            writeln!(b.code, "  br label %L{pc}\nL{pc}:").unwrap()
        }
        match op {
            Op::Alu(kind, d, l, r) => {
                let l = b.arg(l);
                let r = b.arg(r);
                let v = b.value(format!("{} i32 {l}, {r}", mnemonic(kind)));
                b.write(d * 4, "i32", &v);
            }
            Op::Rotate {
                dst,
                src,
                shift,
                mask,
            } => {
                let v = b.read(src * 4, "i32");
                let v = b.value(format!(
                    "call i32 @llvm.fshl.i32(i32 {v}, i32 {v}, i32 {shift})"
                ));
                let v = b.value(format!("and i32 {v}, {mask}"));
                b.write(dst * 4, "i32", &v);
            }
            Op::Memory { .. } => b.memory(pc, op),
            Op::Float {
                kind,
                dst,
                left,
                right,
                single,
                paired,
            } => {
                for lane in 0..=u32::from(paired) {
                    let off = 128 + lane * 256;
                    let l = b.read(off + 8 * left, "double");
                    let r = b.read(off + 8 * right, "double");
                    let v=b.value(format!("call double @llvm.experimental.constrained.f{}.f64(double {l}, double {r}, metadata !\"round.dynamic\", metadata !\"fpexcept.strict\") strictfp",mnemonic(kind)));
                    let v = if single { b.round(&v) } else { v };
                    b.write(off + 8 * dst, "double", &v);
                    if single && !paired {
                        b.write(384 + 8 * dst, "double", &v)
                    }
                }
            }
            Op::Round(d, s) | Op::Convert(d, s, _) => {
                let v = b.read(128 + 8 * s, "double");
                let v = if let Op::Convert(_, _, z) = op {
                    b.value(format!(
                        "call double @ir_convert(double {v}, i32 {}) strictfp",
                        z as u8
                    ))
                } else {
                    let v = b.round(&v);
                    b.write(384 + 8 * d, "double", &v);
                    v
                };
                b.write(128 + 8 * d, "double", &v);
            }
            Op::Fpscr {
                mask,
                source,
                set_bit,
            } => {
                let v = match source {
                    Operand::Imm(n) => n.to_string(),
                    Operand::Reg(n) => b.read(128 + 8 * n, "i32"),
                };
                writeln!(
                    b.code,
                    "  call void @ir_fpscr(ptr %c, i32 {mask}, i32 {v}, i32 {}) strictfp",
                    set_bit as u8
                )
                .unwrap();
            }
            Op::Branch(Flow::IndirectCall) => {
                b.write(640, "i32", &(pc + 4).to_string());
                let ctr = b.read(644, "i32");
                let target = b.value(format!("call ptr @ir_lookup(i32 {ctr}) strictfp"));
                writeln!(b.code, "  call void {target}(ptr %c) strictfp").unwrap();
            }
            Op::Reservation(addr, d, store) => {
                let ea = b.address(addr);
                if store {
                    let v = b.read(4 * d, "i32");
                    writeln!(
                        b.code,
                        "  call void @ir_conditional(ptr %c, i32 {ea}, i32 {v}) strictfp"
                    )
                    .unwrap();
                } else {
                    let v = b.value(format!("call i32 @ir_reserve(ptr %c, i32 {ea}) strictfp"));
                    b.write(4 * d, "i32", &v);
                }
            }
            Op::Branch(Flow::Call(t)) => {
                let leaf = Leaf::analyze(program, t)?;
                let Op::Alu(kind, d, l, r) = leaf.op else {
                    return None;
                };
                debug_assert_eq!(leaf.live_out, leaf.clobbers);
                debug_assert_eq!(leaf.live_out.0, 1 << d);
                let mut params = Vec::new();
                let mut args = Vec::new();
                for n in 0..32 {
                    if leaf.live_in.0 & (1 << n) != 0 {
                        params.push(format!("i32 %r{n}"));
                        args.push(format!("i32 {}", b.read(4 * n, "i32")));
                    }
                }
                let arg = |o| match o {
                    Operand::Imm(v) => v.to_string(),
                    Operand::Reg(n) => format!("%r{n}"),
                };
                let name = format!("leaf_{entry}_{pc}");
                writeln!(helpers,"define internal fastcc i32 @{name}({}) {{\n  %result = {} i32 {}, {}\n  ret i32 %result\n}}",params.join(", "),mnemonic(kind),arg(l),arg(r)).unwrap();
                b.write(640, "i32", &(pc + 4).to_string());
                let v = b.value(format!("call fastcc i32 @{name}({})", args.join(", ")));
                b.write(d * 4, "i32", &v);
            }
            Op::Link(n, set) => {
                let (src, dst) = if set { (4 * n, 640) } else { (640, 4 * n) };
                let v = b.read(src, "i32");
                b.write(dst, "i32", &v);
            }
            Op::Overflow(kind, d, a, r, record) => {
                let (a, r) = if kind == Binary::Sub { (r, a) } else { (a, r) };
                let l = b.read(a * 4, "i32");
                let r = b.read(r * 4, "i32");
                let pair = b.value(format!(
                    "call {{i32,i1}} @llvm.s{}.with.overflow.i32(i32 {l}, i32 {r})",
                    mnemonic(kind)
                ));
                let v = b.value(format!("extractvalue {{i32,i1}} {pair}, 0"));
                let flag = b.value(format!("extractvalue {{i32,i1}} {pair}, 1"));
                let ov = b.value(format!("zext i1 {flag} to i8"));
                let so = b.read(708, "i8");
                let so = b.value(format!("or i8 {so}, {ov}"));
                b.write(709, "i8", &ov);
                b.write(708, "i8", &so);
                b.write(4 * d, "i32", &v);
                if record {
                    let neg = b.value(format!("icmp slt i32 {v}, 0"));
                    let zero = b.value(format!("icmp eq i32 {v}, 0"));
                    let cr = b.value(format!("select i1 {neg}, i8 8, i8 4"));
                    let cr = b.value(format!("select i1 {zero}, i8 2, i8 {cr}"));
                    let cr = b.value(format!("or i8 {cr}, {so}"));
                    b.write(700, "i8", &cr);
                }
            }
            Op::Mtctr(n) => {
                let v = b.read(n * 4, "i32");
                b.write(644, "i32", &v)
            }
            Op::Bdnz(t) => {
                let ctr = b.read(644, "i32");
                let v = b.value(format!("sub i32 {ctr}, 1"));
                b.write(644, "i32", &v);
                let take = b.value(format!("icmp ne i32 {v}, 0"));
                writeln!(
                    b.code,
                    "  br i1 {take}, label %back{pc}, label %next{pc}\nback{pc}:"
                )
                .unwrap();
                if ops.iter().any(|&(a, o)| {
                    a >= t
                        && a <= pc
                        && matches!(o, Op::Memory { .. } | Op::Reservation(..) | Op::Branch(_))
                }) {
                    b.code
                        .push_str("  call void asm sideeffect \"\", \"~{memory}\"()\n");
                }
                if polls {
                    let p = b.ptr(712);
                    let att = b.value(format!("load atomic i8, ptr {p} monotonic, align 1"));
                    let test = b.value(format!("icmp ne i8 {att}, 0"));
                    writeln!(b.code,"  br i1 {test}, label %interrupt{pc}, label %L{t}, !prof !0\ninterrupt{pc}:\n  call void @ppc_interrupt(ptr %c, i32 {pc}) strictfp").unwrap();
                }
                writeln!(b.code, "  br label %L{t}\nnext{pc}:").unwrap();
            }
            Op::Return => b.code.push_str("  ret void\n}\n"),
            _ => unreachable!(),
        }
    }
    b.code.push_str(&helpers);
    Some(b.code)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::rpx::Rpx;
    use std::process::Command;

    #[test]
    #[ignore = "requires Linux x86-64 and clang, run by check-ppc-diff-llvm"]
    fn llvm_edges() {
        let scratch = crate::title::Staging::new(&std::env::temp_dir().join("llvm-edges")).unwrap();
        let mut ir = HEADER.to_string();
        let blr = 0x4e800020;
        for (entry, words) in [
            (0x1000, vec![0x90830004, 0x80a30004, blr]),
            (0x2000, vec![0x38630001, 0x4200fffc, blr]),
            (0x3000, vec![0x48000009, blr, 0x38630007, blr]),
            (0x4000, vec![0x4e800421, blr]),
        ] {
            let rpx = Rpx::from_code(entry, entry, &words);
            let program = Program::analyze(&rpx, &Default::default());
            let f = &program.functions[0];
            let body = lower(&program, f, true, |_| true).unwrap();
            if entry == 0x2000 {
                assert!(!body.contains("~{memory}"));
                assert!(body.contains("load atomic"));
            }
            if entry == 0x3000 {
                assert!(lower(&program, f, true, |_| false).is_none());
            }
            ir.push_str(&body);
        }
        let ll = scratch.path.join("edges.ll");
        let exe = scratch.path.join("edges");
        std::fs::write(&ll, ir).unwrap();
        assert!(
            Command::new("clang")
                .args(["-O2", "-Iruntime", "tests/llvm_edges.c"])
                .arg(ll)
                .arg("-lm")
                .arg("-o")
                .arg(&exe)
                .status()
                .unwrap()
                .success()
        );
        assert!(Command::new(exe).status().unwrap().success());
    }
}
