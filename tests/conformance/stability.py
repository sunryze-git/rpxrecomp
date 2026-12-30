#!/usr/bin/env python3
"""Compare fresh console or host captures with the same configuration in a GX2 baseline."""

import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path

from compare_vtx import query_counts, region_kind
from latte import read_suite
from matrix import recorded, results


def observable(case, meta, result):
    if result["status"]:
        return None
    if "words" in result:
        return result["words"]
    # Addresses and command buffers describe the replay, not the draw's output.
    parts = [result["target"]]
    offset = 0
    regions = [region_kind(r) for r in meta["regions"] if region_kind(r)[1] != "target"]
    for (_, kind, _), (_, _, size) in zip(regions, case["readbacks"], strict=True):
        data = result["readback"][offset : offset + size]
        offset += size
        if kind == "query":
            counts = query_counts(data)
            if counts is None or not counts[2]:
                raise ValueError("invalid stream-out query")
            parts.append(counts)
        else:
            parts.append(data)
    return parts


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def audit(base, repeat, configs):
    records = []
    for path in sorted((base / "console").glob("*.suite")):
        if path.stem.endswith("_hang"):
            continue
        suite = read_suite(path)
        manifest = json.loads(path.with_suffix(".json").read_text())
        if manifest["crc"] != suite["crc"]:
            raise ValueError(f"{path}: manifest CRC mismatch")
        for cfg in configs:
            folder = Path("console") if cfg == "console" else Path(cfg.split("_")[0]) / cfg.replace("_", "-")
            rel = folder / path.with_suffix(".result").name
            before, after = base / rel, repeat / rel
            original, fresh = digest(before), digest(after)
            first = results(before, suite)
            second = first if fresh == original else results(after, suite)
            counts, changes = Counter(), []
            for i, (case, meta, a, b) in enumerate(zip(suite["cases"], manifest["cases"], first, second, strict=True)):
                if a["status"] != b["status"]:
                    state = "status changed"
                elif a["status"]:
                    state = "unavailable"
                elif observable(case, meta, a) == observable(case, meta, b):
                    state = "stable"
                else:
                    state = "output changed"
                counts[state] += 1
                if state != "stable":
                    changes.append([i, case["name"], state, a["status"], b["status"]])
            notes_same = cfg == "console" or digest(before.with_suffix(".notes")) == digest(after.with_suffix(".notes"))
            records.append(
                dict(
                    suite=path.stem,
                    config=cfg,
                    crc=f"{suite['crc']:08x}",
                    original=original,
                    fresh=fresh,
                    notes_same=notes_same,
                    counts=dict(counts),
                    exceptions=changes,
                )
            )
    return records


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("repeat", type=Path)
    parser.add_argument("--hosts-only", action="store_true")
    args = parser.parse_args()
    hosts = recorded(args.repeat)
    configs = hosts if args.hosts_only else ["console", *hosts]
    records = audit(args.base, args.repeat, configs)
    (args.repeat / "stability.json").write_text(json.dumps(records, indent=2) + "\n")
    for cfg in configs:
        group = [r for r in records if r["config"] == cfg]
        counts = sum((Counter(r["counts"]) for r in group), Counter())
        print(cfg, dict(counts), sum(r["original"] == r["fresh"] for r in group), "identical files")
    failed = any(
        not r["notes_same"]
        or any(k.endswith("changed") for k in r["counts"])
        or (r["config"] == "console" and "unavailable" in r["counts"])
        for r in records
    )
    if not records or failed:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
