#!/usr/bin/env python3
"""Generates the vertex fetch, vertex shader and stream-out conformance suites.

Most cases capture what the vertex shader sees through stream-out: rasterization is off, the fetch
shader loads the attributes under test into R1 and up, and the VS writes R0 (the vertex and
instance IDs) and those registers to stream-out buffer 0 as raw bits, one record per vertex in
primitive order. Raster cases draw into an RGBA32UI target instead, with a pixel shader that
exports a flat interpolant.

GX2 cases describe their attributes as GX2AttribStreams: the console builds the fetch shader with
GX2InitFetchShaderEx and reports its words, the host runs the words gx2_fetch() models. Raw cases
carry their fetch shader as microcode, for the fields GX2 never sets.

Suites: vtx_format (data, number and endian formats, component selects), vtx_layout (strides,
offsets, buffer bounds), vtx_index (index types, restart, base vertex, instancing, fetch index
modes, primitive types), vtx_export (R0 contents, VS-side fetches, positions, point size,
clip and cull distances), vtx_stream (stream-out layouts, masks, buffers, offsets, appends,
overflow, queries and GX2DrawStreamOut), vtx_risky (encodings GX2 does not produce) and vtx_hang
(cases that hang the console GPU, kept out of console runs).
"""

import argparse
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_alu import FLOAT_SPECIALS, INT_SPECIALS, Rng
from latte import (
    EXPORT_PARAM,
    EXPORT_POS,
    FETCH_INSTANCE,
    FETCH_NO_INDEX_OFFSET,
    FETCH_VERTEX,
    INDEX_U16,
    INDEX_U16_LE,
    INDEX_U32,
    INDEX_U32_LE,
    NUM_INT,
    NUM_NORM,
    NUM_SCALED,
    OP_ATTRIB,
    OP_CLIP,
    OP_CONTEXT_REG,
    OP_DRAW,
    OP_DRAW_IMMEDIATE,
    OP_DRAW_INDEXED,
    OP_INVALIDATE,
    OP_POINT_LIMITS,
    OP_POINT_SIZE,
    OP_QUERY_BEGIN,
    OP_QUERY_END,
    OP_RESOURCE,
    OP_RESTART,
    OP_SO_BUFFER,
    OP_SO_CONTEXT,
    OP_SO_DRAW,
    OP_SO_ENABLE,
    OP_SO_SAVE,
    OP_SYNC,
    PRIM_LINE_LOOP,
    PRIM_LINE_STRIP,
    PRIM_LINES,
    PRIM_POINTS,
    PRIM_QUAD_STRIP,
    PRIM_QUADS,
    PRIM_RECTS,
    PRIM_TRIANGLE_FAN,
    PRIM_TRIANGLE_STRIP,
    PRIM_TRIANGLES,
    QUERY_STREAMOUT_STATS,
    SENTINEL,
    SWAP_8IN16,
    SWAP_8IN32,
    SWAP_NONE,
    VERTEX_BUFFER_ID,
    VTX_FETCH,
    Export,
    FetchStream,
    PixelRegs41,
    Slot,
    VertexRegs,
    Vtx,
    VtxCase,
    f32,
    gpr,
    group,
    gx2_fetch_divisors,
    lit,
    op2,
    program,
    write_vtx_suite,
)

# Bump when cases, data or the file layout change, so old results are not compared to new cases.
SUITE_VERSION = 1
VERTS = 64
SO_CONTEXT_BYTES = 64
GX2_INVALIDATE_ATTRIB = 0x01 | 0x40
PA_CL_CLIP_CNTL = 0x28810

# GX2 attribute types: name, GPU data format, bytes, natural endian swap, channel bits, float.
GX2_TYPES = {
    0x00: ("8", 0x01, 1, SWAP_NONE, [8], False),
    0x01: ("4_4", 0x02, 1, SWAP_NONE, [4, 4], False),
    0x02: ("16", 0x05, 2, SWAP_8IN16, [16], False),
    0x03: ("16_FLOAT", 0x06, 2, SWAP_8IN16, [16], True),
    0x04: ("8_8", 0x07, 2, SWAP_NONE, [8, 8], False),
    0x05: ("32", 0x0D, 4, SWAP_8IN32, [32], False),
    0x06: ("32_FLOAT", 0x0E, 4, SWAP_8IN32, [32], True),
    0x07: ("16_16", 0x0F, 4, SWAP_8IN16, [16, 16], False),
    0x08: ("16_16_FLOAT", 0x10, 4, SWAP_8IN16, [16, 16], True),
    0x09: ("10_11_11_FLOAT", 0x16, 4, SWAP_8IN32, [32], False),
    0x0A: ("8_8_8_8", 0x1A, 4, SWAP_NONE, [8, 8, 8, 8], False),
    0x0B: ("10_10_10_2", 0x19, 4, SWAP_8IN32, [32], False),
    0x0C: ("32_32", 0x1D, 8, SWAP_8IN32, [32, 32], False),
    0x0D: ("32_32_FLOAT", 0x1E, 8, SWAP_8IN32, [32, 32], True),
    0x0E: ("16_16_16_16", 0x1F, 8, SWAP_8IN16, [16] * 4, False),
    0x0F: ("16_16_16_16_FLOAT", 0x20, 8, SWAP_8IN16, [16] * 4, True),
    0x10: ("32_32_32", 0x2F, 12, SWAP_8IN32, [32] * 3, False),
    0x11: ("32_32_32_FLOAT", 0x30, 12, SWAP_8IN32, [32] * 3, True),
    0x12: ("32_32_32_32", 0x22, 16, SWAP_8IN32, [32] * 4, False),
    0x13: ("32_32_32_32_FLOAT", 0x23, 16, SWAP_8IN32, [32] * 4, True),
}
FLAG_INT, FLAG_SIGNED, FLAG_SCALED = 0x100, 0x200, 0x800
NUMBERS = {
    "unorm": 0,
    "snorm": FLAG_SIGNED,
    "uint": FLAG_INT,
    "sint": FLAG_INT | FLAG_SIGNED,
    "uscaled": FLAG_SCALED,
    "sscaled": FLAG_SCALED | FLAG_SIGNED,
}

# Hardware data formats a vertex fetch can name: name, bytes, natural swap, channel bits, float.
DATA_FORMATS = {
    0x01: ("8", 1, SWAP_NONE, [8], False),
    0x02: ("4_4", 1, SWAP_NONE, [4, 4], False),
    0x03: ("3_3_2", 1, SWAP_NONE, [8], False),
    0x05: ("16", 2, SWAP_8IN16, [16], False),
    0x06: ("16_FLOAT", 2, SWAP_8IN16, [16], True),
    0x07: ("8_8", 2, SWAP_NONE, [8, 8], False),
    0x08: ("5_6_5", 2, SWAP_8IN16, [16], False),
    0x09: ("6_5_5", 2, SWAP_8IN16, [16], False),
    0x0A: ("1_5_5_5", 2, SWAP_8IN16, [16], False),
    0x0B: ("4_4_4_4", 2, SWAP_8IN16, [16], False),
    0x0C: ("5_5_5_1", 2, SWAP_8IN16, [16], False),
    0x0D: ("32", 4, SWAP_8IN32, [32], False),
    0x0E: ("32_FLOAT", 4, SWAP_8IN32, [32], True),
    0x0F: ("16_16", 4, SWAP_8IN16, [16, 16], False),
    0x10: ("16_16_FLOAT", 4, SWAP_8IN16, [16, 16], True),
    0x11: ("8_24", 4, SWAP_8IN32, [32], False),
    0x12: ("8_24_FLOAT", 4, SWAP_8IN32, [32], False),
    0x13: ("24_8", 4, SWAP_8IN32, [32], False),
    0x14: ("24_8_FLOAT", 4, SWAP_8IN32, [32], False),
    0x15: ("10_11_11", 4, SWAP_8IN32, [32], False),
    0x16: ("10_11_11_FLOAT", 4, SWAP_8IN32, [32], False),
    0x17: ("11_11_10", 4, SWAP_8IN32, [32], False),
    0x18: ("11_11_10_FLOAT", 4, SWAP_8IN32, [32], False),
    0x19: ("2_10_10_10", 4, SWAP_8IN32, [32], False),
    0x1A: ("8_8_8_8", 4, SWAP_NONE, [8] * 4, False),
    0x1B: ("10_10_10_2", 4, SWAP_8IN32, [32], False),
    0x1C: ("X24_8_32_FLOAT", 8, SWAP_8IN32, [32, 32], False),
    0x1D: ("32_32", 8, SWAP_8IN32, [32, 32], False),
    0x1E: ("32_32_FLOAT", 8, SWAP_8IN32, [32, 32], True),
    0x1F: ("16_16_16_16", 8, SWAP_8IN16, [16] * 4, False),
    0x20: ("16_16_16_16_FLOAT", 8, SWAP_8IN16, [16] * 4, True),
    0x22: ("32_32_32_32", 16, SWAP_8IN32, [32] * 4, False),
    0x23: ("32_32_32_32_FLOAT", 16, SWAP_8IN32, [32] * 4, True),
    0x2C: ("8_8_8", 3, SWAP_NONE, [8] * 3, False),
    0x2D: ("16_16_16", 6, SWAP_8IN16, [16] * 3, False),
    0x2E: ("16_16_16_FLOAT", 6, SWAP_8IN16, [16] * 3, True),
    0x2F: ("32_32_32", 12, SWAP_8IN32, [32] * 3, False),
    0x30: ("32_32_32_FLOAT", 12, SWAP_8IN32, [32] * 3, True),
}
# Data formats R700 documents for textures only, or not at all: vtx_risky, or vtx_hang for those that
# hang the GPU.
RISKY_FORMATS = [
    0x00,
    0x04,
    0x21,
    0x24,
    0x25,
    0x26,
    0x27,
    0x28,
    0x29,
    0x2A,
    0x2B,
    0x31,
    0x32,
    0x33,
    0x34,
    0x35,
    0x36,
    0x37,
    0x38,
    0x39,
    0x3A,
    0x3B,
    0x3C,
    0x3D,
    0x3F,
]
HANG_FORMATS = [0x3E]

