#!/usr/bin/env python3
"""Build and run the micro-benchmarks, print their times and compare them with an earlier run.

They need no game or console files. Every benchmark checks the result of its work, and a wrong result fails the run.
Run via `make bench-micro` (enters the Nix dev shell) or directly with `python3 tests/bench/run_microbench.py` on
hosts without Nix, where unavailable optional suites (such as `gpu` without a Vulkan device) are skipped.
Exits with 1 if a benchmark fails or got slower than --threshold allows, and with 2 for a wrong use."""

import argparse
import json
import math
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import sys

REPO = Path(__file__).resolve().parents[2]
SUITES = ("cpu", "sched", "gpu")
PASSES = 3
NO_DEVICE = 77  # the exit status of gpu_bench without a Vulkan device

# Medians measured on a retail Wii U, in ns, with their section of docs/console-behavior.md. Those times include
# coreinit's own code, which sched_bench leaves out, so they are what to aim for and no exact counterpart.
CONSOLE = {
    "sched.idle_wake": (4300, 4700, "Thread wake-up"),
    "sched.timer_100us": (2500, 2600, "Sleeps and alarms"),
    "sched.timer_1ms": (2600, 2700, "Sleeps and alarms"),
}


class Failure(Exception):
    pass


def summarize(record):
    """The statistics of one line that a benchmark program printed."""
    name, samples = record["name"], record["samples"]
    if not samples or not all(math.isfinite(sample) and sample > 0 for sample in samples):
        raise Failure(f"{name}: samples have to be positive numbers")
    ordered = sorted(samples)
    mean = statistics.fmean(samples)
    return {
        "operation": record["operation"],
        "median_ns": statistics.median(samples),
        "p95_ns": ordered[math.ceil(0.95 * len(ordered)) - 1],
        "cv_percent": 100 * statistics.pstdev(samples) / mean,
        "ops_per_s": 1e9 / statistics.median(samples),
        "samples": len(samples),
        "valid": record["valid"],
        "check": record["check"],
        "expected": record["expected"],
    }


def run_program(command, quick=False):
    """The benchmarks of one program by name, or None if it has no device to run on."""
    done = subprocess.run(
        [*map(str, command), *(["--quick"] if quick else [])],
        stdout=subprocess.PIPE,
        text=True,
        stderr=subprocess.PIPE,
        timeout=120,
    )
    if done.returncode == NO_DEVICE:
        return None
    records = [json.loads(line) for line in done.stdout.splitlines() if line.startswith("{")]
    results = {record["name"]: summarize(record) for record in records}
    # A wrong result also ends the program with an error, but then the table says which one.
    if not results or done.returncode and all(result["valid"] for result in results.values()):
        raise Failure(f"{Path(command[0]).name} ended with {done.returncode}:\n{done.stderr.strip()}")
    return results


def merge(passes):
    """One result from several passes over a benchmark: the fastest, since other programs only ever add time."""
    wrong = [result for result in passes if not result["valid"]]
    best = min(wrong or passes, key=lambda result: result["median_ns"])
    medians = [result["median_ns"] for result in passes]
    return best | {"pass_medians_ns": medians, "spread_percent": 100 * (max(medians) / min(medians) - 1)}


def programs(suite, build):
    """The make targets and commands of a suite, or the reason that it cannot run here."""
    if suite == "sched":
        return ["bench-sched"], [[build / "sched_bench"]], None
    if suite == "gpu":
        found = (
            shutil.which("pkg-config")
            and not subprocess.run(
                ["pkg-config", "--exists", "sdl3", "vulkan", "shaderc", "zlib", "libcrypto"], stderr=subprocess.DEVNULL
            ).returncode
        )
        if not found:
            return [], [], "SDL3, Vulkan, shaderc, zlib or libcrypto is missing (use make bench-micro or make shell)"
        return ["bench-gpu"], [[build / "gpu_bench"]], None
    return ["bench-cpu"], [[build / "cpu_bench"], [build / "bench_kernels", "--time"]], None


