"""Check that a discarded shader export is the only allowed Vulkan warning."""

import os
import re
import subprocess
import sys


def run(binary, flag):
    env = dict(os.environ, RECOMP_VK_VALIDATION="1")
    result = subprocess.run([binary, flag], env=env, capture_output=True, text=True, timeout=90)
    print(result.stdout, end="")
    print(result.stderr, end="")
    return result


positive = run(sys.argv[2], "null-export")
if positive.returncode or not re.search(
    r"0 warnings, 0 errors, [1-9]\d* allowed unused fragment outputs", positive.stderr
):
    raise SystemExit("missing the allowed warning or wrong pixels in the sparse-output draw")
negative = run(sys.argv[1], "--unexpected-warning")
if (
    negative.returncode != 1
    or "Fixture-UnrelatedValidationRule" not in negative.stderr
    or "1 warnings, 0 errors, 0 allowed unused fragment outputs" not in negative.stderr
):
    raise SystemExit("unrelated Vulkan warning did not fail the fixture as expected")
