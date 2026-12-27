// Runs the cases of ppc_diff_test.c through the interpreter for generated code instead of the
// recompiled functions.
#include "../runtime/ppc_interpreter.cpp"
#include "process_stubs.h"
#include <cstdarg>
#include <cstdlib>
extern "C" {
#include "ppc_diff_cases.h"
}

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
extern "C" uint32_t ppc_reserve_versions[PPC_RESERVE_SLOTS];

void fatal(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    abort();
}
uint8_t *mapped_memory(uint32_t, uint32_t) { return nullptr; }
ppc_func_t *ppc_lookup(uint32_t addr) { fatal("unexpected call to %08X\n", addr); }

extern "C" void diff_interpret(PPCContext *c, uint32_t area, uint32_t size) {
    static RecompBundle bundle{.reserve_versions = ppc_reserve_versions};
    static Process process;
    process.bundle = &bundle;
    process.mem = g_recomp_mem;
    ProcessScope scope(&process);
    ppc_interpret(c, area, area, size);
}
