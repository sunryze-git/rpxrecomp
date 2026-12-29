// The recompiled PowerPC cases that ppc_diff_gen writes, for the reference interpreter.
#pragma once
#include "ir_host.h"

#define DIFF_MEM_SIZE 0x10000u

enum {
    DIFF_FLAG_NONE       = 0,
    DIFF_FLAG_FP_ARITH   = 1u << 0, // Any NaN matches any NaN for FP arithmetic results.
    DIFF_FLAG_FP_EXACT   = 1u << 1, // Require exact 64-bit FPR bit equality (including NaNs).
    DIFF_FLAG_MEM        = 1u << 2, // Uses guest memory buffer.
    DIFF_FLAG_SETJMP     = 1u << 3, // Multi-function guest setjmp/longjmp program.
    DIFF_FLAG_FPSCR_LOOP = 1u << 4, // Multi-instruction rounding-mode loop.
    DIFF_FLAG_PSQ        = 1u << 5, // Quantized paired-single load/store (sweeps GQR).
    DIFF_FLAG_SINGLE_IN  = 1u << 6, // Use single-precision-representable FPR inputs.
};

struct DiffCase {
    const char *name;
    const char *family;
    ppc_func_t *fn;
    uint32_t entry;
    uint32_t base;
    const uint32_t *words;
    uint32_t word_count;
    uint32_t flags;
};

extern const DiffCase g_diff_cases[];
extern const uint32_t g_diff_case_count;
// Single instructions on several contexts, for lwarx and stwcx. interleaving checks.
extern const DiffCase g_diff_lwarx, g_diff_stwcx, g_diff_stw;
