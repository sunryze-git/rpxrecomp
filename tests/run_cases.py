"""Run the commands in an environment variable, one per line, several at a time: run_cases.py JOBS VARIABLE.

After each | follows an environment to run the line's command in once more. A line that starts with |
continues the one above. Each command's output is printed whole when it ends. Every command runs, also
after a failure."""

import concurrent.futures
import os
import re
import subprocess
import sys


def run(command):
    return command, subprocess.run(command, shell=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


commands = []
for line in re.sub(r"\n\s*\|", "|", os.environ.pop(sys.argv[2])).splitlines():
    if line.strip():
        command, *environments = [part.strip() for part in line.split("|")]
        commands += [command, *(f"{environment} {command}" for environment in environments)]
assert commands, "no cases"
failed = []
with concurrent.futures.ThreadPoolExecutor(int(sys.argv[1])) as pool:
    for done in concurrent.futures.as_completed([pool.submit(run, command) for command in commands]):
        command, result = done.result()
        print(command, flush=True)
        sys.stdout.buffer.write(result.stdout)
        sys.stdout.flush()
        if result.returncode:
            failed.append(f"FAILED (exit {result.returncode}): {command}")
print(*failed, f"{len(commands) - len(failed)} of {len(commands)} cases passed", sep="\n")
sys.exit(bool(failed))
