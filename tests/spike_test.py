"""Exercise the deadline and phase summary without console files or a GPU."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


class SpikeTest(unittest.TestCase):
    def test_deadline(self):
        runner = Path(__file__).resolve().parents[1] / "scripts/spike.py"
        with tempfile.TemporaryDirectory() as tmp:
            host = Path(tmp) / "host.py"
            host.write_text("""
import os, sys, time
assert os.environ["RECOMP_LATTE_FRAME_STATS"] == "1"
assert os.path.isdir(os.environ["RECOMP_LATTE_CACHE_DIR"])
for frame in range(3):
    print(f"Latte frame {frame} interval=16.6 guest=9 cpu=2 vsync=15 wakes=3 "
          "handovers=100 process=14 gpu_batches=0 gpu=0 wait=2 shader_wait=0 stages=2", file=sys.stderr)
time.sleep(10)
""")
            output = subprocess.check_output(
                [
                    sys.executable,
                    runner,
                    "fake.so",
                    "--cold",
                    "--host",
                    host,
                    "--target",
                    sys.executable,
                    "--seconds",
                    "0.5",
                    "--loading",
                    "0",
                ],
                timeout=4,
                text=True,
                env={k: v for k, v in os.environ.items() if k != "CAFE_BENCH_LANE"}
                | {"RECOMP_BENCH_DIR": f"{tmp}/none"},
            )
            summary = json.loads(output)
            self.assertIsNone(summary["loading"])
            self.assertEqual(summary["startup_stages"], 2)
            steady = summary["steady"]
            self.assertEqual(steady["frames"], 2)
            self.assertEqual(steady["cold_stages"], 4)
            self.assertEqual(steady["wakes_per_frame"], 3)
            self.assertEqual(steady["handovers_per_frame"], 100)
            self.assertEqual(steady["process_ms"], 14)
            self.assertIsNone(steady["gpu_ms"])


if __name__ == "__main__":
    unittest.main()
