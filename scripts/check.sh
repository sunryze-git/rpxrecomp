#!/usr/bin/env bash
# Run the recomp fast check in the recomp dev shell and print a short result.
#
#   check.sh [MAKE_ARG...]     for example: check.sh BUILD=../build/recomp-test/check
#
# The full output (about 500 lines, mostly Vulkan driver warnings) goes to
# build/run-output/check-<time>.log; the terminal gets the failing lines and one summary
# line. The exit status is make's. Pass BUILD=... to use a build directory of your own when
# another run may be using the default one.
set -uo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
mkdir -p "$repo/build/run-output"
log=$repo/build/run-output/check-$(date +%Y%m%d-%H%M%S).log
start=$SECONDS

"$repo/scripts/shell.sh" bash -euo pipefail -c '
    cargo test --manifest-path "$1/Cargo.toml"
    make -k -C "$1/tests" -j"$(nproc)" check "${@:2}"
' _ "$repo" "$@" >"$log" 2>&1
status=$?

if ((status)); then
    grep -E '^make: \*\*\*|Assertion|^[^ ]+:[0-9]+:[0-9]+: (fatal )?error:|FAILED|Aborted|Segmentation' "$log" | head -20
    echo "check: FAILED (exit $status, $((SECONDS - start)) s), full log: ${log#"$repo/"}"
else
    echo "check: ok ($((SECONDS - start)) s), full log: ${log#"$repo/"}"
fi
exit "$status"
