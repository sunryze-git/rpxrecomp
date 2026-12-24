// sock: nsysnet sockets, netconf and the Wi-Fi driver (WD) of a console with no network. No
// interface is up, no Wi-Fi networks are found and socket operations fail with "network down".
#include "runtime.h"
#include <array>
#include <cstdlib>
#include <cstring>

namespace {

// Raw nsysnet error numbers: the program tests for 6 (would block) after recvfrom. The value for
// network down is not confirmed by a header or call site.
constexpr int32_t kErrNetDown = 50;
constexpr uint32_t kInterfaceWifi = 0;
constexpr uint32_t kAdminUp = 1, kAdminDown = 2;
constexpr uint32_t kLinkDown = 2, kOperDown = 2;
constexpr uint32_t kWifiConfigSize = 0x70;

int32_t &socket_error() {
    static thread_local int32_t local;
    auto *fiber = current_fiber();
    return fiber ? fiber->socket_error : local;
}

uint32_t g_admin_state[2] = {kAdminDown, kAdminDown};
std::array<uint8_t, kWifiConfigSize> g_wifi_config{};
ProcessLocal<uint32_t> g_inet_ntoa_buffer;

int32_t fail_net_down() {
    socket_error() = kErrNetDown;
    return -1;
}

// Parses one number the way BSD inet_aton does: 0x for hex, a leading 0 for octal.
bool parse_part(const char *&text, uint32_t &value) {
    char *end;
    unsigned long long parsed = strtoull(text, &end, 0);
    if (end == text || *text == '-' || *text == '+' || parsed > 0xFFFFFFFFull) return false;
    text = end;
    value = (uint32_t)parsed;
    return true;
}

bool parse_inet_address(const char *text, uint32_t &address) {
    uint32_t parts[4];
    int count = 0;
    for (;;) {
        if (!parse_part(text, parts[count])) return false;
        count++;
        if (*text != '.') break;
        if (count == 4) return false;
        text++;
    }
    if (*text && *text != ' ' && *text != '\t' && *text != '\n') return false;
    // The last part fills all the bytes the earlier parts leave.
    uint32_t last_limit = 0xFFFFFFFFu >> (8 * (count - 1));
    if (parts[count - 1] > last_limit) return false;
    address = parts[count - 1];
    for (int i = 0; i < count - 1; i++) {
        if (parts[i] > 0xFF) return false;
        address |= parts[i] << (24 - 8 * i);
    }
    return true;
}

void write_mac(uint32_t addr, uint32_t interface) {
    static const uint8_t wifi_mac[6] = {0x00, 0x09, 0xBF, 0x00, 0x00, 0x01};
    static const uint8_t ethernet_mac[6] = {0x00, 0x09, 0xBF, 0x00, 0x00, 0x02};
    memcpy(MEM(addr), interface == kInterfaceWifi ? wifi_mac : ethernet_mac, 6);
}

} // namespace

// Byte order conversions: the guest is big-endian, like the network.
HLE_UNLOCKED(htonl) { RETURN(ARG(0)); }
HLE_UNLOCKED(ntohl) { RETURN(ARG(0)); }
HLE_UNLOCKED(htons) { RETURN(ARG(0) & 0xFFFF); }
HLE_UNLOCKED(ntohs) { RETURN(ARG(0) & 0xFFFF); }

// (const char *text, struct in_addr *out): 1 when text is a valid address
HLE_UNLOCKED(inet_aton) {
    uint32_t address;
    if (!ARG(0) || !parse_inet_address(guest_string(ARG(0)).c_str(), address)) RETURN(0);
    if (ARG(1)) st32(ARG(1), address);
    RETURN(1);
}

// (struct in_addr): returns a pointer to a buffer shared by all callers
HLE(inet_ntoa) {
    uint32_t &buffer = *g_inet_ntoa_buffer;
    if (!buffer) buffer = system_arena().alloc(16, 4);
    uint32_t a = ARG(0);
    char text[16];
    snprintf(text, sizeof text, "%u.%u.%u.%u", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF);
    memcpy(MEM(buffer), text, strlen(text) + 1);
    RETURN(buffer);
}

HLE_UNLOCKED(socket_lib_init) { RETURN(0); }
HLE_UNLOCKED(socket_lib_finish) { RETURN(0); }
HLE_UNLOCKED(socketlasterr) { RETURN((uint32_t)socket_error()); }

