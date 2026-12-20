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
#endif
