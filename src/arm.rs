//! ARMv5TE and Thumb instructions (IOSU's ARM926EJ-S, big-endian) translated to C.
//!
//! Each instruction becomes C over an `ARMContext *c` (runtime/arm.h): registers `c->r[n]`, flags
//! `c->n`, `c->z`, `c->c`, `c->v`, `c->q`. Control flow is returned as `Flow` for the emitter. A
//! target address with bit 0 set is Thumb code. Reads of PC are constants of the address.

#[derive(Clone, Debug, PartialEq)]
pub enum Flow {
    Next,
    /// A branch; the target carries its mode in bit 0.
    Jump(u32),
    CondJump(u32),
    /// A call that returns to the next instruction.
    Call(u32),
    CondCall(u32),
    /// Leaves the function through the link register, its value in `t` when the instruction loads it.
    Return,
    CondReturn,
    /// Continues at the address in `t`, with its mode in bit 0 when `interworks`.
    Indirect {
        interworks: bool,
    },
    CondIndirect {
        interworks: bool,
    },
    /// Calls the address in `t` (BLX register), returning to the next instruction.
    IndirectCall,
    CondIndirectCall,
    /// An instruction the translator does not handle; its C reports it.
    Stop,
}

#[derive(Clone, Debug)]
pub struct Insn {
    pub len: u32,
    /// Canonical mnemonic, without condition or flag suffixes, for checks against a disassembler.
    pub mnemonic: &'static str,
    /// C condition the instruction runs under, if any.
    pub cond: Option<&'static str>,
    /// C for everything but the transfer of control.
    pub text: String,
    pub flow: Flow,
    /// The literal a PC-relative load reads, so the analysis can find code addresses in it.
    pub literal: Option<u32>,
    /// The instruction is `mov lr, pc` (or the like): an indirect jump right after it is a call.
    pub links_next: bool,
    /// Registers the instruction pops from the stack.
    pub popped: u32,
    /// The register a BX jumps through.
    pub branch_reg: Option<u32>,
    /// The register a literal load writes.
    pub literal_reg: Option<u32>,
}

/// Reads a word of read-only code; PC-relative loads from it become constants.
pub trait Code {
    fn code_word(&self, addr: u32) -> Option<u32>;
}

const CONDS: [Option<&str>; 16] = [
    Some("c->z"),
    Some("!c->z"),
    Some("c->c"),
    Some("!c->c"),
    Some("c->n"),
    Some("!c->n"),
    Some("c->v"),
    Some("!c->v"),
    Some("(c->c && !c->z)"),
    Some("(!c->c || c->z)"),
    Some("(c->n == c->v)"),
    Some("(c->n != c->v)"),
    Some("(!c->z && c->n == c->v)"),
    Some("(c->z || c->n != c->v)"),
    None,
    None,
];

fn sext(value: u32, bits: u32) -> u32 {
    let shift = 32 - bits;
    (((value << shift) as i32) >> shift) as u32
}

fn reg(n: u32, pc: u32) -> String {
    if n == 15 {
        format!("{pc:#x}u")
    } else {
        format!("c->r[{n}]")
    }
}

/// The C lvalue a load of register `r` writes; a load of PC goes to `t`.
fn load_target(r: u32) -> String {
    if r == 15 {
        "t".to_string()
    } else {
        format!("c->r[{r}]")
    }
}

/// The address setup of a single load or store, and the base writeback that follows the access.
fn address(
    rn: u32,
    pc: u32,
    pre: bool,
    up: bool,
    offset: &str,
    writeback: bool,
) -> (String, String) {
    let sign = if up { "+" } else { "-" };
    let head = format!(
        "uint32_t b = {}; uint32_t a = {}; ",
        reg(rn, pc),
        if pre {
            format!("b {sign} {offset}")
        } else {
            "b".into()
        }
    );
    let update = if writeback && rn != 15 {
        format!("c->r[{rn}] = b {sign} {offset}; ")
    } else {
        String::new()
    };
    (head, update)
}

fn list(mask: u32) -> impl Iterator<Item = u32> {
    (0..16).filter(move |n| mask >> n & 1 != 0)
}

struct Builder {
    insn: Insn,
}

impl Builder {
    fn new(len: u32, mnemonic: &'static str) -> Builder {
        Builder {
            insn: Insn {
                len,
                mnemonic,
                cond: None,
                text: String::new(),
                flow: Flow::Next,
                literal: None,
                links_next: false,
                popped: 0,
                branch_reg: None,
                literal_reg: None,
            },
        }
    }
    fn text(mut self, text: impl AsRef<str>) -> Builder {
        self.insn.text.push_str(text.as_ref());
        self
    }
    fn flow(mut self, flow: Flow) -> Builder {
        self.insn.flow = flow;
        self
    }
    fn done(self) -> Insn {
        self.insn
    }
}

fn unsupported(len: u32, addr: u32, word: u32) -> Insn {
    Builder::new(len, "unsupported")
        .text(format!("arm_unsupported(c, {addr:#x}, {word:#x}); return;"))
        .flow(Flow::Stop)
        .done()
}

