"""Check the local --changed selection without building a title or entering Nix."""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

import own_git  # noqa: F401

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / "scripts"))
from select_checks import GRAPHICS, TESTS, select


class Selection(unittest.TestCase):
    def test_areas(self):
        for target, paths in {
            "check-ui": ["ui/Library.qml", "platform/modstore.cpp", "tests/window_test.cpp"],
            "check-lint-repo": ["scripts/lint_repo.py", "tests/lint_repo_test.py"],
            "check-shell": ["scripts/shell.sh", "tests/shell_test.py"],
            "check-bench": ["scripts/bench.py", "tests/bench_test.py", "tests/bench_monitor_test.py"],
            "check-hash": ["tests/hash_test.cpp", "tests/gx2_page_table_test.cpp"],
            "check-surface": ["tests/surface_test.cpp", "tests/gx2_renderer_test.cpp"],
            "check-shader-hashes": ["tests/shader_hash_test.cpp", "tests/shader_hashes.txt"],
            "check-units": ["tests/nand_test.cpp", "tests/process_test.cpp"],
            "check-compile": ["tests/bundle_status_test.cpp", "tests/object_cache_test.py"],
            "check-conformance-tools": ["tests/conformance/functional_test.py"],
            "check-vulkan-replay": ["tests/latte_replay_test.cpp"],
            "test-core": ["tests/homebrew.rs", "tests/ir_edges_test.cpp"],
            "check-modstore": ["tests/modstore_test.cpp"],
            "check-shot-diff": ["tests/shot_diff_test.py"],
            "check-vulkan-plan": ["tests/gx2_vk_plan_test.cpp"],
            "check-changed-select": ["tests/check_changed_test.py"],
            "check-sched-races": ["tests/sched_race_test.cpp"],
            "check-contexts": ["tests/contexts_test.cpp"],
            "check-threads": ["tests/threads_test.cpp"],
            "check-fsa-races": ["tests/fsa_race_test.cpp"],
            "check-switch-races": ["tests/switch_race_test.cpp"],
            "check-microbench": ["tests/bench/cpu_bench.cpp", "tests/bench/run_microbench.py"],
            "check-microbench-gpu": ["tests/bench/gpu_bench.cpp"],
        }.items():
            for path in paths:
                with self.subTest(path=path):
                    self.assertEqual(select([path]), {target})

    def test_recompiler_and_shared_ui_header(self):
        for path in ["src/emit_llvm.rs", "src/bin/tool.rs", "Cargo.toml", "Cargo.lock", "clippy.toml"]:
            with self.subTest(path=path):
                self.assertEqual(select([path]), {"test-core", "check-ppc-interpreter"})
        for name in ["commands", "compiler", "emit", "main", "mods", "platform"]:
            with self.subTest(name=name):
                self.assertEqual(
                    select([f"src/{name}.rs"]), {"test-core", "check-ppc-interpreter", "check-console-cli"}
                )
        for path in ["ui/cafe_ui.h", "runtime/frontend.h", "runtime/title_source.h"]:
            self.assertEqual(select([path]), {"check-ui", "check-vulkan-hle"})
        self.assertEqual(select(["tests/bench/bench.h"]), {"check-microbench", "check-microbench-gpu"})

    def test_ci_runs_every_check(self):
        text = (REPO / "tests/Makefile").read_text()
        text = text.replace("\\\n", " ")
        checks = {f"check-{name}" for name in re.search(r"^CHECKS\s*:=(.*)$", text, re.M)[1].split()}
        root = (REPO / "Makefile").read_text().replace("\\\n", " ")
        # The groups that test-core and test-host run.
        groups = [
            set(names.split()) for names in re.findall(r"^(?:CORE|CORE_RUST|HOST)_CHECKS\s*[+:]?=(.*)$", root, re.M)
        ]
        self.assertGreater(len(checks), 30)
        self.assertEqual(checks - set().union(*groups), {"check-vulkan"})

    def test_graphics(self):
        for path in ["runtime/gx2_vk_device.cpp", "runtime/latte_cp.h", "runtime/shader_files.cpp"]:
            with self.subTest(path=path):
                self.assertEqual(select([path]), GRAPHICS)

    def test_union_and_docs(self):
        docs = ["docs/usage.md", "README.md", "AGENTS.md", "CONTRIBUTING.md"]
        self.assertEqual(select(docs), set())
        self.assertEqual(
            select(docs + ["ui/Main.qml", "src/lib.rs", "Cargo.lock", "scripts/bench.py"]),
            {"check-ui", "test-core", "check-ppc-interpreter", "check-bench"},
        )

    def test_unknown_or_shared_wins(self):
        for path in [
            "runtime/core.h",
            "runtime/ppc.h",
            "runtime/host.mk",
            "runtime/latte_pipe.h",
            "runtime/gx2.h",
            "runtime/gx2_shader_abi.h",
            "shell.nix",
            "Makefile",
            "tests/Makefile",
            "tests/future_test.cpp",
            "tests/future_test.py",
            "scripts/check.sh",
            "runtime/unknown.cpp",
            "docs-old/source.cpp",
        ]:
            with self.subTest(path=path):
                self.assertEqual(select(["ui/Main.qml", path]), {"check"})

    def test_mapped_tests_exist(self):
        self.assertEqual([path for path in TESTS if not (REPO / path).is_file()], [])

    def test_all_targets_exist_in_tests_makefile(self):
        makefile = (REPO / "tests/Makefile").read_text()
        defined = set(re.findall(r"^([A-Za-z0-9_.-]+)\s*:", makefile, re.MULTILINE))
        referenced = (
            set(TESTS.values())
            | GRAPHICS
            | {
                "check",
                "check-ui",
                "check-vulkan-hle",
                "check-bench",
                "check-shell",
                "check-ppc-interpreter",
                "check-microbench",
                "check-microbench-gpu",
            }
        )
        # test-core is in the root Makefile.
        missing = sorted(referenced - defined - {"test-core"})
        self.assertEqual(missing, [], f"missing targets in tests/Makefile: {missing}")


