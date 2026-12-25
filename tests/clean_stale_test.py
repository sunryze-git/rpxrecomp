"""Unit tests for scripts/clean-stale.py on synthetic temp dirs and git repos."""

import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "scripts/clean-stale.py"


def load_clean_stale():
    spec = importlib.util.spec_from_file_location("clean_stale", SCRIPT)
    mod = importlib.util.module_from_spec(spec)
    sys.modules["clean_stale"] = mod
    spec.loader.exec_module(mod)
    return mod


CLEAN = load_clean_stale()


def backdate_tree(root: Path, mtime: float) -> None:
    """Set mtime on every file and directory under root (bottom-up so dir mtimes stick)."""
    dirs: list[Path] = []
    for dirpath, _, filenames in os.walk(root):
        d = Path(dirpath)
        dirs.append(d)
        for name in filenames:
            p = d / name
            if not p.is_symlink():
                os.utime(p, (mtime, mtime))
    for d in reversed(dirs):
        os.utime(d, (mtime, mtime))


def backdate_worktree(wt_path: Path, mtime: float) -> None:
    backdate_tree(wt_path, mtime)
    git_file = wt_path / ".git"
    if git_file.is_file():
        text = git_file.read_text(encoding="utf-8").strip()
        if text.startswith("gitdir:"):
            gitdir = Path(text[len("gitdir:") :].strip())
            if not gitdir.is_absolute():
                gitdir = (wt_path / gitdir).resolve()
            if gitdir.is_dir():
                backdate_tree(gitdir, mtime)


def git(cwd: Path, *args: str) -> str:
    proc = subprocess.run(
        ["git", "-C", str(cwd), *args],
        capture_output=True,
        text=True,
        check=True,
    )
    return proc.stdout.strip()


def make_synthetic_repo(root: Path) -> Path:
    repo = root / "main-repo"
    repo.mkdir()
    git(repo, "init", "-b", "main")
    git(repo, "config", "user.name", "Test User")
    git(repo, "config", "user.email", "test@example.com")
    (repo / "README.md").write_text("hello\n", encoding="utf-8")
    git(repo, "add", "README.md")
    git(repo, "commit", "-m", "Initial commit")
    return repo


