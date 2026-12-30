#!/usr/bin/env python3
"""Compares host conformance results with console results bit for bit and writes a Markdown report.

Usage: compare.py SUITE_DIR CONSOLE_DIR HOST_DIR REPORT [--suite NAME ...]

SUITE_DIR holds <suite>.suite and <suite>.json from gen_alu.py, CONSOLE_DIR the console's
<suite>.result files, and HOST_DIR one subdirectory per host configuration with <suite>.result and
<suite>.notes from run_host.py. Exits 0 when the report was written, whatever the mismatches.
"""

import argparse
import json
import os
import struct
import sys
from collections import Counter, defaultdict
from itertools import combinations

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from latte import SENTINEL, read_results, read_suite

EXAMPLES = 4
# int_result also marks raw-bit cases stored in RGBA32UI; only these kinds produce integer values.
INT_KINDS = {"binary", "unary", "modifier", "mova"}
CONSOLE_TIMEOUT = 2


def is_nan(x):
    return (x & 0x7F800000) == 0x7F800000 and bool(x & 0x7FFFFF)


def is_inf(x):
    return (x & 0x7FFFFFFF) == 0x7F800000


def is_zero(x):
    return not x & 0x7FFFFFFF


def is_subnormal(x):
    return not x & 0x7F800000 and bool(x & 0x7FFFFF)


def ordered(x):
    # Maps float bits onto a line where neighbouring floats differ by one.
    return x if not x & 0x80000000 else -(x & 0x7FFFFFFF)


def classify(expected, got, int_domain):
    if int_domain:
        return "int value", None
    if is_nan(expected) and is_nan(got):
        return ("NaN sign only" if (expected ^ got) == 0x80000000 else "NaN payload"), None
    if is_nan(expected) or is_nan(got):
        return "NaN vs number", None
    if is_zero(expected) and is_zero(got):
        return "signed zero", None
    if (is_subnormal(expected) or is_subnormal(got)) and (
        is_zero(expected) or is_zero(got) or is_subnormal(expected) != is_subnormal(got)
    ):
        return "subnormal flush", None
    if is_inf(expected) or is_inf(got):
        return "Inf vs finite", None
    ulp = abs(ordered(expected) - ordered(got))
    if ulp <= 1:
        return "1 ULP", ulp
    if ulp <= 4:
        return "2-4 ULP", ulp
    if ulp <= 1 << 16:
        return "5-65536 ULP", ulp
    return "other", ulp


def fmt_float(x):
    v = struct.unpack("<f", struct.pack("<I", x))[0]
    return f"{x:08x} ({v:.9g})"


def inputs_at(suite, case, pixel):
    out = []
    for t, blob in enumerate(case["blobs"]):
        words = suite["blobs"][blob].words[4 * pixel : 4 * pixel + 4]
        names = "abcd" if t == 0 else "efgh"
        out.append(" ".join(f"{n}={w:08x}" for n, w in zip(names, words)))
    return "; ".join(out)


