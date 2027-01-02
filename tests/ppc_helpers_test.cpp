// Equivalence test of the load and store helpers in ppc.h, and of the generated code's quantized ones, against
// a frozen copy of the helpers as they were before they were made branch-light and force-inlined (the ref_
// functions), and tests of the guest jumps in ppc_support.cpp. Built with the flags that host.mk gives that
// file. Run: make -C tests check-ppc-helpers
#include "ir_host.h"
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>

// ppc_gather_store records its calls, so the sequence of gathered writes can be compared.
struct GatherCall {
    uint32_t ea;
    uint64_t value;
    unsigned size;
};
static GatherCall gather_log[16];
static unsigned gather_count;
extern "C" void ppc_gather_store(uint32_t ea, uint64_t value, unsigned size) {
    if (gather_count < 16) gather_log[gather_count] = {ea, value, size};
    gather_count++;
}

// ---- Frozen copy of the helpers as of 619aa93 ----
static inline uint8_t ref_ld8(uint32_t ea) { return *MEM(ea); }
static inline uint16_t ref_ld16(uint32_t ea) {
    uint16_t v;
    memcpy(&v, MEM(ea), 2);
    return __builtin_bswap16(v);
}
static inline uint32_t ref_ld32(uint32_t ea) {
    uint32_t v;
    memcpy(&v, MEM(ea), 4);
    return __builtin_bswap32(v);
}
static inline uint64_t ref_ld64(uint32_t ea) {
    uint64_t v;
    memcpy(&v, MEM(ea), 8);
    return __builtin_bswap64(v);
}
#define REF_GATHER(ea, value, size)                               \
    do {                                                          \
        if (__builtin_expect((ea) - 0xFC2A0000u < 0x60000u, 0)) { \
            ppc_gather_store((ea), (value), (size));              \
            return;                                               \
        }                                                         \
    } while (0)
static inline void ref_st8(uint32_t ea, uint32_t v) {
    REF_GATHER(ea, v, 1);
    *MEM(ea) = (uint8_t)v;
}
static inline void ref_st16(uint32_t ea, uint32_t v) {
    REF_GATHER(ea, v, 2);
    uint16_t x = __builtin_bswap16((uint16_t)v);
    memcpy(MEM(ea), &x, 2);
}
static inline void ref_st32(uint32_t ea, uint32_t v) {
    REF_GATHER(ea, v, 4);
    v = __builtin_bswap32(v);
    memcpy(MEM(ea), &v, 4);
}
static inline void ref_st64(uint32_t ea, uint64_t v) {
    REF_GATHER(ea, v, 8);
    v = __builtin_bswap64(v);
    memcpy(MEM(ea), &v, 8);
}

static inline __attribute__((noinline, cold)) double ref_f32_load_nan_(uint32_t b) {
    return bits_f64((uint64_t)(b & 0x80000000u) << 32 | 0x7FF0000000000000ull | (uint64_t)(b & 0x7FFFFFu) << 29);
}
static inline double ref_f32_load_(uint32_t b) {
    float f;
    memcpy(&f, &b, 4);
    double v = f;
    return __builtin_expect(v != v, 0) ? ref_f32_load_nan_(b) : v;
}
static inline __attribute__((noinline, cold)) uint32_t ref_f32_store_cut_(double v) {
    uint64_t x = f64_bits(v);
    uint32_t exp = (uint32_t)(x >> 52) & 0x7FF, sign = (uint32_t)(x >> 32) & 0x80000000u;
    if (exp > 896) return ((uint32_t)(x >> 32) & 0xC0000000u) | ((uint32_t)(x >> 29) & 0x3FFFFFFFu);
    if (exp == 0) return sign;
    uint32_t shift = 926 - exp;
    return sign | (shift < 64 ? (uint32_t)(((x & 0xFFFFFFFFFFFFFull) | 1ull << 52) >> shift) : 0);
}
static inline uint32_t ref_f32_store_(double v) {
    float f = (float)v;
    if (__builtin_expect((double)f != v, 0)) return ref_f32_store_cut_(v);
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}
static inline double ref_ldf32(uint32_t ea) { return ref_f32_load_(ref_ld32(ea)); }
static inline double ref_ldf64(uint32_t ea) { return bits_f64(ref_ld64(ea)); }
static inline void ref_stf32(uint32_t ea, double v) { ref_st32(ea, ref_f32_store_(v)); }
static inline void ref_stf64(uint32_t ea, double v) { ref_st64(ea, f64_bits(v)); }

