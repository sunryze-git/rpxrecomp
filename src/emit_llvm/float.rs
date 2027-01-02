//! Lowers floating-point and paired-single instructions.
use super::context::{Boundary, FP_ARGUMENTS, FP_RESULTS, Narrow};
use super::integer::mnemonic;
use super::{Builder, split_fp_record, supports};
use crate::analysis::{Function, Program};
use crate::ir::{Address, Op};
use crate::ppc::{self, Flow, Insn};
use std::collections::BTreeMap;
use std::fmt::Write;

#[derive(Clone)]
pub(super) enum FpValue {
    Double(String),
    /// A float. Narrowing its double again could flush a denormal after a change to NI, and a loaded one can be
    /// a signaling NaN, which only its bits keep.
    Single {
        value: String,
        loaded: bool,
        /// Its double, once something needed that.
        wide: Option<String>,
    },
}

/// A lane that holds a single already.
pub(super) struct Single {
    pub(super) value: String,
    /// Only a loaded one can be a denormal that ARM64 flushes.
    loaded: bool,
}

/// An operand of single-precision arithmetic, as one float or a pair.
pub(super) struct Operand {
    value: String,
    /// Whether the arithmetic has to take the double instead, unless that is known not to be.
    special: Option<String>,
    /// The double, if that is not just the float extended.
    double: Option<String>,
}

/// The FP lanes that hold singles, a bit for each as in `Op::fp_writes`.
#[derive(Clone, Copy, Default, PartialEq, Eq)]
pub(super) struct Singles {
    single: u64,
    /// Those that may be signaling NaNs or, with FPSCR[NI] set, denormals.
    loaded: u64,
    /// The registers whose lanes hold the same single, by the bit of their first lane.
    equal: u64,
    /// Others whose single is in a local, with whether it stands for the double. See `carry`.
    carried: u64,
    /// Results of double precision. Most other doubles turn out to be singles, such as the arguments of a function.
    double: u64,
}

impl Singles {
    fn set(&mut self, off: u32, loaded: bool) {
        self.forget(off);
        self.single |= lane(off);
        if loaded {
            self.loaded |= lane(off);
        }
    }
    fn set_pair(&mut self, reg: u32, loaded: bool) {
        for off in both(reg) {
            self.set(off, loaded);
        }
    }
    /// The same single in both lanes.
    fn set_equal(&mut self, reg: u32, loaded: bool) {
        self.set_pair(reg, loaded);
        self.equal |= 1 << reg;
    }
    fn forget(&mut self, off: u32) {
        self.single &= !lane(off);
        self.loaded &= !lane(off);
        self.equal &= !(1 << ((off - 128) / 8 % 32));
        self.double &= !lane(off);
        self.carried &= !lane(off);
    }
    /// Any single may be a denormal for a new FPSCR[NI], which flushes it on ARM64.
    fn mode_changes(&mut self) {
        self.loaded = self.single;
        self.carried = 0;
    }
    /// The lanes to carry past a call, of those that code after it wants. A call may return singles.
    pub(super) fn past_call(self, wanted: u64) -> u64 {
        wanted & (self.narrow() | lanes(FP_RESULTS))
    }
    /// The lanes whose single is at hand.
    pub(super) fn narrow(self) -> u64 {
        self.single | self.carried
    }
    pub(super) fn carried(self) -> u64 {
        self.carried
    }
    fn carrying(carried: u64) -> Self {
        Self {
            carried,
            ..Self::default()
        }
    }
    fn set_double(&mut self, off: u32) {
        self.forget(off);
        self.double |= lane(off);
    }
    pub(super) fn lanes(self) -> u64 {
        self.single
    }
    pub(super) fn holds(self, off: u32) -> bool {
        self.single & lane(off) != 0
    }
    fn rounded(self, off: u32) -> bool {
        self.single & !self.loaded & lane(off) != 0
    }
    /// What holds whichever of the two came before.
    fn meet(self, other: Self) -> Self {
        let single = self.single & other.single;
        Self {
            single,
            loaded: (self.loaded | other.loaded) & single,
            equal: self.equal & other.equal,
            carried: self.narrow() & other.narrow() & !single,
            double: self.double & other.double,
        }
    }
    fn copy(&mut self, to: u32, from: Self, source: u32) {
        if from.holds(source) {
            self.set(to, !from.rounded(source));
        } else if from.double & lane(source) != 0 {
            self.set_double(to);
        } else {
            self.forget(to);
        }
    }
    /// After an instruction that does not branch, from what was known before it.
    pub(super) fn learn_doubles(&mut self, before: Self, i: Insn, op: Op) {
        let mut after = before;
        after.step(i, op);
        self.double = after.double & !self.single;
    }
    /// What an instruction that does not branch leaves. It may claim less than lowering knows, but never more.
    fn step(&mut self, i: Insn, op: Op) {
        let old = *self;
        let [d, a, b] = [i.d(), i.a(), i.b()].map(both);
        match op {
            Op::Memory {
                float: true,
                store: false,
                width: 32,
                reg,
                ..
            } => self.set_equal(reg, true),
            Op::Float {
                single: true,
                dst,
                paired: false,
                ..
            }
            | Op::Round(dst, _) => self.set_equal(dst, false),
            Op::Float {
                single: true, dst, ..
            }
            | Op::PairSum { dst, .. } => self.set_pair(dst, false),
            Op::Select {
                yes, no, paired, ..
            } => {
                let lanes = d.into_iter().zip(both(yes)).zip(both(no));
                for ((d, yes), no) in lanes.take(1 + usize::from(paired)) {
                    let mut other = *self;
                    other.copy(d, old, no);
                    self.copy(d, old, yes);
                    *self = self.meet(other);
                }
            }
            Op::Fpscr { .. } => self.mode_changes(),
            Op::Syscall => *self = Self::default(),
            // It stops the program.
            Op::Unknown if !supports(i.0) => *self = Self::default(),
            Op::Unknown => match (i.op(), i.xo()) {
                (4, 40 | 72 | 136 | 264) => {
                    for lane in 0..2 {
                        self.copy(d[lane], old, b[lane]);
                    }
                }
                (4, x @ (528 | 560 | 592 | 624)) => {
                    self.copy(d[0], old, a[usize::from(x & 64 != 0)]);
                    self.copy(d[1], old, b[usize::from(x & 32 != 0)]);
                }
                (56 | 57, _) => self.set_pair(i.d(), true),
                (4, x) if matches!(x & 63, 6 | 38) => self.set_pair(i.d(), true),
                (63, 40 | 72 | 136 | 264) => self.copy(d[0], old, b[0]),
                // mcrfs
                (63, 64) => self.mode_changes(),
                (4, _) if fp_writes(i, op) != 0 => self.set_pair(i.d(), false),
                (59, _) => self.set_equal(i.d(), false),
                (63, _) if fp_writes(i, op) != 0 => self.set_double(d[0]),
                _ => {}
            },
            _ => {
                for off in offsets(op.fp_writes()) {
                    self.set_double(off);
                }
            }
        }
    }
}

