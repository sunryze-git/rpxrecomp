#include "runtime.h"
#include <atomic>
#include <cassert>
#include <thread>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/input.cpp"
#include "../runtime/hle_wpad.cpp"
#include "../runtime/hle_drc.cpp"

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
void ppc_no_process(const char *) { abort(); }
bool kernel::in_foreground() { return true; }
void iosu::press_home_button(const Process &) { abort(); }
void log_line(const char *, ...) {}
void sched_enter() {}
void sched_leave() {}
uint32_t guest_call(PPCContext *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { abort(); }
uint64_t g_os_time = 0;
uint64_t os_time() { return g_os_time; }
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

// A GamePad that holds one input report and one EEPROM.
class PadLink : public drh::Link {
public:
    std::optional<std::vector<uint8_t>> report;
    std::chrono::milliseconds age{0};
    std::vector<uint8_t> memory;
    drh::LinkStatus status() const override { return {true, true, true, uint8_t(3), 1, 5}; }
    std::vector<std::vector<uint8_t>> sent;
    bool acknowledge = false;
    void command(std::vector<uint8_t> request, std::chrono::milliseconds, std::function<void(drh::CdcReply)> done) override {
        sent.push_back(request);
        if (!acknowledge) return done({drh::kCdcTimeout, {}});
        done({0, {0x7e, 1, request[2], request[3], 0, uint8_t(1 | (request[5] >> 5) << 2), request[6], request[7], 0, 0, 0, 0}});
    }
    std::optional<std::vector<uint8_t>> input(std::chrono::milliseconds *a) const override {
        if (a) *a = age;
        return report;
    }
    std::vector<uint8_t> eeprom() const override { return memory; }
};

static void put_eeprom_record(std::vector<uint8_t> &eeprom, size_t at, uint8_t lo, uint8_t hi, bool valid = true) {
    uint16_t crc = 0xffff;
    for (uint8_t byte : {lo, hi}) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1) ? 0x8408 : 0);
    }
    eeprom[at] = lo;
    eeprom[at + 1] = hi;
    eeprom[at + 2] = uint8_t(crc) ^ !valid;
    eeprom[at + 3] = crc >> 8;
}

