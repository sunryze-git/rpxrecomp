// GamePad hardware services: vpad extras, vpadbase, nn_ccr and nsysccr (pairing and settings), mic.
// The simulated console has one GamePad on channel 0, with no TV remote set up. It is paired already unless
// Cafe's radio pairs it.
// Its microphone produces silence: it never reports captured data.
#include "drh_backend.h"
#include "runtime.h"
#include "ucdb.h"
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>

namespace {

// Values as wut's vpad/input.h and mic/mic.h number them.
constexpr uint32_t kGyroZeroDriftStandard = 1;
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
    std::atomic<uint32_t> video_quality{0};
    std::atomic<uint32_t> gyro_zero_drift{kGyroZeroDriftStandard};
    std::atomic<uint32_t> language{1};
    std::atomic<uint16_t> notification_read_count{0};
};
DrcSettings g_drc;
// The LCD, NFC and pairing state is the virtual DRH's (drh_backend.h), shared with /dev/ccr_cdc.
drh::Backend &drh_backend() { return drh::Backend::get(); }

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

// The host vibrates the controllers that can. The system's vibration setting is not consulted.
HLE_UNLOCKED(VPADControlMotor) {
    if (ARG(0) == 0 && ARG(1)) {
        const uint8_t *bits = MEM(ARG(1));
        g_input.rumble.play({bits, bits + (ARG(2) & 0xFF)});
    }
}
HLE_UNLOCKED(VPADStopMotor) {
    if (ARG(0) == 0) g_input.rumble.stop();
}

// The vpadbase status getters decode the physical GamePad's latest input report (vpadbase.rpl
// 0x02001D48 to 0x02001F68). A GamePad that is not sending reports gives 0; the virtual one has nothing to report.
static uint32_t report_field(uint8_t drh::Backend::PadReport::*field) {
    auto report = drh::read_pad_report();
    return report ? (*report).*field : 0;
}
HLE_UNLOCKED(VPADBASEGetHeadphoneStatus) { RETURN(report_field(&drh::Backend::PadReport::headphones)); }
HLE_UNLOCKED(VPADBASEGetMicStatus) { RETURN(report_field(&drh::Backend::PadReport::mic)); }
HLE_UNLOCKED(VPADBASEGetMessageLEDStatus) { RETURN(report_field(&drh::Backend::PadReport::message_led)); }
HLE_UNLOCKED(VPADBASEGetIRCStatus) { RETURN(report_field(&drh::Backend::PadReport::irc)); }
HLE_UNLOCKED(VPADBASEGetSensorBarStatus) { RETURN(report_field(&drh::Backend::PadReport::sensor_bar)); }
HLE_UNLOCKED(VPADBASEGetTrollInvalidStatus) { RETURN(report_field(&drh::Backend::PadReport::troll_invalid)); }
HLE_UNLOCKED(VPADBASEGetVideoStreamingStatus) { RETURN(report_field(&drh::Backend::PadReport::video_streaming)); }
HLE_UNLOCKED(VPADBASEGetVolumeOverrideStatus) { RETURN(report_field(&drh::Backend::PadReport::volume_override)); }
// The tick of the last press seen and whether the button is down, seen at every fresh report the HLE
// reads (VPADRead and the vpadbase getters); a press shorter than the program's own polling goes unseen.
// VPADDisablePowerButton sets the flag vpadbase checks before it follows the button (vpadbase.rpl
// 0x02001354, set at 0x02002108): the state freezes, so the last press stays. A pad without a fresh
// report is gone, and so is the press.
static std::mutex g_power_button_mutex;
static uint32_t g_power_button_tick = 0;
static bool g_power_button_held = false, g_power_button_disabled = false;
static void observe_power_button(bool fresh, bool down, uint32_t tick) {
    std::lock_guard lock(g_power_button_mutex);
    if (g_power_button_disabled) return;
    if (!fresh) {
        g_power_button_tick = 0;
        g_power_button_held = false;
        return;
    }
    if (down && !g_power_button_held) g_power_button_tick = tick;
    g_power_button_held = down;
}
static std::pair<uint32_t, bool> power_button_state() {
    std::lock_guard lock(g_power_button_mutex);
    return {g_power_button_tick, g_power_button_held};
}
std::optional<drh::Backend::PadReport> drh::read_pad_report() {
    auto report = drh::Backend::get().pad_report();
    bool fresh = report && report->live;
    observe_power_button(fresh, fresh && report->power_button, uint32_t(os_time()));
    return report;
}
HLE_UNLOCKED(VPADBASEGetPowerButtonPressStatus) {
    drh::read_pad_report();
    auto [tick, held] = power_button_state();
    if (ARG(1)) st32(ARG(1), tick);
    if (ARG(2)) st32(ARG(2), held);
}
HLE_UNLOCKED(VPADDisablePowerButton) {
    std::lock_guard lock(g_power_button_mutex);
    g_power_button_disabled = true;
}
HLE_UNLOCKED(VPADEnablePowerButton) {
    std::lock_guard lock(g_power_button_mutex);
    g_power_button_disabled = false;
}

