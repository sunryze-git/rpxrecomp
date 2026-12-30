#!/usr/bin/env python3
"""Runs conformance suites through gx2_vk_raster_test for each driver and shader emitter.

Writes OUT/<driver>-<emitter>/<suite>.result and .notes. A driver is NAME or NAME=ICD_JSON; with
no manifest the Vulkan loader's default device is used. Version 3 suites replay the console's
command words, so they need --console with the console results.
"""

import argparse
import os
import subprocess
import sys

TIMEOUT = 600


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("binary", help="gx2_vk_raster_test")
    p.add_argument("suite_dir")
    p.add_argument("out")
    p.add_argument("--driver", action="append", default=[], help="NAME or NAME=ICD_JSON (repeatable)")
    p.add_argument("--emitter", action="append", choices=("direct", "shaderc"), help="default: both")
    p.add_argument("--suite", action="append", help="suite names (default: every .suite in SUITE_DIR)")
    p.add_argument("--console", help="console result directory, for version 3 suites")
    args = p.parse_args()
    suites = args.suite or sorted(f[:-6] for f in os.listdir(args.suite_dir) if f.endswith(".suite"))
    failed = False
    for driver in args.driver or ["default"]:
        name, _, icd = driver.partition("=")
        for emitter in args.emitter or ["direct", "shaderc"]:
            cfg = os.path.join(args.out, f"{name}-{emitter}")
            os.makedirs(cfg, exist_ok=True)
            env = dict(os.environ, RECOMP_SHADER_EMITTER=emitter, RECOMP_LATTE_CACHE_DIR="")
            if icd:
                env["VK_DRIVER_FILES"] = env["VK_ICD_FILENAMES"] = os.path.abspath(icd)
            for suite in suites:
                env["RECOMP_CONFORMANCE_SUITE"] = os.path.join(args.suite_dir, suite + ".suite")
                env["RECOMP_CONFORMANCE_RESULT"] = os.path.join(cfg, suite + ".result")
                env["RECOMP_CONFORMANCE_NOTES"] = os.path.join(cfg, suite + ".notes")
                if args.console:
                    env["RECOMP_CONFORMANCE_CONSOLE"] = os.path.join(args.console, suite + ".result")
                try:
                    run = subprocess.run(
                        [args.binary, "conformance"], env=env, capture_output=True, text=True, timeout=TIMEOUT
                    )
                    log_text, code = run.stdout + run.stderr, run.returncode
                except subprocess.TimeoutExpired as e:
                    log_text, code = f"timed out after {TIMEOUT} s\n{e.stdout or ''}{e.stderr or ''}", "timeout"
                with open(os.path.join(cfg, suite + ".log"), "w") as log:
                    log.write(log_text)
                status = "ok" if code == 0 else f"FAILED ({code})"
                print(f"{name}-{emitter} {suite}: {status}")
                failed |= code != 0
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