/// Shifter operand of a data-processing instruction: (value expression, carry-out statement or
/// none). With `carry`, the carry out goes to the local `cy`.
fn shifter(word: u32, addr: u32, carry: bool) -> (String, Option<String>) {
    if word >> 25 & 1 != 0 {
        let rotate = (word >> 8 & 0xF) * 2;
        let value = (word & 0xFF).rotate_right(rotate);
        let out = (carry && rotate != 0).then(|| format!("cy = {};", value >> 31));
        return (format!("{value:#x}u"), out);
    }
    let rm = word & 0xF;
    let kind = word >> 5 & 3;
    if word >> 4 & 1 != 0 {
        // Register-specified shift: PC reads as the address + 12.
        let value = reg(rm, addr.wrapping_add(12));
        let amount = format!("({} & 0xFF)", reg(word >> 8 & 0xF, addr.wrapping_add(12)));
        let name = ["lsl", "lsr", "asr", "ror"][kind as usize];
        return if carry {
            (format!("arm_{name}_c({value}, {amount}, &cy)"), None)
        } else {
            (format!("arm_{name}({value}, {amount})"), None)
        };
    }
    let value = reg(rm, addr.wrapping_add(8));
    let amount = word >> 7 & 0x1F;
    // An immediate LSR or ASR of 0 means 32.
    let wide = if amount == 0 { 32 } else { amount };
    match (kind, amount) {
        (0, 0) => (value, None),
        (0, n) if carry => (format!("arm_lsl_c({value}, {n}, &cy)"), None),
        (0, n) => (format!("({value} << {n})"), None),
        (1, _) if carry => (format!("arm_lsr_c({value}, {wide}, &cy)"), None),
        (1, 0) => ("0u".into(), None),
        (1, n) => (format!("({value} >> {n})"), None),
        (2, _) if carry => (format!("arm_asr_c({value}, {wide}, &cy)"), None),
        (2, _) => (format!("arm_asr({value}, {wide})"), None),
        (3, 0) if carry => (format!("arm_rrx_c({value}, c->c, &cy)"), None),
        (3, 0) => (format!("({value} >> 1 | c->c << 31)"), None),
        (3, n) if carry => (format!("arm_ror_c({value}, {n}, &cy)"), None),
        (3, n) => (format!("arm_ror({value}, {n})"), None),
        _ => unreachable!(),
    }
}

/// The C expressions of the ALU operation `op` on `a` and `b`: one that also sets the flags if `set`,
/// and one that never does.
fn alu(op: u32, a: &str, b: &str, set: bool) -> (String, String) {
    let logical = |expr: String| {
        if set {
            (format!("arm_logic(c, {expr}, cy)"), expr)
        } else {
            (expr.clone(), expr)
        }
    };
    let arith = |a: &str, b: String, carry: &str, plain: String| {
        if set {
            (format!("arm_add(c, {a}, {b}, {carry})"), plain)
        } else {
            (plain.clone(), plain)
        }
    };
    match op {
        0x0 | 0x8 => logical(format!("({a} & {b})")),
        0x1 | 0x9 => logical(format!("({a} ^ {b})")),
        0x2 | 0xA => arith(a, format!("~({b})"), "1", format!("({a} - {b})")),
        0x3 => arith(b, format!("~({a})"), "1", format!("({b} - {a})")),
        0x4 | 0xB => arith(a, b.to_string(), "0", format!("({a} + {b})")),
        0x5 => arith(a, b.to_string(), "c->c", format!("({a} + {b} + c->c)")),
        0x6 => arith(a, format!("~({b})"), "c->c", format!("({a} - {b} - !c->c)")),
        0x7 => arith(b, format!("~({a})"), "c->c", format!("({b} - {a} - !c->c)")),
        0xC => logical(format!("({a} | {b})")),
        0xD => logical(b.to_string()),
        0xE => logical(format!("({a} & ~({b}))")),
        0xF => logical(format!("~({b})")),
        _ => unreachable!(),
    }
}

const DP_NAMES: [&str; 16] = [
    "and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc", "tst", "teq", "cmp", "cmn", "orr",
    "mov", "bic", "mvn",
];

fn data_processing(word: u32, addr: u32) -> Insn {
    let op = word >> 21 & 0xF;
    let set = word >> 20 & 1 != 0;
    let rn = word >> 16 & 0xF;
    let rd = word >> 12 & 0xF;
    let immediate = word >> 25 & 1 != 0;
    let compare = (0x8..=0xB).contains(&op);
    let logical = matches!(op, 0x0 | 0x1 | 0x8 | 0x9 | 0xC | 0xD | 0xE | 0xF);
    let carry = set && logical;
    let (operand, carry_out) = shifter(word, addr, carry);
    let register_shift = !immediate && word >> 4 & 1 != 0;
    let a = reg(rn, addr.wrapping_add(if register_shift { 12 } else { 8 }));
    let mut b = Builder::new(4, DP_NAMES[op as usize]);
    let mut text = String::new();
    if carry {
        text.push_str("uint32_t cy = c->c; ");
    }
    let operand = if carry && carry_out.is_none() && operand.contains("&cy") {
        // Evaluate the shift (and its carry) before the operation reads cy.
        text.push_str(&format!("uint32_t o = {operand}; "));
        "o".to_string()
    } else {
        operand
    };
    if let Some(out) = carry_out {
        text.push_str(&out);
        text.push(' ');
    }
    let (expr, plain) = alu(op, &a, &operand, set);
    if compare {
        // Flags only; the S bit is always set here.
        text.push_str(&format!("{expr};"));
        return b.text(text).done();
    }
    if rd == 15 {
        if set {
            return unsupported(4, addr, word);
        }
        // A write to PC without interworking. `mov pc, lr` returns.
        if op == 0xD && !immediate && word & 0xFF0 == 0 && word & 0xF == 14 {
            return b.text("t = c->r[14];").flow(Flow::Return).done();
        }
        text.push_str(&format!("t = {plain};"));
        return b
            .text(text)
            .flow(Flow::Indirect { interworks: false })
            .done();
    }
    if op == 0xD && !immediate && word & 0xFFF == 0xF && rd == 14 && !set {
        b.insn.links_next = true;
    }
    text.push_str(&format!("c->r[{rd}] = {expr};"));
    b.text(text).done()
}

