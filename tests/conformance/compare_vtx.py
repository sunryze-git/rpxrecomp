#!/usr/bin/env python3
"""Compares host vertex fetch and stream-out conformance results with console results.

Usage: compare_vtx.py SUITE_DIR CONSOLE_DIR HOST_DIR REPORT [--suite NAME ...] [--config NAME ...]

For the version 3 suites from gen_vtx.py. Every readback word and target pixel is compared bit for
bit. Stream records are split into the registers the case streamed out, so a mismatch names its
vertex, register and lane. Query results are decoded as the end sample minus the begin sample and compared as deltas.
Cases the generator marks as timing dependent are listed but not counted. Target pixels the console
left at the memory fill in every channel and the host at 0 are noted, not counted: new host targets
start cleared.
"""

import argparse
import json
import os
import struct
import sys
from collections import Counter, defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from latte import SENTINEL, read_suite, read_vtx_results

EXAMPLES = 4
STATUS = {0: "ok", 2: "GPU timeout", 3: "error"}
# What the host returns for a component the format does not store.
HOST_MISSING = {0, 1, 0x3F800000}


def region_kind(region):
    """(label, kind, parameter): the generator writes (kind, parameter) or (label, kind)."""
    a, b = region
    return (a, a, b) if isinstance(b, int) else (a, b, None)


def is_nan(x):
    return (x & 0x7F800000) == 0x7F800000 and bool(x & 0x7FFFFF)


def word_class(e, g):
    if g == SENTINEL and e != SENTINEL:
        return "host did not write"
    if e == SENTINEL and g != SENTINEL:
        return "host wrote extra"
    if is_nan(e) and is_nan(g):
        return "NaN payload"
    if (e ^ g) == 0x80000000 and not (e & 0x7FFFFFFF):
        return "sign of zero"
    if abs(e - g) == 1:
        return "off by one"
    return "value"


def query_counts(data):
    """(needed, written, valid) of a STREAMOUT_STATS query. The GPU stores each 64-bit counter
    as two big-endian words, low word first, with bit 63 marking it valid. The overflow cases
    show the first counter is primitives needed: 16 points into room for 7 give (16, 7)."""
    if len(data) < 32:
        return None
    lo_hi = struct.unpack(">8I", data[:32])
    vals = [lo_hi[i] | (lo_hi[i + 1] << 32) for i in range(0, 8, 2)]
    valid = all(v >> 63 for v in vals)
    vals = [v & ((1 << 63) - 1) for v in vals]
    return vals[2] - vals[0], vals[3] - vals[1], valid


def lane_names(meta, nregs):
    gprs = meta.get("gprs") or list(range(nregs))
    lanes = meta.get("lanes") or []
    first = 1 if gprs and gprs[0] == 0 and len(lanes) < len(gprs) else 0
    names = []
    for k in range(nregs):
        g = gprs[k] if k < len(gprs) else k
        lane = lanes[k - first] if 0 <= k - first < len(lanes) else None
        names.append(f"R{g}" + (f" ({lane})" if lane else ""))
    return names


