#include "runtime.h"
#include <atomic>
#include <cassert>
#include <cmath>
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
// The stubs stand for the runtime lock: the microphone must not hold it while the pad answers.
bool g_unlocked = false;
bool sched_unlock_raw() { return g_unlocked = true; }
void sched_relock_raw(bool) { g_unlocked = false; }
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

// A GamePad whose microphone mode byte and 16 kHz sample queue the test controls.
class MicLink : public drh::Link {
public:
    uint8_t mode = 0;
    std::vector<uint8_t> written;
    std::vector<bool> enables;
    std::vector<int16_t> queued;
    bool associated = true, fail_read = false, fail_write = false;
    size_t writes_at_disable = SIZE_MAX;
    std::function<void()> during_command;  // runs once, as another guest thread would while the pad is asked
    std::function<void()> during_write;    // the same, only for a mode write, which still lands
    drh::LinkStatus status() const override { return {associated, true, true, uint8_t(3), 1, 5}; }
    void command(std::vector<uint8_t> request, std::chrono::milliseconds, std::function<void(drh::CdcReply)> done) override {
        assert(g_unlocked);
        if (during_command) std::exchange(during_command, nullptr)();
        if (request[7] == 0x0a && during_write) std::exchange(during_write, nullptr)();
        if (request[7] == 0x0a ? fail_write : fail_read) return done({drh::kCdcTimeout, {}});
        std::vector<uint8_t> reply = {0x7e, 1, request[2], request[3], 0, uint8_t(1 | (request[5] >> 5) << 2), request[6], request[7], 0, 0, 0, 0};
        assert(request[6] == 4);
        if (request[7] == 0x0a) {
            assert(request.size() == 13);
            mode = request[12];
            written.push_back(mode);
        } else {
            assert(request[7] == 0x0b);
            reply[11] = 1;
            reply.push_back(mode);
        }
        done({0, reply});
    }
    std::optional<std::vector<uint8_t>> input(std::chrono::milliseconds *) const override { return std::nullopt; }
    void set_microphone(bool enabled) override {
        enables.push_back(enabled);
        if (!enabled) writes_at_disable = written.size();
    }
    size_t take_microphone(std::vector<int16_t> &samples) override {
        size_t count = queued.size();
        samples.insert(samples.end(), queued.begin(), queued.end());
        queued.clear();
        return count;
    }
};

// The sample path of mic.rpl, written out again for the tests (see runtime/hle_drc.cpp).
struct RefFilter {
    static constexpr double c10[2] = {0.4278805157189185, 0.97258169117906068};
    static constexpr double c18[2] = {-0.76014052375429608, -0.37792520816349068};
    double state[2][2]{};
    double gain = (0.33306500200884442 * 0.1013358792461075) * 1.0;
    void set_gain(double software) { gain = (0.33306500200884442 * 0.1013358792461075) * software; }
    static int16_t to_s16(double y) {
        int32_t t = y != y ? INT32_MIN : y >= 2147483647.0 ? INT32_MAX : y <= -2147483648.0 ? INT32_MIN : int32_t(y);
        return int16_t(t >> 16);
    }
    std::vector<int16_t> feed(const std::vector<int16_t> &in) {
        std::vector<int16_t> out;
        for (int16_t s : in) {
            double x = double(int32_t(s) * 65536) * gain;
            for (int hold = 0; hold < 2; ++hold) {
                double y = x;
                for (int i = 0; i < 2; ++i) {
                    double w = std::fma(c18[i], state[i][1], std::fma(c10[i], state[i][0], y));
                    y = std::fma(1.0, state[i][1], std::fma(2.0, state[i][0], w));
                    state[i][1] = state[i][0];
                    state[i][0] = w;
                }
                out.push_back(to_s16(y));
            }
        }
        return out;
    }
};

static int32_t icall(ppc_func_t *fn, std::initializer_list<uint32_t> args = {}) { return int32_t(call(fn, args)); }

