"""Run the commands in an environment variable, one per line, several at a time: run_cases.py JOBS VARIABLE.

Each command's output is printed whole when it ends. Every command runs, also after a failure."""

import concurrent.futures
import os
import subprocess
import sys


def run(command):
    return command, subprocess.run(command, shell=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


commands = [line.strip() for line in os.environ.pop(sys.argv[2]).splitlines() if line.strip()]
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
