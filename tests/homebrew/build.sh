#!/usr/bin/env bash
set -euo pipefail
if [[ -z ${DEVKITPRO:-} || ! -f ${WUT_ROOT:-$DEVKITPRO/wut}/share/wut.specs ]] ||
   ! command -v powerpc-eabi-gcc >/dev/null ||
   ! command -v powerpc-eabi-g++ >/dev/null ||
   ! command -v elf2rpl >/dev/null; then
    echo "homebrew: SKIP (devkitPPC, wut and elf2rpl required)"
    exit 77
fi
out=$(realpath -m "$1")
mkdir -p "$out"
cd "$(dirname "$0")"
wut=${WUT_ROOT:-$DEVKITPRO/wut}
flags=(-DESPRESSO -mcpu=750 -meabi -mhard-float -ffunction-sections -fdata-sections
       -I"$wut/include" -L"$wut/lib" -specs="$wut/share/wut.specs")
for opt in O2 Os; do
    powerpc-eabi-gcc "${flags[@]}" "-$opt" "-DOPTIMIZATION=\"-$opt\"" switch.c -lwut -o "$out/switch-$opt.elf"
    elf2rpl "$out/switch-$opt.elf" "$out/switch-$opt.rpx"
done
powerpc-eabi-g++ "${flags[@]}" -Os -fexceptions exception.cpp -lwut -o "$out/exception.elf"
elf2rpl "$out/exception.elf" "$out/exception.rpx"
powerpc-eabi-gcc "${flags[@]}" -O2 -Wall -Wextra gx2_conformance.c -lwut -o "$out/gx2_conformance.elf"
elf2rpl "$out/gx2_conformance.elf" "$out/gx2_conformance.rpx"
powerpc-eabi-gcc "${flags[@]}" -O2 -Wall -Wextra cafe_behavior.c -lwut -o "$out/cafe_behavior.elf"
elf2rpl "$out/cafe_behavior.elf" "$out/cafe_behavior.rpx"
powerpc-eabi-gcc "${flags[@]}" -O2 -Wall -Wextra gx2_bench.c -lwut -o "$out/gx2_bench.elf"
elf2rpl "$out/gx2_bench.elf" "$out/gx2_bench.rpx"
powerpc-eabi-gcc "${flags[@]}" -O2 -Wall rendezvous_end.c -lwut -o "$out/rendezvous_end.elf"
elf2rpl "$out/rendezvous_end.elf" "$out/rendezvous_end.rpx"
