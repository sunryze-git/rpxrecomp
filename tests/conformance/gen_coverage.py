#!/usr/bin/env python3
"""Version 3 raster and stream reuse fixtures. Paint the background before measuring coverage."""

from itertools import permutations
import struct

import gen_vtx as v
import latte as l

MODE = 0x28814
MASK = 0x28238
COLOR = 0x28808
SCISSOR = 0x28240
VPORT = 0x2843C
LAST = 1 << 19
DEFAULT_MODE = (1 << 21) | LAST
BACKGROUND = (0x18345A78, 0xA572D83C, 0xC03D971B, 0x56E11234)
INK = (0xE94CD31A, 0x921B36FC, 0x47C80F51, 0xB62F7CDE)
QUAD = [(0, 0), (32, 0), (0, 32), (32, 32)]
TRI = [(3, 5), (28, 8), (11, 29)]


def reg(address, value):
    return l.OP_CONTEXT_REG, address, value


def vertex(point, color):
    x, y = v.clip_xy(*point[:2])
    z = point[2] if len(point) > 2 else 0.5
    w = point[3] if len(point) > 3 else 1.0
    return struct.pack(">4f4I", x * w, y * w, z * w, w, *color)


def draw(s, name, category, points, prim=l.PRIM_TRIANGLES, ops=(), colors=None):
    fetch = [l.Vtx(0, 0x23, num=l.NUM_SCALED, endian=l.SWAP_8IN32, mega_count=15), v.int4(1, offset=16)]
    vs = [("call_fs",), ("export", l.Export(l.EXPORT_PARAM, 2)), ("export", l.Export(l.EXPORT_POS, 1, base=60))]
    data = b"".join(vertex(p, BACKGROUND) for p in QUAD)
    data += b"".join(vertex(p, colors[i] if colors else INK) for i, p in enumerate(points))
    setup = [
        reg(MODE, DEFAULT_MODE),
        reg(MASK, 15),
        reg(COLOR, 0xCC << 16),
        (l.OP_DRAW, l.PRIM_TRIANGLE_STRIP, 4, 0, 1, 0),
    ]
    v.raster(
        s,
        name,
        category,
        fetch,
        data,
        vs=vs,
        count=len(points),
        prim=prim,
        stride=32,
        ops=setup + list(ops),
        background=BACKGROUND,
        foreground=colors or [INK],
        points=points,
        primitive=v.PRIMS[prim],
        state=ops,
    )
    s.cases[-1].ops[-1] = (l.OP_DRAW, prim, len(points), 4, 1, 0)


def edges(s):
    for shift in (-129, -128, -127, -2, -1, 0, 1, 2, 127, 128, 129):
        t = shift / 256
        for axis in (0, 1):
            points = [(4.5 + t, 2), (4.5 + t, 29), (29, 12)]
            if axis:
                points = [(y, x) for x, y in points]
            draw(s, f"subpixel_{axis}_{shift}", "subpixel edges", points)
    for side in (0, 1):
        for order in (0, 1):
            q = [(3, 3), (29, 3), (3, 29), (29, 29)]
            triangles = ((0, 1, 2), (2, 1, 3)) if side else ((0, 1, 3), (0, 3, 2))
            indices = [i for tri in triangles[:: 1 - 2 * order] for i in tri]
            colors = [INK, tuple(reversed(INK))][:: 1 - 2 * order]
            draw(
                s,
                f"diagonal_{side}_{order}",
                "shared edges",
                [q[i] for i in indices],
                colors=[c for c in colors for _ in range(3)],
            )
    for n in range(8):
        for reverse in (0, 1):
            draw(s, f"cull_{n}_{reverse}", "face culling", TRI[:: 1 - 2 * reverse], ops=[reg(MODE, DEFAULT_MODE | n)])
    for prim, name in v.PRIMS.items():
        points = TRI + [(24, 26)] if prim in (l.PRIM_QUADS, l.PRIM_QUAD_STRIP, l.PRIM_LINES) else TRI
        for last in (0, 1):
            draw(
                s,
                f"flat_{name}_{last}",
                "flat vertex selection",
                points,
                prim,
                [reg(MODE, (1 << 21) | last * LAST)],
                [(i + 1, i + 7, 3, 9) for i in range(len(points))],
            )
    for k, pts in enumerate(
        ([TRI[0]] * 3, [(1, 1), (16, 16), (28, 28)], [(2, 2), (2.5, 2.5), (2, 3)], [(1, 1), (31, 31), (31, 31.01)])
    ):
        draw(s, f"thin_{k}", "degenerate triangles", pts)


