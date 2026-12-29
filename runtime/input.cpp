// vpad and padscore: the GamePad, fed by the window. No other controllers are connected. Only the
// process that holds the foreground gets samples.
#include "display.h"
#include "input_recording.h"
#include "iosu.h"
#include "kernel.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <chrono>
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

// vpad.rpl 0x0200829C adjusts all three axes together. Bound the loop for invalid guest matrices.
Direction orthonormal(Direction d) {
    for (int i = 0; i < 16; ++i) {
        auto unit = [](Vec3 v) { return v.length() > 0 ? v * (1 / v.length()) : Vec3{}; };
        Vec3 x = unit(d.x), y = unit(d.y), z = unit(d.z);
        Vec3 a = y.cross(z), b = z.cross(x), c = x.cross(y);
        if (!(a.length() > 0 && b.length() > 0 && c.length() > 0)) return d;
        d = {(x + unit(a)) * 0.5f, (y + unit(b)) * 0.5f, (z + unit(c)) * 0.5f};
        if (a.length() + b.length() + c.length() >= 2.999f) break;
    }
    return d;
}

constexpr uint32_t kStatusSize = 0xAC, kTouchOffset = 0x52;
struct Status {
    be32 words[kStatusSize / 4]{};
    void scalar(uint32_t offset, float value) { words[offset / 4] = f32_store_(value); }
    void vector(uint32_t offset, Vec3 v) {
        scalar(offset, v.x);
        scalar(offset + 4, v.y);
        scalar(offset + 8, v.z);
    }
};
static_assert(sizeof(Status) == kStatusSize);

