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

// The registers at the recompiled side's last interrupt, and the address of its branch. Registers that are
// written before they are read again can hold anything.
static PPCContext interrupted;
static uint32_t interrupted_at;
static void take_interrupt(PPCContext *c, uint32_t pc) {
    c->attention = 0;
    interrupted = *c;
    interrupted_at = pc;
}

// Runs the program on the current side, from and to `c`. The interpreter goes on with the registers that the
// interrupt found, so it ends with others if a register that still mattered was not there.
static void run_program(const Program &program, PPCContext &c) {
    c.lr = SENTINEL_LR;
    if (side == RECOMPILED) {
        interrupted_at = 0;
        ppc_apply_rounding(c.fpscr);
        program.fn(&c);
        ppc_apply_rounding(0);
        return;
    }
    RefCpu ref = {};
    ref.ctx = c;
    RefCpu *peers[] = {&ref};
    const auto run = [&](uint32_t from, uint32_t until) {
        ref_run_program(&ref, peers, 1, memory[side], program.entry, from, program.words, program.count, until);
    };
    if (interrupted_at) {
        const uint32_t word = program.words[(interrupted_at - program.entry) / 4];
        // Only a branch that goes back takes an interrupt.
        uint32_t target = program.entry;
        do {
            run(target, interrupted_at);
            target = ref_step(&ref, peers, 1, memory[side], word, interrupted_at);
        } while (target > interrupted_at && !ref.trap);
        // What a call from the interrupt uses of them.
        for (unsigned i : {1, 2, 13})
            if (ref.ctx.r[i] != interrupted.r[i]) abort();
        ref.ctx = interrupted;
        run(target, SENTINEL_LR);
    } else {
        run(program.entry, SENTINEL_LR);
    }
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
