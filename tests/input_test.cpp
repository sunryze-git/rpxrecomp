#include "runtime.h"
#include <cassert>
#include <filesystem>
#include <unistd.h>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/input.cpp"
#include "../runtime/hle_wpad.cpp"
#include "../runtime/hle_drc.cpp"

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
void ppc_no_process(const char *) { abort(); }
bool kernel::in_foreground() { return true; }
bool g_home_menu, g_system;
int g_home_presses;
constexpr uint64_t kHomeMenuTitle = 0x000500301001020Aull;
std::vector<uint64_t> g_missing;
bool kernel::has_home_menu() { return g_home_menu; }
uint64_t kernel::home_menu_title() { return kHomeMenuTitle; }
bool kernel::system_mode() { return g_system; }
void iosu::press_home_button(const Process &) { g_home_presses++; }
void display::missing_title(uint64_t title) { g_missing.push_back(title); }
void log_line(const char *, ...) {}
void sched_enter() {}
void sched_leave() {}
uint32_t guest_call(PPCContext *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { abort(); }
UcDb &ucdb() {
    static UcDb db("");
    return db;
}

auto &types() {
    static std::vector<std::pair<void *(*)(), void (*)(void *)>> registered;
    return registered;
}
size_t process_local_register(void *(*create)(), void (*destroy)(void *)) {
    types().emplace_back(create, destroy);
    return types().size() - 1;
}
Process::Process(bool) {
    for (size_t i = 0; i < types().size(); ++i) locals[i] = types()[i].first();
}
Process::~Process() {
    for (size_t i = 0; i < types().size(); ++i) types()[i].second(locals[i]);
}

uint32_t call(ppc_func_t *fn, std::initializer_list<uint32_t> args = {}) {
    PPCContext cpu{};
    std::copy(args.begin(), args.end(), &cpu.r[3]);
    fn(&cpu);
    return cpu.r[3];
}

// A replay gives back each recorded sample in order, then the live one, and never overwrites a recording.
void check_recording() {
    using input_recording::Recording;
    const auto path = (std::filesystem::temp_directory_path() / ("input_test." + std::to_string(getpid()))).string();
    std::filesystem::remove(path);
    auto sample = [](uint32_t n) {
        input_recording::Sample s{n, n * 0.25f, -1, 0, 1, n & 1, n * 10, n * 20, {}};
        s.motion.move({n * 0.01f, 0, 0}, 0.5f);
        return s;
    };
    auto same = [](const input_recording::Sample &a, const input_recording::Sample &b) { return !memcmp(&a, &b, sizeof a); };
    {
        Recording record(path.c_str(), nullptr);
        for (uint32_t n = 0; n < 3; ++n) {
            auto s = sample(n);
            record.apply(s);
            assert(same(s, sample(n)));
        }
    }
    const auto size = std::filesystem::file_size(path);
    Recording replay(path.c_str(), path.c_str());
    for (uint32_t n = 0; n < 5; ++n) {
        auto s = sample(9);
        replay.apply(s);
        assert(same(s, sample(n < 3 ? n : 9)));
    }
    assert(std::filesystem::file_size(path) == size);
    std::filesystem::remove(path);
}

// Calibration reads the controller too, so a replay must feed it the recorded samples.
void check_calibration_replay(uint8_t *memory) {
    using input_recording::Recording;
    const auto path = (std::filesystem::temp_directory_path() / ("input_test_cal." + std::to_string(getpid()))).string();
    std::filesystem::remove(path);
    constexpr uint32_t out = 512, kStatus = 0xAC;
    auto run = [&](const display::pad::Sample &live) {
        Process process;
        process.mem = memory;
        ProcessScope scope(&process);
        g_input.controller.update(live);
        call(impl_VPADRead, {0, out, 1, 0});
        for (int i = 0; i < 9; ++i) stf32(320 + i * 4, i % 4 == 0);
        call(impl_VPADSetStickOrigin, {0});
        call(impl_VPADSetGyroAngle, {0});
        call(impl_VPADSetGyroDirection, {0, 320});
        call(impl_VPADRead, {0, out, 1, 0});
        return std::vector<uint8_t>(memory + out, memory + out + kStatus);
    };
    display::pad::Sample held;
    held.pad.left_y = 0.75f;
    held.motion.move({-0.125f, 0, 0}, 0.25f);
    recording() = Recording(path.c_str(), nullptr);
    const auto recorded = run(held);
    recording() = Recording(nullptr, path.c_str());
    assert(run({}) == recorded);
    recording() = Recording(nullptr, nullptr);
    g_input.controller.update({});
    std::filesystem::remove(path);
}

int main() {
    check_recording();
    Process process;
    tls_process = &process;
    uint8_t memory[1024]{};
    process.mem = ppc_mem = memory;
    st16(10, 600);
    assert(call(impl_VPADCalcTPCalibrationParam, {64, 300, 3695, 100, 100, 2300, 2695, 1100}) == 1);
    assert(ld16(64) == 100 && ld16(66) == 200 && ldf32(68) == 0.5 && ldf32(72) == 0.5);
    assert(call(impl_VPADCalcTPCalibrationParam, {64, 300, 3695, 100, 100, 399, 2695, 1100}) == UINT32_MAX);
    call(impl_VPADSetTPCalibrationParam, {0, 64});
    st32(80, (2300u << 16) | 2695);
    st32(84, 0x00010002);
    call(impl_VPADGetTPCalibratedPointEx, {0, 0, 88, 80});
    assert(ld16(88) == 1650 && ld16(90) == 900 && ld32(92) == 0x00010002);
    call(impl_VPADGetTPCalibratedPointEx, {0, 1, 88, 80});
    assert(ld16(88) == 1100 && ld16(90) == 600 && ld32(92) == 0x00010002);
    call(impl_VPADGetTPCalibratedPointEx, {0, 2, 88, 80});
    assert(ld16(88) == 733 && ld16(90) == 400 && ld32(92) == 0x00010002);
    call(impl_VPADGetTPCalibratedPoint, {0, 80, 80});
    assert(ld16(80) == 1100 && ld16(82) == 600 && ld32(84) == 0x00010002);
    call(impl_VPADResetTPToDefault, {0});
    call(impl_VPADGetTPCalibratedPoint, {0, 88, 80});
    assert(ld64(88) == ld64(80));
    assert(!call(impl_VPADWriteTPCalibrationValueToEEPROM, {0, 300, 3695, 100, 100, 2300, 2695, 1100}));
    call(impl_VPADGetTPCalibrationParam, {0, 96});
    assert(ldf32(104) > 0);
    {
        Process other;
        other.mem = memory;
        ProcessScope scope(&other);
        call(impl_VPADGetTPCalibrationParam, {0, 108});
        assert(!memcmp(memory + 96, memory + 108, 12));
    }
    check_calibration_replay(memory);
    call(impl_VPADResetTPToDefault, {0});
    call(impl_VPADStartAccCalibration, {0, 0x1200});
    for (int n = 0; n < 29; ++n) assert(!calibration_sample());
    assert(calibration_sample() == 0x1200 && !calibration_sample());
    call(impl_VPADStartAccCalibration, {0, 0x1200});
    assert(!call(impl_VPADResetAccToDefault, {0}));
    assert(!g_acc->callback);
    PPCContext gyro{};
    impl_VPADDisableGyroAccRevise(&gyro);
    impl_VPADIsEnableGyroAccRevise(&gyro);
    assert(gyro.f[1] == -1);
    impl_VPADEnableGyroAccRevise(&gyro);
    impl_VPADIsEnableGyroAccRevise(&gyro);
    assert(gyro.f[1] == 0);
    constexpr uint32_t out = 512;
    auto read = [&] { assert(call(impl_VPADRead, {0, out, 1, 0}) == 1); };
    read();
    assert(ldf32(out + 0x20) < 0 && ldf32(out + 0x24) < 0);
    assert(std::abs(ldf32(out + 0x28) - 1) < 1e-6 && ldf32(out + 0x2C) == 0);
    assert(ldf32(out + 0x34) > 0 && ldf32(out + 0x38) == 0 && ldf32(out + 0x44) == 0);
    assert(ldf32(out + 0x6C) == 1 && ldf32(out + 0x88) == -ldf32(out + 0x24));
    display::pad::Sample sample;
    sample.pad.left_y = 0.75f;
    sample.motion.move({-0.125f, 0, 0}, 0.25f);
    g_input.controller.update(sample);
    read();
    assert(ldf32(out + 0x10) == 0.75f && ldf32(out + 0x2C) > 0);
    assert(ldf32(out + 0x38) == -0.5f && ldf32(out + 0x44) == -0.125f);
    call(impl_VPADSetStickOrigin, {0});
    call(impl_VPADSetGyroAngle, {0});
    impl_VPADDisableGyroAccRevise(&gyro);
    for (int i = 0; i < 9; ++i) stf32(320 + i * 4, i % 4 == 0);
    call(impl_VPADSetGyroDirection, {0, 320});
    read();
    assert(ldf32(out + 0x10) == 0 && ldf32(out + 0x2C) == 0 && ldf32(out + 0x44) == 0);
    assert(std::abs(ldf32(out + 0x7C) - 1) < 1e-6 && std::abs(ldf32(out + 0x88)) < 1e-6);
    impl_VPADEnableGyroAccRevise(&gyro);
    for (int i = 0; i < 300; ++i) read();
    assert(std::abs(ldf32(out + 0x88) + ldf32(out + 0x24)) < 0.001);
    // Gravity that keeps disagreeing with the pose corrects the direction every read. It must stay a rotation.
    for (int i = 0; i < 20000; ++i) {
        float tilt = i % 2 ? 0.3f : -0.3f;
        sample.motion.acc = {tilt, -std::cos(tilt), std::sin(tilt) * 0.5f};
        g_input.controller.update(sample);
        read();
    }
    display::pad::Vec3 axes[3];
    for (int a = 0; a < 3; ++a)
        axes[a] = {float(ldf32(out + 0x6C + a * 12)), float(ldf32(out + 0x70 + a * 12)),
                   float(ldf32(out + 0x74 + a * 12))};
    for (int a = 0; a < 3; ++a) {
        assert(std::abs(axes[a].length() - 1) < 1e-5);
        assert(std::abs(axes[a].dot(axes[(a + 1) % 3])) < 1e-5);
    }
    // Touch coordinates are valid only while something touches the screen, in all three entries.
    for (const bool touched : {false, true, false}) {
        g_input.touched = touched;
        read();
        for (uint32_t entry = out + 0x52; entry < out + 0x6A; entry += 8) {
            assert(ld16(entry + 4) == touched);
            assert(ld16(entry + 6) == (touched ? 0 : 3));
        }
    }
    // HOME reaches the console software only when it has a HOME Menu to open, once for each press.
    for (auto [menu, system] : {std::pair{true, true}, {false, true}, {false, false}}) {
        g_home_menu = menu;
        g_system = system;
        g_input.buttons = kButtonHome;
        read();
        read();
        g_input.buttons = 0;
        read();
    }
    assert(g_home_presses == 1);
    assert((g_missing == std::vector<uint64_t>{kHomeMenuTitle, 0}));
    assert(!call(impl_WPADSetExtensionCallback, {0, 0x2000}));
    assert(call(impl_WPADSetExtensionCallback, {0, 0}) == 0x2000);
    assert(!call(impl_WPADGetStatus));
    call(impl_KPADInit);
    assert(call(impl_WPADGetStatus) == 1);
    assert(call(impl_WPADGetDpdSensitivity) == 2 && call(impl_WPADGetSensorBarPosition) == 1);
    assert(call(impl_WPADGetSpeakerVolume) == 63 && call(impl_WPADIsMotorEnabled) == 1);
    assert(ucdb().read("rmtCfg.volume", 1)[0] == 63);
    assert(ucdb().file_text("rmtCfg").find("<rmtCfg type=\"complex\" access=\"7777\">") != std::string::npos);
    assert(call(impl_KPADGetGameMaxControllers) == 4);
    st32(0x80, 0x12345678);
    st32(0x84, 0xAAAAAAAA);
    assert(call(impl_KPADRead, {1, 0x80, 1, 0x84}) == 0);
    assert(ld32(0x80) == 0x12345678 && ld32(0x84) == 0xAAAAAAAA);
    assert(call(impl_KPADReadEx, {1, 0x80, 1, 0x84}) == 0 && ld32(0x84) == uint32_t(-2));
    call(impl_KPADSetConnectCallback, {1, 0x1000});
    call(impl_KPADShutdown);
    call(impl_WPADShutdown);
    assert(call(impl_WPADGetStatus) == 1);
    assert(call(impl_KPADSetConnectCallback, {1, 0x2000}) == 0x1000);

    st32(0x80, 0xFFFFFFFF);
    assert(call(impl_CCRSysCaffeineGetNotificationReadCount, {0x80}) == 0);
    assert(ld32(0x80) == 0x0000FFFF);
    assert(call(impl_CCRSysCaffeineSetNotificationReadCount, {0x1234}) == 0);
    assert(call(impl_CCRSysCaffeineGetNotificationReadCount, {0x80}) == 0);
    assert(ld32(0x80) == 0x1234FFFF);

    call(impl_WPADSetSpeakerVolume, {140});
    assert(call(impl_WPADGetSpeakerVolume) == 127);
    call(impl_WPADSetSpeakerVolume, {60});
    assert(call(impl_WPADGetSpeakerVolume) == 60 && !call(impl_WPADIsSpeakerEnabled));
    assert(ucdb().read("rmtCfg.volume", 1)[0] == 63);
    assert(call(impl_WPADSaveConfig) && ucdb().read("rmtCfg.volume", 1)[0] == 60);
    call(impl_WPADEnableMotor, {1});
    assert(call(impl_WPADIsMotorEnabled) == 1);
    using namespace std::chrono_literals;
    st8(0x90, 0xA0);
    st8(0x91, 0x01);
    call(impl_VPADControlMotor, {0, 0x90, 2});
    assert(g_input.rumble.on());
    call(impl_VPADStopMotor, {0});
    assert(!g_input.rumble.on());
    display::pad::Rumble rumble;
    const auto t0 = std::chrono::steady_clock::now();
    rumble.play({0xA0, 0x01}, t0);
    assert(rumble.on(t0) && !rumble.on(t0 + 17ms) && rumble.on(t0 + 34ms) && !rumble.on(t0 + 51ms));
    assert(!rumble.on(t0 + 16 * 17ms - 1ms) && rumble.on(t0 + 16 * 17ms - 17ms) && !rumble.on(t0 + 17 * 17ms));
    assert(call(impl_CCRSysSetLCDMode, {5}) == 0);
    assert(call(impl_CCRSysSetCurrentLCDMode, {6}) == UINT32_MAX);
    assert(call(impl_CCRSysGetCurrentLCDMode, {0x80}) == 0 && ld32(0x80) == 5);
    assert(call(impl_CCRSysSetLCDCabcMode, {1}) == 0);
    assert(call(impl_CCRSysSetLCDCabcMode, {2}) == UINT32_MAX);
    assert(call(impl_CCRSysGetLCDCabcMode, {0x80}) == 0 && ld32(0x80) == 1);
    call(impl_CCRSysInit);
    assert(ucdb().file_text("DRCCfg").find("<DRCCfg type=\"complex\" access=\"7777\">") != std::string::npos);
    assert(ucdb().get_u32("DRCCfg.audioMode") == 2 && ucdb().get_u32("DRCCfg.messageLED") == 1);
    assert(ucdb().contains("DRCCfg.remote0.vendor") && ucdb().contains("DRCCfg.remote1.signalId"));
    assert(call(impl_CCRSysGetRumbleMode, {0x80}) == 0 && ld32(0x80) == 1);
    assert(call(impl_CCRSysSetRumbleMode, {0}) == 0);
    call(impl_CCRSysInit);
    assert(call(impl_CCRSysGetRumbleMode, {0x80}) == 0 && !ld32(0x80));
    call(impl_VPADControlMotor, {0, 0x90, 2});
    assert(!g_input.rumble.on());

    assert(call(impl_CCRSysWlGetWorkSize) == 496);
    assert(call(impl_CCRSysWlUpdateCondition, {0x80}) == uint32_t(-100));
    memset(memory + 0x100, 0xFF, 500);
    call(impl_CCRSysWlSetWorkarea, {0x100});
    assert(!ld32(0x100) && !ld32(0x100 + 492) && ld32(0x100 + 496) == UINT32_MAX);
    assert(call(impl_CCRSysWlUpdateCondition, {0x80}) == uint32_t(-102));
    assert(call(impl_CCRSysWlChannelScan, {0x20, 0x300}) == uint32_t(-102));
    assert(call(impl_CCRSysWlGetChannelStats, {0x20, 0x300, 0}) == uint32_t(-103));
    st8(0x300 + 180, 2);
    st32(0x300, 1);
    st32(0x310, 2);
    assert(call(impl_CCRSysWlGetChannelStats, {0x20, 0x300, 2}) == 0 && ld32(0x20) == 2);
    assert(call(impl_CCRSysWlGetChannelStats, {0x20, 0x300, 1}) == 0 && ld32(0x20) == 1);
    st32(0x100, 1);
    assert(call(impl_CCRSysWlUpdateCondition, {0x80}) == uint32_t(-104));
    call(impl_CCRSysWlSetWorkarea, {0});
    assert(call(impl_CCRSysWlUpdateCondition, {0x80}) == uint32_t(-100));
}
