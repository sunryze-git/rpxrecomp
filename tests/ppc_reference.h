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

static uint16_t ref_r16_le(const uint8_t *mem, uint32_t ea) {
    return (uint16_t)(ref_r8(mem, ea) | ((uint16_t)ref_r8(mem, ea + 1u) << 8));
}

static uint32_t ref_r32_le(const uint8_t *mem, uint32_t ea) {
    return (uint32_t)ref_r8(mem, ea) | ((uint32_t)ref_r8(mem, ea + 1u) << 8) | ((uint32_t)ref_r8(mem, ea + 2u) << 16) |
           ((uint32_t)ref_r8(mem, ea + 3u) << 24);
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
// n * 256 bytes after 0xFFFFFC00.
static uint32_t ref_map(const PPCContext *c, uint32_t ea) {
    return ea < 0xFFFFFF00u ? ea : 0xFFFFFC00u + (c->core & 3u) * 256u + (ea & 255u);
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

static uint8_t ref_cmp_signed(int32_t a, int32_t b, uint8_t so) {
    uint8_t r = (a < b) ? 8u : (a > b) ? 4u : 2u;
    return (uint8_t)(r | (so & 1u));
}

static uint8_t ref_cmp_unsigned(uint32_t a, uint32_t b, uint8_t so) {
    uint8_t r = (a < b) ? 8u : (a > b) ? 4u : 2u;
    return (uint8_t)(r | (so & 1u));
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
    // Store the rounded product and sum before the negation, even on FNMADD hosts.
    case 30:
        res = fma(va, vc, -vb);
        res = -res;
        break;
    case 31:
        res = fma(va, vc, vb);
        res = -res;
        break;
    default: abort();
    }
    if (single) {
        volatile float f = (float)res;
        res = (double)f;
    }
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

static void ref_record_cr0(PPCContext *c, uint32_t val) { c->cr[0] = ref_cmp_signed((int32_t)val, 0, c->so); }

static int ref_cr_bit(const PPCContext *c, unsigned bit) { return (c->cr[bit >> 2] >> (3u - (bit & 3u))) & 1; }

static void ref_set_cr_bit(PPCContext *c, unsigned bit, int val) {
    uint8_t mask = (uint8_t)(8u >> (bit & 3u));
    if (val) c->cr[bit >> 2] |= mask;
    else c->cr[bit >> 2] &= (uint8_t)~mask;
}

static void ref_add_ov(PPCContext *c, int64_t exact, int oe) {
    if (!oe) return;
    c->ov = (exact < INT32_MIN || exact > INT32_MAX) ? 1u : 0u;
    c->so = (uint8_t)(c->so | c->ov);
}

static int ref_trap(uint32_t to, uint32_t a, uint32_t b) {
    int32_t x = (int32_t)a, y = (int32_t)b;
    return ((to & 16u) && x < y) || ((to & 8u) && x > y) || ((to & 4u) && a == b) || ((to & 2u) && a < b) ||
           ((to & 1u) && a > b);
}

// Executes one PPC instruction at `pc` on `cpu` (with optional peer CPUs for granule reservation
// invalidation). Returns the next PC.
static uint32_t ref_step(RefCpu *cpu, RefCpu **peers, unsigned peer_count, uint8_t *mem, uint32_t word, uint32_t pc) {
    PPCContext *c = &cpu->ctx;
    uint32_t op = word >> 26;
    uint32_t d = (word >> 21) & 31u;
    uint32_t a = (word >> 16) & 31u;
    uint32_t b = (word >> 11) & 31u;
    uint32_t cc = (word >> 6) & 31u;
    uint32_t xo = (word >> 1) & 0x3FFu;
    uint32_t rc = word & 1u;
    uint32_t uimm = word & 0xFFFFu;
    uint32_t simm = ref_sext(uimm, 16);
    uint32_t crf = (word >> 23) & 7u;
    uint32_t next_pc = pc + 4u;

    switch (op) {
    case 3: // twi
        if (ref_trap(d, c->r[a], simm)) cpu->trap = pc;
        return next_pc;
    case 4: { // Paired singles & indexed quantized load/store
        uint32_t xo5 = xo & 31u;
        uint32_t xo6 = xo & 63u;
        if (xo5 == 10 || xo5 == 11 || xo5 == 12 || xo5 == 13 || xo5 == 14 || xo5 == 15 || xo5 == 18 || xo5 == 20 ||
            xo5 == 21 || xo5 == 23 || xo5 == 24 || xo5 == 25 || xo5 == 26 || (xo5 >= 28 && xo5 <= 31)) {
            double s0 = 0.0, s1 = 0.0;
            double a0 = c->f[a], a1 = c->p1[a];
            double b0 = c->f[b], b1 = c->p1[b];
            double c0 = c->f[cc], c1 = c->p1[cc];
            switch (xo5) {
            case 10:
                s0 = ref_fp_binop(21, a0, b1, 0.0, c->fpscr, 1);
                s1 = ref_round_single(c1, c->fpscr);
                break;
            case 11:
                s0 = ref_round_single(c0, c->fpscr);
                s1 = ref_fp_binop(21, a0, b1, 0.0, c->fpscr, 1);
                break;
            case 12:
                s0 = ref_fp_binop(25, a0, 0.0, c0, c->fpscr, 1);
                s1 = ref_fp_binop(25, a1, 0.0, c0, c->fpscr, 1);
                break;
            case 13:
                s0 = ref_fp_binop(25, a0, 0.0, c1, c->fpscr, 1);
                s1 = ref_fp_binop(25, a1, 0.0, c1, c->fpscr, 1);
                break;
            case 14:
                s0 = ref_fp_binop(29, a0, b0, c0, c->fpscr, 1);
                s1 = ref_fp_binop(29, a1, b1, c0, c->fpscr, 1);
                break;
            case 15:
                s0 = ref_fp_binop(29, a0, b0, c1, c->fpscr, 1);
                s1 = ref_fp_binop(29, a1, b1, c1, c->fpscr, 1);
                break;
            case 23:
                s0 = (a0 >= 0.0) ? c0 : b0;
                s1 = (a1 >= 0.0) ? c1 : b1;
                break;
            default:
                s0 = ref_fp_binop((int)xo5, a0, b0, c0, c->fpscr, 1);
                s1 = ref_fp_binop((int)xo5, a1, b1, c1, c->fpscr, 1);
                break;
            }
            c->f[d] = s0;
            c->p1[d] = s1;
            if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
            return next_pc;
        }
        if (xo6 == 6 || xo6 == 7 || xo6 == 38 || xo6 == 39) {
            uint32_t w = (word >> 10) & 1u;
            uint32_t i = (word >> 7) & 7u;
            uint32_t ea = (a ? c->r[a] : 0u) + c->r[b];
            uint32_t cur = ref_map(c, ea);
            uint32_t gqr = c->gqr[i];
            if (xo6 == 6 || xo6 == 38) {
                uint32_t type = (gqr >> 16) & 7u;
                int32_t scale = (int32_t)ref_sext((gqr >> 24) & 63u, 6);
                c->f[d] = ref_psq_load_elem(mem, &cur, type, scale);
                c->p1[d] = w ? 1.0 : ref_psq_load_elem(mem, &cur, type, scale);
            } else {
                uint32_t type = gqr & 7u;
                int32_t scale = (int32_t)ref_sext((gqr >> 8) & 63u, 6);
                ref_psq_store_elem(mem, &cur, type, scale, c->f[d]);
                if (!w) ref_psq_store_elem(mem, &cur, type, scale, c->p1[d]);
            }
            if (xo6 == 38 || xo6 == 39) c->r[a] = ea;
            return next_pc;
        }
        switch (xo) {
        case 0:
        case 32: c->cr[crf] = ref_fcmp(c->f[a], c->f[b]); return next_pc;
        case 64:
        case 96: c->cr[crf] = ref_fcmp(c->p1[a], c->p1[b]); return next_pc;
        case 40: {
            double s0 = -c->f[b], s1 = -c->p1[b];
            c->f[d] = s0;
            c->p1[d] = s1;
            if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
            return next_pc;
        }
        case 72: {
            double s0 = c->f[b], s1 = c->p1[b];
            c->f[d] = s0;
            c->p1[d] = s1;
            if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
            return next_pc;
        }
        case 136: {
            double s0 = -fabs(c->f[b]), s1 = -fabs(c->p1[b]);
            c->f[d] = s0;
            c->p1[d] = s1;
            if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
            return next_pc;
        }
        case 264: {
            double s0 = fabs(c->f[b]), s1 = fabs(c->p1[b]);
            c->f[d] = s0;
            c->p1[d] = s1;
            if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
            return next_pc;
        }
        case 528: {
            double s0 = c->f[a], s1 = c->f[b];
            c->f[d] = s0;
            c->p1[d] = s1;
            if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
            return next_pc;
        }
        case 560: {
            double s0 = c->f[a], s1 = c->p1[b];
            c->f[d] = s0;
            c->p1[d] = s1;
            if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
            return next_pc;
        }
        case 592: {
            double s0 = c->p1[a], s1 = c->f[b];
            c->f[d] = s0;
            c->p1[d] = s1;
            if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
            return next_pc;
        }
        case 624: {
            double s0 = c->p1[a], s1 = c->p1[b];
            c->f[d] = s0;
            c->p1[d] = s1;
            if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
            return next_pc;
        }
        case 1014: {
            uint32_t ea = ref_map(c, (a ? c->r[a] : 0u) + c->r[b]) & ~31u;
            for (uint32_t i = 0; i < 32u; i++) ref_w8(mem, ea + i, 0);
            return next_pc;
        }
        default: break;
        }
        break;
    }
    case 7: // mulli
        c->r[d] = c->r[a] * simm;
        return next_pc;
    case 8: { // subfic
        uint64_t sum = (uint64_t)(~c->r[a]) + simm + 1ull;
        c->ca = (uint8_t)(sum >> 32);
        c->r[d] = (uint32_t)sum;
        return next_pc;
    }
    case 10: // cmplwi
        c->cr[crf] = ref_cmp_unsigned(c->r[a], uimm, c->so);
        return next_pc;
    case 11: // cmpwi
        c->cr[crf] = ref_cmp_signed((int32_t)c->r[a], (int32_t)simm, c->so);
        return next_pc;
    case 12:
    case 13: { // addic, addic.
        uint64_t sum = (uint64_t)c->r[a] + simm;
        c->ca = (uint8_t)(sum >> 32);
        c->r[d] = (uint32_t)sum;
        if (op == 13) ref_record_cr0(c, c->r[d]);
        return next_pc;
    }
    case 14: // addi / li
        c->r[d] = (a ? c->r[a] : 0u) + simm;
        return next_pc;
    case 15: // addis / lis
        c->r[d] = (a ? c->r[a] : 0u) + (uimm << 16);
        return next_pc;
    case 16: { // bc / bcl
        uint32_t bo = d, bi = a;
        uint32_t target = ((word & 2u) ? 0u : pc) + ref_sext(word & 0xFFFCu, 16);
        if (rc) c->lr = next_pc;
        int ctr_ok = 1;
        if ((bo & 4u) == 0u) {
            c->ctr--;
            ctr_ok = (bo & 2u) ? (c->ctr == 0u) : (c->ctr != 0u);
        }
        int cond_ok = 1;
        if ((bo & 16u) == 0u) {
            int bit = ref_cr_bit(c, bi);
            cond_ok = (bo & 8u) ? (bit != 0) : (bit == 0);
        }
        return (ctr_ok && cond_ok) ? target : next_pc;
    }
    case 18: { // b / bl
        uint32_t target = ((word & 2u) ? 0u : pc) + ref_sext(word & 0x03FFFFFCu, 26);
        if (rc) c->lr = next_pc;
        return target;
    }
    case 19: { // CR logical ops & bclr/bcctr
        if (xo == 16 || xo == 528) {
            uint32_t bo = d, bi = a;
            uint32_t target = (xo == 16) ? c->lr : c->ctr;
            if (rc) c->lr = next_pc;
            int ctr_ok = 1;
            if ((bo & 4u) == 0u) {
                c->ctr--;
                ctr_ok = (bo & 2u) ? (c->ctr == 0u) : (c->ctr != 0u);
            }
            int cond_ok = 1;
            if ((bo & 16u) == 0u) {
                int bit = ref_cr_bit(c, bi);
                cond_ok = (bo & 8u) ? (bit != 0) : (bit == 0);
            }
            return (ctr_ok && cond_ok) ? (target & ~3u) : next_pc;
        }
        if (xo == 0) {
            c->cr[d >> 2] = c->cr[a >> 2];
            return next_pc;
        }
        if (xo == 150) return next_pc; // isync
        int x = ref_cr_bit(c, a), y = ref_cr_bit(c, b), res;
        switch (xo) {
        case 33: res = !(x | y); break;
        case 129: res = x & !y; break;
        case 193: res = x ^ y; break;
        case 225: res = !(x & y); break;
        case 257: res = x & y; break;
        case 289: res = !(x ^ y); break;
        case 417: res = x | !y; break;
        case 449: res = x | y; break;
        default: fprintf(stderr, "ref: unhandled op19 xo=%u\n", xo); abort();
        }
        ref_set_cr_bit(c, d, res);
        return next_pc;
    }
    case 20: { // rlwimi
        uint32_t m = ref_mask(cc, xo & 31u);
        uint32_t rot = ref_rotl32(c->r[d], b);
        c->r[a] = (rot & m) | (c->r[a] & ~m);
        if (rc) ref_record_cr0(c, c->r[a]);
        return next_pc;
    }
    case 21: { // rlwinm
        uint32_t m = ref_mask(cc, xo & 31u);
        c->r[a] = ref_rotl32(c->r[d], b) & m;
        if (rc) ref_record_cr0(c, c->r[a]);
        return next_pc;
    }
    case 23: { // rlwnm
        uint32_t m = ref_mask(cc, xo & 31u);
        c->r[a] = ref_rotl32(c->r[d], c->r[b] & 31u) & m;
        if (rc) ref_record_cr0(c, c->r[a]);
        return next_pc;
    }
    case 24: c->r[a] = c->r[d] | uimm; return next_pc;
    case 25: c->r[a] = c->r[d] | (uimm << 16); return next_pc;
    case 26: c->r[a] = c->r[d] ^ uimm; return next_pc;
    case 27: c->r[a] = c->r[d] ^ (uimm << 16); return next_pc;
    case 28:
        c->r[a] = c->r[d] & uimm;
        ref_record_cr0(c, c->r[a]);
        return next_pc;
    case 29:
        c->r[a] = c->r[d] & (uimm << 16);
        ref_record_cr0(c, c->r[a]);
        return next_pc;
    case 31: { // Extended integer, CR, SPR, memory, reservation
        int oe = (int)((xo >> 9) & 1u);
        uint32_t xo9 = xo & 0x1FFu;
        uint32_t ra = c->r[a], rb = c->r[b], rs = c->r[d];
        switch (xo9) {
        case 8: { // subfc
            uint64_t sum = (uint64_t)(~ra) + rb + 1ull;
            c->ca = (uint8_t)(sum >> 32);
            ref_add_ov(c, (int64_t)(int32_t)(~ra) + (int64_t)(int32_t)rb + 1, oe);
            c->r[d] = (uint32_t)sum;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        }
        case 10: { // addc
            uint64_t sum = (uint64_t)ra + rb;
            c->ca = (uint8_t)(sum >> 32);
            ref_add_ov(c, (int64_t)(int32_t)ra + (int64_t)(int32_t)rb, oe);
            c->r[d] = (uint32_t)sum;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        }
        case 40: // subf
            ref_add_ov(c, (int64_t)(int32_t)(~ra) + (int64_t)(int32_t)rb + 1, oe);
            c->r[d] = rb - ra;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        case 104: // neg
            ref_add_ov(c, -(int64_t)(int32_t)ra, oe);
            c->r[d] = 0u - ra;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        case 136: { // subfe
            uint8_t cin = c->ca;
            uint64_t sum = (uint64_t)(~ra) + rb + cin;
            c->ca = (uint8_t)(sum >> 32);
            ref_add_ov(c, (int64_t)(int32_t)(~ra) + (int64_t)(int32_t)rb + cin, oe);
            c->r[d] = (uint32_t)sum;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        }
        case 138: { // adde
            uint8_t cin = c->ca;
            uint64_t sum = (uint64_t)ra + rb + cin;
            c->ca = (uint8_t)(sum >> 32);
            ref_add_ov(c, (int64_t)(int32_t)ra + (int64_t)(int32_t)rb + cin, oe);
            c->r[d] = (uint32_t)sum;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        }
        case 200: { // subfze
            uint8_t cin = c->ca;
            uint64_t sum = (uint64_t)(~ra) + cin;
            c->ca = (uint8_t)(sum >> 32);
            ref_add_ov(c, (int64_t)(int32_t)(~ra) + cin, oe);
            c->r[d] = (uint32_t)sum;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        }
        case 202: { // addze
            uint8_t cin = c->ca;
            uint64_t sum = (uint64_t)ra + cin;
            c->ca = (uint8_t)(sum >> 32);
            ref_add_ov(c, (int64_t)(int32_t)ra + cin, oe);
            c->r[d] = (uint32_t)sum;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        }
        case 232: { // subfme
            uint8_t cin = c->ca;
            uint64_t sum = (uint64_t)(~ra) + 0xFFFFFFFFull + cin;
            c->ca = (uint8_t)(sum >> 32);
            ref_add_ov(c, (int64_t)(int32_t)(~ra) - 1 + cin, oe);
            c->r[d] = (uint32_t)sum;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        }
        case 234: { // addme
            uint8_t cin = c->ca;
            uint64_t sum = (uint64_t)ra + 0xFFFFFFFFull + cin;
            c->ca = (uint8_t)(sum >> 32);
            ref_add_ov(c, (int64_t)(int32_t)ra - 1 + cin, oe);
            c->r[d] = (uint32_t)sum;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        }
        case 235: // mullw
            ref_add_ov(c, (int64_t)(int32_t)ra * (int64_t)(int32_t)rb, oe);
            c->r[d] = ra * rb;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        case 266: // add
            ref_add_ov(c, (int64_t)(int32_t)ra + (int64_t)(int32_t)rb, oe);
            c->r[d] = ra + rb;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        case 459: // divwu
            if (oe) {
                c->ov = (rb == 0u);
                c->so = (uint8_t)(c->so | c->ov);
            }
            c->r[d] = rb ? (ra / rb) : 0u;
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        case 491: { // divw
            int bad = (rb == 0u) || (ra == 0x80000000u && rb == 0xFFFFFFFFu);
            if (oe) {
                c->ov = (uint8_t)bad;
                c->so = (uint8_t)(c->so | c->ov);
            }
            c->r[d] = bad ? 0u : (uint32_t)((int32_t)ra / (int32_t)rb);
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        }
        default: break;
        }

        uint32_t ea = (a ? ra : 0u) + rb, at = ref_map(c, ea);
        switch (xo) {
        case 0: c->cr[crf] = ref_cmp_signed((int32_t)ra, (int32_t)rb, c->so); return next_pc;
        case 4: // tw
            if (ref_trap(d, ra, rb)) cpu->trap = pc;
            return next_pc;
        case 11:
            c->r[d] = (uint32_t)(((uint64_t)ra * (uint64_t)rb) >> 32);
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        case 19: { // mfcr
            uint32_t v = 0;
            for (int i = 0; i < 8; i++) v |= ((uint32_t)(c->cr[i] & 15u)) << (28 - 4 * i);
            c->r[d] = v;
            return next_pc;
        }
        case 20: // lwarx
            cpu->res_valid = 1;
            cpu->res_addr = at;
            cpu->res_value = ref_r32(mem, at);
            c->r[d] = cpu->res_value;
            return next_pc;
        case 23: c->r[d] = ref_r32(mem, at); return next_pc;
        case 55:
            c->r[d] = ref_r32(mem, at);
            c->r[a] = ea;
            return next_pc;
        case 24: // slw
            c->r[a] = (rb & 32u) ? 0u : (rs << (rb & 31u));
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 26: { // cntlzw
            uint32_t n = 0;
            for (uint32_t mask = 0x80000000u; mask && !(rs & mask); mask >>= 1) n++;
            c->r[a] = n;
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        }
        case 28:
            c->r[a] = rs & rb;
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 32: c->cr[crf] = ref_cmp_unsigned(ra, rb, c->so); return next_pc;
        case 60:
            c->r[a] = rs & ~rb;
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 75:
            c->r[d] = (uint32_t)(((int64_t)(int32_t)ra * (int64_t)(int32_t)rb) >> 32);
            if (rc) ref_record_cr0(c, c->r[d]);
            return next_pc;
        case 87: c->r[d] = ref_r8(mem, at); return next_pc;
        case 119:
            c->r[d] = ref_r8(mem, at);
            c->r[a] = ea;
            return next_pc;
        case 124:
            c->r[a] = ~(rs | rb);
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 144: { // mtcrf
            uint32_t crm = (word >> 12) & 0xFFu;
            for (int i = 0; i < 8; i++) {
                if (crm & (0x80u >> i)) c->cr[i] = (uint8_t)((rs >> (28 - 4 * i)) & 15u);
            }
            return next_pc;
        }
        case 150: { // stwcx.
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
            return next_pc;
        }
        case 151: ref_store(mem, at, rs, 4); return next_pc;
        case 183:
            ref_store(mem, at, rs, 4);
            c->r[a] = ea;
            return next_pc;
        case 215: ref_store(mem, at, (uint8_t)rs, 1); return next_pc;
        case 247:
            ref_store(mem, at, (uint8_t)rs, 1);
            c->r[a] = ea;
            return next_pc;
        case 279: c->r[d] = ref_r16(mem, at); return next_pc;
        case 311:
            c->r[d] = ref_r16(mem, at);
            c->r[a] = ea;
            return next_pc;
        case 284:
            c->r[a] = ~(rs ^ rb);
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 316:
            c->r[a] = rs ^ rb;
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 339: { // mfspr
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
            else {
                fprintf(stderr, "ref: unhandled mfspr %u\n", spr);
                abort();
            }
            return next_pc;
        }
        case 343: c->r[d] = (uint32_t)(int32_t)(int16_t)ref_r16(mem, at); return next_pc;
        case 375:
            c->r[d] = (uint32_t)(int32_t)(int16_t)ref_r16(mem, at);
            c->r[a] = ea;
            return next_pc;
        case 407: ref_store(mem, at, (uint16_t)rs, 2); return next_pc;
        case 439:
            ref_store(mem, at, (uint16_t)rs, 2);
            c->r[a] = ea;
            return next_pc;
        case 412:
            c->r[a] = rs | ~rb;
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 444:
            c->r[a] = rs | rb;
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 467: { // mtspr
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
            else {
                fprintf(stderr, "ref: unhandled mtspr %u\n", spr);
                abort();
            }
            return next_pc;
        }
        case 476:
            c->r[a] = ~(rs & rb);
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 512: // mcrxr
            c->cr[crf] = (uint8_t)((c->so << 3) | (c->ov << 2) | (c->ca << 1));
            c->so = c->ov = c->ca = 0;
            return next_pc;
        case 534: c->r[d] = ref_r32_le(mem, at); return next_pc;
        case 535: c->f[d] = c->p1[d] = ref_single_to_double(ref_r32(mem, at)); return next_pc;
        case 567:
            c->f[d] = c->p1[d] = ref_single_to_double(ref_r32(mem, at));
            c->r[a] = ea;
            return next_pc;
        case 536: // srw
            c->r[a] = (rb & 32u) ? 0u : (rs >> (rb & 31u));
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 597: { // lswi
            uint32_t base = a ? ref_map(c, ra) : 0u;
            uint32_t count = b ? b : 32u;
            uint32_t reg = d;
            for (uint32_t i = 0; i < count; i++) {
                uint32_t shift = 24u - 8u * (i & 3u);
                if ((i & 3u) == 0u) c->r[reg] = 0u;
                c->r[reg] |= (uint32_t)ref_r8(mem, base + i) << shift;
                if ((i & 3u) == 3u) reg = (reg + 1u) & 31u;
            }
            return next_pc;
        }
        case 371: { // mftb, mftbu
            uint64_t time = ppc_timebase();
            c->r[d] = (a | (b << 5)) == 269u ? (uint32_t)(time >> 32) : (uint32_t)time;
            return next_pc;
        }
        case 54:
        case 86:
        case 246:
        case 278:
        case 470:
        case 982: return next_pc; // cache hints
        case 598:
        case 854: return next_pc; // sync, eieio
        case 599: c->f[d] = ref_bits_f64(ref_r64(mem, at)); return next_pc;
        case 631:
            c->f[d] = ref_bits_f64(ref_r64(mem, at));
            c->r[a] = ea;
            return next_pc;
        case 662: ref_store(mem, at, __builtin_bswap32(rs), 4); return next_pc;
        case 663: ref_store(mem, at, ref_double_to_single_stfs(c->f[d]), 4); return next_pc;
        case 695:
            ref_store(mem, at, ref_double_to_single_stfs(c->f[d]), 4);
            c->r[a] = ea;
            return next_pc;
        case 725: { // stswi
            uint32_t base = a ? ref_map(c, ra) : 0u;
            uint32_t count = b ? b : 32u;
            uint32_t reg = d;
            for (uint32_t i = 0; i < count; i++) {
                ref_store(mem, base + i, (uint8_t)(c->r[reg] >> (24u - 8u * (i & 3u))), 1);
                if ((i & 3u) == 3u) reg = (reg + 1u) & 31u;
            }
            return next_pc;
        }
        case 727: ref_store(mem, at, ref_f64_bits(c->f[d]), 8); return next_pc;
        case 759:
            ref_store(mem, at, ref_f64_bits(c->f[d]), 8);
            c->r[a] = ea;
            return next_pc;
        case 790: c->r[d] = ref_r16_le(mem, at); return next_pc;
        case 792:
        case 824: { // sraw, srawi
            uint32_t n = (xo == 792) ? (rb & 63u) : b;
            int32_t s = (int32_t)rs;
            if (n == 0u) {
                c->ca = 0;
                c->r[a] = rs;
            } else if (n > 31u) {
                c->ca = (s < 0) ? 1u : 0u;
                c->r[a] = (s < 0) ? 0xFFFFFFFFu : 0u;
            } else {
                uint32_t dropped = rs & ((1u << n) - 1u);
                c->ca = (s < 0 && dropped != 0u) ? 1u : 0u;
                c->r[a] = (uint32_t)(s >> n);
            }
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        }
        case 918: ref_store(mem, at, __builtin_bswap16((uint16_t)rs), 2); return next_pc;
        case 922:
            c->r[a] = (uint32_t)(int32_t)(int16_t)rs;
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 954:
            c->r[a] = (uint32_t)(int32_t)(int8_t)rs;
            if (rc) ref_record_cr0(c, c->r[a]);
            return next_pc;
        case 983: ref_store(mem, at, (uint32_t)ref_f64_bits(c->f[d]), 4); return next_pc;
        case 1014: { // dcbz
            uint32_t line = at & ~31u;
            for (uint32_t i = 0; i < 32u; i++) ref_w8(mem, line + i, 0);
            return next_pc;
        }
        default: break;
        }
        break;
    }
    case 32:
    case 33:
    case 34:
    case 35:
    case 36:
    case 37:
    case 38:
    case 39:
    case 40:
    case 41:
    case 42:
    case 43:
    case 44:
    case 45:
    case 46:
    case 47: {
        uint32_t ea = (a ? c->r[a] : 0u) + simm, at = a == 1u ? ea : ref_map(c, ea);
        if (op == 46) {
            for (uint32_t reg = d; reg < 32u; reg++) c->r[reg] = ref_r32(mem, at + 4u * (reg - d));
            return next_pc;
        }
        if (op == 47) {
            for (uint32_t reg = d; reg < 32u; reg++) ref_store(mem, at + 4u * (reg - d), c->r[reg], 4);
            return next_pc;
        }
        switch (op & ~1u) {
        case 32: c->r[d] = ref_r32(mem, at); break;
        case 34: c->r[d] = ref_r8(mem, at); break;
        case 36: ref_store(mem, at, c->r[d], 4); break;
        case 38: ref_store(mem, at, (uint8_t)c->r[d], 1); break;
        case 40: c->r[d] = ref_r16(mem, at); break;
        case 42: c->r[d] = (uint32_t)(int32_t)(int16_t)ref_r16(mem, at); break;
        case 44: ref_store(mem, at, (uint16_t)c->r[d], 2); break;
        default: abort();
        }
        if (op & 1u) c->r[a] = ea;
        return next_pc;
    }
    case 48:
    case 49:
    case 50:
    case 51:
    case 52:
    case 53:
    case 54:
    case 55: {
        uint32_t ea = (a ? c->r[a] : 0u) + simm, at = a == 1u ? ea : ref_map(c, ea);
        switch (op & ~1u) {
        case 48: c->f[d] = c->p1[d] = ref_single_to_double(ref_r32(mem, at)); break;
        case 50: c->f[d] = ref_bits_f64(ref_r64(mem, at)); break;
        case 52: ref_store(mem, at, ref_double_to_single_stfs(c->f[d]), 4); break;
        case 54: ref_store(mem, at, ref_f64_bits(c->f[d]), 8); break;
        default: abort();
        }
        if (op & 1u) c->r[a] = ea;
        return next_pc;
    }
    case 56:
    case 57:
    case 60:
    case 61: { // psq_l, psq_lu, psq_st, psq_stu
        uint32_t w = (word >> 15) & 1u;
        uint32_t i = (word >> 12) & 7u;
        uint32_t disp = ref_sext(word & 0xFFFu, 12);
        uint32_t ea = (a ? c->r[a] : 0u) + disp;
        uint32_t cur = a == 1u ? ea : ref_map(c, ea);
        uint32_t gqr = c->gqr[i];
        if (op < 60u) {
            uint32_t type = (gqr >> 16) & 7u;
            int32_t scale = (int32_t)ref_sext((gqr >> 24) & 63u, 6);
            c->f[d] = ref_psq_load_elem(mem, &cur, type, scale);
            c->p1[d] = w ? 1.0 : ref_psq_load_elem(mem, &cur, type, scale);
        } else {
            uint32_t type = gqr & 7u;
            int32_t scale = (int32_t)ref_sext((gqr >> 8) & 63u, 6);
            ref_psq_store_elem(mem, &cur, type, scale, c->f[d]);
            if (!w) ref_psq_store_elem(mem, &cur, type, scale, c->p1[d]);
        }
        if (op & 1u) c->r[a] = ea;
        return next_pc;
    }
    case 59:
    case 63: { // Floating-point & FPSCR
        int single = (op == 59u);
        uint32_t xo5 = xo & 31u;
        if (xo5 == 18 || xo5 == 20 || xo5 == 21 || xo5 == 22 || xo5 == 25 || (single && xo5 == 24) ||
            (!single && xo5 == 26) || (xo5 >= 28 && xo5 <= 31)) {
            if (xo5 == 18 && c->f[b] == 0.0 && isfinite(c->f[a]) && c->f[a] != 0.0 && !(c->fpscr & 0x04000000u))
                ref_set_fpscr(c, c->fpscr | 0x84000000u);
            double res = ref_fp_binop((int)xo5, c->f[a], c->f[b], c->f[cc], c->fpscr, single);
            c->f[d] = res;
            if (single) c->p1[d] = res;
            if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
            return next_pc;
        }
        if (!single) {
            if (xo5 == 23) {
                c->f[d] = (c->f[a] >= 0.0) ? c->f[cc] : c->f[b];
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            }
            switch (xo) {
            case 0:
            case 32:
                c->cr[crf] = ref_fcmp(c->f[a], c->f[b]);
                c->fpscr = (c->fpscr & ~0xF000u) | (c->cr[crf] << 12);
                return next_pc;
            case 12: // frsp
                c->f[d] = c->p1[d] = ref_round_single(c->f[b], c->fpscr);
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            case 14: // fctiw
                c->f[d] = ref_fcti(c->f[b], c->fpscr, 0);
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            case 15: // fctiwz
                c->f[d] = ref_fcti(c->f[b], c->fpscr, 1);
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            case 38: { // mtfsb1
                uint32_t bit = 0x80000000u >> d;
                uint32_t v = c->fpscr;
                if ((bit & 0x9FF80700u) && !(v & bit)) v |= 0x80000000u;
                ref_set_fpscr(c, v | bit);
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            }
            case 40:
                c->f[d] = -c->f[b];
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            case 64: { // mcrfs
                uint32_t src = (word >> 18) & 7u;
                uint32_t shift = 28u - 4u * src;
                c->cr[crf] = (uint8_t)((c->fpscr >> shift) & 15u);
                uint32_t clear = 0x9FF80700u & (0xFu << shift);
                ref_set_fpscr(c, c->fpscr & ~clear);
                return next_pc;
            }
            case 70: { // mtfsb0
                uint32_t bit = 0x80000000u >> d;
                ref_set_fpscr(c, c->fpscr & ~bit);
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            }
            case 72:
                c->f[d] = c->f[b];
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            case 134: { // mtfsfi
                uint32_t shift = 28u - 4u * crf;
                uint32_t imm = (word >> 12) & 15u;
                ref_set_fpscr(c, (c->fpscr & ~(0xFu << shift)) | (imm << shift));
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            }
            case 136:
                c->f[d] = -fabs(c->f[b]);
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            case 264:
                c->f[d] = fabs(c->f[b]);
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            case 583: // mffs
                c->f[d] = ref_bits_f64(0xFFF8000000000000ull | c->fpscr);
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            case 711: { // mtfsf
                uint32_t fm = (word >> 17) & 0xFFu;
                uint32_t mask = 0u;
                for (unsigned f = 0; f < 8u; f++) {
                    if (fm & (1u << f)) mask |= 0xFu << (4u * f);
                }
                uint32_t src = (uint32_t)ref_f64_bits(c->f[b]);
                ref_set_fpscr(c, (c->fpscr & ~mask) | (src & mask));
                if (rc) c->cr[1] = (uint8_t)(c->fpscr >> 28);
                return next_pc;
            }
            default: break;
            }
        }
        break;
    }
    default: break;
    }
    fprintf(stderr, "ref: unhandled PPC word 0x%08X (op=%u xo=%u) at pc=0x%08X\n", word, op, xo, pc);
    abort();
}

static void ref_run_program(RefCpu *cpu, RefCpu **peers, unsigned peer_count, uint8_t *mem, uint32_t base,
                            uint32_t entry, const uint32_t *words, uint32_t count) {
    uint32_t pc = entry;
    for (unsigned step = 0; step < 4000; step++) {
        if (pc == SENTINEL_LR || cpu->trap) return;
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
