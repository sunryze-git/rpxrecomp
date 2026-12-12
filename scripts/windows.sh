#!/usr/bin/env bash
# Run a command in the Windows cross environment: Nix's MinGW-w64 GCC (msvcrt) with the host's
# libraries from MSYS2's mingw64 repository, which this unpacks into build/windows/sysroot on first
# use. `wine` runs a program under Nix's Wine with those libraries on its DLL path.
#   scripts/windows.sh make -f $PWD/runtime/host.mk HOST=$PWD/build/windows/host -j8
#   scripts/windows.sh make -C <bundle directory> HOST=$PWD/build/windows/host app.dll
#   scripts/windows.sh wine build/windows/host/cafe.exe <bundle directory>
set -euo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
root=$repo/build/windows/sysroot
packages=(sdl3 shaderc spirv-headers vulkan-headers zlib openssl ffmpeg qt6-base qt6-declarative)

tools='
    let
      pkgs = import (builtins.getFlake "nixpkgs") { system = "x86_64-linux"; };
      win = pkgs.pkgsCross.mingw-msvcrt-x86_64;
    in {
      cc = win.stdenv.cc; pthreads = win.windows.pthreads; mcf = win.windows.mcfgthreads;
      mcf_dev = win.windows.mcfgthreads.dev; vma = pkgs.vulkan-memory-allocator; wine = pkgs.wineWow64Packages.stable;
      qt_host = pkgs.symlinkJoin { name = "qt6-host"; paths = with pkgs.qt6; [ qtbase qtdeclarative ]; };
    }'
nix build --no-link --impure --expr "builtins.attrValues ($tools)"
eval "$(nix eval --impure --raw --expr "with $tools;"' "cc=${cc} pthreads=${pthreads} mcf=${mcf} mcf_dev=${mcf_dev} vma=${vma} wine=${wine} qt_host=${qt_host}"')"

# The packages and everything they depend on, checked against the repository's database.
if [[ $(cat "$root/.complete" 2>/dev/null) != "${packages[*]}" ]]; then
    downloads=$repo/build/windows/packages
    mkdir -p "$downloads" "$root"
    curl -fsSLo "$downloads/mingw64.db" https://repo.msys2.org/mingw/mingw64/mingw64.db
    python3 -I - "$downloads/mingw64.db" "${packages[@]/#/mingw-w64-x86_64-}" >"$downloads/list" <<'EOF'
import re, sys, tarfile
packages, provides = {}, {}
with tarfile.open(sys.argv[1]) as db:
    for member in db.getmembers():
        if not member.name.endswith('/desc'):
            continue
        fields = {}
        for block in db.extractfile(member).read().decode().strip().split('\n\n'):
            lines = block.split('\n')
            fields[lines[0].strip('%')] = lines[1:]
        packages[fields['NAME'][0]] = fields
        for name in fields.get('PROVIDES', []):
            provides.setdefault(re.split('[<>=]', name)[0], fields['NAME'][0])
seen, wanted = set(), sys.argv[2:]
while wanted:
    name = re.split('[<>=]', wanted.pop())[0]
    name = name if name in packages else provides.get(name)
    if name and name not in seen:
        seen.add(name)
        wanted += packages[name].get('DEPENDS', [])
for name in sorted(seen):
    print(packages[name]['FILENAME'][0], packages[name]['SHA256SUM'][0])
EOF
    while read -r file sum; do
        [[ -f $downloads/$file ]] || curl -fsSLo "$downloads/$file" "https://repo.msys2.org/mingw/mingw64/$file"
        echo "$sum  $downloads/$file" | sha256sum -c --quiet
        tar --zstd -xf "$downloads/$file" -C "$root" --exclude='.[A-Z]*'
    done <"$downloads/list"
    echo "${packages[*]}" >"$root/.complete"
fi

export PATH=$cc/bin:$PATH CC=x86_64-w64-mingw32-gcc CXX=x86_64-w64-mingw32-g++
unset PKG_CONFIG_PATH
export PKG_CONFIG_LIBDIR=$root/mingw64/lib/pkgconfig PKG_CONFIG_SYSROOT_DIR=$root
export CPPFLAGS="-I$mcf_dev/include -I$pthreads/include -I$vma/include"
export LDFLAGS="-L$mcf/lib -L$pthreads/lib"
# CMake builds Cafe's interface with the same compiler and libraries. Qt's build tools (moc, rcc,
# qmlcachegen) run on Linux: Nix's Qt of the same minor version.
export CMAKE_TOOLCHAIN_FILE=$repo/build/windows/toolchain.cmake
cat >"$CMAKE_TOOLCHAIN_FILE.new" <<EOF
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_C_COMPILER $CC)
set(CMAKE_CXX_COMPILER $CXX)
set(CMAKE_RC_COMPILER x86_64-w64-mingw32-windres)
set(CMAKE_CXX_FLAGS_INIT "$CPPFLAGS")
set(CMAKE_EXE_LINKER_FLAGS_INIT "$LDFLAGS")
set(CMAKE_FIND_ROOT_PATH $root/mingw64)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(QT_HOST_PATH $qt_host)
# Nix's Qt may be a patch release behind MSYS2's, whose private QML compiler interfaces can differ:
# the QML is compiled when it loads instead.
set(QT_NO_PACKAGE_VERSION_CHECK TRUE)
set(QT_NO_PACKAGE_VERSION_INCOMPATIBLE_WARNING TRUE)
set(QT_QML_NO_CACHEGEN TRUE)
EOF
# Replaced only when it changes: CMake configures again when it does.
if cmp -s "$CMAKE_TOOLCHAIN_FILE.new" "$CMAKE_TOOLCHAIN_FILE"; then
    rm "$CMAKE_TOOLCHAIN_FILE.new"
else
    mv "$CMAKE_TOOLCHAIN_FILE.new" "$CMAKE_TOOLCHAIN_FILE"
fi
if [[ ${1-} == wine ]]; then
    shift
    export WINEPATH="Z:$root/mingw64/bin;Z:$mcf/bin;Z:$pthreads/bin"
    exec "$wine/bin/wine" "$@"
fi
exec "$@"
