"""Unit tests for scripts/harness-scorecard.py using synthetic inputs."""

import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "scripts/harness-scorecard.py"


def load_scorecard():
    spec = importlib.util.spec_from_file_location("harness_scorecard", SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    sys.modules["harness_scorecard"] = mod
    spec.loader.exec_module(mod)
    return mod


SCORECARD = load_scorecard()


def git(cwd: Path, *args: str, env: dict[str, str] | None = None) -> str:
    full_env = os.environ.copy()
    full_env.setdefault("GIT_AUTHOR_NAME", "Test User")
    full_env.setdefault("GIT_AUTHOR_EMAIL", "test@example.com")
    full_env.setdefault("GIT_COMMITTER_NAME", "Test User")
    full_env.setdefault("GIT_COMMITTER_EMAIL", "test@example.com")
    # Isolate from host git config (e.g. commit signing).
    full_env["GIT_CONFIG_GLOBAL"] = "/dev/null"
    full_env["GIT_CONFIG_NOSYSTEM"] = "1"
    if env:
        full_env.update(env)
    proc = subprocess.run(
        ["git", *args],
        cwd=str(cwd),
        env=full_env,
        capture_output=True,
        text=True,
        check=True,
    )
    return proc.stdout


class HarnessScorecardTest(unittest.TestCase):
    def test_parse_git_log(self) -> None:
        log = "\n".join(
            [
                "aaa111\x1fbbb222\x1fFix shader cache (#42)",
                "ccc333\x1fddd444 eee555\x1fMerge pull request #43 from user/branch",
                "fff666\x1fggg777\x1fFollow-up for (#42)",
                "hhh888\x1f\x1fInitial commit",
            ]
        )
        counts = SCORECARD.parse_git_log(log)
        self.assertEqual(counts["commits"], 4)
        self.assertEqual(counts["merge_commits"], 1)
        self.assertEqual(counts["prs"], 2)

    def test_collect_git_activity_synthetic_repo(self) -> None:
        now = 1_700_000_000.0
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td) / "repo"
            repo.mkdir()
            git(repo, "init", "-b", "main")

            # Old commit: 15 days ago (outside 7-day window).
            old_ts = str(int(now - 15 * 86400))
            (repo / "a.txt").write_text("old\n")
            git(repo, "add", "a.txt")
            git(
                repo,
                "commit",
                "-m",
                "Old commit (#10)",
                env={
                    "GIT_AUTHOR_DATE": f"{old_ts} +0000",
                    "GIT_COMMITTER_DATE": f"{old_ts} +0000",
                },
            )

            # Recent commit: 2 days ago (inside 7-day window).
            recent_ts = str(int(now - 2 * 86400))
            (repo / "b.txt").write_text("recent\n")
            git(repo, "add", "b.txt")
            git(
                repo,
                "commit",
                "-m",
                "Recent change (#11)",
                env={
                    "GIT_AUTHOR_DATE": f"{recent_ts} +0000",
                    "GIT_COMMITTER_DATE": f"{recent_ts} +0000",
                },
            )

            # Without origin/main, falls back to HEAD.
            act = SCORECARD.collect_git_activity(repo, days=7, now=now)
            self.assertTrue(act["available"])
            self.assertEqual(act["ref"], "HEAD")
            self.assertEqual(act["commits"], 1)
            self.assertEqual(act["prs"], 1)

            # Expanding window to 30 days includes both commits.
            act_30 = SCORECARD.collect_git_activity(repo, days=30, now=now)
            self.assertEqual(act_30["commits"], 2)
            self.assertEqual(act_30["prs"], 2)

            # When origin/main exists, it is preferred over HEAD.
            head_sha = git(repo, "rev-parse", "HEAD").strip()
            git(repo, "update-ref", "refs/remotes/origin/main", head_sha)
            act_origin = SCORECARD.collect_git_activity(repo, days=7, now=now)
            self.assertEqual(act_origin["ref"], "origin/main")
            self.assertEqual(act_origin["commits"], 1)

    def test_parse_worktree_porcelain(self) -> None:
        porcelain = "\n".join(
            [
                "worktree /repo/main",
                "HEAD 1111111",
                "branch refs/heads/main",
                "",
                "worktree /repo/wt-detached",
                "HEAD 2222222",
                "detached",
                "",
                "worktree /repo/wt-bare",
                "bare",
                "",
                "worktree /repo/wt-prunable",
                "HEAD 3333333",
                "branch refs/heads/old",
                "prunable gitdir file points to non-existent location",
                "",
            ]
        )
        parsed = SCORECARD.parse_worktree_porcelain(porcelain)
        self.assertEqual(len(parsed), 4)
        self.assertFalse(parsed[0]["detached"])
        self.assertTrue(parsed[1]["detached"])
        self.assertTrue(parsed[2]["bare"])
        self.assertTrue(parsed[3]["prunable"])

    def test_collect_worktrees_synthetic_repo(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            repo = root / "main"
            repo.mkdir()
            git(repo, "init", "-b", "main")
            (repo / "file.txt").write_text("hello\n")
            git(repo, "add", "file.txt")
            git(repo, "commit", "-m", "Initial")

            clean_wt = root / "wt-clean"
            git(repo, "worktree", "add", "-b", "feature", str(clean_wt))

            dirty_detached = root / "wt-dirty-detached"
            git(repo, "worktree", "add", "--detach", str(dirty_detached))
            (dirty_detached / "untracked.txt").write_text("dirty\n")

            wt = SCORECARD.collect_worktrees(repo)
            self.assertTrue(wt["available"])
            self.assertEqual(wt["total"], 3)
            self.assertEqual(wt["clean"], 2)
            self.assertEqual(wt["dirty"], 1)
            self.assertEqual(wt["detached"], 1)
            self.assertEqual(wt["missing"], 0)

    def test_collect_tmp_health_synthetic_dir(self) -> None:
        now = 1_700_000_000.0
        with tempfile.TemporaryDirectory() as td:
            tmp_dir = Path(td)
            fresh_dir = tmp_dir / "rpx-fresh"
            stale_dir = tmp_dir / "rpx-stale"
            other_dir = tmp_dir / "other-stale"
            rpx_file = tmp_dir / "rpx-file"

            fresh_dir.mkdir()
            stale_dir.mkdir()
            other_dir.mkdir()
            rpx_file.write_text("not a dir\n")

            os.utime(fresh_dir, (now - 3600, now - 3600))
            os.utime(stale_dir, (now - 48 * 3600, now - 48 * 3600))
            os.utime(other_dir, (now - 48 * 3600, now - 48 * 3600))
            os.utime(rpx_file, (now - 48 * 3600, now - 48 * 3600))

            health = SCORECARD.collect_tmp_health(tmp_dir, stale_hours=24.0, now=now)
            self.assertTrue(health["available"])
            self.assertEqual(health["rpx_dirs_total"], 2)
            self.assertEqual(health["rpx_dirs_stale"], 1)
            self.assertGreaterEqual(health["used_percent"], 0.0)
            self.assertLessEqual(health["used_percent"], 100.0)
            self.assertGreaterEqual(health["free_gib"], 0.0)

            missing = SCORECARD.collect_tmp_health(tmp_dir / "absent", now=now)
            self.assertFalse(missing["available"])

    def test_parse_ccache_stats(self) -> None:
        # ccache 4.x --print-stats
        v4_kv = "\n".join(
            [
                "direct_cache_hit\t60",
                "preprocessed_cache_hit\t15",
                "cache_miss\t25",
            ]
        )
        res = SCORECARD.parse_ccache_stats(v4_kv)
        self.assertTrue(res["available"])
        self.assertEqual(res["hits"], 75)
        self.assertEqual(res["misses"], 25)
        self.assertAlmostEqual(res["hit_rate_percent"], 75.0)

        # ccache 4.x -s human output
        v4_human = "Summary:\n  Hits:              80 / 100 (80.00 %)\n"
        res_h = SCORECARD.parse_ccache_stats(v4_human)
        self.assertTrue(res_h["available"])
        self.assertEqual(res_h["hits"], 80)
        self.assertEqual(res_h["misses"], 20)
        self.assertAlmostEqual(res_h["hit_rate_percent"], 80.0)

        # ccache 3.x -s output
        v3_human = "\n".join(
            [
                "cache hit (direct)                    10",
                "cache hit (preprocessed)               5",
                "cache miss                             5",
            ]
        )
        res_v3 = SCORECARD.parse_ccache_stats(v3_human)
        self.assertTrue(res_v3["available"])
        self.assertEqual(res_v3["hits"], 15)
        self.assertEqual(res_v3["misses"], 5)
        self.assertAlmostEqual(res_v3["hit_rate_percent"], 75.0)

        # Zero stats
        zero_kv = "direct_cache_hit\t0\npreprocessed_cache_hit\t0\ncache_miss\t0\n"
        res_zero = SCORECARD.parse_ccache_stats(zero_kv)
        self.assertTrue(res_zero["available"])
        self.assertIsNone(res_zero["hit_rate_percent"])

        # Unparseable
        bad = SCORECARD.parse_ccache_stats("unrelated output")
        self.assertFalse(bad["available"])

    def test_parse_sccache_stats(self) -> None:
        # JSON format
        payload = json.dumps(
            {
                "stats": {
                    "cache_hits": {"counts": {"C/C++": 40, "Rust": 20}},
                    "cache_misses": {"counts": {"C/C++": 10, "Rust": 30}},
                }
            }
        )
        res_json = SCORECARD.parse_sccache_stats(payload)
        self.assertTrue(res_json["available"])
        self.assertEqual(res_json["hits"], 60)
        self.assertEqual(res_json["misses"], 40)
        self.assertAlmostEqual(res_json["hit_rate_percent"], 60.0)

        # Text format (including per-language lines that must not be double-counted)
        text = "\n".join(
            [
                "Compile requests                     50",
                "Cache hits                           30",
                "Cache hits (C/C++)                   20",
                "Cache hits (Rust)                    10",
                "Cache misses                         20",
                "Cache hits rate                   60.00 %",
            ]
        )
        res_txt = SCORECARD.parse_sccache_stats(text)
        self.assertTrue(res_txt["available"])
        self.assertEqual(res_txt["hits"], 30)
        self.assertEqual(res_txt["misses"], 20)
        self.assertAlmostEqual(res_txt["hit_rate_percent"], 60.0)

        # Rate-only text fallback
        res_rate = SCORECARD.parse_sccache_stats("Cache hits rate   42.50 %\n")
        self.assertTrue(res_rate["available"])
        self.assertAlmostEqual(res_rate["hit_rate_percent"], 42.5)

        # Unparseable
        bad = SCORECARD.parse_sccache_stats("error: server not running")
        self.assertFalse(bad["available"])

    def test_cache_collectors_gracefully_na_when_absent(self) -> None:
        with mock.patch.object(SCORECARD.shutil, "which", return_value=None):
            cc = SCORECARD.collect_ccache()
            sc = SCORECARD.collect_sccache()
        self.assertFalse(cc["available"])
        self.assertFalse(sc["available"])
        self.assertEqual(SCORECARD._format_cache(cc), "n/a")
        self.assertEqual(SCORECARD._format_cache(sc), "n/a")

    def test_cache_collectors_fallback_on_first_cmd_failure(self) -> None:
        failed = subprocess.CompletedProcess(["cmd"], returncode=1, stdout="", stderr="err")
        cc_ok = subprocess.CompletedProcess(
            ["ccache", "-s"],
            returncode=0,
            stdout="  Hits: 30 / 40 (75.00 %)\n",
            stderr="",
        )
        sc_ok = subprocess.CompletedProcess(
            ["sccache", "--show-stats"],
            returncode=0,
            stdout="Cache hits  12\nCache misses  4\n",
            stderr="",
        )

        with (
            mock.patch.object(SCORECARD.shutil, "which", return_value="/usr/bin/ccache"),
            mock.patch.object(SCORECARD, "run_cmd", side_effect=[failed, cc_ok]),
        ):
            cc = SCORECARD.collect_ccache()
        self.assertTrue(cc["available"])
        self.assertAlmostEqual(cc["hit_rate_percent"], 75.0)

        with (
            mock.patch.object(SCORECARD.shutil, "which", return_value="/usr/bin/sccache"),
            mock.patch.object(SCORECARD, "run_cmd", side_effect=[failed, sc_ok]),
        ):
            sc = SCORECARD.collect_sccache()
        self.assertTrue(sc["available"])
        self.assertAlmostEqual(sc["hit_rate_percent"], 75.0)

    def test_non_git_repo_and_large_days(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            non_repo = Path(td)
            act = SCORECARD.collect_git_activity(non_repo, days=99999999999)
            wt = SCORECARD.collect_worktrees(non_repo)
            self.assertFalse(act["available"])
            self.assertFalse(wt["available"])

            report = SCORECARD.format_report(
                {
                    "git_activity": act,
                    "worktrees": wt,
                    "tmp": SCORECARD.collect_tmp_health(non_repo / "missing"),
                    "build_cache": {
                        "ccache": SCORECARD._build_cache_result(None, None),
                        "sccache": SCORECARD._build_cache_result(None, None),
                    },
                }
            )
            self.assertIn("Merged (HEAD, last 99999999999d): n/a", report)
            self.assertIn("Worktrees: n/a", report)
            self.assertIn("ccache: n/a", report)

    def test_cli_json_and_text_end_to_end(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            repo = root / "repo"
            tmp_dir = root / "tmp"
            repo.mkdir()
            tmp_dir.mkdir()
            git(repo, "init", "-b", "main")
            (repo / "README.md").write_text("hi\n")
            git(repo, "add", "README.md")
            git(repo, "commit", "-m", "Add readme (#99)")

            proc_json = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--repo",
                    str(repo),
                    "--tmp-dir",
                    str(tmp_dir),
                    "--days",
                    "7",
                    "--json",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc_json.returncode, 0, proc_json.stderr)
            payload = json.loads(proc_json.stdout)
            self.assertEqual(payload["git_activity"]["commits"], 1)
            self.assertEqual(payload["git_activity"]["prs"], 1)
            self.assertEqual(payload["worktrees"]["total"], 1)
            self.assertEqual(payload["tmp"]["rpx_dirs_stale"], 0)
            self.assertIn("ccache", payload["build_cache"])
            self.assertIn("sccache", payload["build_cache"])

            proc_text = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--repo",
                    str(repo),
                    "--tmp-dir",
                    str(tmp_dir),
                    "--days",
                    "7",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc_text.returncode, 0, proc_text.stderr)
            self.assertIn("Harness Health Scorecard", proc_text.stdout)
            self.assertIn("Worktrees: 1 total", proc_text.stdout)

            # Invalid --days fails cleanly with exit code 2.
            proc_bad = subprocess.run(
                [sys.executable, str(SCRIPT), "--days", "0"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc_bad.returncode, 2)


if __name__ == "__main__":
    unittest.main()
