// Guest CPU state and the helpers that recompiled code is written in.
#pragma once
#include <fenv.h>
#include <math.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(__x86_64__)
#include <xmmintrin.h>
#endif
#ifdef __linux__
#include <sched.h>
#endif

#ifdef _WIN32
// A null frame makes longjmp restore the registers without an SEH unwind, as _longjmp does on Linux.
// intrin.h declares _setjmp again, so it comes first.
#include <intrin.h>
#define _setjmp(buf) _setjmp((buf), NULL)
#define _longjmp longjmp
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t r1, lr;
    jmp_buf *point;
    void *frame;
} PPCGuestJump;
#define PPC_INLINE_JUMPS 64
typedef struct {
    PPCGuestJump entries[PPC_INLINE_JUMPS], *extra;
    size_t count, capacity;
} PPCJumpRecords;

typedef struct {
    PPCJumpRecords jumps;
    const char *host_function;
} PPCFiberState;

typedef struct PPCContext {
    uint32_t r[32];
    double f[32];  // paired-single slot 0, also the scalar value
    double p1[32]; // paired-single slot 1
    uint32_t lr, ctr, pc;
    uint32_t gqr[8];
    uint32_t fpscr;
    uint32_t core;
    uint32_t reserve_addr, reserve_value;
    uint8_t cr[8]; // per field: LT=8 GT=4 EQ=2 SO=1
    uint8_t so, ov, ca, xer_count;
    // Set by the kernel stand-in, from other host threads, while an interrupt is pending on the
    // core this context runs on (rpxrecomp --coreinit all).
    uint8_t attention;
    // The granule's store-conditional count when lwarx_ took the reservation. It sits in what was
    // tail padding, so the size and every other offset stay as they were.
    uint32_t reserve_version;
    PPCFiberState *fiber;
} PPCContext;

// Bundles and the host runtime are built apart and share this layout: changing it needs an ABI bump.
#ifdef __cplusplus
#define PPC_LAYOUT(condition) static_assert(condition, #condition)
#else
#define PPC_LAYOUT(condition) _Static_assert(condition, #condition)
#endif
PPC_LAYOUT(sizeof(PPCContext) == 0x2D8);
PPC_LAYOUT(offsetof(PPCContext, f) == 0x080);
PPC_LAYOUT(offsetof(PPCContext, p1) == 0x180);
PPC_LAYOUT(offsetof(PPCContext, lr) == 0x280);
PPC_LAYOUT(offsetof(PPCContext, gqr) == 0x28C);
PPC_LAYOUT(offsetof(PPCContext, fpscr) == 0x2AC);
PPC_LAYOUT(offsetof(PPCContext, core) == 0x2B0);
PPC_LAYOUT(offsetof(PPCContext, cr) == 0x2BC);
PPC_LAYOUT(offsetof(PPCContext, attention) == 0x2C8);
PPC_LAYOUT(offsetof(PPCContext, reserve_version) == 0x2CC);
PPC_LAYOUT(offsetof(PPCContext, fiber) == 0x2D0);

// A fiber can return on a different pthread. Its continuation uses the SysV ABI,
// independent of libc's thread-specific jump buffers. Keep jmp_buf storage for
// the pthread path and standalone bundles. The caller reapplies guest FPSCR.
#if defined(__linux__) && defined(__x86_64__)
#define PPC_FIBERS 1
PPC_LAYOUT(sizeof(jmp_buf) >= 70);

__attribute__((naked, noinline, returns_twice, unused)) static int ppc_fiber_save(jmp_buf *point) {
    __asm__("mov %rbx,0(%rdi); mov %rbp,8(%rdi); mov %r12,16(%rdi); mov %r13,24(%rdi);"
            "mov %r14,32(%rdi); mov %r15,40(%rdi); lea 8(%rsp),%rax; mov %rax,48(%rdi);"
            "mov (%rsp),%rax; mov %rax,56(%rdi); stmxcsr 64(%rdi); fnstcw 68(%rdi); xor %eax,%eax; ret");
}
__attribute__((naked, noinline, noreturn, unused)) static void ppc_fiber_restore(jmp_buf *point) {
    __asm__("mov 0(%rdi),%rbx; mov 8(%rdi),%rbp; mov 16(%rdi),%r12; mov 24(%rdi),%r13;"
            "mov 32(%rdi),%r14; mov 40(%rdi),%r15; mov 48(%rdi),%rsp; mov $1,%eax; jmp *56(%rdi)");
}
#define ppc_setjmp(c, buf) ((c)->fiber ? ppc_fiber_save(&(buf)) : _setjmp(buf))
#else
#define ppc_setjmp(c, buf) _setjmp(buf)
#endif
#undef PPC_LAYOUT

