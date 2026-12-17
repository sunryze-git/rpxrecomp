#!/usr/bin/env python3
"""PreToolUse hook for Antigravity and Claude Code.

Blocks edits and commits that touch console-private artifacts, leak private keys,
fail `git diff --check`, or commit directly to `main`.
"""

import json
import os
import re
import shlex
import subprocess
import sys

PRIVATE_ROOT_DIRS = {
    "dumps",
    "storage_mlc01",
    "storage_slc01",
    "nand",
    "bundles",
}

PRIVATE_BASENAMES = {
    "otp.bin",
    "seeprom.bin",
    "fw.img",
    "fw-body.bin",
    "title.tik",
    "title.tmd",
    "keys.txt",
    "prod.keys",
    "title.keys",
}

PRIVATE_EXTENSIONS = {
    ".rpx",
    ".rpl",
    ".wud",
    ".wux",
    ".wua",
    ".tik",
    ".tmd",
    ".h3",
}

PRIVATE_KEY_RE = re.compile(r"-----BEGIN " + r"[A-Z0-9 ]*PRIVATE KEY-----")
ENV_ASSIGN_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*=")


def allow(is_agy: bool) -> None:
    if is_agy:
        print(json.dumps({"decision": "allow"}))
    sys.exit(0)


def deny(is_agy: bool, reason: str) -> None:
    if is_agy:
        print(json.dumps({"decision": "deny", "reason": reason}))
        sys.exit(0)
    print(reason, file=sys.stderr)
    sys.exit(2)


def git_root(cwd: str) -> str:
    res = subprocess.run(
        ["git", "-C", cwd, "rev-parse", "--show-toplevel"],
        capture_output=True,
        text=True,
    )
    if res.returncode == 0:
        return res.stdout.strip()
    return os.path.abspath(cwd)


def git_common_dir(path: str) -> str | None:
    res = subprocess.run(
        ["git", "-C", path, "rev-parse", "--path-format=absolute", "--git-common-dir"],
        capture_output=True,
        text=True,
    )
    if res.returncode != 0:
        return None
    return os.path.realpath(res.stdout.strip())


HOOK_REPO = git_common_dir(os.path.dirname(os.path.abspath(__file__)))


def in_hook_repo(path: str) -> bool:
    """Git checks apply only to this repository and its worktrees."""
    if HOOK_REPO is None:
        return True
    return git_common_dir(path) == HOOK_REPO


def resolve_dir(d: str, base: str) -> str:
    d = os.path.expanduser(d)
    return d if os.path.isabs(d) else os.path.join(base, d)


def is_console_private_path(raw_path: str, base_dir: str, repo_root: str) -> str | None:
    if not raw_path:
        return None
    norm = raw_path.replace("\\", "/").strip()
    if not norm or norm.startswith("-"):
        return None

    abs_path = os.path.normpath(norm if os.path.isabs(norm) else os.path.join(base_dir, norm))
    abs_root = os.path.normpath(repo_root)
    try:
        rel = os.path.relpath(abs_path, abs_root).replace("\\", "/")
    except ValueError:
        rel = abs_path
    inside_repo = rel != ".." and not rel.startswith("../") and not os.path.isabs(rel)

    base = os.path.basename(abs_path).lower()
    if base in PRIVATE_BASENAMES:
        return f"File '{raw_path}' is a console-private artifact ({base})."

    if not inside_repo:
        return None

    parts = [p for p in rel.split("/") if p and p != "."]
    if parts and parts[0].lower() in PRIVATE_ROOT_DIRS:
        return f"Path '{raw_path}' is inside console-private directory '{parts[0]}/'."

    _, ext = os.path.splitext(base)
    if ext in PRIVATE_EXTENSIONS:
        return f"File '{raw_path}' has a console-private extension ({ext})."

    return None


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


def parse_git_invocation(seg: list[str], default_cwd: str) -> tuple[str, list[str], str] | None:
    i = 0
    while i < len(seg) and (ENV_ASSIGN_RE.match(seg[i]) or seg[i] == "env"):
        i += 1
    if i >= len(seg) or os.path.basename(seg[i]) != "git":
        return None
    i += 1
    target_cwd = default_cwd
    # Parse global git options before the subcommand.
    while i < len(seg) and seg[i].startswith("-"):
        opt = seg[i]
        if opt == "-C" and i + 1 < len(seg):
            target_cwd = resolve_dir(seg[i + 1], target_cwd)
            i += 2
        elif opt.startswith("-C") and len(opt) > 2:
            target_cwd = resolve_dir(opt[2:], target_cwd)
            i += 1
        elif opt in ("-c", "--git-dir", "--work-tree", "--namespace") and i + 1 < len(seg):
            i += 2
        else:
            i += 1
    if i >= len(seg):
        return None
    return seg[i], seg[i + 1 :], target_cwd


def has_commit_all_flag(commit_args: list[str]) -> bool:
    i = 0
    while i < len(commit_args):
        tok = commit_args[i]
        if tok == "--":
            break
        if tok in ("-m", "-F", "-C", "-c", "--message", "--file", "--author", "--date"):
            i += 2
            continue
        if tok == "--all":
            return True
        if tok.startswith("-") and not tok.startswith("--") and "a" in tok[1:]:
            return True
        i += 1
    return False


