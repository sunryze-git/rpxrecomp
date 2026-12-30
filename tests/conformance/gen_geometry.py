#!/usr/bin/env python3
"""Synthetic export, geometry and copy shaders for GX2 triangle draws."""

import struct

import gen_vtx as v
import latte as l
from gen_attachments import emit, layer
from gen_coverage import DEFAULT_MODE, MODE, TRI, reg

OUTPUT = (l.PRIM_POINTS, l.PRIM_LINE_STRIP, l.PRIM_TRIANGLE_STRIP)
BLACK = (0, 0, 0, 1)
RING = ("ring", 0)


def ring_fetch(dst, component, offset=0):
    return l.Vtx(
        dst,
        0x23,
        buffer=159,
        inst=l.VTX_FETCH,
        fetch_type=l.FETCH_NO_INDEX_OFFSET,
        src_sel=component,
        offset=offset,
        mega_fetch=False,
    )


def shaders(order, stride, cuts):
    attrs = 2 if stride > 4 else 1
    es = l.vertex_program([("call_fs",)] + [("export", l.Export(RING, j + 1, base=4 * j)) for j in range(attrs)])
    cf, code = [], []
    # A triangle's three ring offsets arrive in R0.x, R0.y and R0.w.
    start = ((2 + attrs) * len(order) + 2) & ~1
    for i, index in enumerate(order):
        cf += l.cf_vtx(start + len(code) // 2, attrs)
        for j in range(attrs):
            code += ring_fetch(2 + j, (0, 1, 3)[index], 16 * j).words()
            cf += l.Export(RING, 2 + j, base=stride * i + 4 * j).words(False, False)
        op = 0x16 if i + 1 in cuts else 0x15
        cf += [0, (op << 23) | l.BARRIER]
    cf += [0, (0x17 << 23) | (1 << 21) | l.BARRIER]
    gs = cf + [0] * (2 * start - len(cf)) + code
    sel = (1, 0, 2, 3) if attrs == 2 else (4, 5, 4, 5)
    copy = l.vertex_program(
        [
            ("vtx", [ring_fetch(j + 1, 0, 16 * j) for j in range(attrs)]),
            ("export", l.Export(l.EXPORT_PARAM, attrs, sel=sel)),
            ("export", l.Export(l.EXPORT_POS, 1, base=60)),
        ]
    )
    return es, gs, copy


def pair(s, name, category, points=TRI, order=(0, 1, 2), primitive=2, stride=4, cuts=(), cull=0, size=3):
    # The control draws the expected strips individually with no ring access.
    state = [reg(MODE, DEFAULT_MODE | cull)]
    if primitive == 0:
        state.append((l.OP_POINT_SIZE, l.f32(size), l.f32(size)))
    blue = 0.25 if stride > 4 else 0
    layers = [layer(BLACK)]
    for first in range(0, len(points), 3):
        begin = 0
        for end in (*cuts, len(order)):
            strip = [points[first + j] for j in order[begin:end]]
            layers.append(layer((0, 1, blue, 1), ops=state + [(l.OP_SYNC,)], points=strip))
            begin = end
    control = "plain_" + name
    emit(s, control, "geometry controls", layers, primitive=v.PRIMS[OUTPUT[primitive]])
    case = s.cases[-1]
    for i, op in enumerate(case.ops):
        if op[0] == l.OP_DRAW and op[3] >= 4:
            case.ops[i] = (l.OP_DRAW, OUTPUT[primitive], *op[2:])

    emit(
        s,
        name,
        category,
        [layer(BLACK), layer((1, 0, blue, 1), ops=state, points=points)],
        order=order,
        cuts=cuts,
        stride_dwords=stride,
        primitive=v.PRIMS[OUTPUT[primitive]],
        control=control,
    )
    case = s.cases[-1]
    for words in shaders(order, stride, cuts):
        data = struct.pack(f"<{len(words)}I", *words)
        case.slots.append(l.Slot((len(data) + 63) & ~63, s.blob(data), 0))
    # GX2 reserves 4096 ring items. A geometry invocation may emit several vertices.
    ring = 4096 * stride * 4
    case.slots.extend([l.Slot(ring, fill=0), l.Slot(ring * len(order), fill=0)])
    last = max(i for i, op in enumerate(case.ops) if op[0] == l.OP_DRAW)
    case.ops[last : last + 1] = [
        (l.OP_SYNC,),
        (l.OP_GEOMETRY, 1, 2, 3, 4, 5, stride, stride, len(order), primitive),
        (l.OP_DRAW, l.PRIM_TRIANGLES, len(points), 4, 1, 0),
    ]


def generate(s):
    pair(s, "triangle", "geometry triangle")
    pair(s, "degenerate", "geometry triangle", order=(0, 1, 1))
    for cull in (1, 2):
        for reverse in (0, 1):
            pair(
                s, f"winding_{cull}_{reverse}", "geometry winding", cull=cull, order=(0, 2, 1) if reverse else (0, 1, 2)
            )
    for i in range(3):
        pair(s, f"point_{i}", "geometry points", order=(i,), primitive=0)
        pair(s, f"edge_{i}", "geometry lines", order=(i, (i + 1) % 3), primitive=1)
    for size in range(1, 6):
        pair(s, f"points_{size}", "geometry point size", primitive=0, size=size)
    pair(s, "line_strip", "geometry lines", primitive=1)
    pair(s, "split_lines", "geometry cuts", order=(0, 1, 2, 0), primitive=1, cuts=(2,))
    pair(s, "closed_lines", "geometry cuts", order=(0, 1, 2, 0), primitive=1)
    two = [(2, 2), (15, 2), (2, 14), (29, 30), (16, 30), (30, 17)]
    for stride in (4, 8, 16):
        pair(s, f"two_triangles_{stride}", "geometry ring strides", points=two, stride=stride)
        pair(
            s,
            f"two_strips_{stride}",
            "geometry ring strides",
            points=two,
            stride=stride,
            order=(0, 2, 1, 0, 1, 2),
            cuts=(3,),
        )


def main():
    v.write_suites(__doc__, {"geometry": generate})


if __name__ == "__main__":
    main()