class CleanStaleTmpTest(unittest.TestCase):
    def test_dry_run_default_reports_without_deleting(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp_root = Path(td)
            stale = tmp_root / "rpx-stale"
            stale.mkdir()
            (stale / "blob.bin").write_bytes(b"x" * 2048)
            old_time = time.time() - 6 * 3600
            backdate_tree(stale, old_time)

            proc = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--tmp-root",
                    str(tmp_root),
                    "--no-worktrees",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertIn("DRY-RUN", proc.stdout)
            self.assertIn("[REMOVE]", proc.stdout)
            self.assertIn("2.0 KiB", proc.stdout)
            self.assertIn("Re-run with --apply", proc.stdout)
            self.assertTrue(stale.is_dir())

    def test_apply_respects_age_cutoff_nested_activity_and_safety_filters(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp_root = Path(td)
            now = time.time()
            old_time = now - 6 * 3600

            stale_rpx = tmp_root / "rpx-old"
            stale_rpx.mkdir()
            (stale_rpx / "a.bin").write_bytes(b"a" * 1024)
            backdate_tree(stale_rpx, old_time)

            stale_low60 = tmp_root / "low60.old"
            stale_low60.mkdir()
            (stale_low60 / "b.bin").write_bytes(b"b" * 512)
            backdate_tree(stale_low60, old_time)

            recent_dir = tmp_root / "rpx-recent"
            recent_dir.mkdir()
            (recent_dir / "c.bin").write_bytes(b"c" * 256)

            # Old parent directory, but a nested file was just written: must be protected.
            active_nested = tmp_root / "rpx-active"
            (active_nested / "sub").mkdir(parents=True)
            nested_file = active_nested / "sub" / "live.log"
            nested_file.write_text("active\n", encoding="utf-8")
            backdate_tree(active_nested, old_time)
            os.utime(nested_file, (now, now))

            # Non-matching dir, regular file, and symlink must all be untouched.
            unrelated = tmp_root / "other-old"
            unrelated.mkdir()
            backdate_tree(unrelated, old_time)

            matching_file = tmp_root / "rpx-file"
            matching_file.write_text("file\n", encoding="utf-8")
            os.utime(matching_file, (old_time, old_time))

            symlink_target = tmp_root / "target-dir"
            symlink_target.mkdir()
            matching_link = tmp_root / "rpx-link"
            matching_link.symlink_to(symlink_target)

            proc = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--apply",
                    "--tmp-root",
                    str(tmp_root),
                    "--min-age-hours",
                    "4",
                    "--no-worktrees",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertFalse(stale_rpx.exists())
            self.assertFalse(stale_low60.exists())
            self.assertTrue(recent_dir.is_dir())
            self.assertTrue(active_nested.is_dir())
            self.assertTrue(unrelated.is_dir())
            self.assertTrue(matching_file.is_file())
            self.assertTrue(matching_link.is_symlink())
            self.assertTrue(symlink_target.is_dir())

    def test_apply_keeps_git_checkouts_under_tmp(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            tmp_root = root / "tmp"
            tmp_root.mkdir()
            repo = make_synthetic_repo(root)
            worktree = tmp_root / "rpx-worktree"
            clone = tmp_root / "rpx-clone"
            nested = tmp_root / "rpx-nested" / "deep" / "clone"
            git(repo, "worktree", "add", "-b", "topic", str(worktree))
            git(root, "clone", "-q", str(repo), str(clone))
            git(root, "clone", "-q", str(repo), str(nested))
            for checkout in (worktree, clone, nested):
                (checkout / "unsaved.txt").write_text("work\n", encoding="utf-8")
            late = tmp_root / "rpx-late"
            late.mkdir()
            backdate_tree(tmp_root, time.time() - 6 * 3600)

            candidates = CLEAN.scan_tmp_dirs(tmp_root, ("rpx*",), 4 * 3600)
            self.assertEqual({c.path.name: c.action for c in candidates},
                             {"rpx-clone": "skip", "rpx-late": "remove", "rpx-nested": "skip", "rpx-worktree": "skip"})
            git(root, "clone", "-q", str(repo), str(late))
            removed, _, errors = CLEAN.apply_tmp_removals(candidates)
            self.assertEqual((removed, len(errors)), (0, 1))
            for checkout in (worktree, clone, nested):
                self.assertTrue((checkout / "unsaved.txt").is_file())
            self.assertTrue((late / "README.md").is_file())


class CleanStaleWorktreeTest(unittest.TestCase):
    def test_worktree_dry_run_and_apply_preserve_main_and_branch_refs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            repo = make_synthetic_repo(root)
            wt_clean = root / "wt-clean"
            git(repo, "worktree", "add", "-b", "feat/clean-branch", str(wt_clean))
            old_time = time.time() - 6 * 3600
            backdate_worktree(wt_clean, old_time)

            # Dry run leaves worktree intact.
            dry = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--repo",
                    str(repo),
                    "--no-tmp",
                    "--skip-gh",
                    "--min-age-hours",
                    "4",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(dry.returncode, 0, dry.stdout + dry.stderr)
            self.assertIn("[REMOVE]", dry.stdout)
            self.assertTrue(wt_clean.is_dir())

            # Apply removes clean stale worktree, preserves main checkout and branch ref.
            applied = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--apply",
                    "--repo",
                    str(repo),
                    "--no-tmp",
                    "--skip-gh",
                    "--min-age-hours",
                    "4",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(applied.returncode, 0, applied.stdout + applied.stderr)
            self.assertFalse(wt_clean.exists())
            self.assertTrue(repo.is_dir())
            self.assertEqual(git(repo, "rev-parse", "--verify", "refs/heads/feat/clean-branch") != "", True)

    def test_worktree_protects_dirty_recent_locked_and_cwd(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            repo = make_synthetic_repo(root)
            old_time = time.time() - 6 * 3600

            wt_modified = root / "wt-modified"
            git(repo, "worktree", "add", "-b", "branch-modified", str(wt_modified))
            (wt_modified / "README.md").write_text("dirty\n", encoding="utf-8")
            backdate_worktree(wt_modified, old_time)

            wt_untracked = root / "wt-untracked"
            git(repo, "worktree", "add", "-b", "branch-untracked", str(wt_untracked))
            (wt_untracked / "scratch.txt").write_text("untracked\n", encoding="utf-8")
            backdate_worktree(wt_untracked, old_time)

            wt_staged = root / "wt-staged"
            git(repo, "worktree", "add", "-b", "branch-staged", str(wt_staged))
            (wt_staged / "staged.txt").write_text("staged\n", encoding="utf-8")
            git(wt_staged, "add", "staged.txt")
            backdate_worktree(wt_staged, old_time)

            wt_recent = root / "wt-recent"
            git(repo, "worktree", "add", "-b", "branch-recent", str(wt_recent))

            wt_locked = root / "wt-locked"
            git(repo, "worktree", "add", "-b", "branch-locked", str(wt_locked))
            git(repo, "worktree", "lock", str(wt_locked))
            backdate_worktree(wt_locked, old_time)

            wt_cwd = root / "wt-cwd"
            git(repo, "worktree", "add", "-b", "branch-cwd", str(wt_cwd))
            backdate_worktree(wt_cwd, old_time)

            wt_detached = root / "wt-detached"
            git(repo, "worktree", "add", "--detach", str(wt_detached))
            backdate_worktree(wt_detached, old_time)

            candidates = CLEAN.scan_worktrees(
                repo=repo,
                min_age_seconds=4 * 3600,
                open_pr_branches=set(),
                cwd=wt_cwd,
            )
            by_path = {c.info.path.resolve(): c for c in candidates}

            self.assertEqual(by_path[repo.resolve()].action, "skip")
            self.assertEqual(by_path[wt_modified.resolve()].action, "skip")
            self.assertEqual(by_path[wt_untracked.resolve()].action, "skip")
            self.assertEqual(by_path[wt_staged.resolve()].action, "skip")
            self.assertEqual(by_path[wt_recent.resolve()].action, "skip")
            self.assertEqual(by_path[wt_locked.resolve()].action, "skip")
            self.assertEqual(by_path[wt_cwd.resolve()].action, "skip")
            self.assertEqual(by_path[wt_detached.resolve()].action, "skip")
            self.assertEqual(by_path[wt_detached.resolve()].reason, "detached HEAD")

            # Applying with cwd=wt_cwd must leave every single protected worktree intact.
            proc = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--apply",
                    "--repo",
                    str(repo),
                    "--no-tmp",
                    "--skip-gh",
                    "--min-age-hours",
                    "4",
                ],
                cwd=str(wt_cwd),
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            for wt in (repo, wt_modified, wt_untracked, wt_staged, wt_recent, wt_locked, wt_cwd, wt_detached):
                self.assertTrue(wt.is_dir(), f"protected worktree was removed: {wt}")

    def test_worktree_protects_open_pr_branches_via_gh(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            repo = make_synthetic_repo(root)
            old_time = time.time() - 6 * 3600

            wt_open_pr = root / "wt-open-pr"
            git(repo, "worktree", "add", "-b", "feat/open-pr", str(wt_open_pr))
            backdate_worktree(wt_open_pr, old_time)

            wt_merged = root / "wt-merged"
            git(repo, "worktree", "add", "-b", "feat/already-merged", str(wt_merged))
            backdate_worktree(wt_merged, old_time)

            # Provide a fake `gh` executable on PATH returning feat/open-pr as an open PR.
            fake_bin = root / "bin"
            fake_bin.mkdir()
            fake_gh = fake_bin / "gh"
            fake_gh.write_text(
                '#!/bin/sh\nprintf \'[{"headRefName":"feat/open-pr"}]\\n\'\n',
                encoding="utf-8",
            )
            fake_gh.chmod(0o755)

            env = os.environ.copy()
            env["PATH"] = f"{fake_bin}{os.pathsep}{env.get('PATH', '')}"

            proc = subprocess.run(
                [
                    sys.executable,
                    str(SCRIPT),
                    "--apply",
                    "--repo",
                    str(repo),
                    "--no-tmp",
                    "--min-age-hours",
                    "4",
                ],
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            self.assertTrue(wt_open_pr.is_dir())
            self.assertFalse(wt_merged.exists())
            self.assertIn("open PR (feat/open-pr)", proc.stdout)

    def test_worktree_apply_fails_closed_when_gh_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            repo = make_synthetic_repo(root)
            old_time = time.time() - 6 * 3600

            wt_clean = root / "wt-clean"
            git(repo, "worktree", "add", "-b", "feat/maybe-pr", str(wt_clean))
            backdate_worktree(wt_clean, old_time)

            fake_bin = root / "bin"
            fake_bin.mkdir()
            fake_gh = fake_bin / "gh"
            fake_gh.write_text("#!/bin/sh\necho 'auth error' >&2\nexit 1\n", encoding="utf-8")
            fake_gh.chmod(0o755)

            env = os.environ.copy()
            env["PATH"] = f"{fake_bin}{os.pathsep}{env.get('PATH', '')}"

            # Dry-run warns and continues.
            dry = subprocess.run(
                [sys.executable, str(SCRIPT), "--repo", str(repo), "--no-tmp", "--min-age-hours", "4"],
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(dry.returncode, 0, dry.stdout + dry.stderr)
            self.assertIn("open-PR status unavailable", dry.stdout)

            # Apply fails closed and leaves the worktree untouched unless --skip-gh is passed.
            applied = subprocess.run(
                [sys.executable, str(SCRIPT), "--apply", "--repo", str(repo), "--no-tmp", "--min-age-hours", "4"],
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(applied.returncode, 2, applied.stdout + applied.stderr)
            self.assertIn("refusing to remove worktrees under --apply", applied.stderr)
            self.assertTrue(wt_clean.is_dir())

    def test_worktree_reports_gitignored_entries_in_dry_run(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            repo = make_synthetic_repo(root)
            (repo / ".gitignore").write_text("build/\n", encoding="utf-8")
            git(repo, "add", ".gitignore")
            git(repo, "commit", "-m", "Ignore build/")

            wt_clean = root / "wt-ignored"
            git(repo, "worktree", "add", "-b", "feat/with-build", str(wt_clean))
            (wt_clean / "build").mkdir()
            (wt_clean / "build" / "artifact.o").write_bytes(b"0" * 1024)
            backdate_worktree(wt_clean, time.time() - 6 * 3600)

            dry = subprocess.run(
                [sys.executable, str(SCRIPT), "--repo", str(repo), "--no-tmp", "--skip-gh", "--min-age-hours", "4"],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(dry.returncode, 0, dry.stdout + dry.stderr)
            self.assertIn("gitignored entry", dry.stdout)
            self.assertTrue(wt_clean.is_dir())


class CleanStaleCliValidationTest(unittest.TestCase):
    def test_rejects_conflicting_and_invalid_arguments(self) -> None:
        for bad_args in (
            ["--dry-run", "--apply"],
            ["--min-age-hours", "-1"],
            ["--min-age-hours", "nan"],
            ["--tmp-pattern", "*"],
            ["--tmp-pattern", "../rpx*"],
        ):
            proc = subprocess.run(
                [sys.executable, str(SCRIPT), *bad_args],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 2, f"{bad_args}: {proc.stdout + proc.stderr}")


if __name__ == "__main__":
    unittest.main()