typedef void ppc_func_t(PPCContext *c);

// The per-core area: the kernel maps a page of its own at the top of the address space on each
// core, and coreinit reaches its words (0xFFFFFFE0 the current thread, 0xFFFFFFE4 the interrupt
// enable) with absolute addresses. Core n's copy of 0xFFFFFFxx is at PPC_CORE_AREA + n * 0x100.
#define PPC_CORE_AREA 0xFFFFFC00u
static inline uint32_t ppc_core_ea(const PPCContext *c, uint32_t ea) {
    return PPC_CORE_AREA + (c->core & 3) * 0x100u + (ea & 0xFFu);
}
// An address computed from registers reaches the same words.
static inline uint32_t ppc_ea(const PPCContext *c, uint32_t ea) {
    return __builtin_expect(ea >= 0xFFFFFF00u, 0) ? ppc_core_ea(c, ea) : ea;
}

// Where generated code expects its process's 4 GiB guest address space.
#define PPC_DEFAULT_MEM_BASE 0x100000000ull
#define TAIL __attribute__((musttail)) return

__attribute__((cold)) ppc_func_t *ppc_lookup_slow(uint32_t addr);
uint64_t ppc_timebase(void);
__attribute__((noreturn, cold)) void ppc_trap(PPCContext *c, uint32_t addr);
void ppc_syscall(PPCContext *c, uint32_t addr);
// A call to OSSaveContext (rpxrecomp --coreinit all) is emitted as
// `if (!ppc_setjmp(c, ppc_jb)) { ppc_save_point(c, &ppc_jb, ppc_scope.frame); call; }`: loading the
// context it saves returns from that ppc_setjmp, in the caller's frame. Once that frame is gone,
// the save point is dropped (ppc_unwound).
void ppc_save_point(PPCContext *c, jmp_buf *point, uintptr_t frame);
// The host frames below the address `below` have returned or were jumped over.
void ppc_unwound(uintptr_t below);
// With all of coreinit, each loop back-edge at `addr` is emitted as
// `if (ppc_attention(c)) { store registers; ppc_interrupt(c, addr); load registers; }`. The host
// takes the interrupt there when coreinit has interrupts enabled, and loading the interrupted
// context returns from ppc_interrupt.
static inline int ppc_attention(const PPCContext *c) {
    return __builtin_expect(__atomic_load_n(&c->attention, __ATOMIC_RELAXED), 0);
}
__attribute__((cold)) void ppc_interrupt(PPCContext *c, uint32_t addr);
__attribute__((noreturn, cold)) void ppc_unsupported(PPCContext *c, uint32_t addr, uint32_t word);
__attribute__((noreturn, cold)) void ppc_bad_branch(PPCContext *c, uint32_t addr, uint32_t target);

#ifdef __cplusplus
// The runtime acts on the calling thread's process (runtime.h): its guest memory and code.
extern __thread uint8_t *ppc_mem;
__attribute__((noreturn, cold)) void ppc_no_process(const char *caller);
static inline uint8_t *ppc_guest_mem(const char *caller) {
    uint8_t *mem = ppc_mem;
    if (__builtin_expect(mem == NULL, 0)) ppc_no_process(caller);
    return mem;
}
#define MEM(addr) (ppc_guest_mem(__func__) + (uint32_t)(addr))
ppc_func_t *ppc_lookup(uint32_t addr);
#else
// Generated code: the base is a constant of the build.
#ifndef PPC_MEM_BASE
#define PPC_MEM_BASE PPC_DEFAULT_MEM_BASE
#endif
#define MEM(addr) ((uint8_t *)(PPC_MEM_BASE + (uint32_t)(addr)))

// The bundle's own code table (recomp_tables.c), filled in by the runtime through recomp_bundle.
extern __attribute__((visibility("hidden"))) ppc_func_t **ppc_code_table;
extern __attribute__((visibility("hidden"))) uint32_t ppc_code_base, ppc_code_size;

static inline ppc_func_t *ppc_lookup(uint32_t addr) {
    uint32_t offset = addr - ppc_code_base;
    if (offset < ppc_code_size) {
        ppc_func_t *fn = ppc_code_table[offset >> 2];
        if (fn) return fn;
    }
    return ppc_lookup_slow(addr);
}

