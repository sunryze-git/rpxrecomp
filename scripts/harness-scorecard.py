#!/usr/bin/env python3
"""Lightweight repository and local harness health scorecard.

Stdlib-only Python 3 script reporting:
- Merged commits and PR references in the last N days on origin/main (or HEAD)
- Current git worktree counts (total, clean, dirty, detached)
- /tmp filesystem usage (% used, free GiB) and stale rpx* directory count
- ccache / sccache hit rates when installed and readable (n/a otherwise)
"""

from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
from typing import Any


PR_REF_RE = re.compile(r"(?:Merge pull request #(\d+)|\(#(\d+)\))")
CCACHE_V4_HITS_RE = re.compile(r"^\s*Hits:\s*(\d+)\s*/\s*(\d+)\b", re.MULTILINE)
CCACHE_V3_DIRECT_RE = re.compile(r"^\s*cache hit \(direct\)\s+(\d+)\b", re.MULTILINE)
CCACHE_V3_PREPROC_RE = re.compile(
    r"^\s*cache hit \(preprocessed\)\s+(\d+)\b", re.MULTILINE
)
CCACHE_V3_MISS_RE = re.compile(r"^\s*cache miss\s+(\d+)\b", re.MULTILINE)
SCCACHE_HITS_RE = re.compile(r"^\s*Cache hits\s+(\d+)\s*$", re.MULTILINE)
SCCACHE_MISSES_RE = re.compile(r"^\s*Cache misses\s+(\d+)\s*$", re.MULTILINE)
SCCACHE_RATE_RE = re.compile(
    r"^\s*Cache hits rate\s+([0-9]+(?:\.[0-9]+)?)\s*%", re.MULTILINE
)


