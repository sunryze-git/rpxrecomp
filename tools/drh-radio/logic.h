// Pure parts of the privileged radio helper: arguments, the saved pairing, the hostapd runtime and pairing
// configs and event parsing, channel checks and DHCP replies. No system state is touched here.
//
// Adapted from Barista (https://github.com/BetaZay/Barista), GPLv2: core/drh/server/backend_linux.cpp,
// hostapd_startup.h, wifi_capabilities.cpp, core/drh/mac_address.cpp, core/drh/pairing.cpp.
#pragma once
#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <sys/un.h>
#include <vector>

namespace drh_radio {

constexpr std::string_view kConsoleIp = "192.168.1.10", kGamePadIp = "192.168.1.11", kBroadcastIp = "192.168.1.255";
constexpr std::string_view kCredentialsPath = "/var/lib/drcd/credentials.conf";
constexpr std::string_view kDefaultHostapd = "/usr/libexec/barista/barista-hostapd";
constexpr std::string_view kMonitorName = "cafetsf";
constexpr int kMtu = 1800;
// Console ports in the order of drh::Sockets (message, video, audio, input, command, unknown).
constexpr std::array<uint16_t, 6> kPorts{50010, 50020, 50021, 50022, 50023, 50025};

struct Options {
    std::string interface, socket, country, hostapd{kDefaultHostapd};
    int channel = 0;  // 0 takes the saved pairing's channel
    bool dry_run = false;
};

inline bool valid_interface(std::string_view name) {
    if (name.empty() || name.size() > 15 || name[0] == '-' || name[0] == '.') return false;
    return std::ranges::all_of(name, [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '.' || c == '-'; });
}

inline bool valid_country(std::string_view code) {
    return code.size() == 2 && std::isupper((unsigned char)code[0]) && std::isupper((unsigned char)code[1]);
}

inline std::optional<std::string> parse_args(int argc, char **argv, Options &out) {
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--dry-run") {
            out.dry_run = true;
            continue;
        }
        if (i + 1 >= argc) return "missing value for " + std::string(arg);
        std::string_view value = argv[++i];
        if (arg == "--interface") out.interface = value;
        else if (arg == "--socket") out.socket = value;
        else if (arg == "--country") out.country = value;
        else if (arg == "--hostapd") out.hostapd = value;
        else if (arg == "--channel") {
            auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), out.channel);
            if (error != std::errc{} || end != value.data() + value.size() || out.channel < 1 || out.channel > 196)
                return "invalid channel";
        } else return "unknown argument " + std::string(arg);
    }
    if (!valid_interface(out.interface)) return "invalid or missing --interface";
    if (out.socket.empty() || out.socket[0] != '/' || out.socket.size() >= sizeof(sockaddr_un::sun_path))
        return "--socket needs an absolute path";
    if (!out.country.empty() && !valid_country(out.country)) return "invalid --country";
    if (out.hostapd.empty() || out.hostapd[0] != '/') return "--hostapd needs an absolute path";
    return std::nullopt;
}

inline std::string lower(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return std::tolower(c); });
    return out;
}

using Mac = std::array<uint8_t, 6>;

inline std::optional<Mac> parse_mac(std::string_view text) {
    Mac mac{};
    if (text.size() != 17) return std::nullopt;
    for (size_t i = 0; i < 6; ++i) {
        if (i && text[i * 3 - 1] != ':') return std::nullopt;
        auto [end, error] = std::from_chars(text.data() + i * 3, text.data() + i * 3 + 2, mac[i], 16);
        if (error != std::errc{} || end != text.data() + i * 3 + 2) return std::nullopt;
    }
    return mac;
}

