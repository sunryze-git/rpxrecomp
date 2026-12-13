#!/usr/bin/env python3
"""Start a paired GamePad on a MediaTek adapter that associates but never gets a lease."""

import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import time


@contextmanager
def prepare_radio(adapter: Path):
    # On the MT7922, enabling monitor mode after AP startup can stop data traffic.
    # Enable it first, then hand off to Barista's own timing interface.
    temporary = adapter.parent / "cafetsf"
    iw = shutil.which("iw", path="/usr/sbin:/usr/bin:/sbin:/bin")
    ip = shutil.which("ip", path="/usr/sbin:/usr/bin:/sbin:/bin")
    if not iw or not ip:
        raise RuntimeError("install iw and iproute2 first")
    print("Using sudo to prepare a temporary timing interface. Turn on the paired GamePad.", flush=True)
    subprocess.run(["sudo", *(["-A"] if os.getenv("SUDO_ASKPASS") else []), "-v"], check=True)
    subprocess.run(["sudo", "-n", iw, "dev", adapter.name, "interface", "add", temporary.name,
                    "type", "monitor", "flags", "none"], check=True)
    index = None
    try:
        index = (temporary / "ifindex").read_text()
        subprocess.run(["sudo", "-n", ip, "link", "set", "dev", temporary.name, "up"], check=True)
        yield
    finally:
        if temporary.exists() and (index is None or (temporary / "ifindex").read_text() == index):
            subprocess.run(["sudo", "-n", iw, "dev", temporary.name, "del"], check=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("interface", help="dedicated mt7921e Wi-Fi interface")
    parser.add_argument("--country", help="two-letter country code for Barista")
    args = parser.parse_args()
    if os.geteuid() == 0:
        parser.error("run as your desktop user so Barista can see Cafe")
    adapter = Path("/sys/class/net") / args.interface
    if (not re.fullmatch(r"[A-Za-z0-9_-]{1,15}", args.interface)
            or (adapter / "device/driver").resolve().name != "mt7921e"):
        parser.error("select a Wi-Fi interface using the mt7921e driver")
    endpoint = Path(f"/run/barista/media-{os.getuid()}.sock")
    if (adapter.parent / "drcdtsf").exists() or endpoint.is_socket():
        parser.error("stop the existing Barista session first")
    if not shutil.which("barista-cli"):
        parser.error("install Barista first")
    command = ["barista-cli", "--start", "--interface", args.interface, "--mode", "real"]
    if args.country:
        command.extend(["--country", args.country])
    session = None
    try:
        with prepare_radio(adapter):
            session = subprocess.Popen(command)
            deadline = time.monotonic() + 120
            while not endpoint.is_socket():
                if session.poll() is not None:
                    return session.returncode
                if time.monotonic() >= deadline:
                    raise RuntimeError("no GamePad media session within two minutes")
                time.sleep(0.1)
        return session.wait()
    finally:
        if session and session.poll() is None:
            session.send_signal(signal.SIGINT)
            session.wait()


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
