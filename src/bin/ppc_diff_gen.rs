//! Writes recompiled PowerPC instruction sequences as LLVM IR, and a C++ table of them with their machine
//! code, for differential comparison against an independent reference interpreter.

use rpxrecomp::cemu_patch::Patch;
use rpxrecomp::rpx::Rpx;
use rpxrecomp::{emit, emit_llvm};
use std::env;
use std::fmt::Write as _;
use std::fs;
use std::process::ExitCode;

const BLR: u32 = 0x4E80_0020;

const FLAG_NONE: u32 = 0;
const FLAG_FP_ARITH: u32 = 1 << 0;
const FLAG_FP_EXACT: u32 = 1 << 1;
const FLAG_MEM: u32 = 1 << 2;
const FLAG_SETJMP: u32 = 1 << 3;
const FLAG_FPSCR_LOOP: u32 = 1 << 4;
const FLAG_PSQ: u32 = 1 << 5;
const FLAG_SINGLE_IN: u32 = 1 << 6;

fn d_form(op: u32, d: u32, a: u32, imm: u32) -> u32 {
    (op << 26) | ((d & 31) << 21) | ((a & 31) << 16) | (imm & 0xFFFF)
}

fn x_form(op: u32, d: u32, a: u32, b: u32, xo: u32, rc: u32) -> u32 {
    (op << 26)
        | ((d & 31) << 21)
        | ((a & 31) << 16)
        | ((b & 31) << 11)
        | ((xo & 0x3FF) << 1)
        | (rc & 1)
}

fn xo_form(op: u32, d: u32, a: u32, b: u32, oe: u32, xo: u32, rc: u32) -> u32 {
    (op << 26)
        | ((d & 31) << 21)
        | ((a & 31) << 16)
        | ((b & 31) << 11)
        | ((oe & 1) << 10)
        | ((xo & 0x1FF) << 1)
        | (rc & 1)
}

fn m_form(op: u32, s: u32, a: u32, b: u32, mb: u32, me: u32, rc: u32) -> u32 {
    (op << 26)
        | ((s & 31) << 21)
        | ((a & 31) << 16)
        | ((b & 31) << 11)
        | ((mb & 31) << 6)
        | ((me & 31) << 1)
        | (rc & 1)
}

fn a_form(op: u32, d: u32, a: u32, b: u32, c: u32, xo: u32, rc: u32) -> u32 {
    (op << 26)
        | ((d & 31) << 21)
        | ((a & 31) << 16)
        | ((b & 31) << 11)
        | ((c & 31) << 6)
        | ((xo & 31) << 1)
        | (rc & 1)
}

fn psq_d(op: u32, d: u32, a: u32, w: u32, i: u32, disp: i32) -> u32 {
    (op << 26)
        | ((d & 31) << 21)
        | ((a & 31) << 16)
        | ((w & 1) << 15)
        | ((i & 7) << 12)
        | ((disp as u32) & 0xFFF)
}

fn psq_x(d: u32, a: u32, b: u32, w: u32, i: u32, xo: u32) -> u32 {
    (4 << 26)
        | ((d & 31) << 21)
        | ((a & 31) << 16)
        | ((b & 31) << 11)
        | ((w & 1) << 10)
        | ((i & 7) << 7)
        | ((xo & 63) << 1)
}

fn spr_insn(d: u32, spr: u32, xo: u32) -> u32 {
    let split = ((spr & 31) << 16) | (((spr >> 5) & 31) << 11);
    (31 << 26) | ((d & 31) << 21) | split | (xo << 1)
}

fn b_rel(bytes: i32, lk: u32) -> u32 {
    (18 << 26) | ((bytes as u32) & 0x03FF_FFFC) | (lk & 1)
}

fn bc_rel(bo: u32, bi: u32, bytes: i32, lk: u32) -> u32 {
    (16 << 26) | ((bo & 31) << 21) | ((bi & 31) << 16) | ((bytes as u32) & 0xFFFC) | (lk & 1)
}

fn mtfsf(fm: u32, b: u32, rc: u32) -> u32 {
    (63 << 26) | ((fm & 0xFF) << 17) | ((b & 31) << 11) | (711 << 1) | (rc & 1)
}

fn mtfsfi(crf: u32, imm: u32, rc: u32) -> u32 {
    (63 << 26) | ((crf & 7) << 23) | ((imm & 15) << 12) | (134 << 1) | (rc & 1)
}

fn mcrfs(crfd: u32, crfs: u32) -> u32 {
    (63 << 26) | ((crfd & 7) << 23) | ((crfs & 7) << 18) | (64 << 1)
}

fn mtcrf(crm: u32, s: u32) -> u32 {
    (31 << 26) | ((s & 31) << 21) | ((crm & 0xFF) << 12) | (144 << 1)
}

struct Case {
    name: String,
    base: u32,
    entry: u32,
    words: Vec<u32>,
    flags: u32,
}

struct Builder {
    next_base: u32,
    cases: Vec<Case>,
}

impl Builder {
    fn new() -> Self {
        Self {
            next_base: 0x0010_0000,
            cases: Vec::new(),
        }
    }

    fn add(&mut self, name: impl Into<String>, words: Vec<u32>, flags: u32) {
        let base = self.next_base;
        self.next_base += (words.len() as u32 * 4).next_multiple_of(0x1000);
        self.cases.push(Case {
            name: name.into(),
            base,
            entry: base,
            words,
            flags,
        });
    }

    /// A function that a Cemu patch writes, with the code that the patch adds on the next page.
    fn patched(&mut self, name: &str, source: &str, flags: u32) {
        let base = self.next_base;
        let mut modules = [(name.into(), Rpx::from_code(base, base, &[BLR; 0x400]))];
        let source = format!("[place]\nmoduleMatches=0\nbase={base:#x}\n{source}");
        Patch::parse(name, &source, &Default::default())
            .unwrap()
            .apply(&mut modules)
            .unwrap();
        let sections = &modules[0].1.sections;
        assert_eq!(sections[1].addr, base + 0x1000);
        let bytes = [&sections[0].data[..], &sections[1].data].concat();
        let words = bytes
            .chunks_exact(4)
            .map(|word| u32::from_be_bytes(word.try_into().unwrap()));
        self.add(name, words.collect(), flags);
    }

    fn single(&mut self, name: impl Into<String>, word: u32, flags: u32) {
        self.add(name, vec![word, BLR], flags);
    }
}

/// Alternate a normal return with a GCC EH return to a different instruction in the caller.
fn exception_words() -> Vec<u32> {
    vec![
        spr_insn(11, 8, 339), // 00: mflr r11
        b_rel(0x1c - 4, 1),   // 04: bl protected
        d_form(14, 3, 0, 10), // 08: normal return
        b_rel(8, 0),          // 0c: b done
        d_form(14, 3, 0, 20), // 10: landing pad
        spr_insn(11, 8, 467), // 14: mtlr r11
        BLR,
        d_form(28, 14, 9, 1),             // 1c: andi. r9,r14,1
        0x4D82_0020,                      // 20: beqlr
        spr_insn(9, 8, 339),              // 24: mflr r9
        d_form(14, 9, 9, 8),              // 28: return address + 8
        spr_insn(9, 8, 467),              // 2c: mtlr r9
        d_form(14, 1, 1, 0xFFE0),         // 30: addi r1,r1,-32
        d_form(14, 10, 0, 32),            // 34: li r10,32
        xo_form(31, 1, 1, 10, 0, 266, 0), // 38: add r1,r1,r10
        BLR,
    ]
}

fn put(buf: &mut [u32], byte_off: usize, insns: &[u32]) {
    buf[byte_off / 4..][..insns.len()].copy_from_slice(insns);
}

/// Enters a 32-byte frame.
fn prologue() -> [u32; 3] {
    [
        spr_insn(0, 8, 339),      // mflr r0
        d_form(36, 0, 1, 4),      // stw r0, 4(r1)
        d_form(37, 1, 1, 0xFFE0), // stwu r1, -32(r1)
    ]
}

fn epilogue() -> [u32; 4] {
    [
        d_form(14, 1, 1, 32), // addi r1, r1, 32
        d_form(32, 0, 1, 4),  // lwz r0, 4(r1)
        spr_insn(0, 8, 467),  // mtlr r0
        BLR,
    ]
}

