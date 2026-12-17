// GamePad hardware services: vpad extras, vpadbase, nn_ccr and nsysccr (pairing and settings), mic.
// The simulated console has one GamePad on channel 0, already paired and with no TV remote set up.
// The microphone follows mic.rpl: the physical pad's audio, or silence without one, in a guest ring.
#include "drh_backend.h"
#include "runtime.h"
#include "ucdb.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

namespace {

// Values as wut's vpad/input.h and mic/mic.h number them.
constexpr uint32_t kGyroZeroDriftStandard = 1;
constexpr int32_t kNoRemoteInfo = -3;
// MICError values as mic.rpl returns them.
constexpr int32_t kMicError = -1, kMicErrorInvalidHandle = -2, kMicErrorUnavailable = -3, kMicErrorAlreadyDone = -5;
constexpr int32_t kMicErrorNotOpen = -6;
constexpr int32_t kMicErrorNotInitialized = -7, kMicErrorNotAttached = -8;
constexpr int32_t kMicErrorOverConsume = -81, kMicErrorRingTooSmall = -85;
// MICStatus.state: bit 0 is set whenever the ring query succeeds, bit 1 while open, bit 2 while the DRC
// is attached (wut names none of them).
constexpr uint32_t kMicStateQueried = 1 << 0, kMicStateOpen = 1 << 1, kMicStateAttached = 1 << 2;
// MICGetState and MICSetState ids (mic.rpl's own numbering).
constexpr uint32_t kMicStateRate = 0, kMicStateGain = 1, kMicStateEchoCancel = 7, kMicStateAutoSelect = 8;
constexpr uint32_t kMicStateSoftwareGain = 9;
constexpr uint32_t kMicOutputRate = 32000, kMicInputRate = 16000;
constexpr uint32_t kMicMinRingBytes = 0xc10, kMicFreeBytes = 4;
// Bits of the pad's microphone mode byte (CDC SysSetMicrophoneMode and SysGetMicrophoneMode).
constexpr uint8_t kMicModeEchoCancel = 0x04, kMicModeAutoSelect = 0x08;
constexpr uint32_t kCmdSetMicrophoneMode = 410, kCmdGetMicrophoneMode = 411;

// What mic.rpl's MICInit designs for order 4, 1 dB of ripple and a cutoff of 0.22 of the output rate: two
// biquads, each with numerator (1, 2, 1) scaled by its gain g and the poles' a1 and a2.
constexpr double kMicSectionGain[2] = {0.33306500200884442, 0.1013358792461075};
constexpr double kMicSectionA1[2] = {-0.4278805157189185, -0.97258169117906068};
constexpr double kMicSectionA2[2] = {0.76014052375429608, 0.37792520816349068};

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

// The handle of a microphone is its instance number. Instance 1 is a valid DRC slot with nothing attached.
// The filter state and the software gain last from MICInit to MICUninit, not from open to close.
struct Microphone {
    bool initialized = false, open = false;
    uint32_t ring = 0, ring_bytes = 0, read = 0, write = 0;  // guest address, size and byte indices
    std::map<int32_t, uint32_t> states;
    uint8_t mode = 0;  // the pad's mode byte as last read or written
    bool set_echo_cancel = false, set_auto_select = false;
    double section_state[2][2] = {};
    double gain = kMicSectionGain[0] * kMicSectionGain[1];  // the sections' gains and the software gain
    uint64_t last_time = 0, fraction = 0;  // guest time of the last fill, and its remainder in ticks * rate
    uint64_t link_epoch = 0;  // the link the pad was told to stream to (drh::Backend::link_epoch), 0 for none
    Microphone() = default;
    // The process is gone: the pad's stream goes off. No CDC traffic, so the mode bits stay as they are.
    ~Microphone() {
        if (open) drh_backend().set_microphone(false);
    }
};
ProcessLocal<Microphone> g_mic;

// Every function but MICInit: the handle, or the error.
Microphone *mic_from_handle(int32_t handle, int32_t &error) {
    if (handle != 0) {
        error = kMicErrorInvalidHandle;
        return nullptr;
    }
    if (!g_mic->initialized) {
        error = kMicErrorNotInitialized;
        return nullptr;
    }
    return &*g_mic;
}
#define MIC_FROM_HANDLE(mic)                          \
    int32_t mic_error = 0;                            \
    Microphone *mic = mic_from_handle(int32_t(ARG(0)), mic_error); \
    if (!mic) RETURN(mic_error)
// After the runtime lock was released: another guest thread may have uninitialized the microphone.
#define MIC_AGAIN(mic)                                     \
    do {                                                   \
        int32_t again_error = 0;                           \
        mic = mic_from_handle(int32_t(ARG(0)), again_error); \
        if (!mic) RETURN(again_error);                     \
    } while (0)

// One 16 kHz sample becomes two 32 kHz ones: the sample is held and run through both biquads (direct
// form II, each multiply-add fused as the console's code does) and the result is the top half of the
// int32 it converts to.
void mic_process(Microphone &mic, int16_t sample, int16_t out[2]) {
    double x = double(int32_t(sample) * 65536) * mic.gain;
    for (int hold = 0; hold < 2; ++hold) {
        double y = x;
        for (int i = 0; i < 2; ++i) {
            double &s0 = mic.section_state[i][0], &s1 = mic.section_state[i][1];
            double w = std::fma(-kMicSectionA2[i], s1, std::fma(-kMicSectionA1[i], s0, y));
            y = std::fma(1.0, s1, std::fma(2.0, s0, w));
            s1 = s0;
            s0 = w;
        }
        int32_t t = y != y ? INT32_MIN : y >= 2147483647.0 ? INT32_MAX : y <= -2147483648.0 ? INT32_MIN : int32_t(y);
        out[hold] = int16_t(t >> 16);
    }
}

uint64_t mic_available_bytes(const Microphone &mic) {
    return (uint64_t(mic.write) + mic.ring_bytes - mic.read) % mic.ring_bytes;
}

// Four bytes always stay free: a write that would leave fewer drops the oldest data.
void mic_write(Microphone &mic, int16_t sample) {
    uint64_t free_bytes = mic.ring_bytes - mic_available_bytes(mic);
    if (free_bytes < 2 + kMicFreeBytes) mic.read = uint32_t((mic.read + (2 + kMicFreeBytes - free_bytes)) % mic.ring_bytes);
    st16(mic.ring + mic.write, uint16_t(sample));
    mic.write = (mic.write + 2) % mic.ring_bytes;
}

// The positions after `inputs` more input samples, without writing them: the ring moves as if every output
// had been written. Silence this long has decayed the filter to nothing.
void mic_skip(Microphone &mic, uint64_t inputs) {
    uint64_t bytes = inputs * 4;
    uint64_t available = std::min<uint64_t>(mic_available_bytes(mic) + bytes, mic.ring_bytes - kMicFreeBytes);
    mic.write = uint32_t((mic.write + bytes) % mic.ring_bytes);
    mic.read = uint32_t((mic.write + mic.ring_bytes - available) % mic.ring_bytes);
    memset(mic.section_state, 0, sizeof mic.section_state);
}

// The ring is filled when the program looks at it (no host thread writes guest memory). The pad's queue is
// taken whole; without a pad the guest time since the last fill becomes zero samples at the input rate.
void mic_fill(Microphone &mic) {
    if (!mic.open) return;
    std::vector<int16_t> input;
    uint64_t now = os_time();
    uint64_t epoch = drh_backend().link_epoch();
    if (epoch != mic.link_epoch) {  // the radio installed, replaced or lost the link since the last fill
        mic.link_epoch = epoch;
        mic.fraction = 0;
        mic.last_time = now;
        if (epoch) drh_backend().set_microphone(true);
    }
    if (epoch) {
        drh_backend().take_microphone(input);
    } else {
        unsigned __int128 total = mic.fraction + (unsigned __int128)(now > mic.last_time ? now - mic.last_time : 0) * kMicInputRate;
        uint64_t count = uint64_t(total / kTicksPerSecond), keep = mic.ring_bytes / 4 + 1;  // enough to overwrite the ring
        mic.fraction = uint64_t(total % kTicksPerSecond);
        if (count > keep) {
            mic_skip(mic, count - keep);
            count = keep;
        }
        input.assign(count, 0);
    }
    mic.last_time = now;
    for (int16_t sample : input) {
        int16_t out[2];
        mic_process(mic, sample, out);
        mic_write(mic, out[0]);
        mic_write(mic, out[1]);
    }
}

// The pad's mode byte, over CDC without the runtime lock: another guest thread runs meanwhile, so callers
// look at the microphone again afterwards. False when the pad did not answer.
bool mic_read_pad_mode(uint8_t &mode) {
    bool locked = sched_unlock_raw();
    drh::Answer answer = drh_backend().perform_wait(kCmdGetMicrophoneMode, drh::Dest::Drc0, {});
    sched_relock_raw(locked);
    if (answer.result != 0 || answer.payload().size() != 1) return false;
    mode = answer.payload()[0];
    return true;
}
bool mic_write_pad_mode(uint8_t mode) {
    bool locked = sched_unlock_raw();
    drh::Answer answer = drh_backend().perform_wait(kCmdSetMicrophoneMode, drh::Dest::Drc0, {mode});
    sched_relock_raw(locked);
    return answer.result == 0;
}

// Takes `bits` out of the pad's mode byte. It touches no microphone state, so it can follow a reset.
void mic_clear_mode_bits(uint8_t bits) {
    uint8_t mode;
    if (bits && mic_read_pad_mode(mode) && (mode & bits)) mic_write_pad_mode(mode & ~bits);
}

// The pad's stream goes off and the library lets go of its mode bits, which are returned for mic_clear_mode_bits
// to hand back to the pad (a local mode byte is cleared here).
uint8_t mic_stop(Microphone &mic) {
    if (mic.open) {
        drh_backend().set_microphone(false);
        mic.open = false;
        mic.link_epoch = 0;
    }
    uint8_t owned = (mic.set_echo_cancel ? kMicModeEchoCancel : 0) | (mic.set_auto_select ? kMicModeAutoSelect : 0);
    mic.set_echo_cancel = mic.set_auto_select = false;
    if (!drh_backend().has_link()) {
        mic.mode &= ~owned;
        return 0;
    }
    return owned;
}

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

// The GamePad is already paired, so pairing is never in progress.
HLE_UNLOCKED(CCRSysStartPairing) { RETURN(0); }
HLE_UNLOCKED(CCRSysStopPairing) { RETURN(0); }
HLE_UNLOCKED(CCRSysInvalidatePairing) { RETURN(-1); }
HLE_UNLOCKED(CCRSysGetPairingState) { RETURN(drh_backend().pairing_state()); }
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

// The mic functions return a MICError. MICInit returns the handle, or -1 with the error in *err.
HLE(MICInit) {
    uint32_t instance = ARG(0), workmem = ARG(2), error = ARG(3);
    if (!error) RETURN(-1);
    int32_t result = 0;
    uint32_t samples = workmem ? ld32(workmem) : 0;
    if (instance >= 2 || !workmem) result = kMicErrorInvalidHandle;
    else if (instance == 1 || !drh_backend().associated()) result = kMicErrorNotAttached;
    else if (g_mic->initialized) result = kMicErrorAlreadyDone;
    else if (samples > UINT32_MAX / 2 || samples * 2 < kMicMinRingBytes) result = kMicErrorRingTooSmall;
    st32(error, uint32_t(result));
    if (result) RETURN(-1);
    *g_mic = Microphone{};
    g_mic->initialized = true;
    g_mic->ring = ld32(workmem + 4);
    g_mic->ring_bytes = samples * 2;
    RETURN(0);
}
HLE(MICUninit) {
    MIC_FROM_HANDLE(mic);
    uint8_t owned = mic_stop(*mic);
    *mic = Microphone{};
    mic_clear_mode_bits(owned);
    RETURN(0);
}
HLE(MICOpen) {
    MIC_FROM_HANDLE(mic);
    if (mic->open) RETURN(kMicErrorAlreadyDone);
    mic->open = true;
    mic->last_time = os_time();
    mic->fraction = 0;
    mic->link_epoch = drh_backend().link_epoch();
    if (mic->link_epoch) drh_backend().set_microphone(true);
    RETURN(0);
}
HLE(MICClose) {
    MIC_FROM_HANDLE(mic);
    mic_clear_mode_bits(mic_stop(*mic));
    RETURN(0);
}
// Ids 1 to 4 (gain, read from the pad over UAC on the console, so only while the stream is up) keep the
// value last set; their form on the radio is not known.
HLE(MICGetState) {
    MIC_FROM_HANDLE(mic);
    uint32_t id = ARG(1), value;
    if (id == kMicStateRate) value = kMicOutputRate;
    else if (id >= kMicStateGain && id <= 4) {
        if (!mic->open) RETURN(kMicErrorUnavailable);
        value = mic->states[int32_t(id)];
    } else if (id == kMicStateEchoCancel || id == kMicStateAutoSelect) {
        // A pad that does not answer leaves the last known value.
        uint8_t mode = mic->mode;
        bool read = drh_backend().has_link() && mic_read_pad_mode(mode);
        MIC_AGAIN(mic);
        if (read) mic->mode = mode;
        value = (mic->mode & (id == kMicStateEchoCancel ? kMicModeEchoCancel : kMicModeAutoSelect)) != 0;
    } else RETURN(kMicError);
    if (ARG(2)) st32(ARG(2), value);
    RETURN(0);
}
HLE(MICSetState) {
    MIC_FROM_HANDLE(mic);
    uint32_t id = ARG(1), value = ARG(2);
    if (id == kMicStateGain) {
        if (!mic->open) RETURN(kMicErrorNotOpen);
        mic->states[int32_t(id)] = value;
    } else if (id == kMicStateEchoCancel || id == kMicStateAutoSelect) {
        // Only a bit this call turned on is the library's to hand back on close.
        bool echo = id == kMicStateEchoCancel, on = value != 0, linked = drh_backend().has_link();
        uint8_t bit = echo ? kMicModeEchoCancel : kMicModeAutoSelect, mode = mic->mode;
        if (linked && !mic_read_pad_mode(mode)) RETURN(kMicErrorUnavailable);
        MIC_AGAIN(mic);
        bool had = mode & bit;
        mode = on ? mode | bit : mode & ~bit;
        if (linked && !mic_write_pad_mode(mode)) RETURN(kMicErrorUnavailable);
        int32_t again_error = 0;
        mic = mic_from_handle(int32_t(ARG(0)), again_error);
        if (!mic) {
            // Released while the write was under way: nothing is left to own a bit it turned on.
            if (on && !had) mic_clear_mode_bits(bit);
            RETURN(again_error);
        }
        mic->mode = mode;
        bool &owned = echo ? mic->set_echo_cancel : mic->set_auto_select;
        owned = on && (owned || !had);
    } else if (id == kMicStateSoftwareGain) {
        // The 1/10 is the console's own (a decibel scale would use 1/20 for amplitude).
        mic->gain = (kMicSectionGain[0] * kMicSectionGain[1]) * std::pow(10.0, double(int32_t(value)) / 256.0 / 10.0);
    } else RETURN(kMicError);
    RETURN(0);
}
// MICStatus: state, availableData and bufferPos, both in samples.
HLE(MICGetStatus) {
    MIC_FROM_HANDLE(mic);
    if (!ARG(1)) RETURN(kMicErrorInvalidHandle);
    mic_fill(*mic);
    st32(ARG(1), kMicStateQueried | (mic->open ? kMicStateOpen : 0) | (drh_backend().associated() ? kMicStateAttached : 0));
    st32(ARG(1) + 4, mic_available_bytes(*mic) / 2);
    st32(ARG(1) + 8, mic->read / 2);
    RETURN(0);
}
// Consuming more than is there still moves the read index, past the write index: verified on the console
// (mic.rpl MICSetDataConsumed 0x24e0 with the ring consume at 0x14f8).
HLE(MICSetDataConsumed) {
    MIC_FROM_HANDLE(mic);
    mic_fill(*mic);
    uint32_t samples = ARG(1);
    bool over = samples > mic_available_bytes(*mic) / 2;
    mic->read = uint32_t((mic->read + 2 * uint64_t(samples)) % mic->ring_bytes);
    RETURN(over ? kMicErrorOverConsume : 0);
}
