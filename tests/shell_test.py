"""scripts/shell.sh evaluates shell.nix once and reuses the result until something it depends on changes. A stand-in
for nix logs its arguments and leaves a profile."""

import os
import pathlib
import shutil
import subprocess
import tempfile

REPO = pathlib.Path(__file__).resolve().parent.parent
FAKE_NIX = r"""#!/usr/bin/env bash
echo "$*" >>"$FAKE_LOG"
args=("$@")
for ((i = 0; i < $#; i++)); do
    case ${args[i]} in
        eval) [[ -n ${FAKE_NIXPKGS-} ]] && printf %s "$FAKE_NIXPKGS"; exit ;;
        print-dev-env)
            printf 'export FROM_NIX=%q\n' "$FAKE_NIXPKGS:$PWD"
            exit ;;
        --profile) echo >"${args[i + 1]}" ;;
        --command) export FROM_NIX="$FAKE_NIXPKGS:$PWD"; exec "${args[@]:i + 1}" ;;
    esac
done
"""

with tempfile.TemporaryDirectory() as scratch:
    scratch = pathlib.Path(scratch)
    repo = scratch / "a repo"
    (repo / "scripts").mkdir(parents=True)
    shutil.copy(REPO / "scripts" / "shell.sh", repo / "scripts")
    (repo / "shell.nix").write_text("one")
    nix = scratch / "bin" / "nix"
    nix.parent.mkdir()
    nix.write_text(FAKE_NIX)
    nix.chmod(0o755)
    log = scratch / "log"
    environment = {key: value for key, value in os.environ.items() if key not in ("RECOMP_IN_SHELL", "IN_NIX_SHELL")}
    cache = scratch / "cache"
    environment |= {"PATH": f"{nix.parent}:{os.environ['PATH']}", "FAKE_LOG": str(log), "XDG_CACHE_HOME": str(cache)}

    def evaluated(nixpkgs="nixpkgs-1", root=repo):
        """Runs a command in the shell and returns whether shell.nix was evaluated for it."""
        log.write_text("")
        command = 'echo "$RECOMP_IN_SHELL $1 $RECOMP_REPO $FROM_NIX"; exit 3'
        run = subprocess.run(
            [root / "scripts/shell.sh", "sh", "-c", command, "_", "two words"],
            cwd=root,
            env=environment | {"FAKE_NIXPKGS": nixpkgs},
            text=True,
            capture_output=True,
        )
        assert (run.returncode, run.stdout) == (3, f"1 two words {root} {nixpkgs}:{root}\n"), run
        return "shell.nix" in log.read_text()

    other = shutil.copytree(repo, scratch / "other")
    assert evaluated()
    assert not evaluated()
    assert not evaluated()
    assert "develop" not in log.read_text() and "print-dev-env" not in log.read_text()
    assert not evaluated(root=other)
    (repo / "shell.nix").write_text("two")
    assert evaluated()
    assert not evaluated(root=other)
    assert not evaluated()
    assert evaluated("nixpkgs-2")
    assert not evaluated("nixpkgs-2")
    # Without an answer about nixpkgs there is nothing to compare, so it evaluates each time.
    assert evaluated("") and evaluated("")
    # A profile whose target is gone is made again.
    for profile in (cache / "rpxrecomp/dev-shell").glob("*"):
        if profile.suffix == ".sh":
            continue
        profile.unlink()
        profile.symlink_to(scratch / "gone")
    assert evaluated("nixpkgs-2")
    environment["XDG_CACHE_HOME"] = str(log)  # A file cannot hold profiles.
    assert evaluated()
    assert not evaluated()
    assert (repo / "build/dev-shell").is_dir()
    # Neither XDG_CACHE_HOME nor HOME set: still falls back cleanly without crashing.
    shutil.rmtree(repo / "build/dev-shell")
    environment.pop("XDG_CACHE_HOME", None)
    environment.pop("HOME", None)
    assert evaluated()
    assert not evaluated()
    assert (repo / "build/dev-shell").is_dir()
print("shell_test: ok")
