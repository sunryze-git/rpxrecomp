#!/usr/bin/env python3
"""Quick Linux experiment, one process per run. See docs/spikes.md."""
import argparse
import json
import os
from pathlib import Path
import re
import shlex
import signal
import subprocess
import sys
import tempfile
import threading
import time

import bench


def build(command, bundle):
    start = time.monotonic()
    with subprocess.Popen(shlex.split(command), stdout=sys.stderr) as proc:
        _, status, usage = os.wait4(proc.pid, 0)
        proc.returncode = os.waitstatus_to_exitcode(status)
        if proc.returncode:
            raise SystemExit(f"build exited {proc.returncode}: {command}")
    wall = time.monotonic() - start
    sections = subprocess.check_output(["size", "-A", bundle], text=True)
    return dict(seconds=round(wall, 3), max_child_rss_kib=usage.ru_maxrss,
                bytes=bundle.stat().st_size, text_bytes=int(
                    re.search(r"^\.text\s+(\d+)", sections, re.M)[1]))


def phase(rows):
    if not rows:
        return None
    out = {"frames": len(rows), "cold_stages": sum(int(r["stages"]) for r in rows)}
    for key in ("interval", "guest", "cpu", "gpu", "present", "vsync", "wait", "shader_wait"):
        values = [float(r[key]) for r in rows if key != "gpu" or int(r["gpu_batches"])]
        name = {"cpu": "cp", "wait": "recorder_wait"}.get(key, key)
        out[name + "_ms"] = round(sum(values) / len(values), 3) if values else None
    out["wakes_per_frame"] = round(sum(int(r["wakes"]) for r in rows) / len(rows), 3)
    for key, name in (("handovers", "handovers_per_frame"), ("process", "process_ms")):
        if key in rows[0]:
            out[name] = round(sum(float(r[key]) for r in rows) / len(rows), 3)
    out["gpu_frames"] = sum(int(r["gpu_batches"]) > 0 for r in rows)
    return out


def run(args, cache):
    rows = []
    start = time.monotonic()
    command = [*shlex.split(args.target), str(args.host), str(args.bundle)]
    env = dict(os.environ, RECOMP_LATTE_FRAME_STATS="1")
    if args.cold:
        env["RECOMP_LATTE_CACHE_DIR"] = cache
    with subprocess.Popen(command, env=env,
                          stderr=subprocess.PIPE, stdout=sys.stderr, text=True,
                          errors="replace", start_new_session=True) as proc:
        def read():
            for line in proc.stderr:
                if "Latte frame " in line:
                    row = dict(re.findall(r"(\w+)=([\d.]+)", line))
                    if "wakes" in row:
                        rows.append((time.monotonic() - start, row))
                elif args.verbose:
                    sys.stderr.write(line)

        reader = threading.Thread(target=read, daemon=True)
        reader.start()
        try:
            proc.wait(timeout=args.seconds)
            if proc.returncode:
                raise SystemExit(f"host exited {proc.returncode}, retry with --verbose")
        except subprocess.TimeoutExpired:
            pass  # Reaching the requested sampling deadline is normal.
        finally:
            if proc.poll() is None:
                os.killpg(proc.pid, signal.SIGTERM)
                try:
                    proc.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
            reader.join(timeout=2)
    if not rows:
        raise SystemExit("no timeline frames, check host build or retry with --verbose")
    # First flip has no preceding interval.
    return dict(first_flip_s=round(rows[0][0], 3), loading_window_s=round(min(args.loading, rows[-1][0]), 3),
                startup_stages=int(rows[0][1]["stages"]),
                loading=phase([r for t, r in rows[1:] if t < args.loading]),
                steady=phase([r for t, r in rows[1:] if t >= args.loading]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bundle", type=Path, help="path to the generated .so")
    parser.add_argument("--host", type=Path, default=Path("build/recomp/host/cafe"))
    parser.add_argument("--clean", help="full build command, e.g. 'make -B -C out/build -j8 ../set.so'")
    parser.add_argument("--incremental", help="incremental build command")
    parser.add_argument("--target", default="", help="command prefix, e.g. 'env DRI_PRIME=1'")
    parser.add_argument("--loading", type=float, default=5)
    parser.add_argument("--seconds", type=float, default=20)
    parser.add_argument("--runs", type=int, default=1, help="0 for build only")
    parser.add_argument("--cold", action="store_true", help="fresh Latte shader cache per run")
    parser.add_argument("--verbose", action="store_true")
    args = parser.parse_args()
    if args.runs < 0 or not 0 <= args.loading < args.seconds:
        parser.error("require runs >= 0 and 0 <= loading < seconds")
    for name in ("clean", "incremental"):
        if command := getattr(args, name):
            print(json.dumps({name: build(command, args.bundle)}), flush=True)
    for _ in range(args.runs):
        with tempfile.TemporaryDirectory() as cache:
            print(json.dumps(run(args, cache)), flush=True)


if __name__ == "__main__":
    bench.enter(timed=True)
    main()
