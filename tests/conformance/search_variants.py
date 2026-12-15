#!/usr/bin/env python3
"""Generate host-only texture and ALU alternatives, checking inputs against BASE/console.

Run search_variants.py BASE OUT. Run run_host.py BINARY OUT/probes OUT/variants
with each --driver NAME=ICD. The probe manifests link back to original case numbers.
"""

import argparse
from dataclasses import replace
import json
from pathlib import Path

import gen_alu as alu
import gen_tex as tex
import latte


def alternatives(case, meta):
    category = meta["category"]
    for binding in case.bindings:
        if binding.unit != tex.UNIT:
            continue
        for label, mapping in (("identity", 0x00010203), ("swap_rb", 0x02010003),
                               ("rgb_one", 0x00010205), ("red", 0)):
            if binding.comp_map != mapping:
                binds = [replace(b, comp_map=mapping) if b is binding else b for b in case.bindings]
                yield label, replace(case, bindings=binds)
    if meta.get("op") == "LD" or len(case.samplers) != 1:
        return
    sampler, = case.samplers
    w, lod, flags = sampler.regs
    variants = {}

    def field(name, shift, mask, values):
        for value in values:
            word = (w & ~(mask << shift)) | (value << shift)
            variants[f"{name}={value}"] = word, lod

    for filt in (0, 1):
        variants[f"filter={filt}"] = (w & ~0x7e00) | (filt << 9) | (filt << 12), lod
    if category in ("LOD/mip selection", "anisotropic filtering"):
        field("mip", 17, 3, range(3))
        for delta in (-32, -1, 1, 32):
            bias = (lod >> 20) - (4096 if lod >> 31 else 0)
            if -2048 <= bias + delta < 2048:
                variants[f"bias64+({delta})"] = w, (lod + (delta << 20)) & 0xffffffff
    if category == "depth compare":
        field("compare", 26, 7, range(8))
    if category in ("addressing/border", "cube face selection", "component map", "gather order"):
        for mode in (0, 1, 2, 3, 6):
            variants[f"address={mode}"] = (w & ~511) | mode * 73, lod
    for label, (word, level) in variants.items():
        if (word, level) != (w, lod):
            yield label, replace(case, samplers=[replace(sampler, regs=[word, level, flags])])


def textures(base, out, name):
    source = tex.Suite(name)
    tex.SUITES[name](source)
    source.write(out / "control")
    if (out / "control" / f"{name}.suite").read_bytes() != (base / "console" / f"{name}.suite").read_bytes():
        raise ValueError(f"{name}: generated input differs")
    probe = tex.Suite("search_" + name)
    probe.textures = source.textures
    for n, (case, meta) in enumerate(zip(source.cases, source.manifest, strict=True)):
        for label, variant in alternatives(case, meta):
            key = f"{n} {label}"
            probe.cases.append(replace(variant, name=key))
            probe.manifest.append(dict(name=key, source=n, setting=label))
    probe.write(out / "probes")


def gaps(base, out):
    original = alu.Builder(alu.FMT_RGBA32F)
    alu.gap_suite(original)
    blobs = [b for _, b in original.blobs]
    path = out / "control/alu_gaps.suite"
    latte.write_suite(path, f"alu_gaps v{alu.SUITE_VERSION}", blobs, original.cases)
    if path.read_bytes() != (base / "console/alu_gaps.suite").read_bytes():
        raise ValueError("alu_gaps: generated input differs")
    cases, manifest = [], []
    for n, (case, meta) in enumerate(zip(original.cases, original.manifest, strict=True)):
        if len(case.blobs) == 2:
            for op in (0x10, 0x11, 0x12, 0x13, 0x14):
                body = alu.one_per_group([alu.op3(op, 0, 0, alu.A, alu.B, alu.C),
                                          alu.op3(op, 0, 1, alu.E, alu.F, alu.G)]) + case.body[-1:]
                key = f"{n} {alu.OP3_MAIN[op]}"
                cases.append(replace(case, name=key, body=body))
                manifest.append(dict(name=key, source=n, setting=alu.OP3_MAIN[op]))
            continue
        argc = alu.GAP_OP2[meta["op"]][1]
        if not argc:
            continue
        ops = alu.OP2_FLOAT_UNARY if argc == 1 else {**alu.OP2_FLOAT_BINARY, **alu.OP2_INT_BINARY}
        for op, label in ops.items():
            key = f"{n} {label}"
            body = case.body[:1] + [alu.group(alu.op2(op, 0, 0, *[alu.A, alu.B][:argc]))]
            cases.append(replace(case, name=key, body=body))
            manifest.append(dict(name=key, source=n, setting=label))
    path = out / "probes/search_alu_gaps.suite"
    crc = latte.write_suite(path, "search_alu_gaps", blobs, cases)
    path.with_suffix(".json").write_text(json.dumps(dict(crc=crc, cases=manifest), indent=1))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    for sub in ("control", "probes"):
        (args.out / sub).mkdir(parents=True)
    gaps(args.base, args.out)
    for name in tex.SUITES:
        textures(args.base, args.out, name)


if __name__ == "__main__":
    main()
