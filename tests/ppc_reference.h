// An interpreter for the instructions that src/emit_llvm.rs lowers, written from the 750CL manual and apart from
// the translator and runtime/ppc.h, so that a test can compare the two. It shares with the host only the
// rounding and flush modes (ppc_apply_rounding) and the choices that docs/internals.md lists.
// Set REF_MEM_MASK to the size of guest memory, less one.
#pragma once
#include "ir_host.h"
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define SENTINEL_LR 0xDEAD0000u

typedef struct {
    PPCContext ctx;
    int res_valid;
    uint32_t res_addr;
    uint32_t res_value;
    uint32_t trap; // the address of a tw or twi that trapped, which ends the program
} RefCpu;

static const int kRoundingModes[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};

static uint64_t ref_f64_bits(double d) {
    uint64_t b;
    memcpy(&b, &d, 8);
    return b;
}

static double ref_bits_f64(uint64_t b) {
    double d;
    memcpy(&d, &b, 8);
    return d;
}

static uint32_t ref_sext(uint32_t val, unsigned bits) {
    unsigned shift = 32u - bits;
    return (uint32_t)(((int32_t)(val << shift)) >> shift);
}

static uint32_t ref_rotl32(uint32_t v, unsigned n) {
    n &= 31u;
    return n == 0 ? v : ((v << n) | (v >> (32u - n)));
}

static uint32_t ref_mask(unsigned mb, unsigned me) {
    uint32_t m = 0;
    unsigned i = mb & 31u;
    for (;;) {
        m |= 0x80000000u >> i;
        if (i == (me & 31u)) break;
        i = (i + 1u) & 31u;
    }
    return m;
}

static uint8_t ref_r8(const uint8_t *mem, uint32_t ea) { return mem[ea & (REF_MEM_MASK)]; }

static uint16_t ref_r16(const uint8_t *mem, uint32_t ea) {
    return (uint16_t)(((uint16_t)ref_r8(mem, ea) << 8) | ref_r8(mem, ea + 1u));
}

static uint32_t ref_r32(const uint8_t *mem, uint32_t ea) {
    return ((uint32_t)ref_r8(mem, ea) << 24) | ((uint32_t)ref_r8(mem, ea + 1u) << 16) |
           ((uint32_t)ref_r8(mem, ea + 2u) << 8) | ref_r8(mem, ea + 3u);
}

static uint64_t ref_r64(const uint8_t *mem, uint32_t ea) {
    return ((uint64_t)ref_r32(mem, ea) << 32) | ref_r32(mem, ea + 4u);
}

static void ref_w8(uint8_t *mem, uint32_t ea, uint8_t v) { mem[ea & (REF_MEM_MASK)] = v; }

static void ref_w16(uint8_t *mem, uint32_t ea, uint16_t v) {
    ref_w8(mem, ea, (uint8_t)(v >> 8));
    ref_w8(mem, ea + 1u, (uint8_t)v);
}

static void ref_w32(uint8_t *mem, uint32_t ea, uint32_t v) {
    ref_w8(mem, ea, (uint8_t)(v >> 24));
    ref_w8(mem, ea + 1u, (uint8_t)(v >> 16));
    ref_w8(mem, ea + 2u, (uint8_t)(v >> 8));
    ref_w8(mem, ea + 3u, (uint8_t)v);
}

static void ref_w64(uint8_t *mem, uint32_t ea, uint64_t v) {
    ref_w32(mem, ea, (uint32_t)(v >> 32));
    ref_w32(mem, ea + 4u, (uint32_t)v);
}

// An access whose address does not come from r1 alone reaches core n's copy of the last 256 bytes, which is
// n * 256 bytes after 0xFFFE0000.
static uint32_t ref_map(const PPCContext *c, uint32_t ea) {
    return ea < 0xFFFFFF00u ? ea : 0xFFFE0000u + (c->core & 3u) * 256u + (ea & 255u);
}

// One store of an instruction. The write-gather pipe's addresses are no memory.
static void ref_store(uint8_t *mem, uint32_t ea, uint64_t value, unsigned size) {
    if (ea >= 0xFC2A0000u && ea < 0xFC300000u) {
        ppc_gather_store(ea, value, size);
        return;
    }
    if (size == 1) ref_w8(mem, ea, (uint8_t)value);
    else if (size == 2) ref_w16(mem, ea, (uint16_t)value);
    else if (size == 4) ref_w32(mem, ea, (uint32_t)value);
    else ref_w64(mem, ea, value);
}

// PEM Appendix D.6: single to double, preserving sNaN payloads and normalizing subnormals.
static double ref_single_to_double(uint32_t w) {
    uint64_t sign = (uint64_t)(w >> 31) << 63;
    uint32_t exp = (w >> 23) & 0xFFu;
    uint32_t frac = w & 0x7FFFFFu;
    if (exp == 0u) {
        if (frac == 0u) return ref_bits_f64(sign);
        int dexp = 1023 - 126;
        while ((frac & 0x800000u) == 0u) {
            frac <<= 1;
            dexp--;
        }
        frac &= 0x7FFFFFu;
        return ref_bits_f64(sign | ((uint64_t)dexp << 52) | ((uint64_t)frac << 29));
    }
    if (exp == 0xFFu) {
        return ref_bits_f64(sign | (0x7FFull << 52) | ((uint64_t)frac << 29));
    }
    uint64_t dexp = (uint64_t)(exp - 127u + 1023u);
    return ref_bits_f64(sign | (dexp << 52) | ((uint64_t)frac << 29));
}

