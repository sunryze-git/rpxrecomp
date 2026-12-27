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
static uint32_t expected_pipe;
static unsigned mixed; // stores gathered from the functions that store every width
void ppc_gather_store(uint32_t ea, uint64_t value, unsigned size) {
    if (ea >= 0xfc2b0000 && ea < 0xfc2b0100) {
        static const unsigned offsets[] = {0, 2, 4, 8};
        const uint64_t values[] = {0x78, 0x5678, 0x12345678, f64_bits(-2.5)};
        assert(mixed < 4 && size == 1u << mixed);
        assert(ea == 0xfc2b0000 + offsets[mixed] && value == values[mixed]);
        mixed++;
        return;
    }
    assert(size == 4);
    if (expected_pipe) {
        assert(ea == expected_pipe && value == (gathers % 2 ? 0x11223344 : 0x55667788));
        expected_pipe += 4;
    } else if (gathers == 0) assert(ea == 0xfc2a0000 && value == 0x12345678);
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
void fn_0000B000(PPCContext *);
void fn_0000C000(PPCContext *);
void fn_0000D000(PPCContext *);
void fn_0000E000(PPCContext *);
void fn_0000F000(PPCContext *);
void fn_00010000(PPCContext *);
void fn_00011000(PPCContext *);
void fn_00012000(PPCContext *);
void fn_00013000(PPCContext *);
void fn_00014000(PPCContext *);
void fn_00015000(PPCContext *);
void fn_00016000(PPCContext *);
void fn_00017000(PPCContext *);
void imp_0(PPCContext *c) { c->r[7] = 77; }
int main(void) {
    uint8_t *mem = mmap((void *)PPC_MEM_BASE, 1ull << 32, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(mem == (void *)PPC_MEM_BASE);
    PPCContext c = {.core = 1};
    for (unsigned i = 0; i < 2; ++i) {
        c.r[3] = i - 1;
        c.r[4] = c.r[7] = 99;
        fn_00011000(&c);
        assert(c.r[3] == i && c.r[4] == (i ? 9 : 17) && c.r[5] == 3);
        assert(c.r[7] == 33 && c.r[8] == c.r[4] + 1 && c.r[9] == 34);
        assert(c.lr == 0x11020);
    }
    c.r[3] = 128;
    st32(128, 0x3fc00000); st32(132, 0x40800000);
    c.r[7] = 99;
    fn_00012000(&c);
    assert(c.f[2] == 1.5 && c.p1[2] == 1.5 && c.r[7] == 33);
    assert(ld32(144) == 42 && c.r[31] == 42 && c.r[9] == 43);
    c.r[4] = 0x12345678;
    const uint32_t addresses[] = {0, 4095, 0xfc29ffff, 0xfc300000, 0xfffffeff, 0xffffff00};
    for (unsigned i = 0; i < sizeof(addresses) / sizeof(*addresses); i++) {
        uint32_t ea = addresses[i];
        c.r[3] = ea - 4;
        fn_00001000(&c);
        assert(ld32(ppc_ea(&c, ea)) == c.r[4] && c.r[5] == c.r[4]);
    }
    // Every width takes the ordinary, per-core and gather pipe paths, on each core.
    c.f[2] = -2.5;
    for (c.core = 0; c.core < 4; c.core++) {
        const uint32_t bases[] = {0x4000, 0xfc300000, 0xfffffe80, 0xffffff40};
        for (unsigned i = 0; i < sizeof(bases) / sizeof(*bases); i++) {
            const uint32_t ea = ppc_ea(&c, bases[i]);
            memset(mem + ea, 0, 32);
            c.r[3] = bases[i];
            fn_00013000(&c);
            assert(ld8(ea) == 0x78 && ld16(ea + 2) == 0x5678 && ld32(ea + 4) == 0x12345678);
            assert(ld64(ea + 8) == f64_bits(-2.5));
            assert(c.r[5] == 0x78 && c.r[6] == 0x5678 && c.r[7] == 0x12345678 && c.f[3] == -2.5);
        }
        // Stack addresses are never remapped.
        c.r[1] = 0xffffff40;
        memset(mem + c.r[1], 0, 32);
        fn_00014000(&c);
        assert(ld8(c.r[1]) == 0x78 && ld16(c.r[1] + 2) == 0x5678 && ld32(c.r[1] + 4) == 0x12345678);
        assert(ld64(c.r[1] + 8) == f64_bits(-2.5));
        c.r[1] = 0xffffff80;
        fn_0000C000(&c); // stwu
        assert(c.r[1] == 0xffffff70 && ld32(0xffffff70) == 0xffffff80);
        c.r[1] = 0xffffffc0;
        memset(mem + 0xffffff90, 0, 48);
        fn_00016000(&c); // stbu, sthu and stfdu
        assert(c.r[1] == 0xffffff90 && ld8(0xffffffb0) == 0x78 && ld16(0xffffffa0) == 0x5678);
        assert(ld64(0xffffff90) == f64_bits(-2.5));
    }
    c.core = 1;
    c.r[3] = c.r[1] = 0xfc2b0000;
    fn_00013000(&c);
    assert(mixed == 4 && !ld64(0xfc2b0000) && !ld64(0xfc2b0008));
    mixed = 0;
    fn_00014000(&c);
    assert(mixed == 4 && !ld64(0xfc2b0000) && !ld64(0xfc2b0008));
    // A compare keeps the summary overflow bit in the field, and only there.
    for (unsigned i = 0; i < 6; i++) {
        const int32_t left[] = {-1, 0, 1};
        c.r[3] = left[i % 3];
        c.so = i / 3;
        fn_00015000(&c);
        assert(c.cr[0] == ((8 >> (i % 3 == 0 ? 0 : i % 3 == 1 ? 2 : 1)) | c.so));
        assert(c.r[4] == i % 3 + 1 && c.r[5] == c.so);
    }
    c.so = 0;
    c.r[4] = 0x12345678;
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
    const uint32_t inputs[] = {0, 0x80000000, 1, 0x80000001, 0x7fffff, 0x800000,
        0x7f800000, 0xff800000, 0x7f800001, 0xffc01234, 0x3f800001};
    c.r[3] = 256;
    for (unsigned mode = 0; mode < 8; mode++) {
        ppc_apply_rounding(mode);
        c.f[2] = bits_f64(1);
        fn_00017000(&c);
        assert(f64_bits(c.f[1]) == (0xfff8000000000000ull | ((mode & 3) == 2)));
        c.f[2] = bits_f64(0x8000000000000001ull);
        fn_00017000(&c);
        assert(f64_bits(c.f[1]) == ((mode & 3) == 3 ? 0xfff80000ffffffffull : 0xfff8000000000000ull));
        c.f[2] = -0.0; c.p1[2] = NAN;
        c.p1[1] = f32_load_(0x7f800001);
        c.f[3] = -0.0; c.p1[3] = 15;
        c.p1[4] = 17;
        c.f[5] = 1; c.p1[5] = 3; c.p1[6] = 0x1p-24;
        c.f[7] = 2; c.p1[7] = 7;
        fn_00010000(&c);
        assert(f64_bits(c.f[1]) == f64_bits(-0.0) && f64_bits(c.p1[1]) == f64_bits(f32_load_(0x7f800001)));
        assert(f64_bits(c.f[4]) == f64_bits(-0.0) && c.p1[4] == 17);
        volatile double halfway = 1 + 0x1p-24;
        assert(c.f[5] == (double)(float)halfway && c.p1[5] == 3);
        assert(c.f[7] == 2 && c.p1[7] == 9);
        c.f[3] = 0x1p-24;
        for (unsigned j = 0; j < sizeof(inputs)/sizeof(*inputs); j++) {
            st32(256, inputs[j]);
            fn_0000B000(&c);
            double raw = f32_load_(inputs[j]);
            assert(ld32(260) == inputs[j] && ld64(272) == f64_bits(raw));
            assert(ld32(264) == f32_store_((double)(float)raw));
            assert(f64_bits(c.p1[1]) == f64_bits(raw));
            fn_0000F000(&c);
            double rounded = (double)(float)(raw + c.f[3]);
            assert(ld32(260) == f32_store_(rounded));
            assert(f64_bits(c.f[1]) == f64_bits(rounded) && f64_bits(c.p1[1]) == f64_bits(rounded));
        }
    }
    ppc_apply_rounding(0);
    c.f[1] = 9; c.p1[1] = 10; c.f[2] = 3; c.f[3] = 4;
    c.cr[0] = 2;
    fn_0000D000(&c);
    assert(c.f[1] == 9 && c.p1[1] == 10);
    c.cr[0] = 0;
    fn_0000D000(&c);
    assert(c.f[1] == 7 && c.p1[1] == 7);
    c.r[4] = 0x11223344; c.r[5] = 0x55667788;
    c.r[1] = 0xfc2a0000;
    expected_pipe = c.r[1];
    fn_0000C000(&c);
    assert(gathers == 5 && ld32(0xfc29fff0) == 0xfc2a0000);
    expected_pipe = 0;
    c.r[1] = 0x3000;
    fn_0000C000(&c);
    assert(ld32(0x3000) == c.r[4] && ld32(0x3004) == c.r[5]);
    c.r[3] = 0xfffffff8;
    fn_0000E000(&c);
    assert(ld32(ppc_ea(&c, 0xfffffff8)) == c.r[4] && ld32(ppc_ea(&c, 0xfffffffc)) == c.r[5]);
    assert(ld32(0) == c.r[4]);
#if defined(__x86_64__)
    extern uint32_t check_preserve_all_ymm(PPCContext *, uint8_t *, const double *, double *, uint32_t);
    _Alignas(32) const double ymm_in[4] = {1.25, 2.5, 3.75, 5.5};
    _Alignas(32) double ymm_out[4] = {0, 0, 0, 0};
    (void)check_preserve_all_ymm(&c, mem, ymm_in, ymm_out, 0x3008);
    assert(ymm_out[0] == 1.25 && ymm_out[1] == 2.5 && ymm_out[2] == 3.75 && ymm_out[3] == 5.5);
    assert(ld32(0x3008) == 0xdeadbeefu);
#endif
}
