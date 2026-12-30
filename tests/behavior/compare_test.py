"""Checks that compare.py fails when it should, on made-up logs."""

import contextlib
import io
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import compare

SPREAD = "count=100 min_ns={0} median_ns={0} p99_ns={0} max_ns={0}"
GOOD = {
    "clocks": "bus_hz=248625000 core_hz=1243125000 time_ppm=1 system_ppm=-1",
    "preempt_from_itself": "preempts=1 latency_ns=5000",
    "preempt_from_alarm": "preempts=1 latency_ns=5000",
    "preempt_from_other_core": "preempts=1 latency_ns=5000",
    "equal_default": "quantum=0 takes_turns=0 switches=2",
    "equal_quantum": "quantum=1000 takes_turns=1 switches=60",
    "wake_event_auto": "order=BDCA early=0",
    "wake_event_manual": "order=BDCA early=0",
    "wake_semaphore": "order=BDCA early=0",
    "wake_mutex": "order=BDCA early=0",
    "wake_queue": "order=BDCA early=0",
    **{
        f"idle_core_{how}": SPREAD.format(5000).replace("count=100", "count=200")
        for how in ("resume", "semaphore", "message", "event")
    },
    **{f"idle_core_{how}_waker": "call_ns=3000 before_return=0" for how in ("resume", "semaphore", "message", "event")},
    "mutex_inheritance": "order=HM",
    "sleep_100us": SPREAD.format(110000),
    "sleep_1ms": SPREAD.format(1010000),
    "sleep_5ms": SPREAD.format(5010000),
    "sleep_16667us": SPREAD.format(16677000),
    "alarm_1ms_rate": "mean_ns=1000000",
    "alarm_1ms_interval": SPREAD.format(1000000),
    "vsync_rate": "mean_ns=16683333",
    "vsync_interval": SPREAD.format(16683333),
    "audio_thread": "core_of_caller=1 priority=14",
    "audio_frame_rate": "mean_ns=3000000",
    "audio_frame_interval": SPREAD.format(3000000),
    "pad_interval": SPREAD.format(5000000),
    "pad": "connected=1",
    "pad_history": "samples=16",
    "fs_request": SPREAD.format(200000),
    "fs_open": SPREAD.format(900000),
    "read_4k": SPREAD.format(400000),
    "read_64k": SPREAD.format(3000000),
    "read_1m": SPREAD.format(40000000),
    "read_leaves_core": "percent=0",
    "read_async": "callback_after_return=1 return_ns=100000 done_ns=40000000",
    "read_order_one_client": f"orders={','.join(['ABCD'] * 8)} overlapped=8 long_ns=10000000 short_ns=11000000",
    "read_order_two_clients": f"orders={','.join(['BADC'] * 8)} overlapped=8 long_ns=10000000 short_ns=1000000",
}


def changed(name, old, new):
    assert old in GOOD[name]
    return GOOD | {name: GOOD[name].replace(old, new)}


def log(run, start="CAFE START version=4", end="CAFE DONE"):
    return "\n".join(["noise", start, *(f"12:00 CAFE {name} {rest}" for name, rest in run.items()), end])


CONSOLES = log(GOOD), log(changed("read_1m", "max_ns=40000000", "max_ns=41000000"))


