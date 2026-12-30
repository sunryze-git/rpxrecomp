#pragma once
#include "display_gamepad.h"
#include "display_geometry.h"
#include "runtime.h"
#include <array>
#include <atomic>
#include <string_view>

namespace display {

// The controller's buttons and sticks, which the keyboard's buttons add to.
inline void on_pad(const pad::PadState &state, const pad::Motion &motion = {}) {
    g_input.controller.update({state, motion});
}

// The keyboard's buttons as the interface lists them, with their Qt::Key values: the arrows are the
// +Control Pad, Z/X/A/S are A/B/X/Y, Q/W are L/R, E/R are ZL/ZR, Return is +, Backspace is -
// and H is HOME.
struct KeyBinding {
    const char *id;
    uint32_t button;
    int key;
};
inline constexpr int kQtKeyEnter = 0x01000005;
inline constexpr KeyBinding kKeyBindings[] = {
    {"a", pad::kA, 0x5a},
    {"b", pad::kB, 0x58},
    {"x", pad::kX, 0x41},
    {"y", pad::kY, 0x53},
    {"up", pad::kUp, 0x01000013},
    {"down", pad::kDown, 0x01000015},
    {"left", pad::kLeft, 0x01000012},
    {"right", pad::kRight, 0x01000014},
    {"l", pad::kL, 0x51},
    {"r", pad::kR, 0x57},
    {"zl", pad::kZL, 0x45},
    {"zr", pad::kZR, 0x52},
    {"plus", pad::kPlus, pad::kKeyReturn},
    {"minus", pad::kMinus, 0x01000003},
    {"home", pad::kHome, 0x48},
};

// Which key presses which button. Any thread.
class KeyBindings {
    std::array<std::atomic<int>, std::size(kKeyBindings)> keys;

public:
    KeyBindings() { reset(); }
    void reset() {
        for (size_t i = 0; i < keys.size(); i++) keys[i] = kKeyBindings[i].key;
    }
    enum class Result { Unknown, Same, Changed };
    // A key of 0 unbinds.
    Result set(std::string_view id, int key) {
        for (size_t i = 0; i < keys.size(); i++)
            if (id == kKeyBindings[i].id) return keys[i].exchange(key) == key ? Result::Same : Result::Changed;
        return Result::Unknown;
    }
    uint32_t buttons(int key) const {
        if (key == kQtKeyEnter) key = pad::kKeyReturn;
        uint32_t result = 0;
        for (size_t i = 0; key && i < keys.size(); i++)
            if (keys[i] == key) result |= kKeyBindings[i].button;
        return result;
    }
    // A key that is bound as it is wins over its Latin meaning: older versions saved a letter of another
    // alphabet as it is.
    uint32_t buttons(int key, int latin) const {
        const uint32_t own = buttons(key);
        return own ? own : buttons(latin);
    }
};
inline KeyBindings g_keys;

// The keys as Qt::Key values, with the Latin meaning of a letter of another alphabet.
inline void on_key(int key, bool down, int latin = 0) {
    const uint32_t buttons = g_keys.buttons(key, latin);
    if (down) g_input.buttons |= buttons;
    else g_input.buttons &= ~buttons;
}

// Whether the mouse over the GamePad picture works as the stylus.
inline std::atomic<bool> g_stylus{true};

// The mouse over the GamePad picture is the stylus. x and y are in window coordinates.
inline void on_pointer(const ScreenLayout &layout, float x, float y, float window_width, float window_height,
                       bool pressed) {
    if (window_width <= 0 || window_height <= 0 || !g_stylus) {
        g_input.touched = false;
        return;
    }
    float dx = x * layout.pixel_width / window_width - layout.drc.x;
    float dy = y * layout.pixel_height / window_height - layout.drc.y;
    if (dx >= 0 && dx < layout.drc.w && dy >= 0 && dy < layout.drc.h) {
        g_input.touch_x = (int)(dx * 1280 / layout.drc.w);
        g_input.touch_y = (int)(dy * 720 / layout.drc.h);
        g_input.touched = pressed;
    } else {
        g_input.touched = false;
    }
}

// The mouse, as mods get it. False for a place outside the TV's picture.
inline bool tv_position(const ScreenLayout &layout, float &x, float &y, float window_width, float window_height) {
    if (window_width <= 0 || window_height <= 0 || layout.tv.w <= 0 || layout.tv.h <= 0) return false;
    x = (x * layout.pixel_width / window_width - layout.tv.x) / layout.tv.w;
    y = (y * layout.pixel_height / window_height - layout.tv.y) / layout.tv.h;
    return x >= 0 && x < 1 && y >= 0 && y < 1;
}

} // namespace display
