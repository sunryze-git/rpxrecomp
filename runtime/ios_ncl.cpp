// /dev/net/ifmgr/ncl, NET's network configuration, and the connection profiles it keeps (net.h).
//
// Requests are those nsysnet.rpl's netconf functions build (OS title 5.5, 0x02005698 on): an ioctl with
// the request in and the answer out, the interface a 16-bit 0 for Wi-Fi or 1 for Ethernet. While
// connected, Ethernet is up with the host's address and Wi-Fi is down.
#include "ios.h"
#include "net.h"
#include "runtime.h"
#include "ucdb.h"
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace {

enum Command : uint32_t {
    kSetRunning = 3,
    kGetRunning = 4,
    kNvStore = 5,
    kNvLoad = 6,
    kNvRead = 7,
    kGetStartupProfile = 8,
    kSetStartupProfile = 9,
    kGetMacAddress = 0xA,
    kGetIpv4Info = 0xB,
    kGetWifiConfig = 0xC,
    kSetAdminState = 0xF,
    kSetIpv4Info = 0x10,
    kSetWifiConfig = 0x11,
    kGetInterfaceState = 0x14,
    kDeleteProfile = 0x15,
    kGetAssignedAddress = 0x16,
    kGetAssignedSubnet = 0x17,
    kGetAssignedGateway = 0x18,
    kGetEthernetConfig = 0x19,
    kSetEthernetConfig = 0x1A,
    kGetProfileState = 0x1B,
    kGetAllProfileState = 0x1C,
    kNvWrite = 0x1D,
    kGetInterfaceMtu = 0x1E,
    kGetLastWifiLinkError = 0x20,
    kSetValidFlag = 0x21,
    kGetValidFlags = 0x22,
    kReadAossConfig = 0x23,
    kWriteAossConfig = 0x24,
    kSetProxyConfig = 0x25,
    kGetProxyConfig = 0x26,
    kWriteCompatProfile = 0x27,
    kReadCompatProfile = 0x28,
    kGetDns = 0x29,
    kGetAssignedDns = 0x2A,
};

constexpr uint32_t kEthernet = 1;
constexpr uint16_t kUp = 1, kDown = 2;
// Where a profile holds each interface (wl0, eth0), the Wi-Fi settings, the Ethernet settings and the
// proxy, and how long each is.
constexpr uint32_t kInterfaceOffset[2] = {0x00, 0x90}, kIpv4Offset = 8, kIpv4Size = 0x18;
constexpr uint32_t kWifiOffset = 0x20, kWifiSize = 0x70, kEthernetOffset = 0xB0, kEthernetSize = 8;
constexpr uint32_t kProxyOffset = 0xB8, kProxySize = 0x1C8;
constexpr uint32_t kAossSize = 0x1B0;
constexpr uint32_t kMtu = 1400;

// An item of NETCfg<n>.xml and where the profile holds it: names as the console's files have them
// (the interface's state is spelled if_sate there), offsets as wut's NetConfCfg.
struct Field {
    std::string name;
    uint32_t offset;
    UcType type;
    uint32_t size;
};

const std::vector<Field> &fields() {
    static const std::vector<Field> list = [] {
        std::vector<Field> made;
        const char *interfaces[2] = {"wl0", "eth0"};
        for (uint32_t i = 0; i < 2; i++) {
            std::string prefix = interfaces[i], ipv4 = prefix + ".ipv4_info.";
            uint32_t base = kInterfaceOffset[i];
            made.push_back({prefix + ".if_index", base, UcType::UnsignedShort, 2});
            made.push_back({prefix + ".if_sate", base + 2, UcType::UnsignedShort, 2});
            made.push_back({prefix + ".if_mtu", base + 4, UcType::UnsignedInt, 4});
            const char *ipv4_items[] = {"mode", "addr", "netmask", "nexthop", "ns1", "ns2"};
            for (uint32_t j = 0; j < 6; j++)
                made.push_back({ipv4 + ipv4_items[j], base + kIpv4Offset + j * 4, UcType::UnsignedInt, 4});
        }
        const std::string manual = "wifi.config.manual.";
        made.insert(made.end(), {
                                    {"wifi.config_method", 0x20, UcType::UnsignedShort, 2},
                                    {manual + "ssid", 0x24, UcType::HexBinary, 0x20},
                                    {manual + "ssidlength", 0x44, UcType::UnsignedShort, 2},
                                    {manual + "privacy.mode", 0x48, UcType::UnsignedShort, 2},
                                    {manual + "privacy.s.aes.key_len", 0x4C, UcType::UnsignedShort, 2},
                                    {manual + "privacy.s.aes.key", 0x4E, UcType::HexBinary, 0x40},
                                    {"eth_cfg.speed", 0xB0, UcType::UnsignedShort, 2},
                                    {"eth_cfg.duplex", 0xB2, UcType::UnsignedShort, 2},
                                    {"eth_cfg.negotiation", 0xB4, UcType::UnsignedShort, 2},
                                    {"proxy.use_proxy", 0xB8, UcType::UnsignedShort, 2},
                                    {"proxy.port", 0xBA, UcType::UnsignedShort, 2},
                                    {"proxy.auth_type", 0xBC, UcType::UnsignedInt, 4},
                                    {"proxy.host", 0xC0, UcType::String, 0x80},
                                    {"proxy.username", 0x140, UcType::String, 0x80},
                                    {"proxy.password", 0x1C0, UcType::String, 0x40},
                                    {"proxy.noproxy_hosts", 0x200, UcType::String, 0x80},
                                });
        return made;
    }();
    return list;
}

std::string profile_key(uint32_t id) { return "NETCfg" + std::to_string(id); }
std::string common_key(const char *list, const char *item, uint32_t id) {
    return std::string("NETCmn.") + list + "." + item + std::to_string(id);
}

void put16(net::Profile &profile, uint32_t offset, uint16_t value) {
    profile[offset] = value >> 8;
    profile[offset + 1] = value;
}
void put32(net::Profile &profile, uint32_t offset, uint32_t value) {
    for (int i = 0; i < 4; i++) profile[offset + i] = value >> (24 - 8 * i);
}

// Ethernet with DHCP, the rest as the console's files set it.
net::Profile host_profile() {
    net::Profile profile{};
    put16(profile, kInterfaceOffset[kEthernet] + 2, 1);
    for (uint32_t base : kInterfaceOffset) put32(profile, base + 4, kMtu);
    put16(profile, kEthernetOffset + 4, 2); // automatic negotiation
    put16(profile, kProxyOffset + 2, 80);
    return profile;
}

bool stored(uint32_t id) { return ucdb().get_u32(common_key("profile_state", "state", id)) != 0; }

// The interface a connection uses, the only one up.
bool interface_up(uint32_t interface) { return interface == kEthernet && net::connected(); }

class Ncl : public ios::Device {
    // The configuration in use, as NET loads it from a profile at its start.
    net::Profile running{};
    bool loaded = false;
    uint16_t admin[2] = {kUp, kUp};
    std::set<uint32_t> reported;

    net::Profile &current() {
        if (!loaded) running = net::read_profile(net::startup_profile());
        loaded = true;
        return running;
    }

    // An IPv4 setting of the interface while it is up, else 0.
    static uint32_t assigned(uint32_t interface, uint32_t value) { return interface_up(interface) ? value : 0; }

    int32_t command(const ios::Ioctl &request) {
        uint32_t in = request.in.addr, out = request.out.addr;
        auto fits = [&](uint32_t in_size, uint32_t out_size) {
            return request.in.len >= in_size && request.out.len >= out_size;
        };
        auto copy_out = [&](const uint8_t *data, uint32_t size) {
            if (!fits(0, size)) return ios::kInvalidArgument;
            memcpy(host(out), data, size);
            return ios::kOk;
        };
        auto copy_in = [&](uint32_t offset, uint32_t size) {
            if (!fits(size, 0)) return ios::kInvalidArgument;
            memcpy(current().data() + offset, host(in), size);
            return ios::kOk;
        };
        // The profile ID and the interface a request starts with, or -1 when out of range. Each is read
        // once, as another core or the command's own answer may write over the request.
        const int32_t id = [&]() -> int32_t {
            if (!fits(4, 0)) return -1;
            uint32_t value = ld32(in);
            return value < net::kProfileCount ? (int32_t)value : -1;
        }();
        const int32_t interface = [&]() -> int32_t {
            if (!fits(2, 0)) return -1;
            uint16_t value = ld16(in);
            return value <= kEthernet ? value : -1;
        }();
        const net::Interface &host_net = net::host_interface();
        switch (request.cmd) {
        case kGetRunning: return copy_out(current().data(), net::kProfileSize);
        case kSetRunning: return copy_in(0, net::kProfileSize);
        case kNvLoad:
            if (id < 0) return ios::kInvalidArgument;
            running = net::read_profile(id);
            loaded = true;
            return ios::kOk;
        case kNvStore:
            if (id < 0) return ios::kInvalidArgument;
            net::write_profile(id, current());
            return ios::kOk;
        case kNvRead: {
            if (id < 0) return ios::kInvalidArgument;
            net::Profile profile = net::read_profile(id);
            return copy_out(profile.data(), net::kProfileSize);
        }
        case kNvWrite: {
            if (!fits(net::kProfileSize + 2, 0)) return ios::kInvalidArgument;
            uint16_t target = ld16(in + net::kProfileSize);
            if (target >= net::kProfileCount) return ios::kInvalidArgument;
            net::Profile profile;
            memcpy(profile.data(), host(in), net::kProfileSize);
            net::write_profile(target, profile);
            return ios::kOk;
        }
        case kDeleteProfile:
            if (id < 0) return ios::kInvalidArgument;
            net::delete_profile(id);
            return ios::kOk;
        case kGetStartupProfile: return (int32_t)net::startup_profile();
        case kSetStartupProfile:
            if (id < 0) return ios::kInvalidArgument;
            net::set_startup_profile(id);
            return ios::kOk;
        case kReadCompatProfile:
            if (!fits(0, 4)) return ios::kInvalidArgument;
            st32(out, net::compat_profile());
            return ios::kOk;
        case kWriteCompatProfile:
            if (id < 0) return ios::kInvalidArgument;
            net::set_compat_profile(id);
            return ios::kOk;
        case kGetProfileState:
            if (id < 0 || !fits(4, 4)) return ios::kInvalidArgument;
            st32(out, net::profile_exists(id));
            return ios::kOk;
        case kGetAllProfileState:
        case kGetValidFlags:
            if (!fits(0, net::kProfileCount * 4)) return ios::kInvalidArgument;
            for (uint32_t profile = 0; profile < net::kProfileCount; profile++)
                st32(out + profile * 4, request.cmd == kGetValidFlags ? net::profile_valid(profile)
                                                                      : net::profile_exists(profile));
            return ios::kOk;
        case kSetValidFlag:
            if (id < 0 || !fits(8, 0)) return ios::kInvalidArgument;
            net::set_profile_valid(id, ld32(in + 4) != 0);
            return ios::kOk;
        case kGetMacAddress:
            if (interface < 0) return ios::kInvalidArgument;
            return copy_out(net::kMacAddress, sizeof net::kMacAddress);
        case kGetInterfaceState: {
            if (interface < 0 || !fits(2, 6)) return ios::kInvalidArgument;
            bool up = interface_up(interface);
            st16(out, admin[interface]);
            st16(out + 2, up ? kUp : kDown);
            st16(out + 4, up && admin[interface] == kUp ? kUp : kDown);
            return ios::kOk;
        }
        case kSetAdminState: {
            if (interface < 0 || !fits(4, 0)) return ios::kInvalidArgument;
            uint16_t state = ld16(in + 2);
            if (state != kUp && state != kDown) return ios::kInvalidArgument;
            admin[interface] = state;
            return ios::kOk;
        }
        case kGetIpv4Info: {
            if (interface < 0 || !fits(2, kIpv4Size)) return ios::kInvalidArgument;
            uint32_t base = kInterfaceOffset[interface] + kIpv4Offset;
            memcpy(host(out), current().data() + base, kIpv4Size);
            if (interface_up(interface)) {
                const uint32_t values[] = {host_net.address, host_net.netmask, host_net.gateway, host_net.dns[0],
                                           host_net.dns[1]};
                for (uint32_t i = 0; i < 5; i++) st32(out + 4 + i * 4, values[i]);
            }
            return ios::kOk;
        }
        case kSetIpv4Info:
            if (interface < 0 || !fits(kIpv4Offset + kIpv4Size, 0)) return ios::kInvalidArgument;
            memcpy(current().data() + kInterfaceOffset[interface] + kIpv4Offset, host(in + kIpv4Offset), kIpv4Size);
            return ios::kOk;
        case kGetAssignedAddress:
        case kGetAssignedSubnet:
        case kGetAssignedGateway: {
            if (interface < 0 || !fits(2, 4)) return ios::kInvalidArgument;
            uint32_t value = request.cmd == kGetAssignedAddress  ? host_net.address
                             : request.cmd == kGetAssignedSubnet ? host_net.netmask
                                                                 : host_net.gateway;
            st32(out, assigned(interface, value));
            return ios::kOk;
        }
        case kGetDns:
        case kGetAssignedDns:
            if (interface < 0 || !fits(2, 8)) return ios::kInvalidArgument;
            memset(host(out), 0, request.out.len);
            st32(out, assigned(interface, host_net.dns[0]));
            st32(out + 4, assigned(interface, host_net.dns[1]));
            return ios::kOk;
        case kGetInterfaceMtu:
            if (interface < 0 || !fits(2, 4)) return ios::kInvalidArgument;
            st32(out, kMtu);
            return ios::kOk;
        case kGetWifiConfig: return copy_out(current().data() + kWifiOffset, kWifiSize);
        case kSetWifiConfig: return copy_in(kWifiOffset, kWifiSize);
        case kGetEthernetConfig: return copy_out(current().data() + kEthernetOffset, kEthernetSize);
        case kSetEthernetConfig: return copy_in(kEthernetOffset, kEthernetSize);
        case kGetProxyConfig: return copy_out(current().data() + kProxyOffset, kProxySize);
        case kSetProxyConfig: return copy_in(kProxyOffset, kProxySize);
        case kGetLastWifiLinkError:
            if (!fits(0, 4)) return ios::kInvalidArgument;
            st32(out, 0);
            return ios::kOk;
        // No automatic Wi-Fi setup was ever run; nn_ac keeps none either.
        case kReadAossConfig:
            if (id < 0 || !fits(4, kAossSize)) return ios::kInvalidArgument;
            memset(host(out), 0, kAossSize);
            return ios::kOk;
        case kWriteAossConfig: return ios::kOk;
        }
        if (reported.insert(request.cmd).second) log_line("ncl: command 0x%x is not implemented", request.cmd);
        return ios::kInvalid;
    }

public:
    int32_t ioctl(int32_t, const ios::Ioctl &request) override { return command(request); }
};

const ios::Registration g_ncl("/dev/net/ifmgr/ncl", std::make_unique<Ncl>());

} // namespace

