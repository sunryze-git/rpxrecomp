#!/usr/bin/env python3
"""Compares host texture conformance results with console results and writes a Markdown report.

Usage: compare_tex.py SUITE_DIR CONSOLE_DIR HOST_DIR REPORT [--suite NAME ...] [--config NAME ...]

Like compare.py, for the version 2 suites from gen_tex.py. Every mismatching lane counts, and for
float results the report adds the largest absolute error and its distribution, so filter precision
differences can be told apart from wrong behavior.
"""

import argparse
import json
import math
import os
import struct
import sys
from collections import Counter, defaultdict
from itertools import combinations

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from latte import SENTINEL, format_bits, format_channels, level_extent, read_results, read_suite

EXAMPLES = 4
CONSOLE_TIMEOUT = 2
# Absolute error bins for float lanes that are finite on both sides.
ERROR_BINS = [(2.0 ** -24, "<2^-24"), (2.0 ** -16, "<2^-16"), (2.0 ** -12, "<2^-12"), (2.0 ** -8, "<2^-8"),
              (2.0 ** -4, "<2^-4"), (1.0, "<1"), (math.inf, ">=1")]
BIN_NAMES = [name for _, name in ERROR_BINS] + ["special"]
UNIT = 2
# Ops whose result lanes come from the texture channels the component map selects.
CHANNEL_OPS = {"LD", "SAMPLE", "SAMPLE_L", "SAMPLE_LB", "SAMPLE_LZ", "SAMPLE_G", "SAMPLE_G_L", "SAMPLE_G_LB",
               "SAMPLE_G_LZ"}
HOST_MISSING = {0, 1, 0x3F800000}


def as_float(x):
    return struct.unpack("<f", struct.pack("<I", x))[0]


def is_nan(x):
    return (x & 0x7F800000) == 0x7F800000 and bool(x & 0x7FFFFF)


def is_inf(x):
    return (x & 0x7FFFFFFF) == 0x7F800000


def to_signed(x):
    return x - (1 << 32) if x & 0x80000000 else x


def lane_error(result, e, g):
    """(bin, absolute error or None)."""
    if result == "float":
        if is_nan(e) or is_nan(g) or is_inf(e) or is_inf(g):
            return "special", None
        err = abs(as_float(e) - as_float(g))
    else:
        err = float(abs(to_signed(e) - to_signed(g)) if result == "sint" else abs(e - g))
    for limit, name in ERROR_BINS:
        if err < limit:
            return name, err
    return ">=1", err


def fmt_value(result, x):
    if result == "float":
        return f"{x:08x} ({as_float(x):.9g})"
    return f"{x:08x} ({to_signed(x) if result == 'sint' else x})"