impl FpValue {
    fn single(value: String, loaded: bool) -> Self {
        FpValue::Single {
            value,
            loaded,
            wide: None,
        }
    }
    /// Keeps the double of a single, for a later use of it.
    fn widened(&mut self, double: String) {
        if let FpValue::Single { wide, .. } = self {
            *wide = Some(double);
        }
    }
}

impl Builder {
    fn materialize(&mut self, v: FpValue) -> String {
        match v {
            FpValue::Double(v) | FpValue::Single { wide: Some(v), .. } => v,
            FpValue::Single {
                value,
                loaded: true,
                ..
            } if self.cold => self.cold_widen("", &value),
            FpValue::Single { value, loaded, .. } => self.value(widen(&value, loaded)),
        }
    }
    /// The doubles of any singles, in code that rarely runs and so should be short.
    fn cold_widen(&mut self, pair: &str, v: &str) -> String {
        self.value(format!(
            "call preserve_allcc {} @cold_widen{pair}({} {v}) strictfp",
            wide(pair),
            float(pair)
        ))
    }
    fn replaced(&self, off: u32) -> bool {
        self.replaced & (1 << ((off - 128) / 8)) != 0
    }
    // Arithmetic quiets signaling NaNs itself. Never replace the original
    // bits in pending_fp: a later stfd or lane move may still observe them.
    pub(super) fn arithmetic(&mut self, off: u32) -> String {
        if let FpValue::Single {
            value,
            loaded: true,
            ..
        } = self.read_fp(off)
        {
            return self.value(format!("call double @extend(float {value}) strictfp"));
        }
        self.read(off, "double")
    }
    pub(super) fn single_bits(&mut self, v: FpValue) -> String {
        match v {
            FpValue::Single { value, .. } => self.value(format!("bitcast float {value} to i32")),
            FpValue::Double(v) => self.value(format!("call i32 @cut(double {v}) strictfp")),
        }
    }
    /// A single stays one until `flush` needs its double in the slot.
    pub(super) fn write_fp(&mut self, offset: u32, v: FpValue) {
        self.narrowed.retain(|lanes, _| !lanes.contains(&offset));
        match &v {
            FpValue::Double(double) => {
                if !self.replaced(offset) {
                    self.write_slot(offset, "double", double);
                }
                self.keep_apart(offset);
                self.singles.forget(offset);
                self.stale &= !lane(offset);
            }
            FpValue::Single { value, loaded, .. } => {
                self.keep_apart(offset);
                self.write_float(offset, value);
                self.singles.set(offset, *loaded);
            }
        }
        self.pending_fp.insert(offset, v);
    }
    fn write_float(&mut self, offset: u32, value: &str) {
        writeln!(self.code, "  store float {value}, ptr %s{offset}").unwrap();
        self.float_slots |= lane(offset);
        self.written(offset);
        self.stale |= lane(offset);
    }
    /// Gives the second lane of this lane's register a value of its own, before only one of the two changes.
    fn keep_apart(&mut self, offset: u32) {
        let reg = (offset - 128) / 8 % 32;
        let [low, high] = both(reg);
        if self.singles.equal & 1 << reg == 0 {
            return;
        }
        let v = self.read_fp(low);
        if offset == low
            && let FpValue::Single { value, .. } = &v
        {
            self.write_float(high, value);
            self.pending_fp.insert(high, v);
        }
        self.singles.equal &= !(1 << reg);
    }
    /// Both lanes of a register, as single-precision instructions and lfs write them.
    pub(super) fn write_both(&mut self, reg: u32, value: String, loaded: bool) {
        let [low, high] = both(reg);
        self.narrowed
            .retain(|lanes, _| !lanes.contains(&low) && !lanes.contains(&high));
        self.write_float(low, &value);
        // `read_fp` takes the first lane for both.
        self.written(high);
        self.stale |= lane(high);
        self.singles.set_equal(reg, loaded);
        self.pending_fp.remove(&high);
        self.pending_fp.insert(low, FpValue::single(value, loaded));
    }
    /// Brings the slots of these lanes up to date with their singles.
    pub(super) fn flush(&mut self, lanes: u64) {
        let lanes = lanes & self.stale;
        for reg in 0..32 {
            let offsets = both(reg);
            let doubles = if offsets.iter().all(|&off| lanes & lane(off) != 0)
                && self.singles.equal & 1 << reg == 0
            {
                let pair = self.read_pair(reg);
                self.lanes("double", &pair).map(Some)
            } else {
                offsets.map(|off| (lanes & lane(off) != 0).then(|| self.read(off, "double")))
            };
            for (off, double) in offsets.into_iter().zip(doubles) {
                if let Some(double) = double {
                    self.write_slot(off, "double", &double);
                }
            }
        }
        self.stale &= !lanes;
    }
    /// Before a branch to `label`, which expects the doubles of what it does not know to be singles.
    pub(super) fn flush_for(&mut self, label: u32) {
        let expected = self.entry_singles.get(&label).copied().unwrap_or_default();
        let live = self.live_lanes(label);
        let known = self.singles.meet(expected);
        assert!(
            Singles {
                double: expected.double,
                ..known
            } == expected,
            "{label:08X} expects singles that are none"
        );
        for off in offsets(live & expected.carried & self.singles.single) {
            if let Some(v) = self.known(off) {
                self.store_narrow(off, &v);
            }
        }
        self.flush(live & !expected.single);
        let split = self.singles.equal & !expected.equal;
        for reg in (0..32).filter(|reg| split & 1 << reg != 0) {
            let [low, high] = both(reg);
            if live & expected.single & lane(high) != 0
                && let FpValue::Single { value, .. } = self.read_fp(low)
            {
                self.write_float(high, &value);
            }
        }
    }
    /// Keeps a double's single in a local, as `store_narrow` does.
    pub(super) fn carry(&mut self, off: u32) {
        let double = self.read(off, "double");
        let v = narrow(|expr| self.value(expr), &double);
        self.store_narrow(off, &v);
        self.singles.carried |= lane(off);
    }
    fn store_narrow(&mut self, off: u32, v: &Narrow) {
        self.carried_slots |= lane(off);
        v.store(off, &mut self.code);
    }
    /// The single of a lane, if something here knows it.
    fn known(&mut self, off: u32) -> Option<Narrow> {
        if let Some([single]) = self.singles([off]) {
            let special = self.flushes([&single]);
            return Some(Narrow {
                value: single.value,
                special,
            });
        }
        (self.singles.carried & lane(off) != 0).then(|| Narrow {
            value: self.value(format!("load float, ptr %n{off}")),
            special: Some(self.value(format!("load i1, ptr %x{off}"))),
        })
    }
    /// A call that passes registers directly. These lanes stay carried, or become so.
    pub(super) fn call_direct(&mut self, target: u32, carried: u64) {
        let before: BTreeMap<_, _> = offsets(carried | lanes(FP_ARGUMENTS))
            .map(|off| (off, self.known(off)))
            .collect();
        let mut after = before.clone();
        after.retain(|&off, _| carried & lane(off) != 0);
        self.boundary_with(false, Boundary::Direct(target), before);
        self.boundary_with(true, Boundary::Direct(target), after);
        self.carried_slots |= carried;
        self.singles.carried = carried;
    }
    /// The results that are singles on this way out.
    pub(super) fn single_results(&mut self) -> BTreeMap<u32, Option<Narrow>> {
        let singles = FP_RESULTS
            .into_iter()
            .filter(|&off| self.singles.holds(off));
        let singles: Vec<u32> = singles.collect();
        singles
            .into_iter()
            .map(|off| (off, self.known(off)))
            .collect()
    }
    /// What the code at a label may still read or leave to others.
    pub(super) fn live_lanes(&self, label: u32) -> u64 {
        self.entry_live.get(&label).copied().unwrap_or(!0)
    }
    /// These lanes and those that hold their values: `read_fp` takes the first lane for both of an equal pair.
    pub(super) fn held_lanes(&self, lanes: u64) -> u64 {
        lanes | lanes >> 32 & self.singles.equal
    }
    /// After a call that may have changed the context: the singles are still singles.
    pub(super) fn reload_singles(&mut self, live: u64) {
        let lanes = self.singles.single & live & !(self.singles.equal << 32);
        for off in offsets(lanes) {
            let v = self.value(format!("load double, ptr %r{off}"));
            let v = self.value(format!(
                "call preserve_allcc float @cold_narrow(double {v}) strictfp"
            ));
            writeln!(self.code, "  store float {v}, ptr %s{off}").unwrap();
        }
    }
    /// A change of FPSCR[NI] can turn a result that is denormal into one that ARM64 flushes.
    pub(super) fn mode_changes(&mut self) {
        self.singles.mode_changes();
        for v in self.pending_fp.values_mut() {
            if let FpValue::Single { loaded, .. } = v {
                *loaded = true;
            }
        }
        self.narrowed.clear();
    }
    pub(super) fn write_single(&mut self, reg: u32, single: String) {
        self.write_both(reg, single, false);
    }
    /// The singles in these slots, if that is what they all hold.
    pub(super) fn singles<const N: usize>(&mut self, offsets: [u32; N]) -> Option<[Single; N]> {
        if !offsets.iter().all(|&off| self.singles.holds(off)) {
            return None;
        }
        Some(offsets.map(|off| match self.read_fp(off) {
            FpValue::Single { value, loaded, .. } => Single { value, loaded },
            FpValue::Double(v) => unreachable!("{v} is no single"),
        }))
    }
    /// Whether the host would take one of these operands for zero.
    pub(super) fn flushes<'a>(
        &mut self,
        operands: impl IntoIterator<Item = &'a Single>,
    ) -> Option<String> {
        let mut any: Option<String> = None;
        for v in operands.into_iter().filter(|v| v.loaded) {
            let flushes = self.value(format!("call i1 @flushes(float {})", v.value));
            any = Some(match any {
                Some(any) => self.value(format!("or i1 {any}, {flushes}")),
                None => flushes,
            });
        }
        any
    }
    /// These lanes for `single_op`, unless one holds a result of double precision, which is rarely a single.
    pub(super) fn operands<const N: usize>(&mut self, offsets: [u32; N]) -> Option<[Operand; N]> {
        if offsets
            .iter()
            .any(|&off| self.singles.double & lane(off) != 0)
        {
            return None;
        }
        Some(offsets.map(|off| match self.read_fp(off) {
            FpValue::Single { value, loaded, .. } => {
                let single = Single { value, loaded };
                let special = self.flushes([&single]);
                Operand {
                    value: single.value,
                    special,
                    double: None,
                }
            }
            FpValue::Double(double) => self.narrowed([off, 0], "", double),
        }))
    }
    /// As `operands`, each from two lanes.
    fn operand_pairs<const N: usize>(&mut self, pairs: [[u32; 2]; N]) -> Option<[Operand; N]> {
        if pairs
            .iter()
            .flatten()
            .any(|&off| self.singles.double & lane(off) != 0)
        {
            return None;
        }
        Some(pairs.map(|offsets| {
            if let Some(lanes) = self.singles(offsets) {
                let special = self.flushes(&lanes);
                let value = self.vector("float", [&lanes[0].value, &lanes[1].value]);
                return Operand {
                    value,
                    special,
                    double: None,
                };
            }
            let lanes = offsets.map(|off| self.read_fp(off));
            let double = self.doubles(lanes, "extend_pair");
            self.narrowed(offsets, "_pair", double)
        }))
    }
    /// A double that is likely a single.
    fn narrowed(&mut self, lanes: [u32; 2], pair: &str, double: String) -> Operand {
        let (value, special) = if let Some(known) = self.narrowed.get(&lanes) {
            known.clone()
        } else if (pair.is_empty() || lanes[0] == lanes[1])
            && let Some(Narrow { value, special }) = self.known(lanes[0])
        {
            let value = if pair.is_empty() {
                value
            } else {
                self.vector("float", [&value, &value])
            };
            (value, special.unwrap_or_else(|| "false".to_string()))
        } else {
            let value = if pair.is_empty() {
                self.round(&double)
            } else {
                self.narrow_pair(&double)
            };
            let special = self.value(format!(
                "call i1 @changed{pair}({} {double}, {} {value}) strictfp",
                wide(pair),
                float(pair)
            ));
            self.narrowed
                .insert(lanes, (value.clone(), special.clone()));
            (value, special)
        };
        Operand {
            value,
            special: Some(special),
            double: Some(double),
        }
    }
    /// `name` of these operands, with "_pair" after it for pairs.
    pub(super) fn single_op(&mut self, name: &str, operands: &[Operand]) -> String {
        let (_, pair) = name.split_at(name.find("_pair").unwrap_or(name.len()));
        let t = float(pair);
        let args: String = operands
            .iter()
            .map(|v| format!(", {t} {}", v.value))
            .collect();
        let fast = format!("call {t} @single_{name}(ptr %c{args}) strictfp");
        let special = operands
            .iter()
            .filter_map(|v| v.special.clone())
            .reduce(|any, v| self.value(format!("or i1 {any}, {v}")));
        let Some(special) = special else {
            return self.value(fast);
        };
        self.next += 1;
        let n = self.next;
        writeln!(
            self.code,
            "  br i1 {special}, label %slow{n}, label %fast{n}, !prof !0\nslow{n}:"
        )
        .unwrap();
        let slow = if operands.iter().all(|v| v.double.is_none()) {
            format!("call preserve_allcc {t} @cold_{name}_singles(ptr %c{args}) strictfp")
        } else {
            let wide = wide(pair);
            let args: String = operands
                .iter()
                .map(|v| {
                    let double = v.double.clone().unwrap_or_else(|| {
                        let single = &v.value;
                        self.value(format!(
                            "call {wide} @extend_rare{pair}({t} {single}) strictfp"
                        ))
                    });
                    format!(", {wide} {double}")
                })
                .collect();
            format!("call preserve_allcc {t} @cold_{name}(ptr %c{args}) strictfp")
        };
        let slow = self.value(slow);
        writeln!(self.code, "  br label %done{n}\nfast{n}:").unwrap();
        let fast = self.value(fast);
        writeln!(self.code, "  br label %done{n}\ndone{n}:").unwrap();
        self.value(format!(
            "phi {t} [ {slow}, %slow{n} ], [ {fast}, %fast{n} ]"
        ))
    }
    pub(super) fn negated(&mut self, pair: &str, v: Operand) -> Operand {
        Operand {
            value: self.value(format!("fneg {} {}", float(pair), v.value)),
            special: v.special,
            double: v
                .double
                .map(|double| self.value(format!("fneg {} {double}", wide(pair)))),
        }
    }
    /// The result of a pair of operations on singles.
    pub(super) fn write_single_pair(&mut self, reg: u32, v: &str) {
        self.pairs = true;
        let singles = self.lanes("float", v);
        for (off, single) in both(reg).into_iter().zip(singles) {
            self.write_fp(off, FpValue::single(single, false));
        }
    }
    /// The lane that `pending_fp` and the float slots have this one's value under.
    fn kept(&self, offset: u32) -> u32 {
        let reg = (offset - 128) / 8 % 32;
        if self.singles.equal & 1 << reg != 0 {
            both(reg)[0]
        } else {
            offset
        }
    }
    pub(super) fn read_fp(&mut self, offset: u32) -> FpValue {
        let offset = self.kept(offset);
        if let Some(v) = self.pending_fp.get(&offset) {
            return v.clone();
        }
        if !self.singles.holds(offset) {
            return FpValue::Double(self.read(offset, "double"));
        }
        let value = self.value(format!("load float, ptr %s{offset}"));
        let v = FpValue::single(value, !self.singles.rounded(offset));
        self.pending_fp.insert(offset, v.clone());
        v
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
    /// A lane's double, which later reads in this block get too.
    pub(super) fn read_double(&mut self, offset: u32) -> String {
        let v = self.read_fp(offset);
        let double = self.materialize(v);
        self.pending_fp
            .entry(self.kept(offset))
            .and_modify(|v| v.widened(double.clone()));
        double
    }
    pub(super) fn read_lanes(&mut self, reg: u32) -> [FpValue; 2] {
        [128, 384].map(|off| self.read_fp(off + 8 * reg))
    }
    /// Two lanes as doubles. `helper` widens loaded singles.
    fn doubles(&mut self, lanes: [FpValue; 2], helper: &str) -> String {
        if let [
            FpValue::Single {
                value: a,
                loaded: a_loaded,
                wide: None,
            },
            FpValue::Single {
                value: b,
                loaded: b_loaded,
                wide: None,
            },
        ] = &lanes
        {
            let v = self.vector("float", [a, b]);
            let loaded = *a_loaded || *b_loaded;
            if loaded && self.cold {
                return self.cold_widen("_pair", &v);
            }
            return self.value(if loaded {
                format!("call <2 x double> @{helper}(<2 x float> {v}) strictfp")
            } else {
                format!("call <2 x double> @llvm.experimental.constrained.fpext.v2f64.v2f32(<2 x float> {v}, metadata !\"fpexcept.ignore\") strictfp")
            });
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
    /// fmr, fneg, fabs or fnabs by its extended opcode, and each lane of their paired forms. They keep a NaN's payload.
    pub(super) fn signed(&mut self, v: FpValue, xo: u32) -> FpValue {
        let (magnitude, negate) = signs(xo);
        let mut apply = |t: &str, suffix: &str, mut v: String| {
            if magnitude {
                v = self.value(format!("call {t} @llvm.fabs.{suffix}({t} {v})"));
            }
            if negate {
                v = self.value(format!("fneg {t} {v}"));
            }
            v
        };
        match v {
            _ if !magnitude && !negate => v,
            FpValue::Double(v) => FpValue::Double(apply("double", "f64", v)),
            FpValue::Single { value, loaded, .. } => {
                FpValue::single(apply("float", "f32", value), loaded)
            }
        }
    }
    /// One of two lanes, as a single if both are.
    fn select(&mut self, test: &str, lanes: [u32; 2]) -> FpValue {
        if let Some([yes, no]) = self.singles(lanes) {
            let (a, b) = (yes.value, no.value);
            let v = self.value(format!("select i1 {test}, float {a}, float {b}"));
            return FpValue::single(v, yes.loaded || no.loaded);
        }
        let [a, b] = lanes.map(|off| self.read(off, "double"));
        FpValue::Double(self.value(format!("select i1 {test}, double {a}, double {b}")))
    }
    /// Paired arithmetic in single precision, unless an operand is a result of double precision.
    pub(super) fn single_pair(&mut self, i: Insn) -> Option<()> {
        let kind = i.xo() & 31;
        let (a, b) = (both(i.a()), both(i.b()));
        let c = match kind {
            12..=15 => [both(i.c())[kind as usize & 1]; 2],
            _ => both(i.c()),
        };
        let v = match kind {
            18 => {
                let operands = self.operand_pairs([a, b])?;
                self.single_op("fdiv_pair", &operands)
            }
            12 | 13 => {
                let operands = self.operand_pairs([a, c])?;
                self.single_op("fmul_pair", &operands)
            }
            _ => {
                let [l, m, mut r] = self.operand_pairs([a, c, b])?;
                if matches!(kind, 28 | 30) {
                    r = self.negated("_pair", r);
                }
                let v = self.single_op("fma_pair", &[l, m, r]);
                if kind >= 30 {
                    self.value(format!("fneg <2 x float> {v}"))
                } else {
                    v
                }
            }
        };
        self.write_single_pair(i.d(), &v);
        Some(())
    }
    pub(super) fn psq_load(&mut self, reg: u32, ea: &str, word: u32) {
        let bits = self.value(format!(
            "call <2 x i32> @psq_load(ptr %c, ptr %mem, i32 {ea}, i32 {word}) strictfp"
        ));
        let v = self.value(format!("bitcast <2 x i32> {bits} to <2 x float>"));
        let [low, high] = self.lanes("float", &v);
        let second = if word & 0x8000 != 0 {
            FpValue::single("1.0".to_string(), false)
        } else {
            FpValue::single(high, true)
        };
        let [first_lane, second_lane] = both(reg);
        self.write_fp(first_lane, FpValue::single(low, true));
        self.write_fp(second_lane, second);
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
            let bits = if lanes.iter().any(|v| matches!(v, FpValue::Double(_))) {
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
        self.value(format!("call float @llvm.experimental.constrained.fptrunc.f32.f64(double {v}, metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp"))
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
                if single && let Some(operands) = self.operands([left, right].map(|n| 128 + 8 * n))
                {
                    let v = self.single_op(&format!("f{}", mnemonic(kind)), &operands);
                    return self.write_single(dst, v);
                }
                let l = self.arithmetic(128 + 8 * left);
                let r = self.arithmetic(128 + 8 * right);
                let v=self.value(format!("call double @llvm.experimental.constrained.f{}.f64(double {l}, double {r}, metadata !\"round.dynamic\", metadata !\"fpexcept.ignore\") strictfp",mnemonic(kind)));
                if single {
                    let v = self.round(&v);
                    self.write_single(dst, v);
                } else {
                    self.write(128 + 8 * dst, "double", &v);
                }
            }
            Op::Float {
                kind,
                dst,
                left,
                right,
                ..
            } => {
                if let Some(operands) = self.operand_pairs([both(left), both(right)]) {
                    let v = self.single_op(&format!("f{}_pair", mnemonic(kind)), &operands);
                    return self.write_single_pair(dst, &v);
                }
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
                let ge = self.value(format!("fcmp oge double {test}, 0.0"));
                let v = self.select(&ge, [yes, no].map(|n| 128 + 8 * n));
                self.write_fp(128 + 8 * dst, v);
            }
            Op::Select {
                dst, test, yes, no, ..
            } => {
                let test = self.arithmetic_pair(test);
                let ge = self.value(format!("fcmp oge <2 x double> {test}, zeroinitializer"));
                let sources = [0, 1].map(|lane| [yes, no].map(|n| both(n)[lane]));
                if sources.iter().flatten().any(|&off| self.singles.holds(off)) {
                    let tests = self.lanes("i1", &ge);
                    let lanes = [0, 1].map(|n| self.select(&tests[n], sources[n]));
                    for (off, v) in both(dst).into_iter().zip(lanes) {
                        self.write_fp(off, v);
                    }
                    return;
                }
                let yes = self.read_pair(yes);
                let no = self.read_pair(no);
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
                let other = 128 + 256 * (1 - sum_lane) + 8 * copy;
                if self.singles.rounded(other)
                    && let FpValue::Single { value: single, .. } = self.read_fp(other)
                    && let Some(operands) = self.operands([128 + 8 * left, 384 + 8 * right])
                {
                    let sum = self.single_op("fadd", &operands);
                    let lanes = if sum_lane == 0 {
                        [&sum, &single]
                    } else {
                        [&single, &sum]
                    };
                    let v = self.vector("float", lanes.map(String::as_str));
                    return self.write_single_pair(dst, &v);
                }
                let a = self.arithmetic(128 + 8 * left);
                let b = self.arithmetic(384 + 8 * right);
                let c = self.read(other, "double");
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
            // A result that is rounded already stays what it is.
            Op::Round(d, s)
                if self.singles.rounded(128 + 8 * s)
                    && let FpValue::Single { value, .. } = self.read_fp(128 + 8 * s) =>
            {
                self.write_single(d, value);
            }
            Op::Round(d, s) | Op::Convert(d, s, _) => {
                let v = self.read(128 + 8 * s, "double");
                if let Op::Convert(_, _, z) = op {
                    let v = self.value(format!(
                        "call double @ir_convert(double {v}, i32 {}) strictfp",
                        u8::from(z)
                    ));
                    self.write(128 + 8 * d, "double", &v);
                } else {
                    let v = self.round(&v);
                    self.write_single(d, v);
                }
            }
            _ => unreachable!("not a floating-point operation: {op:?}"),
        }
    }
}

fn float(pair: &str) -> &'static str {
    if pair.is_empty() {
        "float"
    } else {
        "<2 x float>"
    }
}
fn wide(pair: &str) -> &'static str {
    if pair.is_empty() {
        "double"
    } else {
        "<2 x double>"
    }
}

