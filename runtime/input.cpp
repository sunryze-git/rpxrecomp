// vpad and padscore: the GamePad, fed by the window. No other controllers are connected. Only the
// process that holds the foreground gets samples.
#include "display.h"
#include "iosu.h"
#include "kernel.h"
#include "runtime.h"
#include "input_recording.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <optional>

InputState g_input;

namespace {

struct TouchData {
    be16 x, y, touched, validity;
};
// Both coordinates are invalid.
constexpr uint16_t kTouchInvalid = 3;

// Host samples are already in screen coordinates. Cancel the raw Y inversion by default.
struct Calibration {
    int16_t x = 0, y = 4095;
    float scale_x = 1, scale_y = -1;
};
Calibration g_saved_calibration;
ProcessLocal<std::optional<Calibration>> g_calibration;
struct StickOrigin {
    float lx, ly, rx, ry;
};
ProcessLocal<StickOrigin> g_origin;
using display::pad::Direction;
using display::pad::Vec3;
struct MotionReference {
    Vec3 previous_acc = display::pad::Motion{}.acc, angle_offset;
    Direction base;
    bool revise = true;
    float weight = 0.03f, tolerance = 0.4f, correction = 0;
};
ProcessLocal<MotionReference> g_motion;

// Repeated corrections drift off a rotation. vpad.rpl (0x0200829C) also re-orthonormalizes after each.
Direction orthonormal(const Direction &d) {
    Vec3 x = d.x * (1 / d.x.length());
    Vec3 z = x.cross(d.y);
    z = z * (1 / z.length());
    return {x, z.cross(x), z};
}

void write_motion(uint32_t out, const display::pad::Motion &sample) {
    auto vector = [](uint32_t addr, Vec3 v) {
        stf32(addr, v.x);
        stf32(addr + 4, v.y);
        stf32(addr + 8, v.z);
    };
    auto &ref = *g_motion;
    Vec3 acc = sample.acc;
    float magnitude = acc.length();
    vector(out + 0x1C, acc);
    stf32(out + 0x28, magnitude);
    stf32(out + 0x2C, (acc - ref.previous_acc).length());
    ref.previous_acc = acc;
    stf32(out + 0x30, magnitude ? std::hypot(acc.x, acc.y) / magnitude : 1);
    stf32(out + 0x34, magnitude ? -acc.z / magnitude : 0);
    vector(out + 0x38, sample.gyro);
    vector(out + 0x44, sample.angle + ref.angle_offset);
    Direction dir = ref.base * sample.dir;
    // vpad.rpl 0x02002A88 uses acceleration near 1 g to bring the vertical back to world down.
    ref.correction = 0;
    if (ref.revise && magnitude > 0 && std::abs(magnitude - 1) < ref.tolerance) {
        Vec3 down = dir.transform(acc) * (1 / magnitude);
        Vec3 axis = down.cross({0, -1, 0});
        float scale = 1 - std::abs(magnitude - 1) / ref.tolerance;
        if (axis.length() > 1e-6f) {
            ref.correction = ref.weight * scale * scale;
            Direction correction;
            correction.rotate(axis * (ref.correction / (2 * std::numbers::pi_v<float>)));
            ref.base = orthonormal(correction * ref.base);
            dir = ref.base * sample.dir;
        }
    }
    vector(out + 0x6C, dir.x);
    vector(out + 0x78, dir.y);
    vector(out + 0x84, dir.z);
}

struct Accelerometer {
    uint32_t callback = 0, samples = 0;
    float play = 0, sensitivity = 0;
};
ProcessLocal<Accelerometer> g_acc;

uint32_t calibration_sample() {
    auto &acc = *g_acc;
    if (!acc.callback || ++acc.samples < 30) return 0;
    uint32_t callback = acc.callback;
    acc.callback = 0;
    return callback;
}

void write_calibration(uint32_t out, const Calibration &param) {
    st16(out, param.x);
    st16(out + 2, param.y);
    stf32(out + 4, param.scale_x);
    stf32(out + 8, param.scale_y);
}

// The part of the controller status this runtime fills in. The structure is 0xAC bytes.
constexpr uint32_t kStatusSize = 0xAC, kTouchOffset = 0x52;
constexpr int32_t kReadNoSamples = -1;
constexpr uint32_t kButtonHome = 0x0002;
// The buttons the program's last VPADRead reported.
ProcessLocal<uint32_t> g_previous_buttons;
// HOME as the last VPADRead of any process saw it.
bool g_home_held = false;

input_recording::Recording &recording() {
    static input_recording::Recording files(getenv("RECOMP_INPUT_RECORD"), getenv("RECOMP_INPUT_REPLAY"));
    return files;
}

// Everything that looks at the controller goes through here, so a replay sees the recorded order.
input_recording::Sample read_controller() {
    const auto live = g_input.controller.read();
    input_recording::Sample sample{g_input.buttons | live.pad.buttons, live.pad.left_x, live.pad.left_y,
                                   live.pad.right_x, live.pad.right_y, g_input.touched ? 1u : 0u,
                                   uint32_t(g_input.touch_x), uint32_t(g_input.touch_y), live.motion};
    recording().apply(sample);
    return sample;
}

} // namespace

