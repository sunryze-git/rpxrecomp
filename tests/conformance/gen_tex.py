#!/usr/bin/env python3
"""Generates the texture and sampler conformance suites.

Every case is one draw into an RGBA32UI target, so each pixel holds the raw bits of one TEX result.
The fixture puts the integer pixel position in R1 and loads coordinate textures on units 0 and 1
into R2 and R3 with LD. The texture under test is on unit 2 (and up), its sampler on the same unit.
Coordinates come from those textures, never from interpolation, so both sides sample at the same
bits.

Suites: tex_format (format decode and component maps), tex_filter (filter weights, LOD and mip
selection, anisotropy), tex_address (clamp modes, borders, cube faces, arrays, depth compare),
tex_inst (every TEX instruction and its fields), tex_tiling (where each texel of a tiled volume
lies in memory), and tex_risky (encodings outside what GX2 or the R700 documentation define), which
runs last.
"""

import argparse
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_alu import FLOAT_SPECIALS, INT_SPECIALS, Rng
from latte import (
    DEFAULT_COMP_MAP,
    Binding,
    CLAMP_BORDER,
    CLAMP_HALF_BORDER,
    CLAMP_LAST,
    CLAMP_MIRROR,
    CLAMP_MIRROR_ONCE_BORDER,
    CLAMP_MIRROR_ONCE_HALF_BORDER,
    CLAMP_WRAP,
    DIM_1D,
    DIM_1D_ARRAY,
    DIM_2D,
    DIM_2D_ARRAY,
    DIM_3D,
    DIM_CUBE,
    FMT_RGBA32UI,
    SEL_MASK,
    Sampler,
    TEX_GATHER4,
    TEX_GET_GRADIENTS_H,
    TEX_GET_GRADIENTS_V,
    TEX_GET_LOD,
    TEX_GET_NUM_SAMPLES,
    TEX_GET_RESINFO,
    TEX_LD,
    TEX_SAMPLE,
    TEX_SAMPLE_C,
    TEX_SAMPLE_C_G,
    TEX_SAMPLE_C_G_L,
    TEX_SAMPLE_C_G_LB,
    TEX_SAMPLE_C_G_LZ,
    TEX_SAMPLE_C_L,
    TEX_SAMPLE_C_LB,
    TEX_SAMPLE_C_LZ,
    TEX_SAMPLE_G,
    TEX_SAMPLE_G_L,
    TEX_SAMPLE_G_LB,
    TEX_SAMPLE_G_LZ,
    TEX_SAMPLE_L,
    TEX_SAMPLE_LB,
    TEX_SAMPLE_LZ,
    TEX_SET_GRADIENTS_H,
    TEX_SET_GRADIENTS_V,
    TILE_LINEAR_ALIGNED,
    Tex,
    TexCase,
    Texture,
    f32,
    format_bits,
    group,
    is_block_compressed,
    level_extent,
    lit,
    offset_tile,
    op2,
    sampler_words,
    tex_fixture,
    write_tex_suite,
)

# Bump when cases, data or the file layout change, so old results are not compared to new cases.
SUITE_VERSION = 1
UNIT = 2  # texture and sampler unit under test

TEX_NAMES = {
    TEX_LD: "LD",
    TEX_GET_RESINFO: "GET_TEXTURE_RESINFO",
    TEX_GET_NUM_SAMPLES: "GET_NUMBER_OF_SAMPLES",
    TEX_GET_LOD: "GET_LOD",
    TEX_GET_GRADIENTS_H: "GET_GRADIENTS_H",
    TEX_GET_GRADIENTS_V: "GET_GRADIENTS_V",
    TEX_SET_GRADIENTS_H: "SET_GRADIENTS_H",
    TEX_SET_GRADIENTS_V: "SET_GRADIENTS_V",
    TEX_GATHER4: "GATHER4",
    TEX_SAMPLE: "SAMPLE",
    TEX_SAMPLE_L: "SAMPLE_L",
    TEX_SAMPLE_LB: "SAMPLE_LB",
    TEX_SAMPLE_LZ: "SAMPLE_LZ",
    TEX_SAMPLE_G: "SAMPLE_G",
    TEX_SAMPLE_G_L: "SAMPLE_G_L",
    TEX_SAMPLE_G_LB: "SAMPLE_G_LB",
    TEX_SAMPLE_G_LZ: "SAMPLE_G_LZ",
    TEX_SAMPLE_C: "SAMPLE_C",
    TEX_SAMPLE_C_L: "SAMPLE_C_L",
    TEX_SAMPLE_C_LB: "SAMPLE_C_LB",
    TEX_SAMPLE_C_LZ: "SAMPLE_C_LZ",
    TEX_SAMPLE_C_G: "SAMPLE_C_G",
    TEX_SAMPLE_C_G_L: "SAMPLE_C_G_L",
    TEX_SAMPLE_C_G_LB: "SAMPLE_C_G_LB",
    TEX_SAMPLE_C_G_LZ: "SAMPLE_C_G_LZ",
}

# GX2 surface formats: name, result class (float, uint or sint).
FORMATS = {
    0x001: ("UNORM_R8", "float"),
    0x002: ("UNORM_R4_G4", "float"),
    0x005: ("UNORM_R16", "float"),
    0x007: ("UNORM_R8_G8", "float"),
    0x008: ("UNORM_R5_G6_B5", "float"),
    0x00A: ("UNORM_R5_G5_B5_A1", "float"),
    0x00B: ("UNORM_R4_G4_B4_A4", "float"),
    0x00C: ("UNORM_A1_B5_G5_R5", "float"),
    0x00F: ("UNORM_R16_G16", "float"),
    0x011: ("UNORM_R24_X8", "float"),
    0x019: ("UNORM_R10_G10_B10_A2", "float"),
    0x01A: ("UNORM_R8_G8_B8_A8", "float"),
    0x01B: ("UNORM_A2_B10_G10_R10", "float"),
    0x01F: ("UNORM_R16_G16_B16_A16", "float"),
    0x031: ("UNORM_BC1", "float"),
    0x032: ("UNORM_BC2", "float"),
    0x033: ("UNORM_BC3", "float"),
    0x034: ("UNORM_BC4", "float"),
    0x035: ("UNORM_BC5", "float"),
    0x101: ("UINT_R8", "uint"),
    0x105: ("UINT_R16", "uint"),
    0x107: ("UINT_R8_G8", "uint"),
    0x10D: ("UINT_R32", "uint"),
    0x10F: ("UINT_R16_G16", "uint"),
    0x111: ("UINT_X24_G8", "uint"),
    0x119: ("UINT_R10_G10_B10_A2", "uint"),
    0x11A: ("UINT_R8_G8_B8_A8", "uint"),
    0x11B: ("UINT_A2_B10_G10_R10", "uint"),
    0x11C: ("UINT_G8_X24", "uint"),
    0x11D: ("UINT_R32_G32", "uint"),
    0x11F: ("UINT_R16_G16_B16_A16", "uint"),
    0x122: ("UINT_R32_G32_B32_A32", "uint"),
    0x201: ("SNORM_R8", "float"),
    0x205: ("SNORM_R16", "float"),
    0x207: ("SNORM_R8_G8", "float"),
    0x20F: ("SNORM_R16_G16", "float"),
    0x219: ("SNORM_R10_G10_B10_A2", "float"),
    0x21A: ("SNORM_R8_G8_B8_A8", "float"),
    0x21F: ("SNORM_R16_G16_B16_A16", "float"),
    0x234: ("SNORM_BC4", "float"),
    0x235: ("SNORM_BC5", "float"),
    0x301: ("SINT_R8", "sint"),
    0x305: ("SINT_R16", "sint"),
    0x307: ("SINT_R8_G8", "sint"),
    0x30D: ("SINT_R32", "sint"),
    0x30F: ("SINT_R16_G16", "sint"),
    0x319: ("SINT_R10_G10_B10_A2", "sint"),
    0x31A: ("SINT_R8_G8_B8_A8", "sint"),
    0x31D: ("SINT_R32_G32", "sint"),
    0x31F: ("SINT_R16_G16_B16_A16", "sint"),
    0x322: ("SINT_R32_G32_B32_A32", "sint"),
    0x41A: ("SRGB_R8_G8_B8_A8", "float"),
    0x431: ("SRGB_BC1", "float"),
    0x432: ("SRGB_BC2", "float"),
    0x433: ("SRGB_BC3", "float"),
    0x806: ("FLOAT_R16", "float"),
    0x80E: ("FLOAT_R32", "float"),
    0x810: ("FLOAT_R16_G16", "float"),
    0x811: ("FLOAT_D24_S8", "float"),
    0x816: ("FLOAT_R11_G11_B10", "float"),
    0x81C: ("FLOAT_X8_X24", "float"),
    0x81E: ("FLOAT_R32_G32", "float"),
    0x820: ("FLOAT_R16_G16_B16_A16", "float"),
    0x823: ("FLOAT_R32_G32_B32_A32", "float"),
}
# Channels of each base format, for the generators: element bits per channel, packed or not.
CHANNEL_BITS = {
    0x01: [8],
    0x02: [8],
    0x05: [16],
    0x06: [16],
    0x07: [8, 8],
    0x0D: [32],
    0x0E: [32],
    0x0F: [16, 16],
    0x10: [16, 16],
    0x1A: [8, 8, 8, 8],
    0x1D: [32, 32],
    0x1E: [32, 32],
    0x1F: [16, 16, 16, 16],
    0x20: [16, 16, 16, 16],
    0x22: [32] * 4,
    0x23: [32] * 4,
}
PACKED16 = {0x08, 0x0A, 0x0B, 0x0C}
PACKED32 = {0x11, 0x16, 0x19, 0x1B}
# 32-bit float depth with 8 stencil bits in a second word.
DEPTH64 = {0x1C}
DEPTH_FORMATS = {0x005: "D16", 0x011: "D24S8", 0x80E: "D32F", 0x811: "FLOAT_D24_S8", 0x81C: "D32F_S8"}

HALF_SPECIALS = [
    0x0000,
    0x8000,
    0x0001,
    0x03FF,
    0x0400,
    0x3C00,
    0xBC00,
    0x7BFF,
    0x7C00,
    0xFC00,
    0x7C01,
    0x7E00,
    0xFE00,
    0x7FFF,
    0x3BFF,
    0x3C01,
]


def fname(fmt):
    return FORMATS[fmt][0] if fmt in FORMATS else f"FMT_{fmt:03X}"


def pack_rows(words, size):
    return b"".join(struct.pack({1: "<B", 2: "<H", 4: "<I"}[size], w & ((1 << 8 * size) - 1)) for w in words)


def permuted(count, bits, k):
    """A permutation of count codes of the given width: channel k of texel i."""
    mult = [0x9E37, 0x7F4B, 0x3C6F, 0x5A29][k] | 1
    add = [0, 0x1234, 0x5678, 0x9ABC][k]
    mask = (1 << bits) - 1
    return [(i * mult + add) & mask for i in range(count)]


def float_channel(rng, count, k):
    vals = list(FLOAT_SPECIALS[k:]) + list(FLOAT_SPECIALS[:k]) + [f32(i / 16) for i in range(-64, 65)]
    while len(vals) < count:
        vals.append(rng.mixed())
    return vals[:count]


def int_channel(rng, count, k):
    vals = list(INT_SPECIALS[k:]) + list(INT_SPECIALS[:k])
    while len(vals) < count:
        vals.append(rng.bits())
    return vals[:count]