inline std::string mac_text(const Mac &mac) {
    char text[18];
    snprintf(text, sizeof text, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return text;
}

inline std::string hex_text(const uint8_t *data, size_t size) {
    std::string out;
    for (size_t i = 0; i < size; ++i) {
        char pair[3];
        snprintf(pair, sizeof pair, "%02x", data[i]);
        out += pair;
    }
    return out;
}

inline std::string runtime_ssid(const Mac &ap_mac) { return "WiiU" + hex_text(ap_mac.data(), ap_mac.size()); }

// Barista's credentials.conf: key=value lines (ap_mac, ssid, psk, channel, gamepad_mac, gamepad_name_*).
struct Pairing {
    Mac ap_mac{};
    std::string ssid, psk;
    int channel = 0;
};

inline std::optional<std::string> parse_pairing(std::string_view text, Pairing &out) {
    std::string mac, ssid, psk;
    int channel = 0;
    for (size_t pos = 0; pos < text.size();) {
        size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(pos, end - pos), value;
        pos = end + 1;
        size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        std::string_view key = line.substr(0, eq);
        value = line.substr(eq + 1);
        if (key == "ap_mac") mac = value;
        else if (key == "ssid") ssid = value;
        else if (key == "psk") psk = value;
        else if (key == "channel") {
            auto [stop, error] = std::from_chars(value.data(), value.data() + value.size(), channel);
            if (error != std::errc{} || stop != value.data() + value.size()) return "saved pairing has an invalid channel";
        }
    }
    auto parsed = parse_mac(mac);
    if (!parsed) return "saved pairing has no valid ap_mac";
    if (ssid != runtime_ssid(*parsed) || psk.size() != 64 || !std::ranges::all_of(psk, [](unsigned char c) { return std::isxdigit(c); }) || channel <= 0)
        return "saved pairing is incomplete";
    out = {*parsed, std::move(ssid), std::move(psk), channel};
    return std::nullopt;
}

// Barista's runtime AP. hostapd reports through stdout only, so there is no control interface.
inline std::string hostapd_config(const std::string &interface, const Pairing &pairing, int channel) {
    std::string config = "interface=" + interface + "\n"
        "driver=nl80211\nlogger_stdout=-1\nlogger_stdout_level=0\n"
        "bssid=" + mac_text(pairing.ap_mac) + "\n"
        "hw_mode=" + (channel > 14 ? "a" : "g") + "\n"
        "channel=" + std::to_string(channel) + "\n"
        "beacon_int=100\ndtim_period=3\nmacaddr_acl=0\nauth_algs=3\nwmm_enabled=1\n"
        "uapsd_advertisement_enabled=1\nieee80211n=1\n"
        "ssid=" + pairing.ssid + "\nignore_broadcast_ssid=2\n"
        "wpa=2\nwpa_psk=" + pairing.psk + "\nwpa_key_mgmt=WPA-PSK\nwpa_pairwise=CCMP\n";
    return config;
}

// The new credentials.conf: the previous file's other keys (gamepad_name_*), then the pairing and every
// GamePad paired with it.
inline std::string serialize_pairing(std::string_view previous, const Pairing &pairing, const std::vector<Mac> &gamepads) {
    std::string out;
    std::vector<Mac> pads;
    auto add = [&](const Mac &mac) {
        if (std::ranges::find(pads, mac) == pads.end()) pads.push_back(mac);
    };
    for (size_t pos = 0; pos < previous.size();) {
        size_t end = previous.find('\n', pos);
        if (end == std::string_view::npos) end = previous.size();
        std::string_view line = previous.substr(pos, end - pos);
        pos = end + 1;
        const size_t eq = line.find('=');
        std::string_view key = line.substr(0, eq);
        if (key == "gamepad_mac") {
            if (auto mac = parse_mac(lower(line.substr(eq == line.npos ? line.size() : eq + 1)))) add(*mac);
        } else if (!line.empty() && key != "ap_mac" && key != "ssid" && key != "psk" && key != "channel") {
            out.append(line);
            out += '\n';
        }
    }
    for (const Mac &mac : gamepads) add(mac);
    out += "ap_mac=" + mac_text(pairing.ap_mac) + "\nssid=" + pairing.ssid + "\npsk=" + pairing.psk +
        "\nchannel=" + std::to_string(pairing.channel) + "\n";
    for (const Mac &mac : pads) out += "gamepad_mac=" + mac_text(mac) + "\n";
    return out;
}

// The four symbols (0..3) the guest's CCRSysGetPincode derives from the DRH MAC, highest bits first.
inline std::string pairing_code(const Mac &ap_mac) {
    const uint8_t b = ap_mac[5];
    return {char('0' + (b >> 6 & 3)), char('0' + (b >> 4 & 3)), char('0' + (b >> 2 & 3)), char('0' + (b & 3))};
}

inline std::string wps_pin(std::string_view code) { return std::string(code) + "5678"; }

// The standard WPS checksum in place of the eighth digit, Barista's fallback when hostapd refuses the PIN.
inline std::string wps_checksum_pin(std::string_view pin) {
    unsigned accum = 0, value = 0;
    std::from_chars(pin.data(), pin.data() + 7, value);
    for (; value; value /= 10) {
        accum += 3 * (value % 10);
        value /= 10;
        accum += value % 10;
    }
    return std::string(pin.substr(0, 7)) + char('0' + (10 - accum % 10) % 10);
}

// WiiU<mac11><mac12>_STA1, where mac12 is the AP MAC with the code packed into its last byte.
inline std::string pairing_ssid(const Mac &ap_mac, std::string_view code) {
    Mac code_mac = ap_mac;
    code_mac[5] = uint8_t((code[0] - '0') << 6 | (code[1] - '0') << 4 | (code[2] - '0') << 2 | (code[3] - '0'));
    const std::string hex = hex_text(code_mac.data(), code_mac.size());
    return "WiiU" + hex.substr(0, 11) + hex + "_STA1";
}

// Barista's WritePairingHostapdConfig: an open WPS registrar on the AP's BSSID that hands out the runtime
// credentials from `credential_path`. The vendor elements match the console's pairing beacon.
inline std::string pairing_hostapd_config(const std::string &interface, const Pairing &pairing, int channel,
                                          const std::string &credential_path, const std::string &control_dir) {
    return "interface=" + interface + "\n"
        "driver=nl80211\nlogger_stdout=-1\nlogger_stdout_level=0\n"
        "ctrl_interface=" + control_dir + "\n"
        "bssid=" + mac_text(pairing.ap_mac) + "\n"
        "hw_mode=" + (channel > 14 ? "a" : "g") + "\n"
        "channel=" + std::to_string(channel) + "\n"
        "beacon_int=100\ndtim_period=3\nmacaddr_acl=0\nauth_algs=3\nwmm_enabled=1\nuapsd_advertisement_enabled=1\n"
        "wmm_ac_be_acm=0\nwmm_ac_be_aifs=2\nwmm_ac_be_cwmin=4\nwmm_ac_be_cwmax=5\nwmm_ac_be_txop_limit=47\n"
        "wmm_ac_bk_acm=0\nwmm_ac_bk_aifs=7\nwmm_ac_bk_cwmin=4\nwmm_ac_bk_cwmax=10\nwmm_ac_bk_txop_limit=0\n"
        "wmm_ac_vi_acm=0\nwmm_ac_vi_aifs=3\nwmm_ac_vi_cwmin=4\nwmm_ac_vi_cwmax=5\nwmm_ac_vi_txop_limit=94\n"
        "wmm_ac_vo_acm=0\nwmm_ac_vo_aifs=3\nwmm_ac_vo_cwmin=4\nwmm_ac_vo_cwmax=5\nwmm_ac_vo_txop_limit=47\n"
        "ieee80211n=1\n"
        "ssid=" + pairing_ssid(pairing.ap_mac, pairing_code(pairing.ap_mac)) + "\n"
        "ieee8021x=1\neapol_version=1\neap_server=1\nwps_state=2\nskip_cred_build=1\n"
        "extra_cred=" + credential_path + "\n"
        "wps_cred_processing=1\nuuid=22210203-0405-0607-0809-0a0b0c0d0e0f\n"
        "manufacturer=Broadcom\nmodel_name=SoftAP\nmodel_number=0\nserial_number=0\ndevice_type=6-a4c0e1f4-1\n"
        "device_name=" + runtime_ssid(pairing.ap_mac) + "\n"
        "os_version=80000000\nconfig_methods=label push_button\n"
        "vendor_elements=dd0800904c0700513206dd09001018020100040000\n";
}

// Barista's WritePairingCredentialsBlob: one WPS Credential (0x100e) for the runtime AP.
inline std::vector<uint8_t> credential_blob(const Pairing &pairing) {
    std::vector<uint8_t> credential;
    auto tlv = [](std::vector<uint8_t> &out, uint16_t type, const void *data, size_t size) {
        out.insert(out.end(), {uint8_t(type >> 8), uint8_t(type), uint8_t(size >> 8), uint8_t(size)});
        out.insert(out.end(), (const uint8_t *)data, (const uint8_t *)data + size);
    };
    const uint8_t index = 1, auth[2] = {0x00, 0x20}, encryption[2] = {0x00, 0x08};
    tlv(credential, 0x1026, &index, 1);
    tlv(credential, 0x1045, pairing.ssid.data(), pairing.ssid.size());
    tlv(credential, 0x1003, auth, 2);
    tlv(credential, 0x100f, encryption, 2);
    tlv(credential, 0x1027, pairing.psk.data(), pairing.psk.size());
    tlv(credential, 0x1020, pairing.ap_mac.data(), pairing.ap_mac.size());
    std::vector<uint8_t> blob;
    tlv(blob, 0x100e, credential.data(), credential.size());
    return blob;
}

// The files a run may leave in its private directory, hostapd's control socket among them. None before the
// directory exists.
inline std::vector<std::string> work_files(const std::string &work_dir, const std::string &interface) {
    if (work_dir.empty()) return {};
    return {work_dir + "/hostapd.conf", work_dir + "/pairing.conf", work_dir + "/credential.bin",
            work_dir + "/control-client", work_dir + "/control/" + interface};
}

// Command lines from Cafe.
struct Command {
    enum Kind { None, Pair, PairStop } kind = None;
    int seconds = 0;
};

inline Command parse_command(std::string_view line) {
    if (line == "pair-stop") return {Command::PairStop};
    if (!line.starts_with("pair ")) return {};
    std::string_view value = line.substr(5);
    int seconds = 0;
    auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), seconds);
    if (error != std::errc{} || end != value.data() + value.size() || seconds < 1 || seconds > 3600) return {};
    return {Command::Pair, seconds};
}

