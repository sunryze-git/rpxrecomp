#!/usr/bin/env bash
# Enter the recomp Nix development shell, or run a command inside it.
# Usage:
#   scripts/shell.sh                   # interactive shell
#   scripts/shell.sh <cmd> [args...]   # run command inside shell
set -euo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)

if [[ -n ${RECOMP_IN_SHELL-} ]] || { [[ -n ${IN_NIX_SHELL-} ]] && pkg-config --exists sdl3 shaderc vulkan libavcodec libavutil 2>/dev/null && command -v cargo >/dev/null 2>&1; }; then
    export RECOMP_IN_SHELL=1
    if (($#)); then
        exec "$@"
    fi
    exec "${SHELL:-bash}"
fi

expr="import $repo/shell.nix { pkgs = import (builtins.getFlake \"nixpkgs\") { system = builtins.currentSystem; }; }"

if (($#)); then
    exec nix develop --impure --expr "$expr" --command env RECOMP_IN_SHELL=1 "$@"
fi
exec nix develop --impure --expr "$expr" --command env RECOMP_IN_SHELL=1 "${SHELL:-bash}"
