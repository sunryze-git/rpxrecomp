"""Runs cpu_bench and sched_bench briefly, and checks that run_microbench.py fails when it should, on made-up results."""

import copy
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

import run_microbench

BUILD = Path(sys.argv.pop(1)).resolve()
RUNNER = Path(run_microbench.__file__)


def result(median, check="right"):
    return {
        "operation": "step",
        "median_ns": median,
        "p95_ns": median,
        "cv_percent": 1.0,
        "spread_percent": 1.0,
        "ops_per_s": 1e9 / median,
        "samples": 5,
        "valid": check == "right",
        "check": check,
        "expected": "right",
    }


BASELINE = {
    "version": 1,
    "suites": ["cpu", "sched"],
    "skipped": {},
    "load": 0.5,
    "cpus": 8,
    "benchmarks": {"cpu.c.int_alu": result(2.0), "sched.idle_wake": result(5000.0)},
}


class Programs(unittest.TestCase):
    def check(self, command, names):
        results = run_microbench.run_program(command, quick=True)
        self.assertLessEqual(names, results.keys())
        for name, measured in results.items():
            with self.subTest(name=name):
                self.assertTrue(measured["valid"], measured)
                self.assertGreater(measured["median_ns"], 0)
                self.assertGreaterEqual(measured["p95_ns"], measured["median_ns"])

    def test_cpu(self):
        self.check(
            [BUILD / "cpu_bench"],
            {f"cpu.{name}" for name in ("int_alu", "paired_single", "branch_dispatch", "atomic_sync", "estimates")},
        )
        self.check([BUILD / "bench_kernels", "--time"], {"cpu.recompile"})

    def test_sched(self):
        # Kernels with shadow stacks have no context_switch_fibers.
        self.check(
            [BUILD / "sched_bench"],
            {
                "sched.context_switch_threads",
                "sched.idle_wake",
                "sched.timer_100us",
                "sched.timer_1ms",
                "sched.ipc_batch",
                "sched.ipc_deferred",
            },
        )

    def fake(self, script):
        return run_microbench.run_program([sys.executable, "-c", script])

    def test_a_program_that_fails_or_measures_nothing(self):
        line = '{"name":"cpu.x","operation":"step","valid":true,"check":"1","expected":"1","samples":[%s]}'
        self.assertIn("cpu.x", self.fake(f"print('{line % '1.5'}')"))
        for script in [
            "",
            "raise SystemExit(1)",
            f"print('{line % '1.5'}'); raise SystemExit(1)",
            f"print('{line % ''}')",
            f"print('{line % '0'}')",
            f"print('{line % 'NaN'}')",
        ]:
            with self.subTest(script=script), self.assertRaises(run_microbench.Failure):
                self.fake(script)
        self.assertIsNone(self.fake(f"raise SystemExit({run_microbench.NO_DEVICE})"))


class Merge(unittest.TestCase):
    def test_fastest_pass_unless_one_is_wrong(self):
        merged = run_microbench.merge([result(3.0), result(2.0), result(4.0)])
        self.assertEqual((merged["median_ns"], merged["spread_percent"], merged["valid"]), (2.0, 100.0, True))
        merged = run_microbench.merge([result(3.0), result(4.0, "wrong")])
        self.assertEqual((merged["valid"], merged["check"]), (False, "wrong"))


