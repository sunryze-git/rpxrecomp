#!/usr/bin/env bash
# assemble.sh stage | pack <name> | sources <name>
#
# The parts of build.sh that run in its container. `stage` compiles Cafe and lays out /out/AppDir;
# `pack` checks the finished AppDir and writes /out/<name>.AppImage; `sources` writes /out/<name>-sources.tar.
set -euo pipefail

src=/src
here=$src/packaging/linux
app=/out/AppDir
qt=/opt/qt
root=$app/usr/lib/cafe

die() { echo "assemble.sh: $*" >&2; exit 1; }

elf_files() { find "$@" -type f -print0 | xargs -0 file --no-pad --separator '|' | sed -n 's/|.* ELF .*//p'; }

# Libraries that drivers, sound servers and system layers also load into Cafe, with stable interfaces.
# The system's copy is used where there is one (appdir/system-libraries.c).
prefers_system() {
    case $1 in
        libstdc++.so.*|libgcc_s.so.*|libatomic.so.*|libgomp.so.*) ;;
        libX*.so.*|libxcb*.so.*|libxkbcommon*.so.*|libSM.so.*|libICE.so.*|libwayland-*.so.*) ;;
        libdrm*.so.*|libgbm.so.*|libEGL.so.*|libGL.so.*|libGLX.so.*|libGLdispatch.so.*|libOpenGL.so.*) ;;
        libz.so.*|libzstd.so.*|liblzma.so.*|liblz4.so.*|libbz2.so.*|libexpat.so.*|libffi.so.*|libelf.so.*) ;;
        libglib-2.0.so.*|libgobject-2.0.so.*|libgio-2.0.so.*|libgmodule-2.0.so.*|libgthread-2.0.so.*) ;;
        libdbus-1.so.*|libsystemd.so.*|libudev.so.*|libcap.so.*|libmount.so.*|libblkid.so.*|libselinux.so.*) ;;
        libpcre2-*.so.*|libuuid.so.*|libbsd.so.*|libmd.so.*|libasound.so.*|libpulse*.so.*|libpipewire-*.so.*) ;;
        libfontconfig.so.*|libfreetype.so.*|libharfbuzz.so.*|libgraphite2.so.*|libpng16.so.*|libbrotli*.so.*) ;;
        *) return 1 ;;
    esac
}

# The oldest glibc that has everything the package's files use.
glibc_needed() {
    local needed
    needed=$(elf_files "$root" | xargs -d '\n' objdump -T 2>/dev/null | grep -o 'GLIBC_2\.[0-9]*' | sort -Vu | tail -1)
    echo "${needed#GLIBC_}"
}

part_of_glibc() {
    case $1 in
        ld-linux-x86-64.so.*|linux-vdso.so.*|libc.so.*|libm.so.*|libdl.so.*|libpthread.so.*|librt.so.*|libresolv.so.*|libutil.so.*) ;;
        *) return 1 ;;
    esac
}

compile() {
    echo "== rpxrecomp"
    cargo build --release --locked -j "$JOBS" --manifest-path $src/Cargo.toml --target-dir /work/target
    echo "== cafe"
    # For every x86-64 CPU, not only those like the one that builds it.
    make -f $src/runtime/host.mk HOST=/work/host MARCH=-march=x86-64 JOBS="$JOBS" CAFE_VERSION="$VERSION" -j"$JOBS" host runtime
    echo "== desktop integration"
    rsvg-convert -w 128 -h 128 -o /work/cafe.png $here/appdir/cafe.svg
    cmake -S $here/desktop -B /work/desktop -G Ninja -DCMAKE_BUILD_TYPE=Release -DICON=/work/cafe.png
    cmake --build /work/desktop --parallel "$JOBS"
    cc -O2 -Wall -Wextra -Werror -o /work/system-libraries $here/appdir/system-libraries.c
}