enum class PairingEvent { None, Success, Enrollee, Disabled };

struct PairingLine {
    PairingEvent kind = PairingEvent::None;
    std::optional<Mac> mac;
};

// WPS-FAIL is left out: the GamePad may try again within the window.
inline PairingLine pairing_event(std::string_view line) {
    for (std::string_view tag : {"WPS-REG-SUCCESS", "AP-STA-CONNECTED"})
        if (size_t at = line.find(tag); at != line.npos) {
            std::string_view rest = line.substr(at + tag.size());
            return {PairingEvent::Enrollee, rest.size() >= 18 && rest[0] == ' ' ? parse_mac(lower(rest.substr(1, 17))) : std::nullopt};
        }
    if (line.find("WPS-SUCCESS") != line.npos) return {PairingEvent::Success};
    if (line.find("AP-DISABLED") != line.npos || line.find("AP_DISABLED") != line.npos) return {PairingEvent::Disabled};
    return {};
}

inline std::string redact(std::string line, std::initializer_list<std::string_view> secrets) {
    for (std::string_view secret : secrets)
        if (!secret.empty() && line.find(secret) != std::string::npos) return "[line withheld]";
    return line;
}

// A NO-IR warning can precede hostapd's scan retry, so only a terminal event fails startup.
class HostapdStartup {
public:
    enum class Result { Waiting, Ready, Failed };
    Result observe(std::string_view line) {
        if (line.find("not allowed for AP mode") != line.npos && line.find("NO-IR") != line.npos) no_ir_ = true;
        if (line.find("AP-ENABLED") != line.npos || line.find("AP_ENABLED") != line.npos) return Result::Ready;
        if (line.find("AP-DISABLED") != line.npos || line.find("AP-NO-IR") != line.npos) {
            no_ir_ |= line.find("AP-NO-IR") != line.npos;
            return Result::Failed;
        }
        return Result::Waiting;
    }
    std::string failure(std::string_view fallback) const {
        return no_ir_ ? "the regulatory domain marks the AP channel no-IR: " + std::string(fallback) : std::string(fallback);
    }
private:
    bool no_ir_ = false;
};

