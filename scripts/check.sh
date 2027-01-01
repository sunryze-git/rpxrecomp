#!/usr/bin/env bash
# Run the recomp fast check in the recomp dev shell and print a short result.
#
#   check.sh [--ui] [MAKE_ARG...]     for example: check.sh BUILD=../build/recomp-test/check
#   check.sh --changed [BASE] [MAKE_ARG...]    local checks for the diff and untracked files
#   JOBS=8 check.sh            limit parallel compile jobs (default: half of nproc when >8, else nproc)
#
# The full output (about 500 lines, mostly Vulkan driver warnings) goes to
# build/run-output/check-<time>.log; the terminal gets the failing lines, any skipped
# checks, and one summary line. The exit status is make's. Pass BUILD=... to use a build
# directory of your own when another run may be using the default one.
set -uo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
target=check
if [[ -n ${_CAFE_CHECK_TARGET-} && -n ${CAFE_BENCH_LANE-} ]]; then
    target=$_CAFE_CHECK_TARGET
    unset _CAFE_CHECK_TARGET
elif [[ ${1-} == --ui ]]; then
    target=check-ui
    shift
elif [[ ${1-} == --changed ]]; then
    shift
    base=()
    if (($#)) && [[ $1 != -* && $1 != *=* ]]; then
        base=("$1")
        shift
    fi
    target=$(cd "$repo" && python3 scripts/select_checks.py ${base[@]+"${base[@]}"}) || exit $?
    [[ -n $target ]] || exit 0
fi
# Where the test bench is in use, share the machine with its jobs and never overlap a timed run.
bench=${RECOMP_BENCH_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/rpxrecomp-bench}
if [[ -d $bench && -z ${CAFE_BENCH_LANE-} ]]; then
    exec env _CAFE_CHECK_TARGET="$target" python3 "$repo/scripts/bench.py" run -- "$0" "$@"
fi
mkdir -p "$repo/build/run-output"
log=$repo/build/run-output/${target%% *}-$(date +%Y%m%d-%H%M%S).log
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
    read -ra checks <<< "$3"
    shift 3
    export CARGO_BUILD_JOBS="${CARGO_BUILD_JOBS-$jobs}"
    rc=0
    if [[ ${checks[0]} == check || ${checks[0]} == test-core ]]; then
        make -C "$repo" lint || rc=$?
    fi
    if [[ ${checks[0]} == check ]]; then
        cargo test --locked --manifest-path "$repo/Cargo.toml" || rc=$?
    elif [[ ${checks[0]} == test-core ]]; then
        make -C "$repo" -j"$jobs" test-core "$@" || rc=$?
        checks=("${checks[@]:1}")
    fi
    if ((${#checks[@]})); then
        make -k -C "$repo/tests" -j"$jobs" "${checks[@]}" "$@" || rc=$?
    fi
    exit "$rc"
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
