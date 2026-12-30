#!/usr/bin/env python3
"""Check timed conformance replays against a frozen baseline and summarize per-case cost."""

import argparse
import csv
import json
from pathlib import Path
from statistics import median

from compare import read_notes
from latte import read_suite
from matrix import recorded, results
from stability import digest

SUITES = ("alu", "tex_format", "tex_filter", "tex_address", "tex_inst")
METRICS = ("record", "wall", "gpu", "submit", "wait")


def read_times(path, count):
    rows = []
    for line in path.read_text().splitlines():
        if not line.startswith("GX2TIME "):
            continue
        idx, step, draws, record, wall, gpu, batches, submits, submit, wait = map(int, line.split()[1:])
        if (idx, step) != divmod(len(rows), 10) or draws != (8 if step else 1):
            raise ValueError(f"{path}: unexpected sample order or draw count")
        if batches != 1 or submits != 1 or gpu <= 0 or wall < record:
            raise ValueError(f"{path}: invalid timing at case {idx}, pass {step}")
        rows.append([t / (1000 * draws) for t in (record, wall, gpu, submit, wait)])
    if len(rows) != 10 * count:
        raise ValueError(f"{path}: incomplete timing set")
    return rows


def summarize(base, folder, name, cfg, suite):
    driver, emitter = cfg.split("_")
    rel = Path(driver) / f"{driver}-{emitter}" / name
    ref = base / rel
    statuses = results(ref.with_suffix(".result"), suite)
    notes = read_notes(ref.with_suffix(".notes"))
    hashes = {ext: digest(ref.with_suffix(ext)) for ext in (".result", ".notes")}
    runs = []
    for number in (1, 2, 3):
        stem = folder / f"measure-{number}" / rel
        for ext, expected in hashes.items():
            if digest(stem.with_suffix(ext)) != expected:
                raise ValueError(f"{stem}{ext}: differs from baseline")
        runs.append(read_times(stem.with_suffix(".log"), len(statuses)))
    for i, case in enumerate(suite["cases"]):
        if not statuses[i] or statuses[i]["status"] or notes.get(i):
            continue
        start = i * 10
        # The first batch after initial use is an extra warm-up.
        warm = [run[start + 2 : start + 10] for run in runs]
        samples = [row for run in warm for row in run]
        gpu = [median(row[2] for row in run) for run in warm]
        yield [
            name,
            i,
            case["name"],
            cfg,
            median(run[start][1] for run in runs),
            *(median(col) for col in zip(*samples)),
            *gpu,
            100 * (max(gpu) - min(gpu)) / median(gpu),
        ]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("folder", type=Path)
    args = parser.parse_args()
    rows, summary = [], []
    for name in SUITES:
        suite = read_suite(args.base / "console" / (name + ".suite"))
        for cfg in recorded(args.folder / "measure-1"):
            subset = list(summarize(args.base, args.folder, name, cfg, suite))
            if not subset:
                raise ValueError(f"{name}/{cfg}: no successful, unannotated cases")
            rows.extend(subset)
            summary.append(
                dict(
                    suite=name,
                    config=cfg,
                    cases=len(subset),
                    excluded=len(suite["cases"]) - len(subset),
                    gpu_us=median(r[7] for r in subset),
                    record_us=median(r[5] for r in subset),
                    median_run_spread_pct=median(r[-1] for r in subset),
                )
            )
    with (args.folder / "timings.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(
            [
                "suite",
                "index",
                "case",
                "config",
                "first_wall_us",
                *(k + "_us" for k in METRICS),
                "gpu_1_us",
                "gpu_2_us",
                "gpu_3_us",
                "run_spread_pct",
            ]
        )
        writer.writerows(rows)
    (args.folder / "timings.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(len(rows), "case/configuration pairs")


if __name__ == "__main__":
    main()
