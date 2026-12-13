#pragma once
// GamePad input report decoding and video conversion shared by the GamePad clients.
#include "barista.h"
#include "display_gamepad.h"
#include <algorithm>
#include <cstring>

namespace display::barista::drc {

constexpr size_t kPitch = 864;

inline bool convert(std::span<const uint8_t> rgba, std::vector<uint8_t> &yuv) {
    if (rgba.size() != kWidth * kHeight * 4) return false;
    yuv.resize(kPitch * kHeight * 3 / 2);
    if (!SDL_ConvertPixels(kWidth, kHeight, SDL_PIXELFORMAT_RGBA32, rgba.data(), kWidth * 4,
                           SDL_PIXELFORMAT_IYUV, yuv.data(), kPitch)) {
        yuv.clear();
        return false;
    }
    // The encoder consumes whole macroblocks. Repeat the last visible column in each plane.
    auto row = yuv.begin();
    for (int subsample : {1, 2, 2}) {
        for (int y = 0; y < kHeight / subsample; ++y) {
            auto edge = row + kWidth / subsample;
            std::fill(edge, row + kPitch / subsample, edge[-1]);
            row += kPitch / subsample;
        }
    }
    return true;
}

inline int16_t axis(const uint8_t *p) {
    int raw = p[0] | (p[1] << 8);
    return std::clamp(raw - 2050, -1150, 1150) * 32767 / 1150;
}

inline std::optional<pad::Touch> touch(const uint8_t *p) {
    int x = 0, y = 0, pressure = 0;
    for (int i = 0; i < 10; ++i, p += 4) {
        x += p[0] | ((p[1] & 15) << 8);
        y += p[2] | ((p[3] & 15) << 8);
        if (i < 4) pressure |= p[1] & 0x70;
    }
    if (!pressure) return {};
    // Nominal libdrc calibration anchors. Panel Y runs up from the bottom.
    auto point = [](float v, int pixels, int extent) {
        return uint16_t(std::clamp(int(v * extent / pixels), 0, extent - 1));
    };
    return pad::Touch{point(20 + (x / 10.f - 195) * 814 / 3682, kWidth, 1280),
                      point(20 + (3818 - y / 10.f) * 440 / 3445, kHeight, 720)};
}

// data is a 128-byte report, or 152 bytes with six calibrated IMU floats appended (acceleration in g,
// then angular velocity in degrees per second).
inline void decode(pad::Sample &sample, std::span<const uint8_t> data, float seconds) {
    auto p = data.data();
    auto &state = sample.pad;
    state.buttons = (p[2] << 8) | (p[3] & 0xfe);
    if (p[80] & 0x80) state.buttons |= pad::kStickL;
    if (p[80] & 0x40) state.buttons |= pad::kStickR;
    if (p[80] & 0x20) state.buttons |= 0x10000; // TV
    state.left_x = axis(p + 6) / 32767.f;
    state.left_y = axis(p + 8) / 32767.f;
    state.right_x = axis(p + 10) / 32767.f;
    state.right_y = axis(p + 12) / 32767.f;
    sample.touch = touch(p + 36);

    // IMU1 reports calibrated SDL axes. Legacy reports carry signed 16/24-bit UIC samples.
    auto accel = [&](int i) { return int16_t(p[i] | p[i + 1] << 8) / (800.f * SDL_STANDARD_GRAVITY); };
    auto gyro = [&](int i) {
        int raw = p[i] | p[i + 1] << 8 | p[i + 2] << 16;
        return ((raw ^ 0x800000) - 0x800000) * (1200.f / 154000);
    };
    pad::Vec3 gravity{-accel(17), -accel(19), accel(15)}, rate{gyro(24), gyro(27), gyro(21)};
    if (data.size() == 152) {
        float values[6];
        std::memcpy(values, p + 128, sizeof values);
        auto [ax, ay, az, gx, gy, gz] = values;
        if (std::abs(ax) <= 16 && std::abs(ay) <= 16 && std::abs(az) <= 16 &&
            std::abs(gx) <= 100000 && std::abs(gy) <= 100000 && std::abs(gz) <= 100000) {
            gravity = {ax, ay, az};
            rate = {gx, gy, gz};
        }
    }
    // Match Aim::sensor's conversion from SDL to VPAD axes, with turns as the angular unit.
    gravity.y = -gravity.y;
    rate = pad::Vec3{-rate.x, rate.y, -rate.z} * (1.f / 360);
    auto &motion = sample.motion;
    if (seconds > 0 && seconds <= 0.1f) motion.move(rate * seconds, seconds);
    motion.gyro = rate;
    motion.acc = gravity;
}

} // namespace display::barista::drc