copy_qt() {
    local plugins=$qt/plugins qml=$qt/qml import
    mkdir -p "$root/plugins" "$root/qml"
    # What a window, its input, its pictures and the desktop's file dialogs need on Wayland and X11. The offscreen platform is for tests.
    for import in platforms/libqwayland.so platforms/libqxcb.so platforms/libqoffscreen.so \
        platformthemes/libqxdgdesktopportal.so \
        platforminputcontexts tls networkinformation imageformats/libqjpeg.so wayland-shell-integration wayland-decoration-client \
        wayland-graphics-integration-client xcbglintegrations; do
        [[ -e $plugins/$import ]] || die "Qt's $import is missing"
        mkdir -p "$(dirname "$root/plugins/$import")"
        cp -rL "$plugins/$import" "$root/plugins/$import"
    done
    # The modules that the interface imports, and what those import.
    $qt/libexec/qmlimportscanner -rootPath $src/ui -importPath "$qml" >/work/imports.json
    $qt/libexec/qmlimportscanner -rootPath $here/desktop -importPath "$qml" >/work/prompt-imports.json
    python3 - "$root/qml" "$qml" /work/imports.json /work/prompt-imports.json <<'PY'
import json, shutil, sys
from pathlib import Path

# Qt Quick Controls names every style; Cafe always uses Basic.
styles = tuple("QtQuick.Controls." + style for style in (
    "FluentWinUI3", "Fusion", "Imagine", "Material", "Universal", "Windows", "iOS", "macOS"))
target, installed = Path(sys.argv[1]), Path(sys.argv[2])
missing = set()
for listing in sys.argv[3:]:
    for item in json.loads(Path(listing).read_text()):
        if item["type"] != "module" or item["name"] == "Cafe.Ui" or item["name"].startswith(styles):
            continue
        if "path" not in item:
            missing.add(item["name"])
            continue
        source = Path(item["path"])
        # A module's own files: modules below it are listed by themselves.
        for file in source.rglob("*"):
            nearest = next(p for p in file.parents if (p / "qmldir").exists())
            if file.is_file() and nearest == source and file.suffix != ".qmltypes":
                copy = target / file.relative_to(installed)
                copy.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy(file, copy)
if missing:
    sys.exit(f"QML modules not installed: {', '.join(sorted(missing))}")
PY
}

