"""Check how recomp.mk compiles a program for each target, and what it says when it cannot."""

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

cargo = subprocess.run(
    [
        "cargo",
        "build",
        "--quiet",
        "--locked",
        "--bin",
        "rpxrecomp",
        "--message-format=json",
        "--manifest-path",
        REPO / "Cargo.toml",
    ],
    check=True,
    text=True,
    stdout=subprocess.PIPE,
)
RPXRECOMP = next(filter(None, (json.loads(line).get("executable") for line in cargo.stdout.splitlines())))

with tempfile.TemporaryDirectory() as scratch:
    scratch = pathlib.Path(scratch)
    if sys.platform == "linux" and platform.machine() in ("x86_64", "aarch64"):
        subprocess.run([sys.executable, REPO / "tests/object_cache_test.py", RPXRECOMP], check=True)

    program = scratch / "app.rpx"
    program.write_bytes(rpx())
    subprocess.run([RPXRECOMP, program, "-o", scratch / "out", "--no-build"], check=True, stdout=subprocess.DEVNULL)
    build = next((scratch / "out").rglob("Makefile")).parent
    assert not [path for path in build.rglob("*") if path.suffix in (".c", ".h")]

    # The tools that recomp.mk runs, without a compiler.
    tools = scratch / "tools"
    tools.mkdir()
    for tool in ("sh", "make", "cut", "sha256sum", "mktemp", "rm"):
        (tools / tool).symlink_to(shutil.which(tool))
    environment = {
        key: value
        for key, value in os.environ.items()
        if key not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "HOST", "RUNTIME", "RPX_TARGET", "CLANG", "MARCH")
    }

    def make(target="app.so", **extra):
        run = subprocess.run(
            [tools / "make", "-n", "RPX_INNER=1", "RPX_SKIP_HOST=1", f"HOST={scratch}", target],
            cwd=build,
            env=environment | {"PATH": str(tools)} | extra,
            text=True,
            capture_output=True,
        )
        return run.returncode, run.stdout + run.stderr

    status, output = make()
    assert status and "Clang, which is not on PATH" in output, output
    clang = tools / "clang"
    clang.write_text("#!/bin/sh\necho $FAKE_TARGET\n")
    clang.chmod(0o755)
    for target in ("riscv64-linux-gnu", "x86_64-apple-darwin", "aarch64-w64-windows-gnu"):
        status, output = make(FAKE_TARGET=target)
        assert status and f"not for {target}" in output, output
    # One IR for all: only the ARM64 build turns on its ARM64 paths.
    for target, arm64 in (("x86_64-linux-gnu", False), ("aarch64-linux-gnu", True)):
        for how in ({"FAKE_TARGET": target}, {"FAKE_TARGET": "x86_64-linux-gnu", "RPX_TARGET": target}):
            status, output = make(**how)
            assert status == 0 and f"--target={target}" in output and ("@arm64" in output) == arm64, output
            assert "-nostdlib -shared" in output, output
    (scratch / "libcafe.dll.a").touch()
    status, output = make(
        "app.dll", RPX_TARGET="x86_64-w64-windows-gnu", CXX="mingw-c++", FAKE_TARGET="x86_64-linux-gnu"
    )
    assert status == 0 and "--target=x86_64-w64-windows-gnu" in output and "-fPIC" not in output, output
    assert "mingw-c++ -shared -o 'app.dll'" in output, output
print("compile: ok")
