#!/usr/bin/env python3
"""Check repeated depth winners and compare every recorded configuration against the console."""

import argparse
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path
from tempfile import TemporaryDirectory

from downstream import checked
from gen_depth_use import PIXELS, generate, reference
from latte import f32, read_suite
from matrix import recorded
from regression import load_notes
from stability import digest

BLACK = (0, 0, 0, f32(1))
WHITE = (f32(1),) * 4


def winners(meta, target):
    if len(target) != PIXELS * 4:
        raise ValueError("wrong depth target length")
    values = []
    for j in range(0, len(target), 4):
        pixel = tuple(target[j : j + 4])
        if pixel not in (BLACK, WHITE):
            raise ValueError(f"{meta['name']}: invalid color at pixel {j // 4}")
        values.append(pixel == WHITE)
    func = meta["comparison"]
    if func in ("never", "always"):
        if any(value != (func == "always") for value in values):
            raise ValueError(f"{meta['name']}: coverage control failed")
    elif meta["source_index"] == -1:
        if any(value != (j % 4 < (1 if func == "lt" else 2)) for j, value in enumerate(values)):
            raise ValueError(f"{meta['name']}: known depths failed")
    count = len(meta["samples"])
    if any(values[j] != values[j % count] for j in range(count, PIXELS)):
        raise ValueError(f"{meta['name']}: inconsistent repeated pixels")
    return values[:count]


def check_pairs(outputs):
    for key, value in outputs.items():
        other = key[:-1] + ("le" if key[-1] == "lt" else "lt",)
        if other not in outputs:
            raise ValueError(f"missing comparison {other}")
        if key[-1] == "lt" and value and not outputs[other]:
            raise ValueError(f"less passed but less or equal failed at {key}")


def decode(folder, path, notes=False):
    suite = read_suite(path)
    data = checked(folder / path.with_suffix(".result").name, suite)
    if notes and any(load_notes(folder / path.with_suffix(".notes").name, suite["cases"]).values()):
        raise ValueError(f"{folder}: unexpected draw diagnostics")
    cases = json.loads(path.with_suffix(".json").read_text())["cases"]
    outputs = {}
    for meta, row in zip(cases, data, strict=True):
        values = winners(meta, row["target"])
        if meta["source_index"] == -1 or meta["comparison"] in ("always", "never"):
            continue
        for (word, offset, depth), value in zip(meta["samples"], values, strict=True):
            _, gap = reference(depth, offset)
            key = (
                meta["source"],
                meta["source_index"],
                meta["operation"],
                word,
                offset,
                gap,
                meta["depth_format"],
                meta["comparison"],
            )
            if key in outputs:
                raise ValueError(f"duplicate comparison {key}")
            outputs[key] = value
    check_pairs(outputs)
    return outputs


def compare(root, path):
    for ext in (".suite", ".json"):
        if digest(path.with_suffix(ext)) != digest(root / "console" / path.with_suffix(ext).name):
            raise ValueError(f"{path.stem}: altered fixture")
    reference = decode(root / "console", path)
    if not reference or reference != decode(root / "repeat", path):
        raise ValueError(f"{path.stem}: unstable or empty reference")
    for cfg in recorded(root):
        folder = root / cfg.split("_")[0] / cfg.replace("_", "-")
        host = decode(folder, path, notes=True)
        for key, gx2 in reference.items():
            yield key, cfg, gx2, host[key]


def report(rows, out):
    out.mkdir(parents=True)
    counts = defaultdict(Counter)
    with (out / "differences.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow("suite index operation word offset gap format comparison config gx2_white host_white".split())
        for key, cfg, gx2, host in rows:
            source, index, op, word, delta, gap, fmt, func = key
            count = counts[source, index, op, delta, gap, fmt, func, cfg]
            count["tested"] += 1
            if gx2 != host:
                writer.writerow([*key, cfg, int(gx2), int(host)])
                count["lost" if gx2 else "gained"] += 1
    failed = set()
    with (out / "depth.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(
            "suite index operation offset gap format comparison config tested lost_white gained_white".split()
        )
        for key, count in sorted(counts.items()):
            writer.writerow([*key, count["tested"], count["lost"], count["gained"]])
            if count["lost"] or count["gained"]:
                failed.add(key[:2])
    total = len({key[:2] for key in counts})
    if not total:
        raise ValueError("no depth tests")
    print(f"{len(failed)} of {total} operations changed depth winners")
    return int(bool(failed))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("downstream", type=Path)
    p.add_argument("cases", type=Path)
    p.add_argument("root", type=Path)
    p.add_argument("out", type=Path)
    p.add_argument("--intermediate", action="store_true", help="score the intermediate depth sweep")
    args = p.parse_args()
    with TemporaryDirectory() as tmp:
        inputs = Path(tmp) / "inputs"
        generate(args.downstream, args.cases, inputs, args.intermediate)
        return report((row for path in sorted(inputs.glob("*.suite")) for row in compare(args.root, path)), args.out)


if __name__ == "__main__":
    raise SystemExit(main())
