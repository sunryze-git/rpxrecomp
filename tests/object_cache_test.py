"""Exercise the private game build with real compilers and a synthetic RPX and RPL."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from unittest.mock import patch

repo = Path(__file__).resolve().parents[1]
sys.path.append(str(repo / "packaging/linux/tests"))
from fixtures import rpx
sys.path.append(str(repo / "runtime"))
import object_cache


def check(tool, scratch):
    source = scratch / "game/code"
    source.mkdir(parents=True)
    (source / "app.xml").write_text("<app><title_id>0005000012345678</title_id></app>")
    program = source / "game.rpx"
    program.write_bytes(rpx())
    (source / "lib.rpl").write_bytes(rpx().replace(b"\x38\x60\x00\x00", b"\x38\x60\x00\x07"))
    runtime = scratch / "runtime"
    runtime.mkdir()
    for name in ("recomp.mk", "ppc.h", "recomp_abi.h", "llvm_bridge.h", "bundle_build.py", "object_cache.py"):
        shutil.copy(repo / "runtime" / name, runtime)
    output = scratch / "bundle"
    cache = scratch / "cache/rpxrecomp/objects"
    env = {k: v for k, v in os.environ.items() if k not in (
        "MAKEFLAGS", "MFLAGS", "MAKELEVEL", "PGO", "OPT", "MARCH", "CCACHE", "RECOMP_NO_CACHE",
        "CAFE_PACKAGE_ROOT", "RPX_LLVM", "RPX_INNER", "RPX_OBJECT_BUILD")}
    env.update(XDG_CACHE_HOME=str(scratch / "cache"), RPX_PROGRESS="1")

    def build(*args, executable=tool, **changes):
        run = subprocess.run([executable, source.parent, "--runtime", runtime, "--no-host", "--nand",
                              "-o", output, *args], env=env | changes, capture_output=True, text=True)
        assert run.returncode == 0, (run.stdout, run.stderr)
        manifest = json.loads((output / "game.so.build.json").read_text())
        compiled = [line.split(" -c -o ")[1].split()[0] for line in run.stdout.splitlines() if " -c -o " in line]
        assert not list(output.rglob("*.o"))
        return (output / "game.so").read_bytes(), manifest, compiled

    original, cold, all_objects = build()
    assert cold["objects_reused"] == 0 and len(all_objects) == 4, (cold, all_objects)
    assert cache.stat().st_mode & 0o777 == 0o700
    warm, info, compiled = build()
    assert info["objects_reused"] == 4 and not compiled and warm == original, (info, compiled)

    # A valid object copied under a different key, a bit flip and a truncated object all miss.
    a, b, c, d = sorted(cache.iterdir())
    a.write_bytes(b.read_bytes())
    data = bytearray(c.read_bytes())
    data[-1] ^= 1
    c.write_bytes(data)
    d.write_bytes(d.read_bytes()[:16])
    repaired, info, compiled = build()
    assert repaired == original and len(compiled) == 3 and info["objects_reused"] == 1
    assert build()[2] == []

    # The executable identity matters even if the two translators emit the same sources.
    other = scratch / "other-recompiler"
    shutil.copy(tool, other)
    with other.open("ab") as out:
        out.write(b"another build")
    assert len(build(executable=other)[2]) == 4
    assert build(executable=other)[2] == []

    def matches_clean(*args, **changes):
        reused, info, compiled = build(*args, **changes)
        clean, fresh, rebuilt = build(*args, RECOMP_NO_CACHE="1", **changes)
        assert "objects_reused" not in fresh and len(rebuilt) > len(compiled)
        assert reused == clean and reused != original
        return info, compiled

    mod = scratch / "mods/example"
    mod.mkdir(parents=True)
    manifest = mod / "mod.toml"
    manifest.write_text('[mod]\ntitle_ids="0005000012345678"\ncode_hooks=["02000000"]\n')
    hooked, compiled = matches_clean("--mods-dir", mod.parent)
    assert hooked["code_mods"] and sorted(compiled) == ["mod_game_000.o", "recomp_tables.o"]
    checksum = subprocess.check_output([tool, "checksum", program], text=True).split()[0]
    manifest.write_text('[mod]\ntitle_ids="0005000012345678"\npatches=["patch.txt"]\n')
    (mod / "patch.txt").write_text(f"[patch]\nmoduleMatches={checksum}\n0x02000000=li r3,42\n")
    patched, compiled = matches_clean("--mods-dir", mod.parent)
    assert patched["code_mods"] != hooked["code_mods"]
    assert sorted(compiled) == ["mod_game_ir_02000000.o", "recomp_tables.o"], compiled
    assert build()[0] == original

    bridge = runtime / "llvm_bridge.h"
    bridge.write_text(bridge.read_text() + "\nint changed_bridge(void) { return 3; }\n")
    assert matches_clean()[1] == ["llvm_bridge.o"]
    shutil.copy(repo / "runtime/llvm_bridge.h", bridge)

    # A same-size change with the original timestamp must affect code and the source hash table.
    before = program.stat()
    program.write_bytes(rpx().replace(b"\x38\x60\x00\x00", b"\x38\x60\x00\x09"))
    os.utime(program, ns=(before.st_atime_ns, before.st_mtime_ns))
    _, compiled = matches_clean()
    assert sorted(compiled) == ["mod_game_ir_02000000.o", "recomp_tables.o"]
    assert len(build(OPT="-O1")[2]) == 4
    # Options with extra inputs are deliberately outside the cache's contract.
    _, custom, compiled = build(OPT="-O1 -fno-inline")
    assert len(compiled) == 4 and "objects_reused" not in custom
    assert len(build("--slot", "root")[2]) == 4
    assert len(build("--backend", "c")[2]) == 3
    assert build("--backend", "c")[2] == []

    # A replacement driver can print exactly the same version.
    driver = scratch / "cc"
    driver.write_text('#!/bin/sh\nexec cc "$@"\n')
    driver.chmod(0o755)
    assert len(build(CC=str(driver))[2]) == 4
    assert build(CC=str(driver))[2] == []
    driver.write_text(driver.read_text() + "# changed\n")
    assert len(build(CC=str(driver))[2]) == 4

    # The driver and its version stay identical when only a linked library changes.
    library = scratch / "libtestdriver.so"

    def replace_library(value):
        subprocess.run(["cc", "-shared", "-fPIC", "-x", "c", "-", "-o", library],
                       input=f"int marker(void) {{ return {value}; }}", text=True, check=True)

    replace_library(1)
    subprocess.run(["cc", "-x", "c", "-", f"-L{scratch}", f"-Wl,-rpath,{scratch}", "-ltestdriver",
                    "-o", driver], input="""
        #include <unistd.h>
        int marker(void);
        int main(int argc, char **argv) {
            if (marker() < 0) return 1;
            argv[0] = "cc";
            execvp("cc", argv);
            return 1;
        }
    """, text=True, check=True)
    assert len(build(CC=str(driver))[2]) == 4
    assert build(CC=str(driver))[2] == []
    replace_library(2)
    assert len(build(CC=str(driver))[2]) == 4
    for name in ("ppc.h", "recomp_abi.h"):
        header = runtime / name
        header.write_text(header.read_text() + "\n")
        assert len(build()[2]) == 4

    # An unusable cache must still give a correct full build.
    cache.chmod(0o755)
    uncached, info, compiled = build()
    assert len(compiled) == 4 and "objects_reused" not in info
    assert uncached == build(RECOMP_NO_CACHE="1")[0]
    cache.chmod(0o700)

    kept = scratch / "kept"
    subprocess.run([tool, source.parent, "--runtime", runtime, "--no-host", "--nand", "--keep-build",
                    "-o", kept], env=env, check=True, stdout=subprocess.PIPE)
    assert "objects_reused" not in json.loads((kept / "game.so.build.json").read_text())
    assert len(list((kept / "build").glob("*.o"))) == 4


def check_limit():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        obj = root / "test.o"
        obj.write_bytes(b"object")
        old = object_cache.LIMIT
        try:
            object_cache.LIMIT = 40
            object_cache.save(root, {obj: "1" * 64})
            os.utime(root / ("1" * 64), (1, 1))
            object_cache.save(root, {obj: "2" * 64})
            assert not (root / ("1" * 64)).exists() and (root / ("2" * 64)).exists()
            restored = root / "restored.o"
            with patch("os.replace", side_effect=OSError("failed to publish")):
                assert not object_cache.restore(root / ("2" * 64), restored)
            assert not restored.exists() and not list(root.glob(".writing-*"))
            assert object_cache.restore(root / ("2" * 64), restored)
            assert restored.read_bytes() == obj.read_bytes()
        finally:
            object_cache.LIMIT = old


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(sys.argv[1]).resolve(), Path(tmp))
    check_limit()
    print("object cache: ok")