/// Builds a synthetic multi-function setjmp/longjmp program.
/// Layout:
///   entry + 0x00: caller(r3=jb, r4=val, r5=throw_flag)
///   entry + 0x60: setjmp(r3=jb) -> saves lr, r1, r14, r15
///   entry + 0x80: thrower(r3=jb, r4=val) -> clobbers r14, r15, calls longjmp
///   entry + 0xC0: longjmp(r3=jb, r4=val) -> restores r14, r15, lr, r1, returns val in r3
fn setjmp_two_frame_words() -> Vec<u32> {
    let mut w = vec![0x6000_0000; 0x38];

    // caller at 0x00:
    // Save r3 (jb), r4 (val), r5 (flag) on stack, call setjmp(jb).
    // If setjmp returned != 0, jump to done (return that value in r3).
    // If flag == 0, return 0x1234 + r14. Else call thrower(jb, val).
    let mut caller = Vec::new();
    caller.extend_from_slice(&prologue()); // 0x00..0x0C
    caller.extend_from_slice(&[
        d_form(36, 3, 1, 8),          // 0x0C: stw r3, 8(r1)
        d_form(36, 4, 1, 12),         // 0x10: stw r4, 12(r1)
        d_form(36, 5, 1, 16),         // 0x14: stw r5, 16(r1)
        b_rel(0x60 - 0x18, 1),        // 0x18: bl setjmp (0x60)
        d_form(11, 0, 3, 0),          // 0x1C: cmpwi r3, 0
        bc_rel(4, 2, 0x44 - 0x20, 0), // 0x20: bne done (0x44)
        d_form(32, 5, 1, 16),         // 0x24: lwz r5, 16(r1)
        d_form(11, 0, 5, 0),          // 0x28: cmpwi r5, 0
        bc_rel(4, 2, 0x38 - 0x2C, 0), // 0x2C: bne do_throw (0x38)
        d_form(14, 3, 14, 0x1234),    // 0x30: addi r3, r14, 0x1234
        b_rel(0x44 - 0x34, 0),        // 0x34: b done (0x44)
        // 0x38 do_throw:
        d_form(32, 3, 1, 8),  // 0x38: lwz r3, 8(r1)
        d_form(32, 4, 1, 12), // 0x3C: lwz r4, 12(r1)
        b_rel(0x80 - 0x40, 1), // 0x40: bl thrower (0x80)
                              // 0x44 done:
    ]);
    caller.extend_from_slice(&epilogue()); // 0x44..0x54
    put(&mut w, 0x00, &caller);

    // setjmp at 0x60: leaf saving lr, r1, r14, r15 into r3[0..16], returning 0
    put(
        &mut w,
        0x60,
        &[
            spr_insn(0, 8, 339), // mflr r0
            d_form(36, 0, 3, 0), // stw r0, 0(r3)
            d_form(36, 1, 3, 4), // stw r1, 4(r3)
            d_form(36, 14, 3, 8),
            d_form(36, 15, 3, 12),
            d_form(14, 3, 0, 0), // li r3, 0
            BLR,
        ],
    );

    // thrower at 0x80: clobbers r14, r15, calls longjmp(r3, r4)
    let mut thrower = Vec::new();
    thrower.extend_from_slice(&prologue()); // 0x80..0x8C
    thrower.extend_from_slice(&[
        d_form(14, 14, 0, 0x7777), // 0x8C: li r14, 0x7777
        d_form(14, 15, 0, 0x6666), // 0x90: li r15, 0x6666
        b_rel(0xC0 - 0x94, 1),     // 0x94: bl longjmp (0xC0)
        d_form(14, 3, 0, 0x55),    // 0x98: unreachable sentinel
    ]);
    thrower.extend_from_slice(&epilogue());
    put(&mut w, 0x80, &thrower);

    // longjmp at 0xC0: restores r14, r15, lr, r1, mr r3, r4, blr
    put(
        &mut w,
        0xC0,
        &[
            d_form(32, 14, 3, 8),
            d_form(32, 15, 3, 12),
            d_form(32, 0, 3, 0),
            spr_insn(0, 8, 467),
            d_form(32, 1, 3, 4),
            x_form(31, 4, 3, 4, 444, 0), // mr r3, r4
            BLR,
        ],
    );
    w
}

/// 3-frame unwind: caller -> mid -> thrower -> longjmp, restoring r14..r17.
fn setjmp_three_frame_words() -> Vec<u32> {
    let mut w = vec![0x6000_0000; 0x50];

    // caller at 0x00
    let mut caller = Vec::new();
    caller.extend_from_slice(&prologue());
    caller.extend_from_slice(&[
        d_form(36, 3, 1, 8),          // 0x0C
        d_form(36, 4, 1, 12),         // 0x10
        b_rel(0x60 - 0x14, 1),        // 0x14: bl setjmp (0x60)
        d_form(11, 0, 3, 0),          // 0x18: cmpwi r3, 0
        bc_rel(4, 2, 0x2C - 0x1C, 0), // 0x1C: bne done (0x2C)
        d_form(32, 3, 1, 8),          // 0x20
        d_form(32, 4, 1, 12),         // 0x24
        b_rel(0x90 - 0x28, 1),        // 0x28: bl mid (0x90)
                                      // 0x2C done:
    ]);
    caller.extend_from_slice(&epilogue());
    put(&mut w, 0x00, &caller);

    // setjmp at 0x60
    put(
        &mut w,
        0x60,
        &[
            spr_insn(0, 8, 339),
            d_form(36, 0, 3, 0),
            d_form(36, 1, 3, 4),
            d_form(36, 14, 3, 8),
            d_form(36, 15, 3, 12),
            d_form(36, 16, 3, 16),
            d_form(36, 17, 3, 20),
            d_form(14, 3, 0, 0),
            BLR,
        ],
    );

    // mid at 0x90: clobbers r14 and r16, adjusts r4 by +1, calls thrower (0xC0)
    let mut mid = Vec::new();
    mid.extend_from_slice(&prologue()); // 0x90..0x9C
    mid.extend_from_slice(&[
        d_form(14, 14, 0, 0x1111), // 0x9C
        d_form(14, 16, 0, 0x3333), // 0xA0
        d_form(14, 4, 4, 1),       // 0xA4: addi r4, r4, 1
        b_rel(0xC0 - 0xA8, 1),     // 0xA8: bl thrower (0xC0)
    ]);
    mid.extend_from_slice(&epilogue());
    put(&mut w, 0x90, &mid);

    // thrower at 0xC0: clobbers r15, r17, calls longjmp (0x100)
    let mut thrower = Vec::new();
    thrower.extend_from_slice(&prologue()); // 0xC0..0xCC
    thrower.extend_from_slice(&[
        d_form(14, 15, 0, 0x2222), // 0xCC
        d_form(14, 17, 0, 0x4444), // 0xD0
        b_rel(0x100 - 0xD4, 1),    // 0xD4: bl longjmp (0x100)
    ]);
    thrower.extend_from_slice(&epilogue());
    put(&mut w, 0xC0, &thrower);

    // longjmp at 0x100
    put(
        &mut w,
        0x100,
        &[
            d_form(32, 14, 3, 8),
            d_form(32, 15, 3, 12),
            d_form(32, 16, 3, 16),
            d_form(32, 17, 3, 20),
            d_form(32, 0, 3, 0),
            spr_insn(0, 8, 467),
            d_form(32, 1, 3, 4),
            x_form(31, 4, 3, 4, 444, 0),
            BLR,
        ],
    );
    w
}

/// Repeated setjmp/longjmp at the same call site in a loop (r5 iterations, 0..=5).
/// Accumulates returned values in stack slot 20(r1) and returns the sum in r3.
fn setjmp_repeated_loop_words() -> Vec<u32> {
    let mut w = vec![0x6000_0000; 0x44];

    // 0x00: caller, 0xA0: setjmp, 0xC0: thrower, 0xE0: longjmp
    let mut caller = Vec::new();
    caller.extend_from_slice(&prologue()); // 0x00..0x0C
    caller.extend_from_slice(&[
        d_form(36, 3, 1, 8),  // 0x0C: jb
        d_form(36, 4, 1, 12), // 0x10: val
        d_form(36, 5, 1, 16), // 0x14: count
        d_form(14, 6, 0, 0),  // 0x18: li r6, 0
        d_form(36, 6, 1, 20), // 0x1C: acc = 0
        // 0x20 loop:
        d_form(32, 5, 1, 16),          // 0x20
        d_form(11, 0, 5, 0),           // 0x24: cmpwi r5, 0
        bc_rel(12, 2, 0x70 - 0x28, 0), // 0x28: beq finish (0x70)
        d_form(32, 3, 1, 8),           // 0x2C
        b_rel(0xA0 - 0x30, 1),         // 0x30: bl setjmp (0xA0)
        d_form(11, 0, 3, 0),           // 0x34: cmpwi r3, 0
        bc_rel(4, 2, 0x48 - 0x38, 0),  // 0x38: bne caught (0x48)
        d_form(32, 3, 1, 8),           // 0x3C
        d_form(32, 4, 1, 12),          // 0x40
        b_rel(0xC0 - 0x44, 1),         // 0x44: bl thrower (0xC0)
        // 0x48 caught:
        d_form(32, 6, 1, 20),            // 0x48
        xo_form(31, 6, 6, 3, 0, 266, 0), // 0x4C: add r6, r6, r3
        d_form(36, 6, 1, 20),            // 0x50
        d_form(32, 4, 1, 12),            // 0x54
        d_form(14, 4, 4, 3),             // 0x58
        d_form(36, 4, 1, 12),            // 0x5C
        d_form(32, 5, 1, 16),            // 0x60
        d_form(14, 5, 5, 0xFFFF),        // 0x64: addi r5, r5, -1
        d_form(36, 5, 1, 16),            // 0x68
        b_rel(0x20 - 0x6C, 0),           // 0x6C: b loop (0x20)
        // 0x70 finish:
        d_form(32, 3, 1, 20), // 0x70
    ]);
    caller.extend_from_slice(&epilogue()); // 0x74..0x84
    put(&mut w, 0x00, &caller);

    put(
        &mut w,
        0xA0,
        &[
            spr_insn(0, 8, 339),
            d_form(36, 0, 3, 0),
            d_form(36, 1, 3, 4),
            d_form(14, 3, 0, 0),
            BLR,
        ],
    );

    let mut thrower = Vec::new();
    thrower.extend_from_slice(&prologue()); // 0xC0..0xCC
    thrower.extend_from_slice(&[b_rel(0xE0 - 0xCC, 1)]); // 0xCC: bl longjmp (0xE0)
    thrower.extend_from_slice(&epilogue());
    put(&mut w, 0xC0, &thrower);

    put(
        &mut w,
        0xE0,
        &[
            d_form(32, 0, 3, 0),
            spr_insn(0, 8, 467),
            d_form(32, 1, 3, 4),
            x_form(31, 4, 3, 4, 444, 0),
            BLR,
        ],
    );
    w
}

