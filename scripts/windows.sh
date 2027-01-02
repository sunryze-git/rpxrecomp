#!/usr/bin/env bash
# Run a command in the Windows cross environment: Nix's MinGW-w64 GCC (UCRT) with the host's
# libraries from MSYS2's ucrt64 repository, which this unpacks into build/windows/sysroot on first
# use. `wine` runs a program under Nix's Wine with those libraries on its DLL path.
#   scripts/windows.sh package
#   scripts/windows.sh make -f $PWD/runtime/host.mk HOST=$PWD/build/windows/host -j8
#   scripts/windows.sh make -C <bundle directory> HOST=$PWD/build/windows/host app.dll
#   scripts/windows.sh wine build/windows/host/cafe.exe <bundle directory>
set -euo pipefail

repo=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
packaging=$repo/packaging/windows
tools=$packaging/tools.nix
lock=$packaging/ucrt64.lock
digest=$(sha256sum <"$lock")
root=$repo/build/windows/sysroot/${digest%% *}
downloads=$repo/build/windows/packages

if [[ ! -f $root/.complete ]]; then
    mkdir -p "$downloads" "$root"
    while read -r sum file; do
        if [[ ! -f $downloads/$file ]]; then
            echo "Downloading $file" >&2
            curl -fsSL --retry 3 --remove-on-error -o "$downloads/$file" "https://repo.msys2.org/mingw/ucrt64/$file"
        fi
        echo "$sum  $downloads/$file" | sha256sum -c --quiet
        tar --zstd -xf "$downloads/$file" -C "$root" --exclude='.[A-Z]*'
    done <"$lock"
    for module in Qt6Quick Qt6QuickControls2; do
        if [[ ! -f $root/ucrt64/lib/cmake/$module/${module}Config.cmake ]]; then
            echo "Missing $module from mingw-w64-ucrt-x86_64-qt6-declarative" >&2
            exit 1
        fi
    done
    touch "$root/.complete"
fi

environment=$(nix build --no-link --print-out-paths --file "$tools" environment)
source "$environment"
export CC=x86_64-w64-mingw32-gcc CXX=x86_64-w64-mingw32-g++
# Clang compiles the programs, and CXX links their DLLs.
export RPX_TARGET=x86_64-w64-windows-gnu
unset PKG_CONFIG_PATH CAFE_QML_DIR
export PKG_CONFIG_LIBDIR=$root/ucrt64/lib/pkgconfig PKG_CONFIG_SYSROOT_DIR=$root
# CMake builds Cafe's interface with the same compiler and libraries. Qt's build tools (moc, rcc,
# qmlcachegen) run on Linux: Nix's Qt of the same version.
export CMAKE_TOOLCHAIN_FILE=$repo/build/windows/toolchain.cmake
cat >"$CMAKE_TOOLCHAIN_FILE.new" <<EOF
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
# Full paths, or the prefix below finds tools in the build machine's /bin first.
set(CMAKE_C_COMPILER $(type -P $CC))
set(CMAKE_CXX_COMPILER $(type -P $CXX))
set(CMAKE_RC_COMPILER $(type -P x86_64-w64-mingw32-windres))
set(CMAKE_MAKE_PROGRAM $(type -P ninja) CACHE FILEPATH "" FORCE)
set(PKG_CONFIG_EXECUTABLE $(type -P pkg-config))
set(CMAKE_CXX_FLAGS_INIT "$CPPFLAGS")
set(CMAKE_EXE_LINKER_FLAGS_INIT "$LDFLAGS")
set(CMAKE_FIND_ROOT_PATH "$root/ucrt64")
# Search the top of each root, including Qt's Linux root when it looks for build tools.
set(CMAKE_PREFIX_PATH "/")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
# The prefix above would also add the packages in the build machine's /lib/pkgconfig.
set(PKG_CONFIG_USE_CMAKE_PREFIX_PATH OFF)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(QT_HOST_PATH "$qt_host")
set(QT_HOST_PATH_CMAKE_DIR "$qt_host/lib/cmake")
EOF
# Replaced only when it changes: CMake configures again when it does.
if cmp -s "$CMAKE_TOOLCHAIN_FILE.new" "$CMAKE_TOOLCHAIN_FILE"; then
    rm "$CMAKE_TOOLCHAIN_FILE.new"
else
    mv "$CMAKE_TOOLCHAIN_FILE.new" "$CMAKE_TOOLCHAIN_FILE"
fi
if [[ ${1-} == package ]]; then
    cd "$repo"
    export JOBS=${JOBS:-4}
    make -f "$repo/runtime/host.mk" HOST="$repo/build/windows/host" -j"$JOBS"
    make -C tests BUILD=../build/windows/tests ../build/windows/tests/platform_test.exe
    nsis=$(nix build --no-link --print-out-paths --file "$tools" nsis)
    export PATH=$nsis/bin:$PATH QT_HOST_PATH=$qt_host
    exec python3 "$packaging/package.py"
fi
if [[ ${1-} == wine ]]; then
    shift
    wine=$(nix build --no-link --print-out-paths --file "$tools" wine)
    export WINEPATH="Z:$root/ucrt64/bin;Z:$MCF_BIN"
    exec "$wine/bin/wine" "$@"
fi
exec "$@"
