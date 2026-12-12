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
struct DrcSettings {
    std::atomic<uint32_t> gyro_zero_drift{kGyroZeroDriftStandard};
    std::atomic<uint32_t> language{1};
    std::atomic<uint16_t> notification_read_count{0};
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

// VPADRead reports no gyro motion, so the gyro revision settings have nothing to act on.
HLE_UNLOCKED(VPADEnableGyroDirRevise) {}
HLE_UNLOCKED(VPADDisableGyroDirRevise) {}
HLE_UNLOCKED(VPADSetGyroDirReviseBase) {}
HLE_UNLOCKED(VPADSetGyroDirReviseParam) {}
HLE_UNLOCKED(VPADSetGyroDirection) {}
HLE_UNLOCKED(VPADSetGyroZeroDriftMode) { g_drc.gyro_zero_drift.store(ARG(1), std::memory_order_relaxed); }
HLE_UNLOCKED(VPADGetGyroZeroDriftMode) {
    if (ARG(1)) st32(ARG(1), g_drc.gyro_zero_drift.load(std::memory_order_relaxed));
}

// The GamePad has no rumble motor here.
HLE_UNLOCKED(VPADControlMotor) { RETURN(0); }
HLE_UNLOCKED(VPADStopMotor) {}

// Two-point raw touch calibration is unimplemented.
HLE_UNLOCKED(VPADCalcTPCalibrationParam) { memset(MEM(ARG(0)), 0, 0xC); }
HLE_UNLOCKED(VPADWriteTPCalibrationValueToEEPROM) { RETURN(0); }

HLE_UNLOCKED(VPADBASEGetHeadphoneStatus) { RETURN(0); }

// The nn_ccr functions return 0 on success. The program retries a call that returns -1.
HLE_UNLOCKED(CCRSysInit) {}
HLE_UNLOCKED(CCRSysExit) {}
HLE(CCRSysInitializeSettings) {
    g_drc.gyro_zero_drift.store(kGyroZeroDriftStandard, std::memory_order_relaxed);
    g_drc.language.store(1, std::memory_order_relaxed);
    ucdb().set_u32(kDrcAudioMode, 1);
    ucdb().set_u32(kDrcMessageLedMode, 0);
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
    if (ARG(2)) st32(ARG(2), mic->states[(int32_t)ARG(1)]);
    RETURN(0);
}
HLE(MICSetState) {
    Microphone *mic = mic_from_handle((int32_t)ARG(0));
    if (!mic) RETURN(kMicErrorInvalidHandle);
    mic->states[(int32_t)ARG(1)] = ARG(2);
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
