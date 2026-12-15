"""Depth consumer controls and scoring."""

import csv
from pathlib import Path
import tempfile
import unittest

from check_depth_use import BLACK, WHITE, check_pairs, report, winners
from gen_depth_use import PIXELS, reference
from latte import f32


class DepthUseTest(unittest.TestCase):
    def test_comparison_pairs(self):
        check_pairs({(1, "lt"): False, (1, "le"): True})
        for missing in ("lt", "le"):
            with self.assertRaisesRegex(ValueError, "missing comparison"):
                check_pairs({(1, missing): False})
        with self.assertRaisesRegex(ValueError, "less passed"):
            check_pairs({(1, "lt"): True, (1, "le"): False})

    def test_separation_and_clipping(self):
        self.assertEqual(reference(f32(0.5), 0), (f32(0.5), "tie"))
        self.assertEqual(reference(f32(0.5), 1), (f32(0.5) + 1, "separated"))
        self.assertEqual(reference(f32(1), 16), (f32(1), "clamped tie"))
        self.assertEqual(reference(f32(2**-24), -16), (0, "clipped gap"))
        with self.assertRaises(ValueError):
            reference(f32(float("nan")), 1)

    def test_controls(self):
        meta = dict(name="control", source_index=-1, samples=[0] * 4, comparison="lt")
        target = (WHITE + BLACK * 3) * (PIXELS // 4)
        self.assertEqual(winners(meta, target), [True, False, False, False])
        meta["comparison"] = "le"
        with self.assertRaisesRegex(ValueError, "known depths"):
            winners(meta, target)
        meta["comparison"] = "always"
        with self.assertRaisesRegex(ValueError, "coverage"):
            winners(meta, target)
        with self.assertRaisesRegex(ValueError, "invalid color"):
            winners(meta, (0,) * (PIXELS * 4))

    def test_padding(self):
        meta = dict(name="test", source_index=0, samples=[0] * 3, comparison="lt")
        self.assertEqual(winners(meta, BLACK * PIXELS), [False] * 3)
        with self.assertRaisesRegex(ValueError, "inconsistent"):
            winners(meta, BLACK * (PIXELS - 1) + WHITE)

    def test_report_keeps_directions_and_offsets(self):
        key = ("alu", 1, "test", 17, 1, "separated", "d24s8", "lt")
        rows = [(key, "a", True, False), (key, "b", False, True), (key, "c", True, True)]
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "report"
            self.assertEqual(report(rows, out), 1)
            with (out / "depth.csv").open() as stream:
                data = list(csv.DictReader(stream))
            self.assertEqual([(r["lost_white"], r["gained_white"]) for r in data],
                             [("1", "0"), ("0", "1"), ("0", "0")])
            with (out / "differences.csv").open() as stream:
                self.assertEqual([r["word"] for r in csv.DictReader(stream)], ["17", "17"])


if __name__ == "__main__":
    unittest.main()
