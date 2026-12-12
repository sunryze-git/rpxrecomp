// Shared declarations between the generated recompiled PPC cases and the reference interpreter.
#pragma once
#include <stdint.h>

#define DIFF_MEM_SIZE 0x10000u
extern uint8_t g_recomp_mem[DIFF_MEM_SIZE];

#include "ppc.h"

enum {
    DIFF_FLAG_NONE       = 0,
    DIFF_FLAG_FP_ARITH   = 1u << 0, // Any NaN matches any NaN for FP arithmetic results.
    DIFF_FLAG_FP_EXACT   = 1u << 1, // Require exact 64-bit FPR bit equality (including NaNs).
    DIFF_FLAG_MEM        = 1u << 2, // Uses guest memory buffer.
    DIFF_FLAG_RESERVE    = 1u << 3, // Single-context lwarx/stwcx sequence.
    DIFF_FLAG_SETJMP     = 1u << 4, // Multi-function guest setjmp/longjmp program.
    DIFF_FLAG_FPSCR_LOOP = 1u << 5, // Multi-instruction rounding-mode loop.
    DIFF_FLAG_PSQ        = 1u << 6, // Quantized paired-single load/store (sweeps GQR).
    DIFF_FLAG_SINGLE_IN  = 1u << 7, // Use single-precision-representable FPR inputs.
};

typedef struct {
    const char *name;
    const char *family;
    ppc_func_t *fn;
    uint32_t entry;
    uint32_t base;
    const uint32_t *words;
    uint32_t word_count;
    uint32_t flags;
} DiffCase;

extern const DiffCase g_diff_cases[];
extern const uint32_t g_diff_case_count;

// Standalone recompiled helpers for multi-context lwarx/stwcx interleaving checks.
extern ppc_func_t *const g_diff_lwarx_fn;
extern ppc_func_t *const g_diff_stwcx_fn;
extern ppc_func_t *const g_diff_stw_fn;
extern const uint32_t g_diff_lwarx_words[];
extern const uint32_t g_diff_stwcx_words[];
extern const uint32_t g_diff_stw_words[];
extern const uint32_t g_diff_lwarx_entry;
extern const uint32_t g_diff_stwcx_entry;
extern const uint32_t g_diff_stw_entry;