// 750CL Table 2-44: double to single for stfs (bit-cutting, denormalization shift, denormal -> +-0).
static uint32_t ref_double_to_single_stfs(double v) {
    uint64_t bits = ref_f64_bits(v);
    uint32_t sign = (uint32_t)(bits >> 32) & 0x80000000u;
    uint32_t exp = (uint32_t)((bits >> 52) & 0x7FFu);
    uint64_t frac = bits & 0x000FFFFFFFFFFFFFull;
    if (exp > 896u) {
        uint32_t hi2 = (uint32_t)(bits >> 32) & 0xC0000000u;
        uint32_t lo30 = (uint32_t)(bits >> 29) & 0x3FFFFFFFu;
        return hi2 | lo30;
    }
    if (exp == 0u) {
        return sign;
    }
    uint32_t shift = 926u - exp;
    uint64_t sig = (1ull << 52) | frac;
    uint32_t sub = shift < 64u ? (uint32_t)(sig >> shift) : 0u;
    return sign | sub;
}

static uint32_t ref_psq_single(double v) {
    uint64_t bits = ref_f64_bits(v);
    uint32_t exp = (uint32_t)((bits >> 52) & 0x7FFu);
    if (exp >= 1u && exp <= 896u) return 0u;
    return ref_double_to_single_stfs(v);
}

static double ref_psq_load_elem(const uint8_t *mem, uint32_t *ea, uint32_t type, int32_t scale) {
    double val;
    switch (type) {
    case 4:
        val = (double)ref_r8(mem, *ea);
        *ea += 1u;
        return val * ldexp(1.0, -scale);
    case 5:
        val = (double)ref_r16(mem, *ea);
        *ea += 2u;
        return val * ldexp(1.0, -scale);
    case 6:
        val = (double)(int8_t)ref_r8(mem, *ea);
        *ea += 1u;
        return val * ldexp(1.0, -scale);
    case 7:
        val = (double)(int16_t)ref_r16(mem, *ea);
        *ea += 2u;
        return val * ldexp(1.0, -scale);
    default:
        val = ref_single_to_double(ref_r32(mem, *ea));
        *ea += 4u;
        return val;
    }
}

static void ref_psq_store_elem(uint8_t *mem, uint32_t *ea, uint32_t type, int32_t scale, double v) {
    if (type < 4u) {
        ref_store(mem, *ea, ref_psq_single(v), 4);
        *ea += 4u;
        return;
    }
    double scaled = v * ldexp(1.0, scale);
    double lo = (type == 4u || type == 5u) ? 0.0 : (type == 6u ? -128.0 : -32768.0);
    double hi = (type == 4u) ? 255.0 : (type == 5u ? 65535.0 : (type == 6u ? 127.0 : 32767.0));
    int32_t q;
    if (isnan(scaled)) q = 0;
    else if (scaled < lo) q = (int32_t)lo;
    else if (scaled > hi) q = (int32_t)hi;
    else q = (int32_t)scaled;
    if (type == 4u || type == 6u) {
        ref_store(mem, *ea, (uint8_t)q, 1);
        *ea += 1u;
    } else {
        ref_store(mem, *ea, (uint16_t)q, 2);
        *ea += 2u;
    }
}

static void ref_set_fpscr(PPCContext *c, uint32_t v) {
    // Recompute summary bits FEX (bit 1 = 0x40000000) and VX (bit 2 = 0x20000000).
    v &= ~0x60000000u;
    if (v & 0x01F80700u) v |= 0x20000000u;
    int fex = (((v >> 29) & 1u) & ((v >> 7) & 1u)) | (((v >> 28) & 1u) & ((v >> 6) & 1u)) |
              (((v >> 27) & 1u) & ((v >> 5) & 1u)) | (((v >> 26) & 1u) & ((v >> 4) & 1u)) |
              (((v >> 25) & 1u) & ((v >> 3) & 1u));
    if (fex) v |= 0x40000000u;
    c->fpscr = v;
}

// The signed and the unsigned compares widen their operands, so that one comparison serves both.
static uint8_t ref_cmp(int64_t a, int64_t b, uint8_t so) {
    return (uint8_t)((a < b ? 8u : a > b ? 4u : 2u) | (so & 1u));
}

static uint8_t ref_fcmp(double a, double b) {
    if (isnan(a) || isnan(b)) return 1u;
    if (a < b) return 8u;
    if (a > b) return 4u;
    return 2u;
}

static double ref_round_single(double v, uint32_t fpscr) {
    ppc_apply_rounding(fpscr);
    volatile double x = v;
    volatile float f = (float)x;
    double out = (double)f;
    ppc_apply_rounding(0);
    return out;
}

static double ref_fp_binop(int kind, double a, double b, double c_op, uint32_t fpscr, int single) {
    if (kind == 24 || kind == 26) fpscr &= ~3u; // the estimates ignore RN
    ppc_apply_rounding(fpscr);
    volatile double va = a, vb = b, vc = c_op, res = 0.0;
    switch (kind) {
    case 18: res = va / vb; break;
    case 20: res = va - vb; break;
    case 21: res = va + vb; break;
    case 22: res = sqrt(vb); break;
    // The estimates are exact here: docs/internals.md.
    case 24: res = 1.0 / vb; break;
    case 25: res = va * vc; break;
    case 26: res = 1.0 / sqrt(vb); break;
    case 28: res = fma(va, vc, -vb); break;
    case 29: res = fma(va, vc, vb); break;
    case 30: res = fma(va, vc, -vb); break;
    case 31: res = fma(va, vc, vb); break;
    default: abort();
    }
    // The console rounds a fused single once (console_singles.h). Cut the sum toward zero and
    // note in the last bit whether that lost something, so that the second rounding sees a value on the right side.
    if (single && kind >= 28 && isfinite(res)) {
        const double addend = kind & 1 ? b : -b;
        ppc_apply_rounding((fpscr & ~3u) | 1u);
        volatile double vd = addend, cut = fma(va, vc, vd);
        ppc_apply_rounding((fpscr & ~3u) | 2u);
        volatile double up = fma(va, vc, vd);
        ppc_apply_rounding((fpscr & ~3u) | 3u);
        volatile double down = fma(va, vc, vd);
        ppc_apply_rounding(fpscr);
        if (up != down) res = ref_bits_f64(ref_f64_bits(cut) | 1u);
    }
    if (single) {
        volatile float f = (float)res;
        res = (double)f;
    }
    // The console negates what it has rounded.
    if (kind >= 30) res = -res;
    ppc_apply_rounding(0);
    return res;
}