class Compare(unittest.TestCase):
    def compare(self, host, *consoles):
        """(exit code, what it printed, with the reason if it refused)."""
        with (
            tempfile.TemporaryDirectory() as folder,
            contextlib.redirect_stdout(io.StringIO()) as out,
            contextlib.redirect_stderr(out),
        ):
            paths = []
            for n, text in enumerate((host, *(consoles or CONSOLES))):
                paths.append(Path(folder, f"{n}.log"))
                paths[-1].write_text(text)
            with mock.patch("sys.argv", ["compare.py", *map(str, paths)]):
                try:
                    return compare.main(), out.getvalue()
                except SystemExit as stop:
                    return stop.code, f"{out.getvalue()}{stop.code}"

    def assert_refused(self, reason, host, *consoles):
        code, printed = self.compare(host, *consoles)
        self.assertTrue(code)
        self.assertIn(reason, printed)

    def test_limits(self):
        for name, old, inside, outside in (
            ("preempt_from_alarm", "preempts=1", "preempts=1", "preempts=0"),
            ("wake_semaphore", "BDCA", "BDCA", "ABCD"),
            ("mutex_inheritance", "HM", "HM", "MH"),
            ("idle_core_resume", "median_ns=5000", "median_ns=12000", "median_ns=12001"),
            ("idle_core_event_waker", "call_ns=3000", "call_ns=8000", "call_ns=8001"),
            ("idle_core_event_waker", "before_return=0", "before_return=200", None),
            ("vsync_rate", "16683333", "16683000", "16666667"),  # 60 Hz instead of 59.94
            ("sleep_1ms", "median_ns=1010000", "median_ns=1110000", "median_ns=1110001"),
            ("sleep_1ms", "min_ns=1010000", "min_ns=999000", "min_ns=998999"),
            ("clocks", "time_ppm=1", "time_ppm=-999", "time_ppm=1002"),
            ("vsync_interval", "median_ns=16683333", "median_ns=17000000", "median_ns=18000000"),
            ("read_leaves_core", "=0", "=10", "=11"),
            ("read_1m", "median_ns=40000000", "median_ns=80020000", "median_ns=80020001"),
            ("read_1m", "median_ns=40000000", "median_ns=19980000", "median_ns=19979999"),
            ("read_1m", "max_ns=40000000", "max_ns=1", None),
            ("read_order_two_clients", "BADC overlapped", "BADC overlapped", "BACD overlapped"),  # the last round
            ("read_order_one_client", "overlapped=8", "overlapped=8", "overlapped=0"),
        ):
            with self.subTest(name, old=old):
                self.assertEqual(self.compare(log(changed(name, old, inside)))[0], 0)
                if outside:
                    code, printed = self.compare(log(changed(name, old, outside)))
                    self.assertEqual((code, printed.count("DIFFERS")), (1, 1))

    def test_an_unstable_console_result_fails(self):
        code, printed = self.compare(log(GOOD), log(GOOD), log(changed("wake_semaphore", "BDCA", "BDAC")))
        self.assertEqual(code, 1)
        self.assertIn("unstable", printed)

    def test_every_missing_result_is_refused(self):
        for name in GOOD:
            with self.subTest(name):
                self.assert_refused("missing or unknown", log({key: rest for key, rest in GOOD.items() if key != name}))

    def test_a_run_without_a_gamepad_lacks_only_its_results(self):
        absent = {name: rest for name, rest in GOOD.items() if name not in ("pad_interval", "pad_history")}
        absent["pad"] = "connected=0"
        other = absent | {"read_1m": SPREAD.format(40000001)}
        code, printed = self.compare(log(GOOD), log(absent), log(other))
        self.assertEqual((code, printed.count("skipped")), (0, 6))
        self.assertNotIn("skipped", self.compare(log(GOOD))[1])
        self.assertEqual(self.compare(log(GOOD | {"wake_queue": "order=ABCD early=0"}), log(absent), log(other))[0], 1)
        for name in absent:
            with self.subTest(name):
                less = {key: rest for key, rest in absent.items() if key != name}
                self.assert_refused("missing or unknown", log(GOOD), log(absent), log(less))
        self.assert_refused("missing or unknown", log(absent | {"pad": "connected=1"}))
        self.assert_refused("missing or unknown", log(GOOD | {"pad": "connected=0"}))
        self.assert_refused("has the value", log(absent | {"pad": "connected=2"}))

    def test_bad_logs_are_refused(self):
        empty = log({})
        for reason, text in (
            ("missing or unknown", empty),
            ("missing or unknown", log(GOOD | {"new_test": "a=1"})),
            ("did not finish", log(GOOD, end="")),
            ("DONE is not where", log(GOOD, start="CAFE DONE", end="CAFE START version=4")),
            ("START is not where", log(GOOD) + "\n" + log(GOOD)),
            ("not version", log(GOOD, start="CAFE START version=3")),
            ("outside the run", "CAFE pad_history samples=1\n" + log(GOOD)),
            ("appears twice", log(GOOD, end="CAFE wake_queue order=ABCD early=0\nCAFE DONE")),
            ("has the value 'oops'", log(changed("sleep_1ms", "min_ns=1010000", "min_ns=oops"))),
            ("has the value ''", log(changed("wake_queue", "order=BDCA", "order="))),
            ("has the value 'AAAA'", log(changed("wake_queue", "BDCA", "AAAA"))),
            ("has the value 'oops'", log(changed("clocks", "bus_hz=248625000", "bus_hz=oops"))),
            ("orders has the value", log(changed("read_order_one_client", "ABCD overlapped", "ABCA overlapped"))),
            ("orders has the value", log(changed("read_order_one_client", ",ABCD overlapped", " overlapped"))),
            ("count has the value '0'", log(changed("idle_core_event", "count=200", "count=0"))),
            ("before_return has the value '201'", log(changed("idle_core_event_waker", "return=0", "return=201"))),
            ("overlapped has the value '9'", log(changed("read_order_one_client", "overlapped=8", "overlapped=9"))),
            ("has the value '-1'", log(changed("pad_history", "16", "-1"))),
            ("the run reported", log(GOOD | {"error": "timeout_join=1"})),
        ):
            with self.subTest(reason):
                self.assert_refused(reason, text)
                self.assert_refused(reason, log(GOOD), log(GOOD), text)

    def test_one_console_run_is_not_enough(self):
        self.assert_refused("one console run", log(GOOD), log(GOOD))
        self.assert_refused("one console run", log(GOOD), log(GOOD), log(GOOD))  # the same log twice


if __name__ == "__main__":
    unittest.main()
