#!/usr/bin/env python3
"""Collect per-case evidence from a GX2 baseline, translator variants and standalone Vulkan jobs."""

import argparse
import csv
from collections import Counter, defaultdict
import json
from pathlib import Path
import sqlite3
import struct

import compare
import compare_vtx
import latte
from matrix import DRIVERS, configurations, recorded, results
from native_sampler import errors


def packed(words):
    return struct.pack(f"<{len(words)}I", *words)


def mismatches(a, b):
    if len(a) != len(b) or len(a) % 16:
        raise ValueError("different or incomplete RGBA records")
    if a == b:
        return 0
    return sum(a[i : i + 16] != b[i : i + 16] for i in range(0, len(a), 16))


def inputs(base, name):
    path = base / "console" / name
    suite = latte.read_suite(path.with_suffix(".suite"))
    console = results(path.with_suffix(".result"), suite)
    meta = json.loads(path.with_suffix(".json").read_text())
    if meta["crc"] != suite["crc"] or any(not c or c["status"] for c in console):
        raise ValueError(f"{name}: incomplete console data")
    return suite, console, meta["cases"]


def direct_jobs(db, base, root):
    jobs = json.loads((root / "index.json").read_text())
    spans = json.loads((root / "spans.json").read_text())
    vertices = (root / "vertices").read_bytes()
    refs = {}
    for name, n, offset in spans:
        if name not in refs:
            refs[name] = inputs(base, name)
        suite, console, meta = refs[name]
        blob = suite["blobs"][suite["cases"][n]["slots"][0].blob]
        if vertices[offset : offset + len(blob)] != blob:
            raise ValueError("different vertex input")
    suite, console, meta = inputs(base, "tex_format")
    expected = [packed(r["words"]) for r in console]
    for driver in DRIVERS:
        folder = root / driver
        statuses = (folder / "status").read_text().splitlines()
        for i, (job, status) in enumerate(zip(jobs, statuses, strict=True)):
            blob, op, kind, value, w, h, x, y, mapping, fmt, n = job
            if status == f"{i} unsupported":
                continue
            if status != f"{i} ok":
                raise ValueError(f"{driver}: bad status for job {i}")
            got = (folder / str(i)).read_bytes()
            if len(got) != x * y * 16:
                raise ValueError(f"{driver}: short output for job {i}")
            if op != "vertex":
                tex = suite["textures"][meta[n]["texture"]]
                if (root / blob).read_bytes() != tex.data or (w, h) != (tex.width, tex.height):
                    raise ValueError("different texture input")
                label = f"{op} {fmt} {mapping}"
                db.execute(
                    "INSERT INTO trials VALUES (?,?,?,?,?,?,?,?)",
                    ("tex_format", n, "image", driver, label, mismatches(expected[n], got), x * y, ""),
                )
                continue
            for name, index, offset in spans:
                source, captures, manifests = refs[name]
                case, capture, m = source["cases"][index], captures[index], manifests[index]
                stride = m["regions"][0][1] * 4
                count = (case["readbacks"][0][2] - 64) // stride
                actual = got[offset : offset + count * 16]
                if case["name"] == "vs_fetch_base_vertex":
                    # gen_vtx draws indices 20..35 with base 3, twice.
                    actual = got[offset + 23 * 16 : offset + 39 * 16] * 2
                elif count != 64:
                    raise ValueError(f"{name}: unexpected draw size")
                for reg, gpr in enumerate(m["gprs"]):
                    if gpr == 0:
                        continue
                    start = reg * 16
                    wanted = b"".join(capture["readback"][p : p + 16] for p in range(start, count * stride, stride))
                    db.execute(
                        "INSERT INTO trials VALUES (?,?,?,?,?,?,?,?)",
                        (name, index, f"R{gpr}", driver, fmt, mismatches(wanted, actual), count, ""),
                    )


def variant_results(db, base, out, name):
    suite, console, meta = inputs(base, name)
    folders = []
    if name in ("alu", "alu_gaps"):
        folders.append("fast")
    if name == "alu":
        folders.extend(sorted(p.name for p in out.glob("fp-*") if p.is_dir()))
    if name in ("tex_inst", "tex_filter"):
        folders.extend(f"aniso{v}" for v in (2, 4, 8, 16))
    if name != "alu":
        folders.append("variants")
    for folder in folders:
        stem = "search_" + name if folder == "variants" else name
        probe = suite
        links = [dict(source=i, setting=folder) for i in range(len(meta))]
        if folder == "variants":
            path = out / "probes" / stem
            probe = latte.read_suite(path.with_suffix(".suite"))
            manifest = json.loads(path.with_suffix(".json").read_text())
            if manifest["crc"] != probe["crc"]:
                raise ValueError(f"{name}: variant CRC differs")
            links = manifest["cases"]
        for cfg in configurations(path.name for path in (out / folder).glob("*")):
            driver, emitter = cfg.split("_")
            path = out / folder / f"{driver}-{emitter}" / stem
            if folder.startswith("fp-") and not path.with_suffix(".result").exists():
                continue
            if folder.startswith("fp-") and folder != "fp-control":
                if "GX2 fragment float32 mode " + folder[3:] not in path.with_suffix(".log").read_text():
                    raise ValueError(f"{path}: mode was not applied")
            notes = compare.read_notes(path.with_suffix(".notes"))
            data = results(path.with_suffix(".result"), probe)
            if folder == "fp-control" and data != results(base / driver / f"{driver}-{emitter}/alu.result", suite):
                raise ValueError(f"{cfg}: control changed")
            for i, (link, result) in enumerate(zip(links, data, strict=True)):
                n = link["source"]
                if not result or result["status"]:
                    raise ValueError(f"{path}: failed draw {i}")
                if folder == "variants" and link["name"] != probe["cases"][i]["name"]:
                    raise ValueError("variant order differs")
                expected = console[n]["words"]
                diff = errors(expected, result["words"])
                db.execute(
                    "INSERT INTO trials VALUES (?,?,?,?,?,?,?,?)",
                    (
                        name,
                        n,
                        "translator",
                        cfg,
                        link["setting"],
                        diff,
                        len(expected) // 4,
                        " | ".join(notes.get(i, [])),
                    ),
                )
            del data


