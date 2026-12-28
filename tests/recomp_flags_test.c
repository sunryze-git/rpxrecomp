// Floating-point results of the ppc.h helpers and of the arithmetic the translator emits, hashed per
// rounding mode and operation. The generated code flags must match the original libm
// baseline bit for bit.
#include <fenv.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint8_t g_mem[0x1000];
#undef PPC_MEM_BASE
#define PPC_MEM_BASE ((uintptr_t)g_mem)
#define PPC_BUNDLE_STATE 1
#include "ppc.h"
void ppc_unwound(uintptr_t below) { (void)below; }

#define NOINLINE __attribute__((noinline))
static NOINLINE double op_sqrt(double a) { return sqrt(a); }
static NOINLINE double op_rsqrt(double a) { return 1.0 / sqrt(a); }
static NOINLINE double op_nearbyint(double a) { return nearbyint(a); }
static NOINLINE double op_to_float(double a) { return (double)(float)a; }
static NOINLINE double op_fma(double a, double b, double c) { return ppc_fma_(a, b, c); }
static NOINLINE double op_fnmsub(double a, double b, double c) {
#ifdef PPC_ARM64_BASELINE
    // Without -frounding-math, GCC can fold the negation into FMSUB before rounding.
    return -op_fma(a, b, -c);
#else
    return -ppc_fma_(a, b, -c);
#endif
}
static NOINLINE double op_fma_single(double a, double b, double c) { return (double)(float)(ppc_fma_(a, b, c)); }
static NOINLINE double op_mul_add(double a, double b, double c) { return a * b + c; }
static NOINLINE double op_mul_sub(double a, double b, double c) { return a * b - c; }
static NOINLINE double op_add(double a, double b) { return a + b; }
static NOINLINE double op_sub(double a, double b) { return a - b; }
static NOINLINE double op_mul(double a, double b) { return a * b; }
static NOINLINE double op_div(double a, double b) { return a / b; }

static uint64_t hash;
static void mix(uint64_t v) { hash = (hash ^ v) * 0x100000001B3ull; }
static void mixd(double v) { mix(f64_bits(v)); }
static void report(int mode, const char *name) {
    printf("mode %d %-12s %016llx\n", mode, name, (unsigned long long)hash);
    hash = 0xCBF29CE484222325ull;
}

