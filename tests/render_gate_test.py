"""Unit tests for scripts/render-gate.py (stats parsing, clean skip, and tolerance comparison)."""

import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from PIL import Image

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "scripts/render-gate.py"


def load_gate():
    spec = importlib.util.spec_from_file_location("render_gate", SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    sys.modules["render_gate"] = mod
    spec.loader.exec_module(mod)
    return mod


GATE = load_gate()


def write_png(path: Path, size: tuple[int, int], color: tuple[int, int, int]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    Image.new("RGB", size, color).save(path)


class RenderGateTest(unittest.TestCase):
    def test_parse_frame_stats_with_gpu(self) -> None:
        log = "\n".join(
            [
                "[host] Latte frame 0 draws=1 interval=0.000 cpu=9.999 draw=1.000 gpu=9.999 programs=0",
                "[host] Latte frame 1 draws=10 interval=16.600 cpu=1.000 draw=0.500 gpu=0.400 programs=0",
                "[host] Latte frame 2 draws=12 interval=16.700 cpu=2.000 draw=0.800 gpu=0.600 programs=0",
                "[host] Latte frame 3 draws=15 interval=16.500 cpu=3.000 draw=1.200 gpu=0.800 programs=0",
            ]
        )
        summary = GATE.parse_frame_stats(log)
        self.assertEqual(summary.frames, 3)
        self.assertTrue(summary.has_gpu)
        self.assertAlmostEqual(summary.cpu_median_ms, 2.0, places=4)
        self.assertAlmostEqual(summary.cpu_mean_ms, 2.0, places=4)
        self.assertAlmostEqual(summary.gpu_median_ms, 0.6, places=4)
        self.assertAlmostEqual(summary.gpu_p95_ms, 0.8, places=4)

    def test_parse_frame_stats_without_gpu(self) -> None:
        log = "[host] Latte frame 5 draws=4 interval=16.0 cpu=1.250 draw=0.500 programs=0\n"
        summary = GATE.parse_frame_stats(log)
        self.assertEqual(summary.frames, 1)
        self.assertFalse(summary.has_gpu)
        self.assertAlmostEqual(summary.cpu_median_ms, 1.25, places=4)
        self.assertEqual(summary.gpu_median_ms, 0.0)

    def test_skips_cleanly_when_assets_absent(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            missing = Path(td) / "absent"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--host",
                    str(missing / "cafe"),
                    "--bundles",
                    str(missing / "bundles"),
                    "--iosu",
                    str(missing / "iosu.so"),
                    "--root",
                    str(missing / "root"),
                    "--nand",
                    str(missing / "nand"),
                    "--baseline",
                    str(missing / "base"),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("RENDER GATE: SKIP", proc.stdout)

    def test_compare_title_pass_and_fail(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base = Path(td) / "base"
            cand = Path(td) / "cand"
            write_png(base / "menu/shot_tv.png", (64, 36), (100, 120, 140))
            write_png(base / "menu/shot_drc.png", (64, 36), (40, 80, 120))
            write_png(cand / "menu/shot_tv.png", (64, 36), (100, 120, 140))
            write_png(cand / "menu/shot_drc.png", (64, 36), (40, 80, 120))

            ok, details = GATE.compare_title(GATE.TITLES["menu"], base, cand)
            self.assertTrue(ok, details)

            # Corrupt DRC beyond Menu DRC tolerance (channel_tol=4, max_diff_percent=8.0).
            write_png(cand / "menu/shot_drc.png", (64, 36), (60, 80, 120))
            ok, details = GATE.compare_title(GATE.TITLES["menu"], base, cand)
            self.assertFalse(ok, details)
            self.assertTrue((cand / "menu/diff_drc.png").is_file())

            # Dimension mismatch reports an error instead of crashing with an unhandled exception.
            write_png(cand / "menu/shot_drc.png", (32, 18), (40, 80, 120))
            ok, details = GATE.compare_title(GATE.TITLES["menu"], base, cand)
            self.assertFalse(ok, details)
            self.assertTrue(any("ERROR" in line for line in details), details)

    def test_rejects_empty_titles_argument(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(SCRIPT), "--titles", ","],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("RENDER GATE: FAIL", proc.stdout)

    def test_strict_fails_when_assets_absent(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            missing = Path(td) / "absent"
            proc = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--strict",
                    "--host",
                    str(missing / "cafe"),
                    "--bundles",
                    str(missing / "bundles"),
                    "--iosu",
                    str(missing / "iosu.so"),
                    "--root",
                    str(missing / "root"),
                    "--nand",
                    str(missing / "nand"),
                    "--baseline",
                    str(missing / "base"),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
            self.assertIn("RENDER GATE: FAIL (strict: missing", proc.stdout)

    def test_strict_requires_baseline_or_record(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(SCRIPT), "--strict"],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
        self.assertIn("RENDER GATE: FAIL (strict: --baseline or --record required)", proc.stdout)


if __name__ == "__main__":
    unittest.main()