def compare_case(case, meta, console, host):
    """Mismatches as (where, console, host, class, lane), decoded query notes and the number of
    undrawn target pixels."""
    diffs, notes, background = [], [], 0
    if console["width"] and host["target"] != console["target"]:
        w = console["width"]
        target = list(zip(console["target"], host["target"]))
        for p in range(0, len(target), 4):
            pixel = target[p:p + 4]
            # No draw reached a pixel the console left at the fill in every channel. The host starts a
            # new render target cleared to zero instead of loading its memory, by design.
            if all(e == SENTINEL and g == 0 for e, g in pixel):
                background += 1
                continue
            for i, (e, g) in enumerate(pixel, p):
                if e != g:
                    diffs.append((f"pixel ({i // 4 % w}, {i // 4 // w}).{'xyzw'[i % 4]}", e, g,
                                  word_class(e, g), None))
    regions = [region_kind(r) for r in meta["regions"] if region_kind(r)[1] != "target"]
    pos = 0
    for (label, kind, param), (_, _, size) in zip(regions, case["readbacks"]):
        e_bytes = console["readback"][pos:pos + size]
        g_bytes = host["readback"][pos:pos + size]
        pos += size
        if kind == "query":
            ce, ge = query_counts(e_bytes), query_counts(g_bytes)
            notes.append(f"query needed/written/valid: console {ce}, host {ge}")
            # Counters run from power on, so only the deltas can match.
            if ce != ge:
                diffs.append((f"{label} decoded", str(ce), str(ge), "query count", None))
            continue
        n = size // 4
        ew = struct.unpack(f"<{n}I", e_bytes[:4 * n])
        gw = struct.unpack(f"<{n}I", g_bytes[:4 * n])
        if ew == gw:
            continue
        names = lane_names(meta, param // 4) if kind == "stream" else None
        for i, (e, g) in enumerate(zip(ew, gw)):
            if e == g:
                continue
            cls, lane = word_class(e, g), None
            if kind == "stream":
                rec, reg = divmod(i, param)
                lane = names[reg // 4] if reg // 4 < len(names) else "tail"
                where = f"vertex {rec} {lane}.{'xyzw'[reg % 4]}"
                # The console fills a component the format lacks from a stored one (k mod n), the host
                # with 0 or 1.
                if reg % 4 and reg // 4 < len(names) and g in HOST_MISSING and e in ew[i - reg % 4:i]:
                    cls = "missing component"
            elif kind == "count":
                where = f"{label} filled dwords"
            else:
                where = f"{label} dword {i}"
            diffs.append((where, e, g, cls, lane))
    return diffs, notes, background


def fmt(v):
    return f"0x{v:08X}" if isinstance(v, int) else f"`{v}`"


def read_notes(path):
    notes = defaultdict(list)
    if os.path.exists(path):
        for line in open(path):
            n, _, rest = line.rstrip("\n").partition("\t")
            notes[int(n)].append(rest.partition("\t")[2])
    return notes


def report_suite(name, args, configs, body, summary, lanes):
    suite = read_suite(os.path.join(args.suite_dir, name + ".suite"))
    manifest = json.load(open(os.path.join(args.suite_dir, name + ".json")))["cases"]
    console = read_vtx_results(os.path.join(args.console_dir, name + ".result"))
    if console["crc"] != suite["crc"]:
        body.append(f"## {name}\n\nConsole result is for another suite (crc {console['crc']:08x}).\n")
        return
    hosts = {}
    for cfg in configs:
        path = os.path.join(args.host_dir, cfg, name + ".result")
        if os.path.exists(path):
            hosts[cfg] = (read_vtx_results(path), read_notes(os.path.join(args.host_dir, cfg, name + ".notes")))
    statuses = Counter(STATUS.get(c["status"], str(c["status"])) for c in console["cases"])
    body.append(f"## {name}\n")
    body.append(f"{len(suite['cases'])} cases; console: " + ", ".join(f"{v} {k}" for k, v in sorted(statuses.items()))
                + ".\n")
    for cfg, (host, _) in hosts.items():
        bad = Counter(STATUS.get(c["status"], str(c["status"])) for c in host["cases"] if c["status"])
        if bad:
            body.append(f"`{cfg}` host status: " + ", ".join(f"{v} {k}" for k, v in sorted(bad.items())) + ".\n")
    rows = []
    for n, (case, meta, cres) in enumerate(zip(suite["cases"], manifest, console["cases"])):
        if cres["status"]:
            continue
        cat = meta["category"]
        timing = meta.get("timing")
        per_cfg = {}
        for cfg, (host, notes) in hosts.items():
            hres = host["cases"][n]
            key = (name, cat, cfg)
            if hres["status"]:
                per_cfg[cfg] = ([("host", "", STATUS.get(hres["status"]), "host error", None)], [], notes.get(n, []), 0)
            else:
                diffs, qnotes, background = compare_case(case, meta, cres, hres)
                per_cfg[cfg] = (diffs, qnotes, notes.get(n, []), background)
            if timing:
                continue
            s = summary.setdefault(key, [0, 0, Counter()])
            s[0] += 1
            if per_cfg[cfg][0]:
                s[1] += 1
                s[2].update(d[3] for d in per_cfg[cfg][0])
                for d in per_cfg[cfg][0]:
                    if d[4] and " (" in d[4]:
                        lanes[(name, cfg)][d[4].split(" (", 1)[1].rstrip(")")] += 1
        if any(v[0] or v[3] for v in per_cfg.values()) or timing:
            rows.append((n, case["name"], cat, timing, per_cfg))
    if not any(v[0] for row in rows for v in row[4].values()):
        body.append("Every counted case matches on every configuration." + (" The cases below carry notes." if rows else "") + "\n")
    for n, cname, cat, timing, per_cfg in rows:
        body.append(f"### {n} `{cname}` ({cat}{', timing dependent, not counted' if timing else ''})\n")
        groups = defaultdict(list)
        for cfg, v in per_cfg.items():
            groups[repr((v[0], v[1], v[3]))].append(cfg)
        for cfgs in groups.values():
            diffs, qnotes, notes, background = per_cfg[cfgs[0]]
            label = ", ".join(f"`{c}`" for c in cfgs)
            if not diffs:
                body.append(f"- {label}: matches.")
            else:
                kinds = Counter(d[3] for d in diffs)
                body.append(f"- {label}: {len(diffs)} differing words ("
                            + ", ".join(f"{v} {k}" for k, v in kinds.most_common()) + ")")
                for where, e, g, _, _ in diffs[:EXAMPLES]:
                    body.append(f"  - {where}: console {fmt(e)}, host {fmt(g)}")
            if background:
                body.append(f"  - {background} undrawn target pixels read 0 instead of the memory fill (not counted)")
            for q in qnotes:
                body.append(f"  - {q}")
            shown = sorted(set(x for c in cfgs for x in per_cfg[c][2]))
            if shown:
                body.append("  - host notes: " + "; ".join(shown[:6]) + (" ..." if len(shown) > 6 else ""))
        body.append("")


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("suite_dir")
    p.add_argument("console_dir")
    p.add_argument("host_dir")
    p.add_argument("report")
    p.add_argument("--suite", action="append", help="suite names (default: every vtx suite with console results)")
    p.add_argument("--config", action="append", help="host configurations (default: every directory in HOST_DIR)")
    args = p.parse_args()
    names = args.suite or sorted(f[:-7] for f in os.listdir(args.console_dir)
                                 if f.endswith(".result") and f.startswith("vtx_"))
    configs = sorted(args.config or (d for d in os.listdir(args.host_dir)
                                     if os.path.isdir(os.path.join(args.host_dir, d))))
    out = ["# GX2 vertex fetch and stream-out conformance report\n",
           "Console results compared bit for bit with the host, which replays the console's GX2 command "
           "words through the command processor and the Vulkan raster path. Counts are cases with any "
           "differing word, of the cases the console ran. `host did not write` means the host left the "
           f"0x{SENTINEL:08X} fill where the console wrote; `host wrote extra` the reverse. Target pixels the console "
           "left at the fill in every channel and the host at 0 are noted per case, not counted.\n"]
    summary, body, lanes = {}, [], defaultdict(Counter)
    for name in names:
        report_suite(name, args, configs, body, summary, lanes)
    if summary:
        out.append("## Summary by category\n")
        out.append("| Suite | Category | " + " | ".join(f"`{c}`" for c in configs) + " |")
        out.append("|---|---|" + "---|" * len(configs))
        for suite, cat in sorted({k[:2] for k in summary}, key=lambda k: (names.index(k[0]), k[1])):
            cells = []
            for cfg in configs:
                ran, bad, kinds = summary.get((suite, cat, cfg), [0, 0, Counter()])
                top = ", ".join(k for k, _ in kinds.most_common(2))
                cells.append(f"{bad}/{ran}" + (f" ({top})" if top else ""))
            out.append(f"| {suite} | {cat} | " + " | ".join(cells) + " |")
        out.append("")
    if lanes:
        out.append("## Differing words per lane\n")
        for (suite, cfg), counts in sorted(lanes.items()):
            out.append(f"- {suite} `{cfg}`: " + ", ".join(f"{k} {v}" for k, v in counts.most_common()))
        out.append("")
    with open(args.report, "w") as fh:
        fh.write("\n".join(out + body) + "\n")
    print(f"compare_vtx: wrote {args.report}")


if __name__ == "__main__":
    main()
