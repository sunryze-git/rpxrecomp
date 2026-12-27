#!/usr/bin/env python3
"""PostToolUse + Stop verification gate for Antigravity and Claude Code.

Tracks whether a verification command succeeded after the latest tracked code edit.
On Stop, blocks completion once if tracked code files were modified without a passing
verification check afterward, or if `git diff --check` reports whitespace errors.
"""

import hashlib
import json
import os
import re
import shlex
import subprocess
import sys

CODE_PATHS = [
    "src",
    "runtime",
    "ui",
    "tests",
    "scripts",
    "Cargo.toml",
    "Cargo.lock",
    "Makefile",
]

ENV_ASSIGN_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*=")


def split_shell_segments(cmd: str) -> list[list[str]]:
    lexer = shlex.shlex(cmd, posix=True, punctuation_chars=";&|()")
    lexer.whitespace_split = True
    try:
        tokens = list(lexer)
    except ValueError:
        return [cmd.split()]

    segments: list[list[str]] = []
    cur: list[str] = []
    for tok in tokens:
        if tok in (";", "&", "&&", "|", "||", "(", ")"):
            if cur:
                segments.append(cur)
                cur = []
        else:
            cur.append(tok)
    if cur:
        segments.append(cur)
    return segments


def is_verify_command(cmd: str) -> bool:
    for seg in split_shell_segments(cmd):
        i = 0
        while i < len(seg) and (ENV_ASSIGN_RE.match(seg[i]) or seg[i] == "env"):
            i += 1
        if i >= len(seg):
            continue
        head = os.path.basename(seg[i])
        rest = seg[i + 1 :]
        if head == "cargo" and rest and rest[0] in ("test", "clippy"):
            return True
        if head == "make":
            for tok in rest:
                if tok in ("test", "test-core", "test-ui") or tok.startswith("check-"):
                    return True
        if head in ("sh", "bash") and rest and rest[0].endswith("scripts/check.sh"):
            return True
        if seg[i].endswith("scripts/check.sh"):
            return True
    return False


def git_root(cwd: str) -> str | None:
    res = subprocess.run(
        ["git", "-C", cwd, "rev-parse", "--show-toplevel"],
        capture_output=True,
        text=True,
    )
    if res.returncode != 0:
        return None
    return res.stdout.strip()


def state_path(repo_root: str, session_id: str) -> str:
    key = hashlib.sha256(f"{repo_root}:{session_id}".encode()).hexdigest()[:16]
    base = os.environ.get("XDG_STATE_HOME") or os.path.join(os.path.expanduser("~"), ".local", "state")
    state_dir = os.path.join(base, "rpxrecomp")
    os.makedirs(state_dir, mode=0o700, exist_ok=True)
    return os.path.join(state_dir, f"verify-gate-{key}.json")


def code_fingerprint(repo_root: str) -> str:
    h = hashlib.sha256()
    has_changes = False
    for args in (
        ["git", "-C", repo_root, "status", "--porcelain", "--", *CODE_PATHS],
        ["git", "-C", repo_root, "diff", "--", *CODE_PATHS],
        ["git", "-C", repo_root, "diff", "--cached", "--", *CODE_PATHS],
    ):
        res = subprocess.run(args, capture_output=True)
        if res.returncode == 0 and res.stdout:
            has_changes = True
            h.update(res.stdout)
            h.update(b"\0")

    untracked = subprocess.run(
        ["git", "-C", repo_root, "ls-files", "--others", "--exclude-standard", "--", *CODE_PATHS],
        capture_output=True,
        text=True,
    )
    if untracked.returncode == 0:
        for rel in sorted(untracked.stdout.splitlines()):
            full = os.path.join(repo_root, rel)
            if os.path.isfile(full):
                has_changes = True
                h.update(rel.encode("utf-8", errors="replace"))
                h.update(b"\0")
                try:
                    with open(full, "rb") as fh:
                        h.update(fh.read())
                except OSError:
                    pass
                h.update(b"\0")

    return h.hexdigest() if has_changes else ""


