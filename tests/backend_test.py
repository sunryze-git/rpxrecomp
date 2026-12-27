"""Check backend selection, private rebuilds and the diagnostics for unsupported targets."""
import json
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parent.parent
sys.path.append(str(REPO / "packaging/linux/tests"))
from fixtures import rpx

cargo = subprocess.run(["cargo", "build", "--quiet", "--locked", "--bin", "rpxrecomp", "--message-format=json", "--manifest-path", REPO / "Cargo.toml"],
                       check=True, text=True, stdout=subprocess.PIPE)
RPXRECOMP = next(filter(None, (json.loads(line).get("executable") for line in cargo.stdout.splitlines())))

with tempfile.TemporaryDirectory() as scratch:
    scratch = pathlib.Path(scratch)
    program = scratch / "app.rpx"
    program.write_bytes(rpx())

    def generate(name, *options):
        subprocess.run([RPXRECOMP, program, "-o", scratch / name, "--no-build", *options], check=True, stdout=subprocess.DEVNULL)
        build = next((scratch / name).rglob("Makefile")).parent
        return build, bool(list(build.glob("*.ll")))

    here = sys.platform == "linux" and platform.machine() in ("x86_64", "aarch64")
    if here:
        subprocess.run([sys.executable, REPO / "tests/object_cache_test.py", RPXRECOMP], check=True)
    assert generate("default")[1] == here
    llvm, ir = generate("llvm", "--backend", "llvm")
    assert ir
    plain, ir = generate("c", "--backend", "c")
    assert not ir
    assert not generate("trace", "--trace-pc")[1]

    # The tools that recomp.mk runs, without clang.
    tools = scratch / "tools"
    tools.mkdir()
    for tool in ("sh", "make", "cut", "sha256sum", "mktemp", "rm"):
        (tools / tool).symlink_to(shutil.which(tool))
    for target in ("x86_64-linux-gnu", "aarch64-linux-gnu", "riscv64-linux-gnu", "x86_64-w64-mingw32"):
        # PGO asks the preprocessor for GCC.
        (tools / target).write_text(f'#!/bin/sh\ncase "$*" in *-E*) echo gcc ;; *) echo {target} ;; esac\n')
        (tools / target).chmod(0o755)
    environment = {key: value for key, value in os.environ.items()
                   if key not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "HOST", "RUNTIME", "PGO", "RPX_LLVM")}

    def make(build, target="x86_64-linux-gnu", *variables):
        run = subprocess.run([tools / "make", "-n", "RPX_INNER=1", "RPX_SKIP_HOST=1", f"CC={tools / target}", *variables, "app.so"],
                             cwd=build, env=environment | {"PATH": str(tools)}, text=True, capture_output=True)
        return run.returncode, run.stdout + run.stderr

    # A program whose functions are all left to C.
    left = scratch / "left"
    shutil.copytree(plain, left)
    rules = (left / "Makefile").read_text()
    (left / "Makefile").write_text("export RPX_LLVM := 1\n" + rules)
    for build in (llvm, left):
        for arguments, reason in (((), "needs clang on PATH"), (("aarch64-linux-gnu",), "needs clang on PATH"),
                                  (("riscv64-linux-gnu",), "x86-64 and ARM64 Linux bundles only"),
                                  (("x86_64-w64-mingw32",), "x86-64 and ARM64 Linux bundles only"),
                                  (("x86_64-linux-gnu", "PGO=generate"), "PGO needs the C backend")):
            status, output = make(build, *arguments)
            assert status and reason in output and "ecompile with --backend c" in output, output
    # One IR for both: only the ARM64 build turns on its ARM64 paths.
    (tools / "clang").symlink_to(shutil.which("true"))
    for target, changed in (("x86_64-linux-gnu", False), ("aarch64-linux-gnu", True)):
        status, output = make(llvm, target)
        assert status == 0 and "clang" in output and ("@arm64" in output) == changed, output
        assert f"--target={target}" in output, output
    status, output = make(plain)
    assert status == 0, output
print("backend: ok")