static inline double ref_psq_scale_(uint32_t scale) { return ldexp(1.0, -((int32_t)(scale << 26) >> 26)); }
static inline double ref_psq_read_(uint32_t *ea, uint32_t type, uint32_t scale) {
    double v;
    switch (type) {
    case 4:
        v = ref_ld8(*ea);
        *ea += 1;
        break;
    case 5:
        v = ref_ld16(*ea);
        *ea += 2;
        break;
    case 6:
        v = (int8_t)ref_ld8(*ea);
        *ea += 1;
        break;
    case 7:
        v = (int16_t)ref_ld16(*ea);
        *ea += 2;
        break;
    default:
        v = ref_ldf32(*ea);
        *ea += 4;
        return v;
    }
    return v * ref_psq_scale_(scale);
}
static inline void ref_psq_write_(uint32_t *ea, uint32_t type, uint32_t scale, double v) {
    if (type < 4) {
        uint32_t exp = (uint32_t)(f64_bits(v) >> 52) & 0x7FF;
        ref_st32(*ea, exp - 1 < 896 ? 0 : ref_f32_store_(v));
        *ea += 4;
        return;
    }
    v /= ref_psq_scale_(scale);
    double low = type == 4 || type == 5 ? 0 : type == 6 ? -128 : -32768;
    double high = type == 4 ? 255 : type == 5 ? 65535 : type == 6 ? 127 : 32767;
    int32_t q = (int32_t)(v != v ? 0 : v < low ? low : v > high ? high : v);
    if (type == 4 || type == 6) {
        ref_st8(*ea, (uint32_t)q);
        *ea += 1;
    } else {
        ref_st16(*ea, (uint32_t)q);
        *ea += 2;
    }
}
static inline void ref_psq_l_(double *ps0, double *ps1, uint32_t ea, uint32_t one, uint32_t gqr) {
    uint32_t type = (gqr >> 16) & 7, scale = (gqr >> 24) & 63;
    *ps0 = ref_psq_read_(&ea, type, scale);
    *ps1 = one ? 1.0 : ref_psq_read_(&ea, type, scale);
}
static inline void ref_psq_st_(double ps0, double ps1, uint32_t ea, uint32_t one, uint32_t gqr) {
    uint32_t type = gqr & 7, scale = (gqr >> 8) & 63;
    ref_psq_write_(&ea, type, scale, ps0);
    if (!one) ref_psq_write_(&ea, type, scale, ps1);
}
// ---- End of the frozen copy ----