void write_motion(Status &out, const display::pad::Motion &sample) {
    auto &ref = *g_motion;
    Vec3 acc = sample.acc;
    float magnitude = acc.length();
    out.vector(0x1C, acc);
    out.scalar(0x28, magnitude);
    out.scalar(0x2C, (acc - ref.previous_acc).length());
    ref.previous_acc = acc;
    out.scalar(0x30, magnitude ? std::hypot(acc.x, acc.y) / magnitude : 1);
    out.scalar(0x34, magnitude ? -acc.z / magnitude : 0);
    out.vector(0x38, sample.gyro);
    out.vector(0x44, sample.angle + ref.angle_offset);
    Direction dir = ref.base * sample.dir;
    // vpad.rpl 0x02002A88 uses acceleration near 1 g to bring the vertical back to world down.
    ref.correction = 0;
    if (ref.revise && magnitude > 0 && std::abs(magnitude - 1) < ref.tolerance) {
        Vec3 down = dir.transform(acc) * (1 / magnitude);
        Vec3 axis = down.cross({0, -1, 0});
        float scale = 1 - std::abs(magnitude - 1) / ref.tolerance;
        float k = ref.weight * scale * scale;
        Vec3 target = down * (1 - k) + Vec3{0, -k, 0};
        if (target.length() > 0) ref.correction = (down - target * (1 / target.length())).length();
        float sine = axis.length();
        if (sine > 0) {
            float angle = std::atan2(k * sine, 1 - k - k * down.y);
            Direction correction;
            correction.rotate(axis * (angle / (sine * 2 * std::numbers::pi_v<float>)));
            dir = correction * dir;
        }
        dir = orthonormal(dir);
        ref.base = dir * sample.dir.transpose();
    }
    out.vector(0x6C, dir.x);
    out.vector(0x78, dir.y);
    out.vector(0x84, dir.z);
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

// vpad.rpl 0x02007094 works in panel space. Keep the last point through release while the
// limited position catches up and the second filter continues along the stroke.
struct TouchFilter {
    Vec3 cur, prev, older, limited, smooth, second, velocity;
    int count = 0;
    bool touched = false;
    float radius = 0, next_radius = 0, jitter = 0, speed = 0, blend = 0;

    void update(Status &out, const input_recording::Sample &pad) {
        TouchData points[3]{};
        auto &raw = points[0];
        raw.touched = pad.touched;
        raw.validity = pad.touched ? 0 : kTouchInvalid;
        speed *= 0.98f;
        constexpr float kPanelScale = 4095.f / 1280.f;
        if (pad.touched) {
            raw.x = pad.touch_x;
            raw.y = pad.touch_y;
            Vec3 point{raw.x * kPanelScale, (720.f - raw.y) * kPanelScale, 0};
            radius = next_radius;
            jitter *= 0.98f;
            if (count < 0) {
                if (count >= -2) jitter += 0.6f;
                count = 1;
            } else {
                count = std::min(count + 1, 4);
                speed += ((point - cur).length() - speed) * 0.2f;
                Vec3 a = prev - older, b = point - cur;
                if (count >= 4 && a.length() > 10 && b.length() > 10 && a.dot(b) < 0.98f * a.length() * b.length())
                    jitter += 0.6f;
            }
            older = prev;
            prev = cur;
            cur = point;
        } else {
            radius = std::max(radius - 8.9f, 0.f);
            if (count > 0) {
                if (count <= 2) jitter += 0.6f;
                count = -1;
            } else count = std::max(count - 1, -3);
        }
        jitter = std::min(jitter, 10.f);
        float t = jitter < 0.01f ? 0 : std::min(jitter, 1.f);
        next_radius = 89 * t;
        Vec3 step{};
        if (!touched && count > 0) {
            older = prev = limited = smooth = second = cur;
            speed = 0;
            velocity = {};
            touched = true;
        } else {
            Vec3 delta = limited - cur;
            if (delta.length() > radius) limited = cur + delta * (radius / delta.length());
            Vec3 d = (limited - smooth) * (1 - 0.6f * t);
            smooth = smooth + d;
            velocity = velocity + (d - velocity) * 0.3f;
            touched = count > 0 || (touched && d.dot(d) >= 0.01f);
            if (touched && velocity.length() > 0) step = velocity * (speed / velocity.length());
        }
        if (count > 0) {
            blend = std::min(blend + 0.1f, 1.f);
            second = second + (smooth - second) * blend;
        } else {
            blend = 0;
            second = second + step;
        }
        auto filtered = [&](TouchData &point, Vec3 v) {
            point.x = uint16_t(std::clamp(std::lround(v.x / kPanelScale), 0L, 65535L));
            point.y = uint16_t(std::clamp(std::lround(720.f - v.y / kPanelScale), 0L, 65535L));
            point.touched = touched;
            point.validity = touched ? 0 : kTouchInvalid;
        };
        filtered(points[1], smooth);
        filtered(points[2], second);
        memcpy(reinterpret_cast<uint8_t *>(&out) + kTouchOffset, points, sizeof points);
    }
};

constexpr int32_t kReadNoSamples = -1;
constexpr uint32_t kButtonHome = 0x0002;
// HOME as the last VPADRead of any process saw it.
bool g_home_held = false;

input_recording::Recording &recording() {
    static input_recording::Recording files(getenv("RECOMP_INPUT_RECORD"), getenv("RECOMP_INPUT_REPLAY"));
    return files;
}

// Everything that looks at the controller goes through here, so a replay sees the recorded order.
input_recording::Sample read_controller() {
    const auto live = g_input.controller.read();
    input_recording::Sample sample{g_input.buttons | live.pad.buttons,
                                   live.pad.left_x,
                                   live.pad.left_y,
                                   live.pad.right_x,
                                   live.pad.right_y,
                                   g_input.touched ? 1u : 0u,
                                   uint32_t(g_input.touch_x),
                                   uint32_t(g_input.touch_y),
                                   live.motion};
    recording().apply(sample);
    return sample;
}

struct Reports {
    using Clock = std::chrono::steady_clock;
    // SDL and headless input expose snapshots without report timestamps. Approximate a held
    // pad at 5 ms intervals, sampling the latest snapshot at the end of each batch.
    static constexpr auto period = std::chrono::milliseconds(5);
    Clock::time_point next{};
    input_recording::Sample last;
    TouchFilter filter;
    std::array<Status, 16> ring;
    uint32_t write = 0, available = 0, previous = 0;

    void push(const input_recording::Sample &pad) {
        auto &out = ring[write];
        write = (write + 1) % ring.size();
        if (available < ring.size()) ++available;
        out.words[0] = pad.buttons;
        out.words[1] = pad.buttons & ~previous;
        out.words[2] = ~pad.buttons & previous;
        previous = pad.buttons;
        auto &origin = *g_origin;
        out.scalar(0x0C, std::clamp(pad.left_x - origin.lx, -1.f, 1.f));
        out.scalar(0x10, std::clamp(pad.left_y - origin.ly, -1.f, 1.f));
        out.scalar(0x14, std::clamp(pad.right_x - origin.rx, -1.f, 1.f));
        out.scalar(0x18, std::clamp(pad.right_y - origin.ry, -1.f, 1.f));
        write_motion(out, pad.motion);
        filter.update(out, pad);
    }

    uint32_t sample(Clock::time_point now) {
        // CAFEPAD1 stores one sample per read, including calibration reads, with no timing data.
        bool recorded = recording().active();
        auto pad = read_controller();
        if (!recorded && now < next && !memcmp(&pad, &last, sizeof pad)) return 0;
        uint32_t callback = 0;
        if (!recorded && next != Clock::time_point{} && now >= next) {
            auto missed = (now - next) / period;
            auto held = last;
            if (missed >= int64_t(ring.size())) {
                // The last snapshot is older than the whole ring: repeat the current one instead. Leave
                // the button edges and acceleration change to the newest sample, the only one many games read.
                missed = ring.size() - 1;
                held = pad;
                held.buttons = previous &= pad.buttons;
                g_motion->previous_acc = pad.motion.acc;
            }
            for (int64_t i = 0; i < missed; ++i) {
                push(held);
                if (auto fn = calibration_sample()) callback = fn;
            }
            previous = last.buttons;
            g_motion->previous_acc = last.motion.acc;
            next = now + period - (now - next) % period;
        } else {
            next = now + period;
        }
        last = pad;
        push(pad);
        if (auto fn = calibration_sample()) callback = fn;
        return callback;
    }
};
ProcessLocal<Reports> g_reports;

} // namespace

