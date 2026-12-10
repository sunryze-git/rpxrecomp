"""Run the concrete Vulkan scan fixture with cold shader and driver caches."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    executable = Path(sys.argv[1]).resolve()
    for sync in ("1", "0"):
        for optional in (True, False):
            with tempfile.TemporaryDirectory(prefix="gx2-vk-") as scratch:
                env = dict(os.environ, RECOMP_LATTE_SYNC_SHADERS=sync,
                           RECOMP_LATTE_CACHE_DIR=f"{scratch}/latte",
                           XDG_CACHE_HOME=f"{scratch}/cache", MESA_SHADER_CACHE_DIR=f"{scratch}/mesa")
                flags = [] if optional else ["--no-optional"]
                subprocess.run([executable, *sys.argv[2:], *flags], env=env, timeout=90, check=True)


if __name__ == "__main__":
    main()
