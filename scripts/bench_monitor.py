#!/usr/bin/env python3
"""Show what the test bench is doing on a local page. It only reads, and never takes the queue lock."""

import argparse
import base64
import functools
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re
import threading
import time
import urllib.request
import webbrowser

import bench

PAGE = Path(__file__).with_name("bench_monitor.html")
FINISHED = 100  # How many finished jobs the page gets.
LIVE = ("queued", "running")
SHELLS = ("bash", "sh")
# The value of a setting, if its end is certain, and the rest of the text otherwise.
VALUE = r"""(?:(?:"(?:[^"\\`$]|\$(?![({]))*"|'[^']*'|(?:\$\([^()'"`\\]*\)|\$\{[^{}'"`\\]*\}|\$(?![({'"])|[^ \t\n"'`\\($])*)(?=[ \t\n]|\Z)|.*)"""
SETTING = re.compile(rf"(?<=[^\s=])={VALUE}", re.S)
UNREADABLE = (OSError, ValueError, LookupError, TypeError, AttributeError, ArithmeticError, RecursionError)


def number(value):
    if not abs(value := float(value)) < 1e15:
        raise ValueError("not a real time or count")  # Browsers refuse NaN and infinity in JSON.
    return value


def tidy(text):
    return str(text).replace(str(Path.home()), "~")


def hide(text):
    return re.sub(r"(?<=[^\s=])=.*", "=…", text, flags=re.S)


def mask(text):
    """Hide the values of settings, which can be private."""
    text, shown, at = str(text), [], 0
    for setting in SETTING.finditer(text):
        before = text[at : setting.start()]
        at = setting.end()
        shown += before, "=…"
        # The setting can be inside of these, or an apostrophe looks like a quote. Then no later end is certain.
        if re.search(r"""["']|\$[({]|\(\(|<<""", before):
            return tidy("".join(shown))
    return tidy("".join(shown) + text[at:])


def mask_command(argv):
    # Only the text after `sh -c` is a script. Elsewhere a value can have spaces and goes on to the end of its argument.
    return [
        mask(a) if Path(shell).name in SHELLS and re.fullmatch(r"-\w*c", flag) else tidy(hide(a))
        for shell, flag, a in zip(["", "", *argv], ["", *argv], argv)
    ]


def without_settings(text):
    return " ".join(re.sub(r"\S+=…|\d?>+\s*\S+", "", text[:5000]).split())[:200]


def command_name(argv):
    """A short name for a command, without the programs that only start another one."""
    argv = mask_command(argv)
    while len(argv) > 1:
        program = Path(argv[0]).name
        if program in SHELLS and re.fullmatch(r"-\w*c", argv[1]) and len(argv) > 2:
            return without_settings(argv[2])
        if program not in ("nice", "env", "timeout", "shell.sh", "python3", *SHELLS) and not re.match(r"\w+=", argv[0]):
            break
        argv.pop(0)
        while len(argv) > 1 and re.fullmatch(r"-.*|[\d.]+[smh]?", argv[0]) and argv[0] not in ("-c", "-m"):
            argv.pop(0)
    if argv and " " not in argv[0]:
        argv[0] = Path(argv[0]).name
    return without_settings(" ".join(argv))


def lock_holders():
    """The process that took each file lock, by inode."""
    found = {}
    for line in Path("/proc/locks").read_text().splitlines():
        fields = line.split()
        if fields[1] != "->":
            found[int(fields[5].rsplit(":", 1)[1])] = int(fields[4])
    return found


def running_command(pid):
    """The command of a live `run` or `debug` whose version of the bench does not store it."""
    try:
        argv = Path(f"/proc/{pid}/cmdline").read_bytes().decode(errors="replace").split("\0")[:-1]
    except OSError:
        return None
    if "bench.py" in (Path(a).name for a in argv[:3]) and "--" in argv:
        return argv[argv.index("--") + 1 :]
    return None


def tree_name(owner):
    """The branch of a worktree, or its folder without one."""
    try:
        git = Path(owner) / ".git"
        if git.is_file():
            git = Path(owner) / git.read_text().strip().removeprefix("gitdir: ")
        head = (git / "HEAD").read_text().strip()
        if head.startswith("ref: refs/heads/"):
            return head.removeprefix("ref: refs/heads/")
    except (OSError, ValueError):
        pass
    return Path(owner).name