static void test_pad_status() {
    Process process;
    tls_process = &process;
    uint8_t memory[1024]{};
    process.mem = ppc_mem = memory;
    constexpr uint32_t out = 512, tick = 0x300, pressed = 0x304;
    auto read = [&](int32_t *error = nullptr) {
        st32(0x2F0, 0x12345678);
        uint32_t n = call(impl_VPADRead, {0, out, 1, 0x2F0});
        if (error) *error = int32_t(ld32(0x2F0));
        return n;
    };

    // The virtual GamePad: a full battery, nothing else.
    assert(read() == 1 && memory[out + 0xA1] == 6);
    for (uint32_t o : {0x90u, 0x94u, 0x98u, 0x9Cu}) assert(!ld32(out + o));
    assert(!memory[out + 0xA0] && !memory[out + 0xA2] && !memory[out + 0xA3] && !memory[out + 0x50]);
    assert(call(impl_VPADBASEGetHeadphoneStatus, {0}) == 0 && call(impl_VPADBASEGetMicStatus, {0}) == 0);
    assert(call(impl_VPADBASEGetLCDStatus, {0}) == 1);
    st32(0x310, 0xAAAAAAAA);
    assert(call(impl_VPADGetLcdMode, {0, 0x310}) == 0 && ld32(0x310) == 1);

    PadLink pad;
    pad.memory.assign(0x300, 0);
    put_eeprom_record(pad.memory, 0x11A, 0x20, 0xC0);
    drh::Backend::get().set_link(&pad);
    // A pad that sent no report, or none under a second old, changes nothing: input flows and the status
    // fields take the no-pad defaults.
    int32_t error = 0;
    g_input.buttons = 0x4;
    auto no_pad_defaults = [&] {
        assert(read(&error) == 1 && error == 0 && ld32(out) == 0x4 && memory[out + 0xA1] == 6);
        for (uint32_t o : {0x90u, 0x94u, 0x98u, 0x9Cu}) assert(!ld32(out + o));
        assert(!memory[out + 0xA0] && !memory[out + 0xA2] && !memory[out + 0xA3] && !memory[out + 0x50]);
    };
    no_pad_defaults();
    pad.report = std::vector<uint8_t>(128, 0);
    pad.age = std::chrono::seconds(2);
    no_pad_defaults();
    assert(call(impl_VPADBASEGetHeadphoneStatus, {0}) == 0);
    g_input.buttons = 0;

    auto &r = *pad.report;
    pad.age = std::chrono::milliseconds(10);
    r[4] = 0x20;
    r[14] = 0x80;
    r[0x49] = 0x30 | 0x0F;
    r[0x4F] = 0x50 | 0x0A;
    r[30] = 0x10, r[31] = 0x02, r[76] = 0;
    r[32] = 0xFF, r[33] = 0xFF, r[77] = 0xFF;
    r[34] = 0x05, r[35] = 0, r[78] = 0;
    assert(read(&error) == 1 && error == 0 && memory[out + 0x50] == 0);
    assert(ld32(out + 0x90) == 1);
    assert(ldf32(out + 0x94) == 528 && ldf32(out + 0x98) == -5 && ldf32(out + 0x9C) == 1);
    assert(memory[out + 0xA0] == 0x80 && memory[out + 0xA1] == 3 && memory[out + 0xA2] == 5);
    assert(memory[out + 0xA3] == (0x80 - 0x20) * 255 / (0xC0 - 0x20));
    r[76] = 0x80;
    read();
    assert(ldf32(out + 0x94) == float(0x800210 - 0x1000000));
    // Slide volume at and beyond the EEPROM limits.
    r[14] = 0x20;
    read();
    assert(memory[out + 0xA3] == 0);
    r[14] = 0xC0;
    read();
    assert(memory[out + 0xA3] == 255);
    // A bad record falls back to the backup copy, then to the defaults.
    r[14] = 0x80;
    put_eeprom_record(pad.memory, 0x11A, 0x20, 0xC0, false);
    put_eeprom_record(pad.memory, 0x19A, 0x40, 0xC0);
    read();
    assert(memory[out + 0xA3] == (0x80 - 0x40) * 255 / (0xC0 - 0x40));
    put_eeprom_record(pad.memory, 0x19A, 0x40, 0xC0, false);
    read();
    assert(memory[out + 0xA3] == (0x80 - 0x10) * 255 / (0xEF - 0x10));
    pad.memory.clear();
    read();
    assert(memory[out + 0xA3] == (0x80 - 0x10) * 255 / (0xEF - 0x10));

    // The getters.
    r[4] = 0x20;
    r[0x51] = 0xFE;
    r[0x4F] = 0x30;
    r[0x4B] = 0x80;
    r[0x31] = 0, r[0x37] = 0;
    r[0x53] = 0x80 | (9 << 2);
    r[0x54] = 0xFE | 1;
    assert(call(impl_VPADBASEGetHeadphoneStatus, {0}) == 1 && call(impl_VPADBASEGetIRCStatus, {0}) == 2);
    assert(call(impl_VPADBASEGetMicStatus, {0}) == 3 && call(impl_VPADBASEGetMessageLEDStatus, {0}) == 1);
    assert(call(impl_VPADBASEGetSensorBarStatus, {0}) == 1 && call(impl_VPADBASEGetTrollInvalidStatus, {0}) == 0);
    assert(call(impl_VPADBASEGetVideoStreamingStatus, {0}) == 9 && call(impl_VPADBASEGetVolumeOverrideStatus, {0}) == 1);
    r[0x53] = 0x40;
    r[0x54] = 0;
    assert(call(impl_VPADBASEGetSensorBarStatus, {0}) == 0 && call(impl_VPADBASEGetTrollInvalidStatus, {0}) == 1);
    assert(call(impl_VPADBASEGetVideoStreamingStatus, {0}) == 0 && call(impl_VPADBASEGetVolumeOverrideStatus, {0}) == 0);
    // LCD: bit 1 from byte 0x31, bit 2 from byte 0x37, bit 0 from byte 0x4B bit 6.
    auto lcd = [&](uint8_t a, uint8_t b, uint8_t c) {
        r[0x31] = a, r[0x37] = b, r[0x4B] = c;
        return call(impl_VPADBASEGetLCDStatus, {0});
    };
    assert(lcd(0x40, 0, 0) == 2 && lcd(0, 0x40, 0) == 4 && lcd(0x40, 0x40, 0x40) == 7 && lcd(0, 0, 0x40) == 1);
    auto mode = [&](uint8_t a, uint8_t b, uint8_t c) {
        lcd(a, b, c);
        st32(0x310, 0xAAAAAAAA);
        uint32_t result = call(impl_VPADGetLcdMode, {0, 0x310});
        assert(result == 0 || result == UINT32_MAX);
        return result ? UINT32_MAX : ld32(0x310);
    };
    assert(mode(0x40, 0, 0) == 0 && mode(0, 0x40, 0) == 1 && mode(0, 0, 0x40) == 0xFF && mode(0x40, 0x40, 0) == UINT32_MAX);
    // The power button: the tick of the press, and whether it is held.
    r[4] = 0;
    g_os_time = 1000;
    st32(tick, 7);
    call(impl_VPADBASEGetPowerButtonPressStatus, {0, tick, pressed});
    assert(ld32(pressed) == 0);
    r[4] = 2;
    g_os_time = 2000;
    call(impl_VPADBASEGetPowerButtonPressStatus, {0, tick, pressed});
    assert(ld32(pressed) == 1 && ld32(tick) == 2000);
    g_os_time = 2500;
    call(impl_VPADBASEGetPowerButtonPressStatus, {0, tick, pressed});
    assert(ld32(pressed) == 1 && ld32(tick) == 2000);
    r[4] = 0;
    call(impl_VPADBASEGetPowerButtonPressStatus, {0, tick, pressed});
    assert(ld32(pressed) == 0);

    // A press that VPADRead saw is still there when vpadbase asks later, and a stale report clears it.
    call(impl_VPADEnablePowerButton, {0});
    r[4] = 0;
    read();
    r[4] = 2;
    g_os_time = 2800;
    read();
    r[4] = 0;
    g_os_time = 2900;
    read();
    call(impl_VPADBASEGetPowerButtonPressStatus, {0, tick, pressed});
    assert(ld32(pressed) == 0 && ld32(tick) == 2800);
    r[4] = 2;
    g_os_time = 2950;
    read();
    pad.age = std::chrono::seconds(2);
    call(impl_VPADBASEGetPowerButtonPressStatus, {0, tick, pressed});
    assert(ld32(pressed) == 0 && ld32(tick) == 0);
    pad.age = std::chrono::milliseconds(10);
    r[4] = 0;

    // The tick and the held flag change together.
    {
        std::atomic<bool> stop{false};
        std::thread writer([&] {
            for (uint32_t i = 1; i < 200000; i++) {
                observe_power_button(true, true, i);
                observe_power_button(false, false, 0);
            }
            stop = true;
        });
        while (!stop) {
            auto [t, held] = power_button_state();
            assert(!held || t != 0);
        }
        writer.join();
    }
    r[4] = 0;
    read();

    // VPADDisablePowerButton stops vpadbase from following the button; the press it last saw stays.
    r[4] = 2;
    g_os_time = 3000;
    call(impl_VPADBASEGetPowerButtonPressStatus, {0, tick, pressed});
    call(impl_VPADDisablePowerButton, {0});
    r[4] = 0;
    g_os_time = 3500;
    call(impl_VPADBASEGetPowerButtonPressStatus, {0, tick, pressed});
    assert(ld32(pressed) == 1 && ld32(tick) == 3000);
    call(impl_VPADEnablePowerButton, {0});
    call(impl_VPADBASEGetPowerButtonPressStatus, {0, tick, pressed});
    assert(ld32(pressed) == 0);

    // The setters send what the console's wrappers do, to the GamePad (destination 2), and return the wrapper's result.
    pad.acknowledge = true;
    auto last = [&] { return pad.sent.back(); };
    using Bytes = std::vector<uint8_t>;
    pad.sent.clear();
    assert(call(impl_VPADSetSensorBar, {0, 1}) == 0);
    assert((last() == Bytes{0x7e, 1, 0, 8, 0, 0x40, 5, 0x01, 0, 0, 0, 1, 1}));
    assert(call(impl_VPADSetSensorBar, {0, 0}) == 0 && last().back() == 0);
    assert(call(impl_VPADSetTVMenuInvalid, {0, 1}) == 0);
    assert((last() == Bytes{0x7e, 1, 0, 8, 0, 0x40, 5, 0x16, 0, 0, 0, 1, 2}));
    assert(call(impl_VPADSetTVMenuInvalid, {0, 0}) == 0 && last().back() == 1);
    assert(call(impl_VPADSetAudioVolumeOverride, {0, 1, 0x40}) == 0);
    Bytes volume(12 + 0x20);
    std::copy_n(Bytes{0x7e, 1, 0, 8, 0, 0x40, 5, 0x1d, 0, 0, 0, 0x20, 0xff, 0x40}.begin(), 14, volume.begin());
    assert(last() == volume);
    assert(call(impl_VPADSetAudioVolumeOverride, {0, 0, 0x40}) == 0 && last()[12] == 0 && last()[13] == 0x40);
    // Only the one GamePad, and a GamePad that does not answer is an error.
    size_t count = pad.sent.size();
    assert(call(impl_VPADSetSensorBar, {1, 1}) == UINT32_MAX && pad.sent.size() == count);
    pad.acknowledge = false;
    assert(call(impl_VPADSetSensorBar, {0, 1}) != 0);

    drh::Backend::get().set_link(nullptr);
    assert(read() == 1 && memory[out + 0xA1] == 6);
    // The virtual GamePad accepts them and sends nothing.
    assert(call(impl_VPADSetSensorBar, {0, 1}) == 0 && call(impl_VPADSetTVMenuInvalid, {0, 1}) == 0);
    assert(call(impl_VPADSetAudioVolumeOverride, {0, 1, 0x40}) == 0);
}

