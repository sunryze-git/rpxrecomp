"""Measure the bundle submake, preserving GNU make's parallel jobserver."""
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import time


def main():
    make, target, runtime, cc, opt, march, base, pgo = sys.argv[1:]
    bundle = Path(target)
    manifest = Path(target + ".build.json")
    header = (Path(runtime) / "recomp_abi.h").read_text()
    abi = int(re.search(r"^#define RECOMP_ABI_VERSION (\d+)", header, re.M)[1])
    version = subprocess.check_output([*shlex.split(cc), "--version"], text=True).splitlines()[0]
    config = dict(abi_version=abi, compiler=cc, version=version, opt=opt, march=march,
                  mem_base=base, pgo=pgo)
    if os.environ.get("RPX_LLVM") == "1":
        config["llvm_compiler"] = subprocess.check_output(
            ["clang", "--version"], text=True).splitlines()[0]
    previous = {}
    if manifest.exists():
        previous = json.loads(manifest.read_text())
    command = [make, "-f", "Makefile", "RPX_INNER=1", target]
    if (any(previous.get(k) != v for k, v in config.items())
            or previous.get("llvm_compiler") != config.get("llvm_compiler")):
        command.append("-B")
    start = time.monotonic()
    with subprocess.Popen(command, close_fds=False) as proc:
        _, status, usage = os.wait4(proc.pid, 0)
        proc.returncode = os.waitstatus_to_exitcode(status)
        if proc.returncode:
            sys.exit(proc.returncode)
    # GNU make executes recursive recipes even in dry-run mode.
    if "n" in os.environ.get("MAKEFLAGS", "").partition(" ")[0]:
        return
    elapsed = time.monotonic() - start
    stat = bundle.stat()
    if previous.get("mtime_ns") == stat.st_mtime_ns:
        return
    config.update(wall_s=round(elapsed, 4), max_child_rss_kib=usage.ru_maxrss,
                  bytes=stat.st_size, mtime_ns=stat.st_mtime_ns)
    if "RPX_CODE_MODS" in os.environ:
        config["code_mods"] = os.environ["RPX_CODE_MODS"]
    try:
        sections = subprocess.check_output(["size", "-A", target], text=True)
        match = re.search(r"^\.text\s+(\d+)", sections, re.M)
        if match:
            config["text_bytes"] = int(match[1])
    except (OSError, subprocess.SubprocessError):
        pass
    with tempfile.NamedTemporaryFile("w", dir=manifest.parent, delete=False) as out:
        json.dump(config, out, indent=2)
        out.write("\n")
    os.replace(out.name, manifest)


if __name__ == "__main__":
    main()