fn multiply(word: u32) -> Insn {
    let set = word >> 20 & 1 != 0;
    let rd = word >> 16 & 0xF;
    let rn = word >> 12 & 0xF;
    let rs = word >> 8 & 0xF;
    let rm = word & 0xF;
    if word >> 23 & 1 == 0 {
        let accumulate = word >> 21 & 1 != 0;
        let mut text = format!(
            "c->r[{rd}] = c->r[{rm}] * c->r[{rs}]{};",
            if accumulate {
                format!(" + c->r[{rn}]")
            } else {
                String::new()
            }
        );
        if set {
            text.push_str(&format!(" arm_nz(c, c->r[{rd}]);"));
        }
        return Builder::new(4, if accumulate { "mla" } else { "mul" })
            .text(text)
            .done();
    }
    let signed = word >> 22 & 1 != 0;
    let accumulate = word >> 21 & 1 != 0;
    let (hi, lo) = (rd, rn);
    let product = if signed {
        format!("(uint64_t)((int64_t)(int32_t)c->r[{rm}] * (int32_t)c->r[{rs}])")
    } else {
        format!("((uint64_t)c->r[{rm}] * c->r[{rs}])")
    };
    let mut text = format!(
        "uint64_t p = {product}{}; c->r[{lo}] = (uint32_t)p; c->r[{hi}] = (uint32_t)(p >> 32);",
        if accumulate {
            format!(" + ((uint64_t)c->r[{hi}] << 32 | c->r[{lo}])")
        } else {
            String::new()
        }
    );
    if set {
        text.push_str(" c->n = (uint32_t)(p >> 63); c->z = p == 0;");
    }
    let name = match (signed, accumulate) {
        (false, false) => "umull",
        (false, true) => "umlal",
        (true, false) => "smull",
        (true, true) => "smlal",
    };
    Builder::new(4, name).text(text).done()
}

/// LDRH, STRH, LDRSB, LDRSH, LDRD and STRD.
fn extra_load_store(word: u32, addr: u32) -> Insn {
    let pre = word >> 24 & 1 != 0;
    let up = word >> 23 & 1 != 0;
    let immediate = word >> 22 & 1 != 0;
    let writeback = word >> 21 & 1 != 0 || !pre;
    let load = word >> 20 & 1 != 0;
    let rn = word >> 16 & 0xF;
    let rd = word >> 12 & 0xF;
    let kind = word >> 5 & 3;
    let pc = addr.wrapping_add(8);
    let offset = if immediate {
        format!("{:#x}u", (word >> 4 & 0xF0) | (word & 0xF))
    } else {
        reg(word & 0xF, pc)
    };
    let (mut text, update) = address(rn, pc, pre, up, &offset, writeback);
    let name;
    match (load, kind) {
        (true, 1) | (true, 2) | (true, 3) => {
            let value = match kind {
                1 => "ild16(a)",
                2 => "(uint32_t)(int32_t)(int8_t)ild8(a)",
                _ => "(uint32_t)(int32_t)(int16_t)ild16(a)",
            };
            name = ["", "ldrh", "ldrsb", "ldrsh"][kind as usize];
            if rd == 15 {
                return unsupported(4, addr, word);
            }
            text.push_str(&format!("uint32_t v = {value}; "));
            text.push_str(&update);
            text.push_str(&format!("c->r[{rd}] = v;"));
        }
        (false, 1) => {
            name = "strh";
            text.push_str(&format!("ist16(a, {}); ", reg(rd, addr.wrapping_add(12))));
            text.push_str(&update);
        }
        (false, 2) => {
            name = "ldrd";
            if rd & 1 != 0 || rd == 14 {
                return unsupported(4, addr, word);
            }
            text.push_str("uint32_t v0 = ild32(a), v1 = ild32(a + 4); ");
            text.push_str(&update);
            text.push_str(&format!("c->r[{rd}] = v0; c->r[{}] = v1;", rd + 1));
        }
        (false, 3) => {
            name = "strd";
            if rd & 1 != 0 || rd == 14 {
                return unsupported(4, addr, word);
            }
            text.push_str(&format!(
                "ist32(a, c->r[{rd}]); ist32(a + 4, c->r[{}]); ",
                rd + 1
            ));
            text.push_str(&update);
        }
        _ => return unsupported(4, addr, word),
    }
    Builder::new(4, name).text(text.trim_end()).done()
}

fn load_store(word: u32, addr: u32, code: &dyn Code) -> Insn {
    let register = word >> 25 & 1 != 0;
    let pre = word >> 24 & 1 != 0;
    let up = word >> 23 & 1 != 0;
    let byte = word >> 22 & 1 != 0;
    let writeback = word >> 21 & 1 != 0 || !pre;
    let load = word >> 20 & 1 != 0;
    let rn = word >> 16 & 0xF;
    let rd = word >> 12 & 0xF;
    let pc = addr.wrapping_add(8);
    let name = match (load, byte) {
        (true, false) => "ldr",
        (true, true) => "ldrb",
        (false, false) => "str",
        (false, true) => "strb",
    };
    // A literal load from read-only code is a constant.
    if !register && rn == 15 && pre && !writeback && load && !byte {
        let at = if up {
            pc.wrapping_add(word & 0xFFF)
        } else {
            pc.wrapping_sub(word & 0xFFF)
        };
        if let Some(value) = code.code_word(at) {
            let mut b = Builder::new(4, name);
            b.insn.literal = Some(value);
            b.insn.literal_reg = Some(rd);
            if rd == 15 {
                return b
                    .text(format!("t = {value:#x}u;"))
                    .flow(Flow::Indirect { interworks: true })
                    .done();
            }
            return b.text(format!("c->r[{rd}] = {value:#x}u;")).done();
        }
    }
    let offset = if register {
        if word >> 4 & 1 != 0 {
            return unsupported(4, addr, word);
        }
        // Scaled register offset: an immediate shift of Rm, without carry.
        shifter(word & !0x0200_0000 & !0x10, addr, false).0
    } else {
        format!("{:#x}u", word & 0xFFF)
    };
    let (mut text, update) = address(rn, pc, pre, up, &offset, writeback);
    if load {
        text.push_str(&format!(
            "uint32_t v = {}; ",
            if byte { "ild8(a)" } else { "ild32(a)" }
        ));
        text.push_str(&update);
        if rd == 15 {
            text.push_str("t = v;");
            // `ldr pc, [sp], #4` pops the return address.
            let pops = rn == 13 && !pre && up && !register && word & 0xFFF == 4;
            let flow = if pops {
                Flow::Return
            } else {
                Flow::Indirect { interworks: true }
            };
            return Builder::new(4, name).text(text).flow(flow).done();
        }
        text.push_str(&format!("c->r[{rd}] = v;"));
        let mut b = Builder::new(4, name).text(text.trim_end());
        if rn == 13 && !pre && up && !register && word & 0xFFF == 4 {
            b.insn.popped = 1 << rd;
        }
        return b.done();
    }
    let value = reg(rd, addr.wrapping_add(12));
    text.push_str(&format!(
        "{}(a, {value}); ",
        if byte { "ist8" } else { "ist32" }
    ));
    text.push_str(&update);
    Builder::new(4, name).text(text.trim_end()).done()
}

