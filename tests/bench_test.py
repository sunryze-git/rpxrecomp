"""Exercise the test bench with a stand-in host. Needs no console files, GPU or display."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import itertools
import json
import os
from pathlib import Path
import random
import re
import signal
import statistics
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import unittest.mock

BENCH = Path(__file__).resolve().parents[1] / "scripts/bench.py"
sys.path.insert(0, str(BENCH.parent))
import bench  # noqa: E402

HOST = """#!%s
import fcntl, os, signal, subprocess, sys, termios, time
from pathlib import Path
from PIL import Image
env = os.environ
assert env["CAFE_BENCH_JOB"] and "SECRET" not in env and (Path(env["RECOMP_NAND"]) / "mlc").is_dir()
code = Path(sys.argv[1]), Path(env["RECOMP_BUNDLES"], "fake/fake.so"), Path(env["RECOMP_IOSU"]), Path(env["RECOMP_ROOT"], "app.so")
print("{MARK} runs", *(path.read_text() for path in code), file=sys.stderr)
with open(env["FAKE_LOG"], "a") as log:
    log.write(f"start {MARK} {time.time()}\\n")
    log.flush()
    if "FAKE_BURN" in env and not os.fork():
        os.setsid()
        end = time.time() + float(env["FAKE_BURN"])
        while time.time() < end: pass
        os._exit(0)
    time.sleep(float(env.get("FAKE_SLEEP", 0)))
    for frame in range(int(env["RECOMP_GX2_SHOT"].split(",")[-1]) + 1):
        if f"{frame}" == env.get("FAKE_PAUSE"):
            os.kill(os.getppid(), signal.SIGSTOP)
        print(f"Latte frame {frame} draws=9 interval={COST} cpu={COST} gpu=1.5 gpu_batches=1 shader_wait=0", file=sys.stderr, flush=True)
        time.sleep(.01)
    if "FAKE_PAUSE" in env: subprocess.Popen(["sh", "-c", f"sleep 1; kill -CONT {os.getppid()}"])
    # A real title goes on for long enough to be read. This one is short, so it waits: the bench only comes back for the
    # second line once it is done with everything before.
    for _ in range(2 if "RECOMP_FRAME_CLOCK" not in env else 0):
        print("waiting for the bench", file=sys.stderr, flush=True)
        while any(fcntl.ioctl(2, termios.FIONREAD, bytes(4))): time.sleep(.01)
    if os.getcwd().endswith(env.get("FAKE_CRASH", "never")):
        sys.exit("radv/amdgpu: The CS has been cancelled because the context is lost.\\nhost call stack:\\n 0x1\\n 0x2\\n 0x3\\n 0x4")
    if "FAKE_WRITE" in env: (Path(env["FAKE_WRITE"]) / "written").touch()
    # A run that warms the caches starts no tool.
    while "FAKE_TOOL" in env and "warmup" not in os.getcwd() and not Path("tool-ran").exists(): time.sleep(.01)
    if "RECOMP_FRAME_CLOCK" in env:
        for screen in ("tv", "drc"): Image.new("RGB", (8, 8), (COLOR, 0, 0)).save(f"{env['RECOMP_SHOT_DIR']}/shot_{screen}.png")
    log.write(f"end {MARK} {time.time()}\\n")
"""


# It replays 14 frames. The cost of the first pass is tenfold. FAKE_LATE names a frame of it that lacks a draw.
REPLAYER = """#!%s
import os, sys
env, (_, option, capture, _, passes, _, settle, *hashes) = os.environ, sys.argv
assert option == "--latte-replay" and env["RECOMP_LATTE_RENDERER_MODE"] == "performance" and "SECRET" not in env
assert settle == "2,10"
assert not list(os.scandir(env["XDG_CACHE_HOME"])), "the caches are not empty"
name = os.path.basename(os.getcwd())
if name == env.get("FAKE_CRASH"): sys.exit("replay broke")
if "FAKE_EDIT" in env: open(capture, "a").write("late")
for n in range(3 + int(passes)):
    for f in range(14):
        cost = float(env.get("FAKE_COST", 2)) * (1 if n else 10) * (8 if f == 3 else 30 if n and f < 2 else 1)
        late, at = map(int, env.get("FAKE_STALL", "0:0").split(":"))
        wait = late if (n, f) == (0, at) else 0
        spike = 50 if "FAKE_SPIKE" in env and (n, f) == (4, 6) else 0
        image = f"{f + 1:016x}"
        if n == 0 and f == int(env.get("FAKE_LATE", -1)) or f == 3 and env.get("FAKE_WRONG"): image = "f" * 16
        if f == 0 and env.get("FAKE_LOOSE"): image = f"{n + 99:016x}"
        text = f"pass {n} frame {f} elapsed={cost + wait + spike:.3f} cp={cost:.3f} process={cost * 2 + wait:.3f} minstr={cost * 9:.3f} gpu={env.get('FAKE_GPU', 1) if not spike else 99} draws=5 flushes=1 submits=2"
        print(text + (f" tv={image} drc={1:016x}" if hashes else ""))
    if "FAKE_SKIP" in env or "FAKE_SKIP_TIMED" in env and not hashes: print(f"pass {n} skipped {env.get('FAKE_SKIP', 1)} draws")
