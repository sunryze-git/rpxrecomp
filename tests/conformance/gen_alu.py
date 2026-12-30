#!/usr/bin/env python3
"""Generates the ALU conformance suites.

Every case is one 64x64 draw. Its pixel shader loads one or two RGBA32UI texels at the pixel's
position into R2 and R3, runs the instructions under test and exports R0, so each pixel is one
operand tuple and each output channel (lane) one variant of the instruction.

The main suite holds the opcodes the translator handles. The gap suite holds the R700 opcodes it
does not translate (from Mesa's r600_isa.h) and runs last on the console.
"""

import argparse
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from latte import (
    FMT_RGBA32F,
    FMT_RGBA32UI,
    OMOD_D2,
    OMOD_M2,
    OMOD_M4,
    PRED_ONE,
    PRED_ZERO,
    PS,
    PV,
    SRC_0,
    SRC_1,
    SRC_1_INT,
    SRC_HALF,
    SRC_M1_INT,
    Blob,
    Case,
    PixelRegs,
    const,
    gpr,
    group,
    f32,
    lit,
    op2,
    op3,
    rel,
    write_suite,
)

# Bump when cases, operands or the file layout change, so old results are not compared to new cases.
SUITE_VERSION = 2
W = H = 64
N = W * H


class Rng:
    """xorshift32, so the operand sets do not depend on the Python version."""

    def __init__(self, seed):
        self.state = seed

    def bits(self):
        x = self.state
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        self.state = x
        return x

    def below(self, n):
        return self.bits() % n

    def nice(self, spread=20):
        # A normal float with an exponent near 1.0.
        e = 127 - spread + self.below(2 * spread + 1)
        return (self.bits() & 0x80000000) | (e << 23) | (self.bits() & 0x7FFFFF)

    def wide(self):
        return self.bits()

    def mixed(self):
        k = self.below(4)
        return self.nice() if k < 2 else self.nice(3) if k == 2 else self.wide()


FLOAT_SPECIALS = [
    0x00000000,
    0x80000000,
    0x00000001,
    0x80000001,
    0x007FFFFF,
    0x807FFFFF,
    0x00400000,
    0x80400000,
    0x00000400,
    0x00800000,
    0x80800000,
    0x00800001,
    0x01000000,
    f32(1.0),
    f32(-1.0),
    f32(0.5),
    f32(-0.5),
    f32(2.0),
    f32(-2.0),
    f32(1.5),
    f32(-3.0),
    0x3F800001,
    0x3F7FFFFF,
    0x7E800000,
    0xFE800000,
    0x7F000000,
    0xFF000000,
    0x7E7FFFFF,
    0x7F7FFFFF,
    0xFF7FFFFF,
    0x7F800000,
    0xFF800000,
    0x7FC00000,
    0xFFC00000,
    0x7FC12345,
    0xFF812345,
    0x7F800001,
    0x7FBFFFFF,
    f32(3.0),
    0x40490FDB,
    0x3EAAAAAB,
    0x4B000000,
    0x4AFFFFFF,
    0x4F000000,
    0xCF000000,
    0x4F800000,
    0x5F800000,
    0x1F800000,
    0x3EFFFFFF,
    f32(2.5),
    f32(-2.5),
    0x34000000,
    0x33800000,
]
INT_SPECIALS = [
    0,
    1,
    2,
    3,
    0xFFFFFFFF,
    0xFFFFFFFE,
    0x80000000,
    0x80000001,
    0x7FFFFFFF,
    0x7FFFFFFE,
    0x0000FFFF,
    0x00010000,
    0xFFFF0000,
    0x12345678,
    0xDEADBEEF,
    0x3F800000,
    0xBF800000,
    0x7F800000,
    0x7FC00000,
    0x00800000,
    0x55555555,
    0xAAAAAAAA,
    0x40000000,
    0xC0000000,
    1000,
    0xFFFFFC18,
    0x00FFFFFF,
    0x01000000,
    *range(4, 34),
    0x40,
    0x100,
    0xFFFFFFE0,
    0x3F,
    0xFFFFFFDF,
    0x7F,
]
TERNARY_SET = [
    0x00000000,
    0x80000000,
    f32(1.0),
    f32(-1.0),
    f32(0.5),
    f32(2.0),
    f32(-2.0),
    0x00000001,
    0x00800000,
    0x7F7FFFFF,
    0x7F800000,
    0xFF800000,
    0x7FC00000,
    0x3F800001,
    0x00000002,
    0xFFFFFFFF,
]