// Guest setjmp and longjmp. A call to a function the translator recognises as
// setjmp is emitted as
// `if (!ppc_setjmp(c, ppc_jb_A)) { ppc_guest_setjmp(c, &ppc_jb_A, __builtin_frame_address(0)); call; }`,
// and each return from a function that loads r1 from memory as
// `ppc_guest_return(c, lr, r1); return;`, with the LR and r1 the function was entered with. Its
// tail transfers become calls followed by the same check.
// Returning anywhere else is a longjmp: ppc_guest_longjmp resumes the host frame of the setjmp
// that saved this LR and r1, as that setjmp's second return.
//
// A function with such a jump buffer declares a PPCJumpScope with the cleanup ppc_scope_end, so
// that no record of its frame outlives it. longjmp skips cleanups: a jump that pops frames drops
// their records itself.
typedef struct {
    PPCContext *c;
    uintptr_t frame;
} PPCJumpScope;
__attribute__((visibility("hidden"))) void ppc_scope_end(const PPCJumpScope *scope);
// Drops the records of the frames below `below`, for the runtime when it pops them (recomp_bundle).
__attribute__((visibility("hidden"))) void ppc_forget_jumps(PPCContext *c, uintptr_t below);
__attribute__((visibility("hidden"))) void ppc_guest_setjmp(PPCContext *c, jmp_buf *point, void *frame);
__attribute__((visibility("hidden"), cold)) void ppc_guest_longjmp(PPCContext *c);
__attribute__((visibility("hidden"))) int ppc_guest_invoke(PPCContext *c, ppc_func_t *fn, uint32_t pad);
static inline void ppc_guest_return(PPCContext *c, uint32_t lr, uint32_t r1) {
    if (__builtin_expect(c->lr != lr || c->r[1] != r1, 0)) ppc_guest_longjmp(c);
}

// Store-conditional counts per 32-byte reservation granule, hashed (lwarx_ and stwcx_).
#define PPC_RESERVE_SLOTS 4096u
extern __attribute__((visibility("hidden"))) uint32_t ppc_reserve_versions[PPC_RESERVE_SLOTS];
#endif

static inline uint8_t ld8(uint32_t ea) { return *MEM(ea); }
static inline uint16_t ld16(uint32_t ea) { uint16_t v; memcpy(&v, MEM(ea), 2); return __builtin_bswap16(v); }
static inline uint32_t ld32(uint32_t ea) { uint32_t v; memcpy(&v, MEM(ea), 4); return __builtin_bswap32(v); }
static inline uint64_t ld64(uint32_t ea) { uint64_t v; memcpy(&v, MEM(ea), 8); return __builtin_bswap64(v); }
#ifdef PPC_GATHER_PIPE
uint32_t ppc_read_pipe_status(uint32_t core);
static inline uint32_t ppc_gather_status(uint32_t core) { return ppc_read_pipe_status(core); }
void ppc_gather_store(uint32_t ea, uint64_t value, unsigned size);
#define PPC_GATHER(ea, value, size) do {                           \
    if (__builtin_expect((ea) - 0xFC2A0000u < 0x60000u, 0)) {      \
        ppc_gather_store((ea), (value), (size));                   \
        return;                                                   \
    }                                                             \
} while (0)
#else
static inline uint32_t ppc_gather_status(uint32_t core) { (void)core; return 0; }
#define PPC_GATHER(ea, value, size) ((void)0)
#endif

static inline void st8(uint32_t ea, uint32_t v) { PPC_GATHER(ea, v, 1); *MEM(ea) = (uint8_t)v; }
static inline void st16(uint32_t ea, uint32_t v) { PPC_GATHER(ea, v, 2); uint16_t x = __builtin_bswap16((uint16_t)v); memcpy(MEM(ea), &x, 2); }
static inline void st32(uint32_t ea, uint32_t v) { PPC_GATHER(ea, v, 4); v = __builtin_bswap32(v); memcpy(MEM(ea), &v, 4); }
static inline void st64(uint32_t ea, uint64_t v) { PPC_GATHER(ea, v, 8); v = __builtin_bswap64(v); memcpy(MEM(ea), &v, 8); }
#undef PPC_GATHER

// A compiler barrier. Recompiled code has one at every backward branch, so a loop that waits for
// another guest thread to write memory reads it again on each pass.
static inline void ppc_barrier(void) { __asm__ volatile("" ::: "memory"); }

