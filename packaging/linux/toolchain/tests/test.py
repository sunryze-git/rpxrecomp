"""test.py <root> [<system>]: whether <root>/toolchain, from ../../toolchain.sh, builds and runs recompiled
programs on a system without developer tools or network. <system> is the root directory of one, such as an
extracted container image; without it, one is made up of the host's glibc alone. The recompiler is the package's
<root>/bin/rpxrecomp, or without one Cargo builds it, for systems with at least the host's glibc. Needs Cargo, Make,
a C++ compiler, bwrap and readelf. The programs are made up, no console files are used."""

import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
# Neither the payload nor what it builds may need a newer glibc.
GLIBC = (2, 28)
GLIBC_LIBRARIES = ("libc.so.6", "libm.so.6", "libdl.so.2", "libpthread.so.0", "librt.so.1", "libutil.so.1")
LOADER = "ld-linux-x86-64.so.2"
# What scripts/setup.sh, the generated Makefiles and runtime/*.mk run.
TOOLS = """awk bash basename cat chmod clang cp cut dirname du env find grep head ld make mkdir mktemp mv nproc od printf python3 readlink realpath
rm sed sha256sum size sort stat tail test touch tr uname wc xargs"""


def words(*values):
    return struct.pack(f">{len(values)}I", *values)


def program():
    """An RPX whose entry point calls a function that returns (r3 + r4) squared."""
    code = words(0x7C0802A6, 0x4800000D, 0x7C0803A6, 0x4E800020, 0x7C632214, 0x7C6319D6, 0x4E800020)
    information = bytes(0x2C) + words(0x10000) + bytes(0x30)
    names = b"\0.text\0.info\0.names\0"
    # Name, type, flags, address and contents.
    sections = [
        (0, 0, 0, 0, b""),
        (1, 1, 6, 0x02000000, code),
        (7, 0x80000004, 0, 0, information),
        (13, 3, 0, 0, names),
    ]
    table, contents = b"", b""
    start = 0x34 + 40 * len(sections)
    for name, kind, flags, address, data in sections:
        table += words(name, kind, flags, address, start + len(contents) if data else 0, len(data), 0, 0, 4, 0)
        contents += data + bytes(-len(data) % 4)
    header = (
        b"\x7fELF\x01\x02\x01"
        + bytes(9)
        + struct.pack(">HHIIIIIHHHHHH", 0xFE01, 20, 1, 0x02000000, 0, 0x34, 0, 0x34, 0, 0, 40, len(sections), 3)
    )
    return header + table + contents


def firmware():
    """An fw.img body whose MCP calls a function that returns r0 + r1."""
    code = words(0xE1A0200E, 0xEB000001, 0xE12FFF12, 0xE1A00000, 0xE0800001, 0xE12FFF1E)
    note = bytes(12) + words(0x0B, 1, 0x09, 0x05000000, 0x7D, 70, 0x7E, 0x1000, 0x7F, 0x05100000)
    start = 0x34 + 2 * 32
    header = (
        b"\x7fELF\x01\x02\x01"
        + bytes(9)
        + struct.pack(">HHIIIIIHHHHHH", 2, 40, 1, 0x05000000, 0x34, 0, 0, 0x34, 32, 2, 0, 0, 0)
    )
    segments = words(1, start, 0x05000000, 0x05000000, len(code), len(code), 0x100005, 4)
    segments += words(4, start + len(code), 0, 0, len(note), len(note), 4, 4)
    return bytes(0x604) + header + segments + code + note


def check_elf(path, where):
    """Checks what a program or library needs from the system."""
    text = subprocess.run(["readelf", "-dVW", path], check=True, text=True, stdout=subprocess.PIPE).stdout
    name = path.relative_to(where)
    for version in re.findall(r"Name: GLIBC_(\d+)\.(\d+)", text):
        assert tuple(map(int, version)) <= GLIBC, f"{name} needs glibc {'.'.join(version)}"
    # LD_LIBRARY_PATH has precedence over RUNPATH, not over RPATH.
    assert "(RUNPATH)" not in text, f"{name} has a RUNPATH"
    paths = re.findall(r"\(RPATH\).*\[(.*)\]", text)
    assert all(part.startswith("$ORIGIN") for value in paths for part in value.split(":")), f"{name}: {paths}"
    return paths, set(re.findall(r"\(NEEDED\).*\[(.*)\]", text))


