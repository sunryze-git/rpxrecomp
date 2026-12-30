#!/usr/bin/env python3
"""Append observable consumers to arithmetic shaders from a frozen functional gate."""

import argparse
import csv
from dataclasses import replace
import json
from pathlib import Path
from tempfile import TemporaryDirectory

import gen_alu as alu
from holdout import arithmetic_cases
from latte import FMT_RGBA32F, FMT_RGBA32UI, f32, gpr, group, lit, op2, write_suite
from matrix import configurations


def vector(op, value=None, clamp=False):
    args = [] if value is None else [lit(0)]
    return group(
        *(op2(op, 0, k, gpr(0, k), *args, clamp=clamp) for k in range(4)), literals=[] if value is None else [value]
    )


def quantize(scale):
    # Clamp, scale, round to nearest even and return the integer code.
    return [vector(0x19, clamp=True), vector(0x02, f32(scale)), vector(0x13)] + [
        group(op2(0x6B, 0, k, gpr(0, k))) for k in range(4)
    ]


def consumers(case):
    if case.name in ("RECIP_UINT", "RECIP_INT"):
        return {"index8": [vector(0x30, 255)], "high16": [vector(0x71, 16)]}
    if case.out_format != FMT_RGBA32F and case.name not in (
        "PVPS masked",
        "CONST 252 and modifiers",
        "MULADD_IEEE_M2",
        "MULADD_IEEE_M4",
        "MULADD_IEEE_D2",
    ):
        raise ValueError(f"no consumer profile for {case.name}")
    half = f32(0.5)
    return {
        "color8": quantize(255),
        "depth24": quantize(16777215),
        "positive": [vector(0x0D, f32(0))],
        "alpha": [vector(0x0E, half)],
        "screen": [vector(0x02, half), vector(0x00, half)] + quantize(1920),
        "lighting": [vector(0x19, clamp=True), vector(0x02, f32(0.75)), vector(0x00, f32(0.125))] + quantize(255),
        "feedback": [vector(0x19, clamp=True)] + [vector(0x00, f32(1 / 256)) for _ in range(16)] + quantize(255),
    }


def sources():
    rng = alu.Rng(0x741C9215)
    for name, fill in (("alu", alu.main_suite), ("alu_gaps", alu.gap_suite)):
        b = alu.Builder(FMT_RGBA32F)
        fill(b)
        yield name, f"{name} v{alu.SUITE_VERSION}", b.blobs, b.cases
        blobs, cases, _ = arithmetic_cases(fill, rng)
        yield "holdout_" + name, name, blobs, cases


def selection(gate):
    with (gate / "cases.csv").open(newline="") as stream:
        scores = {}
        for row in csv.DictReader(stream):
            key = row["suite"], int(row["index"]), row["config"]
            if key in scores:
                raise ValueError(f"duplicate score {key}")
            scores[key] = row
    return scores


def generate(gate, out):
    scores = selection(gate)
    configs = configurations(cfg for _, _, cfg in scores)
    out.mkdir(parents=True)
    names = []
    for source, header, inputs, cases in sources():
        blobs = [blob for _, blob in inputs]
        with TemporaryDirectory() as tmp:
            path = Path(tmp) / "source.suite"
            crc = write_suite(path, header, blobs, cases)
            if path.read_bytes() != (gate / "inputs" / (source + ".suite")).read_bytes():
                raise ValueError(f"{source}: original programs or inputs changed")
        batches = {"use_": ([], []), "check_": ([], [])}
        for i, case in enumerate(cases):
            rows = [scores[source, i, cfg] for cfg in configs]
            if any(row["name"] != case.name for row in rows):
                raise ValueError(f"{source} {i}: case name changed")
            verdicts = {row["after"] for row in rows}
            if not verdicts <= {"Exact match", "Equivalent", "Mismatch"}:
                raise ValueError(f"{source} {i}: resolve blocked or review cases before selection")
            if case.name == "IDENTITY f32" or "Mismatch" in verdicts:
                probes, manifest = batches["use_"]
            elif case.out_format == FMT_RGBA32F:
                probes, manifest = batches["check_"]
            else:
                continue
            for profile, tail in {"raw": [], **consumers(case)}.items():
                name = f"{i} {profile} {case.name}"
                probes.append(
                    replace(
                        case, name=name, body=case.body + tail, out_format=FMT_RGBA32UI if tail else case.out_format
                    )
                )
                manifest.append(dict(name=name, source_index=i, operation=case.name, kind=profile))
        for prefix, (probes, manifest) in batches.items():
            if not probes:
                continue
            name = prefix + source
            names.append(name)
            checksum = write_suite(out / (name + ".suite"), name, blobs, probes)
            meta = dict(suite=name, crc=checksum, source=source, source_crc=crc, cases=manifest)
            (out / (name + ".json")).write_text(json.dumps(meta, indent=1) + "\n")
            print(f"{name}: {len(probes)} draws")
    (out / "run.txt").write_text("\n".join(names) + "\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("gate", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    generate(args.gate, args.out)
