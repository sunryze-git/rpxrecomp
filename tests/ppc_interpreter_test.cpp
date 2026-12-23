// Runs the cases of ppc_diff_test.c through the interpreter for generated code instead of the
// recompiled functions.
#include "../runtime/ppc_interpreter.cpp"
#include <cstdarg>
#include <cstdlib>
extern "C" {
#include "ppc_diff_cases.h"
}

__thread uint8_t *ppc_mem = g_recomp_mem;

void ppc_no_process(const char *) { abort(); }
void fatal(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    abort();
}
uint8_t *mapped_memory(uint32_t, uint32_t) { return nullptr; }
ppc_func_t *ppc_lookup(uint32_t addr) { fatal("unexpected call to %08X\n", addr); }

extern "C" void diff_interpret(PPCContext *c, uint32_t area, uint32_t size) { ppc_interpret(c, area, area, size); }
