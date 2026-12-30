#!/usr/bin/env python3
"""Run paired fresh and reused Mesa cache measurements against known result hashes."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import time

from stability import digest


def measure(args, name, emitter, number, state, cache):
    cfg = args.driver + "-" + emitter
    out = args.out / f"round-{number}" / state
    stem = out / cfg / name
    if stem.with_suffix(".log").exists():
        raise FileExistsError(stem)
    env = dict(
        os.environ,
        MESA_SHADER_CACHE_DIR=str(cache.resolve()),
        RECOMP_CONFORMANCE_PROFILE="1",
        RECOMP_LATTE_FRAME_STATS="1",
    )
    env.pop("RECOMP_CONFORMANCE_TIMINGS", None)
    if name in ("alu", "tex_address", "tex_filter", "tex_format", "tex_inst"):
        env["RECOMP_CONFORMANCE_TIMINGS"] = "1"
    cmd = [
        sys.executable,
        Path(__file__).with_name("run_host.py"),
        args.binary,
        args.console,
        out,
        "--console",
        args.console,
        "--driver",
        args.driver + "=" + args.icd,
        "--emitter",
        emitter,
        "--suite",
        name,
    ]
    start = time.monotonic_ns()
    subprocess.run(cmd, env=env, check=True, stdout=sys.stderr)
    elapsed = time.monotonic_ns() - start
    hashes = [digest(stem.with_suffix(ext)) for ext in (".result", ".notes")]
    if hashes != args.reference[cfg][name]:
        raise ValueError(f"{stem}: result or notes differ from the frozen run")
    print(
        json.dumps(dict(config=cfg, suite=name, round=number, cache=state, elapsed_ns=elapsed, hashes=hashes)),
        flush=True,
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("console", type=Path)
    parser.add_argument("reference", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("driver")
    parser.add_argument("icd")
    parser.add_argument("--suite", action="append")
    parser.add_argument("--rounds", type=int, default=3)
    args = parser.parse_args()
    args.reference = json.loads(args.reference.read_text())
    names = args.suite or sorted(args.reference[args.driver + "-direct"])
    if not names or args.rounds < 1:
        parser.error("need at least one suite and round")
    args.out.mkdir(parents=True)
    for number in range(1, args.rounds + 1):
        for name in names if number % 2 else reversed(names):
            emitters = ["direct", "shaderc"]
            if (names.index(name) + number) % 2 == 0:
                emitters.reverse()
            for emitter in emitters:
                cache = args.out / "caches" / str(number) / emitter / name
                cache.mkdir(parents=True)
                for state in ("fresh", "reused"):
                    measure(args, name, emitter, number, state, cache)


if __name__ == "__main__":
    main()
