#pragma once
// The virtual DRH: the GamePad radio as IOS-PAD's /dev/ccr_cdc and the nsysccr HLE see it. It answers
// the DRH's own commands itself and keeps the GamePad settings both sides share. With a physical link
// (drh_link.h) it also forwards the commands for the GamePad that are known to be safe; without one it
// behaves as the virtual pad always did.
#include "drh_link.h"
#include "ios.h"
#include <array>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <vector>

namespace drh {

struct Entry;
struct Attempt;

// IOS-PAD's own errors (console.md 1.4) beyond the ones in drh_link.h.
constexpr int32_t kWrongCount = int32_t(0xFFEE0066), kWrongSize = int32_t(0xFFEE0069);
constexpr int32_t kReplyTooLong = int32_t(0xFFEE006E), kBadMagic = int32_t(0xFFEE0071);
constexpr int32_t kBadFlags = int32_t(0xFFEE0076), kBadService = int32_t(0xFFEE0079);
constexpr int32_t kBadMethod = int32_t(0xFFEE007A), kBadSize = int32_t(0xFFEE007C);

// CCRSysGetPairingState's values and the results the guest sees from the pairing calls.
constexpr uint32_t kPairingIdle = 0, kPairingActive = 1, kPairingTimedOut = 2;
constexpr int32_t kPairingBusy = -6, kNotPairing = -7;

// What starts and stops a pairing for the guest: Cafe's GamePad radio.
class PairingControl {
public:
    virtual ~PairingControl() = default;
    // False when the radio cannot pair yet; the guest retries. The result comes back to pairing_ended with
    // `token`.
    virtual bool start(int seconds, uint64_t token) = 0;
    virtual void stop() = 0;
};

// The result of one command: the IOS-PAD result and, when it is 0, the reply's 12-byte generic header
// and payload.
struct Answer {
    int32_t result = 0;
    std::vector<uint8_t> packet;
    std::span<const uint8_t> payload() const {
        return packet.size() > 12 ? std::span<const uint8_t>(packet).subspan(12) : std::span<const uint8_t>();
    }
};

// A guest buffer of an ioctlv: where it is on the host and in the guest, and its length.
struct Span {
    uint8_t *data = nullptr;
    uint32_t addr = 0, len = 0;
};

// What an ioctlv gives back: its result and the bytes for the guest's output buffers. The adapter
// applies the writes where the guest's memory may be touched, which is not where a reply arrives.
struct Completion {
    int32_t result = 0;
    struct Write {
        uint8_t *to;
        std::vector<uint8_t> bytes;
    };
    std::vector<Write> writes;
    void apply() const;
};

class Backend {
public:
    static Backend &get();

    // The physical GamePad, or null for the virtual one. Returns once no call is entering the old link;
    // commands in flight finish with the link's own answer, so clear it before destroying the link.
    void set_link(Link *link);
    bool has_link() const;

    // A /dev/ccr_cdc ioctlv. Returns true with `now` filled when the answer is known at once.
    // Otherwise returns false and `done` runs once, later, on another thread: a forwarded command
    // waits for the GamePad.
    bool ioctlv(uint32_t cmd, std::span<const Span> in, std::span<const Span> out, Completion &now,
                std::function<void(Completion)> done);

    // One typed command. `done` may run before this returns. A command that is not known to be safe is
    // refused with ios::kInvalid and logged once.
    void perform(uint32_t cmd, Dest dest, std::vector<uint8_t> payload, std::function<void(Answer)> done);
    // As perform, waiting for the answer for at most the command's own bound.
    Answer perform_wait(uint32_t cmd, Dest dest, std::vector<uint8_t> payload);