static double ref_fcti(double v, uint32_t fpscr, int trunc) {
    int32_t out;
    if (isnan(v) || v <= -2147483648.0) {
        out = INT32_MIN;
    } else if (v >= 2147483647.0) {
        out = INT32_MAX;
    } else if (trunc) {
        out = (int32_t)v;
    } else {
        ppc_apply_rounding(fpscr);
        volatile double x = v;
        double r = nearbyint(x);
        ppc_apply_rounding(0);
        out = (int32_t)r;
    }
    return ref_bits_f64(0xFFF8000000000000ull | (uint32_t)out);
}

// Writes a GPR, and CR0 for a record form.
static void ref_result(PPCContext *c, uint32_t reg, uint32_t value, uint32_t rc) {
    c->r[reg] = value;
    if (rc) c->cr[0] = ref_cmp((int32_t)value, 0, c->so);
}

static int ref_cr_bit(const PPCContext *c, unsigned bit) { return (c->cr[bit >> 2] >> (3u - (bit & 3u))) & 1; }

static void ref_set_cr_bit(PPCContext *c, unsigned bit, int val) {
    uint8_t mask = (uint8_t)(8u >> (bit & 3u));
    if (val) c->cr[bit >> 2] |= mask;
    else c->cr[bit >> 2] &= (uint8_t)~mask;
}

static void ref_set_ov(PPCContext *c, int ov) {
    c->ov = (uint8_t)ov;
    c->so = (uint8_t)(c->so | c->ov);
}

// a + b + carry, which subtracts when a is complemented and the carry is 1. Bit 32 of the sum is the carry out.
static uint64_t ref_add(PPCContext *c, uint32_t a, uint32_t b, uint32_t carry, int oe) {
    int64_t exact = (int64_t)(int32_t)a + (int32_t)b + carry;
    if (oe) ref_set_ov(c, exact != (int32_t)exact);
    return (uint64_t)a + b + carry;
}

// The result of an instruction that keeps the carry out in XER[CA].
static uint32_t ref_carry(PPCContext *c, uint64_t sum) {
    c->ca = (uint8_t)(sum >> 32);
    return (uint32_t)sum;
}

static int ref_trap(uint32_t to, uint32_t a, uint32_t b) {
    int32_t x = (int32_t)a, y = (int32_t)b;
    return ((to & 16u) && x < y) || ((to & 8u) && x > y) || ((to & 4u) && a == b) || ((to & 2u) && a < b) ||
           ((to & 1u) && a > b);
}

// Whether BO and BI take the branch. Counts CTR down first if BO asks.
static int ref_branch_taken(PPCContext *c, uint32_t bo, uint32_t bi) {
    if (!(bo & 4u)) c->ctr--;
    int ctr_ok = (bo & 4u) || (c->ctr == 0u) == ((bo & 2u) != 0u);
    int cond_ok = (bo & 16u) || ref_cr_bit(c, bi) == (int)((bo >> 3) & 1u);
    return ctr_ok && cond_ok;
}

__attribute__((noreturn)) static void ref_unhandled(uint32_t word, uint32_t pc) {
    fprintf(stderr, "ref: unhandled PPC word 0x%08X (op=%u xo=%u) at pc=0x%08X\n", word, word >> 26,
            (word >> 1) & 0x3FFu, pc);
    abort();
}

static void ref_dcbz(uint8_t *mem, uint32_t ea) {
    for (uint32_t i = 0; i < 32u; i++) ref_w8(mem, (ea & ~31u) + i, 0);
}

// The loads and stores that have a displacement form and an indexed one, by extended opcode of 31. The D-form
// opcode 32 is extended opcode 23, and each next opcode is 32 more, so 0x20 marks the forms that update rA.
static int ref_access(PPCContext *c, uint8_t *mem, uint32_t xo, uint32_t d, uint32_t at) {
    switch (xo & ~0x20u) {
    case 23: c->r[d] = ref_r32(mem, at); return 1;                                   // lwz
    case 87: c->r[d] = ref_r8(mem, at); return 1;                                    // lbz
    case 151: ref_store(mem, at, c->r[d], 4); return 1;                              // stw
    case 215: ref_store(mem, at, (uint8_t)c->r[d], 1); return 1;                     // stb
    case 279: c->r[d] = ref_r16(mem, at); return 1;                                  // lhz
    case 343: c->r[d] = (uint32_t)(int32_t)(int16_t)ref_r16(mem, at); return 1;      // lha
    case 407: ref_store(mem, at, (uint16_t)c->r[d], 2); return 1;                    // sth
    case 535: c->f[d] = c->p1[d] = ref_single_to_double(ref_r32(mem, at)); return 1; // lfs
    case 599: c->f[d] = ref_bits_f64(ref_r64(mem, at)); return 1;                    // lfd
    case 663: ref_store(mem, at, ref_double_to_single_stfs(c->f[d]), 4); return 1;   // stfs
    case 727: ref_store(mem, at, ref_f64_bits(c->f[d]), 8); return 1;                // stfd
    default: return 0;
    }
}

