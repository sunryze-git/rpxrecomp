//! Lowers floating-point and paired-single instructions.
use super::integer::mnemonic;
use super::{Builder, split_fp_record, supports};
use crate::analysis::{Function, Program};
use crate::ir::{Address, Op};
use crate::ppc::Insn;
use std::collections::BTreeMap;
use std::fmt::Write;

#[derive(Clone)]
pub(super) enum FpValue {
    Double(String),
    // Retain the actual rounded float. Re-narrowing after a change to NI
    // could flush a denormal, and a raw lfs may still be a signaling NaN.
    Rounded { wide: String, single: String },
    // wide is there when the slot needed the double too.
    Loaded { bits: String, wide: Option<String> },
}

impl Builder {
    pub(super) fn materialize(&mut self, v: FpValue) -> String {
        match v {
            FpValue::Double(v)
            | FpValue::Rounded { wide: v, .. }
            | FpValue::Loaded { wide: Some(v), .. } => v,
            FpValue::Loaded { bits, wide: None } => {
                self.value(format!("call double @widen(i32 {bits}) strictfp"))
            }
        }
    }
    pub(super) fn replaced(&self, off: u32) -> bool {
        self.replaced & (1 << ((off - 128) / 8)) != 0
    }
    // Arithmetic quiets signaling NaNs itself. Never replace the original
    // bits in pending_fp: a later stfd or lane move may still observe them.
    pub(super) fn arithmetic(&mut self, off: u32) -> String {
        if let Some(FpValue::Loaded { bits, .. }) = self.pending_fp.get(&off) {
            let call = format!("call double @extend(i32 {bits}) strictfp");
            return self.value(call);
        }
        self.read(off, "double")
    }
    pub(super) fn single_bits(&mut self, v: FpValue) -> String {
        match v {
            FpValue::Loaded { bits, .. } => bits,
            FpValue::Rounded { single, .. } => self.value(format!("bitcast float {single} to i32")),
            FpValue::Double(v) => self.value(format!("call i32 @cut(double {v}) strictfp")),
        }
    }
    pub(super) fn write_fp(&mut self, offset: u32, mut v: FpValue) {
        if !self.replaced(offset) {
            let double = self.materialize(v.clone());
            self.write_slot(offset, "double", &double);
            if let FpValue::Loaded { wide, .. } = &mut v {
                *wide = Some(double);
            }
        }
        self.pending_fp.insert(offset, v);
    }
    pub(super) fn read_fp(&mut self, offset: u32) -> FpValue {
        match self.pending_fp.get(&offset) {
            Some(v) => v.clone(),
            None => FpValue::Double(self.read(offset, "double")),
        }
    }
    fn vector(&mut self, t: &str, lanes: [&str; 2]) -> String {
        let low = self.value(format!(
            "insertelement <2 x {t}> poison, {t} {}, i32 0",
            lanes[0]
        ));
        self.value(format!(
            "insertelement <2 x {t}> {low}, {t} {}, i32 1",
            lanes[1]
        ))
    }
    fn lanes(&mut self, t: &str, v: &str) -> [String; 2] {
        [0, 1].map(|n| self.value(format!("extractelement <2 x {t}> {v}, i32 {n}")))
    }
    pub(super) fn read_lanes(&mut self, reg: u32) -> [FpValue; 2] {
        [128, 384].map(|off| self.read_fp(off + 8 * reg))
    }
    /// Two lanes as doubles. `helper` widens singles that only exist as bits.
    fn doubles(&mut self, lanes: [FpValue; 2], helper: &str) -> String {
        if let [
            FpValue::Loaded {
                bits: a,
                wide: None,
            },
            FpValue::Loaded {
                bits: b,
                wide: None,
            },
        ] = &lanes
        {
            let bits = self.vector("i32", [a, b]);
            return self.value(format!(
                "call <2 x double> @{helper}(<2 x i32> {bits}) strictfp"
            ));
        }
        let [a, b] = lanes.map(|v| self.materialize(v));
        self.vector("double", [&a, &b])
    }
    pub(super) fn read_pair(&mut self, reg: u32) -> String {
        let lanes = self.read_lanes(reg);
        self.doubles(lanes, "widen_pair")
    }
    /// For operands that only arithmetic reads, as in `arithmetic`.
    pub(super) fn arithmetic_pair(&mut self, reg: u32) -> String {
        let lanes = self.read_lanes(reg);
        self.doubles(lanes, "extend_pair")
    }
    /// One lane of a register in both lanes.
    pub(super) fn splat(&mut self, off: u32) -> String {
        let v = self.arithmetic(off);
        self.vector("double", [&v, &v])
    }
    pub(super) fn constrained_pair(&mut self, name: &str, args: &[&str]) -> String {
        let args: String = args.iter().map(|v| format!("<2 x double> {v}, ")).collect();
        self.value(format!("call <2 x double> @llvm.experimental.constrained.{name}.v2f64({args}metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp"))
    }
    pub(super) fn write_pair(&mut self, reg: u32, v: &str) {
        for (off, v) in [128, 384].into_iter().zip(self.lanes("double", v)) {
            self.write_fp(off + 8 * reg, FpValue::Double(v));
        }
    }
    fn narrow_pair(&mut self, v: &str) -> String {
        self.value(format!("call <2 x float> @llvm.experimental.constrained.fptrunc.v2f32.v2f64(<2 x double> {v}, metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp"))
    }
    pub(super) fn write_rounded_pair(&mut self, reg: u32, v: &str) {
        let f = self.narrow_pair(v);
        self.write_single_pair(reg, &f);
    }
    /// The singles that a paired instruction gives.
    pub(super) fn write_single_pair(&mut self, reg: u32, f: &str) {
        self.pairs = true;
        let wide = self.value(format!("call <2 x double> @llvm.experimental.constrained.fpext.v2f64.v2f32(<2 x float> {f}, metadata !\"fpexcept.ignore\") strictfp"));
        let singles = self.lanes("float", f);
        let wides = self.lanes("double", &wide);
        for (off, (wide, single)) in [128, 384].into_iter().zip(wides.into_iter().zip(singles)) {
            self.write_fp(off + 8 * reg, FpValue::Rounded { wide, single });
        }
    }
    pub(super) fn psq_load(&mut self, reg: u32, ea: &str, word: u32) {
        let bits = self.value(format!(
            "call <2 x i32> @psq_load(ptr %c, ptr %mem, i32 {ea}, i32 {word}) strictfp"
        ));
        let [low, high] = [128 + 8 * reg, 384 + 8 * reg];
        if word & 0x8000 != 0 {
            let bits = self.value(format!("extractelement <2 x i32> {bits}, i32 0"));
            self.write_fp(low, FpValue::Loaded { bits, wide: None });
            let one = || "1.0".to_string();
            self.write_fp(
                high,
                FpValue::Rounded {
                    wide: one(),
                    single: one(),
                },
            );
            return;
        }
        let singles = self.lanes("i32", &bits);
        let wide = if self.replaced(low) && self.replaced(high) {
            [None, None]
        } else {
            let v = self.value(format!(
                "call <2 x double> @widen_pair(<2 x i32> {bits}) strictfp"
            ));
            self.lanes("double", &v).map(Some)
        };
        for (off, (bits, wide)) in [low, high].into_iter().zip(singles.into_iter().zip(wide)) {
            self.write_fp(off, FpValue::Loaded { bits, wide });
        }
    }
    pub(super) fn psq_store(&mut self, addr: Address, ea: &str, word: u32, update: bool) {
        let reg = Insn(word).d();
        let mut slow = match addr {
            Address::StackR1(_) | Address::RegDisp(..) if !update => {
                self.store_guard(addr, ea, None)
            }
            // Also when only the second single reaches the gather pipe.
            _ => self.value(format!("icmp uge i32 {ea}, {}", 0xfc2a0000u32 - 7)),
        };
        let stack = matches!(addr, Address::StackR1(_));
        let (name, t, v, bits) = if word & 0x8000 != 0 {
            let v = self.read_fp(128 + 8 * reg);
            let double = self.materialize(v.clone());
            let out = if let FpValue::Double(v) = v {
                self.value(format!("call i32 @psq_single(double {v}) strictfp"))
            } else {
                let bits = self.single_bits(v);
                self.value(format!("call i32 @psq_flush(i32 {bits})"))
            };
            ("one", ["double", "i32"], double, out)
        } else {
            let lanes = self.read_lanes(reg);
            let v = self.doubles(lanes.clone(), "widen_pair");
            let bits = if let [
                FpValue::Rounded { single: a, .. },
                FpValue::Rounded { single: b, .. },
            ] = &lanes
            {
                let f = self.vector("float", [a, b]);
                self.value(format!("bitcast <2 x float> {f} to <2 x i32>"))
            } else if lanes.iter().any(|v| matches!(v, FpValue::Double(_))) {
                let f = self.narrow_pair(&v);
                let loss = self.value(format!(
                    "call i1 @inexact_pair(<2 x double> {v}, <2 x float> {f}) strictfp"
                ));
                slow = self.value(format!("or i1 {slow}, {loss}"));
                self.value(format!("bitcast <2 x float> {f} to <2 x i32>"))
            } else {
                let [a, b] = lanes.map(|v| self.single_bits(v));
                self.vector("i32", [&a, &b])
            };
            ("pair", ["<2 x double>", "<2 x i32>"], v, bits)
        };
        writeln!(
            self.code,
            "  call void @psq_store_{name}(ptr %c, ptr %mem, i32 {ea}, {} {v}, {} {bits}, i32 {word}, i1 {slow}, i1 {stack}, i1 {}) strictfp",
            t[0], t[1], self.cold_stores
        )
        .unwrap();
    }
    pub(super) fn round(&mut self, v: &str) -> String {
        let f=self.value(format!("call float @llvm.experimental.constrained.fptrunc.f32.f64(double {v}, metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp"));
        self.single(f)
    }
    /// The double of a single that an instruction gives.
    pub(super) fn single(&mut self, f: String) -> String {
        let wide=self.value(format!("call double @llvm.experimental.constrained.fpext.f64.f32(float {f}, metadata !\"fpexcept.ignore\") strictfp"));
        self.rounded = Some((wide.clone(), f));
        wide
    }
    pub(super) fn float(&mut self, op: Op) {
        match op {
            Op::Float {
                kind,
                dst,
                left,
                right,
                single,
                paired: false,
            } => {
                let l = self.arithmetic(128 + 8 * left);
                let r = self.arithmetic(128 + 8 * right);
                let v=self.value(format!("call double @llvm.experimental.constrained.f{}.f64(double {l}, double {r}, metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp",mnemonic(kind)));
                let v = if single { self.round(&v) } else { v };
                self.write(128 + 8 * dst, "double", &v);
                if single {
                    self.write(384 + 8 * dst, "double", &v);
                }
            }
            Op::Float {
                kind,
                dst,
                left,
                right,
                ..
            } => {
                let l = self.arithmetic_pair(left);
                let r = self.arithmetic_pair(right);
                let v = self.constrained_pair(&format!("f{}", mnemonic(kind)), &[&l, &r]);
                self.write_rounded_pair(dst, &v);
            }
            Op::Select {
                dst,
                test,
                yes,
                no,
                paired: false,
            } => {
                let test = self.arithmetic(128 + 8 * test);
                let yes = self.read(128 + 8 * yes, "double");
                let no = self.read(128 + 8 * no, "double");
                let ge = self.value(format!("fcmp oge double {test}, 0.0"));
                let v = self.value(format!("select i1 {ge}, double {yes}, double {no}"));
                self.write(128 + 8 * dst, "double", &v);
            }
            Op::Select {
                dst, test, yes, no, ..
            } => {
                let test = self.arithmetic_pair(test);
                let yes = self.read_pair(yes);
                let no = self.read_pair(no);
                let ge = self.value(format!("fcmp oge <2 x double> {test}, zeroinitializer"));
                let v = self.value(format!(
                    "select <2 x i1> {ge}, <2 x double> {yes}, <2 x double> {no}"
                ));
                self.write_pair(dst, &v);
            }
            Op::PairSum {
                dst,
                left,
                right,
                copy,
                sum_lane,
            } => {
                // Both input lanes can alias the destination.
                let a = self.arithmetic(128 + 8 * left);
                let b = self.arithmetic(384 + 8 * right);
                let other = 128 + 256 * (1 - sum_lane);
                let c = self.read(other + 8 * copy, "double");
                let sum = self.value(format!(r#"call double @llvm.experimental.constrained.fadd.f64(double {a}, double {b}, metadata !"round.dynamic", metadata !"fpexcept.ignore") strictfp"#));
                let v = self.vector(
                    "double",
                    if sum_lane == 0 {
                        [&sum, &c]
                    } else {
                        [&c, &sum]
                    },
                );
                self.write_rounded_pair(dst, &v);
            }
            Op::Round(d, s) | Op::Convert(d, s, _) => {
                let v = self.read(128 + 8 * s, "double");
                let v = if let Op::Convert(_, _, z) = op {
                    self.value(format!(
                        "call double @ir_convert(double {v}, i32 {}) strictfp",
                        u8::from(z)
                    ))
                } else {
                    let v = self.round(&v);
                    self.write(384 + 8 * d, "double", &v);
                    v
                };
                self.write(128 + 8 * d, "double", &v);
            }
            _ => unreachable!("not a floating-point operation: {op:?}"),
        }
    }
}

// Which FP lanes will be replaced before any control transfer or helper
// observing the full context? A local read still gets the SSA value.
pub(super) fn replaced_lanes(program: &Program<'_>, f: &Function) -> BTreeMap<u32, u64> {
    let mut later = 0;
    let mut out = BTreeMap::new();
    for &pc in f.body.iter().rev() {
        let (i, _) = split_fp_record(Insn(program.word(pc).unwrap()));
        let op = Op::decode(i.0, pc);
        let writes = match op {
            Op::Return | Op::Branch(_) | Op::Bdnz(_) | Op::Syscall => {
                later = 0;
                0
            }
            // It stops the program with the context as it is.
            Op::Unknown if !supports(i.0) => {
                later = 0;
                0
            }
            Op::Unknown => match i.op() {
                // Traps, and transfers of several registers through the context.
                3 | 46 | 47 => {
                    later = 0;
                    0
                }
                31 if matches!(i.xo(), 4 | 597 | 725) => {
                    later = 0;
                    0
                }
                // ps_cmp, dcbz_l and the indexed quantized stores write no FP register.
                4 if matches!(i.xo(), 0 | 32 | 64 | 96 | 1014) || matches!(i.xo() & 63, 7 | 39) => {
                    0
                }
                4 | 56 | 57 | 59 => (1u64 << i.d()) | (1u64 << (i.d() + 32)),
                63 if !matches!(i.xo(), 0 | 32 | 64) => 1u64 << i.d(),
                _ => 0,
            },
            _ => op.fp_writes(),
        };
        if later & writes != 0 {
            out.insert(pc, later & writes);
        }
        later |= writes;
        if pc == f.entry || f.labels.contains(&pc) {
            later = 0;
        }
    }
    out
}
