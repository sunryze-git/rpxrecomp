#pragma once
// The physical GamePad link as the virtual DRH sees it. The radio helper (tools/drh-radio) owns the
// adapter and passes Cafe bound sockets; drh_transport speaks the DRC protocol over them;
// drh_backend answers IOS-PAD's /dev/ccr_cdc and the nsysccr HLE from it.
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace drh {

// Sockets the privileged helper creates on the access point interface and passes with SCM_RIGHTS,
// in this order. The UDP sockets are bound to the console address (192.168.1.10) at the console
// ports and to the device. tsf is a SOCK_SEQPACKET socket of TsfSample records the helper reads from a
// monitor interface of the same PHY, or -1 when there is no monitor interface. The raw monitor socket
// stays in the helper: it could capture and inject any frame on the channel.
struct Sockets {
    int message = -1;  // 50010
    int video = -1;    // 50020
    int audio = -1;    // 50021
    int input = -1;    // 50022
    int command = -1;  // 50023
    int unknown = -1;  // 50025
    int tsf = -1;
    static constexpr size_t kCount = 7;
};

// The radio's TSF in a frame's radiotap header and the kernel's CLOCK_REALTIME receive time.
struct TsfSample {
    int64_t received_ns;
    uint64_t tsf;
};

// IOS-PAD's CDC destinations (byte 5 of the generic header is dest << 5).
enum class Dest : uint8_t { Drh = 1, Drc0 = 2, Drc1 = 3 };

// IOS-PAD errors for a CDC request (console.md 1.4). A nonzero GamePad status s becomes 0xffe30000 | s.
constexpr int32_t kCdcCancelled = int32_t(0xFFEE006A), kCdcTimeout = int32_t(0xFFEE006B),
                  kCdcNoDevice = int32_t(0xFFEE006D);

struct CdcReply {
    int32_t result = 0;            // 0, or one of the errors above
    std::vector<uint8_t> packet;   // the reply's 12-byte generic header and payload, when result is 0
};

struct LinkStatus {
    bool associated = false;  // the GamePad's station is on the access point
    bool ready = false;       // the DRC protocol is up: input arrives and commands can be sent
    bool streaming = false;   // the GamePad shows the stream (not waiting for it)
    std::optional<uint8_t> battery;  // charge as the input report carries it
    uint8_t power_status = 0;
    uint8_t volume = 0;
};

// Implemented by drh_transport. Thread safe. Callbacks run on the transport's worker thread and must
// not block.
class Link {
public:
    virtual ~Link() = default;
    virtual LinkStatus status() const = 0;
    // Sends one generic CDC command (12-byte header + payload; the transport assigns the txid and
    // wraps it as a query of type 0 on the command port) to the GamePad. done runs exactly once:
    // with the matching reply, kCdcTimeout after `timeout` with retries, kCdcNoDevice when the link
    // is not ready, or kCdcCancelled on shutdown.
    virtual void command(std::vector<uint8_t> packet, std::chrono::milliseconds timeout,
                         std::function<void(CdcReply)> done) = 0;
    // The latest 128-byte input report, and how long ago it arrived.
    virtual std::optional<std::vector<uint8_t>> input(std::chrono::milliseconds *age = nullptr) const = 0;
    // The GamePad's 768-byte UIC EEPROM as the link read it, or empty before it has.
    virtual std::vector<uint8_t> eeprom() const { return {}; }
    // Turns the GamePad's microphone stream on or off.
    virtual void set_microphone(bool enabled) {}
    // Moves the queued 16 kHz mono samples (host-endian int16) onto the end of `samples` and returns
    // how many.
    virtual size_t take_microphone(std::vector<int16_t> &samples) { return 0; }
};

} // namespace drh
