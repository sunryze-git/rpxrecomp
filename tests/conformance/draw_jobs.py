#!/usr/bin/env python3
"""Isolated native draws after vertex byte-order conversion, using the gen_vtx fixtures."""

import argparse
import json
from pathlib import Path

from equivalence import inputs


def feedback(stride, fields):
    declarations = ["layout(location=0) in uvec4 attr;"]
    writes = []
    for k, (offset, expr, size) in enumerate(fields):
        typ = "uint" if size == 1 else f"uvec{size}"
        declarations.append(
            f"layout(location={k},xfb_buffer=0,xfb_stride={stride},xfb_offset={offset}) flat out {typ} v{k};"
        )
        writes.append(f"v{k}={expr};")
    return "\n".join(declarations), "".join(writes)


def stream_cases(name):
    index = "uvec4(gl_VertexIndex,0,0,0)"
    if name.startswith("mask_"):
        _, mask, _, base = name.split("_")
        fields = [(4 * (int(base) + k), "attr." + c, 1) for k, c in enumerate("xyzw") if int(mask, 16) & (1 << k)]
        yield 0, "mask", feedback(32, fields)
    elif name.startswith("export_elem"):
        yield 0, "vec4", feedback(64, [(0, "attr", 4)])
    elif name.startswith("stride_"):
        stride = 4 * int(name.split("_")[1])
        if stride >= 32:
            yield 0, "stride", feedback(stride, [(0, index, 4), (16, "attr", 4)])
    elif name.startswith("buffers_enable_"):
        enabled = int(name.split("_")[-1], 16)
        fields = [
            [(0, index, 4), (16, "attr", 4)],
            [(0, "attr.xy", 2)],
            [(8, "uvec4(0xa0000000u,0xa1111111u,0xa2222222u,0xa3333333u)", 4)],
            [(4, "0xb0000000u", 1)],
        ]
        for k, stride in enumerate((32, 12, 28, 8)):
            if enabled & (1 << k):
                yield k, "single buffer", feedback(stride, fields[k])


def raster_cases(name, stride):
    head = "".join(
        f"layout(location={i}) in {'uvec4' if i and name.startswith('params') else 'vec4'} a{i};"
        for i in range(stride // 16)
    )
    head += "layout(location=0) flat out uvec4 value;"
    body = "gl_Position=a0; value=uvec4(gl_VertexIndex,0,0,0);"
    if name.startswith("params_"):
        expr = ["a1", "a1.wzyx", "uvec4(0,0x3f800000,0,0x3f800000)", "uvec4(a1.x,a1.x,0,0)"][int(name[-1])]
        yield "param", "flat last", (head, body + f"value={expr};")
    elif name.startswith("distance_"):
        for mask in (0, 1, 3, 15, 48, 192, 240, 255):
            lanes = [f"a{1 + k // 4}[{k % 4}]" for k in range(8) if mask & (1 << k)]
            decl = (
                (f"out gl_PerVertex {{ vec4 gl_Position; float gl_PointSize; float gl_ClipDistance[{len(lanes)}]; }};")
                if lanes
                else ""
            )
            writes = "".join(f"gl_ClipDistance[{k}]={expr};" for k, expr in enumerate(lanes))
            yield "triangle", f"clip {mask:02x}", (head + decl, body + writes)
        for count in (1, 4):
            writes = "".join(f"gl_CullDistance[{k}]=a1[{k}];" for k in range(count))
            yield "triangle", f"cull {count}", (head + f"out float gl_CullDistance[{count}];", body + writes)
    else:
        for size in ("1.0", "2.0", "3.0", "4.0", "5.5", "6.0", "7.0"):
            yield "point", "size " + size, (head, body + f"gl_PointSize={size};")


def generate(base, out):
    out.mkdir(parents=True)
    jobs, links = [], []
    for suite_name in ("vtx_stream", "vtx_index", "vtx_risky", "vtx_export"):
        suite, _, _ = inputs(base, suite_name)
        for i, case in enumerate(suite["cases"]):
            name = case["name"]
            stride = case["ops"][5]
            data = suite["blobs"][case["slots"][0].blob]
            index = b""
            width = 0
            if suite_name == "vtx_stream":
                count = 16
                variants = [("xfb", k, label, code) for k, label, code in stream_cases(name)]
            elif name.startswith("immediate_"):
                width = 2 if name.endswith("u16") else 4
                raw = suite["blobs"][case["slots"][3].blob]
                count = len(raw) // width
                # Test the index order as supplied to the immediate command.
                index = (
                    raw
                    if name.endswith("_le")
                    else b"".join(raw[j : j + width][::-1] for j in range(0, len(raw), width))
                )
                variants = [
                    (
                        "xfb",
                        0,
                        f"indexed u{width * 8}",
                        feedback(32, [(0, "uvec4(gl_VertexIndex,0,0,0)", 4), (16, "attr", 4)]),
                    )
                ]
            elif case["width"]:
                count = case["ops"][-4]
                variants = [(kind, 0, label, code) for kind, label, code in raster_cases(name, stride)]
            else:
                continue
            for kind, k, label, (head, body) in variants:
                key = str(len(jobs))
                size = case["readbacks"][2 * k][2] if kind == "xfb" else case["width"] * case["height"] * 16
                jobs.append(f"{key} {kind} {stride} {count} {width} {size}")
                links.append([suite_name, i, kind, k, label])
                (out / (key + ".bin")).write_bytes(b"".join(data[j : j + 4][::-1] for j in range(0, len(data), 4)))
                if index:
                    (out / (key + ".idx")).write_bytes(index)
                (out / (key + ".vert")).write_text(
                    "#version 450\n" + head + "\nvoid main(){gl_PointSize=1;gl_Position=vec4(0,0,0,1);" + body + "}\n"
                )
    (out / "jobs").write_text("\n".join(jobs) + "\n")
    (out / "index.json").write_text(json.dumps(links))
    print(len(jobs), "draw jobs")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    generate(args.base, args.out)
