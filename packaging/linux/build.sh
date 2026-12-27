#!/usr/bin/env bash
# build.sh [options]
#
# Builds Cafe for Linux x86_64 from this checkout into one file that needs nothing installed:
# build/appimage/Cafe-x86_64.AppImage, with its checksum beside it.
# Needs Podman or Docker, and the network the first time. The compiler Cafe uses to build games comes
# from toolchain.sh.
#
# Options:
#   --jobs <n>            Parallel compile jobs (default: 4)
#   --sources             Also write Cafe-x86_64-sources.tar, the source of everything that is bundled,
#                         which has to be published with the AppImage (1.3 GB, more to download)
#   --without-toolchain   For tests of the packaging alone: leave the compiler out. The result cannot
#                         build games, and is named Cafe-x86_64-no-toolchain.AppImage
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(cd "$here/../.." && pwd)
out=$repo/build/appimage
jobs=4
toolchain=1
sources=0

die() { echo "build.sh: $*" >&2; exit 1; }

while (($#)); do
    case $1 in
        --jobs) [[ ${2-} =~ ^[1-9][0-9]*$ ]] || die "--jobs needs a number"; jobs=$2; shift 2 ;;
        --sources) sources=1; shift ;;
        --without-toolchain) toolchain=0; shift ;;
        -h|--help) sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) die "unknown option: $1" ;;
    esac
done

[[ $(uname -sm) == "Linux x86_64" ]] || die "builds on Linux x86_64 only"
((toolchain || !sources)) || die "--sources is for the whole package"
((!toolchain)) || [[ -x $here/toolchain.sh ]] || die "packaging/linux/toolchain.sh is missing"

if command -v podman >/dev/null; then
    engine=(podman)
    user=(--userns=keep-id)
elif command -v docker >/dev/null; then
    engine=(docker)
    user=(--user "$(id -u):$(id -g)")
else
    die "needs Podman or Docker"
fi

mkdir -p "$out"
exec 9>"$out/lock"
flock --nonblock 9 || die "another build is using $out"
echo "== build environment"
"${engine[@]}" build -f "$here/builder/Containerfile" -t localhost/cafe-appimage-builder "$here/builder"
image=$("${engine[@]}" image inspect --format '{{.Id}}' localhost/cafe-appimage-builder)
image=${image#sha256:}
# Objects from another environment must not be reused: make does not see that its compiler changed.
work=$out/work-${image:0:12}
mkdir -p "$work/home"

# A release has the name of its tag, whatever other tags the commit has.
version=${CAFE_RELEASE:-$(git -C "$repo" describe --tags --always --abbrev=8 | grep -x '[[:alnum:]._+/-]*' || git -C "$repo" rev-parse --short=8 HEAD)}
[[ -z $(git -C "$repo" status --porcelain) ]] || version+=-modified
epoch=$(git -C "$repo" log -1 --format=%ct)

# The sources are read-only at /src, so no path of this computer gets into the program. Qt puts a time in its
# resources, which make does not build again for another commit, so that one is always the same.
run() {
    "${engine[@]}" run --rm "${user[@]}" --security-opt label=disable \
        -v "$repo:/src:ro" -v "$out:/out" -v "$work:/work" -w /work \
        -e HOME=/work/home -e JOBS="$jobs" -e VERSION="$version" -e SOURCE_DATE_EPOCH="$epoch" \
        -e QT_RCC_SOURCE_DATE_OVERRIDE=1 \
        -e BUILD_PATH="$repo" -e BUILD_HOME="$HOME" "$image" "$@"
}

run bash /src/packaging/linux/assemble.sh stage

name=Cafe-x86_64
if ((toolchain)); then
    echo "== toolchain"
    JOBS=$jobs "$here/toolchain.sh" "$out/AppDir/usr/lib/cafe"
else
    echo "build.sh: leaving the compiler out; this AppImage is for tests only" >&2
    name+=-no-toolchain
fi

run env TOOLCHAIN="$toolchain" bash /src/packaging/linux/assemble.sh pack "$name"
((!sources)) || run bash /src/packaging/linux/assemble.sh sources "$name"
echo
echo "Built $out/$name.AppImage ($(du -h --apparent-size "$out/$name.AppImage" | cut -f1))"
