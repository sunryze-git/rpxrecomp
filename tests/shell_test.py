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
        --profile) echo >"${args[i + 1]}" ;;
        --command) exec "${args[@]:i + 1}" ;;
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
    environment |= {"PATH": f"{nix.parent}:{os.environ['PATH']}", "FAKE_LOG": str(log)}

    def evaluated(nixpkgs="nixpkgs-1"):
        """Runs a command in the shell and returns whether shell.nix was evaluated for it."""
        log.write_text("")
        run = subprocess.run([repo / "scripts/shell.sh", "sh", "-c", 'echo "$RECOMP_IN_SHELL $1"; exit 3', "_", "two words"],
                             env=environment | {"FAKE_NIXPKGS": nixpkgs}, text=True, capture_output=True)
        assert (run.returncode, run.stdout) == (3, "1 two words\n"), run
        return "shell.nix" in log.read_text()

    assert evaluated()
    assert not evaluated()
    (repo / "shell.nix").write_text("two")
    assert evaluated()
    assert not evaluated()
    assert evaluated("nixpkgs-2")
    assert not evaluated("nixpkgs-2")
    # Without an answer about nixpkgs there is nothing to compare, so it evaluates each time.
    assert evaluated("") and evaluated("")
    # A profile whose target is gone is made again.
    for profile in (repo / "build/dev-shell").iterdir():
        profile.unlink()
        profile.symlink_to(scratch / "gone")
    assert evaluated("nixpkgs-2")
print("shell_test: ok")