// psq_l and psq_st in all their forms: one value or two, of the type and scale that GQR i gives.
static void ref_psq(PPCContext *c, uint8_t *mem, uint32_t d, uint32_t at, uint32_t w, uint32_t i, int store) {
    uint32_t gqr = c->gqr[i] >> (store ? 0 : 16);
    uint32_t type = gqr & 7u;
    int32_t scale = (int32_t)ref_sext((gqr >> 8) & 63u, 6);
    if (store) {
        ref_psq_store_elem(mem, &at, type, scale, c->f[d]);
        if (!w) ref_psq_store_elem(mem, &at, type, scale, c->p1[d]);
    } else {
        c->f[d] = ref_psq_load_elem(mem, &at, type, scale);
        c->p1[d] = w ? 1.0 : ref_psq_load_elem(mem, &at, type, scale);
    }
}

// Opcode 4: paired singles, their indexed quantized loads and stores, and dcbz_l.
static void ref_paired(PPCContext *c, uint8_t *mem, uint32_t word, uint32_t pc) {
    uint32_t d = (word >> 21) & 31u;
    uint32_t a = (word >> 16) & 31u;
    uint32_t b = (word >> 11) & 31u;
    uint32_t cc = (word >> 6) & 31u;
    uint32_t xo = (word >> 1) & 0x3FFu;
    uint32_t crf = (word >> 23) & 7u;
    uint32_t xo6 = xo & 63u;

    if (xo6 == 6 || xo6 == 7 || xo6 == 38 || xo6 == 39) { // psq_lx, psq_stx, psq_lux, psq_stux
        uint32_t ea = (a ? c->r[a] : 0u) + c->r[b];
        ref_psq(c, mem, d, ref_map(c, ea), (word >> 10) & 1u, (word >> 7) & 7u, xo6 & 1u);
        if (xo6 & 32u) c->r[a] = ea;
        return;
    }

    double a0 = c->f[a], a1 = c->p1[a];
    double b0 = c->f[b], b1 = c->p1[b];
    double c0 = c->f[cc], c1 = c->p1[cc];
    double s0, s1;
    switch (xo & 31u) {
    case 10: // ps_sum0
        s0 = ref_fp_binop(21, a0, b1, 0.0, c->fpscr, 1);
        s1 = ref_round_single(c1, c->fpscr);
        break;
    case 11: // ps_sum1
        s0 = ref_round_single(c0, c->fpscr);
        s1 = ref_fp_binop(21, a0, b1, 0.0, c->fpscr, 1);
        break;
    case 12: // ps_muls0
        s0 = ref_fp_binop(25, a0, 0.0, c0, c->fpscr, 1);
        s1 = ref_fp_binop(25, a1, 0.0, c0, c->fpscr, 1);
        break;
    case 13: // ps_muls1
        s0 = ref_fp_binop(25, a0, 0.0, c1, c->fpscr, 1);
        s1 = ref_fp_binop(25, a1, 0.0, c1, c->fpscr, 1);
        break;
    case 14: // ps_madds0
        s0 = ref_fp_binop(29, a0, b0, c0, c->fpscr, 1);
        s1 = ref_fp_binop(29, a1, b1, c0, c->fpscr, 1);
        break;
    case 15: // ps_madds1
        s0 = ref_fp_binop(29, a0, b0, c1, c->fpscr, 1);
        s1 = ref_fp_binop(29, a1, b1, c1, c->fpscr, 1);
        break;
    case 23: // ps_sel
        s0 = (a0 >= 0.0) ? c0 : b0;
        s1 = (a1 >= 0.0) ? c1 : b1;
        break;
    case 18:
    case 20:
    case 21:
    case 24:
    case 25:
    case 26:
    case 28:
    case 29:
    case 30:
    // The arithmetic that ref_fp_binop numbers as the manual does.
    case 31:
        s0 = ref_fp_binop((int)(xo & 31u), a0, b0, c0, c->fpscr, 1);
        s1 = ref_fp_binop((int)(xo & 31u), a1, b1, c1, c->fpscr, 1);
        break;
    default:
        switch (xo) {
        case 0:
        case 32: c->cr[crf] = ref_fcmp(a0, b0); return; // ps_cmpu0, ps_cmpo0
        case 64:
        case 96: c->cr[crf] = ref_fcmp(a1, b1); return;                             // ps_cmpu1, ps_cmpo1
        case 1014: ref_dcbz(mem, ref_map(c, (a ? c->r[a] : 0u) + c->r[b])); return; // dcbz_l
        case 40: s0 = -b0, s1 = -b1; break;                                         // ps_neg
        case 72: s0 = b0, s1 = b1; break;                                           // ps_mr
        case 136: s0 = -fabs(b0), s1 = -fabs(b1); break;                            // ps_nabs
        case 264: s0 = fabs(b0), s1 = fabs(b1); break;                              // ps_abs
        case 528: s0 = a0, s1 = b0; break;                                          // ps_merge00
        case 560: s0 = a0, s1 = b1; break;                                          // ps_merge01
        case 592: s0 = a1, s1 = b0; break;                                          // ps_merge10
        case 624: s0 = a1, s1 = b1; break;                                          // ps_merge11
        default: ref_unhandled(word, pc);
        }
    }
    c->f[d] = s0;
    c->p1[d] = s1;
    if (word & 1u) c->cr[1] = (uint8_t)(c->fpscr >> 28);
}

