#!/usr/bin/env python3
"""Compare a run of tests/homebrew/cafe_behavior.c with runs of it on a Wii U.

Give two or more console logs. An order or a yes/no answer must be the same in all of them and in
the host's log. A time may leave the range the console showed by the factor and the slack in LIMITS.
Exits with 1 if anything differs or was not stable on the console, and refuses a log that is incomplete.
"""

import argparse
import re
import sys
from pathlib import Path

VERSION = "4"
SPREAD = "count min_ns median_ns p99_ns max_ns"
# What a complete run prints. Update it together with cafe_behavior.c.
TESTS = {
    "clocks": "bus_hz core_hz time_ppm system_ppm",
    **dict.fromkeys(("preempt_from_itself", "preempt_from_alarm", "preempt_from_other_core"), "preempts latency_ns"),
    **dict.fromkeys(("equal_default", "equal_quantum"), "quantum takes_turns switches"),
    **dict.fromkeys(
        ("wake_event_auto", "wake_event_manual", "wake_semaphore", "wake_mutex", "wake_queue"), "order early"
    ),
    **dict.fromkeys(("idle_core_resume", "idle_core_semaphore", "idle_core_message", "idle_core_event"), SPREAD),
    **dict.fromkeys(
        ("idle_core_resume_waker", "idle_core_semaphore_waker", "idle_core_message_waker", "idle_core_event_waker"),
        "call_ns before_return",
    ),
    "mutex_inheritance": "order",
    **dict.fromkeys(("sleep_100us", "sleep_1ms", "sleep_5ms", "sleep_16667us"), SPREAD),
    **dict.fromkeys(("alarm_1ms_rate", "vsync_rate", "audio_frame_rate"), "mean_ns"),
    **dict.fromkeys(("alarm_1ms_interval", "vsync_interval", "audio_frame_interval", "pad_interval"), SPREAD),
    "audio_thread": "core_of_caller priority",
    "pad": "connected",
    "pad_history": "samples",
    **dict.fromkeys(("fs_request", "fs_open", "read_4k", "read_64k", "read_1m"), SPREAD),
    "read_leaves_core": "percent",
    "read_async": "callback_after_return return_ns done_ns",
    **dict.fromkeys(("read_order_one_client", "read_order_two_clients"), "orders overlapped long_ns short_ns"),
}
KEYS = {f"{test} {key}" for test, keys in TESTS.items() for key in keys.split()}
PAD_KEYS = {key for key in KEYS if key.startswith(("pad_interval ", "pad_history "))}  # absent without a GamePad

# The shortest sleep may beat the console, but not the time that was asked for.
ASKED = {"sleep_100us": 100_000, "sleep_1ms": 1_000_000, "sleep_5ms": 5_000_000, "sleep_16667us": 16_667_000}
# How far a number may leave the console's range: a factor and an absolute slack. The first match counts,
# None prints without judging, and a key without a match must be equal.
LIMITS = [
    (r"\w+_rate mean_ns", (1.0005, 0)),
    (r"clocks \w+_ppm", (1, 1000)),
    (r"sleep_\w+ min_ns", "asked"),
    (r"\S+ (min|p99|max)_ns", None),  # one late wake decides them
    (r"\S+ (switches|count|before_return|connected)", None),
    (r"read_leaves_core percent", (1, 10)),
    (r"sleep_\w+ median_ns", (1, 100_000)),
    (r"\w+_interval median_ns", (1.05, 0)),
    (r"idle_core_\w+ \w+_ns", (2, 2_000)),  # a few microseconds decide which core gets further
    (r"\S+ \w+_ns", (2, 20_000)),
]


def limit_of(key):
    return next((limit for pattern, limit in LIMITS if re.fullmatch(pattern, key)), "equal")


def well_formed(key, value):
    if key.endswith(" order"):
        return sorted(value) == sorted("HM" if key.startswith("mutex_inheritance") else "ABCD")
    if key.endswith(" orders"):  # one for each of the 8 rounds
        orders = value.split(",")
        return len(orders) == 8 and all(sorted(order) == sorted("ABCD") for order in orders)
    if key.startswith("idle_core_") and key.endswith((" count", " before_return")):  # of 200 wakes
        return value == "200" or key.endswith(" before_return") and re.fullmatch("1?[0-9]?[0-9]", value)
    if key == "pad connected":
        return value in ("0", "1")
    if key.endswith(" overlapped"):
        return re.fullmatch("[0-8]", value)
    return re.fullmatch(r"-?\d+" if key.endswith("_ppm") else r"\d+", value)


def read(path):
    """The values of a log by `test key`. Text around the CAFE lines does not matter."""

    def refuse(why):
        raise SystemExit(f"{path}: {why}")

    values, state = {}, "START"
    for line in path.read_text(errors="replace").splitlines():
        found = re.search(r"\bCAFE (\S+)(.*)", line)
        if not found:
            continue
        name, rest = found.groups()
        if name == "error":
            refuse(f"the run reported{rest}")
        if name in ("START", "DONE"):
            if name != state:
                refuse(f"{name} is not where it should be")
            if name == "START" and rest.split() != [f"version={VERSION}"]:
                refuse(f"not version {VERSION} of the test:{rest}")
            state = "DONE" if name == "START" else "end"
            continue
        if state != "DONE":
            refuse(f"{name} is outside the run")
        for key, value in re.findall(r"(\w+)=(\S*)", rest):
            key = f"{name} {key}"
            if key in values:
                refuse(f"{key} appears twice")
            if key in KEYS and not well_formed(key, value):
                refuse(f"{key} has the value '{value}'")
            values[key] = value
    if state != "end":
        refuse("the run did not finish")
    wanted = KEYS - PAD_KEYS if values.get("pad connected") == "0" else KEYS
    if set(values) != wanted:
        refuse(f"missing or unknown results: {', '.join(sorted(set(values) ^ wanted))}")
    return values


def judge(key, console, host):
    """(verdict, what the console showed)."""
    limit = limit_of(key)
    if limit == "equal":
        seen = sorted(set(console))
        if len(seen) > 1:
            return "unstable", " or ".join(seen)
        return ("same" if host == seen[0] else "DIFFERS"), seen[0]
    low, high, host = min(map(int, console)), max(map(int, console)), int(host)
    shown = f"{low}..{high}"
    if limit is None:
        return "info", shown
    if limit == "asked":
        return ("same" if host >= min(low, ASKED[key.split()[0]] * 0.999) else "DIFFERS"), shown
    factor, slack = limit
    return ("same" if low / factor - slack <= host <= high * factor + slack else "DIFFERS"), shown


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("host", type=Path, help="log of the run to check")
    parser.add_argument("console", type=Path, nargs="+", help="logs of console runs")
    args = parser.parse_args()
    if len({path.read_bytes() for path in args.console}) < 2:
        parser.error("one console run cannot show which results are stable")
    host, consoles = read(args.host), [read(path) for path in args.console]
    failed = 0
    for key in sorted(KEYS):
        if not all(key in run for run in (host, *consoles)):
            print(f"{'skipped':9}{key:42}a run had no GamePad")
            continue
        verdict, shown = judge(key, [run[key] for run in consoles], host[key])
        failed += verdict in ("DIFFERS", "unstable")
        print(f"{verdict:9}{key:42}console {shown:28} host {host[key]}")
    print(f"{failed} to look at")
    return int(failed > 0)


if __name__ == "__main__":
    sys.exit(main())