enum class HostapdEvent { None, Connected, Disconnected, ApDisabled };

inline HostapdEvent hostapd_event(std::string_view line) {
    if (line.find("AP-STA-CONNECTED") != line.npos) return HostapdEvent::Connected;
    if (line.find("AP-STA-DISCONNECTED") != line.npos) return HostapdEvent::Disconnected;
    if (line.find("AP-DISABLED") != line.npos || line.find("AP_DISABLED") != line.npos) return HostapdEvent::ApDisabled;
    return HostapdEvent::None;
}

inline bool hostapd_init_failure(std::string_view line) {
    for (auto needle : {"Failed to initialize", "Could not configure driver mode", "Could not set channel",
                        "Operation not permitted", "Permission denied", "NL80211_CMD_STOP_AP"})
        if (line.find(needle) != line.npos) return true;
    return false;
}

enum class ChannelState { Usable, NoIr, Unavailable };

inline bool supports_ap(std::string_view phy_info) {
    return phy_info.find("* AP\n") != phy_info.npos || phy_info.find("* AP\r\n") != phy_info.npos;
}

// `iw phy info` frequency lines: "* 5745.0 MHz [149] (22.0 dBm) (no IR)". Channel numbers repeat on 6 GHz, so
// the frequency must match too.
inline ChannelState channel_state(std::string_view phy_info, int channel) {
    const int frequency = channel == 14 ? 2484 : channel < 14 ? 2407 + channel * 5 : 5000 + channel * 5;
    const std::string tag = "[" + std::to_string(channel) + "]";
    for (size_t pos = 0; pos < phy_info.size();) {
        size_t end = phy_info.find('\n', pos);
        if (end == std::string_view::npos) end = phy_info.size();
        std::string_view line = phy_info.substr(pos, end - pos);
        pos = end + 1;
        size_t mhz = line.find(" MHz [");
        size_t digits = line.find_first_of("0123456789");
        int value = 0;
        if (mhz == line.npos || digits == line.npos || digits >= mhz) continue;
        std::from_chars(line.data() + digits, line.data() + mhz, value);
        if (value != frequency || line.find(tag) == line.npos) continue;
        std::string text = lower(line);
        if (text.find("disabled") != text.npos) return ChannelState::Unavailable;
        if (text.find("no ir") != text.npos || text.find("no-ir") != text.npos) return ChannelState::NoIr;
        return ChannelState::Usable;
    }
    return ChannelState::Unavailable;
}