HLE(VPADRead) {
    uint32_t status = ARG(1), error = ARG(3);
    if (!kernel::in_foreground()) {
        if (error) st32(error, (uint32_t)kReadNoSamples);
        RETURN(0);
    }
    if (error) st32(error, 0);
    if (!ARG(2)) RETURN(0);
    memset(MEM(status), 0, kStatusSize);
    const auto pad = read_controller();
    const uint32_t buttons = pad.buttons;
    uint32_t &previous = *g_previous_buttons;
    // One press reaches one process: the HOME Menu it opens must not see it again.
    bool home = buttons & kButtonHome;
    if (home && !g_home_held) {
        if (kernel::has_home_menu()) {
            iosu::press_home_button(current_process());
        } else {
            log_line("HOME does nothing in the title: %s", kernel::system_mode() ? "the HOME Menu has no recompiled program"
                                                                                 : "it runs without the console's system");
            display::missing_title(kernel::system_mode() ? kernel::home_menu_title() : 0, true);
        }
    }
    g_home_held = home;
    st32(status + 0, buttons);
    st32(status + 4, buttons & ~previous);
    st32(status + 8, ~buttons & previous);
    auto &origin = *g_origin;
    stf32(status + 0x0C, std::clamp(pad.left_x - origin.lx, -1.f, 1.f));
    stf32(status + 0x10, std::clamp(pad.left_y - origin.ly, -1.f, 1.f));
    stf32(status + 0x14, std::clamp(pad.right_x - origin.rx, -1.f, 1.f));
    stf32(status + 0x18, std::clamp(pad.right_y - origin.ry, -1.f, 1.f));
    write_motion(status, pad.motion);
    previous = buttons;
    // The same sample goes into the raw and both filtered touch entries.
    TouchData touch{};
    touch.touched = (uint16_t)pad.touched;
    // vpad.rpl 0x02006AE8 reports invalid coordinates while nothing touches the screen. Programs can take
    // a valid sample for stylus input and ignore the buttons.
    touch.validity = touch.touched ? 0 : kTouchInvalid;
    touch.x = (uint16_t)pad.touch_x;
    touch.y = (uint16_t)pad.touch_y;
    for (uint32_t n = 0; n < 3; n++) memcpy(MEM(status + kTouchOffset + 8 * n), &touch, sizeof touch);
    if (uint32_t callback = calibration_sample()) {
        sched_leave();
        guest_call(c, callback, 1);
        sched_enter();
    }
    RETURN(1);
}