class Reader:
    def __init__(self):
        self.finished = {}  # These no longer change.
        self.lock = threading.Lock()

    @staticmethod
    def debug_log():
        rows = []
        try:
            for line in (bench.STATE / "debug.log").read_text(errors="replace").splitlines():
                try:
                    row = json.loads(line)
                    rows.append(
                        (
                            time.mktime(time.strptime(row["at"], "%Y-%m-%d %H:%M:%S")),
                            row["owner"],
                            row["command"],
                            row["reason"],
                        )
                    )
                except UNREADABLE:
                    continue
        except OSError:
            pass
        return rows

    def job(self, folder, holders, debug, config):
        state = json.loads((folder / "state.json").read_text())
        if not isinstance(state["status"], str):
            raise TypeError("no status")
        live = state["status"] in LIVE
        spec_file = folder / "spec.json"
        spec = json.loads(spec_file.read_text()) if spec_file.exists() else None
        kind = str(spec["kind"]) if spec else "debug" if state["label"] == "debug" else "run"
        job = dict(
            id=folder.name,
            kind=kind,
            name=mask(state["label"]),
            owner=str(state["owner"]),
            status=str(state["status"]),
            timed=bool(state["timed"]),
            reason=mask(state["reason"]),
            submitted=number(state["submitted"]),
            used=number(state.get("used_s", 0)),
        )
        for key, name in (("started", "started"), ("ended", "ended"), ("limit", "limit_s"), ("exit", "exit")):
            job[key] = None if state.get(name) is None else number(state[name])
        since = number(state.get("requeued", job["submitted"]))
        command = state.get("command")
        if live:
            job["turn"] = int(state["turn"])
            job["since"] = since
            holder = holders.get((folder / "alive").stat().st_ino)
            job["dead"] = holder is None
            if not spec and holder and not command:
                command = running_command(holder)
            if job["status"] == "queued" and not state.get("attended"):
                waited = folder / "waited"
                seen = max(job["submitted"], waited.stat().st_mtime if waited.exists() else 0)
                job["expires"] = seen + config["unattended_s"]
        elif job["started"] and job["ended"]:
            # A job that ended while it was paused did not run since its last turn.
            job["ran"] = job["used"] + (
                job["ended"] - job["started"] if "requeued" not in state or since <= job["started"] else 0
            )
        if spec:
            title = str(state["label"]).partition(" ")[2] or state["label"]
            job["name"] = f"{dict(time='Time', replay='Replay').get(kind, 'Capture')} {mask(title)}"
            job.update(pairs=int(spec["pairs"]), compare=bool(spec["base"]), settings=sorted(map(str, spec["env"])))
        elif command:
            job.update(command=" ".join(mask_command(command)), name=command_name(command) or job["name"])
        if kind == "debug":
            # The log line comes just before the job. The clock of the log counts whole seconds.
            reasons = [
                why
                for at, owner, argv, why in debug()
                if owner == state["owner"] and -30 < at - job["submitted"] < 1 and command in (None, argv)
            ]
            if reasons:
                job["name"] = mask(reasons[-1])
        result = folder / "result.txt"
        if not live and result.exists():
            # The settings come last and have values, which can span lines. Their names are in the job already.
            lines = re.split(r"^settings: ", result.read_text(errors="replace"), maxsplit=1, flags=re.M)[0].splitlines()
            # Lines about images have measurements as NAME=VALUE.
            job["result"] = [tidy(line) if re.match(r"\S+\.png: ", line) else mask(line) for line in lines]
        return job

    def read(self):
        with self.lock:
            return self._read()

    def _read(self):
        unreadable = []
        try:
            config = bench.config()
            config["unattended_s"] = number(config["unattended_s"])
            if type(config["shared"]) is not int or config["shared"] not in range(1, 65):
                raise ValueError("no usable number of places")
        except UNREADABLE:
            config = bench.DEFAULTS
            unreadable.append("config.json")
        # In this order, a job that has a marker also has its files.
        active, folders = (
            {p.name: p for p in path.iterdir()} if (path := bench.STATE / name).is_dir() else {}
            for name in ("active", "jobs")
        )
        unreadable += active.keys() - folders.keys()
        self.finished = {name: job for name, job in self.finished.items() if name in folders}
        holders, debug, live = lock_holders(), functools.cache(self.debug_log), []
        for name, folder in folders.items():
            if name in self.finished:
                if name not in active:
                    continue
                del self.finished[name]  # It ended just now, or its status was damaged.
            try:
                job = self.job(folder, holders, debug, config)
            except FileNotFoundError:
                if name in active:
                    unreadable.append(name)
                continue  # Otherwise just created, or pruned.
            except UNREADABLE:
                unreadable.append(name)
                continue
            if job["status"] not in LIVE:
                self.finished[name] = job
            elif name in active:
                live.append(job)
        live.sort(key=lambda j: (j["status"] != "running", j["turn"], j["id"]))
        done = sorted(self.finished.values(), key=lambda j: j["ended"] or j["submitted"], reverse=True)
        self.add_durations(live, done)
        for job in done[FINISHED:]:
            job.pop("result", None)  # Only its duration still counts.
        jobs = live + done[:FINISHED]
        return dict(
            places=config["shared"],
            live=live,
            done=done[:FINISHED],
            unreadable=sorted(unreadable),
            trees={owner: dict(name=tree_name(owner), path=tidy(owner)) for owner in {j["owner"] for j in jobs}},
        )

    @staticmethod
    def add_durations(live, done):
        """How long finished jobs like a live one took, if there are enough to say."""

        def alike(job):
            return job["name"], job["kind"], job.get("pairs"), job.get("compare")

        took = {}
        for job in done:
            if job.get("pairs") and job["status"] == "done" and job["exit"] != bench.INCONCLUSIVE and "ran" in job:
                took.setdefault(alike(job), []).append(job["ran"])
        for job in live:
            if len(times := took.get(alike(job), [])) >= 3:
                job["usual"] = [min(times), max(times), len(times)]


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        port = self.server.server_port
        # Another name means that a foreign page points its own domain here to read this one.
        if self.headers.get("Host") not in (f"127.0.0.1:{port}", f"localhost:{port}"):
            return self.reply(403, "text/plain", b"Open this page by its local address.\n")
        if self.path == "/":
            return self.reply(200, "text/html", self.server.page)
        if self.path == "/state":
            return self.reply(200, "application/json", json.dumps(self.server.reader.read(), allow_nan=False).encode())
        if self.path == "/monitor":
            return self.reply(200, "text/plain", str(bench.STATE.resolve()).encode())
        self.reply(404, "text/plain", b"Not found.\n")

    def reply(self, status, kind, body):
        self.send_response(status)
        for name, value in (
            ("Content-Type", f"{kind}; charset=utf-8"),
            ("Content-Length", str(len(body))),
            ("Cache-Control", "no-store"),
            ("X-Content-Type-Options", "nosniff"),
            ("Content-Security-Policy", self.server.policy),
        ):
            self.send_header(name, value)
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


