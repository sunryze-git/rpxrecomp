// What the user set for one model of controller: which of its buttons presses which GamePad button, and how its
// sticks, triggers and motors behave.
#pragma once
#include "pad_input.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <bitset>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

namespace display::pad {

// The GamePad's VPAD button bits.
inline constexpr uint32_t kA = 0x8000, kB = 0x4000, kX = 0x2000, kY = 0x1000;
inline constexpr uint32_t kLeft = 0x0800, kRight = 0x0400, kUp = 0x0200, kDown = 0x0100;
inline constexpr uint32_t kZL = 0x0080, kZR = 0x0040, kL = 0x0020, kR = 0x0010;
inline constexpr uint32_t kPlus = 0x0008, kMinus = 0x0004, kHome = 0x0002;
inline constexpr uint32_t kStickR = 0x20000, kStickL = 0x40000;

enum class MotionMode { Auto, Mouse, Stick, Off };

// How the controller's raw input is read, as the user sets it.
struct Tuning {
    float deadzone = 0.1f;         // of a stick's travel
    int16_t trigger = 16384;       // axis value at which ZL and ZR count as pressed
    bool face_by_position = false; // the four face buttons follow their place, not their letter
    bool swap_sticks = false;
    bool invert_left_y = false, invert_right_y = false;
    MotionMode motion = MotionMode::Auto;
    bool operator==(const Tuning &) const = default;
};

// What a controller reports, before it is mapped. The labels are those SDL gives the four face
// buttons by position (south, east, west, north).
struct RawPad {
    std::bitset<SDL_GAMEPAD_BUTTON_COUNT> down;
    std::array<int16_t, SDL_GAMEPAD_AXIS_COUNT> axes{};
    std::array<SDL_GamepadButtonLabel, 4> face_labels{};
};

// The button a face button stands for. Letters follow the label on the controller, so A is A on
// an Xbox and a Switch controller alike; a controller with no letters follows the Xbox layout.
// With by_position, the buttons keep the GamePad's places instead (east is A, south is B, north is X
// and west is Y).
inline uint32_t face_button(SDL_GamepadButtonLabel label, int position, bool by_position = false) {
    if (by_position) {
        constexpr uint32_t places[] = {kB, kA, kY, kX};
        return places[position];
    }
    switch (label) {
    case SDL_GAMEPAD_BUTTON_LABEL_A:
    case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return kA;
    case SDL_GAMEPAD_BUTTON_LABEL_B:
    case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return kB;
    case SDL_GAMEPAD_BUTTON_LABEL_X:
    case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: return kX;
    case SDL_GAMEPAD_BUTTON_LABEL_Y:
    case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return kY;
    default: break;
    }
    constexpr uint32_t xbox[] = {kA, kB, kX, kY};
    return xbox[position];
}

// A button of the controller: an SDL_GamepadButton, or a trigger pulled past the press point.
inline constexpr int kLeftTrigger = SDL_GAMEPAD_BUTTON_COUNT, kRightTrigger = kLeftTrigger + 1;
inline constexpr int kSources = kRightTrigger + 1;
inline constexpr int kNoSource = -1, kDefaultSource = -2;

// The GamePad's buttons under the names the settings use, with the button each has on every controller. The
// face buttons depend on the controller.
struct Output {
    const char *id;
    uint32_t button;
    int source;
};
inline constexpr Output kOutputs[] = {
    {"a", kA, kDefaultSource},
    {"b", kB, kDefaultSource},
    {"x", kX, kDefaultSource},
    {"y", kY, kDefaultSource},
    {"up", kUp, SDL_GAMEPAD_BUTTON_DPAD_UP},
    {"down", kDown, SDL_GAMEPAD_BUTTON_DPAD_DOWN},
    {"left", kLeft, SDL_GAMEPAD_BUTTON_DPAD_LEFT},
    {"right", kRight, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
    {"l", kL, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
    {"r", kR, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
    {"zl", kZL, kLeftTrigger},
    {"zr", kZR, kRightTrigger},
    {"plus", kPlus, SDL_GAMEPAD_BUTTON_START},
    {"minus", kMinus, SDL_GAMEPAD_BUTTON_BACK},
    {"home", kHome, SDL_GAMEPAD_BUTTON_MISC1},
    {"stickl", kStickL, SDL_GAMEPAD_BUTTON_LEFT_STICK},
    {"stickr", kStickR, SDL_GAMEPAD_BUTTON_RIGHT_STICK},
};
inline constexpr size_t kOutputCount = std::size(kOutputs);

inline int default_source(size_t output, const std::array<SDL_GamepadButtonLabel, 4> &labels, bool by_position) {
    if (kOutputs[output].source != kDefaultSource) return kOutputs[output].source;
    for (int i = 0; i < 4; i++)
        if (face_button(labels[i], i, by_position) == kOutputs[output].button) return SDL_GAMEPAD_BUTTON_SOUTH + i;
    return kNoSource;
}

// Up to two of the controller's buttons press each of the GamePad's.
struct Bindings {
    struct Pair {
        int first = kDefaultSource, second = kNoSource;
        bool operator==(const Pair &) const = default;
    };
    std::array<Pair, kOutputCount> outputs{};
    bool operator==(const Bindings &) const = default;
};

struct Profile {
    Tuning tuning;
    Bindings bindings;
    float rumble = 1; // of the strength games get by default

    // Reads "name=value" pairs separated by semicolons on top of base: deadzone, trigger (0 to 1), faces, swapSticks,
    // invertLeftY, invertRightY, rumble, and a source for each output ("a") and its second one ("a2"), where -1 is
    // none. Unknown names and values that cannot be read are left out.
    static Profile parse(std::string_view text, const Tuning &base) {
        Profile result{base};
        while (!text.empty()) {
            const size_t end = std::min(text.find(';'), text.size());
            const std::string_view entry = text.substr(0, end);
            text.remove_prefix(std::min(end + 1, text.size()));
            const size_t equals = entry.find('=');
            if (equals == entry.npos) continue;
            const std::string_view name = entry.substr(0, equals), value = entry.substr(equals + 1);
            double number = 0;
            const auto read = std::from_chars(value.data(), value.data() + value.size(), number);
            if (read.ec != std::errc() || read.ptr != value.data() + value.size() || !std::isfinite(number)) continue;
            Tuning &tuning = result.tuning;
            if (name == "deadzone") tuning.deadzone = float(std::clamp(number, 0.0, 0.5));
            else if (name == "trigger") tuning.trigger = int16_t(std::lround(std::clamp(number, 0.0, 1.0) * 32767));
            else if (name == "faces") tuning.face_by_position = number == 1;
            else if (name == "swapSticks") tuning.swap_sticks = number == 1;
            else if (name == "invertLeftY") tuning.invert_left_y = number == 1;
            else if (name == "invertRightY") tuning.invert_right_y = number == 1;
            else if (name == "rumble") result.rumble = float(std::clamp(number, 0.0, 1.0));
            else
                for (size_t i = 0; i < kOutputCount; i++) {
                    const std::string_view id = kOutputs[i].id;
                    if (!name.starts_with(id) || number < kNoSource || number >= kSources ||
                        number != std::floor(number))
                        continue;
                    if (name == id) result.bindings.outputs[i].first = int(number);
                    else if (name.substr(id.size()) == "2") result.bindings.outputs[i].second = int(number);
                }
        }
        return result;
    }
};

inline bool source_held(const RawPad &raw, int source, int16_t trigger) {
    if (source == kLeftTrigger) return raw.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] >= trigger;
    if (source == kRightTrigger) return raw.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] >= trigger;
    return source >= 0 && raw.down[source];
}

// Whether SDL reports a touch as this button: Steam controllers feel the thumbs on their sticks and the hands on
// their grips. Those are down all the time, so they press nothing.
inline bool touch_sensor(uint16_t vendor, uint16_t product, int source) {
    const bool steam =
        vendor == 0x28de || (vendor == 0x0f0d && (product == 0x01ab || product == 0x0196)); // HORIPAD for Steam
    return steam && source >= SDL_GAMEPAD_BUTTON_MISC3 && source <= SDL_GAMEPAD_BUTTON_MISC6;
}

// What a controller of this type calls a button.
inline const char *source_name(SDL_GamepadType type, SDL_GamepadButtonLabel label, int source) {
    const bool sony = type == SDL_GAMEPAD_TYPE_PS3 || type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5;
    const bool joycon =
        type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT || type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT;
    const bool nintendo =
        joycon || type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR;
    const bool cube = type == SDL_GAMEPAD_TYPE_GAMECUBE;
    const auto named = [&](const char *sony_name, const char *nintendo_name, const char *other) {
        return sony ? sony_name : nintendo ? nintendo_name : other;
    };
    switch (label) {
    case SDL_GAMEPAD_BUTTON_LABEL_A: return "A";
    case SDL_GAMEPAD_BUTTON_LABEL_B: return "B";
    case SDL_GAMEPAD_BUTTON_LABEL_X: return "X";
    case SDL_GAMEPAD_BUTTON_LABEL_Y: return "Y";
    case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return "Cross";
    case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return "Circle";
    case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: return "Square";
    case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return "Triangle";
    default: break;
    }
    // SDL turns a single Joy-Con sideways, which makes its own L and ZL, or R and ZR, paddles.
    switch (source) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return "Bottom button";
    case SDL_GAMEPAD_BUTTON_EAST: return "Right button";
    case SDL_GAMEPAD_BUTTON_WEST: return "Left button";
    case SDL_GAMEPAD_BUTTON_NORTH: return "Top button";
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return "D-pad up";
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return "D-pad down";
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return "D-pad left";
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return "D-pad right";
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return joycon ? "SL" : named("L1", "L", "LB");
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return cube ? "Z" : joycon ? "SR" : named("R1", "R", "RB");
    case kLeftTrigger: return cube ? "L" : named("L2", "ZL", "LT");
    case kRightTrigger: return cube ? "R" : named("R2", "ZR", "RT");
    case SDL_GAMEPAD_BUTTON_BACK:
        return type == SDL_GAMEPAD_TYPE_PS5   ? "Create"
               : type == SDL_GAMEPAD_TYPE_PS4 ? "Share"
                                              : named("Select", "Minus", "View");
    case SDL_GAMEPAD_BUTTON_START:
        return type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT ? "Minus"
               : cube || type == SDL_GAMEPAD_TYPE_PS3               ? "Start"
                                                                    : named("Options", "Plus", "Menu");
    case SDL_GAMEPAD_BUTTON_LEFT_STICK:
        return joycon ? "Stick click" : named("L3", "Left stick click", "Left stick click");
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return named("R3", "Right stick click", "Right stick click");
    case SDL_GAMEPAD_BUTTON_MISC1:
        return type == SDL_GAMEPAD_TYPE_PS5 ? "Microphone" : named("Extra 1", "Capture", "Share");
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1: return joycon ? "R" : "Right paddle 1";
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE1: return joycon ? "L" : "Left paddle 1";
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2: return joycon ? "ZR" : "Right paddle 2";
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE2: return joycon ? "ZL" : "Left paddle 2";
    case SDL_GAMEPAD_BUTTON_TOUCHPAD: return "Touchpad";
    case SDL_GAMEPAD_BUTTON_MISC2: return "Extra 2";
    case SDL_GAMEPAD_BUTTON_MISC3: return cube ? "L click" : "Extra 3";
    case SDL_GAMEPAD_BUTTON_MISC4: return cube ? "R click" : "Extra 4";
    case SDL_GAMEPAD_BUTTON_MISC5: return "Extra 5";
    case SDL_GAMEPAD_BUTTON_MISC6: return "Extra 6";
    default: return nullptr; // Guide belongs to the menu.
    }
}

} // namespace display::pad
