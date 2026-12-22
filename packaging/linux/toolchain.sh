#!/usr/bin/env bash
# toolchain.sh <root>
#
# Installs the compiler and build tools that Cafe runs on the user's machine in <root>/toolchain,
# replacing an earlier one. See toolchain/README.md. Needs Bash, Python 3, curl, zstd and readelf, and the
# network unless the packages are in $CAFE_TOOLCHAIN_CACHE (default: ~/.cache/rpxrecomp/toolchain).
set -euo pipefail

if (($# != 1)) || [[ -z $1 || $1 == -* ]]; then
    echo "usage: toolchain.sh <root>" >&2
    exit 2
fi
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/toolchain
cache=${CAFE_TOOLCHAIN_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/rpxrecomp/toolchain}
mkdir -p "$1" "$cache"

while read -r hash url; do
    [[ -n $hash && $hash != \#* ]] || continue
    package=$cache/${url##*/}
    if ! sha256sum --check --status 2>/dev/null <<<"$hash  $package"; then
        echo "== ${url##*/}"
        curl --fail --location --silent --show-error --retry 3 --output "$package.part" "$url"
        sha256sum --check --quiet <<<"$hash  $package.part"
        mv "$package.part" "$package"
    fi
done <"$here/packages.lock"

exec python3 -I "$here/assemble.py" "$here" "$cache" "$1"
