#!/usr/bin/env python3
"""Build a deterministic second input set for each existing suite/category pair."""

import argparse
from collections import defaultdict
from dataclasses import replace
import json
from pathlib import Path
import struct

import gen_alu as alu
import gen_tex as tex
import gen_vtx as vtx
import latte


def select(suite):
    groups = defaultdict(list)
    for i, meta in enumerate(suite.manifest):
        if meta["name"] != "SAMPLE linear BC1 linear-aligned":
            groups[meta.get("category", meta.get("kind"))].append(i)
    selected = set()
    for indices in groups.values():
        selected.update(indices[j * (len(indices) - 1) // 3] for j in range(4))
    for i in sorted(selected):
        yield suite.cases[i], dict(suite.manifest[i], source_index=i)


def arithmetic_cases(fill, rng):
    b = alu.Builder(alu.FMT_RGBA32F)
    fill(b)
    cases, meta = zip(*select(b))
    for label, blob in b.blobs:
        # Keep the address inputs within the original MOVA ranges.
        if label.startswith("mova"):
            blob.words = blob.words[28:] + blob.words[:28]
        else:
            blob.words = [rng.bits() if i % 8 < 4 else w for i, w in enumerate(blob.words)]
    for c, m in zip(cases, meta):
        if c.name == "NOP":
            words = [rng.bits() for _ in range(4)]
            c.body[0] = alu.preload(0, words)
            m["lanes"] = [f"initial {w:#010x}" for w in words]
        if c.name.startswith("LITERAL mov"):
            words = [rng.bits() for _ in range(4)]
            c.body = [alu.group(alu.op2(0x19, 0, k, alu.lit(0)), literals=[w]) for k, w in enumerate(words)]
            m["lanes"] = [f"MOV {w:#010x}" for w in words]
    return b.blobs, cases, meta


def arithmetic(out, name, fill, rng):
    blobs, cases, meta = arithmetic_cases(fill, rng)
    crc = latte.write_suite(out / (name + ".suite"), name, [b for _, b in blobs], cases)
    manifest = dict(suite=name, version=alu.SUITE_VERSION, crc=crc, cases=meta, blobs=[k for k, _ in blobs])
    (out / (name + ".json")).write_text(json.dumps(manifest, indent=1))


def textures(out, name, fill, rng):
    src, dst = tex.Suite(name), tex.Suite(name)
    fill(src)
    ids = {}
    for case, meta in select(src):
        case.bindings = [replace(binding) for binding in case.bindings]
        for binding in case.bindings:
            key = binding.texture, binding.unit == tex.UNIT
            if key not in ids:
                t = src.textures[binding.texture]
                if key[1]:
                    t = replace(t, data=bytes(b ^ (rng.bits() & 255) for b in t.data))
                ids[key] = dst.texture(t)
            binding.texture = ids[key]
        if "texture" in meta:
            meta["texture"] = ids[meta["texture"], True]
        dst.cases.append(case)
        dst.manifest.append(meta)
    dst.write(out)
    return dst


def vertices(out, name, fill, rng):
    src, dst = vtx.Suite(name), vtx.Suite(name)
    fill(src)
    for case, meta in select(src):
        for i, slot in enumerate(case.slots):
            if slot.blob == latte.NO_BLOB:
                continue
            data = src.blobs[slot.blob]
            if i == 0 and case.width:
                # Move the geometry without changing the control words or buffer sizes.
                data = bytearray(data)
                for offset in range(0, len(data), case.ops[0][5]):
                    x, y = struct.unpack_from(">2f", data, offset)
                    struct.pack_into(">2f", data, offset, x * 0.75, y * 0.875)
            elif i == 0:
                data = bytes(b ^ (rng.bits() & 255) for b in data)
            case.slots[i] = replace(slot, blob=dst.blob(data))
        dst.cases.append(case)
        dst.manifest.append(meta)
    dst.write(out)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    rng = alu.Rng(0x741C9215)
    arithmetic(args.out, "alu", alu.main_suite, rng)
    arithmetic(args.out, "alu_gaps", alu.gap_suite, rng)
    for name, fill in tex.SUITES.items():
        textures(args.out, name, fill, rng)
    for name, fill in vtx.SUITES.items():
        if not name.endswith("_hang"):
            vertices(args.out, name, fill, rng)


if __name__ == "__main__":
    main()