// Opcodes 59 and 63: floating point and the FPSCR.
static void ref_float(PPCContext *c, uint32_t word, uint32_t pc) {
    int single = (word >> 26) == 59u;
    uint32_t d = (word >> 21) & 31u;
    uint32_t a = (word >> 16) & 31u;
    uint32_t b = (word >> 11) & 31u;
    uint32_t cc = (word >> 6) & 31u;
    uint32_t xo = (word >> 1) & 0x3FFu;
    uint32_t crf = (word >> 23) & 7u;
    uint32_t xo5 = xo & 31u;

    if (xo5 == 18 || xo5 == 20 || xo5 == 21 || xo5 == 22 || xo5 == 25 || (single && xo5 == 24) ||
        (!single && xo5 == 26) || (xo5 >= 28 && xo5 <= 31)) {
        if (xo5 == 18 && c->f[b] == 0.0 && isfinite(c->f[a]) && c->f[a] != 0.0 && !(c->fpscr & 0x04000000u))
            ref_set_fpscr(c, c->fpscr | 0x84000000u);
        c->f[d] = ref_fp_binop((int)xo5, c->f[a], c->f[b], c->f[cc], c->fpscr, single);
        if (single) c->p1[d] = c->f[d];
    } else if (single) {
        ref_unhandled(word, pc);
    } else if (xo5 == 23) { // fsel
        c->f[d] = (c->f[a] >= 0.0) ? c->f[cc] : c->f[b];
    } else {
        switch (xo) {
        case 0:
        case 32:
            // fcmpu, fcmpo
            c->cr[crf] = ref_fcmp(c->f[a], c->f[b]);
            c->fpscr = (c->fpscr & ~0xF000u) | (c->cr[crf] << 12);
            return;
        case 12: c->f[d] = c->p1[d] = ref_round_single(c->f[b], c->fpscr); break; // frsp
        case 14: c->f[d] = ref_fcti(c->f[b], c->fpscr, 0); break;                 // fctiw
        case 15: c->f[d] = ref_fcti(c->f[b], c->fpscr, 1); break;                 // fctiwz
        case 38: {
            // mtfsb1
            uint32_t bit = 0x80000000u >> d;
            uint32_t v = c->fpscr;
            if ((bit & 0x9FF80700u) && !(v & bit)) v |= 0x80000000u;
            ref_set_fpscr(c, v | bit);
            break;
        }
        case 40: c->f[d] = -c->f[b]; break; // fneg
        case 64: {
            // mcrfs
            uint32_t shift = 28u - 4u * ((word >> 18) & 7u);
            c->cr[crf] = (uint8_t)((c->fpscr >> shift) & 15u);
            ref_set_fpscr(c, c->fpscr & ~(0x9FF80700u & (0xFu << shift)));
            return;
        }
        case 70: ref_set_fpscr(c, c->fpscr & ~(0x80000000u >> d)); break; // mtfsb0
        case 72: c->f[d] = c->f[b]; break;                                // fmr
        case 134: {
            // mtfsfi
            uint32_t shift = 28u - 4u * crf;
            uint32_t imm = (word >> 12) & 15u;
            ref_set_fpscr(c, (c->fpscr & ~(0xFu << shift)) | (imm << shift));
            break;
        }
        case 136: c->f[d] = -fabs(c->f[b]); break;                                 // fnabs
        case 264: c->f[d] = fabs(c->f[b]); break;                                  // fabs
        case 583: c->f[d] = ref_bits_f64(0xFFF8000000000000ull | c->fpscr); break; // mffs
        case 711: {
            // mtfsf
            uint32_t fm = (word >> 17) & 0xFFu;
            uint32_t mask = 0u;
            for (unsigned f = 0; f < 8u; f++) {
                if (fm & (1u << f)) mask |= 0xFu << (4u * f);
            }
            uint32_t src = (uint32_t)ref_f64_bits(c->f[b]);
            ref_set_fpscr(c, (c->fpscr & ~mask) | (src & mask));
            break;
        }
        default: ref_unhandled(word, pc);
        }
    }
    if (word & 1u) c->cr[1] = (uint8_t)(c->fpscr >> 28);
}

