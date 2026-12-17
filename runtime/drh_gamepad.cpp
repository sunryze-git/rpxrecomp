#include "drh_gamepad.h"
#ifdef __linux__
#include "drh_backend.h"
#include "runtime.h"
#include <fcntl.h>
#include <filesystem>

namespace drh {
using namespace std::chrono_literals;

namespace {
std::mutex preferred_mutex;
std::string preferred;
} // namespace

void set_preferred_interface(std::string name) {
    std::lock_guard guard(preferred_mutex);
    preferred = std::move(name);
}

std::string default_interface() {
    if (const char *name = getenv("RECOMP_DRH_INTERFACE"); name && *name) return name;
    {
        std::lock_guard guard(preferred_mutex);
        if (!preferred.empty()) return preferred;
    }
    std::string found;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator("/sys/class/net", ec)) {
        if (!std::filesystem::exists(entry.path() / "wireless", ec)) continue;
        if (!found.empty()) return {};
        found = entry.path().filename();
    }
    return found;
}

Gamepad::Gamepad() : supervisor([this](std::stop_token stop) { supervise(stop); }) {}

Gamepad::~Gamepad() {
    supervisor = {};
    detach();
    radio.stop();
}

void Gamepad::supervise(std::stop_token stop) {
    Backend::get().set_pairing(this);
    RadioOptions options;
    options.interface = default_interface();
    if (const char *country = getenv("RECOMP_DRH_COUNTRY")) options.country = country;
    if (options.interface.empty()) log_line("GamePad: set RECOMP_DRH_INTERFACE to the Wi-Fi adapter for the GamePad");
    // Starting waits for a previous helper to finish undoing its changes, unless the GamePad goes first.
    if (options.interface.empty() || !radio.start(options, stop)) {
        {
            std::lock_guard guard(mutex);
            failed = true;
        }
        Backend::get().set_pairing(nullptr);
        return;
    }
    for (; !stop.stop_requested(); std::this_thread::sleep_for(50ms)) {
        const auto state = radio.status().state;
        std::lock_guard guard(mutex);
        if (state == radio_state && (media || state == RadioState::Starting)) continue;
        radio_state = state;
        if (state == RadioState::Failed) break;
        if (state == RadioState::Starting) continue;
        if (!media) {
            // Media owns its sockets; the radio closes its own copies when it stops.
            const Sockets from = radio.sockets();
            auto dup = [](int fd) { return fd < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0); };
            media = std::make_unique<Media>(Sockets{dup(from.message), dup(from.video), dup(from.audio),
                                                    dup(from.input), dup(from.command), dup(from.unknown),
                                                    dup(from.tsf)});
            Backend::get().set_ap_mac(radio.ap_mac());
            Backend::get().set_link(&media->link());
        }
        media->station(state == RadioState::Associated);
    }
    if (radio_state == RadioState::Failed) {
        {
            std::lock_guard guard(mutex);
            failed = true;
        }
        detach();
    }
}

void Gamepad::detach() {
    std::unique_ptr<Media> old;
    {
        std::lock_guard guard(mutex);
        old = std::move(media);
    }
    Backend::get().set_pairing(nullptr);
    Backend::get().set_ap_mac(std::nullopt);
    // Commands in flight end with the transport's cancellation once the backend no longer enters it.
    if (old) Backend::get().set_link(nullptr);
}

bool Gamepad::connected() const {
    std::lock_guard guard(mutex);
    return media && media->connected();
}

int Gamepad::status() {
    std::lock_guard guard(mutex);
    if (failed) return 5;
    return media ? media->status() : 1;
}

void Gamepad::vibrate(bool on) {
    std::lock_guard guard(mutex);
    if (media) media->vibrate(on);
}

void Gamepad::video(std::vector<uint8_t> rgba) {
    std::lock_guard guard(mutex);
    if (media) media->video(std::move(rgba));
}

std::optional<display::pad::Sample> Gamepad::input(float deadzone) {
    std::lock_guard guard(mutex);
    return media ? media->input(deadzone) : std::nullopt;
}

} // namespace drh
#endif
