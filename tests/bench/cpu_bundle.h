// The support code that recomp_tables.c and the runtime give a bundle, for the kernels bench_kernels generates.
#define PPC_BUNDLE_STATE 1
#include "ppc.h"

uint64_t ppc_timebase(void) { return 0; }
void ppc_save_point(PPCContext *c, jmp_buf *point, uintptr_t frame) { abort(); }
void ppc_unwound(uintptr_t below) {}
void ppc_interrupt(PPCContext *c, uint32_t addr) { abort(); }

static void unexpected(const char *what, uint32_t addr) {
    fprintf(stderr, "cpu_bench: %s at %08X\n", what, addr);
    abort();
}
ppc_func_t *ppc_lookup_slow(uint32_t addr) { unexpected("no function", addr); return 0; }
void ppc_trap(PPCContext *c, uint32_t addr) { unexpected("trap", addr); }
void ppc_syscall(PPCContext *c, uint32_t addr) { unexpected("system call", addr); }
void ppc_unsupported(PPCContext *c, uint32_t addr, uint32_t word) { unexpected("unsupported instruction", addr); abort(); }
void ppc_bad_branch(PPCContext *c, uint32_t addr, uint32_t target) { unexpected("bad branch", addr); abort(); }
