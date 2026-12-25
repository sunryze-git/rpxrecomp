#!/usr/bin/env python3
"""Safely prune stale /tmp scratch directories and clean, inactive git worktrees.

Defaults to --dry-run (prints what would be removed and estimated disk space).
Pass --apply to actually delete stale scratch directories and remove clean worktrees.
Git branch refs are always preserved; detached-HEAD worktrees are skipped.
Scratch directories that hold a git checkout are skipped.
Note: removing a clean git worktree also deletes any gitignored files inside it
(for example build/ or target/); ignored entries are noted in the dry-run listing.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import fnmatch
import json
import math
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import time

REPO = Path(__file__).resolve().parents[1]
DEFAULT_TMP_PATTERNS = ("rpx*", "low60.*")
DEFAULT_MIN_AGE_HOURS = 4.0


@dataclass(frozen=True)
class TmpCandidate:
    path: Path
    size_bytes: int
    age_seconds: float
    action: str  # "remove" or "skip"
    reason: str


@dataclass(frozen=True)
class WorktreeInfo:
    path: Path
    branch: str | None
    locked: bool
    prunable: bool
    is_main: bool


@dataclass(frozen=True)
class WorktreeCandidate:
    info: WorktreeInfo
    size_bytes: int
    age_seconds: float | None
    action: str  # "remove" or "skip"
    reason: str


def format_bytes(num_bytes: int) -> str:
    value = float(max(0, num_bytes))
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if value < 1024.0 or unit == "TiB":
            if unit == "B":
                return f"{int(value)} B"
            return f"{value:.1f} {unit}"
        value /= 1024.0
    return f"{int(num_bytes)} B"


def format_age(seconds: float) -> str:
    secs = max(0.0, seconds)
    if secs < 60:
        return f"{int(secs)}s"
    if secs < 3600:
        return f"{secs / 60:.1f}m"
    if secs < 86400:
        return f"{secs / 3600:.1f}h"
    return f"{secs / 86400:.1f}d"


def dir_stats(root: Path) -> tuple[int, float]:
    """Return (total_bytes, newest_mtime) for a directory tree without following symlinks."""
    total_bytes = 0
    try:
        root_stat = os.lstat(root)
    except OSError:
        return 0, 0.0
    newest_mtime = root_stat.st_mtime

    stack = [root]
    while stack:
        current = stack.pop()
        try:
            with os.scandir(current) as entries:
                for entry in entries:
                    try:
                        st = entry.stat(follow_symlinks=False)
                    except OSError:
                        continue
                    if st.st_mtime > newest_mtime:
                        newest_mtime = st.st_mtime
                    if stat.S_ISDIR(st.st_mode):
                        stack.append(Path(entry.path))
                    elif stat.S_ISREG(st.st_mode):
                        total_bytes += st.st_size
        except OSError:
            continue
    return total_bytes, newest_mtime


def holds_git_checkout(root: Path) -> bool:
    """Whether root is or contains a clone or worktree, which can hold work that exists nowhere else."""
    return any(".git" in dirs or ".git" in files for _, dirs, files in os.walk(root))


def scan_tmp_dirs(
    tmp_root: Path,
    patterns: tuple[str, ...],
    min_age_seconds: float,
    now: float | None = None,
    uid: int | None = None,
) -> list[TmpCandidate]:
    """Find top-level directories under tmp_root matching patterns and classify them."""
    if now is None:
        now = time.time()
    if uid is None:
        uid = os.getuid()
    if not tmp_root.is_dir():
        return []

    candidates: list[TmpCandidate] = []
    try:
        with os.scandir(tmp_root) as it:
            entries = sorted(it, key=lambda e: e.name)
    except OSError:
        return []

    for entry in entries:
        if not any(fnmatch.fnmatchcase(entry.name, pat) for pat in patterns):
            continue
        try:
            st = entry.stat(follow_symlinks=False)
        except OSError:
            continue
        # Only prune real directories, never symlinks or regular files.
        if stat.S_ISLNK(st.st_mode) or not stat.S_ISDIR(st.st_mode):
            continue
        path = Path(entry.path)
        if st.st_uid != uid:
            candidates.append(TmpCandidate(path, 0, 0.0, "skip", "owned by another user"))
            continue
        if holds_git_checkout(path):
            candidates.append(TmpCandidate(path, 0, 0.0, "skip", "holds a git checkout"))
            continue

        size_bytes, newest_mtime = dir_stats(path)
        age = max(0.0, now - newest_mtime)
        if age < min_age_seconds:
            candidates.append(TmpCandidate(path, size_bytes, age, "skip", f"recent ({format_age(age)} old)"))
        else:
            candidates.append(TmpCandidate(path, size_bytes, age, "remove", f"stale ({format_age(age)} old)"))
    return candidates


def parse_worktree_porcelain(output: str) -> list[WorktreeInfo]:
    """Parse `git worktree list --porcelain` output."""
    worktrees: list[WorktreeInfo] = []
    current_path: Path | None = None
    branch: str | None = None
    locked = False
    prunable = False

    def flush() -> None:
        nonlocal current_path, branch, locked, prunable
        if current_path is not None:
            worktrees.append(
                WorktreeInfo(
                    path=current_path,
                    branch=branch,
                    locked=locked,
                    prunable=prunable,
                    is_main=len(worktrees) == 0,
                )
            )
        current_path = None
        branch = None
        locked = False
        prunable = False

    for raw_line in output.splitlines():
        line = raw_line.rstrip("\r\n")
        if not line:
            flush()
            continue
        if line.startswith("worktree "):
            flush()
            current_path = Path(line[len("worktree ") :])
        elif line.startswith("branch "):
            ref = line[len("branch ") :]
            branch = ref[len("refs/heads/") :] if ref.startswith("refs/heads/") else ref
        elif line == "locked" or line.startswith("locked "):
            locked = True
        elif line == "prunable" or line.startswith("prunable "):
            prunable = True
    flush()
    return worktrees


def list_git_worktrees(repo: Path) -> list[WorktreeInfo]:
    proc = subprocess.run(
        ["git", "-C", str(repo), "worktree", "list", "--porcelain"],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"git worktree list failed: {proc.stderr.strip()}")
    return parse_worktree_porcelain(proc.stdout)


def get_open_pr_branches(repo: Path) -> tuple[set[str] | None, str | None]:
    """Return (set_of_branch_names, warning_message) using `gh` if available."""
    if shutil.which("gh") is None:
        return None, "gh CLI not found; open-PR status unavailable"
    proc = subprocess.run(
        ["gh", "pr", "list", "--state", "open", "--json", "headRefName", "--limit", "1000"],
        cwd=str(repo),
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        msg = proc.stderr.strip().splitlines()[0] if proc.stderr.strip() else f"exit {proc.returncode}"
        return None, f"gh pr list failed ({msg}); open-PR status unavailable"
    try:
        items = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        return None, f"gh pr list returned invalid JSON ({exc}); open-PR status unavailable"
    branches = {item["headRefName"] for item in items if isinstance(item, dict) and item.get("headRefName")}
    return branches, None


def inspect_worktree_status(wt_path: Path) -> tuple[bool, str, int]:
    """Return (is_clean, reason, ignored_entry_count) without touching gitdir/index."""
    # --no-optional-locks avoids refreshing gitdir/index and bumping its mtime.
    proc = subprocess.run(
        [
            "git",
            "--no-optional-locks",
            "-C",
            str(wt_path),
            "status",
            "--porcelain",
            "--ignored=matching",
            "--untracked-files=normal",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    if proc.returncode != 0:
        return False, "git status failed", 0
    ignored_count = 0
    for line in proc.stdout.splitlines():
        if line.startswith("!! "):
            ignored_count += 1
        elif line.strip():
            return False, "dirty working tree", ignored_count
    return True, "clean", ignored_count


def worktree_activity_mtime(wt_path: Path) -> float:
    """Estimate last activity timestamp for a worktree from its metadata and files."""
    _, newest_mtime = dir_stats(wt_path)
    # Also inspect the linked worktree's gitdir (HEAD, index, logs/HEAD) if readable.
    git_file = wt_path / ".git"
    if git_file.is_file():
        try:
            text = git_file.read_text(encoding="utf-8", errors="replace").strip()
            if text.startswith("gitdir:"):
                gitdir = Path(text[len("gitdir:") :].strip())
                if not gitdir.is_absolute():
                    gitdir = (wt_path / gitdir).resolve()
                for rel in ("HEAD", "index", "logs/HEAD"):
                    candidate = gitdir / rel
                    try:
                        st = os.lstat(candidate)
                        if st.st_mtime > newest_mtime:
                            newest_mtime = st.st_mtime
                    except OSError:
                        pass
        except OSError:
            pass
    return newest_mtime


def _is_same_or_inside(child: Path, parent: Path) -> bool:
    try:
        child.resolve().relative_to(parent.resolve())
        return True
    except ValueError:
        return False


def scan_worktrees(
    repo: Path,
    min_age_seconds: float,
    open_pr_branches: set[str] | None,
    now: float | None = None,
    cwd: Path | None = None,
) -> list[WorktreeCandidate]:
    """Inspect all git worktrees for repo and classify which are safe to remove."""
    if now is None:
        now = time.time()
    if cwd is None:
        cwd = Path.cwd()

    worktrees = list_git_worktrees(repo)
    candidates: list[WorktreeCandidate] = []
    for wt in worktrees:
        if wt.is_main:
            candidates.append(WorktreeCandidate(wt, 0, None, "skip", "main checkout"))
            continue
        if wt.locked:
            candidates.append(WorktreeCandidate(wt, 0, None, "skip", "locked"))
            continue
        if wt.prunable or not wt.path.exists():
            candidates.append(WorktreeCandidate(wt, 0, None, "skip", "prunable/missing directory"))
            continue
        if _is_same_or_inside(cwd, wt.path) or _is_same_or_inside(repo, wt.path):
            candidates.append(WorktreeCandidate(wt, 0, None, "skip", "current checkout"))
            continue
        if wt.branch is None:
            candidates.append(WorktreeCandidate(wt, 0, None, "skip", "detached HEAD"))
            continue
        if open_pr_branches is not None and wt.branch in open_pr_branches:
            candidates.append(WorktreeCandidate(wt, 0, None, "skip", f"open PR ({wt.branch})"))
            continue

        clean, status_reason, ignored_count = inspect_worktree_status(wt.path)
        if not clean:
            candidates.append(WorktreeCandidate(wt, 0, None, "skip", status_reason))
            continue

        size_bytes, _ = dir_stats(wt.path)
        newest_mtime = worktree_activity_mtime(wt.path)
        age = max(0.0, now - newest_mtime)
        if age < min_age_seconds:
            candidates.append(
                WorktreeCandidate(wt, size_bytes, age, "skip", f"recent ({format_age(age)} old)")
            )
            continue

        detail = f"clean, stale ({format_age(age)} old)"
        if ignored_count > 0:
            noun = "entry" if ignored_count == 1 else "entries"
            detail = f"clean, stale ({format_age(age)} old, +{ignored_count} gitignored {noun})"
        candidates.append(WorktreeCandidate(wt, size_bytes, age, "remove", detail))
    return candidates


def apply_tmp_removals(candidates: list[TmpCandidate], uid: int | None = None) -> tuple[int, int, list[str]]:
    if uid is None:
        uid = os.getuid()
    removed = 0
    reclaimed = 0
    errors: list[str] = []
    for cand in candidates:
        if cand.action != "remove":
            continue
        try:
            st = os.lstat(cand.path)
            if (stat.S_ISLNK(st.st_mode) or not stat.S_ISDIR(st.st_mode) or st.st_uid != uid
                    or holds_git_checkout(cand.path)):
                errors.append(f"{cand.path}: skipped (changed before removal)")
                continue
            shutil.rmtree(cand.path)
            removed += 1
            reclaimed += cand.size_bytes
        except FileNotFoundError:
            pass
        except OSError as exc:
            errors.append(f"{cand.path}: {exc}")
    return removed, reclaimed, errors


def apply_worktree_removals(repo: Path, candidates: list[WorktreeCandidate]) -> tuple[int, int, list[str]]:
    removed = 0
    reclaimed = 0
    errors: list[str] = []
    for cand in candidates:
        if cand.action != "remove":
            continue
        # Never pass --force: git will refuse if the worktree became dirty since scanning.
        # Branch refs are preserved by `git worktree remove`.
        proc = subprocess.run(
            ["git", "-C", str(repo), "worktree", "remove", str(cand.info.path)],
            capture_output=True,
            text=True,
            check=False,
        )
        if proc.returncode != 0:
            errors.append(f"{cand.info.path}: {proc.stderr.strip() or f'exit {proc.returncode}'}")
        else:
            removed += 1
            reclaimed += cand.size_bytes
    return removed, reclaimed, errors


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description=(
            "Safely prune stale /tmp scratch directories and clean, inactive git worktrees. "
            "Detached-HEAD, dirty, locked, recent, and open-PR worktrees are skipped. "
            "Removing a clean worktree preserves its branch ref but deletes gitignored files inside it."
        )
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument(
        "--dry-run",
        action="store_true",
        help="Report what would be removed without deleting anything (default).",
    )
    mode.add_argument(
        "--apply",
        action="store_true",
        help="Actually delete stale scratch directories and remove clean worktrees.",
    )
    parser.add_argument(
        "--min-age-hours",
        type=float,
        default=DEFAULT_MIN_AGE_HOURS,
        help=f"Minimum age in hours before an entry is considered stale (default: {DEFAULT_MIN_AGE_HOURS:g}).",
    )
    parser.add_argument(
        "--tmp-root",
        type=Path,
        default=Path("/tmp"),
        help="Root directory to scan for stale scratch directories (default: /tmp).",
    )
    parser.add_argument(
        "--tmp-pattern",
        action="append",
        dest="tmp_patterns",
        help="Glob pattern under --tmp-root to match (repeatable; default: rpx*, low60.*).",
    )
    parser.add_argument(
        "--repo",
        type=Path,
        default=REPO,
        help=f"Git repository path for worktree cleanup (default: {REPO}).",
    )
    parser.add_argument(
        "--no-tmp",
        action="store_true",
        help="Skip scanning /tmp scratch directories.",
    )
    parser.add_argument(
        "--no-worktrees",
        action="store_true",
        help="Skip scanning git worktrees.",
    )
    parser.add_argument(
        "--skip-gh",
        action="store_true",
        help="Skip querying GitHub CLI for open PR branches.",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if not math.isfinite(args.min_age_hours) or args.min_age_hours < 0:
        parser.error("--min-age-hours must be a finite number >= 0")

    apply_mode = bool(args.apply)
    min_age_seconds = args.min_age_hours * 3600.0
    patterns = tuple(args.tmp_patterns) if args.tmp_patterns else DEFAULT_TMP_PATTERNS
    for pat in patterns:
        if not pat or pat[0] in "*?[/" or "/" in pat:
            parser.error(f"--tmp-pattern {pat!r} must be a single path segment starting with a literal prefix")
    mode_label = "APPLY" if apply_mode else "DRY-RUN"

    print(f"clean-stale ({mode_label}): min-age={args.min_age_hours:g}h")

    total_candidates = 0
    total_bytes = 0
    errors: list[str] = []

    if not args.no_tmp:
        tmp_candidates = scan_tmp_dirs(args.tmp_root, patterns, min_age_seconds)
        print(f"\nScratch directories in {args.tmp_root} (patterns: {', '.join(patterns)}):")
        if not tmp_candidates:
            print("  (none matching)")
        for cand in tmp_candidates:
            tag = "REMOVE" if cand.action == "remove" else "SKIP  "
            size_str = format_bytes(cand.size_bytes) if cand.action == "remove" else "-"
            print(f"  [{tag}] {cand.path} ({size_str}, {cand.reason})")
            if cand.action == "remove":
                total_candidates += 1
                total_bytes += cand.size_bytes
        if apply_mode and any(c.action == "remove" for c in tmp_candidates):
            removed, reclaimed, tmp_errors = apply_tmp_removals(tmp_candidates)
            errors.extend(tmp_errors)
            print(f"  Removed {removed} scratch dir(s), reclaimed ~{format_bytes(reclaimed)}.")

    if not args.no_worktrees:
        open_prs: set[str] | None = None
        gh_warn: str | None = None
        if not args.skip_gh:
            open_prs, gh_warn = get_open_pr_branches(args.repo)
            if gh_warn:
                if apply_mode:
                    print(
                        f"\nError: {gh_warn}; refusing to remove worktrees under --apply "
                        "(re-run with --skip-gh to override).",
                        file=sys.stderr,
                    )
                    return 2
                print(f"\nNote: {gh_warn}")
        try:
            wt_candidates = scan_worktrees(args.repo, min_age_seconds, open_prs)
        except RuntimeError as exc:
            print(f"\nError: {exc}", file=sys.stderr)
            return 2

        print(f"\nGit worktrees for {args.repo}:")
        for cand in wt_candidates:
            tag = "REMOVE" if cand.action == "remove" else "SKIP  "
            branch_label = cand.info.branch or "(detached)"
            size_str = format_bytes(cand.size_bytes) if cand.action == "remove" else "-"
            print(f"  [{tag}] {cand.info.path} [{branch_label}] ({size_str}, {cand.reason})")
            if cand.action == "remove":
                total_candidates += 1
                total_bytes += cand.size_bytes
        if apply_mode and any(c.action == "remove" for c in wt_candidates):
            removed, reclaimed, wt_errors = apply_worktree_removals(args.repo, wt_candidates)
            errors.extend(wt_errors)
            print(f"  Removed {removed} worktree(s), reclaimed ~{format_bytes(reclaimed)} (branch refs preserved).")

    print(f"\nSummary ({mode_label}): {total_candidates} item(s), ~{format_bytes(total_bytes)} estimated.")
    if not apply_mode and total_candidates > 0:
        print("Re-run with --apply to delete the items marked REMOVE.")

    if errors:
        print("\nErrors:", file=sys.stderr)
        for err in errors:
            print(f"  {err}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