"""


class BenchTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name)
        self.state, self.log = self.dir / "state", self.dir / "log"
        for name in ("state", "bin", "nand/mlc", "recomp/bundles/fake", "recomp/iosu", "recomp/root", "a", "b"):
            (self.dir / name).mkdir(parents=True)
        for name in ("bundles/fake/fake.so", "iosu/iosu.so", "root/app.so"):
            (self.dir / "recomp" / name).write_text(name)
        self.driver("1")
        self.kernel_log("")
        self.settings()
        (self.state / "titles.json").write_text(
            json.dumps(
                dict(fake=dict(bundle="fake/fake.so", frames=[2, 22], shots=[3], env=dict(FAKE_LOG=str(self.log))))
            )
        )
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("CAFE_BENCH")} | dict(
            RECOMP_BENCH_DIR=str(self.state),
            RECOMP_NAND=str(self.dir / "nand"),
            SECRET="x",
            PATH=f"{self.dir / 'bin'}:{os.environ['PATH']}",
        )
        self.addCleanup(self.stop)

    def stop(self):
        for marker in (self.state / "active").glob("*") if (self.state / "active").exists() else ():
            self.bench("cancel", marker.name)
        self.until(lambda: not any((self.state / "active").glob("*")))

    def settings(self, **changes):
        # In one step, because a supervisor that is still starting reads it.
        bench.write(
            self.state / "config.json",
            dict(other_cpu_percent=1000, other_gpu_percent=1000, quiet_wait_s=0, steady_gpu_clock=False) | changes,
        )

    def driver(self, version):
        path = self.dir / "bin/vulkaninfo"
        path.write_text(f"#!/bin/sh\necho 'driverInfo = {version}'\n")
        path.chmod(0o755)

    def kernel_log(self, text):
        """What the kernel says from now on, whenever it is asked."""
        path = self.dir / "bin/journalctl"
        path.write_text(f"#!/bin/sh\ncat <<'END'\n{text}\nEND\n")
        path.chmod(0o755)

    def host(self, name, color=10, cost=5.0):
        path = self.dir / name
        path.write_text(
            (HOST % sys.executable).replace("{MARK}", name).replace("{COST}", str(cost)).replace("COLOR", str(color))
        )
        path.chmod(0o755)
        return path

    def bench(self, *args, cwd="a", **options):
        return subprocess.run(
            [sys.executable, BENCH, *map(str, args)],
            env=self.env,
            cwd=self.dir / cwd,
            text=True,
            capture_output=True,
            stdin=subprocess.DEVNULL,
            timeout=90,
            **options,
        )

    def submit(self, kind, host, *args, cwd="a"):
        done = self.bench("submit", kind, "fake", "--host", host, "--recomp", self.dir / "recomp", *args, cwd=cwd)
        self.assertNotIn("Traceback", done.stderr)
        return done

    def job(self, *args, **options):
        done = self.submit(*args, **options)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout.strip()

    def wait(self, *jobs, code=0):
        """Wait for submitted jobs. A failure shows what they and their supervisors wrote."""
        done = self.bench("wait", *jobs)
        logs = [(self.state / "jobs" / job / "supervisor.txt").read_text() for job in jobs]
        self.assertEqual(done.returncode, code, "\n".join([done.stdout, done.stderr, *logs]))

    def start(self, *args, cwd="a"):
        return subprocess.Popen(
            [sys.executable, BENCH, *map(str, args)],
            env=self.env,
            cwd=self.dir / cwd,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )

    def load(self, job):
        return json.loads((self.state / "jobs" / job / "state.json").read_text())

    def until(self, ready, seconds=30):
        end = time.time() + seconds
        while not ready():
            self.assertLess(time.time(), end, self.bench("status").stdout)
            time.sleep(0.05)

    def spans(self):
        rows, spans = [line.split() for line in self.log.read_text().splitlines()], {}
        for what, name, at in rows:
            spans.setdefault(name, []).append(float(at))
        return spans

    def starts(self):
        return self.log.read_text().count("start") if self.log.exists() else 0

    @contextmanager
    def held_queue(self):
        """Keep every other job waiting, however long the submissions take."""
        release = self.dir / f"release-{time.time_ns()}"
        blocker = self.start("run", "--timed", "--", "sh", "-c", f"until [ -e {release} ]; do sleep .05; done")
        try:
            self.until(lambda: self.load(self.current())["status"] == "running")
            yield
        finally:
            release.touch()
            blocker.wait(30)
            blocker.stdout.close()

    def sleeper(self, name, seconds=0.6):
        code = f"import time; f=open({str(self.log)!r},'a',1); f.write(f'start {name} {{time.time()}}\\n'); time.sleep({seconds}); f.write(f'end {name} {{time.time()}}\\n')"
        return [sys.executable, "-c", code]

    def test_lanes(self):
        jobs = [
            self.start("run", *(["--timed"] if name in ("t1", "t2") else []), "--", *self.sleeper(name))
            for name in ("s1", "s2", "t1", "s3", "t2", "s4")
        ]
        for job in jobs:
            self.assertEqual(job.wait(60), 0, job.stdout.read())
            job.stdout.close()
        spans = self.spans()
        for timed in ("t1", "t2"):
            for name, (first, last) in spans.items():
                if name != timed:
                    self.assertTrue(last <= spans[timed][0] or first >= spans[timed][1], (timed, name, spans))

    def test_timed_jobs_follow_one_another_for_a_turn(self):
        for turn_s, order in ((600, "t1 t2 t3 s1 s2 s3"), (0, "s1 s2 s3 t1 t2 t3")):
            self.settings(turn_s=turn_s, shared=1)
            self.log.unlink(missing_ok=True)
            jobs = []
            with self.held_queue():  # By a timed job.
                for name in ("s1", "t1", "s2", "t2", "s3", "t3"):
                    jobs.append(
                        self.start("run", *(["--timed"] if name[0] == "t" else []), "--", *self.sleeper(name, 0))
                    )
                    self.until(lambda: len(list((self.state / "active").iterdir())) == len(jobs) + 1)
            for job in jobs:
                self.assertEqual(job.wait(60), 0, job.stdout.read())
                job.stdout.close()
            self.assertEqual(" ".join(sorted(self.spans(), key=lambda name: self.spans()[name])), order)

    def test_long_timed_job_lets_shared_jobs_in(self):
        self.settings(turn_s=0)
        long = self.job("time", self.host("long"), "--pairs", "2", "--cold", "--env", "FAKE_TOOL=1")
        self.until(lambda: self.starts() == 1)
        others = []
        for name in ("t1", "s1"):
            others.append(self.start("run", *(["--timed"] if name[0] == "t" else []), "--", *self.sleeper(name, 0)))
            self.until(lambda: len(list((self.state / "active").iterdir())) == len(others) + 1)

        def let_runs_end():
            for run in (self.state / "jobs" / long / "out").iterdir():
                (run / "tool-ran").touch()
            return self.load(long)["status"] == "done"

        self.until(let_runs_end)
        for job in others:
            self.assertEqual(job.wait(60), 0, job.stdout.read())
            job.stdout.close()
        self.assertLess(self.spans()["s1"], self.spans()["t1"])

    def test_no_shared_job_moves_back(self):
        def job(name, turn, **state):
            return dict(id=name, turn=turn, timed=name[0] == "t", status="queued") | state

        running = job("t1", -3, status="running", batch=time.time() - 601)
        jobs = [running, job("s1", -3), job("s2", 0), job("t2", 0), job("s3", 4), job("t3", 5)]
        with (
            unittest.mock.patch.object(bench, "active", lambda: jobs),
            unittest.mock.patch.object(bench, "save") as save,
        ):
            bench.order_after(running, 600)
        turns = {s["id"]: s["turn"] for s in jobs} | {s["id"]: s["turn"] for (s,), _ in save.call_args_list}
        self.assertEqual(turns, dict(t1=-3, s1=-6, s2=-5, s3=-4, t2=0, t3=5))

    def test_build_budget(self):
        names = ("JOBS", "CARGO_BUILD_JOBS", "CMAKE_BUILD_PARALLEL_LEVEL", "VULKAN_JOBS")
        for name in names:
            self.env.pop(name, None)

        def budget(*args):
            done = self.bench("run", *args, "--", "env", check=True)
            env = dict(line.split("=", 1) for line in done.stdout.splitlines() if "=" in line)
            return [env.get(name) for name in names]

        self.settings(shared=2)
        jobs = max(1, len(os.sched_getaffinity(0)) // 2)
        self.assertEqual(budget(), [str(jobs)] * 3 + [str(min(2, jobs))])
        self.assertEqual(budget("--timed"), [None] * 4)
        self.env["JOBS"] = "1"
        self.assertEqual(budget(), ["1", "1", "1", "1"])
        self.env["JOBS"] = "16"
        self.assertEqual(budget(), ["16", "16", "16", "2"])
        self.env.update(zip(names, ("7", "8", "9", "10")))
        self.assertEqual(budget(), ["7", "8", "9", "10"])

    def test_shots_budget(self):
        self.settings(shared=1000)
        self.env["JOBS"] = "99"
        self.env["CARGO_BUILD_JOBS"] = "7"
        self.env["CMAKE_BUILD_PARALLEL_LEVEL"] = "8"
        self.env["VULKAN_JOBS"] = "6"
        job = self.job(
            "shots",
            self.host("budget"),
            "--cold",
            "--env",
            "CMAKE_BUILD_PARALLEL_LEVEL=9",
            "--wrap",
            """sh -c 'echo "$JOBS $CARGO_BUILD_JOBS $CMAKE_BUILD_PARALLEL_LEVEL $VULKAN_JOBS" > budget; exec "$@"' sh""",
        )
        self.wait(job)
        self.assertEqual((self.state / "jobs" / job / "out/candidate/budget").read_text(), "1 1 9 1\n")

    def test_long_debug_gives_way_to_regular_jobs(self):
        # These are the fields written by older supervisors, with no job class or priority.
        running = dict(id="1", owner="a", status="running", timed=False, label="debug", limit_s=601)
        debug = running | dict(id="2", status="queued")
        settings = bench.DEFAULTS | dict(shared=2)
        self.assertIsNone(bench.blocker("2", [running, debug], settings))
        for other in (dict(label="make"), dict(label="shots fake"), dict(limit_s=600)):
            jobs = [running, debug, debug | dict(id="3") | other]
            self.assertIsNone(bench.blocker("3", jobs, settings))
            self.assertIn("debug", bench.blocker("2", jobs, settings))
            self.assertIsNotNone(bench.blocker("3", jobs, settings | dict(debug_slots=2)))
            self.assertIsNotNone(bench.blocker("3", jobs, settings | dict(long_debug_s=601)))
            self.assertIsNotNone(bench.blocker("3", jobs, settings | dict(shared=1)))
        jobs = [running, debug, debug | dict(id="3", label="debug")]
        del jobs[-1]["limit_s"]
        self.assertIsNone(bench.blocker("3", jobs, settings))
        jobs.insert(2, debug | dict(id="time", timed=True))
        self.assertIn("timed", bench.blocker("3", jobs, settings))
        # A regular job stuck behind a timed job does not hold back a long debug job ahead of the timed job.
        self.assertIsNone(bench.blocker("2", jobs, settings))

    def test_long_debug_uses_idle_slots(self):
        self.settings(shared=2)
        jobs = [self.start("debug", "--reason", "stress", "--", *self.sleeper(name, 1.5)) for name in ("a", "b")]
        for job in jobs:
            self.assertEqual(job.wait(30), 0, job.stdout.read())
            job.stdout.close()
        spans = self.spans()
        self.assertLess(max(a for a, _ in spans.values()), min(b for _, b in spans.values()))

    def test_shared_limit(self):
        self.settings(shared=2)
        jobs = [self.start("run", "--", *self.sleeper(f"s{i}", 1.5)) for i in range(4)]
        for job in jobs:
            job.wait(60)
            job.stdout.close()
        spans = self.spans()
        overlap = [sum(a <= at < b for a, b in spans.values()) for at, _ in spans.values()]
        self.assertEqual(max(overlap), 2)

    def test_turns_and_reasons(self):
        host = self.host("one")
        with self.held_queue():
            many = [self.job("time", host, "--pairs", "1", "--env", f"N={i}") for i in range(3)]
            other = self.job("time", host, "--pairs", "1", "--env", "N=other", cwd="b")
            self.until(lambda: "behind" in self.load(other)["reason"] or "waits for" in self.load(other)["reason"])
            text = self.bench("status").stdout
            self.assertEqual(text.count("queued"), 4, text)
            self.assertIn("(sh, a)", text)
        self.wait(*many, other)
        order = sorted([*many, other], key=lambda j: self.load(j)["started"])
        self.assertLess(order.index(other), 2, "one owner's series held back another owner")

    def test_dead_supervisor(self):
        job = self.job("time", self.host("dies"), "--env", "FAKE_SLEEP=60")
        self.until(lambda: self.starts() == 1)
        child = next(iter(self.members(job)))
        supervisor = next(
            int(p.parent.name)
            for p in Path("/proc").glob("[0-9]*/cmdline")
            if f"supervise\0{job}".encode() in self.read(p)
        )
        os.kill(supervisor, signal.SIGKILL)
        self.assertEqual(self.bench("run", "--timed", "--", "true").returncode, 0)
        self.assertEqual(self.load(job)["status"], "lost")
        self.until(lambda: not Path(f"/proc/{child}").exists())
        self.wait(job, code=1)

    @staticmethod
    def read(path):
        try:
            return path.read_bytes()
        except OSError:
            return b""

    def members(self, job):
        with unittest.mock.patch.object(bench, "STATE", self.state):
            return bench.members(job)

    def current(self):
        self.until(lambda: any((self.state / "active").glob("*")))
        return next((self.state / "active").iterdir()).name

    def test_dead_supervisor_of_a_command(self):
        spike = [
            sys.executable,
            BENCH.parent / "spike.py",
            "x.so",
            "--host",
            self.dir / "loop",
            "--seconds",
            "60",
            "--loading",
            "0",
        ]
        (self.dir / "loop").write_text("#!/bin/sh\nsleep 61\n")
        (self.dir / "loop").chmod(0o755)
        # Spike starts its host in a session of its own.
        for count, command in ((3, ["sh", "-c", "sleep 61 & setsid sleep 61 & sleep 61; true"]), (2, spike)):
            run = self.start("run", "--timed", "--", *command)
            job = self.current()
            self.until(lambda: len(self.members(job)) > count)
            run.kill()
            run.wait()
            run.stdout.close()
            self.assertEqual(self.bench("run", "--timed", "--", "true").returncode, 0)
            self.assertFalse(self.members(job))

    def test_nothing_outlives_a_command(self):
        done = self.bench("run", "--timed", "--", "sh", "-c", "setsid sleep 61 >/dev/null 2>&1 & echo $CAFE_BENCH_ID")
        self.assertFalse(self.members(done.stdout.strip()))
        marker = self.dir / "outlived"
        clean = f"env -i sh -c 'sleep 1.5; touch {marker}' >/dev/null 2>&1 &"
        self.assertEqual(self.bench("run", "--timed", "--", "sh", "-c", clean).returncode, 0)
        time.sleep(2)
        self.assertFalse(marker.exists())
        done = self.bench("run", "--", "sh", "-c", "(sleep .1 &); sleep 1.5; ps --ppid $PPID -o stat=")
        self.assertNotIn("Z", done.stdout)
        control, terminal = os.openpty()
        run = subprocess.Popen(
            [sys.executable, BENCH, "run", "--limit", ".02", "--", "sh", "-c", "sleep 62 & wait"],
            env=self.env,
            cwd=self.dir,
            stdin=terminal,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        job = self.current()
        self.assertEqual(run.wait(30), 1)
        self.assertFalse(self.members(job))
        os.close(control)
        os.close(terminal)

    def test_same_job_number_in_two_benches(self):
        tag, jobs = self.dir.name, {}
        # A copy of the bench from before the folder was recorded leaves it out.
        for name, state in (("mine", self.state), ("other", self.dir / "other"), ("older", None)):
            env = {k: v for k, v in os.environ.items() if k != bench.OWNER} | {bench.TAG: tag}
            jobs[name] = subprocess.Popen(
                ["sleep", "61"], env=env | ({bench.OWNER: str(state.resolve())} if state else {})
            )
            self.addCleanup(jobs[name].wait)
            self.addCleanup(jobs[name].kill)
        self.until(lambda: len(self.members(tag)) >= 2)
        with unittest.mock.patch.object(bench, "STATE", self.state):
            bench.kill_job(tag)
        self.assertEqual([jobs["mine"].wait(10), jobs["older"].wait(10)], [-signal.SIGKILL] * 2)
        self.assertIsNone(jobs["other"].poll())

    def test_killing_starts_nothing_new(self):
        marker, tag, kill = self.dir / "went-on", self.dir.name, os.kill
        # These tests can run in a bench job themselves.
        env = {k: v for k, v in os.environ.items() if k != bench.OWNER} | {bench.TAG: tag}
        shell = subprocess.Popen(["sh", "-c", f"sleep 61 | (read x; touch {marker})"], env=env)
        self.until(lambda: len(self.members(tag)) >= 3)

        def slow_kill(pid, number):
            kill(pid, number)
            time.sleep(0.1)  # As on a busy machine. The reader must not go on when sleep is gone.

        with unittest.mock.patch("os.kill", slow_kill):
            bench.kill_job(tag)
        shell.wait(10)
        self.assertFalse(marker.exists())

    def test_survives_the_session(self):
        if not bench.own_scope():
            self.skipTest("no systemd user session")
        job = self.job("time", self.host("scoped"), "--env", "FAKE_SLEEP=2", "--pairs", "1")
        self.until(lambda: self.starts() == 1)
        cgroup = Path(f"/proc/{next(iter(self.members(job)))}/cgroup").read_text()
        self.assertNotEqual(cgroup, Path("/proc/self/cgroup").read_text())
        self.wait(job)

    def test_submitted_inside_a_job(self):
        submit = [
            sys.executable,
            BENCH,
            "submit",
            "time",
            "fake",
            "--host",
            self.host("inner"),
            "--recomp",
            self.dir / "recomp",
            "--env",
            "FAKE_SLEEP=1",
            "--pairs",
            "1",
        ]
        done = self.bench("run", "--", *submit)
        self.wait(done.stdout.split()[0])

    def test_first_submissions_at_once(self):
        jobs = [
            self.start("submit", "shots", "fake", "--host", self.host(f"h{i}"), "--recomp", self.dir / "recomp")
            for i in range(6)
        ]
        for job in jobs:
            text = job.communicate(timeout=60)[0]
            self.assertEqual(job.returncode, 0, text)
        self.assertEqual(len([p for p in (self.state / "nand").iterdir() if p.is_dir()]), 1)

    def test_damaged_and_lost_jobs(self):
        host = self.host("again")
        job = self.job("shots", host, "--wait").split()[0]
        path = self.state / "jobs" / job / "state.json"
        path.write_text(json.dumps(self.load(job) | dict(status="lost", exit=1)))
        self.assertNotEqual(self.job("shots", host).split()[0], job)
        (self.state / "jobs/0000-000000-000000").mkdir()
        (self.state / "jobs/0000-000000-000001").mkdir()
        unfinished = {k: v for k, v in self.load(job).items() if k != "ended"} | dict(status="queued")
        (self.state / "jobs/0000-000000-000001/state.json").write_text(json.dumps(unfinished))
        self.assertEqual(self.bench("status").returncode, 0)

    def test_prune_keeps_what_jobs_use(self):
        with self.held_queue():
            job = self.job("shots", self.host("pruned"))
            unused, older, active = (self.state / name for name in ("hosts/unused", "jobs/older", "active/older"))
            unused.mkdir()
            self.settings(keep_s=0)
            with unittest.mock.patch.object(bench, "STATE", self.state), bench.locked():
                # Another worktree can have an older bench, whose jobs name no storages.
                spec = json.loads((self.state / "jobs" / job / "spec.json").read_text())
                older.mkdir()
                (older / "spec.json").write_text(json.dumps({k: v for k, v in spec.items() if k != "storages"}))
                active.touch()
                bench.prune()
                active.unlink()
            self.assertFalse(unused.exists())
            self.settings()
        self.wait(job)

    def test_prune_keeps_images_in_use(self):
        old, new = self.host("i1"), self.host("i2")
        self.wait(self.job("shots", new))
        with self.held_queue():
            job = self.job("shots", new, "--base", old)
            captures = {p.name for p in (self.state / "captures").iterdir()}
            self.assertEqual(len(captures), 1)
            self.settings(keep_s=0.3)
            time.sleep(1)
            self.job("shots", self.host("i3"))
            self.assertLessEqual(captures, {p.name for p in (self.state / "captures").iterdir()})
        self.wait(job)

    def test_limits(self):
        done = self.bench("run", "--limit", ".01", "--", "sleep", "30")
        self.assertEqual(done.returncode, 1)
        self.assertIn("time limit", done.stderr)
        self.assertEqual(self.bench("run", "--limit", ".001", "--", "sleep", ".15").returncode, 1)
        job = self.job("time", self.host("slow"), "--limit", ".02", "--env", "FAKE_SLEEP=60")
        self.wait(job, code=1)
        self.assertIn("time limit", self.load(job)["reason"])

    def test_unattended_job_expires(self):
        self.settings(unattended_s=1)
        with self.held_queue():
            job = self.job("time", self.host("nobody"))
            self.until(lambda: self.load(job)["status"] == "failed")
        self.assertIn("nobody waited", self.load(job)["reason"])

    def test_cancel_and_exit_status(self):
        job = self.job("time", self.host("cancelled"), "--env", "FAKE_SLEEP=60")
        self.until(lambda: self.starts() == 1)
        self.assertEqual(self.bench("cancel", job).returncode, 0)
        self.until(lambda: self.load(job)["status"] == "cancelled")
        self.assertEqual(self.bench("run", "--", "sh", "-c", "exit 7").returncode, 7)
        self.assertEqual(self.bench("run", "--", "sh", "-c", "kill -TERM $$").returncode, 143)
        last = max(p.name for p in (self.state / "jobs").iterdir())
        self.assertEqual(self.bench("wait", last).returncode, 143)
        nested = [sys.executable, BENCH, "run"]
        self.assertEqual(self.bench("run", "--timed", "--", *nested, "--", "true").returncode, 0)
        self.assertNotEqual(self.bench("run", "--", *nested, "--timed", "--", "true").returncode, 0)

    def test_input_is_fixed_at_submit(self):
        with self.held_queue():
            job = self.job("shots", self.host("build"))
            (self.dir / "build").write_text("#!/bin/false\n")
        self.wait(job)
        with self.held_queue():
            job = self.job("shots", self.host("other", color=99))
            (self.dir / "recomp/iosu/iosu.so").write_text("new")
        self.wait(job, code=1)
        self.assertIn("changed after", self.load(job)["reason"])

    def build(self, name):
        """A build folder with a host and recompiled code of its own."""
        for path in ("bundles/fake/fake.so", "iosu/iosu.so", "root/app.so"):
            (self.dir / name / path).parent.mkdir(parents=True)
            (self.dir / name / path).write_text(name)
        (self.dir / name / "host").mkdir()
        return self.host(f"{name}/host/cafe")

    def test_each_side_runs_the_code_of_its_own_build(self):
        new, old, lone = self.build("new"), self.build("old"), self.host("a/lone")
        recomp = self.dir / "recomp"
        (recomp / "bundles/fake/fake.so").write_text("other")
        (recomp / "iosu/iosu.so").write_text("other")
        (recomp / "root/app.so").write_text("other")
        known = set()
        for args, candidate, baseline in (
            (["--base", old], "new", "old"),
            (["--base", lone], "new", "new"),  # No code of its own.
            (["--base", old, "--recomp", recomp], "other", "other"),
            (["--base", old, "--base-recomp", recomp], "new", "other"),
            (["--base-recomp", recomp], "new", "other"),
        ):
            with self.subTest(args=args[::2]):
                fresh = ["--fresh", "--reason", "test"]
                done = self.bench("submit", "shots", "fake", "--host", new, *fresh, *args)
                self.assertEqual(done.returncode, 0, done.stderr)
                job = self.state / "jobs" / done.stdout.strip()
                self.wait(job.name)
                base = str(args[1].relative_to(self.dir)) if args[0] == "--base" else "new/host/cafe"
                sides = dict(candidate=("new/host/cafe", *[candidate] * 4), baseline=(base, *[baseline] * 4))
                ran, warmed = {}, set()
                for log in (job / "out").glob("*/log.txt"):
                    host, _, *code = log.read_text().splitlines()[0].split()
                    if log.parent.name.startswith("warmup-"):
                        warmed.add((host, *code))
                    else:
                        ran[log.parent.name] = (host, *code)
                self.assertEqual(ran, sides)
                # Shader caches of an earlier case are used again.
                self.assertEqual(warmed, set(sides.values()) - known)
                known |= warmed
                result = (job / "result.txt").read_text()
                folders = [str(self.dir / {"other": "recomp"}.get(name, name)) for name in (candidate, baseline)]
                text = f"candidate {folders[0]}" if candidate != baseline else folders[0]
                self.assertRegex(result, f"recompiled code: .*{re.escape(text)}\n")

    def test_a_baseline_without_the_title_is_an_error(self):
        new, old = self.build("new"), self.build("old")
        (self.dir / "old/bundles/fake/fake.so").unlink()
        done = self.bench("submit", "shots", "fake", "--host", new, "--base", old)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn(f"{self.dir / 'old/bundles/fake/fake.so'}", done.stderr)

    def test_code_that_changes_between_runs_stops_the_job(self):
        new, old = self.build("new"), self.build("old")
        # The new host comes first, and rebuilds the code that the old one is about to run.
        iosu, text = self.dir / "old/iosu/iosu.so", new.read_text()
        new.write_text(text.replace("code = ", f"Path({str(iosu)!r}).write_text('late')\ncode = ", 1))
        job = self.bench("submit", "shots", "fake", "--host", new, "--base", old).stdout.strip()
        self.wait(job, code=1)
        self.assertIn(f"{self.dir / 'old'} changed after", self.load(job)["reason"])

    def test_nothing_is_kept_of_a_run_whose_code_changed(self):
        new = self.build("new")
        iosu, text = self.dir / "new/iosu/iosu.so", new.read_text()
        new.write_text(text.replace("code = ", f"Path({str(iosu)!r}).write_text('late')\ncode = ", 1))
        for args in ([], ["--cold"]):  # Without a warm-up, the run that makes the images comes first.
            iosu.write_text("new")
            self.wait(self.bench("submit", "shots", "fake", "--host", new, *args).stdout.strip(), code=1)
            for kind in ("captures", "seeds", "results"):
                self.assertEqual(list((self.state / kind).glob("*")), [], kind)

    def test_changed_code_of_the_baseline_stops_the_job(self):
        new, old = self.build("new"), self.build("old")
        with self.held_queue():
            job = self.bench("submit", "shots", "fake", "--host", new, "--base", old).stdout.strip()
            (self.dir / "old/iosu/iosu.so").write_text("changed")
        self.wait(job, code=1)
        self.assertIn(f"{self.dir / 'old'} changed after", self.load(job)["reason"])

    def test_images_and_reuse(self):
        old, same, new = self.host("old"), self.host("same", color=11), self.host("new", color=200)
        self.assertEqual(self.submit("shots", same, "--base", old, "--wait").returncode, 0)
        runs = self.starts()
        done = self.submit("shots", same, "--base", old, "--wait")
        self.assertIn("shot_tv.png: within limits", done.stdout)
        self.assertIn("same job exists", done.stderr)
        self.assertEqual(self.starts(), runs)
        done = self.submit("shots", new, "--base", old, "--wait")
        self.assertEqual(done.returncode, 1)
        self.assertIn("shot_tv.png: DIFFERENT", done.stdout)
        self.assertEqual(self.starts(), runs + 2, "the baseline images were not reused")
        for change in (["--env", "N=1"], ["--frames", "2"]):
            runs = self.starts()
            self.submit("shots", same, "--wait", *change)
            self.assertGreater(self.starts(), runs, change)
        self.driver("2")
        runs = self.starts()
        self.submit("shots", same, "--base", old, "--wait")
        self.assertGreater(self.starts(), runs + 1)
        self.assertEqual(self.bench("nand").returncode, 0)
        runs = self.starts()
        self.submit("shots", same, "--base", old, "--wait")
        self.assertGreater(self.starts(), runs + 1)
        self.assertNotEqual(self.submit("shots", same, "--fresh").returncode, 0)

    def test_images_must_exist_and_be_captured_twice(self):
        done = self.submit("shots", "/usr/bin/true", "--cold", "--wait")
        self.assertEqual(done.returncode, 1)
        self.assertIn("did not capture shot_tv.png", done.stdout)
        host = self.host("twin")
        self.assertEqual(self.submit("shots", host, "--base", host, "--wait").returncode, 0)
        self.assertEqual(self.starts(), 3)  # A warmup and a capture for each side.

    def test_policy_is_part_of_a_result(self):
        host = self.host("policy")
        self.submit("time", host, "--pairs", "1", "--wait")
        self.settings(other_cpu_percent=900)
        runs = self.starts()
        self.submit("time", host, "--pairs", "1", "--wait")
        self.assertGreater(self.starts(), runs)

    def test_timing(self):
        old, new = self.host("old"), self.host("new", cost=8.0)
        done = self.submit("time", new, "--base", old, "--wait", "--pairs", "3")
        self.assertRegex(done.stdout, r"CHANGED: .*render CPU, ms per frame \+60\.0%")
        self.assertRegex(
            done.stdout, r"render CPU, ms per frame \| 5\.000 .*\| 8\.000 .*\| \+60\.0% \| \*\*changed\*\* \| 0\.0%"
        )
        self.assertRegex(done.stdout, r"GPU, ms per frame .*\+0\.0% \| no change found \| 0\.0% \| 0\.5%")
        self.assertIn("renderer mode: performance", done.stdout)
        self.assertEqual(self.starts(), 8)  # One warmup and three runs of each build.
        order = [line.split()[1] for line in self.log.read_text().splitlines() if line.startswith("start")]
        runs = [name for i, name in enumerate(order) if name not in order[:i] or i > order.index("new") + 1]
        self.assertEqual(runs[-4:], ["new", "old", "old", "new"])
        # Runs of an earlier job are no baseline, because the machine differs between jobs.
        self.submit("time", self.host("third"), "--base", old, "--wait", "--pairs", "3")
        self.assertEqual(self.starts(), 8 + 7)
        self.assertNotEqual(self.submit("time", new, "--pairs", "11").returncode, 0)

    def replay(self, *args, pairs=3, name="player"):
        path = self.dir / name
        path.write_text(REPLAYER % sys.executable)
        path.chmod(0o755)
        (self.state / "replays").mkdir(exist_ok=True)
        (self.state / "replays/scene.latte").write_text("recorded")
        command = ["submit", "replay", "scene", "--host", path, "--wait", "--pairs", pairs, *args]
        done = self.bench(*command)
        self.assertNotIn("Traceback", done.stderr)
        return done

    def test_replay_tells_new_frames_from_known_ones(self):
        done = self.replay("--base-env", "A=1", "--host-env", "FAKE_COST=3")
        self.assertEqual(done.returncode, 0, done.stdout)
        text = done.stdout
        self.assertIn("IMAGES SAME in all 14 frames", text)
        changed = r"CHANGED: elapsed, ms per frame \+50\.0%, all CPU, ms per frame \+50\.0%"
        for part in ("WARM", "NEW", "COLD"):
            self.assertRegex(text, rf"{part}: {changed}")
            self.assertRegex(text, rf"{part}: NO CHANGE FOUND.*GPU, ms per frame 0\.5%")
        warm, new, cold = (text.split(f"{title}:\n")[1].split("\n\n")[0] for title in bench.PIECES.values())
        # 11 frames of 2 ms and one of 16, after two slow ones at each restart. New frames are the last 4 and cold ones the first 10.
        self.assertRegex(warm, r"\| render thread CPU, ms per frame \| 3\.167 .*\| 4\.750 .*\*\*changed")
        self.assertRegex(warm, r"\| worst repeatable frame, elapsed ms \| 16\.00 .*\| 24\.00")
        self.assertRegex(new, r"\| elapsed, ms per frame \| 20\.000 .*\| 30\.000")
        self.assertRegex(cold, r"\| elapsed, ms per frame \| 34\.000 .*\| 51\.000")
        self.assertRegex(cold, r"\| render thread CPU, ms per frame \| 34\.000 .*\| 51\.000 .*\+50\.0% \| +\|")
        self.assertIn("renderer mode: performance", text)
        job = re.search(r"jobs/([\d-]+)/runs", text)[1]
        self.assertTrue(self.load(job)["timed"])
        runs = [
            json.loads(line)["side"][0] for line in (self.state / "jobs" / job / "runs.jsonl").read_text().splitlines()
        ]
        self.assertEqual("".join(runs), "bccbbc")
        # The same question has its answer, until the capture changes.
        self.assertIn("same job exists", self.replay("--base-env", "A=1", "--host-env", "FAKE_COST=3").stderr)

    def test_replay_of_a_capture_that_changes_stops(self):
        done = self.replay("--host-env", "FAKE_EDIT=1")
        self.assertEqual(done.returncode, 1, done.stdout)
        self.assertIn("changed after the job was submitted", done.stdout)

    def test_replay_of_other_images_is_no_gain(self):
        for setting, text in (
            ("FAKE_WRONG=1", "IMAGES DIFFER in 1 of 14 frames, first in 3, on TV"),
            ("FAKE_LOOSE=1", "IMAGES UNSTABLE: candidate draws 1 of 14"),
            ("FAKE_SKIP=7", "DRAWS SKIPPED in each pass: baseline 0, candidate 7"),
        ):
            done = self.replay("--host-env", setting, "--host-env", "FAKE_COST=1")
            self.assertEqual(done.returncode, 1, done.stdout)
            self.assertIn(text, done.stdout)
            for part in ("WARM", "NEW", "COLD"):
                self.assertIn(f"{part}: NO SPEED CLAIM", done.stdout)
            self.assertNotRegex(done.stdout, r"(?i)\bchanged\b")
            self.assertIn("| all CPU, ms per frame |", done.stdout)

    def test_replay_that_skips_draws_only_when_timed(self):
        done = self.replay("--host-env", "FAKE_SKIP_TIMED=1", "--host-env", "FAKE_COST=1")
        self.assertEqual(done.returncode, 1, done.stdout)
        self.assertIn("candidate-1 skipped 1 draws in a pass, but 0 with its images read", done.stdout)
        self.assertNotIn("CHANGED", done.stdout)

    def test_incomplete_new_frames_are_no_gain(self):
        for frame, void, other in ((2, "COLD", "NEW"), (12, "NEW", "COLD")):
            done = self.replay("--host-env", f"FAKE_LATE={frame}", "--host-env", "FAKE_COST=1")
            self.assertEqual(done.returncode, 3, done.stdout)
            self.assertIn(f"{void}: NO SPEED CLAIM: candidate did not draw 1 frames completely", done.stdout)
            self.assertNotIn(f"{void}: CHANGED", done.stdout)
            for part in (other, "WARM"):
                self.assertIn(f"{part}: CHANGED", done.stdout)

    def test_replay_shows_a_wait_for_a_shader(self):
        for frame, part, other in ((1, "COLD", "NEW"), (11, "NEW", "COLD")):
            text = self.replay("--base-env", "A=1", "--host-env", f"FAKE_STALL=400:{frame}").stdout
            self.assertRegex(text, rf"{part}: CHANGED: elapsed, .*worst frame, elapsed ms \+")
            self.assertNotIn("WARM: CHANGED", text)
            self.assertNotIn(f"{other}: CHANGED", text)

    def test_replay_shows_a_frame_that_is_slow_once(self):
        text = self.replay("--base-env", "A=1", "--host-env", "FAKE_SPIKE=1").stdout
        warm = text.split("WARM, ")[1]
        self.assertRegex(warm, r"\| worst repeatable frame, elapsed ms \| 16\.00 .*\| 16\.00 .*no change")
        self.assertRegex(warm, r"\| worst frame, elapsed ms \| 16\.00 .*\| 52\.00 .*changed")
        self.assertRegex(warm, r"\| worst frame, GPU ms \| 1\.00 .*\| 99\.00 .*changed")

    def test_replay_that_breaks(self):
        done = self.replay("--env", "FAKE_CRASH=baseline-2", "--base-env", "A=1")
        self.assertEqual(done.returncode, 1)
        self.assertIn("the replay ended with status 1: replay broke", done.stdout)
        self.assertRegex(
            done.stdout, r"STOPPED before the end(.|\n)*IMAGES SAME(.|\n)*\| elapsed, ms per frame \| 3\.167"
        )
        self.assertIn("no capture", self.bench("submit", "replay", "nothing", "--host", self.dir / "player").stderr)

    def test_gpu_fault_stops_a_job(self):
        self.kernel_log("Dec 31 23:39:12 pc kernel: amdgpu 0000:03:00.0: ring gfx_0.0.0 timeout, signaled seq=1")
        for done in (self.replay(), self.submit("time", self.host("hung"), "--pairs", "1", "--wait")):
            self.assertEqual(done.returncode, 1)
            self.assertIn("the kernel reported a GPU fault during", done.stdout)
        self.assertEqual(self.starts(), 1)
        self.kernel_log(
            "Dec 31 23:36:58 pc kernel: amdgpu 0000:03:00.0: VM memory stats for proc cafe is non-zero when fini"
        )
        self.assertEqual(self.replay("--fresh", "--reason", "again").returncode, 0)

    def test_steady_gpu_clock(self):
        drm = self.dir / "drm"
        for node, size in (("renderD128", 1), ("renderD129", 9)):
            (drm / node / "device").mkdir(parents=True)
            (drm / node / "device/mem_info_vram_total").write_text(str(size))
        calls, opened, closed = [], [], []

        def ioctl(node, number, data):
            calls.append((node, number, struct.unpack("=IIIi", data)))
            data[:4] = struct.pack("=I", 7)

        real = bench.Path
        with (
            unittest.mock.patch.object(bench, "Path", lambda p: drm if p == "/sys/class/drm" else real(p)),
            unittest.mock.patch.object(bench.os, "open", lambda path, flags: opened.append(str(path)) or 5),
            unittest.mock.patch.object(bench.os, "close", closed.append),
            unittest.mock.patch.object(bench.fcntl, "ioctl", ioctl),
        ):
            with bench.steady_gpu_clock() as note:
                self.assertEqual((note, closed), ("GPU clock: held steady", []))
            self.assertEqual((opened, closed), (["/dev/dri/renderD129"], [5]))
            self.assertEqual(calls, [(5, 0xC0106442, (1, 0, 0, 0)), (5, 0xC0106442, (6, 1, 7, 0))])
            drm = self.dir / "empty"
            with bench.steady_gpu_clock() as note:
                self.assertIn("GPU CLOCK NOT HELD: only the amdgpu driver", note)

    def test_never_beside(self):
        self.settings(never_beside=["unwanted"])
        job = self.job("time", self.host("lonely"), "--env", "FAKE_SLEEP=60")
        self.until(lambda: self.starts() == 1)
        other = subprocess.Popen(
            [sys.executable, "-c", "import ctypes, time; ctypes.CDLL(None).prctl(15, b'unwanted'); time.sleep(61)"]
        )
        self.addCleanup(other.wait)
        self.addCleanup(other.kill)
        self.until(lambda: self.load(job)["status"] == "failed")
        self.assertIn("unwanted runs, which must not share the GPU", self.load(job)["reason"])
        self.assertFalse(self.members(job))
        # Work that does not draw goes on.
        self.assertEqual(self.bench("run", "--", "sleep", "1.5").returncode, 0)

    def test_one_build_with_two_settings(self):
        host = self.host("both")
        done = self.submit("time", host, "--host-env", "FAKE_SLEEP=.01", "--env", "N=1", "--wait", "--pairs", "3")
        self.assertIn("settings: baseline N=1, candidate FAKE_SLEEP=.01 N=1", done.stdout)
        self.assertRegex(done.stdout, r"render CPU, ms per frame \| 5\.000 .*\| 5\.000 .*\| no change found")

    def test_end_of_the_title_is_not_timed(self):
        job = self.job("time", self.host("ends"), "--pairs", "1", "--wait").split()[0]
        folder = self.state / "jobs" / job
        frames = re.findall(r"Latte frame (\d+)", (folder / "out/candidate-1/log.txt").read_text())
        self.assertEqual(int(frames[-1]), 22 + bench.RUN_ON)
        self.assertTrue(json.loads((folder / "runs.jsonl").read_text())["threads"])

    def test_slow_reader_still_times_the_title(self):
        # The supervisor stands still from the last timed frame until a second after the last one, as on a busy machine.
        job = self.job("time", self.host("waits"), "--pairs", "1", "--env", "FAKE_PAUSE=22")
        self.wait(job)

    def test_lone_run_of_a_broken_pair_is_shown(self):
        pair = {side: self.run_of() for side in ("baseline", "candidate")}
        lines = "\n".join(bench.report(self.SPEC, [pair, pair, dict(baseline=self.run_of(render=7.125))])[1])
        self.assertRegex(lines, r"other side is missing: baseline-3, render CPU, ms per frame 7\.125")

    def test_any_failure_keeps_what_was_measured(self):
        job = unittest.mock.Mock(config=dict(quiet_wait_s=0), dir=self.dir)
        with (
            unittest.mock.patch.object(bench, "run_once", side_effect=[self.run_of(), OSError("full")]),
            self.assertRaises(OSError),
        ):
            bench.time_job(job, self.SPEC)
        self.assertIn("| render CPU, ms per frame | 100.000", (self.dir / "result.txt").read_text())

    def test_gpu_time_of_late_batches(self):
        usage = dict(at=0, own=0, busy=0, delay={}, threads={}, others={}, gpu_others={}, counters={})
        late = [dict(interval=5, gpu=2, gpu_batches=2), dict(interval=5, gpu=0, gpu_batches=0)] * 5
        self.assertEqual(bench.summarize(late, usage, usage | dict(at=1), [], [])["gpu"], 1)
        none = [dict(interval=5, gpu=0, gpu_batches=0)] * 5
        self.assertIsNone(bench.summarize(none, usage, usage | dict(at=1), [], [])["gpu"])

    def test_works_without_counters(self):
        with unittest.mock.patch.object(bench.Counters, "PERF_EVENT_OPEN", None):
            counters = bench.Counters()
            self.addCleanup(counters.close)
            counters.here.settimeout(5)
            counters.attach()
            self.assertEqual([counters.read(), counters.read()], [{}, {}])

    def test_crash_keeps_what_was_measured(self):
        host = self.host("crash")
        done = self.submit("time", host, "--base", host, "--env", "FAKE_CRASH=baseline-2", "--wait", "--pairs", "3")
        self.assertEqual(done.returncode, 1)
        self.assertRegex(done.stdout, r"status 1: .*context is lost.*The GPU was reset during the run")
        self.assertRegex(done.stdout, r"STOPPED before the end(.|\n)*render CPU, ms per frame \| 5\.000 \| 5\.000")

    @staticmethod
    def run_of(noise=lambda: 1, factor=1, **changes):
        keys = [key for part in (*bench.LIVE, *bench.REPLAY) for rows in part[1:] for _, key, _ in rows]
        costs = {key: 100 * noise() * factor for key in keys}
        return costs | dict(other_cores=0.1, other_gpu=0, threads=[], others=[], gpu_others=[]) | changes

    SPEC = dict(
        kind="time",
        host="h",
        base="b",
        env={},
        pairs=5,
        detect=5,
        cpus=[0, 1],
        other_cpu_percent=10,
        other_gpu_percent=10,
    )

    def test_equal_builds_rarely_differ(self):
        draw = random.Random(1)
        for count in (3, 5, 10):
            for spread in (0.3, 3):
                rows = [
                    bench.compare("render", *([draw.gauss(100, spread) for _ in range(count)] for _ in range(2)))
                    for _ in range(4000)
                ]
                self.assertLess(sum(row["changed"] for row in rows) / 4000, 0.009, (count, spread))
        self.assertFalse(bench.compare("render", [100] * 5, [100.4] * 5)["changed"])
        self.assertTrue(bench.compare("render", [100] * 5, [100.6] * 5)["changed"])
        self.assertFalse(bench.compare("missed", [0] * 5, [0, 1, 1, 1, 1])["changed"])
        self.assertTrue(bench.compare("missed", [0] * 5, [5, 4, 5, 5, 5])["changed"])
        # What just reaches the smallest change counts, as the table promises.
        row = bench.compare("render", [100] * 5, [100.5] * 5)
        self.assertEqual((row["changed"], row["catches"]), (True, 0.5))

    def test_stutter_is_no_change(self):
        """Equal builds that miss either no or three frames, in all combinations."""
        sides = list(itertools.product((0, 3), repeat=5))
        rows = [bench.compare("missed", list(a), list(b), jumpy=True) for a in sides for b in sides]
        self.assertLess(sum(row["changed"] for row in rows) / len(rows), 0.005)

    def test_made_up_pairs_keep_the_promise(self):
        """Runs with load on top in a quarter of them, through the whole policy of a job."""
        draw = random.Random(4)
        job = unittest.mock.Mock(config=dict(quiet_wait_s=0), dir=self.dir)

        def jobs(slower, count):
            found, limits = 0, []
            for _ in range(count):

                def run_once(job, spec, name, timed):
                    loud = draw.random() < 0.12
                    cost = draw.gauss(100, 1) * (1.15 if loud else 1) * (slower if name[0] == "c" else 1)
                    return self.run_of(render=cost, other_cores=1 if loud else 0.1)

                judged = {}
                table = bench.time_table

                def keep(*args):
                    lines, rows = table(*args)
                    judged.update(rows)
                    return lines, rows

                with (
                    unittest.mock.patch.object(bench, "run_once", run_once),
                    unittest.mock.patch.object(bench, "time_table", keep),
                ):
                    bench.time_job(job, self.SPEC)
                row = judged["render CPU, ms per frame"]
                found += row["changed"]
                limits.append(row["catches"])
            return found / count, statistics.median(limits)

        alarms, limit = jobs(1, 800)
        self.assertLess(alarms, 0.015)
        self.assertLess(limit, 5)
        self.assertGreater(jobs(1 + limit / 100, 400)[0], 0.75)

    def test_claimed_limit_is_true(self):
        draw = random.Random(2)
        for count, least in ((3, 0.68), (5, 0.78), (10, 0.82)):
            sets = [[[draw.gauss(100, 1) for _ in range(count)] for _ in range(2)] for _ in range(3000)]
            catches = statistics.median(bench.compare("render", *pair)["catches"] for pair in sets)
            found = sum(bench.compare("render", old, [x + catches for x in new])["changed"] for old, new in sets)
            self.assertGreater(found / 3000, least, count)
            self.assertLess(found / 3000, 0.95, count)

    def test_student(self):
        for inside, freedom, t in ((0.995, 4, 5.598), (0.995, 8, 3.833), (0.995, 18, 3.197), (0.8, 8, 1.397)):
            self.assertAlmostEqual(bench.student(inside, freedom), t, 3)

    def test_noise_is_reported_with_the_numbers(self):
        draw = random.Random(3)
        pairs = [
            {
                side: self.run_of(lambda: draw.gauss(1, 0.2), others=[("clang", 2.5)])
                for side in ("baseline", "candidate")
            }
            for _ in range(5)
        ]
        code, lines = bench.report(self.SPEC, pairs)
        text = "\n".join(lines)
        self.assertEqual(code, bench.INCONCLUSIVE)
        self.assertRegex(text, r"INCONCLUSIVE: render CPU, ms per frame differs by \d+\.\d% .*only \d+\.\d% would show")
        self.assertRegex(text, r"takes about \d+ pairs")
        self.assertIn("clang 2.50", text)
        self.assertIn("| render CPU, ms per frame | ", text)
        pairs = [{side: self.run_of() for side in ("baseline", "candidate")} for _ in range(5)]
        code, lines = bench.report(self.SPEC, pairs)
        self.assertEqual(code, 0)
        self.assertIn("NO CHANGE FOUND", lines[0])
        code, lines = bench.report(self.SPEC, pairs[:2])
        self.assertEqual(code, bench.INCONCLUSIVE)
        self.assertIn("3 or more", lines[0])
        without = [{side: run | dict(instructions=None) for side, run in pair.items()} for pair in pairs]
        code, lines = bench.report(self.SPEC, without)
        self.assertEqual(code, 0)
        self.assertIn("not measured here: instructions, M per frame", lines)

    def test_disturbed_pairs_are_left_out_when_replaced(self):
        calm = {side: self.run_of() for side in ("baseline", "candidate")}
        for loud in (dict(other_cores=0.3), dict(other_gpu=11)):
            bad = dict(calm, candidate=self.run_of(factor=2, **loud))
            lines = "\n".join(bench.report(self.SPEC, [calm] * 5 + [bad])[1])
            self.assertIn("left out 1 of 6 pairs", lines)
            self.assertNotIn("CHANGED: ", lines)
            lines = "\n".join(bench.report(self.SPEC, [calm] * 4 + [bad])[1])
            self.assertIn("disturbed 1 of 5 pairs, which still count", lines)
            self.assertRegex(lines, r"render CPU, ms per frame \| 100\.000 .*\| 120\.000")

    def measured(self, loud):
        """How many pairs a job runs when other programs disturb these."""
        job = unittest.mock.Mock(config=dict(quiet_wait_s=0), dir=self.dir)
        calm, bad = self.run_of(), self.run_of(other_cores=1)
        names = []

        def run_once(job, spec, name, timed):
            names.append(name)
            return bad if int(name.split("-")[1]) in loud else calm

        with unittest.mock.patch.object(bench, "run_once", run_once):
            code, _ = bench.time_job(job, self.SPEC)
        self.assertEqual(code, 0)
        return len(names) / 2

    def test_disturbed_pairs_are_made_up_for(self):
        self.assertEqual(self.measured([]), 5)
        self.assertEqual(self.measured([2]), 6)
        self.assertEqual(self.measured([2, 6]), 7)
        # More runs do not help where other programs never rest.
        self.assertEqual(self.measured(range(99)), 5)

    def test_waits_before_each_run_but_not_forever(self):
        job = unittest.mock.Mock(config=dict(quiet_wait_s=10), dir=self.dir)
        with (
            unittest.mock.patch.object(bench, "run_once", lambda *args, **options: self.run_of()),
            unittest.mock.patch.object(bench, "settle", side_effect=[4, 4, 2] + [0] * 7) as settle,
        ):
            bench.time_job(job, self.SPEC)
        self.assertEqual([call.args[2] for call in settle.call_args_list], [10, 6, 2] + [0] * 7)

    def test_waits_for_other_programs(self):
        job = unittest.mock.Mock()
        spec = self.SPEC | dict(cpus=[0, 1])
        ticks = iter([0, 400, 400, 400, 400, 400])
        with (
            unittest.mock.patch.object(bench, "busy_ticks", lambda cpus: next(ticks)),
            unittest.mock.patch.object(bench, "gpu_clients", lambda: {}),
        ):
            waited = bench.settle(job, spec, 60)
        self.assertTrue(3.9 < waited < 6, waited)
        self.assertIn("for other programs", job.update.call_args.kwargs["reason"])
        with unittest.mock.patch.object(bench, "busy_ticks", lambda cpus: time.monotonic() * 1000):
            self.assertLess(bench.settle(job, spec, 1), 3)
        self.assertEqual(round(bench.settle(job, spec, 0)), 0)

    def test_older_jobs_have_one_set_of_settings(self):
        spec = dict(host="h", base="b", env=dict(A="1"))
        self.assertEqual(bench.sides(spec)["baseline"]["env"], dict(A="1"))

    def test_other_programs(self):
        def usage(at, others, busy, gpu):
            idle = dict(own=0, delay={}, threads={}, counters={})
            return idle | dict(at=at, others=others, busy=busy, gpu_others=gpu)

        result = bench.summarize(
            [dict(interval=5)] * 3 + [dict(interval=12)],
            usage(0, {7: ("kworker/1-gfx", 900)}, 100, {"1": ("game", 2.0)}),
            usage(1, {7: ("kworker/1-events", 950), 8: ("clang", 25)}, 180, {"1": ("game", 2.3), "2": ("game", 0.1)}),
            [],
            [],
        )
        self.assertEqual(dict(result["others"]), {"kernel workers": 50 / bench.TICK, "clang": 25 / bench.TICK})
        self.assertEqual(result["other_cores"], 80 / bench.TICK)
        self.assertAlmostEqual(result["other_gpu"], 40)
        self.assertEqual((result["worst"], result["missed"]), (12, 1))

    @contextmanager
    def proc(self, files):
        """Let the bench read these files, by path below /proc, in order of their names."""
        root = self.dir / "proc"
        for name, text in files.items():
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            if text.startswith("/"):
                (root / name).symlink_to(text)
            else:
                (root / name).write_text(text)
        with (
            unittest.mock.patch.object(bench, "Path", lambda path: Path(str(path).replace("/proc", str(root), 1))),
            unittest.mock.patch.object(
                Path, "iterdir", lambda path: iter([path / n for n in sorted(os.listdir(path))])
            ),
        ):
            yield

    def test_a_file_that_closes_hides_no_gpu_client(self):
        about = "drm-client-id: 5\ndrm-engine-gfx: 3000000000 ns\ndrm-engine-compute: 1000000000 ns\n"
        files = {"7/comm": "game\n", "7/fd/3": "closed: not a link any more", "7/fd/4": "/dev/dri/renderD128"}
        # File 5 closes after its link was read, so it has no fdinfo.
        files |= {"7/fd/5": "/dev/dri/renderD128", "7/fd/6": "/dev/dri/renderD128"}
        files |= {"7/fdinfo/4": about, "7/fdinfo/6": about.replace("5", "6", 1)}
        with self.proc(files):
            self.assertEqual(bench.gpu_clients(), {"5": ("game", 4.0), "6": ("game", 4.0)})

    def test_a_thread_that_ends_hides_no_other(self):
        pid = os.getpid()
        stat = "1 (worker) S" + " 0" * 10 + " 7 5 0 0"
        files = {f"{pid}/task/{task}/stat": stat for task in (1, 3)}
        files |= {f"{pid}/task/{task}/schedstat": "0 2000000000 0" for task in (1, 3)}
        files[f"{pid}/task/2/gone"] = ""  # Listed, but it ended before its files were read.
        files |= {"stat": "", f"{pid}/stat": stat}
        with self.proc(files), unittest.mock.patch.object(bench, "members", lambda job: {pid}):
            used = bench.usage("job", [0], unittest.mock.Mock(read=dict))
        self.assertEqual(used["threads"], {"worker/1": 12, "worker/3": 12})
        self.assertEqual(used["delay"], {"1": 2.0, "3": 2.0})

    def test_cpu_time_is_finer_than_a_tick(self):
        proc = subprocess.Popen(
            ["sleep", "61"], env=os.environ | {bench.TAG: self.dir.name, bench.OWNER: str(self.state)}
        )
        self.addCleanup(proc.wait)
        self.addCleanup(proc.kill)
        with unittest.mock.patch.object(bench, "STATE", self.state):
            self.until(lambda: self.members(self.dir.name))
            used = bench.usage(self.dir.name, [0], unittest.mock.Mock(read=dict))["own"]
        self.assertTrue(0 < used < 1 / bench.TICK, used)

    def test_only_the_titles_cpus_count(self):
        stat = "cpu  9 9 9 9 9 9 9 9\ncpu0 1 1 1 50 50 1 1 1\ncpu1 2 0 0 9 9 0 0 0\ncpu10 500 0 0 0 0 0 0 0\n"
        with unittest.mock.patch.object(Path, "read_text", lambda path: stat):
            self.assertEqual(bench.busy_ticks([0, 1]), 8)

    def test_counts_instructions_of_children(self):
        code = "import os, sys\nif not os.fork(): sum(range(20000000)); print(flush=True)\nsys.stdin.read()"
        counters = bench.Counters()
        self.addCleanup(counters.close)
        proc = subprocess.Popen(
            [sys.executable, "-c", code],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            preexec_fn=counters.attach,
            text=True,
        )
        self.addCleanup(proc.communicate)
        proc.stdout.readline()
        seen = counters.read()
        if not seen:
            self.skipTest("the kernel or the CPU does not count instructions here")
        self.assertGreater(
            bench.counted({k: (0, 0, 0) for k in seen}, seen, "instructions"), 2e8
        )  # Python itself takes far fewer.

    def test_disturbed(self):
        self.settings(other_cpu_percent=50 / len(os.sched_getaffinity(0)))
        done = self.submit("time", self.host("busy"), "--pairs", "1", "--env", "FAKE_BURN=3", "--cold", "--wait")
        self.assertEqual(done.returncode, 0, done.stdout)
        self.assertIn("other programs disturbed 1 of 1 pairs", done.stdout)
        self.assertIn("| render CPU, ms per frame | 5.000", done.stdout)

    def test_tools(self):
        job = self.job(
            "time",
            self.host("tooled"),
            "--pairs",
            "1",
            "--wrap",
            "env WRAPPED=1",
            "--env",
            "FAKE_TOOL=1",
            "--at",
            "5",
            "sh -c 'cat /proc/{pid}/cmdline; touch tool-ran'",
        )
        self.wait(job)
        self.assertIn("cafe", next((self.state / "jobs" / job / "out").glob("candidate*/at.txt")).read_text())
        self.assertFalse((self.state / "timings").exists())
        nested = f"{sys.executable} {BENCH} run -- touch tool-ran"
        job = self.job(
            "time", self.host("tooled"), "--pairs", "1", "--cold", "--env", "FAKE_TOOL=1", "--at", "5", nested
        )
        self.wait(job)
        for tool, reason in (
            (["--env", "FAKE_TOOL=1", "--at", "5", "sh -c 'touch tool-ran; false'"], "ended with status 1"),
            (["--at", "99", "true"], "was not reached"),
        ):
            job = self.job("time", self.host("tooled"), "--pairs", "1", "--cold", *tool)
            self.wait(job, code=1)
            self.assertIn(reason, self.load(job)["reason"])
        job = self.job(
            "time",
            self.host("tooled"),
            "--pairs",
            "1",
            "--cold",
            "--env",
            "FAKE_TOOL=1",
            "--at",
            "5",
            "sh -c 'touch tool-ran; exec sleep 60'",
        )
        self.until(
            lambda: self.starts() >= 5 and len(self.members(job)) == 1 and self.log.read_text().count("end") >= 5
        )
        self.assertEqual(self.bench("cancel", job).returncode, 0)
        self.wait(job, code=1)
        self.assertEqual(self.load(job)["status"], "cancelled")
        self.assertFalse(self.members(job))

    def test_guide_commands_run(self):
        self.assertEqual(subprocess.run([BENCH, "status"], env=self.env, capture_output=True).returncode, 0)

    def test_old_lock(self):
        old = [str(self.dir / "gate"), str(self.dir / "lane")]
        self.settings(old_lock=old)
        script = 'exec 9>>"$0"; flock -x 9; exec 8>>"$1"; flock -x 8; exec 9>&-; '
        begin, end = 'echo "start old $(date +%s.%N)" >>"$2"; sleep 1; ', 'echo "end old $(date +%s.%N)" >>"$2"'
        for bench_first in (False, True):
            self.log.write_text("")
            job = None
            if bench_first:
                job = self.start("run", "--", *self.sleeper("new", 1.5))
                self.until(lambda: self.starts() == 1)
            legacy = subprocess.Popen(["bash", "-c", script + begin + end, *old, str(self.log)])
            if not bench_first:
                self.until(lambda: self.starts() == 1)
                job = self.start("run", "--", *self.sleeper("new", 0.5))
            self.assertEqual((job.wait(30), legacy.wait(30)), (0, 0))
            job.stdout.close()
            spans = self.spans()
            first, second = ("new", "old") if bench_first else ("old", "new")
            self.assertLessEqual(spans[first][1], spans[second][0])

    def named_storage(self):
        """Another NAND, which the bundle names through a symlink."""
        code = self.dir / "real/mlc/usr/title"
        code.mkdir(parents=True)
        (self.dir / "link").symlink_to("real")
        (self.dir / "recomp/bundles/fake/fake.sources").write_text(
            f"{'0' * 64}  {self.dir}/link/mlc/usr/title/fake.rpx\n"
        )
        return self.dir / "real"

    def fake_bwrap(self, script):
        (self.dir / "bin/bwrap").write_text(f"#!/bin/sh\n{script}\n")
        (self.dir / "bin/bwrap").chmod(0o755)

    def test_title_sees_the_copy_of_a_storage(self):
        if subprocess.run(["sh", "-c", "bwrap --dev-bind / / true"], capture_output=True).returncode:
            self.skipTest("bwrap does not work here, which is the default on Ubuntu 24.04")
        real = self.named_storage()
        for wrap in ([], ["--wrap", 'sh -c \'"$0" "$@"; exit $?\'']):
            job = self.job(
                "time",
                self.host("covered"),
                "--pairs",
                "1",
                "--cold",
                *wrap,
                "--env",
                f"FAKE_WRITE={self.dir}/link",
                "--env",
                "FAKE_TOOL=1",
                "--at",
                "5",
                "sh -c 'cat /proc/{pid}/cmdline; touch tool-ran'",
            )
            self.wait(job)
            seen = next((self.state / "jobs" / job / "out").glob("candidate*/at.txt")).read_text()
            self.assertIn("/cafe", "".join(seen.split("\0")[:2]))
            self.assertFalse((real / "written").exists())
        job = self.job("time", self.host("covered"), "--pairs", "1", "--cold", "--env", "FAKE_SLEEP=60")
        self.until(lambda: self.starts() == 3)
        self.assertEqual(self.bench("cancel", job).returncode, 0)
        self.wait(job, code=1)
        self.assertFalse(self.members(job))

    def test_title_must_not_see_the_real_storage(self):
        self.fake_bwrap("echo no namespaces here >&2; exit 1")
        host = self.host("uncovered")
        self.wait(self.job("time", host, "--pairs", "1"))
        self.named_storage()
        refused = self.submit("time", host, "--pairs", "1", "--cold")
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("no namespaces here", refused.stderr)
        self.fake_bwrap('while [ "$1" != -- ]; do shift; done; shift; exec "$@"')
        job = self.job("time", host, "--pairs", "1", "--cold")
        self.wait(job, code=1)
        self.assertIn("instead of its copy", self.load(job)["reason"])

    def test_debug_is_logged(self):
        self.assertNotEqual(self.bench("debug", "--", "true").returncode, 0)
        self.assertEqual(
            self.bench("debug", "--reason", "look", "--", "sh", "-c", "test $CAFE_BENCH_JOB").returncode, 0
        )
        self.assertIn('"look"', (self.state / "debug.log").read_text())
        self.assertNotEqual(self.bench("run", "--", "sh", "-c", "test $CAFE_BENCH_JOB").returncode, 0)


def alone(name):
    done = subprocess.run([sys.executable, __file__, f"BenchTest.{name}", "-v"], capture_output=True, text=True)
    return name, done.returncode, done.stderr


if __name__ == "__main__":
    if len(sys.argv) > 1:
        unittest.main()
    # The cases mostly sleep, and each has a bench of its own.
    with ThreadPoolExecutor(8) as pool:
        results = list(pool.map(alone, unittest.TestLoader().getTestCaseNames(BenchTest)))
    for name, status, output in results:
        skipped = re.search(r"skipped '(.*)'", output)
        print(
            f"{name}: {'FAILED' if status else 'ok'}"
            + (f"\n{output}" if status else f", skipped: {skipped[1]}" if skipped else "")
        )
    sys.exit(any(status for _, status, _ in results))