fn block_transfer(word: u32, addr: u32) -> Insn {
    let pre = word >> 24 & 1 != 0;
    let up = word >> 23 & 1 != 0;
    let user = word >> 22 & 1 != 0;
    let writeback = word >> 21 & 1 != 0;
    let load = word >> 20 & 1 != 0;
    let rn = word >> 16 & 0xF;
    let mask = word & 0xFFFF;
    if mask == 0 || rn == 15 || (user && load && mask & 0x8000 != 0) {
        return unsupported(4, addr, word);
    }
    let count = mask.count_ones();
    let start = match (pre, up) {
        (false, true) => "b".to_string(),
        (true, true) => "b + 4".to_string(),
        (false, false) => format!("b - {}", 4 * count - 4),
        (true, false) => format!("b - {}", 4 * count),
    };
    let end = if up {
        format!("b + {}", 4 * count)
    } else {
        format!("b - {}", 4 * count)
    };
    let mut text = format!("uint32_t b = c->r[{rn}]; uint32_t a = {start}; ");
    let name;
    let mut flow = Flow::Next;
    if load {
        name = "ldm";
        for (n, r) in list(mask).enumerate() {
            text.push_str(&format!("{} = ild32(a + {}); ", load_target(r), 4 * n));
        }
        if writeback && mask >> rn & 1 == 0 {
            text.push_str(&format!("c->r[{rn}] = {end}; "));
        }
        // A pop, or an APCS frame epilogue (`ldmdb fp, {.., sp, pc}`), which restores sp with pc.
        if mask & 0x8000 != 0 {
            let returns = rn == 13 && writeback && up && !pre || mask & 0x2000 != 0;
            flow = if returns {
                Flow::Return
            } else {
                Flow::Indirect { interworks: true }
            };
        }
    } else {
        name = "stm";
        for (n, r) in list(mask).enumerate() {
            text.push_str(&format!(
                "ist32(a + {}, {}); ",
                4 * n,
                reg(r, addr.wrapping_add(12))
            ));
        }
        if writeback {
            text.push_str(&format!("c->r[{rn}] = {end}; "));
        }
    }
    let mut b = Builder::new(4, name).text(text.trim_end()).flow(flow);
    if load && rn == 13 && writeback && up && !pre {
        b.insn.popped = mask & 0x7FFF;
    }
    b.done()
}

/// The v5TE signed multiplies (SMLAxy, SMLAWy, SMULWy, SMLALxy, SMULxy).
fn dsp_multiply(word: u32) -> Insn {
    let rd = word >> 16 & 0xF;
    let rn = word >> 12 & 0xF;
    let rs = word >> 8 & 0xF;
    let rm = word & 0xF;
    let x = word >> 5 & 1;
    let y = word >> 6 & 1;
    let half = |r: u32, top: u32| format!("(int32_t)(int16_t)(c->r[{r}] >> {})", top * 16);
    match word >> 21 & 3 {
        0 => {
            let text = format!(
                "int32_t p = {} * {}; c->r[{rd}] = arm_qadd_flag(c, p, (int32_t)c->r[{rn}]);",
                half(rm, x),
                half(rs, y)
            );
            Builder::new(4, "smla").text(text).done()
        }
        1 => {
            let product = format!(
                "(int32_t)(((int64_t)(int32_t)c->r[{rm}] * {}) >> 16)",
                half(rs, y)
            );
            if x == 0 {
                let text =
                    format!("c->r[{rd}] = arm_qadd_flag(c, {product}, (int32_t)c->r[{rn}]);");
                Builder::new(4, "smlaw").text(text).done()
            } else {
                Builder::new(4, "smulw")
                    .text(format!("c->r[{rd}] = (uint32_t){product};"))
                    .done()
            }
        }
        2 => {
            let (hi, lo) = (rd, rn);
            let text = format!(
                "int64_t p = (int64_t)({} * {}) + (int64_t)((uint64_t)c->r[{hi}] << 32 | c->r[{lo}]); c->r[{lo}] = (uint32_t)p; c->r[{hi}] = (uint32_t)((uint64_t)p >> 32);",
                half(rm, x),
                half(rs, y)
            );
            Builder::new(4, "smlal").text(text).done()
        }
        _ => {
            let text = format!(
                "c->r[{rd}] = (uint32_t)({} * {});",
                half(rm, x),
                half(rs, y)
            );
            Builder::new(4, "smul").text(text).done()
        }
    }
}