def elf_files(directory):
    for path in directory.rglob("*"):
        if path.is_file() and not path.is_symlink():
            with path.open("rb") as file:
                if file.read(4) == b"\x7fELF":
                    yield path


def main():
    toolchain = Path(sys.argv[1]).resolve() / "toolchain"
    system = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
    programs = list(elf_files(toolchain))
    assert programs, f"nothing in {toolchain}"
    for path in programs:
        check_elf(path, toolchain)
    for path in toolchain.rglob("*"):
        if path.is_file() and not path.is_symlink():
            data = path.read_bytes()
            for leak in (str(Path.home()).encode() + b"/", b"/nix/store/", str(toolchain).encode()):
                assert leak not in data, f"{path.relative_to(toolchain)} has {leak.decode()}"

    with tempfile.TemporaryDirectory(prefix="cafe-toolchain-") as scratch:
        scratch = Path(scratch)
        cafe, work = scratch / "cafe", scratch / "work"
        for directory in (cafe / "bin", cafe / "tests", work):
            directory.mkdir(parents=True)
        recompiler = toolchain.parent / "bin/rpxrecomp"
        if not recompiler.exists():
            target = os.environ.get("CARGO_TARGET_DIR", str(scratch / "target"))
            subprocess.run(
                [
                    "cargo",
                    "build",
                    "--locked",
                    "-j2",
                    "--bin",
                    "rpxrecomp",
                    "--target-dir",
                    target,
                    "--manifest-path",
                    REPO / "Cargo.toml",
                ],
                check=True,
            )
            recompiler = Path(target) / "debug/rpxrecomp"
        shutil.copy(recompiler, cafe / "bin")
        shutil.copytree(REPO / "runtime", cafe / "runtime")
        shutil.copy(HERE / "inside.sh", cafe / "tests")
        (cafe / "tests/tools.txt").write_text(TOOLS)
        (cafe / "tests/program.rpx").write_bytes(program())
        (cafe / "tests/fw-body.bin").write_bytes(firmware())

        place = "/moved here/cafe/toolchain"
        command = ["bwrap", "--unshare-all", "--die-with-parent", "--clearenv"]
        if system:
            for entry in sorted(system.iterdir()):
                if entry.is_symlink():
                    command += ["--symlink", os.readlink(entry), f"/{entry.name}"]
                elif entry.is_dir() and entry.name not in ("dev", "proc", "tmp"):
                    command += ["--ro-bind", entry, f"/{entry.name}"]
        else:
            cache = subprocess.run(["ldconfig", "-p"], check=True, text=True, stdout=subprocess.PIPE).stdout
            command += [
                "--ro-bind",
                f"/lib64/{LOADER}",
                f"/lib64/{LOADER}",
                "--symlink",
                f"{place}/bin/bash",
                "/bin/sh",
            ]
            for name in GLIBC_LIBRARIES:
                path = re.search(rf"^\s*{re.escape(name)} \(libc6,x86-64.*=> (.*)$", cache, re.M)[1]
                command += ["--ro-bind", path, path]
        command += [
            "--proc",
            "/proc",
            "--dev",
            "/dev",
            "--tmpfs",
            "/tmp",
            "--ro-bind",
            toolchain,
            place,
            "--ro-bind",
            cafe,
            "/cafe",
            "--bind",
            work,
            "/work",
            f"{place}/bin/bash",
            "/cafe/tests/inside.sh",
            place,
        ]
        subprocess.run(command, check=True)
        bundles = work / "my program/app.so", work / "my iosu/iosu.so"
        for path in bundles:
            paths, libraries = check_elf(path, work)
            assert not paths and not libraries, f"{path.name} needs {libraries} in {paths}"
            for leak in (b"moved here", b"/nonexistent"):
                assert leak not in path.read_bytes(), f"{path.name} has {leak.decode()}"
        # What the payload compiled works, for each level that this CPU runs.
        subprocess.run(
            [
                os.environ.get("CXX", "c++"),
                "-std=c++20",
                f"-I{REPO}/runtime",
                f"-I{REPO}/tests",
                "-rdynamic",
                "-o",
                scratch / "run",
                HERE / "run.cpp",
                REPO / "tests/ir_host.cpp",
            ],
            check=True,
        )
        subprocess.run([scratch / "run", *bundles], check=True)
        subprocess.run(
            ["make", "-C", REPO / "tests", "check-ppc-diff", f"CLANG={toolchain}/bin/clang", f"BUILD={scratch}/tests"],
            check=True,
        )
    print("toolchain: ok")


if __name__ == "__main__":
    main()
