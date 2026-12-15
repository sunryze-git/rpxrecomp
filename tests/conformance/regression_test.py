import unittest

from regression import compare_case


def pixels(a, b):
    return {"status": 0, "words": [a] * 4 + [b] * 4}


class RegressionTest(unittest.TestCase):
    def compare(self, before, after):
        return compare_case({}, {"width": 2, "height": 1}, {}, pixels(1, 2), before, after)

    def test_equal_mismatch_counts_can_hide_a_loss(self):
        self.assertEqual(self.compare(pixels(0, 2), pixels(1, 0)), ("regressed", 1, 1, 0))

    def test_partial_and_exact(self):
        self.assertEqual(self.compare(pixels(0, 0), pixels(1, 0)), ("improved", 1, 0, 0))
        self.assertEqual(self.compare(pixels(1, 0), pixels(1, 2)), ("fixed", 1, 0, 0))

    def test_different_miss_needs_review(self):
        self.assertEqual(self.compare(pixels(1, 0), pixels(1, 3)), ("review", 0, 0, 1))

    def test_unavailable(self):
        missing = {"status": 1}
        self.assertEqual(self.compare(missing, missing)[0], "unavailable")
        self.assertEqual(self.compare(pixels(1, 2), missing)[0], "status changed")
        self.assertEqual(self.compare(missing, pixels(1, 2)), ("fixed", 2, 0, 0))
        self.assertEqual(self.compare(missing, pixels(1, 3)), ("review", 1, 0, 1))


if __name__ == "__main__":
    unittest.main()
