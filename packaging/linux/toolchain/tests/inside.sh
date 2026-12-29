# Run by test.py in the sandbox, by the payload's Bash. The payload is at $1, away from where it was
# assembled, and read-only. /cafe has the parts of the application that a build uses.
set -euo pipefail
toolchain=$1
export PATH=$toolchain/bin HOME=/work RPX_SKIP_HOST=1 JOBS=2 LC_ALL=C
# What a developer's session may have.
export CPATH=/nonexistent LIBRARY_PATH=/nonexistent PYTHONHOME=/nonexistent PYTHONPATH=/nonexistent CCC_OVERRIDE_OPTIONS='+--nonexistent'
cd /work

for tool in $(</cafe/tests/tools.txt); do
    [[ $(type -P "$tool") == "$toolchain/bin/$tool" ]] || { echo "no $tool in the payload"; exit 1; }
done
[[ $(clang -dumpmachine) == x86_64*linux* ]]
if touch "$toolchain/written" 2>/dev/null; then echo "the payload is not read-only"; exit 1; fi

# Rust's standard library needs GCC's library, which the smallest systems lack. The tools find their own.
rpxrecomp() { LD_LIBRARY_PATH=$toolchain/lib /cafe/bin/rpxrecomp "$@"; }
rpxrecomp iosu /cafe/tests/fw-body.bin -o "/work/my iosu" --runtime /cafe/runtime --process MCP
rpxrecomp /cafe/tests/program.rpx -o "/work/my program" --runtime /cafe/runtime --keep-build
# A second build has nothing to do.
before=$(stat -c %y "my program/app.so")
rpxrecomp /cafe/tests/program.rpx -o "/work/my program" --runtime /cafe/runtime --keep-build
[[ $(stat -c %y "my program/app.so") == "$before" ]] || { echo "an unchanged program was linked again"; exit 1; }
grep -q text_bytes "my program/app.so.build.json"
grep -q '"version": "clang version' "my program/app.so.build.json"
compgen -G "my program/*.ll" >/dev/null