HLE(VPADRead) {
    uint32_t chan = ARG(0), status = ARG(1), count = ARG(2), error = ARG(3);
    if (chan != 0 || !kernel::in_foreground() || !count) {
        if (error) st32(error, uint32_t(kReadNoSamples));
        RETURN(0);
    }
    auto &reports = *g_reports;
    uint32_t callback = reports.sample(Reports::Clock::now());
    count = std::min(count, reports.available);
    if (error) st32(error, count ? 0 : uint32_t(kReadNoSamples));
    if (!count) RETURN(0);
    for (uint32_t i = 0; i < count; ++i) {
        auto index = (reports.write + reports.ring.size() - 1 - i) % reports.ring.size();
        memcpy(MEM(status + i * kStatusSize), &reports.ring[index], kStatusSize);
    }
    reports.available = 0;
    const uint32_t buttons = reports.previous;
    // One press reaches one process: the HOME Menu it opens must not see it again.
    bool home = buttons & kButtonHome;
    if (home && !g_home_held) {
        if (kernel::has_home_menu()) {
            iosu::press_home_button(current_process());
        } else {
            log_line("HOME does nothing in the title: %s", kernel::system_mode()
                                                               ? "the HOME Menu has no recompiled program"
                                                               : "it runs without the console's system");
            display::missing_title(kernel::system_mode() ? kernel::home_menu_title() : 0, true);
        }
    }
    g_home_held = home;
    if (callback) {
        sched_leave();
        guest_call(c, callback, 1);
        sched_enter();
    }
    RETURN(count);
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
    if (std::abs(dx) < 100 || std::abs(dy) < 100 || std::abs(dsx) < 100 || std::abs(dsy) < 100) return std::nullopt;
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
