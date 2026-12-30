// GamePad hardware services: vpad extras, vpadbase, nn_ccr and nsysccr (pairing and settings), mic.
// The simulated console has one GamePad on channel 0, already paired and with no TV remote set up.
// Its microphone produces silence: it never reports captured data.
#include "runtime.h"
#include "ucdb.h"
#include <atomic>
#include <cstring>
#include <map>

namespace {

// Values as wut's vpad/input.h and mic/mic.h number them.
constexpr uint32_t kGyroZeroDriftStandard = 1;
constexpr uint32_t kPairingFinished = 0;
constexpr int32_t kNoRemoteInfo = -3;
constexpr int32_t kMicErrorNotOpened = -1, kMicErrorInvalidHandle = -2;
constexpr int32_t kMicErrorInitFailed = -5, kMicErrorInvalidInstance = -8;
// Bit 2 is not in wut. The program reads samples only when bits 1 and 2 are both set, and
// restarts the microphone otherwise (fn_022AD5DC), so an open microphone reports both.
constexpr uint32_t kMicStateOpen = 1 << 1, kMicStateSampling = 1 << 2;

// The audio mode and language use the nn_ccr numbering the program converts to and from; their
// meaning is not documented. The audio mode and the message LED mode are items of DRCCfg; the
// language has none there and is kept for the run.
constexpr const char *kDrcAudioMode = "DRCCfg.audioMode", *kDrcMessageLedMode = "DRCCfg.messageLED";
constexpr const char *kDrcRumble = "DRCCfg.rumble";
constexpr uint32_t kWlWorkSize = 496;
ProcessLocal<uint32_t> g_wl_work;
struct DrcSettings {
    std::atomic<uint32_t> lcd_power{1};
    std::atomic<uint32_t> gyro_zero_drift{kGyroZeroDriftStandard};
    std::atomic<uint32_t> language{1};
    std::atomic<uint16_t> notification_read_count{0};
    std::atomic<uint32_t> lcd_mode{1}, cabc_mode{0};
};
DrcSettings g_drc;

// The handle of a microphone is its instance number.
struct Microphone {
    bool initialized = false, open = false;
    std::map<int32_t, uint32_t> states;
};
ProcessLocal<Microphone> g_mic;

Microphone *mic_from_handle(int32_t handle) { return handle == 0 && g_mic->initialized ? &*g_mic : nullptr; }

} // namespace

// Direction revision against a caller-supplied base is not modeled.
HLE_UNLOCKED(VPADEnableGyroDirRevise) {}
HLE_UNLOCKED(VPADDisableGyroDirRevise) {}
HLE_UNLOCKED(VPADSetGyroDirReviseBase) {}
HLE_UNLOCKED(VPADSetGyroDirReviseParam) {}
HLE_UNLOCKED(VPADSetGyroZeroPlayParam) {}
HLE_UNLOCKED(VPADSetGyroMagnification) {}
// Stick dead zones are applied by the host input layer.
HLE_UNLOCKED(VPADEnableStickCrossClamp) {}
HLE_UNLOCKED(VPADSetGyroZeroDriftMode) { g_drc.gyro_zero_drift.store(ARG(1), std::memory_order_relaxed); }
HLE_UNLOCKED(VPADGetGyroZeroDriftMode) {
    if (ARG(1)) st32(ARG(1), g_drc.gyro_zero_drift.load(std::memory_order_relaxed));
}

// The host vibrates the controllers that can, unless the console's rumble setting is off.
HLE_UNLOCKED(VPADControlMotor) {
    if (ARG(0) == 0 && ARG(1) && ucdb().get_u32(kDrcRumble)) {
        const uint8_t *bits = MEM(ARG(1));
        g_input.rumble.play({bits, bits + (ARG(2) & 0xFF)});
    }
}
HLE_UNLOCKED(VPADStopMotor) {
    if (ARG(0) == 0) g_input.rumble.stop();
}

HLE_UNLOCKED(VPADBASEGetHeadphoneStatus) { RETURN(0); }
HLE_UNLOCKED(VPADSetLcdMode) {
    if (ARG(0)) RETURN(-1);
    g_drc.lcd_power = uint8_t(ARG(1));
    RETURN(0);
}
HLE_UNLOCKED(VPADBASEGetLCDStatus) { RETURN(g_drc.lcd_power.load()); }
HLE_UNLOCKED(VPADBASEIsInit) { RETURN(1); }
HLE_UNLOCKED(VPADBASEGetTVMenuStatus) { RETURN(0); }
HLE_UNLOCKED(VPADGetTVMenuStatus) { impl_VPADBASEGetTVMenuStatus(c); }
// No tag reader is attached to the virtual GamePad.
HLE_UNLOCKED(VPADBASEGetNFCStatus) { RETURN(0); }
HLE_UNLOCKED(VPADBASEClearNFCEvent) {}
HLE_UNLOCKED(VPADBASEClearNFCMode) {}
HLE_UNLOCKED(CCRCDCPerNfcControl) { RETURN(-1); }