def fill(values, count, gen):
    values = list(dict.fromkeys(values))
    while len(values) < count:
        values.append(gen())
    return values[:count]


def texels(rows):
    """rows: N texels of 4 words, in pixel order."""
    return Blob(W, H, [w & 0xFFFFFFFF for t in rows for w in t])


def unary_values(rng):
    vals = list(FLOAT_SPECIALS) + list(INT_SPECIALS)
    for e in range(256):
        for m in (0, 1, 0x400000, 0x7FFFFF, rng.bits() & 0x7FFFFF):
            vals += [(e << 23) | m, 0x80000000 | (e << 23) | m]
    vals += [f32(float(i)) for i in range(-300, 301)]
    vals += [i & 0xFFFFFFFF for i in range(-300, 301)]
    vals += [f32(i / 4) for i in range(-64, 65)]
    vals += [f32(i / 256) for i in range(-512, 513)]
    vals = list(dict.fromkeys(vals))
    while len(vals) < 4 * N:
        vals.append(rng.mixed())
    return vals[: 4 * N]


def grid_pairs(values, rng, nice):
    """x, y: the full grid of values; z, w: a random pair."""
    assert len(values) == W
    rows = []
    for p in range(N):
        c = rng.mixed() if nice else rng.bits()
        if nice and rng.below(4) == 0:
            # Close magnitudes, for cancellation in ADD and the compares.
            d = (c ^ 0x80000000) + rng.below(5) - 2
        elif not nice and rng.below(2):
            d = rng.below(40)
        else:
            d = rng.mixed() if nice else rng.bits()
        rows.append((values[p // W], values[p % W], c, d))
    return texels(rows)


def ternary(rng):
    rows0, rows1 = [], []
    for p in range(N):
        rows0.append((TERNARY_SET[p >> 8], TERNARY_SET[(p >> 4) & 15], TERNARY_SET[p & 15], rng.mixed()))
        a, b = rng.nice(), rng.nice()
        k = rng.below(3)
        if k == 0:
            # c close to -a*b, where a fused and an unfused multiply-add differ the most.
            prod = struct.unpack("<f", struct.pack("<I", a))[0] * struct.unpack("<f", struct.pack("<I", b))[0]
            c = (f32(-prod) + rng.below(9) - 4) & 0xFFFFFFFF
        else:
            c = rng.mixed()
        rows1.append((a, b, c, rng.mixed()))
    return texels(rows0), texels(rows1)


def vectors(rng):
    specials = list(dict.fromkeys(FLOAT_SPECIALS))
    one = f32(1.0)
    rows0, rows1 = [], []
    for s in specials:
        for k in range(4):
            a = [one, f32(2.0), f32(-3.0), f32(0.5)]
            a[k] = s
            rows0.append(a)
            rows1.append([f32(4.0), f32(-1.0), f32(0.25), one])
            b = [one, one, one, one]
            b[(k + 1) % 4] = s
            rows0.append([s, one, f32(-1.0), 0])
            rows1.append(b)
    while len(rows0) < N:
        a = [rng.mixed() for _ in range(4)]
        b = [rng.mixed() for _ in range(4)]
        if rng.below(3) == 0:
            # A dot product that cancels: a.x*b.x = -(a.y*b.y).
            b[1] = b[0]
            a[1] = a[0] ^ 0x80000000
        rows0.append(a)
        rows1.append(b)
    return texels(rows0[:N]), texels(rows1[:N])


def directions(rng):
    vals = [0, 0x80000000, f32(1.0), f32(-1.0), f32(0.5), f32(-2.0), 0x00000001, 0x7F800000, 0xFF800000, 0x7FC00000]
    rows = []
    for x in vals:
        for y in vals:
            for z in vals:
                rows.append((x, y, z, 0))
    while len(rows) < N:
        x, y, z = (rng.nice(4) for _ in range(3))
        k = rng.below(4)
        if k == 0:
            y = x ^ (rng.bits() & 0x80000000)  # tie between |x| and |y|
        elif k == 1:
            z = x ^ (rng.bits() & 0x80000000)
        rows.append((x, y, z, rng.mixed()))
    return texels(rows[:N])


def mova_floats(rng):
    vals = [f32(i / 4) for i in range(-16, 46)] + [
        0x80000000,
        f32(-0.5),
        f32(0.5),
        f32(1.5),
        f32(2.5),
        f32(-3.5),
        0x3EFFFFFF,
        0xBEFFFFFF,
        0x3F7FFFFF,
        0x4130FFFF,
    ]
    return texels([(vals[p % len(vals)], rng.mixed(), rng.mixed(), rng.mixed()) for p in range(N)])


def mova_ints(rng):
    return texels([((p % 16) - 4 & 0xFFFFFFFF, rng.bits(), rng.bits(), rng.bits()) for p in range(N)])


class Builder:
    def __init__(self, float_target):
        self.rng = Rng(0x6C8E9CF5)
        self.float_target = float_target
        self.blobs, self.blob_ids, self.cases, self.manifest = [], {}, [], []
        vals = unary_values(self.rng)
        self.blob("unary", Blob(W, H, vals))
        self.blob(
            "float_pairs",
            grid_pairs(
                fill(FLOAT_SPECIALS + [0xFFFFFFFF, 0x7FFFFFFF, 2, 3, 31, 32, 0x12345678], W, lambda: self.rng.nice()),
                self.rng,
                True,
            ),
        )
        self.blob("int_pairs", grid_pairs(fill(INT_SPECIALS, W, self.rng.bits), self.rng, False))
        t0, t1 = ternary(self.rng)
        self.blob("ternary_grid", t0)
        self.blob("ternary_random", t1)
        v0, v1 = vectors(self.rng)
        self.blob("vec_a", v0)
        self.blob("vec_b", v1)
        self.blob("directions", directions(self.rng))
        self.blob("mova_floats", mova_floats(self.rng))
        self.blob("mova_ints", mova_ints(self.rng))

    def blob(self, name, blob):
        self.blob_ids[name] = len(self.blobs)
        self.blobs.append((name, blob))

    def add(self, name, body, inputs, lanes, out=None, op=None, kind="", int_result=False, kill=False):
        if out is None:
            out = FMT_RGBA32UI if int_result else self.float_target
        ids = tuple(self.blob_ids[b] for b in inputs)
        self.cases.append(Case(name, body, out, ids, W, H, PixelRegs(kill=kill)))
        self.manifest.append(
            {
                "name": name,
                "op": op,
                "kind": kind,
                "inputs": list(inputs),
                "lanes": lanes,
                "int_result": int_result,
                "out_format": out,
            }
        )


# Operand shorthands: a, b, c, d are R2.xyzw (tex0), e, f, g, h are R3.xyzw (tex1).
A, B, C, D = (gpr(2, k) for k in range(4))
E, F, G, Hh = (gpr(3, k) for k in range(4))


def one_per_group(insts):
    return [group(i) for i in insts]


def preload(dst, words):
    return group(*(op2(0x19, dst, k, lit(k)) for k in range(4)), literals=words)


OP2_FLOAT_BINARY = {
    0x00: "ADD",
    0x01: "MUL",
    0x02: "MUL_IEEE",
    0x03: "MAX",
    0x04: "MIN",
    0x05: "MAX_DX10",
    0x06: "MIN_DX10",
    0x08: "SETE",
    0x09: "SETGT",
    0x0A: "SETGE",
    0x0B: "SETNE",
    0x0C: "SETE_DX10",
    0x0D: "SETGT_DX10",
    0x0E: "SETGE_DX10",
    0x0F: "SETNE_DX10",
}
OP2_INT_BINARY = {
    0x30: "AND_INT",
    0x31: "OR_INT",
    0x32: "XOR_INT",
    0x34: "ADD_INT",
    0x35: "SUB_INT",
    0x36: "MAX_INT",
    0x37: "MIN_INT",
    0x38: "MAX_UINT",
    0x39: "MIN_UINT",
    0x3A: "SETE_INT",
    0x3B: "SETGT_INT",
    0x3C: "SETGE_INT",
    0x3D: "SETNE_INT",
    0x3E: "SETGT_UINT",
    0x3F: "SETGE_UINT",
    0x70: "ASHR_INT",
    0x71: "LSHR_INT",
    0x72: "LSHL_INT",
    0x73: "MULLO_INT",
    0x74: "MULHI_INT",
    0x75: "MULLO_UINT",
    0x76: "MULHI_UINT",
}
OP2_FLOAT_UNARY = {
    0x10: "FRACT",
    0x11: "TRUNC",
    0x12: "CEIL",
    0x13: "RNDNE",
    0x14: "FLOOR",
    0x19: "MOV",
    0x61: "EXP_IEEE",
    0x62: "LOG_CLAMPED",
    0x63: "LOG_IEEE",
    0x64: "RECIP_CLAMPED",
    0x65: "RECIP_FF",
    0x66: "RECIP_IEEE",
    0x67: "RECIPSQRT_CLAMPED",
    0x68: "RECIPSQRT_FF",
    0x69: "RECIPSQRT_IEEE",
    0x6A: "SQRT_IEEE",
    0x6E: "SIN",
    0x6F: "COS",
}
# name, int result, int input
OP2_CONVERT = {
    0x6B: ("FLT_TO_INT", True),
    0x6C: ("INT_TO_FLT", False),
    0x6D: ("UINT_TO_FLT", False),
    0x79: ("FLT_TO_UINT", True),
    0x33: ("NOT_INT", True),
}
OP2_PRED_FLOAT = {0x20: "PRED_SETE", 0x21: "PRED_SETGT", 0x22: "PRED_SETGE", 0x23: "PRED_SETNE"}
OP2_PRED_INT = {0x42: "PRED_SETE_INT", 0x43: "PRED_SETGT_INT", 0x44: "PRED_SETGE_INT", 0x45: "PRED_SETNE_INT"}
OP2_KILL_FLOAT = {0x2C: "KILLE", 0x2D: "KILLGT", 0x2E: "KILLGE", 0x2F: "KILLNE"}
OP2_KILL_INT = {0x46: "KILLE_INT", 0x47: "KILLGT_INT", 0x48: "KILLGE_INT", 0x49: "KILLNE_INT"}
OP3_MAIN = {
    0x10: "MULADD",
    0x11: "MULADD_M2",
    0x12: "MULADD_M4",
    0x13: "MULADD_D2",
    0x14: "MULADD_IEEE",
    0x18: "CNDE",
    0x19: "CNDGT",
    0x1A: "CNDGE",
    0x1C: "CNDE_INT",
    0x1D: "CNDGT_INT",
    0x1E: "CNDGE_INT",
}

# R700 ALU opcodes in Mesa's r600_isa.h that the translator does not handle, plus MOVA_GPR_INT,
# which Mesa lists for R600 only but the translator accepts.
GAP_OP2 = {
    0x07: ("FREXP_64", 1),
    0x17: ("ADD_64", 2),
    0x1B: ("MUL_64", 2),
    0x1C: ("FLT64_TO_FLT32", 1),
    0x1D: ("FLT32_TO_FLT64", 1),
    0x1E: ("PRED_SETGT_UINT", 2),
    0x1F: ("PRED_SETGE_UINT", 2),
    0x24: ("PRED_SET_INV", 1),
    0x25: ("PRED_SET_POP", 2),
    0x26: ("PRED_SET_CLR", 0),
    0x27: ("PRED_SET_RESTORE", 1),
    0x28: ("PRED_SETE_PUSH", 2),
    0x29: ("PRED_SETGT_PUSH", 2),
    0x2A: ("PRED_SETGE_PUSH", 2),
    0x2B: ("PRED_SETNE_PUSH", 2),
    0x40: ("KILLGT_UINT", 2),
    0x41: ("KILLGE_UINT", 2),
    0x4A: ("PRED_SETE_PUSH_INT", 2),
    0x4B: ("PRED_SETGT_PUSH_INT", 2),
    0x4C: ("PRED_SETGE_PUSH_INT", 2),
    0x4D: ("PRED_SETNE_PUSH_INT", 2),
    0x4E: ("PRED_SETLT_PUSH_INT", 2),
    0x4F: ("PRED_SETLE_PUSH_INT", 2),
    0x53: ("MAX4", 1),
    0x60: ("MOVA_GPR_INT", 1),
    0x77: ("RECIP_INT", 1),
    0x78: ("RECIP_UINT", 1),
    0x7A: ("LDEXP_64", 2),
    0x7B: ("FRACT_64", 1),
    0x7C: ("PRED_SETGT_64", 2),
    0x7D: ("PRED_SETE_64", 2),
    0x7E: ("PRED_SETGE_64", 2),
}
GAP_OP3 = {
    0x08: "MULADD_64",
    0x09: "MULADD_64_M2",
    0x0A: "MULADD_64_M4",
    0x0B: "MULADD_64_D2",
    0x0C: "MUL_LIT",
    0x0D: "MUL_LIT_M2",
    0x0E: "MUL_LIT_M4",
    0x0F: "MUL_LIT_D2",
    0x15: "MULADD_IEEE_M2",
    0x16: "MULADD_IEEE_M4",
    0x17: "MULADD_IEEE_D2",
}
# These hang the console GPU: every later draw times out until a restart. They get their own suite.
GPU_HANG_OP2 = {0x7C, 0x7D, 0x7E}

SENTINEL_WORDS = [0xDEAD0000, 0xDEAD0001, 0xDEAD0002, 0xDEAD0003]
MOD_LANES = ["omod x2", "omod x4", "omod d2", "plain"]
CLAMP_LANES = ["clamp", "clamp x2", "clamp x4", "clamp d2"]


def binary_cases(b, ops, blob, int_result):
    for op, name in ops.items():
        b.add(
            name,
            one_per_group([op2(op, 0, 0, A, B), op2(op, 0, 1, B, A), op2(op, 0, 2, C, D), op2(op, 0, 3, D, C)]),
            [blob],
            ["op(a,b)", "op(b,a)", "op(c,d)", "op(d,c)"],
            op=op,
            kind="binary",
            int_result=int_result,
        )
        b.add(
            name + " srcmod",
            one_per_group(
                [
                    op2(op, 0, 0, -A, B),
                    op2(op, 0, 1, A, -B),
                    op2(op, 0, 2, A.absolute(), B),
                    op2(op, 0, 3, -A.absolute(), B.absolute()),
                ]
            ),
            [blob],
            ["op(-a,b)", "op(a,-b)", "op(|a|,b)", "op(-|a|,|b|)"],
            op=op,
            kind="binary",
            int_result=int_result,
        )


def modifier_cases(b, op, name, srcs, blob, int_result=False):
    omods = [OMOD_M2, OMOD_M4, OMOD_D2, 0]
    b.add(
        name + " omod",
        one_per_group([op2(op, 0, k, *srcs, omod=omods[k]) for k in range(4)]),
        [blob],
        MOD_LANES,
        op=op,
        kind="modifier",
        int_result=int_result,
    )
    b.add(
        name + " clamp",
        one_per_group([op2(op, 0, k, *srcs, clamp=True, omod=[0, OMOD_M2, OMOD_M4, OMOD_D2][k]) for k in range(4)]),
        [blob],
        CLAMP_LANES,
        op=op,
        kind="modifier",
        int_result=int_result,
    )


def unary_cases(b, op, name, int_result):
    b.add(
        name,
        one_per_group([op2(op, 0, k, gpr(2, k)) for k in range(4)]),
        ["unary"],
        ["op(a)", "op(b)", "op(c)", "op(d)"],
        op=op,
        kind="unary",
        int_result=int_result,
    )
    b.add(
        name + " srcmod",
        one_per_group([op2(op, 0, 0, -A), op2(op, 0, 1, B.absolute()), op2(op, 0, 2, -C.absolute()), op2(op, 0, 3, D)]),
        ["unary"],
        ["op(-a)", "op(|b|)", "op(-|c|)", "op(d)"],
        op=op,
        kind="unary",
        int_result=int_result,
    )


def predicate_body(op, x, y):
    return [
        group(op2(0x19, 0, 1, const(SRC_0)), op2(0x19, 0, 2, const(SRC_0))),
        group(op2(op, 0, 0, x, y, update_pred=True)),
        group(op2(0x19, 0, 1, const(SRC_1), pred_sel=PRED_ONE), op2(0x19, 0, 2, const(SRC_1), pred_sel=PRED_ZERO)),
        group(op2(op, 0, 3, y, x)),
    ]


PRED_LANES = ["dst op(a,b)", "1.0 if predicate", "1.0 if not predicate", "dst op(b,a)"]


def kill_body(op, x, y):
    return [preload(0, SENTINEL_WORDS), group(op2(0x19, 0, 0, A), op2(0x19, 0, 1, B)), group(op2(op, 0, 3, x, y))]


KILL_LANES = ["a", "b", "0xDEAD0002", "dst of op(a,b); all lanes 0xCDCDCDCD if killed"]


def main_suite(b):
    # The input and output paths: these must match before any opcode result means anything.
    for out, tag in ((FMT_RGBA32UI, "u32"), (FMT_RGBA32F, "f32")):
        b.add(
            f"IDENTITY {tag}",
            [group(*(op2(0x19, 0, k, gpr(2, k)) for k in range(4)))],
            ["unary"],
            ["a", "b", "c", "d"],
            out=out,
            op=0x19,
            kind="identity",
            int_result=out == FMT_RGBA32UI,
        )
    b.add(
        "NOP",
        [preload(0, SENTINEL_WORDS), group(op2(0x1A, 0, 0, A))],
        ["unary"],
        ["NOP dst", "0xDEAD0001", "0xDEAD0002", "0xDEAD0003"],
        op=0x1A,
        kind="misc",
        int_result=True,
    )

    binary_cases(b, OP2_FLOAT_BINARY, "float_pairs", False)
    binary_cases(b, OP2_INT_BINARY, "int_pairs", True)
    for op, name in OP2_FLOAT_UNARY.items():
        unary_cases(b, op, name, False)
    for op, (name, int_result) in OP2_CONVERT.items():
        unary_cases(b, op, name, int_result)

    for ops, blob in ((OP2_PRED_FLOAT, "float_pairs"), (OP2_PRED_INT, "int_pairs")):
        for op, name in ops.items():
            b.add(name, predicate_body(op, A, B), [blob], PRED_LANES, op=op, kind="predicate", int_result=True)
            b.add(
                name + " random", predicate_body(op, C, D), [blob], PRED_LANES, op=op, kind="predicate", int_result=True
            )
    for ops, blob in ((OP2_KILL_FLOAT, "float_pairs"), (OP2_KILL_INT, "int_pairs")):
        for op, name in ops.items():
            b.add(name, kill_body(op, A, B), [blob], KILL_LANES, op=op, kind="kill", int_result=True, kill=True)
            b.add(
                name + " random",
                kill_body(op, C, D),
                [blob],
                KILL_LANES,
                op=op,
                kind="kill",
                int_result=True,
                kill=True,
            )

    for op, name, blob in (
        (0x15, "MOVA", "mova_floats"),
        (0x16, "MOVA_FLOOR", "mova_floats"),
        (0x18, "MOVA_INT", "mova_ints"),
    ):
        b.add(
            name + " dst",
            [preload(0, SENTINEL_WORDS)] + one_per_group([op2(op, 0, k, gpr(2, k)) for k in range(4)]),
            ["unary"],
            ["dst op(a)", "dst op(b)", "dst op(c)", "dst op(d)"],
            op=op,
            kind="mova",
            int_result=True,
        )
        # R4..R19.x hold 0xA0000000 + n and R[8 + AR].x stays inside them, away from the unloaded R3.
        table = [group(op2(0x19, n, 0, lit(0)), literals=[0xA0000000 + n]) for n in range(4, 20)]
        b.add(
            name + " relative",
            table
            + [
                preload(0, SENTINEL_WORDS),
                group(op2(op, 0, 0, A)),
                group(op2(0x1A, 0, 0, const(SRC_0), write=False)),
                group(op2(0x19, 0, 1, rel(8, 0))),
                group(op2(0x19, 0, 2, A)),
            ],
            [blob],
            ["dst op(a)", "R[8+AR].x", "a", "0xDEAD0003"],
            op=op,
            kind="mova",
            int_result=True,
        )

    for op, name in ((0x50, "DOT4"), (0x51, "DOT4_IEEE")):
        omods = [0, OMOD_M2, 0, OMOD_D2]
        b.add(
            name,
            [group(*(op2(op, 0, k, gpr(2, k), gpr(3, k), omod=omods[k], clamp=k == 2) for k in range(4)))],
            ["vec_a", "vec_b"],
            ["dot(a,e)", "dot x2", "dot clamp", "dot d2"],
            op=op,
            kind="reduction",
        )
        b.add(
            name + " srcmod",
            [
                group(
                    op2(op, 0, 0, -A, E),
                    op2(op, 0, 1, B, F.absolute()),
                    op2(op, 0, 2, -C.absolute(), G),
                    op2(op, 0, 3, D, -Hh),
                )
            ],
            ["vec_a", "vec_b"],
            ["dot(-a.x,|f|,-|c|,-h)"] * 4,
            op=op,
            kind="reduction",
        )
    cube = lambda k_mods: group(
        op2(0x52, 0, 0, C, B, **k_mods[0]),
        op2(0x52, 0, 1, C, A, **k_mods[1]),
        op2(0x52, 0, 2, A, C, **k_mods[2]),
        op2(0x52, 0, 3, B, A, **k_mods[3]),
    )
    b.add("CUBE", [cube([{}] * 4)], ["directions"], ["tc", "sc", "2*ma", "face"], op=0x52, kind="reduction")
    b.add(
        "CUBE clamp",
        [cube([{"clamp": True}, {"omod": OMOD_M2}, {"clamp": True}, {"clamp": True}])],
        ["directions"],
        ["tc clamp", "sc x2", "2*ma clamp", "face clamp"],
        op=0x52,
        kind="reduction",
    )

    for op, name in OP3_MAIN.items():
        b.add(
            name,
            one_per_group(
                [op3(op, 0, 0, A, B, C), op3(op, 0, 1, -A, B, C), op3(op, 0, 2, A, B, -C), op3(op, 0, 3, E, F, G)]
            ),
            ["ternary_grid", "ternary_random"],
            ["op(a,b,c)", "op(-a,b,c)", "op(a,b,-c)", "op(e,f,g)"],
            op=op,
            kind="ternary",
        )
    for op, name in ((0x10, "MULADD"), (0x14, "MULADD_IEEE"), (0x19, "CNDGT")):
        b.add(
            name + " clamp",
            one_per_group(
                [
                    op3(op, 0, 0, A, B, C, clamp=True),
                    op3(op, 0, 1, E, F, G, clamp=True),
                    op3(op, 0, 2, A, B, C),
                    op3(op, 0, 3, E, F, G),
                ]
            ),
            ["ternary_grid", "ternary_random"],
            ["clamp op(a,b,c)", "clamp op(e,f,g)", "op(a,b,c)", "op(e,f,g)"],
            op=op,
            kind="modifier",
        )

    for op, name in ((0x00, "ADD"), (0x01, "MUL"), (0x02, "MUL_IEEE"), (0x05, "MAX_DX10"), (0x09, "SETGT")):
        modifier_cases(b, op, name, [A, B], "float_pairs")
    for op, name in (
        (0x19, "MOV"),
        (0x14, "FLOOR"),
        (0x10, "FRACT"),
        (0x66, "RECIP_IEEE"),
        (0x6A, "SQRT_IEEE"),
        (0x61, "EXP_IEEE"),
        (0x63, "LOG_IEEE"),
        (0x6E, "SIN"),
        (0x6C, "INT_TO_FLT"),
    ):
        modifier_cases(b, op, name, [A], "unary")
    modifier_cases(b, 0x34, "ADD_INT", [A, B], "int_pairs", int_result=True)
    modifier_cases(b, 0x0D, "SETGT_DX10", [A, B], "float_pairs", int_result=True)

    # Forwarding through PV and PS.
    b.add(
        "PVPS forward",
        [
            group(op2(0x00, 16, 0, A, B), op2(0x02, 16, 1, A, B), op2(0x66, 16, 2, A)),
            group(op2(0x19, 0, 0, PV[0]), op2(0x19, 0, 1, PV[1]), op2(0x19, 0, 2, PS), op2(0x00, 0, 3, PV[0], PS)),
        ],
        ["float_pairs"],
        ["PV.x of ADD", "PV.y of MUL_IEEE", "PS of RECIP_IEEE", "PV.x + PS"],
        kind="forward",
    )
    b.add(
        "PVPS masked",
        [
            preload(16, SENTINEL_WORDS),
            group(
                op2(0x00, 16, 0, A, B, write=False, omod=OMOD_M2, clamp=True),
                op2(0x14, 16, 1, A, write=False),
                op2(0x6A, 16, 3, A, write=False),
            ),
            group(op2(0x19, 0, 0, PV[0]), op2(0x19, 0, 1, PV[1]), op2(0x19, 0, 2, PS), op2(0x19, 0, 3, gpr(16, 0))),
        ],
        ["float_pairs"],
        ["PV.x of masked ADD x2 clamp", "PV.y of masked FLOOR", "PS of masked SQRT", "R16.x (unwritten)"],
        kind="forward",
        out=FMT_RGBA32UI,
        int_result=True,
    )
    b.add(
        "PVPS vector in trans",
        [
            group(op2(0x00, 16, 0, A, B), op2(0x01, 17, 0, A, B, trans=True)),
            group(op2(0x19, 0, 0, PV[0]), op2(0x19, 0, 1, PS), op2(0x19, 0, 2, gpr(16, 0))),
            group(op2(0x19, 0, 3, gpr(17, 0))),
        ],
        ["float_pairs"],
        ["PV.x of ADD", "PS of MUL in trans", "R16.x", "R17.x"],
        kind="forward",
    )

    # Literal constants and the inline constant selects.
    for tag, words in (
        ("A", [0x7FC12345, 0x7F800001, 0x00000001, 0x80000000]),
        ("B", [0x7F7FFFFF, 0xFF800000, 0x807FFFFF, 0xFFFFFFFF]),
    ):
        b.add(
            f"LITERAL mov {tag}",
            [group(op2(0x19, 0, k, lit(0)), literals=[words[k]]) for k in range(4)],
            ["unary"],
            [f"MOV {w:#010x}" for w in words],
            kind="literal",
            out=FMT_RGBA32UI,
            int_result=True,
        )
    b.add(
        "LITERAL arith",
        [
            group(op2(0x00, 0, 0, A, lit(0)), literals=[0x7FC12345]),
            group(op2(0x01, 0, 1, A, lit(1)), literals=[0, 0x00000003]),
            group(op2(0x19, 0, 2, -lit(2)), literals=[0, 0, 0x7FC00001]),
            group(op2(0x19, 0, 3, lit(3).absolute()), literals=[0, 0, 0, 0xFFFFFFFF]),
        ],
        ["unary"],
        ["a + 0x7FC12345", "a * 0x00000003", "-0x7FC00001", "|0xFFFFFFFF|"],
        kind="literal",
        out=FMT_RGBA32UI,
        int_result=True,
    )
    b.add(
        "CONST 248-251",
        one_per_group([op2(0x19, 0, k, const(s)) for k, s in enumerate((SRC_0, SRC_1, SRC_1_INT, SRC_M1_INT))]),
        ["unary"],
        ["0.0", "1.0", "1 int", "-1 int"],
        kind="constant",
        out=FMT_RGBA32UI,
        int_result=True,
    )
    b.add(
        "CONST 252 and modifiers",
        one_per_group(
            [
                op2(0x19, 0, 0, const(SRC_HALF)),
                op2(0x19, 0, 1, -const(SRC_0)),
                op2(0x19, 0, 2, const(SRC_M1_INT).absolute()),
                op2(0x00, 0, 3, A, const(SRC_HALF)),
            ]
        ),
        ["unary"],
        ["0.5", "-(0.0)", "|-1 int|", "a + 0.5"],
        kind="constant",
        out=FMT_RGBA32UI,
        int_result=True,
    )


def gap_suite(b, hang=False):
    for op, (name, srcs) in GAP_OP2.items():
        if (op in GPU_HANG_OP2) != hang:
            continue
        operands = [[], [A], [A, B]][srcs]
        blob = "unary" if srcs < 2 else "float_pairs"
        b.add(
            name,
            [preload(0, SENTINEL_WORDS)] + one_per_group([op2(op, 0, 0, *operands)]),
            [blob],
            ["dst op(a,b)", "0xDEAD0001", "0xDEAD0002", "0xDEAD0003"],
            op=op,
            kind="gap",
            int_result=True,
        )
    if hang:
        return
    for op, name in GAP_OP3.items():
        b.add(
            name,
            one_per_group([op3(op, 0, 0, A, B, C), op3(op, 0, 1, E, F, G)])
            + [group(op2(0x19, 0, 2, const(SRC_0)), op2(0x19, 0, 3, const(SRC_0)))],
            ["ternary_grid", "ternary_random"],
            ["op(a,b,c)", "op(e,f,g)", "0", "0"],
            op=op,
            kind="gap",
            int_result=True,
        )


def hang_suite(b):
    gap_suite(b, hang=True)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("out", help="output directory")
    args = p.parse_args()
    os.makedirs(args.out, exist_ok=True)
    for suite, build in (("alu", main_suite), ("alu_gaps", gap_suite), ("alu_hang", hang_suite)):
        b = Builder(FMT_RGBA32F)
        build(b)
        crc = write_suite(
            os.path.join(args.out, suite + ".suite"),
            f"{suite} v{SUITE_VERSION}",
            [blob for _, blob in b.blobs],
            b.cases,
        )
        with open(os.path.join(args.out, suite + ".json"), "w") as fh:
            json.dump(
                {
                    "suite": suite,
                    "version": SUITE_VERSION,
                    "crc": crc,
                    "blobs": [name for name, _ in b.blobs],
                    "cases": b.manifest,
                },
                fh,
                indent=1,
            )
        print(f"{suite}: {len(b.cases)} cases, crc {crc:08x}")


if __name__ == "__main__":
    main()
