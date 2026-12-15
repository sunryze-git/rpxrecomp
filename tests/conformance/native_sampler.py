#!/usr/bin/env python3
"""Search native Vulkan sampler settings against the saved tex_address clamp grids.

Run native_sampler.py generate BASE OUT, then run_host.py BINARY OUT OUT --suite native_sampler --driver NAME=ICD
for each baseline driver (both emitters), then native_sampler.py report BASE OUT.
BASE is the matrix directory. Only run the generated suite on hosts.
"""

import argparse
import json
from dataclasses import replace
from itertools import product
from pathlib import Path

import gen_tex
import latte
from matrix import DRIVERS, results

# Resources::resolve_sampler uses shader borders for 4, 5 and 7. Mode 6 uses
# hardware transparent black on these two views. Mode 3 requires mirror clamp.
MODES = {0: "REPEAT", 1: "MIRRORED_REPEAT", 2: "CLAMP_TO_EDGE",
         3: "MIRROR_CLAMP_TO_EDGE", 6: "CLAMP_TO_BORDER"}
FILTERS = ("NEAREST", "LINEAR")
GRIDS = ("wide", "edge")
FORMATS = ("R32F", "RGBA8")
NAME = "native_sampler"


def target(mode, grid, filt, fmt):
    return f"clamp {mode} {grid} {('point', 'linear')[filt]} {fmt}"


def candidate(u, v, filt):
    return f"{MODES[u]}/{MODES[v]}/{FILTERS[filt]}"


def generate(base, out):
    source = gen_tex.Suite("tex_address")
    gen_tex.address_suite(source)
    source_dir = out / "control"
    source_dir.mkdir()
    source.write(source_dir)
    if (source_dir / "tex_address.suite").read_bytes() != (base / "console/tex_address.suite").read_bytes():
        raise ValueError("generated tex_address differs from console input")
    cases = {c.name: c for c in source.cases}
    probe = gen_tex.Suite(NAME)
    probe.textures = source.textures
    for fmt, grid, u, v, filt in product(FORMATS, GRIDS, MODES, MODES, range(2)):
        case = cases[target(0, grid, filt, fmt)]
        sampler, = case.samplers
        regs = latte.sampler_words(clamp=(u, v, 2), mag=filt, min=filt)
        name = f"{fmt} {grid} {u} {v} {filt}"
        probe.cases.append(replace(case, name=name, samplers=[replace(sampler, regs=regs)]))
        probe.manifest.append(dict(name=name, format=fmt, grid=grid, candidate=candidate(u, v, filt)))
    probe.write(out)


def load(path, suite):
    data = results(path, suite)
    if any(not r or r["status"] for r in data):
        raise ValueError(f"missing or failed samples in {path}")
    return {c["name"]: r["words"] for c, r in zip(suite["cases"], data)}


def errors(a, b):
    if len(a) != len(b):
        raise ValueError("different grid sizes")
    return sum(a[i:i + 4] != b[i:i + 4] for i in range(0, len(a), 4))


def classify(scores):
    exact = [{k for k, v in s["candidates"].items() if not sum(v)} for s in scores.values()]
    common = sorted(set.intersection(*exact))
    if common:
        return "universal native", common
    if all(exact):
        return "driver native", []
    if any(sum(s["candidates"][s["best"]]) < sum(s["baseline"]) for s in scores.values()):
        return "partial match", []
    return "unresolved", []


def report(base, out):
    suite = latte.read_suite(base / "console/tex_address.suite")
    console = load(base / "console/tex_address.result", suite)
    probe = latte.read_suite(out / f"{NAME}.suite")
    manifest = json.loads((out / f"{NAME}.json").read_text())
    if manifest["crc"] != probe["crc"]:
        raise ValueError("probe CRC differs")
    records = {}
    for driver in DRIVERS:
        info = (base / driver / "vulkaninfo.txt").read_text()
        if not any(line.split() == ["samplerMirrorClampToEdge", "=", "true"] for line in info.splitlines()):
            raise ValueError(f"{driver}: mirror clamp support unconfirmed")
        for emitter in ("direct", "shaderc"):
            config = f"{driver}-{emitter}"
            baseline = load(base / driver / config / "tex_address.result", suite)
            path = out / config / NAME
            if path.with_suffix(".notes").read_text().strip():
                raise ValueError(f"{config}: inspect host notes before classifying")
            runs = load(path.with_suffix(".result"), probe)
            lookup = {(m["format"], m["grid"], m["candidate"]): runs[m["name"]] for m in manifest["cases"]}
            for fmt, mode, filt in product(FORMATS, range(8), range(2)):
                key = f"{fmt} clamp {mode} {FILTERS[filt]}"
                names = [target(mode, g, filt, fmt) for g in GRIDS]
                original = [errors(console[n], baseline[n]) for n in names]
                scores = {}
                for u, v, f in product(MODES, MODES, range(2)):
                    label = candidate(u, v, f)
                    scores[label] = [errors(console[n], lookup[fmt, grid, label])
                                     for n, grid in zip(names, GRIDS)]
                if mode in MODES and any(baseline[n] != lookup[fmt, g, candidate(mode, mode, filt)]
                                         for n, g in zip(names, GRIDS)):
                    raise ValueError(f"{key}: native control differs on {config}")
                records.setdefault(key, {})[config] = dict(baseline=original, candidates=scores)
    lines = ["# Native sampler search", "", "U/V/filter, transparent black border, normalized coordinates.",
             "Counts are mismatching pixels across wide and edge grids (8192 total), baseline to best.",
             "Exact classifications require both emitters on both grids. Partial means at least one improvement.",
             "Unresolved means no complete native solution and no improvement in this search.",
             "The baseline may use shader borders. A worse native result is never a recommended replacement.",
             "Each driver cell uses a single setting for both emitters. Counts are direct / shaderc when different.", "",
             "| GX2 | Classification | Common settings | " + " | ".join(DRIVERS) + " |",
             "|---|---|---|" + "---|" * len(DRIVERS)]
    for name, scores in records.items():
        joint = {}
        cells = []
        for driver in DRIVERS:
            pair = [scores[f"{driver}-{e}"] for e in ("direct", "shaderc")]
            totals = {k: [sum(s["candidates"][k]) for s in pair] for k in pair[0]["candidates"]}
            best = min(totals, key=lambda k: (sum(totals[k]), max(totals[k])))
            original = [sum(s["baseline"]) for s in pair]
            joint[driver] = dict(baseline=original, best=best, candidates=totals)
            counts = [f"{a} → {b}" for a, b in zip(original, totals[best])]
            cells.append((counts[0] if counts[0] == counts[1] else " / ".join(counts)) + f" {best}")
        kind, common = classify(joint)
        lines.append(f"| {name} | {kind} | {', '.join(common)} | " + " | ".join(cells) + " |")
        records[name] = dict(classification=kind, common=common, drivers=joint, configs=scores)
    (out / "matches.json").write_text(json.dumps(records, indent=2))
    (out / "matches.md").write_text("\n".join(lines) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("generate", "report"))
    parser.add_argument("base", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    if args.action == "generate":
        args.out.mkdir(parents=True, exist_ok=False)
        generate(args.base, args.out)
    else:
        report(args.base, args.out)


if __name__ == "__main__":
    main()
