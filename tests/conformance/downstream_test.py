"""Synthetic checks for the arithmetic consumer gate."""

import json
from pathlib import Path
import struct
import tempfile
import unittest

from downstream import check_control, inspect_suite, measure, summarize
from gen_downstream import consumers
from latte import Blob, Case, FMT_RGBA32F, FMT_RGBA32UI, RESULT_MAGIC, write_suite
from matrix import CONFIGS


class ConsumerTest(unittest.TestCase):
    def test_raw_controls_and_repeat(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            for directory in ("inputs", "console", "repeat"):
                (root / directory).mkdir()
            blobs = [Blob(1, 1, [0] * 4)]
            case = Case("ADD", [], FMT_RGBA32F, (0,), 1, 1)
            source = write_suite(root / "inputs/alu.suite", "alu", blobs, [case])
            path = root / "console/use_alu.suite"
            probe = Case("positive", consumers(case)["positive"], FMT_RGBA32UI, (0,), 1, 1)
            crc = write_suite(path, "use_alu", blobs, [case, probe])
            cases = [dict(source_index=0, operation="ADD", kind=k) for k in ("raw", "positive")]
            path.with_suffix(".json").write_text(json.dumps(dict(source="alu", source_crc=source, cases=cases)))

            def capture(checksum, *outputs):
                return struct.pack("<4sIII", RESULT_MAGIC, 1, len(outputs), checksum) + b"".join(
                    struct.pack("<7I", 0, 1, 1, value, 0, 0, 0) for value in outputs
                )

            (root / "inputs/alu.result").write_bytes(capture(source, 0))
            result = root / "console/use_alu.result"
            result.write_bytes(capture(crc, 0, 0))
            repeat = root / "repeat/use_alu.result"
            repeat.write_bytes(result.read_bytes())
            scores = {}
            for cfg in CONFIGS:
                folder = root / cfg.split("_")[0] / cfg.replace("_", "-")
                folder.mkdir(parents=True)
                (folder / "alu.result").write_bytes(capture(source, 0))
                (folder / "use_alu.result").write_bytes(capture(crc, 0, int(cfg == CONFIGS[-1])))
                (folder / "use_alu.notes").touch()
                scores["alu", 0, cfg] = dict(name="ADD", after="Exact match")
            rows = list(inspect_suite(root, root, path, scores))
            self.assertEqual(rows[-1]["same_raw_differences"], 1)
            self.assertEqual(next(summarize(rows))["verdict"], "Observable difference")
            (folder / "alu.result").write_bytes(capture(source, 1))
            with self.assertRaisesRegex(ValueError, "raw control"):
                list(inspect_suite(root, root, path, scores))
            repeat.write_bytes(capture(crc, 0, 1))
            with self.assertRaisesRegex(ValueError, "unstable"):
                list(inspect_suite(root, root, path, scores))

    def test_control_range(self):
        check_control("color8", (0, 1, 254, 255))
        with self.assertRaises(ValueError):
            check_control("alpha", (0, 0, 0, 0))

    def test_profiles(self):
        case = Case("ADD", [], FMT_RGBA32F, (0,))
        profiles = consumers(case)
        self.assertEqual(set(profiles), {"color8", "depth24", "positive", "alpha", "screen", "lighting", "feedback"})
        for groups in profiles.values():
            self.assertTrue(all(g.words() for g in groups))
        case.out_format = FMT_RGBA32UI
        with self.assertRaises(ValueError):
            consumers(case)
        case.name = "RECIP_UINT"
        self.assertEqual(set(consumers(case)), {"index8", "high16"})

    def test_compare_every_lane(self):
        zero = [0] * 4
        self.assertEqual(measure(zero, [0, 0, 1, 2], zero, [0, 0, 0, 1]), (2, 1, 2, "00000000", "00000001"))
        with self.assertRaises(ValueError):
            measure(zero, [], zero, zero)
        with self.assertRaises(ValueError):
            measure([], [], [], [])

    def rows(self, name="ADD"):
        return [
            dict(
                suite="alu",
                index=1,
                name=name,
                config=config,
                profile=profile,
                different_words=int(profile == "raw"),
                notes=0,
                strict=False,
            )
            for config in CONFIGS
            for profile in ("raw", "color8", "alpha")
        ]

    def test_one_consumer_on_one_emitter_is_enough(self):
        rows = self.rows()
        self.assertEqual(next(summarize(rows))["verdict"], "Matches tested consumers")
        rows[-1]["different_words"] = 1
        self.assertEqual(next(summarize(rows))["failed_profiles"], "alpha")
        self.assertEqual(next(summarize(rows))["verdict"], "Observable difference")
        rows[-1]["notes"] = 1
        self.assertEqual(next(summarize(rows))["verdict"], "Review")

    def test_incomplete_and_duplicate_rows(self):
        rows = self.rows()
        for invalid in (rows[1:], rows + rows[:1]):
            with self.assertRaises(ValueError):
                list(summarize(invalid))

    def test_integer_results_stay_strict(self):
        mixed = self.rows("PVPS masked")
        mixed[0]["strict"] = True
        self.assertEqual(next(summarize(mixed))["verdict"], "Integer mismatch")
        rows = self.rows("RECIP_INT")
        self.assertEqual(next(summarize(rows))["verdict"], "Integer mismatch")
        for row in rows:
            row["different_words"] = 0
        self.assertEqual(next(summarize(rows))["verdict"], "Exact")


if __name__ == "__main__":
    unittest.main()
