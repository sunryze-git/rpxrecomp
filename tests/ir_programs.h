// Recompiled programs and their machine code, to run beside the reference interpreter.
#pragma once
#define REF_MEM_MASK 0xFFFFFFFFu
#include "ppc_reference.h"

struct Program {
    ppc_func_t *fn;
    uint32_t entry;
    const uint32_t *words;
    uint32_t count;
    // Whether it was recompiled for memory that is not plain: the gather pipe and the per-core words.
    bool special;
};

// The two sides of a comparison: the recompiled program and the interpreter.
enum { RECOMPILED, REFERENCE, SIDES };
static unsigned side;
static uint8_t *memory[SIDES];

static void map_sides() {
    memory[RECOMPILED] = map_guest_memory();
    memory[REFERENCE] = map_memory(nullptr);
}

// Runs the program on the current side, from and to `c`.
static void run_program(const Program &program, PPCContext &c) {
    c.lr = SENTINEL_LR;
    if (side == RECOMPILED) {
        ppc_apply_rounding(c.fpscr);
        program.fn(&c);
        ppc_apply_rounding(0);
        return;
    }
    RefCpu ref = {};
    ref.ctx = c;
    RefCpu *peers[] = {&ref};
    ref_run_program(&ref, peers, 1, memory[side], program.entry, program.entry, program.words, program.count);
    c = ref.ctx;
}

struct Gathered {
    uint32_t ea, value, size;
};
static Gathered gathered[SIDES][256];
static unsigned gathers[SIDES];
extern "C" void ppc_gather_store(uint32_t ea, uint64_t value, unsigned size) {
    if (gathers[side] == 256) abort();
    gathered[side][gathers[side]++] = {ea,
                                       size == 2   ? (uint16_t)value
                                       : size == 1 ? (uint8_t)value
                                                   : (uint32_t)value,
                                       size};
}

static uint32_t random_state = 1;
static uint32_t next() {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    return random_state ^= random_state << 5;
}