static const int rounding_modes[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
static const char *const rounding_names[4] = {"nearest", "zero", "up", "down"};
static unsigned long failures;
#define FAIL(...)                         \
    do {                                  \
        if (failures++ < 20) {            \
            fprintf(stderr, __VA_ARGS__); \
            fputc('\n', stderr);          \
        }                                 \
    } while (0)

static uint64_t rng_state = 0x9E3779B97F4A7C15ull;
static uint64_t rng(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}
// Keeps the compiler from folding an edge value through the rounding mode.
static inline uint64_t opaque(uint64_t x) {
    __asm__ volatile("" : "+r"(x));
    return x;
}

static const uint64_t edge_bits[] = {
    0x0000000000000000ull,
    0x8000000000000000ull, // +-0
    0x0000000000000001ull,
    0x8000000000000001ull, // +-min double denormal
    0x3810000000000000ull,
    0xB810000000000000ull, // +-2^-126
    0x3800000000000000ull,
    0xB800000000000000ull, // +-2^-127
    0x36A0000000000000ull,
    0xB6A0000000000000ull, // +-2^-149
    0x3690000000000000ull,
    0xB690000000000000ull, // +-2^-150
    0x47EFFFFFE0000000ull,
    0xC7EFFFFFE0000000ull, // +-FLT_MAX
    0x47EFFFFFE0000001ull,
    0xC7EFFFFFE0000001ull, // FLT_MAX + 1 ulp
    0x47F0000000000000ull,
    0x7E37E43C8800759Cull, // 2^128, 1e300
    0x7FF0000000000000ull,
    0xFFF0000000000000ull, // +-Inf
    0x7FF8000000000001ull,
    0x7FF0000000000001ull, // qNaN, sNaN with payload 1
    0x7FF8000000000000ull | 0x7FFFFull,
    0x7FF0000000000000ull | 0x7FFFFull,
    0x7FFFFFFFFFFFFFFFull,
    0x7FF7FFFFFFFFFFFFull, // all payload bits, top mantissa bit clear
    0xFFF8000000000001ull,
    0xFFF0000000000001ull,
    0x380FFFFFFFFFFFFFull,
    0x3810000000000001ull, // either side of 2^-126
    0x3800000000000001ull,
    0x37FFFFFFFFFFFFFFull,
};
#define EDGE_COUNT (sizeof edge_bits / sizeof *edge_bits)

static void check_f32_store(double v, int mode) {
    uint32_t want = ref_f32_store_(v), got = f32_store_(v);
    if (want != got)
        FAIL("f32_store_(%016llx) in %s: ref %08x, got %08x", (unsigned long long)f64_bits(v), rounding_names[mode],
             want, got);
}

static void test_f32_store(void) {
    for (int mode = 0; mode < 4; mode++) {
        fesetround(rounding_modes[mode]);
        for (size_t i = 0; i < EDGE_COUNT; i++) check_f32_store(bits_f64(opaque(edge_bits[i])), mode);
        // Every 7th single pattern, widened as lfs does (every 1009th in the modes that do not round
        // a value a single holds exactly, where the random doubles below cover the rounding).
        for (uint64_t b = 0; b < 0x100000000ull; b += mode ? 1009 : 7)
            check_f32_store(ref_f32_load_((uint32_t)opaque(b)), mode);
        // Every double exponent with random mantissas, both signs.
        for (uint32_t exp = 0; exp < 2048; exp++)
            for (int n = 0; n < 4096; n++) {
                uint64_t bits = (uint64_t)exp << 52 | (rng() & 0xFFFFFFFFFFFFFull);
                check_f32_store(bits_f64(opaque(bits)), mode);
                check_f32_store(bits_f64(opaque(bits | 1ull << 63)), mode);
            }
        // Doubles that are one ulp of a single above or below a single, where the conversion is not exact.
        for (int n = 0; n < 1 << 16; n++) {
            uint64_t bits = f64_bits(ref_f32_load_((uint32_t)rng())) + (rng() & 0x3FFFFFFFull) - 0x1FFFFFFFull;
            check_f32_store(bits_f64(opaque(bits)), mode);
        }
    }
    fesetround(FE_TONEAREST);
}

static void test_f32_load(void) {
    for (uint64_t b = 0; b < 0x100000000ull; b++) {
        uint64_t want = f64_bits(ref_f32_load_((uint32_t)opaque(b))), got = f64_bits(f32_load_((uint32_t)b));
        if (want != got)
            FAIL("f32_load_(%08x): ref %016llx, got %016llx", (uint32_t)b, (unsigned long long)want,
                 (unsigned long long)got);
    }
}

static GatherCall last_gather(void) { return gather_log[0]; }

// Plain loads and stores, and the gather pipe calls.
static void test_memory_helpers(void) {
    for (int n = 0; n < 1 << 16; n++) {
        uint32_t ea = (uint32_t)rng() & 0x0FFFFFF8u;
        uint64_t v = rng();
        ref_st64(ea, v);
        if (ld64(ea) != v || ld32(ea) != (uint32_t)(v >> 32) || ld16(ea) != (uint16_t)(v >> 48) ||
            ld8(ea) != (uint8_t)(v >> 56))
            FAIL("ld at %08x after ref_st64 of %016llx", ea, (unsigned long long)v);
        st32(ea, (uint32_t)v);
        if (ref_ld32(ea) != (uint32_t)v) FAIL("st32 at %08x of %08x", ea, (uint32_t)v);
        st16(ea + 4, (uint32_t)v);
        if (ref_ld16(ea + 4) != (uint16_t)v) FAIL("st16 at %08x", ea + 4);
        st8(ea + 6, (uint32_t)v);
        if (ref_ld8(ea + 6) != (uint8_t)v) FAIL("st8 at %08x", ea + 6);
        stf64(ea, bits_f64(v));
        if (f64_bits(ref_ldf64(ea)) != v || f64_bits(ldf64(ea)) != v)
            FAIL("stf64 at %08x of %016llx", ea, (unsigned long long)v);
        stf32(ea, bits_f64(v));
        if (ref_ld32(ea) != ref_f32_store_(bits_f64(v))) FAIL("stf32 at %08x of %016llx", ea, (unsigned long long)v);
        if (f64_bits(ldf32(ea)) != f64_bits(ref_ldf32(ea))) FAIL("ldf32 at %08x", ea);
    }
    // A store into the gather pipe range calls ppc_gather_store and writes nothing.
    static const uint32_t gather_eas[] = {0xFC2A0000u, 0xFC2C0000u, 0xFC2FFFFFu};
    for (size_t i = 0; i < 3; i++) {
        uint32_t ea = gather_eas[i];
        uint64_t v = rng();
        gather_count = 0;
        ref_stf32(ea, bits_f64(v));
        GatherCall want = last_gather();
        unsigned want_count = gather_count;
        gather_count = 0;
        stf32(ea, bits_f64(v));
        GatherCall got = last_gather();
        if (want_count != 1 || gather_count != 1 || want.ea != got.ea || want.value != got.value ||
            want.size != got.size)
            FAIL("stf32 into the gather pipe at %08x: ref %u calls (%llx, %u), got %u calls (%llx, %u)", ea, want_count,
                 (unsigned long long)want.value, want.size, gather_count, (unsigned long long)got.value, got.size);
        gather_count = 0;
        st64(ea, v);
        if (gather_count != 1 || last_gather().size != 8) FAIL("st64 into the gather pipe at %08x", ea);
    }
}

// gqr with the same type and scale for loads and stores, and the unused bits random.
static uint32_t make_gqr(uint32_t type, uint32_t scale) {
    return scale << 24 | type << 16 | scale << 8 | type | ((uint32_t)rng() & 0xC0F8C0F8u);
}

static void put_be(uint32_t ea, uint64_t value, int bytes) {
    for (int i = 0; i < bytes; i++) *MEM(ea + i) = (uint8_t)(value >> (8 * (bytes - 1 - i)));
}

// The quantized loads and stores of generated code (psq_ir.ll).
extern "C" {
void generated_psq_load(PPCContext *c, uint8_t *mem, uint32_t ea, uint32_t word, uint32_t *singles);
void generated_psq_store(PPCContext *c, uint32_t ea, double ps0, double ps1, uint32_t word);
}
// Puts the half of `gqr` that `half` names in one of the eight registers, with the rest of them random, and
// returns an instruction word that names it and W.
static uint32_t psq_word(PPCContext *c, uint32_t one, uint32_t gqr, uint32_t half) {
    uint32_t n = (uint32_t)rng() & 7;
    for (uint32_t i = 0; i < 8; i++) c->gqr[i] = (uint32_t)rng();
    c->gqr[n] = (gqr & half) | ((uint32_t)rng() & ~half);
    return one << 15 | n << 12;
}
static void psq_st(double ps0, double ps1, uint32_t ea, uint32_t one, uint32_t gqr) {
    PPCContext c = {};
    uint32_t word = psq_word(&c, one, gqr, 0x0000FFFFu);
    generated_psq_store(&c, ea, ps0, ps1, word);
}

// A float type passes its bits on. An integer type gives the single of the reference's value.
static void check_psq_l(uint32_t ea, uint32_t one, uint32_t gqr, int mode) {
    PPCContext c = {};
    uint32_t got[2], word = psq_word(&c, one, gqr, 0xFFFF0000u), want[2];
    if ((gqr >> 16 & 7) < 4) {
        want[0] = ref_ld32(ea);
        want[1] = one ? 0 : ref_ld32(ea + 4);
    } else {
        double a0, a1;
        ref_psq_l_(&a0, &a1, ea, one, gqr);
        float singles[2] = {(float)a0, (float)a1};
        memcpy(want, singles, sizeof want);
    }
    generated_psq_load(&c, MEM(0), ea, word, got);
    if (got[0] != want[0] || (!one && got[1] != want[1]))
        FAIL("psq_l gqr %08x one %u at %08x, FPSCR %d: ref %08x %08x, got %08x %08x", gqr, one, ea, mode, want[0],
             want[1], got[0], got[1]);
}

static void test_psq_load(void) {
    const uint32_t ea = 0x30000000u;
    static const uint32_t float_words[] = {0,           0x80000000u, 0x00000001u, 0x007FFFFFu, 0x00800000u,
                                           0x7F7FFFFFu, 0x7F800000u, 0xFF800000u, 0x7F800001u, 0x7FC00000u,
                                           0xFFFFFFFFu, 0x3F800000u, 0xBF800000u};
    for (int mode = 0; mode < 8; mode++) {
        ppc_apply_rounding(mode);
        for (uint32_t type = 0; type < 8; type++)
            for (uint32_t scale = 0; scale < 64; scale++) {
                uint32_t gqr = make_gqr(type, scale);
                for (uint32_t one = 0; one < 2; one++) {
                    if (type >= 4) {
                        int bytes = type == 4 || type == 6 ? 1 : 2;
                        for (uint32_t v = 0; v < 1u << (8 * bytes); v++) {
                            put_be(ea, v, bytes);
                            put_be(ea + bytes, rng(), bytes);
                            check_psq_l(ea, one, gqr, mode);
                        }
                    } else {
                        for (size_t i = 0; i < 13; i++)
                            for (size_t j = 0; j < 13; j++) {
                                put_be(ea, float_words[i], 4);
                                put_be(ea + 4, float_words[j], 4);
                                check_psq_l(ea, one, gqr, mode);
                            }
                        for (int n = 0; n < 4096; n++) {
                            put_be(ea, rng(), 8);
                            check_psq_l(ea, one, gqr, mode);
                        }
                    }
                }
            }
    }
    // The second element's address wraps.
    for (uint32_t type = 4; type < 8; type++) {
        put_be(0xFFFFFFFEu, rng(), 2);
        put_be(0, rng(), 2);
        check_psq_l(type & 1 ? 0xFFFFFFFEu : 0xFFFFFFFFu, 0, make_gqr(type, 0), 0);
    }
    // With W set, nothing past the first element is read.
    const uint32_t hole = 0x33000000u;
    if (mprotect(MEM(hole), 0x10000, PROT_NONE)) FAIL("mprotect");
    for (uint32_t type = 0; type < 8; type++)
        check_psq_l(hole - (type < 4 ? 4 : type & 1 ? 2 : 1), 1, make_gqr(type, 0), 0);
    ppc_apply_rounding(0);
}

static void check_psq_st(double ps0, double ps1, uint32_t one, uint32_t gqr, int mode) {
    const uint32_t ref_ea = 0x31000010u, new_ea = 0x32000010u;
    memset(MEM(ref_ea - 8), 0xA5, 24);
    memset(MEM(new_ea - 8), 0xA5, 24);
    ref_psq_st_(ps0, ps1, ref_ea, one, gqr);
    psq_st(ps0, ps1, new_ea, one, gqr);
    if (memcmp(MEM(ref_ea - 8), MEM(new_ea - 8), 24))
        FAIL("psq_st gqr %08x one %u, FPSCR %d, of %016llx %016llx: ref %016llx, got %016llx", gqr, one, mode,
             (unsigned long long)f64_bits(ps0), (unsigned long long)f64_bits(ps1), (unsigned long long)ld64(ref_ea),
             (unsigned long long)ld64(new_ea));
}

static double random_store_value(uint32_t gqr) {
    switch (rng() & 3) {
    case 0: return bits_f64(rng());
    case 1: return bits_f64((rng() & 0x800FFFFFFFFFFFFFull) | (uint64_t)(900 + rng() % 250) << 52);
    case 2: { // a quantized integer or half step, scaled so that it lands on a clamp boundary
        double steps[] = {0, 0.5, 127.5, 128, 255.5, 256, 65535.5, 65536, -128.5, -32768.5, -32769};
        double q = steps[rng() % 11] + (double)(int)(rng() % 5) - 2;
        return q * ref_psq_scale_(gqr >> 8 & 63);
    }
    default: return ref_f32_load_((uint32_t)rng()) * (rng() & 1 ? 1.0 : 1.0000000001);
    }
}

static void test_psq_store(void) {
    // Edge values, and the integer boundaries at each scale with a neighbour on both sides.
    static const double boundaries[] = {0.5,  127.5,  128,      255.5,  256,  65535.5, 65536,
                                        -0.5, -128.5, -32768.5, -32769, 0.25, 1,       -1};
    double values[EDGE_COUNT + 64 * 14 * 3];
    size_t count = 0;
    for (size_t i = 0; i < EDGE_COUNT; i++) values[count++] = bits_f64(edge_bits[i]);
    for (uint32_t scale = 0; scale < 64; scale++)
        for (size_t i = 0; i < 14; i++) {
            double v = boundaries[i] * ref_psq_scale_(scale);
            values[count++] = v;
            values[count++] = nextafter(v, 1e300);
            values[count++] = nextafter(v, -1e300);
        }
    for (int mode = 0; mode < 8; mode++) {
        ppc_apply_rounding(mode);
        for (uint32_t type = 0; type < 8; type++)
            for (uint32_t scale = 0; scale < 64; scale++) {
                uint32_t gqr = make_gqr(type, scale);
                for (size_t i = 0; i < count; i++) {
                    double ps1 = values[(i * 7 + 3) % count];
                    check_psq_st(values[i], ps1, 0, gqr, mode);
                    check_psq_st(values[i], ps1, 1, gqr, mode);
                }
            }
        // The same quantized types over random doubles, with random scales and ones.
        for (int n = 0; n < 1 << 20; n++) {
            uint32_t gqr = make_gqr(n & 7, (uint32_t)rng() & 63);
            check_psq_st(random_store_value(gqr), random_store_value(gqr), rng() & 1, gqr, mode);
        }
    }
    ppc_apply_rounding(0);
}

// A store into the gather pipe, or across its start, makes the same ppc_gather_store calls: one per
// element, at the element size.
static void test_psq_gather(void) {
    static const uint32_t gqrs[] = {0, 0x00040004u, 0x00050005u, 0x00060006u, 0x00070007u, 0x04070407u};
    static const uint32_t eas[] = {0xFC2C0000u, 0xFC29FFFCu, 0xFC29FFFFu, 0xFC29FFFEu, 0xFC2FFFFCu, 0xFC2FFFFFu};
    for (size_t g = 0; g < 6; g++)
        for (size_t e = 0; e < 6; e++)
            for (uint32_t one = 0; one < 2; one++) {
                double ps0 = 1.5 + (double)e, ps1 = -2.25 - (double)g;
                gather_count = 0;
                ref_psq_st_(ps0, ps1, eas[e], one, gqrs[g]);
                GatherCall want[16];
                memcpy(want, gather_log, sizeof want);
                unsigned want_count = gather_count;
                gather_count = 0;
                psq_st(ps0, ps1, eas[e], one, gqrs[g]);
                if (want_count != gather_count || memcmp(want, gather_log, want_count * sizeof *want))
                    FAIL("psq_st gqr %08x one %u at %08x: ref %u gather calls, got %u", gqrs[g], one, eas[e],
                         want_count, gather_count);
            }
    // Both elements of a store at the start of the pipe are gathered, at the element size.
    static const unsigned sizes[8] = {4, 4, 4, 4, 1, 2, 1, 2};
    for (uint32_t type = 0; type < 8; type++) {
        gather_count = 0;
        psq_st(1.0, 2.0, 0xFC2C0000u, 0, type | type << 8);
        if (gather_count != 2 || gather_log[0].size != sizes[type] || gather_log[1].size != sizes[type] ||
            gather_log[1].ea != 0xFC2C0000u + sizes[type])
            FAIL("psq_st type %u in the gather pipe: %u calls, sizes %u %u", type, gather_count, gather_log[0].size,
                 gather_log[1].size);
    }
}

// The squared cross product of nearly parallel camera vectors can be a subnormal single.
static void check_underflow(uint32_t fpscr) {
    volatile double x = 0x1p-65;
    double result = (float)(-x * x);
    double expected = (fpscr & FPSCR_NI) ? -0.0 : -0x1p-130;
    if (f64_bits(result) != f64_bits(expected)) FAIL("FPSCR %x: tiny product %a, expected %a", fpscr, result, expected);
}

static void check_f32_load_mode(uint32_t fpscr) {
    static const struct {
        uint32_t single;
        uint64_t wide;
    } cases[] = {
        {0x00000000u, 0x0000000000000000ull}, {0x00000001u, 0x36A0000000000000ull},
        {0x007FFFFFu, 0x380FFFFFC0000000ull}, {0x00800000u, 0x3810000000000000ull},
        {0x7F800000u, 0x7FF0000000000000ull}, {0x7F800001u, 0x7FF0000020000000ull},
        {0x7FC00001u, 0x7FF8000020000000ull},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
        for (uint32_t sign = 0; sign < 2; sign++) {
            uint32_t b = cases[i].single | (sign << 31);
            uint64_t want = cases[i].wide | ((uint64_t)sign << 63);
            uint64_t got = f64_bits(f32_load_((uint32_t)opaque(b)));
            if (got != want)
                FAIL("FPSCR %x: f32_load_(%08x) got %016llx, expected %016llx", fpscr, b, (unsigned long long)got,
                     (unsigned long long)want);
        }
}

static void test_rounding(void) {
#if defined(__aarch64__)
    // A host thread can enter guest code with default-NaN mode enabled.
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    __asm__ volatile("msr fpcr, %0" : : "r"(fpcr | (1ull << 25) | 3ull) : "memory");
#endif
    ppc_apply_rounding(0);
    volatile double nan = bits_f64(0xFFF8000000001234ull);
    if (f64_bits(nan + 1.0) != 0xFFF8000000001234ull) FAIL("guest arithmetic lost a NaN payload");
    volatile double tiny = bits_f64(1);
    if (tiny * 0x1p1023 != 0x1p-51) FAIL("guest arithmetic flushed a denormal input with NI clear");
    if (f64_bits(fctiw_(nan)) != 0xFFF8000080000000ull || f64_bits(fctiwz_(INFINITY)) != 0xFFF800007FFFFFFFull ||
        f64_bits(fctiw_(-INFINITY)) != 0xFFF8000080000000ull)
        FAIL("fctiw saturation");

    for (uint32_t from = 0; from < 8; from++)
        for (uint32_t to = 0; to < 8; to++) {
            uint32_t upper = (uint32_t)rng() & ~7u;
            ppc_apply_rounding(from | upper);
            if (fegetround() != rounding_modes[from & 3]) FAIL("FPSCR %u left mode %x", from, fegetround());
            check_underflow(from);
            PPCContext c = {};
            c.fpscr = from;
            mtfpscr_(&c, to | (upper & 0x000FFFF8u));
            if (fegetround() != rounding_modes[to & 3] || (c.fpscr & 7) != to)
                FAIL("mtfpscr_ from %u to %u left mode %x, fpscr %08x", from, to, fegetround(), c.fpscr);
            check_underflow(to);
            check_f32_load_mode(to);
            volatile double one = 1.0, half_ulp = 0x1p-53;
            double negated = -ppc_fma_(one, one, half_ulp);
            if (negated != ((to & 3) == 2 ? -0x1.0000000000001p0 : -1.0))
                FAIL("FPSCR %u: negated fused result %a", to, negated);
            if ((uint32_t)f64_bits(fctiw_(tiny)) != ((to & 3) == 2) ||
                (uint32_t)f64_bits(fctiw_(-tiny)) != ((to & 3) == 3 ? UINT32_MAX : 0))
                FAIL("FPSCR %u: fctiw flushed a denormal before rounding", to);
        }
    ppc_apply_rounding(0);
}

static void nested_invoke(PPCContext *c) {
    if (c->r[1] > 0) {
        c->r[1] -= 16;
        if (ppc_guest_invoke(c, nested_invoke, 0x1000)) ++failures;
        return;
    }
    c->r[1] = 0x1000;
    c->lr = 0x2000;
    ppc_guest_longjmp(c);
}

static void test_nested_invoke(void) {
    PPCContext ctx = {};
    ctx.r[1] = 0x1000;
    if (!ppc_guest_invoke(&ctx, nested_invoke, 0x2000)) ++failures;
    if (live_guest_jumps()) ++failures;
}

// Functions shaped as src/emit_llvm/calls.rs writes them around guest setjmp calls.
struct JumpScope {
    PPCContext *c;
    void *frame;
    ~JumpScope() { ppc_scope_end(c, frame); }
};
#define JUMP_SCOPE(c) \
    JumpScope scope { c, __builtin_frame_address(0) }
#define GUEST_SETJMP(c, point, sp, link)                                                    \
    do {                                                                                    \
        (c)->r[1] = (sp);                                                                   \
        (c)->lr = (link);                                                                   \
        if (!ppc_setjmp(c, point)) ppc_guest_setjmp(c, &point, __builtin_frame_address(0)); \
    } while (0)

static __attribute__((noinline)) void deep_longjmp(PPCContext *c, uint32_t sp, uint32_t link, int depth) {
    volatile int frame = depth;
    if (frame) deep_longjmp(c, sp, link, frame - 1);
    c->r[1] = sp;
    c->lr = link;
    ppc_guest_longjmp(c);
    ++failures;
}

static __attribute__((noinline)) void setjmp_and_return(PPCContext *c) {
    JUMP_SCOPE(c);
    jmp_buf point;
    GUEST_SETJMP(c, point, 0x700, 0x30);
    if (live_guest_jumps() != 2) ++failures;
}

static __attribute__((noinline)) void inner_setjmp(PPCContext *c) {
    JUMP_SCOPE(c);
    jmp_buf point;
    volatile int landed = 0;
    GUEST_SETJMP(c, point, 0x800, 0x20);
    if (live_guest_jumps() != 2) ++failures;
    landed = landed + 1;
    if (landed < 4) deep_longjmp(c, 0x800, 0x20, 4);
    deep_longjmp(c, 0x900, 0x10, 4);
}

static __attribute__((noinline)) void outer_setjmp(PPCContext *c) {
    JUMP_SCOPE(c);
    jmp_buf point;
    volatile int round = 0, landed = 0;
    while (round < 100) {
        GUEST_SETJMP(c, point, 0x900, 0x10);
        if (live_guest_jumps() != 1) ++failures;
        round = round + 1;
    }
    landed = landed + 1;
    if (landed == 1) {
        setjmp_and_return(c);
        if (live_guest_jumps() != 1) ++failures;
        inner_setjmp(c);
    }
    if (landed != 2) ++failures;
}

static __attribute__((noinline)) void recursive_setjmp(PPCContext *c, int depth) {
    JUMP_SCOPE(c);
    jmp_buf point;
    volatile int landed = 0;
    GUEST_SETJMP(c, point, 0x1000u - depth, 0x40);
    if (live_guest_jumps() != (size_t)depth + 1) ++failures;
    if (depth < PPC_INLINE_JUMPS + 4) recursive_setjmp(c, depth + 1);
    if (depth == 2 && !landed) landed = 1, deep_longjmp(c, 0x1000u - depth, 0x40, 2);
}

static void test_guest_setjmp_scopes(void) {
    PPCContext ctx = {};
    outer_setjmp(&ctx);
    if (live_guest_jumps()) ++failures;
    recursive_setjmp(&ctx, 0);
    if (live_guest_jumps()) ++failures;
}

static void test_reservations(void) {
    PPCContext ctx = {};
    const uint32_t ea = 0x200;
    uint64_t *slot = reserve_slot_(ea);
    *slot = PPC_RESERVE_CLAIM; // Another core has claimed the granule but has yet to store.
    lwarx_(&ctx, ea);
    if (stwcx_(&ctx, ea, 5) || *slot != PPC_RESERVE_CLAIM) ++failures;
    *slot = PPC_RESERVE_WRITER; // Another core is storing, and may have changed the word already.
    lwarx_(&ctx, ea);
    if (stwcx_(&ctx, ea, 5) || *slot != PPC_RESERVE_WRITER) ++failures;
    *slot = PPC_RESERVE_STORED;
    lwarx_(&ctx, ea);
    st32(ea, 7);
    if (stwcx_(&ctx, ea, 6) || *slot != PPC_RESERVE_STORED) ++failures;
    if (lwarx_(&ctx, ea) != 7 || !stwcx_(&ctx, ea, 8) || ld32(ea) != 8) ++failures;
}

int main() {
    map_guest_memory();
    test_reservations();
    test_nested_invoke();
    test_guest_setjmp_scopes();
    test_memory_helpers();
    test_f32_store();
    test_f32_load();
    test_psq_load();
    test_psq_store();
    test_psq_gather();
    test_rounding();
    if (failures) {
        fprintf(stderr, "ppc_helpers_test: %lu failures\n", failures);
        return 1;
    }
    puts("ppc_helpers_test: ok");
    return 0;
}