// The nn_ccr functions return 0 on success. The program retries a call that returns -1.
// nsysccr 0x02003cdc reads all ten items, falling back to 0x02003c6c on a missing file.
HLE(CCRSysInit) {
    ucdb().seed("DRCCfg",
                {
                    {"rumble", UcType::UnsignedInt, {0, 0, 0, 1}},
                    {"messageLED", UcType::UnsignedInt, {0, 0, 0, 1}},
                    {"audioMode", UcType::UnsignedInt, {0, 0, 0, 2}},
                    {"versionCheckFlag", UcType::UnsignedInt, {0, 0, 0, 0}},
                    {"remote0.vendor", UcType::String, std::vector<uint8_t>(65)},
                    {"remote0.deviceId", UcType::UnsignedInt, {0, 0, 0, 0}},
                    {"remote0.signalId", UcType::String, std::vector<uint8_t>(6)},
                    {"remote1.vendor", UcType::String, std::vector<uint8_t>(65)},
                    {"remote1.deviceId", UcType::UnsignedInt, {0, 0, 0, 0}},
                    {"remote1.signalId", UcType::String, std::vector<uint8_t>(6)},
                },
                "7777");
}
HLE_UNLOCKED(CCRSysExit) {}
HLE(CCRSysInitializeSettings) {
    g_drc.gyro_zero_drift.store(kGyroZeroDriftStandard, std::memory_order_relaxed);
    g_drc.language.store(1, std::memory_order_relaxed);
    g_drc.lcd_mode = 1;
    g_drc.cabc_mode = 0;
    ucdb().set_u32(kDrcRumble, 1);
    ucdb().set_u32(kDrcAudioMode, 2);
    ucdb().set_u32(kDrcMessageLedMode, 1);
    RETURN(0);
}
HLE_UNLOCKED(CCRSysCaffeineSetDRCEnableFlag) { RETURN(0); }
HLE_UNLOCKED(CCRSysCaffeineSetEnableFlag) { RETURN(0); }
HLE_UNLOCKED(CCRSysCaffeineGetNotificationReadCount) {
    if (ARG(0)) st16(ARG(0), g_drc.notification_read_count.load(std::memory_order_relaxed));
    RETURN(0);
}
HLE_UNLOCKED(CCRSysCaffeineSetNotificationReadCount) {
    g_drc.notification_read_count.store((uint16_t)ARG(0), std::memory_order_relaxed);
    RETURN(0);
}
// No pending background notifications or launch parameters on the offline console.
HLE_UNLOCKED(CCRSysCaffeineGetNotificationSoundMode) {
    if (!ARG(0)) RETURN(-1);
    st32(ARG(0), 0);
    RETURN(0);
}
HLE_UNLOCKED(CCRSysCaffeineGetAppLaunchParam) {
    if (ARG(0)) memset(MEM(ARG(0)), 0, 255);
}
HLE_UNLOCKED(CCRSysCaffeineBootCheck) { RETURN(-1); }
HLE_UNLOCKED(CCRSysCaffeineBootCheckAbort) { RETURN(-1); }
HLE_UNLOCKED(CCRSysCaffeineDisplayNotification) { RETURN(-1); }
HLE_UNLOCKED(CCRSysCaffeineUpdateEx) { RETURN(-1); }
HLE_UNLOCKED(CCRSysCaffeineUpdateAbort) { RETURN(0); } // Nothing is updating.
HLE_UNLOCKED(CCRSysSetVideoQuality) {
    if (ARG(0) > 1) RETURN(-1);
    RETURN(0);
}
HLE_UNLOCKED(CCRSysSetInitBootFlag) { RETURN(0); }
HLE_UNLOCKED(CCRSysSetVersionCheckFlag) { RETURN(0); }
HLE_UNLOCKED(CCRSysGetVersionCheckFlag) {
    if (ARG(0)) st32(ARG(0), 0);
    RETURN(0);
}
HLE_UNLOCKED(CCRSysNeedsDRCFWUpdate) {
    if (ARG(1)) st32(ARG(1), 0);
    RETURN(0);
}
HLE_UNLOCKED(CCRSysSetSystemTime) { RETURN(0); }

