//! PowerPC (Espresso) instruction decoding and translation to C statements.
//!
//! Statements name the registers r0-r31, f0-f31 and ps0-ps31 (the second paired-single slot),
//! cr0-cr7, ctr, and XER's ca and so. The emitter decides which of them are C locals.

use std::fmt::Write as _;

fn sext(value: u32, bits: u32) -> u32 {
    let shift = 32 - bits;
    (((value << shift) as i32) >> shift) as u32
}

#[derive(Clone, Copy)]
pub struct Insn(pub u32);

impl Insn {
    pub fn op(self) -> u32 {
        self.0 >> 26
    }
    pub(crate) fn d(self) -> u32 {
        (self.0 >> 21) & 31
    }
    pub(crate) fn a(self) -> u32 {
        (self.0 >> 16) & 31
    }
    pub(crate) fn b(self) -> u32 {
        (self.0 >> 11) & 31
    }
    pub(crate) fn c(self) -> u32 {
        (self.0 >> 6) & 31
    }
    pub(crate) fn xo(self) -> u32 {
        (self.0 >> 1) & 0x3FF
    }
    pub(crate) fn rc(self) -> bool {
        self.0 & 1 != 0
    }
    pub(crate) fn simm(self) -> u32 {
        sext(self.0 & 0xFFFF, 16)
    }
    pub(crate) fn uimm(self) -> u32 {
        self.0 & 0xFFFF
    }
    pub(crate) fn crf(self) -> u32 {
        (self.0 >> 23) & 7
    }
    pub(crate) fn spr(self) -> u32 {
        ((self.0 >> 16) & 31) | ((self.0 >> 6) & 0x3E0)
    }
    pub fn bo(self) -> u32 {
        self.d()
    }
    pub fn bi(self) -> u32 {
        self.a()
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Flow {
    Next,
    Jump(u32),
    CondJump(u32),
    Call(u32),
    CondCall(u32),
    Return,
    CondReturn,
    /// bctr
    IndirectJump,
    CondIndirectJump,
    /// bctrl, blrl and their conditional forms
    IndirectCall,
}

pub const BCTR: u32 = 0x4E80_0420;

pub fn flow(word: u32, addr: u32) -> Flow {
    let insn = Insn(word);
    let always = insn.bo() & 0x14 == 0x14;
    let link = word & 1 != 0;
    let base = if word & 2 != 0 { 0 } else { addr };
    match insn.op() {
        18 => {
            let target = base.wrapping_add(sext(word & 0x03FF_FFFC, 26));
            if link {
                Flow::Call(target)
            } else {
                Flow::Jump(target)
            }
        }
        16 => {
            let target = base.wrapping_add(sext(word & 0xFFFC, 16));
            match (always, link) {
                (true, true) => Flow::Call(target),
                (true, false) => Flow::Jump(target),
                (false, true) => Flow::CondCall(target),
                (false, false) => Flow::CondJump(target),
            }
        }
        19 if insn.xo() == 16 || insn.xo() == 528 => match (link, insn.xo() == 16, always) {
            (true, _, _) => Flow::IndirectCall,
            (false, true, true) => Flow::Return,
            (false, true, false) => Flow::CondReturn,
            (false, false, true) => Flow::IndirectJump,
            (false, false, false) => Flow::CondIndirectJump,
        },
        _ => Flow::Next,
    }
}

/// C expression for a conditional branch's condition, or None when it always branches.
pub fn branch_condition(insn: Insn) -> Option<String> {
    // Only the conditional forms carry BO and BI. In `b` and `bl` those bits are displacement.
    if insn.op() == 18 {
        return None;
    }
    let bo = insn.bo();
    let mut terms = Vec::new();
    if bo & 4 == 0 {
        let test = if bo & 2 != 0 { "==" } else { "!=" };
        terms.push(format!("--ctr {test} 0"));
    }
    if bo & 0x10 == 0 {
        let field = insn.bi() >> 2;
        let mask = 8 >> (insn.bi() & 3);
        let negate = if bo & 8 != 0 { "" } else { "!" };
        terms.push(format!("{negate}(cr{field} & {mask})"));
    }
    if terms.is_empty() {
        None
    } else {
        Some(terms.join(" && "))
    }
}

/// A load-reserve followed by a comparison with zero and a branch while the word is busy.
pub fn polls_reserved_word(code: &[u32]) -> bool {
    let [setup @ .., load, compare, branch] = code else {
        return false;
    };
    let (load, compare, branch) = (Insn(*load), Insn(*compare), Insn(*branch));
    // Some loops form a constant address with li/lis and an optional addi before lwarx.
    let fixed_address = if setup.is_empty() {
        load.d() != load.b() && (load.a() == 0 || load.a() != load.d())
    } else {
        load.a() == 0
            && setup.iter().enumerate().all(|(index, &word)| {
                let insn = Insn(word);
                insn.d() == load.b()
                    && insn.a() == if index == 0 { 0 } else { load.b() }
                    && matches!((index, insn.op()), (0, 14 | 15) | (1, 14))
            })
    };
    load.op() == 31
        && load.xo() == 20
        && fixed_address
        && matches!(compare.op(), 10 | 11)
        && compare.a() == load.d()
        && compare.uimm() == 0
        && branch.op() == 16
        && !branch.rc()
        && branch.bo() & 0x1C == 4
        && branch.bi() == 4 * compare.crf() + 2
}

/// The register `mflr rD` copies LR into.
pub fn mflr(word: u32) -> Option<u32> {
    (word & 0xFC1F_FFFF == 0x7C08_02A6).then_some(Insn(word).d())
}

/// The register `mtlr rS` copies into LR.
pub fn mtlr(word: u32) -> Option<u32> {
    (word & 0xFC1F_FFFF == 0x7C08_03A6).then_some(Insn(word).d())
}

/// The register `stw rS, d(r3)` stores into the buffer r3 points to.
pub fn stores_to_r3(word: u32) -> Option<u32> {
    let insn = Insn(word);
    (insn.op() == 36 && insn.a() == 3).then_some(insn.d())
}

/// `lwz r1, d(rA)` with a base other than r1: the stack pointer comes from memory, as in longjmp.
/// Epilogues take it from the stack itself.
pub fn loads_stack_pointer(word: u32) -> bool {
    let insn = Insn(word);
    insn.op() == 32 && insn.d() == 1 && insn.a() > 1
}

/// The general-purpose registers an instruction can write, as a mask with bit n for rn. An
/// unknown opcode writes all of them, but an unknown form of opcode 31 only rD and of opcode 4 none.
pub fn gpr_writes(word: u32) -> u32 {
    let insn = Insn(word);
    let (d, a) = (1 << insn.d(), 1 << insn.a());
    match insn.op() {
        3 | 10 | 11 | 16 | 18 | 19 => 0,
        7 | 8 | 12..=15 | 32 | 34 | 40 | 42 => d,
        // Loads with update also write their base.
        33 | 35 | 41 | 43 => d | a,
        20 | 21 | 23..=29 => a,
        // Stores and floating-point accesses with update write only their base.
        37 | 39 | 45 | 49 | 51 | 53 | 55 | 57 | 61 => a,
        36 | 38 | 44 | 47 | 48 | 50 | 52 | 54 | 56 | 59 | 60 | 63 => 0,
        46 => u32::MAX << insn.d(),
        4 if matches!(insn.xo() & 63, 38 | 39) => a,
        4 => 0,
        31 => match insn.xo() {
            0 | 4 | 32 | 54 | 86 | 144 | 146 | 150 | 151 | 210 | 215 | 242 | 246 | 278 | 306
            | 407 | 438 | 467 | 470 | 512 | 535 | 566 | 598 | 599 | 661 | 662 | 663 | 725 | 727
            | 854 | 918 | 982 | 983 | 1014 => 0,
            24 | 26 | 28 | 60 | 124 | 183 | 247 | 284 | 316 | 412 | 439 | 444 | 476 | 536 | 567
            | 631 | 695 | 759 | 792 | 824 | 922 | 954 => a,
            55 | 119 | 311 | 375 => d | a,
            533 => u32::MAX,
            597 => {
                let bytes = if insn.b() == 0 { 32 } else { insn.b() };
                (0..bytes.div_ceil(4)).fold(0, |mask, i| mask | 1 << ((insn.d() + i) & 31))
            }
            _ => d,
        },
        _ => u32::MAX,
    }
}

pub(crate) fn mask(mb: u32, me: u32) -> u32 {
    let head = 0xFFFF_FFFFu32 >> mb;
    let tail = 0xFFFF_FFFFu32 << (31 - me);
    if mb <= me { head & tail } else { head | tail }
}

fn r(n: u32) -> String {
    format!("r{n}")
}

fn f(n: u32) -> String {
    format!("f{n}")
}

fn p(n: u32) -> String {
    format!("ps{n}")
}

/// Start of the per-core area, which the kernel maps separately on each core and coreinit reaches
/// with absolute addresses (`lwz r3,-0x20(0)` is the core's current thread).
const CORE_AREA: u32 = 0xFFFF_FF00;

/// A load or store address. `raw` is the effective address, which an update form writes back. A
/// constant one is mapped into the per-core area here; one computed from registers is mapped at run
/// time by ppc_ea, unless `checked` is off.
struct Ea {
    raw: String,
    checked: bool,
}

impl Ea {
    /// The address the access uses, given the variable or expression holding the raw address.
    fn at(&self, raw: &str) -> String {
        if self.checked {
            format!("ppc_ea(c, {raw})")
        } else {
            raw.to_string()
        }
    }

    fn addr(&self) -> String {
        self.at(&self.raw)
    }
}

/// A D-form address with displacement `disp`. Accesses through r1 skip the per-core check: the
/// stack never lives in the kernel's per-core page, and they are most loads and stores.
fn ea_disp(a: u32, disp: u32) -> Ea {
    match a {
        0 if disp >= CORE_AREA => Ea {
            raw: format!("ppc_core_ea(c, {disp:#x}u)"),
            checked: false,
        },
        0 => Ea {
            raw: format!("{disp:#x}u"),
            checked: false,
        },
        a => Ea {
            raw: format!("r{a} + {disp:#x}u"),
            checked: a != 1,
        },
    }
}

fn ea_d(insn: Insn) -> Ea {
    ea_disp(insn.a(), insn.simm())
}

fn ea_x(insn: Insn) -> Ea {
    let raw = match insn.a() {
        0 => r(insn.b()),
        a => format!("r{a} + r{}", insn.b()),
    };
    Ea { raw, checked: true }
}

fn record(insn: Insn, reg: u32) -> String {
    if insn.rc() {
        format!(" {}", record_cr0(reg))
    } else {
        String::new()
    }
}

fn record_cr0(reg: u32) -> String {
    format!("cr0 = cmps_(r{reg}, 0) | so;")
}

/// A single-precision result, written to both paired-single slots as on Espresso.
fn single_result(d: u32, expr: &str) -> String {
    format!("f{d} = ps{d} = (double)(float)({expr});")
}

fn pair(d: u32, x: &str, y: &str) -> String {
    format!(
        "{{ double s0_ = (double)(float)({x}), s1_ = (double)(float)({y}); f{d} = s0_; ps{d} = s1_; }}"
    )
}

/// Paired-single moves, merges and sign changes copy their lanes without rounding them.
fn pair_bits(d: u32, x: &str, y: &str) -> String {
    format!("{{ double s0_ = {x}, s1_ = {y}; f{d} = s0_; ps{d} = s1_; }}")
}

/// lfs: the loaded single goes to both paired-single slots unchanged.
fn load_single(d: u32, ea: &str) -> String {
    format!("f{d} = ps{d} = ldf32({ea});")
}

/// A call into the runtime, which reads and writes the context. The emitter replaces SAVE and
/// LOAD with the stores and loads of the registers the function keeps in locals.
fn runtime_call(call: &str) -> String {
    format!("{{ {SAVE} {call} {LOAD} }}")
}

pub const SAVE: &str = "@save";
pub const LOAD: &str = "@load";

fn cr_bit(bit: u32) -> String {
    format!("((cr{} >> {}) & 1)", bit >> 2, 3 - (bit & 3))
}

/// A memory access at `ea`, optionally writing the address back to register `update`.
fn access(ea: Ea, update: Option<u32>, access: impl Fn(&str) -> String) -> String {
    match update {
        None => access(&ea.addr()),
        Some(a) => format!(
            "{{ uint32_t ea = {}; {} r{a} = ea; }}",
            ea.raw,
            access(&ea.at("ea"))
        ),
    }
}

/// Translates one non-branch instruction. Returns None for instructions that are not supported.
pub fn translate(word: u32, addr: u32) -> Option<String> {
    let i = Insn(word);
    let (d, a, b) = (i.d(), i.a(), i.b());
    let simm = i.simm();
    let uimm = i.uimm();
    let text = match i.op() {
        3 => format!(
            "if (tw_({d}, r{a}, {simm:#x}u)) {}",
            runtime_call(&format!("ppc_trap(c, {addr:#x});"))
        ),
        4 => return paired(i),
        7 => format!("r{d} = r{a} * {simm:#x}u;"),
        8 => format!("r{d} = subfc_(&ca, r{a}, {simm:#x}u);"),
        10 => format!("cr{} = cmpl_(r{a}, {uimm:#x}u) | so;", i.crf()),
        11 => format!("cr{} = cmps_(r{a}, {simm:#x}u) | so;", i.crf()),
        12 => format!("r{d} = addc_(&ca, r{a}, {simm:#x}u);"),
        13 => format!("r{d} = addc_(&ca, r{a}, {simm:#x}u); {}", record_cr0(d)),
        14 if a == 0 => format!("r{d} = {simm:#x}u;"),
        14 => format!("r{d} = r{a} + {simm:#x}u;"),
        15 if a == 0 => format!("r{d} = {:#x}u;", uimm << 16),
        15 => format!("r{d} = r{a} + {:#x}u;", uimm << 16),
        17 => runtime_call(&format!("ppc_syscall(c, {addr:#x});")),
        19 => return cr_op(i),
        20 => {
            let m = mask(i.c(), i.xo() & 31);
            format!(
                "r{a} = (rotl32(r{d}, {b}) & {m:#x}u) | (r{a} & {:#x}u);{}",
                !m,
                record(i, a)
            )
        }
        21 => {
            let m = mask(i.c(), i.xo() & 31);
            format!("r{a} = rotl32(r{d}, {b}) & {m:#x}u;{}", record(i, a))
        }
        23 => {
            let m = mask(i.c(), i.xo() & 31);
            format!("r{a} = rotl32(r{d}, r{b} & 31) & {m:#x}u;{}", record(i, a))
        }
        24 if word == 0x6000_0000 => ";".to_string(),
        24 => format!("r{a} = r{d} | {uimm:#x}u;"),
        25 => format!("r{a} = r{d} | {:#x}u;", uimm << 16),
        26 => format!("r{a} = r{d} ^ {uimm:#x}u;"),
        27 => format!("r{a} = r{d} ^ {:#x}u;", uimm << 16),
        28 => format!("r{a} = r{d} & {uimm:#x}u; {}", record_cr0(a)),
        29 => format!("r{a} = r{d} & {:#x}u; {}", uimm << 16, record_cr0(a)),
        31 => return extended(i, addr),
        32..=47 => return integer_memory(i),
        48..=55 => return float_memory(i),
        56 | 57 | 60 | 61 => {
            let w = (word >> 15) & 1;
            let gqr = (word >> 12) & 7;
            let disp = sext(word & 0xFFF, 12);
            let update = (i.op() & 1 != 0).then_some(a);
            access(ea_disp(a, disp), update, |ea| {
                quantized(i.op() < 60, d, ea, w, gqr)
            })
        }
        59 | 63 => {
            let mut text = float_op(i)?;
            if i.rc() {
                text.push_str(" cr1 = c->fpscr >> 28;");
            }
            text
        }
        _ => return None,
    };
    Some(text)
}

/// A paired-single quantized load or store of register `d`, scaled by GQR `gqr`.
fn quantized(load: bool, d: u32, ea: &str, w: u32, gqr: u32) -> String {
    if load {
        format!("psq_l_(&f{d}, &ps{d}, {ea}, {w}, c->gqr[{gqr}]);")
    } else {
        format!("psq_st_(f{d}, ps{d}, {ea}, {w}, c->gqr[{gqr}]);")
    }
}

fn cr_op(i: Insn) -> Option<String> {
    let (d, a, b) = (i.d(), i.a(), i.b());
    let field = d >> 2;
    let mask = 8 >> (d & 3);
    let logic = |expr: &str| {
        Some(format!(
            "cr{field} = (uint8_t)((cr{field} & {:#x}) | (({expr}) & 1 ? {mask} : 0));",
            !mask & 0xF
        ))
    };
    let (x, y) = (cr_bit(a), cr_bit(b));
    match i.xo() {
        0 => Some(format!("cr{} = cr{};", d >> 2, a >> 2)),
        33 => logic(&format!("!({x} | {y})")),
        129 => logic(&format!("{x} & !{y}")),
        150 => Some("ppc_isync();".to_string()),
        193 => logic(&format!("{x} ^ {y}")),
        225 => logic(&format!("!({x} & {y})")),
        257 => logic(&format!("{x} & {y}")),
        289 => logic(&format!("!({x} ^ {y})")),
        417 => logic(&format!("{x} | !{y}")),
        449 => logic(&format!("{x} | {y}")),
        _ => None,
    }
}

fn integer_memory(i: Insn) -> Option<String> {
    let (d, a) = (i.d(), i.a());
    let op = i.op();
    if op == 46 || op == 47 {
        let mut text = format!("{{ uint32_t ea = {};", ea_d(i).addr());
        for reg in d..32 {
            let offset = 4 * (reg - d);
            if op == 46 {
                write!(text, " r{reg} = ld32(ea + {offset:#x}u);").unwrap();
            } else {
                write!(text, " st32(ea + {offset:#x}u, r{reg});").unwrap();
            }
        }
        text.push_str(" }");
        return Some(text);
    }
    let update = (op & 1 != 0).then_some(a);
    let body: fn(u32, &str) -> String = match op & !1 {
        32 => |d, ea| format!("r{d} = ld32({ea});"),
        34 => |d, ea| format!("r{d} = ld8({ea});"),
        36 => |d, ea| format!("st32({ea}, r{d});"),
        38 => |d, ea| format!("st8({ea}, r{d});"),
        40 => |d, ea| format!("r{d} = ld16({ea});"),
        42 => |d, ea| format!("r{d} = (uint32_t)(int16_t)ld16({ea});"),
        44 => |d, ea| format!("st16({ea}, r{d});"),
        _ => return None,
    };
    Some(access(ea_d(i), update, |ea| body(d, ea)))
}

fn float_memory(i: Insn) -> Option<String> {
    let (d, a) = (i.d(), i.a());
    let update = (i.op() & 1 != 0).then_some(a);
    let body: fn(u32, &str) -> String = match i.op() & !1 {
        48 => load_single,
        50 => |d, ea| format!("f{d} = ldf64({ea});"),
        52 => |d, ea| format!("stf32({ea}, f{d});"),
        54 => |d, ea| format!("stf64({ea}, f{d});"),
        _ => return None,
    };
    Some(access(ea_d(i), update, |ea| body(d, ea)))
}

fn extended(i: Insn, addr: u32) -> Option<String> {
    let (d, a, b) = (i.d(), i.a(), i.b());
    let (rd, ra, rb) = (r(d), r(a), r(b));
    let arith = |expr: String, overflow: String| {
        // Read both operands and the incoming carry before the instruction overwrites them.
        let flags = if i.xo() & 0x200 != 0 {
            format!("c->ov = {overflow}; so = so | c->ov; ")
        } else {
            String::new()
        };
        Some(format!("{flags}r{d} = {expr};{}", record(i, d)))
    };
    let logic = |expr: String| Some(format!("r{a} = {expr};{}", record(i, a)));
    let update = |xo: u32| (xo & 32 != 0).then_some(a);
    let sum = |lhs: &str, rhs: &str, carry: &str| format!("add_overflow_({lhs}, {rhs}, {carry})");
    let not_a = format!("~{ra}");
    match i.xo() & 0x1FF {
        8 => return arith(format!("subfc_(&ca, {ra}, {rb})"), sum(&not_a, &rb, "1")),
        10 => return arith(format!("addc_(&ca, {ra}, {rb})"), sum(&ra, &rb, "0")),
        40 => return arith(format!("{rb} - {ra}"), sum(&not_a, &rb, "1")),
        104 => return arith(format!("0u - {ra}"), format!("{ra} == 0x80000000u")),
        136 => return arith(format!("adde_(&ca, ~{ra}, {rb})"), sum(&not_a, &rb, "ca")),
        138 => return arith(format!("adde_(&ca, {ra}, {rb})"), sum(&ra, &rb, "ca")),
        200 => return arith(format!("adde_(&ca, ~{ra}, 0)"), sum(&not_a, "0", "ca")),
        202 => return arith(format!("adde_(&ca, {ra}, 0)"), sum(&ra, "0", "ca")),
        232 => {
            return arith(
                format!("adde_(&ca, ~{ra}, 0xFFFFFFFFu)"),
                sum(&not_a, "UINT32_MAX", "ca"),
            );
        }
        234 => {
            return arith(
                format!("adde_(&ca, {ra}, 0xFFFFFFFFu)"),
                sum(&ra, "UINT32_MAX", "ca"),
            );
        }
        235 => {
            return arith(
                format!("{ra} * {rb}"),
                format!("word_overflow_((int64_t)(int32_t){ra} * (int32_t){rb})"),
            );
        }
        266 => return arith(format!("{ra} + {rb}"), sum(&ra, &rb, "0")),
        459 => return arith(format!("divwu_({ra}, {rb})"), format!("{rb} == 0")),
        491 => {
            return arith(
                format!("divw_({ra}, {rb})"),
                format!("{rb} == 0 || ({ra} == 0x80000000u && {rb} == UINT32_MAX)"),
            );
        }
        _ => {}
    }
    let xo = i.xo();
    let string_base = if a == 0 {
        "0".to_string()
    } else {
        format!("ppc_ea(c, {ra})")
    };
    let text = match xo {
        0 => format!("cr{} = cmps_({ra}, {rb}) | so;", i.crf()),
        4 => format!(
            "if (tw_({d}, {ra}, {rb})) {}",
            runtime_call(&format!("ppc_trap(c, {addr:#x});"))
        ),
        11 => format!(
            "{rd} = (uint32_t)(((uint64_t){ra} * {rb}) >> 32);{}",
            record(i, d)
        ),
        19 => format!("{rd} = mfcr_(cr0, cr1, cr2, cr3, cr4, cr5, cr6, cr7);"),
        20 => format!("{rd} = lwarx_(c, {});", ea_x(i).addr()),
        23 | 55 => access(ea_x(i), update(xo), |ea| format!("{rd} = ld32({ea});")),
        24 => return logic(format!("slw_({rd}, {rb})")),
        26 => return logic(format!("cntlzw_({rd})")),
        28 => return logic(format!("{rd} & {rb}")),
        32 => format!("cr{} = cmpl_({ra}, {rb}) | so;", i.crf()),
        54 | 86 | 246 | 278 | 470 | 982 => ";".to_string(),
        598 => "ppc_sync();".to_string(),
        854 => "ppc_eieio();".to_string(),
        60 => return logic(format!("{rd} & ~{rb}")),
        75 => format!(
            "{rd} = (uint32_t)(((int64_t)(int32_t){ra} * (int32_t){rb}) >> 32);{}",
            record(i, d)
        ),
        87 | 119 => access(ea_x(i), update(xo), |ea| format!("{rd} = ld8({ea});")),
        124 => return logic(format!("~({rd} | {rb})")),
        144 => {
            let fields = (i.0 >> 12) & 0xFF;
            let mut text = String::new();
            for field in (0..8).filter(|field| fields & (0x80 >> field) != 0) {
                write!(text, "cr{field} = ({rd} >> {}) & 15; ", 28 - 4 * field).unwrap();
            }
            text.trim_end().to_string()
        }
        150 => format!("cr0 = (stwcx_(c, {}, {rd}) ? 2 : 0) | so;", ea_x(i).addr()),
        151 | 183 => access(ea_x(i), update(xo), |ea| format!("st32({ea}, {rd});")),
        215 | 247 => access(ea_x(i), update(xo), |ea| format!("st8({ea}, {rd});")),
        279 | 311 => access(ea_x(i), update(xo), |ea| format!("{rd} = ld16({ea});")),
        284 => return logic(format!("~({rd} ^ {rb})")),
        316 => return logic(format!("{rd} ^ {rb}")),
        339 => match i.spr() {
            1 => format!("{rd} = mfxer_(c, so, ca);"),
            8 => format!("{rd} = c->lr;"),
            9 => format!("{rd} = ctr;"),
            // 896 to 903 are the user-mode copies of the GQRs.
            spr @ 896..=903 => format!("{rd} = c->gqr[{}];", spr - 896),
            spr @ 912..=919 => format!("{rd} = c->gqr[{}];", spr - 912),
            // UHID2: its DMA queue length reads 0, since locked cache DMA completes at once here.
            904 => format!("{rd} = 0;"),
            905 => format!("{rd} = ppc_gather_status(c->core);"),
            // UMMCR0, UPMC1-4, USIA and UMMCR1: the performance monitor never runs.
            936..=942 => format!("{rd} = 0;"),
            1007 => format!("{rd} = c->core;"),
            _ => return None,
        },
        343 | 375 => access(ea_x(i), update(xo), |ea| {
            format!("{rd} = (uint32_t)(int16_t)ld16({ea});")
        }),
        371 => match i.spr() {
            268 => format!("{rd} = (uint32_t)ppc_timebase();"),
            269 => format!("{rd} = (uint32_t)(ppc_timebase() >> 32);"),
            _ => return None,
        },
        407 | 439 => access(ea_x(i), update(xo), |ea| format!("st16({ea}, {rd});")),
        412 => return logic(format!("{rd} | ~{rb}")),
        444 => return logic(format!("{rd} | {rb}")),
        467 => match i.spr() {
            1 => format!("so = ({rd} >> 31) & 1; ca = ({rd} >> 29) & 1; mtxer_(c, {rd});"),
            8 => format!("c->lr = {rd};"),
            9 => format!("ctr = {rd};"),
            spr @ 896..=903 => format!("c->gqr[{}] = {rd};", spr - 896),
            spr @ 912..=919 => format!("c->gqr[{}] = {rd};", spr - 912),
            _ => return None,
        },
        476 => return logic(format!("~({rd} & {rb})")),
        512 => format!(
            "cr{} = (uint8_t)((so << 3) | (c->ov << 2) | (ca << 1)); so = c->ov = ca = 0;",
            i.crf()
        ),
        534 => format!("{rd} = __builtin_bswap32(ld32({}));", ea_x(i).addr()),
        535 | 567 => access(ea_x(i), update(xo), |ea| load_single(d, ea)),
        536 => return logic(format!("srw_({rd}, {rb})")),
        597 => runtime_call(&format!("lswi_(c, {d}, {string_base}, {b});")),
        599 | 631 => access(ea_x(i), update(xo), |ea| format!("f{d} = ldf64({ea});")),
        662 => format!("st32({}, __builtin_bswap32({rd}));", ea_x(i).addr()),
        663 | 695 => access(ea_x(i), update(xo), |ea| format!("stf32({ea}, f{d});")),
        725 => runtime_call(&format!("stswi_(c, {d}, {string_base}, {b});")),
        727 | 759 => access(ea_x(i), update(xo), |ea| format!("stf64({ea}, f{d});")),
        790 => format!("{rd} = __builtin_bswap16(ld16({}));", ea_x(i).addr()),
        792 => return logic(format!("sraw_(&ca, {rd}, {rb})")),
        824 => return logic(format!("sraw_(&ca, {rd}, {b})")),
        918 => format!("st16({}, __builtin_bswap16({rd}));", ea_x(i).addr()),
        922 => return logic(format!("(uint32_t)(int16_t){rd}")),
        954 => return logic(format!("(uint32_t)(int8_t){rd}")),
        983 => format!("st32({}, (uint32_t)f64_bits(f{d}));", ea_x(i).addr()),
        1014 => format!("dcbz_({});", ea_x(i).addr()),
        _ => return None,
    };
    Some(text)
}

/// An FPSCR write. One that can change RN or NI changes the host FP mode, so it is a runtime
/// call: the registers kept in locals are stored before it and loaded after it, and no arithmetic
/// moves across it.
fn fpscr_write(call: String, rounding: bool) -> String {
    if rounding { runtime_call(&call) } else { call }
}

fn float_op(i: Insn) -> Option<String> {
    let (d, a, b, cc) = (i.d(), i.a(), i.b(), i.c());
    let (fa, fb, fc) = (f(a), f(b), f(cc));
    let single = i.op() == 59;
    let result = |expr: String| {
        Some(if single {
            single_result(d, &expr)
        } else {
            format!("f{d} = {expr};")
        })
    };
    match i.xo() & 31 {
        18 => return result(format!("fdiv_(c, {fa}, {fb})")),
        20 => return result(format!("{fa} - {fb}")),
        21 => return result(format!("{fa} + {fb}")),
        22 => return result(format!("sqrt({fb})")),
        24 if single => return result(format!("1.0 / {fb}")),
        25 => return result(format!("{fa} * {fc}")),
        28 => return result(format!("ppc_fma_({fa}, {fc}, -{fb})")),
        29 => return result(format!("ppc_fma_({fa}, {fc}, {fb})")),
        30 => return result(format!("-ppc_fma_({fa}, {fc}, -{fb})")),
        31 => return result(format!("-ppc_fma_({fa}, {fc}, {fb})")),
        _ => {}
    }
    if single {
        return None;
    }
    let text = match i.xo() {
        0 | 32 => format!("cr{} = scalar_fcmp_(c, {fa}, {fb});", i.crf()),
        12 => single_result(d, &fb),
        14 => format!("f{d} = fctiw_({fb});"),
        15 => format!("f{d} = fctiwz_({fb});"),
        38 => fpscr_write(format!("mtfsb1_(c, {:#x}u);", 0x8000_0000u32 >> d), d >= 29),
        40 => format!("f{d} = -{fb};"),
        64 => {
            let source = (i.0 >> 18) & 7;
            let shift = 28 - 4 * source;
            format!(
                "cr{} = (c->fpscr >> {shift}) & 15; mtfpscr_(c, c->fpscr & {:#x}u);",
                i.crf(),
                !(0x9FF8_0700u32 & 0xF << shift)
            )
        }
        70 => fpscr_write(
            format!("mtfpscr_(c, c->fpscr & {:#x}u);", !(0x8000_0000u32 >> d)),
            d >= 29,
        ),
        134 => {
            let shift = 28 - 4 * i.crf();
            let call = format!(
                "mtfpscr_(c, (c->fpscr & {:#x}u) | {:#x}u);",
                !(0xFu32 << shift),
                (i.0 >> 12 & 0xF) << shift
            );
            fpscr_write(call, i.crf() == 7)
        }
        72 => format!("f{d} = {fb};"),
        136 => format!("f{d} = -fabs({fb});"),
        264 => format!("f{d} = fabs({fb});"),
        583 => format!("f{d} = bits_f64(0xFFF8000000000000ull | c->fpscr);"),
        711 => {
            let fm = (i.0 >> 17) & 0xff;
            let mut mask = 0u32;
            for field in 0..8 {
                if fm & (1 << field) != 0 {
                    mask |= 0xf << (4 * field);
                }
            }
            let call = format!(
                "mtfpscr_(c, (c->fpscr & {:#x}u) | ((uint32_t)f64_bits({fb}) & {mask:#x}u));",
                !mask
            );
            fpscr_write(call, mask & 7 != 0)
        }
        _ if i.xo() & 31 == 23 => format!("f{d} = {fa} >= 0.0 ? {fc} : {fb};"),
        _ if i.xo() & 31 == 26 => format!("f{d} = 1.0 / sqrt({fb});"),
        _ => return None,
    };
    Some(text)
}

fn paired(i: Insn) -> Option<String> {
    let (d, a, b, cc) = (i.d(), i.a(), i.b(), i.c());
    let (a0, b0, c0) = (f(a), f(b), f(cc));
    let (a1, b1, c1) = (p(a), p(b), p(cc));
    // Only these forms have an Rc bit; it is reserved in the compares, indexed loads and stores
    // and dcbz_l.
    let record = |mut text: String| {
        if i.rc() {
            text.push_str(" cr1 = c->fpscr >> 28;");
        }
        Some(text)
    };
    let pair = |x: String, y: String| record(pair(d, &x, &y));
    let bits = |x: String, y: String| record(pair_bits(d, &x, &y));
    let lanes = |op: &str| pair(format!("{a0} {op} {b0}"), format!("{a1} {op} {b1}"));
    let times = |lo: &str, hi: &str| pair(format!("{a0} * {lo}"), format!("{a1} * {hi}"));
    // fma(a, c, b) per lane, with optional negation of b and of the result.
    let fused = |neg: &str, sub: &str, lo: &str, hi: &str| {
        pair(
            format!("{neg}ppc_fma_({a0}, {lo}, {sub}{b0})"),
            format!("{neg}ppc_fma_({a1}, {hi}, {sub}{b1})"),
        )
    };
    match i.xo() & 31 {
        10 => return pair(format!("{a0} + {b1}"), c1),
        11 => return pair(c0, format!("{a0} + {b1}")),
        12 => return times(&c0, &c0),
        13 => return times(&c1, &c1),
        14 => return fused("", "", &c0, &c0),
        15 => return fused("", "", &c1, &c1),
        18 => return lanes("/"),
        20 => return lanes("-"),
        21 => return lanes("+"),
        23 => {
            return bits(
                format!("{a0} >= 0.0 ? {c0} : {b0}"),
                format!("{a1} >= 0.0 ? {c1} : {b1}"),
            );
        }
        24 => return pair(format!("1.0 / {b0}"), format!("1.0 / {b1}")),
        25 => return times(&c0, &c1),
        26 => return pair(format!("1.0 / sqrt({b0})"), format!("1.0 / sqrt({b1})")),
        28 => return fused("", "-", &c0, &c1),
        29 => return fused("", "", &c0, &c1),
        30 => return fused("-", "-", &c0, &c1),
        31 => return fused("-", "", &c0, &c1),
        _ => {}
    }
    // Indexed quantized loads and stores use a 6-bit opcode.
    let indexed = |load: bool, update: bool| {
        let w = (i.0 >> 10) & 1;
        let gqr = (i.0 >> 7) & 7;
        Some(access(ea_x(i), update.then_some(a), |ea| {
            quantized(load, d, ea, w, gqr)
        }))
    };
    match i.xo() & 63 {
        6 => return indexed(true, false),
        7 => return indexed(false, false),
        38 => return indexed(true, true),
        39 => return indexed(false, true),
        _ => {}
    }
    match i.xo() {
        0 | 32 => Some(format!("cr{} = fcmp_({a0}, {b0});", i.crf())),
        64 | 96 => Some(format!("cr{} = fcmp_({a1}, {b1});", i.crf())),
        40 => bits(format!("-{b0}"), format!("-{b1}")),
        72 => bits(b0, b1),
        136 => bits(format!("-fabs({b0})"), format!("-fabs({b1})")),
        264 => bits(format!("fabs({b0})"), format!("fabs({b1})")),
        528 => bits(a0, b0),
        560 => bits(a0, b1),
        592 => bits(a1, b0),
        624 => bits(a1, b1),
        1014 => Some(format!("dcbz_({});", ea_x(i).addr())),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::{fs, process::Command};

    fn run_c(name: &str, body: &str) {
        run_c_at(name, "(uintptr_t)g_mem", body);
    }

    /// Runs `body` with guest memory starting at the C expression `mem_base`.
    fn run_c_at(name: &str, mem_base: &str, body: &str) {
        let dir = std::env::temp_dir().join(format!("rpxrecomp-{name}-{}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        let source = dir.join("test.c");
        let binary = dir.join("test");
        fs::write(&source, format!("#include <stdint.h>\nstatic uint8_t g_mem[0x1000];\n#define PPC_MEM_BASE ({mem_base})\n#define PPC_BUNDLE_STATE 1\n#include \"ppc.h\"\nvoid ppc_unwound(uintptr_t below) {{}}\nint main(void) {{ PPCContext ctx = {{0}}, *c = &ctx;\n{body}\n}}\n")).unwrap();
        let compile = Command::new("cc")
            .args([
                "-std=gnu2x",
                "-O2",
                "-I",
                concat!(env!("CARGO_MANIFEST_DIR"), "/runtime"),
            ])
            .arg(&source)
            .arg("-o")
            .arg(&binary)
            .arg("-lm")
            .status()
            .unwrap();
        assert!(compile.success());
        let status = Command::new(&binary).status().unwrap();
        fs::remove_dir_all(dir).unwrap();
        assert!(status.success(), "{name} failed case {:?}", status.code());
    }

    #[test]
    fn overflow_enabled_arithmetic() {
        // r3 is both the destination and the first operand.
        let mut body = String::from("uint32_t r3, r4; uint8_t so, ca, cr0;");
        let max = i32::MAX as u32;
        let min = i32::MIN as u32;
        let cases = [
            // XO, RA, RB, incoming CA, result, overflow
            (8, 1, min, 0, max, 1),
            (10, max, 1, 0, min, 1),
            (40, min, 0, 0, min, 1),
            (104, min, 0, 0, min, 1),
            (136, 0, min, 0, max, 1),
            (138, max, 0, 1, min, 1),
            (200, max, 0, 0, min, 0),
            (202, max, 0, 1, min, 1),
            (232, max, 0, 0, max, 1),
            (234, min, 0, 0, max, 1),
            (235, min, u32::MAX, 0, min, 1),
            (266, max, 1, 0, min, 1),
            (459, 1, 0, 0, 0, 1),
            (459, min, 2, 0, min / 2, 0),
            (491, min, u32::MAX, 0, 0, 1),
            (491, 1, 0, 0, 0, 1),
            (266, min, max, 0, u32::MAX, 0),
            (138, min, u32::MAX, 1, min, 0),
        ];
        for (n, (xo, a, b, carry, expected, ov)) in cases.into_iter().enumerate() {
            let rb = if matches!(xo, 104 | 200 | 202 | 232 | 234) {
                0
            } else {
                4
            };
            let word = (31 << 26) | (3 << 21) | (3 << 16) | (rb << 11) | (xo << 1) | 1;
            for oe in [0, 1] {
                let emitted = translate(word | (oe << 10), 0).unwrap();
                let expected_ov = if oe == 1 { ov } else { 1 - ov };
                writeln!(
                    body,
                    "for (int old_so = 0; old_so <= 1; old_so++) {{
                    r3 = {a}u; r4 = {b}u; ca = {carry}; so = old_so; c->ov = {};
                    {emitted}
                    int expected_so = old_so | {};
                    if (r3 != {expected}u || c->ov != {expected_ov} || so != expected_so ||
                        cr0 != (cmps_(r3, 0) | expected_so)) return {};
                }}",
                    1 - ov,
                    oe * ov,
                    n + 1
                )
                .unwrap();
            }
        }
        run_c("overflow", &body);
    }

    #[test]
    fn mtfsf_selects_fields_and_records_cr1() {
        let mut body = String::from("double f4 = bits_f64(0xfff80000abcdef01ull); uint8_t cr1;");
        // 0x12345678 has OX with OE set and VX causes, so every write sets FEX and VX.
        for (n, (fm, rc, expected, cr)) in [
            (0, 1, 0x72345678u32, 7),
            (0x81, 1, 0xa2345671, 10),
            (0x24, 0, 0x72c45f78, 7),
            (0xff, 1, 0xabcdef01, 10),
        ]
        .into_iter()
        .enumerate()
        {
            let word = (63 << 26) | (fm << 17) | (4 << 11) | (711 << 1) | rc;
            let emitted = translate(word, 0)
                .unwrap()
                .replace(SAVE, "")
                .replace(LOAD, "");
            writeln!(body, "c->fpscr = 0x12345678u; cr1 = 7;\n{emitted}\nif (c->fpscr != {expected}u || cr1 != {cr}) return {};", n + 1).unwrap();
        }
        run_c("mtfsf", &body);
    }

    fn x_form(op: u32, d: u32, a: u32, b: u32, xo: u32) -> u32 {
        (op << 26) | (d << 21) | (a << 16) | (b << 11) | (xo << 1)
    }

    /// C text for each instruction word, named by the `$n` that stands for it in `body`.
    fn with_insns(body: &str, words: &[u32]) -> String {
        let mut text = body.to_string();
        for (n, &word) in words.iter().enumerate().rev() {
            text = text.replace(&format!("${n}"), &translate(word, 0).unwrap());
        }
        text
    }

    #[test]
    fn fcmpu_updates_fpscr_comparison_field() {
        let body = with_insns(
            "double f1 = 1.0, f2 = 2.0; uint8_t cr2, cr3;
            $0 if (cr2 != 8) return 1;
            $1 if (cr3 != 8) return 2;
            c->fpscr = 0x0001f003u;
            f1 = NAN; $0
            if (cr2 != 1 || c->fpscr != 0x00011003u) return 3;",
            &[
                // fcmpu cr2,f1,f2; mcrfs cr3,4
                x_form(63, 2 << 2, 1, 2, 0),
                (63 << 26) | (3 << 23) | (4 << 18) | (64 << 1),
            ],
        );
        run_c("fcmpu", &body);
    }

    #[test]
    fn fdiv_records_divide_by_zero_before_copying_cr1() {
        let body = with_insns(
            "double f1 = 1.0, f2 = 2.0, f3; uint8_t cr1;
            $0 $1 if (cr1 != 8 || f3 != INFINITY) return 1;
            if ((c->fpscr & 0x84000000u) != 0x84000000u) return 2;
            c->fpscr = 0x10; f2 = -0.0; $1
            if (cr1 != 12 || f3 != -INFINITY) return 3;
            c->fpscr = 0; f1 = 0.0; $1
            if (c->fpscr & 0x04000000u) return 4;",
            &[
                // fsub f2,f2,f2; fdiv. f3,f1,f2
                x_form(63, 2, 2, 2, 20),
                x_form(63, 3, 1, 2, 18) | 1,
            ],
        );
        run_c("fdiv", &body);
    }

    #[test]
    fn fpscr_control_sets_bits_summaries_and_rounding() {
        let mtfsfi = |field: u32, imm: u32| (63 << 26) | (field << 23) | (imm << 12) | (134 << 1);
        let body = with_insns(
            "double f1, f2, f3; uint8_t cr2;
            // Operands the compiler cannot fold, since it would fold them in round-to-nearest.
            volatile double minus_one = -1.0, tiny = -ldexp(1, -60);
            c->fpscr = 0;
            $0 if (c->fpscr != 1) return 1;
            f2 = 2.7; $1 if ((uint32_t)f64_bits(f1) != 2) return 2;
            f2 = -2.7; $1 if ((uint32_t)f64_bits(f1) != (uint32_t)-2) return 3;
            $2 if (c->fpscr != 3) return 4;
            f2 = -2.2; $1 if ((uint32_t)f64_bits(f1) != (uint32_t)-3) return 5;
            f2 = minus_one; f3 = tiny; $3 if (f1 != nextafter(-1.0, -2.0)) return 6;
            $4 if (c->fpscr != 0) return 7;
            $3 if (f1 != -1.0) return 8;
            f2 = 2.5; $1 if ((uint32_t)f64_bits(f1) != 2) return 9;
            $5 if (c->fpscr != 0x90000000u) return 10;
            $6 if (c->fpscr != 0xD0000040u) return 11;
            $7 if (cr2 != 0xD || c->fpscr != 0x40u) return 12;
            $5 $8 if (c->fpscr != 0x80000040u) return 13;
            return 0;",
            &[
                // mtfsb1 31; fctiw f1,f2; mtfsfi 7,3; fadd f1,f2,f3; mtfsfi 7,0
                x_form(63, 31, 0, 0, 38),
                x_form(63, 1, 0, 2, 14),
                mtfsfi(7, 3),
                x_form(63, 1, 2, 3, 21),
                mtfsfi(7, 0),
                // mtfsb1 3 (OX); mtfsb1 25 (OE); mcrfs cr2,cr0; mtfsb0 3
                x_form(63, 3, 0, 0, 38),
                x_form(63, 25, 0, 0, 38),
                (63 << 26) | (2 << 23) | (64 << 1),
                x_form(63, 3, 0, 0, 70),
            ],
        );
        // Registers move through the context around a rounding change, as the emitter has them.
        let body = body
            .replace(SAVE, "c->f[2] = f2; c->f[3] = f3;")
            .replace(LOAD, "f2 = c->f[2]; f3 = c->f[3];");
        run_c("fpscr", &body);
    }

    #[test]
    fn ni_changes_flush_paired_single_products() {
        let body = with_insns(
            "volatile double tiny = 0x1p-65;
            double f1, ps1, f2 = tiny, ps2 = 1.0;
            $0 if (f1 != 0x1p-130 || ps1 != 1.0) return 1;
            $1 $0 if (f1 != 0.0 || ps1 != 1.0) return 2;
            $2 $0 if (f1 != 0x1p-130 || ps1 != 1.0) return 3;
            return 0;",
            &[
                // ps_mul f1,f2,f2; mtfsb1 29; mtfsb0 29
                x_form(4, 1, 2, 0, 25) | (2 << 6),
                x_form(63, 29, 0, 0, 38),
                x_form(63, 29, 0, 0, 70),
            ],
        );
        let body = body
            .replace(SAVE, "c->f[2] = f2;")
            .replace(LOAD, "f2 = c->f[2];");
        run_c("ni", &body);
    }

    #[test]
    fn ni_guards_vector_normalization_before_reciprocal_overflow() {
        // A subnormal squared length passes the nonzero check, then squaring
        // the reciprocal overflows and multiplying the zero lane gives NaN.
        let body = with_insns(
            "volatile double inputs[] = {0x1p-65, 0x1p-60};
            ppc_apply_rounding(FPSCR_NI);
            for (int i = 0; i < 2; i++) {
                double f0 = 0, f1 = inputs[i], ps1 = 0, f2, ps2, f3, ps3, f4, ps4, f5, ps5;
                double f6 = 3, f7 = 0.5;
                uint8_t cr0;
                $0 $1
                if (cr0 & 4) { $2 $3 $4 $5 $6 $7 }
                if (f1 != (i ? 1.0 : inputs[i]) || ps1 != 0.0) return i + 1;
            }
            return 0;",
            &[
                // fmadds f2,f1,f1,f0; fcmpu cr0,f2,f0
                x_form(59, 2, 1, 0, 29) | (1 << 6),
                x_form(63, 0, 2, 0, 0),
                // frsqrte f3,f2; fmuls f4,f3,f3; fmuls f5,f3,f7
                x_form(63, 3, 0, 2, 26),
                x_form(59, 4, 3, 0, 25) | (3 << 6),
                x_form(59, 5, 3, 0, 25) | (7 << 6),
                // fnmsubs f4,f4,f2,f6; fmuls f3,f4,f5; ps_muls0 f1,f1,f3
                x_form(59, 4, 4, 6, 30) | (2 << 6),
                x_form(59, 3, 4, 0, 25) | (5 << 6),
                x_form(4, 1, 1, 0, 12) | (3 << 6),
            ],
        );
        run_c("ni_normalize", &body);
    }

    #[test]
    fn single_loads_and_stores_keep_their_bits() {
        let body = with_insns(
            "uint32_t r3 = 0x100; double f1, ps1;
            f1 = 1.0 + ldexp(1, -24) + ldexp(1, -30); $0 if (ld32(0x100) != 0x3F800000u) return 1;
            f1 = ldexp(1, -130); $0 if (ld32(0x100) != 0x00080000u) return 2;
            f1 = -ldexp(1, -1074); $0 if (ld32(0x100) != 0x80000000u) return 3;
            f1 = 1e300; $0 if (ld32(0x100) != 0x71BF21E4u) return 4;
            st32(0x100, 0x7F800001u); $1 $2 if (ld32(0x104) != 0x7F800001u || f64_bits(ps1) != 0x7FF0000020000000ull) return 5;
            c->gqr[0] = 0; f1 = ldexp(1, -130); ps1 = -0.0; $3 if (ld32(0x100) != 0 || ld32(0x104) != 0x80000000u) return 6;
            st32(0x100, 0xFF800002u); st32(0x104, 0x00000001u); $4
            if (f64_bits(f1) != 0xFFF0000040000000ull || f64_bits(ps1) != f64_bits(ldexp(1, -149))) return 7;
            return 0;",
            &[
                // stfs f1,0(r3); lfs f1,0(r3); stfs f1,4(r3); psq_st f1,0(r3),0,0; psq_l f1,0(r3),0,0
                (52 << 26) | (1 << 21) | (3 << 16),
                (48 << 26) | (1 << 21) | (3 << 16),
                (52 << 26) | (1 << 21) | (3 << 16) | 4,
                (60 << 26) | (1 << 21) | (3 << 16),
                (56 << 26) | (1 << 21) | (3 << 16),
            ],
        );
        run_c("single", &body);
    }

    #[test]
    fn paired_moves_copy_their_lanes() {
        let body = with_insns(
            "double f1, ps1, f2, ps2, f3, ps3, f4, ps4;
            f2 = 0.1; ps2 = bits_f64(0x7FF0000020000000ull); f3 = 0.2; ps3 = -0.3;
            $0 if (f1 != 0.1 || f64_bits(ps1) != 0x7FF0000020000000ull) return 1;
            $1 if (f64_bits(f1) != 0x7FF0000020000000ull || ps1 != 0.2) return 2;
            $2 if (f1 != -0.1 || f64_bits(ps1) != 0xFFF0000020000000ull) return 3;
            $3 if (f1 != -0.1 || f64_bits(ps1) != 0xFFF0000020000000ull) return 4;
            $4 if (f1 != 0.2 || ps1 != 0.3) return 5;
            f2 = 1.0; ps2 = -1.0; f3 = 0.7; ps3 = 0.8; f4 = 0.1; ps4 = bits_f64(0x7FF0000020000000ull);
            $5 if (f1 != 0.1 || ps1 != 0.8) return 6;
            f2 = -1.0; ps2 = 1.0; $5 if (f1 != 0.7 || f64_bits(ps1) != 0x7FF0000020000000ull) return 7;
            return 0;",
            &[
                // ps_mr f1,f2; ps_merge10 f1,f2,f3; ps_neg f1,f2; ps_nabs f1,f2; ps_abs f1,f3
                x_form(4, 1, 0, 2, 72),
                x_form(4, 1, 2, 3, 592),
                x_form(4, 1, 0, 2, 40),
                x_form(4, 1, 0, 2, 136),
                x_form(4, 1, 0, 3, 264),
                // ps_sel f1,f2,f3,f4
                x_form(4, 1, 2, 3, 23) | 4 << 6,
            ],
        );
        run_c("paired", &body);
    }

    #[test]
    fn paired_record_forms_copy_fpscr_to_cr1() {
        let body = with_insns(
            "double f1, ps1, f2 = 1.0, ps2 = 2.0, f3 = 3.0, ps3 = 4.0; uint8_t cr1 = 0;
            c->fpscr = 0xF0000000u;
            $0 if (cr1 != 0xF || f1 != 4.0 || ps1 != 6.0) return 1;
            cr1 = 0; $1 if (cr1 != 0) return 2;
            return 0;",
            // ps_add. f1,f2,f3; ps_add f1,f2,f3
            &[x_form(4, 1, 2, 3, 21) | 1, x_form(4, 1, 2, 3, 21)],
        );
        run_c("paired_cr1", &body);
        // Arithmetic, move, merge and sign forms record; compares, indexed psq and dcbz_l do not.
        let recording = [
            10, 11, 12, 13, 14, 15, 18, 20, 21, 23, 24, 25, 26, 28, 29, 30, 31, 40, 72, 136, 264,
            528, 560, 592, 624,
        ];
        for xo in recording {
            let text = translate(x_form(4, 1, 2, 3, xo) | 1, 0).unwrap();
            assert!(text.ends_with("cr1 = c->fpscr >> 28;"), "xo {xo}: {text}");
            assert!(
                !translate(x_form(4, 1, 2, 3, xo), 0)
                    .unwrap()
                    .contains("cr1"),
                "xo {xo}"
            );
        }
        for xo in [0, 32, 64, 96, 6, 7, 38, 39, 1014] {
            let text = translate(x_form(4, 1, 2, 3, xo) | 1, 0).unwrap();
            assert!(!text.contains("cr1 ="), "xo {xo}: {text}");
        }
    }

    #[test]
    fn another_store_conditional_cancels_a_reservation() {
        let body = with_insns(
            "uint32_t r3, r4 = 0x300, r5; uint8_t cr0, so = 0; PPCContext other = {0};
            st32(0x300, 5);
            $0
            {
                PPCContext *c = &other; uint32_t r3, r5; uint8_t cr0;
                $0 r5 = 7; $1 if (!(cr0 & 2)) return 1;
                $0 r5 = 5; $1 if (!(cr0 & 2)) return 2;
            }
            r5 = 9; $1 if ((cr0 & 2) || ld32(0x300) != 5) return 3;
            $0 r5 = 9; $1 if (!(cr0 & 2) || ld32(0x300) != 9) return 4;
            return 0;",
            // lwarx r3,0,r4; stwcx. r5,0,r4
            &[x_form(31, 3, 0, 4, 20), x_form(31, 5, 0, 4, 150) | 1],
        );
        run_c("reservation", &body);
    }

    #[test]
    fn sync_and_eieio_order_a_store_before_a_load() {
        // Each core stores its own word and reads the other's. One must see the other: eieio
        // promises that for device registers, some of which are plain memory here.
        let store = translate(0x9085_0000, 0).unwrap(); // stw r4,0(r5)
        let load = translate(0x8066_0000, 0).unwrap(); // lwz r3,0(r6)
        let program = |barrier: String| {
            format!(
                r#"
#include <pthread.h>
#include <stdint.h>
static uint8_t mem[256];
#define PPC_MEM_BASE ((uintptr_t)mem)
#include "ppc.h"
enum {{ ROUNDS = 200000 }};
static uint32_t seen[2][ROUNDS];
static int arrived;
static void *core(void *arg) {{
    const uintptr_t self = (uintptr_t)arg;
    PPCContext context = {{0}}, *c = &context;
    const uint32_t r5 = self ? 128 : 0, r6 = self ? 0 : 128;
    for (uint32_t r4 = 1; r4 <= ROUNDS; r4++) {{
        __atomic_fetch_add(&arrived, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&arrived, __ATOMIC_ACQUIRE) < 2 * (int)r4) {{}}
        uint32_t r3;
        {store}
        {barrier}
        {load}
        seen[self][r4 - 1] = r3;
    }}
    return 0;
}}
int main(void) {{
    pthread_t other;
    if (pthread_create(&other, 0, core, (void *)1)) return 2;
    core(0);
    pthread_join(other, 0);
    for (uint32_t i = 0; i < ROUNDS; i++)
        if (seen[0][i] != i + 1 && seen[1][i] != i + 1) return 1;
    return 0;
}}
"#
            )
        };
        for word in [0x7C00_04AC, 0x7C00_06AC] {
            crate::tests::run_c(&program(translate(word, 0).unwrap()));
        }
    }

    #[test]
    fn unconditional_call_has_no_condition() {
        // bl 0x24678f8 from 0x205da00: its displacement bits must not be read as BO and BI.
        let word = 0x4840_9EF9;
        assert_eq!(flow(word, 0x0205_DA00), Flow::Call(0x0246_78F8));
        assert_eq!(branch_condition(Insn(word)), None);
    }

    #[test]
    fn conditional_branches_decode_their_condition() {
        // beq- cr0 and bdnz
        assert_eq!(
            branch_condition(Insn(0x4182_0010)).as_deref(),
            Some("(cr0 & 2)")
        );
        assert_eq!(
            branch_condition(Insn(0x4200_FFF0)).as_deref(),
            Some("--ctr != 0")
        );
        assert_eq!(flow(0x4200_FFF0, 0x1010), Flow::CondJump(0x1000));
        assert_eq!(flow(0x4E80_0020, 0), Flow::Return);
    }

    #[test]
    fn rotate_masks_wrap() {
        assert_eq!(mask(0, 31), 0xFFFF_FFFF);
        assert_eq!(mask(24, 31), 0x0000_00FF);
        assert_eq!(mask(30, 1), 0xC000_0003);
    }

    #[test]
    fn gpr_writes_follow_the_written_fields() {
        assert_eq!(gpr_writes(0x8583_0010), 1 << 12 | 1 << 3); // lwzu r12, 16(r3)
        assert_eq!(gpr_writes(0x9421_FFF0), 1 << 1); // stwu r1, -16(r1)
        assert_eq!(gpr_writes(0x9001_0008), 0); // stw r0, 8(r1)
        assert_eq!(gpr_writes(0x5460_103A), 1); // slwi r0, r3, 2
        assert_eq!(gpr_writes(0x7C83_2378), 1 << 3); // mr r3, r4
        assert_eq!(gpr_writes(0x7C08_02A6), 1); // mflr r0
        assert_eq!(gpr_writes(0xBB61_000C), 0xF800_0000); // lmw r27, 12(r1)
        assert_eq!(gpr_writes(0x7CA6_24AA), 1 << 5); // lswi r5, r6, 4
        assert_eq!(gpr_writes(0x7FC6_64AA), 1 << 30 | 1 << 31 | 1); // lswi r30, r6, 12
        assert_eq!(gpr_writes(0x7F86_04AA), 0xF000_000F); // lswi r28, r6, 0 (32 bytes)
    }

    #[test]
    fn translates_common_instructions() {
        assert_eq!(translate(0x3860_0001, 0).as_deref(), Some("r3 = 0x1u;"));
        assert_eq!(
            translate(0x9421_FFE8, 0).as_deref(),
            Some("{ uint32_t ea = r1 + 0xffffffe8u; st32(ea, r1); r1 = ea; }")
        );
        assert_eq!(translate(0x0000_0000, 0), None);
    }

    #[test]
    fn per_core_area_is_reached_through_the_core() {
        // lwz r3,-0x1c(0) and stw r0,-0x1c(0): the interrupt-enable word of the running core.
        assert_eq!(
            translate(0x8060_FFE4, 0).as_deref(),
            Some("r3 = ld32(ppc_core_ea(c, 0xffffffe4u));")
        );
        assert_eq!(
            translate(0x9000_FFE4, 0).as_deref(),
            Some("st32(ppc_core_ea(c, 0xffffffe4u), r0);")
        );
        // lwz r3,-0x200(0) is below the area and stays absolute.
        assert_eq!(
            translate(0x8060_FE00, 0).as_deref(),
            Some("r3 = ld32(0xfffffe00u);")
        );
        // Addresses computed from registers are checked at run time, in both D and X forms.
        let cases = [
            // lwz r6,0(r4)
            (0x80C4_0000, "r6 = ld32(ppc_ea(c, r4 + 0x0u));"),
            // stw r3,0(r4)
            (0x9064_0000, "st32(ppc_ea(c, r4 + 0x0u), r3);"),
            // lhz r6,2(r4)
            (0xA0C4_0002, "r6 = ld16(ppc_ea(c, r4 + 0x2u));"),
            // lfd f1,8(r4)
            (0xC824_0008, "f1 = ldf64(ppc_ea(c, r4 + 0x8u));"),
            // lwzx r7,0,r4
            (0x7CE0_202E, "r7 = ld32(ppc_ea(c, r4));"),
            // stbx r3,r5,r4
            (0x7C65_21AE, "st8(ppc_ea(c, r5 + r4), r3);"),
            // lwbrx r7,0,r4
            (0x7CE0_242C, "r7 = __builtin_bswap32(ld32(ppc_ea(c, r4)));"),
            // dcbz 0,r4
            (0x7C00_27EC, "dcbz_(ppc_ea(c, r4));"),
            // lwzu r6,-4(r4): the update writes back the effective address, not the mapped one.
            (
                0x84C4_FFFC,
                "{ uint32_t ea = r4 + 0xfffffffcu; r6 = ld32(ppc_ea(c, ea)); r4 = ea; }",
            ),
            // stwux r3,r4,r5
            (
                0x7C64_296E,
                "{ uint32_t ea = r4 + r5; st32(ppc_ea(c, ea), r3); r4 = ea; }",
            ),
            // lmw r30,0(r4)
            (
                0xBBC4_0000,
                "{ uint32_t ea = ppc_ea(c, r4 + 0x0u); r30 = ld32(ea + 0x0u); r31 = ld32(ea + 0x4u); }",
            ),
            // lwz r3,8(r1): the stack is never in the per-core area.
            (0x8061_0008, "r3 = ld32(r1 + 0x8u);"),
        ];
        for (word, text) in cases {
            assert_eq!(translate(word, 0).as_deref(), Some(text), "{word:#010x}");
        }
        let text = |word| translate(word, 0).unwrap();
        // lswi r5,r6,4 and stswi r5,r6,4
        assert!(text(0x7CA6_24AA).contains("lswi_(c, 5, ppc_ea(c, r6), 4);"));
        assert!(text(0x7CA6_25AA).contains("stswi_(c, 5, ppc_ea(c, r6), 4);"));
        // psq_l f1,-0x1c(0),0,0 and psq_l f1,0(r4),0,0
        assert!(text(0xE020_0FE4).contains("ppc_core_ea(c, 0xffffffe4u)"));
        assert!(text(0xE024_0000).contains("ppc_ea(c, r4 + 0x0u)"));
    }

    #[test]
    fn per_core_area_is_shared_by_absolute_and_register_forms() {
        let insn = |word| translate(word, 0).unwrap();
        // The top guest page is g_mem.
        let body = format!(
            "uint32_t r3, r4, r5, r6, r7, r8;
            for (uint32_t core = 0; core < 3; core++) {{
                c->core = core;
                r3 = core + 1; r4 = 0xffffffe4u; r8 = 0xffffffe8u;
                {} {} {} {} {}
                if (r5 != r3 || r6 != r3 || r7 != r3 || r8 != r4) return 1;
                r3 = core + 0x10;
                {} {}
                if (r5 != r3) return 2;
            }}
            // Core 1's interrupt-enable word.
            uint32_t v;
            memcpy(&v, g_mem + 0xde4, 4);
            return __builtin_bswap32(v) == 0x11 ? 0 : 3;",
            insn(0x9060_FFE4), // stw r3,-0x1c(0)
            insn(0x80A0_FFE4), // lwz r5,-0x1c(0)
            insn(0x80C4_0000), // lwz r6,0(r4)
            insn(0x7CE0_202E), // lwzx r7,0,r4
            insn(0x8508_FFFC), // lwzu r8,-4(r8)
            insn(0x7C60_212E), // stwx r3,0,r4
            insn(0x80A0_FFE4), // lwz r5,-0x1c(0)
        );
        run_c_at("per_core", "(uintptr_t)g_mem - 0xFFFFF000u", &body);
    }

    #[test]
    fn user_monitor_registers_read_zero() {
        // mfspr r4,0x388 (LCGetDMAQueueLength) and mfspr r4,0x3a9 (OSSaveContext)
        assert_eq!(translate(0x7C88_E2A6, 0).as_deref(), Some("r4 = 0;"));
        assert_eq!(
            translate(0x7C89_E2A6, 0).as_deref(),
            Some("r4 = ppc_gather_status(c->core);")
        );
        assert_eq!(translate(0x7C89_EAA6, 0).as_deref(), Some("r4 = 0;"));
    }
}
