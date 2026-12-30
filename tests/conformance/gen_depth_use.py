#!/usr/bin/env python3
"""Run depth-only arithmetic outliers as vertex depths against seeded GX2 attachments."""

import argparse
import csv
import json
from pathlib import Path
import struct
from tempfile import TemporaryDirectory

import gen_vtx as v
import latte as l
from downstream import checked
from gen_attachments import COPY, DB
from gen_coverage import COLOR, DEFAULT_MODE, MASK, MODE, VPORT, reg
from gen_downstream import sources
from matrix import recorded
from regression import load_notes
from stability import digest

SIZE = 32
PIXELS = SIZE * SIZE
FORMATS = {0x11: "d24s8", 0x80E: "d32f"}
FUNCS = {"never": 0, "lt": 1, "le": 3, "always": 7}
OFFSETS = (-16, -1, 0, 1, 16)
INTERMEDIATE = (-8, -4, -2, 2, 4, 8)
UNARY_OPS = {"LOG_CLAMPED", "LOG_IEEE", "EXP_IEEE", "RECIP_CLAMPED", "RECIP_FF", "RECIP_IEEE", "SQRT_IEEE"}


def reference(word, offset):
    (value,) = struct.unpack("<f", struct.pack("<I", word))
    if not 0 <= value <= 1:
        raise ValueError("expected a finite unit depth")
    shifted = value + offset / 16777215
    stored = l.f32(max(0, min(1, shifted)))
    if stored == word:
        return stored, "tie" if not offset else "clamped tie"
    return stored, "separated" if 0 <= shifted <= 1 else "clipped gap"


def program(body):
    # The original ALU uses R2 for input and R0 for output. Select the requested
    # lane using two bits in R3, then select seed or candidate for position.z.
    g = l.gpr
    tail = [
        l.group(l.op3(0x1C, 4, 0, g(3, 1), g(0, 0), g(0, 1)), l.op3(0x1C, 4, 1, g(3, 1), g(0, 2), g(0, 3))),
        l.group(l.op3(0x1C, 4, 2, g(3, 2), g(4, 0), g(4, 1))),
        l.group(l.op3(0x1C, 1, 2, g(3, 0), g(1, 2), g(4, 2), clamp=True)),
    ]
    return [
        ("call_fs",),
        ("alu", body + tail),
        ("export", l.Export(l.EXPORT_PARAM, 3, sel=(0, 0, 0, 3))),
        ("export", l.Export(l.EXPORT_POS, 1, base=60)),
    ]


