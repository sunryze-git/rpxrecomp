#!/usr/bin/env python3
"""Measure changes to texture consumers and retain strict raw and diagnostic controls."""

import argparse
from collections import Counter, defaultdict
import csv
import json
import math
from pathlib import Path
import struct
from tempfile import TemporaryDirectory

from downstream import checked
from gen_texture_use import generate
from latte import f32, read_suite
from matrix import configurations, recorded
from regression import load_notes
from stability import digest

FIELDS = ("color", "blend", "positive", "threshold", "alpha", "lookup")


def control():
    values = [v for y in range(4) for x in range(4) for v in (x / 4, y / 4, 0.5, 1)]
    # Opaque alpha makes the blended channel identical to the source.
    return (
        tuple(map(f32, values)),
        tuple(round(v * 255) * 257 + (v > 0) * 65536 + (v >= 0.5) * 131072 for v in values),
        tuple(min(255, int(v * 256)) for v in values),
    )


def measure(expected, actual):
    raw, packed, lookup = expected
    new_raw, new_packed, new_lookup = actual
    if not raw or len(raw) % 4 or any(len(v) != len(raw) for v in (*expected, *actual)):
        raise ValueError("incomplete texture output")
    if max(max(packed), max(new_packed)) >= 1 << 18 or max(max(lookup), max(new_lookup)) > 255:
        raise ValueError("invalid consumer encoding")
    counts = dict.fromkeys(FIELDS, 0)
    small = True
    changed = peak = mismatches = 0
    for i, (a, b) in enumerate(zip(raw, new_raw)):
        if a != b:
            mismatches += 1
            if small:
                x, y = struct.unpack("<ff", struct.pack("<II", a, b))
                small = math.isfinite(x) and math.isfinite(y) and abs(x - y) <= 1 / 255
        a, b = packed[i], new_packed[i]
        if a != b:
            color = abs((a & 255) - (b & 255))
            blend = abs((a >> 8 & 255) - (b >> 8 & 255))
            peak = max(peak, color, blend)
            counts["color"] += color != 0
            counts["blend"] += blend != 0
            counts["positive"] += bool((a ^ b) & 65536)
            if (a ^ b) & 131072:
                counts["threshold"] += 1
                counts["alpha"] += i % 4 == 3
        counts["lookup"] += lookup[i] != new_lookup[i]
        changed += a != b or lookup[i] != new_lookup[i]
    return dict(
        words=len(raw),
        raw_differences=mismatches,
        within_byte=small,
        changed=changed,
        max_color_or_blend=peak,
        **counts,
    )


def inspect(root, gate, path):
    source = path.stem.removeprefix("use_")
    for ext in (".suite", ".json"):
        if digest(path.with_suffix(ext)) != digest(root / "console" / path.with_suffix(ext).name):
            raise ValueError(f"{source}: changed fixture")
    suite = read_suite(path)
    meta = json.loads(path.with_suffix(".json").read_text())["cases"]
    original = read_suite(gate / "inputs" / (source + ".suite"))
    reference = {}
    configs = recorded(root)
    for cfg in ("console", "repeat", *configs):
        device = cfg in configs
        folder = Path(cfg.split("_")[0]) / cfg.replace("_", "-") if device else Path(cfg)
        file = root / folder / path.with_suffix(".result").name
        draws = checked(file, suite)
        notes = load_notes(file.with_suffix(".notes"), suite["cases"]) if device else {}
        base = gate / (folder if device else "inputs") / (source + ".result")
        previous = checked(base, original)
        for j in range(0, len(meta), 3):
            row = meta[j]
            index = row["source_index"]
            outputs = tuple(draw["words"] for draw in draws[j : j + 3])
            diagnostic = any(notes.get(k) for k in range(j, j + 3))
            if index == -1:
                if outputs != control() or diagnostic:
                    raise ValueError(f"{source} {cfg}: texture control failed")
                continue
            if cfg == "console":
                if outputs[0] != previous[index]["words"]:
                    raise ValueError(f"{source} {index}: original console result changed")
                reference[index] = outputs
                continue
            if cfg == "repeat":
                if reference[index] != outputs:
                    raise ValueError(f"{source} {index}: unstable GX2 capture")
                continue
            yield dict(
                suite=source,
                index=index,
                name=row["operation"],
                category=row["category"],
                config=cfg,
                diagnostic=diagnostic,
                raw_changed=outputs[0] != previous[index]["words"],
                **measure(reference[index], outputs),
            )


def summarize(rows):
    groups = defaultdict(list)
    for row in rows:
        groups[row["suite"], row["index"]].append(row)
    configs = configurations(x["config"] for group in groups.values() for x in group)
    for key, group in groups.items():
        if Counter(x["config"] for x in group) != Counter(configs):
            raise ValueError(f"{key}: missing or duplicate configuration")
        changed = [k for k in FIELDS if any(x[k] for x in group)]
        small = all(x["within_byte"] for x in group)
        peak = max(x["max_color_or_blend"] for x in group)
        if any(x["diagnostic"] or x["raw_changed"] for x in group):
            verdict = "Review"
        elif not changed:
            verdict = "Matches tested consumers" if small else "Review"
        elif peak == 1 and set(changed) <= {"color", "blend"}:
            verdict = "One code only"
        else:
            verdict = "Observable difference"
        yield dict(
            suite=key[0],
            index=key[1],
            name=group[0]["name"],
            category=group[0]["category"],
            verdict=verdict,
            within_byte=small,
            max_color_or_blend=peak,
            differences=" ".join(changed),
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gate", type=Path)
    parser.add_argument("root", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    with TemporaryDirectory() as tmp:
        inputs = Path(tmp) / "inputs"
        generate(args.gate, inputs)
        rows = [row for path in sorted(inputs.glob("*.suite")) for row in inspect(args.root, args.gate, path)]
    cases = list(summarize(rows))
    if not cases:
        parser.error("empty texture selection")
    args.out.mkdir(parents=True)
    for name, data in (("cases", cases), ("details", rows)):
        with (args.out / (name + ".csv")).open("w", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=list(data[0]))
            writer.writeheader()
            writer.writerows(data)
    print(Counter(x["verdict"] for x in cases))
    return int(any(x["verdict"] != "Matches tested consumers" for x in cases))


if __name__ == "__main__":
    raise SystemExit(main())