inline std::optional<std::string> regulatory_country(std::string_view info) {
    for (size_t pos = 0; pos < info.size();) {
        size_t end = info.find('\n', pos);
        if (end == std::string_view::npos) end = info.size();
        std::string_view line = info.substr(pos, end - pos);
        pos = end + 1;
        size_t marker = line.find("country ");
        if (marker == line.npos || marker + 10 >= line.size() || line[marker + 10] != ':') continue;
        std::string_view code = line.substr(marker + 8, 2);
        if (code == "00" || (std::isalpha((unsigned char)code[0]) && std::isalpha((unsigned char)code[1])))
            return std::string(code);
    }
    return std::nullopt;
}

// The wireless PHY number of `iw dev <if> info` ("wiphy N").
inline std::optional<std::string> wiphy_index(std::string_view info) {
    size_t at = info.find("wiphy ");
    if (at == info.npos) return std::nullopt;
    at += 6;
    size_t end = info.find_first_not_of("0123456789", at);
    if (end == at) return std::nullopt;
    return std::string(info.substr(at, end == info.npos ? info.npos : end - at));
}

// Whether `iw dev` lists an AP interface on the PHY.
inline bool ap_on_phy(std::string_view listing, std::string_view wiphy) {
    const std::string header = "phy#" + std::string(wiphy);
    bool inside = false;
    for (size_t pos = 0; pos < listing.size();) {
        size_t end = listing.find('\n', pos);
        if (end == std::string_view::npos) end = listing.size();
        std::string_view line = listing.substr(pos, end - pos);
        pos = end + 1;
        if (line.starts_with("phy#")) inside = line.substr(0, line.find_last_not_of(" \r") + 1) == header;
        else if (inside && line.find("\ttype AP") != line.npos && line.find("\ttype AP-") == line.npos) return true;
    }
    return false;
}

// `iw dev <if> info` "type X".
inline std::string interface_type(std::string_view info) {
    size_t at = info.find("\ttype ");
    if (at == info.npos) return {};
    at += 6;
    return std::string(info.substr(at, info.find_first_of("\r\n", at) - at));
}

// A small DHCP server: one fixed lease for the GamePad, as Barista offers it.
constexpr uint32_t kDhcpMagic = 0x63825363u;
constexpr size_t kDhcpHeader = 236;
constexpr uint32_t kLeaseSeconds = 3600;