// The simulated GamePad keeps its LCD settings for the run, without a separate EEPROM.
HLE_UNLOCKED(CCRSysGetCurrentLCDMode) {
    if (ARG(0)) st32(ARG(0), g_drc.lcd_mode);
    RETURN(0);
}
HLE_UNLOCKED(CCRSysSetCurrentLCDMode) {
    if (ARG(0) < 1 || ARG(0) > 5) RETURN(-1);
    g_drc.lcd_mode = ARG(0);
    RETURN(0);
}
HLE_UNLOCKED(CCRSysSetLCDMode) { impl_CCRSysSetCurrentLCDMode(c); }
HLE_UNLOCKED(CCRSysGetLCDCabcMode) {
    if (ARG(0)) st32(ARG(0), g_drc.cabc_mode);
    RETURN(0);
}
HLE_UNLOCKED(CCRSysSetLCDCabcMode) {
    if (ARG(0) > 1) RETURN(-1);
    g_drc.cabc_mode = ARG(0);
    RETURN(0);
}
HLE(CCRSysGetRumbleMode) {
    if (ARG(0)) st32(ARG(0), ucdb().get_u32(kDrcRumble));
    RETURN(0);
}
HLE(CCRSysSetRumbleMode) {
    ucdb().set_u32(kDrcRumble, ARG(0));
    RETURN(0);
}

HLE_UNLOCKED(CCRSysWlGetWorkSize) { RETURN(kWlWorkSize); }
HLE(CCRSysWlSetWorkarea) {
    *g_wl_work = ARG(0);
    if (ARG(0)) memset(MEM(ARG(0)), 0, kWlWorkSize);
}
HLE(CCRSysWlUpdateCondition) {
    if (!*g_wl_work) RETURN(-100);
    if (ld32(*g_wl_work)) RETURN(-104);
    // nn_ccr 0x0200573C reports unavailable WLAN statistics for a failed radio query.
    RETURN(-102);
}
HLE(CCRSysWlChannelScan) {
    uint32_t work = *g_wl_work;
    if (!work) RETURN(-100);
    if (!ARG(1)) RETURN(-101);
    if (ld32(work)) RETURN(-104);
    memset(MEM(work + 416), 0, 36);
    memset(MEM(ARG(1)), 0, 184);
    RETURN(-102);
}
HLE(CCRSysWlGetChannelStats) {
    if (!*g_wl_work) RETURN(-100);
    if (ld32(*g_wl_work)) RETURN(-104);
    uint32_t out = ARG(0), scan = ARG(1);
    if (!out) RETURN(-101);
    if (!scan) RETURN(-103);
    unsigned count = ld8(scan + 180), first = ld8(scan + 181), current = ld8(scan + 182);
    if (count > 9 || first >= count) RETURN(-103);
    switch (ARG(2)) {
    case 0: current = first; break;
    case 1: current = (current + 1) % count; break;
    case 2: current = (current + count - 1) % count; break;
    default: RETURN(-101);
    }
    st8(scan + 182, current);
    memmove(MEM(out), MEM(scan + current * 16), 16);
    RETURN(0);
}

HLE(CCRSysGetAudioMode) {
    if (ARG(0)) st32(ARG(0), ucdb().get_u32(kDrcAudioMode));
    RETURN(0);
}
HLE(CCRSysSetAudioMode) {
    ucdb().set_u32(kDrcAudioMode, ARG(0));
    RETURN(0);
}
HLE_UNLOCKED(CCRSysGetLanguage) {
    if (ARG(0)) st32(ARG(0), g_drc.language.load(std::memory_order_relaxed));
    RETURN(0);
}
HLE_UNLOCKED(CCRSysSetLanguage) {
    g_drc.language.store(ARG(0), std::memory_order_relaxed);
    RETURN(0);
}
HLE(CCRSysGetMessageLEDMode) {
    if (ARG(0)) st32(ARG(0), ucdb().get_u32(kDrcMessageLedMode));
    RETURN(0);
}
HLE(CCRSysSetMessageLEDMode) {
    ucdb().set_u32(kDrcMessageLedMode, ARG(0));
    RETURN(0);
}

