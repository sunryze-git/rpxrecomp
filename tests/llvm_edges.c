// Synthetic guest memory. Only the touched pages of the 4 GiB mapping are committed.
#include <assert.h>
#include <sys/mman.h>
#define PPC_MEM_BASE 0x200000000ull
#define PPC_GATHER_PIPE 1
#include "llvm_bridge.h"

uint32_t ppc_reserve_versions[PPC_RESERVE_SLOTS];
ppc_func_t **ppc_code_table;
uint32_t ppc_code_base, ppc_code_size;
static unsigned gathers, interrupts;
void ppc_gather_store(uint32_t ea, uint64_t value, unsigned size) {
    assert(size == 4);
    if (gathers == 0) assert(ea == 0xfc2a0000 && value == 0x12345678);
    else if (gathers == 1) assert(ea == 0xfc2ffff8 && value == 0x3f800000);
    else assert(gathers == 2 && ea == 0xfc2ffffc && value == 0xc0000000);
    gathers++;
}
void ppc_interrupt(PPCContext *c, uint32_t pc) {
    assert(pc == 0x2004 && c->ctr == 2 && c->r[3] == 1);
    c->attention = 0;
    c->r[3] = 10;
    interrupts++;
}
ppc_func_t *ppc_lookup_slow(uint32_t addr) { (void)addr; __builtin_trap(); }
static void indirect(PPCContext *c) { assert(c->lr == 0x4004); c->r[4] = 42; }
void fn_00001000(PPCContext *);
void fn_00002000(PPCContext *);
void fn_00003000(PPCContext *);
void fn_00004000(PPCContext *);
void fn_00005000(PPCContext *);
void fn_00006000(PPCContext *);
void fn_00007000(PPCContext *);
void fn_00008000(PPCContext *);
void fn_00009000(PPCContext *);
void fn_0000A000(PPCContext *);
void fn_0000A008(PPCContext *);
void imp_0(PPCContext *c) { c->r[7] = 77; }
int main(void) {
    uint8_t *mem = mmap((void *)PPC_MEM_BASE, 1ull << 32, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(mem == (void *)PPC_MEM_BASE);
    PPCContext c = {.core = 1};
    c.r[4] = 0x12345678;
    const uint32_t addresses[] = {0, 4095, 0xfc29ffff, 0xfc300000, 0xfffffeff, 0xffffff00};
    for (unsigned i = 0; i < sizeof(addresses) / sizeof(*addresses); i++) {
        uint32_t ea = addresses[i];
        c.r[3] = ea - 4;
        fn_00001000(&c);
        assert(ld32(ppc_ea(&c, ea)) == c.r[4] && c.r[5] == c.r[4]);
    }
    assert(!gathers);
    c.r[3] = 0xfc2a0000 - 4;
    uint32_t before = ld32(0xfc2a0000);
    fn_00001000(&c);
    assert(gathers == 1 && ld32(0xfc2a0000) == before);
    c.r[3] = 0xfc2ffff8;
    c.f[2] = 1.0;
    c.p1[2] = -2.0;
    fn_00009000(&c);
    assert(gathers == 3);
    c.r[3] = 128;
    st32(128, 0x98765432);
    fn_0000A000(&c);
    assert(c.r[4] == 0x98765432 && c.lr == 0xa004);
    st32(128, 0x87654321);
    fn_0000A008(&c);
    assert(c.r[4] == 0x87654321);
    c.r[3] = 0;
    c.ctr = 3;
    c.attention = 1;
    fn_00002000(&c);
    assert(interrupts == 1 && c.r[3] == 12 && !c.ctr);
    fn_00003000(&c);
    assert(c.r[3] == 19 && c.lr == 0x3004);
    ppc_func_t *table[] = {indirect};
    ppc_code_table = table;
    ppc_code_base = c.ctr = 0x8000;
    ppc_code_size = 4;
    fn_00004000(&c);
    assert(c.r[4] == 42);
    c.r[3] = 0;
    fn_00005000(&c);
    assert(c.r[5] == 12 && c.r[6] == 13 && c.lr == 0x501c);
    fn_00005000(&c);
    assert(c.r[5] == 14 && c.r[6] == 15);
    fn_00006000(&c);
    assert(c.r[7] == 77);
    const uint32_t blocks[] = {4093, 0xffffff00, 0xfffffefc};
    for (unsigned i = 0; i < sizeof(blocks) / sizeof(*blocks); i++) {
        c.r[3] = blocks[i];
        for (unsigned j = 25; j < 32; j++) c.r[j] = 0xa1b20000 + j;
        fn_00007000(&c);
        for (unsigned j = 25; j < 32; j++) {
            assert(ld32(ppc_ea(&c, blocks[i]) + 4 * (j - 25)) == 0xa1b20000 + j);
            c.r[j] = 0;
        }
        fn_00008000(&c);
        for (unsigned j = 25; j < 32; j++) assert(c.r[j] == 0xa1b20000 + j);
    }
}
