#!/usr/bin/env bash
# Run the recomp fast check in the recomp dev shell and print a short result.
#
#   check.sh [--ui] [MAKE_ARG...]     for example: check.sh BUILD=../build/recomp-test/check
#   JOBS=8 check.sh            limit parallel compile jobs (default: half of nproc when >8, else nproc)
#
# The full output (about 500 lines, mostly Vulkan driver warnings) goes to
# build/run-output/check-<time>.log; the terminal gets the failing lines, any skipped
# checks, and one summary line. The exit status is make's. Pass BUILD=... to use a build
# directory of your own when another run may be using the default one.
set -uo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# Where the test bench is in use, share the machine with its jobs and never overlap a timed run.
bench=${RECOMP_BENCH_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/rpxrecomp-bench}
if [[ -d $bench && -z ${CAFE_BENCH_LANE-} ]]; then
    exec python3 "$repo/scripts/bench.py" run -- "$0" "$@"
fi
mkdir -p "$repo/build/run-output"
target=check
if [[ ${1-} == --ui ]]; then
    target=check-ui
    shift
fi
log=$repo/build/run-output/$target-$(date +%Y%m%d-%H%M%S).log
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
    target=$3
    shift 3
    export CARGO_BUILD_JOBS="${CARGO_BUILD_JOBS-$jobs}"
    if [[ $target == check ]]; then
        cargo test --locked --manifest-path "$repo/Cargo.toml"
    fi
    make -k -C "$repo/tests" -j"$jobs" "$target" "$@"
' _ "$jobs" "$repo" "$target" "$@" >"$log" 2>&1
status=$?

skips=$(grep -E '(: SKIP\b|\bskipping\b|\bskipped\b|\bskip virtual controller:)' "$log" \
    | grep -vE '(^test .* \.\.\. ok$|echo "|mods: skipping |\[test\] skipping /)' || true)
skip_count=0
if [[ -n $skips ]]; then
    skip_count=$(printf '%s\n' "$skips" | wc -l)
fi

if ((status)); then
    grep -E '^make(\[[0-9]+\])?: \*\*\*|Assertion|^[^ ]+:[0-9]+:[0-9]+: (fatal )?error:|FAILED|Aborted|Segmentation' "$log" | head -20
    echo "$target: FAILED (exit $status, $((SECONDS - start)) s, jobs=$jobs, skipped=$skip_count), full log: ${log#"$repo/"}"
else
    echo "$target: ok ($((SECONDS - start)) s, jobs=$jobs, skipped=$skip_count), full log: ${log#"$repo/"}"
    if ((skip_count)); then
        printf '%s\n' "$skips" | head -10 | sed 's/^/  /'
    fi
fi
exit "$status"
