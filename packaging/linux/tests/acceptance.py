"""Exercise a Linux Cafe package in a disposable, offline root filesystem."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

from fixtures import populate

HERE = Path(__file__).resolve().parent
HOME = "/tmp/Cafe User"
INPUT = "/tmp/Test Inputs"
WORK = "/tmp/Unrelated Directory"


def sandbox(root, profile, inputs, mounts, command, **extra):
    env = dict(
        HOME=HOME,
        PATH="/usr/bin:/bin",
        LANG="C.UTF-8",
        JOBS="2",
        XDG_CACHE_HOME=HOME + "/Cache Files",
        XDG_CONFIG_HOME=HOME + "/Settings",
        XDG_DATA_HOME=HOME + "/Application Data",
        XDG_STATE_HOME=HOME + "/State",
        XDG_RUNTIME_DIR=HOME + "/Runtime",
        CAFE_DESKTOP_PROMPT="0",
        LP_NUM_THREADS="2",
        RAYON_NUM_THREADS="2",
        **extra,
    )
    args = [
        "bwrap",
        "--unshare-all",
        "--die-with-parent",
        "--new-session",
        "--ro-bind",
        root,
        "/",
        "--dev",
        "/dev",
        "--proc",
        "/proc",
        "--tmpfs",
        "/tmp",
        "--dir",
        WORK,
        "--chdir",
        WORK,
        "--bind",
        profile,
        HOME,
        "--ro-bind",
        inputs,
        INPUT,
        "--clearenv",
    ]
    for key, value in env.items():
        args.extend(["--setenv", key, value])
    subprocess.run([*args, *mounts, *command], check=True, timeout=300, stdin=subprocess.DEVNULL)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("rootfs", type=Path)
    parser.add_argument("package", type=Path)
    args = parser.parse_args()
    root, package = args.rootfs.resolve(strict=True), args.package.resolve(strict=True)
    if os.getuid() == 0 or root == Path("/"):
        parser.error("use an unprivileged account and a separate minimal Linux rootfs")
    with tempfile.TemporaryDirectory(prefix="Cafe acceptance ") as tmp:
        base = Path(tmp)
        profile, inputs = base / "profile", base / "inputs"
        (profile / "Runtime").mkdir(parents=True, mode=0o700)
        populate(inputs)
        image_file = package if package.is_file() else None
        if image_file:
            extract = base / "extract"
            extract.mkdir()
            image = "/tmp/Cafe Release.AppImage"
            sandbox(
                root,
                extract,
                inputs,
                ["--ro-bind", package, image],
                ["/bin/sh", "-ec", 'cd "$HOME" && exec "$1" --appimage-extract >/dev/null', "extract", image],
            )
            package = extract / "squashfs-root"
        for path in (
            "AppRun",
            "usr/lib/cafe/bin/cafe",
            "usr/lib/cafe/bin/rpxrecomp",
            "usr/lib/cafe/bin/rpx-services",
            "usr/lib/cafe/scripts/setup.sh",
            "usr/lib/cafe/scripts/system-titles.txt",
            "usr/lib/cafe/runtime/recomp.mk",
            "usr/lib/cafe/runtime/iosu.mk",
        ):
            if not (package / path).is_file():
                parser.error(f"missing package payload: {path}")
        entry = (package / "usr/share/applications/cafe.desktop").read_text()
        version = next(
            (line.partition("=")[2] for line in entry.splitlines() if line.startswith("X-AppImage-Version=")), ""
        )
        if not version:
            parser.error("the package has no version")
        for phase, location in [
            ("first", "/tmp/Cafe Release"),
            ("compile", "/tmp/Cafe Release"),
            ("replacement", "/tmp/Updated Cafe"),
        ]:
            print(f"== {phase}", flush=True)
            mounts = ["--ro-bind", HERE / "launch.sh", "/tmp/launch.sh"]
            if image_file and phase != "compile":
                # Only the release file is visible, even if the host directory is a checkout.
                downloads = base / phase
                downloads.mkdir()
                (downloads / "Cafe Release.AppImage").touch()
                mounts.extend(
                    ["--ro-bind", downloads, location, "--ro-bind", image_file, location + "/Cafe Release.AppImage"]
                )
            else:
                mounts.extend(["--ro-bind", package, location])
            if phase == "compile":
                # Observe AppRun's actual environment without adding a test mode to Cafe.
                mounts.extend(["--ro-bind", HERE / "compile.sh", location + "/usr/lib/cafe/bin/cafe"])
            sandbox(root, profile, inputs, mounts, ["/bin/bash", "/tmp/launch.sh", phase, location, version])
        print("Cafe package acceptance passed")


if __name__ == "__main__":
    main()