def baseline(db, base):
    original = sqlite3.connect((base / "matrix.sqlite").as_uri() + "?mode=ro", uri=True)
    flags = ", ".join(f"sum({cfg}_equals_gx2=0)" for cfg in recorded(base))
    for row in original.execute(
        f"SELECT suite, case_index, category, case_name, count(*), {flags} FROM matrix GROUP BY case_id"
    ):
        name, index, category, title, count, *diffs = row
        db.execute("INSERT INTO cases VALUES (?,?,?,?,?,?)", (name, index, category, title, count, json.dumps(diffs)))
    original.close()


def draw_results(db, base, root):
    refs = {}
    for i, (name, n, kind, k, label) in enumerate(json.loads((root / "index.json").read_text())):
        if name not in refs:
            refs[name] = inputs(base, name)
        suite, console, _ = refs[name]
        case, capture = suite["cases"][n], console[n]
        for driver in DRIVERS:
            got = (root / driver / str(i)).read_bytes()
            if kind == "xfb":
                scope = f"xfb{k}"
                sizes = [r[2] for r in case["readbacks"]]
                offset, size = sum(sizes[: 2 * k]), sizes[2 * k]
                wanted = capture["readback"][offset : offset + size + 4]
                if len(got) != len(wanted) or sizes[2 * k + 1] != 4:
                    raise ValueError("unexpected feedback region")
                # GX2 counts dwords. Vulkan counts bytes.
                diff = sum(
                    a != b
                    for a, b in zip(
                        struct.iter_unpack("<I", wanted[:-4]), struct.iter_unpack("<I", got[:-4]), strict=True
                    )
                )
                diff += int.from_bytes(got[-4:], "little") != 4 * int.from_bytes(wanted[-4:], "little")
                total = size // 4 + 1
            else:
                scope = "alu" if kind == "alu" else "raster"
                wanted = packed(capture["words" if kind == "alu" else "target"])
                if kind == "alu":
                    if int.from_bytes(got[-4:], "little") != len(wanted):
                        raise ValueError("short arithmetic capture")
                    got = got[:-4]
                diff, total = mismatches(wanted, got), len(wanted) // 16
            db.execute("INSERT INTO trials VALUES (?,?,?,?,?,?,?,?)", (name, n, scope, driver, label, diff, total, ""))


def collect(db, base, out):
    db.executescript("""
        CREATE TABLE cases(suite, idx, category, name, tuples, baseline, PRIMARY KEY(suite,idx));
        CREATE TABLE trials(suite, idx, scope, config, setting, mismatches, tuples, notes);
    """)
    baseline(db, base)
    print("Standalone formats", flush=True)
    direct_jobs(db, base, out / "formats")
    for folder in ("draw-jobs", "alu-jobs"):
        draw_results(db, base, out / folder)
    for (name,) in db.execute("SELECT DISTINCT suite FROM cases ORDER BY suite"):
        if not name.startswith("vtx_"):
            print(name, flush=True)
            variant_results(db, base, out, name)
    db.execute("CREATE INDEX trials_case ON trials(suite,idx,scope,config)")
    db.commit()


def background_only(base):
    suite, console, meta = inputs(base, "vtx_export")
    found = set(range(len(meta)))
    for cfg in recorded(base):
        host = results(base / cfg.split("_")[0] / cfg.replace("_", "-") / "vtx_export.result", suite)
        for i in list(found):
            diffs, _, fill = compare_vtx.compare_case(suite["cases"][i], meta[i], console[i], host[i])
            if diffs or not fill:
                found.remove(i)
    return found