class Compare(unittest.TestCase):
    def run_compare_docs(self, current, baseline, *options):
        with tempfile.TemporaryDirectory() as folder:
            files = [Path(folder) / name for name in ("current.json", "baseline.json")]
            for file, document in zip(files, (current, baseline)):
                file.write_text(json.dumps(document))
            done = subprocess.run(
                [sys.executable, RUNNER, "--input", files[0], "--compare", files[1], *options],
                capture_output=True,
                text=True,
            )
        return done.returncode, done.stdout + done.stderr

    def run_compare(self, change, *options):
        """The exit status and output for the baseline against a changed copy of it."""
        current = copy.deepcopy(BASELINE)
        change(current)
        return self.run_compare_docs(current, BASELINE, *options)

    def test_within_the_threshold(self):
        for factor in (1.0, 1.14, 0.5):
            with self.subTest(factor=factor):
                status, output = self.run_compare(
                    lambda run: run["benchmarks"].update({"cpu.c.int_alu": result(2 * factor)})
                )
                self.assertEqual(status, 0, output)
                self.assertNotIn("FAILED", output)

    def test_exact_threshold_boundary(self):
        base = copy.deepcopy(BASELINE)
        base["benchmarks"]["cpu.c.int_alu"] = result(1.0)
        at_limit = copy.deepcopy(base)
        at_limit["benchmarks"]["cpu.c.int_alu"] = result(1.1)
        status, output = self.run_compare_docs(at_limit, base, "--threshold", "10")
        self.assertEqual(status, 0, output)
        over_limit = copy.deepcopy(base)
        over_limit["benchmarks"]["cpu.c.int_alu"] = result(1.1001)
        status, output = self.run_compare_docs(over_limit, base, "--threshold", "10")
        self.assertEqual(status, 1, output)
        self.assertIn("FAILED cpu.c.int_alu", output)

    def test_invalid_saved_documents_fail(self):
        # Empty baseline must not bypass comparison.
        status, output = self.run_compare_docs(copy.deepcopy(BASELINE), {})
        self.assertEqual(status, 1, output)
        self.assertIn("run_microbench:", output)
        self.assertIn("unsupported or missing version", output)

        # NaN, infinity, zero and negative medians must fail validation in either document.
        for bad_median in (float("nan"), float("inf"), 0.0, -1.0):
            with self.subTest(bad_median=bad_median):
                bad_base = copy.deepcopy(BASELINE)
                bad_base["benchmarks"]["cpu.c.int_alu"]["median_ns"] = bad_median
                status, output = self.run_compare_docs(copy.deepcopy(BASELINE), bad_base)
                self.assertEqual(status, 1, output)
                self.assertIn("median_ns must be a finite positive number", output)
                bad_cur = copy.deepcopy(BASELINE)
                bad_cur["benchmarks"]["cpu.c.int_alu"]["median_ns"] = bad_median
                status, output = self.run_compare_docs(bad_cur, copy.deepcopy(BASELINE))
                self.assertEqual(status, 1, output)
                self.assertIn("median_ns must be a finite positive number", output)

        # p95_ns below median_ns must fail validation in either document.
        bad_p95_base = copy.deepcopy(BASELINE)
        bad_p95_base["benchmarks"]["cpu.c.int_alu"]["p95_ns"] = 1.0
        status, output = self.run_compare_docs(copy.deepcopy(BASELINE), bad_p95_base)
        self.assertEqual(status, 1, output)
        self.assertIn("p95_ns must be >= median_ns", output)
        bad_p95_cur = copy.deepcopy(BASELINE)
        bad_p95_cur["benchmarks"]["cpu.c.int_alu"]["p95_ns"] = 1.0
        status, output = self.run_compare_docs(bad_p95_cur, copy.deepcopy(BASELINE))
        self.assertEqual(status, 1, output)
        self.assertIn("p95_ns must be >= median_ns", output)

        # Inconsistent valid/check/expected must fail validation (even if check matches baseline).
        inconsistent = copy.deepcopy(BASELINE)
        inconsistent["benchmarks"]["cpu.c.int_alu"]["expected"] = "other"
        status, output = self.run_compare_docs(inconsistent, copy.deepcopy(BASELINE))
        self.assertEqual(status, 1, output)
        self.assertIn("valid does not match check/expected", output)
        self.assertNotIn("FAILED", output)

        # Invalid baseline must fail validation before comparison (even if current matches it).
        invalid_base = copy.deepcopy(BASELINE)
        invalid_base["benchmarks"]["cpu.c.int_alu"] = result(2.0, "wrong")
        status, output = self.run_compare_docs(copy.deepcopy(invalid_base), invalid_base)
        self.assertEqual(status, 1, output)
        self.assertIn("baseline contains an invalid result", output)
        self.assertNotIn("FAILED", output)

    def test_slower(self):
        slower = lambda run: run["benchmarks"].update({"cpu.c.int_alu": result(2.4)})
        status, output = self.run_compare(slower)
        self.assertEqual(status, 1, output)
        self.assertIn("FAILED cpu.c.int_alu: 20.0% slower", output)
        self.assertNotIn("FAILED sched.idle_wake", output)
        self.assertEqual(self.run_compare(slower, "--threshold", "25")[0], 0)

    def test_wrong_result(self):
        status, output = self.run_compare(
            lambda run: run["benchmarks"].update({"sched.idle_wake": result(5000.0, "wrong")})
        )
        self.assertEqual(status, 1, output)
        self.assertIn("FAILED sched.idle_wake: wrong result", output)

    def test_other_result_than_the_baseline(self):
        def change(run):
            run["benchmarks"]["cpu.c.int_alu"].update(check="other", expected="other")

        status, output = self.run_compare(change)
        self.assertEqual(status, 1, output)
        self.assertIn("FAILED cpu.c.int_alu: result 'other'", output)

    def test_missing(self):
        status, output = self.run_compare(lambda run: run["benchmarks"].pop("sched.idle_wake"))
        self.assertEqual(status, 1, output)
        self.assertIn("FAILED sched.idle_wake: in the baseline, but missing", output)

        # Not missing if its suite was left out on purpose.
        def without_sched(run):
            run["suites"] = ["cpu"]
            del run["benchmarks"]["sched.idle_wake"]

        self.assertEqual(self.run_compare(without_sched)[0], 0)


class Console(unittest.TestCase):
    def test_numbers_are_in_the_documentation(self):
        sections = re.split(r"^## ", (run_microbench.REPO / "docs/console-behavior.md").read_text(), flags=re.MULTILINE)
        rows = {
            "sched.idle_wake": [r"\| `OSResumeThread` \| 4\.3 to", r"\| `OSSendMessage` \| 4\.7 us"],
            "sched.timer_100us": [r"\| Sleep 0\.1 ms \| 2\.5 to 2\.6 us"],
            "sched.timer_1ms": [r"\| Sleep 1 ms \| 2\.6 to 2\.7 us"],
        }
        self.assertEqual(rows.keys(), run_microbench.CONSOLE.keys())
        for name, (low, high, title) in run_microbench.CONSOLE.items():
            (text,) = (section for section in sections if section.startswith(title + "\n"))
            found = "".join(re.search(row, text).group() for row in rows[name])
            for value in (low, high):
                self.assertIn(f"{value / 1000:g}", found, name)


if __name__ == "__main__":
    unittest.main()