copy_libraries() {
    local soname path
    # SDL loads this by itself, so nothing names it, and crashes on X11 without it.
    local xrandr=/usr/lib/x86_64-linux-gnu/libXrandr.so.2
    # ldd lists everything below a file, not only what it names itself.
    { elf_files "$root"; echo "$xrandr"; } | while read -r path; do LD_LIBRARY_PATH=$qt/lib ldd "$path"; done >/work/libraries.txt
    echo "${xrandr##*/} => $xrandr" >>/work/libraries.txt
    ! grep 'not found' /work/libraries.txt || die "libraries are missing"
    awk '$2 == "=>" { print $1, $3 }' /work/libraries.txt | sort -u | while read -r soname path; do
        [[ $path != "$app"/* ]] || continue
        ! part_of_glibc "$soname" || continue
        if prefers_system "$soname"; then
            install -Dm644 "$path" "$root/fallback/$soname/$soname"
        else
            install -Dm644 "$path" "$root/lib/$soname"
        fi
        realpath "$path" >>/work/bundled.txt
    done
}

# The path from a file's directory to lib/ is fixed, so the whole tree can be mounted anywhere. An RPATH
# also keeps an LD_LIBRARY_PATH from replacing these, and unlike that variable no other program sees it.
relocate() {
    local path
    elf_files "$root" | while read -r path; do
        strip --strip-debug "$path"
        [[ $path != "$root"/fallback/* ]] || { patchelf --remove-rpath "$path"; continue; }
        patchelf --force-rpath --set-rpath "\$ORIGIN/$(realpath --relative-to="$(dirname "$path")" "$root/lib")" "$path"
    done
}

copy_licenses() {
    local licenses=$app/usr/share/licenses/cafe path package
    mkdir -p "$licenses/libraries" "$licenses/crates"
    install -m644 $src/LICENSE "$licenses/LICENSE"
    install -m644 $src/THIRD_PARTY_NOTICES.md "$licenses/THIRD_PARTY_NOTICES.md"
    install -m644 $src/ui/fonts/OFL.txt "$licenses/libraries/Inter-OFL.txt"
    install -m644 $src/ui/wayland/pointer-constraints-unstable-v1.xml "$licenses/libraries/wayland-pointer-constraints-unstable-v1.xml"
    install -m644 $src/ui/wayland/relative-pointer-unstable-v1.xml "$licenses/libraries/wayland-relative-pointer-unstable-v1.xml"
    install -m644 /usr/share/doc/ffmpeg/COPYING.LGPLv2.1 "$licenses/libraries/ffmpeg-LGPL-2.1.txt"
    install -m644 /usr/share/doc/ffmpeg/LICENSE.md "$licenses/libraries/ffmpeg-LICENSE.md"
    install -m644 /usr/share/doc/vulkan-headers/LICENSE.md "$licenses/libraries/vulkan-headers.md"
    install -m644 /usr/share/doc/vulkan-loader/LICENSE.txt "$licenses/libraries/vulkan-loader.txt"
    install -m644 /usr/share/doc/sdl3/LICENSE.txt "$licenses/libraries/sdl3.txt"
    install -m644 $here/appdir/type2-runtime-LICENSE "$licenses/libraries/appimage-runtime.txt"
    install -m644 /usr/share/doc/libicu76/copyright "$licenses/libraries/icu.txt"
    # What Qt is made of, with each part's license. The LGPL's text is in common-licenses.
    mkdir "$licenses/qt"
    install -m644 -t "$licenses/qt" $qt/sbom/{qtbase,qtdeclarative,qtwayland,qtsvg,qtshadertools}-*.spdx
    cp -r /usr/share/common-licenses "$licenses/common-licenses"

    {
        echo "Cafe $VERSION. Source: https://github.com/sunryze-git/rpxrecomp"
        echo
        echo "Libraries in this package and where their sources are. Licenses are beside this file."
        echo
        echo "ffmpeg 8.0.4 (LGPL build, H.264 decoder only)  https://ffmpeg.org/releases/ffmpeg-8.0.4.tar.xz"
        echo "vulkan-headers 1.4.363.0  https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/vulkan-sdk-1.4.363.0.tar.gz"
        echo "vulkan-loader 1.4.363.0  https://github.com/KhronosGroup/Vulkan-Loader/archive/refs/tags/vulkan-sdk-1.4.363.0.tar.gz"
        local part
        for part in qtbase qtdeclarative qtwayland qtsvg qtshadertools; do
            echo "$part 6.12.1 (LGPL 3)  https://download.qt.io/archive/qt/6.12/6.12.1/submodules/$part-everywhere-src-6.12.1.tar.xz"
        done
        echo "icu 73.2 (Qt's build)  https://github.com/unicode-org/icu/archive/refs/tags/release-73-2.tar.gz"
        echo "sdl3 3.4.22  https://github.com/libsdl-org/SDL/releases/download/release-3.4.22/SDL3-3.4.22.tar.gz"
        echo "appimage runtime 20251108  https://github.com/AppImage/type2-runtime/archive/refs/tags/20251108.tar.gz"
        echo "  which has in it, with the patch and build scripts there:"
        echo "  libfuse 3.15.0 (LGPL 2.1)  https://github.com/libfuse/libfuse/releases/download/fuse-3.15.0/fuse-3.15.0.tar.xz"
        echo "  squashfuse 0.5.2  https://github.com/vasi/squashfuse/archive/0.5.2.tar.gz"
        echo "  musl (MIT), mimalloc (MIT), zstd (BSD) and zlib of Alpine Linux"
    } >"$licenses/SOURCES.txt"

    {
        sort -u /work/bundled.txt | while read -r path; do
            [[ $path != /usr/local/* && $path != $qt/* ]] || continue
            # Debian 13 records files below /usr; some packages still name them without it.
            dpkg-query -S "$path" 2>/dev/null || dpkg-query -S "${path#/usr}" || die "no package owns $path"
        done | sed 's/: .*//'
        # Built into libshaderc or compiled as header-only libraries.
        printf '%s\n' glslang-dev:amd64 spirv-tools libvulkan-memory-allocator-dev
    } | sort -u | while read -r package; do
        install -m644 "/usr/share/doc/${package%%:*}/copyright" "$licenses/libraries/${package%%:*}.txt"
        dpkg-query -W -f '${binary:Package} ${Version}  https://snapshot.debian.org/package/${source:Package}/${source:Version}/\n' "$package"
    done >>"$licenses/SOURCES.txt"

    cargo metadata --format-version 1 --locked --offline --filter-platform x86_64-unknown-linux-gnu \
        --manifest-path $src/Cargo.toml >/work/crates.json
    python3 - "$licenses/crates" /work/crates.json <<'PY'
import json, shutil, sys
from pathlib import Path

target = Path(sys.argv[1])
index = []
for package in json.loads(Path(sys.argv[2]).read_text())["packages"]:
    if package["source"] is None:
        continue
    name = f"{package['name']}-{package['version']}"
    index.append(f"{name}  {package['license'] or 'see its license file'}  https://crates.io/crates/{package['name']}/{package['version']}")
    for file in Path(package["manifest_path"]).parent.iterdir():
        if file.is_file() and file.name.upper().startswith(("LICENSE", "LICENCE", "COPYING", "NOTICE", "UNLICENSE")):
            (target / name).mkdir(exist_ok=True)
            shutil.copyfile(file, target / name / file.name)
(target / "INDEX.txt").write_text("\n".join(sorted(index)) + "\n")
PY
    install -m644 /usr/local/share/doc/rust/COPYRIGHT-library.html "$licenses/libraries/rust-standard-library.html"
}

stage() {
    compile

    if [[ -e $app ]]; then
        chmod -R u+w "$app"
        rm -rf "$app"
    fi
    : >/work/bundled.txt
    mkdir -p "$root"/{bin,lib,libexec/desktop-bin,fallback,runtime,scripts}

    install -m755 /work/host/cafe /work/host/rpx-runtime /work/host/rpx-services /work/target/release/rpxrecomp "$root/bin/"
    install -m644 $here/appdir/qt.conf "$root/bin/qt.conf"
    # Building a game needs the headers and rules, not the runtime's own sources.
    find $src/runtime -maxdepth 1 -type f \( -name '*.h' -o -name '*.mk' -o -name '*.py' \) \
        -exec install -m644 -t "$root/runtime" {} +
    install -m755 $src/scripts/setup.sh "$root/scripts/"
    install -m644 $src/scripts/system-titles.txt "$root/scripts/"

    install -m755 /work/desktop/desktop-prompt /work/system-libraries $here/appdir/desktop-entry "$root/libexec/"
    install -m644 $here/appdir/qt.conf "$root/libexec/qt.conf"
    install -m644 $here/appdir/cleared-variables "$root/libexec/"
    install -m755 $here/appdir/xdg-open "$root/libexec/desktop-bin/"

    copy_qt
    copy_libraries
    relocate
    glibc_needed >"$root/libexec/glibc"
    copy_licenses

    install -m755 $here/appdir/AppRun "$app/AppRun"
    install -Dm644 $here/appdir/cafe.desktop "$app/usr/share/applications/cafe.desktop"
    printf 'X-AppImage-Version=%s\n' "$VERSION" >>"$app/usr/share/applications/cafe.desktop"
    install -Dm644 $here/appdir/cafe.svg "$app/usr/share/icons/hicolor/scalable/apps/cafe.svg"
    local size
    for size in 48 128 256; do
        mkdir -p "$app/usr/share/icons/hicolor/${size}x$size/apps"
        rsvg-convert -w $size -h $size -o "$app/usr/share/icons/hicolor/${size}x$size/apps/cafe.png" $here/appdir/cafe.svg
    done
    ln -s usr/share/applications/cafe.desktop "$app/cafe.desktop"
    ln -s usr/share/icons/hicolor/scalable/apps/cafe.svg "$app/cafe.svg"
    ln -s usr/share/icons/hicolor/256x256/apps/cafe.png "$app/.DirIcon"
}

check() {
    local path tool needed
    for path in bin/cafe bin/rpx-runtime bin/rpx-services bin/rpxrecomp scripts/setup.sh; do
        [[ -x $root/$path ]] || die "$path is missing"
    done
    for path in scripts/system-titles.txt runtime/ppc.h runtime/recomp.mk runtime/iosu.mk; do
        [[ -f $root/$path ]] || die "$path is missing"
    done
    if ((TOOLCHAIN)); then
        for tool in cc c++ clang make python3 bash; do
            [[ -x $root/toolchain/bin/$tool ]] || die "the toolchain has no $tool"
        done
    elif [[ -e $root/toolchain ]]; then
        die "the AppDir has a toolchain it should not have"
    fi
    desktop-file-validate "$app/usr/share/applications/cafe.desktop"

    # The user who runs the package is not the one who built it.
    ! find "$app" ! -perm -o+r ! -type l | grep . || die "files are not readable by everyone"
    for path in "$BUILD_PATH" "$BUILD_HOME"; do
        ! grep -rlF -- "$path" "$app" || die "files name a directory of the build computer: $path"
    done

    # The toolchain came after AppRun's limit was measured.
    needed=$(glibc_needed)
    [[ $needed == "$(<"$root/libexec/glibc")" ]] || die "needs glibc $needed, not $(<"$root/libexec/glibc")"
    echo "needs glibc $needed"
}

pack() {
    local image=/out/$1.AppImage
    check
    rm -f "/work/$1.squashfs"
    # The files have the time of their build, which would make every image another one. mksquashfs takes no
    # time beside this variable.
    env -u SOURCE_DATE_EPOCH mksquashfs "$app" "/work/$1.squashfs" -mkfs-time "$SOURCE_DATE_EPOCH" -all-time "$SOURCE_DATE_EPOCH" -root-owned -noappend -no-xattrs -comp zstd -Xcompression-level 19 \
        -b 1M -processors "$JOBS" -no-progress -quiet
    cat /opt/src/runtime-x86_64 "/work/$1.squashfs" >"$image.new"
    chmod 755 "$image.new"
    mv -f "$image.new" "$image"
    rm -f "/work/$1.squashfs"
    (cd /out && sha256sum "$1.AppImage" >"$1.AppImage.sha256")
}

case ${1-} in
    stage) stage ;;
    pack) pack "$2" ;;
    sources) python3 -B $here/sources.py "$app" /work/sources "/out/$2-sources.tar" ;;
    *) die "usage: assemble.sh stage | pack <name> | sources <name>" ;;
esac
