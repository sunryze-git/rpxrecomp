#!/usr/bin/env python3
"""Renderer regression gate for Menu and Mario Kart 8.

Boots Menu and MK8 sequentially and offline for fixed frame counts with the frame-locked clock
(RECOMP_FRAME_CLOCK=1) and RECOMP_LATTE_FRAME_STATS=1, captures TV and GamePad PNGs,
compares them against a baseline directory with tolerance image diff, and prints a
one-line verdict plus per-frame CPU and GPU timings.

Skips cleanly (exit 0) when the host binary, bundles, IOSU, or virtual NAND are absent.
"""

import argparse
from dataclasses import dataclass
from datetime import datetime
import json
import math
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "tests"))
import shot_diff  # noqa: E402


@dataclass(frozen=True)
class TitleSpec:
    name: str
    bundle_rel: str
    frame: int
    timeout_sec: int
    tolerances: dict[str, shot_diff.Tolerance]


# Accepted tolerances derived from five RECOMP_FRAME_CLOCK=1 runs on RADV under varying host load
# (2026-12-12). WaraWara Plaza (menu/tv) can select different camera zoom presets across boots
# (measured 0.12%-83.35% px at tol=8, mean_abs 0.05-16.15, shift 0.00-8.77), while menu/drc is a
# steady icon grid with subtle floating background bubbles (0.00%-4.62% px at tol=4, mean_abs
# 0.00-0.52, shift 0.00-0.04). MK8 frame 360 has 1-2 frame phase jitter on animated title overlays:
#   mk8/tv  (1280x720): 6.60%-18.85% px at tol=8, mean_abs 1.13-4.10, shift 0.69-3.82
#   mk8/drc (854x480):  12.67%-24.96% px at tol=8, mean_abs 1.78-6.26, shift 1.54-7.95
TITLES: dict[str, TitleSpec] = {
    "menu": TitleSpec(
        name="menu",
        bundle_rel="menu/men.so",
        frame=250,
        timeout_sec=120,
        tolerances={
            "tv": shot_diff.Tolerance(channel_tol=8, max_diff_percent=90.0, max_mean_abs=25.0, max_mean_shift=15.0),
            "drc": shot_diff.Tolerance(channel_tol=4, max_diff_percent=8.0, max_mean_abs=1.5, max_mean_shift=1.0),
        },
    ),
    "mk8": TitleSpec(
        name="mk8",
        bundle_rel="mk8/Turbo.so",
        frame=360,
        timeout_sec=180,
        tolerances={
            "tv": shot_diff.Tolerance(channel_tol=8, max_diff_percent=30.0, max_mean_abs=8.0, max_mean_shift=8.0),
            "drc": shot_diff.Tolerance(channel_tol=8, max_diff_percent=35.0, max_mean_abs=10.0, max_mean_shift=12.0),
        },
    ),
}

FRAME_STAT_RE = re.compile(
    r"Latte frame\s+(?P<frame>\d+)\s+"
    r"draws=(?P<draws>\d+)\s+"
    r"interval=(?P<interval>[0-9.]+)\s+"
    r"cpu=(?P<cpu>[0-9.]+)\s+"
    r"draw=(?P<draw>[0-9.]+)"
    r"(?:\s+gpu=(?P<gpu>[0-9.]+))?"
)


@dataclass(frozen=True)
class FrameTimingSummary:
    frames: int
    cpu_median_ms: float
    cpu_p95_ms: float
    cpu_mean_ms: float
    gpu_median_ms: float
    gpu_p95_ms: float
    gpu_mean_ms: float
    has_gpu: bool

    def to_dict(self) -> dict:
        return {
            "frames": self.frames,
            "cpu_median_ms": round(self.cpu_median_ms, 4),
            "cpu_p95_ms": round(self.cpu_p95_ms, 4),
            "cpu_mean_ms": round(self.cpu_mean_ms, 4),
            "gpu_median_ms": round(self.gpu_median_ms, 4),
            "gpu_p95_ms": round(self.gpu_p95_ms, 4),
            "gpu_mean_ms": round(self.gpu_mean_ms, 4),
            "has_gpu": self.has_gpu,
        }


