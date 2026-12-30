#!/usr/bin/env python3
"""Compare a Vulkan replay to a frozen renderer and console, down to individual samples."""

import argparse
from collections import Counter
import csv
import json
import math
from pathlib import Path
from statistics import median

from compare import read_notes
from latte import read_suite
from matrix import CONFIGS, recorded, results, samples
from stability import digest, observable


def load_notes(path, cases):
    lines = path.read_text().splitlines()
    notes = read_notes(path)
    if sum(map(len, notes.values())) != len(lines) or any(i < 0 or i >= len(cases) for i in notes):
        raise ValueError(f"{path}: invalid case notes")
    return notes


def compare_case(suite, case, meta, console, before, after):
    if after["status"]:
        return "unavailable" if before["status"] == after["status"] else "status changed", 0, 0, 0
    expected = observable(case, meta, console)
    old = observable(case, meta, before)
    new = observable(case, meta, after)
    if old == new:
        return "exact" if new == expected else "different", 0, 0, 0

    fixed = lost = changed = 0
    outputs = [console, before if old is not None else None, after]
    for _, (target, previous, current) in samples(suite, case, meta, outputs):
        if previous == current:
            continue
        if current == target:
            fixed += 1
        elif previous == target:
            lost += 1
        else:
            changed += 1
    if new == expected:
        state = "fixed"
    elif lost:
        state = "regressed"
    elif changed or not fixed:
        state = "review"
    else:
        state = "improved"
    return state, fixed, lost, changed


def compare_suite(base, candidate, path, excluded, configs, policy=None):
    name = path.stem
    suite = read_suite(path)
    meta = json.loads(path.with_suffix(".json").read_text())
    if meta["suite"] != name or meta["crc"] != suite["crc"] or digest(path) != digest(candidate / "inputs" / path.name):
        raise ValueError(f"{name}: suite mismatch")
    console = results(path.with_suffix(".result"), suite)
    if not console or any(not row or row["status"] for row in console):
        raise ValueError(f"{name}: incomplete hardware reference")
    for cfg in configs:
        folder = Path(cfg.split("_")[0]) / cfg.replace("_", "-")
        old, new = [root / folder / (name + ".result") for root in (base, candidate)]
        for file in (old, new, old.with_suffix(".notes"), new.with_suffix(".notes")):
            if not file.is_file():
                raise ValueError(f"{file}: missing replay artifact")
        before = results(old, suite)
        after = before if digest(old) == digest(new) else results(new, suite)
        old_notes, new_notes = [load_notes(p.with_suffix(".notes"), suite["cases"]) for p in (old, new)]
        rows = zip(suite["cases"], meta["cases"], console, before, after, strict=True)
        for i, (case, info, gx2, first, second) in enumerate(rows):
            if case["name"] != info["name"]:
                raise ValueError(f"{name}: wrong manifest at case {i}")
            if (name, i) in excluded:
                continue
            state, fixed, lost, changed = compare_case(suite, case, info, gx2, first, second)
            added = Counter(new_notes[i]) - Counter(old_notes[i])
            row = [
                cfg,
                name,
                i,
                info.get("category", info.get("kind")),
                case["name"],
                state,
                fixed,
                lost,
                changed,
                sum(added.values()),
            ]
            if policy is not None:
                for result, notes in ((first, old_notes[i]), (second, new_notes[i])):
                    row.append(policy.score(name, i, suite, case, info, gx2, result, notes))
            yield row


def compare_profiles(before, after):
    def groups(folder):
        totals = {}
        with (folder / "builds.csv").open(newline="") as f:
            for row in csv.DictReader(f):
                key = row["config"], row["suite"], row["cache"]
                runs = totals.setdefault(key, {})
                number = int(row["round"])
                if number in runs:
                    raise ValueError(f"{folder}: duplicate round {key} {number}")
                values = [float(row[field]) for field in ("pipeline_us", "shaderc_us")]
                if not all(math.isfinite(v) and v >= 0 for v in values):
                    raise ValueError(f"{folder}: invalid build time")
                runs[number] = values
        if not totals:
            raise ValueError(f"{folder}: no timings")
        return totals

    original, fresh = groups(before), groups(after)
    suites = {key[1] for key in fresh}
    expected = {key for key in original if key[1] in suites}
    if expected != fresh.keys():
        raise ValueError(f"inconsistent profile groups: {sorted(expected ^ fresh.keys())}")
    for key, runs in sorted(fresh.items()):
        reference = original[key]
        if len(runs) < 2 or runs.keys() != reference.keys():
            raise ValueError(f"{key}: need matching repeated rounds")
        for i, metric in enumerate(("pipeline_us", "shaderc_us")):
            old, new = [[v[i] for v in sample.values()] for sample in (reference, runs)]
            yield [*key, metric, len(runs), median(old), median(new), max(old) - min(old), max(new) - min(new)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--config", action="append", choices=CONFIGS)
    parser.add_argument("--exclude", action="append", default=[], metavar="SUITE:INDEX")
    parser.add_argument("--profiles", nargs=2, type=Path, metavar=("BEFORE", "AFTER"))
    args = parser.parse_args()
    paths = sorted(p for p in (args.base / "console").glob("*.suite") if not p.stem.endswith("_hang"))
    configs = list(dict.fromkeys(args.config or recorded(args.candidate)))
    if not paths:
        parser.error("no runnable suites")
    excluded = set()
    for spec in args.exclude:
        name, _, number = spec.rpartition(":")
        path = args.base / "console" / (name + ".suite")
        if path not in paths or not number.isdecimal() or int(number) >= len(read_suite(path)["cases"]):
            parser.error(f"unknown exclusion {spec}")
        excluded.add((name, int(number)))
    rows = [row for p in paths for row in compare_suite(args.base, args.candidate, p, excluded, configs)]
    if not rows:
        parser.error("nothing scored")
    with (args.candidate / "regression.csv").open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(
            "config suite index category name state fixed_samples lost_samples changed_misses new_notes".split()
        )
        writer.writerows(rows)
    if args.profiles:
        timings = list(compare_profiles(*args.profiles))
        with (args.candidate / "cost-delta.csv").open("w", newline="") as f:
            writer = csv.writer(f)
            writer.writerow("config suite cache metric rounds before after before_range after_range".split())
            writer.writerows(timings)
    print("Excluded", sorted(excluded))
    for cfg in configs:
        group = [r for r in rows if r[0] == cfg]
        print(cfg, dict(Counter(r[5] for r in group)), "new notes", sum(r[-1] for r in group))
    if any(row[5] in ("status changed", "regressed", "review") or any(row[7:]) for row in rows):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