def compare_case(suite, case, meta, expected, got):
    """Returns (mismatch count, category counter, max ulp, examples)."""
    int_domain = meta["int_result"] and meta["kind"] in INT_KINDS
    e, g = expected["words"], got["words"]
    width = expected["width"]
    cats, examples, max_ulp, count = Counter(), [], 0, 0
    for p in range(len(e) // 4):
        pe, pg = e[4 * p : 4 * p + 4], g[4 * p : 4 * p + 4]
        if pe == pg:
            continue
        killed_e, killed_g = all(x == SENTINEL for x in pe), all(x == SENTINEL for x in pg)
        for lane in range(4):
            if pe[lane] == pg[lane]:
                continue
            count += 1
            if killed_e != killed_g:
                cat, ulp = "kill or coverage", None
            else:
                cat, ulp = classify(pe[lane], pg[lane], int_domain)
            cats[cat] += 1
            if ulp is not None:
                max_ulp = max(max_ulp, ulp)
            if len(examples) < EXAMPLES:
                examples.append((p % width, p // width, lane, inputs_at(suite, case, p), pe[lane], pg[lane], cat))
    return count, cats, max_ulp, examples


def diff_count(a, b):
    return sum(1 for x, y in zip(a["words"], b["words"]) if x != y)


def read_notes(path):
    notes = defaultdict(list)
    if os.path.exists(path):
        with open(path) as stream:
            for line in stream:
                parts = line.rstrip("\n").split("\t", 2)
                if len(parts) == 3:
                    notes[int(parts[0])].append(parts[2])
    return notes


def summarize(cats):
    return ", ".join(f"{k} {v}" for k, v in cats.most_common())


def load_results(name, suite_dir, console_dir, host_dir, configs):
    suite = read_suite(os.path.join(suite_dir, name + ".suite"))
    manifest = json.load(open(os.path.join(suite_dir, name + ".json")))
    console = read_results(os.path.join(console_dir, name + ".result"))
    if console["crc"] != suite["crc"]:
        raise SystemExit(f"{name}: console results are for suite crc {console['crc']:08x}, not {suite['crc']:08x}")
    hosts, notes = {}, {}
    for cfg in configs:
        path = os.path.join(host_dir, cfg, name + ".result")
        if not os.path.exists(path):
            continue
        hosts[cfg] = read_results(path)
        if hosts[cfg]["crc"] != suite["crc"]:
            raise SystemExit(f"{name}/{cfg}: host results are for another suite version")
        notes[cfg] = read_notes(os.path.join(host_dir, cfg, name + ".notes"))
    if not hosts:
        raise SystemExit(f"{name}: no host results in {host_dir}")
    return suite, manifest, console, hosts, notes


def report_suite(name, suite_dir, console_dir, host_dir, configs, out):
    suite, manifest, console, hosts, notes = load_results(name, suite_dir, console_dir, host_dir, configs)
    cfgs = list(hosts)
    out.append(f"## Suite `{name}` (version {manifest['version']}, crc {suite['crc']:08x})\n")
    out.append(
        f"{len(manifest['cases'])} cases, 4 lanes per pixel. Host configurations: "
        + ", ".join(f"`{c}`" for c in cfgs)
        + ".\n"
    )

    rows, details, exact, driver_rows, emitter_rows = [], [], [], [], []
    for i, meta in enumerate(manifest["cases"]):
        case = suite["cases"][i]
        exp = console["cases"][i]
        cells, per_cfg = [], {}
        if exp["status"] == CONSOLE_TIMEOUT:
            rows.append(f"| {meta['name']} | console GPU timeout |" + " - |" * len(cfgs) + " |")
            continue
        for cfg in cfgs:
            got = hosts[cfg]["cases"][i]
            res = compare_case(suite, case, meta, exp, got)
            per_cfg[cfg] = res
            cell = str(res[0]) if res[0] else "0"
            if notes[cfg].get(i):
                cell += " (notes)"
            cells.append(cell)
        if all(r[0] == 0 for r in per_cfg.values()):
            exact.append(meta["name"])
        cats = Counter()
        for r in per_cfg.values():
            cats.update(r[1])
        rows.append(f"| {meta['name']} | " + " | ".join(cells) + f" | {summarize(cats) or '-'} |")
        # Pairs of configurations that differ from each other, which no console result explains.
        for emitter in ("direct", "shaderc"):
            for x, y in combinations([c for c in cfgs if c.endswith("-" + emitter)], 2):
                d = diff_count(hosts[x]["cases"][i], hosts[y]["cases"][i])
                if d:
                    driver_rows.append(f"| {meta['name']} | {x} vs {y} | {d} | {per_cfg[x][0]} | {per_cfg[y][0]} |")
        for driver in sorted({c.rsplit("-", 1)[0] for c in cfgs}):
            pair = [f"{driver}-direct", f"{driver}-shaderc"]
            if all(p in hosts for p in pair):
                d = diff_count(hosts[pair[0]]["cases"][i], hosts[pair[1]]["cases"][i])
                if d:
                    emitter_rows.append(f"| {meta['name']} | {driver} | {d} |")
        if any(r[0] for r in per_cfg.values()):
            lines = [
                f"### {meta['name']}\n",
                f"Lanes: "
                + ", ".join(f"{'xyzw'[k]} = {l}" for k, l in enumerate(meta["lanes"]))
                + f". Inputs: {', '.join(meta['inputs'])}.\n",
            ]
            seen = {}
            for cfg in cfgs:
                count, cats_cfg, max_ulp, examples = per_cfg[cfg]
                key = tuple(hosts[cfg]["cases"][i]["words"])
                if key in seen:
                    lines.append(f"- `{cfg}`: same output as `{seen[key]}`.")
                    continue
                seen[key] = cfg
                if not count:
                    lines.append(f"- `{cfg}`: bit exact.")
                    continue
                ulp = f", max {max_ulp} ULP" if max_ulp else ""
                lines.append(f"- `{cfg}`: {count} mismatching tuples: {summarize(cats_cfg)}{ulp}.")
                for n in sorted(set(notes[cfg].get(i, []))):
                    lines.append(f"  - host note: {n}")
                for x, y, lane, inp, e, g, cat in examples:
                    lines.append(
                        f"  - ({x},{y}).{'xyzw'[lane]} {inp}: console {fmt_float(e)}, host {fmt_float(g)} [{cat}]"
                    )
            details.append("\n".join(lines) + "\n")

    out.append("### Mismatching tuples per host configuration\n")
    out.append("| Case | " + " | ".join(f"`{c}`" for c in cfgs) + " | Categories (all configurations) |")
    out.append("|---|" + "---|" * len(cfgs) + "---|")
    out += rows
    out.append("")
    out.append(f"### Bit exact on every host configuration ({len(exact)} cases)\n")
    out.append(", ".join(exact) if exact else "None.")
    out.append("")
    out.append("### Host results that differ between drivers\n")
    if driver_rows:
        out.append("Output depends on the Vulkan driver. The last two columns count mismatches against the console.\n")
        out.append("| Case | Configurations | Differing tuples | Console mismatches, first | second |")
        out.append("|---|---|---|---|---|")
        out += driver_rows
    else:
        out.append("None.")
    out.append("")
    out.append("### Host results that differ between emitters\n")
    if emitter_rows:
        out.append("| Case | Driver | Differing tuples |")
        out.append("|---|---|---|")
        out += emitter_rows
    else:
        out.append("None.")
    out.append("")
    out.append("### Details\n")
    out += details


def parse_args(doc, suite_help):
    """The command line of a report script, with the host configurations to compare in args.config."""
    p = argparse.ArgumentParser(description=doc, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("suite_dir")
    p.add_argument("console_dir")
    p.add_argument("host_dir")
    p.add_argument("report")
    p.add_argument("--suite", action="append", help=suite_help)
    p.add_argument("--config", action="append", help="host configurations (default: every directory in HOST_DIR)")
    args = p.parse_args()
    args.config = sorted(
        args.config or (d for d in os.listdir(args.host_dir) if os.path.isdir(os.path.join(args.host_dir, d)))
    )
    return args


def main():
    args = parse_args(__doc__, "suite names (default: every ALU suite with console results; compare_tex.py does tex_*)")
    names = args.suite or sorted(
        f[:-7] for f in os.listdir(args.console_dir) if f.endswith(".result") and not f.startswith("tex_")
    )
    out = [
        "# GX2 ALU conformance report\n",
        "Console results compared bit for bit with the host translator and Vulkan raster path. A tuple is "
        "one output lane of one pixel. Categories: NaN payload and NaN sign only mean both sides are NaN "
        "with different bits; kill or coverage means one side left the pixel unwritten (0xCDCDCDCD); "
        "`(notes)` marks cases where the host reported unsupported or approximated features.\n",
    ]
    for name in names:
        report_suite(name, args.suite_dir, args.console_dir, args.host_dir, args.config, out)
    with open(args.report, "w") as f:
        f.write("\n".join(out) + "\n")
    print(f"report written to {args.report}")


if __name__ == "__main__":
    main()
