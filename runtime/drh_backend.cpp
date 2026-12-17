// The virtual DRH behind /dev/ccr_cdc and the nsysccr HLE (drh_backend.h).
//
// Every command IOS-PAD's ioctl table knows is classified below by who may answer it. A command for the
// DRH (destination 1) is answered here. A command for the GamePad (2 or 3) is forwarded over the link
// when its wire protocol is known and it cannot change the GamePad for good, and refused otherwise. The
// table comes from nsysccr's typed wrappers (payload sizes, from the sizes each wrapper passes) and the
// wire service and method numbers of /dev/ccr_cdc on WiiUBrew. Commands that update firmware, write the
// GamePad's EEPROM, reboot or shut it down, change its Wi-Fi keys, or that are not in the table never
// leave the host.
#include "drh/motion_calibration.h"
#include "drh_backend.h"
#include "runtime.h"
#include <algorithm>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <optional>

namespace drh {

enum Route : uint8_t { No, Local, Fwd }; // No: refused
enum : uint8_t { kRead = 1, kSplit = 2 };
constexpr uint16_t kAny = 0xFFFF;

// cmd = service * 100 + method for the typed commands, but the wire method is the command's own: the
// last two columns are what goes on the wire. `in` and `out` are the payload bytes of the request and of the
// reply. kRead marks a command that only reads, so a lost reply may be asked again. kSplit marks the NFC
// form of two input vectors, the object and the request, and a separate output vector.
struct Entry {
    uint16_t cmd;
    uint8_t service, method;
    Route drh, drc;
    uint16_t in, out;
    uint8_t flags;
    const char *name;
};

namespace {

// DRC-bound commands in this table that are forwarded were checked against the GamePad's behavior:
// 0/0, 0/10, 4/4, 5/6 (UIC EEPROM read, captured), 5/0x14 (brightness, Barista), 4/8 and 4/9 (camera,
// Barista) and 5/0x10 (NFC, Barista). The other forwarded reads and settings follow nsysccr's sizes,
// including the microphone mode, the display message, the camera register table, the app launch
// parameter, the LCD CABC and volume override, the virtual surround parameter and the TV menu setting
// (5/0x16, sent routinely by VPADSetTVMenuInvalid). Refused: the 0/x updates and reset, service 1
// (network credentials and WLAN settings), 2/4 to 2/16 (association, WPS, credentials), service 3
// (statistics), the service 4 state and manufacturing commands, shutdown (4/0x1a), 5/12, 5/13, 5/0x19 and
// 5/0x1b to 5/0x1e (UIC writes), rumble (5/3, owned by the host's input path), the IR control and the TV
// remote signal, button and test commands (5/0x11 to 5/0x13, 5/0x17, 5/0x18, which accept arbitrary
// payloads or may persist on the pad) and anything not listed.
constexpr Entry kTable[] = {
    {0, 0, 0x00, Local, Fwd, 0, 8, kRead, "SoftwareGetVersion"},
    {1, 0, 0x01, No, No, 0, 0, 0, "SoftwareReset"},
    {2, 0, 0x02, No, No, 0, 0, 0, "SoftwareUpdate"},
    {3, 0, 0x04, No, No, 0, 0, 0, "SoftwareActivate"},
    {4, 0, 0x05, No, No, 0, 0, 0, "SoftwareAbort"},
    {5, 0, 0x09, No, No, 0, 0, 0, "SoftwareSetDrcBootScreen"},
    {6, 0, 0x0a, No, Fwd, 1, 4, kRead, "SoftwareGetExtId"},
    {7, 0, 0x0b, No, No, 0, 0, 0, "SoftwareExtUpdate"},
    {8, 0, 0x0d, No, No, 0, 0, 0, "SoftwareLangUpdate"},
    {9, 0, 0x0f, No, No, 0, 0, 0, "SoftwareLangActivate"},
    {10, 0, 0x10, No, No, 0, 0, 0, "SoftwareCaffeineUpdate"},
    {11, 0, 0x13, No, No, 0, 0, 0, "SoftwareCaffeineAbort"},
    {12, 0, 0x14, No, No, 0, 0, 0, "SoftwareCaffeineErase"},
    {100, 1, 0x00, No, No, 0, 0, 0, "SetNetworkCredentials"},
    {101, 1, 0x01, No, No, 0, 0, 0, "SetNetworkFilter"},
    {102, 1, 0x02, No, No, 0, 0, 0, "SetWlanSettings"},
    {103, 1, 0x03, No, No, 0, 0, 0, "GetNetworkCredentials"},
    {104, 1, 0x04, No, No, 0, 0, 0, "GetNetworkFilter"},
    {105, 1, 0x05, No, No, 0, 0, 0, "GetWlanSettings"},
    {106, 1, 0x06, No, No, 0, 0, 0, "GetHardwareMode"},
    {107, 1, 0x07, No, No, 0, 0, 0, "SetWowlSettings"},
    {108, 1, 0x08, No, No, 0, 0, 0, "GetWowlSettings"},
    {110, 1, 0x0a, No, No, 0, 0, 0, "SetWlanSettingsRuntime"},
    {200, 2, 0x00, Local, Fwd, 0, 0, kRead, "DevicePing"},
    {201, 2, 0x01, Local, No, 0, 7, 0, "GetMacAddress"},
    {202, 2, 0x02, Local, No, 0, 55, 0, "GetAssociatedList"},
    {204, 2, 0x04, No, No, 0, 0, 0, "Disassociate"},
    {205, 2, 0x05, No, No, 0, 0, 0, "SetStationId"},
    {206, 2, 0x06, No, No, 0, 0, 0, "WpsStart"},
    {207, 2, 0x07, No, No, 0, 0, 0, "WpsStop"},
    {208, 2, 0x08, Local, No, 0, 4, 0, "WpsStatus"},
    {209, 2, 0x0a, No, No, 0, 0, 0, "WowlWakeDrc"},
    {210, 2, 0x0c, No, No, 0, 0, 0, "GetDrcCredential"},
    {211, 2, 0x0d, No, No, 0, 0, 0, "SetMultiDrc"},
    {212, 2, 0x0e, No, No, 0, 0, 0, "GetMultiDrc"},
    {213, 2, 0x0f, No, No, 0, 0, 0, "GetStationId"},
    {214, 2, 0x10, No, No, 0, 0, 0, "SetWlChannelScan"},
    {300, 3, 0x00, No, No, 0, 0, 0, "WlanClearStatsEx"},
    {301, 3, 0x01, No, No, 0, 0, 0, "WlanGeneralStats"},
    {302, 3, 0x02, No, No, 0, 0, 0, "WlanConnectionStats"},
    {303, 3, 0x03, No, No, 0, 0, 0, "WlanPhyStats"},
    {304, 3, 0x04, No, No, 0, 0, 0, "WlanPacketStats"},
    {305, 3, 0x05, No, No, 0, 0, 0, "WlanWmmStats"},
    {306, 3, 0x06, No, No, 0, 0, 0, "GetWlanRSSIAntEx"},
    {307, 3, 0x07, No, No, 0, 0, 0, "GetWlanApcs"},
    {308, 3, 0x08, No, No, 0, 0, 0, "GetWlanIcs"},
    {309, 3, 0x09, No, No, 0, 0, 0, "GetWlanDcs"},
    {310, 3, 0x0a, No, No, 0, 0, 0, "GetWlanThermal"},
    {400, 4, 0x00, Local, No, 1, 0, 0, "SysSetDrhState"},
    {401, 4, 0x0e, No, No, 0, 0, 0, "SysSetDrcState"},
    {402, 4, 0x02, Local, No, 4, 0, 0, "SysSetTime"},
    {403, 4, 0x03, No, No, 0, 0, 0, "SysSetAVMode"},
    {404, 4, 0x04, Local, Fwd, 0, 28, kRead, "SysGetInfo"},
    {405, 4, 0x05, No, Fwd, 0, 1, kRead, "SysGetDrcState"},
    {406, 4, 0x06, Local, No, 0, 1, 0, "SysGetDrhState"},
    {407, 4, 0x07, No, Fwd, 0, 2, kRead, "SysGetAVMode"},
    {408, 4, 0x08, No, Fwd, 4, 0, 0, "SysSetCameraDisplayMode"},
    {409, 4, 0x09, No, Fwd, 0, 4, kRead, "SysGetCameraDisplayMode"},
    {410, 4, 0x0a, No, Fwd, 1, 0, 0, "SysSetMicrophoneMode"},
    {411, 4, 0x0b, No, Fwd, 0, 1, kRead, "SysGetMicrophoneMode"},
    {412, 4, 0x0c, No, No, 0, 0, 0, "SysGetManufacturingTestResult"},
    {413, 4, 0x0d, No, No, 0, 0, 0, "SysGetServiceErrorLog"},
    {414, 4, 0x0f, No, No, 0, 0, 0, "SysSetVideoEncodingRate"},
    {415, 4, 0x10, No, Fwd, 0, 2, kRead, "SysGetVideoEncodingRate"},
    {416, 4, 0x11, No, No, 0, 0, 0, "SysSetVideoEncodingHint"},
    {417, 4, 0x12, No, No, 0, 0, 0, "SysManufacturingWowlWrite"},
    {418, 4, 0x13, No, No, 0, 0, 0, "SysGetManufacturingWlanSettings"},
    {419, 4, 0x14, No, Fwd, 4, 0, 0, "SysDrcDisplayMessage"},
    {421, 4, 0x16, No, No, 0, 0, 0, "SysDeletsDrhSettings"},
    {422, 4, 0x17, No, No, 0, 0, 0, "SysSetDrcCameraRegisterTable"},
    {423, 4, 0x18, No, Fwd, 2, 2, kRead, "SysGetDrcCameraRegisterTable"},
    {424, 4, 0x19, No, No, 0, 0, 0, "SysGetWlanInformation"},
    {425, 4, 0x1b, No, No, 0, 0, 0, "SysSetManufacturingTestMode"},
    {426, 4, 0x1c, No, Fwd, 0, 4, kRead, "SysGetDrcBootParameter"},
    {427, 4, 0x1e, No, No, 0, 0, 0, "SysDisplayCaffeineNotification"},
    {428, 4, 0x1f, No, Fwd, 0x20, 0x100, kRead, "SysGetDrcAppLaunchParameter"},
    {429, 4, 0x20, No, No, 0, 0, 0, "SysSetWiimodeSettings"},
    {430, 4, 0x21, No, No, 0, 0, 0, "SysSetCaffeineNotificationInfo"},
    {431, 4, 0x1a, No, No, 0, 0, 0, "SysConsoleShutdownInd"},
    {500, 5, 0x00, No, Fwd, 0, 6, kRead, "PerGetBatteryParams"},
    {501, 5, 0x01, No, Fwd, 1, 0, 0, "PerSetSensorbarLed"},
    {502, 5, 0x02, No, Fwd, 102, 0, 0, "PerSetMessageLed"},
    {503, 5, 0x03, No, No, 0, 0, 0, "PerSetRumbleParamsEx"},
    {504, 5, 0x04, No, Fwd, 2, 0, 0, "PerSetLcdBrightness"},
    {506, 5, 0x06, No, Fwd, 0, 772, kRead, "PerGetUicEeprom"},
    {507, 5, 0x07, No, Fwd, 0, 2, kRead, "PerGetLcdBrightness"},
    {508, 5, 0x08, No, Fwd, 1, 0, 0, "PerSetLcdMute"},
    {509, 5, 0x09, No, Fwd, 0, 1, kRead, "PerGetLcdMute"},
    {510, 5, 0x0a, No, Fwd, 1, 0, 0, "PerSetAudioMute"},
    {511, 5, 0x0b, No, Fwd, 0, 1, kRead, "PerGetAudioMute"},
    {512, 5, 0x0c, No, No, 0, 0, 0, "PerSetUicConfig"},
    {513, 5, 0x0d, No, No, 0, 0, 0, "PerClearUicConfig"},
    {514, 5, 0x0e, No, Fwd, 5, 0, 0, "PerSetLcdCabc"},
    {515, 5, 0x0f, No, Fwd, 0, 5, kRead, "PerGetLcdCabc"},
    {516, 5, 0x10, No, Fwd, kAny, kAny, kSplit, "PerNfcControl"},
    {517, 5, 0x11, No, No, 0, 0, 0, "PerIrdaControl"},
    {518, 5, 0x12, No, No, 0, 0, 0, "PerSetTvRemoteSignal"},
    {519, 5, 0x13, No, No, 0, 0, 0, "PerSetTvRemoteButton"},
    {520, 5, 0x15, No, Fwd, 0, 1, kRead, "PerLcdBrightnessIdGet"},
    {521, 5, 0x14, No, Fwd, 1, 0, 0, "PerLcdBrightnessIdSet"},
    {522, 5, 0x16, No, Fwd, 1, 0, 0, "PerTvRemoteControl"},
    {523, 5, 0x17, No, No, 0, 0, 0, "PerTvRemoteTestCodeSend"},
    {524, 5, 0x18, No, No, 0, 0, 0, "PerTvRemoteTestCodesetSet"},
    {525, 5, 0x19, No, No, 0, 0, 0, "PerSetLcdBrightnessTable"},
    {526, 5, 0x1a, No, Fwd, 0, 13, kRead, "PerGetLcdBrightnessTable"},
    {527, 5, 0x1b, No, No, 0, 0, 0, "PerSetTpCalibConfig"},
    {528, 5, 0x1c, No, Fwd, 0x20, kAny, kRead, "PerGetVirtualSurroundParam"},
    {529, 5, 0x1d, No, Fwd, 0x20, 0, 0, "PerSetVolumeOverride"},
    {530, 5, 0x1e, No, No, 0, 0, 0, "PerClearCaffeineSettings"},
};

constexpr bool sorted() {
    for (size_t i = 1; i < std::size(kTable); i++)
        if (kTable[i - 1].cmd >= kTable[i].cmd) return false;
    return true;
}
static_assert(sorted());

const Entry *find(uint32_t cmd) {
    const Entry *entry = std::lower_bound(std::begin(kTable), std::end(kTable), cmd,
                                          [](const Entry &e, uint32_t value) { return e.cmd < value; });
    return entry != std::end(kTable) && entry->cmd == cmd ? entry : nullptr;
}

const Entry *find_wire(uint8_t service, uint8_t method) {
    for (const Entry &e : kTable)
        if (e.service == service && e.method == method) return &e;
    return nullptr;
}

// Local operations of IOS-PAD itself (console.md 1.2).
constexpr uint32_t kRaw = 900, kEnableDrhCheck = 901, kEnablePowerButton = 902, kSetCompatMode = 903;
// Ioctlv 802: the associated GamePads, with no input and one 0x37-byte output, a count and two entries
// of 27 bytes. PAD copies its saved list (0x11f49cc4, list at 0x1212bb30). ACP reads only the count
// (0xe0030850, 0xe002b3e0), so the entry stays zero. Typed command 202 returns the same list.
constexpr uint32_t kGetAssociatedList = 802, kAssociatedListSize = 0x37;
// Ioctlv 502, a message LED pattern for a GamePad in one input vector (ACP 0xe00b6598, PAD 0x11f4b190),
// is accepted without a GamePad.
constexpr uint32_t kSetMessageLed = 502;
// The typed commands' object: the destination word at +0x14, the payload from +0x18 (nsysccr 0x24a4).
constexpr uint32_t kDestOffset = 0x14, kPayloadOffset = 0x18;
constexpr uint32_t kRawHeaderSize = 15;
// IOS-PAD's packet buffers hold 0x400 bytes of reply and 0x410 of request (console.md 1.1).
constexpr size_t kMaxPayload = 0x400;
// The GamePad's own per-method timeout and retries for everything forwarded (console.md 1.3).
constexpr std::chrono::milliseconds kPadTimeout{700};
constexpr int kPadRetries = 3;
// perform_wait's bound: one command with its retries, with a little slack.
constexpr std::chrono::milliseconds kWaitBound{kPadTimeout * (kPadRetries + 1) + std::chrono::milliseconds(700)};
// What the virtual DRH reports: a version past IOS-PAD's gate at 0x17ffffff, and the board and chip
// values of the GamePad's own system information.
constexpr uint32_t kDrhVersion = 0x190c0117, kBoard = 0x0b, kChip = 0x40;
constexpr uint8_t kMac[6] = {0x02, 0, 0, 0, 0, 1};

uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
void put32(std::vector<uint8_t> &v, uint32_t x) {
    for (int shift = 24; shift >= 0; shift -= 8) v.push_back(uint8_t(x >> shift));
}

// A generic CDC packet: magic, version, transaction and fragment (the transport sets the transaction;
// IOS-PAD sets fragment bit 11), flags, service, method, status and payload size.
std::vector<uint8_t> packet(uint8_t flags, uint8_t service, uint8_t method, std::span<const uint8_t> payload,
                            uint16_t status = 0) {
    std::vector<uint8_t> p = {0x7e, 0x01, 0x00, 0x08, 0x00, flags, service, method,
                              uint8_t(status >> 8), uint8_t(status), uint8_t(payload.size() >> 8),
                              uint8_t(payload.size())};
    p.insert(p.end(), payload.begin(), payload.end());
    return p;
}

// The reply's flags: 1 | destination << 2 (console.md 1.2).
uint8_t reply_flags(Dest dest) { return uint8_t(1 | uint8_t(dest) << 2); }

// The only NFC operations that are sent on: start, result check, abort, shutdown and the Type 2 reads.
// The write (0x16) and anything else stay home.
bool nfc_allowed(std::span<const uint8_t> payload) {
    if (payload.empty()) return false;
    switch (payload[0]) {
    case 0x00: case 0x04: case 0x05: case 0x06: case 0x14: case 0x15: return true;
    default: return false;
    }
}

// What the GamePad's reply means: IOS-PAD's validation (console.md 1.4) except the flags and the
// transaction, which the transport checks.
int32_t validate(const Entry &entry, const std::vector<uint8_t> &p) {
    if (p.size() < 12) return kBadSize;
    if (p[0] != 0x7e) return kBadMagic;
    if (p[1] != 1) return kBadMagic + 1;
    if (p[6] != entry.service) return kBadService;
    if (p[7] != entry.method) return kBadMethod;
    if (uint16_t status = uint16_t(p[8] << 8 | p[9])) return int32_t(0xFFE30000u | status);
    size_t size = size_t(p[10]) << 8 | p[11];
    if (size != p.size() - 12 || (entry.out != kAny && size != entry.out)) return kBadSize;
    return 0;
}

} // namespace

// One command in flight to the GamePad. A lost reply to a read is asked again, up to IOS-PAD's count;
// anything else is sent once, because a timeout does not say whether the GamePad acted on it.
struct Attempt : std::enable_shared_from_this<Attempt> {
    Backend &backend;
    const Entry &entry;
    std::vector<uint8_t> request;
    int retries_left;
    std::function<void(Answer)> done;