/// Miscellaneous instructions in the data-processing space with opcode 10xx and S clear.
fn misc(word: u32, addr: u32) -> Option<Insn> {
    if word & 0x0FBF_0FFF == 0x010F_0000 {
        let rd = word >> 12 & 0xF;
        if word >> 22 & 1 != 0 {
            return Some(unsupported(4, addr, word));
        }
        return Some(
            Builder::new(4, "mrs")
                .text(format!("c->r[{rd}] = arm_cpsr(c);"))
                .done(),
        );
    }
    if word & 0x0FB0_FFF0 == 0x0120_F000 {
        if word >> 22 & 1 != 0 {
            return Some(unsupported(4, addr, word));
        }
        let fields = word >> 16 & 0xF;
        let text = if fields & 8 != 0 {
            format!("arm_set_flags(c, c->r[{}]);", word & 0xF)
        } else {
            String::new()
        };
        return Some(Builder::new(4, "msr").text(text).done());
    }
    if word & 0x0FFF_FFF0 == 0x012F_FF10 {
        let rm = word & 0xF;
        let mut b = Builder::new(4, "bx");
        b.insn.branch_reg = Some(rm);
        return Some(if rm == 14 {
            b.text("t = c->r[14];").flow(Flow::Return).done()
        } else {
            b.text(format!("t = {};", reg(rm, addr.wrapping_add(8))))
                .flow(Flow::Indirect { interworks: true })
                .done()
        });
    }
    if word & 0x0FFF_FFF0 == 0x012F_FF30 {
        let rm = word & 0xF;
        return Some(
            Builder::new(4, "blx")
                .text(format!("t = {};", reg(rm, addr.wrapping_add(8))))
                .flow(Flow::IndirectCall)
                .done(),
        );
    }
    if word & 0x0FFF_0FF0 == 0x016F_0F10 {
        let text = format!(
            "c->r[{}] = arm_clz(c->r[{}]);",
            word >> 12 & 0xF,
            word & 0xF
        );
        return Some(Builder::new(4, "clz").text(text).done());
    }
    if word & 0x0F90_00F0 == 0x0100_0050 {
        let (rd, rn, rm) = (word >> 12 & 0xF, word >> 16 & 0xF, word & 0xF);
        let op = word >> 21 & 3;
        let doubled = if op >= 2 {
            format!("arm_qadd_sat(c, (int32_t)c->r[{rn}], (int32_t)c->r[{rn}])")
        } else {
            format!("(int32_t)c->r[{rn}]")
        };
        let expr = if op & 1 == 0 {
            format!("arm_qadd_sat(c, (int32_t)c->r[{rm}], {doubled})")
        } else {
            format!("arm_qsub_sat(c, (int32_t)c->r[{rm}], {doubled})")
        };
        let name = ["qadd", "qsub", "qdadd", "qdsub"][op as usize];
        return Some(
            Builder::new(4, name)
                .text(format!("c->r[{rd}] = (uint32_t){expr};"))
                .done(),
        );
    }
    if word & 0x0F90_0090 == 0x0100_0080 {
        return Some(dsp_multiply(word));
    }
    None
}

/// The ARM instruction `word` at `addr`.
pub fn arm(word: u32, addr: u32, code: &dyn Code) -> Insn {
    let cond = word >> 28;
    if cond == 0xF {
        // Unconditional space: BLX (immediate) and PLD.
        if word >> 25 & 7 == 5 {
            let target = addr
                .wrapping_add(8)
                .wrapping_add(sext(word & 0xFF_FFFF, 24) << 2)
                .wrapping_add(word >> 23 & 2);
            return Builder::new(4, "blx").flow(Flow::Call(target | 1)).done();
        }
        if word & 0x0D70_F000 == 0x0550_F000 {
            return Builder::new(4, "pld").done();
        }
        return unsupported(4, addr, word);
    }
    // IOSU's syscalls are permanently undefined instructions with the number in bits 8-15.
    if word & 0xFFF0_00FF == 0xE7F0_00F0 {
        let number = word >> 8 & 0xFFF;
        return Builder::new(4, "udf")
            .text(format!("ios_syscall(c, {number:#x});"))
            .done();
    }
    let mut insn = match word >> 25 & 7 {
        0 => {
            if word & 0x0FC0_00F0 == 0x0000_0090 || word & 0x0F80_00F0 == 0x0080_0090 {
                multiply(word)
            } else if word & 0x0FB0_0FF0 == 0x0100_0090 {
                let byte = word >> 22 & 1 != 0;
                let (rn, rd, rm) = (word >> 16 & 0xF, word >> 12 & 0xF, word & 0xF);
                let (load, store) = if byte {
                    ("ild8", "ist8")
                } else {
                    ("ild32", "ist32")
                };
                let text = format!(
                    "uint32_t a = c->r[{rn}], v = {load}(a); {store}(a, c->r[{rm}]); c->r[{rd}] = v;"
                );
                Builder::new(4, if byte { "swpb" } else { "swp" })
                    .text(text)
                    .done()
            } else if word & 0x90 == 0x90 && word & 0x60 != 0 {
                extra_load_store(word, addr)
            } else if word & 0x0190_0000 == 0x0100_0000 {
                misc(word, addr).unwrap_or_else(|| unsupported(4, addr, word))
            } else {
                data_processing(word, addr)
            }
        }
        1 => {
            if word & 0x0190_0000 == 0x0100_0000 {
                if word & 0x0FB0_F000 == 0x0320_F000 {
                    let fields = word >> 16 & 0xF;
                    let value = (word & 0xFF).rotate_right((word >> 8 & 0xF) * 2);
                    let text = if fields & 8 != 0 && word >> 22 & 1 == 0 {
                        format!("arm_set_flags(c, {value:#x}u);")
                    } else {
                        String::new()
                    };
                    Builder::new(4, "msr").text(text).done()
                } else {
                    unsupported(4, addr, word)
                }
            } else {
                data_processing(word, addr)
            }
        }
        2 | 3 => load_store(word, addr, code),
        4 => block_transfer(word, addr),
        5 => {
            let target = addr
                .wrapping_add(8)
                .wrapping_add(sext(word & 0xFF_FFFF, 24) << 2);
            if word >> 24 & 1 != 0 {
                Builder::new(4, "bl").flow(Flow::Call(target)).done()
            } else {
                Builder::new(4, "b").flow(Flow::Jump(target)).done()
            }
        }
        _ => unsupported(4, addr, word),
    };
    if cond != 0xE {
        insn.cond = CONDS[cond as usize];
        insn.flow = match insn.flow {
            Flow::Jump(t) => Flow::CondJump(t),
            Flow::Call(t) => Flow::CondCall(t),
            Flow::Return => Flow::CondReturn,
            Flow::Indirect { interworks } => Flow::CondIndirect { interworks },
            Flow::IndirectCall => Flow::CondIndirectCall,
            other => other,
        };
        // A conditional instruction the translator does not handle reports itself only when it
        // runs; the code after it stays reachable.
        if insn.flow == Flow::Stop {
            insn.flow = Flow::Next;
        }
    }
    insn
}

