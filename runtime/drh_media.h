#pragma once
// A physical GamePad driven by Cafe itself: the DRC transport plus the H.264 encoder and the video
// and audio pacing of Barista's MediaStreamer. It has the shape of display::barista::Client, so it can
// replace the Barista service.
#ifdef __linux__
#include "barista.h"
#include "drh_transport.h"
#include <thread>

namespace drh {

class Media {
    using Clock = std::chrono::steady_clock;
    std::mutex mutex;
    std::atomic<bool> rumble{false};
    std::vector<uint8_t> pending;
    display::pad::Sample latest;
    Clock::time_point received{};
    uint16_t sequence = 0;
    bool streaming = false;
    Transport transport;
    std::jthread worker;

    void take_input(std::span<const uint8_t> report);
    void run(std::stop_token stop);
    void stream(std::stop_token stop);
    void video_loop(std::atomic_bool &halt);
    void audio_loop(std::atomic_bool &halt);

public:
    // Takes ownership of the sockets. The audio queue display::barista::audio feeds the GamePad's speakers.
    explicit Media(Sockets sockets, Peer peer = {});
    Link &link() { return transport; }
    Transport &raw() { return transport; }
    // The radio helper reports the GamePad's station joining or leaving the access point.
    void station(bool associated) { transport.set_associated(associated); }
    bool connected() const;
    // 1 no GamePad, 2 GamePad without recent input, 3 input but not showing the stream, 4 streaming.
    int status();
    void vibrate(bool on) { rumble = on; }
    // 854x480 RGBA; the latest frame is encoded at every video slot.
    void video(std::vector<uint8_t> rgba);
    std::optional<display::pad::Sample> input(float deadzone);
};

} // namespace drh
#endif