def clipping(s):
    for k, z in enumerate((-2, -1, -0.001, 0, 0.001, 0.5, 0.999, 1, 1.001, 2)):
        for crossing in (0, 1):
            pts = [(x, y, 0.5 if crossing and i else z) for i, (x, y) in enumerate(TRI)]
            draw(s, f"depth_clip_{k}_{crossing}", "depth clipping", pts)
    for k, bounds in enumerate(
        (
            (0, 0, 32, 32),
            (1, 1, 31, 31),
            (3, 7, 12, 19),
            (0, 0, 1, 1),
            (31, 31, 32, 32),
            (16, 16, 16, 16),
            (7, 8, 7, 23),
            (8, 13, 40, 40),
        )
    ):
        x, y, r, b = bounds
        draw(
            s,
            f"scissor_{k}",
            "scissor",
            QUAD,
            l.PRIM_TRIANGLE_STRIP,
            [reg(SCISSOR, (1 << 31) | x | (y << 16)), reg(SCISSOR + 4, r | (b << 16))],
        )
    for k, (x, y, w, h) in enumerate(
        ((0, 0, 32, 32), (3, 5, 18, 14), (-4, 8, 24, 32), (3.5, 4.5, 9, 13), (15, 15, 1, 1), (18, 18, 30, 30))
    ):
        values = [w / 2, x + w / 2, -h / 2, y + h / 2]
        draw(
            s,
            f"viewport_{k}",
            "viewport",
            QUAD,
            l.PRIM_TRIANGLE_STRIP,
            [reg(VPORT + i * 4, l.f32(val)) for i, val in enumerate(values)],
        )
    for k, w in enumerate((0.125, 0.5, 1, 2, 8)):
        draw(s, f"perspective_{k}", "homogeneous clipping", [(-8, 4, 0.5, w), (40, 10, 0.5, 2), (17, 39, 0.5, 1)])


def writes(s):
    for mask in range(16):
        draw(s, f"mask_{mask:x}", "channel write mask", QUAD, l.PRIM_TRIANGLE_STRIP, [reg(MASK, mask)])
    for op in range(16):
        draw(s, f"logic_{op:x}", "integer logic", QUAD, l.PRIM_TRIANGLE_STRIP, [reg(COLOR, op * 17 << 16)])
    for sync in (0, 1):
        for mask in (1, 5, 10, 15):
            ops = ([(l.OP_SYNC,)] if sync else []) + [reg(MASK, mask)]
            draw(s, f"boundary_{sync}_{mask}", "display list boundary", TRI, ops=ops)


def varyings(s):
    for sel in permutations(range(4)):
        draw(s, "swizzle_" + "".join(map(str, sel)), "pixel export swizzle", QUAD, l.PRIM_TRIANGLE_STRIP)
        s.cases[-1].ps = l.vertex_program([("export", l.Export(l.EXPORT_PIXEL, 0, sel=sel))])
        s.manifest[-1]["swizzle"] = sel
    for k, weights in enumerate(((1, 1, 1, 1), (1, 2, 1, 2), (1, 1, 4, 4), (8, 2, 1, 0.5), (0.125, 1, 1, 8))):
        for z in (0.25, 0.75):
            points = [(x, y, z, w) for (x, y), w in zip(QUAD, weights)]
            colors = [tuple(map(l.f32, (x / 32, y / 32, z, 1))) for x, y in QUAD]
            draw(s, f"varying_{k}_{z}", "smooth interpolation", points, l.PRIM_TRIANGLE_STRIP, colors=colors)
            s.cases[-1].ps_regs = l.PixelRegs41(flat=False)