def diff_whitespace_error(repo_root: str) -> str | None:
    for args in (
        ["git", "-C", repo_root, "diff", "--check"],
        ["git", "-C", repo_root, "diff", "--cached", "--check"],
    ):
        res = subprocess.run(args, capture_output=True, text=True)
        if res.returncode != 0:
            detail = (res.stdout or res.stderr).strip()
            return "\n".join(detail.splitlines()[:6])
    return None


def handle_post_tool(payload: dict, is_agy: bool, repo_root: str, session_id: str) -> None:
    if is_agy:
        tc = payload.get("toolCall") or {}
        tool_name = tc.get("name", "")
        args = tc.get("args") or {}
        cmd = args.get("CommandLine", "")
        failed = bool(payload.get("error"))
    else:
        tool_name = payload.get("tool_name", "")
        args = payload.get("tool_input") or {}
        cmd = args.get("command", "")
        resp = payload.get("tool_response") or {}
        if isinstance(resp, dict):
            failed = (
                bool(resp.get("is_error"))
                or bool(resp.get("interrupted"))
                or resp.get("exit_code", 0) not in (0, None)
            )
        else:
            failed = False

    if tool_name in ("run_command", "Bash") and not failed and is_verify_command(cmd):
        fp = code_fingerprint(repo_root)
        path = state_path(repo_root, session_id)
        try:
            with open(path, "w", encoding="utf-8") as fh:
                json.dump({"verified_fingerprint": fp, "command": cmd}, fh)
        except OSError:
            pass

    if is_agy:
        print("{}")
    sys.exit(0)


def handle_stop(payload: dict, is_agy: bool, repo_root: str, session_id: str) -> None:
    if is_agy:
        if payload.get("continuationActive"):
            print("{}")
            sys.exit(0)
        term = payload.get("terminationReason", "")
        if term and term != "NO_TOOL_CALL":
            print("{}")
            sys.exit(0)
    else:
        if payload.get("stop_hook_active"):
            sys.exit(0)

    ws_err = diff_whitespace_error(repo_root)
    if ws_err:
        reason = f"`git diff --check` reported whitespace or conflict-marker errors:\n{ws_err}\nFix them before finishing."
        if is_agy:
            print(json.dumps({"decision": "continue", "reason": reason}))
        else:
            print(json.dumps({"decision": "block", "reason": reason}))
        sys.exit(0)

    fp = code_fingerprint(repo_root)
    if not fp:
        if is_agy:
            print("{}")
        sys.exit(0)

    verified_fp = ""
    path = state_path(repo_root, session_id)
    try:
        with open(path, "r", encoding="utf-8") as fh:
            verified_fp = json.load(fh).get("verified_fingerprint", "")
    except (OSError, json.JSONDecodeError, AttributeError):
        verified_fp = ""

    if fp != verified_fp:
        reason = (
            "Tracked code files were modified without a passing verification check afterward. "
            "Run the relevant check (for example `cargo test --locked` or `make test-core`) before finishing."
        )
        if is_agy:
            print(json.dumps({"decision": "continue", "reason": reason}))
        else:
            print(json.dumps({"decision": "block", "reason": reason}))
        sys.exit(0)

    if is_agy:
        print("{}")
    sys.exit(0)


def main() -> None:
    raw = sys.stdin.read()
    if not raw.strip():
        sys.exit(0)
    try:
        payload = json.loads(raw)
    except json.JSONDecodeError:
        sys.exit(0)

    is_agy = "hookEventName" in payload or "toolCall" in payload or "terminationReason" in payload
    event = payload.get("hookEventName") or payload.get("hook_event_name") or ""
    cwd = payload.get("cwd") or (payload.get("workspacePaths") or [os.getcwd()])[0]
    session_id = payload.get("conversationId") or payload.get("session_id") or "default"

    repo_root = git_root(cwd)
    if not repo_root:
        if is_agy:
            print("{}")
        sys.exit(0)

    if event == "PostToolUse":
        handle_post_tool(payload, is_agy, repo_root, session_id)
    elif event == "Stop":
        handle_stop(payload, is_agy, repo_root, session_id)
    else:
        if is_agy:
            print("{}")
        sys.exit(0)


if __name__ == "__main__":
    main()
