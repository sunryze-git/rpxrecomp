"""Exercise native Wayland and an isolated Weston/Xwayland display for each ICD."""

import contextlib
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile
import time


@contextlib.contextmanager
def service(args, env, **kwargs):
    process = subprocess.Popen(args, env=env, **kwargs)
    try:
        yield process
    finally:
        if process.poll() is None:
            process.terminate()
        try:
            process.wait(3)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def ready(process, predicate):
    deadline = time.monotonic() + 10
    while process.poll() is None and time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.05)
    raise RuntimeError(f"WSI service failed to start: {process.args[0]}")


def run(executable, manifest):
    gate = Path(__file__).with_name("gx2_vk_gate.py")
    with tempfile.TemporaryDirectory(prefix="gx2-wsi-") as folder, contextlib.ExitStack() as stack:
        scratch = Path(folder)
        env = dict(os.environ, CAFE_UI="sdl")
        if manifest:
            env["VK_DRIVER_FILES"] = str(Path(manifest).resolve(strict=True))
        subprocess.run([sys.executable, gate, executable, "--minimize", "--wsi-errors"],
                       env=dict(env, SDL_VIDEO_DRIVER="wayland"), check=True, timeout=180)
        env.update(XDG_RUNTIME_DIR=folder, WAYLAND_DISPLAY="wayland-test")
        for key in ("DISPLAY", "WAYLAND_SOCKET"):
            env.pop(key, None)
        weston = stack.enter_context(service(
            ["weston", "-B", "headless", "--renderer=gl", "--shell=kiosk", "--no-config",
             "--socket=wayland-test", "--width=800", "--height=600", "--fake-seat", "-i", "0"], env))
        ready(weston, (scratch / "wayland-test").exists)
        auth = scratch / "Xauthority"
        auth.touch(mode=0o600)
        cookie = secrets.token_hex(16)
        subprocess.run(["xauth", "-f", auth, "add", ":9999", ".", cookie], env=env, check=True)
        with (scratch / "display-number").open("w") as output:
            xserver = stack.enter_context(service(
                ["Xwayland", "-displayfd", str(output.fileno()), "-auth", auth, "-noreset", "-geometry",
                 "640x480", "-nolisten", "tcp"], env, pass_fds=(output.fileno(),)))
            ready(xserver, lambda: (scratch / "display-number").read_text().endswith("\n"))
        env.update(DISPLAY=":" + (scratch / "display-number").read_text().strip(), XAUTHORITY=str(auth))
        subprocess.run(["xauth", "-f", auth, "add", env["DISPLAY"], ".", cookie], env=env, check=True)
        wm = stack.enter_context(service(["openbox", "--sm-disable"], env))
        def has_manager():
            prop = subprocess.run(["xprop", "-root", "_NET_SUPPORTING_WM_CHECK"],
                                  env=env, capture_output=True, timeout=2)
            return b"window id" in prop.stdout
        ready(wm, has_manager)
        subprocess.run([sys.executable, gate, executable, "--minimize", "--wsi-errors"],
                       env=dict(env, SDL_VIDEO_DRIVER="x11"), check=True, timeout=180)


if __name__ == "__main__":
    manifests = sys.argv[2:] or os.environ.get("VK_DRIVER_FILES", "").split(os.pathsep)
    for driver in manifests:
        print(f"WSI ICD {driver or 'loader default'}", flush=True)
        run(sys.argv[1], driver)