    Attempt(Backend &b, const Entry &e, std::vector<uint8_t> r, std::function<void(Answer)> d)
        : backend(b), entry(e), request(std::move(r)), retries_left(e.flags & kRead ? kPadRetries : 0),
          done(std::move(d)) {}

    void send() {
        auto self = shared_from_this();
        backend.send(request, kPadTimeout, [self](CdcReply reply) { self->reply(std::move(reply)); });
    }
    void reply(CdcReply reply) {
        if (reply.result == kCdcTimeout && retries_left-- > 0) return send();
        Answer answer;
        answer.result = reply.result;
        if (reply.result == 0) {
            answer.result = validate(entry, reply.packet);
            answer.packet = std::move(reply.packet);
        }
        done(std::move(answer));
    }
};

void Completion::apply() const {
    for (const Write &w : writes) memcpy(w.to, w.bytes.data(), w.bytes.size());
}

Backend &Backend::get() {
    static Backend backend;
    return backend;
}

// A link held for one call.
struct Backend::Use {
    const Backend &backend;
    Link *link;
    explicit Use(const Backend &b) : backend(b) {
        std::lock_guard lock(backend.mutex_);
        link = backend.link_;
        if (link) backend.in_use_++;
    }
    ~Use() {
        if (!link) return;
        std::lock_guard lock(backend.mutex_);
        if (--backend.in_use_ == 0) backend.idle_.notify_all();
    }
};

void Backend::set_link(Link *link) {
    std::unique_lock lock(mutex_);
    link_ = link;
    lcd_mode_synced_ = false;
    idle_.wait(lock, [&] { return in_use_ == 0; });
}

void Backend::set_pairing(PairingControl *control) {
    std::lock_guard lock(pairing_mutex_);
    pairing_ = control;
    std::lock_guard result(result_mutex_);
    if (!control && pairing_state_ == kPairingActive) pairing_state_ = kPairingTimedOut;
}

void Backend::set_ap_mac(std::optional<std::array<uint8_t, 6>> mac) {
    std::lock_guard lock(mutex_);
    ap_mac_ = mac;
}

int32_t Backend::start_pairing(int seconds) {
    std::lock_guard lock(pairing_mutex_);
    if (!pairing_) {
        pairing_state_ = kPairingIdle;
        return 0;
    }
    // Active before the radio starts, so a result its worker reports before start returns is not lost.
    uint32_t before;
    uint64_t token;
    {
        std::lock_guard result(result_mutex_);
        before = pairing_state_;
        if (before == kPairingActive) return 0;
        token = pairing_token_ = ++next_token_;
        pairing_state_ = kPairingActive;
    }
    if (pairing_->start(std::clamp(seconds, 1, 3600), token)) return 0;
    std::lock_guard result(result_mutex_);
    if (pairing_token_ == token && pairing_state_ == kPairingActive) pairing_state_ = before;
    return kPairingBusy;
}

int32_t Backend::stop_pairing() {
    std::lock_guard lock(pairing_mutex_);
    {
        std::lock_guard result(result_mutex_);
        if (pairing_state_ != kPairingActive) return kNotPairing;
        pairing_state_ = kPairingIdle;
    }
    if (pairing_) pairing_->stop();
    return 0;
}

void Backend::pairing_ended(uint64_t token, bool paired) {
    std::lock_guard result(result_mutex_);
    if (token && token == pairing_token_ && pairing_state_ == kPairingActive) pairing_state_ = paired ? kPairingIdle : kPairingTimedOut;
}

uint32_t Backend::pincode() const {
    std::lock_guard lock(mutex_);
    const uint32_t b = ap_mac_ ? (*ap_mac_)[5] : kMac[5];
    return ((b >> 6) & 3) * 1000 + ((b >> 4) & 3) * 100 + ((b >> 2) & 3) * 10 + (b & 3);
}

bool Backend::has_link() const {
    std::lock_guard lock(mutex_);
    return link_ != nullptr;
}

void Backend::send(std::vector<uint8_t> request, std::chrono::milliseconds timeout,
                   std::function<void(CdcReply)> done) {
    Use use(*this);
    if (!use.link) return done({kCdcNoDevice, {}});
    use.link->command(std::move(request), timeout, std::move(done));
}

void Backend::report_once(uint32_t cmd, const char *what, const char *name) {
    {
        std::lock_guard lock(mutex_);
        if (!reported_.insert(cmd).second) return;
    }
    log_line("ccr_cdc: command %u%s%s %s", cmd, *name ? " " : "", name, what);
}

bool Backend::associated() const {
    Use use(*this);
    if (!use.link) return true;
    LinkStatus status = use.link->status();
    return status.associated && status.ready;
}

// The slide volume limits: the EEPROM record at 0x11A, else its backup at 0x19A, else the defaults.
static std::pair<uint8_t, uint8_t> slide_volume_limits(std::span<const uint8_t> eeprom) {
    if (eeprom.size() == 0x300) {
        for (size_t at : {0x11A, 0x19A}) {
            auto record = eeprom.subspan(at, 4);
            if (barista::drh::calibration_detail::HasValidCrc(record)) return {record[0], record[1]};
        }
    }
    return {0x10, 0xEF};
}

Backend::PadReport Backend::decode_report(std::span<const uint8_t> report, std::span<const uint8_t> eeprom) {
    PadReport out;
    if (report.size() < 128) return out;
    const uint8_t *p = report.data();
    out.live = true;
    out.headphones = (p[4] >> 5) & 1;
    out.power_button = p[4] & 2;
    out.slide_volume = p[14];
    out.battery = (p[0x49] >> 4) & 7;
    out.mic = (p[0x4F] >> 4) & 0xF;
    out.irc = p[0x51] & 3;
    out.message_led = p[0x4B] >> 7;
    out.lcd = uint8_t((((p[0x31] >> 6) & 1) | (((p[0x37] >> 6) & 1) << 1)) << 1 | ((p[0x4B] >> 6) & 1));
    out.sensor_bar = p[0x53] >> 7;
    out.troll_invalid = (p[0x53] >> 6) & 1;
    out.video_streaming = (p[0x53] >> 2) & 0xF;
    out.volume_override = p[0x54] & 1;
    auto [low, high] = slide_volume_limits(eeprom);
    int v = p[14];
    out.slide_volume_ex = v <= low ? 0 : v >= high ? 255 : (v - low) * 255 / (high - low);
    for (int i = 0; i < 3; i++) {
        int32_t sample = p[30 + 2 * i] | (p[31 + 2 * i] << 8) | (p[76 + i] << 16);
        out.magnet[i] = (sample ^ 0x800000) - 0x800000;
    }
    return out;
}

std::optional<Backend::PadReport> Backend::pad_report() const {
    Use use(*this);
    if (!use.link) return std::nullopt;
    std::chrono::milliseconds age{};
    auto report = use.link->input(&age);
    if (!report || age > std::chrono::seconds(1)) return PadReport{};
    return decode_report(*report, use.link->eeprom());
}

// Input report byte 80: the NFC status in its low nibble, the TV menu button at 0x10 (console.md 4.4).
// A report older than a second says nothing.
static std::optional<uint8_t> extra_buttons(const Link *link) {
    std::chrono::milliseconds age{};
    auto report = link->input(&age);
    if (!report || report->size() < 81 || age > std::chrono::seconds(1)) return std::nullopt;
    return (*report)[80];
}
uint32_t Backend::nfc_status() const {
    Use use(*this);
    return use.link ? extra_buttons(use.link).value_or(0) & 0x0f : 0;
}
bool Backend::tv_menu() const {
    Use use(*this);
    return use.link && (extra_buttons(use.link).value_or(0) & 0x10);
}

uint32_t Backend::lcd_mode() {
    if (!lcd_mode_synced_ && has_link() && associated()) {
        // Once per link: a GamePad that does not answer would otherwise stall every read.
        lcd_mode_synced_ = true;
        Answer answer = perform_wait(520, Dest::Drc0, {});
        if (answer.result == 0 && answer.payload().size() == 1 && answer.payload()[0] >= 1 && answer.payload()[0] <= 5)
            lcd_mode_ = answer.payload()[0];
    }
    return lcd_mode_;
}

void Backend::set_lcd_mode(uint32_t level) {
    lcd_mode_ = level;
    lcd_mode_synced_ = true;
    if (!has_link()) return;
    perform(521, Dest::Drc0, {uint8_t(level)}, [](Answer answer) {
        if (answer.result) log_line("ccr_cdc: setting the GamePad's brightness failed (%08x)", (unsigned)answer.result);
    });
}

void Backend::reset_lcd_settings() {
    lcd_mode_ = 1;
    cabc_mode_ = 0;
}

// The DRH's own answers. A generic packet carries each, so that the raw command returns the same bytes
// a GamePad's reply would have.
Answer Backend::local(const Entry &entry, std::span<const uint8_t> payload) {
    std::vector<uint8_t> reply;
    switch (entry.cmd) {
    case 0: // running and active version
        put32(reply, kDrhVersion);
        put32(reply, kDrhVersion);
        break;
    case 200: break; // ping
    case 201: { // device byte and address: the access point's while there is one
        reply.push_back(uint8_t(Dest::Drh));
        std::lock_guard lock(mutex_);
        if (ap_mac_) reply.insert(reply.end(), ap_mac_->begin(), ap_mac_->end());
        else reply.insert(reply.end(), std::begin(kMac), std::end(kMac));
        break;
    }
    case 202: // the associated list: a count and two entries of 27 bytes, which stay zero
        reply.assign(kAssociatedListSize, 0);
        reply[0] = associated();
        break;
    case 208: reply.assign(4, 0); break; // WPS status: paired
    case 400: drh_state_ = payload[0]; break;
    case 402: break; // the time is not kept
    case 404: // board, chip, firmware, UIC version, unknown, SD CIS, SPL id
        for (uint32_t word : {kBoard, kChip, kDrhVersion, 0u, 0u, 0u, 0u}) put32(reply, word);
        break;
    case 406: reply.push_back(drh_state_); break;
    }
    Answer answer;
    answer.packet = packet(reply_flags(Dest::Drh), entry.service, entry.method, reply);
    return answer;
}

void Backend::perform(uint32_t cmd, Dest dest, std::vector<uint8_t> payload, std::function<void(Answer)> done) {
    const Entry *entry = find(cmd);
    if (!entry) {
        report_once(cmd, "is not known", "");
        return done({ios::kInvalid, {}});
    }
    perform(*entry, dest, std::move(payload), std::move(done));
}

void Backend::perform(const Entry &entry, Dest dest, std::vector<uint8_t> payload,
                      std::function<void(Answer)> done) {
    bool for_drh = dest == Dest::Drh, for_pad = dest == Dest::Drc0 || dest == Dest::Drc1;
    if (!for_drh && !for_pad) return done({ios::kInvalid, {}});
    Route route = for_drh ? entry.drh : entry.drc;
    if (route == No) {
        report_once(entry.cmd, "is refused", entry.name);
        return done({ios::kInvalid, {}});
    }
    if ((entry.in != kAny && payload.size() != entry.in) || payload.size() > kMaxPayload)
        return done({kWrongSize, {}});
    if (route == Local) return done(local(entry, payload));
    if (entry.cmd == 516 && !nfc_allowed(payload)) {
        report_once(entry.cmd, "is refused for this operation", entry.name);
        return done({ios::kInvalid, {}});
    }
    if (!has_link()) {
        report_once(entry.cmd, "has no stand-in", entry.name);
        return done({ios::kInvalid, {}});
    }
    if (dest == Dest::Drc1) return done({kCdcNoDevice, {}});
    std::make_shared<Attempt>(*this, entry, packet(uint8_t(uint8_t(dest) << 5), entry.service, entry.method, payload),
                              std::move(done))->send();
}

Answer Backend::perform_wait(uint32_t cmd, Dest dest, std::vector<uint8_t> payload) {
    struct Waiter {
        std::mutex mutex;
        std::condition_variable changed;
        std::optional<Answer> answer;
    };
    auto waiter = std::make_shared<Waiter>();
    perform(cmd, dest, std::move(payload), [waiter](Answer answer) {
        std::lock_guard lock(waiter->mutex);
        waiter->answer = std::move(answer);
        waiter->changed.notify_all();
    });
    std::unique_lock lock(waiter->mutex);
    if (!waiter->changed.wait_for(lock, kWaitBound, [&] { return waiter->answer.has_value(); }))
        return {kCdcTimeout, {}};
    return std::move(*waiter->answer);
}

namespace {

// An ioctlv that waits for the GamePad finishes in two places, the caller's return and the link's
// answer; whichever comes second delivers it.
struct Rendezvous {
    std::mutex mutex;
    bool returned = false;
    std::optional<Completion> ready;
    std::function<void(Completion)> done;
};

Completion fail(int32_t result) {
    Completion c;
    c.result = result;
    return c;
}

// Where a reply goes: the whole packet for a raw command, which returns 0 whatever the GamePad's status
// was, or the payload, into the object a typed command shares between input and output (from its payload
// offset) or into the output vector itself.
Completion deliver(const Answer &answer, const std::optional<Span> &out, uint32_t offset, bool raw) {
    Completion c;
    c.result = raw && !answer.packet.empty() ? 0 : answer.result;
    if (c.result || !out) return c;
    std::span<const uint8_t> bytes = raw ? std::span<const uint8_t>(answer.packet) : answer.payload();
    if (offset > out->len) return fail(kWrongSize);
    size_t capacity = out->len - offset;
    if (raw) bytes = bytes.first(std::min(bytes.size(), capacity));
    else if (bytes.size() > capacity) return fail(kReplyTooLong);
    if (!bytes.empty()) c.writes.push_back({out->data + offset, {bytes.begin(), bytes.end()}});
    return c;
}

} // namespace

bool Backend::ioctlv(uint32_t cmd, std::span<const Span> in, std::span<const Span> out, Completion &now,
                     std::function<void(Completion)> done) {
    auto immediate = [&](Completion c) {
        now = std::move(c);
        return true;
    };
    switch (cmd) {
    case kGetAssociatedList: {
        if (!in.empty() || out.size() != 1) return immediate(fail(kWrongCount));
        if (out[0].len != kAssociatedListSize) return immediate(fail(kWrongSize));
        Completion c;
        c.writes.push_back({out[0].data, std::vector<uint8_t>(kAssociatedListSize)});
        c.writes[0].bytes[0] = associated();
        return immediate(std::move(c));
    }
    case kEnableDrhCheck:
    case kEnablePowerButton:
    case kSetCompatMode: {
        if (in.size() != 1 || !out.empty()) return immediate(fail(kWrongCount));
        if (in[0].len < 4) return immediate(fail(kWrongSize));
        (cmd == kEnableDrhCheck ? drh_check_ : cmd == kEnablePowerButton ? power_button_ : compat_mode_) =
            be32(in[0].data);
        return immediate({});
    }
    }

    // The raw command: a 15-byte header (frag flag, frag low, destination, flags, type, service, method,
    // timeout, retries), the payload and one output vector for the whole reply. The header's timeout
    // and retries are ignored: nsysccr leaves them unwritten (console.md 1.8), so the command's own are used.
    const Entry *entry = nullptr;
    Dest dest = Dest::Drh;
    std::vector<uint8_t> payload;
    std::optional<Span> reply;
    bool raw = cmd == kRaw, shared = false;
    if (raw) {
        if (in.size() != 2 || out.size() != 1) return immediate(fail(kWrongCount));
        if (in[0].len != kRawHeaderSize) return immediate(fail(kWrongSize));
        if (in[0].data[2] > 3) return immediate(fail(ios::kInvalid));
        dest = Dest(in[0].data[2]);
        entry = find_wire(in[0].data[5], in[0].data[6]);
        if (in[1].len > kMaxPayload) return immediate(fail(kWrongSize));
        payload.assign(in[1].data, in[1].data + in[1].len);
        reply = out[0];
        if (!entry) {
            report_once(cmd, "carries an unknown service and method", "");
            return immediate(fail(ios::kInvalid));
        }
    } else {
        entry = find(cmd);
        if (!entry) {
            report_once(cmd, "has no stand-in", "");
            return immediate(fail(ios::kInvalid));
        }
        bool split = entry->flags & kSplit;
        if (split ? (in.size() != 2 || out.size() != 1) : (in.size() != 1 || out.size() != (entry->out ? 1u : 0u)))
            return immediate(fail(kWrongCount));
        if (cmd == kSetMessageLed && !has_link()) return immediate({});
        if (in[0].len < kPayloadOffset) return immediate(fail(kWrongSize));
        uint32_t dest_word = be32(in[0].data + kDestOffset);
        if (dest_word > 3) return immediate(fail(ios::kInvalid));
        dest = Dest(dest_word);
        if (split && in[1].len > kMaxPayload) return immediate(fail(kWrongSize));
        if (split) payload.assign(in[1].data, in[1].data + in[1].len);
        else if (in[0].len < kPayloadOffset + entry->in) return immediate(fail(kWrongSize));
        else payload.assign(in[0].data + kPayloadOffset, in[0].data + kPayloadOffset + entry->in);
        if (!out.empty()) {
            reply = out[0];
            shared = !split && out[0].addr == in[0].addr;
        }
    }

    auto rendezvous = std::make_shared<Rendezvous>();
    rendezvous->done = std::move(done);
    uint32_t offset = shared ? kPayloadOffset : 0;
    perform(*entry, dest, std::move(payload), [rendezvous, reply, offset, raw](Answer answer) {
        Completion c = deliver(answer, reply, offset, raw);
        std::unique_lock lock(rendezvous->mutex);
        if (!rendezvous->returned) {
            rendezvous->ready = std::move(c);
            return;
        }
        lock.unlock();
        rendezvous->done(std::move(c));
    });
    std::lock_guard lock(rendezvous->mutex);
    rendezvous->returned = true;
    if (!rendezvous->ready) return false;
    now = std::move(*rendezvous->ready);
    return true;
}

} // namespace drh
