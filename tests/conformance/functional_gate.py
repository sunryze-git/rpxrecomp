#!/usr/bin/env python3
"""Replay or inspect a renderer candidate and compare it to a frozen GX2 baseline."""

import argparse
from collections import Counter
import json
from pathlib import Path
import shutil
import subprocess
import sys

from functional import HARDWARE_DRIVERS, PASS, Policy
from functional_report import VERDICTS, hardware, worst_cases, write_report
from latte import read_suite
from matrix import CONFIGS, DRIVERS, configurations, recorded
from regression import compare_suite

FIELDS = (
    "config suite index category name state fixed_samples lost_samples changed_misses new_notes before after".split()
)
HARDWARE_CONFIGS = [cfg for cfg in configurations() if cfg.partition("_")[0] in HARDWARE_DRIVERS]


def needs_review(row):
    if row["new_notes"] or row["state"] == "status changed":
        return True
    return row["after"] not in PASS and (
        row["before"] in PASS
        or row["state"] in ("regressed", "review")
        or bool(row["lost_samples"] or row["changed_misses"])
    )


def gate(rows):
    devices = [row for row in rows if hardware(row)]
    diagnostics = [row for row in rows if not hardware(row)]
    for title, group in (("Hardware", devices), ("Software diagnostics", diagnostics)):
        if group:
            counts = Counter(row["after"] for row in worst_cases(group))
            print(title, ", ".join(f"{v} {counts[v]}" for v in VERDICTS))
    return sum(needs_review(row) for row in devices or diagnostics)


def replay(binary, paths, candidate, drivers):
    inputs = candidate / "inputs"
    inputs.mkdir(parents=True)
    for path in paths:
        for suffix in (".suite", ".json", ".result"):
            shutil.copyfile(path.with_suffix(suffix), inputs / path.with_suffix(suffix).name)
    for spec in drivers:
        driver = spec.split("=", 1)[0]
        subprocess.run(
            [
                sys.executable,
                Path(__file__).with_name("run_host.py"),
                binary,
                inputs,
                candidate / driver,
                "--driver",
                spec,
                "--console",
                inputs,
            ],
            check=True,
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--evidence", required=True, type=Path)
    parser.add_argument("--binary", type=Path, help="run the suites into a fresh candidate directory")
    parser.add_argument("--driver", action="append", metavar="NAME=ICD", help="required with --binary")
    parser.add_argument(
        "--config",
        action="append",
        choices=CONFIGS,
        help="existing replay only, defaults to every hardware configuration in it",
    )
    parser.add_argument("--suite", action="append", help="limit replay and comparison to this suite")
    parser.add_argument("--exclude", action="append", default=[], metavar="SUITE:INDEX")
    args = parser.parse_args()
    paths = sorted(p for p in (args.base / "console").glob("*.suite") if not p.stem.endswith("_hang"))
    selected = [p for p in paths if not args.suite or p.stem in args.suite]
    if not selected or set(args.suite or []) - {p.stem for p in paths}:
        parser.error("no runnable suites or unknown suite")
    excluded = set()
    for spec in args.exclude:
        name, _, number = spec.rpartition(":")
        path = args.base / "console" / (name + ".suite")
        if path not in selected or not number.isdecimal() or int(number) >= len(read_suite(path)["cases"]):
            parser.error(f"unknown exclusion {spec}")
        excluded.add((name, int(number)))
    policy = Policy(args.evidence)
    if args.binary:
        drivers = [spec.split("=", 1)[0] for spec in args.driver or []]
        if (
            not drivers
            or args.config
            or len(set(drivers)) != len(drivers)
            or not set(drivers) <= set(DRIVERS)
            or args.candidate.exists()
        ):
            parser.error("replay requires unique --driver names, no --config and a fresh candidate directory")
        replay(args.binary.resolve(), selected, args.candidate, args.driver)
        configs = [cfg for cfg in configurations() if cfg.split("_")[0] in drivers]
    else:
        if args.driver:
            parser.error("--driver requires --binary")
        hardware = [cfg for cfg in recorded(args.candidate) if cfg.partition("_")[0] in HARDWARE_DRIVERS]
        configs = list(dict.fromkeys(args.config or hardware))
    rows = []
    for path in selected:
        for values in compare_suite(args.base, args.candidate, path, excluded, configs, policy):
            rows.append(dict(zip(FIELDS, values, strict=True)))
        print(f"Through {path.stem}: {len(rows)} case/configuration pairs checked", flush=True)
    if not rows:
        parser.error("nothing scored")
    scope = dict(configs=configs, suites=[p.stem for p in selected], excluded=sorted(excluded))
    (args.candidate / "scope.json").write_text(json.dumps(scope, indent=2) + "\n")
    complete = selected == paths and set(HARDWARE_CONFIGS) <= set(configs) and not excluded
    write_report(args.candidate, rows, complete, excluded)
    flagged = gate(rows)
    print(f"{flagged} pairs require review. Report: {args.candidate / 'progress.html'}")
    return int(bool(flagged))


if __name__ == "__main__":
    sys.exit(main())
