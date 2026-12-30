#!/usr/bin/env python3
"""Attachment tests. Every case seeds the surface before the measured draw."""

import gen_vtx as v
import latte as l
from gen_coverage import COLOR, MASK, MODE, DEFAULT_MODE, QUAD, TRI, reg, vertex

DB = 0x28800
REF = 0x28430
COPY = 0xCC << 16
DST = (0.25, 0.5, 0.75, 0.25)
SRC = (0.75, 0.25, 0.5, 0.5)
FUNCS = ("never", "lt", "eq", "le", "gt", "ne", "ge", "always")


def layer(color, z=0.5, ops=(), points=QUAD):
    return color, z, ops, points


def emit(s, name, category, layers, depth=0, aa=0, target=0x823, tile=1, **meta):
    data = bytearray()
    ops = [(l.OP_TARGET, target, tile), reg(MODE, DEFAULT_MODE), reg(MASK, 15), reg(COLOR, COPY), reg(DB, 0)]
    slots = []
    if depth:
        slots.append(l.Slot(65536, fill=0))
        ops.append((l.OP_DEPTH, 1, depth))
    if aa:
        slots.extend([l.Slot(524288, fill=0), l.Slot(65536, fill=0)])
        ops.append((l.OP_MSAA, 1, 2, aa))
    for color, z, state, points in layers:
        first = len(data) // 32
        for x, y in points:
            data.extend(vertex((x, y, z), tuple(map(l.f32, color))))
        ops.extend(state)
        ops.append((l.OP_DRAW, l.PRIM_TRIANGLE_STRIP, len(points), first, 1, 0))
    if aa:
        ops.extend([(l.OP_SYNC,), (l.OP_RESOLVE,), reg(0x28C04, 0)])
    ops.extend([reg(DB, 0), reg(COLOR, COPY)])
    ops.insert(1, (l.OP_ATTRIB, 0, 0, 0, len(data), 32))
    slots.insert(0, l.Slot(len(data), s.blob(data)))
    fetch = [l.Vtx(0, 0x23, num=l.NUM_SCALED, endian=l.SWAP_8IN32, mega_count=15), v.int4(1, offset=16)]
    vs = [("call_fs",), ("export", l.Export(l.EXPORT_PARAM, 2)), ("export", l.Export(l.EXPORT_POS, 1, base=60))]
    case = l.VtxCase(name, fetch, vs, l.VertexRegs(semantics=[0, 1]), ops, slots, [], ps=v.NULL_PS, width=32, height=32)
    s.add(
        case,
        category,
        [("target", 32)],
        layers=layers,
        target_format=target,
        tile=tile,
        depth_format=depth,
        samples=1 << aa,
        **meta,
    )


def depth_cases(s):
    for fmt in (0x11, 0x80E):
        seed = layer(DST, ops=[reg(DB, 0x76)])
        for i, func in enumerate(FUNCS):
            for z in (0.25, 0.5, 0.75):
                emit(
                    s,
                    f"depth_{fmt:x}_{func}_{z}",
                    f"depth {fmt:x}",
                    [seed, layer(SRC, z, [reg(DB, 2 | i << 4)])],
                    depth=fmt,
                    comparison=func,
                )
        for func, bits in (("lt", 1), ("eq", 2), ("gt", 4)):
            for delta in (-4, -2, -1, 0, 1, 2, 4):
                z = delta * 2**-24
                emit(
                    s,
                    f"precision_{fmt:x}_{func}_{delta}",
                    f"depth precision {fmt:x}",
                    [layer(DST, 0, [reg(DB, 0x76)]), layer(SRC, z, [reg(DB, 2 | bits << 4)])],
                    depth=fmt,
                    comparison=func,
                    delta=delta,
                )
        for write in (0, 1):
            for sync in (0, 1):
                state = ([(l.OP_SYNC,)] if sync else []) + [reg(DB, 0x12), reg(MASK, 15)]
                emit(
                    s,
                    f"write_{fmt:x}_{write}_{sync}",
                    "depth write and reuse",
                    [seed, layer(SRC, 0.25, [reg(DB, 0x72 | write << 2), reg(MASK, 0)]), layer(SRC, 0.375, state)],
                    depth=fmt,
                    write=write,
                    sync=sync,
                )


def fragment_depth(s):
    for fmt in (0x11, 0x80E):
        for i, z in enumerate((-1, -0.5, 0, 0.25, 0.5, 0.75, 1)):
            emit(
                s,
                f"fragment_z_{fmt:x}_{i}",
                "fragment depth",
                [layer(SRC, z, [reg(DB, 0x76), reg(0x286D8, 1)])],
                depth=fmt,
                clip_z=z,
            )
            case = s.cases[-1]
            case.ps_regs = l.PixelRegs41(inputs=[], flat=False, position=True)
            case.ps = l.cf_export_done(0) + [0, 0]


