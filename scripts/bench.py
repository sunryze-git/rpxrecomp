#!/usr/bin/env python3
"""Queue title runs, builds and tests on this machine and share their results. See docs/bench.md."""

import argparse
from contextlib import contextmanager
import ctypes
import fcntl
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import threading
import time

REPO = Path(__file__).resolve().parents[1]
STATE = Path(
    os.getenv("RECOMP_BENCH_DIR")
    or Path(os.getenv("XDG_STATE_HOME") or Path.home() / ".local/state") / "rpxrecomp-bench"
)
LANE = "CAFE_BENCH_LANE"  # The lane that the process already holds.
JOB = "CAFE_BENCH_JOB"  # Set for a cafe that the bench started.
TAG = "CAFE_BENCH_ID"  # Set for everything that a job starts, to find it whatever its parent or group.
OWNER = "CAFE_BENCH_STATE"  # Set next to TAG: the state folder, because two benches can give a job the same number.
DEFAULTS = dict(
    shared=4,
    turn_s=600,
    unattended_s=3600,
    other_cpu_percent=10,
    baseline_s=86400,
    keep_s=14 * 86400,
    debug_slots=1,
    long_debug_s=600,
    old_lock=None,
    recomp=None,
)
TICK = os.sysconf("SC_CLK_TCK")
FAILED, USAGE, INCONCLUSIVE, GOING = 1, 2, 3, 4
TITLES = {
    "menu": dict(
        bundle="menu/men.so",
        frames=[2000, 2590],
        shots=[250],
        # Ranges measured for scripts/render-gate.py. The plaza on the TV picks a different zoom per boot.
        tolerance=dict(
            tv=dict(channel_tol=8, max_diff_percent=90, max_mean_abs=25, max_mean_shift=15),
            drc=dict(channel_tol=4, max_diff_percent=8, max_mean_abs=1.5, max_mean_shift=1),
        ),
    )
}
TOLERANCE = dict(channel_tol=8, max_diff_percent=5, max_mean_abs=2, max_mean_shift=2)


class Stopped(Exception):
    """The job must end now. The text says why."""


def config():
    path = STATE / "config.json"
    return DEFAULTS | (json.loads(path.read_text()) if path.exists() else {})


def write(path, value):
    partial = path.with_name(f"{path.name}.{os.getpid()}.{threading.get_ident()}")
    partial.write_text(json.dumps(value, indent=1) + "\n")
    partial.replace(path)


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True).encode()).hexdigest()[:20]