HALF_SPECIALS = [
    0x0000,
    0x8000,
    0x0001,
    0x8001,
    0x03FF,
    0x0400,
    0x3C00,
    0xBC00,
    0x3555,
    0x7BFF,
    0xFBFF,
    0x7C00,
    0xFC00,
    0x7C01,
    0x7E00,
    0xFE00,
    0x7FFF,
    0xFFFF,
    0x3BFF,
    0x3C01,
]
INT16_SPECIALS = [0x0000, 0x0001, 0x7FFF, 0x8000, 0x8001, 0xFFFF, 0xFFFE, 0x00FF, 0x0100, 0x3FFF, 0xC000, 0x1234]
INT8_SPECIALS = [0x00, 0x01, 0x7F, 0x80, 0x81, 0xFE, 0xFF, 0x40, 0xC0, 0x3F]
PACKED_SPECIALS = [
    0x00000000,
    0xFFFFFFFF,
    0x80000000,
    0x7FFFFFFF,
    0x3FFFFFFF,
    0xC0000000,
    0x000003FF,
    0x000FFC00,
    0x3FF00000,
    0x00000200,
    0x00080000,
    0x20000000,
    0x40100401,
    0x7FEFFBFF,
    0x7BC00000,
    0x003C0000,
    0x000007BF,
    0xFFC00000,
    0x003FF800,
    0x000007FF,
]


def hash_name(name):
    h = 0
    for c in name.encode():
        h = (h * 31 + c) & 0xFFFFFFFF
    return h


def gx2_fetch(streams):
    """The fetch instructions GX2InitFetchShaderEx makes for GX2AttribStreams."""
    divisors = list(gx2_fetch_divisors(streams))
    out = []
    for s in streams:
        name, fmt, size, natural, _, _ = GX2_TYPES[s.format & 0xFF]
        f = s.format
        v = Vtx(
            s.location,
            fmt,
            buffer=VERTEX_BUFFER_ID + s.buffer,
            offset=s.offset,
            mega_count=size - 1,
            num=NUM_SCALED if f & FLAG_SCALED else NUM_INT if f & FLAG_INT else NUM_NORM,
            signed=bool(f & FLAG_SIGNED),
            endian=natural if s.endian == 3 else s.endian,
            sel=tuple((s.mask >> (24 - 8 * k)) & 7 for k in range(4)),
        )
        if s.per_instance:
            v.fetch_type = FETCH_INSTANCE
            v.src_sel = 3 if s.divisor <= 1 else 1 + divisors.index(s.divisor)
        out.append(v)
    return out


