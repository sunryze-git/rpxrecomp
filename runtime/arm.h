// IOSU's ARM CPU state and the helpers that recompiled IOSU code is written in (rpxrecomp iosu).
#pragma once
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// A return leaves its target in r[15], and a call whose return address differs returns as well, so
// a Thumb `bl` used as a long branch, whose target returns for the caller, unwinds correctly.
typedef struct ARMContext {
    uint32_t r[16];
    uint32_t n, z, c, v, q;
    // The kernel stand-in's thread that runs on this context.
    void *thread;
} ARMContext;

typedef void arm_func_t(ARMContext *c);

// IOSU's one address space, which the generated code has as a constant.
#define IOS_MEM_BASE 0x800000000ull
#define IMEM(addr) ((uint8_t *)(IOS_MEM_BASE + (uint32_t)(addr)))

static inline uint32_t ild8(uint32_t a) { return *IMEM(a); }
static inline uint32_t ild16(uint32_t a) { uint16_t v; memcpy(&v, IMEM(a), 2); return __builtin_bswap16(v); }
static inline uint32_t ild32(uint32_t a) { uint32_t v; memcpy(&v, IMEM(a), 4); return __builtin_bswap32(v); }
static inline void ist8(uint32_t a, uint32_t v) { *IMEM(a) = (uint8_t)v; }
static inline void ist16(uint32_t a, uint32_t v) { uint16_t x = __builtin_bswap16((uint16_t)v); memcpy(IMEM(a), &x, 2); }
static inline void ist32(uint32_t a, uint32_t v) { v = __builtin_bswap32(v); memcpy(IMEM(a), &v, 4); }

static inline void arm_nz(ARMContext *c, uint32_t r) { c->n = r >> 31; c->z = r == 0; }
// a + b + carry with all four flags; subtraction is a + ~b + 1.
static inline uint32_t arm_add(ARMContext *c, uint32_t a, uint32_t b, uint32_t carry) {
    uint64_t wide = (uint64_t)a + b + carry;
    uint32_t r = (uint32_t)wide;
    c->n = r >> 31;
    c->z = r == 0;
    c->c = (uint32_t)(wide >> 32);
    c->v = ((a ^ r) & (b ^ r)) >> 31;
    return r;
}
// A logical operation's result with N and Z, and C from the shifter.
static inline uint32_t arm_logic(ARMContext *c, uint32_t r, uint32_t carry) {
    c->n = r >> 31;
    c->z = r == 0;
    c->c = carry;
    return r;
}

// Shifts by a register amount (0 to 255); the _c forms write the shifter's carry out, which an
// amount of 0 leaves alone.
static inline uint32_t arm_lsl(uint32_t v, uint32_t n) { return n >= 32 ? 0 : v << n; }
static inline uint32_t arm_lsr(uint32_t v, uint32_t n) { return n >= 32 ? 0 : v >> n; }
static inline uint32_t arm_asr(uint32_t v, uint32_t n) { return (uint32_t)((int32_t)v >> (n >= 32 ? 31 : n)); }
static inline uint32_t arm_ror(uint32_t v, uint32_t n) { n &= 31; return n ? v >> n | v << (32 - n) : v; }
static inline uint32_t arm_lsl_c(uint32_t v, uint32_t n, uint32_t *carry) {
    if (n == 0) return v;
    if (n < 32) { *carry = v >> (32 - n) & 1; return v << n; }
    *carry = n == 32 ? v & 1 : 0;
    return 0;
}
static inline uint32_t arm_lsr_c(uint32_t v, uint32_t n, uint32_t *carry) {
    if (n == 0) return v;
    if (n < 32) { *carry = v >> (n - 1) & 1; return v >> n; }
    *carry = n == 32 ? v >> 31 : 0;
    return 0;
}
static inline uint32_t arm_asr_c(uint32_t v, uint32_t n, uint32_t *carry) {
    if (n == 0) return v;
    if (n < 32) { *carry = v >> (n - 1) & 1; return (uint32_t)((int32_t)v >> n); }
    *carry = v >> 31;
    return (uint32_t)((int32_t)v >> 31);
}
static inline uint32_t arm_ror_c(uint32_t v, uint32_t n, uint32_t *carry) {
    if (n == 0) return v;
    n &= 31;
    if (n == 0) { *carry = v >> 31; return v; }
    *carry = v >> (n - 1) & 1;
    return v >> n | v << (32 - n);
}
static inline uint32_t arm_rrx_c(uint32_t v, uint32_t carry_in, uint32_t *carry) {
    *carry = v & 1;
    return v >> 1 | carry_in << 31;
}

static inline uint32_t arm_clz(uint32_t v) { return v ? (uint32_t)__builtin_clz(v) : 32; }
// Saturating arithmetic of QADD and friends, which set Q when they saturate.
static inline int32_t arm_qadd_sat(ARMContext *c, int32_t a, int32_t b) {
    int32_t r;
    if (__builtin_add_overflow(a, b, &r)) { c->q = 1; return a < 0 ? INT32_MIN : INT32_MAX; }
    return r;
}
static inline int32_t arm_qsub_sat(ARMContext *c, int32_t a, int32_t b) {
    int32_t r;
    if (__builtin_sub_overflow(a, b, &r)) { c->q = 1; return a < 0 ? INT32_MIN : INT32_MAX; }
    return r;
}
// The wrapped sum of SMLAxy and SMLAWy, which set Q on overflow.
static inline uint32_t arm_qadd_flag(ARMContext *c, int32_t a, int32_t b) {
    int32_t r;
    if (__builtin_add_overflow(a, b, &r)) c->q = 1;
    return (uint32_t)r;
}

// IOSU processes run in user mode (0x10).
static inline uint32_t arm_cpsr(const ARMContext *c) { return c->n << 31 | c->z << 30 | c->c << 29 | c->v << 28 | c->q << 27 | 0x10; }
static inline void arm_set_flags(ARMContext *c, uint32_t v) {
    c->n = v >> 31;
    c->z = v >> 30 & 1;
    c->c = v >> 29 & 1;
    c->v = v >> 28 & 1;
    c->q = v >> 27 & 1;
}

// The host's side (iosu.cpp).
void ios_syscall(ARMContext *c, uint32_t number);
// Calls the function at `target`, Thumb when bit 0 is set.
void arm_call(ARMContext *c, uint32_t target);
// Called after MCP's ES ticket check returns: turns -262152 (no ticket) into 0 unless
// RECOMP_STRICT_TICKETS=1 is set, so NANDs without slc/rights still launch titles.
void iosu_mcp_ticket_fallback(ARMContext *c);
__attribute__((noreturn, cold)) void arm_unsupported(ARMContext *c, uint32_t addr, uint32_t word);
__attribute__((noreturn, cold)) void arm_bad_branch(ARMContext *c, uint32_t addr, uint32_t target);

#ifdef __cplusplus
}
#endif
