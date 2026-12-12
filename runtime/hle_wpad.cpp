// padscore: KPAD and WPAD core. No Wii Remotes or Pro Controllers are ever connected, so no channel
// ever has a controller, reads report "no controller" and commands to a controller fail.
#include "runtime.h"
#include "ucdb.h"
#include <algorithm>
#include <atomic>
#include <cstring>

namespace {

constexpr int kChannels = 7;
constexpr int32_t kErrorNoController = -1;
constexpr uint8_t kExtensionNotFound = 0xFD;
constexpr uint32_t kWpadStatusSize = 0x2A, kWpadErrorOffset = 0x29, kWpadExtensionOffset = 0x28;
// Not known from any header. The work area is never touched, so any size serves.
constexpr uint32_t kMplsWorkSize = 0x1000;

std::atomic<bool> g_initialized{false}, g_sync_busy{false};
std::atomic<uint32_t> g_speaker_volume{0}, g_motor_enabled{0};
// The program's guest callbacks.
struct Callbacks {
    std::atomic<uint32_t> connect[kChannels]{};
    std::atomic<uint32_t> extension[kChannels]{};
    std::atomic<uint8_t> mpls_mode[kChannels]{};
    std::atomic<uint64_t> last_activity[kChannels]{};
    std::atomic<uint8_t> sleep_minutes{0};
    std::atomic<uint32_t> sync{0};
};
ProcessLocal<Callbacks> g_callbacks;
std::atomic<uint32_t> g_zero_drift_mode[kChannels]{};
std::atomic<uint32_t> g_dpd_sensitivity{2}, g_sensor_bar_position{1};

bool valid_channel(uint32_t chan) { return chan < kChannels; }

} // namespace

HLE(WPADInit) {
    if (g_initialized.load(std::memory_order_relaxed)) return;
    // padscore 0x0200d5b8 supplies these four bytes if the UC read fails.
    auto &db = ucdb();
    db.seed("rmtCfg", {{"sensitivity", UcType::UnsignedByte, {2}}, {"sbPos", UcType::UnsignedByte, {1}},
                       {"volume", UcType::UnsignedByte, {63}}, {"vibrator", UcType::UnsignedByte, {1}}}, "7777");
    g_dpd_sensitivity = std::clamp<unsigned>(db.read("rmtCfg.sensitivity", 1)[0], 1, 5);
    g_sensor_bar_position = std::min<unsigned>(db.read("rmtCfg.sbPos", 1)[0], 1);
    g_speaker_volume = std::min<unsigned>(db.read("rmtCfg.volume", 1)[0], 127);
    g_motor_enabled = db.read("rmtCfg.vibrator", 1)[0];
    g_initialized.store(true, std::memory_order_relaxed);
}
HLE_UNLOCKED(WPADShutdown) {} // padscore 0x0200E00C returns immediately.
HLE(KPADInitEx) { impl_WPADInit(c); }
HLE(KPADInit) { impl_KPADInitEx(c); }
// KPAD restores the WPAD callbacks without clearing its own saved pointers.
HLE_UNLOCKED(KPADShutdown) {}
// The game's default limit (padscore 0x10003BDD), independent of connected devices.
HLE_UNLOCKED(KPADGetGameMaxControllers) { RETURN(4); }
HLE_UNLOCKED(WPADGetStatus) { RETURN(g_initialized.load(std::memory_order_relaxed) ? 1 : 0); }

