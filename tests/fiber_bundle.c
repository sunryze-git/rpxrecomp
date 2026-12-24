// Build the jump helpers as generated bundles do, separately from the C++ host.
#define PPC_BUNDLE_STATE 1
#include "ppc.h"

#ifdef PPC_FIBERS
// Keep an explicit guest setjmp live inside an exception landing pad. Both
// continuations must still be reachable after the callback changes carriers.
extern void fiber_test_callback(PPCContext *c);
void fiber_test_call(PPCContext *c) {
    jmp_buf point;
    c->lr = 0x2222;
    if (!ppc_setjmp(c, point)) {
        ppc_guest_setjmp(c, &point, __builtin_frame_address(0));
        fiber_test_callback(c);
        abort();
    }
    c->lr = 0x3333;
    ppc_guest_longjmp(c);
    abort();
}

// Stand-ins for generated functions with a save point and with a guest setjmp. `body` runs as the
// guest code after the call does the first time, `resumed` as it does after a load or longjmp.
size_t bundle_jump_count(PPCContext *c) { return ppc_records(c)->count; }

#define JUMP_SCOPE(c) \
    PPCJumpScope ppc_scope __attribute__((cleanup(ppc_scope_end))) = {c, (uintptr_t)__builtin_frame_address(0)}

void bundle_save_point_call(PPCContext *c, uint32_t context, ppc_func_t *body, ppc_func_t *resumed) {
    JUMP_SCOPE(c);
    jmp_buf point;
    c->r[3] = context;
    c->lr = 0x2230;
    if (!ppc_setjmp(c, point)) {
        ppc_save_point(c, &point, ppc_scope.frame);
        body(c);
    } else {
        resumed(c);
    }
}

void bundle_setjmp_call(PPCContext *c, ppc_func_t *body, ppc_func_t *resumed) {
    JUMP_SCOPE(c);
    jmp_buf point;
    c->r[1] = 0x10000;
    c->lr = 0x2222;
    if (!ppc_setjmp(c, point)) {
        ppc_guest_setjmp(c, &point, __builtin_frame_address(0));
        body(c);
    } else {
        resumed(c);
    }
}
#endif
