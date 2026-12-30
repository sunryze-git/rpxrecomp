// Asks for each button and stick of a controller that SDL has no layout for, and writes the layout as an SDL mapping.
#pragma once
#include <SDL3/SDL.h>
#include <algorithm>
#include <cstdlib>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace display::pad {

// A joystick's raw state.
struct RawJoystick {
    std::vector<bool> buttons;
    std::vector<int16_t> axes;
    std::vector<uint8_t> hats;

    static RawJoystick read(SDL_Joystick *joystick) {
        RawJoystick raw;
        for (int i = 0; i < SDL_GetNumJoystickButtons(joystick); i++)
            raw.buttons.push_back(SDL_GetJoystickButton(joystick, i));
        for (int i = 0; i < SDL_GetNumJoystickAxes(joystick); i++) raw.axes.push_back(SDL_GetJoystickAxis(joystick, i));
        for (int i = 0; i < SDL_GetNumJoystickHats(joystick); i++) raw.hats.push_back(SDL_GetJoystickHat(joystick, i));
        return raw;
    }
};

class Setup {
public:
    // SDL's names, in the order they are asked for. For a stick, push it right or down.
    static constexpr const char *kSteps[] = {
        "a",
        "b",
        "x",
        "y",
        "dpup",
        "dpdown",
        "dpleft",
        "dpright",
        "leftshoulder",
        "rightshoulder",
        "lefttrigger",
        "righttrigger",
        "back",
        "start",
        "leftstick",
        "rightstick",
        "leftx",
        "lefty",
        "rightx",
        "righty",
    };
    static constexpr size_t kStepCount = std::size(kSteps), kFirstStick = 16;

private:
    static constexpr int kMoved = 16000, kStill = 8000;
    RawJoystick rest;
    std::vector<std::string> found;
    bool waiting = true; // for everything to be let go

    static int distance(int a, int b) { return std::abs(a - b); }

    bool still(const RawJoystick &raw) const {
        for (size_t i = 0; i < raw.buttons.size(); i++)
            if (raw.buttons[i] && !rest.buttons[i]) return false;
        for (size_t i = 0; i < raw.axes.size(); i++)
            if (distance(raw.axes[i], rest.axes[i]) > kStill) return false;
        for (size_t i = 0; i < raw.hats.size(); i++)
            if (raw.hats[i] && raw.hats[i] != rest.hats[i]) return false;
        return true;
    }

    // The axis an input uses, or -1, and which half of it: 0 for all.
    static std::pair<int, char> axis_of(const std::string &input) {
        const bool half = input.starts_with('+') || input.starts_with('-');
        if (input.size() <= half || input[half] != 'a') return {-1, 0};
        return {std::atoi(input.c_str() + half + 1), half ? input[0] : 0};
    }
    // Two steps can share an axis only by its two halves.
    bool taken(const std::string &input) const {
        const auto [axis, half] = axis_of(input);
        return std::ranges::any_of(found, [&](const std::string &other) {
            const auto [used, side] = axis_of(other);
            return axis < 0 || used < 0 ? other == input : used == axis && (!half || !side || side == half);
        });
    }
    bool used_button(const RawJoystick &raw) const {
        for (size_t i = 0; i < raw.buttons.size(); i++)
            if (raw.buttons[i] && !rest.buttons[i] && std::ranges::find(found, "b" + std::to_string(i)) != found.end())
                return true;
        return false;
    }

    // The input that moved, in SDL's notation.
    std::string moved(const RawJoystick &raw, bool stick) const {
        if (!stick) {
            for (size_t i = 0; i < raw.buttons.size(); i++)
                if (raw.buttons[i] && !rest.buttons[i]) return "b" + std::to_string(i);
            for (size_t i = 0; i < raw.hats.size(); i++)
                for (int side : {SDL_HAT_UP, SDL_HAT_RIGHT, SDL_HAT_DOWN, SDL_HAT_LEFT})
                    if (raw.hats[i] == side && rest.hats[i] != side)
                        return "h" + std::to_string(i) + "." + std::to_string(side);
        }
        size_t axis = 0;
        int most = 0;
        for (size_t i = 0; i < raw.axes.size(); i++)
            if (const int by = distance(raw.axes[i], rest.axes[i]); by > most) {
                axis = i;
                most = by;
            }
        if (most < kMoved) return {};
        const std::string name = "a" + std::to_string(axis);
        const bool up = raw.axes[axis] > rest.axes[axis];
        if (stick) return up ? name : name + "~";
        // A trigger may rest at one end of its axis. One that rests in the middle uses half of it.
        if (std::abs(int(rest.axes[axis])) > kMoved) return up ? name : name + "~";
        return (up ? "+" : "-") + name;
    }

public:
    explicit Setup(RawJoystick now) : rest(std::move(now)) {}

    size_t step() const { return found.size(); }
    bool done() const { return found.size() == kStepCount; }

    void update(const RawJoystick &raw) {
        if (done() || raw.buttons.size() != rest.buttons.size() || raw.axes.size() != rest.axes.size() ||
            raw.hats.size() != rest.hats.size())
            return;
        // What was held at the start, as the button that chose the setup, counts once it was let go.
        for (size_t i = 0; i < rest.buttons.size(); i++) rest.buttons[i] = rest.buttons[i] && raw.buttons[i];
        for (size_t i = 0; i < rest.hats.size(); i++)
            if (raw.hats[i] != rest.hats[i]) rest.hats[i] = SDL_HAT_CENTERED;
        // The first step is a button. Until it is pressed, an axis may still report its first real position.
        if (found.empty() && std::ranges::none_of(raw.buttons, std::identity())) rest.axes = raw.axes;
        if (waiting) {
            waiting = !still(raw);
            return;
        }
        // A button that has its place already skips the step, so that the controller alone can do it all.
        if (used_button(raw)) return skip();
        const std::string input = moved(raw, step() >= kFirstStick);
        if (input.empty()) return;
        waiting = true;
        if (!taken(input)) found.push_back(input);
    }
    void skip() {
        if (!done()) found.emplace_back();
        waiting = true;
    }
    void back() {
        if (!found.empty()) found.pop_back();
        waiting = true;
    }

    // Nothing if no button or stick was given.
    std::string mapping(SDL_GUID guid, std::string name) const {
        std::string inputs;
        for (size_t i = 0; i < found.size(); i++)
            if (!found[i].empty()) inputs += std::string(kSteps[i]) + ":" + found[i] + ",";
        if (inputs.empty()) return {};
        std::ranges::replace(name, ',', ' ');
        char id[33];
        SDL_GUIDToString(guid, id, sizeof id);
        return std::string(id) + "," + (name.empty() ? "Controller" : name) + "," + inputs +
               "platform:" + SDL_GetPlatform() + ",";
    }
};

} // namespace display::pad