static const uint64_t edges[] = {
    0x0000000000000000, 0x8000000000000000, 0x0000000000000001, 0x8000000000000001, 0x000FFFFFFFFFFFFF,
    0x0010000000000000, 0x3FF0000000000000, 0xBFF0000000000000, 0x3FE0000000000000, 0xBFE0000000000000,
    0x3FF8000000000000, 0xBFF8000000000000, 0x4004000000000000, 0xC004000000000000, 0x4000000000000000,
    0x4008000000000000, 0x3FB999999999999A, 0x3FD5555555555555, 0x3FF0000020000000, 0x3FF0000010000000,
    0x3FF0000010000001, 0x3FEFFFFFF0000000, 0x4170000010000000, 0x47EFFFFFE0000000, 0x47EFFFFFF0000000,
    0x47EFFFFFF0000001, 0x47F0000000000000, 0x3810000000000000, 0x380FFFFFFFFFFFFF, 0x3800000000000000,
    0x37E0000000000000, 0x36A0000000000000, 0x3690000000000000, 0x3690000000000001, 0x7E37E43C8800759C,
    0xFE37E43C8800759C, 0x01A56E1FC2F8F359, 0x41DFFFFFFFC00000, 0x41DFFFFFFFE00000, 0x41E0000000000000,
    0xC1E0000000000000, 0xC1E0000000200000, 0x41F0000000100000, 0x4340000000000000, 0x4340000000000001,
    0x43E0000000000000, 0xC3E0000000000000, 0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000000000,
    0x7FF8DEADBEEF1234, 0xFFF8000000000001, 0x7FF0000000000001, 0x7FF4000000000000, 0xFFF0000000000001,
    0x7FF0000020000000, 0x7FFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF,
};
#define EDGES (sizeof edges / sizeof *edges)
#define RANDOMS 160
#define ALL (EDGES + RANDOMS)
static double values[ALL];

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rng(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static void unary(int mode) {
    for (size_t i = 0; i < ALL; i++) mixd(op_sqrt(values[i]));
    report(mode, "sqrt");
    for (size_t i = 0; i < ALL; i++) mixd(op_rsqrt(values[i]));
    report(mode, "rsqrt");
    for (size_t i = 0; i < ALL; i++) mixd(op_nearbyint(values[i]));
    report(mode, "nearbyint");
    for (size_t i = 0; i < ALL; i++) mixd(op_to_float(values[i]));
    report(mode, "to_float");
    for (size_t i = 0; i < ALL; i++) mixd(fctiw_(values[i]));
    report(mode, "fctiw");
    for (size_t i = 0; i < ALL; i++) mixd(fctiwz_(values[i]));
    report(mode, "fctiwz");
    for (size_t i = 0; i < ALL; i++) mix(f32_store_(values[i]));
    report(mode, "f32_store");
    for (size_t i = 0; i < ALL; i++) mixd(f32_load_((uint32_t)(f64_bits(values[i]) >> 17)));
    report(mode, "f32_load");
}

static void binary(int mode) {
    for (size_t i = 0; i < ALL; i++)
        for (size_t j = 0; j < ALL; j++) {
            double a = values[i], b = values[j];
            mixd(op_add(a, b));
            mixd(op_sub(a, b));
            mixd(op_mul(a, b));
            mixd(op_div(a, b));
        }
    report(mode, "add_sub_mul_div");
}

static void ternary(int mode) {
    size_t n = 48;
    for (size_t i = 0; i < n; i++)
        for (size_t j = 0; j < n; j++)
            for (size_t k = 0; k < n; k++) {
                double a = values[i], b = values[j], c = values[k];
                mixd(op_fma(a, b, c));
                mixd(op_fnmsub(a, b, c));
                mixd(op_fma_single(a, b, c));
                mixd(op_mul_add(a, b, c));
                mixd(op_mul_sub(a, b, c));
            }
    report(mode, "fma_edges");
    // c is the rounded product, so only the rounding error of a * b is left: fused and split differ.
    uint64_t saved = rng_state;
    for (int i = 0; i < 20000; i++) {
        uint64_t x = rng(), y = rng();
        double a = bits_f64(0x3FF0000000000000ull | (x & 0xFFFFFFFFFFFFFull));
        double b = bits_f64(0x3FF0000000000000ull | (y & 0xFFFFFFFFFFFFFull));
        double c = -op_mul(a, b);
        mixd(op_fma(a, b, c));
        mixd(op_fma_single(a, b, c));
        mixd(op_mul_add(a, b, c));
        mixd(op_mul_sub(a, b, -c));
    }
    rng_state = saved;
    report(mode, "fma_residual");
}

static void quantized(int mode) {
    static const uint32_t scales[] = {0, 5, 31, 33, 63};
    for (uint32_t type = 0; type < 8; type++)
        for (size_t s = 0; s < sizeof scales / sizeof *scales; s++)
            for (uint32_t one = 0; one < 2; one++)
                for (size_t i = 0; i + 1 < ALL; i += 1) {
                    uint32_t st = type | scales[s] << 8, ld = type << 16 | scales[s] << 24;
                    double r0, r1;
                    memset(g_mem + 0x100, 0xA5, 16);
                    psq_st_(values[i], values[i + 1], 0x100, one, st);
                    for (int k = 0; k < 16; k++) mix(g_mem[0x100 + k]);
                    psq_l_(&r0, &r1, 0x100, one, ld);
                    mixd(r0);
                    mixd(r1);
                }
    report(mode, "psq");
}

int main(void) {
    static const int modes[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
    for (size_t i = 0; i < EDGES; i++) values[i] = bits_f64(edges[i]);
    for (size_t i = 0; i < RANDOMS; i++) values[EDGES + i] = bits_f64(rng());
    hash = 0xCBF29CE484222325ull;
    for (int mode = 0; mode < 4; mode++) {
        fesetround(modes[mode]);
        ppc_barrier();
        unary(mode);
        binary(mode);
        ternary(mode);
        quantized(mode);
    }
    return 0;
}
