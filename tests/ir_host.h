// What recompiled functions need besides their own IR, for the tests that link it into a program: ir_host.cpp
// defines all of it. A test replaces any function here by defining it.
#pragma once
#define PPC_GATHER_PIPE 1
#include "../runtime/latte_pipe.h"
#include "../runtime/ppc.h"
#include "../runtime/recomp_abi.h"
#include <initializer_list>

extern "C" {
// Reserves 4 GiB at this address, or anywhere.
uint8_t *map_memory(void *at);
// Reserves 4 GiB of guest memory where the generated code expects it, and gives this thread that memory.
uint8_t *map_guest_memory(void);
// The bundle's own state, which recomp_tables.ll defines in a real one.
extern uint8_t *const ir_mem_base;
extern ppc_func_t **ppc_code_table;
extern uint32_t ppc_code_base, ppc_code_size;
extern uint64_t ppc_reserve_versions[PPC_RESERVE_SLOTS];
extern GatherPipe *ppc_gather_pipes;
// The guest setjmps whose frames are live on this thread.
size_t live_guest_jumps(void);
}