def percentile(values: list[float], pct: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = min(len(ordered) - 1, max(0, math.ceil(len(ordered) * pct / 100.0) - 1))
    return ordered[idx]


def parse_frame_stats(text: str) -> FrameTimingSummary:
    cpu_vals: list[float] = []
    gpu_vals: list[float] = []
    has_gpu = False
    for line in text.splitlines():
        m = FRAME_STAT_RE.search(line)
        if not m:
            continue
        frame = int(m.group("frame"))
        if frame == 0:
            continue
        cpu_vals.append(float(m.group("cpu")))
        if m.group("gpu") is not None:
            has_gpu = True
            gpu_vals.append(float(m.group("gpu")))
    if not cpu_vals:
        return FrameTimingSummary(0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, False)
    return FrameTimingSummary(
        frames=len(cpu_vals),
        cpu_median_ms=statistics.median(cpu_vals),
        cpu_p95_ms=percentile(cpu_vals, 95.0),
        cpu_mean_ms=statistics.fmean(cpu_vals),
        gpu_median_ms=statistics.median(gpu_vals) if gpu_vals else 0.0,
        gpu_p95_ms=percentile(gpu_vals, 95.0) if gpu_vals else 0.0,
        gpu_mean_ms=statistics.fmean(gpu_vals) if gpu_vals else 0.0,
        has_gpu=has_gpu,
    )


def default_nand() -> Path:
    if env := os.getenv("RECOMP_NAND"):
        return Path(env)
    data = Path(os.getenv("XDG_DATA_HOME", Path.home() / ".local/share"))
    return data / "rpxrecomp/nand"


def check_prerequisites(
    host: Path,
    bundles_dir: Path,
    iosu_so: Path,
    root_dir: Path,
    nand_dir: Path,
    selected: list[TitleSpec],
) -> list[str]:
    missing: list[str] = []
    if not host.is_file():
        missing.append(f"host binary ({host})")
    if not iosu_so.is_file():
        missing.append(f"iosu ({iosu_so})")
    if not root_dir.is_dir():
        missing.append(f"root dir ({root_dir})")
    if not nand_dir.is_dir() or not (nand_dir / "mlc").is_dir():
        missing.append(f"virtual NAND ({nand_dir})")
    for spec in selected:
        bundle = bundles_dir / spec.bundle_rel
        if not bundle.is_file():
            missing.append(f"{spec.name} bundle ({bundle})")
    return missing


def copy_nand_reflink(src: Path, dst: Path) -> None:
    try:
        subprocess.run(["cp", "-a", "--reflink=always", str(src), str(dst)], check=True)
    except subprocess.CalledProcessError:
        if dst.exists():
            shutil.rmtree(dst)
        subprocess.run(["cp", "-a", "--reflink=auto", str(src), str(dst)], check=True)


def run_title(
    spec: TitleSpec,
    out_dir: Path,
    host: Path,
    bundles_dir: Path,
    iosu_so: Path,
    root_dir: Path,
    nand_dir: Path,
    use_shell: bool,
    timeout_override: int | None,
) -> FrameTimingSummary:
    title_out = out_dir / spec.name
    title_out.mkdir(parents=True, exist_ok=True)
    bundle = bundles_dir / spec.bundle_rel
    timeout_sec = timeout_override if timeout_override is not None else spec.timeout_sec

    with tempfile.TemporaryDirectory(prefix=f"gate-{spec.name}-", dir=title_out) as scratch:
        work = Path(scratch)
        nand_copy = work / "nand"
        copy_nand_reflink(nand_dir, nand_copy)

        env = os.environ.copy()
        env.update(
            {
                "SDL_VIDEO_DRIVER": "offscreen",
                "SDL_AUDIODRIVER": "dummy",
                "CAFE_UI": "sdl",
                # Online, Menu opens on first-connection prompts instead of the plaza.
                "RECOMP_NETWORK": "0",
                "RECOMP_NAND": str(nand_copy),
                "RECOMP_ROOT": str(root_dir),
                "RECOMP_IOSU": str(iosu_so),
                "RECOMP_BUNDLES": str(bundles_dir),
                "RECOMP_FRAME_CLOCK": "1",
                "RECOMP_LATTE_FRAME_STATS": "1",
                "RECOMP_GX2_SHOT": str(spec.frame),
                "RECOMP_SHOT_DIR": str(title_out),
                "RECOMP_CRASH_DIR": str(title_out),
                "RECOMP_IOSU_LOG": str(title_out / "iosu.log"),
            }
        )
        cmd: list[str] = ["timeout", "-k", "5", str(timeout_sec)]
        if use_shell and not os.getenv("IN_NIX_SHELL"):
            cmd.append(str(REPO / "scripts/shell.sh"))
        cmd.extend([str(host), str(bundle)])

        stderr_path = title_out / "stderr.log"
        stdout_path = title_out / "stdout.log"
        with stdout_path.open("w") as out_f, stderr_path.open("w") as err_f:
            proc = subprocess.run(cmd, env=env, stdout=out_f, stderr=err_f)
        if proc.returncode != 0:
            tail = stderr_path.read_text(errors="replace").splitlines()[-10:]
            raise RuntimeError(
                f"{spec.name} exited with code {proc.returncode}: " + " | ".join(tail[-3:])
            )

    for screen in ("tv", "drc"):
        shot = title_out / f"shot_{screen}.png"
        if not shot.is_file():
            raise RuntimeError(f"{spec.name} did not produce {shot}")

    stats = parse_frame_stats((title_out / "stderr.log").read_text(errors="replace"))
    (title_out / "stats.json").write_text(json.dumps(stats.to_dict(), indent=2) + "\n")
    return stats


def compare_title(
    spec: TitleSpec,
    baseline_dir: Path,
    candidate_dir: Path,
) -> tuple[bool, list[str]]:
    ok_all = True
    details: list[str] = []
    for screen, tol in spec.tolerances.items():
        ref = baseline_dir / spec.name / f"shot_{screen}.png"
        cand = candidate_dir / spec.name / f"shot_{screen}.png"
        if not ref.is_file():
            ok_all = False
            details.append(f"{spec.name}/{screen}: missing baseline {ref}")
            continue
        if not cand.is_file():
            ok_all = False
            details.append(f"{spec.name}/{screen}: missing capture {cand}")
            continue
        diff_out = candidate_dir / spec.name / f"diff_{screen}.png"
        try:
            ok, stats = shot_diff.compare_files(ref, cand, tol=tol, diff_out=None)
            if not ok:
                ok_all = False
                shot_diff.compare_files(ref, cand, tol=tol, diff_out=diff_out)
            verdict = "PASS" if ok else "FAIL"
            details.append(f"{spec.name}/{screen}: {verdict} {stats.format_summary(tol)}")
        except (OSError, ValueError) as exc:
            ok_all = False
            details.append(f"{spec.name}/{screen}: ERROR {exc}")
    return ok_all, details


def format_timing(stats: FrameTimingSummary) -> str:
    gpu_part = f"gpu={stats.gpu_median_ms:.2f}ms(p95={stats.gpu_p95_ms:.2f})" if stats.has_gpu else "gpu=n/a"
    return f"cpu={stats.cpu_median_ms:.2f}ms(p95={stats.cpu_p95_ms:.2f}) {gpu_part} n={stats.frames}"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--baseline", type=Path, help="baseline directory to compare against")
    mode.add_argument("--record", type=Path, help="capture a new baseline into this directory")
    parser.add_argument("--out", type=Path, help="output directory for captures and logs")
    parser.add_argument("--titles", default="menu,mk8", help="comma-separated list of titles (default: menu,mk8)")
    parser.add_argument("--host", type=Path, default=REPO / "build/recomp/host/cafe")
    parser.add_argument("--bundles", type=Path, default=REPO / "build/recomp/bundles")
    parser.add_argument("--iosu", type=Path, default=REPO / "build/recomp/iosu/iosu.so")
    parser.add_argument("--root", type=Path, default=REPO / "build/recomp/root")
    parser.add_argument("--nand", type=Path, default=default_nand())
    parser.add_argument("--timeout", type=int, default=None, help="override per-title timeout in seconds")
    parser.add_argument("--no-shell", action="store_true", help="do not wrap cafe with scripts/shell.sh")
    parser.add_argument(
        "--strict",
        action="store_true",
        help="fail instead of exiting 0 when prerequisites are missing or --baseline/--record is omitted",
    )
    args = parser.parse_args(argv)

    if args.strict and not (args.baseline or args.record):
        print("RENDER GATE: FAIL (strict: --baseline or --record required)")
        return 2

    names = [name.strip() for name in args.titles.split(",") if name.strip()]
    if not names:
        print(f"RENDER GATE: FAIL (empty --titles; expected one of {', '.join(TITLES)})")
        return 2
    selected: list[TitleSpec] = []
    for name in names:
        if name not in TITLES:
            print(f"RENDER GATE: FAIL (unknown title {name!r}; expected one of {', '.join(TITLES)})")
            return 2
        selected.append(TITLES[name])

    missing = check_prerequisites(args.host, args.bundles, args.iosu, args.root, args.nand, selected)
    if missing:
        if args.strict:
            print("RENDER GATE: FAIL (strict: missing " + ", ".join(missing) + ")")
            return 1
        print("RENDER GATE: SKIP (missing " + ", ".join(missing) + ")")
        return 0

    if args.record:
        out_dir = args.record
    elif args.out:
        out_dir = args.out
    else:
        stamp = datetime.now().strftime("%Y%m%d-%H%M%S")
        out_dir = REPO / "build/scratch/render-gate" / stamp
    out_dir.mkdir(parents=True, exist_ok=True)

    timings: dict[str, FrameTimingSummary] = {}
    failed_titles: list[str] = []

    for spec in selected:
        try:
            stats = run_title(
                spec=spec,
                out_dir=out_dir,
                host=args.host,
                bundles_dir=args.bundles,
                iosu_so=args.iosu,
                root_dir=args.root,
                nand_dir=args.nand,
                use_shell=not args.no_shell,
                timeout_override=args.timeout,
            )
            timings[spec.name] = stats
            print(f"[{spec.name}] frame={spec.frame} {format_timing(stats)}")
        except Exception as exc:
            failed_titles.append(f"{spec.name}(run)")
            print(f"[{spec.name}] ERROR: {exc}")

        if args.baseline and spec.name in timings:
            ok, details = compare_title(spec, args.baseline, out_dir)
            for line in details:
                print(f"  {line}")
            if not ok:
                failed_titles.append(f"{spec.name}(diff)")

    timing_summary = " | ".join(
        f"{name} {format_timing(timings[name])}" for name in names if name in timings
    )
    if failed_titles:
        print(f"RENDER GATE: FAIL ({', '.join(failed_titles)}) | {timing_summary}")
        return 1
    if args.record:
        print(f"RENDER GATE: RECORDED ({out_dir}) | {timing_summary}")
        return 0
    if args.baseline:
        print(f"RENDER GATE: PASS | {timing_summary}")
        return 0
    print(f"RENDER GATE: CAPTURED ({out_dir}, no --baseline given) | {timing_summary}")
    return 0


if __name__ == "__main__":
    import bench
    bench.enter()
    raise SystemExit(main())