/// Thumb ALU operations (format 4), on low registers `rd` and `rm`.
fn thumb_alu(op: u32, rd: u32, rm: u32) -> Insn {
    let (d, m) = (format!("c->r[{rd}]"), format!("c->r[{rm}]"));
    let (name, text) = match op {
        0x0 => ("and", format!("{d} = {d} & {m}; arm_nz(c, {d});")),
        0x1 => ("eor", format!("{d} = {d} ^ {m}; arm_nz(c, {d});")),
        0x2 => (
            "lsl",
            format!(
                "uint32_t cy = c->c; {d} = arm_lsl_c({d}, {m} & 0xFF, &cy); c->c = cy; arm_nz(c, {d});"
            ),
        ),
        0x3 => (
            "lsr",
            format!(
                "uint32_t cy = c->c; {d} = arm_lsr_c({d}, {m} & 0xFF, &cy); c->c = cy; arm_nz(c, {d});"
            ),
        ),
        0x4 => (
            "asr",
            format!(
                "uint32_t cy = c->c; {d} = arm_asr_c({d}, {m} & 0xFF, &cy); c->c = cy; arm_nz(c, {d});"
            ),
        ),
        0x5 => ("adc", format!("{d} = arm_add(c, {d}, {m}, c->c);")),
        0x6 => ("sbc", format!("{d} = arm_add(c, {d}, ~{m}, c->c);")),
        0x7 => (
            "ror",
            format!(
                "uint32_t cy = c->c; {d} = arm_ror_c({d}, {m} & 0xFF, &cy); c->c = cy; arm_nz(c, {d});"
            ),
        ),
        0x8 => ("tst", format!("arm_nz(c, {d} & {m});")),
        0x9 => ("rsb", format!("{d} = arm_add(c, 0, ~{m}, 1);")),
        0xA => ("cmp", format!("arm_add(c, {d}, ~{m}, 1);")),
        0xB => ("cmn", format!("arm_add(c, {d}, {m}, 0);")),
        0xC => ("orr", format!("{d} = {d} | {m}; arm_nz(c, {d});")),
        0xD => ("mul", format!("{d} = {d} * {m}; arm_nz(c, {d});")),
        0xE => ("bic", format!("{d} = {d} & ~{m}; arm_nz(c, {d});")),
        _ => ("mvn", format!("{d} = ~{m}; arm_nz(c, {d});")),
    };
    Builder::new(2, name).text(text).done()
}