static std::optional<Calibration> touch_calibration(PPCContext *c, bool eeprom) {
    int x = uint16_t(ARG(1)), y = uint16_t(4095 - ARG(2));
    int sx = uint16_t(ARG(3)), sy = uint16_t(ARG(4));
    int dx = x - uint16_t(ARG(5)), dy = y - uint16_t(4095 - ARG(6));
    int sx2 = uint16_t(ARG(7)), sy2 = ld16(c->r[1] + 10);
    if (eeprom) {
        // The EEPROM stores integer coordinates in the GamePad panel's native resolution.
        auto panel_x = [](int v) { return int(int(v * 0.6672004f) * 1.4988f); };
        auto panel_y = [](int v) { return int(int(v * (2.f / 3.f)) * 1.5f); };
        sx = panel_x(sx);
        sy = panel_y(sy);
        sx2 = panel_x(sx2);
        sy2 = panel_y(sy2);
    }
    int dsx = sx - sx2, dsy = sy - sy2;
    if (std::abs(dx) < 100 || std::abs(dy) < 100 || std::abs(dsx) < 100 || std::abs(dsy) < 100)
        return std::nullopt;
    float scale_x = std::abs(float(dsx) / dx), scale_y = std::abs(float(dsy) / dy);
    auto offset = [](int raw, int screen, float scale) {
        return int16_t(int(std::fma(float(raw), scale, -float(screen)) / scale));
    };
    return Calibration{offset(x, sx, scale_x), offset(y, sy, scale_y), scale_x, scale_y};
}
HLE_UNLOCKED(VPADCalcTPCalibrationParam) {
    auto param = touch_calibration(c, false);
    if (!param) RETURN(-1);
    write_calibration(ARG(0), *param);
    RETURN(1);
}
HLE(VPADWriteTPCalibrationValueToEEPROM) {
    if (ARG(0)) RETURN(-1);
    if (auto param = touch_calibration(c, true)) {
        g_saved_calibration = *param;
        g_calibration->reset();
    }
    RETURN(0);
}
static void calibrated_point(uint32_t out, uint32_t in, unsigned width, unsigned height) {
    const auto p = g_calibration->value_or(g_saved_calibration);
    TouchData touch;
    memcpy(&touch, MEM(in), sizeof touch);
    auto pixel = [](float value, float limit) { return uint16_t(std::fmin(limit, std::fmax(0.f, value))); };
    touch.x = pixel((int(touch.x) - p.x) * p.scale_x * (width / 1280.f), width);
    touch.y = pixel((4095 - int(touch.y) - p.y) * p.scale_y * (height / 720.f), height);
    memcpy(MEM(out), &touch, sizeof touch);
}
HLE(VPADGetTPCalibratedPoint) { calibrated_point(ARG(1), ARG(2), 1280, 720); }
HLE(VPADGetTPCalibratedPointEx) {
    switch (ARG(1)) {
    case 0: calibrated_point(ARG(2), ARG(3), 1920, 1080); break;
    case 1: calibrated_point(ARG(2), ARG(3), 1280, 720); break;
    case 2: calibrated_point(ARG(2), ARG(3), 854, 480); break;
    }
}
HLE(VPADGetTPCalibrationParam) { write_calibration(ARG(1), g_calibration->value_or(g_saved_calibration)); }
HLE(VPADSetTPCalibrationParam) {
    uint32_t in = ARG(1);
    *g_calibration = Calibration{int16_t(ld16(in)), int16_t(ld16(in + 2)), float(ldf32(in + 4)), float(ldf32(in + 8))};
}
HLE(VPADResetTPToDefault) {
    g_saved_calibration = {};
    g_calibration->reset();
    RETURN(0);
}

HLE_UNLOCKED(KPADReadEx) {
    constexpr int32_t kNoController = -2;
    if (ARG(3)) st32(ARG(3), (uint32_t)kNoController);
    RETURN(0);
}
HLE_UNLOCKED(KPADRead) { RETURN(0); }
HLE_UNLOCKED(WPADProbe) {
    constexpr int32_t kNoController = -1;
    if (ARG(1)) st32(ARG(1), 0xFD);
    RETURN(kNoController);
}

// VPADInit and VPADShutdown only log that no call is needed.
HLE_UNLOCKED(VPADInit) {}
HLE_UNLOCKED(VPADShutdown) {}
HLE(VPADSetStickOrigin) {
    auto pad = read_controller();
    if (!ARG(0)) *g_origin = {pad.left_x, pad.left_y, pad.right_x, pad.right_y};
}
HLE(VPADSetGyroAngle) {
    Vec3 angle{float(c->f[1]), float(c->f[2]), float(c->f[3])};
    g_motion->angle_offset = angle - read_controller().motion.angle;
}
HLE(VPADSetGyroDirection) {
    auto vector = [](uint32_t addr) {
        return Vec3{float(ldf32(addr)), float(ldf32(addr + 4)), float(ldf32(addr + 8))};
    };
    uint32_t addr = ARG(1);
    Direction dir{vector(addr), vector(addr + 12), vector(addr + 24)};
    g_motion->base = dir * read_controller().motion.dir.transpose();
}
HLE(VPADEnableGyroAccRevise) { g_motion->revise = true; }
HLE(VPADDisableGyroAccRevise) { g_motion->revise = false; }
HLE(VPADIsEnableGyroAccRevise) { c->f[1] = g_motion->revise ? g_motion->correction : -1; }
HLE(VPADSetGyroAccReviseParam) {
    g_motion->weight = c->f[1];
    g_motion->tolerance = c->f[2];
}
HLE(VPADSetAccParam) {
    g_acc->play = c->f[1];
    g_acc->sensitivity = c->f[2];
}
HLE(VPADGetAccParam) {
    stf32(ARG(1), g_acc->play);
    stf32(ARG(2), g_acc->sensitivity);
}
HLE(VPADStartAccCalibration) {
    g_acc->samples = 0;
    g_acc->callback = ARG(1);
}
HLE(VPADResetAccToDefault) {
    g_acc->callback = g_acc->samples = 0;
    RETURN(0);
}
HLE_UNLOCKED(VPADSetBtnRepeat) {}
