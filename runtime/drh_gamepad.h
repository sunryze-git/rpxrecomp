#pragma once
// A physical GamePad on Cafe's own radio: the privileged helper's access point (drh_radio), the DRC
// protocol and media (drh_media), and the virtual DRH's link to the pad (drh_backend).
#ifdef __linux__
#include "drh_backend.h"
#include "drh_media.h"
#include "drh_radio.h"
#include "physical_pad.h"
#include <memory>

namespace drh {

class Gamepad : public display::PhysicalPad, private PairingControl {
    mutable std::mutex mutex;
    std::unique_ptr<Media> media;
    RadioState radio_state = RadioState::Starting;
    bool failed = false;
    Radio radio{{}, [](const PairingStatus &status) {
        // The guest's pairing is over whichever way the helper ended it.
        if (status.state >= PairingState::Succeeded) Backend::get().pairing_ended(status.token, status.state == PairingState::Succeeded);
    }};
    std::jthread supervisor;

    void supervise(std::stop_token stop);
    void detach();
    bool start(int seconds, uint64_t token) override { return radio.pair(seconds, token); }
    void stop() override { radio.stop_pairing(); }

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

    // Pairs a GamePad for `seconds` (1 to 3600) from Cafe's own UI; the guest's System Settings does the
    // same through the virtual DRH. False when the radio is not ready or a pairing is under way. The status
    // carries the code to show (never to log) and the result.
    bool pair(int seconds) { return radio.pair(seconds); }
    void stop_pairing() { radio.stop_pairing(); }
    PairingStatus pairing() const { return radio.pairing(); }
    // False when the radio runs a new pairing that no GamePad has paired with yet.
    bool paired() const { return !radio.unpaired(); }
};

// The adapter the user chose in the UI, empty for automatic. Read when the radio starts.
void set_preferred_interface(std::string name);
// RECOMP_DRH_INTERFACE, else the adapter the user chose, else the only wireless one, or empty when there is
// none or several.
std::string default_interface();

} // namespace drh
#endif