// The setters send one command to the GamePad (vpad.rpl 0x02005F14, 0x02001F70, 0x02006A38): the typed
// commands 501, 529 and 522. The virtual GamePad accepts them. vpad's own record of the setting (vpadbase's
// settings getters) is not kept.
static uint32_t send_to_pad(uint32_t channel, uint32_t cmd, std::vector<uint8_t> payload) {
    if (channel) return uint32_t(-1);
    if (!drh_backend().has_link()) return 0;
    return uint32_t(drh_backend().perform_wait(cmd, drh::Dest::Drc0, std::move(payload)).result);
}
HLE_UNLOCKED(VPADSetSensorBar) { RETURN(send_to_pad(ARG(0), 501, {uint8_t(ARG(1))})); }
HLE_UNLOCKED(VPADSetTVMenuInvalid) { RETURN(send_to_pad(ARG(0), 522, {uint8_t(ARG(1) ? 2 : 1)})); }
// The console copies 0x20 bytes of its stack after the two it sets; they are sent as zeros.
HLE_UNLOCKED(VPADSetAudioVolumeOverride) {
    std::vector<uint8_t> payload(0x20);
    payload[0] = ARG(1) ? 0xFF : 0;
    payload[1] = uint8_t(ARG(2));
    RETURN(send_to_pad(ARG(0), 529, std::move(payload)));
}
HLE_UNLOCKED(VPADSetLcdMode) {
    if (ARG(0)) RETURN(-1);
    drh_backend().set_lcd_power(uint8_t(ARG(1)));
    RETURN(0);
}
HLE_UNLOCKED(VPADBASEGetLCDStatus) {
    auto report = drh::read_pad_report();
    RETURN(report ? report->lcd : drh_backend().lcd_power());
}
// vpad.rpl 0x02005AFC: bit 0 gives 0xFF, bits 1 and 2 give 0 or 1. The virtual GamePad has the mode the program set.
HLE_UNLOCKED(VPADGetLcdMode) {
    auto report = drh::read_pad_report();
    if (!report) {
        if (ARG(1)) st32(ARG(1), drh_backend().lcd_power());
        RETURN(0);
    }
    uint32_t mode;
    if (report->lcd & 1) mode = 0xFF;
    else if ((report->lcd & 6) == 2) mode = 0;
    else if ((report->lcd & 6) == 4) mode = 1;
    else RETURN(-1);
    if (ARG(1)) st32(ARG(1), mode);
    RETURN(0);
}
HLE_UNLOCKED(VPADBASEIsInit) { RETURN(1); }
HLE_UNLOCKED(VPADBASEGetTVMenuStatus) { RETURN(drh_backend().tv_menu()); }
HLE_UNLOCKED(VPADGetTVMenuStatus) { impl_VPADBASEGetTVMenuStatus(c); }
// No tag reader is attached to the virtual GamePad. A physical one reports its status in the input
// report and takes the NFC requests that read.
HLE_UNLOCKED(VPADBASEGetNFCStatus) { RETURN(drh_backend().nfc_status()); }
HLE_UNLOCKED(VPADBASEClearNFCEvent) {}
HLE_UNLOCKED(VPADBASEClearNFCMode) {}
// (destination, request, request size, reply, reply size)
HLE_UNLOCKED(CCRCDCPerNfcControl) {
    constexpr uint32_t kMaxRequest = 2048;
    drh::Backend &backend = drh_backend();
    if (!backend.has_link() || ARG(0) > 3 || (ARG(2) && !ARG(1)) || ARG(2) > kMaxRequest) RETURN(-1);
    const uint8_t *request = ARG(1) ? MEM(ARG(1)) : nullptr;
    drh::Answer answer = backend.perform_wait(516, drh::Dest(ARG(0)), {request, request + ARG(2)});
    if (answer.result) RETURN(answer.result);
    if (answer.payload().size() > ARG(4) || (!answer.payload().empty() && !ARG(3))) RETURN(drh::kReplyTooLong);
    if (!answer.payload().empty()) memcpy(MEM(ARG(3)), answer.payload().data(), answer.payload().size());
    RETURN(0);
}

