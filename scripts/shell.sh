#!/usr/bin/env bash
# Enter the recomp Nix development shell, or run a command inside it.
# Usage:
#   scripts/shell.sh                   # interactive shell
#   scripts/shell.sh <cmd> [args...]   # run command inside shell
set -euo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
export RECOMP_REPO="$repo"

has_host_deps() {
    pkg-config --exists sdl3 shaderc vulkan zlib libssl libcrypto libavcodec libavutil 2>/dev/null \
        && command -v cargo >/dev/null 2>&1
}

if [[ -n ${RECOMP_IN_SHELL-} ]] \
    || { [[ -n ${IN_NIX_SHELL-} ]] && has_host_deps; } \
    || { ! command -v nix >/dev/null 2>&1 && has_host_deps && command -v cmake >/dev/null 2>&1; }; then
    export RECOMP_IN_SHELL=1
    if (($#)); then
        exec "$@"
    fi
    exec "${SHELL:-bash}"
fi

expr='import (builtins.getEnv "RECOMP_REPO" + "/shell.nix") { pkgs = import (builtins.getFlake "nixpkgs") { system = builtins.currentSystem; }; }'

command -v nix >/dev/null || {
    echo "error: Nix is not installed. Get it from https://nixos.org/download/, then run this again." >&2
    exit 127
}
# A fresh Nix has these off.
nix=(nix --extra-experimental-features 'nix-command flakes')

(($#)) || set -- "${SHELL:-bash}"

# Publish only complete scripts. Another invocation can fill the same cache concurrently.
cache_env() (
    local tmp
    tmp=$(mktemp "$profiles/.env.XXXXXXXX") || return 1
    trap 'unlink "$tmp"' EXIT
    "${nix[@]}" print-dev-env "$profile" >"$tmp" && [[ -s $tmp ]] && ln "$tmp" "$script" 2>/dev/null
)

# Share the profile and its GC root across worktrees until shell.nix, nixpkgs or Nix changes.
# Delete the profiles after changing local nixpkgs configuration or overlays, which the key does not cover.
cache_root=${XDG_CACHE_HOME:-${HOME:+$HOME/.cache}}
profiles=${cache_root:+$cache_root/rpxrecomp/dev-shell}
if inputs=$("${nix[@]}" eval --impure --raw --expr '"${(builtins.getFlake "nixpkgs").outPath} ${builtins.nixVersion}"' 2>/dev/null); then
    key=$({ printf '%s\n' "$inputs"; cat "$repo/shell.nix"; } | sha256sum)
    if [[ -z $profiles ]] || ! mkdir -p "$profiles" 2>/dev/null || [[ ! -w $profiles ]]; then
        profiles=$repo/build/dev-shell
    fi
    profile=$profiles/${key%% *}
    if [[ -e $profile ]]; then
        # Nix embeds the current directory in linker flags. The hook itself runs on every entry.
        dir_key=$({ realpath "$profile"; pwd -P; } | sha256sum)
        script=$profile.${dir_key%% *}.sh
        if [[ ! -e $script ]]; then
            cache_env || true
        fi
        if [[ -f $script && -O $script && ! -L $script ]]; then
            exec bash -c 'source "$1" && shift && exec env RECOMP_IN_SHELL=1 "$@"' bash "$script" "$@"
        fi
        exec "${nix[@]}" develop "$profile" --command env RECOMP_IN_SHELL=1 "$@"
    fi
    if mkdir -p "$profiles" 2>/dev/null && [[ -w $profiles ]]; then
        exec "${nix[@]}" develop --profile "$profile" --impure --expr "$expr" --command env RECOMP_IN_SHELL=1 "$@"
    fi
fi
exec "${nix[@]}" develop --impure --expr "$expr" --command env RECOMP_IN_SHELL=1 "$@"
