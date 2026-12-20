// Included once in mixed bundles and in the differential harness.
#include "ppc.h"

double ir_nan(uint32_t bits) { return f32_load_nan_(bits); }
uint32_t ir_cut(double value) { return f32_store_cut_(value); }
double ir_convert(double value, uint32_t truncate) {
    return truncate ? fctiwz_(value) : fctiw_(value);
}
void ir_fpscr(PPCContext *c, uint32_t mask, uint32_t bits, uint32_t set_bit) {
    if (set_bit) mtfsb1_(c, mask);
    else mtfpscr_(c, (c->fpscr & ~mask) | (bits & mask));
}
uint32_t ir_core(PPCContext *c, uint32_t ea) { return ppc_ea(c, ea); }
void ir_store(PPCContext *c, uint32_t ea, uint64_t value, uint32_t width, uint32_t stack) {
    if (!stack) ea = ppc_ea(c, ea);
    switch (width) {
    case 8: st8(ea, value); break;
    case 16: st16(ea, value); break;
    case 32: st32(ea, value); break;
    case 64: st64(ea, value); break;
    }
}
uint32_t ir_reserve(PPCContext *c, uint32_t ea) { return lwarx_(c, ppc_ea(c, ea)); }
void ir_conditional(PPCContext *c, uint32_t ea, uint32_t value) {
    c->cr[0] = (stwcx_(c, ppc_ea(c, ea), value) ? 2 : 0) | c->so;
}
// Keep the slot constant in a different translation unit so LLVM cannot rematerialize it.
uint8_t *const ir_mem_base = (uint8_t *)PPC_MEM_BASE;

double ir_div(PPCContext *c, double a, double b) { return fdiv_(c, a, b); }
uint32_t ir_compare(PPCContext *c, double a, double b) { return scalar_fcmp_(c, a, b); }
void ir_spin(void) { ppc_spin_wait(); }
void ir_quant(PPCContext *c, uint32_t ea, uint32_t word) {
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