def bc_blocks(rng, fmt, count):
    base = fmt & 0x3F
    out = bytearray()

    def color_block(k):
        specials = [
            (0xFFFF, 0x0000, 0xE4E4E4E4),
            (0x0000, 0xFFFF, 0xE4E4E4E4),
            (0xF800, 0x07E0, 0x1B1B1B1B),
            (0x1234, 0x1234, 0xFFFFFFFF),
            (0x001F, 0xF800, 0x55AAFF00),
            (0x8410, 0x8410, 0x00000000),
            (0x7BEF, 0x8410, 0xFFAA5500),
            (0x8410, 0x7BEF, 0xFFAA5500),
        ]
        if k < len(specials):
            c0, c1, idx = specials[k]
        else:
            c0, c1, idx = rng.bits() & 0xFFFF, rng.bits() & 0xFFFF, rng.bits()
            if k % 4 == 0:
                c0, c1 = min(c0, c1), max(c0, c1)  # three-color mode with transparent black
        return struct.pack("<HHI", c0, c1, idx)

    def alpha_block(k):
        specials = [(255, 0), (0, 255), (128, 128), (255, 254), (1, 0), (0, 1), (127, 129), (129, 127)]
        if k < len(specials):
            a0, a1 = specials[k]
            idx = [0x000000000000, 0xFFFFFFFFFFFF, 0xFAC688FAC688, 0x053977053977][k % 4]
        else:
            a0, a1 = rng.bits() & 255, rng.bits() & 255
            idx = rng.bits() | (rng.bits() & 0xFFFF) << 32
        return bytes([a0, a1]) + idx.to_bytes(6, "little")

    for k in range(count):
        if base == 0x31:
            out += color_block(k)
        elif base == 0x32:
            out += (rng.bits() | rng.bits() << 32).to_bytes(8, "little") + color_block(k)
        elif base == 0x33:
            out += alpha_block(k) + color_block(k)
        elif base == 0x34:
            out += alpha_block(k)
        else:
            out += alpha_block(k) + alpha_block(k + 3)
    return bytes(out)


def decode_data(fmt, rng):
    """Texture contents for the decode cases: (width, height, bytes)."""
    base = fmt & 0x3F
    if 0x31 <= base <= 0x35:
        return 64, 64, bc_blocks(rng, fmt, 256)
    if base == 0x02:
        return 16, 16, bytes(range(256))
    if base in PACKED16:
        return 256, 256, pack_rows(permuted(65536, 16, 0), 2)
    if base in PACKED32:
        words = [0, 0xFFFFFFFF, 0x80000000, 0x7FFFFFFF] + [1 << k for k in range(32)] + [~(1 << k) for k in range(32)]
        words += [(c << o) for o in (0, 10, 11, 20, 22) for c in (0x3FF, 0x7FF, 0x7C0, 0x3E0, 0x200, 0x400, 1)]
        while len(words) < 128 * 128:
            words.append(rng.bits())
        return 128, 128, pack_rows(words, 4)
    if base in DEPTH64:
        depth = float_channel(rng, 64 * 64, 0)
        rest = int_channel(rng, 64 * 64, 1)
        return 64, 64, b"".join(struct.pack("<II", d, s) for d, s in zip(depth, rest))
    bits = CHANNEL_BITS[base]
    size = bits[0] // 8
    if size == 1:
        w = h = 16
    elif size == 2:
        w = h = 256 if len(bits) == 1 else 128
    else:
        w = h = 64
    n = w * h
    if size == 4:
        floaty = fmt & 0x800
        chans = [float_channel(rng, n, k) if floaty else int_channel(rng, n, k) for k in range(len(bits))]
    elif size == 2 and len(bits) > 1 and fmt & 0x800:
        chans = [HALF_SPECIALS[k:] + permuted(n, 16, k)[: n - len(HALF_SPECIALS) + k] for k in range(len(bits))]
    else:
        chans = [permuted(n, 8 * size, k) for k in range(len(bits))]
    words = [chans[k][i] for i in range(n) for k in range(len(bits))]
    return w, h, pack_rows(words, size)


class Suite:
    def __init__(self, name):
        self.name = name
        self.textures, self.tex_ids, self.cases, self.manifest = [], {}, [], []

    def texture(self, tex, key=None):
        key = key or (tex.dim, tex.fmt, tex.width, tex.height, tex.depth, tex.mips, tex.tile_mode, tex.data)
        if key not in self.tex_ids:
            self.tex_ids[key] = len(self.textures)
            self.textures.append(tex)
        return self.tex_ids[key]

    def coords(self, rows, width, height):
        """A coordinate texture: rows holds width * height tuples of four words."""
        assert len(rows) == width * height
        data = pack_rows([w for t in rows for w in t], 4)
        return self.texture(Texture(DIM_2D, FMT_RGBA32UI, width, height, 1, 1, data))

    def add(
        self,
        name,
        category,
        body,
        bindings,
        samplers=(),
        width=64,
        height=64,
        coords=(),
        result="float",
        lanes=None,
        **meta,
    ):
        """body: TEX instructions writing R0, or a list of clauses. coords: up to two coordinate textures."""
        clauses = tex_fixture(width, height, len(coords))
        clauses += [("tex", body)] if body and isinstance(body[0], Tex) else body
        binds = [Binding(u, t) for u, t in enumerate(coords)] + list(bindings)
        if len(name) >= 48:
            raise ValueError(f"name too long: {name}")
        self.cases.append(TexCase(name, clauses, binds, list(samplers), width, height))
        self.manifest.append(
            {"name": name, "category": category, "result": result, "lanes": lanes or ["x", "y", "z", "w"], **meta}
        )

    def write(self, out):
        crc = write_tex_suite(
            os.path.join(out, self.name + ".suite"), f"{self.name} v{SUITE_VERSION}", self.textures, self.cases
        )
        with open(os.path.join(out, self.name + ".json"), "w") as fh:
            json.dump({"suite": self.name, "version": SUITE_VERSION, "crc": crc, "cases": self.manifest}, fh, indent=1)
        size = os.path.getsize(os.path.join(out, self.name + ".suite"))
        pixels = sum(c.width * c.height for c in self.cases)
        print(
            f"{self.name}: {len(self.cases)} cases, {len(self.textures)} textures, suite {size >> 10} KiB, "
            f"result {pixels * 16 >> 10} KiB, crc {crc:08x}"
        )


def tex2d(fmt, w, h, data):
    return Texture(DIM_2D, fmt, w, h, 1, 1, data)


def centers(width, height, tw=None, th=None, dx=0.5, dy=0.5, z=0.0, w=0.0):
    """Normalized coordinates of texel (x + dx, y + dy) of a tw x th texture for each pixel."""
    tw, th = tw or width, th or height
    return [(f32((x + dx) / tw), f32((y + dy) / th), f32(z), f32(w)) for y in range(height) for x in range(width)]


def sample(op=TEX_SAMPLE_LZ, dst=0, src=2, unit=UNIT, **kw):
    return Tex(op, dst, src, unit, unit, **kw)


def point_sampler(unit=UNIT, **kw):
    return Sampler(unit, sampler_words(**kw))


def linear_sampler(unit=UNIT, **kw):
    kw.setdefault("mag", 1)
    kw.setdefault("min", 1)
    return Sampler(unit, sampler_words(**kw))


# Component maps: every selector in every channel, a reversal and rotations.
COMP_MAPS = [
    0x00000000,
    0x01010101,
    0x02020202,
    0x03030303,
    0x04040404,
    0x05050505,
    0x03020100,
    0x01020300,
    0x00040105,
    0x05040302,
]


def comp_map_name(m):
    return "".join("RGBA01"[(m >> s) & 7] if (m >> s) & 7 < 6 else "?" for s in (24, 16, 8, 0))


TILE_1D_THIN1, TILE_2D_THIN1 = 2, 4


def format_suite(s):
    rng = Rng(0x51A7E9C3)
    decoded = {}
    data_of = {fmt: decode_data(fmt, rng) for fmt in FORMATS}
    # The GPU hung on a bilinear read of a LINEAR_ALIGNED BC1 texture, so BC textures are tiled and last.
    order = sorted(FORMATS, key=lambda f: is_block_compressed(f))
    for fmt in order:
        name, result = FORMATS[fmt]
        w, h, data = data_of[fmt]
        tile = TILE_1D_THIN1 if is_block_compressed(fmt) else TILE_LINEAR_ALIGNED
        tid = s.texture(Texture(DIM_2D, fmt, w, h, 1, 1, data, tile))
        decoded[fmt] = (tid, w, h)
        meta = {"fmt": fmt, "texture": tid}
        s.add(
            f"LD {name}",
            "format decode",
            [Tex(TEX_LD, 0, 1, UNIT, UNIT, normalized=(0, 0, 0, 0))],
            [Binding(UNIT, tid)],
            [point_sampler()],
            w,
            h,
            result=result,
            op="LD",
            **meta,
        )
        cid = s.coords(centers(w, h), w, h)
        s.add(
            f"SAMPLE point {name}",
            "format decode",
            [sample()],
            [Binding(UNIT, tid)],
            [point_sampler()],
            w,
            h,
            coords=[cid],
            result=result,
            op="SAMPLE_LZ",
            **meta,
        )
        fw, fh = min(w, 64), min(h, 64)
        cid = s.coords(centers(fw, fh, w, h, 1.0, 0.75), fw, fh)
        s.add(
            f"SAMPLE linear {name}",
            "filter weight precision",
            [sample()],
            [Binding(UNIT, tid)],
            [linear_sampler()],
            fw,
            fh,
            coords=[cid],
            result=result,
            op="SAMPLE_LZ",
            note="bilinear at (x+1, y+0.75): x weights 1/2, y weights 1/4 and 3/4",
            **meta,
        )

    # The same data in a 2D tiled surface, which GX2CopySurface fills: checks both sides' tiling.
    for fmt in order:
        if fmt in DEPTH_FORMATS and fmt not in (0x005, 0x80E) or is_block_compressed(fmt):
            continue
        name, result = FORMATS[fmt]
        w, h, data = data_of[fmt]
        tid = s.texture(Texture(DIM_2D, fmt, w, h, 1, 1, data, TILE_2D_THIN1))
        s.add(
            f"LD tiled {name}",
            "format decode",
            [Tex(TEX_LD, 0, 1, UNIT, UNIT, normalized=(0, 0, 0, 0))],
            [Binding(UNIT, tid)],
            [point_sampler()],
            w,
            h,
            result=result,
            op="LD",
            fmt=fmt,
            texture=tid,
        )

    # Component maps on one format of each class, read with LD and with a point SAMPLE.
    classes = [
        0x001,
        0x007,
        0x01A,
        0x008,
        0x00C,
        0x00B,
        0x01B,
        0x816,
        0x80E,
        0x81E,
        0x823,
        0x806,
        0x105,
        0x31A,
        0x122,
        0x031,
        0x034,
        0x035,
        0x011,
        0x111,
        0x81C,
        0x41A,
    ]
    for fmt in classes:
        tid, w, h = decoded[fmt]
        cw, ch = min(w, 16), min(h, 16)
        cid = s.coords(centers(cw, ch, w, h), cw, ch)
        for m in COMP_MAPS:
            b = [Binding(UNIT, tid, comp_map=m)]
            meta = {"fmt": fmt, "texture": tid, "comp_map": m}
            s.add(
                f"map {comp_map_name(m)} LD {fname(fmt)}",
                "component map",
                [Tex(TEX_LD, 0, 1, UNIT, UNIT, normalized=(0, 0, 0, 0))],
                b,
                [point_sampler()],
                cw,
                ch,
                result=FORMATS[fmt][1],
                op="LD",
                **meta,
            )
            s.add(
                f"map {comp_map_name(m)} SMP {fname(fmt)}",
                "component map",
                [sample()],
                b,
                [point_sampler()],
                cw,
                ch,
                coords=[cid],
                result=FORMATS[fmt][1],
                op="SAMPLE_LZ",
                **meta,
            )


def half(v):
    return struct.unpack("<H", struct.pack("<e", v))[0]


def unorm(v, bits):
    return int(round(min(max(v, 0.0), 1.0) * ((1 << bits) - 1)))


def float11(v, mantissa):
    """Unsigned small float with a 5-bit exponent, for 11_11_10 (v >= 0, normal or zero)."""
    if v == 0:
        return 0
    h = half(v)
    return (h >> (10 - mantissa)) & ((1 << (5 + mantissa)) - 1)