/// Whether fmr (72), fneg (40), fabs (264) or fnabs (136) takes the magnitude, and whether it then negates.
pub(super) fn signs(xo: u32) -> (bool, bool) {
    (matches!(xo, 136 | 264), matches!(xo, 40 | 136))
}
/// The bit of an FP slot.
fn lane(off: u32) -> u64 {
    1 << ((off - 128) / 8)
}
pub(super) fn lanes<const N: usize>(offsets: [u32; N]) -> u64 {
    offsets.into_iter().fold(0, |lanes, off| lanes | lane(off))
}
/// The FP slots with these bits.
pub(super) fn offsets(lanes: u64) -> impl Iterator<Item = u32> {
    (0..64)
        .filter(move |n| lanes & 1 << n != 0)
        .map(|n| 128 + 8 * n)
}

impl Narrow {
    /// Into the locals of its lane.
    pub(super) fn store(&self, off: u32, out: &mut String) {
        let special = self.special.as_deref().unwrap_or("false");
        let value = &self.value;
        writeln!(
            out,
            "  store float {value}, ptr %n{off}\n  store i1 {special}, ptr %x{off}"
        )
        .unwrap();
    }
}
/// `value` names what an expression gives.
pub(super) fn narrow(mut value: impl FnMut(String) -> String, double: &str) -> Narrow {
    let both = value(format!(
        "call {{float,i1}} @narrowed(double {double}) strictfp"
    ));
    Narrow {
        value: value(format!("extractvalue {{float,i1}} {both}, 0")),
        special: Some(value(format!("extractvalue {{float,i1}} {both}, 1"))),
    }
}
/// The double of a single.
pub(super) fn widen(value: &str, loaded: bool) -> String {
    if loaded {
        format!("call double @widen(float {value}) strictfp")
    } else {
        format!(
            "call double @llvm.experimental.constrained.fpext.f64.f32(float {value}, metadata !\"fpexcept.ignore\") strictfp"
        )
    }
}

