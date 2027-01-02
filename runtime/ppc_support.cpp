// What recompiled code calls for its rare paths, so that they are compiled once, with Cafe, and not into
// every bundle: guest setjmp and exceptions, FPSCR writes and the slow forms of loads and stores.
// src/llvm_helpers.ll declares these functions and has the fast paths.

// The bundle has already mapped the address, and the pipe's range is device memory in every process.
#define PPC_GATHER_PIPE 1
#include "latte_pipe.h"
#include "ppc.h"
#include "recomp_abi.h"

#include <stdio.h>
#include <stdlib.h>

extern "C" {

// ---- Jump buffers ----

// src/emit_llvm/calls.rs allocates 512 bytes, aligned to 16, for each buffer.
static_assert(sizeof(jmp_buf) <= 512 && alignof(jmp_buf) <= 16);

// int ppc_save_jump(PPCContext *c, jmp_buf *point) is ppc_setjmp for generated code. It leaves for the
// function that saves the registers with a jump, so that function sees the frame of the generated code.
#if defined(_WIN32)
__asm__(".text\n.globl ppc_save_jump\n.def ppc_save_jump; .scl 2; .type 32; .endef\nppc_save_jump:\n"
        "mov %rdx, %rcx\n xor %edx, %edx\n jmp _setjmp\n");
#elif defined(__x86_64__)
static_assert(offsetof(PPCContext, fiber) == 720);
__asm__(".text\n.globl ppc_save_jump\n.type ppc_save_jump, @function\nppc_save_jump:\n endbr64\n"
        "cmpq $0, 720(%rdi)\n mov %rsi, %rdi\n je 1f\n" PPC_FIBER_SAVE "\n1: jmp _setjmp@PLT\n"
        ".size ppc_save_jump, .-ppc_save_jump\n");
#elif defined(__aarch64__)
#ifdef PPC_FIBERS
static_assert(offsetof(PPCContext, fiber) == 720);
// Returning through x30 needs no landing pad where branch targets are checked.
__asm__(".text\n.globl ppc_fiber_save\n.type ppc_fiber_save, %function\nppc_fiber_save:\n hint #34\n"
        "stp x19, x20, [x0]\n stp x21, x22, [x0, #16]\n stp x23, x24, [x0, #32]\n stp x25, x26, [x0, #48]\n"
        "stp x27, x28, [x0, #64]\n stp x29, x30, [x0, #80]\n mov x9, sp\n str x9, [x0, #96]\n"
        "stp d8, d9, [x0, #104]\n stp d10, d11, [x0, #120]\n stp d12, d13, [x0, #136]\n stp d14, d15, [x0, #152]\n"
        "mrs x9, fpcr\n str x9, [x0, #168]\n mov w0, #0\n ret\n.size ppc_fiber_save, .-ppc_fiber_save\n"
        ".globl ppc_fiber_restore\n.type ppc_fiber_restore, %function\nppc_fiber_restore:\n hint #34\n"
        "ldp x19, x20, [x0]\n ldp x21, x22, [x0, #16]\n ldp x23, x24, [x0, #32]\n ldp x25, x26, [x0, #48]\n"
        "ldp x27, x28, [x0, #64]\n ldp x29, x30, [x0, #80]\n ldr x9, [x0, #96]\n"
        "ldp d8, d9, [x0, #104]\n ldp d10, d11, [x0, #120]\n ldp d12, d13, [x0, #136]\n ldp d14, d15, [x0, #152]\n"
        "mov sp, x9\n mov w0, #1\n ret\n.size ppc_fiber_restore, .-ppc_fiber_restore\n");
#define SAVE_FIBER "ldr x9, [x0, #720]\n mov x0, x1\n cbnz x9, ppc_fiber_save\n"
#else
#define SAVE_FIBER "mov x0, x1\n"
#endif
__asm__(".text\n.globl ppc_save_jump\n.type ppc_save_jump, %function\nppc_save_jump:\n hint #34\n" SAVE_FIBER
        "b _setjmp\n.size ppc_save_jump, .-ppc_save_jump\n");
#else
#error "ppc_save_jump needs a version for this architecture"
#endif

// ---- Guest setjmp and longjmp ----

// The guest setjmps whose host frames are live on this thread, oldest first. `frame` is the frame of the
// generated function that called setjmp. The stack grows down, so a smaller one is deeper.
static thread_local PPCJumpRecords t_records;
static PPCJumpRecords *records_of(PPCContext *c) { return c->fiber ? &c->fiber->jumps : &t_records; }

static PPCGuestJump *jump_at(PPCJumpRecords *records, size_t i) {
    return i < PPC_INLINE_JUMPS ? &records->entries[i] : &records->extra[i - PPC_INLINE_JUMPS];
}

// Keeps the records from frames at or above `frame` other than `point`'s.
static void keep_jumps(PPCJumpRecords *records, void *frame, jmp_buf *point) {
    size_t n = 0;
    for (size_t i = 0; i < records->count; i++) {
        PPCGuestJump *j = jump_at(records, i);
        if ((uintptr_t)j->frame >= (uintptr_t)frame && j->point != point) *jump_at(records, n++) = *j;
    }
    if (records->extra && n <= PPC_INLINE_JUMPS) {
        free(records->extra);
        records->extra = nullptr;
        records->capacity = 0;
    }
    records->count = n;
}

// A frame deeper than this call's has returned, so its records go.
static void record_jump(PPCJumpRecords *records, uint32_t r1, uint32_t target, jmp_buf *point, void *frame) {
    keep_jumps(records, frame, point);
    if (records->count == PPC_INLINE_JUMPS + records->capacity) {
        records->capacity = records->count;
        records->extra = (PPCGuestJump *)realloc(records->extra, records->capacity * sizeof *records->extra);
        if (!records->extra) abort();
    }
    *jump_at(records, records->count++) = {r1, target, point, frame};
}

void ppc_forget_jumps(PPCContext *c, uintptr_t below) { keep_jumps(records_of(c), (void *)below, nullptr); }

void ppc_scope_end(PPCContext *c, void *frame) {
    ppc_forget_jumps(c, (uintptr_t)frame + 1);
    ppc_unwound((uintptr_t)frame + 1);
}

void ppc_guest_setjmp(PPCContext *c, jmp_buf *point, void *frame) {
    record_jump(records_of(c), c->r[1], c->lr, point, frame);
}

// The guest unwinder returns to the landing pad with the protected call's stack pointer.
int ppc_guest_invoke(PPCContext *c, ppc_func_t *fn, uint32_t pad) {
    PPCJumpRecords *records = records_of(c);
    jmp_buf point;
    void *frame = __builtin_frame_address(0);
    if (ppc_setjmp(c, point)) {
        keep_jumps(records, frame, &point);
        return 1;
    }
    record_jump(records, c->r[1], pad, &point, frame);
    fn(c);
    keep_jumps(records, frame, &point);
    return 0;
}

// The context already holds what the guest longjmp restored, and the setjmp's call site loads it.
void ppc_guest_longjmp(PPCContext *c) {
    PPCJumpRecords *records = records_of(c);
    void *here = __builtin_frame_address(0);
    for (size_t i = records->count; i-- > 0;) {
        PPCGuestJump j = *jump_at(records, i);
        if (j.r1 == c->r[1] && j.lr == c->lr && (uintptr_t)j.frame > (uintptr_t)here) {
            keep_jumps(records, j.frame, nullptr);
            ppc_unwound((uintptr_t)j.frame);
            ppc_jump(c, j.point);
        }
    }
    static int warned;
    if (!__atomic_exchange_n(&warned, 1, __ATOMIC_RELAXED))
        fprintf(stderr,
                "rpxrecomp: a return to %08X with r1 %08X matches no live guest setjmp; it returns to "
                "its host caller\n",
                c->lr, c->r[1]);
}

// ---- Floating point ----

double ir_nan(uint32_t bits) { return f32_load_nan_(bits); }
uint32_t ir_cut(double value) { return f32_store_cut_(value); }
void ir_fpscr(PPCContext *c, uint32_t mask, uint32_t bits, uint32_t set_bit) {
    if (set_bit) mtfsb1_(c, mask);
    else mtfpscr_(c, (c->fpscr & ~mask) | (bits & mask));
}
void ir_zero_divide(PPCContext *c) { mtfsb1_(c, 0x04000000u); }

// ---- Loads and stores ----

// src/llvm_gather.ll appends to the pipes itself.
static_assert(sizeof(GatherPipe) == 64 && offsetof(GatherPipe, end) == 4 && offsetof(GatherPipe, next) == 8 &&
              offsetof(GatherPipe, memory) == 16 && offsetof(GatherPipe, enabled) == 24 &&
              offsetof(GatherPipe, overflow) == 25);
static_assert(PPC_RESERVE_SLOTS == 4096, "LLVM reservation hash");
static_assert(offsetof(PPCContext, reserve_addr) == 692 && offsetof(PPCContext, reserve_value) == 696);
void ir_spin(void) { ppc_spin_wait(); }

void ir_multiple(PPCContext *c, uint32_t ea, uint32_t first, uint32_t store) {
    for (uint32_t i = first; i < 32; i++, ea += 4) {
        if (store) st32(ea, c->r[i]);
        else c->r[i] = ld32(ea);
    }
}
void ir_string(PPCContext *c, uint32_t first, uint32_t ea, uint32_t count, uint32_t store) {
    if (store) stswi_(c, first, ea, count);
    else lswi_(c, first, ea, count);
}

} // extern "C"