def file_digest(path):
    with open(path, "rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()[:20]


def copy(source, target):
    subprocess.run(["cp", "-a", "--reflink=auto", str(source), str(target)], check=True)


# Queue. Files in STATE/active name the jobs that wait or run. Their state changes only under queue.lock.
# Each job's supervisor holds a lock on its "alive" file, which the kernel drops when the process ends.


@contextmanager
def locked(name="queue.lock"):
    for folder in ("active", "jobs"):
        (STATE / folder).mkdir(parents=True, exist_ok=True)
    with open(STATE / name, "a") as file:
        fcntl.flock(file, fcntl.LOCK_EX)
        yield


def load(job_id):
    return json.loads((STATE / "jobs" / job_id / "state.json").read_text())


def save(state):
    write(STATE / "jobs" / state["id"] / "state.json", state)


def finish(state, status, exit_code, reason):
    if status == "done" and state.get("cancel"):
        status, exit_code, reason = "cancelled", FAILED, "cancelled"
    state.update(status=status, exit=exit_code, reason=reason, ended=time.time())
    save(state)
    (STATE / "active" / state["id"]).unlink(missing_ok=True)


def stat_fields(pid):
    """The fields of /proc/PID/stat after the name."""
    return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()


def tags(job_id):
    return {TAG: job_id, OWNER: str(STATE.resolve())}


def members(job_id):
    """Processes that a job started, also those that left its process group."""
    found, (tag, owner) = set(), (f"{name}={value}".encode() for name, value in tags(job_id).items())
    for entry in Path("/proc").iterdir():
        if entry.name.isdigit():
            try:
                env = (entry / "environ").read_bytes().split(b"\0")
                # Older versions of this script do not set the folder.
                if tag not in env or owner not in env and any(e.startswith(f"{OWNER}=".encode()) for e in env):
                    continue
                # Builds in other jobs use the compile server that one build starts.
                if (entry / "comm").read_text() != "sccache\n":
                    found.add(int(entry.name))
            except OSError:
                continue  # It has ended or belongs to someone else.
    return found


def descendants():
    """Processes below this supervisor, also those that cleared their environment."""
    children = {}
    for entry in Path("/proc").iterdir():
        if entry.name.isdigit():
            try:
                state, parent = stat_fields(entry.name)[:2]
                command = (entry / "cmdline").read_bytes().split(b"\0")
                # A job submitted from inside this one goes on by itself.
                if state != "Z" and b"supervise" not in command[-4:] and (entry / "comm").read_text() != "sccache\n":
                    children.setdefault(int(parent), []).append(int(entry.name))
            except OSError:
                continue
    found, todo = set(), [os.getpid()]
    while todo:
        below = children.get(todo.pop(), [])
        found.update(below)
        todo += below
    return found


def kill_job(job_id, own=False):
    """Kill what a job started. Its own supervisor also finds processes without the tag."""
    end = time.monotonic() + 5
    while (
        found := members(job_id) | (descendants() if own else set())
    ) and time.monotonic() < end:  # They may start others.
        # Stop all of them first, or a shell goes on to its next command when the one it waits for is killed.
        for number in (signal.SIGSTOP, signal.SIGKILL):
            for pid in found:
                try:
                    os.kill(pid, number)
                except ProcessLookupError:
                    pass
        time.sleep(0.02)


def active():
    """Jobs in turn order, after removing those whose supervisor has died. Needs the queue lock."""
    jobs = []
    for marker in (STATE / "active").iterdir():
        state = load(marker.name)
        with open(STATE / "jobs" / marker.name / "alive", "a") as alive:
            try:
                fcntl.flock(alive, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                jobs.append(state)
                continue
        kill_job(marker.name)
        finish(state, "lost", FAILED, "its supervisor died")
    return sorted(jobs, key=lambda s: (s["turn"], s["id"]))


def describe(state):
    return f"{state['id']} ({state['label']}, {Path(state['owner']).name})"


def blocker(job_id, jobs, settings):
    """Why a queued job must wait, or None. A timed job that is next holds back shared jobs behind it."""
    limit = settings["shared"]
    me = next(s for s in jobs if s["id"] == job_id)
    ahead = [s for s in jobs[: jobs.index(me)] if s["status"] == "queued"]
    running = [s for s in jobs if s["status"] == "running"]
    if me["timed"]:
        if running:
            return "waits for " + ", ".join(map(describe, running))
        return f"behind {len(ahead)} jobs, next is {describe(ahead[0])}" if ahead else None
    if timed := [s for s in running if s["timed"]]:
        return "waits for the timed job " + describe(timed[0])
    if timed := [s for s in ahead if s["timed"]]:
        return "behind the timed job " + describe(timed[0])

    def long_debug(s):
        return not s["timed"] and s.get("label") == "debug" and s.get("limit_s", 0) > settings["long_debug_s"]

    if sum(map(long_debug, running)) >= settings["debug_slots"]:
        if long_debug(me):
            # Only give way to regular shared jobs that are not themselves held behind a timed job.
            before_timed = []
            for s in jobs:
                if s["status"] != "queued":
                    continue
                if s["timed"]:
                    break
                before_timed.append(s)
            if any(not long_debug(s) for s in before_timed):
                return f"long debug limit ({settings['debug_slots']}) reached while other shared jobs wait"
        else:
            ahead = [s for s in ahead if not long_debug(s)]
    if len(running) + len(ahead) >= limit:
        return f"all {limit} shared places are taken by " + ", ".join(map(describe, (running + ahead)[:limit]))
    return None


def take_turn(owner):
    """A place in the queue that alternates between owners. Needs the queue lock."""
    path = STATE / "turns.json"
    turns = json.loads(path.read_text()) if path.exists() else dict(now=0, last={})
    turns["last"] = {o: t for o, t in turns["last"].items() if t >= turns["now"]}
    turn = turns["last"][owner] = max(turns["now"], turns["last"].get(owner, -1) + 1)
    write(path, turns)
    return turn


def start_turn(turn):
    path = STATE / "turns.json"
    turns = json.loads(path.read_text())
    turns["now"] = max(turns["now"], turn)
    write(path, turns)


def order_after(state, turn_s):
    """Choose what follows a timed job that ends now, because emptying the machine for one costs the most. Queued timed
    jobs come first until their group has run for turn_s. Then all shared jobs that wait by now do. Only stored turns
    change, which every version of this script follows. This job had the lowest one. Needs the queue lock."""
    queued = [s for s in active() if s["status"] == "queued"]
    timed, shared = ([s for s in queued if s["timed"] == lane] for lane in (True, False))
    if timed and time.time() - state["batch"] < turn_s:
        save(timed[0] | dict(turn=state["turn"] - 1, batch=state["batch"]))
    elif timed:
        for place, other in enumerate(shared, -len(shared)):
            save(other | dict(turn=state["turn"] + place))


def worktree():
    found = subprocess.run(["git", "rev-parse", "--show-toplevel"], capture_output=True, text=True)
    return found.stdout.strip() or os.getcwd()


class Job:
    def __init__(self, job_id, alive):
        self.id, self.alive, self.dir = job_id, alive, STATE / "jobs" / job_id
        self.config, self.old, self.checked, self.holding = config(), [], 0, False
        self.children = set()

    @classmethod
    def create(cls, label, timed, limit_s, attended=False, **extra):
        """Queue a job. The caller must hold the queue lock and becomes the supervisor."""
        now = time.time()
        job_id = time.strftime("%m%d-%H%M%S", time.localtime(now)) + f"-{time.time_ns() // 1000 % 1000000:06d}"
        (STATE / "jobs" / job_id).mkdir()
        alive = os.open(STATE / "jobs" / job_id / "alive", os.O_RDWR | os.O_CREAT, 0o600)
        fcntl.flock(alive, fcntl.LOCK_EX)
        owner = worktree()
        save(
            dict(
                id=job_id,
                label=label,
                owner=owner,
                timed=timed,
                status="queued",
                reason="submitted",
                submitted=now,
                limit_s=limit_s,
                attended=attended,
                turn=take_turn(owner),
                used_s=0,
                **extra,
            )
        )
        (STATE / "active" / job_id).touch()
        return cls(job_id, alive)

    def update(self, **changes):
        with locked():
            save(load(self.id) | changes)

    def check(self, now=False):
        """Stop when someone cancelled the job or its time is up."""
        if not now and time.monotonic() - self.checked < 0.3:
            return
        self.checked = time.monotonic()
        self.reap()
        state = load(self.id)
        if state.get("cancel"):
            raise Stopped("cancelled")
        if self.holding and state["used_s"] + time.time() - state["started"] > state["limit_s"]:
            raise Stopped(f"over its time limit of {state['limit_s'] / 60:.3g} min")
        if not self.holding and not state["attended"]:
            waited = self.dir / "waited"
            seen = max(state["submitted"], waited.stat().st_mtime if waited.exists() else 0)
            if time.time() - seen > self.config["unattended_s"]:
                raise Stopped("expired, because nobody waited for it")

    def reap(self):
        """Collect orphans that have ended. The status of a direct child is for the code that started it."""
        try:
            while (
                ended := os.waitid(os.P_ALL, 0, os.WEXITED | os.WNOHANG | os.WNOWAIT)
            ) and ended.si_pid not in self.children:
                os.waitpid(ended.si_pid, 0)
        except ChildProcessError:
            pass

    def enter(self):
        while True:
            self.check()
            with locked():
                state = load(self.id)
                reason = blocker(self.id, active(), self.config)
                if reason is None:
                    start_turn(state["turn"])
                    save(
                        state
                        | dict(
                            status="running",
                            started=time.time(),
                            reason="running",
                            batch=state.get("batch") or time.time(),
                            waited_s=state.get("waited_s", 0) + time.time() - state.get("requeued", state["submitted"]),
                        )
                    )
                    break
                if reason != state["reason"]:
                    save(state | dict(reason=reason))
            # Many jobs can wait for long, and their checks count as other use of a timed run's machine.
            time.sleep(0.25 if time.time() - state["submitted"] < 10 else 1)
        if self.config["old_lock"]:
            self.enter_old_lock(state["timed"])
        self.holding = True

    def enter_old_lock(self, timed):
        """Also hold the two files that older scripts lock, in their order: a gate, then the lane."""
        self.update(reason="waits for a script that uses the old lock")
        gate, lane = (os.open(p, os.O_RDWR | os.O_CREAT, 0o600) for p in self.config["old_lock"])

        def take():
            fcntl.flock(gate, fcntl.LOCK_EX)
            fcntl.flock(lane, fcntl.LOCK_EX if timed else fcntl.LOCK_SH)
            os.close(gate)

        # Only a blocking request keeps its place among other waiters, so the checks go on beside it.
        thread = threading.Thread(target=take, daemon=True)
        thread.start()
        started = time.time()
        while thread.is_alive():
            thread.join(0.3)
            self.check()
        self.old = [lane]
        with locked():
            state = load(self.id)
            save(
                state | dict(reason="running", started=time.time(), waited_s=state["waited_s"] + time.time() - started)
            )

    def leave(self):
        self.holding = False
        for fd in self.old:
            os.close(fd)
        self.old = []

    def offer_turn(self):
        """Go to the back of the queue after a long turn, if another job waits."""
        with locked():
            state = load(self.id)
            if time.time() - state["started"] < self.config["turn_s"] or len(active()) == 1:
                return
            order_after(state, self.config["turn_s"])
            save(
                state
                | dict(
                    status="queued",
                    reason="gave others a turn",
                    requeued=time.time(),
                    batch=None,
                    used_s=state["used_s"] + time.time() - state["started"],
                    turn=take_turn(state["owner"]),
                )
            )
        self.leave()
        self.enter()

    def spawn(self, command, env, new_session=True, **options):
        """Start a process that dies with this one. Must run in the main thread, which the kernel watches."""
        parent, libc = os.getpid(), ctypes.CDLL(None)

        def die_with_parent():
            libc.prctl(1, signal.SIGKILL)  # PR_SET_PDEATHSIG
            if os.getppid() != parent:
                os._exit(1)

        proc = subprocess.Popen(
            command, env=env | tags(self.id), start_new_session=new_session, preexec_fn=die_with_parent, **options
        )
        self.children.add(proc.pid)
        return proc

    def watch(self, proc):
        while proc.poll() is None:
            self.check()
            time.sleep(0.05)
        self.check(now=True)
        return proc.returncode

    def end(self, status, exit_code, reason):
        with locked():
            state = load(self.id)
            if state["timed"] and state["status"] == "running":
                order_after(state, self.config["turn_s"])
            finish(state, status, exit_code, reason)
        self.leave()
        os.close(self.alive)


@contextmanager
def supervise(job):
    """Record how the job ends, also when it is interrupted."""

    def interrupt(number, _):
        raise Stopped("interrupted by " + signal.Signals(number).name)

    for number in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(number, interrupt)
    ctypes.CDLL(None).prctl(36, 1)  # PR_SET_CHILD_SUBREAPER, so that orphans stay below this process.
    try:
        yield
    except BaseException as error:
        for number in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            signal.signal(number, signal.SIG_IGN)
        kill_job(job.id, own=True)
        stopped = isinstance(error, Stopped)
        job.end(
            "cancelled" if str(error) == "cancelled" else "failed",
            FAILED,
            str(error) if stopped else f"{type(error).__name__}: {error}",
        )
        if not stopped:
            raise


def build_budget(limit, inherit=True):
    try:
        cpus = len(os.sched_getaffinity(0))
    except (AttributeError, OSError):
        cpus = os.cpu_count() or 4
    slot = max(1, cpus // max(1, limit))
    source = os.environ if inherit else {}
    base = source.get("JOBS") or str(slot)
    try:
        vulkan_base = min(2, max(1, int(base)))
    except ValueError:
        vulkan_base = min(2, slot)
    defaults = dict(JOBS=base, CARGO_BUILD_JOBS=base, CMAKE_BUILD_PARALLEL_LEVEL=base, VULKAN_JOBS=str(vulkan_base))
    return {name: source.get(name, value) for name, value in defaults.items()}


def hold(label, command, timed, limit_s, extra_env):
    """Run a command in the foreground inside a lane. Return its exit status."""
    inside = os.getenv(LANE)
    if inside:
        if timed and inside != "timed":
            raise SystemExit("bench: a timed run cannot start inside a shared job")
        return subprocess.run(command, env=os.environ | extra_env).returncode
    with locked():
        job = Job.create(label, timed, limit_s, attended=True, command=command)
    with supervise(job):
        with locked():
            reason = blocker(job.id, active(), job.config)
        if reason:
            print(f"bench: {job.id} {reason}", file=sys.stderr, flush=True)
        job.enter()
        # A terminal only takes input for the session it belongs to.
        env = os.environ | {LANE: "timed" if timed else "shared"}
        if not timed:
            env |= build_budget(job.config["shared"])
        proc = job.spawn(command, env | extra_env, new_session=not sys.stdin.isatty())
        code = job.watch(proc)
        code = code if code >= 0 else 128 - code  # As a shell reports a signal.
        kill_job(job.id, own=True)  # What it left running would disturb the next job.
        job.end("done" if code == 0 else "failed", code, f"exit status {code}")
    state = load(job.id)
    if not state["reason"].startswith("exit status"):
        print(f"bench: {job.id} {state['reason']}", file=sys.stderr)
    return state["exit"]


def enter(timed=False):
    """Restart the calling script inside a lane. Does nothing on a machine where the bench was never used."""
    os.environ[JOB] = "1"
    if STATE.is_dir() and (os.getenv(LANE) is None or timed and os.environ[LANE] != "timed"):
        script = [sys.executable, str(Path(sys.argv[0]).resolve()), *sys.argv[1:]]
        raise SystemExit(hold(Path(sys.argv[0]).stem, script, timed, 7200, {}))


# Title runs


def machine():
    cpu = re.search(r"^(?:model name|Model)\s*:\s*(.*)", Path("/proc/cpuinfo").read_text(), re.M)
    try:
        vulkan = subprocess.run(["vulkaninfo", "--summary"], capture_output=True, text=True).stdout
    except OSError:
        vulkan = ""
    gpu = [
        " ".join(m.split()) for m in re.findall(r"^\s*(?:deviceName|driverName|driverInfo)\s*=\s*(.*)", vulkan, re.M)
    ]
    return dict(name=platform.node(), cpu=cpu[1] if cpu else platform.machine(), kernel=platform.release(), gpu=gpu)


def busy_ticks():
    ticks = list(map(int, Path("/proc/stat").read_text().split("\n", 1)[0].split()[1:9]))
    return sum(ticks) - ticks[3] - ticks[4]


def usage(job_id):
    """CPU time so far: per thread of the title, per other process, and in all."""
    own, threads, others = 0, {}, {}
    title = members(job_id)
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        pid = int(entry.name)
        try:
            if pid in title:
                own += sum(map(int, stat_fields(pid)[11:13]))
                for task in (entry / "task").iterdir():
                    name, fields = (task / "stat").read_text().split("(", 1)[1].rsplit(")", 1)
                    threads[f"{name}/{task.name}"] = sum(map(int, fields.split()[11:13]))
            else:
                name, fields = (entry / "stat").read_text().split("(", 1)[1].rsplit(")", 1)
                others[pid] = name, sum(map(int, fields.split()[11:13]))
        except OSError:
            continue  # It has ended.
    return dict(at=time.monotonic(), own=own, busy=busy_ticks(), threads=threads, others=others)


def percentile(values, percent):
    ordered = sorted(values)
    return ordered[max(0, math.ceil(len(ordered) * percent / 100) - 1)]


def largest(cores):
    return sorted(cores.items(), key=lambda kv: -kv[1])[:4]


def summarize(rows, before, after, gpu):
    ticks = (after["at"] - before["at"]) * TICK
    threads = {name: (t - before["threads"].get(name, 0)) / ticks for name, t in after["threads"].items()}
    others = {}
    for pid, (name, t) in after["others"].items():
        name = "kernel workers" if name.startswith("kworker/") else name  # Theirs change with the work.
        others[name] = others.get(name, 0) + max(0, t - before["others"].get(pid, ("", 0))[1]) / ticks
    intervals = [r["interval"] for r in rows]
    own = (after["own"] - before["own"]) / ticks
    gpu_times = [r["gpu"] for r in rows if r.get("gpu_batches", 1) and "gpu" in r]
    return dict(
        fps=1000 / statistics.fmean(intervals),
        p50=percentile(intervals, 50),
        p99=percentile(intervals, 99),
        worst=max(intervals),
        render=statistics.fmean(r.get("cpu", 0) for r in rows),
        gpu=statistics.fmean(gpu_times) if gpu_times else None,
        shader_wait=sum(r.get("shader_wait", 0) for r in rows),
        cores=own,
        # The first misses short bursts of work, the second processes that ended.
        other_cores=max((after["busy"] - before["busy"]) / ticks - own, sum(others.values())),
        gpu_busy=statistics.fmean(gpu) if gpu else None,
        threads=[(name.rsplit("/", 1)[0], cores) for name, cores in largest(threads)],
        others=[o for o in largest(others) if o[1] >= 0.05],
    )


def named_storages(recomp):
    """NANDs outside the bench that the bundles were built from. Cafe reads their programs before those of RECOMP_NAND."""
    found = set()
    for record in (r for kind in ("bundles/*", "root", "iosu") for r in Path(recomp).glob(f"{kind}/*.sources")):
        for line in record.read_text(errors="replace").splitlines():
            path = line[66:]
            for name in {path, os.path.realpath(path)}:
                if (m := re.match("(/.*?)/[ms]lc/", name)) and Path(m[1], "mlc").is_dir():
                    found.add(Path(m[1]).resolve())
    return sorted(root for root in found if not root.is_relative_to(STATE.resolve()))


def cover(storages, nand):
    """A command prefix under which the storages show the private NAND of a run."""
    prefix = ["bwrap", "--die-with-parent", "--dev-bind", "/", "/"]
    return [*prefix, *(str(x) for root in storages for x in ("--bind", nand, root)), "--"] if storages else []


def check_cover(storages):
    try:
        probe = (
            subprocess.run([*cover(storages, storages[0]), "true"], capture_output=True, text=True)
            if storages
            else None
        )
        error = probe.stderr.strip() or f"exit status {probe.returncode}" if probe and probe.returncode else None
    except OSError as missing:
        error = str(missing)
    if error:
        raise SystemExit(
            f"bench: the bundles were built from {', '.join(map(str, storages))}, and hiding that from the title "
            f"needs a working bwrap: {error}"
        )


def launch(job, spec, host, out, cache, timed):
    """Run a title once on private copies of its save data. Return the timings of its frame window."""
    title = spec["title"]
    first, last = title["frames"]
    out.mkdir(parents=True)
    rows, marks, gpu = [], [], []
    with tempfile.TemporaryDirectory(prefix="run-", dir=job.dir) as scratch:
        home = Path(scratch)
        copy(STATE / "nand" / spec["nand"], home / "nand")
        for name in ("home", "config", "data", "state", "tmp"):
            (home / name).mkdir()
        (home / "run").mkdir(mode=0o700)
        recomp = Path(spec["recomp"])
        env = (
            {k: os.environ[k] for k in ("PATH", "LANG", "USER") if k in os.environ}
            | spec["shell"]
            | dict(
                HOME=home / "home",
                XDG_CONFIG_HOME=home / "config",
                XDG_DATA_HOME=home / "data",
                TMPDIR=home / "tmp",
                XDG_STATE_HOME=home / "state",
                XDG_RUNTIME_DIR=home / "run",
                XDG_CACHE_HOME=cache,
                SDL_VIDEO_DRIVER="offscreen",
                SDL_AUDIO_DRIVER="dummy",
                RECOMP_NETWORK="0",
                RECOMP_MODS_DIR=home / "mods",
                RECOMP_NAND=home / "nand",
                RECOMP_ROOT=recomp / "root",
                RECOMP_IOSU=recomp / "iosu/iosu.so",
                RECOMP_BUNDLES=recomp / "bundles",
                RECOMP_LATTE_FRAME_STATS="1",
                RECOMP_SHOT_DIR=out,
                RECOMP_CRASH_DIR=out,
                RECOMP_IOSU_LOG=out / "iosu.log",
                RECOMP_GX2_SHOT=last if timed else ",".join(map(str, title["shots"])),
            )
        )
        if not timed:
            env |= build_budget(job.config["shared"], inherit=False)
            env["RECOMP_FRAME_CLOCK"] = "1"
        env |= title.get("env", {}) | spec["env"] | {JOB: job.id, LANE: "timed" if timed else "shared"}
        storages = spec["storages"]
        command = [
            *cover(storages, home / "nand"),
            *shlex.split(spec["wrap"] or ""),
            STATE / "hosts" / host / "cafe",
            recomp / "bundles" / title["bundle"],
        ]
        with (out / "log.txt").open("w") as log:
            proc = job.spawn(
                list(map(str, command)),
                env={k: str(v) for k, v in env.items()},
                cwd=out,
                stdin=subprocess.DEVNULL,
                stdout=log,
                stderr=subprocess.PIPE,
                text=True,
                errors="replace",
            )
            reached = threading.Event()
            done = threading.Event()
            covered = []  # Filled at the first frame.

            def sees_copy():
                view = f"/proc/{title_pid(job.id, proc.pid, host)}/root"
                try:
                    return all(os.path.samefile(f"{view}{root}", home / "nand") for root in storages)
                except OSError:
                    return False

            def read():
                for line in proc.stderr:
                    log.write(line)
                    if not (m := re.search(r"Latte frame\s+(\d+) ", line)):
                        continue
                    frame = int(m[1])
                    if not covered:
                        covered.append(sees_copy())
                    if timed and frame in (first, last):
                        marks.append(usage(job.id))
                    if timed and first < frame <= last:
                        rows.append({k: float(v) for k, v in re.findall(r"(\w+)=([\d.]+)", line)})
                    if spec["at"] and frame >= spec["at"][0]:
                        reached.set()

            def sample_gpu():
                sensors = list(Path("/sys/class/drm").glob("card*/device/gpu_busy_percent"))
                while sensors and not done.wait(0.1):
                    if len(marks) == 1:
                        gpu.append(max(int(s.read_text()) for s in sensors))

            threads = [threading.Thread(target=f, daemon=True) for f in (read, sample_gpu)]
            for thread in threads:
                thread.start()
            deadline, tool = time.monotonic() + title.get("timeout", 300), None
            try:
                while proc.poll() is None or tool and tool.poll() is None:
                    job.check()
                    if time.monotonic() > deadline:
                        raise Stopped(f"the title ran over {title.get('timeout', 300)} s, see {out / 'log.txt'}")
                    if reached.is_set() and tool is None:
                        tool = subprocess.Popen(
                            shlex.split(spec["at"][1].replace("{pid}", str(title_pid(job.id, proc.pid, host)))),
                            cwd=out,
                            env=os.environ | tags(job.id) | {LANE: env[LANE]},
                            stdin=subprocess.DEVNULL,
                            stdout=(out / "at.txt").open("w"),
                            stderr=subprocess.STDOUT,
                        )
                        job.children.add(tool.pid)
                    time.sleep(0.05)
            finally:
                done.set()
                kill_job(job.id, own=True)
                proc.wait()
                threads[0].join(5)
    if proc.returncode:
        tail = (out / "log.txt").read_text(errors="replace").splitlines()[-3:]
        raise Stopped(f"the title ended with status {proc.returncode}: {' | '.join(tail)}. See {out / 'log.txt'}")
    if spec["at"] and (tool is None or tool.returncode):
        raise Stopped(
            f"frame {spec['at'][0]} was not reached"
            if tool is None
            else f"the --at command ended with status {tool.returncode}, see {out / 'at.txt'}"
        )
    if not timed:
        if missing := [name for name in images(title) if not (out / name).is_file()]:
            raise Stopped(f"the title did not capture {', '.join(missing)}, see {out / 'log.txt'}")
    elif len(rows) != last - first or len(marks) != 2:
        raise Stopped(f"{len(rows)} of {last - first} frames were timed, see {out / 'log.txt'}")
    if storages and covered != [True]:
        raise Stopped(f"the title may have used {', '.join(storages)} instead of its copy")
    return summarize(rows, *marks, gpu) if timed else None


def title_pid(job_id, leader, host):
    """The host itself, which can be below bwrap and a --wrap command."""
    program = str(STATE / "hosts" / host / "cafe").encode()
    for pid in sorted(members(job_id)):
        try:
            # The second argument is for a host that is a script.
            if program in Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0")[:2]:
                return pid
        except OSError:
            continue
    return leader


def images(title):
    *early, _ = title["shots"]
    return [f"shot_{frame}{screen}.png" for frame in (*(f"{f}_" for f in early), "") for screen in ("tv", "drc")]


def run_key(spec, host, kind):
    # Older jobs have no storages.
    return digest(
        [
            kind,
            host,
            *(
                spec[k]
                for k in ("title", "env", "shell", "cpus", "other_cpu_percent", "cold", "libraries", "nand", "machine")
            ),
            *spec.get("storages", []),
        ]
    )


def plain(spec):
    """Whether the runs can stand for others. Tools attached to a run change it."""
    return not spec["wrap"] and not spec["at"] and spec["machine"]["gpu"]


def warm_cache(job, spec, host, timed):
    """Shader caches that one earlier run of this build has filled."""
    seed = STATE / "seeds" / run_key(spec, host, "time" if timed else "shots")
    if not seed.exists():
        job.update(reason="running: fills the shader caches")
        cache = job.dir / f"warm-{host}"
        cache.mkdir()
        launch(job, spec | dict(wrap=None, at=None), host, job.dir / "out" / f"warmup-{host}", cache, timed)
        seed.parent.mkdir(exist_ok=True)
        try:
            cache.rename(seed)
        except OSError:
            pass  # Another job was faster.
    os.utime(seed)
    return seed


def run_once(job, spec, host, name, timed):
    with tempfile.TemporaryDirectory(prefix="cache-", dir=job.dir) as scratch:
        cache = Path(scratch) / "cache"
        cache.mkdir() if spec["cold"] else copy(warm_cache(job, spec, host, timed), cache)
        job.update(reason=f"running: {name}")
        return launch(job, spec, host, job.dir / "out" / name, cache, timed)


def capture(job, spec, host, name, again=False):
    """A folder with the images of a build, from an earlier run if there is one."""
    stored = STATE / "captures" / run_key(spec, host, "shots")
    if stored.exists() and plain(spec) and not spec["fresh"] and not again:
        os.utime(stored)
        return stored
    run_once(job, spec, host, name, timed=False)
    out = job.dir / "out" / name
    if plain(spec):
        stored.parent.mkdir(exist_ok=True)
        if not stored.exists():
            partial = stored.with_name(f"{stored.name}.{job.id}")
            copy(out, partial)
            partial.rename(stored)
    return out


def shots_job(job, spec):
    sys.path.insert(0, str(REPO / "tests"))
    new = capture(job, spec, spec["host"], "candidate")
    lines = [f"images: {new}"]
    if not spec["base"]:
        return 0, lines
    import shot_diff

    old = capture(job, spec, spec["base"], "baseline", again=spec["base"] == spec["host"])
    lines.append(f"baseline images: {old}")
    code = 0
    for name in images(spec["title"]):
        screen = Path(name).stem.rsplit("_", 1)[1]
        tolerance = shot_diff.Tolerance(**(TOLERANCE | spec["title"].get("tolerance", {}).get(screen, {})))
        diff = job.dir / "out" / f"diff_{name}"
        same, stats = shot_diff.compare_files(old / name, new / name, tol=tolerance)
        if not same:
            shot_diff.compare_files(old / name, new / name, tol=tolerance, diff_out=diff)
            code = FAILED
        lines.append(
            f"{name}: {'within limits' if same else 'DIFFERENT'} {stats.format_summary(tolerance)}"
            + ("" if same else f" {diff}")
        )
    return code, lines


METRICS = (
    ("FPS", "fps", 1),
    ("frame p50 ms", "p50", 2),
    ("frame p99 ms", "p99", 2),
    ("render CPU ms", "render", 3),
    ("GPU ms", "gpu", 3),
    ("CPU cores used", "cores", 2),
    ("GPU busy %", "gpu_busy", 0),
    ("other cores", "other_cores", 2),
)


# Student's t for a chance of 0.5%, by degrees of freedom. With so few runs, equal builds can still differ in about 1%.
T_LIMIT = {2: 14.09, 3: 7.45, 4: 5.60, 5: 4.77, 6: 4.32, 7: 4.03, 8: 3.83, 9: 3.69, 10: 3.58}


def verdict(old, new):
    """Whether the means of two sets of runs differ by more than chance and by at least half a percent (Welch's test)."""
    if min(len(old), len(new)) < 3:
        return "too few runs to judge"
    a, b = statistics.variance(old) / len(old), statistics.variance(new) / len(new)
    limit = 0.005 * abs(statistics.fmean(old))
    if a + b:
        freedom = (a + b) ** 2 / (a * a / (len(old) - 1) + b * b / (len(new) - 1))
        limit = max(limit, T_LIMIT[max(2, min(10, int(freedom + 1e-9)))] * math.sqrt(a + b))
    return "**changed**" if abs(statistics.fmean(new) - statistics.fmean(old)) > limit else "no clear change"


def cell(results, key, digits):
    values = [r[key] for r in results if r[key] is not None]
    if not values:
        return "n/a", None
    text = f"{statistics.fmean(values):.{digits}f}"
    return text + (f" ({min(values):.{digits}f} to {max(values):.{digits}f})" if len(values) > 1 else ""), values


def time_table(results):
    sides = [side for side in ("baseline", "candidate") if results[side]]
    lines = [
        "| | " + " | ".join(f"{side} ({len(results[side])})" for side in sides) + " | change |",
        "|---" * (len(sides) + 2) + "|",
    ]
    for label, key, digits in METRICS:
        cells = [cell(results[side], key, digits) for side in sides]
        change = ""
        if len(cells) == 2 and key != "other_cores" and all(c[1] for c in cells):
            old, new = (statistics.fmean(c[1]) for c in cells)
            change = (f"{(new / old - 1) * 100:+.1f}%, " if old else "") + verdict(*(c[1] for c in cells))
        lines.append(f"| {label} | " + " | ".join(c[0] for c in cells) + f" | {change} |")
    for side in sides:
        threads = results[side][-1]["threads"][:3]
        lines.append(f"{side} busiest threads, in cores: " + ", ".join(f"{name} {t:.2f}" for name, t in threads))
    if others := {name for side in sides for r in results[side] for name, _ in r["others"]}:
        lines.append("also running: " + ", ".join(sorted(others)))
    return lines


def quiet_run(job, spec, host, name):
    """A timed run that other programs left alone, or None."""
    allowed = len(spec["cpus"]) * spec["other_cpu_percent"] / 100
    for attempt in range(3):
        result = run_once(job, spec, host, f"{name}-try{attempt + 1}", timed=True)
        result["at"] = time.time()
        with (job.dir / "runs.jsonl").open("a") as file:
            file.write(json.dumps(dict(name=name, attempt=attempt + 1, host=host, **result)) + "\n")
        if result["other_cores"] <= allowed:
            if plain(spec) and not spec["cold"]:
                path = STATE / "timings" / f"{run_key(spec, host, 'time')}.json"
                path.parent.mkdir(exist_ok=True)
                write(path, [*stored_timings(job, spec, host), result])
            return result
    return None


def stored_timings(job, spec, host):
    path = STATE / "timings" / f"{run_key(spec, host, 'time')}.json"
    rows = json.loads(path.read_text()) if path.exists() else []
    return [r for r in rows if time.time() - r["at"] < job.config["baseline_s"]]


def still_valid(stored, fresh):
    """Whether one new run agrees with the stored ones to within 2% of their range."""
    for _, key, _ in METRICS:
        if key == "other_cores":
            continue
        slack = dict(cores=0.1, gpu_busy=1).get(key, 0)  # Counted in clock ticks and whole percents.
        values = [r[key] for r in stored if r[key] is not None]
        if values and (
            fresh[key] is None or not min(values) * 0.98 - slack <= fresh[key] <= max(values) * 1.02 + slack
        ):
            return False
    return True


def time_job(job, spec):
    results = dict(baseline=[], candidate=[])
    sides = dict(candidate=spec["host"]) | (dict(baseline=spec["base"]) if spec["base"] else {})
    lines, reused = [], []
    if spec["base"] and plain(spec) and not spec["cold"] and not spec["fresh"]:
        reused = stored_timings(job, spec, spec["base"])[-5:]
        reused = reused if len(reused) >= 3 else []
    for pair in range(1, spec["pairs"] + 1):
        for side in sorted(sides, reverse=pair % 2 == 0):  # Swap the order in every pair.
            if side == "baseline" and pair > 1 and reused:
                continue
            result = quiet_run(job, spec, sides[side], f"{side}-{pair}")
            if result is None:
                lines += [
                    "INCONCLUSIVE: other programs used the CPU during three attempts at one run",
                    f"every run: {job.dir / 'runs.jsonl'}",
                ]
                return INCONCLUSIVE, lines
            results[side].append(result)
            if side == "baseline" and pair == 1 and reused:
                if still_valid(reused, result):
                    results[side] = [*reused, result]
                    lines.append(f"baseline: {len(reused)} runs from earlier jobs, confirmed by one new run")
                else:
                    reused = []
                    lines.append("baseline: earlier runs did not match a new one, so it was measured again")
        if pair < spec["pairs"]:
            job.offer_turn()
    return 0, [*time_table(results), *lines, f"every run: {job.dir / 'runs.jsonl'}"]


def supervise_submitted(job_id, alive):
    os.set_inheritable(alive, False)
    job = Job(job_id, alive)
    spec = json.loads((job.dir / "spec.json").read_text())
    with supervise(job):
        job.enter()
        if library_digests(spec["recomp"], spec["title"]["bundle"]) != spec["libraries"]:
            raise Stopped(f"the libraries in {spec['recomp']} changed after the job was submitted")
        code, lines = (shots_job if spec["kind"] == "shots" else time_job)(job, spec)
        about = spec["machine"]
        lines += [
            f"machine: {about['name']}, {about['cpu']}, {', '.join(about['gpu']) or 'unknown GPU'}, Linux {about['kernel']}"
        ]
        if spec["env"]:
            lines.append("settings: " + " ".join(f"{k}={v}" for k, v in sorted(spec["env"].items())))
        (job.dir / "result.txt").write_text("\n".join(lines) + "\n")
        job.check(now=True)
        job.end("done", code, {0: "finished", FAILED: "images differ", INCONCLUSIVE: "inconclusive"}[code])
        if code != INCONCLUSIVE and plain(spec):
            (STATE / "results").mkdir(exist_ok=True)
            write(STATE / "results" / spec["key"], job.id)


# Commands


def library_digests(recomp, bundle):
    recomp = Path(recomp)
    files = [recomp / "bundles" / bundle, recomp / "iosu/iosu.so", *sorted((recomp / "root").glob("*.so"))]
    try:
        return {str(f.relative_to(recomp)): file_digest(f) for f in files}
    except OSError as error:
        raise SystemExit(f"bench: {error}. Name a build folder with bundles, iosu and root with --recomp") from None


def store_host(path):
    try:
        key = file_digest(path)
    except OSError as error:
        raise SystemExit(f"bench: {error}. Build it with 'make host'") from None
    target = STATE / "hosts" / key
    if not target.exists():
        target.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=target.parent) as scratch:
            copy(Path(path).resolve(), Path(scratch) / "cafe")
            if file_digest(Path(scratch) / "cafe") != key:
                raise SystemExit(f"bench: {path} changed while it was copied")
            (Path(scratch) / "new").mkdir()
            (Path(scratch) / "cafe").rename(Path(scratch) / "new/cafe")
            try:
                (Path(scratch) / "new").rename(target)
            except OSError:
                pass  # Another submit stored the same build.
    os.utime(target)
    return key


def default_nand():
    return Path(
        os.getenv("RECOMP_NAND") or Path(os.getenv("XDG_DATA_HOME") or Path.home() / ".local/share") / "rpxrecomp/nand"
    )


def nand_snapshot(source=None):
    """The name of the current copy of the NAND. A source makes a new one."""
    current = STATE / "nand/current"
    with locked("nand.lock"):
        if source is None and current.exists():
            os.utime(STATE / "nand" / current.read_text())  # Keeps it from prune().
            return current.read_text()
        source = source or default_nand()
        if not (source / "mlc").is_dir():
            raise SystemExit(f"bench: {source} is not a NAND")
        current.parent.mkdir(parents=True, exist_ok=True)
        name = time.strftime("%Y%m%d-%H%M%S") + f"-{time.time_ns() // 1000 % 1000000:06d}"
        partial = STATE / "nand" / f"{name}.partial"
        copy(source.resolve(), partial)
        partial.rename(STATE / "nand" / name)
        partial.write_text(name)
        partial.replace(current)
        return name


def prune():
    """Drop what no job has used for two weeks. Needs the queue lock."""
    current = STATE / "nand/current"
    used = {"current", current.read_text() if current.exists() else ""}
    for job_id in (p.name for p in (STATE / "active").iterdir()):
        used.add(job_id)
        path = STATE / "jobs" / job_id / "spec.json"
        if path.exists():
            spec = json.loads(path.read_text())
            used |= {spec["host"], spec["base"], spec["nand"]}
            used |= {run_key(spec, host, kind) for host in (spec["host"], spec["base"]) for kind in ("shots", "time")}
    for kind in ("jobs", "hosts", "captures", "seeds", "timings", "nand", "results"):
        for path in (STATE / kind).glob("*"):
            # Not the modification time, which a copy takes from its source.
            try:
                if path.name.split(".")[0] not in used and time.time() - path.stat().st_ctime > config()["keep_s"]:
                    shutil.rmtree(path) if path.is_dir() else path.unlink()
            except FileNotFoundError:
                continue  # Another submit renamed its temporary file.


def titles():
    path = STATE / "titles.json"
    own = json.loads(path.read_text()) if path.exists() else {}
    return {name: TITLES.get(name, {}) | own.get(name, {}) for name in TITLES | own}


def make_spec(args):
    known = titles()
    if args.title not in known:
        raise SystemExit(f"bench: unknown title {args.title}. {STATE / 'titles.json'} can add to: {', '.join(known)}")
    title = dict(known[args.title])
    if args.frames and args.kind == "time":
        title["frames"] = list(map(int, args.frames.split("-")))
    elif args.frames:
        title["shots"] = sorted(set(map(int, args.frames.split(","))))
    title.setdefault("shots", [title["frames"][1]])
    if args.kind == "time" and (len(title["frames"]) != 2 or title["frames"][0] >= title["frames"][1]):
        raise SystemExit("bench: --frames needs FIRST-LAST for a timed job")
    if args.kind == "shots" and args.base:
        try:
            import PIL  # noqa: F401
        except ImportError:
            raise SystemExit("bench: comparing images needs Pillow. Run this in scripts/shell.sh") from None
    pairs = args.pairs if args.kind == "time" else 1
    if pairs < 1 or pairs > 5 and not args.reason:
        raise SystemExit("bench: more than 5 pairs need --reason. A spread this large rarely narrows with more runs")
    if args.fresh and not args.reason:
        raise SystemExit("bench: --fresh needs --reason, because a stored result already answers the same question")
    env = dict(item.split("=", 1) for item in args.env)
    recomp = args.recomp or next(
        (
            p
            for p in (args.host.resolve().parents[1], Path(config()["recomp"] or REPO / "build/recomp"))
            if (p / "bundles" / title["bundle"]).exists()
        ),
        REPO / "build/recomp",
    )
    storages = named_storages(recomp)
    check_cover(storages)
    spec = dict(
        kind=args.kind,
        title=title,
        host=store_host(args.host),
        base=store_host(args.base) if args.base else None,
        env=env,
        pairs=pairs,
        cold=args.cold,
        wrap=args.wrap,
        at=[int(args.at[0]), args.at[1]] if args.at else None,
        recomp=str(recomp.resolve()),
        libraries=library_digests(recomp, title["bundle"]),
        nand=nand_snapshot(),
        storages=[str(root) for root in storages],
        machine=machine(),
        fresh=args.fresh,
        reason=args.reason,
        cpus=sorted(os.sched_getaffinity(0)),
        other_cpu_percent=config()["other_cpu_percent"],
        # These choose the libraries and the driver, so they count as input.
        shell={k: os.environ[k] for k in ("LD_LIBRARY_PATH", "XDG_DATA_DIRS", "VK_DRIVER_FILES") if k in os.environ},
    )
    spec["key"] = digest([run_key(spec, spec["host"], args.kind), spec["base"], pairs, args.wrap, args.at])
    return spec


def own_scope():
    """A command prefix that takes a supervisor out of the caller's systemd scope, which can end with an agent's session."""
    prefix = ["systemd-run", "--user", "--scope", "--quiet", "--collect"]
    try:
        return prefix if subprocess.run([*prefix, "true"], capture_output=True, timeout=10).returncode == 0 else []
    except (OSError, subprocess.TimeoutExpired):
        return []


def submit(args):
    if args.wait and os.getenv(LANE):
        raise SystemExit("bench: a job cannot wait for another job")
    spec, scope = make_spec(args), own_scope()
    with locked():
        prune()
        same = [s["id"] for s in active() if s.get("key") == spec["key"] and not s.get("cancel")]
        stored = STATE / "results" / spec["key"]
        if not args.fresh and not same and stored.exists():
            earlier = json.loads(stored.read_text())
            path = STATE / "jobs" / earlier / "state.json"
            same = [earlier] if path.exists() and load(earlier)["status"] == "done" else []
        if same and not args.fresh:
            job_id = same[0]
            print(f"bench: the same job exists, submitted {age(load(job_id)['submitted'])} ago", file=sys.stderr)
        else:
            job = Job.create(f"{args.kind} {args.title}", args.kind == "time", args.limit * 60, key=spec["key"])
            job_id = job.id
            write(job.dir / "spec.json", spec)
            with (job.dir / "supervisor.txt").open("w") as log:
                subprocess.Popen(
                    [*scope, sys.executable, __file__, "supervise", job_id, str(job.alive)],
                    pass_fds=[job.alive],
                    start_new_session=True,
                    stdin=subprocess.DEVNULL,
                    stdout=log,
                    stderr=log,
                    env={k: v for k, v in os.environ.items() if k not in (LANE, JOB, TAG, OWNER)},
                )
            os.close(job.alive)  # Only the supervisor holds the lock now.
    print(job_id, flush=True)
    return wait([job_id], None) if args.wait else 0


def age(since):
    seconds = max(0, time.time() - since)
    return (
        f"{seconds:.0f} s"
        if seconds < 100
        else f"{seconds / 60:.0f} min"
        if seconds < 6000
        else f"{seconds / 3600:.1f} h"
    )


def wait(job_ids, timeout):
    """Follow jobs until they end. Return the highest exit status."""
    seen, code, deadline = {}, 0, time.monotonic() + timeout if timeout else math.inf
    for job_id in job_ids:
        if not (STATE / "jobs" / job_id / "state.json").exists():
            raise SystemExit(f"bench: no job {job_id}")
    while job_ids:
        with locked():
            active()  # Notices a job whose supervisor died.
        for job_id in list(job_ids):
            state = load(job_id)
            if state["status"] in ("queued", "running"):
                (STATE / "jobs" / job_id / "waited").touch()
            if seen.get(job_id) != (news := (state["status"], state["reason"])):
                seen[job_id] = news
                print(
                    f"{time.strftime('%H:%M:%S')} {job_id} {state['label']}: {state['status']}, {state['reason']}",
                    flush=True,
                )
            if state["status"] not in ("queued", "running"):
                job_ids.remove(job_id)
                code = max(code, state["exit"])
                result = STATE / "jobs" / job_id / "result.txt"
                print(result.read_text() if result.exists() else f"files: {result.parent}", flush=True)
        if job_ids and time.monotonic() > deadline:
            print(f"bench: still going. Run again: bench.py wait {' '.join(job_ids)}", flush=True)
            return GOING
        time.sleep(0.5 if job_ids else 0)
    return code


def status():
    with locked():
        jobs = active()
    for s in sorted(jobs, key=lambda s: s["status"] != "running"):
        lane = "timed " if s["timed"] else "shared"
        since = s["started"] if s["status"] == "running" else s.get("requeued", s["submitted"])
        print(f"{s['status']:8}{lane} {s['id']} {s['label']}, {Path(s['owner']).name}, for {age(since)}: {s['reason']}")
    if not jobs:
        print("The bench is idle.")
    ended = [
        load(p.parent.name)
        for p in sorted((STATE / "jobs").glob("*/state.json"))
        if not (STATE / "active" / p.parent.name).exists()
    ][-5:]
    for s in ended:
        print(
            f"{s['status']:15} {s['id']} {s['label']}, {Path(s['owner']).name}, {age(s.get('ended', s['submitted']))} ago, "
            f"waited {s.get('waited_s', 0):.0f} s: {s['reason']}"
        )
    return 0


def cancel(job_ids):
    for job_id in job_ids:
        with locked():
            if job_id not in {s["id"] for s in active()}:
                raise SystemExit(f"bench: {job_id} does not wait or run")
            save(load(job_id) | dict(cancel=True))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    kinds = commands.add_parser("submit", help="queue a title run").add_subparsers(dest="kind", required=True)
    for kind, text in (
        ("shots", "capture frames, and compare them with --base"),
        ("time", "measure frames, and compare them with --base"),
    ):
        p = kinds.add_parser(kind, help=text)
        p.add_argument("title")
        p.add_argument("--host", type=Path, default=REPO / "build/recomp/host/cafe", help="the build to test")
        p.add_argument("--base", type=Path, help="the build to compare it with")
        p.add_argument("--recomp", type=Path, help="folder with bundles, iosu and root")
        p.add_argument("--frames", help="FIRST-LAST to time, or a list such as 250,400 to capture")
        p.add_argument("--env", action="append", default=[], metavar="NAME=VALUE")
        p.add_argument("--cold", action="store_true", help="start without shader caches")
        p.add_argument("--wrap", help="command to run the host under, such as 'perf record -o perf.data'")
        p.add_argument("--at", nargs=2, metavar=("FRAME", "COMMAND"), help="run a tool at a frame. {pid} is the host")
        p.add_argument("--fresh", action="store_true", help="do not use stored results")
        p.add_argument("--reason", help="why --fresh or more than 5 pairs are needed")
        p.add_argument("--limit", type=float, default=60, help="minutes the job may run")
        p.add_argument("--wait", action="store_true", help="wait for the result")
        p.add_argument("--pairs", type=int, default=3, help=argparse.SUPPRESS if kind == "shots" else "runs per build")
    p = commands.add_parser("wait", help="follow jobs until they end")
    p.add_argument("jobs", nargs="+")
    p.add_argument("--timeout", type=float, help=f"seconds. Exits with {GOING} if a job is still going")
    commands.add_parser("status", help="show what runs, what waits and why")
    commands.add_parser("cancel", help="stop or drop jobs").add_argument("jobs", nargs="+")
    p = commands.add_parser("run", help="hold a lane around a command, such as a build")
    p.add_argument("--timed", action="store_true", help="run it alone")
    p.add_argument("--limit", type=float, default=120, help="minutes")
    p.add_argument("argv", nargs="+", metavar="COMMAND")
    p = commands.add_parser("debug", help="start cafe by hand, for work that needs a live process")
    p.add_argument("--reason", required=True)
    p.add_argument("--limit", type=float, default=60, help="minutes")
    p.add_argument("argv", nargs="+", metavar="COMMAND")
    p = commands.add_parser("nand", help="copy the NAND again for later jobs")
    p.add_argument("--source", type=Path)
    if sys.argv[1:2] == ["supervise"]:
        return supervise_submitted(sys.argv[2], int(sys.argv[3]))
    args = parser.parse_args()
    if args.command == "submit":
        return submit(args)
    if args.command == "wait":
        return wait(args.jobs, args.timeout)
    if args.command == "status":
        return status()
    if args.command == "cancel":
        return cancel(args.jobs)
    if args.command == "nand":
        print(nand_snapshot(args.source or default_nand()))
        return 0
    if args.command == "debug":
        with locked(), (STATE / "debug.log").open("a") as log:
            log.write(
                json.dumps(dict(at=time.strftime("%F %T"), owner=worktree(), reason=args.reason, command=args.argv))
                + "\n"
            )
        return hold("debug", args.argv, False, args.limit * 60, {JOB: "debug"})
    return hold(Path(args.argv[0]).name, args.argv, args.timed, args.limit * 60, {})


if __name__ == "__main__":
    sys.exit(main())