/// Which lanes hold singles at each label, whichever way the function gets there.
pub(super) fn singles_at_labels(
    program: &Program<'_>,
    f: &Function,
    wanted: &BTreeMap<u32, u64>,
) -> BTreeMap<u32, Singles> {
    let arguments = Singles::carrying(wanted[&f.entry] & lanes(FP_ARGUMENTS));
    let mut at: BTreeMap<u32, Singles> = BTreeMap::from([(f.entry, arguments)]);
    loop {
        let before = at.clone();
        // None where no known way leads.
        let mut state: Option<Singles> = None;
        let mut next = None;
        for &pc in &f.body {
            let arrives = |at: &mut BTreeMap<u32, Singles>, to: u32, from: Singles| {
                at.entry(to)
                    .and_modify(|old| *old = old.meet(from))
                    .or_insert(from);
            };
            if pc == f.entry || f.labels.contains(&pc) {
                if let Some(from) = state.filter(|_| next == Some(pc)) {
                    arrives(&mut at, pc, from);
                }
                state = at.get(&pc).copied();
            }
            next = Some(pc + 4);
            let Some(mut now) = state else { continue };
            let (i, _) = split_fp_record(Insn(
                program.word(pc).expect("a body has only addresses of code"),
            ));
            let op = Op::decode(i.0, pc);
            match op {
                Op::Branch(Flow::Call(_) | Flow::CondCall(_) | Flow::IndirectCall) => {
                    now = Singles::carrying(now.past_call(wanted[&(pc + 4)]));
                }
                Op::Bdnz(_) | Op::Return | Op::Branch(_) => {
                    let flow = ppc::flow(i.0, pc);
                    match flow {
                        Flow::Jump(t) | Flow::CondJump(t) => arrives(&mut at, t, now),
                        Flow::IndirectJump => {
                            for &t in program.switches.get(&pc).into_iter().flatten() {
                                arrives(&mut at, t, now);
                            }
                        }
                        _ => {
                            if let Some(t) = program.lr_entry(f, pc) {
                                arrives(&mut at, t, now);
                            }
                        }
                    }
                    if matches!(flow, Flow::Jump(_) | Flow::IndirectJump | Flow::Return) {
                        state = None;
                        continue;
                    }
                }
                _ => now.step(i, op),
            }
            state = Some(now);
        }
        if at == before {
            return at;
        }
    }
}