// Opcode 31: integer, CR, SPR, indexed memory and reservations.
static void ref_extended(RefCpu *cpu, RefCpu **peers, unsigned peer_count, uint8_t *mem, uint32_t word, uint32_t pc) {
    PPCContext *c = &cpu->ctx;
    uint32_t d = (word >> 21) & 31u;
    uint32_t a = (word >> 16) & 31u;
    uint32_t b = (word >> 11) & 31u;
    uint32_t xo = (word >> 1) & 0x3FFu;
    uint32_t rc = word & 1u;
    uint32_t crf = (word >> 23) & 7u;
    int oe = (int)((xo >> 9) & 1u);
    uint32_t ra = c->r[a], rb = c->r[b], rs = c->r[d];

    // XO-form arithmetic, into rD
    switch (xo & 0x1FFu) {
    case 8: ref_result(c, d, ref_carry(c, ref_add(c, ~ra, rb, 1, oe)), rc); return;        // subfc
    case 10: ref_result(c, d, ref_carry(c, ref_add(c, ra, rb, 0, oe)), rc); return;        // addc
    case 40: ref_result(c, d, (uint32_t)ref_add(c, ~ra, rb, 1, oe), rc); return;           // subf
    case 104: ref_result(c, d, (uint32_t)ref_add(c, ~ra, 0, 1, oe), rc); return;           // neg
    case 136: ref_result(c, d, ref_carry(c, ref_add(c, ~ra, rb, c->ca, oe)), rc); return;  // subfe
    case 138: ref_result(c, d, ref_carry(c, ref_add(c, ra, rb, c->ca, oe)), rc); return;   // adde
    case 200: ref_result(c, d, ref_carry(c, ref_add(c, ~ra, 0, c->ca, oe)), rc); return;   // subfze
    case 202: ref_result(c, d, ref_carry(c, ref_add(c, ra, 0, c->ca, oe)), rc); return;    // addze
    case 232: ref_result(c, d, ref_carry(c, ref_add(c, ~ra, ~0u, c->ca, oe)), rc); return; // subfme
    case 234: ref_result(c, d, ref_carry(c, ref_add(c, ra, ~0u, c->ca, oe)), rc); return;  // addme
    case 235: {
        // mullw
        int64_t exact = (int64_t)(int32_t)ra * (int32_t)rb;
        if (oe) ref_set_ov(c, exact != (int32_t)exact);
        ref_result(c, d, ra * rb, rc);
        return;
    }
    case 266: ref_result(c, d, (uint32_t)ref_add(c, ra, rb, 0, oe), rc); return; // add
    case 459:                                                                    // divwu
        if (oe) ref_set_ov(c, rb == 0u);
        ref_result(c, d, rb ? (ra / rb) : 0u, rc);
        return;
    case 491: {
        // divw
        int bad = (rb == 0u) || (ra == 0x80000000u && rb == 0xFFFFFFFFu);
        if (oe) ref_set_ov(c, bad);
        ref_result(c, d, bad ? 0u : (uint32_t)((int32_t)ra / (int32_t)rb), rc);
        return;
    }
    default: break;
    }

    uint32_t ea = (a ? ra : 0u) + rb, at = ref_map(c, ea);
    if ((xo & 31u) == 23u && ref_access(c, mem, xo, d, at)) {
        if (xo & 0x20u) c->r[a] = ea;
        return;
    }
    switch (xo) {
    case 0: c->cr[crf] = ref_cmp((int32_t)ra, (int32_t)rb, c->so); return; // cmpw
    case 4:                                                                // tw
        if (ref_trap(d, ra, rb)) cpu->trap = pc;
        return;
    case 11: ref_result(c, d, (uint32_t)(((uint64_t)ra * (uint64_t)rb) >> 32), rc); return; // mulhwu
    case 19: {
        // mfcr
        uint32_t v = 0;
        for (int i = 0; i < 8; i++) v |= ((uint32_t)(c->cr[i] & 15u)) << (28 - 4 * i);
        c->r[d] = v;
        return;
    }
    case 20: // lwarx
        cpu->res_valid = 1;
        cpu->res_addr = at;
        cpu->res_value = ref_r32(mem, at);
        c->r[d] = cpu->res_value;
        return;
    case 24: ref_result(c, a, (rb & 32u) ? 0u : (rs << (rb & 31u)), rc); return; // slw
    case 26: {
        // cntlzw
        uint32_t n = 0;
        for (uint32_t mask = 0x80000000u; mask && !(rs & mask); mask >>= 1) n++;
        ref_result(c, a, n, rc);
        return;
    }
    case 28: ref_result(c, a, rs & rb, rc); return;       // and
    case 32: c->cr[crf] = ref_cmp(ra, rb, c->so); return; // cmplw
    case 60:
        ref_result(c, a, rs & ~rb, rc);
        return; // andc
    // mulhw
    case 75: ref_result(c, d, (uint32_t)(((int64_t)(int32_t)ra * (int64_t)(int32_t)rb) >> 32), rc); return;
    case 124: ref_result(c, a, ~(rs | rb), rc); return; // nor
    case 144: {
        // mtcrf
        uint32_t crm = (word >> 12) & 0xFFu;
        for (int i = 0; i < 8; i++) {
            if (crm & (0x80u >> i)) c->cr[i] = (uint8_t)((rs >> (28 - 4 * i)) & 15u);
        }
        return;
    }
    case 150: {
        // stwcx.
        int stored = 0;
        if (cpu->res_valid && cpu->res_addr == at) {
            uint32_t gran = at & ~31u;
            for (unsigned i = 0; i < peer_count; i++) {
                if (peers[i] != cpu && peers[i]->res_valid && (peers[i]->res_addr & ~31u) == gran) {
                    peers[i]->res_valid = 0;
                }
            }
            if (ref_r32(mem, at) == cpu->res_value) {
                ref_w32(mem, at, rs);
                stored = 1;
            }
        }
        cpu->res_valid = 0;
        c->cr[0] = (uint8_t)((stored ? 2u : 0u) | c->so);
        return;
    }
    case 284: ref_result(c, a, ~(rs ^ rb), rc); return; // eqv
    case 316: ref_result(c, a, rs ^ rb, rc); return;    // xor
    case 339: {
        // mfspr
        uint32_t spr = a | (b << 5);
        if (spr == 1) {
            c->r[d] = ((uint32_t)c->so << 31) | ((uint32_t)c->ov << 30) | ((uint32_t)c->ca << 29) | c->xer_count;
        } else if (spr == 8) c->r[d] = c->lr;
        else if (spr == 9) c->r[d] = c->ctr;
        else if (spr >= 896 && spr <= 903) c->r[d] = c->gqr[spr - 896];
        else if (spr >= 912 && spr <= 919) c->r[d] = c->gqr[spr - 912];
        else if (spr == 1007) c->r[d] = c->core;
        // The locked cache's DMA queue, the pipe's status and the performance monitor, which all rest.
        else if (spr == 904 || spr == 905 || (spr >= 936 && spr <= 942)) c->r[d] = 0;
        else ref_unhandled(word, pc);
        return;
    }
    // mftb, mftbu
    case 371: {
        uint64_t time = ppc_timebase();
        c->r[d] = (a | (b << 5)) == 269u ? (uint32_t)(time >> 32) : (uint32_t)time;
        return;
    }
    case 412: ref_result(c, a, rs | ~rb, rc); return; // orc
    case 444: ref_result(c, a, rs | rb, rc); return;  // or
    case 467: {
        // mtspr
        uint32_t spr = a | (b << 5);
        if (spr == 1) {
            c->so = (uint8_t)((rs >> 31) & 1u);
            c->ov = (uint8_t)((rs >> 30) & 1u);
            c->ca = (uint8_t)((rs >> 29) & 1u);
            c->xer_count = (uint8_t)(rs & 0x7Fu);
        } else if (spr == 8) c->lr = rs;
        else if (spr == 9) c->ctr = rs;
        else if (spr >= 896 && spr <= 903) c->gqr[spr - 896] = rs;
        else if (spr >= 912 && spr <= 919) c->gqr[spr - 912] = rs;
        else ref_unhandled(word, pc);
        return;
    }
    case 476: ref_result(c, a, ~(rs & rb), rc); return; // nand
    case 512:                                           // mcrxr
        c->cr[crf] = (uint8_t)((c->so << 3) | (c->ov << 2) | (c->ca << 1));
        c->so = c->ov = c->ca = 0;
        return;
    case 534: c->r[d] = __builtin_bswap32(ref_r32(mem, at)); return;              // lwbrx
    case 536: ref_result(c, a, (rb & 32u) ? 0u : (rs >> (rb & 31u)), rc); return; // srw
    case 597: {
        // lswi
        uint32_t base = a ? ref_map(c, ra) : 0u;
        uint32_t count = b ? b : 32u;
        uint32_t reg = d;
        for (uint32_t i = 0; i < count; i++) {
            uint32_t shift = 24u - 8u * (i & 3u);
            if ((i & 3u) == 0u) c->r[reg] = 0u;
            c->r[reg] |= (uint32_t)ref_r8(mem, base + i) << shift;
            if ((i & 3u) == 3u) reg = (reg + 1u) & 31u;
        }
        return;
    }
    case 662: ref_store(mem, at, __builtin_bswap32(rs), 4); return; // stwbrx
    case 725: {
        // stswi
        uint32_t base = a ? ref_map(c, ra) : 0u;
        uint32_t count = b ? b : 32u;
        uint32_t reg = d;
        for (uint32_t i = 0; i < count; i++) {
            ref_store(mem, base + i, (uint8_t)(c->r[reg] >> (24u - 8u * (i & 3u))), 1);
            if ((i & 3u) == 3u) reg = (reg + 1u) & 31u;
        }
        return;
    }
    case 790: c->r[d] = __builtin_bswap16(ref_r16(mem, at)); return; // lhbrx
    case 792:
    // sraw, srawi
    case 824: {
        uint32_t n = (xo == 792) ? (rb & 63u) : b;
        int32_t s = (int32_t)rs;
        uint32_t value = rs;
        if (n == 0u) {
            c->ca = 0;
        } else if (n > 31u) {
            c->ca = (s < 0) ? 1u : 0u;
            value = (s < 0) ? 0xFFFFFFFFu : 0u;
        } else {
            uint32_t dropped = rs & ((1u << n) - 1u);
            c->ca = (s < 0 && dropped != 0u) ? 1u : 0u;
            value = (uint32_t)(s >> n);
        }
        ref_result(c, a, value, rc);
        return;
    }
    case 918: ref_store(mem, at, __builtin_bswap16((uint16_t)rs), 2); return; // sthbrx
    case 922: ref_result(c, a, (uint32_t)(int32_t)(int16_t)rs, rc); return;   // extsh
    case 954: ref_result(c, a, (uint32_t)(int32_t)(int8_t)rs, rc); return;    // extsb
    case 983: ref_store(mem, at, (uint32_t)ref_f64_bits(c->f[d]), 4); return; // stfiwx
    case 1014: ref_dcbz(mem, at); return;                                     // dcbz
    case 54:
    case 86:
    case 246:
    case 278:
    case 470:
    case 982: return; // cache hints
    case 598:
    case 854: return; // sync, eieio
    default: ref_unhandled(word, pc);
    }
}