    // The GamePad is on the access point and speaks the protocol. Always true for the virtual one.
    bool associated() const;
    // The input report's NFC status nibble and TV menu button; 0 without a GamePad link.
    uint32_t nfc_status() const;
    bool tv_menu() const;
    // What vpad and vpadbase decode from a 128-byte input report (vpad.rpl 0x02002A88, vpadbase.rpl 0x0200371C).
    struct PadReport {
        bool live = false;  // a report under a second old; otherwise every field is 0
        uint8_t headphones = 0, mic = 0, battery = 0, slide_volume = 0, slide_volume_ex = 0, irc = 0;
        uint8_t message_led = 0, lcd = 0, sensor_bar = 0, troll_invalid = 0, video_streaming = 0;
        uint8_t volume_override = 0;
        bool power_button = false;
        int32_t magnet[3] = {};  // signed 24-bit samples, from bytes 30, 32 and 34 (each with 76, 77, 78)
    };
    // `eeprom` is the UIC EEPROM, or empty. A report under 128 bytes decodes as not live.
    static PadReport decode_report(std::span<const uint8_t> report, std::span<const uint8_t> eeprom);
    // The physical GamePad's latest report; nullopt for the virtual one.
    std::optional<PadReport> pad_report() const;

    // Pairing as the console's CCRSys calls have it (hle_drc.cpp). Without a control, pairing ends at once.
    // Clearing the control while a pairing runs ends it as timed out. A control must not call back into
    // set_pairing.
    void set_pairing(PairingControl *control);
    // The access point's address, which cmd 201 answers and the pincode comes from; none for the DRH's own.
    void set_ap_mac(std::optional<std::array<uint8_t, 6>> mac);
    int32_t start_pairing(int seconds);  // 0, or kPairingBusy
    int32_t stop_pairing();              // 0, or kNotPairing
    // The control's result for the pairing started with `token`: a GamePad paired, or it ended any other way.
    // A result for an earlier request, or for one the guest did not make (token 0), is ignored.
    void pairing_ended(uint64_t token, bool paired);
    uint32_t pairing_state() const { return pairing_state_; }
    uint32_t pincode() const;

    // Settings shared with the HLE.
    uint32_t lcd_power() const { return lcd_power_; }
    void set_lcd_power(uint32_t value) { lcd_power_ = value; }
    uint32_t cabc_mode() const { return cabc_mode_; }
    void set_cabc_mode(uint32_t value) { cabc_mode_ = value; }
    // The LCD mode (1 to 5) is the GamePad's brightness level.
    uint32_t lcd_mode();
    void set_lcd_mode(uint32_t level);
    void reset_lcd_settings();
    uint8_t drh_state() const { return drh_state_; }
    bool eco() const { return drh_state_ == kStateEco; }

    static constexpr uint8_t kStateEco = 4, kStateCafe = 0xFF;

private:
    friend struct Attempt;
    Backend() = default;
    void send(std::vector<uint8_t> request, std::chrono::milliseconds timeout, std::function<void(CdcReply)> done);
    void perform(const Entry &entry, Dest dest, std::vector<uint8_t> payload, std::function<void(Answer)> done);
    Answer local(const Entry &entry, std::span<const uint8_t> payload);
    void report_once(uint32_t cmd, const char *what, const char *name);

    // The link is used outside the lock, so that a link's own locks cannot invert with ours; set_link waits
    // for the calls in progress. A link callback must not call it.
    struct Use;
    mutable std::mutex mutex_;
    mutable std::condition_variable idle_;
    Link *link_ = nullptr;
    mutable int in_use_ = 0;
    std::set<uint32_t> reported_;
    std::atomic<uint32_t> lcd_power_{1}, lcd_mode_{1}, cabc_mode_{0};
    std::atomic<bool> lcd_mode_synced_{false};
    std::mutex pairing_mutex_;  // held across the control's calls; the state is atomic for the HLE's polls
    PairingControl *pairing_ = nullptr;
    // The state with the request it belongs to change together under result_mutex_, which the control's
    // calls never hold.
    std::mutex result_mutex_;
    uint64_t pairing_token_ = 0, next_token_ = 0;
    std::atomic<uint32_t> pairing_state_{kPairingIdle};
    std::optional<std::array<uint8_t, 6>> ap_mac_;  // under mutex_
    std::atomic<uint8_t> drh_state_{kStateCafe};
    // The values of IOS-PAD's local controls (ioctls 901 to 903), which the virtual DRH only records.
    std::atomic<uint32_t> drh_check_{1}, power_button_{1}, compat_mode_{0};
};

// Backend::pad_report() for the HLE's vpad and vpadbase, which also notes the power button's edge in every
// fresh report (hle_drc.cpp).
std::optional<Backend::PadReport> read_pad_report();

} // namespace drh
