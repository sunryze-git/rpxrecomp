"""Synthetic checks for the functional regression report."""

import csv
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from functional_report import FIELDS, write_report


def row(**overrides):
    value = dict(config="vk-native", suite="alu", index=2, category="float",
                 name="less <x>", before="Mismatch", after="Equivalent", state="improved",
                 fixed_samples=2, lost_samples=0, changed_misses=1, new_notes=0)
    value.update(overrides)
    return value


class FunctionalReportTest(unittest.TestCase):
    def test_writes_csv_html_and_worst_verdict(self):
        with tempfile.TemporaryDirectory() as temp:
            write_report(Path(temp), [row(), row(config="other", after="Blocked", fixed_samples=1,
                                                 lost_samples=3, new_notes=1)], False, [("unstable", 4)])
            with (Path(temp) / "cases.csv").open(newline="", encoding="utf-8") as stream:
                result = list(csv.DictReader(stream))
            self.assertEqual(list(result[0]), FIELDS)
            self.assertEqual(len(result), 2)
            page = (Path(temp) / "progress.html").read_text(encoding="utf-8")
            self.assertIn("Worst verdict per case", page)
            self.assertIn("1 cases", page)
            self.assertIn("Partial coverage", page)
            self.assertIn("Excluded unstable:4", page)
            self.assertIn("Functional gains: 0", page)
            self.assertIn("Functional gains", page)
            self.assertIn("Functional losses", page)
            self.assertIn("Changed misses for review", page)
            self.assertIn("Blocked", page)
            self.assertIn("&lt;x&gt;", page)
            self.assertNotIn("less <x>", page)
            self.assertIn("<script>", page)

    def test_complete_and_sample_counts_are_independent(self):
        with tempfile.TemporaryDirectory() as temp:
            write_report(Path(temp), [row(after="Exact match", fixed_samples=4,
                                          lost_samples=2, changed_misses=3)], True)
            page = (Path(temp) / "progress.html").read_text(encoding="utf-8")
            self.assertIn("Complete for the selected configurations and suites", page)
            self.assertIn("<strong>4</strong>", page)
            self.assertIn("<strong>2</strong>", page)
            self.assertIn("<strong>3</strong>", page)

    def test_rejects_unknown_verdict(self):
        with tempfile.TemporaryDirectory() as temp:
            with self.assertRaisesRegex(ValueError, "unknown after verdict"):
                write_report(Path(temp), [row(after="unknown")], True)

    def test_hardware_pass_and_software_diagnostics(self):
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            rows = [row(config="radv_direct", after="Exact match"), row(config="turnip_shaderc"),
                    row(config="anv_direct", index=3, after="Exact match"),
                    row(config="lavapipe_direct", after="Blocked", lost_samples=500)]
            write_report(folder, rows, True)
            with (folder / "cases.csv").open(newline="") as stream:
                self.assertEqual([r["after"] for r in csv.DictReader(stream)], [r["after"] for r in rows])
            headline, diagnostic = (folder / "progress.html").read_text().split("<h2>Software diagnostics</h2>")
            self.assertIn("2 cases · 3 recorded rows", headline)
            self.assertIn("changed from 0 to 2", headline)
            self.assertIn("Exact match</span>", headline)
            self.assertIn("Equivalent</span>", headline)
            self.assertEqual(headline.count("<b>1</b>"), 2)
            self.assertNotIn("lavapipe", headline)
            self.assertNotIn("<strong>500</strong>", headline)
            self.assertIn("changed from 0 to 0", diagnostic)
            self.assertIn("<strong>500</strong>", diagnostic)
            self.assertIn("lavapipe_direct", diagnostic)


if __name__ == "__main__":
    unittest.main()
