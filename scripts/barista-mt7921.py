#!/usr/bin/env python3
"""Start a paired GamePad on a MediaTek adapter that associates but never gets a lease."""

import argparse
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import time


def timing_interface(adapter: Path) -> int | None:
    timing = adapter.parent / "drcdtsf"
    try:
        if int((timing / "flags").read_text(), 16) & 1 and (timing / "phy80211").samefile(adapter / "phy80211"):
            return int((timing / "ifindex").read_text())
    except OSError:
        pass
    return None


def restart_ap(interface: str, client: str) -> None:
    # On mt7921e the AP can lose data traffic when Barista brings up its timing monitor.
    # Restart just this AP before the media clock has had time to advance.
    command = ["sudo", "-n", client, "-p/run/barista/hostapd", "-i" + interface, "raw"]
    for action in ("DISABLE", "ENABLE"):
        result = subprocess.run([*command, action], check=True, stdout=subprocess.PIPE, text=True)
        if result.stdout.strip() != "OK":
            raise RuntimeError(f"Barista AP {action} failed on {interface}")
    print("Restarted Barista’s access point. Keep the pad on while video synchronizes.", flush=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("interface", help="dedicated mt7921e Wi-Fi interface")
    parser.add_argument("--country", help="two-letter country code for Barista")
    args = parser.parse_args()
    if os.geteuid() == 0:
        parser.error("run as your desktop user so Barista can see Cafe")
    adapter = Path("/sys/class/net") / args.interface
    if not re.fullmatch(r"[A-Za-z0-9_-]{1,15}", args.interface) or (adapter / "device/driver").resolve().name != "mt7921e":
        parser.error("select a Wi-Fi interface using the mt7921e driver")
    if (adapter.parent / "drcdtsf").exists():
        parser.error("stop the existing Barista session first")
    client = shutil.which("wpa_cli", path="/usr/sbin:/usr/bin:/sbin:/bin")
    if not client or not shutil.which("barista-cli"):
        parser.error("install Barista and wpa_cli first")
    command = ["barista-cli", "--start", "--interface", args.interface, "--mode", "real"]
    if args.country:
        command.extend(["--country", args.country])
    print("Only the two access point commands need sudo. Start with the GamePad powered on.", flush=True)
    subprocess.run(["sudo", *(["-A"] if os.getenv("SUDO_ASKPASS") else []), "-v"], check=True)
    with subprocess.Popen(command) as session:
        try:
            last = None
            deadline = time.monotonic() + 90
            while session.poll() is None and time.monotonic() < deadline:
                current = timing_interface(adapter)
                if current is not None and current != last:
                    restart_ap(args.interface, client)
                    last = current
                time.sleep(0.1 if current else 0.002)
            return session.wait()
        finally:
            if session.poll() is None:
                session.send_signal(signal.SIGINT)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