/// The Thumb instruction at `addr`: `half`, and `next` the halfword after it, for BL and BLX.
pub fn thumb(half: u32, next: Option<u32>, addr: u32, code: &dyn Code) -> Insn {
    let pc = addr.wrapping_add(4);
    let lo = |shift: u32| half >> shift & 7;
    match half >> 11 {
        0x00..=0x02 => {
            let (rd, rm, amount) = (lo(0), lo(3), half >> 6 & 0x1F);
            let m = format!("c->r[{rm}]");
            // An LSR or ASR of 0 means 32.
            let wide = if amount == 0 { 32 } else { amount };
            let (name, expr) = match (half >> 11, amount) {
                (0, 0) => ("mov", m.clone()),
                (0, n) => ("lsl", format!("arm_lsl_c({m}, {n}, &cy)")),
                (1, _) => ("lsr", format!("arm_lsr_c({m}, {wide}, &cy)")),
                (_, _) => ("asr", format!("arm_asr_c({m}, {wide}, &cy)")),
            };
            let text = format!(
                "uint32_t cy = c->c; c->r[{rd}] = {expr}; c->c = cy; arm_nz(c, c->r[{rd}]);"
            );
            Builder::new(2, name).text(text).done()
        }
        0x03 => {
            let (rd, rn) = (lo(0), lo(3));
            let operand = if half >> 10 & 1 != 0 {
                format!("{}u", half >> 6 & 7)
            } else {
                format!("c->r[{}]", half >> 6 & 7)
            };
            let (name, text) = if half >> 9 & 1 != 0 {
                (
                    "sub",
                    format!("c->r[{rd}] = arm_add(c, c->r[{rn}], ~{operand}, 1);"),
                )
            } else {
                (
                    "add",
                    format!("c->r[{rd}] = arm_add(c, c->r[{rn}], {operand}, 0);"),
                )
            };
            Builder::new(2, name).text(text).done()
        }
        0x04..=0x07 => {
            let (rd, imm) = (lo(8), half & 0xFF);
            let (name, text) = match half >> 11 & 3 {
                0 => ("mov", format!("c->r[{rd}] = {imm}u; arm_nz(c, {imm}u);")),
                1 => ("cmp", format!("arm_add(c, c->r[{rd}], ~{imm}u, 1);")),
                2 => (
                    "add",
                    format!("c->r[{rd}] = arm_add(c, c->r[{rd}], {imm}u, 0);"),
                ),
                _ => (
                    "sub",
                    format!("c->r[{rd}] = arm_add(c, c->r[{rd}], ~{imm}u, 1);"),
                ),
            };
            Builder::new(2, name).text(text).done()
        }
        0x08 => {
            if half >> 10 & 1 == 0 {
                return thumb_alu(half >> 6 & 0xF, lo(0), lo(3));
            }
            // High register operations and BX/BLX.
            let op = half >> 8 & 3;
            let rd = (half & 7) | (half >> 4 & 8);
            let rm = half >> 3 & 0xF;
            let m = reg(rm, pc);
            match op {
                0 => {
                    if rd == 15 {
                        return Builder::new(2, "add")
                            .text(format!("t = {pc:#x}u + {m};"))
                            .flow(Flow::Indirect { interworks: false })
                            .done();
                    }
                    Builder::new(2, "add")
                        .text(format!("c->r[{rd}] = {} + {m};", reg(rd, pc)))
                        .done()
                }
                1 => Builder::new(2, "cmp")
                    .text(format!("arm_add(c, {}, ~{m}, 1);", reg(rd, pc)))
                    .done(),
                2 => {
                    if rd == 15 {
                        return if rm == 14 {
                            Builder::new(2, "mov")
                                .text("t = c->r[14] | 1;")
                                .flow(Flow::Return)
                                .done()
                        } else {
                            Builder::new(2, "mov")
                                .text(format!("t = {m};"))
                                .flow(Flow::Indirect { interworks: false })
                                .done()
                        };
                    }
                    let mut b = Builder::new(2, "mov").text(format!("c->r[{rd}] = {m};"));
                    b.insn.links_next = rd == 14 && rm == 15;
                    b.done()
                }
                _ => {
                    if half >> 7 & 1 != 0 {
                        return Builder::new(2, "blx")
                            .text(format!("t = {m};"))
                            .flow(Flow::IndirectCall)
                            .done();
                    }
                    if rm == 14 {
                        return Builder::new(2, "bx")
                            .text("t = c->r[14];")
                            .flow(Flow::Return)
                            .done();
                    }
                    if rm == 15 {
                        // `bx pc` continues in ARM state at the next word: an interworking veneer.
                        return Builder::new(2, "bx").flow(Flow::Jump(pc & !3)).done();
                    }
                    let mut b = Builder::new(2, "bx")
                        .text(format!("t = {m};"))
                        .flow(Flow::Indirect { interworks: true });
                    b.insn.branch_reg = Some(rm);
                    b.done()
                }
            }
        }
        0x09 => {
            let at = (pc & !3).wrapping_add((half & 0xFF) * 4);
            let rd = lo(8);
            let mut b = Builder::new(2, "ldr");
            match code.code_word(at) {
                Some(value) => {
                    b.insn.literal = Some(value);
                    b.insn.literal_reg = Some(rd);
                    b.text(format!("c->r[{rd}] = {value:#x}u;")).done()
                }
                None => b.text(format!("c->r[{rd}] = ild32({at:#x}u);")).done(),
            }
        }
        0x0A | 0x0B => {
            let (rd, rn, rm) = (lo(0), lo(3), lo(6));
            let a = format!("uint32_t a = c->r[{rn}] + c->r[{rm}]; ");
            let (name, text) = match half >> 9 & 7 {
                0 => ("str", format!("ist32(a, c->r[{rd}]);")),
                1 => ("strh", format!("ist16(a, c->r[{rd}]);")),
                2 => ("strb", format!("ist8(a, c->r[{rd}]);")),
                3 => (
                    "ldrsb",
                    format!("c->r[{rd}] = (uint32_t)(int32_t)(int8_t)ild8(a);"),
                ),
                4 => ("ldr", format!("c->r[{rd}] = ild32(a);")),
                5 => ("ldrh", format!("c->r[{rd}] = ild16(a);")),
                6 => ("ldrb", format!("c->r[{rd}] = ild8(a);")),
                _ => (
                    "ldrsh",
                    format!("c->r[{rd}] = (uint32_t)(int32_t)(int16_t)ild16(a);"),
                ),
            };
            Builder::new(2, name).text(format!("{a}{text}")).done()
        }
        0x0C..=0x11 => {
            let (rd, rn, imm) = (lo(0), lo(3), half >> 6 & 0x1F);
            let (name, text) = match half >> 11 {
                0x0C => (
                    "str",
                    format!("ist32(c->r[{rn}] + {}u, c->r[{rd}]);", imm * 4),
                ),
                0x0D => (
                    "ldr",
                    format!("c->r[{rd}] = ild32(c->r[{rn}] + {}u);", imm * 4),
                ),
                0x0E => ("strb", format!("ist8(c->r[{rn}] + {imm}u, c->r[{rd}]);")),
                0x0F => ("ldrb", format!("c->r[{rd}] = ild8(c->r[{rn}] + {imm}u);")),
                0x10 => (
                    "strh",
                    format!("ist16(c->r[{rn}] + {}u, c->r[{rd}]);", imm * 2),
                ),
                _ => (
                    "ldrh",
                    format!("c->r[{rd}] = ild16(c->r[{rn}] + {}u);", imm * 2),
                ),
            };
            Builder::new(2, name).text(text).done()
        }
        0x12 | 0x13 => {
            let (rd, imm) = (lo(8), (half & 0xFF) * 4);
            if half >> 11 & 1 != 0 {
                Builder::new(2, "ldr")
                    .text(format!("c->r[{rd}] = ild32(c->r[13] + {imm}u);"))
                    .done()
            } else {
                Builder::new(2, "str")
                    .text(format!("ist32(c->r[13] + {imm}u, c->r[{rd}]);"))
                    .done()
            }
        }
        0x14 => Builder::new(2, "add")
            .text(format!(
                "c->r[{}] = {:#x}u;",
                lo(8),
                (pc & !3).wrapping_add((half & 0xFF) * 4)
            ))
            .done(),
        0x15 => Builder::new(2, "add")
            .text(format!(
                "c->r[{}] = c->r[13] + {}u;",
                lo(8),
                (half & 0xFF) * 4
            ))
            .done(),
        0x16 | 0x17 => match half >> 8 & 0xF {
            0x0 => {
                let imm = (half & 0x7F) * 4;
                let (name, sign) = if half >> 7 & 1 != 0 {
                    ("sub", "-")
                } else {
                    ("add", "+")
                };
                Builder::new(2, name)
                    .text(format!("c->r[13] = c->r[13] {sign} {imm}u;"))
                    .done()
            }
            0x4 | 0x5 => {
                let mask = (half & 0xFF) | (half >> 8 & 1) << 14;
                let count = mask.count_ones();
                let mut text = format!("uint32_t a = c->r[13] - {}u; ", 4 * count);
                for (n, r) in list(mask).enumerate() {
                    text.push_str(&format!("ist32(a + {}u, c->r[{r}]); ", 4 * n));
                }
                text.push_str("c->r[13] = a;");
                Builder::new(2, "push").text(text).done()
            }
            0xC | 0xD => {
                let mask = (half & 0xFF) | (half >> 8 & 1) << 15;
                let count = mask.count_ones();
                let mut text = String::from("uint32_t a = c->r[13]; ");
                for (n, r) in list(mask).enumerate() {
                    text.push_str(&format!("{} = ild32(a + {}u); ", load_target(r), 4 * n));
                }
                text.push_str(&format!("c->r[13] = a + {}u;", 4 * count));
                let flow = if mask & 0x8000 != 0 {
                    Flow::Return
                } else {
                    Flow::Next
                };
                let mut b = Builder::new(2, "pop").text(text).flow(flow);
                b.insn.popped = mask & 0x7FFF;
                b.done()
            }
            _ => unsupported(2, addr, half),
        },
        0x18 | 0x19 => {
            let (rn, mask) = (lo(8), half & 0xFF);
            if mask == 0 {
                return unsupported(2, addr, half);
            }
            let mut text = format!("uint32_t a = c->r[{rn}]; ");
            let load = half >> 11 & 1 != 0;
            for (n, r) in list(mask).enumerate() {
                if load {
                    text.push_str(&format!("c->r[{r}] = ild32(a + {}u); ", 4 * n));
                } else {
                    text.push_str(&format!("ist32(a + {}u, c->r[{r}]); ", 4 * n));
                }
            }
            if !load || mask >> rn & 1 == 0 {
                text.push_str(&format!("c->r[{rn}] = a + {}u;", 4 * mask.count_ones()));
            }
            Builder::new(2, if load { "ldm" } else { "stm" })
                .text(text.trim_end())
                .done()
        }
        0x1A | 0x1B => {
            let cond = half >> 8 & 0xF;
            // The kernel's SVC vector returns at once from `svc 0xAB`, ARM semihosting
            // (0x0812dd24); any other SVC stops the thread.
            if half == 0xDFAB {
                return Builder::new(2, "svc").done();
            }
            if cond >= 0xE {
                return unsupported(2, addr, half);
            }
            let target = pc.wrapping_add(sext(half & 0xFF, 8) << 1);
            let mut insn = Builder::new(2, "b").flow(Flow::CondJump(target | 1)).done();
            insn.cond = CONDS[cond as usize];
            insn
        }
        0x1C => Builder::new(2, "b")
            .flow(Flow::Jump(pc.wrapping_add(sext(half & 0x7FF, 11) << 1) | 1))
            .done(),
        0x1E => {
            let Some(second) = next.filter(|n| n >> 11 == 0x1F || n >> 11 == 0x1D) else {
                return unsupported(2, addr, half);
            };
            let offset = (sext(half & 0x7FF, 11) << 12).wrapping_add((second & 0x7FF) << 1);
            let target = pc.wrapping_add(offset);
            if second >> 11 == 0x1F {
                Builder::new(4, "bl").flow(Flow::Call(target | 1)).done()
            } else {
                Builder::new(4, "blx").flow(Flow::Call(target & !3)).done()
            }
        }
        _ => unsupported(2, addr, half),
    }
}