// Executes one PPC instruction at `pc` on `cpu` (with optional peer CPUs for granule reservation
// invalidation). Returns the next PC.
static uint32_t ref_step(RefCpu *cpu, RefCpu **peers, unsigned peer_count, uint8_t *mem, uint32_t word, uint32_t pc) {
    PPCContext *c = &cpu->ctx;
    uint32_t op = word >> 26;
    uint32_t d = (word >> 21) & 31u;
    uint32_t a = (word >> 16) & 31u;
    uint32_t b = (word >> 11) & 31u;
    uint32_t xo = (word >> 1) & 0x3FFu;
    uint32_t rc = word & 1u;
    uint32_t uimm = word & 0xFFFFu;
    uint32_t simm = ref_sext(uimm, 16);
    uint32_t crf = (word >> 23) & 7u;
    uint32_t mask = ref_mask((word >> 6) & 31u, xo & 31u); // of the rotates
    uint32_t next_pc = pc + 4u;

    switch (op) {
    case 3: // twi
        if (ref_trap(d, c->r[a], simm)) cpu->trap = pc;
        break;
    case 4: ref_paired(c, mem, word, pc); break;
    case 7: c->r[d] = c->r[a] * simm; break;                                            // mulli
    case 8: c->r[d] = ref_carry(c, ref_add(c, ~c->r[a], simm, 1, 0)); break;            // subfic
    case 10: c->cr[crf] = ref_cmp(c->r[a], uimm, c->so); break;                         // cmplwi
    case 11: c->cr[crf] = ref_cmp((int32_t)c->r[a], (int32_t)simm, c->so); break;       // cmpwi
    case 12: c->r[d] = ref_carry(c, ref_add(c, c->r[a], simm, 0, 0)); break;            // addic
    case 13: ref_result(c, d, ref_carry(c, ref_add(c, c->r[a], simm, 0, 0)), 1); break; // addic.
    case 14: c->r[d] = (a ? c->r[a] : 0u) + simm; break;                                // addi
    case 15: c->r[d] = (a ? c->r[a] : 0u) + (uimm << 16); break;                        // addis
    case 16: {
        // bc
        uint32_t target = ((word & 2u) ? 0u : pc) + ref_sext(word & 0xFFFCu, 16);
        if (rc) c->lr = next_pc;
        return ref_branch_taken(c, d, a) ? target : next_pc;
    }
    case 18: {
        // b
        uint32_t target = ((word & 2u) ? 0u : pc) + ref_sext(word & 0x03FFFFFCu, 26);
        if (rc) c->lr = next_pc;
        return target;
    }
    // bclr, bcctr and the CR instructions
    case 19: {
        if (xo == 16 || xo == 528) {
            uint32_t target = (xo == 16) ? c->lr : c->ctr;
            if (rc) c->lr = next_pc;
            return ref_branch_taken(c, d, a) ? (target & ~3u) : next_pc;
        }
        if (xo == 0) { // mcrf
            c->cr[d >> 2] = c->cr[a >> 2];
            break;
        }
        if (xo == 150) break; // isync
        int x = ref_cr_bit(c, a), y = ref_cr_bit(c, b), res;
        switch (xo) {
        case 33: res = !(x | y); break;  // crnor
        case 129: res = x & !y; break;   // crandc
        case 193: res = x ^ y; break;    // crxor
        case 225: res = !(x & y); break; // crnand
        case 257: res = x & y; break;    // crand
        case 289: res = !(x ^ y); break; // creqv
        case 417: res = x | !y; break;   // crorc
        case 449: res = x | y; break;    // cror
        default: ref_unhandled(word, pc);
        }
        ref_set_cr_bit(c, d, res);
        break;
    }
    case 20: ref_result(c, a, (ref_rotl32(c->r[d], b) & mask) | (c->r[a] & ~mask), rc); break; // rlwimi
    case 21: ref_result(c, a, ref_rotl32(c->r[d], b) & mask, rc); break;                       // rlwinm
    case 23: ref_result(c, a, ref_rotl32(c->r[d], c->r[b] & 31u) & mask, rc); break;           // rlwnm
    case 24: c->r[a] = c->r[d] | uimm; break;                                                  // ori
    case 25: c->r[a] = c->r[d] | (uimm << 16); break;                                          // oris
    case 26: c->r[a] = c->r[d] ^ uimm; break;                                                  // xori
    case 27: c->r[a] = c->r[d] ^ (uimm << 16); break;                                          // xoris
    case 28: ref_result(c, a, c->r[d] & uimm, 1); break;                                       // andi.
    case 29: ref_result(c, a, c->r[d] & (uimm << 16), 1); break;                               // andis.
    case 31: ref_extended(cpu, peers, peer_count, mem, word, pc); break;
    case 46:
    // lmw, stmw
    case 47: {
        uint32_t ea = (a ? c->r[a] : 0u) + simm, at = a == 1u ? ea : ref_map(c, ea);
        for (uint32_t reg = d; reg < 32u; reg++) {
            if (op == 46) c->r[reg] = ref_r32(mem, at + 4u * (reg - d));
            else ref_store(mem, at + 4u * (reg - d), c->r[reg], 4);
        }
        break;
    }
    case 56:
    case 57:
    case 60:
    // psq_l, psq_lu, psq_st, psq_stu
    case 61: {
        uint32_t ea = (a ? c->r[a] : 0u) + ref_sext(word & 0xFFFu, 12);
        ref_psq(c, mem, d, a == 1u ? ea : ref_map(c, ea), (word >> 15) & 1u, (word >> 12) & 7u, op >= 60u);
        if (op & 1u) c->r[a] = ea;
        break;
    }
    case 59:
    case 63: ref_float(c, word, pc); break;
    // The D-form loads and stores, opcodes 32 to 55.
    default: {
        if (op < 32u || op > 55u) ref_unhandled(word, pc);
        uint32_t ea = (a ? c->r[a] : 0u) + simm;
        ref_access(c, mem, (op - 32u) * 32u + 23u, d, a == 1u ? ea : ref_map(c, ea));
        if (op & 1u) c->r[a] = ea;
        break;
    }
    }
    return next_pc;
}

static void ref_run_program(RefCpu *cpu, RefCpu **peers, unsigned peer_count, uint8_t *mem, uint32_t base,
                            uint32_t entry, const uint32_t *words, uint32_t count, uint32_t until = SENTINEL_LR) {
    uint32_t pc = entry;
    for (unsigned step = 0; step < 4000; step++) {
        if (pc == until || cpu->trap) return;
        if (pc < base || pc >= base + count * 4u || (pc & 3u) != 0u) {
            fprintf(stderr, "ref: pc 0x%08X out of program [0x%08X..0x%08X)\n", pc, base, base + count * 4u);
            abort();
        }
        uint32_t word = words[(pc - base) >> 2];
        pc = ref_step(cpu, peers, peer_count, mem, word, pc);
    }
    fprintf(stderr, "ref: step limit exceeded at pc=0x%08X\n", pc);
    abort();
}
