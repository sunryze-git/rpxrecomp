"""scripts/setup.sh builds only what it is asked for, whatever else the dump lacks. The dump and the NAND are
made up, and stand-ins for cargo and rpxrecomp log their arguments and leave small builds."""

import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

REPO = pathlib.Path(__file__).resolve().parent.parent
SETUP = REPO / "scripts" / "setup.sh"
sys.path.append(str(REPO / "packaging/linux/tests"))
from fixtures import populate, rpx

# Which program a title has is the real tool's answer.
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
    log = scratch / "log"
    tools = {
        "bin/cargo": "exit 0",
        "bin/make": 'mkdir -p "$HOST"; for name in $FAKE_HOST; do echo x >"$HOST/$name"; done',
        "target/release/rpxrecomp": f'exec "{REPO}/tests/fake_rpxrecomp.sh" "$@"',
    }
    for name, body in tools.items():
        path = scratch / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f"#!/bin/sh\n{body}\n")
        path.chmod(0o755)
    dump, nand, out, firmware = (scratch / name for name in ("dump", "nand", "out", "fw-body.bin"))
    firmware.write_text("fw")
    settings = dump / "storage_mlc01/sys/title/00050010/10047100/code/settings.rpx"
    menu = dump / "storage_mlc01/sys/title/00050010/10040100/code/men.rpx"
    config = nand / "slc/config/system.xml"
    for file in (settings, dump / "system/title/00050010/1000400a/code/root.rpx", config, nand / "nand.json"):
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text("x")
    # The NAND starts a Menu that the dump does not have.
    config.write_text(
        '<system><default_title_id type="hexBinary" length="8">0005001010040100</default_title_id></system>'
    )
    environment = {
        key: value
        for key, value in os.environ.items()
        if key not in ("FW_BODY", "RECOMP_NAND", "JOBS", "RPX_PROGRESS", "RPX_TARGET")
    }
    environment |= {
        "RECOMP_IN_SHELL": "1",
        "RPX_SKIP_HOST": "1",
        "CARGO_TARGET_DIR": str(scratch / "target"),
        "FAKE_LOG": str(log),
        "FAKE_RUNTIME": str(REPO / "runtime"),
        "FAKE_REAL": RPXRECOMP,
        "PATH": f"{scratch / 'bin'}:{os.environ['PATH']}",
    }

    def setup(*arguments, nand=nand, out=out, log=log, **extra):
        log.write_text("")
        run = subprocess.run(
            [SETUP, "--dumps", dump, "--nand", nand, "--out", out, "--fw", firmware, "--jobs", "1", *arguments],
            env=environment | {"FAKE_LOG": str(log)} | extra,
            text=True,
            capture_output=True,
        )
        return run.returncode, run.stdout + run.stderr, log.read_text()

    out.mkdir()
    status, output, calls = setup("--skip", "menu", "--skip", "set")
    assert status == 0, output
    assert f"iosu {firmware} -o {out}/iosu" in calls and f"root.rpx -o {out}/root" in calls, calls
    assert "bundles/" not in calls, calls
    # Frontends can ask for a positive list without knowing the other system apps.
    status, output, calls = setup("--part", "set", "--part", "root", RPX_PROGRESS="1")
    assert status == 0 and "bundles/set" in calls and "root.rpx" in calls and "iosu " not in calls, output
    assert "rpx-progress: stage 1 2 root" in output and "rpx-progress: stage 2 2 set" in output
    for extra in (("--part", "unknown"), ("--title", "set"), ("--only", "set"), ("--skip", "menu"), ("--no-build",)):
        assert setup("--part", "root", *extra)[0], extra
    # The other apps do not need it either.
    status, output, calls = setup("--skip", "menu")
    assert status == 0 and f"-o {out}/bundles/set" in calls, output
    # Tickets alone are pulled from the console and added, and nothing else is touched.
    agent, pulled = scratch / "bin/agent", scratch / "pulled"
    agent.write_text(f'#!/bin/sh\necho "$@" >>"{pulled}"\n')
    agent.chmod(0o755)
    status, output, calls = setup("--pull", "--tickets", "--console", "wiiu", CAFE_DEBUG=str(agent))
    assert status == 0 and calls == f"nand tickets {dump} {nand}\n", output
    assert pulled.read_text() == f"--console wiiu sd pull /vol/system_slc/rights {dump}/system/rights\n"
    status, output, calls = setup("--tickets")
    assert status == 0 and calls == f"nand tickets {dump} {nand}\n", output
    for extra in (("--otp", firmware), ("--part", "set"), ("--only", "set")):
        assert setup("--tickets", *extra)[0], extra
    assert setup("--tickets", nand=scratch / "none")[0]
    # Asked for, it is missed, before anything is built.
    for arguments in ((), ("--title", "menu"), ("--title", "set")):
        status, output, calls = setup(*arguments)
        assert status and "configured Menu 10040100 is missing" in output and "iosu" not in calls, output
    status, output, calls = setup("--only", "menu")
    assert status and "unavailable title: menu" in output and not calls, output
    # Once it is there, it is built.
    menu.parent.mkdir(parents=True)
    menu.write_text("x")
    status, output, calls = setup("--title", "menu")
    assert status == 0 and f"-o {out}/bundles/menu" in calls and "bundles/set" not in calls, output
    # An app asked for by name is not left out, and nothing is built without it.
    for name in ("mii", "nonsense"):
        status, output, calls = setup("--title", "set", "--title", name)
        assert status and f"unavailable title: {name}" in output and "iosu" not in calls, output
    # A folder without a program is no Menu, also when none is configured.
    menu.rename(menu.with_name("men.txt"))
    (nand / "mlc/sys/title/00050010/10040100/code/men.rpx").unlink()
    status, output, calls = setup()
    assert status and "configured Menu 10040100 is missing" in output and "iosu" not in calls, output
    config.write_text("<system/>")
    other = dump / "storage_mlc01/sys/title/00050010/10040200/code/men.rpx"
    other.parent.mkdir(parents=True)
    other.write_text("x")
    status, output, calls = setup("--title", "menu")
    assert status == 0 and f"10040200 -o {out}/bundles/menu" in calls, output
    # The other apps are those of the Menu's region, in the console's settings or else in the dump.
    status, output, calls = setup("--title", "set")
    assert status and "unavailable title: set" in output, output
    american, settings = settings, dump / "storage_mlc01/sys/title/00050010/10047200/code/settings.rpx"
    home_menu = dump / "storage_mlc01/sys/title/00050030/1001020a/code/hbm.rpx"
    for file in (settings, home_menu):
        file.parent.mkdir(parents=True)
        file.write_text("x")
    status, output, calls = setup("--title", "set", "--title", "hbm")
    assert status == 0 and f"10047200 -o {out}/bundles/set" in calls and f"1001020a -o {out}/bundles/hbm" in calls, (
        output
    )
    # The dump wins per app. A folder with just metadata does not hide the installed program.
    home_dir = nand / "mlc/sys/title/00050030/1001020a"
    assert (home_dir / "code/hbm.rpx").is_file()
    assert f"{home_menu.parents[1]} -o {out}/bundles/hbm" in calls
    home_menu.rename(home_menu.with_suffix(".txt"))
    status, output, calls = setup("--only", "hbm")
    assert status == 0 and f"{home_dir} -o {out}/bundles/hbm" in calls and "--slot hbm" in calls, output
    home_menu.with_suffix(".txt").rename(home_menu)
    shutil.rmtree(home_dir)
    config.write_text(
        '<system><default_title_id type="hexBinary" length="8">0005001010040200</default_title_id></system>'
    )
    other.rename(other.with_name("men.txt"))
    status, output, calls = setup("--only", "set")
    assert status == 0 and f"10047200 -o {out}/bundles/set" in calls, output
    # Without a Menu there, the region is that of the one in the NAND.
    config.write_text("<system/>")
    installed = nand / "mlc/sys/title/00050010"
    shutil.rmtree(installed)
    (installed / "10040200/code").mkdir(parents=True)
    (installed / "10040200/code/men.rpx").write_text("x")
    status, output, calls = setup("--only", "set")
    assert status == 0 and f"10047200 -o {out}/bundles/set" in calls, output
    # Without any Menu, an app is the first one in the dump.
    shutil.rmtree(installed)
    status, output, calls = setup("--only", "hbm")
    assert status == 0 and f"1001020a -o {out}/bundles/hbm" in calls, output
    other.with_name("men.txt").rename(other)
    shutil.rmtree(home_menu.parents[1])

    # Downloads go to the dump before the NAND is made or anything is built, and a failed one ends the setup.
    otp = scratch / "otp.bin"
    otp.write_text("not an OTP dump")
    status, output, calls = setup("--otp", otp, "--region", "eur", "--only", "set")
    download = f"nus system --otp {otp} --to {dump} --fw {firmware} --region eur"
    assert calls.splitlines()[0] == download and f"10047200 -o {out}/bundles/set" in calls, output
    assert "nus system" not in setup("--only", "set")[2]
    status, output, calls = setup("--otp", otp, "--only", "set", FAKE_DOWNLOAD_FAILS="1")
    assert status and calls.splitlines() == [download.removesuffix(" --region eur")], output
    # Without a NAND, --only is refused before the dump changes.
    status, output, calls = setup("--otp", otp, "--only", "set", nand=scratch / "no-nand")
    assert status and "--only needs an initialized NAND" in output and not calls, output
    # The checksums of a pulled dump follow what was downloaded, also when some of it failed.
    sums = dump / "SHA256SUMS"
    for fails in ("", "1"):
        sums.write_text("old")
        setup("--otp", otp, "--only", "set", FAKE_DOWNLOAD_FAILS=fails)
        subprocess.run(["sha256sum", "--check", "--quiet", "SHA256SUMS"], cwd=dump, check=True)
    sums.unlink()

    # A tool that ends well without a usable build is no success, whichever part it is and however it is
    # asked for. Neither does the setup go on to the next part.
    everything = ("--skip", "nothing")
    ways = ("nothing", "no-library", "empty", "truncated", "old", "no-sources", "other", "changed")
    asked = (
        (everything, "iosu ", "iosu"),
        (everything, "root.rpx", "root"),
        (("--title", "set"), "10047200", "set"),
        (("--only", "set"), "10047200", "set"),
        (("--title", "set"), "10040200", "menu"),
        (("--skip", "menu", "--skip", "set"), "root.rpx", "root"),
    )

    def broken(case):
        (arguments, match, part), way = case
        with tempfile.TemporaryDirectory(dir=scratch) as own:
            own = pathlib.Path(own)
            shutil.copytree(nand, own / "nand")
            status, output, calls = setup(
                *arguments, nand=own / "nand", out=own / "out", log=own / "log", FAKE_BREAK=way, FAKE_MATCH=match
            )
        assert status and f"the build of {part} ended" in output and "Built in" not in output, (way, output)
        assert match in calls.splitlines()[-1], calls

    # Each has its own NAND and output, so they run side by side. The real rpxrecomp locks the NAND, but the
    # stand-in does not.
    with ThreadPoolExecutor(os.cpu_count()) as pool:
        list(pool.map(broken, [(what, way) for what in asked for way in ways]))
    shutil.rmtree(out, ignore_errors=True)
    status, output, calls = setup("--only", "set")
    assert status == 0 and "Built in" in output and [path.name for path in out.iterdir()] == ["bundles"], output
    status, output, calls = setup(*everything)
    assert status == 0 and "Built in" in output, output
    # A tool that has nothing to do leaves the earlier build, which still fits.
    for arguments in (everything, ("--only", "set")):
        status, output, calls = setup(*arguments, FAKE_BREAK="nothing")
        assert status == 0 and "Built in" in output, output
    # Once the program is another one, it does not. The same for the Menu of another region in its place.
    settings.write_text("changed")
    status, output, calls = setup("--only", "set", FAKE_BREAK="nothing")
    assert status and "the build of set ended" in output, output
    other.rename(other.with_name("men.txt"))
    menu.with_name("men.txt").rename(menu)
    settings = american
    status, output, calls = setup("--only", "menu", FAKE_BREAK="nothing")
    assert status and "10040100 -o" in calls and "the build of menu ended" in output, output
    # For Windows the builds are DLLs, and a library for Linux does not stand in for one.
    windows = {"RPX_TARGET": "x86_64-w64-windows-gnu"}
    status, output, calls = setup(*everything, **windows)
    assert status and "the build of iosu ended" in output, output
    status, output, calls = setup(*everything, FAKE_SUFFIX="dll", **windows)
    assert status == 0 and (out / "bundles/set/settings.dll").exists(), output

    # The build has to be of the title's program. Without a choice in cos.xml that is its only one.
    code = settings.parent
    only = ("--only", "set")
    status, output, calls = setup(*only)
    assert status == 0, output
    (code / "next.rpx").write_text("next")
    status, output, calls = setup(*only)
    assert status and "expected one .rpx or a cos.xml" in output and "Built in" not in output and not calls, output
    status, output, calls = setup("--title", "set", "--skip", "menu")
    assert status and "expected one .rpx or a cos.xml" in output, output
    # An earlier build of another program beside it does not count.
    choice = '<app><argstr type="string">{}</argstr></app>'
    (code / "cos.xml").write_text(choice.format("next.rpx"))
    assert (out / "bundles/set/settings.so").exists()
    status, output, calls = setup(*only, FAKE_BREAK="nothing")
    assert status and "the build of set ended" in output and "Built in" not in output, output
    for way in (None, "nothing"):
        status, output, calls = setup(*only, FAKE_BREAK=way or "")
        assert status == 0 and (out / "bundles/set/next.so").exists(), output
    # Its extension can be in any letter case, beside another program and alone.
    (code / "app.RPX").write_text("app")
    (code / "cos.xml").write_text(choice.format("APP.rpx"))
    status, output, calls = setup(*only, FAKE_BREAK="nothing")
    assert status and "the build of set ended" in output, output
    status, output, calls = setup(*only)
    assert status == 0 and (out / "bundles/set/app.so").exists(), output
    for name in ("next.rpx", "settings.rpx", "cos.xml"):
        (code / name).unlink()
    shutil.rmtree(out, ignore_errors=True)
    status, output, calls = setup("--title", "set", "--skip", "menu")
    assert status == 0 and (out / "bundles/set/app.so").exists(), output

    # The host is the one for the target, and the one to run.
    for target, right, wrong in (
        ({}, "cafe", "cafe.exe"),
        ({"RPX_TARGET": "x86_64-w64-windows-gnu", "FAKE_SUFFIX": "dll"}, "cafe.exe", "cafe"),
    ):
        for left in ("", wrong):
            shutil.rmtree(out, ignore_errors=True)
            status, output, calls = setup("--skip", "menu", RPX_SKIP_HOST="", FAKE_HOST=left, **target)
            assert (
                status and "the build of host ended" in output and "Built in" not in output and not calls.count("iosu")
            ), output
        for left in (right, "cafe cafe.exe"):
            shutil.rmtree(out, ignore_errors=True)
            status, output, calls = setup("--skip", "menu", RPX_SKIP_HOST="", FAKE_HOST=left, **target)
            assert status == 0 and output.endswith(f"{out}/host/{right}\n"), output

    # Asking for an app and skipping it is a mistake. Skipping another one is not.
    for option in ("--title", "--only"):
        status, output, calls = setup(option, "set", "--skip", "set")
        assert status and "set is both asked for and skipped" in output and not calls, output
    status, output, calls = setup("--title", "set", "--skip", "menu")
    assert status == 0 and "bundles/set" in calls and "bundles/menu" not in calls, output
    # The NAND has the root program too, for who no longer has the dump. That of the dump comes first.
    kept = nand / "slc/title/00050010/1000400a/code/root.rpx"
    kept.parent.mkdir(parents=True)
    kept.write_text("x")
    dumped = dump / "system/title/00050010/1000400a/code/root.rpx"
    status, output, calls = setup("--skip", "menu", "--skip", "set")
    assert status == 0 and f"{dumped} -o {out}/root" in calls, output
    gone = dump.rename(scratch / "gone")
    status, output, calls = setup("--skip", "menu", "--skip", "set")
    assert status == 0 and f"{kept} -o {out}/root" in calls and f"-o {out}/iosu" in calls, output
    status, output, calls = setup("--skip", "menu", nand=scratch / "none")
    assert status and "sys/title not found" in output and not calls, output
    # No dump, no configured Menu. Use the installed Menu's region for every app.
    storage = scratch / "storage only"
    us_menu = storage / "mlc/sys/title/00050010/10040100"
    us_home = storage / "mlc/sys/title/00050030/1001010a"
    for file in (
        storage / "nand.json",
        storage / kept.relative_to(nand),
        us_menu / "code/men.rpx",
        us_home / "code/HOME.RPX",
    ):
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text("x")
    status, output, calls = setup(nand=storage, RPX_PROGRESS="1")
    assert status == 0 and f"{us_menu} -o {out}/bundles/menu" in calls and f"{us_home} -o {out}/bundles/hbm" in calls, (
        output
    )
    assert "rpx-progress: stage 4 4 hbm" in output, output
    (us_home / "code/HOME.RPX").unlink()
    (us_home / "code/cos.xml").write_text(choice.format("HOME.RPX"))
    for option in ("--part", "--only", "--title"):
        status, output, calls = setup(option, "hbm", nand=storage)
        assert status and "mlc/sys/title/00050030/1001010a/code/HOME.RPX" in output and " -o " not in calls, output
    gone.rename(dump)
    shutil.rmtree(nand / "slc/title")
    # A NAND that was not made is noticed as well.
    status, output, calls = setup("--nand", scratch / "none", "--no-build", FAKE_BREAK="nand")
    assert status and "made no NAND" in output, output

    # A packaged Cafe builds with what is in the package, which stays as it is, and into the user's directories.
    package, home = scratch / "a package", scratch / "a home"
    for name in ("setup.sh", "system-titles.txt"):
        (package / "scripts").mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / "scripts" / name, package / "scripts" / name)
    shutil.copytree(REPO / "runtime", package / "runtime")
    (package / "bin").mkdir()
    shutil.copy(REPO / "tests/fake_rpxrecomp.sh", package / "bin/rpxrecomp")
    tools = package / "toolchain/bin"
    tools.mkdir(parents=True)
    real_cc = shutil.which("cc")
    (tools / "cc").write_text(f'#!/bin/sh\necho cc >>"$FAKE_LOG"\nPATH="{os.environ["PATH"]}" exec "{real_cc}" "$@"\n')
    # None of these may run. The first cc in PATH can be ccache, which looks for the next one itself.
    forbidden = scratch / "forbidden"
    forbidden.mkdir()
    for name in ("cargo", "nix", "make", "cc"):
        (forbidden / name).write_text('#!/bin/sh\necho "forbidden $0" >>"$FAKE_LOG"\nexit 1\n')
    for tool in [tools / "cc", *forbidden.iterdir()]:
        tool.chmod(0o755)
    shutil.copytree(dump, home / "data/rpxrecomp/dumps/console")
    (home / "data/rpxrecomp/dumps/fw").mkdir()
    shutil.copy(firmware, home / "data/rpxrecomp/dumps/fw/fw-body.bin")
    packaged = {
        key: value
        for key, value in environment.items()
        if key not in ("RECOMP_IN_SHELL", "RPX_SKIP_HOST", "CARGO_TARGET_DIR")
    }
    packaged |= {
        "HOME": str(home),
        "XDG_DATA_HOME": str(home / "data"),
        "XDG_CACHE_HOME": str(home / "cache"),
        "FAKE_RUNTIME": str(package / "runtime"),
        "PATH": f"{forbidden}:{os.environ['PATH']}",
    }
    before = sorted(package.rglob("*"))
    for path in [package, *before]:
        path.chmod(path.stat().st_mode & ~0o222)
    built = home / "cache/rpxrecomp/recomp"

    def run_packaged(root, *arguments, **extra):
        log.write_text("")
        run = subprocess.run(
            [root / "scripts/setup.sh", "--jobs", "1", "--skip", "menu", *arguments],
            cwd=scratch,
            env=packaged | extra,
            text=True,
            capture_output=True,
            timeout=60,
        )
        return run.returncode, run.stdout + run.stderr, log.read_text()

    try:
        status, output, calls = run_packaged(package, FAKE_BREAK="old", FAKE_MATCH="root.rpx")
        assert status and "the build of root ended" in output, output
        status, output, calls = run_packaged(package)
        assert status == 0 and "forbidden" not in calls and "cc" in calls.splitlines(), output + calls
        assert (
            (built / "iosu/iosu.so").exists()
            and (built / "root/app.so").exists()
            and list((built / "bundles/set").glob("*.so"))
        ), output
        assert (home / "data/rpxrecomp/nand/nand.json").exists() and output.endswith(f"Run: {package}/bin/cafe\n"), (
            output
        )
        assert sorted(package.rglob("*")) == before
        # From another place, the builds still fit.
        moved = scratch / "moved"
        package.rename(moved)
        package = moved
        status, output, calls = run_packaged(moved, FAKE_BREAK="nothing", APPIMAGE="/apps/Cafe.AppImage")
        assert status == 0 and output.endswith("Run: /apps/Cafe.AppImage\n"), output
        # So does the package by a link that its launcher made.
        link = scratch / "link"
        link.symlink_to(moved)
        status, output, calls = run_packaged(moved, FAKE_BREAK="nothing", CAFE_PACKAGE_ROOT=str(link))
        assert status == 0 and output.endswith(f"Run: {link}/bin/cafe\n"), output
        # The launcher names the output, and a relative XDG path does not count.
        shutil.copytree(home / "data/rpxrecomp", home / ".local/share/rpxrecomp")
        status, output, calls = run_packaged(
            moved, XDG_DATA_HOME="data", CAFE_BUILD_ROOT=str(scratch / "a build"), FAKE_RUNTIME=str(moved / "runtime")
        )
        assert status == 0 and (scratch / "a build/root/app.so").exists() and str(home / ".local/share") in calls, (
            output
        )
        # With no explicit --dumps, a missing default dump is fine on an existing setup.
        (home / "data/rpxrecomp/dumps/console").rename(home / "old dump")
        status, output, calls = run_packaged(moved, "--only", "set", FAKE_RUNTIME=str(moved / "runtime"))
        assert status == 0 and "/nand/mlc/sys/title/00050010/10047100 -o " in calls, output
    finally:
        for path in [package, *package.rglob("*")]:
            path.chmod(path.stat().st_mode | 0o200)