def be(bits, value):
    return value.to_bytes(bits // 8, "big")


class Values:
    """Channel values cycling through specials, then random."""

    def __init__(self, rng):
        self.rng = rng
        self.n = 0

    def take(self, bits, floating, k):
        self.n += 1
        if bits == 32:
            pool = FLOAT_SPECIALS if floating else INT_SPECIALS
        elif bits == 16:
            pool = HALF_SPECIALS if floating else INT16_SPECIALS
        elif bits == 8:
            pool = INT8_SPECIALS
        else:
            pool = [0, 1, (1 << bits) - 1, 1 << (bits - 1)]
        i = self.n * 7 + k * 3
        if i % 3 != 2:
            return pool[(i // 3) % len(pool)] & ((1 << bits) - 1)
        return self.rng.bits() & ((1 << bits) - 1)


def element(values, bits_list, floating, size, packed_pool=None):
    """One element in memory: each channel big endian, as Espresso writes it."""
    if bits_list == [32] and size == 4 and not floating and packed_pool:
        return be(32, values.take(32, False, 0) if values.n % 4 else packed_pool[values.n // 4 % len(packed_pool)])
    if bits_list == [4, 4]:
        return bytes([values.take(4, False, 0) | (values.take(4, False, 1) << 4)])
    out = b"".join(be(b, values.take(b, floating, k)) for k, b in enumerate(bits_list))
    return (out + bytes(size))[:size]


def vertex_data(rng, bits_list, floating, size, stride, count, offset=0, packed=False):
    """count elements of size bytes at offset within records of stride bytes."""
    values = Values(rng)
    data = bytearray()
    for _ in range(count):
        rec = bytearray(rng.bits() & 0xFF for _ in range(max(stride, size + offset)))
        rec[offset : offset + size] = element(values, bits_list, floating, size, PACKED_SPECIALS if packed else None)
        data += rec[:stride] if stride else rec
    return bytes(data)


def stream_vs(gprs, exports_r0=True, extra=()):
    """VS: CALL_FS, R0 (optional) and gprs to stream-out buffer 0 as consecutive vec4s, PARAM0 and POS."""
    parts = [("call_fs",)] + list(extra)
    base = 0
    regs = ([0] if exports_r0 else []) + list(gprs)
    for r in regs:
        parts.append(("export", Export(("stream", 0), r, base=base)))
        base += 4
    parts.append(("export", Export(EXPORT_PARAM, 0)))
    parts.append(("export", Export(EXPORT_POS, 0, base=60)))
    return parts, 4 * len(regs)


NULL_PS = program([])


class Suite:
    def __init__(self, name):
        self.name = name
        self.rng = Rng(0x7A1C2E39 ^ hash_name(name))
        self.blobs, self.blob_ids, self.cases, self.manifest = [], {}, [], []

    def blob(self, data):
        data = bytes(data)
        if data not in self.blob_ids:
            self.blob_ids[data] = len(self.blobs)
            self.blobs.append(data)
        return self.blob_ids[data]

    def add(self, case, category, regions, **meta):
        """regions: (name, kind) per readback, kind "stream", "bytes", "count" or "query"."""
        if len(case.name) >= 48:
            raise ValueError(f"name too long: {case.name}")
        if any(c.name == case.name for c in self.cases):
            raise ValueError(f"duplicate case: {case.name}")
        self.cases.append(case)
        self.manifest.append({"name": case.name, "category": category, "regions": regions, **meta})

    def capture(
        self,
        name,
        category,
        fetch,
        data,
        *,
        streams=(),
        gprs=None,
        count=VERTS,
        stride=16,
        attrib_size=None,
        attrib_offset=0,
        draw=None,
        pre_ops=(),
        extra_slots=(),
        vs_extra=(),
        divisors=(),
        records=None,
        exports_r0=True,
        vs_regs_extra=None,
        more_buffers=(),
        **meta,
    ):
        """Fetches into R1 and up, streams R0 and those registers out for each vertex of one draw.

        data is the bytes of vertex buffer 0, more_buffers (index, bytes, stride) are buffers 1 and up.
        draw defaults to POINTS over count vertices. records is the number of stream records the draw
        writes (default count)."""
        if streams:
            fetch = gx2_fetch(list(streams))
            divisors = gx2_fetch_divisors(list(streams))
        if gprs is None:
            gprs = list(range(1, 1 + max(1, len(fetch))))
        vs, dwords = stream_vs(gprs, exports_r0, vs_extra)
        records = count if records is None else records
        so_bytes = records * dwords * 4
        slots = [
            Slot(max(len(data), 4), self.blob(data) if data else 0xFFFFFFFF),
            Slot(so_bytes + 64),
            Slot(SO_CONTEXT_BYTES),
        ]
        ops = [
            (
                OP_ATTRIB,
                0,
                0,
                attrib_offset,
                attrib_size if attrib_size is not None else len(data) - attrib_offset,
                stride,
            )
        ]
        for index, extra, extra_stride in more_buffers:
            ops.append((OP_ATTRIB, index, len(slots), 0, len(extra), extra_stride))
            slots.append(Slot(max(len(extra), 4), self.blob(extra)))
        first_extra = len(slots)
        slots += list(extra_slots)
        ops += [
            (OP_SO_BUFFER, 0, 1, 0, so_bytes + 64, dwords * 4, 2, 0),
            (OP_SO_CONTEXT, 0, 1),
            (OP_SO_ENABLE, 1),
            (OP_CLIP, 0, 1),
        ]
        ops += [
            tuple(x if not (isinstance(x, str) and x.startswith("slot")) else first_extra + int(x[4:]) for x in op)
            for op in pre_ops
        ]
        if draw is None:
            draw = [(OP_DRAW, PRIM_POINTS, count, 0, 1, 0)]
        ops += [
            tuple(x if not (isinstance(x, str) and x.startswith("slot")) else first_extra + int(x[4:]) for x in op)
            for op in draw
        ]
        # GX2SaveStreamOutContext right after a draw stores the filled size from before it.
        ops += [(OP_SYNC,), (OP_SO_SAVE, 0), (OP_SO_ENABLE, 0)]
        semantics = list(range(max(len(fetch), 1)))
        regs = VertexRegs(
            num_gprs=max(gprs + [0]) + 2, semantics=semantics, strmout_buffer_en=1, strides=(dwords * 4, 0, 0, 0)
        )
        if vs_regs_extra:
            vs_regs_extra(regs)
        case = VtxCase(
            name,
            fetch,
            vs,
            regs,
            ops,
            slots,
            [(1, 0, so_bytes + 64), (2, 0, 4)],
            list(streams),
            tuple(divisors),
            NULL_PS,
        )
        self.add(case, category, [("stream", dwords), ("count", 1)], gprs=([0] if exports_r0 else []) + gprs, **meta)

    def write(self, out):
        crc = write_vtx_suite(
            os.path.join(out, self.name + ".suite"), f"{self.name} v{SUITE_VERSION}", self.blobs, self.cases
        )
        with open(os.path.join(out, self.name + ".json"), "w") as fh:
            json.dump({"suite": self.name, "version": SUITE_VERSION, "crc": crc, "cases": self.manifest}, fh, indent=1)
        size = os.path.getsize(os.path.join(out, self.name + ".suite"))
        print(f"{self.name}: {len(self.cases)} cases, {len(self.blobs)} blobs, suite {size >> 10} KiB, crc {crc:08x}")


def mask_name(mask):
    return "".join("xyzw01?m"[(mask >> (24 - 8 * k)) & 7] for k in range(4))


def format_suite(s):
    # GX2 path: every attribute type with every number format, each endian mode in one draw.
    for t, (tname, fmt, size, natural, bits, floating) in GX2_TYPES.items():
        packed = bits == [32] and size == 4 and not floating
        data = vertex_data(s.rng, bits, floating, size, 16, VERTS, packed=packed)
        numbers = dict(NUMBERS)
        if floating:
            numbers = {"float": FLAG_SCALED, "float_norm": 0, "float_int": FLAG_INT, "float_signed": FLAG_SIGNED}
        for nname, flags in numbers.items():
            streams = [FetchStream(k, 0, 0, t | flags, endian=e) for k, e in enumerate((3, 0, 1, 2))]
            s.capture(
                f"gx2_{tname}_{nname}",
                "format",
                None,
                data,
                streams=streams,
                format=tname,
                number=nname,
                lanes=["default", "none", "8in16", "8in32"],
            )
    # GX2 component masks, including constant 0 and 1 and the undefined selects 6 and 7.
    data = vertex_data(s.rng, [32] * 4, True, 16, 16, VERTS)
    masks = [
        0x00010203,
        0x03020100,
        0x00000000,
        0x01010101,
        0x02020202,
        0x03030303,
        0x04040404,
        0x05050505,
        0x00010405,
        0x04050405,
        0x05040504,
        0x00010205,
        0x06060606,
        0x07070707,
        0x00070107,
        0x02030001,
    ]
    for t in (0x13, 0x06, 0x0A, 0x04):
        tname, _, size, _, bits, floating = GX2_TYPES[t]
        d = data if t == 0x13 else vertex_data(s.rng, bits, floating, size, 16, VERTS)
        for i in range(0, len(masks), 4):
            streams = [
                FetchStream(k, 0, 0, t | (FLAG_SCALED if floating else 0), mask=m)
                for k, m in enumerate(masks[i : i + 4])
            ]
            s.capture(
                f"gx2_mask_{tname}_{i // 4}",
                "component select",
                None,
                d,
                streams=streams,
                format=tname,
                lanes=[mask_name(m) for m in masks[i : i + 4]],
            )
    # Raw fetches: every data format with every NUM_FORMAT_ALL, FORMAT_COMP_ALL and SRF_MODE_ALL.
    for fmt, (fname, size, natural, bits, floating) in DATA_FORMATS.items():
        packed = bits == [32] and size == 4 and not floating
        data = vertex_data(s.rng, bits, floating, size, 16, VERTS, packed=packed)
        fetch, lanes = [], []
        for num in (NUM_NORM, NUM_INT, NUM_SCALED):
            for signed in (False, True):
                for srf in (False, True):
                    fetch.append(
                        Vtx(len(fetch), fmt, num=num, signed=signed, srf=srf, endian=natural, mega_count=size - 1)
                    )
                    lanes.append(f"{('norm', 'int', 'scaled')[num]}{'_s' if signed else ''}{'_nz' if srf else ''}")
        s.capture(f"raw_{fname}", "format", fetch, data, format=fname, lanes=lanes)
    # Raw endian swaps, 8IN64 included, on 64- and 128-bit formats and the 8 and 16 bit ones.
    for fmt in (0x1D, 0x1E, 0x22, 0x23, 0x1F, 0x0D, 0x05, 0x1A, 0x2F):
        fname, size, natural, bits, floating = DATA_FORMATS[fmt]
        data = vertex_data(s.rng, bits, floating, size, 16, VERTS)
        fetch = [Vtx(k, fmt, num=NUM_INT, endian=e, mega_count=size - 1) for k, e in enumerate(range(4))]
        s.capture(
            f"raw_swap_{fname}", "endian swap", fetch, data, format=fname, lanes=["none", "8in16", "8in32", "8in64"]
        )
    # Raw component selects of every value, two fetches per select pair.
    data = vertex_data(s.rng, [32] * 4, False, 16, 16, VERTS)
    fetch, lanes = [], []
    for a in range(8):
        sel = (a, (a + 1) % 8, (a + 4) % 8, (a + 6) % 8)
        fetch.append(Vtx(len(fetch), 0x22, num=NUM_INT, endian=SWAP_8IN32, sel=sel, mega_count=15))
        lanes.append("".join("xyzw01?m"[c] for c in sel))
    s.capture("raw_selects", "component select", fetch, data, lanes=lanes)


def u32x4(count, offset=0):
    """Element i is (i, i + 0x100, i + 0x200, i + 0x300) big endian: reads tell which record they hit."""
    return b"".join(
        struct.pack(">4I", i + offset, i + offset + 0x100, i + offset + 0x200, i + offset + 0x300) for i in range(count)
    )


def int4(fetch_dst=0, **kw):
    return Vtx(fetch_dst, 0x22, **{"num": NUM_INT, "endian": SWAP_8IN32, "mega_count": 15, **kw})


def layout_suite(s):
    # Strides, with every GX2 element size.
    for t in (0x13, 0x0A, 0x07, 0x00, 0x10):
        tname, _, size, _, bits, floating = GX2_TYPES[t]
        flags = FLAG_SCALED if floating else FLAG_INT
        for stride in (0, 1, 2, 3, 4, 5, 7, 8, 12, 13, 16, 17, 31, 64, 255, 256, 2047, 2048):
            data = vertex_data(s.rng, bits, floating, size, max(stride, 1), VERTS + 1)
            s.capture(
                f"stride_{tname}_{stride}",
                "stride",
                None,
                data,
                stride=stride,
                streams=[FetchStream(0, 0, 0, t | flags)],
                stride_bytes=stride,
            )
    # Fetch offsets, aligned and not, up to the 16-bit field's limit.
    for t in (0x13, 0x0A, 0x05):
        tname, _, size, _, bits, floating = GX2_TYPES[t]
        flags = FLAG_SCALED if floating else FLAG_INT
        offsets = (0, 1, 2, 3, 4, 5, 6, 7, 8, 15, 16, 255, 256, 4095, 65535)
        for i in range(0, len(offsets), 4):
            group_offsets = offsets[i : i + 4]
            data = bytes(s.rng.bits() & 0xFF for _ in range(65536 + 64 * 32))
            streams = [FetchStream(k, 0, o, t | flags) for k, o in enumerate(group_offsets)]
            s.capture(
                f"offset_{tname}_{i // 4}",
                "offset",
                None,
                data,
                stride=32,
                streams=streams,
                lanes=[f"offset {o}" for o in group_offsets],
            )
    # Buffer base addresses off a 256-byte boundary.
    for t in (0x13, 0x0A, 0x02):
        tname, _, size, _, bits, floating = GX2_TYPES[t]
        flags = FLAG_SCALED if floating else FLAG_INT
        for shift in (1, 2, 3, 4, 8, 16, 64, 128):
            data = bytes(s.rng.bits() & 0xFF for _ in range(shift + 16 * VERTS))
            s.capture(
                f"base_{tname}_{shift}",
                "base address",
                None,
                data,
                attrib_offset=shift,
                streams=[FetchStream(0, 0, 0, t | flags)],
            )
    # Buffer sizes that end inside the draw, inside a vertex and inside an element.
    data = u32x4(VERTS)
    for size in (
        16 * VERTS,
        16 * VERTS - 1,
        16 * VERTS - 4,
        16 * VERTS - 15,
        16 * VERTS - 16,
        512,
        500,
        17,
        16,
        15,
        4,
        1,
    ):
        s.capture(
            f"size_{size}",
            "buffer bounds",
            None,
            data,
            attrib_size=size,
            streams=[FetchStream(0, 0, 0, 0x12 | FLAG_INT)],
            attrib_bytes=size,
        )
    for size in (16 * VERTS - 8, 512 + 8):
        streams = [
            FetchStream(0, 0, 8, 0x12 | FLAG_INT),
            FetchStream(1, 0, 0, 0x0C | FLAG_INT),
            FetchStream(2, 0, 12, 0x05 | FLAG_INT),
        ]
        s.capture(f"size_offset_{size}", "buffer bounds", None, data, attrib_size=size, streams=streams)
    # Indices around the end of the buffer.
    idx = [
        0,
        1,
        VERTS - 2,
        VERTS - 1,
        VERTS,
        VERTS + 1,
        VERTS + 7,
        2 * VERTS,
        1000,
        4095,
        4096,
        65534,
        65535,
        3,
        2,
        VERTS - 1,
    ]
    data = u32x4(VERTS)
    blob = struct.pack(f">{len(idx)}I", *idx)
    s.capture(
        "index_past_end",
        "buffer bounds",
        None,
        data,
        streams=[FetchStream(0, 0, 0, 0x12 | FLAG_INT)],
        count=len(idx),
        extra_slots=[Slot(len(blob), s.blob(blob))],
        draw=[(OP_DRAW_INDEXED, PRIM_POINTS, len(idx), INDEX_U32, "slot0", 0, 0, 1, 0)],
    )
    # Sixteen attribute buffers at once, each with its own stride.
    more = []
    for b in range(1, 16):
        stride = 4 * b + 4
        more.append((b, u32x4(VERTS * stride // 16 + 1, 0x1000 * b), stride))
    streams = [FetchStream(b, b, 0, 0x12 | FLAG_INT) for b in range(16)]
    s.capture("buffers_16", "buffers", None, u32x4(VERTS), streams=streams, more_buffers=more)
    # Resource words GX2SetAttribBuffer does not set: CLAMP_X and the format fields with USE_CONST_FIELDS.
    resource_case(s, "clamp_x", (16 << 8) | (1 << 19))
    resource_case(s, "const_fields_f32x4", (16 << 8) | (0x23 << 20) | (2 << 26) | (2 << 30), True)
    resource_case(s, "const_fields_8888_snorm", (16 << 8) | (0x1A << 20) | (1 << 28), True)
    resource_case(s, "const_fields_16x2_int", (16 << 8) | (0x0F << 20) | (1 << 26) | (1 << 30), True)
    resource_case(s, "swap_8in32", (16 << 8) | (2 << 30))


def resource_case(s, name, word2, use_const=False):
    """An attribute resource with words GX2SetAttribBuffer does not set."""
    data = vertex_data(s.rng, [32] * 4, True, 16, 16, VERTS)
    fetch = [int4(0, use_const=use_const), Vtx(1, 0x1A, endian=SWAP_NONE, mega_count=3, use_const=use_const)]
    s.capture(
        f"resource_{name}",
        "resource fields",
        fetch,
        data,
        pre_ops=[(OP_RESOURCE, 320, 0, 0, 16 * VERTS - 1 - 16 * 8, word2, 1, 0, 0, 0xC0000000)],
    )


def index_bytes(kind, indices):
    fmt = {INDEX_U16_LE: "<H", INDEX_U32_LE: "<I", INDEX_U16: ">H", INDEX_U32: ">I"}[kind]
    return b"".join(struct.pack(fmt, i) for i in indices)


INDEX_NAMES = {INDEX_U16_LE: "u16_le", INDEX_U32_LE: "u32_le", INDEX_U16: "u16", INDEX_U32: "u32"}
PRIMS = {
    PRIM_POINTS: "points",
    PRIM_LINES: "lines",
    PRIM_LINE_STRIP: "line_strip",
    PRIM_TRIANGLES: "triangles",
    PRIM_TRIANGLE_FAN: "triangle_fan",
    PRIM_TRIANGLE_STRIP: "triangle_strip",
    PRIM_RECTS: "rects",
    PRIM_LINE_LOOP: "line_loop",
    PRIM_QUADS: "quads",
    PRIM_QUAD_STRIP: "quad_strip",
}


def immediate(s, kind, perm):
    blob = index_bytes(kind, perm)
    s.capture(
        f"immediate_{INDEX_NAMES[kind]}",
        "index type",
        [int4(0)],
        u32x4(VERTS),
        count=len(perm),
        extra_slots=[Slot(len(blob), s.blob(blob))],
        draw=[(OP_DRAW_IMMEDIATE, PRIM_POINTS, len(perm), kind, "slot0", 0, 1)],
    )


def index_suite(s):
    data = u32x4(VERTS)
    perm = [5, 0, 63, 1, 62, 2, 31, 32, 7, 7, 7, 40, 9, 63, 0, 17, 18, 19, 3, 4, 50, 51, 52, 53, 33, 34, 35, 6]
    fetch = [int4(0)]
    for kind, name in INDEX_NAMES.items():
        blob = index_bytes(kind, perm)
        for shift in (0, 4):
            pad = bytes(shift) + blob
            s.capture(
                f"index_{name}_{shift}",
                "index type",
                fetch,
                data,
                count=len(perm),
                extra_slots=[Slot(len(pad), s.blob(pad))],
                draw=[(OP_DRAW_INDEXED, PRIM_POINTS, len(perm), kind, "slot0", shift, 0, 1, 0)],
            )
        if kind in (INDEX_U16, INDEX_U32):
            immediate(s, kind, perm)
    # Base vertex and first vertex, with plain, instance and no-offset fetches.
    fetch3 = [int4(0), int4(1, fetch_type=FETCH_NO_INDEX_OFFSET), int4(2, fetch_type=FETCH_INSTANCE, src_sel=3)]
    blob = index_bytes(INDEX_U32, list(range(1, 17)))
    for base in (0, 1, 7, 40, 0xFFFFFFFF, 0xFFFFFFF0):
        s.capture(
            f"base_vertex_{base:x}",
            "base vertex",
            fetch3,
            data,
            count=16,
            extra_slots=[Slot(len(blob), s.blob(blob))],
            draw=[(OP_DRAW_INDEXED, PRIM_POINTS, 16, INDEX_U32, "slot0", 0, base, 1, 0)],
        )
    for first in (0, 1, 5, 40, 1000):
        s.capture(
            f"first_vertex_{first}",
            "base vertex",
            fetch3,
            data,
            count=16,
            draw=[(OP_DRAW, PRIM_POINTS, 16, first, 1, 0)],
        )
    # Primitive restart in strips, fans, loops and lists, with the index GX2 sets and others.
    strip = [0, 1, 2, 3, 0xFFFF, 4, 5, 6, 0xFFFF, 0xFFFF, 7, 8, 9, 10, 11, 0xFFFF, 12, 13]
    for prim in (
        PRIM_TRIANGLE_STRIP,
        PRIM_LINE_STRIP,
        PRIM_TRIANGLE_FAN,
        PRIM_LINE_LOOP,
        PRIM_POINTS,
        PRIM_TRIANGLES,
        PRIM_QUAD_STRIP,
    ):
        for kind, restart, values in (
            (INDEX_U16, 0xFFFF, strip),
            (INDEX_U32, 0xFFFFFFFF, [0xFFFFFFFF if i == 0xFFFF else i for i in strip]),
            (INDEX_U16, 6, strip),
            (INDEX_U32, 0xFFFF, strip),
            (INDEX_U16_LE, 0xFFFF, strip),
        ):
            blob = index_bytes(kind, values)
            s.capture(
                f"restart_{PRIMS[prim]}_{INDEX_NAMES[kind]}_{restart:x}",
                "primitive restart",
                fetch,
                data,
                count=len(values),
                records=6 * len(values),
                extra_slots=[Slot(len(blob), s.blob(blob))],
                draw=[(OP_RESTART, restart), (OP_DRAW_INDEXED, prim, len(values), kind, "slot0", 0, 0, 1, 0)],
            )
    # Every GX2 primitive type, with counts that end on and off a primitive.
    for prim, name in PRIMS.items():
        for count in (12, 13, 7, 2, 1):
            s.capture(
                f"prim_{name}_{count}",
                "primitive type",
                fetch,
                data,
                count=count,
                records=6 * count,
                draw=[(OP_DRAW, prim, count, 0, 1, 0)],
            )
        blob = index_bytes(INDEX_U16, perm[:12])
        s.capture(
            f"prim_{name}_indexed",
            "primitive type",
            fetch,
            data,
            count=12,
            records=72,
            extra_slots=[Slot(len(blob), s.blob(blob))],
            draw=[(OP_DRAW_INDEXED, prim, 12, INDEX_U16, "slot0", 0, 0, 1, 0)],
        )
    # GX2 instancing: divisors 0, 1 and others, instance counts, first instance.
    for divs in ((1, 2, 3), (0, 4, 7), (1, 100, 5), (2, 2, 1)):
        streams = [FetchStream(0, 0, 0, 0x12 | FLAG_INT)] + [
            FetchStream(k + 1, 0, 0, 0x12 | FLAG_INT, 1, d) for k, d in enumerate(divs)
        ]
        for instances, first in ((1, 0), (6, 0), (17, 0), (6, 3), (5, 200)):
            s.capture(
                f"instance_{'_'.join(map(str, divs))}_{instances}_{first}",
                "instancing",
                None,
                data,
                streams=streams,
                count=4,
                records=4 * instances,
                draw=[(OP_DRAW, PRIM_POINTS, 4, 0, instances, first)],
            )
        blob = index_bytes(INDEX_U16, [3, 1, 2])
        s.capture(
            f"instance_{'_'.join(map(str, divs))}_indexed",
            "instancing",
            None,
            data,
            streams=streams,
            count=3,
            records=3 * 9,
            extra_slots=[Slot(len(blob), s.blob(blob))],
            draw=[(OP_DRAW_INDEXED, PRIM_POINTS, 3, INDEX_U16, "slot0", 0, 2, 9, 4)],
        )
    # Raw fetch index modes: each FETCH_TYPE with each SRC_SEL_X, step rates from the fetch shader.
    fetch = [
        int4(k, fetch_type=ft, src_sel=sel)
        for k, (ft, sel) in enumerate(
            (ft, sel) for ft in (FETCH_VERTEX, FETCH_INSTANCE, FETCH_NO_INDEX_OFFSET) for sel in range(4)
        )
    ]
    for divisors in ((2, 3), (1, 1), (0, 5)):
        for instances, first, base in ((4, 0, 0), (4, 2, 3)):
            blob = index_bytes(INDEX_U16, [0, 5, 2, 7])
            s.capture(
                f"fetch_mode_{divisors[0]}_{divisors[1]}_{instances}_{first}_{base}",
                "fetch index mode",
                fetch,
                data,
                divisors=divisors,
                count=4,
                records=4 * instances,
                extra_slots=[Slot(len(blob), s.blob(blob))],
                draw=[(OP_DRAW_INDEXED, PRIM_POINTS, 4, INDEX_U16, "slot0", 0, base, instances, first)],
            )
    # VTX_FETCH with a destination GPR instead of a semantic, and the mini fetch.
    fetch = [
        int4(1, inst=VTX_FETCH),
        int4(2, inst=VTX_FETCH, mega_fetch=False),
        Vtx(3, 0x0D, inst=VTX_FETCH, num=NUM_INT, endian=SWAP_8IN32, offset=4, mega_count=3),
        int4(4, inst=VTX_FETCH, mega_count=3),
    ]
    s.capture(
        "fetch_gpr",
        "fetch index mode",
        fetch,
        data,
        gprs=[1, 2, 3, 4],
        vs_regs_extra=lambda r: setattr(r, "semantics", []),
    )


def export_suite(s):
    data = u32x4(VERTS)
    # Fetches from the VS itself, indexed by ALU results, with masked selects keeping the GPR's value.
    alu = [
        group(
            op2(0x19, 5, 0, gpr(0, 0)),
            op2(0x34, 5, 1, gpr(0, 0), lit(0)),
            op2(0x35, 5, 2, lit(1), gpr(0, 0)),
            op2(0x30, 5, 3, gpr(0, 0), lit(2)),
            literals=[5, 63, 7],
        ),
        group(*(op2(0x19, 7, k, lit(k)) for k in range(4)), literals=[0x11111111, 0x22222222, 0x33333333, 0x44444444]),
        group(*(op2(0x19, 8, k, lit(k)) for k in range(4)), literals=[0x55555555, 0x66666666, 0x77777777, 0x88888888]),
    ]
    vtx = [int4(6, inst=VTX_FETCH, src_gpr=5, src_sel=k, fetch_type=FETCH_NO_INDEX_OFFSET) for k in range(4)]
    vtx[1].dst, vtx[2].dst, vtx[3].dst = 9, 10, 11
    vtx += [
        int4(7, inst=VTX_FETCH, src_gpr=5, src_sel=1, sel=(7, 0, 7, 5)),
        int4(8, inst=VTX_FETCH, src_gpr=5, src_sel=2, sel=(3, 7, 4, 7)),
        int4(12, inst=VTX_FETCH, src_gpr=5, src_sel=0, fetch_type=FETCH_VERTEX),
        int4(13, inst=VTX_FETCH, src_gpr=5, src_sel=0, no_stride=True),
    ]
    s.capture(
        "vs_fetch",
        "VS fetch",
        [int4(0)],
        data,
        gprs=[1, 5, 6, 7, 8, 9, 10, 11, 12, 13],
        vs_extra=[("alu", alu), ("vtx", vtx)],
        count=VERTS,
    )
    blob = index_bytes(INDEX_U32, list(range(20, 36)))
    s.capture(
        "vs_fetch_base_vertex",
        "VS fetch",
        [int4(0)],
        data,
        gprs=[1, 5, 6, 7, 8, 9, 10, 11, 12, 13],
        vs_extra=[("alu", alu), ("vtx", vtx)],
        count=16,
        extra_slots=[Slot(len(blob), s.blob(blob))],
        draw=[(OP_DRAW_INDEXED, PRIM_POINTS, 16, INDEX_U32, "slot0", 0, 3, 2, 1)],
        records=32,
    )
    # Raster cases: a 32x32 RGBA32UI target whose pixels show the flat PARAM0 (R0, the vertex ID) of
    # the primitive that covered them.
    raster_target(s)


def raster(
    s, name, category, fetch, data, *, vs, count, prim=PRIM_POINTS, stride=16, ops=(), regs=None, size=32, **meta
):
    regs = regs or VertexRegs(num_gprs=8, semantics=list(range(len(fetch))))
    slots = [Slot(len(data), s.blob(data))]
    case_ops = [(OP_ATTRIB, 0, 0, 0, len(data), stride), *ops, (OP_DRAW, prim, count, 0, 1, 0)]
    case = VtxCase(name, fetch, vs, regs, case_ops, slots, [], [], (), NULL_PS, PixelRegs41(), size, size)
    s.add(case, category, [("target", size)], **meta)


def clip_xy(px, py, size=32):
    """Clip x, y of window position (px, py) with row 0 at the top."""
    return 2 * px / size - 1, 1 - 2 * py / size


def raster_target(s):
    vs = [("call_fs",), ("export", Export(EXPORT_PARAM, 0)), ("export", Export(EXPORT_POS, 1, base=60))]
    pos = [Vtx(0, 0x23, num=NUM_SCALED, endian=SWAP_8IN32, mega_count=15)]
    # Points at pixel centers, edges and corners, with w, z and NaN variations.
    pts = []
    for i in range(VERTS):
        px, py = 0.5 + (i % 8) * 4 + (i // 32) * 0.5, 0.5 + (i // 8 % 4) * 8 + (i // 8 % 2) * 0.25
        x, y = clip_xy(px, py)
        w = [1.0, 2.0, 0.5, -1.0, 1.0, 1.0, 1.0, 1e-30][i % 8]
        z = [0.5, 0.0, 1.0, -0.5, 1.5, 0.999, 0.5, 0.5][(i // 8) % 8]
        pts.append((x * abs(w), y * abs(w), z * abs(w), w))
    pts[-1] = (float("nan"), 0.0, 0.5, 1.0)
    data = b"".join(struct.pack(">4f", *p) for p in pts)
    raster(s, "points_positions", "position", pos, data, vs=vs, count=VERTS)
    # Point sizes from GX2SetPointSize, with limits, and from POS1.x with USE_VTX_POINT_SIZE.
    grid = []
    for i in range(16):
        x, y = clip_xy(4 + 8 * (i % 4), 4 + 8 * (i // 4))
        grid.append((x, y, 0.5, 1.0, [0.5, 1, 1.5, 2, 2.5, 3, 4, 5, 6, 7, 7.5, 0, 0.25, 64, -1, 3.3][i], 0, 0, 0))
    data = b"".join(struct.pack(">8f", *p) for p in grid)
    pos2 = pos + [Vtx(1, 0x23, num=NUM_SCALED, endian=SWAP_8IN32, mega_count=15, offset=16)]
    for w, h in ((1, 1), (2, 2), (3, 3), (4, 2), (5.5, 5.5), (0, 0), (7, 1)):
        raster(
            s,
            f"point_size_{w}x{h}",
            "point size",
            pos2,
            data,
            vs=vs,
            count=16,
            stride=32,
            ops=[(OP_POINT_SIZE, f32(w), f32(h))],
        )
    raster(
        s,
        "point_size_limits",
        "point size",
        pos2,
        data,
        vs=vs,
        count=16,
        stride=32,
        ops=[(OP_POINT_LIMITS, f32(2), f32(4)), (OP_POINT_SIZE, f32(6), f32(1))],
    )
    vs_size = [
        ("call_fs",),
        ("export", Export(EXPORT_PARAM, 0)),
        ("export", Export(EXPORT_POS, 1, base=60)),
        ("export", Export(EXPORT_POS, 2, base=61)),
    ]
    for misc in (False, True):
        regs = VertexRegs(num_gprs=8, semantics=[0, 1], vs_out_cntl=(1 << 16) | ((1 << 21) if misc else 0))
        raster(
            s,
            f"point_size_vertex{'_misc' if misc else ''}",
            "point size",
            pos2,
            data,
            vs=vs_size,
            count=16,
            stride=32,
            regs=regs,
            ops=[(OP_POINT_LIMITS, f32(0), f32(16))],
        )
    # Clip and cull distances in POS2 and POS3 on a full-target triangle pair.
    tri = []
    for corner in ((-1, -1), (1, -1), (-1, 1), (1, 1)):
        d = [corner[0] + 0.25, corner[1] - 0.5, 0.75 - corner[0] * corner[1], -0.25 + corner[0]]
        e = [corner[1] * 0.5 + 0.1, -corner[0], 1.0, -1.0]
        tri.append((corner[0], corner[1], 0.5, 1.0, *d, *e))
    data = b"".join(struct.pack(">12f", *p) for p in tri)
    fetch3 = pos + [Vtx(k, 0x23, num=NUM_SCALED, endian=SWAP_8IN32, mega_count=15, offset=16 * k) for k in (1, 2)]
    # POS1 (point size, edge and kill flags) is zero.
    vs_dist = [
        ("call_fs",),
        ("export", Export(EXPORT_PARAM, 0)),
        ("export", Export(EXPORT_POS, 1, base=60)),
        ("export", Export(EXPORT_POS, 0, base=61, sel=(4, 4, 4, 4))),
        ("export", Export(EXPORT_POS, 2, base=62)),
        ("export", Export(EXPORT_POS, 3, base=63)),
    ]
    vectors = (1 << 21) | (1 << 22) | (1 << 23)
    for name, cntl, ucp in (
        ("clip0", 0x01, 0x01),
        ("clip0123", 0x0F, 0x0F),
        ("clip4567", 0xF0, 0x30),
        ("clip_no_ucp", 0x0F, 0),
        ("cull0", 0x100, 0x01),
        ("cull0123", 0xF00, 0x0F),
        ("clip0_cull1", 0x201, 0x03),
        ("vec_only", 0, 0x0F),
    ):
        regs = VertexRegs(num_gprs=8, semantics=[0, 1, 2], vs_out_cntl=cntl | vectors)
        raster(
            s,
            f"distance_{name}",
            "clip and cull",
            fetch3,
            data,
            vs=vs_dist,
            count=4,
            stride=48,
            prim=PRIM_TRIANGLE_STRIP,
            regs=regs,
            ops=[(OP_CONTEXT_REG, PA_CL_CLIP_CNTL, ucp | (1 << 24))],
        )
    # Param exports: four PARAMs with their own swizzles, the PS reading one of them by semantic.
    corners = [(-1, -1), (1, -1), (-1, 1), (1, 1)]
    data = b"".join(struct.pack(">4f", x, y, 0.5, 1.0) + u32x4(1, 0x10 * i) for i, (x, y) in enumerate(corners))
    fetch = pos + [int4(1, offset=16)]
    vs_params = [("call_fs",)] + [
        ("export", Export(EXPORT_PARAM, 2, base=k, sel=sel))
        for k, sel in enumerate(((0, 1, 2, 3), (3, 2, 1, 0), (4, 5, 4, 5), (0, 0, 7, 7)))
    ]
    vs_params.append(("export", Export(EXPORT_POS, 1, base=60)))
    out_id = 0x10 | (0x11 << 8) | (0x12 << 16) | (0x13 << 24)
    for semantic in range(4):
        regs = VertexRegs(num_gprs=8, semantics=[0, 1], param_exports=4, out_ids=[out_id])
        case = VtxCase(
            f"params_{semantic}",
            fetch,
            vs_params,
            regs,
            [(OP_ATTRIB, 0, 0, 0, len(data), 32), (OP_DRAW, PRIM_TRIANGLE_STRIP, 4, 0, 1, 0)],
            [Slot(len(data), s.blob(data))],
            [],
            [],
            (),
            NULL_PS,
            PixelRegs41(inputs=[0x10 + semantic]),
            8,
            8,
        )
        s.add(case, "param export", [("target", 8)])


def so_case(
    s, name, category, *, fetch, vs, regs, buffers, ops, data=None, extra_slots=(), stride=16, reads=(), **meta
):
    """Stream-out case. buffers: (bytes, fill) per stream-out buffer, each with a context slot after it.
    ops may name slots as "buf0" .. "buf3", "ctx0" .. "ctx3" and "slot0" and up for extra_slots."""
    data = data if data is not None else u32x4(VERTS)
    slots = [Slot(len(data), s.blob(data))]
    names = {}
    for i, (size, fill) in enumerate(buffers):
        names[f"buf{i}"] = len(slots)
        slots.append(Slot(size, fill=fill))
        names[f"ctx{i}"] = len(slots)
        slots.append(Slot(SO_CONTEXT_BYTES))
    for i, slot in enumerate(extra_slots):
        names[f"slot{i}"] = len(slots)
        slots.append(slot)
    resolved = [tuple(names[x] if isinstance(x, str) else x for x in op) for op in ops]
    case_ops = [(OP_ATTRIB, 0, 0, 0, len(data), stride), (OP_CLIP, 0, 1)] + resolved
    readbacks, regions = [], []
    for i, (size, _) in enumerate(buffers):
        readbacks += [(names[f"buf{i}"], 0, size), (names[f"ctx{i}"], 0, 4)]
        regions += [(f"buffer {i}", "bytes"), (f"context {i}", "count")]
    for slot, offset, size, label, kind in reads:
        readbacks.append((names[slot], offset, size))
        regions.append((label, kind))
    s.add(VtxCase(name, fetch, vs, regs, case_ops, slots, readbacks, [], (), NULL_PS), category, regions, **meta)


def so_vs(exports, alu=()):
    parts = [("call_fs",)] + ([("alu", list(alu))] if alu else []) + [("export", e) for e in exports]
    return parts + [("export", Export(EXPORT_PARAM, 0)), ("export", Export(EXPORT_POS, 0, base=60))]


def so_start(n, buf, size, stride):
    return [(OP_SO_BUFFER, n, buf, 0, size, stride, buf.replace("buf", "ctx"), 0), (OP_SO_CONTEXT, n, 1)]


def stream_suite(s):
    fetch = [int4(0), int4(1, offset=0, sel=(3, 2, 1, 0))]
    alu = [
        group(*(op2(0x19, 3, k, lit(k)) for k in range(4)), literals=[0xA0000000, 0xA1111111, 0xA2222222, 0xA3333333]),
        group(*(op2(0x19, 4, k, lit(k)) for k in range(4)), literals=[0xB0000000, 0xB1111111, 0xB2222222, 0xB3333333]),
    ]
    end = [(OP_SYNC,), (OP_SO_SAVE, 0), (OP_SO_ENABLE, 0)]
    # Component masks and array bases of one MEM_STREAM0 export.
    for mask in range(1, 16):
        for base in (0, 1, 3):
            exports = [Export(("stream", 0), 1, base=base, mask=mask)]
            regs = VertexRegs(semantics=[0, 1], strmout_buffer_en=1, strides=(32, 0, 0, 0))
            so_case(
                s,
                f"mask_{mask:x}_base_{base}",
                "component mask",
                fetch=fetch,
                vs=so_vs(exports),
                regs=regs,
                buffers=[(32 * 16 + 64, SENTINEL)],
                ops=so_start(0, "buf0", 32 * 16 + 64, 32)
                + [(OP_SO_ENABLE, 1), (OP_DRAW, PRIM_POINTS, 16, 0, 1, 0)]
                + end,
            )
    # ELEM_SIZE, ARRAY_SIZE and BURST_COUNT.
    for name, e in (
        ("elem0", Export(("stream", 0), 1, elem_size=0)),
        ("elem1", Export(("stream", 0), 1, elem_size=1)),
        ("elem2", Export(("stream", 0), 1, elem_size=2)),
        ("array_size_2", Export(("stream", 0), 1, array_size=2)),
        ("array_size_0", Export(("stream", 0), 1, array_size=0)),
        ("burst_2", Export(("stream", 0), 1, burst=2)),
        ("burst_4", Export(("stream", 0), 1, burst=4)),
        ("burst_2_base_5", Export(("stream", 0), 1, burst=2, base=5)),
        ("burst_3_mask_5", Export(("stream", 0), 1, burst=3, mask=5)),
    ):
        regs = VertexRegs(semantics=[0, 1], strmout_buffer_en=1, strides=(64, 0, 0, 0))
        so_case(
            s,
            f"export_{name}",
            "export fields",
            fetch=fetch,
            vs=so_vs([e], alu=alu),
            regs=regs,
            buffers=[(64 * 16 + 64, SENTINEL)],
            ops=so_start(0, "buf0", 64 * 16 + 64, 64) + [(OP_SO_ENABLE, 1), (OP_DRAW, PRIM_POINTS, 16, 0, 1, 0)] + end,
        )
    # Vertex strides smaller and larger than the record, and odd.
    for stride_dw in (1, 2, 3, 4, 5, 7, 8, 17, 64):
        exports = [Export(("stream", 0), 0), Export(("stream", 0), 1, base=4)]
        size = stride_dw * 4 * 16 + 64
        regs = VertexRegs(semantics=[0, 1], strmout_buffer_en=1, strides=(4 * stride_dw, 0, 0, 0))
        so_case(
            s,
            f"stride_{stride_dw}",
            "stride",
            fetch=fetch,
            vs=so_vs(exports),
            regs=regs,
            buffers=[(size, SENTINEL)],
            ops=so_start(0, "buf0", size, 4 * stride_dw)
            + [(OP_SO_ENABLE, 1), (OP_DRAW, PRIM_POINTS, 16, 0, 1, 0)]
            + end,
        )
    # Four buffers at once with their own strides, and buffer enables that leave some out.
    exports = [
        Export(("stream", k), r, base=b, mask=m)
        for k, r, b, m in ((0, 0, 0, 0xF), (1, 1, 0, 0x3), (2, 3, 2, 0xF), (3, 4, 1, 0x9), (0, 1, 4, 0xF))
    ]
    strides = (32, 12, 28, 8)
    for enable in (0xF, 0x5, 0xA, 0x1, 0x0):
        regs = VertexRegs(semantics=[0, 1], strmout_buffer_en=enable, strides=tuple(strides))
        ops = []
        for k in range(4):
            ops += so_start(k, f"buf{k}", strides[k] * 16 + 64, strides[k])
        ops += [(OP_SO_ENABLE, 1), (OP_DRAW, PRIM_POINTS, 16, 0, 1, 0), (OP_SYNC,)]
        ops += [(OP_SO_SAVE, k) for k in range(4)] + [(OP_SO_ENABLE, 0)]
        so_case(
            s,
            f"buffers_enable_{enable:x}",
            "multiple buffers",
            fetch=fetch,
            vs=so_vs(exports, alu=alu),
            regs=regs,
            buffers=[(st * 16 + 64, SENTINEL) for st in strides],
            ops=ops,
        )
    # Offsets loaded from a context, appends across draws, and saves between them.
    exports = [Export(("stream", 0), 0), Export(("stream", 0), 1, base=4)]
    regs = VertexRegs(semantics=[0, 1], strmout_buffer_en=1, strides=(32, 0, 0, 0))
    size = 32 * 64 + 64
    draw = (OP_DRAW, PRIM_POINTS, 8, 0, 1, 0)
    appends = {
        "two_draws": so_start(0, "buf0", size, 32)
        + [(OP_SO_ENABLE, 1), draw, (OP_DRAW, PRIM_POINTS, 5, 20, 1, 0)]
        + end,
        "save_resume": so_start(0, "buf0", size, 32)
        + [
            (OP_SO_ENABLE, 1),
            draw,
            (OP_SYNC,),
            (OP_SO_SAVE, 0),
            (OP_SO_ENABLE, 0),
            (OP_SO_CONTEXT, 0, 0),
            (OP_SO_ENABLE, 1),
            (OP_DRAW, PRIM_POINTS, 5, 20, 1, 0),
        ]
        + end,
        "save_reset": so_start(0, "buf0", size, 32)
        + [
            (OP_SO_ENABLE, 1),
            draw,
            (OP_SYNC,),
            (OP_SO_SAVE, 0),
            (OP_SO_CONTEXT, 0, 1),
            (OP_DRAW, PRIM_POINTS, 5, 20, 1, 0),
        ]
        + end,
        "rebind_keeps_offset": so_start(0, "buf0", size, 32)
        + [
            (OP_SO_ENABLE, 1),
            draw,
            (OP_SO_BUFFER, 0, "buf0", 0, size, 32, "ctx0", 0),
            (OP_DRAW, PRIM_POINTS, 5, 20, 1, 0),
        ]
        + end,
        "disable_between": so_start(0, "buf0", size, 32)
        + [
            (OP_SO_ENABLE, 1),
            draw,
            (OP_SO_ENABLE, 0),
            (OP_DRAW, PRIM_POINTS, 3, 30, 1, 0),
            (OP_SO_ENABLE, 1),
            (OP_DRAW, PRIM_POINTS, 5, 20, 1, 0),
        ]
        + end,
        "save_without_sync": so_start(0, "buf0", size, 32)
        + [
            (OP_SO_ENABLE, 1),
            draw,
            (OP_SYNC,),
            (OP_SO_SAVE, 0),
            (OP_SYNC,),
            (OP_DRAW, PRIM_POINTS, 5, 20, 1, 0),
            (OP_SO_SAVE, 0),
            (OP_SO_ENABLE, 0),
        ],
    }
    for name, ops in appends.items():
        so_case(
            s,
            f"append_{name}",
            "offsets and appends",
            fetch=fetch,
            vs=so_vs(exports),
            regs=regs,
            buffers=[(size, SENTINEL)],
            ops=ops,
            timing=name == "save_without_sync",
        )
    for start in (1, 5, 17, 63, 0x200):
        so_case(
            s,
            f"context_offset_{start}",
            "offsets and appends",
            fetch=fetch,
            vs=so_vs(exports),
            regs=regs,
            buffers=[(size, SENTINEL)],
            ops=[
                (OP_SO_BUFFER, 0, "slot0", 0, size, 32, "slot1", 0),
                (OP_SO_CONTEXT, 0, 0),
                (OP_SO_ENABLE, 1),
                draw,
                (OP_SYNC,),
                (OP_SO_SAVE, 0),
                (OP_SO_ENABLE, 0),
            ],
            extra_slots=[Slot(size), Slot(SO_CONTEXT_BYTES, fill=start)],
            reads=[("slot0", 0, size, "buffer", "bytes"), ("slot1", 0, 4, "context", "count")],
        )
    # Overflow: buffers that end inside the draw, in and between records.
    for records in (0, 1, 3, 7.5, 7.75, 15, 16):
        bsize = int(records * 32)
        so_case(
            s,
            f"overflow_{str(records).replace('.', '_')}",
            "overflow",
            fetch=fetch,
            vs=so_vs(exports),
            regs=regs,
            buffers=[(bsize + 128, SENTINEL)],
            ops=[
                (OP_SO_BUFFER, 0, "buf0", 0, bsize, 32, "ctx0", 0),
                (OP_SO_CONTEXT, 0, 1),
                (OP_QUERY_BEGIN, QUERY_STREAMOUT_STATS, "slot0", 0),
                (OP_SO_ENABLE, 1),
                (OP_DRAW, PRIM_POINTS, 16, 0, 1, 0),
                (OP_QUERY_END, QUERY_STREAMOUT_STATS, "slot0", 0),
            ]
            + end,
            extra_slots=[Slot(64, fill=0)],
            reads=[("slot0", 0, 64, "query", "query")],
        )
    # Primitives needed and written, per primitive type, with and without room.
    for prim in (PRIM_POINTS, PRIM_LINES, PRIM_TRIANGLES, PRIM_TRIANGLE_STRIP, PRIM_QUADS):
        for room in (1000, 5):
            so_case(
                s,
                f"query_{PRIMS[prim]}_{room}",
                "query",
                fetch=fetch,
                vs=so_vs(exports),
                regs=regs,
                buffers=[(32 * room + 64, SENTINEL)],
                ops=[
                    (OP_SO_BUFFER, 0, "buf0", 0, 32 * room, 32, "ctx0", 0),
                    (OP_SO_CONTEXT, 0, 1),
                    (OP_QUERY_BEGIN, QUERY_STREAMOUT_STATS, "slot0", 0),
                    (OP_SO_ENABLE, 1),
                    (OP_DRAW, prim, 12, 0, 1, 0),
                    (OP_QUERY_END, QUERY_STREAMOUT_STATS, "slot0", 0),
                ]
                + end,
                extra_slots=[Slot(64, fill=0)],
                reads=[("slot0", 0, 64, "query", "query")],
            )
    # GX2DrawStreamOut: draw what an earlier pass streamed out, from its saved filled size.
    for prim in (PRIM_POINTS, PRIM_LINES, PRIM_TRIANGLES):
        draw_stream_out(s, prim, 9)


def draw_stream_out(s, prim, count):
    fetch = [int4(0), int4(1, offset=0, sel=(3, 2, 1, 0))]
    regs = VertexRegs(semantics=[0, 1], strmout_buffer_en=1, strides=(32, 0, 0, 0))
    sz = 32 * 64 + 64
    ops = so_start(0, "buf0", sz, 32) + [
        (OP_SO_ENABLE, 1),
        (OP_DRAW, PRIM_POINTS, count, 0, 1, 0),
        (OP_SYNC,),
        (OP_SO_SAVE, 0),
        (OP_SYNC,),
        (OP_INVALIDATE, GX2_INVALIDATE_ATTRIB, "buf0"),
        (OP_ATTRIB, 0, "buf0", 0, sz, 32),
        (OP_SO_BUFFER, 0, "buf1", 0, sz, 32, "ctx1", 0),
        (OP_SO_CONTEXT, 0, 1),
    ]
    exports2 = [Export(("stream", 0), 0), Export(("stream", 0), 1, base=4)]
    so_case(
        s,
        f"draw_stream_out_{PRIMS[prim]}_{count}",
        "GX2DrawStreamOut",
        fetch=fetch,
        vs=so_vs(exports2),
        regs=regs,
        buffers=[(sz, SENTINEL), (sz, SENTINEL)],
        ops=ops + [(OP_SO_DRAW, prim, "buf0", "ctx0", 32), (OP_SYNC,), (OP_SO_SAVE, 0), (OP_SO_ENABLE, 0)],
    )


def raw_format(s, fmt, data):
    fetch = [Vtx(k, fmt, num=num, endian=SWAP_8IN32, mega_count=15) for k, num in enumerate((0, 1, 2))]
    s.capture(f"format_{fmt:02x}", "format", fetch, data)


def index_type(s, kind, perm):
    blob = struct.pack(">8I", *perm)
    s.capture(
        f"index_type_{kind}",
        "index type",
        [int4(0)],
        u32x4(VERTS),
        count=8,
        extra_slots=[Slot(len(blob), s.blob(blob))],
        draw=[(OP_DRAW_INDEXED, PRIM_POINTS, 8, kind, "slot0", 0, 0, 1, 0)],
    )


def risky_suite(s):
    # Data formats GX2 never fetches.
    data = vertex_data(s.rng, [32] * 4, False, 16, 16, VERTS)
    for fmt in RISKY_FORMATS:
        raw_format(s, fmt, data)
    perm = [5, 0, 63, 1, 62, 2, 31, 32]
    immediate(s, INDEX_U32_LE, perm)
    # A u16 index buffer off its two-byte alignment.
    blob = b"\0" + index_bytes(INDEX_U16, perm)
    s.capture(
        "index_u16_odd_address",
        "index type",
        [int4(0)],
        u32x4(VERTS),
        count=8,
        extra_slots=[Slot(len(blob), s.blob(blob))],
        draw=[(OP_DRAW_INDEXED, PRIM_POINTS, 8, INDEX_U16, "slot0", 1, 0, 1, 0)],
    )
    # Attribute buffer size 0, whose resource size field underflows.
    s.capture(
        "attrib_size_0",
        "buffer bounds",
        None,
        u32x4(VERTS),
        attrib_size=0,
        streams=[FetchStream(0, 0, 0, 0x12 | FLAG_INT)],
    )
    # Indices far past the end of the buffer.
    idx = [0x00FFFFFF, 0x7FFFFFFF, 0xFFFFFFFE, 0x10000000, 0, 1]
    blob = struct.pack(f">{len(idx)}I", *idx)
    s.capture(
        "index_far_past_end",
        "buffer bounds",
        None,
        u32x4(VERTS),
        streams=[FetchStream(0, 0, 0, 0x12 | FLAG_INT)],
        count=len(idx),
        extra_slots=[Slot(len(blob), s.blob(blob))],
        draw=[(OP_DRAW_INDEXED, PRIM_POINTS, len(idx), INDEX_U32, "slot0", 0, 0, 1, 0)],
    )


def hang_suite(s):
    """Cases that hung the console GPU, or follow one that did in the same group untried."""
    # GX2DrawIndexedImmediateEx sizes little-endian u16 indices as 32-bit ones.
    immediate(s, INDEX_U16_LE, [5, 0, 63, 1, 62, 2, 31, 32])
    # GX2DrawStreamOut of a buffer that holds nothing.
    draw_stream_out(s, PRIM_POINTS, 0)
    data = vertex_data(s.rng, [32] * 4, False, 16, 16, VERTS)
    for fmt in HANG_FORMATS:
        raw_format(s, fmt, data)
    # Adjacency primitives without a geometry shader: 10 hangs, 11 to 13 untried.
    for prim in (10, 11, 12, 13):
        s.capture(
            f"prim_adjacency_{prim}",
            "primitive type",
            [int4(0)],
            u32x4(VERTS),
            count=12,
            records=72,
            draw=[(OP_DRAW, prim, 12, 0, 1, 0)],
        )
    # Index types GX2IndexType does not name: 2 hung in one of two runs, 6 and 7 hang, 8 and up untried.
    for kind in (2, 3, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15):
        index_type(s, kind, [5, 0, 63, 1, 62, 2, 31, 32])


SUITES = {
    "vtx_format": format_suite,
    "vtx_layout": layout_suite,
    "vtx_index": index_suite,
    "vtx_export": export_suite,
    "vtx_stream": stream_suite,
    "vtx_risky": risky_suite,
    "vtx_hang": hang_suite,
}


def write_suites(doc, suites):
    """The command line of a generator: writes each named suite after its function has filled it."""
    p = argparse.ArgumentParser(description=doc)
    p.add_argument("out")
    args = p.parse_args()
    os.makedirs(args.out, exist_ok=True)
    for name, fill in suites.items():
        s = Suite(name)
        fill(s)
        s.write(args.out)


if __name__ == "__main__":
    write_suites(__doc__, SUITES)
