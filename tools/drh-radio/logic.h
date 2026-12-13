// Pure parts of the privileged radio helper: arguments, the saved pairing, the hostapd runtime
// config and event parsing, channel checks and DHCP replies. No system state is touched here.
//
// Adapted from Barista (https://github.com/BetaZay/Barista), GPLv2: core/drh/server/backend_linux.cpp,
// hostapd_startup.h, wifi_capabilities.cpp, core/drh/mac_address.cpp.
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
    if (!parsed) return "no saved pairing";
    char name[17];
    snprintf(name, sizeof name, "WiiU%02x%02x%02x%02x%02x%02x", (*parsed)[0], (*parsed)[1], (*parsed)[2], (*parsed)[3], (*parsed)[4], (*parsed)[5]);
    if (ssid != name || psk.size() != 64 || !std::ranges::all_of(psk, [](unsigned char c) { return std::isxdigit(c); }) || channel <= 0)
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

inline std::string redact(std::string line, std::string_view secret) {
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

inline std::string lower(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), [](unsigned char c) { return std::tolower(c); });
    return out;
}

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