namespace net {

bool profile_exists(uint32_t id) { return id < kProfileCount && stored(id); }

Profile read_profile(uint32_t id) {
    Profile profile{};
    if (id >= kProfileCount) return profile;
    for (const Field &field : fields()) {
        std::vector<uint8_t> bytes = ucdb().read(profile_key(id) + "." + field.name, field.size);
        memcpy(profile.data() + field.offset, bytes.data(), field.size);
    }
    return profile;
}

void write_profile(uint32_t id, const Profile &profile) {
    if (id >= kProfileCount) return;
    std::vector<UcDb::WriteOp> writes;
    for (const Field &field : fields())
        writes.push_back({profile_key(id) + "." + field.name, field.type, field.size, profile.data() + field.offset});
    auto results = std::make_unique<bool[]>(writes.size());
    ucdb().write_batch(writes.data(), writes.size(), results.get());
    ucdb().set_u32(common_key("profile_state", "state", id), 1);
}

void delete_profile(uint32_t id) {
    if (id >= kProfileCount) return;
    write_profile(id, Profile{});
    ucdb().set_u32(common_key("profile_state", "state", id), 0);
}

uint32_t startup_profile() {
    uint32_t id = ucdb().get_u32("NETCmn.default_netconf");
    return id < kProfileCount ? id : 0;
}
void set_startup_profile(uint32_t id) { ucdb().set_u32("NETCmn.default_netconf", id); }

uint32_t compat_profile() {
    uint32_t id = ucdb().get_u32("NETCmn.compat_default_id");
    return id < kProfileCount ? id : 0;
}
void set_compat_profile(uint32_t id) { ucdb().set_u32("NETCmn.compat_default_id", id); }

bool profile_valid(uint32_t id) {
    return id < kProfileCount && ucdb().get_u32(common_key("valid_flag", "flag", id)) != 0;
}
void set_profile_valid(uint32_t id, bool valid) {
    if (id < kProfileCount) ucdb().set_u32(common_key("valid_flag", "flag", id), valid);
}

void save_host_profile() {
    uint32_t id = startup_profile();
    if (!online() || stored(id)) return;
    write_profile(id, host_profile());
    set_profile_valid(id, true);
}

} // namespace net
