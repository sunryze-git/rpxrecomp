#!/usr/bin/env python3
"""Validate paired host profiles and keep GPU batches separate from synchronized replays."""

import argparse
import csv
import json
from pathlib import Path
from statistics import median

from compare import read_notes
from latte import read_suite
from matrix import DRIVERS, configurations, recorded, results
from stability import digest
from timings import SUITES, read_times


def references(base):
    names = sorted(
        p.stem
        for p in (base / "console").glob("*.suite")
        if not p.stem.startswith("holdout_") and not p.stem.endswith("_hang")
    )
    if not names:
        raise ValueError("no runnable suites")
    hashes = {}
    for cfg in recorded(base):
        folder = base / cfg.split("_")[0] / cfg.replace("_", "-")
        hashes[folder.name] = {name: [digest(folder / (name + ext)) for ext in (".result", ".notes")] for name in names}
    return hashes


def timings(log, name, suite, ref):
    builds = {"pipeline": [], "shaderc": []}
    replay = []
    for line in log.read_text().splitlines():
        if line.startswith("GX2BUILD "):
            _, kind, ns = line.split()
            builds[kind].append(int(ns) / 1000)
        elif line.startswith("GX2REPLAY "):
            idx, segments, ns = map(int, line.split()[1:])
            if idx != len(replay) or ns < 0 or segments != len(ref[idx]["segments"]):
                raise ValueError(f"{log}: inconsistent replay at {idx}")
            replay.append(ns / 1000)
    # Stream-only draws can dispatch compute without creating a graphics pipeline.
    if suite.get("version") == 3:
        if len(replay) != len(ref):
            raise ValueError(f"{log}: incomplete vertex replay")
    elif not builds["pipeline"]:
        raise ValueError(f"{log}: no pipeline creation times")
    draws = read_times(log, len(ref)) if name in SUITES else []
    return builds, replay, draws


def measure(args, name, cfg, expected, suite):
    driver = cfg.split("-")[0]
    frozen = args.base / driver / cfg / name
    ref = results(frozen.with_suffix(".result"), suite)
    notes = read_notes(frozen.with_suffix(".notes"))
    builds, cases = [], []
    for state in ("fresh", "reused"):
        samples = [[] for _ in ref]
        for number in range(1, args.rounds + 1):
            stem = args.folder / driver / f"round-{number}" / state / cfg / name
            if [digest(stem.with_suffix(ext)) for ext in (".result", ".notes")] != expected:
                raise ValueError(f"{stem}: changed output or notes")
            times, replay, draws = timings(stem.with_suffix(".log"), name, suite, ref)
            builds.append(
                [
                    cfg,
                    name,
                    state,
                    number,
                    len(times["pipeline"]),
                    sum(times["pipeline"]),
                    len(times["shaderc"]),
                    sum(times["shaderc"]),
                ]
            )
            for i, row in enumerate(ref):
                if row["status"] or notes.get(i):
                    continue
                if replay:
                    samples[i].append(replay[i])
                elif draws:
                    samples[i].append(median(r[2] for r in draws[10 * i + 2 : 10 * i + 10]))
        for i, values in enumerate(samples):
            if values:
                middle = median(values)
                if middle <= 0:
                    raise ValueError(f"{cfg}/{name}/{i}: invalid median")
                spread = 100 * (max(values) - min(values)) / middle if len(values) > 1 else None
                cases.append(
                    [
                        cfg,
                        name,
                        i,
                        suite["cases"][i]["name"],
                        state,
                        "replay_wall" if replay else "warm_gpu_draw",
                        middle,
                        spread,
                        *values,
                    ]
                )
    return builds, cases


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--prepare", action="store_true")
    parser.add_argument("--rounds", type=int, default=3)
    parser.add_argument("--driver", choices=DRIVERS, action="append")
    parser.add_argument("--suite", action="append")
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("need at least one round")
    hashes = references(args.base)
    if args.prepare:
        args.folder.mkdir(parents=True, exist_ok=True)
        (args.folder / "references.json").write_text(json.dumps(hashes, indent=1))
        return
    measured = configurations(path.name for path in args.folder.glob("*/round-*/*/*"))
    builds, cases = [], []
    for name in args.suite or sorted(next(iter(hashes.values()))):
        suite = read_suite(args.base / "console" / (name + ".suite"))
        for cfg, refs in hashes.items():
            if cfg.replace("-", "_") not in measured or args.driver and cfg.split("-")[0] not in args.driver:
                continue
            b, c = measure(args, name, cfg, refs[name], suite)
            builds.extend(b)
            cases.extend(c)
    with (args.folder / "builds.csv").open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(
            ["config", "suite", "cache", "round", "pipeline_calls", "pipeline_us", "shaderc_calls", "shaderc_us"]
        )
        writer.writerows(builds)
    with (args.folder / "cases.csv").open("w", newline="") as f:
        writer = csv.writer(f)
        writer.writerow(
            [
                "config",
                "suite",
                "index",
                "case",
                "cache",
                "metric",
                "median_us",
                "spread_pct",
                *(f"round_{r}_us" for r in range(1, args.rounds + 1)),
            ]
        )
        writer.writerows(cases)
    print(f"{len(builds)} verified runs, {len(cases)} case measurements")


if __name__ == "__main__":
    main()
