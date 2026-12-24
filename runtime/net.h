// The console's network on the host's: what /dev/socket (ios_socket.cpp), /dev/nsec/nssl (ios_nssl.cpp),
// /dev/net/ifmgr/ncl (ios_ncl.cpp) and nn_ac (hle_netsvc.cpp) share.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>

namespace net {

// Whether titles reach the host's network. RECOMP_NETWORK=0 keeps the console offline: what would send
// or receive fails with "network unreachable", bind stays on loopback and nn_ac does not connect.
bool online();

// The host interface the console reports: the default route's, IPv4 addresses in host byte order.
// Without a network the address is 0.
struct Interface {
    uint32_t address = 0, netmask = 0, gateway = 0, dns[2] = {};
};
const Interface &host_interface();
// Whether a title's connection is up: the network is on and the host has an address.
bool connected();
// The console's MAC address. Locally administered, so it matches no real device.
constexpr uint8_t kMacAddress[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};

// The six connection profiles (netconf_profile, wut's NetConfCfg), numbered 0 to 5 as NET numbers
// them; nn_ac counts from 1. They are kept in the NAND's NETCfg0.xml to NETCfg5.xml, and which exist,
// the startup profile and the valid flags in NETCmn.xml.
constexpr uint32_t kProfileCount = 6, kProfileSize = 0x280;
using Profile = std::array<uint8_t, kProfileSize>;
bool profile_exists(uint32_t id);
Profile read_profile(uint32_t id);
void write_profile(uint32_t id, const Profile &profile);
void delete_profile(uint32_t id);
uint32_t startup_profile();
void set_startup_profile(uint32_t id);
uint32_t compat_profile();
void set_compat_profile(uint32_t id);
bool profile_valid(uint32_t id);
void set_profile_valid(uint32_t id, bool valid);
// With the network on and no startup profile saved, saves a wired connection that takes its address by
// DHCP (the host's) as the startup profile, as setting up a connection on the console does. ACP reads
// NETCmn.xml itself before it starts a title that needs the network.
void save_host_profile();

// A socket of a /dev/socket session. The host descriptor stays open while anything holds it, so a
// socket closed during a blocking call is not reused under it.
struct HostSocket {
    int fd = -1;
    int type = 0;
    bool nonblocking = false;
    std::atomic<bool> closed{false};
    // Set once the guest asks for SO_REUSEADDR: a host socket may then hold the same port.
    bool shares_port = false;
    ~HostSocket();
};
// The socket `fd` of the calling process's /dev/socket session, or null. Needs the runtime lock.
std::shared_ptr<HostSocket> process_socket(int32_t fd);

} // namespace net