// The GamePad is already paired, so pairing is never in progress.
HLE_UNLOCKED(CCRSysStartPairing) { RETURN(0); }
HLE_UNLOCKED(CCRSysStopPairing) { RETURN(0); }
HLE_UNLOCKED(CCRSysInvalidatePairing) { RETURN(-1); }
HLE_UNLOCKED(CCRSysGetPairingState) { RETURN(kPairingFinished); }
HLE_UNLOCKED(CCRSysGetPincode) {
    if (ARG(0)) st32(ARG(0), 0);
    RETURN(0);
}
// CCRSysUpdateState: state and progress. No firmware update runs.
HLE_UNLOCKED(CCRSysGetUpdateState) {
    if (ARG(0)) {
        st32(ARG(0), 0);
        st32(ARG(0) + 4, 0);
    }
}

// (slot, uint32_t *valid): 0 means no TV remote is set up for the slot.
HLE_UNLOCKED(CCRSysIsRemoteValid) {
    if (ARG(1)) st32(ARG(1), 0);
    RETURN(0);
}
// Unreachable while CCRSysIsRemoteValid reports no remote.
HLE_UNLOCKED(CCRSysGetRemoteInfo) { RETURN(kNoRemoteInfo); }
HLE_UNLOCKED(CCRSysGetTVControlId) {
    if (!ARG(0) || !ARG(1)) RETURN(-1);
    memset(MEM(ARG(0)), 0, 5);
    memset(MEM(ARG(1)), 0, 5);
    RETURN(0);
}
HLE_UNLOCKED(CCRSysSetRemoteInfo) { RETURN(0); }
HLE_UNLOCKED(CCRSysTestTVControl) { RETURN(0); }
HLE_UNLOCKED(CCRCDCPerTvRemoteTestCodesetSet) { RETURN(0); }
HLE_UNLOCKED(CCREnablePowerButton) { RETURN(0); }

// The mic functions return a MICError. MICInit returns the handle, or the error.
HLE(MICInit) {
    uint32_t instance = ARG(0), workmem = ARG(2), error = ARG(3);
    int32_t result = 0;
    if (instance != 0) result = kMicErrorInvalidInstance;
    else if (!workmem) result = kMicErrorInitFailed;
    if (error) st32(error, (uint32_t)(result < 0 ? result : 0));
    if (result < 0) RETURN(result);
    g_mic->initialized = true;
    RETURN(0);
}
HLE(MICUninit) {
    if (!mic_from_handle((int32_t)ARG(0))) RETURN(kMicErrorInvalidHandle);
    *g_mic = Microphone{};
    RETURN(0);
}
HLE(MICOpen) {
    Microphone *mic = mic_from_handle((int32_t)ARG(0));
    if (!mic) RETURN(kMicErrorInvalidHandle);
    mic->open = true;
    RETURN(0);
}
HLE(MICClose) {
    Microphone *mic = mic_from_handle((int32_t)ARG(0));
    if (!mic) RETURN(kMicErrorInvalidHandle);
    if (!mic->open) RETURN(kMicErrorNotOpened);
    mic->open = false;
    RETURN(0);
}
HLE(MICGetState) {
    Microphone *mic = mic_from_handle((int32_t)ARG(0));
    if (!mic) RETURN(kMicErrorInvalidHandle);
    auto state = mic->states.find((int32_t)ARG(1));
    if (ARG(2)) st32(ARG(2), state == mic->states.end() ? 0 : state->second);
    RETURN(0);
}
HLE(MICSetState) {
    Microphone *mic = mic_from_handle((int32_t)ARG(0));
    if (!mic) RETURN(kMicErrorInvalidHandle);
    // Far more than the library defines.
    constexpr size_t kMaxStates = 64;
    if (mic->states.size() < kMaxStates || mic->states.contains((int32_t)ARG(1))) mic->states[(int32_t)ARG(1)] = ARG(2);
    RETURN(0);
}
// MICStatus: state, availableData, bufferPos. No samples are ever available.
HLE(MICGetStatus) {
    Microphone *mic = mic_from_handle((int32_t)ARG(0));
    if (!mic) RETURN(kMicErrorInvalidHandle);
    if (ARG(1)) {
        st32(ARG(1), mic->open ? kMicStateOpen | kMicStateSampling : 0);
        st32(ARG(1) + 4, 0);
        st32(ARG(1) + 8, 0);
    }
    RETURN(0);
}
HLE(MICSetDataConsumed) {
    Microphone *mic = mic_from_handle((int32_t)ARG(0));
    if (!mic) RETURN(kMicErrorInvalidHandle);
    if (!mic->open) RETURN(kMicErrorNotOpened);
    RETURN(0);
}