def score(rows, baseline, translated):
    exact, best = {}, {}
    per = len(baseline) // len(DRIVERS)
    configs = configurations(config for values in rows.values() for config in values)
    for i, driver in enumerate(DRIVERS):
        required = [c for c in configs if c.startswith(driver + "_")] if translated else [driver]
        scores = {
            key: [values[c] for c in required] for key, values in rows.items() if all(c in values for c in required)
        }
        exact[driver] = {key for key, values in scores.items() if not any(values)}
        if scores:
            key = min(scores, key=lambda k: (sum(scores[k]), k))
            best[driver] = [key, scores[key]]
    common = set.intersection(*exact.values())
    if common:
        return "universal native", sorted(common), best
    if all(exact.values()):
        return "driver native", [], best
    for i, driver in enumerate(DRIVERS):
        prior = baseline[per * i : per * (i + 1)]
        if driver in best and None not in prior and max(best[driver][1]) < min(prior):
            return "partial", [], best
    return "unresolved", [], best


def report(db, base, out):
    background = background_only(base)
    counts = defaultdict(Counter)
    categories = defaultdict(Counter)
    hits = []
    with (out / "cases.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(
            [
                "suite",
                "idx",
                "category",
                "name",
                "baseline",
                "classification",
                "scope",
                "common",
                "best_by_driver",
                "translator",
                "component_probes",
                "notes",
            ]
        )
        for suite, idx, category, name, total, raw in db.execute("SELECT * FROM cases ORDER BY suite,idx"):
            prior = json.loads(raw)
            groups = defaultdict(lambda: defaultdict(dict))
            for scope, config, setting, diff in db.execute(
                "SELECT scope,config,setting,mismatches FROM trials WHERE suite=? AND idx=? AND notes=''", (suite, idx)
            ):
                groups[scope][setting][config] = diff
            variants = groups.pop("translator", {})
            translator = score(variants, prior, True)
            label, common, best = "unresolved", [], {}
            note = scope = ""
            if None in prior:
                note = "baseline skipped"
            if suite == "vtx_stream" and name.startswith("stride_") and not groups:
                note = "overlapping stream writes"
            if name.startswith("buffers_enable_"):
                note = "individual buffers only"
            elif groups and not any(key.startswith("R") for key in groups):
                scope, rows = next(iter(groups.items()))
                label, common, best = score(rows, prior, False)
                if scope == "raster" and label == "partial":
                    label = "unresolved"
                if scope == "image" and "1111" in name:
                    note = "constant swizzle"
                    label = "unresolved"
                groups.pop(scope)
            elif groups:
                note = "isolated vertex registers only"
            elif not note:
                note = "translator trials only" if variants else "no usable trial"
            if suite == "vtx_export" and idx in background:
                label = "background only"
            if not any(prior) and None not in prior:
                label = "baseline exact"
            components = {s: score(rows, [None] * len(prior), False) for s, rows in groups.items()}
            counts[suite][label] += 1
            categories[suite, category][label] += 1
            if label == "universal native":
                hits.append(
                    f"- {suite} `{name}` ({scope}) matched with " + " or ".join(f"`{setting}`" for setting in common)
                )
            writer.writerow(
                [
                    suite,
                    idx,
                    category,
                    name,
                    raw,
                    label,
                    scope,
                    json.dumps(common),
                    json.dumps(best),
                    json.dumps((translator[0].replace("native", "translator"), *translator[1:])),
                    json.dumps(components),
                    note,
                ]
            )
    labels = ["baseline exact", "background only", "universal native", "driver native", "partial", "unresolved"]
    lines = [
        "# Native probe coverage",
        "",
        "Exact matches cover the recorded inputs and named scope only. Driver native requires an exact "
        "setting per driver with no shared setting. Partial means fewer differing records on at least one "
        "driver than the baseline. Unresolved includes missing probes.",
        "",
        "Register and multi-buffer matches are separate in cases.csv. Translator alternatives can include "
        "software conversion. Background only means every run differs solely on untouched pixels.",
        "",
        "| Suite | " + " | ".join(labels) + " |",
        "|---|" + "---:|" * len(labels),
    ]
    for suite, count in [*counts.items(), ("Total", sum(counts.values(), Counter()))]:
        lines.append(f"| {suite} | " + " | ".join(str(count[k]) for k in labels) + " |")
    lines.extend(
        [
            "",
            "## Shared matches on previously differing or skipped fixtures",
            "",
            *hits,
            "",
            "Arithmetic captures test exported values only. Draws start after vertex byte-order conversion. "
            "A matching clip mask can produce an empty target. Validate new inputs before generalizing.",
            "",
            "## Categories",
            "",
            "| Suite | Category | " + " | ".join(labels) + " |",
            "|---|---|" + "---:|" * len(labels),
        ]
    )
    for (suite, category), count in sorted(categories.items()):
        lines.append(f"| {suite} | {category} | " + " | ".join(str(count[k]) for k in labels) + " |")
    (out / "coverage.md").write_text("\n".join(lines) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("base", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--report-only", action="store_true")
    args = parser.parse_args()
    db = sqlite3.connect(args.out / "equivalence.sqlite")
    if not args.report_only:
        collect(db, args.base.resolve(), args.out)
    report(db, args.base, args.out)
    db.close()


if __name__ == "__main__":
    main()
