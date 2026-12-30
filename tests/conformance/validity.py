#!/usr/bin/env python3
"""Check baseline and holdout lineage, flag low-information outputs and compare stimuli."""

import argparse
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path

from latte import read_suite, SENTINEL
from matrix import results
from stability import observable


def category(meta):
    return meta.get("category", meta.get("kind"))


def flags(result):
    words = result.get("words", result.get("target"))
    if words:
        if all(w == SENTINEL for w in words):
            return "untouched or all sentinel"
        if all(words[i : i + 4] == words[:4] for i in range(4, len(words), 4)):
            return "uniform target"
    elif result.get("readback"):
        data = result["readback"]
        if len(set(data)) == 1:
            return "uniform readback"
    return ""


def load(root, name):
    path = root / "console" / name
    suite = read_suite(path.with_suffix(".suite"))
    manifest = json.loads(path.with_suffix(".json").read_text())
    if manifest["suite"] != name or manifest["crc"] != suite["crc"]:
        raise ValueError(f"{name}: manifest mismatch")
    captured = results(path.with_suffix(".result"), suite)
    rows = []
    for c, m, r in zip(suite["cases"], manifest["cases"], captured, strict=True):
        if not r or r["status"] or c["name"] != m["name"]:
            raise ValueError(f"{name}: invalid capture for {c['name']}")
        rows.append((c, m, r))
    return suite, rows


def stimulus(suite, case):
    if "bindings" in case:
        return [suite["textures"][b.texture].data for b in case["bindings"]]
    if "slots" in case:
        return [suite["blobs"][s.blob] for s in case["slots"] if s.blob < len(suite["blobs"])]
    return [suite["blobs"][i].words for i in case["blobs"]]


def audit(base, holdout):
    coverage = defaultdict(Counter)
    rows = []
    names = {p.stem for p in (base / "console").glob("*.suite") if not p.stem.endswith("_hang")}
    if not names or names != {p.stem for p in (holdout / "console").glob("*.suite")}:
        raise ValueError("different suite sets")
    for name in sorted(names):
        original, refs = load(base, name)
        suite, trials = load(holdout, name)
        for i, (case, meta, result) in enumerate(refs):
            coverage[name, category(meta)]["original"] += 1
            rows.append([name, category(meta), i, case["name"], flags(result), "", ""])
        for i, (case, meta, result) in enumerate(trials):
            source = meta["source_index"]
            if not 0 <= source < len(refs):
                raise ValueError("bad source index")
            old, info, ref = refs[source]
            if case["name"] != old["name"] or category(info) != category(meta):
                raise ValueError(f"{name}: bad link for {i}")
            if stimulus(original, old) == stimulus(suite, case):
                raise ValueError(f"{name}: unchanged input for {i}")
            changed = observable(case, meta, result) != observable(old, info, ref)
            stats = coverage[name, category(meta)]
            stats["holdout"] += 1
            stats["responsive"] += changed
            rows.append([name, category(meta), source, case["name"], flags(result), i, int(changed)])
    with (holdout / "validity.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["suite", "category", "source_index", "name", "flag", "holdout_index", "output_changed"])
        writer.writerows(rows)
    with (holdout / "categories.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["suite", "category", "original", "holdout", "responsive"])
        for (name, group), counts in sorted(coverage.items()):
            writer.writerow([name, group, counts["original"], counts["holdout"], counts["responsive"]])
            if not counts["holdout"]:
                raise ValueError(f"{name}: missing {group}")
            if not counts["responsive"]:
                print(name, group, "no changed output")
    print(len(coverage), "suite/category pairs", sum(coverage.values(), Counter()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("holdout", type=Path)
    args = parser.parse_args()
    audit(args.base, args.holdout)
