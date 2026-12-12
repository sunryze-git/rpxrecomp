// gx2 timing and last-frame gamma queries, and sysapp: a console that cannot launch other system apps.
#include "runtime.h"
#include <bit>

static HleData uvd_root_run("UVD_RootRun", [](uint32_t addr) { st32(addr, 0); });

namespace {

constexpr uint32_t kSystemAppCount = 5;
// System app title ids for the USA region, in SYSTEM_APP_ID order. Ids 5 to 11 are not established and give 0.
constexpr uint64_t kSystemAppTitles[kSystemAppCount] = {
    0x0005001010040100, 0x0005001010047100, 0x0005001010048100, 0x0005001010049100, 0x000500101004A100,
};

} // namespace

// GPU time uses the same ticks as os_ticks(), as GX2GetSwapStatus reports it.
HLE_UNLOCKED(GX2GPUTimeToCPUTime) { return_u64(c, arg_u64(c, 3)); }
HLE_UNLOCKED(GX2CPUTimeToGPUTime) { return_u64(c, arg_u64(c, 3)); }

HLE_UNLOCKED(GX2SampleTopGPUCycle) {
    if (ARG(0)) st64(ARG(0), os_ticks());
}
HLE_UNLOCKED(GX2SampleBottomGPUCycle) {
    if (ARG(0)) st64(ARG(0), os_ticks());
}

// The gamma of a saved frame (gx2.cpp) is not tracked, so report the default. The A and B sets are
// called by frd and the HOME Menu (inferred from their call sites, which assert on a zero result).
#define GX2_LAST_FRAME_GAMMA(name)                                    \
    HLE_UNLOCKED(name) {                                              \
        if (ARG(1)) st32(ARG(1), std::bit_cast<uint32_t>(2.2f));      \
        RETURN(1);                                                    \
    }
GX2_LAST_FRAME_GAMMA(GX2GetLastFrameGamma)
GX2_LAST_FRAME_GAMMA(GX2GetLastFrameGammaA)
GX2_LAST_FRAME_GAMMA(GX2GetLastFrameGammaB)

// One GamePad is connected (GX2_DRC_RENDER_MODE_SINGLE).
HLE_UNLOCKED(GX2GetSystemDRCMode) { RETURN(1); }

// Parameter order (result, data, size) is inferred from the call sites. Nothing launched this title with a result, so the result is 0.
HLE_UNLOCKED(SYSGetStandardResult) {
    if (ARG(0)) st32(ARG(0), 0);
    RETURN(0);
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