/// Nested setjmp frames:
///   outer(r3=jb_outer, r4=jb_inner, r5=mode):
///     if setjmp(jb_outer) == 0:
///       r3 = inner(jb_outer, jb_inner, mode)
///       if mode == 0: longjmp(jb_outer, r3 + 100)
///     return r3
///   inner(r3=jb_outer, r4=jb_inner, r5=mode):
///     if setjmp(jb_inner) == 0:
///       if mode == 0: longjmp(jb_inner, 42)
///       else: longjmp(jb_outer, 99)
///     return r3 + 1
fn setjmp_nested_words() -> Vec<u32> {
    let mut w = vec![0x6000_0000; 0x58];

    // outer at 0x00
    let mut outer = Vec::new();
    outer.extend_from_slice(&prologue()); // 0x00..0x0C
    outer.extend_from_slice(&[
        d_form(36, 3, 1, 8),          // 0x0C: jb_outer
        d_form(36, 4, 1, 12),         // 0x10: jb_inner
        d_form(36, 5, 1, 16),         // 0x14: mode
        b_rel(0xD0 - 0x18, 1),        // 0x18: bl setjmp (0xD0)
        d_form(11, 0, 3, 0),          // 0x1C: cmpwi r3, 0
        bc_rel(4, 2, 0x40 - 0x20, 0), // 0x20: bne done (0x40)
        d_form(32, 3, 1, 8),          // 0x24
        d_form(32, 4, 1, 12),         // 0x28
        d_form(32, 5, 1, 16),         // 0x2C
        b_rel(0x60 - 0x30, 1),        // 0x30: bl inner (0x60)
        // returned from inner in mode == 0: now throw to jb_outer with r3 + 100
        d_form(14, 4, 3, 100), // 0x34: addi r4, r3, 100
        d_form(32, 3, 1, 8),   // 0x38: lwz r3, 8(r1)
        b_rel(0x100 - 0x3C, 1), // 0x3C: bl longjmp (0x100)
                               // 0x40 done:
    ]);
    outer.extend_from_slice(&epilogue()); // 0x40..0x50
    put(&mut w, 0x00, &outer);

    // inner at 0x60
    let mut inner = Vec::new();
    inner.extend_from_slice(&prologue()); // 0x60..0x6C
    inner.extend_from_slice(&[
        d_form(36, 3, 1, 8),          // 0x6C: jb_outer
        d_form(36, 4, 1, 12),         // 0x70: jb_inner
        d_form(36, 5, 1, 16),         // 0x74: mode
        x_form(31, 4, 3, 4, 444, 0),  // 0x78: mr r3, r4
        b_rel(0xD0 - 0x7C, 1),        // 0x7C: bl setjmp (0xD0)
        d_form(11, 0, 3, 0),          // 0x80: cmpwi r3, 0
        bc_rel(4, 2, 0xB0 - 0x84, 0), // 0x84: bne inner_caught (0xB0)
        d_form(32, 5, 1, 16),         // 0x88
        d_form(11, 0, 5, 0),          // 0x8C: cmpwi r5, 0
        bc_rel(4, 2, 0xA0 - 0x90, 0), // 0x90: bne skip_to_outer (0xA0)
        d_form(32, 3, 1, 12),         // 0x94: jb_inner
        d_form(14, 4, 0, 42),         // 0x98: li r4, 42
        b_rel(0x100 - 0x9C, 1),       // 0x9C: bl longjmp (0x100)
        // 0xA0 skip_to_outer:
        d_form(32, 3, 1, 8),    // 0xA0: jb_outer
        d_form(14, 4, 0, 99),   // 0xA4: li r4, 99
        b_rel(0x100 - 0xA8, 1), // 0xA8: bl longjmp (0x100)
        0x6000_0000,            // 0xAC: nop
        // 0xB0 inner_caught:
        d_form(14, 3, 3, 1), // 0xB0: addi r3, r3, 1
    ]);
    inner.extend_from_slice(&epilogue()); // 0xB4..0xC4
    put(&mut w, 0x60, &inner);

    put(
        &mut w,
        0xD0,
        &[
            spr_insn(0, 8, 339),
            d_form(36, 0, 3, 0),
            d_form(36, 1, 3, 4),
            d_form(14, 3, 0, 0),
            BLR,
        ],
    );

    put(
        &mut w,
        0x100,
        &[
            d_form(32, 0, 3, 0),
            spr_insn(0, 8, 467),
            d_form(32, 1, 3, 4),
            x_form(31, 4, 3, 4, 444, 0),
            BLR,
        ],
    );
    w
}

/// A backward-branch loop that switches FPSCR[RN] through all 4 modes on each iteration while
/// keeping f1 and f2 live in C locals, verifying that rounding-mode barriers prevent CSE.
/// Inputs: r3 = output buffer, f1, f2 = operands.
/// Writes 4 blocks of 40 bytes (fadd, fmul, frsp, fctiw, fctiwz) at r3 + mode*40.
fn fpscr_rounding_loop_words() -> Vec<u32> {
    vec![
        // r4 = mode (0..3), ctr = 4
        d_form(14, 4, 0, 0), // 0x00: li r4, 0
        d_form(14, 5, 0, 4), // 0x04: li r5, 4
        spr_insn(5, 9, 467), // 0x08: mtctr r5
        // 0x0C loop: build fpscr word with RN=r4 in memory at r3+0xF0, lfd f10, mtfsf 0x01, f10
        d_form(36, 4, 3, 0xF4), // 0x0C: stw r4, 0xF4(r3) (low 32 bits of double)
        d_form(14, 6, 0, 0),    // 0x10: li r6, 0
        d_form(36, 6, 3, 0xF0), // 0x14: stw r6, 0xF0(r3) (high 32 bits)
        d_form(50, 10, 3, 0xF0), // 0x18: lfd f10, 0xF0(r3)
        mtfsf(0x01, 10, 0),     // 0x1C: mtfsf 0x01, f10  (changes RN!)
        a_form(63, 5, 1, 2, 0, 21, 0), // 0x20: fadd f5, f1, f2
        a_form(63, 6, 1, 0, 2, 25, 0), // 0x24: fmul f6, f1, f2
        x_form(63, 7, 0, 1, 12, 0), // 0x28: frsp f7, f1
        x_form(63, 8, 0, 2, 14, 0), // 0x2C: fctiw f8, f2
        x_form(63, 9, 0, 2, 15, 0), // 0x30: fctiwz f9, f2
        d_form(54, 5, 3, 0),    // 0x34: stfd f5, 0(r3)
        d_form(54, 6, 3, 8),    // 0x38: stfd f6, 8(r3)
        d_form(54, 7, 3, 16),   // 0x3C: stfd f7, 16(r3)
        d_form(54, 8, 3, 24),   // 0x40: stfd f8, 24(r3)
        d_form(54, 9, 3, 32),   // 0x44: stfd f9, 32(r3)
        d_form(14, 3, 3, 40),   // 0x48: addi r3, r3, 40
        d_form(14, 4, 4, 1),    // 0x4C: addi r4, r4, 1
        bc_rel(16, 0, 0x0C - 0x50, 0), // 0x50: bdnz loop (0x0C)
        mtfsfi(7, 0, 0),        // 0x54: restore RN=0
        BLR,
    ]
}

/// Straight-line sequence switching RN with mtfsfi/mtfsb0/mtfsb1 around identical fadd/fctiw ops.
fn fpscr_rounding_seq_words() -> Vec<u32> {
    vec![
        mtfsfi(7, 0, 0),                // RN = nearest
        a_form(63, 5, 1, 2, 0, 21, 0),  // fadd f5, f1, f2
        x_form(63, 6, 0, 2, 14, 0),     // fctiw f6, f2
        mtfsb1_word(31, 0),             // RN = 1 (toward zero)
        a_form(63, 7, 1, 2, 0, 21, 0),  // fadd f7, f1, f2
        x_form(63, 8, 0, 2, 14, 0),     // fctiw f8, f2
        mtfsfi(7, 2, 0),                // RN = 2 (+inf)
        a_form(63, 9, 1, 2, 0, 21, 0),  // fadd f9, f1, f2
        x_form(63, 10, 0, 2, 14, 0),    // fctiw f10, f2
        mtfsb1_word(31, 0),             // RN = 3 (-inf)
        a_form(63, 11, 1, 2, 0, 21, 0), // fadd f11, f1, f2
        x_form(63, 12, 0, 2, 14, 0),    // fctiw f12, f2
        mtfsb0_word(30, 0),             // RN = 1
        mtfsb0_word(31, 0),             // RN = 0
        BLR,
    ]
}