// The guest's cores are host threads, so its barriers must order the host's memory accesses too.
static inline void ppc_sync(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
// eieio also keeps a device register's store ahead of a later load, and some registers are plain memory here.
static inline void ppc_eieio(void) { ppc_sync(); }
// After a load and a branch on it, isync keeps later accesses behind the load.
static inline void ppc_isync(void) { __atomic_thread_fence(__ATOMIC_ACQUIRE); }

// Let a descheduled lock holder run without changing guest scheduling or its reservation.
static inline void ppc_spin_wait(void) {
#ifdef __linux__
    sched_yield();
#endif
}

static inline uint64_t f64_bits(double v) { uint64_t b; memcpy(&b, &v, 8); return b; }
static inline double bits_f64(uint64_t b) { double v; memcpy(&v, &b, 8); return v; }
// Single to double as lfs does it, which keeps a signalling NaN signalling (PEM appendix D.6). The
// host conversion is exact for everything else.
// The rare paths stay out of line to keep the code of each load and store small.
static inline __attribute__((noinline, cold)) double f32_load_nan_(uint32_t b) {
    return bits_f64((uint64_t)(b & 0x80000000u) << 32 | 0x7FF0000000000000ull | (uint64_t)(b & 0x7FFFFFu) << 29);
}
#if defined(__aarch64__)
// FPCR.FZ flushes a denormal single on conversion, so it is widened by integer arithmetic.
static inline __attribute__((noinline, cold)) double f32_load_denormal_(uint32_t b) {
    double v = (double)(b & 0x7FFFFFu) * 0x1p-149;
    return (b & 0x80000000u) ? -v : v;
}
#endif
static inline double f32_load_(uint32_t b) {
#if defined(__aarch64__)
    if (__builtin_expect((b & 0x7FFFFFFFu) - 1u < 0x007FFFFFu, 0)) return f32_load_denormal_(b);
#endif
    float f;
    memcpy(&f, &b, 4);
    double v = f;
    return __builtin_expect(v != v, 0) ? f32_load_nan_(b) : v;
}
// Double to single as stfs does it (750CL table 2-44): the bits are cut, not rounded, a value below
// the single normal range is denormalized by shifting, and a double denormal stores zero.
static inline __attribute__((noinline, cold)) uint32_t f32_store_cut_(double v) {
    uint64_t x = f64_bits(v);
    uint32_t exp = (uint32_t)(x >> 52) & 0x7FF, sign = (uint32_t)(x >> 32) & 0x80000000u;
    if (exp > 896) return ((uint32_t)(x >> 32) & 0xC0000000u) | ((uint32_t)(x >> 29) & 0x3FFFFFFFu);
    if (exp == 0) return sign;
    uint32_t shift = 926 - exp;
    return sign | (shift < 64 ? (uint32_t)(((x & 0xFFFFFFFFFFFFFull) | 1ull << 52) >> shift) : 0);
}
// A value a single holds exactly converts the same way in any rounding mode.
static inline uint32_t f32_store_(double v) {
    float f = (float)v;
    if (__builtin_expect((double)f != v, 0)) return f32_store_cut_(v);
    uint32_t b;
    memcpy(&b, &f, 4);
    return b;
}
static inline double ldf32(uint32_t ea) { return f32_load_(ld32(ea)); }
static inline double ldf64(uint32_t ea) { return bits_f64(ld64(ea)); }
static inline void stf32(uint32_t ea, double v) { st32(ea, f32_store_(v)); }
static inline void stf64(uint32_t ea, double v) { st64(ea, f64_bits(v)); }

static inline uint32_t rotl32(uint32_t v, uint32_t n) { n &= 31; return (v << n) | (v >> ((32 - n) & 31)); }
static inline uint32_t cntlzw_(uint32_t v) { return v ? (uint32_t)__builtin_clz(v) : 32; }
static inline uint32_t slw_(uint32_t v, uint32_t n) { return n & 32 ? 0 : v << (n & 31); }
static inline uint32_t srw_(uint32_t v, uint32_t n) { return n & 32 ? 0 : v >> (n & 31); }
static inline uint32_t divwu_(uint32_t a, uint32_t b) { return b ? a / b : 0; }
static inline uint32_t divw_(uint32_t a, uint32_t b) {
    if (b == 0 || (a == 0x80000000u && b == 0xFFFFFFFFu)) return 0;
    return (uint32_t)((int32_t)a / (int32_t)b);
}
// Recompiled functions keep the registers they use in locals, so the carry is passed by address.
static inline uint32_t sraw_(uint8_t *ca, uint32_t v, uint32_t n) {
    n &= 63;
    int32_t s = (int32_t)v;
    if (n > 31) { *ca = s < 0; return (uint32_t)(s >> 31); }
    *ca = s < 0 && (v & ((1u << n) - 1)) != 0;
    return (uint32_t)(s >> n);
}
static inline uint32_t addc_(uint8_t *ca, uint32_t a, uint32_t b) { uint32_t r = a + b; *ca = r < a; return r; }
static inline uint32_t adde_(uint8_t *ca, uint32_t a, uint32_t b) {
    uint64_t r = (uint64_t)a + b + *ca;
    *ca = (uint8_t)(r >> 32);
    return (uint32_t)r;
}
// b - a, with the carry PowerPC defines for subtract-from.
static inline uint32_t subfc_(uint8_t *ca, uint32_t a, uint32_t b) { *ca = b >= a; return b - a; }
static inline int word_overflow_(int64_t value) { return value < INT32_MIN || value > INT32_MAX; }
static inline int add_overflow_(uint32_t a, uint32_t b, uint8_t carry) {
    return word_overflow_((int64_t)(int32_t)a + (int32_t)b + carry);
}

// Condition field values without the summary overflow bit: LT=8 GT=4 EQ=2.
static inline uint8_t cmps_(uint32_t a, uint32_t b) {
    return (int32_t)a < (int32_t)b ? 8 : (int32_t)a > (int32_t)b ? 4 : 2;
}
static inline uint8_t cmpl_(uint32_t a, uint32_t b) { return a < b ? 8 : a > b ? 4 : 2; }
static inline uint8_t fcmp_(double a, double b) { return a < b ? 8 : a > b ? 4 : a == b ? 2 : 1; }
static inline uint8_t scalar_fcmp_(PPCContext *c, double a, double b) {
    uint8_t fpcc = fcmp_(a, b);
    c->fpscr = (c->fpscr & ~0x0000F000u) | (fpcc << 12);
    return fpcc;
}
static inline uint32_t mfcr_(uint8_t cr0, uint8_t cr1, uint8_t cr2, uint8_t cr3, uint8_t cr4, uint8_t cr5,
                             uint8_t cr6, uint8_t cr7) {
    return (uint32_t)cr0 << 28 | (uint32_t)cr1 << 24 | (uint32_t)cr2 << 20 | (uint32_t)cr3 << 16 |
           (uint32_t)cr4 << 12 | (uint32_t)cr5 << 8 | (uint32_t)cr6 << 4 | cr7;
}
// The summary overflow and carry are locals; the overflow bit and byte count stay in the context.
static inline uint32_t mfxer_(PPCContext *c, uint8_t so, uint8_t ca) {
    return ((uint32_t)so << 31) | ((uint32_t)c->ov << 30) | ((uint32_t)ca << 29) | c->xer_count;
}
static inline void mtxer_(PPCContext *c, uint32_t v) {
    c->ov = (v >> 30) & 1;
    c->xer_count = v & 0x7F;
}
static inline int tw_(uint32_t to, uint32_t a, uint32_t b) {
    return ((to & 16) && (int32_t)a < (int32_t)b) || ((to & 8) && (int32_t)a > (int32_t)b) ||
           ((to & 4) && a == b) || ((to & 2) && a < b) || ((to & 1) && a > b);
}

static inline void lswi_(PPCContext *c, uint32_t reg, uint32_t ea, uint32_t count) {
    if (count == 0) count = 32;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t shift = 24 - 8 * (i & 3);
        if ((i & 3) == 0) c->r[reg] = 0;
        c->r[reg] |= (uint32_t)ld8(ea + i) << shift;
        if ((i & 3) == 3) reg = (reg + 1) & 31;
    }
}
static inline void stswi_(PPCContext *c, uint32_t reg, uint32_t ea, uint32_t count) {
    if (count == 0) count = 32;
    for (uint32_t i = 0; i < count; i++) {
        st8(ea + i, c->r[reg] >> (24 - 8 * (i & 3)));
        if ((i & 3) == 3) reg = (reg + 1) & 31;
    }
}
#ifndef __cplusplus
// A reservation holds while the word keeps the value lwarx read and no store conditional to its
// granule has claimed the granule since. Another core's store conditional cancels it as on the 750CL,
// so lock-free A-B-A sequences fail; another core's plain store is seen only through the value.
static inline uint32_t *reserve_slot_(uint32_t ea) {
    return &ppc_reserve_versions[(ea >> 5) & (PPC_RESERVE_SLOTS - 1)];
}
static inline uint32_t lwarx_(PPCContext *c, uint32_t ea) {
    c->reserve_addr = ea;
    c->reserve_version = __atomic_load_n(reserve_slot_(ea), __ATOMIC_ACQUIRE);
    c->reserve_value = __atomic_load_n((uint32_t *)MEM(ea), __ATOMIC_ACQUIRE);
    return __builtin_bswap32(c->reserve_value);
}
// Returns whether the store happened. Read the granule version before touching MEM(ea) so
// cancelled reservations bail out without stealing the word's cache line, and advance the version
// only when the store succeeds (avoiding an odd-version claim CAS that livelocks contended ARM64
// spinlocks).
static inline int stwcx_(PPCContext *c, uint32_t ea, uint32_t v) {
    uint32_t version = c->reserve_version, expected = c->reserve_value;
    int stored = 0;
    if (c->reserve_addr == ea && !(version & 1) &&
        __atomic_load_n(reserve_slot_(ea), __ATOMIC_ACQUIRE) == version) {
        stored = __atomic_compare_exchange_n((uint32_t *)MEM(ea), &expected, __builtin_bswap32(v), 0,
                                             __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        if (stored) __atomic_fetch_add(reserve_slot_(ea), 2, __ATOMIC_RELEASE);
    }
    c->reserve_addr = 0xFFFFFFFFu;
    return stored;
}
#endif
static inline void dcbz_(uint32_t ea) { memset(MEM(ea & ~31u), 0, 32); }

// FPSCR exception bits (FX, OX, UX, ZX, XX and the VX causes) and the invalid-operation causes VX
// summarizes.
#define FPSCR_EXCEPTIONS 0x9FF80700u
#define FPSCR_VX_CAUSES 0x01F80700u

#define FPSCR_NI 4u

// Restore both modes on a context switch. NI flushes underflowing results to signed zero.
static inline void ppc_apply_rounding(uint32_t fpscr) {
#if defined(__x86_64__)
    static const int modes[4] = {FE_TONEAREST, FE_TOWARDZERO, FE_UPWARD, FE_DOWNWARD};
    fesetround(modes[fpscr & 3]);
    _MM_SET_FLUSH_ZERO_MODE((fpscr & FPSCR_NI) ? _MM_FLUSH_ZERO_ON : _MM_FLUSH_ZERO_OFF);
#elif defined(__aarch64__)
    // Set RMode and FZ. Clear DN so arithmetic propagates NaN payloads, and AH/FIZ
    // so the caller cannot change how FZ treats denormal inputs on newer cores.
    static const uint64_t rmode[4] = {0ull << 22, 3ull << 22, 1ull << 22, 2ull << 22};
    uint64_t fpcr;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr));
    uint64_t next = (fpcr & ~((15ull << 22) | 3ull)) | rmode[fpscr & 3] | ((fpscr & FPSCR_NI) ? 1ull << 24 : 0);
    if (next != fpcr) __asm__ volatile("msr fpcr, %0" : : "r"(next) : "memory");