def encode(fmt, chans):
    """Bytes of one texel from up to four channel values (floats; ints for integer formats)."""
    c = list(chans) + [0.0] * (4 - len(chans))
    base = fmt & 0x3F
    num = fmt & 0xF00
    if base == 0x01:
        return bytes([unorm(c[0], 8) if num == 0 else int(round(c[0] * 127)) & 0xFF])
    if base == 0x07:
        return bytes([unorm(c[0], 8), unorm(c[1], 8)])
    if base == 0x1A:
        if num == 0x200:
            return bytes(int(round(min(max(v, -1), 1) * 127)) & 0xFF for v in c)
        if num in (0x100, 0x300):
            return bytes(int(v) & 0xFF for v in c)
        return bytes(unorm(v, 8) for v in c)
    if base == 0x05:
        return struct.pack("<H", unorm(c[0], 16))
    if base == 0x0F:
        return struct.pack("<HH", unorm(c[0], 16), unorm(c[1], 16))
    if base == 0x1F:
        return struct.pack("<4H", *(unorm(v, 16) for v in c))
    if base == 0x06:
        return struct.pack("<H", half(c[0]))
    if base == 0x20:
        return struct.pack("<4H", *(half(v) for v in c))
    if base == 0x0E:
        return struct.pack("<f", c[0])
    if base == 0x23:
        return struct.pack("<4f", *c)
    if base == 0x08:
        return struct.pack("<H", unorm(c[0], 5) | unorm(c[1], 6) << 5 | unorm(c[2], 5) << 11)
    if base == 0x0B:
        return struct.pack("<H", unorm(c[0], 4) | unorm(c[1], 4) << 4 | unorm(c[2], 4) << 8 | unorm(c[3], 4) << 12)
    if base == 0x19:
        return struct.pack("<I", unorm(c[0], 10) | unorm(c[1], 10) << 10 | unorm(c[2], 10) << 20 | unorm(c[3], 2) << 30)
    if base == 0x16:
        return struct.pack("<I", float11(c[0], 6) | float11(c[1], 6) << 11 | float11(c[2], 5) << 22)
    if base == 0x11:
        # 24-bit depth in the low bits, stencil above; the format cases show the layout.
        return struct.pack("<I", unorm(c[0], 24) | (int(c[1]) & 0xFF) << 24)
    if base == 0x1C:
        return struct.pack("<fI", c[0], int(c[1]) & 0xFF)
    raise ValueError(f"no encoder for {fmt:#x}")


def image(fmt, w, h, fn, depth=1):
    """Bytes of a w x h x depth image whose texel (x, y, z) has channels fn(x, y, z)."""
    return b"".join(encode(fmt, fn(x, y, z)) for z in range(depth) for y in range(h) for x in range(w))


def mip_chain(fmt, w, h, mips, fn, dim=DIM_2D, depth=1):
    """fn(level, x, y, z) -> channels; slices per level as level_extent counts them."""
    data = b""
    for level in range(mips):
        lw, lh, ls = level_extent(dim, w, h, depth, level, fmt)
        data += image(fmt, lw, lh, lambda x, y, z: fn(level, x, y, z), ls)
    return Texture(dim, fmt, w, h, depth, mips, data)


def grid(width, height, fn):
    """Coordinate rows: fn(x, y) -> up to four floats."""
    rows = []
    for y in range(height):
        for x in range(width):
            v = list(fn(x, y)) + [0.0] * 4
            rows.append(tuple(f32(c) if isinstance(c, float) else c & 0xFFFFFFFF for c in v[:4]))
    return rows


def linear_index(fn, width=64):
    """Coordinates for a 1D sweep over pixels in raster order: fn(i) for each pixel i."""
    return lambda x, y: fn(y * width + x)


