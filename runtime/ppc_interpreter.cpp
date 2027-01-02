// Runs the PowerPC code a title generates in its code generation area, such as the Internet
// Browser's JavaScript JIT. That code does not exist when the title is recompiled, so it has no
// function to look up. Everything it calls outside the area is still the recompiled function.
//
// Covers the user-mode integer, floating-point, load/store and branch instructions, with the
// results of src/ppc.rs. Paired singles and the GQRs stop with ppc_unsupported.
#include "runtime.h"

namespace {

constexpr uint32_t kBlr = 0x4E800020;

struct Insn {
    uint32_t word;
    uint32_t op() const { return word >> 26; }
    uint32_t d() const { return (word >> 21) & 31; }
    uint32_t a() const { return (word >> 16) & 31; }
    uint32_t b() const { return (word >> 11) & 31; }
    uint32_t c() const { return (word >> 6) & 31; }
    uint32_t xo() const { return (word >> 1) & 0x3FF; }
    uint32_t crf() const { return (word >> 23) & 7; }
    uint32_t spr() const { return a() | b() << 5; }
    uint32_t uimm() const { return word & 0xFFFF; }
    uint32_t simm() const { return uint32_t(int16_t(word)); }
    bool rc() const { return word & 1; }
};

// The bits mb to me, counted from the most significant, wrapping when mb is past me.
uint32_t rotate_mask(uint32_t mb, uint32_t me) {
    uint32_t bits = (0xFFFFFFFFu >> mb) ^ (me == 31 ? 0 : 0xFFFFFFFFu >> (me + 1));
    return mb <= me ? bits : ~bits;
}

bool cr_bit(const PPCContext *c, uint32_t bit) { return c->cr[bit >> 2] >> (3 - (bit & 3)) & 1; }

void record_cr0(PPCContext *c, uint32_t value) { c->cr[0] = cmps_(value, 0) | c->so; }

bool cr_op(PPCContext *c, Insn i) {
    const bool x = cr_bit(c, i.a()), y = cr_bit(c, i.b());
    bool result;
    switch (i.xo()) {
    case 0: c->cr[i.crf()] = c->cr[i.a() >> 2]; return true;
    case 33: result = !(x || y); break;
    case 129: result = x && !y; break;
    case 150: ppc_isync(); return true;
    case 193: result = x != y; break;
    case 225: result = !(x && y); break;
    case 257: result = x && y; break;
    case 289: result = x == y; break;
    case 417: result = x || !y; break;
    case 449: result = x || y; break;
    default: return false;
    }
    uint8_t &field = c->cr[i.d() >> 2], bit = 8 >> (i.d() & 3);
    field = result ? field | bit : field & ~bit;
    return true;
}

// Opcodes 32 to 55, and the indexed forms given as the opcode with the same access.
bool memory_op(PPCContext *c, uint32_t op, uint32_t d, uint32_t a, uint32_t address) {
    const uint32_t ea = ppc_ea(c, address);
    uint32_t &r = c->r[d];
    switch (op) {
    case 32:
    case 33: r = ld32(ea); break;
    case 34:
    case 35: r = ld8(ea); break;
    case 36:
    case 37: st32(ea, r); break;
    case 38:
    case 39: st8(ea, r); break;
    case 40:
    case 41: r = ld16(ea); break;
    case 42:
    case 43: r = uint32_t(int16_t(ld16(ea))); break;
    case 44:
    case 45: st16(ea, r); break;
    case 46:
        for (uint32_t n = d; n < 32; n++) c->r[n] = ld32(ea + 4 * (n - d));
        return true;
    case 47:
        for (uint32_t n = d; n < 32; n++) st32(ea + 4 * (n - d), c->r[n]);
        return true;
    case 48:
    case 49: c->f[d] = c->p1[d] = ldf32(ea); break;
    case 50:
    case 51: c->f[d] = ldf64(ea); break;
    case 52:
    case 53: stf32(ea, c->f[d]); break;
    case 54:
    case 55: stf64(ea, c->f[d]); break;
    default: return false;
    }
    if (op & 1) c->r[a] = address;
    return true;
}

// The XO forms: bit 0x200 of the extended opcode also records overflow.
bool arithmetic_op(PPCContext *c, Insn i) {
    const uint32_t a = c->r[i.a()], b = c->r[i.b()];
    const uint8_t carry = c->ca;
    uint32_t result;
    bool overflow;
    switch (i.xo() & 0x1FF) {
    case 8:
        result = subfc_(&c->ca, a, b);
        overflow = add_overflow_(~a, b, 1);
        break;
    case 10:
        result = addc_(&c->ca, a, b);
        overflow = add_overflow_(a, b, 0);
        break;
    case 40:
        result = b - a;
        overflow = add_overflow_(~a, b, 1);
        break;
    case 104:
        result = 0u - a;
        overflow = a == 0x80000000u;
        break;
    case 136:
        result = adde_(&c->ca, ~a, b);
        overflow = add_overflow_(~a, b, carry);
        break;
    case 138:
        result = adde_(&c->ca, a, b);
        overflow = add_overflow_(a, b, carry);
        break;
    case 200:
        result = adde_(&c->ca, ~a, 0);
        overflow = add_overflow_(~a, 0, carry);
        break;
    case 202:
        result = adde_(&c->ca, a, 0);
        overflow = add_overflow_(a, 0, carry);
        break;
    case 232:
        result = adde_(&c->ca, ~a, UINT32_MAX);
        overflow = add_overflow_(~a, UINT32_MAX, carry);
        break;
    case 234:
        result = adde_(&c->ca, a, UINT32_MAX);
        overflow = add_overflow_(a, UINT32_MAX, carry);
        break;
    case 235:
        result = a * b;
        overflow = word_overflow_(int64_t(int32_t(a)) * int32_t(b));
        break;
    case 266:
        result = a + b;
        overflow = add_overflow_(a, b, 0);
        break;
    case 459:
        result = divwu_(a, b);
        overflow = b == 0;
        break;
    case 491:
        result = divw_(a, b);
        overflow = b == 0 || (a == 0x80000000u && b == UINT32_MAX);
        break;
    default: return false;
    }
    if (i.xo() & 0x200) {
        c->ov = overflow;
        c->so |= c->ov;
    }
    c->r[i.d()] = result;
    if (i.rc()) record_cr0(c, result);
    return true;
}

bool move_spr(PPCContext *c, uint32_t &r, uint32_t spr, bool to) {
    switch (spr) {
    case 1:
        if (!to) r = mfxer_(c, c->so, c->ca);
        else {
            c->so = r >> 31;
            c->ca = r >> 29 & 1;
            mtxer_(c, r);
        }
        return true;
    case 8: (to ? c->lr : r) = to ? r : c->lr; return true;
    case 9: (to ? c->ctr : r) = to ? r : c->ctr; return true;
    default: return false;
    }
}

bool extended_op(PPCContext *c, Insn i, uint32_t pc) {
    if (arithmetic_op(c, i)) return true;
    uint32_t &d = c->r[i.d()], &a = c->r[i.a()];
    const uint32_t s = d, b = c->r[i.b()], address = (i.a() ? a : 0) + b;
    auto memory = [&](uint32_t op) { return memory_op(c, op, i.d(), i.a(), address); };
    auto store = [&](uint32_t &target, uint32_t value) {
        target = value;
        if (i.rc()) record_cr0(c, value);
        return true;
    };
    switch (i.xo()) {
    case 0: c->cr[i.crf()] = cmps_(a, b) | c->so; return true;
    case 4:
        if (tw_(i.d(), a, b)) ppc_trap(c, pc);
        return true;
    case 11: return store(d, uint32_t(uint64_t(a) * b >> 32));
    case 19: d = mfcr_(c->cr[0], c->cr[1], c->cr[2], c->cr[3], c->cr[4], c->cr[5], c->cr[6], c->cr[7]); return true;
    case 20: d = lwarx_(c, ppc_ea(c, address)); return true;
    case 23: return memory(32);
    case 24: return store(a, slw_(s, b));
    case 26: return store(a, cntlzw_(s));
    case 28: return store(a, s & b);
    case 32: c->cr[i.crf()] = cmpl_(a, b) | c->so; return true;
    case 54:
    case 86:
    case 246:
    case 278:
    case 470:
    case 982: return true; // cache hints and flushes
    case 55: return memory(33);
    case 60: return store(a, s & ~b);
    case 75: return store(d, uint32_t(int64_t(int32_t(a)) * int32_t(b) >> 32));
    case 87: return memory(34);
    case 119: return memory(35);
    case 124: return store(a, ~(s | b));
    case 144:
        for (uint32_t field = 0; field < 8; field++)
            if (i.word >> 12 & 0x80 >> field) c->cr[field] = s >> (28 - 4 * field) & 15;
        return true;
    case 150: c->cr[0] = (stwcx_(c, ppc_ea(c, address), s) ? 2 : 0) | c->so; return true;
    case 151: return memory(36);
    case 183: return memory(37);
    case 215: return memory(38);
    case 247: return memory(39);
    case 279: return memory(40);
    case 284: return store(a, ~(s ^ b));
    case 311: return memory(41);
    case 316: return store(a, s ^ b);
    case 339: return move_spr(c, d, i.spr(), false);
    case 343: return memory(42);
    case 371: // mftb, mftbu
        if (i.spr() != 268 && i.spr() != 269) return false;
        d = uint32_t(ppc_timebase() >> (i.spr() == 268 ? 0 : 32));
        return true;
    case 375: return memory(43);
    case 407: return memory(44);
    case 412: return store(a, s | ~b);
    case 439: return memory(45);
    case 444: return store(a, s | b);
    case 467: return move_spr(c, d, i.spr(), true);
    case 476: return store(a, ~(s & b));
    case 512:
        c->cr[i.crf()] = c->so << 3 | c->ov << 2 | c->ca << 1;
        c->so = c->ov = c->ca = 0;
        return true;
    case 534: d = __builtin_bswap32(ld32(ppc_ea(c, address))); return true;
    case 535: return memory(48);
    case 536: return store(a, srw_(s, b));
    case 567: return memory(49);
    case 597: lswi_(c, i.d(), i.a() ? ppc_ea(c, a) : 0, i.b()); return true;
    case 598: ppc_sync(); return true;
    case 854: ppc_eieio(); return true;
    case 599: return memory(50);
    case 631: return memory(51);
    case 662: st32(ppc_ea(c, address), __builtin_bswap32(s)); return true;
    case 663: return memory(52);
    case 695: return memory(53);
    case 725: stswi_(c, i.d(), i.a() ? ppc_ea(c, a) : 0, i.b()); return true;
    case 727: return memory(54);
    case 759: return memory(55);
    case 790: d = __builtin_bswap16(ld16(ppc_ea(c, address))); return true;
    case 792: return store(a, sraw_(&c->ca, s, b));
    case 824: return store(a, sraw_(&c->ca, s, i.b()));
    case 918: st16(ppc_ea(c, address), __builtin_bswap16(uint16_t(s))); return true;
    case 922: return store(a, uint32_t(int16_t(s)));
    case 954: return store(a, uint32_t(int8_t(s)));
    case 983: st32(ppc_ea(c, address), uint32_t(f64_bits(c->f[i.d()]))); return true;
    case 1014: dcbz_(ppc_ea(c, address)); return true;
    default: return false;
    }
}

// fres and frsqrte, which ignore FPSCR[RN] as the translator's do. The volatile values keep the arithmetic
// between the changes of the host's mode.
double estimate(const PPCContext *c, double b, bool root, bool single) {
    const bool directed = c->fpscr & 3;
    if (directed) ppc_apply_rounding(c->fpscr & ~3u);
    const volatile double operand = b;
    const double exact = 1.0 / (root ? sqrt(operand) : operand);
    const volatile double result = single ? double(float(exact)) : exact;
    if (directed) ppc_apply_rounding(c->fpscr);
    return result;
}

// fmadds and its relatives round a * m + b to a single once, and negate after that. Rounding to a double first goes
// wrong if that lands halfway between two singles, or where a single has fewer bits. Then the double that the
// result lies next to and whose last bit is odd keeps what the second rounding has to know.
float fused_single(const PPCContext *c, double a, double m, double b) {
    const volatile double x = a, y = m, z = b;
    const double nearby = ppc_fma_(x, y, z);
    const bool halfway = (f64_bits(nearby) & 0x1FFFFFFF) == 0x10000000;
    if (!halfway && !(nearby != 0 && fabs(nearby) <= 0x1p-126)) return float(nearby);
    ppc_apply_rounding((c->fpscr & ~3u) | 3);
    const volatile double below = ppc_fma_(x, y, z);
    ppc_apply_rounding((c->fpscr & ~3u) | 2);
    const volatile double above = ppc_fma_(x, y, z);
    ppc_apply_rounding(c->fpscr);
    const volatile double kept = below == above ? nearby : f64_bits(below) & 1 ? below : above;
    return float(kept);
}

bool float_op(PPCContext *c, Insn i) {
    const double a = c->f[i.a()], b = c->f[i.b()], m = c->f[i.c()];
    const bool single = i.op() == 59;
    double &d = c->f[i.d()];
    bool arithmetic = true;
    double result = 0;
    if (single && (i.xo() & 31) >= 28) {
        const float sum = fused_single(c, a, m, i.xo() & 1 ? b : -b);
        d = c->p1[i.d()] = i.xo() & 2 ? -sum : sum;
        if (i.rc()) c->cr[1] = c->fpscr >> 28;
        return true;
    }
    switch (i.xo() & 31) {
    case 18: result = fdiv_(c, a, b); break;
    case 20: result = a - b; break;
    case 21: result = a + b; break;
    case 22: result = sqrt(b); break;
    case 24:
        result = estimate(c, b, false, true);
        arithmetic = single;
        break;
    case 25: result = a * m; break;
    case 28: result = ppc_fma_(a, m, -b); break;
    case 29: result = ppc_fma_(a, m, b); break;
    case 30: result = -ppc_fma_(a, m, -b); break;
    case 31: result = -ppc_fma_(a, m, b); break;
    default: arithmetic = false;
    }
    if (arithmetic) {
        if (single) d = c->p1[i.d()] = double(float(result));
        else d = result;
    } else if (single) {
        return false;
    } else {
        switch (i.xo()) {
        case 0:
        case 32: c->cr[i.crf()] = scalar_fcmp_(c, a, b); break;
        case 12: d = c->p1[i.d()] = double(float(b)); break;
        case 14: d = fctiw_(b); break;
        case 15: d = fctiwz_(b); break;
        case 38: mtfsb1_(c, 0x80000000u >> i.d()); break;
        case 40: d = -b; break;
        case 64: {
            const uint32_t shift = 28 - 4 * (i.a() >> 2);
            c->cr[i.crf()] = c->fpscr >> shift & 15;
            mtfpscr_(c, c->fpscr & ~(FPSCR_EXCEPTIONS & 15u << shift));
            break;
        }
        case 70: mtfpscr_(c, c->fpscr & ~(0x80000000u >> i.d())); break;
        case 72: d = b; break;
        case 134: {
            const uint32_t shift = 28 - 4 * i.crf();
            mtfpscr_(c, (c->fpscr & ~(15u << shift)) | (i.word >> 12 & 15) << shift);
            break;
        }
        case 136: d = -fabs(b); break;
        case 264: d = fabs(b); break;
        case 583: d = bits_f64(0xFFF8000000000000ull | c->fpscr); break;
        case 711: {
            uint32_t mask = 0;
            for (uint32_t field = 0; field < 8; field++)
                if (i.word >> 17 & 1u << field) mask |= 15u << (4 * field);
            mtfpscr_(c, (c->fpscr & ~mask) | (uint32_t(f64_bits(b)) & mask));
            break;
        }
        default:
            if ((i.xo() & 31) == 23) d = a >= 0.0 ? m : b;
            else if ((i.xo() & 31) == 26) d = estimate(c, b, true, false);
            else return false;
        }
    }
    if (i.rc()) c->cr[1] = c->fpscr >> 28;
    return true;
}

// Every instruction but the branches. Returns false for one that is not supported.
bool execute(PPCContext *c, Insn i, uint32_t pc) {
    uint32_t &d = c->r[i.d()], &a = c->r[i.a()];
    const uint32_t base = i.a() ? a : 0, high = i.uimm() << 16;
    auto rotate = [&](uint32_t count, uint32_t keep) {
        const uint32_t mask = rotate_mask(i.c(), i.word >> 1 & 31);
        a = (rotl32(d, count) & mask) | (keep & ~mask);
        if (i.rc()) record_cr0(c, a);
        return true;
    };
    switch (i.op()) {
    case 3:
        if (tw_(i.d(), a, i.simm())) ppc_trap(c, pc);
        return true;
    case 7: d = a * i.simm(); return true;
    case 8: d = subfc_(&c->ca, a, i.simm()); return true;
    case 10: c->cr[i.crf()] = cmpl_(a, i.uimm()) | c->so; return true;
    case 11: c->cr[i.crf()] = cmps_(a, i.simm()) | c->so; return true;
    case 12: d = addc_(&c->ca, a, i.simm()); return true;
    case 13: record_cr0(c, d = addc_(&c->ca, a, i.simm())); return true;
    case 14: d = base + i.simm(); return true;
    case 15: d = base + high; return true;
    case 17: ppc_syscall(c, pc); return true;
    case 19: return cr_op(c, i);
    case 20: return rotate(i.b(), a);
    case 21: return rotate(i.b(), 0);
    case 23: return rotate(c->r[i.b()], 0);
    case 24: a = d | i.uimm(); return true;
    case 25: a = d | high; return true;
    case 26: a = d ^ i.uimm(); return true;
    case 27: a = d ^ high; return true;
    case 28: record_cr0(c, a = d & i.uimm()); return true;
    case 29: record_cr0(c, a = d & high); return true;
    case 31: return extended_op(c, i, pc);
    case 59:
    case 63: return float_op(c, i);
    default: return memory_op(c, i.op(), i.d(), i.a(), base + i.simm());
    }
}

bool condition_holds(PPCContext *c, uint32_t bo, uint32_t bi) {
    const bool counted = bo & 4 || (--c->ctr == 0) == !!(bo & 2);
    return counted && (bo & 0x10 || cr_bit(c, bi) == !!(bo & 8));
}

// Whether the guest code at both addresses is the same straight run of instructions up to a blr,
// so that continuing at either has the same effect.
bool same_exit(uint32_t x, uint32_t y) {
    constexpr uint32_t kLimit = 64;
    if ((x | y) & 3 || !mapped_memory(x, kLimit * 4) || !mapped_memory(y, kLimit * 4)) return false;
    for (uint32_t n = 0; n < kLimit; n++) {
        const Insn i{ld32(x + 4 * n)};
        if (i.word != ld32(y + 4 * n)) return false;
        if (i.word == kBlr) return true;
        if (i.op() == 16 || i.op() == 18 || (i.op() == 19 && (i.xo() == 16 || i.xo() == 528))) return false;
    }
    return false;
}

} // namespace

