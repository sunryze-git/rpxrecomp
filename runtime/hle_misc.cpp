// sysapp: a console that cannot launch other system apps.
#include "runtime.h"

static HleData uvd_root_run("UVD_RootRun", [](uint32_t addr) { st32(addr, 0); });

namespace {

constexpr uint32_t kSystemAppCount = 5;
// System app title ids for the USA region, in SYSTEM_APP_ID order. Ids 5 to 11 are not established and give 0.
constexpr uint64_t kSystemAppTitles[kSystemAppCount] = {
    0x0005001010040100, 0x0005001010047100, 0x0005001010048100, 0x0005001010049100, 0x000500101004A100,
};

} // namespace

// (result, data, size). No system app supplied a result block.
HLE_UNLOCKED(SYSGetStandardResult) {
    if (!ARG(0)) RETURN(-100000);
    st32(ARG(0), 0);
    RETURN(1);
}

HLE_UNLOCKED(_SYSGetSystemApplicationTitleId) {
    return_u64(c, ARG(0) < kSystemAppCount ? kSystemAppTitles[ARG(0)] : 0);
}

// Other titles cannot be started, so a launch request does nothing.
#define SYS_LAUNCH_UNSUPPORTED(name)                                  \
    HLE(name) { log_line("%s: launching titles is not supported", #name); }
SYS_LAUNCH_UNSUPPORTED(SYSLaunchMenu)
SYS_LAUNCH_UNSUPPORTED(SYSLaunchSettings)
SYS_LAUNCH_UNSUPPORTED(SYSRelaunchTitle)
SYS_LAUNCH_UNSUPPORTED(SYSReturnToCaller)
SYS_LAUNCH_UNSUPPORTED(_SYSLaunchAccount)
SYS_LAUNCH_UNSUPPORTED(_SYSLaunchAccountDirect)
SYS_LAUNCH_UNSUPPORTED(_SYSLaunchMenuWithCheckingAccount)
SYS_LAUNCH_UNSUPPORTED(_SYSLaunchTitleWithStdArgsInNoSplash)