def quad_ramp(width, deriv, base=(0.3, 0.6)):
    """Coordinates whose quad derivatives are deriv(q) = (dudx, dvdx, dudy, dvdy), normalized."""

    def fn(x, y):
        q = (y // 2) * (width // 2) + x // 2
        a, c, b, d = deriv(q)
        u0 = base[0] + 0.001 * (q % 7)
        v0 = base[1] + 0.001 * (q % 5)
        return (u0 + a * (x & 1) + b * (y & 1), v0 + c * (x & 1) + d * (y & 1), 0.0, 0.0)

    return fn


def rotated_ramp(q):
    r = 2.0 ** (-2 + (q // 64) * 7 / 16) / 64
    return (r * (q % 16 - 8) / 8, r * (q % 64 // 16 - 1.5), r * 0.3, r)


# Filter weight textures: two by two, with channel values that expose the weights directly.
WEIGHT_FORMATS = [
    0x001,
    0x01A,
    0x41A,
    0x21A,
    0x005,
    0x00F,
    0x01F,
    0x806,
    0x820,
    0x80E,
    0x823,
    0x008,
    0x00B,
    0x019,
    0x816,
    0x011,
]


def weight_texel(fmt, x, y):
    if fmt == 0x21A:
        return (2.0 * x - 1, 2.0 * y - 1, 1.0 if x and y else -1.0, -1.0 if x or y else 1.0)
    if fmt == 0x011:
        return (float(x), 0)
    return (float(x), float(y), float(x and y), float(not x and not y))


def filter_suite(s):
    # Filter weights: sweeps across one texel interval of a 2x2 texture.
    w2_names = {0x80000000: "", 0x80000040: " trunc", 0x80000100: " hiprec"}
    for fmt in WEIGHT_FORMATS:
        tid = s.texture(tex2d(fmt, 2, 2, image(fmt, 2, 2, lambda x, y, z: weight_texel(fmt, x, y))))
        meta = {"fmt": fmt, "texture": tid, "op": "SAMPLE_LZ"}
        sweeps = [
            ("x", "u from texel 0.5 to 1.5 in 1/4096 steps", linear_index(lambda i: ((0.5 + i / 4096) / 2, 0.25))),
            ("xy", "u, v from texel 0.5 to 1.5 in 1/64 steps", lambda x, y: ((0.5 + x / 64) / 2, (0.5 + y / 64) / 2)),
            ("fine", "u from texel 0.5 in 2^-18 steps", linear_index(lambda i: ((0.5 + i * 2.0**-18) / 2, 0.25))),
            (
                "edge",
                "u around texel 1.0 in 2^-16 steps",
                linear_index(lambda i: ((1.0 + (i - 2048) * 2.0**-16) / 2, 0.25)),
            ),
        ]
        for tag, note, fn in sweeps:
            cid = s.coords(grid(64, 64, fn), 64, 64)
            for w2, wname in w2_names.items():
                if wname and fmt not in (0x01A, 0x80E, 0x005):
                    continue
                for filt in (0, 1):
                    if tag in ("xy", "fine") and not filt and w2 == 0x80000000 and fmt != 0x01A:
                        continue
                    smp = Sampler(UNIT, sampler_words(mag=filt, min=filt, w2=w2))
                    s.add(
                        f"weights {tag} {'linear' if filt else 'point'}{wname} {fname(fmt)}",
                        "filter weight precision",
                        [sample()],
                        [Binding(UNIT, tid)],
                        [smp],
                        coords=[cid],
                        note=note,
                        **meta,
                    )
    # Coordinate precision far from the origin: texels 1000 and 1001 of a 1024x2 texture.
    tid = s.texture(tex2d(0x80E, 1024, 2, image(0x80E, 1024, 2, lambda x, y, z: (float(x & 1),))))
    cid = s.coords(grid(64, 64, linear_index(lambda i: ((1000.5 + i / 4096) / 1024, 0.25))), 64, 64)
    for filt in (0, 1):
        s.add(
            f"weights far {'linear' if filt else 'point'} FLOAT_R32",
            "filter weight precision",
            [sample()],
            [Binding(UNIT, tid)],
            [Sampler(UNIT, sampler_words(mag=filt, min=filt))],
            coords=[cid],
            note="u from texel 1000.5 to 1001.5 in 1/4096 steps",
            fmt=0x80E,
            op="SAMPLE_LZ",
        )

    # Magnification or minification at the LOD 0 boundary: explicit LOD in -1..1, quarter-texel position.
    tid = s.texture(tex2d(0x80E, 2, 2, image(0x80E, 2, 2, lambda x, y, z: (float(x),))))
    cid = s.coords(grid(64, 64, linear_index(lambda i: (0.375, 0.25, 0.0, -1.0 + i / 2048))), 64, 64)
    for mag, mn in ((1, 0), (0, 1)):
        s.add(
            f"mag {mag} min {mn} at LOD 0",
            "LOD/mip selection",
            [sample(TEX_SAMPLE_L)],
            [Binding(UNIT, tid)],
            [Sampler(UNIT, sampler_words(mag=mag, min=mn))],
            coords=[cid],
            op="SAMPLE_L",
            note="u = texel 0.75 (weight 0.25), LOD from -1 to 1 in 1/2048 steps",
            fmt=0x80E,
        )

    # Mip selection with explicit LODs on chains whose levels hold constant values.
    levels32 = s.texture(mip_chain(0x80E, 64, 64, 7, lambda l, x, y, z: (float(l),)))
    levels8 = s.texture(mip_chain(0x01A, 64, 64, 7, lambda l, x, y, z: (l / 8, ((x + y) & 1) * 0.5, 1 - l / 8, 1.0)))
    lod_cid = s.coords(grid(64, 64, linear_index(lambda i: (0.3, 0.6, 0.0, -2.0 + i / 512))), 64, 64)
    lod_note = "LOD from -2 to 6 in 1/512 steps; level n holds n"
    for tid, tname in ((levels32, "R32F"), (levels8, "RGBA8")):
        for mn in (0, 1):
            for mip in (0, 1, 2):
                s.add(
                    f"SAMPLE_L min {mn} mip {mip} {tname}",
                    "LOD/mip selection",
                    [sample(TEX_SAMPLE_L)],
                    [Binding(UNIT, tid)],
                    [Sampler(UNIT, sampler_words(mag=mn, min=mn, mip=mip))],
                    coords=[lod_cid],
                    op="SAMPLE_L",
                    note=lod_note,
                )
    clamps = [
        ("min 1.5 max 3.25", dict(min_lod=96, max_lod=208)),
        ("min 0 max 0", dict(min_lod=0, max_lod=0)),
        ("min 3 max 2", dict(min_lod=192, max_lod=128)),
        ("max 15.98", dict(max_lod=0x3FF)),
        ("bias +1.5", dict(bias=96)),
        ("bias -0.75", dict(bias=-48)),
        ("bias +31", dict(bias=31 * 64)),
        ("bias -32", dict(bias=-32 * 64)),
        ("bias 1/64", dict(bias=1)),
        ("min 1 bias -2", dict(min_lod=64, bias=-128)),
    ]
    views = [
        ("", {}),
        (" base 2", dict(first_mip=2)),
        (" base 1 n 3", dict(first_mip=1, num_mips=3)),
        (" n 1", dict(num_mips=1)),
    ]
    for cname, kw in clamps:
        for vname, vkw in views:
            if vname and cname not in ("min 1.5 max 3.25", "bias +1.5", "min 0 max 0"):
                continue
            s.add(
                f"SAMPLE_L {cname}{vname}",
                "LOD/mip selection",
                [sample(TEX_SAMPLE_L)],
                [Binding(UNIT, levels32, **vkw)],
                [Sampler(UNIT, sampler_words(mag=1, min=1, mip=2, **kw))],
                coords=[lod_cid],
                op="SAMPLE_L",
                note=lod_note,
            )
    for vname, vkw in views:
        for cname, kw in (("", {}), (" min 1.5", dict(min_lod=96)), (" bias 2", dict(bias=128))):
            s.add(
                f"SAMPLE_LZ{vname}{cname}",
                "LOD/mip selection",
                [sample(TEX_SAMPLE_LZ)],
                [Binding(UNIT, levels32, **vkw)],
                [Sampler(UNIT, sampler_words(mag=1, min=1, mip=2, **kw))],
                coords=[lod_cid],
                op="SAMPLE_LZ",
                note="LZ: the LOD in w is ignored",
            )

    # Implicit LOD from quad derivatives.
    ramps = {
        "iso": lambda q: (2.0 ** (-3 + q * 10 / 1024) / 64, 0.0, 0.0, 2.0 ** (-3 + q * 10 / 1024) / 64),
        "aniso x": lambda q: (
            2.0 ** (-1 + (q % 32) * 6 / 32) / 64,
            0.0,
            0.0,
            2.0 ** (-1 + (q // 32) * 6 / 32 - 4) / 64,
        ),
        "rotated": rotated_ramp,
        "v only": lambda q: (0.0, 0.0, 0.0, 2.0 ** (-3 + q * 10 / 1024) / 64),
    }
    ramp_cids = {k: s.coords(grid(64, 64, quad_ramp(64, f)), 64, 64) for k, f in ramps.items()}
    for rname, cid in ramp_cids.items():
        for mn, mip, aniso in ((0, 1, 0), (1, 1, 0), (1, 2, 0), (1, 2, 2), (3, 2, 2), (3, 2, 4), (2, 1, 3), (1, 0, 0)):
            if rname in ("v only",) and (mn, mip, aniso) not in ((1, 2, 0), (3, 2, 4)):
                continue
            tag = f"min {mn} mip {mip} aniso {aniso}"
            smp = [Sampler(UNIT, sampler_words(mag=min(mn, 1), min=mn, mip=mip, aniso=aniso))]
            s.add(
                f"SAMPLE {rname} {tag}",
                "LOD/mip selection",
                [sample(TEX_SAMPLE)],
                [Binding(UNIT, levels32)],
                smp,
                coords=[cid],
                op="SAMPLE",
                note="quad derivative ramp; level n holds n",
            )
            s.add(
                f"GET_LOD {rname} {tag}",
                "LOD/mip selection",
                [sample(TEX_GET_LOD)],
                [Binding(UNIT, levels32)],
                smp,
                coords=[cid],
                op="GET_LOD",
                note="quad derivative ramp",
            )
        if rname != "v only":
            smp = [Sampler(UNIT, sampler_words(mag=1, min=1, mip=2, w0=1 << 31))]
            s.add(
                f"SAMPLE {rname} minor axis",
                "LOD/mip selection",
                [sample(TEX_SAMPLE)],
                [Binding(UNIT, levels32)],
                smp,
                coords=[cid],
                op="SAMPLE",
                note="LOD_USES_MINOR_AXIS",
            )
            for aniso in range(5):
                s.add(
                    f"SAMPLE {rname} aniso {aniso} RGBA8 chain",
                    "anisotropic filtering",
                    [sample(TEX_SAMPLE)],
                    [Binding(UNIT, levels8)],
                    [Sampler(UNIT, sampler_words(mag=1, min=3, mip=2, aniso=aniso))],
                    coords=[cid],
                    op="SAMPLE",
                    note="checkered levels",
                )
    # Anisotropic taps on content that varies inside a level.
    checker = s.texture(
        mip_chain(0x01A, 64, 64, 7, lambda l, x, y, z: (float((x >> 1 ^ y) & 1), float(x & 1), float(y & 1), l / 8))
    )
    for aniso in range(5):
        for mn in (1, 3):
            s.add(
                f"SAMPLE aniso x min {mn} aniso {aniso} checker",
                "anisotropic filtering",
                [sample(TEX_SAMPLE)],
                [Binding(UNIT, checker)],
                [Sampler(UNIT, sampler_words(mag=1, min=mn, mip=2, aniso=aniso))],
                coords=[ramp_cids["aniso x"]],
                op="SAMPLE",
            )

    # 3D: Z filter and volume mips.
    vol = s.texture(mip_chain(0x80E, 4, 4, 1, lambda l, x, y, z: (float(z),), DIM_3D, 8))
    cid = s.coords(grid(64, 64, linear_index(lambda i: (0.375, 0.375, -0.1 + i * 1.2 / 4096, 0.0))), 64, 64)
    for zf in (0, 1, 2):
        for xy in (0, 1):
            s.add(
                f"3D z filter {zf} xy {xy}",
                "filter weight precision",
                [sample()],
                [Binding(UNIT, vol)],
                [Sampler(UNIT, sampler_words(mag=xy, min=xy, z=zf))],
                coords=[cid],
                op="SAMPLE_LZ",
                note="slice n holds n; w from -0.1 to 1.1",
            )
    vmip = s.texture(mip_chain(0x80E, 8, 8, 4, lambda l, x, y, z: (10.0 * l + z,), DIM_3D, 8))
    cid = s.coords(grid(64, 64, linear_index(lambda i: (0.4, 0.4, 0.55, -1.0 + i / 819.2))), 64, 64)
    for mip, zf in ((1, 1), (2, 2), (2, 0)):
        s.add(
            f"3D SAMPLE_L mip {mip} z {zf}",
            "LOD/mip selection",
            [sample(TEX_SAMPLE_L)],
            [Binding(UNIT, vmip)],
            [Sampler(UNIT, sampler_words(mag=1, min=1, z=zf, mip=mip))],
            coords=[cid],
            op="SAMPLE_L",
            note="level l slice z holds 10*l + z; LOD from -1 to 4",
        )


def code(n):
    """UNORM8 code n as the float encode() rounds back to n."""
    return n / 255


def wide_grid(x, y):
    return (-2 + x * 5 / 64, -2 + y * 5 / 64, 0.0, 0.0)


def edge_axis(i):
    return -0.125 + i / 128 if i < 32 else 0.875 + (i - 32) / 128


def edge_grid(x, y):
    return (edge_axis(x), edge_axis(y), 0.0, 0.0)


BORDERS = {"A": (0.25, 0.5, 0.75, 1.0), "B": (-2.0, 3.0, 1e30, -0.0)}


def border_bits(values):
    return tuple(f32(v) for v in values)


def address_suite(s):
    addr8 = s.texture(
        tex2d(0x01A, 8, 8, image(0x01A, 8, 8, lambda x, y, z: (code(32 * x + 16), code(32 * y + 16), code(64), 1.0)))
    )
    addr32 = s.texture(tex2d(0x80E, 8, 8, image(0x80E, 8, 8, lambda x, y, z: (float(x + 8 * y + 1),))))
    wide = s.coords(grid(64, 64, wide_grid), 64, 64)
    edge = s.coords(grid(64, 64, edge_grid), 64, 64)
    grids = {
        "wide": (wide, "u, v from -2 to 3 in 5/64 steps"),
        "edge": (edge, "u, v within 1/8 of 0 and 1 in 1/128 steps"),
    }
    for mode in range(8):
        for tid, tname in ((addr8, "RGBA8"), (addr32, "R32F")):
            for gname, (cid, note) in grids.items():
                for filt in (0, 1):
                    s.add(
                        f"clamp {mode} {gname} {'linear' if filt else 'point'} {tname}",
                        "addressing/border",
                        [sample()],
                        [Binding(UNIT, tid)],
                        [Sampler(UNIT, sampler_words(clamp=(mode,) * 3, mag=filt, min=filt))],
                        coords=[cid],
                        op="SAMPLE_LZ",
                        note=note,
                    )
    for mode in (CLAMP_HALF_BORDER, CLAMP_BORDER, CLAMP_MIRROR_ONCE_HALF_BORDER, CLAMP_MIRROR_ONCE_BORDER):
        for btype in (1, 2, 3):
            for tid, tname in ((addr8, "RGBA8"), (addr32, "R32F")):
                s.add(
                    f"border {btype} clamp {mode} edge linear {tname}",
                    "addressing/border",
                    [sample()],
                    [Binding(UNIT, tid)],
                    [
                        Sampler(
                            UNIT,
                            sampler_words(clamp=(mode,) * 3, mag=1, min=1, border=btype),
                            border_bits(BORDERS["A"]),
                        )
                    ],
                    coords=[edge],
                    op="SAMPLE_LZ",
                    note="custom border (0.25, 0.5, 0.75, 1)",
                )
    # Custom borders on every format class, raw and through component maps.
    rng = Rng(0x0B0DE7)
    border_formats = [
        0x01A,
        0x21A,
        0x11A,
        0x31A,
        0x001,
        0x007,
        0x008,
        0x80E,
        0x823,
        0x806,
        0x816,
        0x011,
        0x005,
        0x122,
        0x031,
    ]
    for fmt in border_formats:
        w, h, data = decode_data(fmt, rng)
        tid = s.texture(
            Texture(DIM_2D, fmt, w, h, 1, 1, data, TILE_1D_THIN1 if is_block_compressed(fmt) else TILE_LINEAR_ALIGNED)
        )
        for bname, values in BORDERS.items():
            for filt in (0, 1):
                s.add(
                    f"border {bname} {'linear' if filt else 'point'} {fname(fmt)}",
                    "addressing/border",
                    [sample()],
                    [Binding(UNIT, tid)],
                    [
                        Sampler(
                            UNIT,
                            sampler_words(clamp=(CLAMP_BORDER,) * 3, mag=filt, min=filt, border=3),
                            border_bits(values),
                        )
                    ],
                    coords=[edge],
                    result=FORMATS[fmt][1],
                    op="SAMPLE_LZ",
                    fmt=fmt,
                    note=f"border {values}",
                )
    for tid, tname in ((addr8, "RGBA8"), (s.texture(tex2d(0x001, 8, 8, bytes(range(0, 256, 4)))), "R8")):
        for m in (0x03020100, 0x00040105, 0x00000000, 0x04040404, 0x05050505, 0x01020300):
            s.add(
                f"border A map {comp_map_name(m)} {tname}",
                "component map",
                [sample()],
                [Binding(UNIT, tid, comp_map=m)],
                [
                    Sampler(
                        UNIT,
                        sampler_words(clamp=(CLAMP_BORDER,) * 3, mag=1, min=1, border=3),
                        border_bits(BORDERS["A"]),
                    )
                ],
                coords=[edge],
                op="SAMPLE_LZ",
                comp_map=m,
            )
        for btype in (0, 1, 2):
            s.add(
                f"border {btype} map 0R1G {tname}",
                "component map",
                [sample()],
                [Binding(UNIT, tid, comp_map=0x04000501)],
                [Sampler(UNIT, sampler_words(clamp=(CLAMP_BORDER,) * 3, mag=1, min=1, border=btype))],
                coords=[edge],
                op="SAMPLE_LZ",
                comp_map=0x04000501,
            )
    for mx, my in ((0, 6), (6, 0), (1, 7), (3, 2), (5, 4)):
        s.add(
            f"clamp x {mx} y {my} wide linear RGBA8",
            "addressing/border",
            [sample()],
            [Binding(UNIT, addr8)],
            [Sampler(UNIT, sampler_words(clamp=(mx, my, 2), mag=1, min=1))],
            coords=[wide],
            op="SAMPLE_LZ",
        )
    npot = s.texture(
        tex2d(0x01A, 5, 3, image(0x01A, 5, 3, lambda x, y, z: (code(40 * x + 20), code(60 * y + 30), code(128), 1.0)))
    )
    for mode in (0, 1, 2, 3, 6):
        for filt in (0, 1):
            s.add(
                f"NPOT 5x3 clamp {mode} {'linear' if filt else 'point'}",
                "addressing/border",
                [sample()],
                [Binding(UNIT, npot)],
                [Sampler(UNIT, sampler_words(clamp=(mode,) * 3, mag=filt, min=filt))],
                coords=[wide],
                op="SAMPLE_LZ",
            )
    texels = s.coords(grid(64, 64, lambda x, y: tuple(8 * c for c in wide_grid(x, y))), 64, 64)
    for mode in range(8):
        for filt in (0, 1):
            s.add(
                f"unnormalized clamp {mode} {'linear' if filt else 'point'}",
                "addressing/border",
                [sample(normalized=(0, 0, 0, 0))],
                [Binding(UNIT, addr8)],
                [Sampler(UNIT, sampler_words(clamp=(mode,) * 3, mag=filt, min=filt))],
                coords=[texels],
                op="SAMPLE_LZ",
                note="coordinates in texels",
            )

    # 1D, 3D and arrays.
    t1d = s.texture(Texture(DIM_1D, 0x80E, 8, 1, 1, 1, image(0x80E, 8, 1, lambda x, y, z: (float(x + 1),))))
    for mode in range(8):
        for filt in (0, 1):
            s.add(
                f"1D clamp {mode} {'linear' if filt else 'point'}",
                "addressing/border",
                [sample()],
                [Binding(UNIT, t1d)],
                [Sampler(UNIT, sampler_words(clamp=(mode,) * 3, mag=filt, min=filt))],
                coords=[wide],
                op="SAMPLE_LZ",
            )
    t3d = s.texture(
        Texture(DIM_3D, 0x80E, 4, 4, 4, 1, image(0x80E, 4, 4, lambda x, y, z: (float(16 * z + 4 * y + x + 1),), 4))
    )
    vol_grid = s.coords(grid(64, 64, lambda x, y: (-2 + x * 5 / 64, 0.375, -2 + y * 5 / 64, 0.0)), 64, 64)
    for mode in range(8):
        for filt in (0, 2):
            s.add(
                f"3D clamp {mode} z filter {filt}",
                "addressing/border",
                [sample()],
                [Binding(UNIT, t3d)],
                [Sampler(UNIT, sampler_words(clamp=(mode,) * 3, mag=filt // 2, min=filt // 2, z=filt))],
                coords=[vol_grid],
                op="SAMPLE_LZ",
                note="u and w from -2 to 3",
            )
    arr = s.texture(
        Texture(
            DIM_2D_ARRAY, 0x80E, 4, 4, 8, 1, image(0x80E, 4, 4, lambda x, y, z: (float(16 * z + 4 * y + x + 1),), 8)
        )
    )
    slices = s.coords(grid(64, 64, linear_index(lambda i: (0.375, 0.625, -2 + i / 256, 0.0))), 64, 64)
    slices_n = s.coords(grid(64, 64, linear_index(lambda i: (0.375, 0.625, -0.25 + i * 1.5 / 4096, 0.0))), 64, 64)
    for mode in (0, 2, 6):
        for norm, cid in ((0, slices), (1, slices_n)):
            for vname, vkw in (("", {}), (" view 2+4", dict(first_slice=2, num_slices=4))):
                s.add(
                    f"array clamp {mode} z {'norm' if norm else 'slice'}{vname}",
                    "addressing/border",
                    [sample(normalized=(1, 1, norm, 1))],
                    [Binding(UNIT, arr, **vkw)],
                    [Sampler(UNIT, sampler_words(clamp=(mode,) * 3, mag=1, min=1, z=1))],
                    coords=[cid],
                    op="SAMPLE_LZ",
                    note="slice n holds 16n + 4y + x + 1; z from -2 to 14 in 1/256 steps"
                    if not norm
                    else "z from -0.25 to 1.25",
                )
    arr1 = s.texture(
        Texture(DIM_1D_ARRAY, 0x80E, 8, 1, 8, 1, image(0x80E, 8, 1, lambda x, y, z: (float(8 * z + x + 1),), 8))
    )
    slices_y = s.coords(grid(64, 64, linear_index(lambda i: (0.4375, -2 + i / 256, 0.0, 0.0))), 64, 64)
    for norm in (0, 1):
        for filt in (0, 1):
            s.add(
                f"1D array y {'norm' if norm else 'slice'} {'linear' if filt else 'point'}",
                "addressing/border",
                [sample(normalized=(1, norm, 1, 1))],
                [Binding(UNIT, arr1)],
                [Sampler(UNIT, sampler_words(mag=filt, min=filt))],
                coords=[slices_y],
                op="SAMPLE_LZ",
                note="slice n holds 8n + x + 1; y from -2 to 14",
            )

    # Cube maps: every face, across edges and corners.
    def face_texel(level):
        return lambda x, y, z: (code(32 * x + 16), code(32 * y + 16), code(40 * z + 20), code(255 - 60 * level))

    cube = s.texture(Texture(DIM_CUBE, 0x01A, 8, 8, 6, 1, image(0x01A, 8, 8, face_texel(0), 6)))
    for face in range(6):
        cid = s.coords(
            grid(64, 64, lambda x, y: (0.875 + x * 1.25 / 64, 0.875 + y * 1.25 / 64, float(face), 0.0)), 64, 64
        )
        for mode in (CLAMP_LAST, CLAMP_WRAP, CLAMP_BORDER):
            for filt in (0, 1):
                s.add(
                    f"cube face {face} clamp {mode} {'linear' if filt else 'point'}",
                    "cube face selection",
                    [sample()],
                    [Binding(UNIT, cube)],
                    [Sampler(UNIT, sampler_words(clamp=(mode,) * 3, mag=filt, min=filt))],
                    coords=[cid],
                    op="SAMPLE_LZ",
                    note="s, t from 0.875 to 2.125",
                )
        cid = s.coords(grid(64, 64, lambda x, y: (0.96875 + x / 1024, 1.96875 + y / 1024, float(face), 0.0)), 64, 64)
        s.add(
            f"cube corner face {face} linear",
            "cube face selection",
            [sample()],
            [Binding(UNIT, cube)],
            [Sampler(UNIT, sampler_words(mag=1, min=1))],
            coords=[cid],
            op="SAMPLE_LZ",
            note="s near 1, t near 2 in 1/1024 steps",
        )
    cid = s.coords(grid(64, 64, linear_index(lambda i: (1.3, 1.7, -1.5 + i / 256, 0.0))), 64, 64)
    for filt in (0, 1):
        s.add(
            f"cube face index {'linear' if filt else 'point'}",
            "cube face selection",
            [sample()],
            [Binding(UNIT, cube)],
            [Sampler(UNIT, sampler_words(mag=filt, min=filt))],
            coords=[cid],
            op="SAMPLE_LZ",
            note="face coordinate from -1.5 to 14.5 in 1/256 steps",
        )
    cube_mips = s.texture(mip_chain(0x01A, 8, 8, 4, lambda l, x, y, z: face_texel(l)(x, y, z), DIM_CUBE, 6))
    cid = s.coords(grid(64, 64, linear_index(lambda i: (1.05, 1.95, 3.0, -1 + i / 1024))), 64, 64)
    for mip in (1, 2):
        s.add(
            f"cube SAMPLE_L mip {mip}",
            "cube face selection",
            [sample(TEX_SAMPLE_L)],
            [Binding(UNIT, cube_mips)],
            [Sampler(UNIT, sampler_words(mag=1, min=1, mip=mip))],
            coords=[cid],
            op="SAMPLE_L",
            note="face 3 near a corner, LOD from -1 to 3",
        )

    depth_compare(s)


DEPTH_DELTAS = [
    0.0,
    2.0**-24,
    -(2.0**-24),
    2.0**-23,
    -(2.0**-23),
    2.0**-20,
    -(2.0**-20),
    2.0**-17,
    -(2.0**-17),
    2.0**-16,
    -(2.0**-16),
    1 / 65535,
    -1 / 65535,
    0.5 / 65535,
    -0.5 / 65535,
    1 / 16777215,
    -1 / 16777215,
    0.5 / 16777215,
    -0.5 / 16777215,
    1 / 128,
    -1 / 128,
    0.25,
    -0.25,
    1.0,
    -1.0,
    2.0**-30,
    -(2.0**-30),
    1.5 / 65535,
    -1.5 / 65535,
    3 / 16777215,
    -3 / 16777215,
    2.0**-12,
    -(2.0**-12),
]
DEPTH_ABSOLUTE = [
    -0.5,
    0.0,
    1.0,
    1.5,
    -0.0,
    2.0**-126,
    0.5,
    2.0,
    -1.0,
    1e30,
    -1e30,
    0.999999940,
    1.00000012,
    1.0 / 3,
    2.0 / 3,
    0.25,
]


def depth_value(fmt, x, y):
    v = (x + 8 * y + 0.5) / 64
    if fmt == 0x005:
        return round(v * 65535) / 65535
    if fmt in (0x011, 0x811):
        return round(v * 16777215) / 16777215
    return v


def depth_texture(fmt, values):
    if fmt == 0x005:
        return image(0x005, 8, 8, lambda x, y, z: (values(x, y),))
    if fmt == 0x011:
        return image(0x011, 8, 8, lambda x, y, z: (values(x, y), 0x5A))
    if fmt == 0x81C:
        return image(0x81C, 8, 8, lambda x, y, z: (values(x, y), 0x5A))
    return image(0x80E, 8, 8, lambda x, y, z: (values(x, y),))


def depth_compare(s):
    specials32 = {(1, 1): -0.5, (2, 1): 1.5, (3, 1): 0.0, (4, 1): 1.0, (5, 1): 2.0**-140, (6, 1): -0.0}
    textures = {}
    for fmt in (0x005, 0x011, 0x80E, 0x81C):
        fn = (
            (lambda x, y, f=fmt: specials32.get((x, y), depth_value(f, x, y)))
            if fmt in (0x80E, 0x81C)
            else (lambda x, y, f=fmt: depth_value(f, x, y))
        )
        textures[fmt] = (s.texture(tex2d(fmt, 8, 8, depth_texture(fmt, fn))), fn)

    def refs(fn, quarter):
        def coord(x, y):
            tx, ty, k = x % 8, y % 8, (x // 8) + 8 * (y // 8)
            ref = (
                fn(tx, ty) + DEPTH_DELTAS[k] if k < len(DEPTH_DELTAS) else DEPTH_ABSOLUTE[(k - len(DEPTH_DELTAS)) % 16]
            )
            d = 0.25 if quarter else 0.5
            return ((tx + d) / 8, (ty + d) / 8, 0.0, ref)

        return coord

    names = ["NEVER", "LESS", "EQUAL", "LEQUAL", "GREATER", "NOTEQUAL", "GEQUAL", "ALWAYS"]
    for fmt, (tid, fn) in textures.items():
        for filt in (0, 1):
            cid = s.coords(grid(64, 64, refs(fn, filt)), 64, 64)
            for func in range(8) if fmt != 0x81C else (1, 6):
                s.add(
                    f"compare {names[func]} {'linear' if filt else 'point'} {DEPTH_FORMATS[fmt]}",
                    "depth compare",
                    [sample(TEX_SAMPLE_C_LZ)],
                    [Binding(UNIT, tid)],
                    [Sampler(UNIT, sampler_words(mag=filt, min=filt, compare=func))],
                    coords=[cid],
                    op="SAMPLE_C_LZ",
                    fmt=fmt,
                    note="texel centers (quarter texel when linear); "
                    "reference in w: texel value plus a delta, or an absolute value",
                )
    rows = s.coords(grid(64, 64, lambda x, y: (*edge_grid(x, y)[:3], y / 63)), 64, 64)
    for fmt in (0x005, 0x011, 0x80E):
        tid = textures[fmt][0]
        for btype in range(4):
            s.add(
                f"compare border {btype} {DEPTH_FORMATS[fmt]}",
                "depth compare",
                [sample(TEX_SAMPLE_C_LZ)],
                [Binding(UNIT, tid)],
                [
                    Sampler(
                        UNIT,
                        sampler_words(clamp=(CLAMP_BORDER,) * 3, mag=1, min=1, compare=1, border=btype),
                        border_bits((0.5, 0.25, 0.75, 1.0)),
                    )
                ],
                coords=[rows],
                op="SAMPLE_C_LZ",
                fmt=fmt,
                note="LESS, edge grid, reference y/63, custom border red 0.5",
            )
    tid = textures[0x011][0]
    for m in (0x00000000, 0x01010101, 0x04040404, 0x05050505, 0x03020100, 0x00040105):
        s.add(
            f"compare map {comp_map_name(m)} D24S8",
            "depth compare",
            [sample(TEX_SAMPLE_C_LZ)],
            [Binding(UNIT, tid, comp_map=m)],
            [Sampler(UNIT, sampler_words(mag=1, min=1, compare=1))],
            coords=[rows],
            op="SAMPLE_C_LZ",
            comp_map=m,
            note="LESS, reference y/63",
        )
    for fmt in (0x001, 0x01A, 0x806):
        rng = Rng(0xC0FFEE)
        w, h, data = decode_data(fmt, rng)
        tid = s.texture(tex2d(fmt, w, h, data))
        cid = s.coords(
            grid(min(w, 64), min(h, 64), lambda x, y: ((x + 0.5) / w, (y + 0.5) / h, 0.0, y / 63)),
            min(w, 64),
            min(h, 64),
        )
        s.add(
            f"compare LESS color {fname(fmt)}",
            "depth compare",
            [sample(TEX_SAMPLE_C_LZ)],
            [Binding(UNIT, tid)],
            [Sampler(UNIT, sampler_words(compare=1))],
            min(w, 64),
            min(h, 64),
            coords=[cid],
            op="SAMPLE_C_LZ",
            fmt=fmt,
            note="compare on a color format, reference y/63",
        )


def lanes(insts):
    """One TEX per output channel: instruction k writes only R0 channel k."""
    out = []
    for k, t in enumerate(insts):
        t.dst_sel = tuple(t.dst_sel[0] if c == k else SEL_MASK for c in range(4))
        out.append(t)
    return out


def preload_r0(words):
    return ("alu", [group(*(op2(0x19, 0, k, lit(k)) for k in range(4)), literals=words)])


SENTINELS = [0xDEAD0000, 0xDEAD0001, 0xDEAD0002, 0xDEAD0003]


def inst_suite(s):
    lin32 = s.texture(tex2d(0x80E, 64, 64, image(0x80E, 64, 64, lambda x, y, z: (float(x + 64 * y),))))
    centers32 = s.coords(grid(32, 32, lambda x, y: ((x + 16.5) / 64, (y + 16.5) / 64, 0.0, 0.0)), 32, 32)
    quarter32 = s.coords(grid(32, 32, lambda x, y: ((x + 16.25) / 64, (y + 16.75) / 64, 0.0, 0.0)), 32, 32)
    point, linear = Sampler(UNIT, sampler_words()), Sampler(UNIT, sampler_words(mag=1, min=1))
    offsets = list(range(-16, 16))
    for axis in (0, 1):
        for filt, cid, smp in ((0, centers32, point), (1, quarter32, linear)):
            if axis and filt:
                continue
            for n in range(0, 32, 4):
                vals = offsets[n : n + 4]
                insts = lanes([sample(offset=(v, 0, 0) if axis == 0 else (0, v, 0)) for v in vals])
                s.add(
                    f"offset {'xy'[axis]} {vals[0]}..{vals[-1]} {'linear' if filt else 'point'}",
                    "offsets",
                    insts,
                    [Binding(UNIT, lin32)],
                    [smp],
                    32,
                    32,
                    coords=[cid],
                    op="SAMPLE_LZ",
                    lanes=[f"offset {v}" for v in vals],
                    note="texel (x, y) holds x + 64y; offsets in half texels",
                )
    for n in range(0, 32, 4):
        vals = offsets[n : n + 4]
        s.add(
            f"offset x {vals[0]}..{vals[-1]} LD",
            "offsets",
            lanes([Tex(TEX_LD, 0, 1, UNIT, UNIT, normalized=(0, 0, 0, 0), offset=(v, 0, 0)) for v in vals]),
            [Binding(UNIT, lin32)],
            [point],
            32,
            32,
            op="LD",
            lanes=[f"offset {v}" for v in vals],
        )
    mips_lin = s.texture(mip_chain(0x80E, 64, 64, 4, lambda l, x, y, z: (1000.0 * l + x + 64 * y,)))
    lod2 = s.coords(grid(32, 32, lambda x, y: ((x + 0.5) / 32, (y + 0.5) / 32, 0.0, 2.0)), 32, 32)
    for n in range(0, 32, 4):
        vals = offsets[n : n + 4]
        for filt, smp in ((0, point), (1, linear)):
            s.add(
                f"offset x {vals[0]}..{vals[-1]} LOD 2 {'linear' if filt else 'point'}",
                "offsets",
                lanes([sample(TEX_SAMPLE_L, offset=(v, 0, 0)) for v in vals]),
                [Binding(UNIT, mips_lin)],
                [smp],
                32,
                32,
                coords=[lod2],
                op="SAMPLE_L",
                lanes=[f"offset {v}" for v in vals],
                note="level l texel (x, y) holds 1000l + x + 64y; LOD 2",
            )
    vol = s.texture(
        Texture(DIM_3D, 0x80E, 4, 4, 8, 1, image(0x80E, 4, 4, lambda x, y, z: (float(16 * z + 4 * y + x),), 8))
    )
    vcid = s.coords(grid(16, 16, lambda x, y: (0.375, 0.625, (y % 8 + 0.5) / 8, 0.0)), 16, 16)
    for n in (-8, -4, 0, 4):
        vals = list(range(n, n + 4))
        for zf in (1, 2):
            s.add(
                f"offset z {vals[0]}..{vals[-1]} 3D z filter {zf}",
                "offsets",
                lanes([sample(offset=(0, 0, v)) for v in vals]),
                [Binding(UNIT, vol)],
                [Sampler(UNIT, sampler_words(z=zf))],
                16,
                16,
                coords=[vcid],
                op="SAMPLE_LZ",
                lanes=[f"offset {v}" for v in vals],
            )
    arr = s.texture(
        Texture(DIM_2D_ARRAY, 0x80E, 4, 4, 8, 1, image(0x80E, 4, 4, lambda x, y, z: (float(16 * z + 4 * y + x),), 8))
    )
    acid = s.coords(grid(16, 16, lambda x, y: (0.375, 0.625, float(y % 8), 0.0)), 16, 16)
    s.add(
        "offset 2 2 2 array",
        "offsets",
        [sample(offset=(2, 2, 2), normalized=(1, 1, 0, 1))],
        [Binding(UNIT, arr)],
        [point],
        16,
        16,
        coords=[acid],
        op="SAMPLE_LZ",
    )

    # LOD bias field: every value on SAMPLE_L, a subset on the other ops.
    levels32 = s.texture(mip_chain(0x80E, 64, 64, 7, lambda l, x, y, z: (float(l),)))
    lod_cid = s.coords(grid(16, 16, linear_index(lambda i: (0.3, 0.6, 0.0, -2.0 + i / 32), 16)), 16, 16)
    trilinear = Sampler(UNIT, sampler_words(mag=1, min=1, mip=2))
    for n in range(-64, 64, 4):
        vals = list(range(n, n + 4))
        s.add(
            f"bias field {vals[0]}..{vals[-1]} SAMPLE_L",
            "LOD/mip selection",
            lanes([sample(TEX_SAMPLE_L, lod_bias=v) for v in vals]),
            [Binding(UNIT, levels32)],
            [trilinear],
            16,
            16,
            coords=[lod_cid],
            op="SAMPLE_L",
            lanes=[f"bias {v}/16" for v in vals],
            note="LOD in w from -2 to 6 in 1/32 steps; level n holds n",
        )
    subset = [-64, -17, -8, -1, 1, 8, 17, 63]
    iso = s.coords(
        grid(
            64,
            64,
            quad_ramp(64, lambda q: (2.0 ** (-3 + q * 10 / 1024) / 64, 0.0, 0.0, 2.0 ** (-3 + q * 10 / 1024) / 64)),
        ),
        64,
        64,
    )
    for op, cid, w, h in (
        (TEX_SAMPLE_LB, lod_cid, 16, 16),
        (TEX_SAMPLE, iso, 64, 64),
        (TEX_SAMPLE_LZ, lod_cid, 16, 16),
        (TEX_GET_LOD, iso, 64, 64),
        (TEX_GATHER4, lod_cid, 16, 16),
    ):
        for n in (0, 4):
            vals = subset[n : n + 4]
            insts = lanes([sample(op, lod_bias=v) for v in vals])
            if op == TEX_GET_LOD:
                insts = lanes([sample(op, lod_bias=v, dst_sel=(1, 1, 1, 1)) for v in vals])
            s.add(
                f"bias field {vals[0]}..{vals[-1]} {TEX_NAMES[op]}",
                "LOD/mip selection",
                insts,
                [Binding(UNIT, levels32)],
                [trilinear],
                w,
                h,
                coords=[cid],
                op=TEX_NAMES[op],
                lanes=[f"bias {v}/16" for v in vals],
            )

    # DST_SEL and SRC_SEL.
    vec = s.texture(
        tex2d(0x823, 4, 4, image(0x823, 4, 4, lambda x, y, z: (1.0 + x, 2.0 + y, 3.0 + x * y, 4.0 + x + y)))
    )
    vcid = s.coords(grid(16, 16, lambda x, y: (((x % 4) + 0.5) / 4, ((y % 4) + 0.5) / 4, 0.0, 0.0)), 16, 16)
    for sel in ((0, 1, 2, 3), (3, 2, 1, 0), (4, 5, 4, 5), (7, 0, 7, 1), (1, 1, 1, 1), (5, 4, 7, 2), (7, 7, 7, 7)):
        s.add(
            f"dst_sel {''.join('xyzw01-m'[c] for c in sel)}",
            "other",
            [preload_r0(SENTINELS), ("tex", [sample(dst_sel=sel)])],
            [Binding(UNIT, vec)],
            [point],
            16,
            16,
            coords=[vcid],
            op="SAMPLE_LZ",
            result="float",
            note="R0 holds 0xDEAD000n before the sample",
        )
    swapped = s.coords(grid(16, 16, lambda x, y: (7.5, ((y % 4) + 0.5) / 4, ((x % 4) + 0.5) / 4, -3.0)), 16, 16)
    for sel in ((2, 1, 0, 3), (4, 4, 0, 3), (5, 5, 0, 3), (2, 4, 0, 3), (5, 1, 4, 4)):
        s.add(
            f"src_sel {''.join('xyzw01'[c] for c in sel)}",
            "other",
            [sample(src_sel=sel)],
            [Binding(UNIT, vec)],
            [point],
            16,
            16,
            coords=[swapped],
            op="SAMPLE_LZ",
            note="R2 = (7.5, v, u, -3): u in z, v in y",
        )

    # Normalized and unnormalized axes.
    for nx in (0, 1):
        for ny in (0, 1):
            cid = s.coords(
                grid(32, 32, lambda x, y: ((x + 16.25) / (64 if nx else 1), (y + 16.75) / (64 if ny else 1), 0.0, 0.0)),
                32,
                32,
            )
            s.add(
                f"coord type x {nx} y {ny} linear",
                "addressing/border",
                [sample(normalized=(nx, ny, 1, 1))],
                [Binding(UNIT, lin32)],
                [linear],
                32,
                32,
                coords=[cid],
                op="SAMPLE_LZ",
                note="each axis in texels when its COORD_TYPE is 0",
            )
    for nz in (0, 1):
        cid = s.coords(grid(16, 16, lambda x, y: (0.375, 0.625, (y % 8 + 0.5) / (8 if nz else 1), 0.0)), 16, 16)
        s.add(
            f"coord type 3D z {nz}",
            "addressing/border",
            [sample(normalized=(1, 1, nz, 1))],
            [Binding(UNIT, vol)],
            [Sampler(UNIT, sampler_words(z=1))],
            16,
            16,
            coords=[cid],
            op="SAMPLE_LZ",
        )
    cube = s.texture(
        Texture(
            DIM_CUBE,
            0x01A,
            8,
            8,
            6,
            1,
            image(0x01A, 8, 8, lambda x, y, z: (code(32 * x + 16), code(32 * y + 16), code(40 * z + 20), 1.0), 6),
        )
    )
    ccid = s.coords(grid(16, 16, lambda x, y: (1 + (x + 0.5) / 16, 1 + (y + 0.5) / 16, float(y % 6), 0.0)), 16, 16)
    for norm in ((1, 1, 1, 1), (0, 0, 0, 0), (1, 1, 0, 1)):
        s.add(
            f"coord type cube {''.join(map(str, norm))}",
            "cube face selection",
            [sample(normalized=norm)],
            [Binding(UNIT, cube)],
            [point],
            16,
            16,
            coords=[ccid],
            op="SAMPLE_LZ",
        )

    # GET_TEXTURE_RESINFO on every dimension and some views.
    t1d = s.texture(Texture(DIM_1D, 0x01A, 8, 1, 1, 4, b"\x40" * 4 * (8 + 4 + 2 + 1)))
    t1da = s.texture(Texture(DIM_1D_ARRAY, 0x01A, 8, 1, 8, 1, b"\x40" * 4 * 64))
    npot = s.texture(tex2d(0x01A, 13, 7, b"\x40" * 4 * 91))
    vmip = s.texture(mip_chain(0x80E, 8, 8, 4, lambda l, x, y, z: (0.0,), DIM_3D, 8))
    cmip = s.texture(mip_chain(0x01A, 8, 8, 4, lambda l, x, y, z: (0.0, 0.0, 0.0, 0.0), DIM_CUBE, 6))
    bc = s.texture(Texture(DIM_2D, 0x031, 64, 64, 1, 3, bytes(8 * (256 + 64 + 16)), TILE_1D_THIN1))
    mips = s.coords(grid(16, 4, lambda x, y: (0, 0, 0, x - 2)), 16, 4)
    for tid, tname in (
        (levels32, "2D 64x64 7 mips"),
        (npot, "2D 13x7"),
        (vmip, "3D 8x8x8 4 mips"),
        (cmip, "cube 8 4 mips"),
        (arr, "2D array 4x4x8"),
        (t1d, "1D 8 4 mips"),
        (t1da, "1D array 8x8"),
        (bc, "BC1 64x64 3 mips"),
    ):
        for vname, vkw in (
            ("", {}),
            (" base 2", dict(first_mip=2)),
            (" n 2", dict(num_mips=2)),
            (" slice 2+3", dict(first_slice=2, num_slices=3)),
        ):
            if vname == " slice 2+3" and tid not in (arr, t1da):
                continue
            if vname in (" base 2", " n 2") and tid in (npot, arr, t1da):
                continue
            s.add(
                f"RESINFO {tname}{vname}",
                "other",
                [sample(TEX_GET_RESINFO, normalized=(0, 0, 0, 0))],
                [Binding(UNIT, tid, **vkw)],
                [point],
                16,
                4,
                coords=[mips],
                result="uint",
                op="GET_TEXTURE_RESINFO",
                note="mip level in w (integer) = x - 2",
            )

    # GET_LOD on other dimensions.
    def scaled(f, k):
        return lambda q: tuple(k * c for c in f(q))

    iso_f = lambda q: (2.0 ** (-3 + q * 10 / 1024) / 64, 0.0, 0.0, 2.0 ** (-3 + q * 10 / 1024) / 64)
    cube_ramp = s.coords(
        grid(64, 64, lambda x, y: (*[1.2 + c for c in quad_ramp(64, scaled(iso_f, 8))(x, y)[:2]], 2.0, 0.0)), 64, 64
    )
    vol_ramp = s.coords(grid(64, 64, lambda x, y: (*quad_ramp(64, scaled(iso_f, 8))(x, y)[:2], 0.5, 0.0)), 64, 64)
    for tid, cid, tname in ((cmip, cube_ramp, "cube"), (vmip, vol_ramp, "3D"), (arr, vol_ramp, "2D array")):
        smp = Sampler(UNIT, sampler_words(mag=1, min=1, mip=2, z=2))
        s.add(
            f"GET_LOD {tname}",
            "LOD/mip selection",
            [sample(TEX_GET_LOD, normalized=(1, 1, 0 if tid == arr else 1, 1))],
            [Binding(UNIT, tid)],
            [smp],
            coords=[cid],
            op="GET_LOD",
            note="quad derivative ramp",
        )
        s.add(
            f"SAMPLE {tname} ramp",
            "LOD/mip selection",
            [sample(TEX_SAMPLE, normalized=(1, 1, 0 if tid == arr else 1, 1))],
            [Binding(UNIT, tid)],
            [smp],
            coords=[cid],
            op="SAMPLE",
            note="quad derivative ramp",
        )

    # Gradients: what GET_GRADIENTS returns, and sampling with user gradients.
    curve = s.coords(
        grid(64, 64, lambda x, y: (x * x * 0.25 + y, x + y * y * 0.5, x * y * 0.125, 1 / (x + y + 1))), 64, 64
    )
    for op in (TEX_GET_GRADIENTS_H, TEX_GET_GRADIENTS_V):
        s.add(
            TEX_NAMES[op],
            "other",
            [sample(op)],
            [Binding(UNIT, lin32)],
            [point],
            coords=[curve],
            op=TEX_NAMES[op],
            note="R2 = (x*x/4 + y, x + y*y/2, x*y/8, 1/(x+y+1)) at pixel (x, y)",
        )
    dmip = s.texture(mip_chain(0x80E, 32, 32, 4, lambda l, x, y, z: (0.1 + 0.2 * l,)))
    gpos = s.coords(grid(64, 64, lambda x, y: (0.3 + x / 640, 0.6 + y / 640, (x % 8) / 4 - 0.5, 0.4)), 64, 64)

    def grads(x, y):
        e = -3 + (y * 64 + x) * 10 / 4096
        r = 2.0**e / 64
        k = x % 4
        return [(r, 0.0, 0.0, r), (r, 0.0, 0.0, r / 4), (r * 0.6, r * 0.8, -r * 0.8, r * 0.6), (0.0, 0.0, 0.0, 0.0)][k]

    gcid = s.coords(grid(64, 64, grads), 64, 64)
    set_grads = [
        Tex(TEX_SET_GRADIENTS_H, 4, 3, UNIT, UNIT, src_sel=(0, 1, 4, 4), dst_sel=(7, 7, 7, 7)),
        Tex(TEX_SET_GRADIENTS_V, 4, 3, UNIT, UNIT, src_sel=(2, 3, 4, 4), dst_sel=(7, 7, 7, 7)),
    ]
    grad_note = "R2 = (u, v, z, 0.4); R3 = (du/dx, dv/dx, du/dy, dv/dy): isotropic, 4:1, rotated or zero by x % 4"
    for op in (TEX_SAMPLE_G, TEX_SAMPLE_G_L, TEX_SAMPLE_G_LB, TEX_SAMPLE_G_LZ):
        for aniso in (0, 4):
            s.add(
                f"{TEX_NAMES[op]} aniso {aniso}",
                "LOD/mip selection",
                set_grads + [sample(op)],
                [Binding(UNIT, levels32)],
                [Sampler(UNIT, sampler_words(mag=1, min=3 if aniso else 1, mip=2, aniso=aniso))],
                coords=[gpos, gcid],
                op=TEX_NAMES[op],
                note=grad_note + "; level n holds n",
            )
    for op in (TEX_SAMPLE_C_G, TEX_SAMPLE_C_G_L, TEX_SAMPLE_C_G_LB, TEX_SAMPLE_C_G_LZ):
        s.add(
            f"{TEX_NAMES[op]}",
            "depth compare",
            set_grads + [sample(op)],
            [Binding(UNIT, dmip)],
            [Sampler(UNIT, sampler_words(mag=1, min=1, mip=2, compare=1))],
            coords=[gpos, gcid],
            op=TEX_NAMES[op],
            note=grad_note + "; LESS, level l holds 0.1 + 0.2l",
        )
    # Compare ops with an LOD or bias: z and w both tried as the reference.
    lod_ref = s.coords(grid(64, 64, linear_index(lambda i: (0.3, 0.6, -1 + i / 1024, 0.4))), 64, 64)
    ref_lod = s.coords(grid(64, 64, linear_index(lambda i: (0.3, 0.6, 0.4, -1 + i / 1024))), 64, 64)
    c_ramp = s.coords(grid(64, 64, lambda x, y: (*quad_ramp(64, iso_f)(x, y)[:2], 0.4, 0.4)), 64, 64)
    variants = [
        (op, cid, tag)
        for op in (TEX_SAMPLE_C_L, TEX_SAMPLE_C_LB, TEX_SAMPLE_C_LZ)
        for cid, tag in ((lod_ref, "z lod w ref"), (ref_lod, "z ref w lod"))
    ]
    for op, cid, tag in variants + [(TEX_SAMPLE_C, c_ramp, "ramp")]:
        for mip in (1, 2):
            s.add(
                f"{TEX_NAMES[op]} {tag} mip {mip}",
                "depth compare",
                [sample(op)],
                [Binding(UNIT, dmip)],
                [Sampler(UNIT, sampler_words(mag=1, min=1, mip=mip, compare=1))],
                coords=[cid],
                op=TEX_NAMES[op],
                note="LESS; level l holds 0.1 + 0.2l; LOD or bias from -1 to 3, or 0.4 in z and w for the ramp",
            )

    # GATHER4.
    gather_formats = [0x80E, 0x001, 0x007, 0x01A, 0x005, 0x823, 0x11A, 0x011, 0x806, 0x21A]
    gcoords = s.coords(grid(32, 32, lambda x, y: ((1 + x / 8) / 8, (1 + y / 8) / 8, 0.0, 0.0)), 32, 32)
    for fmt in gather_formats:
        if fmt == 0x80E:
            data = image(fmt, 8, 8, lambda x, y, z: (float(x + 8 * y + 1),))
        elif fmt == 0x823:
            data = image(fmt, 8, 8, lambda x, y, z: (float(x + 8 * y + 1), 100.0 + x, 200.0 + y, 300.0))
        elif fmt == 0x11A:
            data = image(fmt, 8, 8, lambda x, y, z: (x + 8 * y + 1, x, y, 7))
        elif fmt == 0x011:
            data = image(fmt, 8, 8, lambda x, y, z: ((x + 8 * y + 1) / 65, 0x5A))
        elif fmt == 0x21A:
            data = image(fmt, 8, 8, lambda x, y, z: ((x + 8 * y) / 64, -x / 8, -y / 8, 0.5))
        else:
            data = image(fmt, 8, 8, lambda x, y, z: (code(4 * (x + 8 * y) + 1), code(32 * x), code(32 * y), code(200)))
        tid = s.texture(tex2d(fmt, 8, 8, data))
        s.add(
            f"GATHER4 {fname(fmt)}",
            "gather order",
            [sample(TEX_GATHER4)],
            [Binding(UNIT, tid)],
            [linear],
            32,
            32,
            coords=[gcoords],
            result=FORMATS[fmt][1],
            op="GATHER4",
            fmt=fmt,
            note="u, v from texel 1 to 5 in 1/8 steps; red of texel (x, y) is unique",
        )
        if fmt in (0x01A, 0x001, 0x80E):
            for m in COMP_MAPS:
                s.add(
                    f"GATHER4 map {comp_map_name(m)} {fname(fmt)}",
                    "gather order",
                    [sample(TEX_GATHER4)],
                    [Binding(UNIT, tid, comp_map=m)],
                    [linear],
                    32,
                    32,
                    coords=[gcoords],
                    op="GATHER4",
                    comp_map=m,
                )
            s.add(
                f"GATHER4 point sampler {fname(fmt)}",
                "gather order",
                [sample(TEX_GATHER4)],
                [Binding(UNIT, tid)],
                [point],
                32,
                32,
                coords=[gcoords],
                op="GATHER4",
            )
            s.add(
                f"SAMPLE_LZ FETCH_4 {fname(fmt)}",
                "gather order",
                [sample(TEX_SAMPLE_LZ)],
                [Binding(UNIT, tid)],
                [Sampler(UNIT, sampler_words(mag=1, min=1, w2=0x80000000 | 1 << 14))],
                32,
                32,
                coords=[gcoords],
                op="SAMPLE_LZ",
                note="sampler FETCH_4 bit",
            )
        if fmt == 0x80E:
            for mode in (CLAMP_WRAP, CLAMP_LAST, CLAMP_BORDER, CLAMP_MIRROR):
                s.add(
                    f"GATHER4 edge clamp {mode} R32F",
                    "gather order",
                    [sample(TEX_GATHER4)],
                    [Binding(UNIT, tid)],
                    [
                        Sampler(
                            UNIT, sampler_words(clamp=(mode,) * 3, mag=1, min=1, border=3), border_bits(BORDERS["A"])
                        )
                    ],
                    coords=[s.coords(grid(64, 64, edge_grid), 64, 64)],
                    op="GATHER4",
                )
            for n in (-8, -3, 1, 7):
                vals = [(n, 0, 0), (0, n, 0), (n, n, 0), (n + 1, -n, 0)]
                for v in vals:
                    s.add(
                        f"GATHER4 offset {v[0]} {v[1]} R32F",
                        "offsets",
                        [sample(TEX_GATHER4, offset=v)],
                        [Binding(UNIT, tid)],
                        [linear],
                        32,
                        32,
                        coords=[gcoords],
                        op="GATHER4",
                    )
    s.add(
        "GATHER4 levels base 2",
        "gather order",
        [sample(TEX_GATHER4)],
        [Binding(UNIT, mips_lin, first_mip=2)],
        [trilinear],
        32,
        32,
        coords=[lod2],
        op="GATHER4",
    )
    s.add(
        "GATHER4 cube",
        "gather order",
        [sample(TEX_GATHER4)],
        [Binding(UNIT, cube)],
        [linear],
        16,
        16,
        coords=[ccid],
        op="GATHER4",
    )
    s.add(
        "GATHER4 array",
        "gather order",
        [sample(TEX_GATHER4, normalized=(1, 1, 0, 1))],
        [Binding(UNIT, arr)],
        [linear],
        16,
        16,
        coords=[acid],
        op="GATHER4",
    )
    s.add(
        "SAMPLE whole quad",
        "other",
        [sample(TEX_SAMPLE, whole_quad=True)],
        [Binding(UNIT, levels32)],
        [trilinear],
        coords=[iso],
        op="SAMPLE",
        note="FETCH_WHOLE_QUAD",
    )


def risky_suite(s):
    """Encodings and states GX2 games should not use, ordered from least to most likely to hang the GPU."""
    lin32 = s.texture(tex2d(0x80E, 64, 64, image(0x80E, 64, 64, lambda x, y, z: (float(x + 64 * y),))))
    ramp = s.texture(tex2d(0x80E, 2, 2, image(0x80E, 2, 2, lambda x, y, z: (float(x),))))
    sweep = s.coords(grid(64, 64, linear_index(lambda i: ((0.5 + i / 4096) / 2, 0.25))), 64, 64)
    point, linear = point_sampler(), linear_sampler()
    s.add(
        "BC_FRAC_MODE linear",
        "filter weight precision",
        [sample(frac_mode=True)],
        [Binding(UNIT, ramp)],
        [linear],
        coords=[sweep],
        op="SAMPLE_LZ",
        note="u from texel 0.5 to 1.5 in 1/4096 steps",
    )
    s.add(
        "BC_FRAC_MODE point",
        "filter weight precision",
        [sample(frac_mode=True)],
        [Binding(UNIT, ramp)],
        [point],
        coords=[sweep],
        op="SAMPLE_LZ",
    )
    centers = s.coords(grid(16, 16, lambda x, y: ((x + 0.5) / 64, (y + 0.5) / 64, 0.0, 0.0)), 16, 16)
    s.add(
        "GET_NUMBER_OF_SAMPLES",
        "other",
        [preload_r0(SENTINELS), ("tex", [sample(TEX_GET_NUM_SAMPLES)])],
        [Binding(UNIT, lin32)],
        [point],
        16,
        16,
        coords=[centers],
        result="uint",
        op="GET_NUMBER_OF_SAMPLES",
        note="R0 holds 0xDEAD000n before the instruction",
    )
    for op, oname in ((0x09, "GET_LERP_FACTORS"), (0x0A, "GET_WEIGHTS"), (0x0D, "PASS"), (0x0E, "SET_CUBEMAP_INDEX")):
        s.add(
            f"op 0x{op:02X} {oname}",
            "other",
            [preload_r0(SENTINELS), ("tex", [sample(op)])],
            [Binding(UNIT, lin32)],
            [linear],
            16,
            16,
            coords=[centers],
            op=oname,
            note="R0 holds 0xDEAD000n before the instruction",
        )
    vec = s.texture(
        tex2d(0x823, 4, 4, image(0x823, 4, 4, lambda x, y, z: (1.0 + x, 2.0 + y, 3.0 + x * y, 4.0 + x + y)))
    )
    vcid = s.coords(grid(16, 16, lambda x, y: (((x % 4) + 0.5) / 4, ((y % 4) + 0.5) / 4, 0.0, 0.0)), 16, 16)
    s.add(
        "dst_sel 6",
        "other",
        [preload_r0(SENTINELS), ("tex", [sample(dst_sel=(6, 0, 6, 1))])],
        [Binding(UNIT, vec)],
        [point],
        16,
        16,
        coords=[vcid],
        op="SAMPLE_LZ",
        note="DST_SEL 6 in x and z",
    )
    s.add(
        "src_sel 6 7",
        "other",
        [sample(src_sel=(0, 1, 6, 7))],
        [Binding(UNIT, vec)],
        [point],
        16,
        16,
        coords=[vcid],
        op="SAMPLE_LZ",
        note="SRC_SEL 6 and 7 in z and w",
    )
    for m in (0x06070607, 0x00060107):
        s.add(
            f"comp map {m:08x}",
            "component map",
            [sample()],
            [Binding(UNIT, vec, comp_map=m)],
            [point],
            16,
            16,
            coords=[vcid],
            op="SAMPLE_LZ",
            comp_map=m,
            note="component selectors 6 and 7",
        )
    cube = s.texture(
        Texture(
            DIM_CUBE,
            0x01A,
            8,
            8,
            6,
            1,
            image(0x01A, 8, 8, lambda x, y, z: (code(32 * x + 16), code(32 * y + 16), code(40 * z + 20), 1.0), 6),
        )
    )
    s.add(
        "LD cube",
        "cube face selection",
        [Tex(TEX_LD, 0, 1, UNIT, UNIT, normalized=(0, 0, 0, 0))],
        [Binding(UNIT, cube)],
        [point],
        8,
        8,
        op="LD",
        note="LD with (x, y, 0, 0) on a cube map",
    )
    vol = s.texture(
        Texture(DIM_3D, 0x80E, 4, 4, 8, 1, image(0x80E, 4, 4, lambda x, y, z: (float(16 * z + 4 * y + x),), 8))
    )
    gcid = s.coords(grid(16, 16, lambda x, y: ((1 + x / 8) / 4, (1 + y / 8) / 4, ((y % 8) + 0.5) / 8, 0.0)), 16, 16)
    s.add(
        "GATHER4 3D",
        "gather order",
        [sample(TEX_GATHER4)],
        [Binding(UNIT, vol)],
        [linear],
        16,
        16,
        coords=[gcid],
        op="GATHER4",
    )
    uint = s.texture(tex2d(0x10D, 8, 8, struct.pack("<64I", *range(64))))
    ref = s.coords(
        grid(16, 16, lambda x, y: (((x % 8) + 0.5) / 8, ((y % 8) + 0.5) / 8, 0.0, (x + 8 * (y % 8)) / 4)), 16, 16
    )
    for fmt, tid in ((0x10D, uint), (0x823, vec)):
        s.add(
            f"SAMPLE_C_LZ {fname(fmt)}",
            "depth compare",
            [sample(TEX_SAMPLE_C_LZ)],
            [Binding(UNIT, tid)],
            [point_sampler(compare=1)],
            16,
            16,
            coords=[ref],
            op="SAMPLE_C_LZ",
            note="LESS on a non-depth format",
        )
    # Depth formats in a 2D tiled layout, copied by GX2CopySurface.
    for fmt in (0x005, 0x80E, 0x011):
        depth = s.texture(
            Texture(
                DIM_2D,
                fmt,
                16,
                16,
                1,
                1,
                image(
                    fmt, 16, 16, lambda x, y, z: ((x + 16 * y) / 256,) if fmt != 0x011 else ((x + 16 * y) / 256, 0x5A)
                ),
                TILE_2D_THIN1,
            )
        )
        dref = s.coords(
            grid(16, 16, lambda x, y: ((x + 0.5) / 16, (y + 0.5) / 16, 0.0, (x + 16 * y + 0.5) / 256)), 16, 16
        )
        s.add(
            f"tiled depth LD {fname(fmt)}",
            "format decode",
            [Tex(TEX_LD, 0, 1, UNIT, UNIT, normalized=(0, 0, 0, 0))],
            [Binding(UNIT, depth)],
            [point],
            16,
            16,
            op="LD",
            fmt=fmt,
            texture=depth,
        )
        s.add(
            f"tiled depth SAMPLE_C_LZ {fname(fmt)}",
            "depth compare",
            [sample(TEX_SAMPLE_C_LZ)],
            [Binding(UNIT, depth)],
            [linear_sampler(compare=1)],
            16,
            16,
            coords=[dref],
            op="SAMPLE_C_LZ",
            note="LESS, reference half a step above each texel",
        )
    # Format numbers GX2 does not define, read as raw bits.
    rng = Rng(0x7E57)
    for fmt in (0x003, 0x009, 0x012, 0x013, 0x014, 0x015, 0x017, 0x018):
        size = format_bits(fmt) // 8
        tid = s.texture(tex2d(fmt, 16, 16, bytes(rng.bits() & 255 for _ in range(256 * size))))
        s.add(
            f"LD format 0x{fmt:03X}",
            "format decode",
            [Tex(TEX_LD, 0, 1, UNIT, UNIT, normalized=(0, 0, 0, 0))],
            [Binding(UNIT, tid)],
            [point],
            16,
            16,
            op="LD",
            fmt=fmt,
            texture=tid,
        )
    # Bilinear on a linear-aligned BC texture hung the console GPU in the first pilot: keep it last.
    bc = s.texture(Texture(DIM_2D, 0x031, 16, 16, 1, 1, bc_blocks(rng, 0x031, 16)))
    s.add(
        "SAMPLE linear BC1 linear-aligned",
        "format decode",
        [sample()],
        [Binding(UNIT, bc)],
        [linear],
        16,
        16,
        coords=[s.coords(grid(16, 16, lambda x, y: ((x + 0.25) / 16, (y + 0.75) / 16, 0.0, 0.0)), 16, 16)],
        op="SAMPLE_LZ",
        note="hung the console GPU before",
    )


def tiling_suite(s):
    """Where each texel of a tiled volume lies in memory: every element holds its own byte offset."""

    def volume(name, fmt, mode, w, h, depth, mips=1, shift=0, swizzle=0):
        tid = s.texture(Texture(DIM_3D, fmt, w, h, depth, mips, b"", offset_tile(mode, shift, swizzle)))
        # A channel that the format lacks reads differently on Vulkan, so formats with one channel show it in all four.
        comp_map = DEFAULT_COMP_MAP if fmt == FMT_RGBA32UI else 0
        for level in range(mips):
            lw, lh, slices = level_extent(DIM_3D, w, h, depth, level, fmt)
            texels = [(x, y, z, level) for z in range(slices) for y in range(lh) for x in range(lw)]
            out_w = 1 << (len(texels).bit_length() // 2)
            out_h = len(texels) // out_w
            s.add(
                f"{name} mode {mode} level {level}",
                "tiling",
                [Tex(TEX_LD, 0, 2, UNIT, UNIT, normalized=(0, 0, 0, 0))],
                [Binding(UNIT, tid, comp_map=comp_map)],
                [point_sampler()],
                out_w,
                out_h,
                coords=[s.coords(texels, out_w, out_h)],
                result="int",
                op="LD",
                texture=tid,
                tile=mode,
                level=level,
                extent=[lw, lh, slices],
                shift=shift,
                swizzle=swizzle,
            )

    for mode in (2, 3, 4, 7):
        for shift in (0, 8):
            volume(f"8 bpp >>{shift}", 0x101, mode, 64, 32, 8, shift=shift)
        volume("32 bpp", 0x10D, mode, 64, 32, 16, mips=3)
        volume("128 bpp", FMT_RGBA32UI, mode, 64, 32, 8)
    for mode in (4, 7):
        for swizzle in (1, 2, 5):
            volume(f"32 bpp swizzle {swizzle}", 0x10D, mode, 64, 32, 8, swizzle=swizzle)


SUITES = {
    "tex_format": format_suite,
    "tex_filter": filter_suite,
    "tex_address": address_suite,
    "tex_inst": inst_suite,
    "tex_tiling": tiling_suite,
    "tex_risky": risky_suite,
}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("out", help="output directory")
    p.add_argument("--suite", action="append", choices=sorted(SUITES), help="default: every suite")
    args = p.parse_args()
    os.makedirs(args.out, exist_ok=True)
    for name in args.suite or SUITES:
        s = Suite(name)
        SUITES[name](s)
        s.write(args.out)


if __name__ == "__main__":
    main()
