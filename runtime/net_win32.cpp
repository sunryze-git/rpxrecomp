// The console's network on Windows, until ios_socket.cpp and ios_nssl.cpp use Winsock: titles stay
// offline, as with RECOMP_NETWORK=0 on Linux. /dev/socket fails every command with "network
// unreachable" and /dev/nsec/nssl with its generic error.
#ifdef _WIN32
#include "ios.h"
#include "net.h"
#include "runtime.h"
#include <set>

namespace {

class Offline : public ios::Device {
    const char *name;
    int32_t error;
    int32_t next_session = 1;
    std::set<uint32_t> reported;

    int32_t fail(uint32_t command) {
        if (reported.insert(command).second) log_line("%s: command 0x%x fails, as offline", name, command);
        return error;
    }

public:
    Offline(const char *name, int32_t error) : name(name), error(error) {}
    int32_t open(const char *, uint32_t) override { return next_session++; }
    int32_t ioctl(int32_t, const ios::Ioctl &request) override { return fail(request.cmd); }
    int32_t ioctlv(int32_t, const ios::Ioctlv &request) override { return fail(request.cmd); }
};

// The socket library's ENETUNREACH (30) in its result space, and NSSL's generic error.
const ios::Registration g_socket("/dev/socket", std::make_unique<Offline>("socket", (int32_t)0xFFF5001Eu));
const ios::Registration g_nssl("/dev/nsec/nssl", std::make_unique<Offline>("nssl", -1));

} // namespace

namespace net {

bool online() { return false; }

const Interface &host_interface() {
    static const Interface none;
    return none;
}

bool connected() { return false; }

} // namespace net
#endif