/// Both lanes of a register.
pub(super) fn both(reg: u32) -> [u32; 2] {
    [128 + 8 * reg, 384 + 8 * reg]
}

/// The FP lanes that an instruction that does not branch surely writes.
fn fp_writes(i: Insn, op: Op) -> u64 {
    match op {
        Op::Unknown => match i.op() {
            // ps_cmp, dcbz_l and the indexed quantized stores write no FP register.
            4 if matches!(i.xo(), 0 | 32 | 64 | 96 | 1014) || matches!(i.xo() & 63, 7 | 39) => 0,
            4 | 56 | 57 | 59 => (1u64 << i.d()) | (1u64 << (i.d() + 32)),
            63 if !matches!(i.xo(), 0 | 32 | 64) => 1u64 << i.d(),
            _ => 0,
        },
        _ => op.fp_writes(),
    }
}

/// Whether an instruction that does not branch may show every register to other code.
fn shows_registers(i: Insn, op: Op) -> bool {
    match op {
        Op::Syscall => true,
        // Traps, transfers of several registers through the context, and what stops the program.
        Op::Unknown => {
            matches!(i.op(), 3 | 46 | 47)
                || i.op() == 31 && matches!(i.xo(), 4 | 597 | 725)
                || !supports(i.0)
        }
        _ => false,
    }
}

