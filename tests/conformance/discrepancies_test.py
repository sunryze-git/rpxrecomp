import sqlite3
import unittest

from discrepancies import CONFIGS, cases, describe, domain
from matrix import setup


class DiscrepancyTest(unittest.TestCase):
    def test_special_values(self):
        stats = describe("float32", ["ff812345 80000000 7f800000 cdcdcdcd"],
                         ["ffc12345 00000000 3f800000 00000000"])
        self.assertEqual(stats["changed_lanes"], 4)
        for key in ("nan_pair", "quiet_bit", "signed_zero", "other_nonfinite", "fill_lanes"):
            self.assertEqual(stats[key], 1)
        self.assertEqual(stats["max_abs"], 0)

    def test_downstream_examples(self):
        stats = describe("float32", ["3f000000 3ee0e0e1 00000000 bf800000"],
                         ["3f000001 3ee0e0e2 3f800000 bf800001"])
        self.assertEqual(stats["one_ulp"], 3)
        self.assertEqual(stats["larger"], 1)
        self.assertEqual(stats["unorm8_reciprocal"], 1)
        self.assertEqual(stats["unorm8_changed"], 1)
        self.assertEqual(stats["greater_half_changed"], 2)

    def test_packed_and_untyped(self):
        self.assertEqual(domain({"int_result": True}), "raw")
        self.assertEqual(describe("raw", ["(1, 1, True)"], ["(1, 0, True)"]), {})
        stats = describe("packed8", ["ff000001 00000000 00000000 00000000"],
                         ["ff00ff00 00000000 00000000 00000000"])
        self.assertEqual(stats, {"changed_bytes": 2, "max_byte_delta": 255})

    def test_missing_and_different(self):
        db = sqlite3.connect(":memory:")
        self.addCleanup(db.close)
        setup(db)
        db.execute("INSERT INTO cases VALUES (0,'suite',0,'case','cat','{}','{}','[0,3,0,0,0,0,0,0,0]','{}')")
        db.execute("INSERT INTO samples VALUES (0,'probe','a',NULL,'b','a','a','a','a','a','a')")
        rows = list(cases(db))
        self.assertEqual([r["config"] for r in rows], CONFIGS)
        self.assertEqual([r["outcome"] for r in rows], ["unavailable", "different"] + ["exact"] * 6)
        db.execute("UPDATE samples SET radv_shaderc=NULL")
        with self.assertRaisesRegex(ValueError, "incomplete"):
            list(cases(db))


if __name__ == "__main__":
    unittest.main()
