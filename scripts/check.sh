#!/usr/bin/env bash
# Run the recomp fast check in the recomp dev shell and print a short result.
#
#   check.sh [MAKE_ARG...]     for example: check.sh BUILD=../build/recomp-test/check
#   JOBS=8 check.sh            limit parallel compile jobs (default: half of nproc when >8, else nproc)
#
# The full output (about 500 lines, mostly Vulkan driver warnings) goes to
# build/run-output/check-<time>.log; the terminal gets the failing lines, any skipped
# checks, and one summary line. The exit status is make's. Pass BUILD=... to use a build
# directory of your own when another run may be using the default one.
set -uo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
mkdir -p "$repo/build/run-output"
log=$repo/build/run-output/check-$(date +%Y%m%d-%H%M%S).log
start=$SECONDS

nproc_val=$(nproc 2>/dev/null || echo 4)
default_jobs=$nproc_val
if ((nproc_val > 8)); then
    default_jobs=$((nproc_val / 2))
fi
jobs=${JOBS:-$default_jobs}

"$repo/scripts/shell.sh" bash -euo pipefail -c '
    jobs=$1
    repo=$2
    shift 2
    export CARGO_BUILD_JOBS="$jobs"
    cargo test --locked --manifest-path "$repo/Cargo.toml"
    make -k -C "$repo/tests" -j"$jobs" check "$@"
' _ "$jobs" "$repo" "$@" >"$log" 2>&1
status=$?

skips=$(grep -E '(: SKIP\b|\bskipping\b|\bskipped\b|\bskip virtual controller:)' "$log" \
    | grep -vE '(^test .* \.\.\. ok$|echo "|mods: skipping |\[test\] skipping /)' || true)
skip_count=0
if [[ -n $skips ]]; then
    skip_count=$(printf '%s\n' "$skips" | wc -l)
fi

if ((status)); then
    grep -E '^make: \*\*\*|Assertion|^[^ ]+:[0-9]+:[0-9]+: (fatal )?error:|FAILED|Aborted|Segmentation' "$log" | head -20
    echo "check: FAILED (exit $status, $((SECONDS - start)) s, jobs=$jobs, skipped=$skip_count), full log: ${log#"$repo/"}"
else
    echo "check: ok ($((SECONDS - start)) s, jobs=$jobs, skipped=$skip_count), full log: ${log#"$repo/"}"
    if ((skip_count)); then
        printf '%s\n' "$skips" | head -10 | sed 's/^/  /'
    fi
fi
exit "$status"
