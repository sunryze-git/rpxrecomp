#!/bin/bash
set -euo pipefail
fail() { echo "acceptance: $*" >&2; exit 1; }
root=$EXPECTED_ROOT
out="$XDG_CACHE_HOME/rpxrecomp/recomp"
[[ ${CAFE_PACKAGE_ROOT-} == "$root" && ${CAFE_BUILD_ROOT-} == "$out" &&
   ${RECOMP_ROOT-} == "$out/root" && ${RECOMP_IOSU-} == "$out/iosu" &&
   ${RECOMP_BUNDLES-} == "$out/bundles" ]] || fail "incorrect AppRun package or build paths"
for tool in cc c++ clang make bash python3; do
    path=$(command -v "$tool") || fail "missing packaged $tool"
    [[ $path == "$root/toolchain/bin/$tool" ]] || fail "$tool resolved outside toolchain: $path"
    "$tool" --version >/dev/null
done
inputs="/tmp/Test Inputs"
nand="$XDG_DATA_HOME/rpxrecomp/nand"
setup=(bash "$root/scripts/setup.sh" --dumps "$inputs/dump" --jobs 2 --skip root --skip menu)
export RPX_PROGRESS=1
if "${setup[@]}" --fw "$inputs/missing"; then fail "accepted missing firmware"; fi
"${setup[@]}" --fw "$inputs/fw body.bin" | tee /tmp/setup.log
grep -q 'rpx-progress: stage .* iosu' /tmp/setup.log || fail "missing IOSU progress"
[[ -s $nand/nand.json ]] || fail "no NAND manifest in XDG data"
"$root/bin/rpxrecomp" "$inputs/dump/system/title/00050010/1000400a/code/root.rpx" -o "$RECOMP_ROOT"
"$root/bin/rpxrecomp" "$inputs/Game Folder" --nand -o "$RECOMP_BUNDLES/game"
for program in "$RECOMP_ROOT/app" "$RECOMP_BUNDLES/game/game"; do
    grep -q '"llvm_compiler": "clang version' "$program.so.build.json" || fail "not built with the LLVM backend: $program.so"
done
save="$nand/mlc/usr/save/00050000/12345678/user/common"
mkdir -p "$save"
echo saved >"$save/test.sav"
cd "$HOME"
sha256sum "$nand/nand.json" "$save/test.sav" >persisted.sha256
for program in "$RECOMP_IOSU/iosu" "$RECOMP_ROOT/app" "$RECOMP_BUNDLES/game/game"; do
    [[ $(head -c4 "$program.so") == $'\177ELF' ]] || fail "missing ELF library: $program.so"
    sha256sum --check "$program.sources"
    sha256sum "$program.so" "$program.sources" >>persisted.sha256
done
