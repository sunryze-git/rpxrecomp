#pragma once
#include "pad_input.h"
#include <charconv>
#include <deque>
#include <stdexcept>
#include <string_view>

namespace display::pad {

class Script {
    struct Sticks {
        unsigned frame;
        PadState pad;
    };
    struct Pose {
        unsigned frame;
        Vec3 turns;
    };
    std::deque<Sticks> sticks;
    std::deque<Pose> poses;
    std::optional<PadState> axes;
    std::optional<Motion> motion;

    template<class T>
    static T number(std::string_view &text, char separator, const char *error) {
        T value{};
        auto end = text.data() + text.size();
        auto [next, ec] = std::from_chars(text.data(), end, value);
        if (ec != std::errc{} || !std::isfinite(value) || (next == end ? separator != ';' : *next != separator))
            throw std::invalid_argument(error);
        text.remove_prefix(next - text.data() + (next != end));
        return value;
    }

public:
    Script(const char *sticks_env, const char *motion_env) {
        std::string_view s = sticks_env ? sticks_env : "";
        while (!s.empty()) {
            constexpr auto error = "RECOMP_STICKS expects increasing frame,lx,ly,rx,ry entries with axes in [-1,1]";
            Sticks key{};
            key.frame = number<unsigned>(s, ',', error);
            if (!sticks.empty() && key.frame <= sticks.back().frame) throw std::invalid_argument(error);
            auto axis = [&](char sep) {
                float value = number<float>(s, sep, error);
                if (std::abs(value) > 1) throw std::invalid_argument(error);
                return value;
            };
            key.pad = {0, axis(','), axis(','), axis(','), axis(';')};
            sticks.push_back(key);
        }
        s = motion_env ? motion_env : "";
        while (!s.empty()) {
            constexpr auto error = "RECOMP_MOTION expects increasing frame,pitch,yaw,roll entries in degrees";
            unsigned frame = number<unsigned>(s, ',', error);
            if (!poses.empty() && frame <= poses.back().frame) throw std::invalid_argument(error);
            Vec3 turns{-number<float>(s, ',', error), -number<float>(s, ',', error), number<float>(s, ';', error)};
            poses.push_back({frame, turns * (1.f / 360)});
        }
    }

    void apply(Controller &controller, unsigned frame) {
        if (sticks.empty() && poses.empty()) return;
        if (!sticks.empty() && sticks.front().frame == frame) {
            axes = sticks.front().pad;
            sticks.pop_front();
        }
        if (!poses.empty() && poses.front().frame <= frame) {
            const auto &from = poses.front();
            Vec3 target = from.turns;
            if (poses.size() > 1) {
                const auto &to = poses[1];
                if (frame == to.frame) {
                    target = to.turns;
                    poses.pop_front();
                } else {
                    target = target + (to.turns - target) * (float(frame - from.frame) / (to.frame - from.frame));
                }
            } else if (motion && frame > from.frame) {
                poses.pop_front();
                target = motion->angle;
            }
            const bool first = !motion;
            if (first) motion.emplace();
            motion->move(target - motion->angle, first ? 0 : 1.f / 60);
        }
        controller.script(axes, motion);
    }
};

} // namespace display::pad