#else
#error "ppc_apply_rounding needs a flush-to-zero path for this architecture"
#endif
}

__attribute__((noreturn)) static inline void ppc_jump(PPCContext *c, jmp_buf *point) {
#ifdef PPC_FIBERS
    if (c->fiber) {
        __asm__ volatile("ldmxcsr 64(%0); fldcw 68(%0)" : : "r"(point) : "memory");
        ppc_apply_rounding(c->fpscr);
        ppc_fiber_restore(point);
    }
#endif
    _longjmp(*point, 1);
}

// A write by mtfsf, mtfsfi, mtfsb0, mtfsb1 or mcrfs. FEX and VX follow the other bits, since these
// instructions cannot set them. RN and NI changes affect subsequent host arithmetic. The
// compiler assumes one mode throughout, so the barrier keeps it from reusing a result computed in
// the old mode; the translator stores and reloads the registers it keeps in locals around it.
static inline void mtfpscr_(PPCContext *c, uint32_t v) {
    v &= ~0x60000000u;
    if (v & FPSCR_VX_CAUSES) v |= 0x20000000u;
    // VX, OX, UX, ZX and XX line up with their enables VE, OE, UE, ZE and XE.
    if ((v >> 25) & (v >> 3) & 0x1F) v |= 0x40000000u;
    if ((v ^ c->fpscr) & (FPSCR_NI | 3)) {
        ppc_apply_rounding(v);
        __asm__ volatile("" : : "r"(c) : "memory");
    }
    c->fpscr = v;
}
// Setting an exception bit that was clear sets FX as well.
static inline void mtfsb1_(PPCContext *c, uint32_t bit) {
    uint32_t v = c->fpscr;
    if (bit & FPSCR_EXCEPTIONS & ~v) v |= 0x80000000u;
    mtfpscr_(c, v | bit);
}

