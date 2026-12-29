"""Changing a header rebuilds the host objects that include it. The stand-in compiler shortens the object's path in
the .d file, as ccache does with CCACHE_BASEDIR."""
import os
import pathlib
import subprocess
import sys
import tempfile

RUNTIME = pathlib.Path(__file__).resolve().parent.parent / "runtime"
COMPILER = f"#!{sys.executable}" + """
import os, pathlib, sys
arguments = sys.argv[1:]
if "-dumpmachine" in arguments:
    print("test-linux-gnu")
elif "-c" in arguments:
    output = pathlib.Path(arguments[arguments.index("-o") + 1])
    target = arguments[arguments.index("-MT") + 1] if "-MT" in arguments else os.path.relpath(output)
    output.touch()
    if "-MMD" in arguments:
        output.with_suffix(".d").write_text(f"{target}: runtime/probe.cpp runtime/probe.h\\n")
"""

with tempfile.TemporaryDirectory() as scratch:
    scratch = pathlib.Path(scratch)
    runtime = scratch / "runtime"
    runtime.mkdir()
    for name in ("host.mk", "march.mk", "texel-shaders.mk"):
        (runtime / name).symlink_to(RUNTIME / name)
    for name in ("probe.cpp", "probe.h"):
        (runtime / name).touch()
    compiler = scratch / "c++"
    compiler.write_text(COMPILER)
    compiler.chmod(0o755)
    host = scratch / "host"
    environment = {key: value for key, value in os.environ.items() if key not in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL")}

    def make(*options, target=f"{host}/probe.o"):
        run = subprocess.run(["make", *options, "-f", "runtime/host.mk", "RUNTIME=runtime", f"HOST={host}",
                              f"CXX={compiler}", "RUNTIME_PACKAGES=", target],
                             cwd=scratch, env=environment, text=True, capture_output=True)
        assert run.returncode == 0, run.stdout + run.stderr
        return run.stdout

    assert "probe.cpp" in make()
    assert "probe.cpp" not in make("-n")
    assert "probe.cpp" in make("-n", "-W", "runtime/probe.h"), "the header change rebuilds nothing"
    # The same text in every checkout, so that worktrees share cached objects.
    record = (host / "probe.d").read_text()
    assert record.startswith("$(HOST)/probe.o:"), record

    # A source tree without ui/ can still link the same runtime objects for SDL.
    (runtime / "sdl").mkdir()
    (runtime / "sdl/main.cpp").touch()
    commands = make("-n", target="runtime")
    link = next(line for line in commands.splitlines() if "rpx-runtime" in line)
    assert "probe.o" in link and "sdl/main.cpp" in link and "-rdynamic" in link, link
    assert "cmake" not in commands and "Qt" not in commands, commands
print("host header: ok")
