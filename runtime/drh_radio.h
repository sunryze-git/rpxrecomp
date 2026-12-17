#pragma once
// The unprivileged side of the GamePad radio: launches the privileged helper (tools/drh-radio, built as
// cafe-drh-radio) through pkexec, receives the bound DRC sockets it creates for the access point and
// follows its station events. Linux only; elsewhere this header declares nothing.
#ifdef __linux__
#include "drh_link.h"
#include <array>
#include <chrono>
#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <thread>
#include <vector>

namespace drh {

enum class RadioState {
    Starting,      // the helper is starting the access point
    Ready,         // the sockets arrived
    Associated,    // a station joined the access point
    Disconnected,  // the station left
    Failed,        // the helper failed or ended; the message says why
};

struct RadioStatus {
    RadioState state = RadioState::Starting;
    std::string message;
};

// A pairing attempt, apart from the radio's state. The code is the pairing secret shown on screen; it is
// never logged.
enum class PairingState {
    Idle,
    Starting,   // asked, the helper has not answered
    Active,     // the code is valid until the deadline
    Succeeded,  // a GamePad paired
    TimedOut,
    Stopped,
    Failed,     // the message says why
};

struct PairingStatus {
    PairingState state = PairingState::Idle;
    std::string code;  // four digits 0 to 3 (spade, heart, diamond, club) while Active
    std::chrono::steady_clock::time_point deadline;
    std::string message;
    uint64_t token = 0;  // the requester's, from pair(); 0 for Cafe's own UI
};

struct RadioOptions {
    std::string interface;  // the Wi-Fi adapter dedicated to the GamePad
    std::string country;    // optional regulatory country for no-IR channels
    std::string hostapd;    // empty for the helper's default
    int channel = 0;        // 0 for the saved pairing's channel
    uid_t peer_uid = 0;     // the user the helper must run as; only tests change it
};

// One line of the helper's protocol.
struct RadioEvent {
    enum Kind {
        None, ApEnabled, Sockets, StationConnected, StationDisconnected, Error, Stopped,
        Ap, Unpaired, Pairing, Paired, PairTimeout, PairStopped, PairFailed,
    } kind = None;
    std::string text;
};
RadioEvent parse_radio_event(std::string_view line);

// RECOMP_DRH_HELPER overrides the helper path (next to the executable by default) and RECOMP_DRH_ELEVATE
// the way it is run: pkexec (default), sudo (sudo -A) or none.
class Radio {
public:
    using Callback = std::function<void(const RadioStatus &)>;
    using PairingCallback = std::function<void(const PairingStatus &)>;
    // The callbacks run on the radio's thread and must not block.
    explicit Radio(Callback on_change = {}, PairingCallback on_pairing = {});
    ~Radio();
    Radio(const Radio &) = delete;
    Radio &operator=(const Radio &) = delete;

    // Waits up to 20 s for a helper still undoing its changes; `cancel` cuts the wait short and keeps the
    // helper (and its authorization prompt) from starting.
    bool start(const RadioOptions &options, std::stop_token cancel = {});
    // Closes the connection, which stops the helper and undoes its changes, and waits for it.
    void stop();

    RadioStatus status() const;
    // The helper's sockets, valid from Ready until stop(); -1 where there is none (tsf without a monitor
    // interface).
    Sockets sockets() const;

    // The access point's address once the helper has said it, and whether it runs a new pairing that no
    // GamePad has paired with yet.
    std::optional<std::array<uint8_t, 6>> ap_mac() const;
    bool unpaired() const;

    // Starts pairing a GamePad for `seconds` (1 to 3600). False when the sockets have not arrived, the radio
    // failed, or pairing is under way. Pairing does not change status().
    bool pair(int seconds, uint64_t token = 0);
    // Ends a pairing under way; the result is Stopped.
    void stop_pairing();
    PairingStatus pairing() const;

private:
    void worker(std::stop_token stop);
    void apply(const RadioEvent &event, std::vector<int> &fds);
    void set(RadioState state, std::string message);
    void set_pairing(PairingState state, std::string message, std::string code = {});
    void send(std::string line);

    Callback on_change_;
    mutable std::mutex mutex_;
    RadioStatus status_;
    Sockets sockets_;
    PairingStatus pairing_;
    int pairing_seconds_ = 0;
    PairingCallback on_pairing_;
    std::optional<std::array<uint8_t, 6>> ap_mac_;
    bool unpaired_ = false;
    std::string outbound_;
    std::string dir_, path_;
    pid_t helper_ = -1;
    uid_t peer_uid_ = 0;
    bool connected_ = false;
    int listener_ = -1, wake_ = -1;
    std::jthread thread_;
};

}  // namespace drh
#endif