def run_cmd(
    args: list[str], cwd: Path | None = None, timeout: float = 5.0
) -> subprocess.CompletedProcess[str] | None:
    try:
        return subprocess.run(
            args,
            cwd=str(cwd) if cwd is not None else None,
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    except (OSError, subprocess.TimeoutExpired):
        return None


def resolve_git_ref(repo: Path, requested_ref: str | None) -> str:
    if requested_ref:
        return requested_ref
    probe = run_cmd(["git", "rev-parse", "--verify", "--quiet", "origin/main"], cwd=repo)
    if probe is not None and probe.returncode == 0:
        return "origin/main"
    return "HEAD"


def parse_git_log(log_output: str) -> dict[str, int]:
    commits = 0
    merge_commits = 0
    pr_numbers: set[str] = set()

    for line in log_output.splitlines():
        if not line.strip():
            continue
        parts = line.split("\x1f", 2)
        if len(parts) < 3:
            continue
        _sha, parents, subject = parts
        commits += 1
        if len(parents.split()) >= 2:
            merge_commits += 1
        for match in PR_REF_RE.finditer(subject):
            pr_num = match.group(1) or match.group(2)
            if pr_num:
                pr_numbers.add(pr_num)

    return {
        "commits": commits,
        "merge_commits": merge_commits,
        "prs": len(pr_numbers),
    }


def collect_git_activity(
    repo: Path, days: int, requested_ref: str | None = None, now: float | None = None
) -> dict[str, Any]:
    ref = resolve_git_ref(repo, requested_ref)
    current_time = time.time() if now is None else now
    cutoff_ts = max(0.0, current_time - days * 86400)
    cutoff = datetime.fromtimestamp(cutoff_ts, tz=timezone.utc).strftime(
        "%Y-%m-%dT%H:%M:%SZ"
    )

    proc = run_cmd(
        [
            "git",
            "log",
            "--first-parent",
            f"--since={cutoff}",
            "--format=%H%x1f%P%x1f%s",
            ref,
        ],
        cwd=repo,
    )
    if proc is None or proc.returncode != 0:
        return {
            "ref": ref,
            "days": days,
            "available": False,
            "commits": 0,
            "merge_commits": 0,
            "prs": 0,
        }

    counts = parse_git_log(proc.stdout)
    return {
        "ref": ref,
        "days": days,
        "available": True,
        **counts,
    }


def parse_worktree_porcelain(output: str) -> list[dict[str, Any]]:
    worktrees: list[dict[str, Any]] = []
    current: dict[str, Any] | None = None

    for raw_line in output.splitlines():
        line = raw_line.strip()
        if not line:
            if current is not None:
                worktrees.append(current)
                current = None
            continue
        if line.startswith("worktree "):
            if current is not None:
                worktrees.append(current)
            current = {
                "path": line[len("worktree ") :],
                "detached": False,
                "bare": False,
                "prunable": False,
            }
        elif current is not None:
            if line == "detached":
                current["detached"] = True
            elif line == "bare":
                current["bare"] = True
            elif line == "prunable" or line.startswith("prunable "):
                current["prunable"] = True

    if current is not None:
        worktrees.append(current)

    return worktrees


def collect_worktrees(repo: Path) -> dict[str, Any]:
    proc = run_cmd(["git", "worktree", "list", "--porcelain"], cwd=repo)
    if proc is None or proc.returncode != 0:
        return {
            "available": False,
            "total": 0,
            "clean": 0,
            "dirty": 0,
            "detached": 0,
            "missing": 0,
        }

    entries = parse_worktree_porcelain(proc.stdout)
    total = 0
    clean = 0
    dirty = 0
    detached = 0
    missing = 0

    for entry in entries:
        if entry["bare"]:
            continue
        total += 1
        if entry["detached"]:
            detached += 1
        wt_path = Path(entry["path"])
        if entry["prunable"] or not wt_path.is_dir():
            missing += 1
            continue
        status = run_cmd(["git", "-C", str(wt_path), "status", "--porcelain"])
        if status is None or status.returncode != 0:
            missing += 1
        elif status.stdout.strip():
            dirty += 1
        else:
            clean += 1

    return {
        "available": True,
        "total": total,
        "clean": clean,
        "dirty": dirty,
        "detached": detached,
        "missing": missing,
    }


def collect_tmp_health(
    tmp_dir: Path, stale_hours: float = 24.0, now: float | None = None
) -> dict[str, Any]:
    current_time = time.time() if now is None else now
    stale_cutoff = current_time - stale_hours * 3600.0

    try:
        usage = shutil.disk_usage(tmp_dir)
    except OSError:
        return {
            "path": str(tmp_dir),
            "available": False,
            "used_percent": None,
            "free_gib": None,
            "stale_hours": stale_hours,
            "rpx_dirs_total": 0,
            "rpx_dirs_stale": 0,
        }

    used_percent = round((usage.used / usage.total) * 100.0, 1) if usage.total > 0 else 0.0
    free_gib = round(usage.free / (1024**3), 2)

    rpx_total = 0
    rpx_stale = 0
    try:
        with os.scandir(tmp_dir) as entries:
            for entry in entries:
                if not entry.name.startswith("rpx"):
                    continue
                try:
                    if not entry.is_dir(follow_symlinks=False):
                        continue
                    mtime = entry.stat(follow_symlinks=False).st_mtime
                except OSError:
                    continue
                rpx_total += 1
                if mtime <= stale_cutoff:
                    rpx_stale += 1
    except OSError:
        pass

    return {
        "path": str(tmp_dir),
        "available": True,
        "used_percent": used_percent,
        "free_gib": free_gib,
        "stale_hours": stale_hours,
        "rpx_dirs_total": rpx_total,
        "rpx_dirs_stale": rpx_stale,
    }


def _build_cache_result(
    hits: int | None, misses: int | None, rate_override: float | None = None
) -> dict[str, Any]:
    if hits is not None and misses is not None:
        total = hits + misses
        rate = round((hits / total) * 100.0, 1) if total > 0 else None
        return {
            "available": True,
            "hits": hits,
            "misses": misses,
            "hit_rate_percent": rate,
        }
    if rate_override is not None:
        return {
            "available": True,
            "hits": hits,
            "misses": misses,
            "hit_rate_percent": round(rate_override, 1),
        }
    return {
        "available": False,
        "hits": None,
        "misses": None,
        "hit_rate_percent": None,
    }


def parse_ccache_stats(output: str) -> dict[str, Any]:
    # ccache 4.x --print-stats (tab-separated key/value pairs)
    kv: dict[str, int] = {}
    for line in output.splitlines():
        parts = line.split("\t")
        if len(parts) == 2 and parts[1].strip().isdigit():
            kv[parts[0].strip()] = int(parts[1].strip())

    if "cache_miss" in kv and (
        "direct_cache_hit" in kv or "preprocessed_cache_hit" in kv
    ):
        hits = kv.get("direct_cache_hit", 0) + kv.get("preprocessed_cache_hit", 0)
        misses = kv.get("cache_miss", 0)
        return _build_cache_result(hits, misses)

    # ccache 4.x -s summary line: "Hits: 120 / 200 (60.00 %)"
    v4_match = CCACHE_V4_HITS_RE.search(output)
    if v4_match:
        hits = int(v4_match.group(1))
        total = int(v4_match.group(2))
        misses = max(0, total - hits)
        return _build_cache_result(hits, misses)

    # ccache 3.x -s lines
    direct = CCACHE_V3_DIRECT_RE.search(output)
    preproc = CCACHE_V3_PREPROC_RE.search(output)
    miss = CCACHE_V3_MISS_RE.search(output)
    if miss and (direct or preproc):
        hits = (int(direct.group(1)) if direct else 0) + (
            int(preproc.group(1)) if preproc else 0
        )
        return _build_cache_result(hits, int(miss.group(1)))

    return _build_cache_result(None, None)


def parse_sccache_stats(output: str) -> dict[str, Any]:
    stripped = output.strip()
    if stripped.startswith("{"):
        try:
            payload = json.loads(stripped)
        except json.JSONDecodeError:
            payload = None
        if isinstance(payload, dict):
            stats = payload.get("stats", payload)
            if isinstance(stats, dict):
                hits_obj = stats.get("cache_hits")
                misses_obj = stats.get("cache_misses")
                hits_counts = (
                    hits_obj.get("counts") if isinstance(hits_obj, dict) else None
                )
                misses_counts = (
                    misses_obj.get("counts") if isinstance(misses_obj, dict) else None
                )
                if isinstance(hits_counts, dict) and isinstance(misses_counts, dict):
                    hits = sum(
                        int(v)
                        for v in hits_counts.values()
                        if isinstance(v, (int, float)) and not isinstance(v, bool)
                    )
                    misses = sum(
                        int(v)
                        for v in misses_counts.values()
                        if isinstance(v, (int, float)) and not isinstance(v, bool)
                    )
                    return _build_cache_result(hits, misses)

    hits_match = SCCACHE_HITS_RE.search(output)
    misses_match = SCCACHE_MISSES_RE.search(output)
    if hits_match and misses_match:
        return _build_cache_result(int(hits_match.group(1)), int(misses_match.group(1)))

    rate_match = SCCACHE_RATE_RE.search(output)
    if rate_match:
        return _build_cache_result(None, None, rate_override=float(rate_match.group(1)))

    return _build_cache_result(None, None)


def collect_ccache() -> dict[str, Any]:
    binary = shutil.which("ccache")
    if not binary:
        return _build_cache_result(None, None)

    for cmd in ([binary, "--print-stats"], [binary, "-s"]):
        proc = run_cmd(cmd)
        if proc is not None and proc.returncode == 0:
            parsed = parse_ccache_stats(proc.stdout)
            if parsed["available"]:
                return parsed

    return _build_cache_result(None, None)


def collect_sccache() -> dict[str, Any]:
    binary = shutil.which("sccache")
    if not binary:
        return _build_cache_result(None, None)

    for cmd in (
        [binary, "--show-stats", "--stats-format", "json"],
        [binary, "--show-stats"],
    ):
        proc = run_cmd(cmd)
        if proc is not None and proc.returncode == 0:
            parsed = parse_sccache_stats(proc.stdout)
            if parsed["available"]:
                return parsed

    return _build_cache_result(None, None)


def collect_scorecard(
    repo: Path,
    days: int = 7,
    requested_ref: str | None = None,
    tmp_dir: Path = Path("/tmp"),
    stale_hours: float = 24.0,
    now: float | None = None,
) -> dict[str, Any]:
    return {
        "git_activity": collect_git_activity(
            repo, days=days, requested_ref=requested_ref, now=now
        ),
        "worktrees": collect_worktrees(repo),
        "tmp": collect_tmp_health(tmp_dir, stale_hours=stale_hours, now=now),
        "build_cache": {
            "ccache": collect_ccache(),
            "sccache": collect_sccache(),
        },
    }


def _format_cache(entry: dict[str, Any]) -> str:
    if not entry.get("available"):
        return "n/a"
    rate = entry.get("hit_rate_percent")
    hits = entry.get("hits")
    misses = entry.get("misses")
    if rate is None:
        return "n/a (0 hits, 0 misses)"
    if hits is not None and misses is not None:
        return f"{rate:.1f}% ({hits} hits / {hits + misses} total)"
    return f"{rate:.1f}%"


def format_report(data: dict[str, Any]) -> str:
    git_act = data["git_activity"]
    wt = data["worktrees"]
    tmp = data["tmp"]
    cache = data["build_cache"]

    lines = ["Harness Health Scorecard"]

    if git_act["available"]:
        lines.append(
            f"  Merged ({git_act['ref']}, last {git_act['days']}d): "
            f"{git_act['commits']} commits, {git_act['prs']} PR refs, "
            f"{git_act['merge_commits']} merges"
        )
    else:
        lines.append(
            f"  Merged ({git_act['ref']}, last {git_act['days']}d): n/a"
        )

    if wt["available"]:
        wt_line = (
            f"  Worktrees: {wt['total']} total "
            f"({wt['clean']} clean, {wt['dirty']} dirty, {wt['detached']} detached"
        )
        if wt["missing"]:
            wt_line += f", {wt['missing']} missing"
        wt_line += ")"
        lines.append(wt_line)
    else:
        lines.append("  Worktrees: n/a")

    if tmp["available"]:
        lines.append(
            f"  Tmp ({tmp['path']}): {tmp['used_percent']:.1f}% used, "
            f"{tmp['free_gib']:.2f} GiB free, "
            f"{tmp['rpx_dirs_stale']} stale rpx* dirs "
            f"(of {tmp['rpx_dirs_total']}, >={tmp['stale_hours']:g}h)"
        )
    else:
        lines.append(f"  Tmp ({tmp['path']}): n/a")

    lines.append(f"  ccache: {_format_cache(cache['ccache'])}")
    lines.append(f"  sccache: {_format_cache(cache['sccache'])}")

    return "\n".join(lines)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    default_repo = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(
        description="Report lightweight repository and local harness health metrics."
    )
    parser.add_argument(
        "--days",
        type=int,
        default=7,
        help="Lookback window in days for merged commits/PRs (default: 7).",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Emit machine-readable JSON output.",
    )
    parser.add_argument(
        "--repo",
        type=Path,
        default=default_repo,
        help="Git repository path (default: repo root).",
    )
    parser.add_argument(
        "--ref",
        default=None,
        help="Git ref to inspect (default: origin/main if present, else HEAD).",
    )
    parser.add_argument(
        "--tmp-dir",
        type=Path,
        default=Path("/tmp"),
        help="Temporary directory to inspect (default: /tmp).",
    )
    parser.add_argument(
        "--stale-hours",
        type=float,
        default=24.0,
        help="Age threshold in hours for stale rpx* directories (default: 24).",
    )
    args = parser.parse_args(argv)
    if args.days < 1:
        parser.error("--days must be at least 1")
    if not math.isfinite(args.stale_hours) or args.stale_hours < 0:
        parser.error("--stale-hours must be a finite non-negative number")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    data = collect_scorecard(
        repo=args.repo,
        days=args.days,
        requested_ref=args.ref,
        tmp_dir=args.tmp_dir,
        stale_hours=args.stale_hours,
    )
    if args.json:
        print(json.dumps(data, indent=2, sort_keys=True))
    else:
        print(format_report(data))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