def stencil_cases(s):
    seed = layer(DST, ops=[reg(REF, 0xFFFF55), reg(DB, 1 | 7 << 8 | 2 << 14)])
    for i, func in enumerate(FUNCS):
        for ref in (0x54, 0x55, 0x56):
            emit(
                s,
                f"stencil_{func}_{ref}",
                "stencil compare",
                [seed, layer(SRC, ops=[reg(REF, 0xFFFF00 | ref), reg(DB, 1 | i << 8)])],
                depth=0x11,
                comparison=func,
                reference=ref,
            )
    for op in range(8):
        for mask in (15, 255):
            update = layer(SRC, ops=[reg(MASK, 0), reg(REF, mask << 16 | 0xFF33), reg(DB, 1 | 7 << 8 | op << 14)])
            value = (0x55, 0, 0x33, 0x56, 0x54, 0xAA, 0x56, 0x54)[op]
            expected = (value & mask) | (0x55 & ~mask)
            check = layer(SRC, ops=[reg(MASK, 15), reg(REF, 0xFFFF00 | expected), reg(DB, 1 | 2 << 8)])
            emit(
                s,
                f"stencil_op_{op}_{mask}",
                "stencil update",
                [seed, update, check],
                depth=0x11,
                operation=op,
                write_mask=mask,
                expected=expected,
            )
    for op, start, expected in ((3, 255, 255), (4, 0, 0), (6, 255, 0), (7, 0, 255)):
        for route, ctrl in (
            ("pass", 1 | 7 << 8 | op << 14),
            ("fail", 1 | op << 11),
            ("depth_fail", 3 | 7 << 8 | op << 17),
        ):
            init = layer(DST, ops=[reg(REF, 0xFFFF00 | start), reg(DB, 1 | 7 << 8 | 2 << 14)])
            modify = layer(SRC, ops=[reg(MASK, 0), reg(DB, ctrl)])
            for ref in (expected, 255 - expected):
                check = layer(SRC, ops=[reg(MASK, 15), reg(REF, 0xFFFF00 | ref), reg(DB, 1 | 2 << 8)])
                emit(
                    s,
                    f"stencil_{route}_{op}_{ref}",
                    "stencil limits",
                    [init, modify, check],
                    depth=0x11,
                    operation=op,
                    route=route,
                    initial=start,
                    expected=expected,
                    reference=ref,
                )


def blends(s):
    for op in range(5):
        for src, dst in ((1, 0), (0, 1), (1, 1), (4, 5), (6, 7), (2, 3), (8, 9)):
            for separate in (0, 1):
                bits = src | op << 5 | dst << 8 | separate * ((1 << 29) | (1 << 16))
                state = [reg(0x28780, bits), reg(COLOR, COPY | 0x100)]
                emit(
                    s,
                    f"blend_{op}_{src}_{dst}_{separate}",
                    "separate alpha" if separate else "blend",
                    [layer(DST), layer(SRC, ops=state)],
                    operation=op,
                    factors=[src, dst],
                )


def exports(s):
    for i, color in enumerate((SRC, DST, (-1, 0, 1, 2), (0.1, 0.3, 0.6, 0.9), (2**-14, 2**-24, 2**-30, 65504))):
        for mask in (1, 5, 10, 15):
            emit(s, f"float_{i}_{mask}", "RGBA32F export", [layer(DST), layer(color, ops=[reg(MASK, mask)])])


def packed(s):
    colors = (
        (0, 0, 0, 0),
        (1, 1, 1, 1),
        SRC,
        (-0.5, 0.25, 1.5, 0.5),
        (0.5 / 255, 1.5 / 255, 2.5 / 255, 127.5 / 255),
        (0.003, 0.01, 0.18, 0.9),
    )
    for fmt, name in (
        (0x1A, "RGBA8"),
        (0x41A, "sRGB"),
        (0x19, "RGB10A2"),
        (0x820, "RGBA16F"),
        (0x816, "R11G11B10F"),
        (0x21A, "RGBA8 SNORM"),
        (0x1F, "RGBA16 UNORM"),
        (0x1B, "A2B10G10R10"),
    ):
        for i, color in enumerate(colors):
            emit(s, f"packed_{fmt:x}_{i}", name, [layer(DST), layer(color)], target=fmt)
        for op in range(5):
            state = [reg(0x28780, 4 | op << 5 | 5 << 8), reg(COLOR, COPY | 0x100)]
            emit(
                s,
                f"packed_blend_{fmt:x}_{op}",
                name + " blend",
                [layer(DST), layer(SRC, ops=state)],
                target=fmt,
                operation=op,
            )


def tiled(s):
    for fmt in (0x1A, 0x820, 0x823):
        for tile in (1, 2, 4):
            for sync in (0, 1):
                state = [(l.OP_SYNC,)] if sync else []
                emit(
                    s,
                    f"tile_{fmt:x}_{tile}_{sync}",
                    "color layout and synchronization",
                    [layer(DST), layer(SRC, ops=state, points=TRI)],
                    tile=tile,
                    target=fmt,
                    sync=sync,
                )


def multisample(s):
    for aa in (1, 2):
        for i, points in enumerate((QUAD, TRI, [(0, 0), (32, 0), (0, 32)])):
            emit(
                s,
                f"resolve_{1 << aa}_{i}",
                "multisample resolve",
                [layer((0, 0, 0, 1)), layer((1, 1, 1, 1), points=points)],
                aa=aa,
                target=0x1A,
                tile=2,
            )
        for mask in range(1 << (1 << aa)):
            state = [reg(0x28C48, 0x01010101 * mask)]
            emit(
                s,
                f"mask_{1 << aa}_{mask}",
                "multisample mask",
                [layer((0, 0, 0, 1)), layer((1, 1, 1, 1), ops=state)],
                aa=aa,
                target=0x1A,
                tile=2,
                sample_mask=mask,
            )
        for shift in range(8):
            x = 8 + shift / 8
            points = [(x, 0), (32, 0), (x, 32), (32, 32)]
            emit(
                s,
                f"edge_{1 << aa}_{shift}",
                "multisample edge",
                [layer((0, 0, 0, 1)), layer((1, 1, 1, 1), points=points)],
                aa=aa,
                target=0x1A,
                tile=2,
            )


def main():
    v.write_suites(
        __doc__,
        {
            "depth": depth_cases,
            "stencil": stencil_cases,
            "blend": blends,
            "float_export": exports,
            "packed_export": packed,
            "color_layout": tiled,
            "fragment_depth": fragment_depth,
            "msaa": multisample,
        },
    )


if __name__ == "__main__":
    main()
