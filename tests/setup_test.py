"""scripts/setup.sh builds only what it is asked for, whatever else the dump lacks. The dump and the NAND are
made up, and stand-ins for cargo and rpxrecomp log their arguments."""
import os
import pathlib
import subprocess
import tempfile

SETUP = pathlib.Path(__file__).resolve().parent.parent / "scripts" / "setup.sh"

with tempfile.TemporaryDirectory() as scratch:
    scratch = pathlib.Path(scratch)
    log = scratch / "log"
    tools = {"bin/cargo": "exit 0", "target/release/rpxrecomp": f'echo "$@" >> "{log}"'}
    for name, body in tools.items():
        path = scratch / name
        path.parent.mkdir(parents=True)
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
    config.write_text('<system><default_title_id type="hexBinary" length="8">0005001010040100</default_title_id></system>')
    environment = {key: value for key, value in os.environ.items() if key not in ("FW_BODY", "RECOMP_NAND", "JOBS", "RPX_PROGRESS")}
    environment |= {"RECOMP_IN_SHELL": "1", "RPX_SKIP_HOST": "1", "CARGO_TARGET_DIR": str(scratch / "target"),
                    "PATH": f"{scratch / 'bin'}:{os.environ['PATH']}"}

    def setup(*arguments):
        log.write_text("")
        run = subprocess.run([SETUP, "--dumps", dump, "--nand", nand, "--out", out, "--fw", firmware, "--jobs", "1", *arguments],
                             env=environment, text=True, capture_output=True)
        return run.returncode, run.stdout + run.stderr, log.read_text()

    out.mkdir()
    status, output, calls = setup("--skip", "menu", "--skip", "set")
    assert status == 0, output
    assert f"iosu {firmware} -o {out}/iosu" in calls and f"root.rpx -o {out}/root" in calls, calls
    assert "bundles/" not in calls, calls
    # The other apps do not need it either.
    status, output, calls = setup("--skip", "menu")
    assert status == 0 and f"-o {out}/bundles/set" in calls, output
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
    status, output, calls = setup()
    assert status and "configured Menu 10040100 is missing" in output and "iosu" not in calls, output
    config.write_text("<system/>")
    other = dump / "storage_mlc01/sys/title/00050010/10040200/code/men.rpx"
    other.parent.mkdir(parents=True)
    other.write_text("x")
    status, output, calls = setup("--title", "menu")
    assert status == 0 and f"10040200 -o {out}/bundles/menu" in calls, output
print("setup: ok")