def run_suites(suites, quick):
    # The compilers of the development shell differ from those outside.
    build = REPO / "build" / ("bench-shell" if os.environ.get("RECOMP_IN_SHELL") else "bench-host")
    skipped, chosen = {}, {}
    for suite in suites:
        targets, commands, reason = programs(suite, build / "bench")
        if reason:
            skipped[suite] = reason
            continue
        chosen[suite] = commands
        made = subprocess.run(
            [
                "make",
                "--no-print-directory",
                "-C",
                REPO / "tests",
                f"BUILD={build}",
                f"-j{os.environ.get('JOBS') or os.cpu_count()}",
                *targets,
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        if made.returncode:
            raise Failure(f"cannot build the {suite} suite:\n{made.stdout[-4000:]}")
    # Nothing builds while the benchmarks run. Each pass takes seconds, so a short disturbance spares the others.
    passes = {}
    for _ in range(1 if quick else PASSES):
        for suite, commands in chosen.items():
            for command in commands if suite not in skipped else []:
                results = run_program(command, quick)
                if results is None:
                    skipped[suite] = "no Vulkan device"
                    break
                for name, result in results.items():
                    passes.setdefault(name, []).append(result)
    return {
        "version": 1,
        "suites": list(suites),
        "skipped": skipped,
        "load": os.getloadavg()[0],
        "cpus": os.cpu_count(),
        "benchmarks": {name: merge(results) for name, results in passes.items()},
    }


def duration(ns):
    for limit, unit in ((1e3, "ns"), (1e6, "us"), (1e9, "ms")):
        if ns < limit:
            return f"{ns / (limit / 1e3):.2f} {unit}"
    return f"{ns / 1e9:.2f} s"


def rate(per_second):
    for limit, unit in ((1e9, "G"), (1e6, "M"), (1e3, "k")):
        if per_second >= limit:
            return f"{per_second / limit:.1f} {unit}/s"
    return f"{per_second:.1f} /s"


def console(name, median):
    if name not in CONSOLE:
        return "host metric"
    low, high, section = CONSOLE[name]
    factor = median / ((low + high) / 2)
    return f"{low / 1e3:g} to {high / 1e3:g} us, host takes {factor:.1f}x ({section})"


def print_table(document):
    rows = [("Benchmark", "Median", "p95", "CV", "Passes", "Rate", "Result", "One operation", "Console")]
    for name, result in document["benchmarks"].items():
        rows.append(
            (
                name,
                duration(result["median_ns"]),
                duration(result["p95_ns"]),
                f"{result['cv_percent']:.1f}%",
                f"{result['spread_percent']:.1f}%",
                rate(result["ops_per_s"]),
                "ok" if result["valid"] else "WRONG",
                result["operation"],
                console(name, result["median_ns"]),
            )
        )
    widths = [max(len(row[column]) for row in rows) for column in range(len(rows[0]))]
    rows.insert(1, tuple("-" * width for width in widths))
    for row in rows:
        cells = [
            cell.rjust(width) if 0 < column < 6 else cell.ljust(width)
            for column, (cell, width) in enumerate(zip(row, widths))
        ]
        print("  ".join(cells).rstrip())
    print("Median, p95 and CV are those of the fastest pass. Passes: how far the medians of all passes are apart.")
    print("Console: medians of a retail Wii U in docs/console-behavior.md. They include coreinit's own code.")
    if document["load"] > document["cpus"] / 4:
        print(
            f"Warning: the load average was {document['load']:.1f} on {document['cpus']} CPUs. Repeat this when the machine is idle."
        )
    for suite, reason in document["skipped"].items():
        print(f"Skipped {suite}: {reason}")


def _finite_number(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def validate_document(document, label, require_valid=False):
    """Checks that a saved JSON result document has valid schema, finite positive timings, and consistent checks."""
    if not isinstance(document, dict):
        raise Failure(f"{label}: expected a JSON object")
    if document.get("version") != 1:
        raise Failure(f"{label}: unsupported or missing version")
    suites = document.get("suites")
    if not isinstance(suites, list) or not suites or not all(isinstance(s, str) and s in SUITES for s in suites):
        raise Failure(f"{label}: invalid suites list")
    if not isinstance(document.get("skipped"), dict):
        raise Failure(f"{label}: missing or invalid skipped map")
    load = document.get("load")
    if not (_finite_number(load) and load >= 0):
        raise Failure(f"{label}: invalid load average")
    cpus = document.get("cpus")
    if not (isinstance(cpus, int) and not isinstance(cpus, bool) and cpus > 0):
        raise Failure(f"{label}: invalid cpu count")
    benchmarks = document.get("benchmarks")
    if not isinstance(benchmarks, dict) or not benchmarks:
        raise Failure(f"{label}: missing or empty benchmarks")
    for name, entry in benchmarks.items():
        if not isinstance(name, str) or not isinstance(entry, dict):
            raise Failure(f"{label}: invalid benchmark entry {name!r}")
        for field in ("median_ns", "p95_ns", "ops_per_s"):
            val = entry.get(field)
            if not (_finite_number(val) and val > 0):
                raise Failure(f"{label}: {name}: {field} must be a finite positive number")
        if entry["p95_ns"] < entry["median_ns"]:
            raise Failure(f"{label}: {name}: p95_ns must be >= median_ns")
        for field in ("cv_percent", "spread_percent"):
            val = entry.get(field)
            if not (_finite_number(val) and val >= 0):
                raise Failure(f"{label}: {name}: {field} must be a finite non-negative number")
        samples = entry.get("samples")
        if not (isinstance(samples, int) and not isinstance(samples, bool) and samples > 0):
            raise Failure(f"{label}: {name}: samples must be a positive integer")
        for field in ("operation", "check", "expected"):
            if not isinstance(entry.get(field), str):
                raise Failure(f"{label}: {name}: {field} must be a string")
        valid = entry.get("valid")
        if not isinstance(valid, bool):
            raise Failure(f"{label}: {name}: valid must be a boolean")
        if valid != (entry["check"] == entry["expected"]):
            raise Failure(f"{label}: {name}: valid does not match check/expected")
        if require_valid and not valid:
            raise Failure(f"{label}: {name}: baseline contains an invalid result")
    return document


def wrong_results(document):
    return [
        f"{name}: wrong result {result['check']!r}, expected {result['expected']!r}"
        for name, result in document["benchmarks"].items()
        if not result["valid"]
    ]


def compare(document, baseline, threshold):
    """Prints the change of each median and returns what failed."""
    failures = []
    current = document["benchmarks"]
    print(f"\nChange from the baseline (slower by more than {threshold:g}% fails):")
    for name, before in baseline["benchmarks"].items():
        if name.split(".")[0] not in document["suites"]:
            continue
        now = current.get(name)
        if now is None:
            failures.append(f"{name}: in the baseline, but missing from this run")
            continue
        allowed = before["median_ns"] * (1 + threshold / 100)
        change = 100 * (now["median_ns"] / before["median_ns"] - 1)
        slower = now["median_ns"] > allowed and not math.isclose(now["median_ns"], allowed, rel_tol=1e-12, abs_tol=0.0)
        print(
            f"  {name:32} {duration(before['median_ns']):>10} -> {duration(now['median_ns']):>10}  {change:+7.1f}%"
            f"{'  SLOWER' if slower else ''}"
        )
        if slower:
            failures.append(f"{name}: {change:.1f}% slower")
        if now["check"] != before["check"]:
            failures.append(f"{name}: result {now['check']!r}, but {before['check']!r} in the baseline")
    for name in current.keys() - baseline["benchmarks"].keys():
        print(f"  {name:32} not in the baseline")
    return failures


def suite_list(text):
    suites = text.split(",")
    if unknown := [suite for suite in suites if suite not in SUITES]:
        raise argparse.ArgumentTypeError(f"unknown suite {unknown[0]!r}, choose from {','.join(SUITES)}")
    return [suite for suite in SUITES if suite in suites]


def percentage(text):
    value = float(text)
    if not (math.isfinite(value) and value >= 0):
        raise argparse.ArgumentTypeError("has to be 0 or more")
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument(
        "--suite", type=suite_list, default=list(SUITES), metavar="cpu,sched,gpu", help="what to run (default: all)"
    )
    parser.add_argument("--quick", action="store_true", help="take a few samples only, to see that everything works")
    parser.add_argument("--json", type=Path, metavar="OUT", help="save the results, also as a baseline for --compare")
    parser.add_argument(
        "--input", type=Path, metavar="RESULTS.json", help="show or compare saved results without running anything"
    )
    parser.add_argument(
        "--compare",
        type=Path,
        metavar="BASELINE.json",
        help="compare with the results of an earlier run on this machine",
    )
    parser.add_argument(
        "--threshold", type=percentage, default=15, metavar="PCT", help="how much slower a median may get (default: 15)"
    )
    args = parser.parse_args()
    try:
        baseline = (
            validate_document(json.loads(args.compare.read_text()), str(args.compare), require_valid=True)
            if args.compare
            else None
        )
        document = (
            validate_document(json.loads(args.input.read_text()), str(args.input))
            if args.input
            else run_suites(args.suite, args.quick)
        )
    except (Failure, OSError, ValueError, subprocess.TimeoutExpired) as error:
        print(f"run_microbench: {error}", file=sys.stderr)
        return 1
    print_table(document)
    if args.json:
        args.json.write_text(json.dumps(document, indent=1) + "\n")
    failures = wrong_results(document)
    if baseline is not None:
        failures += compare(document, baseline, args.threshold)
    for failure in failures:
        print(f"FAILED {failure}", file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