/// The FP lanes that an instruction may read, as far as its fields tell.
fn fp_reads(i: Insn, op: Op) -> u64 {
    let pair = |n: u32| 1u64 << n | 1u64 << (n + 32);
    match (i.op(), op) {
        (4 | 59 | 63, _) => {
            pair(i.a()) | pair(i.b()) | pair(i.c()) | pair(i.d()) & !fp_writes(i, op)
        }
        (
            _,
            Op::Memory {
                float: true,
                store: true,
                reg,
                ..
            },
        ) => pair(reg),
        // stfiwx and the quantized stores
        (31 | 60 | 61, Op::Unknown) => pair(i.d()),
        _ => 0,
    }
}

/// The lanes that the code at each label may read, or leave to other code, before it writes them.
pub(super) fn live_at_labels(program: &Program<'_>, f: &Function) -> BTreeMap<u32, u64> {
    lanes_at_labels(program, f, !0, |i, op, live| match op {
        Op::Bdnz(_) | Op::Branch(_) | Op::Return => !0,
        _ if shows_registers(i, op) => !0,
        _ => live & !fp_writes(i, op) | fp_reads(i, op),
    })
}

/// The lanes whose single scalar arithmetic may take before they change, at each label and after each call.
pub(super) fn wanted_lanes(program: &Program<'_>, f: &Function) -> BTreeMap<u32, u64> {
    lanes_at_labels(program, f, 0, |i, op, wanted| match op {
        Op::Return | Op::Branch(Flow::Return | Flow::IndirectJump) | Op::Fpscr { .. } => 0,
        Op::Bdnz(_) | Op::Branch(_) => wanted,
        _ => wanted & !fp_writes(i, op) | scalar_operands(i, op),
    })
}

