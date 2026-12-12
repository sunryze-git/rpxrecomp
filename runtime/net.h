// The console's network on the host's: what /dev/socket (ios_socket.cpp), /dev/nsec/nssl (ios_nssl.cpp)
// and nn_ac (hle_netsvc.cpp) share.
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>

namespace net {

// Whether titles reach the host's network. RECOMP_NETWORK=0 keeps the console offline: every socket
// command fails with "network unreachable", every TLS command fails and nn_ac does not connect.
bool online();

// The host interface the console reports: the default route's, IPv4 addresses in host byte order.
// Without a network the address is 0.
struct Interface {
    uint32_t address = 0, netmask = 0, gateway = 0, dns[2] = {};
};
const Interface &host_interface();

// A socket of a /dev/socket session. The host descriptor stays open while anything holds it, so a
// socket closed during a blocking call is not reused under it.
struct HostSocket {
    int fd = -1;
    int type = 0;
    bool nonblocking = false;
    std::atomic<bool> closed{false};
    ~HostSocket();
};
// The socket `fd` of the calling process's /dev/socket session, or null. Needs the runtime lock.
std::shared_ptr<HostSocket> process_socket(int32_t fd);

} // namespace net
