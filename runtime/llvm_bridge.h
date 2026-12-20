// Included once in mixed bundles and in the differential harness.
#include "ppc.h"

double ir_nan(uint32_t bits) { return f32_load_nan_(bits); }
uint32_t ir_cut(double value) { return f32_store_cut_(value); }
void ir_fpscr(PPCContext *c, uint32_t mask, uint32_t bits, uint32_t set_bit) {
    if (set_bit) mtfsb1_(c, mask);
    else mtfpscr_(c, (c->fpscr & ~mask) | (bits & mask));
}
// Keep the slot constant in a different translation unit so LLVM cannot rematerialize it.
uint8_t *const ir_mem_base = (uint8_t *)PPC_MEM_BASE;

void ir_zero_divide(PPCContext *c) { mtfsb1_(c, 0x04000000u); }
_Static_assert(PPC_RESERVE_SLOTS == 4096, "LLVM reservation hash");
_Static_assert(offsetof(PPCContext, reserve_addr) == 692 && offsetof(PPCContext, reserve_value) == 696,
               "LLVM reservation offsets");
void ir_spin(void) { ppc_spin_wait(); }
void ir_quant_int(PPCContext *c, uint32_t ea, uint32_t word) {
    uint32_t reg = (word >> 21) & 31, one = (word >> 15) & 1, gqr = c->gqr[(word >> 12) & 7];
    if ((word >> 26) < 60) psq_l_(&c->f[reg], &c->p1[reg], ea, one, gqr);
    else psq_st_(c->f[reg], c->p1[reg], ea, one, gqr);
}
void ir_multiple(PPCContext *c, uint32_t ea, uint32_t first, uint32_t store) {
    for (uint32_t i = first; i < 32; i++, ea += 4) {
        if (store) st32(ea, c->r[i]);
        else c->r[i] = ld32(ea);
    }
}