def add_page(suite, source, index, operation, body, page, samples):
    data = bytearray()
    for foreground in (0, 1):
        for i in range(PIXELS):
            word, delta, depth, operands = samples[i % len(samples)]
            x, y = v.clip_xy(i % SIZE + 0.5, i // SIZE + 0.5)
            data.extend(
                struct.pack(
                    ">2f10I",
                    x,
                    y,
                    reference(depth, delta)[0],
                    l.f32(1),
                    *operands,
                    l.f32(foreground),
                    word & 1,
                    (word >> 1) & 1,
                    l.f32(1),
                )
            )
    slots = [l.Slot(len(data), suite.blob(data)), l.Slot(65536, fill=0)]
    fetch = [v.int4(k, offset=16 * k) for k in range(3)]
    for fmt, label in FORMATS.items():
        for func, bits in FUNCS.items():
            ops = [
                (l.OP_TARGET, l.FMT_RGBA32F, 1),
                (l.OP_ATTRIB, 0, 0, 0, len(data), 48),
                reg(MODE, DEFAULT_MODE),
                reg(MASK, 15),
                reg(COLOR, COPY),
                (l.OP_DEPTH, 1, fmt),
                reg(0x28810, 1 << 19),
                reg(VPORT + 16, l.f32(1)),
                reg(VPORT + 20, 0),
                (l.OP_POINT_SIZE, l.f32(1), l.f32(1)),
                reg(DB, 0x76),
                (l.OP_DRAW, l.PRIM_POINTS, PIXELS, 0, 1, 0),
                reg(DB, 2 | bits << 4),
                (l.OP_DRAW, l.PRIM_POINTS, PIXELS, PIXELS, 1, 0),
                reg(DB, 0),
            ]
            name = f"{source}_{index}_{page}_{label}_{func}"
            case = l.VtxCase(
                name,
                fetch,
                program(body),
                l.VertexRegs(num_gprs=32, semantics=[0, 1, 2]),
                ops,
                slots,
                [],
                ps=v.NULL_PS,
                width=SIZE,
                height=SIZE,
            )
            suite.add(
                case,
                "depth winner",
                [("target", SIZE)],
                source=source,
                source_index=index,
                operation=operation,
                page=page,
                depth_format=label,
                comparison=func,
                samples=[(w, d, z) for w, d, z, _ in samples],
            )


def outliers(root, source, selected, source_crc):
    path = root / "console" / ("use_" + source + ".suite")
    suite = l.read_suite(path)
    meta = json.loads(path.with_suffix(".json").read_text())
    if (
        meta["crc"] != suite["crc"]
        or meta["suite"] != path.stem
        or meta["source"] != source
        or meta["source_crc"] != source_crc
    ):
        raise ValueError("wrong consumer manifest")
    indices = {}
    for i, (case, m) in enumerate(zip(suite["cases"], meta["cases"], strict=True)):
        if case["name"] != m["name"]:
            raise ValueError("wrong consumer name")
        if m["source_index"] in selected:
            key = m["source_index"], m["kind"]
            if key in indices:
                raise ValueError(f"duplicate consumer {key}")
            indices[key] = i
    result = path.with_suffix(".result").name
    if digest(root / "console" / result) != digest(root / "repeat" / result):
        raise ValueError("unstable source consumer capture")
    ref = checked(root / "console" / result, suite)
    different = {i: set() for i in selected}
    for index in selected:
        if (index, "raw") not in indices or (index, "depth24") not in indices:
            raise ValueError(f"{source} {index}: missing raw or depth consumer")
    for cfg in recorded(root):
        folder = root / cfg.split("_")[0] / cfg.replace("_", "-")
        notes = load_notes(folder / (path.stem + ".notes"), suite["cases"])
        if any(notes[j] for j in indices.values()):
            raise ValueError(f"{cfg}: diagnostic on selected source")
        host = checked(folder / result, suite)
        for (index, kind), j in indices.items():
            if kind not in ("raw", "depth24") and ref[j]["words"] != host[j]["words"]:
                raise ValueError(f"{source} {index}: case also differs in {kind}")
        for index in selected:
            j = indices[index, "depth24"]
            different[index].update(
                k for k, (a, b) in enumerate(zip(ref[j]["words"], host[j]["words"], strict=True)) if a != b
            )
    for index, words in different.items():
        if not words:
            raise ValueError(f"{source} {index}: no depth differences")
        j = indices[index, "raw"]
        yield index, suite["cases"][j], ref[j]["words"], sorted(words), suite["blobs"]


def generate(root, report, out, intermediate=False):
    selected = {}
    with report.open(newline="") as stream:
        for row in csv.DictReader(stream):
            if row["failed_profiles"] != "depth24":
                continue
            key = row["suite"], int(row["index"])
            if key in selected or key[1] < 0 or row["verdict"] != "Observable difference":
                raise ValueError(f"invalid depth selection {key}")
            selected[key] = row["name"]
    if not selected or any(s not in ("alu", "holdout_alu") for s, _ in selected):
        raise ValueError("expected arithmetic depth-only cases")
    out.mkdir(parents=True)
    names = []
    for source, header, inputs, cases in sources():
        cohort = [i for s, i in selected if s == source]
        if not cohort:
            continue
        offsets = INTERMEDIATE if intermediate else OFFSETS
        suite = v.Suite(("depth_mid_" if intermediate else "depth_use_") + source)
        # Known outcomes for less, equal and greater, with four distinct lanes.
        body = [l.group(*(l.op2(0x19, 0, k, l.gpr(2, k)) for k in range(4)))]
        values = tuple(map(l.f32, (0.25, 0.5, 0.75, 1)))
        add_page(suite, source, -1, "control", body, 0, [(k, 0, l.f32(0.5), values) for k in range(4)])
        with TemporaryDirectory() as tmp:
            crc = l.write_suite(Path(tmp) / "source.suite", header, [b for _, b in inputs], cases)
        for i, raw, depths, words, blobs in outliers(root, source, cohort, crc):
            case = cases[i]
            if (
                case.name != selected[source, i]
                or raw["name"] != f"{i} raw {case.name}"
                or len(case.blobs) != 1
                or list(case.blobs) != raw["blobs"]
                or case.regs.kill
                or (case.name.split()[0] not in UNARY_OPS and case.name != "PVPS masked")
            ):
                raise ValueError(f"unsupported source {source} {i}")
            blob = blobs[case.blobs[0]]
            if blob != inputs[case.blobs[0]][1]:
                raise ValueError("source operand blob changed")
            samples = [(k, d, depths[k], blob.words[k // 4 * 4 : k // 4 * 4 + 4]) for k in words for d in offsets]
            for j in range(0, len(samples), PIXELS):
                add_page(suite, source, i, case.name, case.body, j // PIXELS, samples[j : j + PIXELS])
        suite.write(out)
        names.append(suite.name)
    (out / "run.txt").write_text("\n".join(names) + "\n")


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("root", type=Path, help="downstream replay with console and driver results")
    p.add_argument("report", type=Path, help="downstream cases.csv")
    p.add_argument("out", type=Path)
    p.add_argument("--intermediate", action="store_true", help="test both signs at 2, 4 and 8 depth steps")
    args = p.parse_args()
    generate(args.root, args.report, args.out, args.intermediate)
