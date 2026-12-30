#include "ir_host.h"
#include "../runtime/ppc_support.cpp"
#include <sys/mman.h>

// The guest space of the root process.
#define BASE ((uint8_t *)PPC_DEFAULT_MEM_BASE)
#define UNEXPECTED(name, ...)                                                \
    {                                                                        \
        fprintf(stderr, "unexpected " name "\n" __VA_OPT__(, ) __VA_ARGS__); \
        abort();                                                             \
    }

__thread uint8_t *ppc_mem;

extern "C" {
extern uint8_t *const ir_mem_base = BASE;
ppc_func_t **ppc_code_table;
uint32_t ppc_code_base, ppc_code_size;
uint32_t ppc_reserve_versions[PPC_RESERVE_SLOTS];
// Disabled, so every gathered store reaches ppc_gather_store.
static GatherPipe closed_pipes[3];
GatherPipe *ppc_gather_pipes = closed_pipes;

uint8_t *map_memory(void *at) {
    const int flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (at ? MAP_FIXED_NOREPLACE : 0);
    void *mem = mmap(at, 1ull << 32, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (mem == MAP_FAILED || (at && mem != at)) UNEXPECTED("mapping at %p", mem)
    return (uint8_t *)mem;
}
uint8_t *map_guest_memory(void) { return ppc_mem = map_memory(BASE); }
size_t live_guest_jumps(void) { return t_records.count; }

#pragma GCC diagnostic ignored "-Wunused-parameter"
#define DEFAULT __attribute__((weak))
DEFAULT void ppc_no_process(const char *caller)
    UNEXPECTED("use of guest memory without map_guest_memory: %s", caller) DEFAULT ppc_func_t *ppc_lookup(uint32_t addr)
        UNEXPECTED("ppc_lookup of %08X", addr) DEFAULT ppc_func_t *ppc_lookup_slow(uint32_t addr)
            UNEXPECTED("call to %08X", addr) DEFAULT uint32_t *ppc_reservation_table(void) {
    return ppc_reserve_versions;
}
DEFAULT uint64_t ppc_timebase(void) { return 0; }
DEFAULT void ppc_trap(PPCContext *c, uint32_t addr) UNEXPECTED("trap at %08X", addr) DEFAULT
    void ppc_syscall(PPCContext *c, uint32_t addr) UNEXPECTED("system call at %08X", addr) DEFAULT
    void ppc_interrupt(PPCContext *c, uint32_t addr) UNEXPECTED("interrupt at %08X", addr) DEFAULT
    void ppc_unsupported(PPCContext *c, uint32_t addr, uint32_t word)
        UNEXPECTED("%08X at %08X, which is unsupported", word, addr) DEFAULT
    void ppc_bad_branch(PPCContext *c, uint32_t addr, uint32_t target)
        UNEXPECTED("branch from %08X to %08X", addr, target) DEFAULT
    void ppc_save_point(PPCContext *c, jmp_buf *point, uintptr_t frame) UNEXPECTED("save point") DEFAULT
    void ppc_unwound(uintptr_t below) {}
DEFAULT void ppc_gather_store(uint32_t ea, uint64_t value, unsigned size)
    UNEXPECTED("store to the gather pipe at %08X", ea) DEFAULT uint32_t ppc_read_pipe_status(uint32_t core) {
    return 0;
}
}