static inline double fdiv_(PPCContext *c, double a, double b) {
    if (b == 0.0 && a != 0.0 && isfinite(a)) mtfsb1_(c, 0x04000000u); // ZX
    return a / b;
}

// ARM64 Clang can fold -fma into FNMADD even with -frounding-math. PowerPC
// rounds the fused result before negating it, including for a following fneg.
#if defined(__aarch64__) && defined(__clang__)
static inline double ppc_fma_(double a, double b, double c) {
    double result = fma(a, b, c);
    __asm__("" : "+w"(result));
    return result;
}
#else
#define ppc_fma_ fma
#endif

static inline double fcti_(double v, int truncate) {
    int32_t r;
    if (v != v || v <= -2147483648.0) r = INT32_MIN;
    else if (v >= 2147483647.0) r = INT32_MAX;
    else r = (int32_t)(truncate ? v : nearbyint(v));
    return bits_f64(0xFFF8000000000000ull | (uint32_t)r);
}
static inline double fctiw_(double v) {
#if defined(__aarch64__)
    // FZ would turn a nonzero denormal into zero before nearbyint can round it
    // up to 1 or down to -1. A tiny normal of the same sign rounds identically.
    uint64_t bits = f64_bits(v);
    if (__builtin_expect((bits & 0x7FFFFFFFFFFFFFFFull) - 1 < 0x000FFFFFFFFFFFFFull, 0))
        v = bits_f64(bits | (1ull << 52));
#endif
    return fcti_(v, 0);
}
static inline double fctiwz_(double v) { return fcti_(v, 1); }

