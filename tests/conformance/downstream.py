#!/usr/bin/env python3
"""Compare actual GX2 and Vulkan shader consumers without weakening the raw gate."""

import argparse
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path
from tempfile import TemporaryDirectory

from gen_downstream import generate, selection
from latte import read_suite
from matrix import configurations, recorded, results
from regression import load_notes
from stability import digest


def measure(target, output, reference_raw, host_raw):
    if len(target) != len(output) or not target or len(target) % 4:
        raise ValueError("incomplete RGBA output")
    if len(reference_raw) != len(target) or len(host_raw) != len(target):
        raise ValueError("raw control size changed")
    if target == output:
        return 0, 0, "", "", ""
    first = None
    count = same_raw = 0
    for i, (expected, actual) in enumerate(zip(target, output)):
        if expected != actual:
            count += 1
            same_raw += reference_raw[i] == host_raw[i]
            if first is None:
                first = i, f"{expected:08x}", f"{actual:08x}"
    return count, same_raw, *first


def checked(path, suite):
    data = results(path, suite)
    if any(not row or row["status"] for row in data):
        raise ValueError(f"{path}: unavailable draw")
    return data


def check_control(profile, words):
    if profile == "raw":
        return
    bounds = {
        "color8": (0, 255),
        "depth24": (0, 16777215),
        "screen": (0, 1920),
        "positive": (0, 0xFFFFFFFF),
        "alpha": (0, 0xFFFFFFFF),
        "lighting": (32, 223),
        "feedback": (16, 255),
    }
    if (min(words), max(words)) != bounds[profile]:
        raise ValueError(f"{profile}: identity control lacks expected range")


def inspect_suite(gate, root, path, scores):
    name = path.stem
    for suffix in (".suite", ".json"):
        if digest(path.with_suffix(suffix)) != digest(root / "console" / (name + suffix)):
            raise ValueError(f"{name}: changed downstream inputs")
    suite = read_suite(path)
    manifest = json.loads(path.with_suffix(".json").read_text())
    source = manifest["source"]
    original = read_suite(gate / "inputs" / (source + ".suite"))
    if original["crc"] != manifest["source_crc"]:
        raise ValueError(f"{source}: candidate uses different source inputs")
    result = name + ".result"
    if digest(root / "console" / result) != digest(root / "repeat" / result):
        raise ValueError(f"{name}: unstable console reference")
    console = checked(root / "console" / result, suite)
    controls = {m["source_index"]: i for i, m in enumerate(manifest["cases"]) if m["kind"] == "raw"}
    for cfg in [None, *recorded(root)]:
        if cfg:
            folder = Path(cfg.split("_")[0]) / cfg.replace("_", "-")
            replay = checked(root / folder / result, suite)
            notes = load_notes(root / folder / (name + ".notes"), suite["cases"])
            base = gate / folder
        else:
            replay = console
            base = gate / "inputs"
        raw = checked(base / (source + ".result"), original)
        for i, meta in enumerate(manifest["cases"]):
            index, profile = meta["source_index"], meta["kind"]
            words = replay[i]["words"]
            if profile == "raw" and words != raw[index]["words"]:
                raise ValueError(f"{cfg or 'GX2'} {source} {index}: raw control changed")
            if not cfg:
                if meta["operation"] == "IDENTITY f32":
                    check_control(profile, words)
                continue
            control = controls[index]
            count, same, offset, expected, actual = measure(
                console[i]["words"], words, console[control]["words"], replay[control]["words"]
            )
            if meta["operation"] == "IDENTITY f32" and (count or notes[i]):
                raise ValueError(f"{cfg} {source}: {profile} control failed")
            strict = False
            if profile == "raw":
                if scores[source, index, cfg]["name"] != meta["operation"]:
                    raise ValueError(f"{cfg} {source} {index}: wrong original case")
                verdict = scores[source, index, cfg]["after"]
                if verdict not in ("Exact match", "Mismatch") or bool(count) != (verdict == "Mismatch"):
                    raise ValueError(f"{cfg} {source} {index}: inconsistent raw verdict")
                # Mixed outputs include integer constants and unwritten register sentinels.
                lane = {"PVPS masked": 3, "CONST 252 and modifiers": 2}.get(meta["operation"])
                if lane is not None:
                    strict = console[i]["words"][lane::4] != words[lane::4]
            yield dict(
                suite=source,
                index=index,
                name=meta["operation"],
                profile=profile,
                config=cfg,
                different_words=count,
                same_raw_differences=same,
                words=len(words),
                first_word=offset,
                gx2=expected,
                host=actual,
                notes=len(notes[i]),
                strict=strict,
            )


def summarize(rows):
    groups = defaultdict(list)
    for row in rows:
        groups[row["suite"], row["index"], row["name"]].append(row)
    configs = configurations(r["config"] for group in groups.values() for r in group)
    for (suite, index, name), group in groups.items():
        profiles = {r["profile"] for r in group}
        seen = Counter((r["config"], r["profile"]) for r in group)
        if "raw" not in profiles or len(profiles) < 2 or seen != Counter((c, p) for c in configs for p in profiles):
            raise ValueError(f"{suite} {index}: incomplete profile")
        differences = {r["profile"] for r in group if r["different_words"]}
        exact = "raw" not in differences
        failed = sorted(differences - {"raw"})
        if any(r["notes"] for r in group):
            verdict = "Review"
        elif failed:
            verdict = "Observable difference"
        elif exact:
            verdict = "Exact"
        elif name in ("RECIP_INT", "RECIP_UINT") or any(r["strict"] for r in group):
            verdict = "Integer mismatch"
        else:
            verdict = "Matches tested consumers"
        yield dict(
            suite=suite, index=index, name=name, raw_exact=exact, verdict=verdict, failed_profiles=" ".join(failed)
        )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gate", type=Path, help="original arithmetic gate directory")
    parser.add_argument("root", type=Path, help="console, repeat and driver directories")
    parser.add_argument("out", type=Path, help="fresh report directory")
    parser.add_argument("--selection", type=Path, help="freeze the cohort to an earlier gate")
    args = parser.parse_args()
    with TemporaryDirectory() as tmp:
        inputs = Path(tmp) / "inputs"
        generate(args.selection or args.gate, inputs)
        scores = selection(args.gate)
        rows = [
            row for path in sorted(inputs.glob("*.suite")) for row in inspect_suite(args.gate, args.root, path, scores)
        ]
    cases = list(summarize(rows))
    if not cases:
        parser.error("no probes")
    args.out.mkdir(parents=True)
    for file, data in (("consumers.csv", rows), ("cases.csv", cases)):
        with (args.out / file).open("w", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=list(data[0]))
            writer.writeheader()
            writer.writerows(data)
    counts = Counter(case["verdict"] for case in cases)
    for verdict, count in sorted(counts.items()):
        print(f"{verdict}: {count}")
    return int(any(k not in ("Exact", "Matches tested consumers") for k in counts))


if __name__ == "__main__":
    raise SystemExit(main())
