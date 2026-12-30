"""Synthetic controls for the texture consumer report."""

import unittest

from check_texture_use import control, measure, summarize
from matrix import CONFIGS
from latte import f32


class TextureUseTest(unittest.TestCase):
    def test_combined_channels(self):
        raw = (0,) * 4
        row = measure((raw, raw, raw), (raw, (1, 2 << 8, 1 << 16, 1 << 17), (0, 0, 1, 0)))
        for key in ("color", "blend", "positive", "threshold", "alpha", "lookup"):
            self.assertEqual(row[key], 1)
        self.assertEqual(row["changed"], 4)
        self.assertEqual(row["max_color_or_blend"], 2)

    def test_unordered_and_large_deltas(self):
        raw, packed, lookup = control()
        for word, small in ((f32(0.001), True), (f32(0.01), False), (0x7FC00001, False)):
            row = measure(control(), ((word,) + raw[1:], packed, lookup))
            self.assertEqual(row["within_byte"], small)
            self.assertEqual(row["raw_differences"], 1)
        with self.assertRaises(ValueError):
            measure(control(), (raw, packed, lookup[:-1]))
        with self.assertRaises(ValueError):
            measure(control(), (raw, packed, (256,) + lookup[1:]))

    def test_every_config_must_match(self):
        raw, packed, lookup = control()
        stats = measure(control(), ((f32(0.001),) + raw[1:], packed, lookup))
        rows = [
            dict(
                suite="tex",
                index=4,
                name="sample",
                category="test",
                config=cfg,
                diagnostic=False,
                raw_changed=False,
                **stats,
            )
            for cfg in CONFIGS
        ]

        def verdict():
            return next(summarize(rows))["verdict"]

        self.assertEqual(verdict(), "Matches tested consumers")
        rows[-1].update(color=1, max_color_or_blend=1)
        self.assertEqual(verdict(), "One code only")
        rows[-1].update(lookup=1)
        self.assertEqual(verdict(), "Observable difference")
        rows[-1].update(diagnostic=True)
        self.assertEqual(verdict(), "Review")
        rows.pop()
        with self.assertRaises(ValueError):
            verdict()


if __name__ == "__main__":
    unittest.main()
