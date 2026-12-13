#pragma once
// A real Wii U GamePad: through the Barista service (barista.h) or Cafe's own radio (drh_gamepad.h).
#include "pad_input.h"
#include <optional>
#include <vector>

namespace display {

class PhysicalPad {
public:
    virtual ~PhysicalPad() = default;
    // True while the pad's video and audio should be produced.
    virtual bool connected() const = 0;
    // As CafeUiHost::gamepad_status: 1 waiting for a session, 2 session without GamePad input,
    // 3 receiving input, 4 the GamePad plays the stream, 5 the session failed.
    virtual int status() = 0;
    virtual void vibrate(bool on) = 0;
    // 854x480 RGBA.
    virtual void video(std::vector<uint8_t> rgba) = 0;
    virtual std::optional<pad::Sample> input(float deadzone) = 0;
};

} // namespace display
