// IOSU's ARM CPU state, shared with the generated LLVM IR.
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

// IOSU's one address space, which the generated code has as a constant. On Windows it sits 1 TiB
// higher, as the guest's do (recomp.mk).
#ifdef _WIN32
#define IOS_MEM_BASE 0x10800000000ull
#else
#define IOS_MEM_BASE 0x800000000ull
#endif
#define IMEM(addr) ((uint8_t *)(IOS_MEM_BASE + (uint32_t)(addr)))

static inline uint32_t ild32(uint32_t a) {
    uint32_t v;
    memcpy(&v, IMEM(a), 4);
    return __builtin_bswap32(v);
}
static inline void ist32(uint32_t a, uint32_t v) {
    v = __builtin_bswap32(v);
    memcpy(IMEM(a), &v, 4);
}

// The host's side (iosu.cpp).
void ios_syscall(ARMContext *c, uint32_t number);
// Calls the function at `target`, Thumb when bit 0 is set.
void arm_call(ARMContext *c, uint32_t target);
__attribute__((noreturn, cold)) void arm_unsupported(ARMContext *c, uint32_t addr, uint32_t word);
__attribute__((noreturn, cold)) void arm_bad_branch(ARMContext *c, uint32_t addr, uint32_t target);

#ifdef __cplusplus
}
#endif