class GitSelection(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.repo = Path(temp.name)
        self.git("init", "-q")
        (self.repo / "README.md").touch()
        (self.repo / "Cargo.toml").touch()
        self.git("add", ".")
        self.git("commit", "-qm", "base")

    def git(self, *args):
        subprocess.run(
            ["git", "-c", "user.name=Test", "-c", "user.email=test@example.org", "-c", "commit.gpgsign=false", *args],
            cwd=self.repo,
            check=True,
        )

    def run_selector(self, *args, success=True):
        result = subprocess.run(
            [sys.executable, REPO / "scripts/select_checks.py", *args], cwd=self.repo, capture_output=True, text=True
        )
        self.assertEqual(result.returncode == 0, success, result.stderr)
        return result.stdout.split(), result.stderr

    def test_untracked_staged_and_unstaged(self):
        (self.repo / "ui").mkdir()
        (self.repo / "ui/a file.qml").touch()
        (self.repo / "Cargo.toml").write_text("changed")
        (self.repo / "scripts").mkdir()
        (self.repo / "scripts/shell.sh").touch()
        self.git("add", "scripts/shell.sh")
        targets, reasons = self.run_selector()
        self.assertCountEqual(targets, ["test-core", "check-ppc-interpreter", "check-ui", "check-shell"])
        self.assertIn("ui/a file.qml", reasons)
        self.assertIn("Cargo.toml", reasons)

    def test_base_and_rename(self):
        self.git("update-ref", "refs/remotes/origin/main", "HEAD")
        self.git("mv", "Cargo.toml", "CONTRIBUTING.md")
        self.git("commit", "-qm", "rename")
        self.assertEqual(self.run_selector()[0], ["test-core", "check-ppc-interpreter"])
        targets, reason = self.run_selector("HEAD")
        self.assertEqual(targets, [])
        self.assertIn("no changes", reason)
        self.run_selector("missing-revision", success=False)

    def test_upstream_changes_are_excluded(self):
        # The remote and local branches have diverged. Only the local side needs checks.
        base = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=self.repo, text=True).strip()
        (self.repo / "shell.nix").touch()
        self.git("add", ".")
        self.git("commit", "-qm", "upstream")
        self.git("update-ref", "refs/remotes/origin/main", "HEAD")
        self.git("switch", "-qc", "topic", base)
        (self.repo / "Cargo.toml").write_text("local")
        self.git("commit", "-qam", "topic")
        self.assertEqual(self.run_selector()[0], ["test-core", "check-ppc-interpreter"])

    def test_check_script_runs_both_makefiles_and_keeps_going(self):
        (self.repo / "scripts").mkdir()
        for name in ["check.sh", "select_checks.py", "shell.sh"]:
            (self.repo / "scripts" / name).symlink_to(REPO / "scripts" / name)
        (self.repo / ".gitignore").write_text("build/\n*.out\n")
        (self.repo / "tests").mkdir()
        (self.repo / "Makefile").write_text(
            "test-core:\n\t@echo $(if $(FAIL_CORE),core-fail,core) > core.out\n\t@$(if $(FAIL_CORE),exit 2,true)\n"
            "lint:\n\t@$(if $(FAIL_LINT),exit 2,true)\n"
        )
        (self.repo / "tests/Makefile").write_text(
            "check-ppc-interpreter:\n\t@echo extra > ../extra.out\ncheck-ui:\n\t@echo $(BUILD) > ../ui.out\n"
        )
        self.git("add", ".")
        self.git("commit", "-qm", "test harness")
        (self.repo / "ui").mkdir()
        (self.repo / "ui/Main.qml").touch()
        (self.repo / "Cargo.toml").write_text("changed")
        env = {key: value for key, value in os.environ.items() if key not in ("MAKEFLAGS", "MFLAGS")}
        env.update(RECOMP_IN_SHELL="1", RECOMP_BENCH_DIR=str(self.repo / "no-bench"))
        run = subprocess.run(
            [self.repo / "scripts/check.sh", "--changed", "HEAD", "BUILD=custom"],
            cwd=self.repo / "tests",
            env=env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual((self.repo / "core.out").read_text(), "core\n")
        self.assertEqual((self.repo / "extra.out").read_text(), "extra\n")
        self.assertEqual((self.repo / "ui.out").read_text(), "custom\n")

        # A failing test-core must not hide failures or results from remaining selected targets.
        run = subprocess.run(
            [self.repo / "scripts/check.sh", "--changed", "HEAD", "BUILD=after-fail", "FAIL_CORE=1"],
            cwd=self.repo / "tests",
            env=env,
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(run.returncode, 0)
        self.assertEqual((self.repo / "core.out").read_text(), "core-fail\n")
        self.assertEqual((self.repo / "extra.out").read_text(), "extra\n")
        self.assertEqual((self.repo / "ui.out").read_text(), "after-fail\n")

        # Nor must a lint.
        run = subprocess.run(
            [self.repo / "scripts/check.sh", "--changed", "HEAD", "BUILD=after-lint"],
            cwd=self.repo / "tests",
            env=env | {"FAIL_LINT": "1"},
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(run.returncode, 0)
        self.assertEqual((self.repo / "core.out").read_text(), "core\n")
        self.assertEqual((self.repo / "ui.out").read_text(), "after-lint\n")

    def test_docs_only_skips_bench_and_code_reexecs_once(self):
        (self.repo / "scripts").mkdir()
        for name in ["check.sh", "select_checks.py", "shell.sh"]:
            (self.repo / "scripts" / name).symlink_to(REPO / "scripts" / name)
        (self.repo / "scripts/bench.py").write_text(
            "import os, subprocess, sys\n"
            "cmd = sys.argv[sys.argv.index('--') + 1:]\n"
            "env = dict(os.environ, CAFE_BENCH_LANE='shared')\n"
            "with open(os.path.join(os.environ['RECOMP_BENCH_DIR'], 'ran'), 'w') as f:\n"
            "    f.write(env.get('_CAFE_CHECK_TARGET', ''))\n"
            "sys.exit(subprocess.call(cmd, env=env))\n"
        )
        (self.repo / ".gitignore").write_text("build/\nresult\n")
        (self.repo / "tests").mkdir()
        (self.repo / "tests/Makefile").write_text("check-ui:\n\t@echo $(BUILD) > ../result\n")
        bench_dir = self.repo / "bench"
        bench_dir.mkdir()
        self.git("add", ".gitignore", "scripts", "tests")
        self.git("commit", "-qm", "harness")
        (self.repo / "README.md").write_text("doc")
        env = {
            key: value
            for key, value in os.environ.items()
            if key not in ("MAKEFLAGS", "MFLAGS", "CAFE_BENCH_LANE", "_CAFE_CHECK_TARGET")
        }
        env.update(RECOMP_IN_SHELL="1", RECOMP_BENCH_DIR=str(bench_dir))
        run = subprocess.run(
            [self.repo / "scripts/check.sh", "--changed"], cwd=self.repo, env=env, capture_output=True, text=True
        )
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn("no code checks needed (docs only)", run.stderr)
        self.assertFalse((bench_dir / "ran").exists())

        (self.repo / "ui").mkdir()
        (self.repo / "ui/Main.qml").touch()
        run = subprocess.run(
            [self.repo / "scripts/check.sh", "--changed", "HEAD", "BUILD=via-bench"],
            cwd=self.repo,
            env=env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual((bench_dir / "ran").read_text(), "check-ui")
        self.assertEqual((self.repo / "result").read_text(), "via-bench\n")
        self.assertEqual(run.stderr.count("Selected:"), 1)

    def test_docs_only(self):
        (self.repo / "README.md").write_text("doc")
        targets, reasons = self.run_selector()
        self.assertEqual(targets, [])
        self.assertIn("no code checks needed (docs only)", reasons)


if __name__ == "__main__":
    unittest.main()
