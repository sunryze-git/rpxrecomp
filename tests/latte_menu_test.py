"""Cold-cache Menu regression. Requires the local real bundles, test NAND, bwrap and Pillow."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

from PIL import Image, ImageChops, ImageStat

import shot_diff


REPO = Path(__file__).resolve().parents[1]
FRAME = 3400

# Accepted per-screen and per-tile tolerances for Menu at frame 3400 (async vs sync).
# Measured run-to-run spread on RADV (2026-12-10 / 2026-12-12):
#   tv  (1280x720): animated plaza Miis and speech bubbles; mean_abs ~15-24, shift ~0.7-1.2.
#   drc (854x480):  static grid with subtle background animation; mean_abs ~0.00-0.08, shift <0.01.
#   drc app tiles:  40x40 interiors; static artwork with small subpixel/filter spread (channel_tol=4, <=1% px).
SCREEN_TOLERANCES = {
    "tv": (
        (1280, 720),
        shot_diff.Tolerance(channel_tol=8, max_diff_percent=70.0, max_mean_abs=30.0, max_mean_shift=8.0),
    ),
    "drc": ((854, 480), shot_diff.Tolerance(channel_tol=4, max_diff_percent=5.0, max_mean_abs=3.0, max_mean_shift=8.0)),
}
TILE_TOLERANCE = shot_diff.Tolerance(channel_tol=4, max_diff_percent=1.0, max_mean_abs=1.5, max_mean_shift=2.0)


def icons(image, reference=None):
    if image.size != (854, 480):
        raise ValueError(f"expected the 854x480 GamePad grid, got {image.size}")
    failures = []
    for row, y in enumerate((111, 227, 342), 1):
        for col, x in enumerate((175, 300, 425, 550, 675), 1):
            box = (x - 20, y - 20, x + 20, y + 20)
            tile = image.crop(box).convert("RGB")
            # The fixture has eight app icons and seven translucent empty slots.
            # An unpainted black slot can hide in an otherwise bright screen.
            red, green, blue = tile.split()
            maximum = ImageChops.lighter(red, ImageChops.lighter(green, blue))
            dark = sum(maximum.histogram()[:17]) / (tile.width * tile.height)
            if dark > 0.10:
                failures.append(f"row {row} col {col} ({dark:.1%} black)")
            elif row == 1 or (row == 2 and col <= 3):
                if max(ImageStat.Stat(tile).stddev) < 20:
                    failures.append(f"row {row} col {col} (missing app artwork)")
                elif reference is not None:
                    ok, stats = shot_diff.compare_images(reference, image, tol=TILE_TOLERANCE, box=box)
                    if not ok:
                        failures.append(f"row {row} col {col} ({stats.format_summary(TILE_TOLERANCE)})")
    if failures:
        raise ValueError("GamePad tile failures: " + ", ".join(failures))
    print("GamePad: all 15 tile interiors passed")


def compare_images(sync, candidate):
    errors = []
    for screen, (size, tol) in SCREEN_TOLERANCES.items():
        ref, got = (Image.open(p / f"shot_{screen}.png").convert("RGBA") for p in (sync, candidate))
        if ref.size != size or got.size != size:
            raise ValueError(f"{screen}: expected {size}, got {ref.size} and {got.size}")
        ok, stats = shot_diff.compare_images(ref, got, tol=tol)
        print(f"{screen}: {stats.format_summary(tol)}")
        if not ok:
            errors.append(f"{screen}: pixel comparison failed ({stats.format_summary(tol)})")
        if screen == "tv":
            # The ten rotating plaza icons have a white backing. An empty frame
            # or a black square can otherwise fit inside the full-screen tolerance.
            for x, y in (
                (72, 223),
                (282, 110),
                (512, 74),
                (763, 79),
                (996, 125),
                (1203, 238),
                (212, 399),
                (481, 466),
                (799, 474),
                (1057, 428),
            ):
                r, g, b, _ = got.crop((x - 48, y - 48, x + 48, y + 48)).split()
                minimum = ImageChops.darker(r, ImageChops.darker(g, b))
                if sum(minimum.histogram()[224:]) < 0.10 * 96 * 96:
                    errors.append(f"TV icon at ({x}, {y}) has no bright backing")
        else:
            try:
                icons(got, ref)
            except ValueError as e:
                errors.append(str(e))
    return errors


def compare(sync, asynchronous):
    errors = compare_images(sync, asynchronous)
    lines = (asynchronous / "log").read_text(errors="replace").splitlines()
    frames = [line for line in lines if "Latte frame " in line]
    if len(frames) != FRAME + 1 or f"Latte frame {FRAME} " not in frames[-1]:
        errors.append("missing frame statistics for the cold replay")
    if not any(re.search(r"(?:pending|deferred)=[1-9]", line) for line in frames):
        errors.append("the replay did not exercise asynchronous compilation")
    if any(re.search(r"disk=[1-9]", line) for line in frames):
        errors.append("the cold replay used a disk shader")
    if any(re.search(r"(?:programs|pipelines|deferred|pending)=[1-9]", line) for line in frames[-10:]):
        errors.append("new compilation was still active at capture")
    if errors:
        raise ValueError("\n".join(errors))


def default_nand():
    candidates = [
        REPO / "build/recomp-test/nand-test",
        Path(os.environ.get("XDG_DATA_HOME", Path.home() / ".local/share")) / "rpxrecomp/nand",
    ]
    for path in candidates:
        if path.is_dir():
            return path
    return candidates[0]


def capture(out, host, real, driver, sync, nand, frame_clock=True):
    out.mkdir()
    with tempfile.TemporaryDirectory(dir=out) as scratch:
        work = Path(scratch)
        (work / "latte").mkdir()
        subprocess.run(["cp", "-a", "--reflink=always", nand, work / "nand"], check=True)
        cmd = [
            "bwrap",
            "--unshare-net",
            "--unshare-pid",
            "--die-with-parent",
            "--ro-bind",
            "/",
            "/",
            "--dev",
            "/dev",
            "--proc",
            "/proc",
            "--tmpfs",
            "/tmp",
            "--tmpfs",
            "/run",
            "--dev-bind",
            "/dev/dri",
            "/dev/dri",
            "--bind",
            work,
            work,
            "--chdir",
            work,
            "--clearenv",
            "/usr/bin/env",
            "PATH=/usr/bin:/bin",
            "LANG=C",
            "DEBUGINFOD_URLS=",
            f"HOME={work}",
            f"XDG_RUNTIME_DIR={work}",
            f"XDG_CACHE_HOME={work}/mesa",
            f"RECOMP_LATTE_CACHE_DIR={work}/latte",
            "SDL_VIDEO_DRIVER=offscreen",
            "SDL_AUDIODRIVER=dummy",
            "RECOMP_NETWORK=0",
            "RECOMP_LATTE_FRAME_STATS=1",
            f"RECOMP_GX2_SHOT={FRAME}",
            "RECOMP_TAP=427,190,1500",
            "RECOMP_COLDBOOT_TITLE=0005001010040100",
            "RECOMP_SYSCONFIG=cafe.eula_version=0,0,0,255",
            f"RECOMP_ROOT={real}/root",
            f"RECOMP_BUNDLES={real}/bundles",
            f"RECOMP_IOSU={real}/iosu/iosu.so",
            f"RECOMP_NAND={work}/nand",
            f"RECOMP_CRASH_DIR={work}",
            f"RECOMP_SHOT_DIR={work}",
        ]
        if frame_clock:
            cmd.append("RECOMP_FRAME_CLOCK=1")
        if driver:
            cmd.append(f"VK_DRIVER_FILES={driver}")
        if sync:
            cmd.append("RECOMP_LATTE_SYNC_SHADERS=1")
        cmd.extend(["timeout", "-k", "5", "600", str(host)])
        with host.open("rb") as binary:
            digest = hashlib.file_digest(binary, "sha256").hexdigest()
        (out / "recipe.txt").write_text(shlex.join(map(str, cmd)) + f"\nhost_sha256={digest}\n")
        with (out / "log").open("w") as log:
            subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT, check=True)
        for name in ("shot_tv.png", "shot_drc.png"):
            shutil.copyfile(work / name, out / name)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest="command", required=True)
    run = sub.add_parser("run", help="capture both modes in a new output directory and compare")
    run.add_argument("out", type=Path)
    run.add_argument("--host", type=Path, default=REPO / "build/recomp/host/cafe")
    run.add_argument(
        "--runtime-tree",
        type=Path,
        default=REPO / "build/recomp",
        help="read-only tree containing root, bundles and iosu",
    )
    run.add_argument(
        "--nand",
        type=Path,
        default=default_nand(),
        help="source virtual NAND directory (copied with reflink, never modified)",
    )
    run.add_argument("--no-frame-clock", action="store_true", help="use wall clock instead of RECOMP_FRAME_CLOCK=1")
    run.add_argument("--driver", default=os.getenv("VK_DRIVER_FILES"), help="Vulkan ICD manifest")
    comp = sub.add_parser("compare", help="compare two existing capture directories")
    comp.add_argument("sync", type=Path)
    comp.add_argument("asynchronous", type=Path)
    quick = sub.add_parser("icons", help="check a captured first-page GamePad grid")
    quick.add_argument("image", type=Path)
    args = p.parse_args()
    if args.command == "icons":
        icons(Image.open(args.image))
    elif args.command == "compare":
        compare(args.sync, args.asynchronous)
    else:
        out = args.out.resolve()
        out.mkdir(parents=True)
        print(f"Captures: {out}", flush=True)
        for mode in ("async", "sync"):
            capture(
                out / mode,
                args.host.resolve(),
                args.runtime_tree.resolve(),
                args.driver,
                mode == "sync",
                args.nand.resolve(),
                frame_clock=not args.no_frame_clock,
            )
        compare(out / "sync", out / "async")


if __name__ == "__main__":
    sys.path.insert(0, str(REPO / "scripts"))
    import bench

    bench.enter()
    try:
        main()
    except ValueError as e:
        raise SystemExit(str(e))