HLE_UNLOCKED(WPADRead) {
    uint32_t status = ARG(1);
    if (!status) return;
    memset(MEM(status), 0, kWpadStatusSize);
    st8(status + kWpadExtensionOffset, kExtensionNotFound);
    st8(status + kWpadErrorOffset, (uint8_t)kErrorNoController);
}
HLE_UNLOCKED(WPADGetDataFormat) { RETURN(0); } // WPAD_FMT_CORE
HLE_UNLOCKED(WPADSetDataFormat) { RETURN(kErrorNoController); }
HLE_UNLOCKED(WPADSetExtensionCallback) {
    if (!valid_channel(ARG(0))) RETURN(0);
    RETURN(g_callbacks->extension[ARG(0)].exchange(ARG(1)));
}
HLE_UNLOCKED(WPADSetAutoSleepTime) { g_callbacks->sleep_minutes = uint8_t(ARG(0)); }
HLE_UNLOCKED(WPADResetAutoSleepTimeCount) {
    if (valid_channel(ARG(0))) g_callbacks->last_activity[ARG(0)] = os_ticks();
}
HLE_UNLOCKED(WPADDeleteControllerOrder) { RETURN(1); }
HLE_UNLOCKED(WPADIsMplsIntegrated) { RETURN(0); }
HLE_UNLOCKED(WPADIsMplsAttached) {
    if (valid_channel(ARG(0)) && ARG(2)) guest_call(c, ARG(2), ARG(0), kErrorNoController);
    RETURN(kErrorNoController);
}
HLE_UNLOCKED(WPADGetBatteryLevel) { RETURN(0); }
HLE_UNLOCKED(WPADDisconnect) {}
HLE_UNLOCKED(WPADControlMotor) {}
HLE_UNLOCKED(WPADEnableURCC) {}
HLE_UNLOCKED(WPADControlDpd) { RETURN(kErrorNoController); }
HLE_UNLOCKED(WPADControlSpeaker) { RETURN(kErrorNoController); }
HLE_UNLOCKED(WPADIsSpeakerEnabled) { RETURN(0); }
HLE_UNLOCKED(WPADGetSpeakerVolume) { RETURN(g_speaker_volume.load(std::memory_order_relaxed)); }
HLE_UNLOCKED(WPADSetSpeakerVolume) { g_speaker_volume.store(std::min(ARG(0), 127u), std::memory_order_relaxed); }
HLE_UNLOCKED(WPADIsMotorEnabled) { RETURN(g_motor_enabled.load(std::memory_order_relaxed)); }
HLE_UNLOCKED(WPADEnableMotor) { g_motor_enabled.store(ARG(0), std::memory_order_relaxed); }
HLE_UNLOCKED(WPADCanSendStreamData) { RETURN(0); }
HLE_UNLOCKED(WPADSendStreamData) { RETURN(kErrorNoController); }

// Nothing consumes the ADPCM output without a Wii Remote, so it is zeroed.
HLE_UNLOCKED(WENCGetEncodeData) {
    uint32_t params = ARG(0), continuing = ARG(1), count = ARG(3), out = ARG(4);
    if (params && !continuing) memset(MEM(params), 0, 32);
    if (out) memset(MEM(out), 0, (count + 1) / 2);
    RETURN(count);
}

// Searching for a controller to pair never finds one, so it stays busy until cancelled.
HLE_UNLOCKED(WPADStartSyncDevice) {
    g_sync_busy.store(true, std::memory_order_relaxed);
    RETURN(1);
}
HLE_UNLOCKED(WPADCancelSyncDevice) {
    g_sync_busy.store(false, std::memory_order_relaxed);
    RETURN(1);
}
HLE_UNLOCKED(WPADStartClearDevice) { RETURN(1); }
HLE_UNLOCKED(WPADIsBusyForSync) { RETURN(g_sync_busy.load(std::memory_order_relaxed) ? 1 : 0); }
HLE_UNLOCKED(WPADSetSyncDeviceCallback) { g_callbacks->sync.store(ARG(0), std::memory_order_relaxed); }

// Setters change the active configuration until WPADSaveConfig.
HLE_UNLOCKED(WPADGetDpdSensitivity) { RETURN(g_dpd_sensitivity.load(std::memory_order_relaxed)); }
HLE_UNLOCKED(WPADSetDpdSensitivity) { g_dpd_sensitivity.store(ARG(0), std::memory_order_relaxed); }
HLE_UNLOCKED(WPADGetSensorBarPosition) { RETURN(g_sensor_bar_position.load(std::memory_order_relaxed)); }
HLE_UNLOCKED(WPADSetSensorBarPosition) { g_sensor_bar_position.store(ARG(0), std::memory_order_relaxed); }
HLE(WPADSaveConfig) {
    const uint8_t values[] = {uint8_t(g_dpd_sensitivity.load()), uint8_t(g_sensor_bar_position.load()),
                              uint8_t(g_speaker_volume.load()), uint8_t(g_motor_enabled.load())};
    const UcDb::WriteOp ops[] = {{"rmtCfg.sensitivity", UcType::UnsignedByte, 1, values},
                                 {"rmtCfg.sbPos", UcType::UnsignedByte, 1, values + 1},
                                 {"rmtCfg.volume", UcType::UnsignedByte, 1, values + 2},
                                 {"rmtCfg.vibrator", UcType::UnsignedByte, 1, values + 3}};
    bool results[4];
    ucdb().write_batch(ops, 4, results);
    RETURN(results[0] && results[1] && results[2] && results[3]);
}

