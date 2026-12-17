#pragma once
// The console side of the GamePad's DRC protocol over sockets the radio helper bound. Adapted from
// Barista's RuntimeTransport (see drh/README.md).
#ifdef __linux__
#include "drh/motion_calibration.h"
#include "drh_link.h"
#include <functional>
#include <memory>
#include <string>

namespace drh {

enum class Channel : uint8_t { Message, Video, Audio, Input, Command, Unknown };

// Where the GamePad listens. The defaults are its address on the access point network.
struct Peer {
    std::string address = "192.168.1.11";
    uint16_t video = 50120, audio = 50121, command = 50123, unknown = 50125;
};

struct TransportStats {
    uint64_t command_retries = 0, command_timeouts = 0, input_packets = 0;
    uint64_t video_packets_sent = 0, audio_packets_sent = 0, send_errors = 0, resync_requests = 0;
};

// One worker thread polls the sockets, runs the command transactions and keeps the media clock.
// Everything is thread safe. Generic CDC commands (query type 0) share the command port with the
// transport's own transactions, one in flight at a time in submission order; the UVC/UAC keepalive
// (query type 1) runs beside them.
class Transport final : public Link {
public:
    using InputHandler = std::function<void(std::span<const uint8_t>)>;

    // Takes ownership of the sockets. on_input runs on the worker for each valid 128-byte report.
    // Throws std::invalid_argument when the peer address is not an IPv4 address.
    explicit Transport(Sockets sockets, Peer peer = {}, InputHandler on_input = {});
    ~Transport() override;
    Transport(const Transport &) = delete;
    Transport &operator=(const Transport &) = delete;

    // Completes queued and in-flight commands with kCdcCancelled and joins the worker. Called from a
    // callback it only asks the worker to exit.
    void stop();

    LinkStatus status() const override;
    // Command results: a reply is matched by sequence and by the txid the transport assigned. The
    // query is resent after min(1 s, timeout / 3) until the GamePad acks it, then every second. The
    // command times out `timeout` after submission. A command still pending when the link drops
    // completes with kCdcNoDevice; one submitted after stop() completes inline with kCdcCancelled.
    void command(std::vector<uint8_t> packet, std::chrono::milliseconds timeout,
                 std::function<void(CdcReply)> done) override;
    std::optional<std::vector<uint8_t>> input(std::chrono::milliseconds *age = nullptr) const override;
    std::vector<uint8_t> eeprom() const override;
    // The switch rides on the UVC/UAC request. Packets are queued only while it is on, up to 250 ms;
    // the oldest samples go first when the queue is full. Switching or losing the link clears it.
    void set_microphone(bool enabled) override;
    size_t take_microphone(std::vector<int16_t> &samples) override;

    // The access point reports the station joining or leaving. Leaving resets the protocol state.
    void set_associated(bool associated);
    // Input is flowing and the UVC/UAC keepalive has been answered: media may start.
    bool session_ready() const;
    bool send(Channel channel, std::span<const uint8_t> payload, std::string &error, bool *would_block = nullptr);
    // True once per GamePad request for a new video keyframe.
    bool take_video_resync();
    // The GamePad's media clock in microseconds: the monitor interface's TSF, else time since start.
    uint32_t timestamp_us() const;
    barista::drh::MotionCalibration motion_calibration() const;
    TransportStats stats() const;

    // LCD level 1 (dimmest) to 5, and the camera switch of the UVC/UAC request. Camera video arrives
    // on the video port and is not decoded here.
    void set_lcd_brightness(uint8_t level);
    void set_camera_enabled(bool enabled);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace drh
#endif
