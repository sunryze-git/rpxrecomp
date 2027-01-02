#!/usr/bin/env python3
"""Queue title runs, builds and tests on this machine and share their results. See docs/bench.md."""

import argparse
from contextlib import contextmanager, nullcontext
import ctypes
import fcntl
import hashlib
import itertools
import json
import math
import os
from pathlib import Path
import platform
import re
import resource
import shlex
import shutil
import signal
import socket
import statistics
import struct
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
    other_gpu_percent=10,
    quiet_wait_s=300,
    never_beside=[],
    steady_gpu_clock=True,
    keep_s=14 * 86400,
    debug_slots=1,
    long_debug_s=600,
    old_lock=None,
    recomp=None,
)
RENDERER_MODE = "performance"  # Of timed runs, whatever the default of a build is.
TICK = os.sysconf("SC_CLK_TCK")
FAILED, USAGE, INCONCLUSIVE, GOING = 1, 2, 3, 4
TITLES = {
    "menu": dict(
        bundle="menu/men.so",
        frames=[2000, 2590],
        shots=[250],
        # Ranges measured over five runs. The plaza on the TV picks a different zoom per boot.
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


def running_programs():
    names = set()
    for entry in Path("/proc").iterdir():
        if entry.name.isdigit():
            try:
                names.add((entry / "comm").read_text().strip())
            except OSError:
                continue
    return names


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
        self.gpu, self.guarded = False, 0  # Whether the job draws, and when its neighbours were last checked.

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
        if self.holding and self.gpu and time.monotonic() - self.guarded > 1:
            self.guarded = time.monotonic()
            if found := running_programs() & set(self.config["never_beside"]):
                raise Stopped(f"{', '.join(sorted(found))} runs, which must not share the GPU with a title")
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

    def spawn(self, command, env, new_session=True, counters=None, **options):
        """Start a process that dies with this one. Must run in the main thread, which the kernel watches."""
        parent, libc = os.getpid(), ctypes.CDLL(None)

        def die_with_parent():
            libc.prctl(1, signal.SIGKILL)  # PR_SET_PDEATHSIG
            if os.getppid() != parent:
                os._exit(1)
            if counters:
                counters.attach()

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


class Counters:
    """Instructions and cycles that a process and all it starts spend outside the kernel. Both are None where the kernel
    or the CPU does not count them."""

    EVENTS = dict(instructions=1, cycles=0)  # PERF_COUNT_HW_*
    PERF_EVENT_OPEN = {"x86_64": 298, "aarch64": 241}.get(platform.machine())

    def __init__(self):
        self.here, self.there = socket.socketpair()
        self.files = None  # Until the child has sent them, once.

    def attach(self):
        """Count this process from now on. Runs in the child, because its parent could miss what it starts at once."""
        found = []
        for event in self.EVENTS.values() if self.PERF_EVENT_OPEN else ():
            # PERF_TYPE_HARDWARE, with the times enabled and running. inherit, exclude_kernel and exclude_hv.
            about = ctypes.create_string_buffer(struct.pack("IIQQQQQ", 0, 64, event, 0, 0, 3, 0x62), 64)
            file = ctypes.CDLL(None).syscall(self.PERF_EVENT_OPEN, about, 0, -1, -1, ctypes.c_ulong(8))
            if file >= 0:
                found.append(file)
        socket.send_fds(self.there, [b"x"], found if len(found) == len(self.EVENTS) else [])

    def read(self):
        """Per event, its count and how long it was enabled and really counted."""
        if self.files is None:
            self.files = socket.recv_fds(self.here, 1, len(self.EVENTS))[1]
        return {name: struct.unpack("QQQ", os.read(file, 24)) for name, file in zip(self.EVENTS, self.files)}

    def close(self):
        for file in self.files or ():
            os.close(file)
        self.here.close()
        self.there.close()


def counted(before, after, name):
    """What was counted between two readings, scaled up if the CPU had to share its counters."""
    if name not in before or name not in after:
        return None
    count, enabled, running = (b - a for a, b in zip(before[name], after[name]))
    return count * enabled / running if running else None


def busy_ticks(cpus):
    """How long these CPUs have worked so far."""
    total = 0
    for line in Path("/proc/stat").read_text().splitlines():
        if (m := re.match(r"cpu(\d+) ", line)) and int(m[1]) in cpus:
            ticks = list(map(int, line.split()[1:9]))
            total += sum(ticks) - ticks[3] - ticks[4]
    return total


def cpu_others(title=()):
    """CPU time so far in ticks, by process, of those outside the title."""
    found = {}
    for entry in Path("/proc").iterdir():
        if entry.name.isdigit() and int(entry.name) not in title:
            try:
                name, fields = (entry / "stat").read_text().split("(", 1)[1].rsplit(")", 1)
                found[int(entry.name)] = name, sum(map(int, fields.split()[11:13]))
            except OSError:
                continue  # It has ended.
    return found


def cpu_share(before, after, seconds):
    """The cores that each program used between two readings."""
    shares = {}
    for pid, (name, t) in after.items():
        name = "kernel workers" if name.startswith("kworker/") else name  # Theirs change with the work.
        shares[name] = shares.get(name, 0) + max(0, t - before.get(pid, ("", 0))[1]) / TICK / seconds
    return shares


def gpu_clients(title=()):
    """GPU time so far in seconds, by client, of the processes outside the title that this user may read."""
    found = {}
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit() or int(entry.name) in title:
            continue
        try:
            name, files = (entry / "comm").read_text().strip(), list((entry / "fd").iterdir())
        except OSError:
            continue  # It has ended or belongs to someone else.
        for file in files:
            try:
                if not os.readlink(file).startswith("/dev/dri/"):
                    continue
                about = (entry / "fdinfo" / file.name).read_text()
            except OSError:
                continue  # Only this file has closed. A client left out here would seem to start between two readings.
            if client := re.search(r"^drm-client-id:\s*(\d+)", about, re.M):
                spent = re.findall(r"^drm-engine-(?:gfx|compute|render):\s*(\d+) ns", about, re.M)
                # A client can have several files, in several processes.
                found[client[1]] = name, sum(map(int, spent)) / 1e9
    return found


def gpu_share(before, after, seconds):
    """The share of a GPU that each program used between two readings."""
    shares = {}
    for client, (name, spent) in after.items():
        shares[name] = shares.get(name, 0) + max(0, spent - before.get(client, ("", 0))[1]) / seconds
    return shares


def usage(job_id, cpus, counters):
    """CPU time so far: per thread of the title, per other process, and in all on the CPUs the title may use."""
    own, delay, threads = 0, {}, {}
    title = members(job_id)
    # The title first and quickly, because it goes on meanwhile.
    at, busy, counts = time.monotonic(), busy_ticks(cpus), counters.read()
    for pid in title:
        try:
            own += time.clock_gettime(~pid << 3 | 2)  # Its CPU clock in clock_getcpuclockid(). /proc rounds to ticks.
            tasks = list(Path(f"/proc/{pid}/task").iterdir())
        except OSError:
            continue  # It has ended.
        for task in tasks:
            try:
                name, fields = (task / "stat").read_text().split("(", 1)[1].rsplit(")", 1)
                threads[f"{name}/{task.name}"] = sum(map(int, fields.split()[11:13]))
                delay[task.name] = int((task / "schedstat").read_text().split()[1]) / 1e9
            except OSError:
                continue  # Only this thread has ended.
    return dict(
        at=at,
        own=own,
        busy=busy,
        delay=delay,
        threads=threads,
        others=cpu_others(title),
        gpu_others=gpu_clients(title),
        counters=counts,
    )


def percentile(values, percent):
    ordered = sorted(values)
    return ordered[max(0, math.ceil(len(ordered) * percent / 100) - 1)]


def largest(cores):
    return sorted(cores.items(), key=lambda kv: -kv[1])[:4]


def summarize(rows, before, after, gpu, clock):
    ticks = (after["at"] - before["at"]) * TICK
    threads = {name: (t - before["threads"].get(name, 0)) / ticks for name, t in after["threads"].items()}
    others = cpu_share(before["others"], after["others"], after["at"] - before["at"])
    intervals = [r["interval"] for r in rows]
    own = (after["own"] - before["own"]) / (after["at"] - before["at"])
    delay = sum(seconds - before["delay"].get(task, 0) for task, seconds in after["delay"].items())
    counts = {name: counted(before["counters"], after["counters"], name) for name in Counters.EVENTS}
    p50 = percentile(intervals, 50)
    gpu_others = gpu_share(before["gpu_others"], after["gpu_others"], after["at"] - before["at"])
    # A frame without a finished batch has its GPU time in a later one, so all frames share the sum.
    gpu_timed = any(r.get("gpu_batches", 1) and "gpu" in r for r in rows)
    return dict(
        fps=1000 / statistics.fmean(intervals),
        p50=p50,
        p99=percentile(intervals, 99),
        worst=max(intervals),
        missed=sum(i > 1.5 * p50 for i in intervals),
        render=statistics.fmean(r.get("cpu", 0) for r in rows),
        **{name: None if count is None else count / len(rows) / 1e6 for name, count in counts.items()},
        gpu=sum(r.get("gpu", 0) for r in rows) / len(rows) if gpu_timed else None,
        shader_wait=sum(r.get("shader_wait", 0) for r in rows),
        cores=own,
        other_cores=max(0, (after["busy"] - before["busy"]) / ticks - own),
        delay=100 * delay / (after["at"] - before["at"]) / own if own else 0,
        cpu=(after["own"] - before["own"]) * 1000 / len(rows),
        gpu_busy=statistics.fmean(gpu) if gpu else None,
        gpu_clock=statistics.fmean(clock) if clock else None,
        other_gpu=100 * sum(gpu_others.values()),
        threads=[(name.rsplit("/", 1)[0], cores) for name, cores in largest(threads)],
        others=[o for o in largest(others) if o[1] >= 0.05],
        gpu_others=[o for o in largest(gpu_others) if o[1] >= 0.01],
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


def sides(spec):
    """What each side of a job runs, as a spec of its own."""
    # Older jobs have one set of settings, and like replays one set of recompiled code.
    env = spec.get("base_env", spec["env"])
    old = dict(baseline=spec | dict(host=spec["base"], env=env) | spec.get("base_code", {})) if spec["base"] else {}
    return old | dict(candidate=spec)


RUN_ON = 30  # Frames after the timed ones.
GPU_LOST = re.compile(r"context is lost|DEVICE_LOST|VkResult -4\b")


def private_env(spec, home, cache, out):
    """What a cafe gets from the bench whatever it runs, with folders of its own below home."""
    for name in ("home", "config", "data", "state", "tmp"):
        (home / name).mkdir()
    (home / "run").mkdir(mode=0o700)
    return (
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
            RECOMP_CRASH_DIR=out,
        )
    )


def failure(status, out):
    """Why a cafe ended with an error, from its log."""
    text = (out / "log.txt").read_text(errors="replace")
    # A crash report explains itself before its call stack.
    told = [x for x in text.partition("call stack:")[0].splitlines() if x.strip() and "Latte frame" not in x]
    why = ". The GPU was reset during the run" if GPU_LOST.search(text) else ""
    return f"ended with status {status}: {' | '.join(told[-4:])}. See {out / 'log.txt'}{why}"


KERNEL_FAULT = re.compile(
    r"ring \S+ (?:timeout|reset)|GPU reset|GPU hang|device wedged|Illegal opcode|page fault.*(?:hub|ring)|device coredump|Xid"
)


def check_kernel(job, name, since):
    """Stop the job if the kernel logged a GPU fault since then. Finds nothing where this user may not read the log."""
    try:
        command = ["journalctl", "-k", "-q", "-o", "short-precise", f"--since=@{int(since)}"]
        log = subprocess.run(command, capture_output=True, text=True, errors="replace").stdout
    except OSError:
        return
    if faults := [line for line in log.splitlines() if KERNEL_FAULT.search(line)]:
        (job.dir / "kernel.txt").write_text(log)
        raise Stopped(
            f"the kernel reported a GPU fault during {name}: {faults[0]}. See {job.dir / 'kernel.txt'}. For about "
            "5 minutes, root can copy more from /sys/class/drm/card*/device/devcoredump/data"
        )


@contextmanager
def watched(job, name):
    """Around a run on the GPU. A fault of the GPU explains more than how the run ended."""
    started = time.time()
    try:
        yield
    finally:
        check_kernel(job, name, started)


def check_input(spec):
    """Stop if the capture or the recompiled code of a side is no longer what the job was submitted for."""
    if spec["kind"] == "replay":
        if capture_digest(spec["title"]["capture"]) != spec["libraries"]:
            raise Stopped(f"{spec['title']['capture']} changed after the job was submitted")
    elif library_digests(spec["recomp"], spec["title"]["bundle"]) != spec["libraries"]:
        raise Stopped(f"the libraries in {spec['recomp']} changed after the job was submitted")


def launch(job, spec, out, cache, timed):
    """Run a title once on private copies of its save data. Return the timings of its frame window."""
    title, host = spec["title"], spec["host"]
    first, last = title["frames"]
    out.mkdir(parents=True)
    rows, marks, gpu, clock, counters = [], [], [], [], Counters() if timed else None
    with tempfile.TemporaryDirectory(prefix="run-", dir=job.dir) as scratch:
        home = Path(scratch)
        copy(STATE / "nand" / spec["nand"], home / "nand")
        recomp = Path(spec["recomp"])
        env = private_env(spec, home, cache, out) | dict(
            RECOMP_MODS_DIR=home / "mods",
            RECOMP_NAND=home / "nand",
            RECOMP_ROOT=recomp / "root",
            RECOMP_IOSU=recomp / "iosu/iosu.so",
            RECOMP_BUNDLES=recomp / "bundles",
            RECOMP_LATTE_FRAME_STATS="1",
            RECOMP_SHOT_DIR=out,
            RECOMP_IOSU_LOG=out / "iosu.log",
            # The title ends after its last capture. Encoding that must not count as work of the timed frames.
            RECOMP_GX2_SHOT=last + RUN_ON if timed else ",".join(map(str, title["shots"])),
        )
        if not timed:
            env |= build_budget(job.config["shared"], inherit=False)
            env["RECOMP_FRAME_CLOCK"] = "1"
        else:
            env["RECOMP_LATTE_RENDERER_MODE"] = RENDERER_MODE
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
                counters=counters,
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
                        marks.append(usage(job.id, spec["cpus"], counters))
                    if timed and first < frame <= last:
                        rows.append({k: float(v) for k, v in re.findall(r"(\w+)=([\d.]+)", line)})
                    if spec["at"] and frame >= spec["at"][0]:
                        reached.set()

            def sample_gpu():
                sensors = list(Path("/sys/class/drm").glob("card*/device/gpu_busy_percent"))
                while sensors and not done.wait(0.1):
                    if len(marks) == 1:
                        load, card = max((int(s.read_text()), s.parent) for s in sensors)
                        gpu.append(load)
                        for hertz in card.glob("hwmon/hwmon*/freq1_input"):
                            clock.append(int(hertz.read_text()) / 1e6)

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
                if counters:
                    counters.close()
    if proc.returncode:
        raise Stopped(f"the title {failure(proc.returncode, out)}")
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
    elif not marks[1]["threads"]:
        raise Stopped(f"the title had ended before its CPU time was read, see {out / 'log.txt'}")
    if storages and covered != [True]:
        raise Stopped(f"the title may have used {', '.join(storages)} instead of its copy")
    check_input(spec)  # The title read it in place.
    return summarize(rows, *marks, gpu, clock) if timed else None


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


def run_key(spec, kind):
    # Older jobs have no storages.
    return digest(
        [
            kind,
            *(
                spec[k]
                for k in (
                    "host",
                    "title",
                    "env",
                    "shell",
                    "cpus",
                    "other_cpu_percent",
                    "cold",
                    "libraries",
                    "nand",
                    "machine",
                )
            ),
            *spec.get("storages", []),
        ]
    )


def plain(spec):
    """Whether the runs can stand for others. Tools attached to a run change it."""
    return not spec["wrap"] and not spec["at"] and spec["machine"]["gpu"]


def warm_cache(job, spec, timed):
    """Shader caches that one earlier run of this build has filled."""
    seed = STATE / "seeds" / run_key(spec, "time" if timed else "shots")
    if not seed.exists():
        job.update(reason="running: fills the shader caches")
        cache = job.dir / f"warm-{seed.name}"
        cache.mkdir()
        with watched(job, "the warm-up"):
            launch(job, spec | dict(wrap=None, at=None), job.dir / "out" / f"warmup-{seed.name}", cache, timed)
        seed.parent.mkdir(exist_ok=True)
        try:
            cache.rename(seed)
        except OSError:
            pass  # Another job was faster.
    os.utime(seed)
    return seed


def run_once(job, spec, name, timed):
    with tempfile.TemporaryDirectory(prefix="cache-", dir=job.dir) as scratch:
        cache = Path(scratch) / "cache"
        cache.mkdir() if spec["cold"] else copy(warm_cache(job, spec, timed), cache)
        job.update(reason=f"running: {name}")
        with watched(job, name):
            return launch(job, spec, job.dir / "out" / name, cache, timed)


def capture(job, spec, name, again=False):
    """A folder with the images of a build, from an earlier run if there is one."""
    stored = STATE / "captures" / run_key(spec, "shots")
    if stored.exists() and plain(spec) and not spec["fresh"] and not again:
        os.utime(stored)
        return stored
    run_once(job, spec, name, timed=False)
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
    new = capture(job, spec, "candidate")
    lines = [f"images: {new}"]
    if not spec["base"]:
        return 0, lines
    import shot_diff

    base = sides(spec)["baseline"]
    old = capture(job, base, "baseline", again=run_key(base, "shots") == run_key(spec, "shots"))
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


@contextmanager
def steady_gpu_clock():
    """Around runs that compare GPU time. Left alone, the clock drops for the side that gives the GPU less to do, which
    then looks slower. The driver takes the clock back when the file closes, so also if the bench dies. Returns what to
    tell the reader."""
    node = None
    try:
        # Two calls of amdgpu: make a context, then ask for a fixed clock for as long as that lives.
        context, make, set_clock, standard = 0xC0106442, 1, 6, 1
        cards = [p for p in Path("/sys/class/drm").glob("renderD*/device") if (p / "mem_info_vram_total").exists()]
        if not cards:
            raise OSError("only the amdgpu driver can do that")
        card = max(cards, key=lambda p: int((p / "mem_info_vram_total").read_text()))
        node = os.open(Path("/dev/dri") / card.parent.name, os.O_RDWR | os.O_CLOEXEC)
        call = bytearray(struct.pack("=IIIi", make, 0, 0, 0))
        fcntl.ioctl(node, context, call)
        call[:] = struct.pack("=IIIi", set_clock, standard, struct.unpack_from("=I", call)[0], 0)
        fcntl.ioctl(node, context, call)
        note = "GPU clock: held steady"
    except OSError as error:
        note = f"GPU CLOCK NOT HELD: {error}. A side that gives the GPU less to do can show more GPU time"
    try:
        yield note
    finally:
        if node is not None:
            os.close(node)


WARMUPS, PASSES = 3, 3
START = 10  # Frames of the first pass that a title would spend behind a loading screen.
RESTART = 2  # Frames after which a pass has checked all of guest memory again, which a title never does at once.


def play(job, spec, name, hashes=False):
    """Replay a capture once, from empty caches. Return the frames of each pass, and what other programs did."""
    out = job.dir / "out" / name
    out.mkdir(parents=True)
    job.update(reason=f"running: {name}")
    with tempfile.TemporaryDirectory(prefix="run-", dir=job.dir) as scratch, watched(job, name):
        home = Path(scratch)
        (home / "cache").mkdir()
        env = private_env(spec, home, home / "cache", out) | dict(RECOMP_LATTE_RENDERER_MODE=RENDERER_MODE)
        env |= spec["env"] | {JOB: job.id, LANE: "timed"}
        command = [*shlex.split(spec["wrap"] or ""), STATE / "hosts" / spec["host"] / "cafe"]
        command += ["--latte-replay", spec["title"]["capture"], "--passes", PASSES]
        command += ["--settle", f"{RESTART},{START}", *(["--hash"] if hashes else [])]

        def reading():
            own = resource.getrusage(resource.RUSAGE_CHILDREN)
            busy = busy_ticks(spec["cpus"]) / TICK - own.ru_utime - own.ru_stime
            return time.monotonic(), busy, cpu_others(), gpu_clients()

        before = reading()
        with (out / "replay.txt").open("w") as text, (out / "log.txt").open("w") as log:
            proc = job.spawn(
                list(map(str, command)),
                env={k: str(v) for k, v in env.items()},
                cwd=out,
                stdin=subprocess.DEVNULL,
                stdout=text,
                stderr=log,
            )
            sensors, clock = list(Path("/sys/class/drm").glob("card*/device/gpu_busy_percent")), []
            try:
                while proc.poll() is None:
                    job.check()
                    # Each pass is printed at its end, so this leaves out the start.
                    if sensors and (out / "replay.txt").stat().st_size:
                        card = max((int(s.read_text()), s.parent) for s in sensors)[1]
                        clock += [int(f.read_text()) / 1e6 for f in card.glob("hwmon/hwmon*/freq1_input")]
                    if time.monotonic() - before[0] > spec["title"]["timeout"]:
                        raise Stopped(f"the replay ran over {spec['title']['timeout']} s, see {out / 'log.txt'}")
                    time.sleep(0.05)
            finally:
                kill_job(job.id, own=True)
                proc.wait()
        after = reading()
    if proc.returncode:
        raise Stopped(f"the replay {failure(proc.returncode, out)}")
    check_input(spec)  # It read the capture in place.
    passes, skipped = {}, 0
    for line in (out / "replay.txt").read_text().splitlines():
        if m := re.match(r"pass \d+ skipped (\d+) draws", line):
            skipped = max(skipped, int(m[1]))
        if m := re.match(r"pass (\d+) frame \d+ (.*)", line):
            passes.setdefault(int(m[1]), []).append(dict(re.findall(r"(\w+)=(\S+)", m[2])))
    lengths = {len(frames) for frames in passes.values()}
    if any("elapsed" not in frame for frames in passes.values() for frame in frames):
        raise Stopped("this build's replay does not report elapsed time. Use one from a newer commit")
    if sorted(passes) != list(range(WARMUPS + PASSES)) or len(lengths) != 1:
        raise Stopped(f"the replay printed {len(passes)} of {WARMUPS + PASSES} passes, see {out / 'replay.txt'}")
    seconds = after[0] - before[0]
    others, gpu_others = cpu_share(before[2], after[2], seconds), gpu_share(before[3], after[3], seconds)
    return [passes[i] for i in sorted(passes)], dict(
        skipped=skipped,
        gpu_clock=statistics.fmean(clock) if clock else None,
        other_cores=max(0, (after[1] - before[1]) / seconds),
        other_gpu=100 * sum(gpu_others.values()),
        others=[o for o in largest(others) if o[1] >= 0.05],
        gpu_others=[o for o in largest(gpu_others) if o[1] >= 0.01],
    )


# What the replay calls them. Time that a thread waits for a shader only shows in the elapsed time.
KINDS = dict(elapsed="elapsed", thread="cp", instructions="minstr", cpu="process", gpu="gpu").items()


def pieces(passes):
    """What a replay tells apart. The first pass starts with empty caches. After its start, each new frame still has
    things to draw that the renderer has not seen. The last passes only repeat known frames, but start with a restart."""
    return (
        ("warm", [frames[RESTART:] for frames in passes[WARMUPS:] if len(frames) > RESTART]),
        ("new", [frames[START:] for frames in passes[:1] if len(frames) > START]),
        ("cold", [frames[:START] for frames in passes[:1]]),
    )


def replay_costs(passes):
    """The costs per frame of each piece."""
    found = {}
    for part, chosen in pieces(passes):
        for name, key in KINDS:
            rows = [[float(frame[key]) for frame in frames] for frames in chosen]
            counted = any(map(any, rows))  # All are 0 where the machine cannot count them.
            found[f"{part}_{name}"] = statistics.fmean(itertools.chain(*rows)) if counted else None
            # A frame that is slow in every pass has more work. One that is slow once was disturbed.
            usual = [statistics.median(frame) for frame in zip(*rows)]
            found[f"{part}_worst_{name}"] = max(usual, default=None) if counted else None
            found[f"{part}_worst_any_{name}"] = max(map(max, rows), default=None) if counted else None
        for key in ("draws", "submits"):
            values = [float(f[key]) for frames in chosen for f in frames]
            found[f"{part}_{key}"] = statistics.fmean(values) if values else None
    return found


def compare_images(shown):
    """Whether all sides show the same images once their caches are full, what makes the times of a piece worthless, and
    text about both."""
    final = {side: [(f["tv"], f["drc"]) for f in passes[-1]] for side, passes in shown.items()}
    lines, same, late = [], True, {}
    for side, passes in shown.items():
        seen = [[(f["tv"], f["drc"]) for f in frames] for frames in passes]
        if not any(int(h, 16) for frame in final[side] for h in frame):
            lines.append(f"IMAGES MISSING: {side} showed none")
            same = False
        if loose := [i for i, frame in enumerate(zip(*seen[WARMUPS:])) if len(set(frame)) > 1]:
            lines.append(
                f"IMAGES UNSTABLE: {side} draws {len(loose)} of {len(final[side])} frames differently each time"
            )
            same = False
        # Draws that wait for a shader can be left out, which makes a first pass look cheap.
        for part, frames in (("cold", slice(START)), ("new", slice(START, None))):
            if wrong := sum(a != b for a, b in zip(seen[0][frames], final[side][frames])):
                late.setdefault(part, []).append(f"{side} did not draw {wrong} frames completely")
    if len(final) == 2:
        old, new = final.values()
        if wrong := [i for i, (a, b) in enumerate(zip(old, new)) if a != b]:
            screens = [n for j, n in enumerate(("TV", "GamePad")) if any(old[i][j] != new[i][j] for i in wrong)]
            lines.insert(
                0,
                f"IMAGES DIFFER in {len(wrong)} of {len(old)} frames, first in {wrong[0]}, on {' and '.join(screens)}",
            )
            same = False
        elif len(old) != len(new):
            lines.insert(0, f"IMAGES DIFFER: {len(old)} and {len(new)} frames")
            same = False
        elif same:
            lines.insert(0, f"IMAGES SAME in all {len(old)} frames")
    return same, {part: " and ".join(texts) for part, texts in late.items()}, lines


def replay_job(job, spec):
    """Check the images of both sides in runs of their own, because reading them back costs time. Then time them."""
    checked = {side: play(job, one, f"{side}-images", True) for side, one in sides(spec).items()}
    same, void, lines = compare_images({side: passes for side, (passes, _) in checked.items()})
    skipped = {side: about["skipped"] for side, (_, about) in checked.items()}
    if any(skipped.values()):
        lines.append("DRAWS SKIPPED in each pass: " + ", ".join(f"{side} {n}" for side, n in skipped.items()))
    why = [] if same else ["the sides do not draw the same"]
    if len(set(skipped.values())) > 1:
        why.append("one side skips more draws")
    if why:
        void = dict.fromkeys(PIECES, f"{' and '.join(why)}, so the times do not compare equal work")

    def measure(one, name):
        # For this run only, because a long job lets others run in between.
        with steady_gpu_clock() if job.config["steady_gpu_clock"] else nullcontext("GPU clock: not held") as clock:
            passes, others = play(job, one, name)
        if clock not in lines:
            lines.append(clock)
        side = name.rpartition("-")[0]
        if others["skipped"] != skipped[side]:
            raise Stopped(
                f"{name} skipped {others['skipped']} draws in a pass, but {skipped[side]} with its images read"
            )
        return replay_costs(passes) | others

    code, result = time_job(job, spec | dict(void=void), measure, lines)
    return FAILED if why else code, [*lines, *result]


# Parts of a result: a name, the costs, what else is judged, and what only helps to explain them. Each row has a label, a
# name in a run and digits. A job has to be able to show a change in each cost.
PIECES = dict(
    warm="WARM, frames it has drawn before",
    new=f"NEW FRAMES, drawn for the first time, after the first {START}",
    cold=f"COLD, the first {START} frames with empty caches",
)
OTHERS = (("other programs, cores", "other_cores", 2), ("other programs, GPU %", "other_gpu", 1))
LIVE = (
    (
        "",
        (
            ("render CPU, ms per frame", "render", 3),
            ("all CPU, ms per frame", "cpu", 2),
            ("instructions, M per frame", "instructions", 2),
            ("GPU, ms per frame", "gpu", 3),
        ),
        (("missed frames", "missed", 1), ("FPS", "fps", 1), ("frame p99 ms", "p99", 2)),
        (
            ("worst frame ms", "worst", 1),
            ("frame p50 ms", "p50", 2),
            ("shader wait ms, in all", "shader_wait", 1),
            ("cycles, M per frame", "cycles", 2),
            ("CPU cores used", "cores", 2),
            ("waits for a CPU, % of CPU time", "delay", 1),
            ("GPU busy %", "gpu_busy", 0),
            ("GPU clock MHz", "gpu_clock", 0),
            *OTHERS,
        ),
    ),
)
REPLAY = tuple(
    (
        part,
        (
            ("elapsed, ms per frame", f"{part}_elapsed", 3),
            ("all CPU, ms per frame", f"{part}_cpu", 3),
            ("GPU, ms per frame", f"{part}_gpu", 3),
            *(thread if part == "warm" else []),
        ),
        (
            *([("worst repeatable frame, elapsed ms", "warm_worst_elapsed", 2)] if part == "warm" else []),
            ("worst frame, elapsed ms", f"{part}_worst_any_elapsed", 2),
            ("worst frame, GPU ms", f"{part}_worst_any_gpu", 2),
        ),
        (
            *([] if part == "warm" else thread),
            ("GPU clock MHz", "gpu_clock", 0),
            ("draws per frame", f"{part}_draws", 0),
            ("submissions per frame", f"{part}_submits", 1),
            *OTHERS,
        ),
    )
    for part in ("warm", "new", "cold")
    # Shaders compile on this thread in one renderer and on others in the next, so cold it only helps to explain.
    for thread in [
        [
            ("render thread CPU, ms per frame", f"{part}_thread", 3),
            ("render thread instructions, M per frame", f"{part}_instructions", 3),
        ]
    ]
)


def layout(spec):
    return REPLAY if spec["kind"] == "replay" else LIVE


CHANCE = 0.005  # That equal builds look different in one row.
SMALLEST = 0.5  # Percent. A smaller difference is never called a change.


def student(inside, freedom):
    """The t that a share of Student's distribution lies within, both ways from 0. For even degrees of freedom."""
    low, high = 0, 1000
    for _ in range(60):
        t = (low + high) / 2
        angle = math.atan(t / math.sqrt(freedom))
        term = total = 1
        for k in range(1, freedom // 2):
            term *= (2 * k - 1) / (2 * k) * math.cos(angle) ** 2
            total += term
        low, high = (t, high) if math.sin(angle) * total < inside else (low, t)
    return t


def compare(key, old, new, jumpy=False):
    """Judge two equally long sets of runs by a t test. None if they are too few. The numbers are in percent of the old
    mean, or in the metric's own unit if that is 0. Jumpy ones are mostly still, with rare leaps."""
    count = len(old)
    if count < 3 or len(new) != count:
        return None
    mean = statistics.fmean(old)
    scale = 100 / abs(mean) if mean else 1
    spread = math.sqrt((statistics.variance(old) + statistics.variance(new)) / 2) * scale
    error, freedom = spread * math.sqrt(2 / count), 2 * count - 2
    # A whole missed frame per run is the least that matters.
    least = scale if key == "missed" else SMALLEST
    limit = max(least, student(1 - CHANCE, freedom) * error)
    catches = limit + student(0.8, freedom) * error
    change = (statistics.fmean(new) - mean) * scale
    changed = abs(change) >= limit * (1 - 1e-9)
    if jumpy:
        # A t test takes a leap for a change too often. So no run may overlap.
        changed = changed and (min(new) > max(old) or max(new) < min(old))
        catches = max(catches, (max(old + new) - min(old + new)) * scale)
    return dict(
        unit="%" if mean else "",
        change=change,
        changed=changed,
        noise=spread,
        # Aims at 9 in 10. The noise is itself a guess from a few runs, which leaves about 4 in 5.
        catches=catches,
    )


def cell(results, key, digits):
    values = [r[key] for r in results if r[key] is not None]
    if not values:
        return "n/a", []
    text = f"{statistics.fmean(values):.{digits}f}"
    return text + (f" ({min(values):.{digits}f} to {max(values):.{digits}f})" if len(values) > 1 else ""), values


def time_table(results, costs, jumps, context, claim=True):
    """The table, and how each judged row compares."""
    both = len(results) == 2
    heads = [*(f"{side} ({len(runs)})" for side, runs in results.items()), *(["change", ""] if both else []), "noise"]
    heads += ["would catch"] if both else []
    lines = ["| | " + " | ".join(heads) + " |", "|---" * (len(heads) + 1) + "|"]
    judged = {}
    for label, key, digits in (*costs, *jumps, *context):
        cells = [cell(runs, key, digits) for runs in results.values()]
        texts, values = [c[0] for c in cells], [c[1] for c in cells]
        if both:
            old, new = (statistics.fmean(v) if v else 0 for v in values)
            texts.append(f"{(new / old - 1) * 100:+.1f}%" if all(values) and old else "")
            context_only = (label, key, digits) in context
            row = (
                compare(key, *values, (label, key, digits) in jumps)
                if claim and not context_only and all(values)
                else None
            )
            if row:
                judged[label] = row
                texts[-1] = f"{row['change']:+.1f}{row['unit']}"
                texts += ["**changed**" if row["changed"] else "no change found"]
                texts += [f"{row[k]:.1f}{row['unit']}" for k in ("noise", "catches")]
            else:
                texts += [""] * 3
        elif (label, key, digits) not in context and len(values[0]) > 1 and statistics.fmean(values[0]):
            texts.append(f"{statistics.stdev(values[0]) / abs(statistics.fmean(values[0])) * 100:.1f}%")
        else:
            texts.append("")
        lines.append(f"| {label} | " + " | ".join(texts) + " |")
    return lines, judged


def busiest(runs, key):
    """Other programs by their mean use over all runs."""
    total = {}
    for name, share in (o for r in runs for o in r[key]):
        total[name] = total.get(name, 0) + share / len(runs)
    return largest(total)


def disturbed(spec, run):
    """Whether other programs used more than their share of the title's CPUs or of the GPU."""
    return (
        run["other_cores"] > len(spec["cpus"]) * spec["other_cpu_percent"] / 100
        or run["other_gpu"] > spec["other_gpu_percent"]
    )


def report(spec, pairs):
    """The result of a timed job from the pairs measured so far. Return its exit status and text."""
    whole = [p for p in pairs if len(p) == len(sides(spec))]
    quiet = [p for p in whole if not any(disturbed(spec, run) for run in p.values())]
    # Chosen by what other programs did, never by the timings.
    chosen = quiet if len(quiet) >= spec["pairs"] else whole or pairs
    results = {side: runs for side in sides(spec) if (runs := [p[side] for p in chosen if side in p])}
    if not results:
        return INCONCLUSIVE, ["INCONCLUSIVE: no run finished"]
    parts = layout(spec)
    tables, verdicts = [], []
    runs = [run for p in chosen for run in p.values()]
    for name, costs, jumps, context in parts:
        if name and all(run[key] is None for run in runs for _, key, _ in costs):
            verdicts.append((name, None, f"not measured here: the recording has {START} frames or fewer"))
            continue
        void = spec.get("void", {}).get(name)
        table, judged = time_table(results, costs, jumps, context, not void)
        tables += [f"{PIECES[name]}:" if name else "", *table]
        verdicts.append((name, costs, judged) if not void else (name, None, f"NO SPEED CLAIM: {void}"))
    notes = []
    if len(chosen) < len(whole):
        notes.append(f"left out {len(whole) - len(chosen)} of {len(whole)} pairs, which other programs disturbed")
    elif loud := len(whole) - len(quiet):
        notes.append(f"other programs disturbed {loud} of {len(whole)} pairs, which still count")
    for number, pair in enumerate(pairs, 1):
        if pair not in whole and pair not in chosen:
            for side, run in pair.items():
                costs = (
                    f"{name} {label} {cell([run], key, digits)[0]}".strip()
                    for name, rows, *_ in parts
                    for label, key, digits in rows
                )
                notes.append(
                    f"not in the table, because the other side is missing: {side}-{number}, " + ", ".join(costs)
                )
    for side, one in results.items():
        if "threads" not in one[-1]:
            continue
        notes.append(
            f"{side} busiest threads, in cores: " + ", ".join(f"{n} {t:.2f}" for n, t in one[-1]["threads"][:3])
        )
    for key, what, scale, digits in (("others", "cores", 1, 2), ("gpu_others", "% of the GPU", 100, 0)):
        if used := busiest(runs, key):
            notes.append(f"also running, in {what}: " + ", ".join(f"{n} {v * scale:.{digits}f}" for n, v in used))
    if not spec["base"]:
        return 0, [*tables, "", *notes]
    if len(results) < 2 or len(chosen) < 3:
        text = f"INCONCLUSIVE: too few pairs ({len(whole)}) to tell how much the runs of one build differ. It takes 3 or more"
        return INCONCLUSIVE, [text, *tables, "", *notes]
    lines, unsure = [], False
    for name, rows, judged in verdicts:
        vague, text = judge(spec, rows, judged, runs, len(chosen)) if rows else (True, [judged])
        lines += [f"{name.upper()}: {line}" if name else line for line in text]
        unsure |= vague
    return INCONCLUSIVE if unsure else 0, [*lines, *tables, "", *notes]


def judge(spec, rows, judged, runs, count):
    """Put the rows of one part into words. Also return whether a change as large as the goal could hide in a cost."""
    lines = []
    if changed := [f"{label} {row['change']:+.1f}{row['unit']}" for label, row in judged.items() if row["changed"]]:
        lines.append("CHANGED: " + ", ".join(changed))
    costs = {label: judged[label] for label, *_ in rows if label in judged}
    vague = {n: c for n, c in costs.items() if not c["changed"] and c["catches"] > spec["detect"]}
    if same := [f"{n} {c['catches']:.1f}%" for n, c in costs.items() if not c["changed"] and n not in vague]:
        lines.append("NO CHANGE FOUND, and one of this size would show in about 4 of 5 jobs: " + ", ".join(same))
    if vague:
        worst = max(c["catches"] for c in vague.values())
        cores, gpu = (statistics.fmean(r[key] for r in runs) for key in ("other_cores", "other_gpu"))
        lines.append(
            "INCONCLUSIVE: "
            + ", ".join(
                f"{n} differs by {c['noise']:.1f}% between runs of one build, so only {c['catches']:.1f}% would show"
                for n, c in vague.items()
            )
            + f". The goal is {spec['detect']:g}%. Other programs used {cores:.1f} cores and {gpu:.0f}% of the GPU. "
            f"At this noise it takes about {math.ceil(count * (worst / spec['detect']) ** 2)} pairs"
        )
    if missing := [label for label, *_ in rows if label not in judged]:
        lines.append(f"not measured here: {', '.join(missing)}")
    return bool(vague) or not costs, lines


def settle(job, spec, patience):
    """Wait until other programs leave the CPUs and the GPU alone, at most this long. Return the time it took."""
    started = time.monotonic()
    while (waited := time.monotonic() - started) < patience:
        busy, gpu, at = busy_ticks(spec["cpus"]), gpu_clients(), time.monotonic()
        while time.monotonic() - at < min(2, patience):
            job.check()
            time.sleep(0.1)
        seconds = time.monotonic() - at
        now = dict(
            other_cores=(busy_ticks(spec["cpus"]) - busy) / TICK / seconds,
            other_gpu=100 * sum(gpu_share(gpu, gpu_clients(), seconds).values()),
        )
        if not disturbed(spec, now):
            break
        job.update(
            reason=f"running: waits up to {patience - waited:.0f} s for other programs, which use "
            f"{now['other_cores']:.1f} cores and {now['other_gpu']:.0f}% of the GPU"
        )
    return time.monotonic() - started


def time_job(job, spec, measure=None, before=()):
    """Measure the sides in turns. Pairs that others disturbed are made up for if most pairs were left alone. If it stops
    early, the result starts with the lines from before."""
    measure = measure or (lambda one, name: run_once(job, one, name, timed=True))
    pairs, quiet, patience = [], 0, job.config["quiet_wait_s"]

    def result():
        code, lines = report(spec, pairs)
        return code, [*lines, f"every run: {job.dir / 'runs.jsonl'}"]

    try:
        while (
            len(pairs) < spec["pairs"]
            or quiet < spec["pairs"]
            and quiet > len(pairs) / 2
            and len(pairs) < 2 * spec["pairs"]
        ):
            if pairs:
                job.offer_turn()
            pairs.append({})
            number = len(pairs)
            for side in sorted(sides(spec), reverse=number % 2 == 0):  # Swap the order in every pair.
                patience -= settle(job, spec, patience)
                run = pairs[-1][side] = measure(sides(spec)[side], f"{side}-{number}")
                with (job.dir / "runs.jsonl").open("a") as file:
                    file.write(json.dumps(dict(side=side, pair=number, at=time.time(), **run)) + "\n")
            quiet += not any(disturbed(spec, run) for run in pairs[-1].values())
    except BaseException:  # The caller records why.
        if any(pairs):
            lines = ["STOPPED before the end. What was measured until then:", *before, *result()[1]]
            (job.dir / "result.txt").write_text("\n".join(lines) + "\n")
        raise
    return result()


def supervise_submitted(job_id, alive):
    os.set_inheritable(alive, False)
    job = Job(job_id, alive)
    spec = json.loads((job.dir / "spec.json").read_text())
    with supervise(job):
        job.enter()
        job.gpu = True
        for side in sides(spec).values():
            check_input(side)
        code, lines = dict(shots=shots_job, time=time_job, replay=replay_job)[spec["kind"]](job, spec)
        about = spec["machine"]
        lines += [
            f"machine: {about['name']}, {about['cpu']}, {', '.join(about['gpu']) or 'unknown GPU'}, Linux {about['kernel']}"
        ]
        settings = {
            side: " ".join(f"{k}={v}" for k, v in sorted(one["env"].items())) or "none"
            for side, one in sides(spec).items()
        }
        folders = {side: one["recomp"] for side, one in sides(spec).items()}
        if len(set(folders.values())) > 1:
            lines.append("recompiled code: " + ", ".join(f"{side} {path}" for side, path in folders.items()))
        elif spec["recomp"]:
            lines.append(f"recompiled code: {spec['recomp']}")
        if spec["kind"] != "shots":
            modes = [
                (spec["title"].get("env", {}) | one["env"]).get("RECOMP_LATTE_RENDERER_MODE", RENDERER_MODE)
                for one in sides(spec).values()
            ]
            lines.append("renderer mode: " + ", ".join(dict.fromkeys(modes)))
        if len(set(settings.values())) > 1:
            lines.append("settings: " + ", ".join(f"{side} {text}" for side, text in settings.items()))
        elif spec["env"]:
            lines.append(f"settings: {settings['candidate']}")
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


def recompiled_code(recomp, bundle):
    """What a job records about the folder with the recompiled code of one side."""
    storages = named_storages(recomp)
    check_cover(storages)
    return dict(
        recomp=str(recomp.resolve()),
        libraries=library_digests(recomp, bundle),
        storages=[str(root) for root in storages],
    )


def capture_digest(path):
    try:
        return {"capture": file_digest(path)}
    except OSError as error:
        raise SystemExit(f"bench: {error}") from None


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
            used |= {run_key(side, kind) for side in sides(spec).values() for kind in ("shots", "time")}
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


def settings(items):
    return dict(item.split("=", 1) for item in items)


def check_timing(args):
    if args.pairs < 1 or args.pairs > 10 and not args.reason:
        raise SystemExit("bench: more than 10 pairs need --reason, because they keep the machine from others for long")
    if args.detect < 1:
        raise SystemExit(
            f"bench: --detect needs 1 or more, because differences under {SMALLEST}% never count as a change"
        )


def common_spec(args, base):
    """What a job of any kind records. Everything that changes a run has to be part of its key."""
    if args.fresh and not args.reason:
        raise SystemExit("bench: --fresh needs --reason, because a stored result already answers the same question")
    return dict(
        kind=args.kind,
        host=store_host(args.host),
        base=store_host(base) if base else None,
        env=settings(args.env + args.host_env),
        base_env=settings(args.env + args.base_env),
        detect=args.detect,
        wrap=args.wrap,
        machine=machine(),
        fresh=args.fresh,
        reason=args.reason,
        cpus=sorted(os.sched_getaffinity(0)),
        other_cpu_percent=config()["other_cpu_percent"],
        other_gpu_percent=config()["other_gpu_percent"],
        # These choose the libraries and the driver, so they count as input.
        shell={k: os.environ[k] for k in ("LD_LIBRARY_PATH", "XDG_DATA_DIRS", "VK_DRIVER_FILES") if k in os.environ},
    )


def with_key(spec):
    runs = [run_key(side, spec["kind"]) for side in sides(spec).values()]
    spec["key"] = digest([runs, *(spec[k] for k in ("pairs", "detect", "other_gpu_percent", "wrap", "at"))])
    return spec


def make_replay_spec(args):
    check_timing(args)
    path = next((p for p in (Path(args.title), STATE / "replays" / f"{args.title}.latte") if p.is_file()), None)
    if not path:
        raise SystemExit(f"bench: no capture {args.title}, as a file or in {STATE / 'replays'}")
    base = args.base or (args.host if args.host_env or args.base_env else None)
    return with_key(
        common_spec(args, base)
        | dict(
            title=dict(capture=str(path.resolve()), passes=[WARMUPS, PASSES], timeout=args.timeout),
            pairs=args.pairs,
            cold=True,
            at=None,
            libraries=capture_digest(path),
            recomp=None,
            nand=None,
            storages=[],
        )
    )


def make_spec(args):
    if args.kind == "replay":
        return make_replay_spec(args)
    known = titles()
    if args.title not in known:
        raise SystemExit(f"bench: unknown title {args.title}. {STATE / 'titles.json'} can add to: {', '.join(known)}")
    title = dict(known[args.title])
    if args.frames and args.kind == "time":
        title["frames"] = list(map(int, args.frames.split("-")))
    elif args.frames:
        title["shots"] = sorted(set(map(int, args.frames.split(","))))
    title.setdefault("shots", [title["frames"][1]])
    # A setting or folder for one side asks for a comparison, if need be of a build with itself.
    base = args.base or (args.host if args.host_env or args.base_env or args.base_recomp else None)
    if args.kind == "time" and (len(title["frames"]) != 2 or title["frames"][0] >= title["frames"][1]):
        raise SystemExit("bench: --frames needs FIRST-LAST for a timed job")
    if args.kind == "shots" and base:
        try:
            import PIL  # noqa: F401
        except ImportError:
            raise SystemExit("bench: comparing images needs Pillow. Run this in scripts/shell.sh") from None
    pairs = args.pairs if args.kind == "time" else 1
    if args.kind == "time":
        check_timing(args)

    usual = REPO / "build/recomp"
    folders = (args.host.resolve().parents[1], Path(config()["recomp"] or usual))
    recomp = args.recomp or next((p for p in folders if (p / "bundles" / title["bundle"]).exists()), usual)
    code = recompiled_code(recomp, title["bundle"])
    base_recomp = args.base_recomp or args.recomp or recomp
    if base and base_recomp is recomp and not args.recomp and (base.resolve().parents[1] / "bundles").exists():
        base_recomp = base.resolve().parents[1]  # Without this title it is an error, not a reason to use other code.
    return with_key(
        common_spec(args, base)
        | dict(
            title=title,
            pairs=pairs,
            cold=args.cold,
            at=[int(args.at[0]), args.at[1]] if args.at else None,
            nand=nand_snapshot(),
            base_code=recompiled_code(base_recomp, title["bundle"]) if base else {},
        )
        | code
    )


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
            job = Job.create(
                f"{args.kind} {Path(args.title).stem}", args.kind != "shots", args.limit * 60, key=spec["key"]
            )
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
        ("replay", "time a recorded window of GPU work and check its images, and compare both with --base"),
        ("shots", "capture frames of a title, and compare them with --base"),
        ("time", "measure frames of a title, and compare them with --base"),
    ):
        p = kinds.add_parser(kind, help=text)
        p.add_argument("title", metavar="CAPTURE" if kind == "replay" else "TITLE")
        p.add_argument("--host", type=Path, default=REPO / "build/recomp/host/cafe", help="the build to test")
        p.add_argument("--base", type=Path, help="the build to compare it with")
        for option, text in (
            ("--env", "a setting for both sides"),
            ("--host-env", "a setting for --host only"),
            ("--base-env", "a setting for --base only. Without --base, the same build is compared with itself"),
        ):
            p.add_argument(option, action="append", default=[], metavar="NAME=VALUE", help=text)
        p.add_argument("--wrap", help="command to run the host under, such as 'perf record -o perf.data'")
        p.add_argument("--fresh", action="store_true", help="do not use stored results")
        p.add_argument("--reason", help="why --fresh or more than 10 pairs are needed")
        p.add_argument("--limit", type=float, default=60, help="minutes the job may run")
        p.add_argument("--wait", action="store_true", help="wait for the result")
        hidden = argparse.SUPPRESS if kind == "shots" else None
        p.add_argument("--pairs", type=int, default=5, help=hidden or "runs per build")
        p.add_argument(
            "--detect",
            type=float,
            default=5,
            metavar="PERCENT",
            help=hidden or "the change in CPU or GPU cost that the job must be able to show",
        )
        if kind == "replay":
            p.add_argument("--timeout", type=float, default=300, help="seconds that one run may take")
            continue
        p.add_argument("--recomp", type=Path, help="folder with bundles, iosu and root, for both sides")
        p.add_argument("--base-recomp", type=Path, help="such a folder for --base only")
        p.add_argument("--frames", help="FIRST-LAST to time, or a list such as 250,400 to capture")
        p.add_argument("--cold", action="store_true", help="start without shader caches")
        p.add_argument("--at", nargs=2, metavar=("FRAME", "COMMAND"), help="run a tool at a frame. {pid} is the host")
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
