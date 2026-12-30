"""Exercise the test bench monitor on made-up state folders."""

import contextlib
import fcntl
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import unittest.mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import bench  # noqa: E402
import bench_monitor  # noqa: E402


class MonitorTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.state = Path(folder.name) / "state"
        for name in ("jobs", "active"):
            (self.state / name).mkdir(parents=True)
        patch = unittest.mock.patch.object(bench, "STATE", self.state)
        patch.start()
        self.addCleanup(patch.stop)

    def add(self, name, status="queued", alive=True, spec=None, **state):
        folder = self.state / "jobs" / name
        folder.mkdir()
        now = time.time()
        times = {} if status == "queued" else dict(started=now - 60)
        if status not in bench_monitor.LIVE:
            times |= dict(ended=now, exit=0)
        else:
            (self.state / "active" / name).touch()
        bench.write(
            folder / "state.json",
            dict(
                id=name,
                label="make",
                owner="/work/tree",
                timed=False,
                status=status,
                reason="submitted",
                submitted=now - 100,
                limit_s=600,
                attended=True,
                turn=0,
                used_s=0,
            )
            | times
            | state,
        )
        if spec is not None:
            bench.write(folder / "spec.json", dict(kind="time", pairs=3, base="b", env={}) | spec)
        file = (folder / "alive").open("a")
        self.addCleanup(file.close)
        if alive:
            fcntl.flock(file, fcntl.LOCK_EX)
        return folder

    def read(self):
        return bench_monitor.Reader().read()

    def serve(self):
        server = bench_monitor.Server(0)
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        self.addCleanup(thread.join)
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        return server

    def get(self, server, path, host=None):
        connection = http.client.HTTPConnection("127.0.0.1", server.server_port, timeout=10)
        self.addCleanup(connection.close)
        connection.request("GET", path, headers={"Host": host} if host else {})
        reply = connection.getresponse()
        return reply.status, reply.read().decode(), reply

    def test_order_is_that_of_status(self):
        self.add("4", turn=2)
        self.add("3", turn=2, timed=True)
        self.add("5", turn=1)
        self.add("9", "running", turn=7)
        now = time.time()
        for name, ago in (("1", 30), ("2", 10), ("6", 20)):
            self.add(name, "done", ended=now - ago)
        text = io.StringIO()
        with contextlib.redirect_stdout(text):
            bench.status()
        listed = [line.split()[2] for line in text.getvalue().splitlines() if line.startswith(("queued", "running"))]
        seen = self.read()
        self.assertEqual([j["id"] for j in seen["live"]], listed)
        self.assertEqual(listed, ["9", "5", "3", "4"])
        self.assertEqual([j["id"] for j in seen["done"]], ["2", "6", "1"])

    def test_reading_changes_nothing_and_needs_no_lock(self):
        self.add("1", "running")
        self.add("2", alive=False)
        (self.state / "queue.lock").touch()

        def snapshot():
            return {
                str(p): (p.stat().st_mtime_ns, p.is_file() and hashlib.sha256(p.read_bytes()).digest())
                for p in self.state.rglob("*")
            }

        before = snapshot()
        with (self.state / "queue.lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            status, body, _ = self.get(self.serve(), "/state")
        self.assertEqual(status, 200)
        self.assertEqual(snapshot(), before)
        self.assertEqual({j["id"]: j["dead"] for j in json.loads(body)["live"]}, {"1": False, "2": True})

    def test_other_versions_and_damage(self):
        self.add("new", future=[1], command=["make"])
        old = self.add("old", "done")
        state = json.loads((old / "state.json").read_text())
        for key in ("limit_s", "attended", "used_s", "exit"):
            del state[key]
        bench.write(old / "state.json", state)
        (self.add("cut") / "state.json").write_text('{"id": ')
        bench.write(self.add("list") / "state.json", [])
        self.add("text", submitted="soon")
        self.add("spec", spec=dict(pairs=None))
        (self.state / "jobs/empty").mkdir()
        (self.state / "config.json").write_text("{")
        seen = self.read()
        self.assertEqual([j["id"] for j in seen["live"]], ["new"])
        self.assertEqual([j["id"] for j in seen["done"]], ["old"])
        self.assertEqual(seen["unreadable"], ["config.json", "cut", "list", "spec", "text"])

    def test_one_damaged_job_hides_no_other(self):
        self.add("good")
        for name, state, spec in (
            ("nan", dict(submitted="NaN"), None),
            ("big", dict(limit_s="1e309"), None),
            ("exit", dict(exit=float("inf")), None),
            ("turn", dict(turn=float("inf")), None),
            ("late", dict(requeued=float("nan")), None),
            ("pairs", {}, dict(pairs=float("inf"))),
            ("env", {}, dict(env=3)),
        ):
            self.add(name, spec=spec, **state)
        self.add("far", "done", started=-1e308, ended=1e308)
        self.add("odd", label="", spec=dict(kind=[]))
        self.add("odd2", "done", label="", spec=dict(kind=[]))
        (self.state / "config.json").write_text('{"shared": Infinity}')

        def refuse(text):
            raise ValueError(text)

        status, body, _ = self.get(self.serve(), "/state")
        self.assertEqual(status, 200)
        seen = json.loads(body, parse_constant=refuse)
        self.assertEqual([j["id"] for j in seen["live"]], ["good", "odd"])
        self.assertEqual(
            seen["unreadable"], ["big", "config.json", "env", "exit", "far", "late", "nan", "pairs", "turn"]
        )
        self.assertEqual(seen["places"], bench.DEFAULTS["shared"])
        for places in (4294967296, 2.5, 0, True, "3"):
            (self.state / "config.json").write_text(json.dumps(dict(shared=places)))
            seen = self.read()
            self.assertEqual(seen["places"], bench.DEFAULTS["shared"])
            self.assertIn("config.json", seen["unreadable"])

    def test_a_repaired_job_comes_back(self):
        reader = bench_monitor.Reader()
        path = self.add("1") / "state.json"
        state = json.loads(path.read_text())
        for status in (["queued"], "unknown"):
            bench.write(path, state | dict(status=status))
            self.assertEqual(reader.read()["live"], [])
        bench.write(path, state)
        seen = reader.read()
        self.assertEqual(([j["id"] for j in seen["live"]], seen["done"]), (["1"], []))

    def test_missing_files_are_named(self):
        self.add("1", "done")
        for name, file in (("2", "state.json"), ("3", "alive")):
            (self.add(name) / file).unlink()
        (self.state / "active/4").touch()
        self.assertEqual(self.read()["unreadable"], ["2", "3", "4"])
        for marker in (self.state / "active").iterdir():
            marker.unlink()
        (self.state / "active").rmdir()
        self.assertEqual([j["id"] for j in self.read()["done"]], ["1"])

    def test_paused_time_does_not_count_as_running(self):
        now = time.time()
        self.add("1", "cancelled", started=now - 800, requeued=now - 600, used_s=200, ended=now)
        self.add("2", "done", started=now - 100, requeued=now - 600, used_s=200, ended=now)
        ran = {j["id"]: round(j["ran"]) for j in self.read()["done"]}
        self.assertEqual(ran, {"1": 200, "2": 300})

    def test_missing_folder_is_an_idle_bench(self):
        with unittest.mock.patch.object(bench, "STATE", self.state / "none"):
            seen = self.read()
        self.assertEqual((seen["live"], seen["done"], seen["unreadable"]), ([], [], []))

    def test_finished_jobs_follow_the_folder(self):
        reader = bench_monitor.Reader()
        folder = self.add("1", "running")
        self.assertEqual(len(reader.read()["live"]), 1)
        state = json.loads((folder / "state.json").read_text())
        bench.finish(state, "done", 0, "exit status 0")
        self.assertEqual([j["id"] for j in reader.read()["done"]], ["1"])
        for file in folder.iterdir():
            file.unlink()
        folder.rmdir()
        self.assertEqual(reader.read()["done"], [])

    def test_setting_values_stay_on_the_server(self):
        secret = "hunter2"
        self.add(
            "1",
            command=[
                "env",
                f"A={secret} {secret}",
                f"--token={secret}",
                "sh",
                "-c",
                f"B=\"x {secret}\" C='{secret}' D=a\\ {secret} make",
            ],
        )
        self.add(
            "2", command=["sh", "-c", f'E="a\\"b {secret}" F=$(echo a {secret}) G="open {secret}'], label=f"H={secret}"
        )
        folder = self.add("3", "done", spec=dict(env={"I": f"{secret} {secret}"}), label="time menu")
        (folder / "result.txt").write_text(f"| FPS | 60.0 |  |\nsettings: I={secret} {secret}\n")
        self.add("4", label="debug", command=["cafe"])
        (self.state / "debug.log").write_text(
            json.dumps(
                dict(
                    at=time.strftime("%F %T", time.localtime(time.time() - 100)),
                    owner="/work/tree",
                    reason=f"try J={secret}",
                    command=["cafe"],
                )
            )
            + "\n"
        )
        folder = self.add("5", "done", spec=dict(env={"K": f"a\n{secret}"}), label="time menu")
        (folder / "result.txt").write_text(
            f"| FPS | 60.0 |  |\nalso running: L={secret}\ntv.png: same diff_px=0/9\nsettings: K=a\n{secret}\n"
        )
        self.add("6", command=["env", f"A=/a/{secret}"])
        self.add("7", command=["gdb", "-ex", f"set env A=a {secret}"])
        self.add("8", command=["git", "-c", f"user.name=a {secret}", "log"])
        for n, text in enumerate(
            (
                f'env "A=a {secret}" make',
                f"env 'A=a {secret}' make",
                f"A=$(a $(b) {secret}) make",
                f'A="$(a "b {secret}")" make',
                f"A=$'a\\'b {secret}' make",
                f"A=${{B:-a {secret}}} make",
                f"A=`a {secret}` make",
                f"A=(a {secret}) make",
                f"A+={secret} make",
                f"A[B[0]]={secret} make",
                f"A=={secret} make",
                f'A="a\nb {secret}" make',
                f"# don't log this\nA='a {secret}' make",
                f"don't show A=it's B='a {secret}' please",
                f"echo ${{B:-A=a {secret}}}",
                f"cat <<E\nA=a {secret}\nE",
                f"A='a'\"b {secret}\" make",
                f"A=a\u00a0{secret} make",
                f'A="${{B:-"a {secret}"}}" make',
            )
        ):
            self.add(f"script{n}", command=["sh", "-c", text])
            self.add(f"text{n}", label=text, reason=text)
        _, body, _ = self.get(self.serve(), "/state")
        self.assertNotIn(secret, body)
        jobs = {j["id"]: j for j in json.loads(body)["live"] + json.loads(body)["done"]}
        self.assertEqual(jobs["3"]["settings"], ["I"])
        self.assertEqual(jobs["4"]["name"], "try J=…")
        self.assertEqual(jobs["5"]["result"], ["| FPS | 60.0 |  |", "also running: L=…", "tv.png: same diff_px=0/9"])

    def test_only_local_requests_for_known_paths(self):
        server = self.serve()
        self.assertEqual(server.server_address[0], "127.0.0.1")
        port = server.server_port
        for host in (f"127.0.0.1:{port}", f"localhost:{port}"):
            self.assertEqual(self.get(server, "/state", host)[0], 200)
        for host in (f"evil.example:{port}", "127.0.0.1", ""):
            self.assertEqual(self.get(server, "/state", host or "x")[0], 403)
        for path in ("/config.json", "/../config.json", "/jobs", "/state/"):
            self.assertEqual(self.get(server, path)[0], 404)
        status, page, reply = self.get(server, "/")
        self.assertEqual(status, 200)
        self.assertNotIn("script-src 'unsafe-inline'", reply.headers["Content-Security-Policy"])
        self.assertNotRegex(page, r"innerHTML\s*=[^=]|insertAdjacentHTML|document\.write")

    def test_names(self):
        for argv, name in (
            (["nice", "-n", "19", "scripts/shell.sh", "bash", "/a/full.sh"], "full.sh"),
            (["timeout", "500", "make", "-j3", "test"], "make -j3 test"),
            (["env", "A=1", "python3", "/a/pack.py", "x"], "pack.py x"),
            (["sh", "-c", "A=1 make core >/dev/null 2>&1"], "make core"),
            (["bash", "-c", "A=$(pwd) B=\"$HOME/x y\" C='a b' D=${E:-f} make test; r=$?"], "make test;"),
            (["bash"], "bash"),
        ):
            self.assertEqual(bench_monitor.command_name(argv), name)
        start = time.monotonic()
        bench_monitor.command_name(["sh", "-c", "a" * 100000])
        self.assertLess(time.monotonic() - start, 2)

    def test_durations_need_three_jobs_alike(self):
        def finished(name, seconds, **state):
            now = time.time()
            self.add(name, "done", spec={}, **dict(label="time menu", started=now - seconds, ended=now, exit=0) | state)

        self.add("1", label="time menu", spec={})
        self.add("2", label="time menu", spec=dict(pairs=1))
        finished("3", 100)
        finished("4", 200, used_s=50)
        finished("5", 9, exit=bench.INCONCLUSIVE)
        self.assertNotIn("usual", self.read()["live"][0])
        finished("other", 9, label="time other menu")
        self.assertNotIn("usual", self.read()["live"][0])
        finished("6", 150)
        one, two = self.read()["live"]
        self.assertEqual([round(x) for x in one["usual"]], [100, 250, 3])
        self.assertNotIn("usual", two)

    def test_expiry_follows_the_last_wait(self):
        folder = self.add("1", attended=False)
        (folder / "waited").touch()
        self.add("2")
        one, two = self.read()["live"]
        self.assertAlmostEqual(one["expires"], time.time() + 3600, delta=5)
        self.assertNotIn("expires", two)

    def test_worktree_has_the_name_of_its_branch(self):
        tree = self.state.parent / "tree"
        (tree / ".real").mkdir(parents=True)
        (tree / ".real/HEAD").write_text("ref: refs/heads/feat/x\n")
        (tree / ".git").write_text("gitdir: .real\n")
        self.assertEqual(bench_monitor.tree_name(str(tree)), "feat/x")
        (tree / ".real/HEAD").write_text("0123abcd\n")
        self.assertEqual(bench_monitor.tree_name(str(tree)), "tree")

    def test_bench_stores_and_shows_the_command(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith("CAFE_BENCH")} | dict(
            RECOMP_BENCH_DIR=str(self.state)
        )
        script = Path(bench.__file__)
        subprocess.run(
            [sys.executable, script, "run", "--", "sh", "-c", "echo hello"],
            env=env,
            check=True,
            stdout=subprocess.DEVNULL,
        )
        self.assertEqual(self.read()["done"][0]["command"], "sh -c echo hello")

    def test_live_command_of_an_older_bench(self):
        env = {k: v for k, v in os.environ.items() if not k.startswith("CAFE_BENCH")} | dict(
            RECOMP_BENCH_DIR=str(self.state)
        )
        with subprocess.Popen([sys.executable, bench.__file__, "run", "--", "sleep", "60"], env=env) as proc:
            try:
                end = time.monotonic() + 30
                while not (seen := self.read()["live"]) or seen[0]["status"] != "running":
                    self.assertLess(time.monotonic(), end)
                    time.sleep(0.05)
                path = self.state / "jobs" / seen[0]["id"] / "state.json"
                state = json.loads(path.read_text())
                del state["command"]
                bench.write(path, state)
                self.assertEqual(self.read()["live"][0]["command"], "sleep 60")
            finally:
                proc.terminate()


if __name__ == "__main__":
    unittest.main()