class Inputs:
    """Describes what a pixel read: its coordinates and, for texel-position cases, the raw texel."""

    def __init__(self, suite, case, meta):
        self.suite, self.case, self.meta = suite, case, meta
        self.coords = [b.texture for b in case["bindings"] if b.unit in (0, 1)]

    def words(self, tex, pixel):
        return struct.unpack_from("<4I", self.suite["textures"][tex].data, 16 * pixel)

    def describe(self, x, y, width):
        parts = []
        for n, tex in enumerate(self.coords):
            w = self.words(tex, y * width + x)
            parts.append(f"{'cd'[n]}=(" + ", ".join(f"{as_float(v):.9g}" for v in w) + ")")
        tex = self.meta.get("texture")
        if tex is not None and self.meta.get("op") == "LD":
            t = self.suite["textures"][tex]
            ew, eh, _ = level_extent(t.dim, t.width, t.height, t.depth, 0, t.fmt)
            size = format_bits(t.fmt) // 8
            bx, by = (x // 4, y // 4) if size >= 8 and (t.fmt & 0x3F) >= 0x31 else (x, y)
            if bx < ew and by < eh:
                raw = t.data[(by * ew + bx) * size:(by * ew + bx + 1) * size]
                parts.append(f"texel {raw.hex()}")
        return "; ".join(parts)


def missing_lanes(suite, case, meta):
    """Lanes that select a channel the texture format does not store.

    The console fills such a lane from another channel while Vulkan returns 0 or 1, so the report
    counts these lanes apart from the rest.
    """
    if meta.get("op") not in CHANNEL_OPS:
        return set()
    for b in case["bindings"]:
        if b.unit == UNIT:
            fmt = b.fmt or suite["textures"][b.texture].fmt
            n = format_channels(fmt)
            return {k for k in range(4) if n <= (b.comp_map >> (24 - 8 * k)) & 0xFF < 4}
    return set()


def compare_case(meta, expected, got, inputs):
    """Returns (mismatching lanes, bins, max error, examples, missing-channel lanes)."""
    e, g = expected["words"], got["words"]
    width = expected["width"]
    result = meta["result"]
    bins, examples, max_err, count, missing = Counter(), [], 0.0, 0, 0
    if e == g:
        return 0, bins, 0.0, examples, 0
    absent = missing_lanes(inputs.suite, inputs.case, meta)
    for p in range(len(e) // 4):
        pe, pg = e[4 * p:4 * p + 4], g[4 * p:4 * p + 4]
        if pe == pg:
            continue
        unwritten = (all(x == SENTINEL for x in pe)) != (all(x == SENTINEL for x in pg))
        for lane in range(4):
            if pe[lane] == pg[lane]:
                continue
            if lane in absent and pg[lane] in HOST_MISSING and not unwritten:
                missing += 1
                continue
            count += 1
            if unwritten:
                cat, err = "special", None
            else:
                cat, err = lane_error(result, pe[lane], pg[lane])
            bins[cat] += 1
            if err is not None:
                max_err = max(max_err, err)
            if len(examples) < EXAMPLES:
                x, y = p % width, p // width
                examples.append((x, y, lane, inputs.describe(x, y, width), pe[lane], pg[lane]))
    return count, bins, max_err, examples, missing


def diff_count(a, b):
    return sum(1 for x, y in zip(a["words"], b["words"]) if x != y)


def read_notes(path):
    notes = defaultdict(list)
    if os.path.exists(path):
        for line in open(path):
            parts = line.rstrip("\n").split("\t")
            if len(parts) == 3:
                notes[int(parts[0])].append(parts[2])
    return notes


def fmt_err(x):
    return "0" if not x else f"{x:.3g}"


def bins_text(bins):
    return ", ".join(f"{k} {bins[k]}" for k in BIN_NAMES if bins.get(k))


def report_suite(name, suite_dir, console_dir, host_dir, configs, out, summary):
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
    cfgs = list(hosts)
    if not cfgs:
        raise SystemExit(f"{name}: no host results in {host_dir}")
    if len(console["cases"]) != len(manifest["cases"]):
        out.append(f"Console results hold {len(console['cases'])} of {len(manifest['cases'])} cases.\n")

    by_cat = defaultdict(list)
    driver_rows, emitter_rows, details = [], [], []
    for i, meta in enumerate(manifest["cases"]):
        if i >= len(console["cases"]):
            break
        exp = console["cases"][i]
        cat = meta["category"]
        if exp["status"] == CONSOLE_TIMEOUT:
            by_cat[cat].append((meta, None))
            continue
        inputs = Inputs(suite, suite["cases"][i], meta)
        per_cfg = {cfg: compare_case(meta, exp, hosts[cfg]["cases"][i], inputs) for cfg in cfgs}
        by_cat[cat].append((meta, per_cfg, i))
        for emitter in ("direct", "shaderc"):
            for x, y in combinations([c for c in cfgs if c.endswith("-" + emitter)], 2):
                d = diff_count(hosts[x]["cases"][i], hosts[y]["cases"][i])
                if d:
                    driver_rows.append((cat, meta["name"], x, y, d, per_cfg[x][0], per_cfg[y][0]))
        for driver in sorted({c.rsplit("-", 1)[0] for c in cfgs}):
            pair = [f"{driver}-direct", f"{driver}-shaderc"]
            if all(p in hosts for p in pair):
                d = diff_count(hosts[pair[0]]["cases"][i], hosts[pair[1]]["cases"][i])
                if d:
                    emitter_rows.append((cat, meta["name"], driver, d))
        if any(r[0] or r[4] for r in per_cfg.values()):
            lines = [f"#### {meta['name']}\n"]
            extra = [f"category {cat}", f"result {meta['result']}"]
            if meta.get("note"):
                extra.append(meta["note"])
            lines.append("; ".join(extra) + ".\n")
            seen = {}
            for cfg in cfgs:
                count, bins, max_err, examples, missing = per_cfg[cfg]
                key = tuple(hosts[cfg]["cases"][i]["words"])
                if key in seen:
                    lines.append(f"- `{cfg}`: same output as `{seen[key]}`.")
                    continue
                seen[key] = cfg
                extra = f"; {missing} missing-channel lanes" if missing else ""
                if not count:
                    lines.append(f"- `{cfg}`: bit exact{extra}.")
                    continue
                lines.append(f"- `{cfg}`: {count} lanes differ, max abs error {fmt_err(max_err)} "
                             f"({bins_text(bins)}){extra}.")
                for n in sorted(set(notes[cfg].get(i, []))):
                    lines.append(f"  - host note: {n}")
                for x, y, lane, inp, e, g in examples:
                    lines.append(f"  - ({x},{y}).{'xyzw'[lane]} {inp}: console {fmt_value(meta['result'], e)}, "
                                 f"host {fmt_value(meta['result'], g)}")
            details.append((cat, "\n".join(lines) + "\n"))

    out.append(f"## Suite `{name}` (version {manifest['version']}, crc {suite['crc']:08x})\n")
    out.append(f"{len(manifest['cases'])} cases. Host configurations: " + ", ".join(f"`{c}`" for c in cfgs) + ".\n")
    out.append("| Category | Cases | Exact on all | " + " | ".join(f"`{c}` cases differing (lanes, max err)" for c in cfgs) + " |")
    out.append("|---|---|---|" + "---|" * len(cfgs))
    for cat in sorted(by_cat):
        rows = by_cat[cat]
        ran = [r for r in rows if r[1] is not None]
        exact = sum(1 for r in ran if all(v[0] == 0 for v in r[1].values()))
        cells = []
        for cfg in cfgs:
            bad = [r[1][cfg] for r in ran if r[1][cfg][0]]
            lanes = sum(b[0] for b in bad)
            err = max((b[2] for b in bad), default=0.0)
            missing = sum(r[1][cfg][4] for r in ran)
            cells.append(f"{len(bad)} ({lanes}, {fmt_err(err)})" + (f" +{missing}m" if missing else ""))
            summary[(name, cat, cfg)] = (len(ran), len(bad), lanes, err)
        timeouts = len(rows) - len(ran)
        note = f" ({timeouts} console timeouts)" if timeouts else ""
        out.append(f"| {cat} | {len(rows)}{note} | {exact} | " + " | ".join(cells) + " |")
    out.append("")

    for cat in sorted(by_cat):
        out.append(f"### {cat}\n")
        out.append("| Case | " + " | ".join(f"`{c}`" for c in cfgs) + " | Error bins (all configurations) |")
        out.append("|---|" + "---|" * len(cfgs) + "---|")
        for row in by_cat[cat]:
            meta = row[0]
            if row[1] is None:
                out.append(f"| {meta['name']} | console GPU timeout |" + " - |" * len(cfgs))
                continue
            per_cfg, i = row[1], row[2]
            if all(v[0] == 0 and v[4] == 0 for v in per_cfg.values()):
                continue
            cells, total = [], Counter()
            for cfg in cfgs:
                count, bins, max_err, _, missing = per_cfg[cfg]
                total.update(bins)
                cell = f"{count} / {fmt_err(max_err)}" if count else "0"
                if missing:
                    cell += f" +{missing}m"
                if notes[cfg].get(i):
                    cell += " (notes)"
                cells.append(cell)
            out.append(f"| {meta['name']} | " + " | ".join(cells) + f" | {bins_text(total)} |")
        exact = [r[0]["name"] for r in by_cat[cat] if r[1] is not None and all(v[0] == 0 for v in r[1].values())]
        out.append("")
        out.append(f"Bit exact on every configuration ({len(exact)}): " + (", ".join(exact) if exact else "none") + ".\n")

    out.append("### Host results that differ between drivers\n")
    if driver_rows:
        out.append("The last two columns count lanes that differ from the console.\n")
        out.append("| Category | Case | Configurations | Differing lanes | Console mismatches, first | second |")
        out.append("|---|---|---|---|---|---|")
        out += [f"| {c} | {n} | {x} vs {y} | {d} | {a} | {b} |" for c, n, x, y, d, a, b in sorted(driver_rows)]
    else:
        out.append("None.")
    out.append("")
    out.append("### Host results that differ between emitters\n")
    if emitter_rows:
        out.append("| Category | Case | Driver | Differing lanes |")
        out.append("|---|---|---|---|")
        out += [f"| {c} | {n} | {d} | {k} |" for c, n, d, k in sorted(emitter_rows)]
    else:
        out.append("None.")
    out.append("")
    out.append("### Details\n")
    out += [text for _, text in sorted(details, key=lambda d: d[0])]


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("suite_dir")
    p.add_argument("console_dir")
    p.add_argument("host_dir")
    p.add_argument("report")
    p.add_argument("--suite", action="append", help="suite names (default: every tex suite with console results)")
    p.add_argument("--config", action="append", help="host configurations (default: every directory in HOST_DIR)")
    args = p.parse_args()
    names = args.suite or sorted(f[:-7] for f in os.listdir(args.console_dir)
                                 if f.endswith(".result") and f.startswith("tex_"))
    configs = sorted(args.config or (d for d in os.listdir(args.host_dir)
                                     if os.path.isdir(os.path.join(args.host_dir, d))))
    out = ["# GX2 texture conformance report\n",
           "Console results compared bit for bit with the host translator and Vulkan raster path. A lane is "
           "one output channel of one pixel. Error bins hold the absolute difference of lanes that differ: "
           "float lanes compare as floats, integer lanes as integers; `special` means a NaN, an infinity or an "
           "unwritten pixel (0xCDCDCDCD) on either side. `(notes)` marks cases where the host reported "
           "unsupported or approximated features. `+Nm` counts missing-channel lanes apart: lanes that "
           "select a channel the format does not store, where the host returns 0 or 1 and the console "
           "something else. They are not in the other counts, and a case with only such lanes counts "
           "as exact.\n"]
    summary = {}
    body = []
    for name in names:
        report_suite(name, args.suite_dir, args.console_dir, args.host_dir, configs, body, summary)
    cats = sorted({k[1] for k in summary})
    if summary:
        out.append("## Summary by category\n")
        out.append("Cases with any differing lane, of the cases the console ran.\n")
        out.append("| Category | " + " | ".join(f"`{c}`" for c in configs) + " |")
        out.append("|---|" + "---|" * len(configs))
        for cat in cats:
            cells = []
            for cfg in configs:
                ran = sum(v[0] for k, v in summary.items() if k[1] == cat and k[2] == cfg)
                bad = sum(v[1] for k, v in summary.items() if k[1] == cat and k[2] == cfg)
                err = max((v[3] for k, v in summary.items() if k[1] == cat and k[2] == cfg), default=0.0)
                cells.append(f"{bad}/{ran} (max err {fmt_err(err)})")
            out.append(f"| {cat} | " + " | ".join(cells) + " |")
        out.append("")
    with open(args.report, "w") as f:
        f.write("\n".join(out + body) + "\n")
    print(f"report written to {args.report}")


if __name__ == "__main__":
    main()