// No socket can be created, so every operation on one fails the same way.
HLE_UNLOCKED(socket) { RETURN(fail_net_down()); }
HLE_UNLOCKED(bind) { RETURN(fail_net_down()); }
HLE_UNLOCKED(setsockopt) { RETURN(fail_net_down()); }
HLE_UNLOCKED(sendto) { RETURN(fail_net_down()); }
HLE_UNLOCKED(recvfrom) { RETURN(fail_net_down()); }
HLE_UNLOCKED(select) { RETURN(fail_net_down()); }
HLE_UNLOCKED(socketclose) { RETURN(0); }

// netconf: int functions return 0 on success. Interface 0 is Wi-Fi, 1 is Ethernet.
HLE_UNLOCKED(netconf_init) { RETURN(0); }
HLE_UNLOCKED(netconf_close) { RETURN(0); }

// (interface, uint32_t *address): no interface holds an address
HLE_UNLOCKED(netconf_get_assigned_address) {
    if (ARG(1)) st32(ARG(1), 0);
    RETURN(-1);
}

HLE(netconf_get_if_adminstate) { RETURN(g_admin_state[ARG(0) & 1]); }
HLE(netconf_set_if_admin_state) {
    uint32_t state = ARG(1);
    if (state == kAdminUp || state == kAdminDown) g_admin_state[ARG(0) & 1] = state;
    RETURN(0);
}
HLE_UNLOCKED(netconf_get_if_linkstate) { RETURN(kLinkDown); }
HLE_UNLOCKED(netconf_get_if_operstate) { RETURN(kOperDown); }

// (interface, NetConfMACAddr *out)
HLE_UNLOCKED(netconf_get_if_macaddr) {
    if (ARG(1)) write_mac(ARG(1), ARG(0));
    RETURN(0);
}

// (NetConfIPv4Info *): accepted and not kept, as no interface comes up
HLE_UNLOCKED(netconf_set_if_ipv4_info) { RETURN(0); }

// (NetConfWifiConfig *), 0x70 bytes
HLE(netconf_get_wifi_cfg) {
    if (ARG(0)) memcpy(MEM(ARG(0)), g_wifi_config.data(), kWifiConfigSize);
    RETURN(0);
}
HLE(netconf_set_wifi_cfg) {
    if (ARG(0)) memcpy(g_wifi_config.data(), MEM(ARG(0)), kWifiConfigSize);
    RETURN(0);
}

// Wi-Fi driver. The WD functions are in no wut header: their signatures come from the program's
// call sites. Status results are 0 for success and negative for failure.
HLE_UNLOCKED(WDShimInit) { RETURN(0); }
HLE_UNLOCKED(WDOpen) { RETURN(0); }
HLE_UNLOCKED(WDClose) { RETURN(0); }

// (scan parameters, result buffer, buffer size, handle): the buffer starts with a be16 network
// count, and no network is found.
HLE_UNLOCKED(WDScan) {
    if (ARG(1) && ARG(2) >= 2) st16(ARG(1), 0);
    RETURN(0);
}
HLE_UNLOCKED(WDScanAsync) { RETURN(-1); }

// Sorts the networks of a scan result buffer, which is always empty.
HLE_UNLOCKED(WDSortByRSSI) {}

// (uint8_t mac[6])
HLE_UNLOCKED(WDGetMacAddress) {
    if (ARG(0)) write_mac(ARG(0), kInterfaceWifi);
    RETURN(0);
}

// Only reached with a scan result, which this console never has: none, found nowhere, open network.
HLE_UNLOCKED(WDGetPrivacyMode) { RETURN(0); }
// (network, vendor id, uint8_t **out)
HLE_UNLOCKED(WDFindVendSpecInformationElement) {
    if (ARG(2)) st32(ARG(2), 0);
    RETURN(0);
}

// (char *pin, size, handle): writes a PIN with a valid WPS checksum
HLE_UNLOCKED(WDGenWpsPin) {
    constexpr char kPin[] = "12345670";
    if (ARG(0) && ARG(1) >= sizeof kPin) memcpy(MEM(ARG(0)), kPin, sizeof kPin);
    RETURN(0);
}
HLE_UNLOCKED(WDWpsStartAsync) { RETURN(-1); }
HLE_UNLOCKED(WDWpsStop) { RETURN(0); }