// The recompiled caller has set LR and waits for its callee's host function to return, which is when
// guest code goes on at that LR. A recompiled function called from here may have changed the LR it
// returns to, as a JIT's runtime calls do to continue at an exception handler, so its LR says where to
// go on.
//
// A jump out of the area to code other than the caller's is interpreted as well. WebKit leaves the
// JIT for an exception nobody caught through a copy of the epilogue that follows the caller's call.
// Interpreting it would pop the caller's guest frame while its host function is still live, so
// where the two copies are the same code, this returns to run the caller's.
void ppc_interpret(PPCContext *c, uint32_t pc, uint32_t area, uint32_t area_size) {
    const uint32_t caller = c->lr & ~3u, stack = c->r[1];
    for (;;) {
        const Insn i{ld32(pc)};
        const uint32_t next = pc + 4;
        uint32_t target;
        bool taken = true;
        if (i.op() == 18) {
            target = (i.word & 2 ? 0 : pc) + (uint32_t(int32_t(i.word << 6) >> 6) & ~3u);
        } else if (i.op() == 16) {
            target = (i.word & 2 ? 0 : pc) + (i.simm() & ~3u);
            taken = condition_holds(c, i.d(), i.a());
        } else if (i.op() == 19 && (i.xo() == 16 || i.xo() == 528)) {
            taken = condition_holds(c, i.d(), i.a());
            target = (i.xo() == 16 ? c->lr : c->ctr) & ~3u;
        } else {
            if (!execute(c, i, pc)) ppc_unsupported(c, pc, i.word);
            pc = next;
            continue;
        }
        const bool link = i.word & 1;
        if (link) c->lr = next;
        if (!taken) {
            pc = next;
            continue;
        }
        if (link && target - area >= area_size) {
            ppc_lookup(target)(c);
            target = c->lr & ~3u;
        } else if (target <= pc) {
            ppc_barrier();
            if (ppc_attention(c)) ppc_interrupt(c, target);
        }
        // A frame within the area can leave through the same epilogue, and code called back from the area
        // has its caller there, so both are the caller's return only at its stack pointer.
        const bool outside = target - area >= area_size;
        if (target == caller ? outside || c->r[1] == stack : outside && c->r[1] == stack && same_exit(target, caller))
            return;
        if (outside && c->r[1] > stack)
            fatal("generated code at %08X returns to %08X, past its caller at %08X", pc, target, caller);
        pc = target;
    }
}
