#pragma once
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <numbers>
#include <optional>
#include <vector>

namespace display::pad {

struct Vec3 {
    float x = 0, y = 0, z = 0;
    Vec3 operator+(Vec3 b) const { return {x + b.x, y + b.y, z + b.z}; }
    Vec3 operator-(Vec3 b) const { return {x - b.x, y - b.y, z - b.z}; }
    Vec3 operator*(float scale) const { return {x * scale, y * scale, z * scale}; }
    float length() const { return std::sqrt(x*x + y*y + z*z); }
    float dot(Vec3 b) const { return x*b.x + y*b.y + z*b.z; }
    Vec3 cross(Vec3 b) const { return {y*b.z - z*b.y, z*b.x - x*b.z, x*b.y - y*b.x}; }
};

struct Direction {
    Vec3 x{1, 0, 0}, y{0, 1, 0}, z{0, 0, 1};

    Vec3 transform(Vec3 v) const { return x * v.x + y * v.y + z * v.z; }
    Direction operator*(const Direction &b) const { return {transform(b.x), transform(b.y), transform(b.z)}; }
    Direction transpose() const { return {{x.x, y.x, z.x}, {x.y, y.y, z.y}, {x.z, y.z, z.z}}; }

    // Rotate the three GamePad axes together, about the local angular velocity vector.
    void rotate(Vec3 turns) {
        float length = turns.length();
        if (!length) return;
        Vec3 axis = turns * (1 / length);
        float angle = length * 2 * std::numbers::pi_v<float>;
        float c = std::cos(angle), s = std::sin(angle);
        auto rotated = [&](Vec3 v) {
            return transform(v * c + axis.cross(v) * s + axis * (axis.dot(v) * (1 - c)));
        };
        Vec3 right = rotated({1, 0, 0}), up = rotated({0, 1, 0});
        x = right * (1 / right.length());
        z = x.cross(up);
        z = z * (1 / z.length());
        y = z.cross(x);
    }
};

struct Motion {
    // Hold the screen 35 degrees above the table. The accumulated angles start at zero.
    static constexpr float pitch = 35 * std::numbers::pi_v<float> / 180;
    Vec3 acc{0, -std::cos(pitch), -std::sin(pitch)}, gyro{}, angle{}; // g, turns per second, turns
    Direction dir{{1, 0, 0}, {0, -acc.y, acc.z}, {0, -acc.z, -acc.y}};

    void move(Vec3 delta, float seconds) {
        gyro = seconds > 0 ? delta * (1 / seconds) : Vec3{};
        angle = angle + delta;
        dir.rotate(delta);
        acc = {-dir.x.y, -dir.y.y, -dir.z.y};
    }
};

struct PadState {
    uint32_t buttons = 0;
    float left_x = 0, left_y = 0, right_x = 0, right_y = 0; // up and right positive
    bool guide = false;
    bool operator==(const PadState &) const = default;
};

inline constexpr uint32_t kLeftStickLeft = 0x40000000, kLeftStickRight = 0x20000000;
inline constexpr uint32_t kLeftStickUp = 0x10000000, kLeftStickDown = 0x08000000;
inline constexpr uint32_t kRightStickLeft = 0x04000000, kRightStickRight = 0x02000000;
inline constexpr uint32_t kRightStickUp = 0x01000000, kRightStickDown = 0x00800000;
inline constexpr uint32_t kLeftDirections = kLeftStickLeft | kLeftStickRight | kLeftStickUp | kLeftStickDown;
inline constexpr uint32_t kRightDirections = kRightStickLeft | kRightStickRight | kRightStickUp | kRightStickDown;
inline constexpr float kStickPress = 0.5f, kStickRelease = 0.3f;

inline uint32_t stick_buttons(float x, float y, uint32_t left, uint32_t right, uint32_t up, uint32_t down) {
    return (x <= -kStickPress ? left : 0) | (x >= kStickPress ? right : 0) | (y >= kStickPress ? up : 0) |
           (y <= -kStickPress ? down : 0);
}

inline uint32_t directions(const PadState &state) {
    return stick_buttons(state.left_x, state.left_y, kLeftStickLeft, kLeftStickRight, kLeftStickUp, kLeftStickDown) |
           stick_buttons(state.right_x, state.right_y, kRightStickLeft, kRightStickRight, kRightStickUp, kRightStickDown);
}

struct Sample {
    PadState pad;
    Motion motion;
};

// The window and scripted input publish independently. A read sees one complete sample.
class Controller {
    std::mutex mutex;
    Sample live;
    std::optional<PadState> sticks;
    std::optional<Motion> motion;
    void (*source)(Sample &) = nullptr;

public:
    // Each read then brings the live sample up to date itself.
    void follow(void (*update)(Sample &)) {
        std::lock_guard guard(mutex);
        source = update;
    }
    void update(const Sample &sample) {
        std::lock_guard guard(mutex);
        live = sample;
    }
    void script(std::optional<PadState> axes, std::optional<Motion> pose) {
        std::lock_guard guard(mutex);
        sticks = axes;
        motion = pose;
    }
    Sample read() {
        std::lock_guard guard(mutex);
        if (source) source(live);
        Sample result = live;
        if (sticks) {
            result.pad = *sticks;
            result.pad.buttons = (live.pad.buttons & ~(kLeftDirections | kRightDirections)) | directions(*sticks);
        }
        if (motion) result.motion = *motion;
        return result;
    }
};

// The GamePad's vibration, as VPADControlMotor sets it: a bit pattern, high bit first, one bit per
// kStep, which plays once.
class Rumble {
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::microseconds kStep{16667};
    std::mutex mutex;
    std::vector<uint8_t> pattern;
    Clock::time_point start;

public:
    void play(std::vector<uint8_t> bits, Clock::time_point now = Clock::now()) {
        std::lock_guard guard(mutex);
        pattern = std::move(bits);
        start = now;
    }
    void stop() { play({}); }
    bool on(Clock::time_point now = Clock::now()) {
        std::lock_guard guard(mutex);
        if (now < start) return false;
        size_t bit = (now - start) / kStep;
        return bit / 8 < pattern.size() && pattern[bit / 8] >> (7 - bit % 8) & 1;
    }
};

} // namespace display::pad
