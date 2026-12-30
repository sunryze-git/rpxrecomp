#!/usr/bin/env python3
"""Append color, blend, comparison and dependent texture consumers to frozen TEX cases."""

import argparse
from dataclasses import replace
from pathlib import Path
from tempfile import TemporaryDirectory

import gen_alu as alu
import gen_tex as tex
import holdout
import latte as l
from gen_downstream import quantize, selection, vector
from matrix import configurations

UNIT = 7


def composite():
    # Pack two rounded bytes and two predicate bits into an exactly representable float.
    g = l.gpr

    def vec(op, dst, src, arg=None):
        args = [] if arg is None else [arg]
        return l.group(*(l.op2(op, dst, k, g(src, k), *args) for k in range(4)))

    def scale(dst, src, factor):
        return l.group(*(l.op2(2, dst, k, g(src, k), l.lit(0)) for k in range(4)), literals=[l.f32(factor)])

    def add(src):
        return l.group(*(l.op2(0, 0, k, g(0, k), g(src, k)) for k in range(4)))

    half = l.const(l.SRC_HALF)
    return [
        vec(9, 5, 0, l.const(l.SRC_0)),
        vec(10, 6, 0, half),
        vector(0x19, clamp=True),
        vec(0, 4, 0, -half),
        vec(2, 4, 4, g(0, 3)),
        vec(0, 4, 4, half),
        scale(4, 4, 255),
        vec(0x13, 4, 4),
        scale(4, 4, 256),
        scale(0, 0, 255),
        vec(0x13, 0, 0),
        add(4),
        scale(5, 5, 65536),
        add(5),
        scale(6, 6, 131072),
        add(6),
    ] + [l.group(l.op2(0x6B, 0, k, g(0, k))) for k in range(4)]


def append_cases(dst, case, index, category, ramp):
    if any(b.unit == UNIT for b in case.bindings + case.samplers):
        raise ValueError("dependent texture unit in use")
    fetch = [tex.sample(dst=4, src=0, unit=UNIT), tex.sample(dst=5, src=0, unit=UNIT, src_sel=(2, 3, 0, 1))]
    xyzw = [l.group(*(l.op2(0x19, 0, 2 * j + k, l.gpr(4 + j, k)) for k in range(2))) for j in range(2)]
    for profile, tail in (
        ("raw", []),
        ("packed", [("alu", composite())]),
        ("lookup", [("alu", [vector(0x19, clamp=True)]), ("tex", fetch), ("alu", xyzw + quantize(255))]),
    ):
        name = f"{index} {profile}"
        c = replace(case, name=name, clauses=case.clauses + tail)
        if profile == "lookup":
            c.bindings = c.bindings + [l.Binding(UNIT, ramp)]
            c.samplers = c.samplers + [tex.point_sampler(UNIT)]
        dst.cases.append(c)
        dst.manifest.append(
            dict(name=name, source_index=index, operation=case.name, category=category, profile=profile)
        )


def generate(gate, out):
    scores = selection(gate)
    configs = configurations(cfg for _, _, cfg in scores)
    out.mkdir(parents=True)
    names = []
    rng = alu.Rng(0x741C9215)
    for fill in (alu.main_suite, alu.gap_suite):
        holdout.arithmetic_cases(fill, rng)
    ramp_data = bytes(c for y in range(256) for x in range(256) for c in (x, y, 0, 255))
    with TemporaryDirectory() as tmp:
        for name, fill in tex.SUITES.items():
            original = tex.Suite(name)
            fill(original)
            for prefix in ("", "holdout_"):
                if prefix:
                    src = holdout.textures(Path(tmp), name, fill, rng)
                else:
                    src = original
                    src.write(tmp)
                source = prefix + name
                path = gate / "inputs" / (source + ".suite")
                if path.read_bytes() != (Path(tmp) / (name + ".suite")).read_bytes():
                    raise ValueError(f"{source}: frozen suite differs")
                dst = tex.Suite("use_" + source)
                ramp = dst.texture(tex.tex2d(0x1A, 256, 256, ramp_data))
                # The four channels address four different ramp coordinates.
                control = dst.coords(
                    [(l.f32(x / 4), l.f32(y / 4), l.f32(0.5), l.f32(1)) for y in range(4) for x in range(4)], 4, 4
                )
                fixture = l.tex_fixture(4, 4, 1) + [
                    ("alu", [l.group(*(l.op2(0x19, 0, k, l.gpr(2, k)) for k in range(4)))])
                ]
                append_cases(dst, l.TexCase("control", fixture, [l.Binding(0, control)], [], 4, 4), -1, "control", ramp)
                for i, (case, meta) in enumerate(zip(src.cases, src.manifest, strict=True)):
                    if case.name == "SAMPLE linear BC1 linear-aligned" and name == "tex_risky":
                        continue
                    rows = [scores[source, i, cfg] for cfg in configs]
                    if any(row["name"] != case.name for row in rows):
                        raise ValueError(f"{source} {i}: wrong operation")
                    if not any(row["after"] == "Mismatch" for row in rows):
                        continue
                    if meta["result"] != "float" or any(row["after"] in ("Blocked", "Review") for row in rows):
                        raise ValueError(f"{source} {i}: unsupported profile")
                    binds = [replace(b, texture=dst.texture(src.textures[b.texture])) for b in case.bindings]
                    append_cases(dst, replace(case, bindings=binds), i, meta["category"], ramp)
                if len(dst.cases) > 3:
                    dst.write(out)
                    names.append(dst.name)
    (out / "run.txt").write_text("\n".join(names) + "\n")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("gate", type=Path)
    p.add_argument("out", type=Path)
    args = p.parse_args()
    generate(args.gate, args.out)
