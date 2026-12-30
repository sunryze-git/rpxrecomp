#!/usr/bin/env bash
# Format the C, C++, Rust and Python sources, or with --check, fail if any needs it.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/.."

case "${1-}" in
    '') clang=(-i) check=() ;;
    --check) clang=(--dry-run --Werror) check=(--check) ;;
    *) echo "Usage: scripts/format.sh [--check]" >&2; exit 2 ;;
esac

status=0
cargo fmt "${check[@]}" || status=1
git ls-files -z '*.py' | xargs -0 ruff format --quiet "${check[@]}" || status=1
git ls-files -z '*.c' '*.cpp' '*.h' | xargs -0 -n 16 -P "$(nproc)" clang-format "${clang[@]}" || status=1
exit "$status"