fn scalar_operands(i: Insn, op: Op) -> u64 {
    let [a, b, c] = [i.a(), i.b(), i.c()].map(both);
    match op {
        Op::Float {
            single: true,
            paired: false,
            left,
            right,
            ..
        } => lanes([both(left)[0], both(right)[0]]),
        Op::PairSum { left, right, .. } => lanes([both(left)[0], both(right)[1]]),
        Op::Unknown => match (i.op(), i.xo() & 31) {
            (59, 18) => lanes([a[0], b[0]]),
            (59, 28..=31) => lanes([a[0], b[0], c[0]]),
            _ => 0,
        },
        _ => 0,
    }
}

/// Follows lanes from where they matter back to each label and call. `step` gives those before an instruction from
/// those after it, and `elsewhere` is what code outside the function makes of them.
fn lanes_at_labels(
    program: &Program<'_>,
    f: &Function,
    elsewhere: u64,
    step: impl Fn(Insn, Op, u64) -> u64,
) -> BTreeMap<u32, u64> {
    let mut at = BTreeMap::new();
    loop {
        let before: BTreeMap<u32, u64> = at.clone();
        let mut live = elsewhere;
        let mut next = None;
        for &pc in f.body.iter().rev() {
            if next != Some(pc + 4) {
                live = elsewhere;
            }
            next = Some(pc);
            let (i, _) = split_fp_record(Insn(
                program.word(pc).expect("a body has only addresses of code"),
            ));
            let op = Op::decode(i.0, pc);
            let target = |t: &u32| {
                if f.labels.contains(t) && f.body.contains(t) {
                    before.get(t).copied().unwrap_or_default()
                } else {
                    elsewhere
                }
            };
            live = match op {
                Op::Bdnz(_) | Op::Branch(_) | Op::Return => match ppc::flow(i.0, pc) {
                    Flow::Jump(t) => target(&t),
                    Flow::CondJump(t) => live | target(&t),
                    Flow::Call(_) | Flow::CondCall(_) | Flow::IndirectCall => {
                        at.insert(pc + 4, live);
                        step(i, op, live)
                    }
                    _ => step(i, op, live),
                },
                _ => step(i, op, live),
            };
            if pc == f.entry || f.labels.contains(&pc) {
                at.insert(pc, live);
            }
        }
        if at == before {
            return at;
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
            Op::Return | Op::Branch(_) | Op::Bdnz(_) => {
                later = 0;
                0
            }
            _ if shows_registers(i, op) => {
                later = 0;
                0
            }
            _ => fp_writes(i, op),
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
