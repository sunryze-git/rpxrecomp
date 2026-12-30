#!/usr/bin/env python3
"""Measure recorded GX2 differences without choosing acceptance thresholds."""

import argparse
import csv
import json
import sqlite3
from pathlib import Path

import numpy as np

from latte import SENTINEL


def domain(meta):
    if meta.get("result") == "float" or meta.get("int_result") is False or meta.get("target_format") == 0x823:
        return "float32"
    if meta.get("target_format") in (0x1A, 0x41A):
        return "packed8"
    return "raw"


def words(values):
    if any(len(v) != 35 for v in values):
        raise ValueError("expected four 32-bit words per sample")
    return np.frombuffer(bytes.fromhex(" ".join(values)), dtype=">u4").astype(np.uint32).reshape(-1, 4)


def float_stats(a, b):
    """Only changed lanes. Model dequantization in two distinct FP32 operation orders."""
    x, y = a.view(np.float32), b.view(np.float32)
    with np.errstate(invalid="ignore"):
        both_nan = np.isnan(x) & np.isnan(y)
        finite = np.isfinite(x) & np.isfinite(y)
    x, y = x[finite].astype(float), y[finite].astype(float)
    bits = a[finite].astype(np.int64), b[finite].astype(np.int64)

    def ordered(u):
        return np.where(u >= 0x80000000, 0x80000000 - u, u)

    ulp = np.abs(ordered(bits[0]) - ordered(bits[1]))
    result = dict(
        nan_pair=int(both_nan.sum()),
        quiet_bit=int((both_nan & ((a ^ b) == 0x400000)).sum()),
        other_nonfinite=int((~finite & ~both_nan).sum()),
        signed_zero=int((ulp == 0).sum()),
        one_ulp=int((ulp == 1).sum()),
        larger=int((ulp > 1).sum()),
    )
    if not len(x):
        return result
    q = np.rint(np.clip(x, 0, 1) * 255)
    div = (q / 255).astype(np.float32)
    mul = q.astype(np.float32) * np.float32(1 / 255)
    result.update(
        max_abs=float(np.abs(x - y).max()),
        max_ulp=int(ulp.max()),
        unorm8_reciprocal=int(((x == div) & (y == mul) & (div != mul)).sum()),
        unorm8_changed=int((q != np.rint(np.clip(y, 0, 1) * 255)).sum()),
        greater_half_changed=int(((x > 0.5) != (y > 0.5)).sum()),
    )
    return result


def describe(kind, expected, actual):
    if kind == "raw":
        return {}
    a, b = words(expected), words(actual)
    if kind == "packed8":
        diff = np.abs(a.view(np.uint8).astype(int) - b.view(np.uint8).astype(int))
        return dict(max_byte_delta=int(diff.max()), changed_bytes=int(np.count_nonzero(diff)))
    mask = a != b
    filled = mask & ((a == SENTINEL) | (b == SENTINEL))
    changed = mask & ~filled
    return dict(changed_lanes=int(mask.sum()), fill_lanes=int(filled.sum()), **float_stats(a[changed], b[changed]))


def cases(db):
    configs = [row[1] for row in db.execute("PRAGMA table_info(samples)")][3:]
    columns = ", ".join(["gx2", *configs])
    query = f"SELECT input, {columns} FROM samples WHERE case_id=? ORDER BY rowid"
    for ident, suite, number, name, category, manifest, statuses, notes in db.execute(
        "SELECT id,suite,case_index,case_name,category,manifest,statuses,notes FROM cases ORDER BY id"
    ):
        notes = json.loads(notes)
        statuses = json.loads(statuses)
        if len(statuses) != 1 + len(configs) or statuses[0] != 0:
            raise ValueError(f"{suite}/{number}: missing hardware reference or malformed status")
        kind = domain(json.loads(manifest))
        rows = list(db.execute(query, (ident,)))
        if not rows:
            raise ValueError(f"{suite}/{number}: missing samples")
        inputs, ref, *hosts = zip(*rows)
        if None in ref:
            raise ValueError(f"{suite}/{number}: null reference")
        cache = {}
        for cfg, host, status in zip(configs, hosts, statuses[1:], strict=True):
            base = dict(
                suite=suite,
                index=number,
                name=name,
                category=category,
                config=cfg,
                domain=kind,
                samples=len(ref),
                status=status,
                note_count=len(notes.get(cfg, [])),
            )
            if status != 0:
                yield dict(base, outcome="unavailable")
                continue
            if None in host:
                raise ValueError(f"{suite}/{number}/{cfg}: incomplete results")
            if host == ref:
                yield dict(base, outcome="exact", differences=0)
                continue
            if host not in cache:
                indices = [j for j, (x, y) in enumerate(zip(ref, host)) if x != y]
                j = indices[0]
                metrics = describe(kind, [ref[k] for k in indices], [host[k] for k in indices])
                fill = " ".join([f"{SENTINEL:08x}"] * 4)
                cache[host] = dict(
                    outcome="different",
                    differences=len(indices),
                    host_fill=sum(host[k] == fill for k in indices),
                    console_fill=sum(ref[k] == fill for k in indices),
                    first_input=inputs[j],
                    gx2=ref[j],
                    vulkan=host[j],
                    **metrics,
                )
            yield dict(base, **cache[host])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("matrix", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--exclude", action="append", default=[], metavar="SUITE:INDEX")
    args = parser.parse_args()
    if args.matrix.resolve() == args.output.resolve():
        parser.error("output must be separate from the matrix")
    with sqlite3.connect(args.matrix.resolve().as_uri() + "?mode=ro", uri=True) as db:
        rows = [r for r in cases(db) if f"{r['suite']}:{r['index']}" not in args.exclude]
        keys = {f"{s}:{i}" for s, i in db.execute("SELECT suite,case_index FROM cases")}
    if not rows or not set(args.exclude) <= keys:
        parser.error("empty matrix or unknown exclusion")
    with args.output.open("x", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=dict.fromkeys(k for r in rows for k in r))
        writer.writeheader()
        writer.writerows(rows)


if __name__ == "__main__":
    main()
