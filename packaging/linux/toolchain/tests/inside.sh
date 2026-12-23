# Run by test.py in the sandbox, by the payload's Bash. The payload is at $1, away from where it was
# assembled, and read-only. /cafe has the parts of the application that a build uses.
set -euo pipefail
toolchain=$1
export PATH=$toolchain/bin HOME=/work RPX_SKIP_HOST=1 JOBS=2 LC_ALL=C
# What a developer's session may have.
export CPATH=/nonexistent LIBRARY_PATH=/nonexistent GCC_EXEC_PREFIX=/nonexistent/ PYTHONHOME=/nonexistent PYTHONPATH=/nonexistent CCC_OVERRIDE_OPTIONS='+--nonexistent'
cd /work

for tool in $(</cafe/tests/tools.txt); do
    [[ $(type -P "$tool") == "$toolchain/bin/$tool" ]] || { echo "no $tool in the payload"; exit 1; }
done
# The setup asks both for their target.
[[ $(cc -dumpmachine) == x86_64*linux* && $(c++ -dumpmachine) == x86_64*linux* ]]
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
# Clang compiled the program's LLVM IR.
grep -q '"llvm_compiler": "clang version' "my program/app.so.build.json"
compgen -G "my program/*.ll" >/dev/null

cc -w -std=gnu2x -I/cafe/runtime -DPPC_MEM_BASE=0x100000000ull -rdynamic -o run /cafe/tests/run.c -ldl -lm
./run "my program/app.so" "my iosu/iosu.so"

# The PowerPC helpers and recompiled instructions against their reference, for each level this CPU runs.
for level in x86-64 x86-64-v2 x86-64-v3; do
    printf 'int main(void){return !__builtin_cpu_supports("%s");}' "$level" | cc -x c -o supported -
    ./supported || continue
    flags=$(make -s --no-print-directory -f /cafe/runtime/recomp.mk RUNTIME=/cafe/runtime MEM_BASE=0 MARCH="-march=$level" \
        --eval='flags:; @echo $(CFLAGS)' flags)
    # Their quotes are for a shell.
    eval "flags=($flags)"
    cc "${flags[@]}" -UPPC_MEM_BASE -DPPC_GATHER_PIPE=1 -o helpers /cafe/tests/ppc_helpers_test.c -lm
    ./helpers
    cc "${flags[@]}" -UPPC_MEM_BASE -DPPC_MEM_BASE='((uintptr_t)g_recomp_mem)' -I/cafe/tests -c /cafe/tests/ppc_diff_cases.c
    cc -O1 -w -std=gnu2x -ffp-contract=off -frounding-math -I/cafe/runtime -I/cafe/tests -c /cafe/tests/ppc_diff_test.c
    cc -o diff ppc_diff_test.o ppc_diff_cases.o -lm
    ./diff
    echo "$level: ok"
done
