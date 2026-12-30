#!/usr/bin/env python3
"""Native shader expressions for the operand layouts in gen_alu, captured via transform feedback."""

import argparse
import json
from pathlib import Path
import struct

from equivalence import inputs

UNARY = {
    "MOV": ["x"],
    "FRACT": ["fract(x)"],
    "TRUNC": ["trunc(x)"],
    "CEIL": ["ceil(x)"],
    "FLOOR": ["floor(x)"],
    "RNDNE": ["roundEven(x)", "round(x)"],
    "EXP_IEEE": ["exp2(x)"],
    "LOG_CLAMPED": ["log2(x)"],
    "LOG_IEEE": ["log2(x)"],
    "SQRT_IEEE": ["sqrt(x)"],
    "SIN": ["sin(x*6.28318530718)"],
    "COS": ["cos(x*6.28318530718)"],
    **{"RECIP_" + s: ["1.0/x"] for s in ("IEEE", "FF", "CLAMPED")},
    **{"RECIPSQRT_" + s: ["inversesqrt(x)", "1.0/sqrt(x)"] for s in ("IEEE", "FF", "CLAMPED")},
}
BINARY = {
    "ADD": "x+y",
    "MUL": "x*y",
    "MUL_IEEE": "x*y",
    "MAX": "max(x,y)",
    "MIN": "min(x,y)",
    "MAX_DX10": "max(x,y)",
    "MIN_DX10": "min(x,y)",
}


def expressions(name):
    op, _, suffix = name.partition(" ")
    modified = suffix == "srcmod"
    if op in UNARY or op in BINARY:
        if suffix in ("omod", "clamp"):
            args = "vec4 x=vec4(a.x),y=vec4(a.y);"
        elif op in BINARY:
            args = (
                "vec4 x=vec4(-a.x,a.x,abs(a.x),-abs(a.x)),y=vec4(a.y,-a.y,a.y,abs(a.y));"
                if modified
                else "vec4 x=a,y=a.yxwz;"
            )
        else:
            args = "vec4 x=vec4(-a.x,abs(a.y),-abs(a.z),a.w);" if modified else "vec4 x=a;"
        for expression in UNARY[op] if op in UNARY else [BINARY[op]]:
            body = args + f"precise vec4 r={expression};"
            if suffix == "omod":
                body += "r*=vec4(2,4,0.5,1);"
            elif suffix == "clamp":
                body += "r=clamp(r*vec4(1,2,4,0.5),0.0,1.0);"
            yield expression, body
    elif op.startswith("MULADD") and "_64" not in op:
        if op.startswith("MULADD_IEEE_"):
            args = "vec4 x=vec4(a.x,b.x,0,0),y=vec4(a.y,b.y,0,0),z=vec4(a.z,b.z,0,0);"
        elif suffix == "clamp":
            args = "vec4 x=vec4(a.x,b.x,a.x,b.x),y=vec4(a.y,b.y,a.y,b.y),z=vec4(a.z,b.z,a.z,b.z);"
        else:
            args = "vec4 x=vec4(a.x,-a.x,a.x,b.x),y=vec4(a.yyy,b.y),z=vec4(a.z,a.z,-a.z,b.z);"
        scale = {"M2": "2.0", "M4": "4.0", "D2": "0.5"}.get(op.split("_")[-1], "1.0")
        for expr in ("fma(x,y,z)", "x*y+z"):
            body = args + f"precise vec4 r=({expr})*{scale};"
            if suffix == "clamp":
                body += "r.xy=clamp(r.xy,0.0,1.0);"
            yield expr, body
    elif op in ("DOT4", "DOT4_IEEE"):
        if modified:
            yield "dot", "vec4 r=vec4(dot(vec4(-a.x,a.y,-abs(a.z),a.w),vec4(b.x,abs(b.y),b.z,-b.w)));"
        else:
            yield "dot", "float d=dot(a,b); vec4 r=vec4(d,d*2,clamp(d,0.0,1.0),d*0.5);"
    elif op in ("PRED_SETGT_UINT", "PRED_SETGE_UINT"):
        for cmp in ("<", "<=", ">", ">="):
            yield (
                "uint " + cmp,
                (f"vec4 r=vec4(float(raw.x {cmp} raw.y),uintBitsToFloat(uvec3(0xdead0001,0xdead0002,0xdead0003)));"),
            )
    elif name == "PVPS forward":
        yield "add/mul/div", "precise float v=a.x+a.y; float q=1.0/a.x; precise vec4 r=vec4(v,a.x*a.y,q,v+q);"
    elif name == "PVPS masked":
        yield (
            "clamp/floor/sqrt",
            ("vec4 r=vec4(clamp((a.x+a.y)*2.0,0.0,1.0),floor(a.x),sqrt(a.x),uintBitsToFloat(0xdead0000u));"),
        )
    elif name == "PVPS vector in trans":
        yield "add/mul", "vec4 r=vec4(a.x+a.y,a.x*a.y,a.x+a.y,a.x*a.y);"
    elif name == "LITERAL arith":
        yield (
            "literal",
            (
                "vec4 r=vec4(a.x+uintBitsToFloat(0x7fc12345u),a.x*uintBitsToFloat(3u),"
                "-uintBitsToFloat(0x7fc00001u),abs(uintBitsToFloat(0xffffffffu)));"
            ),
        )
    elif name == "CONST 252 and modifiers":
        yield "inline", "vec4 r=vec4(0.5,-0.0,abs(uintBitsToFloat(0xffffffffu)),a.x+0.5);"


def generate(base, out):
    out.mkdir(parents=True)
    jobs, links = [], []
    for name in ("alu", "alu_gaps"):
        suite, _, _ = inputs(base, name)
        for n, case in enumerate(suite["cases"]):
            blobs = [suite["blobs"][i].words for i in case["blobs"]]
            for label, body in expressions(case["name"]):
                key = str(len(jobs))
                count = case["width"] * case["height"]
                stride = 16 * len(blobs)
                source = "#version 450\nlayout(location=0) in uvec4 raw;\n"
                if len(blobs) == 2:
                    source += "layout(location=1) in uvec4 other;\n"
                source += (
                    "layout(location=0,xfb_buffer=0,xfb_stride=16,xfb_offset=0) flat out uvec4 value;\n"
                    "void main(){gl_PointSize=1; gl_Position=vec4(0,0,0,1); vec4 a=uintBitsToFloat(raw);"
                )
                if len(blobs) == 2:
                    source += "vec4 b=uintBitsToFloat(other);"
                source += body + "value=floatBitsToUint(r);}\n"
                (out / (key + ".vert")).write_text(source)
                (out / (key + ".bin")).write_bytes(
                    b"".join(struct.pack("<4I", *blob[p : p + 4]) for p in range(0, count * 4, 4) for blob in blobs)
                )
                jobs.append(f"{key} xfb {stride} {count} 0 {count * 16}")
                links.append([name, n, "alu", 0, label])
    (out / "jobs").write_text("\n".join(jobs) + "\n")
    (out / "index.json").write_text(json.dumps(links))
    print(len(jobs), "arithmetic jobs")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    generate(args.base, args.out)
