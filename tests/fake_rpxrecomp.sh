#!/bin/sh
# Stands in for rpxrecomp in setup_test.py and nandstore_test.cpp. It copies a dump's titles to the NAND and
# writes what a build leaves: a library with the runtime's build ID, and the original's hash.
#   FAKE_REAL     the real rpxrecomp, which says what a title's program is. Without it, titles have only one
#   FAKE_LOG      gets the arguments of each call
#   FAKE_RUNTIME  the runtime folder whose headers make the build ID
#   FAKE_BREAK    how builds whose arguments contain FAKE_MATCH go wrong while they end well
#   FAKE_DOWNLOAD_FAILS  makes downloads fail
#   FAKE_FROM, FAKE_TO  write below FAKE_TO what is asked for below FAKE_FROM
set -e
program_of() {
    if [ -n "$FAKE_REAL" ]; then "$FAKE_REAL" program "$1"; else find "$1/code" -iname '*.rpx'; fi
}
if [ "$1" = program ]; then
    program_of "$2"
    exit
fi
echo "$@" >>"$FAKE_LOG"
if [ "$1" = nus ]; then
    [ -z "$FAKE_DOWNLOAD_FAILS" ]
    exit
fi
if [ "$1" = nand ]; then
    [ "$FAKE_BREAK" != nand ] || exit 0
    [ "$2" != tickets ] || exit 0
    [ "$2" != upgrade ] || [ -d "$4/storage_mlc01/sys/title" ] || exit 0
    mkdir -p "$5/mlc/sys/title"
    cp -R "$4/storage_mlc01/sys/title/." "$5/mlc/sys/title"
    [ -f "$5/nand.json" ] || echo '{}' >"$5/nand.json"
    exit
fi
if [ "$1 $2" = "title build" ]; then
    [ "$4" = --nand ] && [ "$6" = --out ] || exit 2
    set -- "$5/mlc/usr/title/${3%????????}/${3#????????}" -o "$7/bundles/$3"
fi
how=
case "$*" in *"$FAKE_MATCH"*) how=$FAKE_BREAK ;; esac
symbol=recomp_build_id headers="recomp_abi.h ppc.h"
if [ "$1" = iosu ]; then
    program=$2 name=iosu symbol=iosu_build_id headers="iosu_abi.h arm.h"
elif [ -d "$1" ]; then
    program=$(program_of "$1")
    name=$(basename "$program")
    name=${name%.*}
else
    program=$1 name=app
fi
while [ "$1" != -o ]; do shift; done
out=$2
case $out in "${FAKE_FROM:-/dev/null}"*) out=$FAKE_TO${out#"$FAKE_FROM"} ;; esac
[ "$how" != nothing ] || exit 0
mkdir -p "$out"
library=$out/$name.${FAKE_SUFFIX:-so}
# shellcheck disable=SC2086
id=$(cd "$FAKE_RUNTIME" && sha256sum $headers | cut -d ' ' -f1 | sha256sum | cut -d ' ' -f1)
[ "$how" != old ] || id=0000
printf 'const char %s[] = "%s";\n' "$symbol" "$id" | cc -shared -fPIC -x c -o "$library" -
sha256sum "$(realpath "$program")" >"$out/$name.sources"
case $how in
    no-library) rm "$library" ;;
    empty) : >"$library" ;;
    truncated) head -c -64 "$library" >"$out/new" && mv "$out/new" "$library" ;;
    no-sources) rm "$out/$name.sources" ;;
    other) sha256sum "$(realpath "$0")" >"$out/$name.sources" ;;
    changed) sed "s/^[0-9a-f]*/$(printf %064d 0)/" "$out/$name.sources" >"$out/new" && mv "$out/new" "$out/$name.sources" ;;
esac
