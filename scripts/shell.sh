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

command -v nix >/dev/null || {
    echo "error: Nix is not installed. Get it from https://nixos.org/download/, then run this again." >&2
    exit 127
}
# A fresh Nix has these off.
nix=(nix --extra-experimental-features 'nix-command flakes')

(($#)) || set -- "${SHELL:-bash}"

# Evaluating shell.nix takes seconds, so keep the result in build/dev-shell until shell.nix, nixpkgs or
# Nix changes. The profile also keeps the packages from being garbage collected. Delete the directory
# after changing your own nixpkgs configuration or overlays, which the key does not cover.
profiles=$repo/build/dev-shell
if inputs=$("${nix[@]}" eval --impure --raw --expr '"${(builtins.getFlake "nixpkgs").outPath} ${builtins.nixVersion}"' 2>/dev/null); then
    key=$({ printf '%s\n' "$inputs" "$repo"; cat "$repo/shell.nix"; } | sha256sum)
    profile=$profiles/${key%% *}
    if [[ -e $profile ]]; then
        exec "${nix[@]}" develop "$profile" --command env RECOMP_IN_SHELL=1 "$@"
    fi
    if mkdir -p "$profiles" 2>/dev/null && [[ -w $profiles ]]; then
        exec "${nix[@]}" develop --profile "$profile" --impure --expr "$expr" --command env RECOMP_IN_SHELL=1 "$@"
    fi
fi
exec "${nix[@]}" develop --impure --expr "$expr" --command env RECOMP_IN_SHELL=1 "$@"
