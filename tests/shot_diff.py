#!/usr/bin/env python3
"""Compare two screenshots with per-pixel channel and per-image tolerances.

Default mode requires exact RGB equality (channel_tol=0, max_diff_percent=0).
Exit status: 0 on pass, 1 when a threshold is exceeded, 2 on I/O or format error.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path
import sys
from typing import Optional

from PIL import Image, ImageChops, ImageStat


@dataclass(frozen=True)
class Tolerance:
    """Acceptance limits for comparing two images.

    A pixel counts as differing only when its largest per-channel absolute
    difference strictly exceeds `channel_tol`. Setting `channel_tol=0` and
    `max_diff_percent=0.0` requires exact equality on the compared channels.
    """

    channel_tol: int = 0
    max_diff_percent: float = 0.0
    max_mean_abs: Optional[float] = None
    max_mean_shift: Optional[float] = None
    include_alpha: bool = False


@dataclass(frozen=True)
class DiffStats:
    width: int
    height: int
    total_pixels: int
    diff_pixels: int
    diff_percent: float
    max_channel_diff: int
    mean_abs: float
    max_mean_shift: float

    def format_summary(self, tol: Tolerance) -> str:
        parts = [
            f"diff_px={self.diff_pixels}/{self.total_pixels} ({self.diff_percent:.4f}%/{tol.max_diff_percent:.4f}%)",
            f"max_ch={self.max_channel_diff} (tol={tol.channel_tol})",
            f"mean_abs={self.mean_abs:.4f}" + (
                f"/{tol.max_mean_abs:.4f}" if tol.max_mean_abs is not None else ""
            ),
            f"shift={self.max_mean_shift:.4f}" + (
                f"/{tol.max_mean_shift:.4f}" if tol.max_mean_shift is not None else ""
            ),
        ]
        return " ".join(parts)


def _pixel_max_channel(diff: Image.Image) -> Image.Image:
    bands = diff.split()
    peak = bands[0]
    for band in bands[1:]:
        peak = ImageChops.lighter(peak, band)
    return peak


def compare_images(
    expected: Image.Image,
    actual: Image.Image,
    tol: Tolerance = Tolerance(),
    box: Optional[tuple[int, int, int, int]] = None,
    diff_out: Optional[Path] = None,
) -> tuple[bool, DiffStats]:
    if not (0 <= tol.channel_tol <= 255):
        raise ValueError(f"channel_tol must be in 0..255, got {tol.channel_tol}")
    if not (0.0 <= tol.max_diff_percent <= 100.0):
        raise ValueError(f"max_diff_percent must be in 0..100, got {tol.max_diff_percent}")

    mode = "RGBA" if tol.include_alpha else "RGB"
    ref = expected.convert(mode)
    got = actual.convert(mode)
    if ref.size != got.size:
        raise ValueError(f"dimensions differ: {ref.size} vs {got.size}")
    if box is not None:
        ref = ref.crop(box)
        got = got.crop(box)

    width, height = ref.size
    total_pixels = width * height
    if total_pixels == 0:
        raise ValueError("empty image or crop box")

    diff = ImageChops.difference(ref, got)
    if diff_out is not None:
        diff_out.parent.mkdir(parents=True, exist_ok=True)
        diff.save(diff_out)

    peak = _pixel_max_channel(diff)
    hist = peak.histogram()
    diff_pixels = sum(hist[tol.channel_tol + 1 :])
    diff_percent = 100.0 * diff_pixels / total_pixels
    max_channel_diff = int(peak.getextrema()[1])

    diff_means = ImageStat.Stat(diff).mean
    mean_abs = sum(diff_means) / len(diff_means)

    ref_means = ImageStat.Stat(ref).mean
    got_means = ImageStat.Stat(got).mean
    max_mean_shift = max(abs(a - b) for a, b in zip(ref_means, got_means))

    stats = DiffStats(
        width=width,
        height=height,
        total_pixels=total_pixels,
        diff_pixels=diff_pixels,
        diff_percent=diff_percent,
        max_channel_diff=max_channel_diff,
        mean_abs=mean_abs,
        max_mean_shift=max_mean_shift,
    )

    ok = diff_percent <= tol.max_diff_percent
    if tol.max_mean_abs is not None and mean_abs > tol.max_mean_abs:
        ok = False
    if tol.max_mean_shift is not None and max_mean_shift > tol.max_mean_shift:
        ok = False
    return ok, stats


def compare_files(
    expected_path: Path,
    actual_path: Path,
    tol: Tolerance = Tolerance(),
    box: Optional[tuple[int, int, int, int]] = None,
    diff_out: Optional[Path] = None,
) -> tuple[bool, DiffStats]:
    with Image.open(expected_path) as expected, Image.open(actual_path) as actual:
        return compare_images(expected, actual, tol=tol, box=box, diff_out=diff_out)


def _parse_box(text: str) -> tuple[int, int, int, int]:
    parts = [int(p.strip()) for p in text.split(",")]
    if len(parts) != 4 or parts[2] <= parts[0] or parts[3] <= parts[1]:
        raise argparse.ArgumentTypeError("box must be x0,y0,x1,y1 with x1>x0 and y1>y0")
    return (parts[0], parts[1], parts[2], parts[3])


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("expected", type=Path)
    parser.add_argument("actual", type=Path)
    parser.add_argument("--channel-tol", type=int, default=0, help="per-channel pixel delta allowed (0..255)")
    parser.add_argument("--max-diff-percent", type=float, default=0.0, help="max percent of pixels exceeding --channel-tol")
    parser.add_argument("--max-mean-abs", type=float, default=None, help="max mean absolute channel difference")
    parser.add_argument("--max-mean-shift", type=float, default=None, help="max shift of any channel mean")
    parser.add_argument("--include-alpha", action="store_true", help="compare alpha in addition to RGB")
    parser.add_argument("--box", type=_parse_box, default=None, help="sub-rectangle x0,y0,x1,y1")
    parser.add_argument("--diff-out", type=Path, default=None, help="save absolute difference PNG here")
    args = parser.parse_args(argv)

    tol = Tolerance(
        channel_tol=args.channel_tol,
        max_diff_percent=args.max_diff_percent,
        max_mean_abs=args.max_mean_abs,
        max_mean_shift=args.max_mean_shift,
        include_alpha=args.include_alpha,
    )
    try:
        ok, stats = compare_files(args.expected, args.actual, tol=tol, box=args.box, diff_out=args.diff_out)
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    verdict = "PASS" if ok else "FAIL"
    print(f"{verdict} {stats.format_summary(tol)}")
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