class FakePairing : public drh::PairingControl {
public:
    bool ready = true;
    int seconds = 0, stopped = 0;
    uint64_t token = 0;
    bool start(int s, uint64_t t) override {
        seconds = s;
        token = t;
        return ready;
    }
    void stop() override { ++stopped; }
};

// The guest's pairing calls: CCRSysGetPincode(&code), StartPairing(slot, seconds), GetPairingState, StopPairing.
void test_pairing() {
    drh::Backend &backend = drh::Backend::get();
    const uint32_t out = 0x3c0;
    // Without Cafe's radio pairing ends at once and the pincode is the virtual DRH's.
    assert(call(impl_CCRSysGetPincode, {out}) == 0 && ld32(out) == 1);
    assert(call(impl_CCRSysStartPairing, {0, 600}) == 0 && call(impl_CCRSysGetPairingState) == 0);
    assert(call(impl_CCRSysStopPairing) == uint32_t(-7));

    FakePairing radio;
    backend.set_pairing(&radio);
    backend.set_ap_mac(std::array<uint8_t, 6>{0x02, 0x11, 0x22, 0x33, 0x44, 0xe4});
    assert(call(impl_CCRSysGetPincode, {out}) == 0 && ld32(out) == 3210);
    radio.ready = false;
    assert(call(impl_CCRSysStartPairing, {0, 600}) == uint32_t(-6) && call(impl_CCRSysGetPairingState) == 0);
    radio.ready = true;
    assert(call(impl_CCRSysStartPairing, {0, 600}) == 0 && radio.seconds == 600 && call(impl_CCRSysGetPairingState) == 1);
    backend.pairing_ended(radio.token, true);
    assert(call(impl_CCRSysGetPairingState) == 0);
    assert(call(impl_CCRSysStartPairing, {0, 5000}) == 0 && radio.seconds == 3600 && call(impl_CCRSysGetPairingState) == 1);
    backend.pairing_ended(radio.token, false);
    assert(call(impl_CCRSysGetPairingState) == 2);
    assert(call(impl_CCRSysStartPairing, {0, 600}) == 0 && call(impl_CCRSysGetPairingState) == 1);
    assert(call(impl_CCRSysStopPairing) == 0 && radio.stopped == 1 && call(impl_CCRSysGetPairingState) == 0);
    assert(call(impl_CCRSysStopPairing) == uint32_t(-7));
    backend.set_pairing(nullptr);
    backend.set_ap_mac(std::nullopt);
}

int main() {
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
    sample.touch = display::pad::Touch{673, 319};
    g_input.controller.update(sample);
    read();
    for (unsigned i = 0; i < 3; ++i) {
        uint32_t point = out + 0x52 + i * 8;
        assert(ld16(point) == 673 && ld16(point + 2) == 319 && ld32(point + 4) == 0x10000);
    }
    sample.touch.reset();
    g_input.controller.update(sample);
    read();
    assert(!ld16(out + 0x56));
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
    test_pad_status();
    test_pairing();
}