def positions(s):
    # The depth lane failed the control, so export only window coordinates and W.
    for n in (0, 1):
        for k, weights in enumerate(((1, 1, 1, 1), (1, 2, 1, 2), (1, 1, 4, 4), (8, 2, 1, 0.5), (0.125, 1, 1, 8))):
            points = [(x, y, 0.5, w) for (x, y), w in zip(QUAD, weights)]
            draw(s, f"position_r{n}_{k}", "fragment coordinates", points, l.PRIM_TRIANGLE_STRIP)
            case = s.cases[-1]
            case.ps_regs = l.PixelRegs41(inputs=list(range(n)), flat=False, position=True)
            case.ps = l.vertex_program([("export", l.Export(l.EXPORT_PIXEL, n, sel=(0, 1, 4, 3)))])
            s.manifest[-1].update(position_gpr=n, channels=["x", "y", "zero", "position.w"])


def layouts(s):
    for gap in (0, 4, 12, 16, 28, 48, 112, 240):
        for tail in (0, 4, 16, 64):
            stride = 32 + gap + tail
            fetch = [l.Vtx(0, 0x23, num=l.NUM_SCALED, endian=l.SWAP_8IN32, mega_count=15), v.int4(1, offset=16 + gap)]
            vs = [("call_fs",), ("export", l.Export(l.EXPORT_PARAM, 2)), ("export", l.Export(l.EXPORT_POS, 1, base=60))]
            data = bytearray()
            for i, point in enumerate(QUAD):
                raw = vertex(point, tuple(x ^ i for x in INK))
                data.extend(raw[:16] + b"\xa5" * gap + raw[16:] + b"\x5a" * tail)
            v.raster(
                s,
                f"layout_{gap}_{tail}",
                "padded attributes",
                fetch,
                data,
                vs=vs,
                count=4,
                prim=l.PRIM_TRIANGLE_STRIP,
                stride=stride,
                gap=gap,
                padding=tail,
                attribute_offset=16 + gap,
                vertex_stride=stride,
            )


def alpha(s):
    ref = l.f32(0.5)
    for func, name in enumerate(("never", "lt", "eq", "le", "gt", "ne", "ge", "always")):
        for bits in (0, ref - 1, ref, ref + 1, l.f32(1.0), 0x7FC00000):
            color = (*INK[:3], bits)
            draw(
                s,
                f"alpha_{name}_{bits:08x}",
                "alpha comparison",
                QUAD,
                l.PRIM_TRIANGLE_STRIP,
                [reg(0x28438, ref), reg(0x28410, 8 | func)],
                [color] * 4,
            )
            case = s.cases[-1]
            case.ops.insert(1, reg(0x28410, 7))
            case.ops.append(reg(0x28410, 7))
            s.manifest[-1].update(comparison=name, reference=ref, alpha=bits)


def reuse(s):
    for prim in (l.PRIM_POINTS, l.PRIM_LINES, l.PRIM_TRIANGLES):
        for count in (3, 6, 12, 24, 48):
            v.draw_stream_out(s, prim, count)


def main():
    v.write_suites(
        __doc__,
        {
            "raster_edges": edges,
            "raster_clip": clipping,
            "raster_writes": writes,
            "stream_reuse": reuse,
            "raster_varyings": varyings,
            "raster_layout": layouts,
            "raster_position": positions,
            "raster_alpha": alpha,
        },
    )


if __name__ == "__main__":
    main()