// Quantized loads and stores. The GQR selects the element type and a power-of-two scale.
// 2^e exactly, for the sign-extended 6-bit scale and its negation: a multiplication by it rounds
// the same real number as the division by 2^-e does.
static inline double psq_pow2_(int32_t e) { return bits_f64((uint64_t)(1023 + e) << 52); }
static inline int32_t psq_exponent_(uint32_t scale) { return (int32_t)(scale << 26) >> 26; }
// The integer types stay out of line: nearly all quantized accesses are floats.
static inline __attribute__((noinline, cold)) double psq_read_int_(uint32_t *ea, uint32_t type, uint32_t scale) {
    double v;
    switch (type) {
    case 4: v = ld8(*ea); *ea += 1; break;
    case 5: v = ld16(*ea); *ea += 2; break;
    case 6: v = (int8_t)ld8(*ea); *ea += 1; break;
    default: v = (int16_t)ld16(*ea); *ea += 2; break;
    }
    return v * psq_pow2_(-psq_exponent_(scale));
}
static inline __attribute__((noinline, cold)) void psq_write_int_(uint32_t *ea, uint32_t type, uint32_t scale, double v) {
    v *= psq_pow2_(psq_exponent_(scale));
    double low = type == 4 || type == 5 ? 0 : type == 6 ? -128 : -32768;
    double high = type == 4 ? 255 : type == 5 ? 65535 : type == 6 ? 127 : 32767;
    int32_t q = (int32_t)(v != v ? 0 : v < low ? low : v > high ? high : v);
    if (type == 4 || type == 6) { st8(*ea, (uint32_t)q); *ea += 1; }
    else { st16(*ea, (uint32_t)q); *ea += 2; }
}
// The single passes through unchanged, except that a denormal stores 0.0 (750CL, p. 108).
static inline uint32_t psq_single_(double v) {
    uint32_t exp = (uint32_t)(f64_bits(v) >> 52) & 0x7FF;
    return exp - 1 < 896 ? 0 : f32_store_(v);
}
static inline void psq_l_(double *ps0, double *ps1, uint32_t ea, uint32_t one, uint32_t gqr) {
    uint32_t type = (gqr >> 16) & 7, scale = (gqr >> 24) & 63;
    if (__builtin_expect(type < 4, 1)) {
        if (one) {
            *ps0 = ldf32(ea);
            *ps1 = 1.0;
        } else {
            uint64_t pair = ld64(ea);
            *ps0 = f32_load_((uint32_t)(pair >> 32));
            *ps1 = f32_load_((uint32_t)pair);
        }
        return;
    }
    *ps0 = psq_read_int_(&ea, type, scale);
    *ps1 = one ? 1.0 : psq_read_int_(&ea, type, scale);
}
// The two floats are separate 4-byte stores, as the gather pipe sees them.
static inline void psq_st_(double ps0, double ps1, uint32_t ea, uint32_t one, uint32_t gqr) {
    uint32_t type = gqr & 7, scale = (gqr >> 8) & 63;
    if (__builtin_expect(type < 4, 1)) {
        st32(ea, psq_single_(ps0));
        if (!one) st32(ea + 4, psq_single_(ps1));
        return;
    }
    psq_write_int_(&ea, type, scale, ps0);
    if (!one) psq_write_int_(&ea, type, scale, ps1);
}