// The nn_ccr functions return 0 on success. The program retries a call that returns -1.
// nsysccr 0x02003cdc reads all ten items, falling back to 0x02003c6c on a missing file.
HLE(CCRSysInit) {
    ucdb().seed("DRCCfg", {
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
    }, "7777");
}
HLE_UNLOCKED(CCRSysExit) {}
HLE(CCRSysInitializeSettings) {
    g_drc.gyro_zero_drift.store(kGyroZeroDriftStandard, std::memory_order_relaxed);
    g_drc.language.store(1, std::memory_order_relaxed);
    drh_backend().reset_lcd_settings();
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
    g_drc.video_quality = ARG(0);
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

// The simulated GamePad keeps its LCD settings for the run, without a separate EEPROM. A physical one
// takes the mode as its brightness level.
HLE_UNLOCKED(CCRSysGetCurrentLCDMode) {
    if (ARG(0)) st32(ARG(0), drh_backend().lcd_mode());
    RETURN(0);
}
HLE_UNLOCKED(CCRSysSetCurrentLCDMode) {
    if (ARG(0) < 1 || ARG(0) > 5) RETURN(-1);
    drh_backend().set_lcd_mode(ARG(0));
    RETURN(0);
}
HLE_UNLOCKED(CCRSysSetLCDMode) { impl_CCRSysSetCurrentLCDMode(c); }
HLE_UNLOCKED(CCRSysGetLCDCabcMode) {
    if (ARG(0)) st32(ARG(0), drh_backend().cabc_mode());
    RETURN(0);
}
HLE_UNLOCKED(CCRSysSetLCDCabcMode) {
    if (ARG(0) > 1) RETURN(-1);
    drh_backend().set_cabc_mode(ARG(0));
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

// Pairing (slot, timeout in seconds) is Cafe's GamePad radio's; without it the GamePad counts as paired and
// pairing ends at once. The state is the console's: 0 idle or done, 1 in progress, 2 timed out.
HLE_UNLOCKED(CCRSysStartPairing) { RETURN(drh_backend().start_pairing((int)ARG(1))); }
HLE_UNLOCKED(CCRSysStopPairing) { RETURN(drh_backend().stop_pairing()); }
HLE_UNLOCKED(CCRSysInvalidatePairing) { RETURN(-1); }
HLE_UNLOCKED(CCRSysGetPairingState) { RETURN(drh_backend().pairing_state()); }
HLE_UNLOCKED(CCRSysGetPincode) {
    if (ARG(0)) st32(ARG(0), drh_backend().pincode());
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