/// Writes C that runs `insn`'s condition around `body`.
pub fn guarded(insn: &Insn, body: &str) -> String {
    match insn.cond {
        Some(cond) => format!("if ({cond}) {{ {body} }}"),
        None if body.is_empty() => String::new(),
        None => format!("{{ {body} }}"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    struct NoCode;
    impl Code for NoCode {
        fn code_word(&self, _: u32) -> Option<u32> {
            None
        }
    }

    #[test]
    fn syscall_stubs_call_the_kernel() {
        let insn = arm(0xE7F0_33F0, 0x1000, &NoCode);
        assert_eq!(insn.text, "ios_syscall(c, 0x33);");
        assert_eq!(arm(0xE12F_FF1E, 0x1004, &NoCode).flow, Flow::Return);
    }

    #[test]
    fn branches_carry_their_mode() {
        // bl 0x2000 from 0x1000; blx to Thumb with the H bit.
        assert_eq!(arm(0xEB00_03FE, 0x1000, &NoCode).flow, Flow::Call(0x2000));
        assert_eq!(arm(0xFB00_03FE, 0x1000, &NoCode).flow, Flow::Call(0x2003));
        // Thumb bl and blx pairs: target 0x1004 + 0x1000.
        assert_eq!(
            thumb(0xF001, Some(0xF800), 0x1000, &NoCode).flow,
            Flow::Call(0x2005)
        );
        assert_eq!(
            thumb(0xF001, Some(0xE800), 0x1000, &NoCode).flow,
            Flow::Call(0x2004)
        );
        // bx pc in a veneer at 0x1002 continues in ARM at 0x1004.
        assert_eq!(
            thumb(0x4778, None, 0x1002, &NoCode).flow,
            Flow::Jump(0x1004)
        );
    }

    #[test]
    fn conditions_wrap_the_instruction() {
        // addne r0, r1, #1
        let insn = arm(0x1281_0001, 0, &NoCode);
        assert_eq!(insn.cond, Some("!c->z"));
        assert_eq!(insn.text, "c->r[0] = (c->r[1] + 0x1u);");
        // pop {r4, pc}
        assert_eq!(thumb(0xBD10, None, 0, &NoCode).flow, Flow::Return);
        // ldmfd sp!, {r4, pc}
        assert_eq!(arm(0xE8BD_8010, 0, &NoCode).flow, Flow::Return);
        // ldmdb fp, {r4-r11, sp, pc}
        assert_eq!(arm(0xE91B_AFF0, 0, &NoCode).flow, Flow::Return);
        // svc 0xAB
        assert_eq!(thumb(0xDFAB, None, 0, &NoCode).text, "");
        assert_eq!(thumb(0xDFAB, None, 0, &NoCode).flow, Flow::Next);
        // ldm r0, {r4, pc}
        assert_eq!(
            arm(0xE890_8010, 0, &NoCode).flow,
            Flow::Indirect { interworks: true }
        );
    }

    #[test]
    fn literal_loads_from_code_are_constants() {
        struct Literal;
        impl Code for Literal {
            fn code_word(&self, addr: u32) -> Option<u32> {
                (addr == 0x1010).then_some(0xE500_0001)
            }
        }
        // ldr r0, [pc, #8] at 0x1000 (ARM, pc = 0x1008) and ldr r1, [pc, #12] at 0x1002 (Thumb).
        let insn = arm(0xE59F_0008, 0x1000, &Literal);
        assert_eq!(
            (insn.text.as_str(), insn.literal),
            ("c->r[0] = 0xe5000001u;", Some(0xE500_0001))
        );
        assert_eq!(
            thumb(0x4903, None, 0x1002, &Literal).text,
            "c->r[1] = 0xe5000001u;"
        );
    }
}
