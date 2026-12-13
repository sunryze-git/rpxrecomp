#pragma once
// A physical GamePad on Cafe's own radio: the privileged helper's access point (drh_radio), the DRC
// protocol and media (drh_media), and the virtual DRH's link to the pad (drh_backend).
#ifdef __linux__
#include "drh_media.h"
#include "drh_radio.h"
#include "physical_pad.h"
#include <memory>

namespace drh {

class Gamepad : public display::PhysicalPad {
    mutable std::mutex mutex;
    std::unique_ptr<Media> media;
    RadioState radio_state = RadioState::Starting;
    bool failed = false;
    Radio radio;
    std::jthread supervisor;

    void supervise(std::stop_token stop);
    void detach();

public:
    // RECOMP_DRH_INTERFACE names the adapter (the only wireless one by default) and
    // RECOMP_DRH_COUNTRY an optional regulatory country.
    Gamepad();
    ~Gamepad() override;
    bool connected() const override;
    int status() override;
    void vibrate(bool on) override;
    void video(std::vector<uint8_t> rgba) override;
    std::optional<display::pad::Sample> input(float deadzone) override;
};

// The wireless adapter to use, or empty when there is not exactly one.
std::string default_interface();

} // namespace drh
#endif
