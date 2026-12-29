"""RPX_SKIP_HOST=1 builds a bundle without building the host, on Linux and for Windows. A stand-in compiler
names the target, and make only prints its commands."""
import os
import pathlib
import subprocess
import tempfile

RUNTIME = pathlib.Path(__file__).resolve().parent.parent / "runtime"

with tempfile.TemporaryDirectory() as scratch:
    scratch = pathlib.Path(scratch)
    for name in ("recomp_tables.ll", "iosu_tables.ll"):
        (scratch / name).touch()
    host = scratch / "host"
    host.mkdir()
    environment = {key: value for key, value in os.environ.items() if key not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "HOST", "RUNTIME", "CAFE")}

    def commands(rules, target, skip):
        compiler = scratch / target
        compiler.write_text(f"#!/bin/sh\necho {target}\n")
        compiler.chmod(0o755)
        makefile = scratch / "Makefile"
        makefile.write_text(f"RUNTIME := {RUNTIME}\nCODE :=\ninclude {RUNTIME / rules}\n")
        run = subprocess.run(["make", "-n", f"CC={compiler}", f"CLANG={compiler}", f"HOST={host}", "all"], cwd=scratch, text=True,
                             env={**environment, "RPX_SKIP_HOST": skip}, capture_output=True)
        return run.returncode, run.stdout + run.stderr

    library = host / "libcafe.dll.a"
    for rules in ("recomp.mk", "iosu.mk"):
        library.unlink(missing_ok=True)
        # A DLL links against the host's import library, which has to be there already.
        status, output = commands(rules, "x86_64-w64-windows-gnu", "1")
        assert status and "libcafe.dll.a" in output and "host.mk RUNTIME" not in output, output
        library.touch()
        status, output = commands(rules, "x86_64-w64-windows-gnu", "1")
        assert status == 0 and "-shared" in output and "host.mk RUNTIME" not in output, output
        status, output = commands(rules, "x86_64-w64-windows-gnu", "")
        assert "host.mk RUNTIME" in output, output
    status, output = commands("recomp.mk", "x86_64-linux-gnu", "1")
    assert status == 0 and "host.mk RUNTIME" not in output, output
    for app in ("rpx-runtime", "cafe"):
        (host / app).touch(mode=0o755)
        status, output = commands("recomp.mk", "x86_64-linux-gnu", "1")
        assert status == 0 and str(host / app) in output, output
    status, output = commands("recomp.mk", "x86_64-linux-gnu", "")
    assert "host.mk RUNTIME" in output, output
print("skip host: ok")