#if !defined(__cplusplus) && defined(PPC_BUNDLE_STATE)
// Defined once per bundle, in recomp_tables.c.
#include <stdio.h>
#include <stdlib.h>
uint32_t ppc_reserve_versions[PPC_RESERVE_SLOTS];

// The guest setjmps whose host frames are live on this thread, oldest first. `frame` is the frame
// of the generated function that called setjmp; the stack grows down, so a smaller one is deeper.
static __thread PPCJumpRecords ppc_thread_records;
static PPCJumpRecords *ppc_records(PPCContext *c) {
    return c->fiber ? &c->fiber->jumps : &ppc_thread_records;
}

static PPCGuestJump *ppc_guest_jump_at(PPCJumpRecords *records, size_t i) {
    return i < PPC_INLINE_JUMPS ? &records->entries[i] : &records->extra[i - PPC_INLINE_JUMPS];
}

// Keeps the records from frames at or above `frame` other than `point`'s.
static void ppc_guest_jumps_keep(PPCJumpRecords *records, void *frame, jmp_buf *point) {
    size_t n = 0;
    for (size_t i = 0; i < records->count; i++) {
        PPCGuestJump *j = ppc_guest_jump_at(records, i);
        if ((uintptr_t)j->frame >= (uintptr_t)frame && j->point != point) *ppc_guest_jump_at(records, n++) = *j;
    }
    if (records->extra && n <= PPC_INLINE_JUMPS) {
        free(records->extra);
        records->extra = NULL;
        records->capacity = 0;
    }
    records->count = n;
}

// A frame deeper than this call's has returned, so its records go.
static void ppc_guest_record(PPCJumpRecords *records, uint32_t r1, uint32_t target, jmp_buf *point, void *frame) {
    ppc_guest_jumps_keep(records, frame, point);
    if (records->count == PPC_INLINE_JUMPS + records->capacity) {
        records->capacity = records->count;
        records->extra = realloc(records->extra, records->capacity * sizeof *records->extra);
        if (!records->extra) abort();
    }
    *ppc_guest_jump_at(records, records->count++) = (PPCGuestJump){r1, target, point, frame};
}

void ppc_forget_jumps(PPCContext *c, uintptr_t below) {
    ppc_guest_jumps_keep(ppc_records(c), (void *)below, NULL);
}

void ppc_scope_end(const PPCJumpScope *scope) {
    ppc_forget_jumps(scope->c, scope->frame + 1);
    ppc_unwound(scope->frame + 1);
}

void ppc_guest_setjmp(PPCContext *c, jmp_buf *point, void *frame) {
    PPCJumpRecords *records = ppc_records(c);
    ppc_guest_record(records, c->r[1], c->lr, point, frame);
}

// The guest unwinder returns to the landing pad with the protected call's stack pointer.
int ppc_guest_invoke(PPCContext *c, ppc_func_t *fn, uint32_t pad) {
    PPCJumpRecords *records = ppc_records(c);
    jmp_buf point;
    void *frame = __builtin_frame_address(0);
    if (ppc_setjmp(c, point)) {
        ppc_guest_jumps_keep(records, frame, &point);
        return 1;
    }
    ppc_guest_record(records, c->r[1], pad, &point, frame);
    fn(c);
    ppc_guest_jumps_keep(records, frame, &point);
    return 0;
}

// The context already holds what the guest longjmp restored; the setjmp site loads it.
void ppc_guest_longjmp(PPCContext *c) {
    PPCJumpRecords *records = ppc_records(c);
    void *here = __builtin_frame_address(0);
    for (size_t i = records->count; i-- > 0;) {
        PPCGuestJump j = *ppc_guest_jump_at(records, i);
        if (j.r1 == c->r[1] && j.lr == c->lr && (uintptr_t)j.frame > (uintptr_t)here) {
            ppc_guest_jumps_keep(records, j.frame, NULL);
            ppc_unwound((uintptr_t)j.frame);
            ppc_jump(c, j.point);
        }
    }
    static int warned;
    if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "rpxrecomp: a return to %08X with r1 %08X matches no live guest setjmp; it returns to "
                        "its C caller\n", c->lr, c->r[1]);
}
#endif

#ifdef __cplusplus
}
#endif