class Server(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, port):
        self.page = PAGE.read_bytes()
        script = re.search(rb"<script>(.*?)</script>", self.page, re.S)[1]
        allowed = base64.b64encode(hashlib.sha256(script).digest()).decode()
        self.policy = f"default-src 'none'; script-src 'sha256-{allowed}'; style-src 'unsafe-inline'; connect-src 'self'; img-src data:"
        self.reader = Reader()
        super().__init__(("127.0.0.1", port), Handler)


def same_monitor(address):
    """Whether a monitor for the same bench already answers there."""
    try:
        with urllib.request.urlopen(f"{address}/monitor", timeout=3) as reply:
            return reply.read().decode() == str(bench.STATE.resolve())
    except (OSError, ValueError):
        return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=7413)
    parser.add_argument("--no-open", action="store_true", help="only print the address")
    args = parser.parse_args()
    address = f"http://127.0.0.1:{args.port}"
    try:
        server = Server(args.port)
        address = f"http://127.0.0.1:{server.server_port}"
        print(f"{address} (Ctrl+C stops it)", flush=True)
    except OSError as error:
        if not same_monitor(address):
            raise SystemExit(f"bench_monitor: port {args.port}: {error.strerror}. Choose another with --port") from None
        server = None
        print(f"{address} is already running", flush=True)
    if not args.no_open:
        webbrowser.open(address)
    if server:
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
