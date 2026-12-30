#!/usr/bin/env python3
"""PreToolUse hook for Antigravity and Claude Code.

Blocks edits and commits that touch console-private artifacts, leak private keys,
fail `git diff --check`, or commit directly to `main`. Also blocks starting a title
outside the test bench.
"""

import ast
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import warnings

PRIVATE_ROOT_DIRS = {"dumps", "storage_mlc01", "storage_slc01", "nand", "bundles"}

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

PRIVATE_EXTENSIONS = {".rpx", ".rpl", ".wud", ".wux", ".wua", ".tik", ".tmd", ".h3"}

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
    res = subprocess.run(["git", "-C", cwd, "rev-parse", "--show-toplevel"], capture_output=True, text=True)
    if res.returncode == 0:
        return res.stdout.strip()
    return os.path.abspath(cwd)


def git_common_dir(path: str) -> str | None:
    res = subprocess.run(
        ["git", "-C", path, "rev-parse", "--path-format=absolute", "--git-common-dir"], capture_output=True, text=True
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

    names = subprocess.run([*base_cmd, "--name-only", "--diff-filter=ACMR"], capture_output=True, text=True)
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

    patch = subprocess.run([*base_cmd, "-U0"], capture_output=True, text=True, errors="replace")
    if patch.returncode == 0:
        for line in patch.stdout.splitlines():
            if line.startswith("+") and not line.startswith("+++"):
                if PRIVATE_KEY_RE.search(line):
                    return f"Blocked {label}: diff contains a private key block."
    return None


def check_git_commit(commit_args: list[str], target_cwd: str) -> str | None:
    root = git_root(target_cwd)

    branch = subprocess.run(["git", "-C", root, "symbolic-ref", "--short", "HEAD"], capture_output=True, text=True)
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


# Commands that start the program named later on their command line.
WRAPPERS = {
    "env",
    "timeout",
    "nice",
    "ionice",
    "taskset",
    "nohup",
    "time",
    "setsid",
    "stdbuf",
    "exec",
    "strace",
    "ltrace",
    "flock",
    "gamescope",
    "dbus-run-session",
    "bwrap",
    "devrun",
    "heavy",
    "timed",
    "shell.sh",
    "do",
    "then",
    "else",
    "!",
    "{",
    "chrt",
    "systemd-run",
}
INTERPRETERS = {"python", "python3", "bash", "sh", "zsh"}
# Settings that a title run needs, unlike a program that only mentions cafe.
WINDOWLESS_RE = re.compile(r"\b(?:RECOMP_COLDBOOT_TITLE=|SDL_VIDEO_?DRIVER=offscreen)")
LAUNCH_SETTING_RE = re.compile(r"\bRECOMP_(?:NAND|GX2_SHOT|LATTE_FRAME_STATS|COLDBOOT_TITLE)\b")
STARTS_PROCESS_RE = re.compile(
    r"run|Popen|call|check_call|check_output|system|(?:exec|spawn)[lv]\w*|create_subprocess_\w+"
)
HEREDOC_RE = re.compile(r"^([^\n]*?)<<(-?)[ \t]*(['\"]?)(\w+)\3([^\n]*)\n(.*?)^(?(2)\t*)\4$", re.S | re.M)


def simple_commands(text: str, loose: bool = False) -> list[list[str]]:
    """Commands as words, one per line or separator. Comments and here documents must be gone.

    With `loose`, a line with an open quote is split at spaces instead of dropped."""

    def split(part: str) -> list[list[str]]:
        lexer = shlex.shlex(part, posix=True, punctuation_chars=";&|()\n")
        lexer.whitespace, lexer.whitespace_split, lexer.commenters = " \t\r", True, ""
        commands: list[list[str]] = [[]]
        for token in lexer:
            if token and not token.strip(";&|()\n"):
                commands.append([])
            else:
                commands[-1].append(token)
        return [c for c in commands if c]

    try:
        return split(text)
    except ValueError:
        commands = []
        for line in text.splitlines():
            try:
                commands += split(line)
            except ValueError:
                if loose:
                    commands.append(line.split())
        return commands


def shell_segments(command: str) -> list[list[str]]:
    """The commands of a shell command, without here documents and whole-line comments."""
    command = HEREDOC_RE.sub(lambda match: match[1] + match[5], command.replace("\\\n", " "))
    return simple_commands(re.sub(r"(?m)^[ \t]*#.*$", "", command), loose=True)


def runs_title(words: list[str]) -> bool:
    """Whether the words after a program name a title, rather than an option or a redirection."""
    skip = False
    for word in words:
        if skip:
            skip = False
        elif re.search(r"[<>]", word):
            skip = word.endswith((">", "<"))
        elif word == "--boot" or not word.startswith("-"):
            return True
    return False


def wraps(words: list[str], i: int) -> bool:
    """Whether the program at this place starts one that is named after it."""
    name = os.path.basename(words[i])
    return (
        name in WRAPPERS
        or name == "gdb"
        and "--args" in words
        or name == "perf"
        and words[i + 1 : i + 2] in (["record"], ["stat"], ["trace"])
    )


def known_script(path: str) -> bool:
    folder, name = os.path.split(path)
    if in_hook_repo(folder):
        return (
            subprocess.run(["git", "-C", folder, "ls-files", "--error-unmatch", name], capture_output=True).returncode
            == 0
        )
    # A separate clone's index cannot vouch for its runner. Accept any version of the bench that this repository holds.
    if name != "bench.py" or os.path.realpath(path) != os.path.join(git_root(folder), "scripts/bench.py"):
        return False
    here = ["git", "-C", os.path.dirname(os.path.abspath(__file__))]
    blob = subprocess.run(
        [*here, "hash-object", "--no-filters", os.path.realpath(path)], capture_output=True, text=True
    )
    return (
        blob.returncode == 0
        and subprocess.run([*here, "cat-file", "-e", blob.stdout.strip()], capture_output=True).returncode == 0
    )


def starts_runtime(name: str, args: list[str]) -> bool:
    """The run command boots the system even when no bundle was named."""
    if name == "rpxrecomp" and args[:1] == ["run"]:
        args = args[1:]
    elif (name == "AppRun" or name.endswith(".AppImage")) and args[:2] == ["--cli", "run"]:
        args = args[2:]
    else:
        return False
    return not args or args[0] not in ("--help", "-h", "--version")


def expand(word: str, variables: dict[str, str]) -> str:
    return re.sub(r"\$(?:\{(\w+)\}|(\w+))", lambda m: variables.get(m[1] or m[2], m[0]), word)


def title_launch(command: str, cwd: str, depth: int = 0) -> str | None:
    """What starts a title without the bench in a shell command, or None."""
    if depth > 3 or not (
        depth
        or any(s in command for s in ("cafe", "ARGS=", "rpxrecomp", "--cli"))
        or re.search(r"\.(?:py|sh)\b|\b(?:ba|z)?sh\b|python", command)
    ):
        return None
    inline = []

    def drop_heredoc(match: re.Match) -> str:
        words = (simple_commands(match[1]) or [[]])[-1]
        inline.append((words, match[6]))
        return match[1] + match[5]

    command = HEREDOC_RE.sub(drop_heredoc, command.replace("\\\n", " "))
    command = re.sub(r"(?m)(^|[ \t;])#[^\n]*", r"\1", command)
    for words, body in inline:
        names = [os.path.basename(w) for w in words]
        if INTERPRETERS & set(names[:1]) and all(n in INTERPRETERS or n.startswith("-") for n in names):
            if script_launch(body, names[0], cwd, depth):
                return "an inline script"

    variables: dict[str, str] = {}
    exported = ""

    for words in simple_commands(command):
        words = [expand(w, variables) for w in words]
        settings, exports = exported, words[:1] == ["export"]
        while words and (ENV_ASSIGN_RE.match(words[0]) or words[0] in ("export", "local")):
            name, _, value = words[0].partition("=")
            variables[name] = value
            settings += words.pop(0) + " "
        if not words:
            exported = settings if exports else exported
            continue
        head = os.path.basename(words[0])
        if head == "unset":
            exported = "".join(s + " " for s in exported.split() if s.partition("=")[0] not in words)
            continue
        if head == "cd":
            target = words[1] if len(words) > 1 else "~"
            if not target.startswith(("$", "-")):
                cwd = resolve_dir(target, cwd)
            continue
        if (
            head == "make"
            and "run" in words
            and any(w.startswith("ARGS=") and runs_title(w[5:].split()) for w in words + settings.split())
        ):
            return "make run"
        wrapped = wraps(words, 0)
        for i, word in enumerate(words):
            name = os.path.basename(word)
            if i and not wrapped:
                break
            if i and wrapped and ENV_ASSIGN_RE.match(word):
                settings += word + " "
            elif starts_runtime(name, words[i + 1 :]):
                return word
            elif name in ("cafe", "cafe.exe"):
                options = {"--version", "--help", "-h"} & set(words[i + 1 :])
                if not options and (runs_title(words[i + 1 :]) or WINDOWLESS_RE.search(settings)):
                    return word
                break
            elif word.startswith("$") and LAUNCH_SETTING_RE.search(settings) and runs_title(words[i + 1 :]):
                return word
            elif name in INTERPRETERS or word.endswith((".sh", ".py")) and name not in WRAPPERS:
                rest = words[i + 1 :] if name in INTERPRETERS else words[i:]
                while rest and rest[0].startswith("-"):
                    option = rest.pop(0)
                    if option in ("-c", "-lc", "-ec") and rest:
                        if script_launch(rest[0], name, cwd, depth):
                            return f"the code after {name} {option}"
                        rest = []
                    elif option in ("-m", "-c") or option == "-n" and not name.startswith("python"):
                        rest = []
                path = resolve_dir(rest[0], cwd) if rest else ""
                if os.path.isfile(path) and os.path.getsize(path) < 1 << 18 and not known_script(path):
                    with open(path, errors="replace") as file:
                        if script_launch(file.read(), "python3" if path.endswith(".py") else "sh", cwd, depth):
                            return rest[0]
                break
            elif i and "/" not in word and not wraps(words, i) and shutil.which(word):
                break  # The wrapper starts another program.
    return None


def script_launch(text: str, interpreter: str, cwd: str, depth: int) -> bool:
    if not interpreter.startswith("python"):
        return title_launch(text, cwd, depth + 1) is not None
    # Whole strings and names only, because scripts that edit source files contain launches as text.
    try:
        with warnings.catch_warnings(action="ignore"):
            nodes = list(ast.walk(ast.parse(text)))
    except (SyntaxError, ValueError):
        return False

    def strings(node: ast.AST) -> set[str]:
        return {n.value for n in ast.walk(node) if isinstance(n, ast.Constant) and isinstance(n.value, str)}

    def names_cafe(node: ast.AST) -> bool:
        return any(re.fullmatch(r"(?:\S*/)?cafe(?:\.exe)?", s) for s in strings(node))

    starts = [
        n
        for n in nodes
        if isinstance(n, ast.Call) and STARTS_PROCESS_RE.fullmatch(getattr(n.func, "attr", getattr(n.func, "id", "")))
    ]
    every = strings(ast.Module([n for n in nodes if isinstance(n, ast.stmt)], []))
    if not starts or any(s.endswith("scripts/bench.py") for s in every):
        return False  # If a script uses the bench for only some of its launches, cafe itself refuses the others.
    harmless = 0
    for command in (n for call in starts for arg in call.args for n in ast.walk(arg) if isinstance(n, ast.List)):
        words = [e.value if isinstance(e, ast.Constant) and isinstance(e.value, str) else "" for e in command.elts]
        for i, word in enumerate(words):
            if starts_runtime(os.path.basename(word), words[i + 1 :]) and wraps_only(command.elts[:i]):
                return True
        at = next((i for i, e in enumerate(command.elts) if names_cafe(e)), None)
        if at is None:
            continue
        rest = [strings(e) for e in command.elts[at + 1 :]]
        if any(r and all(s.startswith("-") and s != "--boot" for s in r) for r in rest[:1]):
            harmless += 1  # Such as --help.
        elif rest and wraps_only(command.elts[:at]):
            return True
    named = sum(isinstance(n, ast.Constant) and names_cafe(n) for n in nodes)
    names = every | {n.arg for n in nodes if isinstance(n, ast.keyword) and n.arg}
    return (
        named > harmless
        and any(LAUNCH_SETTING_RE.fullmatch(n) for n in names)
        and not {"CAFE_UI_KEYS", "CAFE_UI_SHOT"} & names
    )  # Drives the window, not a title.


def wraps_only(elements: list[ast.AST]) -> bool:
    """Whether the program before cafe in a Python command, if any, is one that starts it."""
    if not elements:
        return True
    words = [e.value if isinstance(e, ast.Constant) else "" for e in elements]
    return wraps([str(w) for w in words], 0)


def bench_advice(found: str, cwd: str) -> str:
    root = git_root(cwd)
    if not os.path.isfile(os.path.join(root, "scripts/bench.py")):
        root = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    bench = os.path.join(root, "scripts/bench.py")
    return (
        f"Blocked: {found} starts a title outside the test bench, where it can disturb other sessions' timings. "
        f"Do not write a runner. Use the bench, which copies the NAND and compares images or frame, CPU and GPU times:\n"
        f"  {bench} submit shots TITLE --host NEW/cafe --base OLD/cafe --wait\n"
        f"  {bench} submit time TITLE --host NEW/cafe --base OLD/cafe --wait\n"
        f"--env, --frames, --wrap and --at cover settings, perf, strace and gdb. For work that needs a live process, or "
        f"a user who asked to play: {bench} debug --reason 'WHY' -- COMMAND. See docs/bench.md."
    )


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

    if tool_name in ("write_to_file", "replace_file_content", "multi_replace_file_content", "Write", "Edit"):
        root = git_root(cwd)
        file_path = args.get("TargetFile") or args.get("file_path") or ""
        hit = is_console_private_path(file_path, cwd, root)
        if hit:
            deny(is_agy, f"Blocked edit: {hit} Keep console files out of the repo per CONTRIBUTING.md.")

        texts = [args.get(key) for key in ("CodeContent", "ReplacementContent", "content", "new_string")]
        texts += [
            chunk.get("ReplacementContent") for chunk in args.get("ReplacementChunks") or [] if isinstance(chunk, dict)
        ]
        for txt in texts:
            if isinstance(txt, str) and PRIVATE_KEY_RE.search(txt):
                deny(is_agy, "Blocked edit: content contains a private key block.")

        allow(is_agy)

    if tool_name in ("run_command", "Bash"):
        cmd = args.get("CommandLine") or args.get("command") or ""
        found = title_launch(cmd, cwd)
        if found:
            deny(is_agy, bench_advice(found, cwd))
        variables: dict[str, str] = {}
        for seg in shell_segments(cmd):
            seg = [expand(word, variables) for word in seg]
            while seg and seg[0] in ("{", "do", "then", "else", "export"):
                seg.pop(0)
            if all(ENV_ASSIGN_RE.match(word) for word in seg):
                variables.update(word.split("=", 1) for word in seg)
                continue
            if seg[0] == "for":
                variables.pop(seg[1] if len(seg) > 1 else "", None)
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