// 0x02010688 enables balance board calibration and sends it to the IOS: -10 before WPADInit
// (0x020192DC), otherwise the IOS result, taken as success since no board is involved.
HLE_UNLOCKED(WPADEnableWBC) {
    constexpr int32_t kNotInitialized = -10;
    RETURN(g_initialized.load(std::memory_order_relaxed) ? 0 : (uint32_t)kNotInitialized);
}
// 0x0200E030 only logs that the call is deprecated.
HLE_UNLOCKED(WPADRegisterAllocator) {}

// Returns the previous callback. No controller connects, so it is never called.
HLE_UNLOCKED(KPADSetConnectCallback) {
    uint32_t chan = ARG(0);
    if (!valid_channel(chan)) RETURN(0);
    RETURN(g_callbacks->connect[chan].exchange(ARG(1), std::memory_order_relaxed));
}
HLE_UNLOCKED(KPADSetMplsZeroDriftMode) {
    uint32_t chan = ARG(0);
    if (!valid_channel(chan)) return;
    g_zero_drift_mode[chan].store(ARG(1), std::memory_order_relaxed);
}
HLE_UNLOCKED(KPADGetMplsZeroDriftMode) {
    uint32_t chan = ARG(0);
    if (!valid_channel(chan)) RETURN(0);
    RETURN(g_zero_drift_mode[chan].load(std::memory_order_relaxed));
}
// Only reached after WPADProbe succeeds. The output layout is unknown, so nothing is written.
HLE_UNLOCKED(WPADGetCalibratedDPDObject) { RETURN(0); }
HLE_UNLOCKED(KPADGetMplsWorkSize) { RETURN(kMplsWorkSize); }
HLE_UNLOCKED(KPADEnableMpls) {
    if (valid_channel(ARG(0))) g_callbacks->mpls_mode[ARG(0)] = uint8_t(ARG(1));
}
HLE_UNLOCKED(KPADDisableMpls) {
    if (valid_channel(ARG(0))) g_callbacks->mpls_mode[ARG(0)] = 0;
}
HLE_UNLOCKED(KPADGetMplsStatus) { RETURN(0); }
HLE_UNLOCKED(KPADIsEnableMplsDpdRevise) { c->f[1] = -1.0; }

// Processing parameters for data that never arrives.
HLE_UNLOCKED(KPADSetMplsWorkarea) {}
// No remote samples reach the motion filters or button repeat logic.
HLE_UNLOCKED(KPADReset) {}
HLE_UNLOCKED(KPADSetHoriParam) {}
HLE_UNLOCKED(KPADSetDistParam) {}
HLE_UNLOCKED(KPADSetAccParam) {}
HLE_UNLOCKED(KPADSetBtnRepeat) {}
HLE_UNLOCKED(KPADDisableMplsZeroPlay) {}
HLE_UNLOCKED(KPADEnableMplsAccRevise) {}
HLE_UNLOCKED(KPADSetMplsAccReviseParam) {}
HLE_UNLOCKED(KPADEnableDPD) {}
HLE_UNLOCKED(KPADDisableDPD) {}
HLE_UNLOCKED(KPADEnableMplsDirRevise) {}
HLE_UNLOCKED(KPADDisableMplsDirRevise) {}
HLE_UNLOCKED(KPADEnableMplsDpdRevise) {}
HLE_UNLOCKED(KPADDisableMplsDpdRevise) {}
HLE_UNLOCKED(KPADEnableStickCrossClamp) {}
HLE_UNLOCKED(KPADSetMplsDirReviseBase) {}
HLE_UNLOCKED(KPADSetMplsDirReviseParam) {}
HLE_UNLOCKED(KPADSetMplsDirection) {}
HLE_UNLOCKED(KPADSetMplsDpdReviseParam) {}
HLE_UNLOCKED(KPADSetPosParam) {}
