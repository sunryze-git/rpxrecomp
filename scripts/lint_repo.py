#!/usr/bin/env python3
"""Fail on mistakes in tracked files that no compiler or linter sees.

- Whitespace errors and conflict markers, in every kind of file.
- Console files, private keys, and binary files that BINARIES does not list.
- `unreachable!()` and `panic!()` without a reason (rule 1 in docs/rust.md).
- Links in Markdown to files and headings that do not exist.
"""

import importlib.util
import os
from pathlib import Path
import re
import subprocess
import sys
from urllib.parse import unquote

REPO = Path(__file__).resolve().parents[1]

# A new binary file could hold console data, so adding one is a decision that a review sees.
BINARIES = {
    "docs/cafe-library-dark.png",
    "docs/cafe-library-light.png",
    "docs/discord/cafe.png",
    "tests/fixtures/gx2_shader_abi/sample_ps.spv",
    "tests/fixtures/gx2_shader_abi/sample_vs.spv",
    "ui/fonts/Inter-Medium.ttf",
    "ui/fonts/Inter-Regular.ttf",
    "ui/fonts/Inter-SemiBold.ttf",
}

NO_REASON = re.compile(r"^(?:(?!//).)*?\b(unreachable|panic)!\s*[(\[{]\s*[)\]}]", re.M)
CODE_BLOCK = re.compile(r"^ *(```+|~~~+).*?^ *\1", re.M | re.S)
# A target in <> can have spaces, and one without can have pairs of parentheses.
TARGET = r"(?:<([^>\n]+)>|((?:[^()\s]|\([^()\s]*\))+))"
LINK = re.compile(rf"\]\({TARGET}|^ *\[[^]\n]+\]:\s*{TARGET}|(?:src|href|srcset)=\"([^\"\s]+)", re.M)


def guard():
    """The agent hook, which has the names of the console's files."""
    spec = importlib.util.spec_from_file_location("guard_tool", REPO / ".agents/hooks/guard-tool.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def git(root, *args, found=(0,)):
    result = subprocess.run(["git", "-C", root, *args], capture_output=True, text=True, errors="replace")
    if result.returncode not in found:
        sys.exit(f"git {args[0]}: {result.stderr.strip() or result.returncode}")
    return result.stdout


def whitespace(root):
    empty = git(root, "hash-object", "-t", "tree", os.devnull).strip()
    return git(root, "diff", "--check", empty, found=(0, 2)).splitlines()


def private_files(root):
    hook = guard()
    problems = []
    for entry in git(root, "ls-files", "--eol", "-z").split("\0")[:-1]:
        kind, path = entry.split("\t", 1)
        if reason := hook.is_console_private_path(path, str(root), str(root)):
            problems.append(f"{path}: {reason}")
        elif kind.startswith("i/-text") and path not in BINARIES:
            problems.append(f"{path}: new binary file. If it holds no console data, list it in scripts/lint_repo.py")
    keys = git(root, "grep", "-lIE", "-e", hook.PRIVATE_KEY_RE.pattern, found=(0, 1))
    return problems + [f"{path}: holds a private key" for path in keys.splitlines()]


def missing_reasons(root):
    problems = []
    for path in git(root, "ls-files", "-z", "*.rs").split("\0")[:-1]:
        file = root / path
        text = file.read_text() if file.exists() else ""
        for match in NO_REASON.finditer(text):
            line = text.count("\n", 0, match.start(1)) + 1
            problems.append(f"{path}:{line}: {match[1]}!() gives no reason")
    return problems


def anchors(text):
    """The names that GitHub gives the headings, and those set in HTML."""
    text = CODE_BLOCK.sub("", text)
    names = set(re.findall(r"\b(?:id|name)=\"([^\"]+)\"", text))
    seen = {}
    for groups in re.findall(r"^#{1,6} +(.+?) *#*$|^(.+)\n(?:=+|-+) *$", text, re.M):
        heading = next(filter(None, groups))
        heading = re.sub(r"\[([^]]*)\]\([^)]*\)", r"\1", heading)
        name = re.sub(r"[^\w\- ]", "", heading.lower()).replace(" ", "-")
        count = seen[name] = seen.get(name, -1) + 1
        names.add(f"{name}-{count}" if count else name)
    return names


def broken_links(root):
    problems = []
    for page in git(root, "ls-files", "-z", "*.md").split("\0")[:-1]:
        if not (root / page).exists():
            continue
        text = re.sub(r"`[^`\n]+`", "", CODE_BLOCK.sub("", (root / page).read_text()))
        for link in (next(filter(None, groups)) for groups in LINK.findall(text)):
            if re.match(r"[a-z]+:|//", link):
                continue
            path, _, anchor = link.partition("#")
            path = unquote(path.partition("?")[0])
            # GitHub reads a leading slash as the top of the repository.
            folder = root if path.startswith("/") else (root / page).parent
            target = folder / path.lstrip("/") if path else root / page
            if not target.exists():
                problems.append(f"{page}: no such file: {link}")
            elif anchor and target.suffix == ".md" and anchor not in anchors(target.read_text()):
                problems.append(f"{page}: no such heading: {link}")
    return problems


def main(root=REPO):
    problems = [*whitespace(root), *private_files(root), *missing_reasons(root), *broken_links(root)]
    print(*problems, sep="\n", end="\n" if problems else "", file=sys.stderr)
    return bool(problems)


if __name__ == "__main__":
    sys.exit(main())