fn mtfsb1_word(bit: u32, rc: u32) -> u32 {
    x_form(63, bit, 0, 0, 38, rc)
}

fn mtfsb0_word(bit: u32, rc: u32) -> u32 {
    x_form(63, bit, 0, 0, 70, rc)
}

/// Backward-branch integer loop exercising register caching, carry, rotate, and memory stores.
fn int_loop_locals_words() -> Vec<u32> {
    vec![
        d_form(14, 6, 0, 6), // 0x00: li r6, 6
        spr_insn(6, 9, 467), // 0x04: mtctr r6
        // 0x08 loop:
        xo_form(31, 4, 4, 5, 0, 10, 0),  // 0x08: addc r4, r4, r5
        xo_form(31, 5, 5, 4, 0, 138, 1), // 0x0C: adde. r5, r5, r4
        m_form(21, 4, 7, 5, 4, 27, 0),   // 0x10: rlwinm r7, r4, 5, 4, 27
        x_form(31, 5, 5, 7, 316, 0),     // 0x14: xor r5, r5, r7
        d_form(37, 5, 3, 4),             // 0x18: stwu r5, 4(r3)
        bc_rel(16, 0, 0x08 - 0x1C, 0),   // 0x1C: bdnz loop
        BLR,
    ]
}

/// `op` computes r8 from r6 and r7. Runs it for each pair of operands with the carry clear and set, and stores
/// the result, the carry and CR each time. The operands come from memory in loops, so that no compiler folds them.
fn grid_words(op: u32, left: &[u32], right: &[u32]) -> Vec<u32> {
    // Offsets from r3 of the tables. addic turns the last one into the carry.
    let tables = [left, right, &[0, u32::MAX]];
    let start = |n: usize| 0x100 + 4 * tables[..n].iter().map(|t| t.len() as u32).sum::<u32>();
    let mut words = Vec::new();
    for (i, &value) in tables.iter().copied().flatten().enumerate() {
        words.extend([
            d_form(15, 9, 0, value >> 16),          // lis r9, high
            d_form(24, 9, 9, value),                // ori r9, r9, low
            d_form(36, 9, 3, 0x100 + 4 * i as u32), // stw r9, table(r3)
        ]);
    }
    words.push(d_form(14, 15, 3, 0x1FC)); // addi r15, r3, results - 4
    let mut loops = [0; 3];
    for (n, value) in [6, 7, 9].into_iter().enumerate() {
        let pointer = 11 + n as u32;
        words.push(d_form(14, pointer, 3, start(n) - 4)); // addi pointer, r3, table - 4
        loops[n] = words.len();
        words.push(d_form(33, value, pointer, 4)); // lwzu value, 4(pointer)
    }
    let store = d_form(37, 9, 15, 4); // stwu r9, 4(r15)
    words.extend([
        d_form(12, 9, 9, 1), // addic r9, r9, 1
        op,
        d_form(37, 8, 15, 4),            // stwu r8, 4(r15)
        d_form(14, 9, 0, 0),             // li r9, 0
        xo_form(31, 9, 9, 9, 0, 138, 0), // adde r9, r9, r9
        store,
        x_form(31, 9, 0, 0, 19, 0), // mfcr r9
        store,
    ]);
    for n in (0..3).rev() {
        words.push(d_form(14, 16, 3, start(n + 1) - 4)); // addi r16, r3, last
        words.push(x_form(31, 7 << 2, 11 + n as u32, 16, 0, 0)); // cmpw cr7, pointer, r16
        let back = (loops[n] as i32 - words.len() as i32) * 4;
        words.push(bc_rel(4, 30, back, 0)); // bne cr7
    }
    words.push(BLR);
    words
}