struct DhcpRequest {
    uint8_t type = 0;
    std::array<uint8_t, 12> echo{};  // xid, secs and flags are copied back
    uint8_t htype = 0, hlen = 0;
    std::array<uint8_t, 16> chaddr{};
};

inline std::optional<DhcpRequest> parse_dhcp(const uint8_t *data, size_t size) {
    if (size < kDhcpHeader + 4 || data[0] != 1 || data[1] != 1 || data[2] != 6) return std::nullopt;
    uint32_t cookie;
    std::memcpy(&cookie, data + kDhcpHeader, 4);
    if (ntohl(cookie) != kDhcpMagic) return std::nullopt;
    DhcpRequest request;
    request.htype = data[1];
    request.hlen = data[2];
    std::memcpy(request.echo.data(), data + 4, 4);       // xid
    std::memcpy(request.echo.data() + 4, data + 8, 4);   // secs, flags
    std::memcpy(request.chaddr.data(), data + 28, 16);
    for (size_t i = kDhcpHeader + 4; i < size;) {
        uint8_t code = data[i++];
        if (code == 0) continue;
        if (code == 255 || i >= size) break;
        uint8_t length = data[i++];
        if (i + length > size) break;
        if (code == 53 && length == 1) request.type = data[i];
        i += length;
    }
    return request;
}

inline std::vector<uint8_t> dhcp_reply(const DhcpRequest &request) {
    std::vector<uint8_t> out(kDhcpHeader + 4);
    out[0] = 2;
    out[1] = request.htype;
    out[2] = request.hlen;
    std::memcpy(&out[4], request.echo.data(), 4);
    std::memcpy(&out[8], request.echo.data() + 4, 4);
    in_addr address;
    inet_pton(AF_INET, std::string(kGamePadIp).c_str(), &address);
    std::memcpy(&out[16], &address, 4);  // yiaddr
    inet_pton(AF_INET, std::string(kConsoleIp).c_str(), &address);
    std::memcpy(&out[20], &address, 4);  // siaddr
    std::memcpy(&out[28], request.chaddr.data(), 16);
    uint32_t cookie = htonl(kDhcpMagic);
    std::memcpy(&out[kDhcpHeader], &cookie, 4);
    auto option = [&](uint8_t code, std::initializer_list<uint8_t> bytes) {
        out.push_back(code);
        out.push_back(uint8_t(bytes.size()));
        out.insert(out.end(), bytes);
    };
    auto option32 = [&](uint8_t code, uint32_t value) {
        option(code, {uint8_t(value >> 24), uint8_t(value >> 16), uint8_t(value >> 8), uint8_t(value)});
    };
    auto ip = [](std::string_view text) {
        in_addr a;
        inet_pton(AF_INET, std::string(text).c_str(), &a);
        return ntohl(a.s_addr);
    };
    option(53, {uint8_t(request.type == 1 ? 2 : 5)});
    option32(54, ip(kConsoleIp));
    option32(51, kLeaseSeconds);
    option(1, {255, 255, 255, 0});
    option32(3, ip(kConsoleIp));
    option32(28, ip(kBroadcastIp));
    option(26, {uint8_t(kMtu >> 8), uint8_t(kMtu)});
    out.push_back(255);
    return out;
}

// The TSFT field of a radiotap header: field zero, eight-byte aligned from the header's start.
inline std::optional<uint64_t> radiotap_tsf(const uint8_t *packet, size_t size) {
    auto le16 = [&](size_t at) { return uint32_t(packet[at] | packet[at + 1] << 8); };
    auto le32 = [&](size_t at) { return le16(at) | le16(at + 2) << 16; };
    if (size < 8 || packet[0] != 0) return std::nullopt;
    const size_t length = le16(2);
    if (length < 8 || length > size || !(le32(4) & 1)) return std::nullopt;
    size_t offset = 4;
    uint32_t presence;
    do {
        if (offset + 4 > length) return std::nullopt;
        presence = le32(offset);
        offset += 4;
    } while (presence & 0x80000000u);
    offset = (offset + 7) & ~size_t{7};
    if (offset + 8 > length) return std::nullopt;
    return le32(offset) | uint64_t(le32(offset + 4)) << 32;
}

}  // namespace drh_radio
