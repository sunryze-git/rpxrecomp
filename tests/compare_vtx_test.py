"""Unit tests for conformance/compare_vtx.py."""

from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "conformance"))
from compare_vtx import compare_case  # noqa: E402
from latte import SENTINEL  # noqa: E402

S = SENTINEL


def target_case(console, host):
    return compare_case({"readbacks": []}, {"regions": []},
                        {"width": 2, "target": console, "readback": b""},
                        {"target": host, "readback": b""})


class TargetPixels(unittest.TestCase):
    def test_untouched_pixel_is_not_counted(self):
        diffs, _, background = target_case([S, S, S, S, 1, 2, 3, 4], [0, 0, 0, 0, 1, 2, 3, 4])
        self.assertEqual((diffs, background), ([], 1))

    def test_partly_written_pixel_counts_every_word(self):
        diffs, _, background = target_case([S, 5, S, S, 1, 2, 3, 4], [0, 5, 0, 0, 1, 2, 3, 4])
        self.assertEqual(background, 0)
        self.assertEqual([d[0] for d in diffs], ["pixel (0, 0).x", "pixel (0, 0).z", "pixel (0, 0).w"])


if __name__ == "__main__":
    unittest.main()