fn build_all_cases() -> Builder {
    let mut b = Builder::new();

    // ---- 1. FPSCR control & rounding ----
    b.single("mtfsf_fm00_rc1", mtfsf(0x00, 2, 1), FLAG_FP_EXACT);
    b.single("mtfsf_fm01_rc0", mtfsf(0x01, 2, 0), FLAG_FP_EXACT);
    b.single("mtfsf_fm81_rc1", mtfsf(0x81, 2, 1), FLAG_FP_EXACT);
    b.single("mtfsf_fm24_rc0", mtfsf(0x24, 2, 0), FLAG_FP_EXACT);
    b.single("mtfsf_fmff_rc1", mtfsf(0xFF, 2, 1), FLAG_FP_EXACT);
    for rn in 0..4 {
        b.single(format!("mtfsfi_7_{rn}"), mtfsfi(7, rn, 1), FLAG_FP_EXACT);
    }
    b.single("mtfsfi_0_f", mtfsfi(0, 0xF, 1), FLAG_FP_EXACT);
    b.single("mtfsfi_1_a", mtfsfi(1, 0xA, 0), FLAG_FP_EXACT);
    b.single("mtfsfi_6_5", mtfsfi(6, 0x5, 1), FLAG_FP_EXACT);
    for bit in [0u32, 3, 7, 25, 30, 31] {
        b.single(format!("mtfsb1_{bit}"), mtfsb1_word(bit, 1), FLAG_FP_EXACT);
        b.single(format!("mtfsb0_{bit}"), mtfsb0_word(bit, 1), FLAG_FP_EXACT);
    }
    for crfs in [0u32, 1, 2, 3, 5, 7] {
        b.single(format!("mcrfs_2_{crfs}"), mcrfs(2, crfs), FLAG_FP_EXACT);
    }
    b.single("mffs_rc0", x_form(63, 1, 0, 0, 583, 0), FLAG_FP_EXACT);
    b.single("mffs_rc1", x_form(63, 1, 0, 0, 583, 1), FLAG_FP_EXACT);
    b.single("fctiw", x_form(63, 1, 0, 2, 14, 1), FLAG_FP_EXACT);
    b.single("fctiwz", x_form(63, 1, 0, 2, 15, 1), FLAG_FP_EXACT);
    b.single("fadd", a_form(63, 1, 2, 3, 0, 21, 1), FLAG_FP_ARITH);
    b.single("fsub", a_form(63, 1, 2, 3, 0, 20, 0), FLAG_FP_ARITH);
    b.single("fmul", a_form(63, 1, 2, 0, 3, 25, 0), FLAG_FP_ARITH);
    b.single("fdiv", a_form(63, 1, 2, 3, 0, 18, 0), FLAG_FP_ARITH);
    b.single("fmadd", a_form(63, 1, 2, 4, 3, 29, 0), FLAG_FP_ARITH);
    b.single("fmsub", a_form(63, 1, 2, 4, 3, 28, 0), FLAG_FP_ARITH);
    b.single("fnmadd", a_form(63, 1, 2, 4, 3, 31, 0), FLAG_FP_ARITH);
    b.single("fnmsub", a_form(63, 1, 2, 4, 3, 30, 0), FLAG_FP_ARITH);
    b.single("fsqrt", a_form(63, 1, 0, 2, 0, 22, 0), FLAG_FP_ARITH);
    b.single("fsel", a_form(63, 1, 2, 4, 3, 23, 0), FLAG_FP_EXACT);
    b.single("fneg", x_form(63, 1, 0, 2, 40, 0), FLAG_FP_EXACT);
    b.single("fmr", x_form(63, 1, 0, 2, 72, 0), FLAG_FP_EXACT);
    b.single("fnabs", x_form(63, 1, 0, 2, 136, 0), FLAG_FP_EXACT);
    b.single("fabs", x_form(63, 1, 0, 2, 264, 0), FLAG_FP_EXACT);
    b.add(
        "fpscr_rounding_seq",
        fpscr_rounding_seq_words(),
        FLAG_FP_ARITH,
    );
    b.add(
        "fpscr_rounding_loop",
        fpscr_rounding_loop_words(),
        FLAG_FP_ARITH | FLAG_MEM | FLAG_FPSCR_LOOP,
    );

    // ---- 2. Single-precision conversions & paired singles ----
    b.single("frsp", x_form(63, 1, 0, 2, 12, 1), FLAG_FP_ARITH);
    b.single(
        "fadds",
        a_form(59, 1, 2, 3, 0, 21, 1),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "fsubs",
        a_form(59, 1, 2, 3, 0, 20, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "fmuls",
        a_form(59, 1, 2, 0, 3, 25, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "fdivs",
        a_form(59, 1, 2, 3, 0, 18, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "fmadds",
        a_form(59, 1, 2, 4, 3, 29, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "fmsubs",
        a_form(59, 1, 2, 4, 3, 28, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "fnmadds",
        a_form(59, 1, 2, 4, 3, 31, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "fnmsubs",
        a_form(59, 1, 2, 4, 3, 30, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "fsqrts",
        a_form(59, 1, 0, 2, 0, 22, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single("lfs", d_form(48, 1, 3, 8), FLAG_FP_EXACT | FLAG_MEM);
    b.single("lfsu", d_form(49, 1, 3, 12), FLAG_FP_EXACT | FLAG_MEM);
    b.single(
        "lfsx",
        x_form(31, 1, 3, 4, 535, 0),
        FLAG_FP_EXACT | FLAG_MEM,
    );
    b.single(
        "lfsux",
        x_form(31, 1, 3, 4, 567, 0),
        FLAG_FP_EXACT | FLAG_MEM,
    );
    b.single("stfs", d_form(52, 2, 3, 8), FLAG_FP_EXACT | FLAG_MEM);
    b.single("stfsu", d_form(53, 2, 3, 12), FLAG_FP_EXACT | FLAG_MEM);
    b.single(
        "stfsx",
        x_form(31, 2, 3, 4, 663, 0),
        FLAG_FP_EXACT | FLAG_MEM,
    );
    b.single(
        "stfsux",
        x_form(31, 2, 3, 4, 695, 0),
        FLAG_FP_EXACT | FLAG_MEM,
    );

    // Quantized paired-single loads/stores
    b.single(
        "psq_l_w0",
        psq_d(56, 1, 3, 0, 2, 8),
        FLAG_FP_EXACT | FLAG_MEM | FLAG_PSQ,
    );
    b.single(
        "psq_l_w1",
        psq_d(56, 1, 3, 1, 2, 8),
        FLAG_FP_EXACT | FLAG_MEM | FLAG_PSQ,
    );
    b.single(
        "psq_lu_w0",
        psq_d(57, 1, 3, 0, 2, -8),
        FLAG_FP_EXACT | FLAG_MEM | FLAG_PSQ,
    );
    b.single(
        "psq_lx_w0",
        psq_x(1, 3, 4, 0, 2, 6),
        FLAG_FP_EXACT | FLAG_MEM | FLAG_PSQ,
    );
    b.single(
        "psq_lux_w1",
        psq_x(1, 3, 4, 1, 2, 38),
        FLAG_FP_EXACT | FLAG_MEM | FLAG_PSQ,
    );
    b.single(
        "psq_st_w0",
        psq_d(60, 2, 3, 0, 2, 8),
        FLAG_FP_EXACT | FLAG_MEM | FLAG_PSQ,
    );
    b.single(
        "psq_st_w1",
        psq_d(60, 2, 3, 1, 2, 8),
        FLAG_FP_EXACT | FLAG_MEM | FLAG_PSQ,
    );
    b.single(
        "psq_stu_w0",
        psq_d(61, 2, 3, 0, 2, 16),
        FLAG_FP_EXACT | FLAG_MEM | FLAG_PSQ,
    );
    b.single(
        "psq_stx_w0",
        psq_x(2, 3, 4, 0, 2, 7),
        FLAG_FP_EXACT | FLAG_MEM | FLAG_PSQ,
    );
    b.single(
        "psq_stux_w1",
        psq_x(2, 3, 4, 1, 2, 39),
        FLAG_FP_EXACT | FLAG_MEM | FLAG_PSQ,
    );

    // Paired-single moves, merges, arithmetic, compares
    b.single("ps_mr", x_form(4, 1, 0, 2, 72, 1), FLAG_FP_EXACT);
    b.single("ps_neg", x_form(4, 1, 0, 2, 40, 0), FLAG_FP_EXACT);
    b.single("ps_abs", x_form(4, 1, 0, 2, 264, 0), FLAG_FP_EXACT);
    b.single("ps_nabs", x_form(4, 1, 0, 2, 136, 0), FLAG_FP_EXACT);
    b.single("ps_sel", a_form(4, 1, 2, 4, 3, 23, 0), FLAG_FP_EXACT);
    b.single("ps_merge00", x_form(4, 1, 2, 3, 528, 0), FLAG_FP_EXACT);
    b.single("ps_merge01", x_form(4, 1, 2, 3, 560, 0), FLAG_FP_EXACT);
    b.single("ps_merge10", x_form(4, 1, 2, 3, 592, 0), FLAG_FP_EXACT);
    b.single("ps_merge11", x_form(4, 1, 2, 3, 624, 1), FLAG_FP_EXACT);
    b.single(
        "ps_add",
        a_form(4, 1, 2, 3, 0, 21, 1),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_sub",
        a_form(4, 1, 2, 3, 0, 20, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_mul",
        a_form(4, 1, 2, 0, 3, 25, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_div",
        a_form(4, 1, 2, 3, 0, 18, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_madd",
        a_form(4, 1, 2, 4, 3, 29, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_msub",
        a_form(4, 1, 2, 4, 3, 28, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_nmadd",
        a_form(4, 1, 2, 4, 3, 31, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_nmsub",
        a_form(4, 1, 2, 4, 3, 30, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_muls0",
        a_form(4, 1, 2, 0, 3, 12, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_muls1",
        a_form(4, 1, 2, 0, 3, 13, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_madds0",
        a_form(4, 1, 2, 4, 3, 14, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_madds1",
        a_form(4, 1, 2, 4, 3, 15, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_sum0",
        a_form(4, 1, 2, 4, 3, 10, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single(
        "ps_sum1",
        a_form(4, 1, 2, 4, 3, 11, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    b.single("ps_cmpu0", x_form(4, 3 << 2, 2, 3, 0, 0), FLAG_FP_EXACT);
    b.single("ps_cmpo0", x_form(4, 4 << 2, 2, 3, 32, 0), FLAG_FP_EXACT);
    b.single("ps_cmpu1", x_form(4, 5 << 2, 2, 3, 64, 0), FLAG_FP_EXACT);
    b.single("ps_cmpo1", x_form(4, 6 << 2, 2, 3, 96, 0), FLAG_FP_EXACT);

    // ---- 3. Reservations (single-context sequences; multi-context tested separately too) ----
    b.add(
        "lwarx_stwcx_ok",
        vec![
            x_form(31, 6, 3, 4, 20, 0),  // lwarx r6, r3, r4
            d_form(14, 6, 6, 1),         // addi r6, r6, 1
            x_form(31, 6, 3, 4, 150, 1), // stwcx. r6, r3, r4
            BLR,
        ],
        FLAG_MEM,
    );
    b.add(
        "lwarx_stwcx_double",
        vec![
            x_form(31, 6, 3, 4, 20, 0),  // lwarx r6, r3, r4
            x_form(31, 5, 3, 4, 150, 1), // stwcx. r5, r3, r4 (succeeds)
            x_form(31, 7, 3, 4, 150, 1), // stwcx. r7, r3, r4 (fails, reservation cleared)
            BLR,
        ],
        FLAG_MEM,
    );
    b.add(
        "lwarx_stwcx_mismatch_ea",
        vec![
            x_form(31, 6, 3, 4, 20, 0),  // lwarx r6, r3, r4
            d_form(14, 4, 4, 4),         // addi r4, r4, 4
            x_form(31, 5, 3, 4, 150, 1), // stwcx. r5, r3, r4 (wrong ea, fails)
            BLR,
        ],
        FLAG_MEM,
    );
    b.add(
        "lwarx_r0_base",
        vec![
            x_form(31, 6, 0, 3, 20, 0),  // lwarx r6, 0, r3
            d_form(14, 6, 6, 7),         // addi r6, r6, 7
            x_form(31, 6, 0, 3, 150, 1), // stwcx. r6, 0, r3
            BLR,
        ],
        FLAG_MEM,
    );

    // ---- 4. Guest setjmp / longjmp ----
    b.add(
        "setjmp_two_frame",
        setjmp_two_frame_words(),
        FLAG_MEM | FLAG_SETJMP,
    );
    b.add(
        "setjmp_three_frame",
        setjmp_three_frame_words(),
        FLAG_MEM | FLAG_SETJMP,
    );
    b.add(
        "setjmp_repeated_loop",
        setjmp_repeated_loop_words(),
        FLAG_MEM | FLAG_SETJMP,
    );
    b.add(
        "setjmp_nested",
        setjmp_nested_words(),
        FLAG_MEM | FLAG_SETJMP,
    );
    b.add("exception_return", exception_words(), FLAG_SETJMP);

    // ---- 5. Integer ----
    b.single("add", xo_form(31, 3, 4, 5, 0, 266, 0), FLAG_NONE);
    b.single("add_rc", xo_form(31, 3, 4, 5, 0, 266, 1), FLAG_NONE);
    b.single("addi_ra0", d_form(14, 3, 0, 0x8001), FLAG_NONE);
    b.single("addi", d_form(14, 3, 4, 0xFF80), FLAG_NONE);
    b.single("addis_ra0", d_form(15, 3, 0, 0x8001), FLAG_NONE);
    b.single("addis", d_form(15, 3, 4, 0x7FFF), FLAG_NONE);
    b.single("subf", xo_form(31, 3, 4, 5, 0, 40, 0), FLAG_NONE);
    b.single("subf_rc", xo_form(31, 3, 4, 5, 0, 40, 1), FLAG_NONE);
    b.single("neg", xo_form(31, 3, 4, 0, 0, 104, 0), FLAG_NONE);
    b.single("neg_rc", xo_form(31, 3, 4, 0, 0, 104, 1), FLAG_NONE);
    b.single("mulli", d_form(7, 3, 4, 0x8001), FLAG_NONE);
    b.single("mullw", xo_form(31, 3, 4, 5, 0, 235, 0), FLAG_NONE);
    b.single("mullw_rc", xo_form(31, 3, 4, 5, 0, 235, 1), FLAG_NONE);
    b.single("mulhw", x_form(31, 3, 4, 5, 75, 1), FLAG_NONE);
    b.single("mulhwu", x_form(31, 3, 4, 5, 11, 1), FLAG_NONE);
    b.single("divw", xo_form(31, 3, 4, 5, 0, 491, 1), FLAG_NONE);
    b.single("divwu", xo_form(31, 3, 4, 5, 0, 459, 1), FLAG_NONE);
    b.single("and_rc", x_form(31, 4, 3, 5, 28, 1), FLAG_NONE);
    b.single("andi_rc", d_form(28, 4, 3, 0xA55A), FLAG_NONE);
    b.single("andis_rc", d_form(29, 4, 3, 0x8001), FLAG_NONE);
    b.single("or_rc", x_form(31, 4, 3, 5, 444, 1), FLAG_NONE);
    b.single("ori", d_form(24, 4, 3, 0x5AA5), FLAG_NONE);
    b.single("oris", d_form(25, 4, 3, 0x8001), FLAG_NONE);
    b.single("xor_rc", x_form(31, 4, 3, 5, 316, 1), FLAG_NONE);
    b.single("xori", d_form(26, 4, 3, 0xF00F), FLAG_NONE);
    b.single("xoris", d_form(27, 4, 3, 0xF00F), FLAG_NONE);
    b.single("nand_rc", x_form(31, 4, 3, 5, 476, 1), FLAG_NONE);
    b.single("nor_rc", x_form(31, 4, 3, 5, 124, 1), FLAG_NONE);
    b.single("eqv_rc", x_form(31, 4, 3, 5, 284, 1), FLAG_NONE);
    b.single("andc_rc", x_form(31, 4, 3, 5, 60, 1), FLAG_NONE);
    b.single("orc_rc", x_form(31, 4, 3, 5, 412, 1), FLAG_NONE);
    b.single("extsb_rc", x_form(31, 4, 3, 0, 954, 1), FLAG_NONE);
    b.single("extsh_rc", x_form(31, 4, 3, 0, 922, 1), FLAG_NONE);
    b.single("cntlzw_rc", x_form(31, 4, 3, 0, 26, 1), FLAG_NONE);
    b.add("int_loop_locals", int_loop_locals_words(), FLAG_MEM);

    // ---- 6. Rotate / mask / shift ----
    b.single("rlwinm_norm", m_form(21, 4, 3, 7, 4, 23, 1), FLAG_NONE);
    b.single("rlwinm_wrap", m_form(21, 4, 3, 13, 25, 6, 1), FLAG_NONE);
    b.single("rlwinm_full", m_form(21, 4, 3, 0, 0, 31, 0), FLAG_NONE);
    b.single("rlwinm_single", m_form(21, 4, 3, 31, 31, 31, 1), FLAG_NONE);
    b.single("rlwimi_norm", m_form(20, 4, 3, 9, 8, 23, 1), FLAG_NONE);
    b.single("rlwimi_wrap", m_form(20, 4, 3, 21, 28, 3, 1), FLAG_NONE);
    b.single(
        "rlwimi_same_reg",
        m_form(20, 4, 4, 16, 16, 31, 1),
        FLAG_NONE,
    );
    b.single("rlwnm_norm", m_form(23, 4, 3, 5, 5, 26, 1), FLAG_NONE);
    b.single("rlwnm_wrap", m_form(23, 4, 3, 5, 26, 5, 1), FLAG_NONE);
    b.single("slw_rc", x_form(31, 4, 3, 5, 24, 1), FLAG_NONE);
    b.single("srw_rc", x_form(31, 4, 3, 5, 536, 1), FLAG_NONE);
    b.single("sraw_rc", x_form(31, 4, 3, 5, 792, 1), FLAG_NONE);
    for sh in [0u32, 1, 7, 15, 31] {
        b.single(
            format!("srawi_{sh}"),
            x_form(31, 4, 3, sh, 824, 1),
            FLAG_NONE,
        );
    }

    // ---- 7. Carry / overflow ----
    b.single("addc", xo_form(31, 3, 4, 5, 0, 10, 1), FLAG_NONE);
    b.single("addco", xo_form(31, 3, 4, 5, 1, 10, 1), FLAG_NONE);
    b.single("adde", xo_form(31, 3, 4, 5, 0, 138, 1), FLAG_NONE);
    b.single("addeo", xo_form(31, 3, 4, 5, 1, 138, 1), FLAG_NONE);
    b.single("addic", d_form(12, 3, 4, 0x8001), FLAG_NONE);
    b.single("addic_rc", d_form(13, 3, 4, 0x7FFF), FLAG_NONE);
    b.single("addme", xo_form(31, 3, 4, 0, 0, 234, 1), FLAG_NONE);
    b.single("addmeo", xo_form(31, 3, 4, 0, 1, 234, 1), FLAG_NONE);
    b.single("addze", xo_form(31, 3, 4, 0, 0, 202, 1), FLAG_NONE);
    b.single("addzeo", xo_form(31, 3, 4, 0, 1, 202, 1), FLAG_NONE);
    b.single("subfc", xo_form(31, 3, 4, 5, 0, 8, 1), FLAG_NONE);
    b.single("subfco", xo_form(31, 3, 4, 5, 1, 8, 1), FLAG_NONE);
    b.single("subfe", xo_form(31, 3, 4, 5, 0, 136, 1), FLAG_NONE);
    b.single("subfeo", xo_form(31, 3, 4, 5, 1, 136, 1), FLAG_NONE);
    b.single("subfic", d_form(8, 3, 4, 0x8001), FLAG_NONE);
    b.single("subfme", xo_form(31, 3, 4, 0, 0, 232, 1), FLAG_NONE);
    b.single("subfmeo", xo_form(31, 3, 4, 0, 1, 232, 1), FLAG_NONE);
    b.single("subfze", xo_form(31, 3, 4, 0, 0, 200, 1), FLAG_NONE);
    b.single("subfzeo", xo_form(31, 3, 4, 0, 1, 200, 1), FLAG_NONE);
    b.single("addo", xo_form(31, 3, 4, 5, 1, 266, 1), FLAG_NONE);
    b.single("subfo", xo_form(31, 3, 4, 5, 1, 40, 1), FLAG_NONE);
    b.single("nego", xo_form(31, 3, 4, 0, 1, 104, 1), FLAG_NONE);
    b.single("mullwo", xo_form(31, 3, 4, 5, 1, 235, 1), FLAG_NONE);
    b.single("divwo", xo_form(31, 3, 4, 5, 1, 491, 1), FLAG_NONE);
    b.single("divwuo", xo_form(31, 3, 4, 5, 1, 459, 1), FLAG_NONE);
    b.single("mfxer", spr_insn(3, 1, 339), FLAG_NONE);
    b.single("mtxer", spr_insn(4, 1, 467), FLAG_NONE);
    b.single("mcrxr", x_form(31, 3 << 2, 0, 0, 512, 0), FLAG_NONE);

    // ---- 8. Compare & CR ----
    b.single("cmpw", x_form(31, 2 << 2, 4, 5, 0, 0), FLAG_NONE);
    b.single("cmplw", x_form(31, 5 << 2, 4, 5, 32, 0), FLAG_NONE);
    b.single("cmpwi_neg", d_form(11, 3 << 2, 4, 0xFFFB), FLAG_NONE);
    b.single("cmplwi", d_form(10, 6 << 2, 4, 0x8001), FLAG_NONE);
    b.single("fcmpu", x_form(63, 2 << 2, 2, 3, 0, 0), FLAG_FP_EXACT);
    b.single("fcmpo", x_form(63, 5 << 2, 2, 3, 32, 0), FLAG_FP_EXACT);
    b.single("crand", x_form(19, 10, 3, 19, 257, 0), FLAG_NONE);
    b.single("cror", x_form(19, 11, 3, 19, 449, 0), FLAG_NONE);
    b.single("crxor", x_form(19, 12, 5, 22, 193, 0), FLAG_NONE);
    b.single("crnand", x_form(19, 13, 6, 25, 225, 0), FLAG_NONE);
    b.single("crnor", x_form(19, 14, 7, 26, 33, 0), FLAG_NONE);
    b.single("creqv", x_form(19, 15, 1, 29, 289, 0), FLAG_NONE);
    b.single("crandc", x_form(19, 16, 2, 30, 129, 0), FLAG_NONE);
    b.single("crorc", x_form(19, 17, 4, 31, 417, 0), FLAG_NONE);
    b.single("mcrf", x_form(19, 4 << 2, 6 << 2, 0, 0, 0), FLAG_NONE);
    b.single("mfcr", x_form(31, 3, 0, 0, 19, 0), FLAG_NONE);
    b.single("mtcrf_partial", mtcrf(0xA5, 4), FLAG_NONE);
    b.single("mtcrf_all", mtcrf(0xFF, 4), FLAG_NONE);

    // ---- 9. Load / store ----
    b.single("lbz", d_form(34, 6, 3, 5), FLAG_MEM);
    b.single("lbzu", d_form(35, 6, 3, 5), FLAG_MEM);
    b.single("lbzx", x_form(31, 6, 3, 4, 87, 0), FLAG_MEM);
    b.single("lbzux", x_form(31, 6, 3, 4, 119, 0), FLAG_MEM);
    b.single("lhz", d_form(40, 6, 3, 6), FLAG_MEM);
    b.single("lhzu", d_form(41, 6, 3, 6), FLAG_MEM);
    b.single("lhzx", x_form(31, 6, 3, 4, 279, 0), FLAG_MEM);
    b.single("lhzux", x_form(31, 6, 3, 4, 311, 0), FLAG_MEM);
    b.single("lha", d_form(42, 6, 3, 6), FLAG_MEM);
    b.single("lhau", d_form(43, 6, 3, 6), FLAG_MEM);
    b.single("lhax", x_form(31, 6, 3, 4, 343, 0), FLAG_MEM);
    b.single("lhaux", x_form(31, 6, 3, 4, 375, 0), FLAG_MEM);
    b.single("lwz", d_form(32, 6, 3, 8), FLAG_MEM);
    b.single("lwzu", d_form(33, 6, 3, -4i32 as u32), FLAG_MEM);
    b.single("lwzx", x_form(31, 6, 3, 4, 23, 0), FLAG_MEM);
    b.single("lwzux", x_form(31, 6, 3, 4, 55, 0), FLAG_MEM);
    b.single("lhbrx", x_form(31, 6, 3, 4, 790, 0), FLAG_MEM);
    b.single("lwbrx", x_form(31, 6, 3, 4, 534, 0), FLAG_MEM);
    b.single("stb", d_form(38, 5, 3, 5), FLAG_MEM);
    b.single("stbu", d_form(39, 5, 3, 5), FLAG_MEM);
    b.single("stbx", x_form(31, 5, 3, 4, 215, 0), FLAG_MEM);
    b.single("stbux", x_form(31, 5, 3, 4, 247, 0), FLAG_MEM);
    b.single("sth", d_form(44, 5, 3, 6), FLAG_MEM);
    b.single("sthu", d_form(45, 5, 3, 6), FLAG_MEM);
    b.single("sthx", x_form(31, 5, 3, 4, 407, 0), FLAG_MEM);
    b.single("sthux", x_form(31, 5, 3, 4, 439, 0), FLAG_MEM);
    b.single("stw", d_form(36, 5, 3, 8), FLAG_MEM);
    b.single("stwu", d_form(37, 5, 3, -8i32 as u32), FLAG_MEM);
    b.single("stwx", x_form(31, 5, 3, 4, 151, 0), FLAG_MEM);
    b.single("stwux", x_form(31, 5, 3, 4, 183, 0), FLAG_MEM);
    b.single("sthbrx", x_form(31, 5, 3, 4, 918, 0), FLAG_MEM);
    b.single("stwbrx", x_form(31, 5, 3, 4, 662, 0), FLAG_MEM);
    b.single("lmw", d_form(46, 26, 3, 4), FLAG_MEM);
    b.single("stmw", d_form(47, 26, 3, 4), FLAG_MEM);
    b.single("lswi_7", x_form(31, 6, 3, 7, 597, 0), FLAG_MEM);
    b.single("lswi_0", x_form(31, 28, 3, 0, 597, 0), FLAG_MEM);
    b.single("stswi_7", x_form(31, 6, 3, 7, 725, 0), FLAG_MEM);
    b.single("stswi_0", x_form(31, 28, 3, 0, 725, 0), FLAG_MEM);
    b.single("dcbz", x_form(31, 0, 3, 4, 1014, 0), FLAG_MEM);
    b.single("dcbz_l", x_form(4, 0, 3, 4, 1014, 0), FLAG_MEM);
    b.single("lfd", d_form(50, 1, 3, 8), FLAG_FP_EXACT | FLAG_MEM);
    b.single("lfdu", d_form(51, 1, 3, 8), FLAG_FP_EXACT | FLAG_MEM);
    b.single(
        "lfdx",
        x_form(31, 1, 3, 4, 599, 0),
        FLAG_FP_EXACT | FLAG_MEM,
    );
    b.single(
        "lfdux",
        x_form(31, 1, 3, 4, 631, 0),
        FLAG_FP_EXACT | FLAG_MEM,
    );
    b.single("stfd", d_form(54, 2, 3, 8), FLAG_FP_EXACT | FLAG_MEM);
    b.single("stfdu", d_form(55, 2, 3, 8), FLAG_FP_EXACT | FLAG_MEM);
    b.single(
        "stfdx",
        x_form(31, 2, 3, 4, 727, 0),
        FLAG_FP_EXACT | FLAG_MEM,
    );
    b.single(
        "stfdux",
        x_form(31, 2, 3, 4, 759, 0),
        FLAG_FP_EXACT | FLAG_MEM,
    );
    b.single(
        "stfiwx",
        x_form(31, 2, 3, 4, 983, 0),
        FLAG_FP_EXACT | FLAG_MEM,
    );

    // ---- 10. Cemu patches ----
    // Some packs restore the base register along with the others.
    b.single("lmw_base_in_range", d_form(46, 3, 3, 4), FLAG_MEM);
    // The forms that the cases above leave out, with or without the record bit.
    for (name, xo) in [
        ("mulhw", 75),
        ("mulhwu", 11),
        ("divw", 491),
        ("divwu", 459),
        ("and", 28),
        ("andc", 60),
        ("nor", 124),
        ("slw", 24),
        ("srw", 536),
        ("sraw", 792),
        ("srawi", 824),
    ] {
        b.single(format!("{name}_rc0"), x_form(31, 3, 4, 5, xo, 0), FLAG_NONE);
    }
    for (name, xo) in [("extsb", 954), ("extsh", 922), ("cntlzw", 26)] {
        b.single(format!("{name}_rc0"), x_form(31, 3, 4, 0, xo, 0), FLAG_NONE);
    }
    b.single("rlwimi_rc0", m_form(20, 3, 4, 5, 28, 3, 0), FLAG_NONE);
    b.single(
        "fadds_rc0",
        a_form(59, 1, 2, 4, 0, 21, 0),
        FLAG_FP_ARITH | FLAG_SINGLE_IN,
    );
    for (op, flags) in [(59, FLAG_FP_ARITH | FLAG_SINGLE_IN), (63, FLAG_FP_ARITH)] {
        // An extended opcode, the operand that is added or divides, and the one that multiplies.
        for (xo, third, factor) in [
            (18, 4, 0),
            (20, 4, 0),
            (21, 4, 0),
            (25, 0, 3),
            (28, 4, 3),
            (29, 4, 3),
            (30, 4, 3),
            (31, 4, 3),
        ] {
            let word = a_form(op, 1, 2, third, factor, xo, 1);
            b.single(format!("fp_{op}_{xo}_rc1"), word, flags);
        }
    }
    b.single("fsel_rc1", a_form(63, 1, 2, 4, 3, 23, 1), FLAG_FP_EXACT);
    for (name, xo) in [("fmr", 72), ("fneg", 40), ("fabs", 264)] {
        b.single(
            format!("{name}_rc1"),
            x_form(63, 1, 0, 2, xo, 1),
            FLAG_FP_EXACT,
        );
    }
    // Each branch once with a count or a condition that takes it and, for other input, one that does not.
    let back = |bo: u32, bi: u32| (19 << 26) | (bo << 21) | (bi << 16) | (16 << 1);
    let mut branches = vec![
        ("bdnzlr".to_string(), back(16, 0)),
        ("bdzlr".to_string(), back(18, 0)),
        ("bdz".to_string(), bc_rel(18, 0, 8, 0)),
    ];
    for (bi, conditions) in [["ge", "lt"], ["le", "gt"], ["ne", "eq"], ["ns", "so"]]
        .iter()
        .enumerate()
    {
        for (bo, condition) in [4, 12].into_iter().zip(conditions) {
            branches.push((format!("b{condition}lr"), back(bo, bi as u32)));
            branches.push((format!("b{condition}"), bc_rel(bo, bi as u32, 8, 0)));
        }
    }
    for (name, branch) in branches {
        let words = vec![
            d_form(28, 3, 6, 1), // andi. r6,r3,1
            d_form(14, 6, 6, 1), // addi r6,r6,1
            spr_insn(6, 9, 467), // mtctr r6
            d_form(11, 0, 3, 0), // cmpwi r3,0
            branch,
            d_form(14, 4, 0, 0x55), // li r4,0x55
            BLR,
        ];
        b.add(name, words, FLAG_NONE);
    }
    // ---- 11. Operand grids, CR transfers, and the forms that have no base or write it ----
    const EDGES: &[u32] = &[0, 1, 0x7FFF_FFFF, 0x8000_0000, 0xFFFF_FFFF];
    for (name, xo) in [
        ("subfc", 8),
        ("addc", 10),
        ("subfe", 136),
        ("adde", 138),
        ("subfze", 200),
        ("addze", 202),
        ("subfme", 232),
        ("addme", 234),
    ] {
        for rc in 0..2 {
            let op = xo_form(31, 8, 6, if xo < 200 { 7 } else { 0 }, 0, xo, rc);
            b.add(
                format!("{name}_grid_rc{rc}"),
                grid_words(op, EDGES, EDGES),
                FLAG_MEM,
            );
        }
    }
    for (name, xo) in [("nor", 124), ("eqv", 284), ("orc", 412), ("nand", 476)] {
        for rc in 0..2 {
            let words = grid_words(x_form(31, 6, 8, 7, xo, rc), EDGES, EDGES);
            b.add(format!("{name}_grid_rc{rc}"), words, FLAG_MEM);
        }
    }
    for rc in 0..2 {
        let values = [
            0,
            1,
            2,
            0x7FFF_FFFF,
            0x8000_0000,
            0x8000_0001,
            0xFFFF_FFFE,
            0xFFFF_FFFF,
        ];
        let words = grid_words(
            x_form(31, 6, 8, 7, 792, rc),
            &values,
            &[0, 1, 15, 31, 32, 33, 63, 64],
        );
        b.add(format!("sraw_grid_rc{rc}"), words, FLAG_MEM);
    }
    for mask in 0..=0xFF {
        let words = vec![mtcrf(mask, 4), x_form(31, 5, 0, 0, 19, 0), BLR];
        b.add(format!("mtcrf_{mask:02x}_mfcr"), words, FLAG_NONE);
    }
    for xo in [33, 129, 193, 225, 257, 289, 417, 449] {
        // Operands in other fields, all the same, and each the same as the result.
        for (d, l, r) in [(0, 31, 1), (6, 6, 6), (9, 9, 10), (23, 21, 23), (28, 3, 3)] {
            b.single(
                format!("cr_{xo}_{d}_{l}_{r}"),
                x_form(19, d, l, r, xo, 0),
                FLAG_NONE,
            );
        }
    }
    for (to, from) in [(0, 7), (7, 0), (3, 3)] {
        b.single(
            format!("mcrf_{to}_{from}"),
            x_form(19, to << 2, from << 2, 0, 0, 0),
            FLAG_NONE,
        );
    }
    b.single("mfctr", spr_insn(5, 9, 339), FLAG_NONE);
    b.add(
        "mtctr_mfctr",
        vec![spr_insn(4, 9, 467), spr_insn(5, 9, 339), BLR],
        FLAG_NONE,
    );
    b.single("lhau_ra0", d_form(43, 6, 0, 0x1006), FLAG_MEM);
    b.single("lhau_same_reg", d_form(43, 3, 3, 6), FLAG_MEM);
    b.single("lhau_stack", d_form(43, 6, 1, 0xFFF0), FLAG_MEM);
    b.single("lhaux_same_reg", x_form(31, 3, 3, 4, 375, 0), FLAG_MEM);
    for (name, xo) in [
        ("lhax", 343),
        ("lhaux", 375),
        ("lwbrx", 534),
        ("lhbrx", 790),
        ("stwbrx", 662),
        ("sthbrx", 918),
    ] {
        b.single(format!("{name}_ra0"), x_form(31, 6, 0, 3, xo, 0), FLAG_MEM);
        b.single(
            format!("{name}_stack"),
            x_form(31, 6, 1, 4, xo, 0),
            FLAG_MEM,
        );
    }
    b.single("fnabs_same_reg", x_form(63, 1, 0, 1, 136, 0), FLAG_FP_EXACT);
    let words = vec![
        d_form(48, 1, 3, 8),
        x_form(63, 2, 0, 1, 136, 0),
        d_form(54, 2, 3, 16),
        BLR,
    ];
    b.add("lfs_fnabs_stfd", words, FLAG_FP_EXACT | FLAG_MEM);
    for (name, xo) in [
        ("dcbst", 54),
        ("dcbf", 86),
        ("dcbtst", 246),
        ("dcbt", 278),
        ("dcbi", 470),
        ("icbi", 982),
    ] {
        b.single(name, x_form(31, 0, 3, 4, xo, 0), FLAG_MEM);
    }
    for (name, xo) in [("sync", 598), ("eieio", 854)] {
        let words = vec![
            d_form(36, 5, 3, 8),
            x_form(31, 0, 0, 0, xo, 0),
            d_form(32, 6, 3, 8),
            BLR,
        ];
        b.add(name, words, FLAG_MEM);
    }

    // The shared code is in a group of its own, and an absolute branch goes each way.
    b.patched(
        "patch_absolute_branches",
        "_back = base+0x10
        [hooks]
        moduleMatches=0
        .origin = base
        mflr r12
        bla _largest
        mtlr r12
        ba _tail
        add. r6, r6, r5
        blr
        [shared]
        moduleMatches=0
        .origin = codecave
        .byte 1
        _largest:
        cmpw cr1, r3, r4
        mr r5, r3
        bgtlr cr1
        mr r5, r4
        blr
        _tail:
        slwi r6, r5, 3
        xoris r6, r6, 0x8000
        ba _back",
        FLAG_NONE,
    );

    b
}

/// The IR and the table of all cases, and of the single instructions that several contexts run in turn.
fn generate() -> (String, String) {
    let mut cases = build_all_cases().cases;
    let count = cases.len();
    let shared = [("lwarx", 20, 0), ("stwcx", 150, 1), ("stw", 151, 0)];
    for (n, (name, xo, rc)) in shared.into_iter().enumerate() {
        let base = 0x00F0_0000 + 0x1000 * n as u32;
        cases.push(Case {
            name: name.into(),
            base,
            entry: base,
            words: vec![x_form(31, 5, 3, 4, xo, rc), BLR],
            flags: FLAG_NONE,
        });
    }

    let mut ir = emit_llvm::header(false);
    let mut out = String::from(
        "// Generated by ppc_diff_gen. Do not edit by hand.\n#include \"ppc_diff_cases.h\"\n\nextern \"C\" {\n",
    );
    let mut rows = Vec::new();
    let mut words = String::new();
    for (n, case) in cases.iter().enumerate() {
        let mut rpx = Rpx::from_code(case.base, case.entry, &case.words);
        if case.name == "exception_return" {
            rpx.landing_pads.insert(case.entry + 4, case.entry + 0x10);
        }
        let (entries, code) = emit::emit_image(&rpx);
        ir.push_str(&code);
        let (name, entry) = (&case.name, case.entry);
        assert!(
            entries.contains(&entry),
            "entry {entry:08x} missing for case {name}"
        );
        writeln!(out, "void fn_{entry:08X}(PPCContext *c);").unwrap();
        let list: Vec<_> = case.words.iter().map(|w| format!("{w:#x}")).collect();
        writeln!(
            words,
            "static const uint32_t words_{n}[] = {{{}}};",
            list.join(", ")
        )
        .unwrap();
        rows.push(format!(
            "{{\"{name}\", fn_{entry:08X}, {entry:#x}, {:#x}, words_{n}, {}, {}}}",
            case.base,
            case.words.len(),
            case.flags
        ));
    }
    writeln!(
        out,
        "}}\n\n{words}\nconst DiffCase g_diff_cases[] = {{\n    {},\n}};\nconst uint32_t g_diff_case_count = {count};",
        rows[..count].join(",\n    ")
    )
    .unwrap();
    for ((name, ..), row) in shared.iter().zip(&rows[count..]) {
        writeln!(out, "const DiffCase g_diff_{name} = {row};").unwrap();
    }
    (ir, out)
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().skip(1).collect();
    let [table, code] = &args[..] else {
        eprintln!("usage: ppc_diff_gen <table.cpp> <code.ll>");
        return ExitCode::FAILURE;
    };
    let (ir, out) = generate();
    for (path, text) in [(code, ir), (table, out)] {
        if let Err(err) = fs::write(path, text) {
            eprintln!("write {path}: {err}");
            return ExitCode::FAILURE;
        }
    }
    ExitCode::SUCCESS
}

#[cfg(test)]
mod tests {
    use super::*;

    /// What makes an instruction a different one: its opcodes, the condition of a branch, and the last bit, which
    /// records a result or sets the link register.
    fn kind(word: u32) -> (u32, u32, u32) {
        let (op, extended, last) = (word >> 26, word >> 1 & 0x3FF, word & 1);
        // Without the hint.
        let branch = (word >> 21 & 30) << 2 | word >> 16 & 3;
        match op {
            // Arithmetic has a third source in the upper bits.
            59 | 63 if extended & 31 >= 18 => (op, extended & 31, last),
            19 if matches!(extended, 16 | 528) => (op, extended, branch << 1 | last),
            16 => (op, branch, last),
            19 | 31 | 59 | 63 => (op, extended, last),
            18 | 20 | 21 => (op, 0, last),
            _ => (op, 0, 0),
        }
    }

    #[test]
    fn every_instruction_of_a_cemu_patch_has_a_case() {
        let cases = build_all_cases().cases;
        let covered: std::collections::BTreeSet<_> = cases
            .iter()
            .flat_map(|case| &case.words)
            .map(|&word| kind(word))
            .collect();
        let missing: Vec<_> = include_str!("../cemu_patch/encodings.txt")
            .lines()
            .filter_map(|line| line.split_once(' '))
            .filter(|(word, _)| !covered.contains(&kind(u32::from_str_radix(word, 16).unwrap())))
            .map(|(_, text)| text)
            .collect();
        // These need the runtime's table of functions.
        assert_eq!(missing, ["blrl", "bctr", "bctrl"]);
    }
}