static void test_microphone() {
    static uint8_t memory[0x30000];
    memset(memory, 0, sizeof memory);
    Process process;
    tls_process = &process;
    process.mem = ppc_mem = memory;
    drh::Backend::get().set_link(nullptr);
    constexpr uint32_t work = 0x100, err = 0x110, status = 0x120, state_out = 0x140, ring = 0x1000;
    constexpr uint32_t count = 1544, size = count * 2;  // the smallest ring, 0xc10 bytes
    constexpr int32_t kBadHandle = -2, kNotInit = -7;
    auto init = [&](uint32_t instance = 0, uint32_t samples = 1544, uint32_t buffer = 0x1000) {
        st32(work, samples);
        st32(work + 4, buffer);
        st32(err, 0x5555);
        return icall(impl_MICInit, {instance, 0, work, err});
    };
    struct Status { int32_t rc, state, available, position; };
    auto get_status = [&] {
        memset(memory + status, 0xEE, 12);
        int32_t rc = icall(impl_MICGetStatus, {0, status});
        return Status{rc, int32_t(ld32(status)), int32_t(ld32(status + 4)), int32_t(ld32(status + 8))};
    };
    auto ring_samples = [&](uint32_t from, uint32_t n) {  // big-endian s16 at sample position `from`, wrapping
        std::vector<int16_t> v;
        for (uint32_t i = 0; i < n; ++i) v.push_back(int16_t(ld16(ring + ((from + i) * 2) % size)));
        return v;
    };

    // Every function but MICInit refuses a bad handle, then an uninitialized one.
    for (int32_t handle : {0, 1, 2, -1}) {
        int32_t expect = handle == 0 ? kNotInit : kBadHandle;
        assert(icall(impl_MICUninit, {uint32_t(handle)}) == expect);
        assert(icall(impl_MICOpen, {uint32_t(handle)}) == expect);
        assert(icall(impl_MICClose, {uint32_t(handle)}) == expect);
        assert(icall(impl_MICGetStatus, {uint32_t(handle), status}) == expect);
        assert(icall(impl_MICSetDataConsumed, {uint32_t(handle), 1}) == expect);
        assert(icall(impl_MICGetState, {uint32_t(handle), 0, state_out}) == expect);
        assert(icall(impl_MICSetState, {uint32_t(handle), 9, 0}) == expect);
    }

    // MICInit: err is checked first and, when absent, nothing is written.
    st32(work, count);
    st32(work + 4, ring);
    assert(icall(impl_MICInit, {0, 0, work, 0}) == -1);
    assert(icall(impl_MICGetStatus, {0, status}) == kNotInit);
    assert(init(2) == -1 && int32_t(ld32(err)) == -2);
    assert(init(UINT32_MAX) == -1 && int32_t(ld32(err)) == -2);
    st32(err, 0x5555);
    assert(icall(impl_MICInit, {0, 0, 0, err}) == -1 && int32_t(ld32(err)) == -2);
    assert(init(1) == -1 && int32_t(ld32(err)) == -8);
    assert(init(0, count - 1) == -1 && int32_t(ld32(err)) == -85);
    assert(icall(impl_MICGetStatus, {0, status}) == kNotInit);
    assert(init() == 0 && ld32(err) == 0);
    assert(init() == -1 && int32_t(ld32(err)) == -5);
    assert(icall(impl_MICGetStatus, {1, status}) == kBadHandle);
    assert(icall(impl_MICGetStatus, {0, 0}) == kBadHandle);

    // Open and close.
    assert(icall(impl_MICClose, {0}) == 0);
    assert(icall(impl_MICOpen, {0}) == 0);
    assert(icall(impl_MICOpen, {0}) == -5);
    assert(icall(impl_MICClose, {0}) == 0 && icall(impl_MICClose, {0}) == 0);
    assert(icall(impl_MICOpen, {0}) == 0);
    assert(icall(impl_MICUninit, {0}) == 0);  // closes
    assert(icall(impl_MICUninit, {0}) == kNotInit);
    assert(init() == 0);

    // The state word: bit 0 always, bit 1 while open, bit 2 for the attached instance.
    Status s = get_status();
    assert(s.rc == 0 && s.state == 5 && s.available == 0 && s.position == 0);
    assert(icall(impl_MICOpen, {0}) == 0);
    assert(get_status().state == 7);
    assert(icall(impl_MICClose, {0}) == 0);
    assert(get_status().state == 5);

    // States.
    assert(icall(impl_MICGetState, {0, 0, state_out}) == 0 && ld32(state_out) == 32000);
    for (uint32_t id : {5u, 6u, 9u, 10u, 11u, UINT32_MAX}) {
        st32(state_out, 0x77);
        assert(icall(impl_MICGetState, {0, id, state_out}) == -1 && ld32(state_out) == 0x77);
    }
    for (uint32_t id : {0u, 2u, 3u, 4u, 5u, 6u, 10u, UINT32_MAX}) assert(icall(impl_MICSetState, {0, id, 1}) == -1);
    // The gain states are read from the pad's stream, so they need the microphone open.
    st32(state_out, 0x77);
    for (uint32_t id : {1u, 2u, 3u, 4u}) assert(icall(impl_MICGetState, {0, id, state_out}) == -3 && ld32(state_out) == 0x77);
    assert(icall(impl_MICSetState, {0, 1, 42}) == -6);
    assert(icall(impl_MICOpen, {0}) == 0);
    assert(icall(impl_MICGetState, {0, 1, state_out}) == 0 && ld32(state_out) == 0);
    assert(icall(impl_MICSetState, {0, 1, 42}) == 0);
    assert(icall(impl_MICGetState, {0, 1, state_out}) == 0 && ld32(state_out) == 42);
    assert(icall(impl_MICClose, {0}) == 0);
    // Without a pad ids 7 and 8 are bits of a local mode byte.
    assert(icall(impl_MICGetState, {0, 7, state_out}) == 0 && ld32(state_out) == 0);
    assert(icall(impl_MICSetState, {0, 7, 5}) == 0);
    assert(icall(impl_MICGetState, {0, 7, state_out}) == 0 && ld32(state_out) == 1);
    assert(icall(impl_MICGetState, {0, 8, state_out}) == 0 && ld32(state_out) == 0);
    assert(icall(impl_MICSetState, {0, 8, 1}) == 0 && icall(impl_MICSetState, {0, 7, 0}) == 0);
    assert(icall(impl_MICGetState, {0, 7, state_out}) == 0 && ld32(state_out) == 0);
    assert(icall(impl_MICGetState, {0, 8, state_out}) == 0 && ld32(state_out) == 1);
    assert(icall(impl_MICSetState, {0, 8, 0}) == 0);

    // The sample path against the values computed from the disassembly. Gain 1.0 at init.
    MicLink pad;
    drh::Backend::get().set_link(&pad);
    assert(icall(impl_MICOpen, {0}) == 0 && pad.enables == std::vector<bool>{true});
    pad.queued = {32767, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    s = get_status();
    assert(s.available == 32 && s.position == 0);
    const std::vector<int16_t> impulse = {1105, 7078, 19253, 28018, 20903, 2148, -9767, -6232, 2382, 3605, -1464,
        -3716, -366, 2908, 1714, -1382, -1875, 232, 1500, 448, -957, -751, 407, 747, 11, -563, -250, 320, 326, -105, -293, -47};
    assert(ring_samples(0, 32) == impulse);
    assert(memory[ring] == 0x04 && memory[ring + 1] == 0x51);  // 1105, big endian
    assert(icall(impl_MICSetDataConsumed, {0, 32}) == 0);
    s = get_status();
    assert(s.available == 0 && s.position == 32);
    // The filter state carries over: a step after the impulse's tail is not the step vector, so restart.
    assert(icall(impl_MICUninit, {0}) == 0 && init() == 0 && icall(impl_MICOpen, {0}) == 0);
    pad.queued.assign(16, 1000);
    s = get_status();
    const std::vector<int16_t> step = {33, 216, 621, 1071, 1259, 1136, 961, 946, 1033, 1056, 989, 943, 978, 1031, 1030, 989,
        973, 996, 1019, 1010, 989, 987, 1002, 1010, 1002, 993, 995, 1003, 1005, 999, 996, 998};
    assert(s.available == 32 && ring_samples(0, 32) == step);
    assert(RefFilter().feed(std::vector<int16_t>(16, 1000)) == step);
    assert(RefFilter().feed({32767, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}) == impulse);

    // Ring arithmetic: 4 bytes stay free, the oldest data is dropped, indices wrap.
    assert(icall(impl_MICUninit, {0}) == 0 && init() == 0 && icall(impl_MICOpen, {0}) == 0);
    memset(memory + ring, 0xEE, size);
    RefFilter model;
    std::vector<int16_t> all;
    auto push = [&](std::vector<int16_t> in) {
        std::vector<int16_t> out = model.feed(in);
        all.insert(all.end(), out.begin(), out.end());
        pad.queued = in;
    };
    auto input = [](size_t n, int seed) {
        std::vector<int16_t> v;
        for (size_t i = 0; i < n; ++i) v.push_back(int16_t(((i + seed) * 2654435761u >> 16) & 0xFFFF));
        return v;
    };
    push(input(100, 1));
    s = get_status();
    assert(s.available == 200 && s.position == 0);
    assert(ring_samples(0, 200) == std::vector<int16_t>(all.begin(), all.end()));
    assert(icall(impl_MICSetDataConsumed, {0, 50}) == 0);
    s = get_status();
    assert(s.available == 150 && s.position == 50);
    // Over-consume: -81, but the read index still advances, past the write index (mic.rpl's arithmetic then
    // reads (wr - rd) mod size as nearly a full ring).
    assert(icall(impl_MICSetDataConsumed, {0, 151}) == -81);
    s = get_status();
    assert(s.available == 1543 && s.position == 201);
    assert(icall(impl_MICSetDataConsumed, {0, 0}) == 0);
    // Overflow: 3200 more bytes into a 3088-byte ring. wr = (400 + 3200) % 3088 = 512 and rd = wr + 4.
    push(input(800, 7));
    s = get_status();
    assert(s.rc == 0 && s.available == 1542 && s.position == 258);
    assert(ring_samples(258, 1542) == std::vector<int16_t>(all.end() - 1542, all.end()));
    assert(icall(impl_MICSetDataConsumed, {0, 1542}) == 0);
    s = get_status();
    assert(s.available == 0 && s.position == 256);  // wr = 512
    // Consuming more than is there wraps the read index around the ring.
    assert(icall(impl_MICSetDataConsumed, {0, 1300}) == -81);
    s = get_status();
    assert(s.position == 12 && s.available == 244);
    // The fill also happens in MICSetDataConsumed, before the count is checked.
    assert(icall(impl_MICUninit, {0}) == 0 && init() == 0 && icall(impl_MICOpen, {0}) == 0);
    pad.queued = input(10, 3);
    assert(icall(impl_MICSetDataConsumed, {0, 20}) == 0);
    s = get_status();
    assert(s.available == 0 && s.position == 20);
    // MICSetDataConsumed works on a closed microphone; a closed one fills nothing.
    assert(icall(impl_MICClose, {0}) == 0);
    pad.queued = input(10, 3);
    s = get_status();
    assert(s.available == 0 && s.position == 20 && s.state == 5);
    assert(icall(impl_MICSetDataConsumed, {0, 1}) == -81);
    s = get_status();
    assert(s.position == 21);
    pad.queued.clear();

    // Software gain: id 9 is 10^(value / 256 / 10), applied at once, and survives close and open.
    assert(icall(impl_MICUninit, {0}) == 0 && init() == 0 && icall(impl_MICOpen, {0}) == 0);
    assert(icall(impl_MICSetState, {0, 9, 2560}) == 0);
    RefFilter loud;
    loud.set_gain(std::pow(10.0, 2560 / 256.0 / 10.0));
    std::vector<int16_t> quiet_in(16, 100);
    pad.queued = quiet_in;
    s = get_status();
    assert(ring_samples(0, 32) == loud.feed(quiet_in) && ring_samples(0, 32) != RefFilter().feed(quiet_in));
    assert(icall(impl_MICSetDataConsumed, {0, 32}) == 0);
    assert(icall(impl_MICClose, {0}) == 0 && icall(impl_MICOpen, {0}) == 0);
    assert(icall(impl_MICSetState, {0, 9, uint32_t(-2560)}) == 0);
    loud.set_gain(std::pow(10.0, -2560 / 256.0 / 10.0));
    pad.queued = quiet_in;
    s = get_status();
    assert(ring_samples(32, 32) == loud.feed(quiet_in));
    assert(icall(impl_MICClose, {0}) == 0);

    // Ids 7 and 8 read, change and write the pad's mode byte; close clears what this library set.
    pad.mode = 0x02;
    assert(icall(impl_MICUninit, {0}) == 0 && init() == 0 && icall(impl_MICOpen, {0}) == 0);
    pad.written.clear();
    assert(icall(impl_MICSetState, {0, 7, 1}) == 0 && pad.mode == 0x06);
    assert(icall(impl_MICSetState, {0, 8, 1}) == 0 && pad.mode == 0x0E);
    pad.mode |= 0x01;
    assert(icall(impl_MICGetState, {0, 7, state_out}) == 0 && ld32(state_out) == 1);
    assert(icall(impl_MICGetState, {0, 8, state_out}) == 0 && ld32(state_out) == 1);
    assert(icall(impl_MICSetState, {0, 7, 0}) == 0 && pad.mode == 0x0B);
    assert(icall(impl_MICGetState, {0, 7, state_out}) == 0 && ld32(state_out) == 0);
    assert(icall(impl_MICSetState, {0, 7, 1}) == 0 && pad.mode == 0x0F);
    assert(icall(impl_MICClose, {0}) == 0 && pad.mode == 0x03);
    assert(pad.enables.back() == false);
    pad.written.clear();
    assert(icall(impl_MICOpen, {0}) == 0 && icall(impl_MICClose, {0}) == 0 && pad.written.empty());  // nothing left to clear
    // A bit another party set is not ours to clear.
    pad.mode = 0x0C;
    assert(icall(impl_MICOpen, {0}) == 0 && icall(impl_MICClose, {0}) == 0 && pad.mode == 0x0C);
    drh::Backend::get().set_link(nullptr);

    // Without a pad an open microphone delivers silence at 32 kHz of guest time, exactly.
    constexpr uint64_t twenty_ms = kTicksPerSecond / 50;
    static_assert(kTicksPerSecond % 50 == 0);
    memset(memory + ring, 0xEE, size);
    g_os_time = 1000000;
    assert(icall(impl_MICUninit, {0}) == 0 && init() == 0 && icall(impl_MICOpen, {0}) == 0);
    s = get_status();
    assert(s.available == 0);
    g_os_time += twenty_ms / 2 - 1;  // just under 10 ms: 159 pad samples, so 318 outputs
    s = get_status();
    assert(s.available == 318 && s.position == 0);
    g_os_time += twenty_ms - (twenty_ms / 2 - 1);  // the remainder carries: 640 in all
    s = get_status();
    assert(s.available == 640);
    assert(ring_samples(0, 640) == std::vector<int16_t>(640, 0));
    assert(ld16(ring + 640 * 2) == 0xEEEE);
    // Time that passes while closed is not delivered.
    assert(icall(impl_MICClose, {0}) == 0);
    g_os_time += kTicksPerSecond;
    assert(icall(impl_MICOpen, {0}) == 0);
    s = get_status();
    assert(s.available == 640);
    g_os_time += twenty_ms;
    s = get_status();
    assert(s.available == 640 + 640);
    // Time of a whole second overflows the ring and keeps it consistent.
    g_os_time += kTicksPerSecond;
    s = get_status();
    assert(s.available == 1542);
    assert(icall(impl_MICUninit, {0}) == 0);

    // Guest time is not clamped: two seconds in a big ring are 64000 samples, and ten in a small one fill it with
    // the positions of a full write.
    constexpr uint32_t big = 70000;
    assert(init(0, big) == 0 && icall(impl_MICOpen, {0}) == 0);
    s = get_status();
    g_os_time += 2 * kTicksPerSecond;
    s = get_status();
    assert(s.available == 64000 && s.position == 0);
    assert(icall(impl_MICUninit, {0}) == 0 && init() == 0 && icall(impl_MICOpen, {0}) == 0);
    s = get_status();
    g_os_time += 10 * kTicksPerSecond;
    s = get_status();
    assert(s.available == 1542 && s.position == ((320000 * 2 % size) + 4) % size / 2);
    // The newest outputs are what the ring holds, and the next fill carries on from the same positions.
    assert(ring_samples(s.position, 1542) == std::vector<int16_t>(1542, 0));
    g_os_time += twenty_ms;
    s = get_status();
    assert(s.available == 1542 && s.position == ((320640 * 2 % size) + 4) % size / 2);
    assert(icall(impl_MICUninit, {0}) == 0);

    // The ring arithmetic is 64-bit: a ring of more than 2 GiB does not wrap the unsigned 32-bit sum.
    Microphone huge;
    huge.ring_bytes = 0xFFFFFFF0;
    huge.write = 0xFFFFFFE0;
    huge.read = 0x10;
    assert(mic_available_bytes(huge) == 0xFFFFFFD0);

    // The pad's state decides attachment: a pad that is not associated is not attached.
    MicLink away;
    away.associated = false;
    drh::Backend::get().set_link(&away);
    assert(init() == -1 && int32_t(ld32(err)) == -8);
    away.associated = true;
    assert(init() == 0 && get_status().state == 5);
    away.associated = false;
    assert(get_status().state == 1);
    assert(icall(impl_MICUninit, {0}) == 0);
    drh::Backend::get().set_link(nullptr);

    // The radio installs the link after the microphone is open: silence until then, then the pad is told and its
    // samples flow. Losing the link goes back to silence from now on, without a burst for the time in between.
    g_os_time = 50000000;
    assert(init() == 0 && icall(impl_MICOpen, {0}) == 0);
    s = get_status();
    g_os_time += twenty_ms;
    assert(get_status().available == 640);
    MicLink late;
    drh::Backend::get().set_link(&late);
    late.queued.assign(16, 0);
    g_os_time += kTicksPerSecond;
    s = get_status();
    assert(late.enables == std::vector<bool>{true} && s.available == 640 + 32);
    drh::Backend::get().set_link(nullptr);
    g_os_time += kTicksPerSecond;
    assert(get_status().available == 640 + 32);
    g_os_time += twenty_ms;
    assert(get_status().available == 640 + 32 + 640);
    MicLink swapped;
    drh::Backend::get().set_link(&swapped);
    assert(get_status().available == 640 + 32 + 640 && swapped.enables == std::vector<bool>{true});
    MicLink replaced;
    drh::Backend::get().set_link(&replaced);
    s = get_status();
    assert(replaced.enables == std::vector<bool>{true});
    assert(icall(impl_MICUninit, {0}) == 0);
    drh::Backend::get().set_link(nullptr);

    // The microphone state dies with its process, and the pad's stream goes off with it.
    MicLink dying;
    drh::Backend::get().set_link(&dying);
    {
        Process inner;
        tls_process = &inner;
        inner.mem = ppc_mem = memory;
        assert(init() == 0 && icall(impl_MICOpen, {0}) == 0 && dying.enables == std::vector<bool>{true});
    }
    tls_process = &process;
    ppc_mem = memory;
    assert(dying.enables == (std::vector<bool>{true, false}));
    drh::Backend::get().set_link(nullptr);

    // Mode bits: only a bit this library turned on is cleared on close, and ownership follows the pad's byte.
    MicLink mode;
    drh::Backend::get().set_link(&mode);
    mode.mode = 0x06;
    assert(init() == 0 && icall(impl_MICOpen, {0}) == 0);
    assert(icall(impl_MICSetState, {0, 7, 1}) == 0);  // the pad already had it
    assert(icall(impl_MICClose, {0}) == 0 && mode.mode == 0x06);
    mode.mode = 0x02;
    assert(icall(impl_MICOpen, {0}) == 0);
    assert(icall(impl_MICSetState, {0, 7, 1}) == 0 && mode.mode == 0x06);
    assert(icall(impl_MICSetState, {0, 7, 0}) == 0 && mode.mode == 0x02);  // handed back, so not ours any more
    mode.mode = 0x06;
    assert(icall(impl_MICClose, {0}) == 0 && mode.mode == 0x06);
    // The stream goes off before the bits are handed back.
    mode.mode = 0x02;
    mode.written.clear();
    assert(icall(impl_MICOpen, {0}) == 0 && icall(impl_MICSetState, {0, 8, 1}) == 0 && mode.written.size() == 1);
    assert(icall(impl_MICClose, {0}) == 0 && mode.mode == 0x02 && mode.writes_at_disable == 1);
    // A pad that does not answer the read, or the write, is an error and owns nothing.
    assert(icall(impl_MICOpen, {0}) == 0);
    mode.written.clear();
    mode.fail_read = true;
    assert(icall(impl_MICSetState, {0, 7, 1}) == -3 && mode.written.empty());
    mode.fail_read = false;
    mode.fail_write = true;
    assert(icall(impl_MICSetState, {0, 7, 1}) == -3);
    mode.fail_write = false;
    mode.mode = 0x06;
    assert(icall(impl_MICClose, {0}) == 0 && mode.mode == 0x06 && mode.written.empty());
    // Uninit of a microphone that is not open hands bits back too.
    mode.mode = 0x02;
    assert(icall(impl_MICSetState, {0, 7, 1}) == 0 && mode.mode == 0x06);
    assert(icall(impl_MICUninit, {0}) == 0 && mode.mode == 0x02);
    // Another guest thread may uninitialize the microphone while the pad is asked: nothing is written for it.
    assert(init() == 0 && icall(impl_MICOpen, {0}) == 0);
    mode.written.clear();
    mode.during_command = [&] { assert(icall(impl_MICUninit, {0}) == 0); };
    assert(icall(impl_MICSetState, {0, 7, 1}) == kNotInit && mode.written.empty());
    // An uninit while the write is under way: the bit it turned on goes back off.
    assert(init() == 0 && icall(impl_MICOpen, {0}) == 0);
    mode.mode = 0x02;
    mode.during_write = [&] { assert(icall(impl_MICUninit, {0}) == 0); };
    assert(icall(impl_MICSetState, {0, 7, 1}) == kNotInit && mode.mode == 0x02);
    drh::Backend::get().set_link(nullptr);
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
    test_microphone();
}
