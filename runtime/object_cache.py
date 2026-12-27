"""Verified native objects for fresh, private game builds. Every build still emits and links."""
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile

LIMIT = 1024 * 1024 * 1024
MAX_OBJECT = 64 * 1024 * 1024


def digest(path):
    sha = hashlib.sha256()
    with path.open("rb") as src:
        while block := src.read(256 * 1024):
            sha.update(block)
    return sha.hexdigest()


def libraries(path):
    # Clang can be a small driver with the code generator in libLLVM. Ask
    # each ELF program's own loader, so its RPATH and transitive dependencies apply.
    with path.open("rb") as src:
        if src.read(4) != b"\x7fELF":
            return  # A wrapper script. The driver probe also gives its compiler programs.
    trace = subprocess.check_output(
        [path, "--version"], env=os.environ | {"LD_TRACE_LOADED_OBJECTS": "1"},
        stderr=subprocess.STDOUT, text=True)
    if not trace.strip():
        raise ValueError("cannot identify compiler libraries")
    for line in trace.splitlines():
        name = line.strip().split(" => ")[-1].rsplit(" (0x", 1)[0]
        if name.startswith(("linux-vdso.", "linux-gate.")):
            continue
        if not os.path.isabs(name):
            raise ValueError("unresolved compiler library")
        yield Path(name)


def compiler(driver, flags, runtime):
    # Ask the driver which programs and flags it actually uses, including those
    # added by wrappers. -pipe keeps GCC's random assembly filename out of the key.
    probe = subprocess.check_output(
        [driver, *flags, "-###", "-pipe", "-c", "-o", "probe.o", "-"],
        cwd=runtime, stdin=subprocess.DEVNULL, stderr=subprocess.STDOUT, text=True)
    programs = [shlex.split(line)[0] for line in probe.splitlines()
                if line.startswith(" ") and line.strip() and not line.lstrip().startswith("(")]
    if not programs:
        raise ValueError("unknown compiler driver")
    binaries = set()
    for name in [driver, *programs]:
        path = shutil.which(name)
        if not path or not os.path.isabs(path):
            raise ValueError("cannot identify compiler")
        program = Path(path).resolve()
        if program not in binaries:
            binaries.add(program)
            binaries.update(libraries(program))
    return [probe, [digest(path) for path in sorted(binaries)]]


def directory():
    for base in (Path(os.getenv("XDG_CACHE_HOME", "")), Path(os.getenv("HOME", "")) / ".cache"):
        if base.is_absolute():
            root = base / "rpxrecomp/objects"
            root.mkdir(mode=0o700, parents=True, exist_ok=True)
            info = root.lstat()
            if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
                raise ValueError("object cache is not private")
            return root
    raise ValueError("no cache directory")


def keys(runtime, config):
    cc = config["compiler"]
    cflags = shlex.split(os.environ["RPX_OBJECT_CFLAGS"])
    llvm = shlex.split(os.environ["RPX_OBJECT_LLVM_FLAGS"])
    common = [os.environ["RPX_OBJECT_BUILD"], config, cflags, llvm,
              digest(runtime / "recomp.mk"), digest(runtime / "recomp_abi.h"),
              digest(runtime / "ppc.h"), compiler(cc, [*cflags, "-x", "c"], runtime)]
    ir = list(Path().glob("*.ll"))
    if ir:
        common.append(compiler("clang", llvm, runtime))
    prefix = hashlib.sha256(json.dumps(common, sort_keys=True).encode())
    # The generated inputs include the effects of every patch, hook and option.
    # Hashing the global mod list would discard unrelated modules on every edit.
    for source in [*ir, *Path().glob("*.c")]:
        key = prefix.copy()
        key.update(source.name.encode() + b"\0")
        key.update(digest(source).encode())
        if source.suffix == ".c":
            # Include the actual system and generated headers selected by this compiler.
            key.update(subprocess.check_output([cc, *cflags, "-E", "-P", source]))
        yield source.with_suffix(".o"), key.hexdigest()


def publish(path, *parts):
    out = tempfile.NamedTemporaryFile(dir=path.parent, prefix=".writing-", delete=False)
    try:
        with out:
            for part in parts:
                out.write(part)
        os.replace(out.name, path)
    finally:
        Path(out.name).unlink(missing_ok=True)


def restore(entry, obj):
    try:
        info = entry.lstat()
        if not stat.S_ISREG(info.st_mode) or not 32 < info.st_size <= MAX_OBJECT + 32:
            return False
        with entry.open("rb") as src:
            checksum = src.read(32)
            data = src.read(info.st_size)
        # Bind the checksum to the key as well, so two intact entries cannot be swapped.
        if checksum != hashlib.sha256(entry.name.encode() + data).digest():
            return False
        publish(obj, data)
    except OSError:
        return False
    return True


def prepare(runtime, config):
    if (config["pgo"] or any(Path().glob("*.o"))
            or not re.fullmatch(r"-O[0123sgz]", config["opt"])
            or not re.fullmatch(r"-march=(x86-64(-v[234])?|armv8-a(\+lse)?)", config["march"])
            or len(shlex.split(config["compiler"])) != 1
            or os.getenv("CCC_OVERRIDE_OPTIONS") or os.getenv("CCACHE_PREFIX")
            or os.getenv("RECOMP_NO_CACHE") == "1"):
        return None
    try:
        root = directory()
        pending = {}
        hits = 0
        for obj, key in keys(Path(runtime), config):
            if restore(root / key, obj):
                hits += 1
            else:
                pending[obj] = key
        if os.getenv("RPX_PROGRESS"):
            for _ in range(hits):
                print("rpx-progress: object", flush=True)
        return root, pending, hits
    except (OSError, ValueError, subprocess.SubprocessError) as e:
        # The caller forces all objects to rebuild, even if some were already copied.
        print(f"object cache unavailable: {e}", file=sys.stderr)
        return None


def save(root, pending):
    if not pending:
        return
    # Readers need no lock. Publish one complete file at a time, and serialize
    # eviction with writers so simultaneous game builds share one size limit.
    lock = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX)
        for obj, key in pending.items():
            if not 0 < obj.stat().st_size <= MAX_OBJECT:
                continue
            data = obj.read_bytes()
            publish(root / key, hashlib.sha256(key.encode() + data).digest(), data)
        entries = []
        for entry in root.iterdir():
            if entry.name.startswith(".writing-"):
                entry.unlink()
            elif re.fullmatch("[0-9a-f]{64}", entry.name):
                info = entry.lstat()
                entries.append((info.st_mtime_ns, entry, info.st_size))
        total = sum(size for _, _, size in entries)
        for _, entry, size in sorted(entries):
            if total <= LIMIT:
                break
            entry.unlink()
            total -= size
    finally:
        os.close(lock)
