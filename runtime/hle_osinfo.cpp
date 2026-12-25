// coreinit's boot and system state. The kernel fills these variables on the console; this runtime
// reports a retail console after a normal boot. Addresses are in the 0x02000000 coreinit image.
#include "kernel.h"
#include "runtime.h"

namespace {

ProcessLocal<bool> g_screen_capture_permitted;

} // namespace

// The system mode word (0x0202B254, system call 0x7F00): Menu treats the value 2 as a special
// mode and anything else as normal. Inferred: 0 on a retail console.
HLE_UNLOCKED(OSGetSystemMode) { RETURN(0); }
HLE_UNLOCKED(OSGetConsoleType) { RETURN(kernel::kConsoleType); }

// 0x02003824, 0x02003834, 0x02003844 test bits of the power state word, 0x02003864 returns the
// boot flags word. A normal boot sets none of them (inferred: the words come from the kernel).
HLE_UNLOCKED(OSIsECOBoot) { RETURN(0); }
HLE_UNLOCKED(OSIsStandbyBoot) { RETURN(0); }
HLE_UNLOCKED(OSIsOffBoot) { RETURN(0); }
HLE_UNLOCKED(OSGetBootPMFlags) { RETURN(0); }

// 0x02015D6C sets or clears both permission bits and returns whether both were set before.
HLE_UNLOCKED(OSSetScreenCapturePermission) {
    bool &permitted = *g_screen_capture_permitted;
    bool previous = permitted;
    permitted = ARG(0) != 0;
    RETURN(previous ? 1 : 0);
}

// 0x02006F18 is true for a program in the foreground, and on core 2 for UPID 2 or 15. The
// runtime returns 1 for the foreground case and does not check the UPID.
HLE_UNLOCKED(LCHardwareIsAvailable) { RETURN(1); }