# The actual CLI, with a synthetic console and no graphical host build.
with tempfile.TemporaryDirectory() as scratch:
    base = pathlib.Path(scratch)
    populate(base)
    nand, build = base / "console storage", base / "build root"
    env = {
        key: value
        for key, value in os.environ.items()
        if key not in ("CAFE_PACKAGE_ROOT", "RECOMP_MODS_DIR", "RPX_SKIP_HOST", "MAKEFLAGS", "MFLAGS", "HOST")
    }
    env.update(RECOMP_IN_SHELL="1", RECOMP_NAND=str(nand), CAFE_BUILD_ROOT=str(build), JOBS="1")

    def cli(*args, fail=False, **values):
        result = subprocess.run([RPXRECOMP, *args], capture_output=True, text=True, env=env | values)
        assert (result.returncode != 0) == fail, (args, result.stdout, result.stderr)
        return result.stderr if fail else result.stdout

    code = base / "dump/system/title/00050010/1000400a/code"
    for name in ("coreinit", "gx2", "tcl"):
        (code / f"{name}.rpl").write_bytes(rpx())
    game = base / "Game Folder"
    game_id = "0005000012345678"
    # Synthetic records in the same format as tests/nand_install.rs.
    for high in ("00050000", "0005000e", "0005000c"):
        title_id = bytes.fromhex(high + game_id[8:])
        digest = hashlib.sha1(title_id).digest()
        ticket = base / f"dump/system/rights/ticket/apps/{digest[2] & 15:04x}/{digest[3] & 31:08x}.tik"
        ticket.parent.mkdir(parents=True, exist_ok=True)
        ticket.write_bytes(bytes(0x1DC) + title_id + bytes(0x2A4 - 0x1E4))
    assert "title import" in cli("title", "--help")
    for args in (("list", "--nand", ""), ("build", "--out", "--nand"), ("import", ""), ("list", "--out", "bad")):
        assert "usage:" in cli("title", *args, fail=True)
    home = base / "dump/storage_mlc01/sys/title/00050030/1001010a/code/hbm.rpx"
    home.parent.mkdir(parents=True)
    home.write_bytes(rpx())
    cli("setup", "--dumps", base / "dump", "--no-build")
    assert (nand / "nand.json").is_file()
    (base / "dump").rename(base / "old dump")

    # Finding all three OS libraries gets as far as the synthetic TCL's missing exports.
    def check_home():
        error = cli("setup", "--dumps", base / "dump", "--part", "hbm", fail=True)
        assert "tcl has no AddrCreate export" in error, error

    check_home()
    # Adding the dumped program must still work without a complete set of dumped libraries.
    home.parent.mkdir(parents=True)
    home.write_bytes(rpx())
    check_home()
    code.mkdir(parents=True)
    (code / "coreinit.rpl").write_bytes(rpx())
    check_home()
    # A complete dump wins even when the installed files are present but unusable.
    for name in ("gx2", "tcl"):
        (code / f"{name}.rpl").write_bytes(rpx())
    installed_tcl = nand / "slc/title/00050010/1000400a/code/tcl.rpl"
    installed_tcl.write_bytes(b"invalid")
    check_home()
    installed_tcl.write_bytes(rpx())
    for high in ("0005000e", "0005000c"):
        other = base / high
        shutil.copytree(game, other)
        (other / "code/app.xml").write_text(f"<title_id>{high}12345678</title_id>")
        result = json.loads(cli("nand", "install", other, nand, "--json"))
        assert result["action"] == "installed" and "game" not in result, result
    result = json.loads(cli("nand", "install", game, nand, "--json"))
    assert result == {"version": 1, "id": game_id, "action": "installed", "game": game_id, "name": "game"}, result
    assert "already installed " + game_id + " (game)" in cli("nand", "install", game, nand)
    result = json.loads(cli("nand", "install", base / "0005000e", nand, "--json"))
    assert result["game"] == game_id and result["action"] == "unchanged", result
    assert "expected a game ID" in cli("title", "build", result["id"], fail=True)
    assert "usage:" in cli("title", "build", "../not-a-game", fail=True)
    pack = nand / "mods/broken"
    pack.mkdir(parents=True)
    (pack / "mod.toml").write_text(f"[mod]\ntitle_ids={game_id}\npatches='missing.txt'\n")
    assert "missing.txt" in cli("title", "build", game_id, fail=True)
    # The synthetic system libraries have no exports. The real profile must reject them,
    # leaving the installation in place and no partial bundle. The update overlays the base.
    (game / "code/game.rpx").write_bytes(b"not a program")
    error = cli("title", "import", game, fail=True, RECOMP_MODS_DIR=str(base / "no mods"))
    assert "installation succeeded" in error and "tcl has no AddrCreate export" in error, error
    assert (nand / "mlc/usr/title/00050000/12345678/code/game.rpx").read_bytes() == b"not a program"
    assert not list(build.rglob("*.so")) and not (build / "host").exists()
    (nand / "mlc/usr/title/00050000/12345678/code/app.xml").write_text("<title_id>0005000000000001</title_id>")
    assert "expected " + game_id in cli("title", "build", game_id, fail=True)
print("setup: ok")