def check_diff_for_secrets_and_ws(root: str, cached: bool, label: str) -> str | None:
    base_cmd = ["git", "-C", root, "diff"]
    if cached:
        base_cmd.append("--cached")

    names = subprocess.run(
        [*base_cmd, "--name-only", "--diff-filter=ACMR"],
        capture_output=True,
        text=True,
    )
    if names.returncode == 0:
        for path in names.stdout.splitlines():
            hit = is_console_private_path(path, root, root)
            if hit:
                return f"Blocked {label}: {hit} Keep console files out of commits per CONTRIBUTING.md."

    ws = subprocess.run([*base_cmd, "--check"], capture_output=True, text=True)
    if ws.returncode != 0:
        detail = (ws.stdout or ws.stderr).strip()
        first_lines = "\n".join(detail.splitlines()[:8])
        return f"Blocked {label}: `git diff{' --cached' if cached else ''} --check` found whitespace or conflict-marker errors:\n{first_lines}"

    patch = subprocess.run(
        [*base_cmd, "-U0"],
        capture_output=True,
        text=True,
        errors="replace",
    )
    if patch.returncode == 0:
        for line in patch.stdout.splitlines():
            if line.startswith("+") and not line.startswith("+++"):
                if PRIVATE_KEY_RE.search(line):
                    return f"Blocked {label}: diff contains a private key block."
    return None


def check_git_commit(commit_args: list[str], target_cwd: str) -> str | None:
    root = git_root(target_cwd)

    branch = subprocess.run(
        ["git", "-C", root, "symbolic-ref", "--short", "HEAD"],
        capture_output=True,
        text=True,
    )
    if branch.returncode == 0 and branch.stdout.strip() == "main":
        return "Blocked commit directly to 'main'. Create a topic branch off origin/main per AGENTS.md."

    err = check_diff_for_secrets_and_ws(root, cached=True, label="commit")
    if err:
        return err

    if has_commit_all_flag(commit_args):
        err = check_diff_for_secrets_and_ws(root, cached=False, label="commit -a")
        if err:
            return err

    return None


def main() -> None:
    raw = sys.stdin.read()
    if not raw.strip():
        sys.exit(0)
    try:
        payload = json.loads(raw)
    except json.JSONDecodeError:
        sys.exit(0)

    is_agy = "hookEventName" in payload or "toolCall" in payload
    cwd = payload.get("cwd") or (payload.get("workspacePaths") or [os.getcwd()])[0]

    if is_agy:
        tc = payload.get("toolCall") or {}
        tool_name = tc.get("name", "")
        args = tc.get("args") or {}
    else:
        tool_name = payload.get("tool_name", "")
        args = payload.get("tool_input") or {}

    if tool_name in ("write_file", "edit_file", "Write", "Edit"):
        root = git_root(cwd)
        file_path = args.get("Path") or args.get("file_path") or ""
        hit = is_console_private_path(file_path, cwd, root)
        if hit:
            deny(is_agy, f"Blocked edit: {hit} Keep console files out of the repo per CONTRIBUTING.md.")

        texts = []
        for key in ("Content", "Replacement", "content", "new_string"):
            val = args.get(key)
            if isinstance(val, str):
                texts.append(val)
        edits = args.get("Edits")
        if isinstance(edits, list):
            for item in edits:
                if isinstance(item, dict) and isinstance(item.get("Replacement"), str):
                    texts.append(item["Replacement"])
        for txt in texts:
            if PRIVATE_KEY_RE.search(txt):
                deny(is_agy, "Blocked edit: content contains a private key block.")

        allow(is_agy)

    if tool_name in ("run_command", "Bash"):
        cmd = args.get("CommandLine") or args.get("command") or ""
        for seg in split_shell_segments(cmd):
            # Follow `cd` so `cd other-repo && git commit` is judged in other-repo.
            # A target that can't be resolved statically keeps the current directory.
            if seg[0] == "cd":
                arg = seg[1] if len(seg) > 1 else "~"
                if not arg.startswith(("$", "-")):
                    cwd = resolve_dir(arg, cwd)
                continue
            parsed = parse_git_invocation(seg, cwd)
            if not parsed:
                continue
            subcmd, subargs, target_cwd = parsed
            if not in_hook_repo(target_cwd):
                continue
            if subcmd == "add":
                root = git_root(target_cwd)
                for tok in subargs:
                    if tok == "--" or tok.startswith("-"):
                        continue
                    hit = is_console_private_path(tok, target_cwd, root)
                    if hit:
                        deny(is_agy, f"Blocked git add: {hit} Keep console files out of commits per CONTRIBUTING.md.")
            elif subcmd == "commit":
                err = check_git_commit(subargs, target_cwd)
                if err:
                    deny(is_agy, err)

        allow(is_agy)

    allow(is_agy)


if __name__ == "__main__":
    main()
