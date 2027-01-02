"""Check which commands the agent hook takes for a title launch outside the test bench."""

import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import own_git  # noqa: F401

REPO = Path(__file__).resolve().parents[1]
HOOK = REPO / ".agents/hooks/guard-tool.py"
spec = importlib.util.spec_from_file_location("guard_tool", HOOK)
guard = importlib.util.module_from_spec(spec)
spec.loader.exec_module(guard)

RUNNER = """import os, subprocess
env = dict(os.environ, RECOMP_NAND="nand", RECOMP_GX2_SHOT="600")
subprocess.run(["build/recomp/host/cafe", "x.so"], env=env)
"""
BLOCKED = (
    """
build/recomp/host/cafe --boot
timeout 90 ./cafe.exe --boot
target/release/rpxrecomp run
target/release/rpxrecomp run game.so
./Cafe-x86_64.AppImage --cli run game.so
python3 -c 'import subprocess; subprocess.run(["build/host/cafe", "--boot"])'
python3 -c 'import subprocess; subprocess.run(["target/release/rpxrecomp", "run", "game.so"])'
build/recomp/host/cafe x.so
cd build && RECOMP_NAND=/n timeout -k 5 90 recomp/host/cafe bundles/menu/men.so >log 2>&1
env SDL_VIDEO_DRIVER=offscreen RECOMP_COLDBOOT_TITLE=0005 build/host/cafe
H=$PWD/build/host/cafe; for i in 1 2; do $H x.so; done
perf record -g -o p.data host/cafe x.so
gdb -batch --args host/cafe x.so
scripts/shell.sh build/recomp/host/cafe x.so
timeout 300 gdb -q -batch -ex run --args host/cafe x.so
timeout 60 gamescope -W 1280 -- host/cafe x.so
RECOMP_NAND=n "$cafe" "$so"
bash -c 'RECOMP_NAND=n host/cafe x.so'
python3 run.py old 3
timeout 90 python3 run.py old 3
bash series.sh
./series.sh
timeout 10 cafe x.so
SDL_VIDEO_DRIVER=offscreen ./cafe
export RECOMP_COLDBOOT_TITLE=123; ./cafe
make run ARGS=--boot
make run ARGS=foo.so
bash -c "scripts/bench.py status; ./cafe x.so"
""".strip().splitlines()
    + [
        "git status\ntaskset -c 0-3 ./cafe x.so",
        "echo a # it's fine\n./cafe x.so",
        f"python3 - <<'E'\n{RUNNER}E\n",
        'python3 -c \'import subprocess; subprocess.run(["./cafe", "x.so"])\'',
        'python3 -c \'import subprocess; subprocess.Popen(["timeout", "9", str(d / "host/cafe"), so])\'',
    ]
)
ALLOWED = (
    """
target/release/rpxrecomp title build 0005000012345678
target/release/rpxrecomp run --version
./cafe --help
./Cafe-x86_64.AppImage --cli console status
nm -D host/cafe
python3 -c 'import subprocess; subprocess.run(["target/release/rpxrecomp", "run", "--help"])'
python3 -c 'import subprocess; subprocess.run(["target/release/rpxrecomp", "title", "list"])'
build/recomp/host/cafe
CAFE_UI_KEYS=Return@600 timeout 25 build/recomp/host/cafe >log 2>&1
build/recomp/host/cafe --version
ls -la build/recomp/host/cafe x.so
grep -rn cafe runtime
sha256sum host/cafe other/cafe
nm -C build/recomp/host/cafe | grep main
cp a/host/cafe b/host/cafe
gdb build/recomp/host/cafe core.123
perf report -i p.data --comm cafe --stdio
perf annotate -d host/cafe main
pgrep -x cafe
make host && make test
make run
make run ARGS=--help
export SDL_VIDEO_DRIVER=offscreen; unset SDL_VIDEO_DRIVER; ./cafe
SDL_VIDEO_DRIVER=offscreen ./cafe --version
export SDL_VIDEO_DRIVER=offscreen; ls
scripts/check.sh
python3 scripts/bench.py submit time menu --host a/host/cafe --base b/host/cafe --env RECOMP_VOL=0 --wait
scripts/bench.py debug --reason look -- build/recomp/host/cafe x.so
python3 scripts/spike.py x.so --host build/recomp/host/cafe
python3 tests/spike_test.py
python3 analyse.py runs/1
bash uses-bench.sh
bash -n series.sh
flock lock cp -p host/cafe other
timeout 9 ls host/cafe x.so
timeout 9 perf report -i host/cafe x
git commit -m 'Start host/cafe x.so with RECOMP_NAND=n'
echo "run host/cafe x.so"
ssh machine 'cd test && RECOMP_NAND=n host/cafe x.so'
cat docs/runtime.md | sed -n '/RECOMP_NAND/p'
""".strip().splitlines()
    + [
        'python3 -c \'import subprocess; subprocess.run(["./cafe", "--help"], env=dict(RECOMP_NAND="n"))\'',
        'python3 -c \'import subprocess; subprocess.run(["sha256sum", "host/cafe", "x.so"])\'',
        'python3 -c \'import subprocess; subprocess.run(["scripts/bench.py", "submit", "--host", "a/cafe", "--env", "RECOMP_NAND=n"])\'',
        f"cat > run2.py <<'E'\n{RUNNER}E\n",
        f"python3 - <<'E'\nimport subprocess\nopen('run2.py', 'w').write({RUNNER!r})\nsubprocess.run(['ls'])\nE\n",
        "python3 - <<'E'\nopen('m').write('''\n  E\nhost/cafe x.so\n''')\nE\n",
        f"python3 - <<'E'\n{RUNNER.replace(', "x.so"', '').replace('os.environ', 'os.environ, CAFE_UI_KEYS=1')}E\n",
    ]
)


class GuardToolTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.dir = Path(folder.name)
        (self.dir / "run.py").write_text(RUNNER)
        (self.dir / "analyse.py").write_text("print('cafe', 'RECOMP_NAND')\n")
        (self.dir / "series.sh").write_text("#!/bin/bash\nfor i in 1 2; do\n  python3 run.py $i\ndone\n")
        (self.dir / "uses-bench.sh").write_text(
            "scripts/bench.py submit shots menu --host host/cafe --env RECOMP_ROOT=x\n"
        )
        for name in ("scripts", "tests"):
            (self.dir / name).symlink_to(REPO / name)

    def test_blocked(self):
        for line in BLOCKED:
            with self.subTest(line):
                self.assertIsNotNone(guard.title_launch(line, str(self.dir)))

    def test_allowed(self):
        for line in ALLOWED:
            with self.subTest(line):
                self.assertIsNone(guard.title_launch(line, str(self.dir)))

    def test_bench_in_another_clone(self):
        clone = self.dir / "clone"
        bench = clone / "scripts/bench.py"
        bench.parent.mkdir(parents=True)
        subprocess.run(["git", "init", "-q", clone], check=True)
        bench.write_bytes((REPO / "scripts/bench.py").read_bytes())
        subprocess.run(["git", "-C", clone, "add", "scripts/bench.py"], check=True)
        command = "scripts/bench.py run -- make -C tests check-modcatalog"
        self.assertIsNone(guard.title_launch(command, str(clone)))
        # An exported older revision brings its own bench.
        blobs = subprocess.run(
            ["git", "-C", REPO, "log", "--format=", "--raw", "--no-abbrev", "--", "scripts/bench.py"],
            capture_output=True,
            text=True,
            check=True,
        ).stdout.splitlines()
        if len(blobs) > 1:  # CI has only the newest commit.
            old = subprocess.run(
                ["git", "-C", REPO, "cat-file", "blob", blobs[1].split()[3]], capture_output=True, check=True
            )
            self.assertNotEqual(old.stdout, bench.read_bytes())
            bench.write_bytes(old.stdout)
            self.assertIsNone(guard.title_launch(command, str(clone)))
        bench.write_text(RUNNER)
        self.assertEqual(guard.title_launch(command, str(clone)), "scripts/bench.py")

    def test_message(self):
        for payload in (
            dict(tool_name="Bash", tool_input=dict(command="host/cafe x.so")),
            dict(toolCall=dict(name="run_command", args=dict(CommandLine="host/cafe x.so"))),
        ):
            done = subprocess.run(
                [sys.executable, HOOK], input=json.dumps(payload | dict(cwd=str(REPO))), text=True, capture_output=True
            )
            self.assertEqual(done.returncode, 0 if "toolCall" in payload else 2)
            self.assertIn("scripts/bench.py submit", done.stdout + done.stderr)

    def decide(self, name, args, cwd):
        payload = dict(cwd=str(cwd), toolCall=dict(name=name, args=args))
        done = subprocess.run(
            [sys.executable, HOOK], input=json.dumps(payload), text=True, capture_output=True, check=True
        )
        return json.loads(done.stdout)["decision"]

    def test_git_in_later_lines(self):
        denied = (
            "git status\ngit add dumps/x.bin",
            "echo \\\n  a\ngit add x.rpx",
            "echo 'a\nb'\ngit add x.rpx",
            "# it's a comment\ngit add x.rpx",
            "echo it's\ngit add x.rpx",
            "cat <<'E'\nit's\nE\ngit add x.rpx",
        )
        allowed = (
            "git status\ngit add x.cpp",
            "cat >notes <<'E'\ngit add x.rpx\nE\n",
            "echo 'a\ngit add x.rpx'",
            "# git add x.rpx",
        )
        for decision, lines in (("deny", denied), ("allow", allowed)):
            for line in lines:
                with self.subTest(line):
                    self.assertEqual(self.decide("run_command", dict(CommandLine=line), REPO), decision)

    def test_commit_after_cd(self):
        """A commit is judged in the checkout that the command moved to."""
        main, topic = self.dir / "main", self.dir / "topic"
        git = [
            "git",
            "-C",
            main,
            "-c",
            "user.name=t",
            "-c",
            "user.email=t@example.invalid",
            "-c",
            "commit.gpgsign=false",
            # Maintenance left running by `git commit` can delete a worktree that is being added.
            "-c",
            "maintenance.auto=false",
        ]
        subprocess.run(["git", "init", "-q", "-b", "main", main], check=True)
        (main / ".agents/hooks").mkdir(parents=True)
        hook = main / ".agents/hooks/guard-tool.py"
        hook.write_bytes(HOOK.read_bytes())
        subprocess.run([*git, "commit", "-q", "--allow-empty", "-m", "a"], check=True)
        subprocess.run([*git, "worktree", "add", "-q", "-b", "fix/topic", topic], check=True)
        commit = "git commit -m x"
        allowed = (
            f"cd {topic}; {commit}",
            f"W={self.dir}; cd $W/topic && {commit}",
            f'export W={topic}\ncd "${{W}}"\n{commit}',
            f"A={self.dir}; B=$A/topic; cd $B; {commit}",
            f"{{ cd {topic}\n{commit}\n}} >log 2>&1",
            f"if true; then cd {topic}; {commit}; fi",
        )
        denied = (
            commit,
            f"W={main}; cd $W; {commit}",
            f"cd $UNKNOWN; {commit}",
            f"W=$(pwd); cd $W; {commit}",
            f"W={topic} true; cd $W; {commit}",
            f"W={topic}; W=$(pwd); cd $W; {commit}",
            f"{{ {commit}; }}",
            f"if true; then {commit}; fi",
            f"W={topic}; for W in .; do cd $W; {commit}; done",
        )
        for status, commands in ((0, allowed), (2, denied)):
            for command in commands:
                with self.subTest(command):
                    payload = dict(tool_name="Bash", tool_input=dict(command=command), cwd=str(main))
                    done = subprocess.run(
                        [sys.executable, hook], input=json.dumps(payload), text=True, capture_output=True
                    )
                    self.assertEqual(done.returncode, status, done.stderr)

    def test_antigravity_edits(self):
        key = "-----BEGIN " + "PRIVATE KEY-----"
        matcher = json.loads((REPO / ".agents/hooks.json").read_text())["rpxrecomp-guard"]["PreToolUse"][0]["matcher"]
        for name, text in (
            ("write_to_file", lambda t: dict(CodeContent=t)),
            ("replace_file_content", lambda t: dict(ReplacementContent=t)),
            ("multi_replace_file_content", lambda t: dict(ReplacementChunks=[dict(ReplacementContent=t)])),
        ):
            with self.subTest(name):
                self.assertIn(name, matcher.split("|"))
                self.assertEqual(self.decide(name, dict(TargetFile="notes.txt") | text("a"), REPO), "allow")
                self.assertEqual(self.decide(name, dict(TargetFile="notes.txt") | text(key), REPO), "deny")
                self.assertEqual(self.decide(name, dict(TargetFile="dumps/x.bin") | text("a"), REPO), "deny")


if __name__ == "__main__":
    unittest.main()
