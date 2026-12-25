// /dev/socket, NET's socket resource manager, on the host's sockets. Recompiled nsysnet and FPD's SOShim
// open it once per process; each open is a session whose sockets are numbered from 1 and close with it.
//
// Requests are those nsysnet.rpl builds (OS title 5.5): an ioctl with a request block for most
// commands, an ioctlv where data moves. The layouts below are read from its callers and agree with
// decaf-emu's NET. A result is a count or descriptor, or 0xFFF5xxxx: category 0xA, the error in the
// low half (socket_lib_decode_error, 0x021002DC). Addresses are the console's sockaddr_in: be16
// family 2, then port and address in network order, as the host's.
//
// Host sockets are always non-blocking. A blocking guest socket waits for readiness on a thread of
// its own (run_blocking), so its core stays free.
#include "ios.h"
#include "net.h"
#include "net_host.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <iphlpapi.h>
#else
#include <ifaddrs.h>
#include <net/if.h>
#endif

namespace {

enum Command : uint32_t {
    kAccept = 0x01,
    kBind = 0x02,
    kClose = 0x03,
    kConnect = 0x04,
    kGetPeerName = 0x06,
    kGetSockName = 0x07,
    kGetSockOpt = 0x08,
    kSetSockOpt = 0x09,
    kListen = 0x0A,
    kRecv = 0x0C,
    kRecvFrom = 0x0D,
    kSend = 0x0E,
    kSendTo = 0x0F,
    kShutdown = 0x10,
    kSocket = 0x11,
    kDnsQuery = 0x26,
    kSelect = 0x27,
    kCloseAll = 0x2D,
    kGetProxyConfig = 0x2E,
    kGetLibOpt = 0x2F,
    kSetLibOpt = 0x30,
    kClearResolverCache = 0x32,
};

// NET's error numbers (decaf-emu's SocketError; 30 is SO_ENETUNREACH in NET's names, 0x12301938).
enum Error : uint32_t {
    kNoBufs = 1,
    kTimedOut = 2,
    kIsConn = 3,
    kOpNotSupp = 4,
    kConnAborted = 5,
    kWouldBlock = 6,
    kConnRefused = 7,
    kConnReset = 8,
    kNotConn = 9,
    kAlready = 10,
    kInval = 11,
    kMsgSize = 12,
    kPipe = 13,
    kDestAddrReq = 14,
    kAlreadyShutdown = 15,
    kNoProtoOpt = 16,
    kNoMem = 18,
    kAddrNotAvail = 19,
    kAddrInUse = 20,
    kAfNoSupport = 21,
    kInProgress = 22,
    kNotSock = 24,
    kFault = 29,
    kNetUnreach = 30,
    kProtoNoSupport = 31,
    kPrototype = 32,
    kGeneric = 41,
    kBadFd = 49,
    kAborted = 50,
    kMFile = 51,
};

int32_t failure(uint32_t error) { return (int32_t)(0xFFF50000u | error); }

uint32_t error_for(int host_errno) {
    switch (host_errno) {
    case ENOBUFS: return kNoBufs;
    case ETIMEDOUT: return kTimedOut;
    case EISCONN: return kIsConn;
    case EOPNOTSUPP: return kOpNotSupp;
    case ECONNABORTED: return kConnAborted;
    case EAGAIN: return kWouldBlock;
    case ECONNREFUSED: return kConnRefused;
    case ECONNRESET: return kConnReset;
    case ENOTCONN: return kNotConn;
    case EALREADY: return kAlready;
    case EINVAL: return kInval;
    case EMSGSIZE: return kMsgSize;
    case EPIPE: return kPipe;
    case EDESTADDRREQ: return kDestAddrReq;
    case ESHUTDOWN: return kAlreadyShutdown;
    case ENOPROTOOPT: return kNoProtoOpt;
    case ENOMEM: return kNoMem;
    case EADDRNOTAVAIL: return kAddrNotAvail;
    case EADDRINUSE: return kAddrInUse;
    case EAFNOSUPPORT: return kAfNoSupport;
    case EINPROGRESS: return kInProgress;
    case ENOTSOCK: return kNotSock;
    case EFAULT: return kFault;
    case ENETUNREACH:
    case EHOSTUNREACH:
    case ENETDOWN:
    case EHOSTDOWN: return kNetUnreach;
    case EPROTONOSUPPORT: return kProtoNoSupport;
    case EPROTOTYPE: return kPrototype;
    case EBADF: return kBadFd;
    case EMFILE:
    case ENFILE: return kMFile;
    default: return kGeneric;
    }
}

// What a host call answers: a count, or minus the errno. A socket closed while a call waits on it
// answers kWaitAborted.
constexpr int32_t kWaitAborted = INT32_MIN + 1;
int32_t host_result(ssize_t result) { return result >= 0 ? (int32_t)result : -net::socket_errno(); }
int32_t guest_result(int32_t result) {
    if (result == kWaitAborted) return failure(kAborted);
    return result >= 0 ? result : failure(error_for(-result));
}

// The console's constants (wut's sys/socket.h, netinet/in.h, netinet/tcp.h).
constexpr int32_t kAfInet = 2, kSockStream = 1, kSockDgram = 2;
constexpr int32_t kProtoIp = 0, kProtoTcp = 6, kProtoUdp = 17, kSolSocket = -1;
constexpr uint32_t kMsgOob = 0x1, kMsgPeek = 0x2, kMsgDontWait = 0x20;
enum SocketOption : int32_t {
    kSoReuseAddr = 0x0004,
    kSoKeepAlive = 0x0008,
    kSoDontRoute = 0x0010,
    kSoBroadcast = 0x0020,
    kSoLinger = 0x0080,
    kSoOobInline = 0x0100,
    kSoTcpSack = 0x0200,
    kSoWinScale = 0x0400,
    kSoSndBuf = 0x1001,
    kSoRcvBuf = 0x1002,
    kSoSndLowat = 0x1003,
    kSoRcvLowat = 0x1004,
    kSoError = 0x1007,
    kSoType = 0x1008,
    kSoHopCount = 0x1009,
    kSoMaxMsg = 0x1010,
    kSoRxData = 0x1011,
    kSoTxData = 0x1012,
    kSoMyAddr = 0x1013,
    kSoNbio = 0x1014,
    kSoBio = 0x1015,
    kSoNonblock = 0x1016,
    kSoNoSlowStart = 0x4000,
    kSoRusrBuf = 0x10000,
};
enum TcpOption : int32_t { kTcpAckDelayTime = 0x2001, kTcpNoAckDelay = 0x2002, kTcpMaxSeg = 0x2003, kTcpNoDelay = 0x2004 };
enum IpOption : int32_t {
    kIpTos = 3,
    kIpTtl = 4,
    kIpMulticastIf = 9,
    kIpMulticastTtl = 10,
    kIpMulticastLoop = 11,
    kIpAddMembership = 12,
    kIpDropMembership = 13,
};

// Request blocks: {fd, sockaddr, address length} for accept, bind, connect and the name queries,
// whose answers go to the same places of the output block.
constexpr uint32_t kAddressRequestSize = 0x18, kRequestAddress = 4, kRequestAddressLength = 0x14;
constexpr uint32_t kSockAddrSize = 16;
// sendto's block: {fd, flags, sockaddr, address length}.
constexpr uint32_t kSendToAddress = 8, kSendToAddressLength = 0x18;
// setsockopt's block holds the two vectors first (nsysnet 0x0210308C); getsockopt's three (0x02102EEC).
constexpr uint32_t kSetOptFd = 0x18, kGetOptFd = 0x24;
// select: {nfds, read, write and exception masks, timeout seconds and microseconds, has timeout}.
constexpr uint32_t kSelectSize = 0x1C, kSelectSets = 4, kSelectTimeout = 0x10, kSelectHasTimeout = 0x18;
// select's descriptor masks are 32 bits wide, so a session has descriptors 1 to 31.
constexpr int32_t kSocketCount = 32;
// What one request can make the host hold: the most one recv or send moves, a longer one being short,
// and how many requests of all sessions wait on threads of their own.
constexpr size_t kMaxTransfer = 4u << 20;
constexpr int kMaxWaiting = 256;

// The DNS query: the name, then the query type at 0x80 (1 for an address); the answer is the 0x2BC
// bytes nsysnet copies out and relocates by the address it was written at (0x02103A38).
constexpr uint32_t kDnsRequestSize = 0x90, kDnsQueryType = 0x80, kDnsQueryAddress = 1;
constexpr uint32_t kDnsAnswerSize = 0x2BC, kDnsCount = 0x20, kDnsAddresses = 0x24, kDnsMaxAddresses = 10,
                   kDnsName = 0x7C, kDnsNameSize = 0x100, kDnsAliases = 0x280, kDnsHostName = 0x290,
                   kDnsHostAliases = 0x294, kDnsHostType = 0x298, kDnsHostLength = 0x29C,
                   kDnsAnswerType = 0x2A4, kDnsBase = 0x2B8;

// The requests of a session that wait on host threads, answered with "aborted" if the guest closes
// the session first.
struct Waits {
    std::map<uint64_t, ios::Request> kept;
    uint64_t next = 0;
};

// A session: the sockets of one open.
struct Session {
    Process *process = nullptr;
    std::shared_ptr<Waits> waits = std::make_shared<Waits>();
    std::array<std::shared_ptr<net::HostSocket>, kSocketCount> sockets;
};
// Sessions by descriptor. Touched only under the runtime lock.
std::map<int32_t, Session> g_sessions;
int32_t g_next_session = 0;
// The threads run_blocking has waiting. Touched only under the runtime lock.
int g_waiting = 0;

const bool g_log = getenv("RECOMP_NET_LOG") != nullptr;

bool host_allowed() {
    static const bool value = [] {
        const char *setting = getenv("RECOMP_NETWORK_HOST");
        return setting && strcmp(setting, "1") == 0;
    }();
    return value;
}

// First and last addresses of ranges, in host byte order.
using AddressRanges = std::vector<std::pair<uint32_t, uint32_t>>;

// The IPv4 addresses that reach the host through its interfaces; false if they cannot be read.
bool read_host_addresses(AddressRanges &ranges);

// Adds an interface's address and the first and last of its network, which can both mean all its hosts.
// The host has the whole network of a loopback interface.
void add_host_addresses(AddressRanges &ranges, uint32_t address, uint32_t netmask, bool loopback) {
    const uint32_t first = address & netmask, last = address | ~netmask;
    if (loopback) return ranges.push_back({first, last}), void();
    ranges.push_back({address, address});
    if (~netmask <= 1) return; // a network of one or two hosts has no such address
    ranges.push_back({first, first});
    ranges.push_back({last, last});
}

// Whether what is sent to an address, in host byte order, can reach the host itself: loopback,
// 0.0.0.0/8, an interface's address, multicast and broadcast, of which the host gets a copy. Also
// true for link-local addresses, and for all while the host's own cannot be told apart.
bool is_host(uint32_t address) {
    if (address >> 24 == 127 || address >> 24 == 0 || address >> 16 == 0xA9FE || address >> 28 >= 14) return true;
    // Read again once a second at most, as sendto asks for every datagram.
    static AddressRanges own;
    static bool known = false;
    static std::chrono::steady_clock::time_point next;
    if (auto now = std::chrono::steady_clock::now(); now >= next) {
        next = now + std::chrono::seconds(1);
        own.clear();
        known = read_host_addresses(own);
        if (static bool logged = false; !known && !std::exchange(logged, true))
            log_line("socket: the host's addresses cannot be read, so titles reach no other address");
    }
    return !known || std::any_of(own.begin(), own.end(), [address](const auto &range) {
        return address >= range.first && address <= range.second;
    });
}

// Whether only a guest socket can receive what a socket of `type` sends to an address of the host: a
// listening TCP socket or a UDP socket holds the port, and no host socket can be in its place. A
// socket bound to the address itself is certain to receive; so is a wildcard one where the host
// keeps others off its port. 0.0.0.0 reaches the sender's own address, so only a wildcard will do.
bool guest_receives(int type, const sockaddr_in &to) {
    if (!to.sin_port) return false;
    for (const auto &[id, session] : g_sessions) {
        for (const auto &socket : session.sockets) {
            if (!socket || socket->type != type) continue;
            if (socket->shares_port && (type == kSockDgram || !net::kWildcardBindIsExclusive)) continue;
            sockaddr_in bound{};
            socklen_t length = sizeof bound;
            if (getsockname(socket->fd, (sockaddr *)&bound, &length) < 0 || bound.sin_port != to.sin_port) continue;
            bool wildcard = net::kWildcardBindIsExclusive && bound.sin_addr.s_addr == INADDR_ANY;
            bool exact = bound.sin_addr.s_addr == to.sin_addr.s_addr && to.sin_addr.s_addr != INADDR_ANY;
            if (!wildcard && !exact) continue;
            if (type == kSockStream) {
                int listening = 0;
                socklen_t size = sizeof listening;
                if (getsockopt(socket->fd, SOL_SOCKET, SO_ACCEPTCONN, (char *)&listening, &size) < 0 || !listening)
                    continue;
            }
            return true;
        }
    }
    return false;
}

// Whether this is the nameserver that NCL reports, which can be a resolver on the host.
bool is_nameserver(const sockaddr_in &to) {
    const auto &dns = net::host_interface().dns;
    const uint32_t address = ntohl(to.sin_addr.s_addr);
    return to.sin_port == htons(53) && address && (address == dns[0] || address == dns[1]);
}

// The destinations a title may connect or send to. The host's own services are not for titles, but
// their sockets reach each other.
bool may_reach(int type, const sockaddr_in &to) {
    return !is_host(ntohl(to.sin_addr.s_addr)) || host_allowed() || is_nameserver(to) || guest_receives(type, to);
}

bool read_address(uint32_t address, uint32_t length, sockaddr_in &out) {
    if (!address || length < 8 || ld16(address) != kAfInet) return false;
    out = {};
    out.sin_family = AF_INET;
    memcpy(&out.sin_port, host(address + 2), 2);
    memcpy(&out.sin_addr, host(address + 4), 4);
    return true;
}

void write_address(uint32_t address, const sockaddr_in &in) {
    memset(host(address), 0, kSockAddrSize);
    st16(address, kAfInet);
    memcpy(host(address + 2), &in.sin_port, 2);
    memcpy(host(address + 4), &in.sin_addr, 4);
}

std::string address_text(const sockaddr_in &address) {
    char text[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &address.sin_addr, text, sizeof text);
    return std::string(text) + ":" + std::to_string(ntohs(address.sin_port));
}

int host_flags(uint32_t flags) { return (flags & kMsgOob ? MSG_OOB : 0) | (flags & kMsgPeek ? MSG_PEEK : 0); }

// Copies data into the output vectors in order, as nsysnet splits a buffer into an unaligned head,
// an aligned middle and a tail (0x021000FC).
void scatter(const uint8_t *data, size_t size, const ios::Buffer *buffers, size_t count) {
    for (size_t i = 0; i < count && size; i++) {
        size_t part = std::min<size_t>(size, buffers[i].len);
        memcpy(host(buffers[i].addr), data, part);
        data += part;
        size -= part;
    }
}

std::vector<uint8_t> gather(const ios::Buffer *buffers, size_t count) {
    std::vector<uint8_t> data;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *start = host(buffers[i].addr);
        data.insert(data.end(), start, start + std::min<size_t>(buffers[i].len, kMaxTransfer - data.size()));
    }
    return data;
}

// A request that may wait on the host's network. `wait` runs without the runtime lock and must not
// touch guest memory; `finish` runs under it, as the request's process, with wait's result, and
// returns the device's answer. A PowerPC request that can be kept (coreinit's IPC message or an
// asynchronous ioctl) is kept and answered from a thread of its own, so its core is free while it
// waits; any other request waits on the calling thread with the runtime lock released. With
// kMaxWaiting threads waiting, one more request fails with no buffers. Returns the answer, or
// ios::kKeep.
int32_t run_blocking(const std::shared_ptr<Waits> &waits, std::function<int32_t()> wait,
                     std::function<int32_t(int32_t)> finish) {
    ios::Request request = ios::current_request();
    if ((!request.message && !request.callback) || current_process().iosu) {
        bool locked = sched_unlock_raw();
        int32_t result = wait();
        sched_relock_raw(locked);
        return finish(result);
    }
    if (g_waiting == kMaxWaiting) return finish(-ENOBUFS);
    g_waiting++;
    uint64_t id = waits->next++;
    waits->kept[id] = request;
    std::thread([waits, id, wait = std::move(wait), finish = std::move(finish)] {
        int32_t result = wait();
        sched_enter();
        g_waiting--;
        // Gone once the session closed: answered then, or dropped with the process.
        auto found = waits->kept.find(id);
        if (found != waits->kept.end()) {
            ios::Request request = found->second;
            waits->kept.erase(found);
            ProcessScope scope(request.process);
            ios::answer(request, finish(result));
        }
        sched_leave();
    }).detach();
    return ios::kKeep;
}

// Waits until the socket is ready for `events` (poll's), for at most timeout_ms (negative: no
// limit). Returns the events that are ready, 0 on timeout, or -1 once the socket is closed.
int wait_ready(const net::HostSocket &socket, short events, int timeout_ms) {
    auto start = std::chrono::steady_clock::now();
    for (;;) {
        if (socket.closed) return -1;
        int slice = 100;
        if (timeout_ms >= 0) {
            auto spent =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            if (spent >= timeout_ms) return 0;
            slice = std::min<int>(slice, timeout_ms - spent);
        }
        pollfd entry{};
        entry.fd = socket.fd;
        entry.events = events;
        int ready = net::poll(&entry, 1, slice);
        if (ready > 0) return entry.revents;
        if (ready < 0 && net::socket_errno() != EINTR) return POLLERR;
    }
}

class Socket : public ios::Device {
    std::set<uint32_t> reported;

    void report(const char *what, uint32_t value) {
        if (reported.insert(value).second) log_line("socket: %s 0x%x is not implemented", what, value);
    }

    static Session *session(int32_t fd) {
        auto found = g_sessions.find(fd);
        return found == g_sessions.end() ? nullptr : &found->second;
    }

    static std::shared_ptr<net::HostSocket> find(Session &session, uint32_t fd) {
        return fd < (uint32_t)kSocketCount ? session.sockets[fd] : nullptr;
    }

    static int32_t add(Session &session, int host_fd, int type) {
        for (int32_t fd = 1; fd < kSocketCount; fd++) {
            if (session.sockets[fd]) continue;
            auto socket = std::make_shared<net::HostSocket>();
            socket->fd = host_fd;
            socket->type = type;
            session.sockets[fd] = std::move(socket);
            return fd;
        }
        net::close_socket(host_fd);
        return failure(kMFile);
    }

    static void close_socket(Session &session, uint32_t fd) {
        if (auto &socket = session.sockets[fd]) {
            socket->closed = true;
            socket.reset();
        }
    }

    int32_t create(Session &session, int32_t family, int32_t type, int32_t protocol) {
        if (family != kAfInet) return failure(kAfNoSupport);
        int host_type;
        if (type == kSockStream && (protocol == kProtoIp || protocol == kProtoTcp)) host_type = SOCK_STREAM;
        else if (type == kSockDgram && (protocol == kProtoIp || protocol == kProtoUdp)) host_type = SOCK_DGRAM;
        else return failure(kProtoNoSupport);
        int fd = net::open_socket(host_type);
        if (fd < 0) return failure(error_for(net::socket_errno()));
        return add(session, fd, type);
    }

    int32_t connect(Session &session, uint32_t block) {
        auto socket = find(session, ld32(block));
        if (!socket) return failure(kBadFd);
        sockaddr_in address;
        if (!read_address(block + kRequestAddress, ld32(block + kRequestAddressLength), address))
            return failure(kAfNoSupport);
        if (g_log) log_line("socket: connect %s", address_text(address).c_str());
        if (!may_reach(socket->type, address)) return failure(kNetUnreach);
        int32_t result = host_result(net::connect(socket->fd, (sockaddr *)&address, sizeof address));
        if (result != -EINPROGRESS || socket->nonblocking) return guest_result(result);
        return run_blocking(
            session.waits,
            [socket] {
                if (wait_ready(*socket, POLLOUT, -1) < 0) return kWaitAborted;
                int error = 0;
                socklen_t length = sizeof error;
                ::getsockopt(socket->fd, SOL_SOCKET, SO_ERROR, (char *)&error, &length);
                return -net::errno_of(error);
            },
            guest_result);
    }

    int32_t accept(Session &session, int32_t id, uint32_t block, uint32_t answer) {
        auto socket = find(session, ld32(block));
        if (!socket) return failure(kBadFd);
        auto peer = std::make_shared<sockaddr_in>();
        auto attempt = [socket, peer] {
            socklen_t length = sizeof *peer;
            return host_result(net::accept_socket(socket->fd, (sockaddr *)peer.get(), &length));
        };
        // The session may close while accept waits without the runtime lock.
        auto finish = [id, socket, peer, answer](int32_t result) {
            if (result < 0) return guest_result(result);
            Session *now = Socket::session(id);
            if (!now) {
                net::close_socket(result);
                return failure(kAborted);
            }
            int32_t fd = add(*now, result, socket->type);
            if (fd >= 0 && answer) {
                write_address(answer + kRequestAddress, *peer);
                st32(answer + kRequestAddressLength, kSockAddrSize);
            }
            return fd;
        };
        int32_t result = attempt();
        if (result != -EAGAIN || socket->nonblocking) return finish(result);
        return run_blocking(
            session.waits,
            [socket, attempt] {
                for (;;) {
                    if (wait_ready(*socket, POLLIN, -1) < 0) return kWaitAborted;
                    int32_t result = attempt();
                    if (result != -EAGAIN) return result;
                }
            },
            finish);
    }

    int32_t bind(Session &session, uint32_t block) {
        auto socket = find(session, ld32(block));
        if (!socket) return failure(kBadFd);
        sockaddr_in address;
        if (!read_address(block + kRequestAddress, ld32(block + kRequestAddressLength), address))
            return failure(kAfNoSupport);
        // Offline, a bound socket gets its port where nothing from the network reaches it.
        if (!net::online()) address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return guest_result(host_result(::bind(socket->fd, (sockaddr *)&address, sizeof address)));
    }

    int32_t name(Session &session, uint32_t block, uint32_t answer, bool peer) {
        auto socket = find(session, ld32(block));
        if (!socket) return failure(kBadFd);
        sockaddr_in address{};
        socklen_t length = sizeof address;
        int result = peer ? getpeername(socket->fd, (sockaddr *)&address, &length)
                          : getsockname(socket->fd, (sockaddr *)&address, &length);
        if (result < 0) return failure(error_for(net::socket_errno()));
        write_address(answer + kRequestAddress, address);
        st32(answer + kRequestAddressLength, kSockAddrSize);
        return 0;
    }

    // recv and recvfrom: the request {fd, flags}, then three data vectors and, for recvfrom, the
    // sender's address.
    int32_t receive(Session &session, const ios::Ioctlv &request) {
        if (request.in.empty() || request.in[0].len < 8 || request.out.size() < 3) return failure(kInval);
        uint32_t flags = ld32(request.in[0].addr + 4);
        auto socket = find(session, ld32(request.in[0].addr));
        if (!socket) return failure(kBadFd);
        size_t size = 0;
        for (size_t i = 0; i < 3; i++) size += request.out[i].len;
        auto data = std::make_shared<std::vector<uint8_t>>(std::min(size, kMaxTransfer));
        auto sender = std::make_shared<std::pair<sockaddr_in, socklen_t>>();
        int extra = host_flags(flags);
        auto attempt = [socket, data, sender, extra] {
            sender->second = sizeof sender->first;
            return host_result(net::receive_from(socket->fd, data->data(), data->size(), extra | MSG_DONTWAIT,
                                                 (sockaddr *)&sender->first, &sender->second));
        };
        ios::BufferList out = request.out;
        auto finish = [data, sender, out](int32_t result) {
            if (result < 0) return guest_result(result);
            scatter(data->data(), result, out.data(), 3);
            // The address is written whole, so a shorter vector must have room for it too.
            if (out.size() > 3 && out[3].len >= 8 && ios::in_window(out[3].addr, kSockAddrSize) &&
                (size_t)sender->second >= sizeof(sockaddr_in))
                write_address(out[3].addr, sender->first);
            return result;
        };
        int32_t result = attempt();
        if (result != -EAGAIN || socket->nonblocking || (flags & kMsgDontWait)) return finish(result);
        return run_blocking(
            session.waits,
            [socket, attempt] {
                for (;;) {
                    if (wait_ready(*socket, POLLIN, -1) < 0) return kWaitAborted;
                    int32_t result = attempt();
                    if (result != -EAGAIN) return result;
                }
            },
            finish);
    }

    // send and sendto: the request {fd, flags[, sockaddr, address length]}, then three data vectors.
    int32_t transmit(Session &session, const ios::Ioctlv &request, bool to) {
        if (request.in.size() < 4 || request.in[0].len < (to ? 0x1Cu : 8u)) return failure(kInval);
        uint32_t block = request.in[0].addr, flags = ld32(block + 4);
        auto socket = find(session, ld32(block));
        if (!socket) return failure(kBadFd);
        struct Send {
            std::vector<uint8_t> data;
            size_t sent = 0;
            sockaddr_in address{};
            bool addressed = false;
        };
        // A datagram cannot be cut short.
        if (socket->type == kSockDgram &&
            (uint64_t)request.in[1].len + request.in[2].len + request.in[3].len > kMaxTransfer)
            return failure(kMsgSize);
        auto state = std::make_shared<Send>();
        state->data = gather(&request.in[1], 3);
        if (uint32_t length = to ? ld32(block + kSendToAddressLength) : 0) {
            if (!read_address(block + kSendToAddress, length, state->address)) return failure(kAfNoSupport);
            // A connected TCP socket ignores the address.
            if (socket->type == kSockDgram && !may_reach(socket->type, state->address)) return failure(kNetUnreach);
            state->addressed = true;
        }
        int extra = host_flags(flags) & MSG_OOB;
        // Sends what is left; 0 when all is sent, else minus the errno (-EAGAIN when the socket is full).
        auto attempt = [socket, state, extra] {
            while (state->sent < state->data.size() || state->data.empty()) {
                ssize_t sent = sendto(socket->fd, (const char *)state->data.data() + state->sent,
                                      state->data.size() - state->sent,
                                      extra | MSG_NOSIGNAL | MSG_DONTWAIT,
                                      state->addressed ? (sockaddr *)&state->address : nullptr,
                                      state->addressed ? sizeof state->address : 0);
                if (sent < 0) return -net::socket_errno();
                state->sent += sent;
                if (state->data.empty()) break;
            }
            return 0;
        };
        auto finish = [state](int32_t result) {
            if (state->sent || result == 0) return (int32_t)state->sent;
            return guest_result(result);
        };
        int32_t result = attempt();
        bool done = result != -EAGAIN || state->sent == state->data.size();
        if (done || socket->nonblocking || (flags & kMsgDontWait)) return finish(result);
        return run_blocking(
            session.waits,
            [socket, attempt] {
                for (;;) {
                    if (wait_ready(*socket, POLLOUT, -1) < 0) return kWaitAborted;
                    int32_t result = attempt();
                    if (result != -EAGAIN) return result;
                }
            },
            finish);
    }

    int32_t select(Session &session, uint32_t block, uint32_t answer) {
        int32_t count = std::clamp<int32_t>((int32_t)ld32(block), 0, kSocketCount);
        struct Wanted {
            std::vector<pollfd> polls;
            std::vector<std::shared_ptr<net::HostSocket>> sockets;
            std::vector<int32_t> fds;
            uint32_t sets[3] = {};
        };
        auto wanted = std::make_shared<Wanted>();
        uint32_t masks[3];
        for (int set = 0; set < 3; set++) masks[set] = ld32(block + kSelectSets + 4 * set);
        for (int32_t fd = 0; fd < count; fd++) {
            short events = (masks[0] >> fd & 1 ? POLLIN : 0) | (masks[1] >> fd & 1 ? POLLOUT : 0) |
                           (masks[2] >> fd & 1 ? POLLPRI : 0);
            if (!events) continue;
            auto socket = find(session, fd);
            if (!socket) return failure(kBadFd);
            pollfd entry{};
            entry.fd = socket->fd;
            entry.events = events;
            wanted->polls.push_back(entry);
            wanted->sockets.push_back(socket);
            wanted->fds.push_back(fd);
        }
        int timeout = -1;
        if (ld32(block + kSelectHasTimeout)) {
            int64_t ms = (int64_t)(int32_t)ld32(block + kSelectTimeout) * 1000 +
                         ((int32_t)ld32(block + kSelectTimeout + 4) + 999) / 1000;
            timeout = (int)std::clamp<int64_t>(ms, 0, INT32_MAX);
        }
        // Polls once; the result is the number of set bits, as BSD's select counts.
        auto attempt = [wanted](int wait_ms) {
            int ready = net::poll(wanted->polls.data(), wanted->polls.size(), wait_ms);
            if (ready < 0) return net::socket_errno() == EINTR ? 0 : -net::socket_errno();
            int32_t total = 0;
            for (uint32_t &set : wanted->sets) set = 0;
            for (size_t i = 0; i < wanted->polls.size(); i++) {
                short got = wanted->polls[i].revents, asked = wanted->polls[i].events;
                // An error or hangup makes a socket readable and writable, so the guest sees it.
                if (got & (POLLERR | POLLHUP | POLLNVAL)) got |= POLLIN | POLLOUT;
                const short kinds[3] = {POLLIN, POLLOUT, POLLPRI};
                for (int set = 0; set < 3; set++) {
                    if (!(got & asked & kinds[set])) continue;
                    wanted->sets[set] |= 1u << wanted->fds[i];
                    total++;
                }
            }
            return total;
        };
        auto finish = [wanted, answer](int32_t result) {
            if (result < 0) return guest_result(result);
            for (int set = 0; set < 3; set++) st32(answer + kSelectSets + 4 * set, wanted->sets[set]);
            return result;
        };
        int32_t result = attempt(0);
        if (result != 0 || timeout == 0) return finish(result);
        return run_blocking(
            session.waits,
            [wanted, attempt, timeout] {
                auto start = std::chrono::steady_clock::now();
                for (;;) {
                    int slice = 100;
                    if (timeout >= 0) {
                        auto spent = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - start)
                                         .count();
                        if (spent >= timeout) return 0;
                        slice = std::min<int>(slice, timeout - spent);
                    }
                    int32_t result = attempt(slice);
                    if (result != 0) return result;
                    for (auto &socket : wanted->sockets)
                        if (socket->closed) return kWaitAborted;
                }
            },
            finish);
    }

    // The value of an option as the guest passes it: a big-endian int, or a single byte.
    static int option_value(uint32_t address, uint32_t length) {
        if (length >= 4) return (int)ld32(address);
        return length ? ld8(address) : 0;
    }

    int32_t setsockopt(Session &session, const ios::Ioctlv &request) {
        if (request.in.size() < 2 || request.in[1].len < kSetOptFd + 12) return failure(kInval);
        uint32_t block = request.in[1].addr, value_address = request.in[0].addr, length = request.in[0].len;
        auto socket = find(session, ld32(block + kSetOptFd));
        if (!socket) return failure(kBadFd);
        int32_t level = (int32_t)ld32(block + kSetOptFd + 4), name = (int32_t)ld32(block + kSetOptFd + 8);
        int value = option_value(value_address, length);
        auto set_int = [&](int host_level, int host_name) {
            return guest_result(
                host_result(::setsockopt(socket->fd, host_level, host_name, (const char *)&value, sizeof value)));
        };
        if (level == kSolSocket) {
            switch (name) {
            case kSoNbio: socket->nonblocking = true; return 0;
            case kSoBio: socket->nonblocking = false; return 0;
            case kSoNonblock: socket->nonblocking = value != 0; return 0;
            case kSoReuseAddr:
                socket->shares_port |= value != 0;
                return set_int(SOL_SOCKET, SO_REUSEADDR);
            case kSoKeepAlive: return set_int(SOL_SOCKET, SO_KEEPALIVE);
            case kSoDontRoute: return set_int(SOL_SOCKET, SO_DONTROUTE);
            case kSoBroadcast: return set_int(SOL_SOCKET, SO_BROADCAST);
            case kSoOobInline: return set_int(SOL_SOCKET, SO_OOBINLINE);
            case kSoSndBuf: return set_int(SOL_SOCKET, SO_SNDBUF);
            case kSoRcvBuf: return set_int(SOL_SOCKET, SO_RCVBUF);
            case kSoRcvLowat: return set_int(SOL_SOCKET, SO_RCVLOWAT);
            case kSoLinger: {
                if (length < 8) return failure(kInval);
                const linger option = net::linger_option(ld32(value_address), ld32(value_address + 4));
                return guest_result(
                    host_result(::setsockopt(socket->fd, SOL_SOCKET, SO_LINGER, (const char *)&option, sizeof option)));
            }
            // The host's TCP stack chooses these itself.
            case kSoSndLowat:
            case kSoTcpSack:
            case kSoWinScale:
            case kSoNoSlowStart:
            case kSoRusrBuf: return 0;
            }
        } else if (level == kProtoTcp) {
            switch (name) {
            case kTcpNoDelay: return set_int(IPPROTO_TCP, TCP_NODELAY);
            case kTcpMaxSeg: return set_int(IPPROTO_TCP, TCP_MAXSEG);
            case kTcpAckDelayTime:
            case kTcpNoAckDelay: return 0;
            }
        } else if (level == kProtoIp) {
            switch (name) {
            case kIpTos: return set_int(IPPROTO_IP, IP_TOS);
            case kIpTtl: return set_int(IPPROTO_IP, IP_TTL);
            case kIpMulticastTtl: return set_int(IPPROTO_IP, IP_MULTICAST_TTL);
            case kIpMulticastLoop: return set_int(IPPROTO_IP, IP_MULTICAST_LOOP);
            case kIpMulticastIf:
            case kIpAddMembership:
            case kIpDropMembership: {
                if (name == kIpAddMembership && !net::online()) return failure(kNetUnreach);
                // in_addr and ip_mreq hold addresses in network order, as the guest's do.
                int host_name = name == kIpMulticastIf     ? IP_MULTICAST_IF
                                : name == kIpAddMembership ? IP_ADD_MEMBERSHIP
                                                           : IP_DROP_MEMBERSHIP;
                return guest_result(
                    host_result(::setsockopt(socket->fd, IPPROTO_IP, host_name, (const char *)host(value_address), length)));
            }
            }
        }
        report("setsockopt option", (uint32_t)level << 24 ^ name);
        return 0;
    }

    int32_t getsockopt(Session &session, const ios::Ioctlv &request) {
        if (request.in.empty() || request.in[0].len < kGetOptFd + 12 || request.out.size() < 2 ||
            request.out[1].len < 4)
            return failure(kInval);
        uint32_t block = request.in[0].addr;
        auto socket = find(session, ld32(block + kGetOptFd));
        if (!socket) return failure(kBadFd);
        int32_t level = (int32_t)ld32(block + kGetOptFd + 4), name = (int32_t)ld32(block + kGetOptFd + 8);
        const ios::Buffer &value_buffer = request.out[0];
        auto answer = [&](uint32_t value) {
            if (value_buffer.len < 4) return failure(kInval);
            st32(value_buffer.addr, value);
            st32(request.out[1].addr, 4);
            return 0;
        };
        auto get_int = [&](int host_level, int host_name) {
            int value = 0;
            socklen_t size = sizeof value;
            if (::getsockopt(socket->fd, host_level, host_name, (char *)&value, &size) < 0)
                return failure(error_for(net::socket_errno()));
            return answer(value);
        };
        if (level == kSolSocket) {
            switch (name) {
            case kSoError: {
                int error = 0;
                socklen_t size = sizeof error;
                ::getsockopt(socket->fd, SOL_SOCKET, SO_ERROR, (char *)&error, &size);
                return answer(error ? error_for(net::errno_of(error)) : 0);
            }
            case kSoType: return answer(socket->type);
            case kSoNonblock: return answer(socket->nonblocking);
            case kSoRxData:
            case kSoTxData: return answer(net::queued_bytes(socket->fd, name == kSoRxData));
            case kSoMyAddr: {
                sockaddr_in address{};
                socklen_t size = sizeof address;
                getsockname(socket->fd, (sockaddr *)&address, &size);
                return answer(ntohl(address.sin_addr.s_addr));
            }
            case kSoLinger: {
                linger option{};
                socklen_t size = sizeof option;
                if (value_buffer.len < 8) return failure(kInval);
                ::getsockopt(socket->fd, SOL_SOCKET, SO_LINGER, (char *)&option, &size);
                st32(value_buffer.addr, option.l_onoff);
                st32(value_buffer.addr + 4, option.l_linger);
                st32(request.out[1].addr, 8);
                return 0;
            }
            case kSoReuseAddr: return get_int(SOL_SOCKET, SO_REUSEADDR);
            case kSoKeepAlive: return get_int(SOL_SOCKET, SO_KEEPALIVE);
            case kSoDontRoute: return get_int(SOL_SOCKET, SO_DONTROUTE);
            case kSoBroadcast: return get_int(SOL_SOCKET, SO_BROADCAST);
            case kSoOobInline: return get_int(SOL_SOCKET, SO_OOBINLINE);
            case kSoSndBuf: return get_int(SOL_SOCKET, SO_SNDBUF);
            case kSoRcvBuf: return get_int(SOL_SOCKET, SO_RCVBUF);
            case kSoSndLowat: return get_int(SOL_SOCKET, SO_SNDLOWAT);
            case kSoRcvLowat: return get_int(SOL_SOCKET, SO_RCVLOWAT);
            case kSoHopCount: return get_int(IPPROTO_IP, IP_TTL);
            case kSoMaxMsg: return get_int(IPPROTO_TCP, TCP_MAXSEG);
            }
        } else if (level == kProtoTcp) {
            switch (name) {
            case kTcpNoDelay: return get_int(IPPROTO_TCP, TCP_NODELAY);
            case kTcpMaxSeg: return get_int(IPPROTO_TCP, TCP_MAXSEG);
            }
        } else if (level == kProtoIp) {
            switch (name) {
            case kIpTos: return get_int(IPPROTO_IP, IP_TOS);
            case kIpTtl: return get_int(IPPROTO_IP, IP_TTL);
            case kIpMulticastTtl: return get_int(IPPROTO_IP, IP_MULTICAST_TTL);
            case kIpMulticastLoop: return get_int(IPPROTO_IP, IP_MULTICAST_LOOP);
            }
        }
        report("getsockopt option", (uint32_t)level << 24 ^ name);
        return failure(kNoProtoOpt);
    }

    int32_t dns_query(Session &session, const ios::Ioctlv &request) {
        if (request.in.empty() || request.out.empty() || request.in[0].len < kDnsRequestSize ||
            request.out[0].len < kDnsAnswerSize)
            return failure(kInval);
        uint32_t block = request.in[0].addr, answer = request.out[0].addr;
        memset(host(answer), 0, kDnsAnswerSize);
        if (ld8(block + kDnsQueryType) != kDnsQueryAddress) {
            report("DNS query type", ld8(block + kDnsQueryType));
            return failure(kInval);
        }
        std::string name = guest_text(host<char>(block), kDnsQueryType);
        struct Found {
            std::vector<uint32_t> addresses;
            std::string canonical;
        };
        auto found = std::make_shared<Found>();
        return run_blocking(
            session.waits,
            [name, found] {
                addrinfo hints{}, *list = nullptr;
                hints.ai_family = AF_INET;
                hints.ai_socktype = SOCK_STREAM;
                hints.ai_flags = AI_CANONNAME;
                int error = getaddrinfo(name.c_str(), nullptr, &hints, &list);
                if (error) {
                    if (g_log) log_line("socket: DNS %s: %s", name.c_str(), gai_strerror(error));
                    return -EHOSTUNREACH;
                }
                found->canonical = list->ai_canonname ? list->ai_canonname : name;
                for (addrinfo *entry = list; entry && found->addresses.size() < kDnsMaxAddresses;
                     entry = entry->ai_next) {
                    uint32_t address = ((sockaddr_in *)entry->ai_addr)->sin_addr.s_addr;
                    if (std::find(found->addresses.begin(), found->addresses.end(), address) == found->addresses.end())
                        found->addresses.push_back(address);
                }
                freeaddrinfo(list);
                if (g_log) log_line("socket: DNS %s: %zu addresses", name.c_str(), found->addresses.size());
                return 0;
            },
            [found, answer](int32_t result) {
                if (result < 0) return failure(kGeneric);
                st32(answer + kDnsCount, found->addresses.size());
                for (size_t i = 0; i < found->addresses.size(); i++)
                    memcpy(host(answer + kDnsAddresses + 4 * i), &found->addresses[i], 4);
                size_t name_size = std::min<size_t>(found->canonical.size(), kDnsNameSize - 1);
                memcpy(host(answer + kDnsName), found->canonical.data(), name_size);
                st32(answer + kDnsHostName, answer + kDnsName);
                st32(answer + kDnsHostAliases, answer + kDnsAliases);
                st32(answer + kDnsHostType, kAfInet);
                st32(answer + kDnsHostLength, 4);
                st8(answer + kDnsAnswerType, kDnsQueryAddress);
                st32(answer + kDnsBase, answer);
                return 0;
            });
    }

    // Offline, what would reach another host fails, as on a console without a connection, and so does
    // listening, so nothing connects in. send fails too: on an unbound socket the host would pick a
    // port on every interface first. Sockets, bind, their options and NET's settings still work.
    static bool needs_network(uint32_t command) {
        return command == kConnect || command == kSend || command == kSendTo || command == kDnsQuery ||
               command == kListen;
    }

    int32_t offline(uint32_t command) {
        if (reported.insert(command | 0x80000000u).second) log_line("socket: command 0x%x fails, as offline", command);
        return failure(kNetUnreach);
    }

public:
    int32_t open(const char *, uint32_t) override {
        int32_t fd = g_next_session++;
        g_sessions[fd].process = tls_process;
        return fd;
    }

    int32_t close(int32_t fd) override {
        Session *found = session(fd);
        if (!found) return ios::kInvalid;
        for (uint32_t socket = 0; socket < (uint32_t)kSocketCount; socket++) close_socket(*found, socket);
        // A process that ends drops its requests; it waits on none of them.
        std::map<uint64_t, ios::Request> kept = std::move(found->waits->kept);
        found->waits->kept.clear();
        if (!current_process().exiting)
            for (const auto &[id, request] : kept) ios::answer(request, failure(kAborted));
        g_sessions.erase(fd);
        return ios::kOk;
    }

    int32_t ioctl(int32_t fd, const ios::Ioctl &request) override {
        Session *found = session(fd);
        if (!found) return ios::kInvalid;
        if (!net::online() && needs_network(request.cmd)) return offline(request.cmd);
        Session &session = *found;
        uint32_t in = request.in.addr, out = request.out.len ? request.out.addr : in;
        auto needs = [&](uint32_t size) { return request.in.len >= size; };
        // Whether the block the answer goes to holds `size` bytes of it.
        auto answers = [&](uint32_t size) { return !request.out.len || request.out.len >= size; };
        if (g_log && request.cmd != kSelect) log_line("socket: command 0x%x", request.cmd);
        switch (request.cmd) {
        case kSocket:
            if (!needs(12)) return failure(kInval);
            return create(session, (int32_t)ld32(in), (int32_t)ld32(in + 4), (int32_t)ld32(in + 8));
        case kClose: {
            if (!needs(4)) return failure(kInval);
            uint32_t socket = ld32(in);
            if (!find(session, socket)) return failure(kBadFd);
            close_socket(session, socket);
            return 0;
        }
        case kCloseAll:
            for (uint32_t socket = 0; socket < (uint32_t)kSocketCount; socket++) close_socket(session, socket);
            return 0;
        case kConnect: return needs(kAddressRequestSize) ? connect(session, in) : failure(kInval);
        case kAccept:
            return needs(kAddressRequestSize) && answers(kAddressRequestSize) ? accept(session, fd, in, out)
                                                                              : failure(kInval);
        case kBind: return needs(kAddressRequestSize) ? bind(session, in) : failure(kInval);
        case kGetPeerName:
        case kGetSockName:
            return needs(kAddressRequestSize) && answers(kAddressRequestSize)
                       ? name(session, in, out, request.cmd == kGetPeerName)
                       : failure(kInval);
        case kListen: {
            if (!needs(8)) return failure(kInval);
            auto socket = find(session, ld32(in));
            if (!socket) return failure(kBadFd);
            return guest_result(host_result(::listen(socket->fd, (int)ld32(in + 4))));
        }
        case kShutdown: {
            if (!needs(8)) return failure(kInval);
            auto socket = find(session, ld32(in));
            if (!socket) return failure(kBadFd);
            return guest_result(host_result(::shutdown(socket->fd, (int)ld32(in + 4))));
        }
        // select's answer is the three masks.
        case kSelect:
            return needs(kSelectSize) && answers(kSelectTimeout) ? select(session, in, out) : failure(kInval);
        // No proxy: the configuration reads as zeros.
        case kGetProxyConfig:
            if (request.out.addr) memset(host(request.out.addr), 0, request.out.len);
            return 0;
        // The library's own options (setsocklibopt) change nothing on the host.
        case kGetLibOpt:
        case kSetLibOpt:
        case kClearResolverCache: return 0;
        }
        report("command", request.cmd);
        return ios::kInvalid;
    }

    int32_t ioctlv(int32_t fd, const ios::Ioctlv &request) override {
        Session *found = session(fd);
        if (!found) return ios::kInvalid;
        if (!net::online() && needs_network(request.cmd)) return offline(request.cmd);
        if (g_log) log_line("socket: command 0x%x", request.cmd);
        switch (request.cmd) {
        case kRecv:
        case kRecvFrom: return receive(*found, request);
        case kSend: return transmit(*found, request, false);
        case kSendTo: return transmit(*found, request, true);
        case kSetSockOpt: return setsockopt(*found, request);
        case kGetSockOpt: return getsockopt(*found, request);
        case kDnsQuery: return dns_query(*found, request);
        }
        report("command", request.cmd);
        return ios::kInvalid;
    }
};

const ios::Registration g_socket("/dev/socket", std::make_unique<Socket>());

#ifdef _WIN32
// Before the first socket or name lookup.
const int g_winsock = [] {
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data);
}();

uint32_t ipv4(const SOCKET_ADDRESS &address) { return ntohl(((sockaddr_in *)address.lpSockaddr)->sin_addr.s_addr); }

// The adapters and their IPv4 addresses, held in `buffer`; null if they cannot be read.
IP_ADAPTER_ADDRESSES *list_adapters(std::vector<uint8_t> &buffer) {
    ULONG size = 16 << 10, status;
    do {
        buffer.resize(size);
        status = GetAdaptersAddresses(AF_INET, GAA_FLAG_INCLUDE_GATEWAYS | GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST,
                                      nullptr, (IP_ADAPTER_ADDRESSES *)buffer.data(), &size);
    } while (status == ERROR_BUFFER_OVERFLOW);
    return status == NO_ERROR ? (IP_ADAPTER_ADDRESSES *)buffer.data() : nullptr;
}

bool read_host_addresses(AddressRanges &ranges) {
    std::vector<uint8_t> buffer;
    auto *list = list_adapters(buffer);
    if (!list) return false;
    for (auto *adapter = list; adapter; adapter = adapter->Next)
        for (auto *unicast = adapter->FirstUnicastAddress; unicast; unicast = unicast->Next)
            add_host_addresses(ranges, ipv4(unicast->Address),
                               unicast->OnLinkPrefixLength ? ~0u << (32 - unicast->OnLinkPrefixLength) : 0,
                               adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK);
    return true;
}

// The first adapter that is up with an IPv4 address, preferring one with a default gateway, and its
// nameservers.
void read_adapters(net::Interface &result) {
    std::vector<uint8_t> buffer;
    for (auto *adapter = list_adapters(buffer); adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp || adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK ||
            !adapter->FirstUnicastAddress)
            continue;
        bool preferred = adapter->FirstGatewayAddress != nullptr;
        if (result.address && !preferred) continue;
        const IP_ADAPTER_UNICAST_ADDRESS *unicast = adapter->FirstUnicastAddress;
        result.address = ipv4(unicast->Address);
        result.netmask = unicast->OnLinkPrefixLength ? ~0u << (32 - unicast->OnLinkPrefixLength) : 0;
        result.gateway = preferred ? ipv4(adapter->FirstGatewayAddress->Address) : 0;
        size_t count = 0;
        result.dns[0] = result.dns[1] = 0;
        for (auto *dns = adapter->FirstDnsServerAddress; dns && count < 2; dns = dns->Next)
            result.dns[count++] = ipv4(dns->Address);
        if (preferred) break;
    }
}
#else
bool read_host_addresses(AddressRanges &ranges) {
    ifaddrs *list = nullptr;
    if (getifaddrs(&list) != 0) return false;
    auto ipv4 = [](const sockaddr *address) { return ntohl(((const sockaddr_in *)address)->sin_addr.s_addr); };
    for (ifaddrs *entry = list; entry; entry = entry->ifa_next) {
        if (!entry->ifa_addr || entry->ifa_addr->sa_family != AF_INET) continue;
        add_host_addresses(ranges, ipv4(entry->ifa_addr), entry->ifa_netmask ? ipv4(entry->ifa_netmask) : ~0u,
                           entry->ifa_flags & IFF_LOOPBACK);
        if (entry->ifa_flags & IFF_BROADCAST && entry->ifa_broadaddr) {
            const uint32_t broadcast = ipv4(entry->ifa_broadaddr);
            ranges.push_back({broadcast, broadcast});
        }
    }
    freeifaddrs(list);
    return true;
}

// The first IPv4 nameservers of the host's resolver configuration.
void read_nameservers(uint32_t (&dns)[2]) {
    std::ifstream file("/etc/resolv.conf");
    std::string line;
    size_t count = 0;
    while (count < 2 && std::getline(file, line)) {
        std::istringstream words(line);
        std::string key, value;
        in_addr address;
        if (words >> key >> value && key == "nameserver" && inet_pton(AF_INET, value.c_str(), &address) == 1)
            dns[count++] = ntohl(address.s_addr);
    }
}

// The default route's interface and gateway, from the kernel's routing table.
std::string default_route(uint32_t &gateway) {
    std::ifstream file("/proc/net/route");
    std::string line, name;
    std::getline(file, line);
    while (std::getline(file, line)) {
        std::istringstream fields(line);
        std::string destination, via;
        if (!(fields >> name >> destination >> via) || destination != "00000000") continue;
        // The kernel prints addresses as the hexadecimal of their in-memory (network order) bytes.
        gateway = ntohl((uint32_t)strtoul(via.c_str(), nullptr, 16));
        return name;
    }
    return {};
}
#endif

} // namespace

namespace net {

bool online() {
    static const bool value = [] {
        const char *setting = getenv("RECOMP_NETWORK");
        return !setting || strcmp(setting, "0") != 0;
    }();
    return value;
}

const Interface &host_interface() {
    static const Interface found = [] {
        Interface result;
#ifdef _WIN32
        read_adapters(result);
#else
        std::string route = default_route(result.gateway);
        ifaddrs *list = nullptr;
        if (getifaddrs(&list) == 0) {
            for (ifaddrs *entry = list; entry; entry = entry->ifa_next) {
                if (!entry->ifa_addr || entry->ifa_addr->sa_family != AF_INET || (entry->ifa_flags & IFF_LOOPBACK) ||
                    !(entry->ifa_flags & IFF_UP))
                    continue;
                bool preferred = route == entry->ifa_name;
                if (result.address && !preferred) continue;
                result.address = ntohl(((sockaddr_in *)entry->ifa_addr)->sin_addr.s_addr);
                result.netmask = entry->ifa_netmask ? ntohl(((sockaddr_in *)entry->ifa_netmask)->sin_addr.s_addr) : 0;
                if (preferred) break;
            }
            freeifaddrs(list);
        }
        read_nameservers(result.dns);
#endif
        return result;
    }();
    return found;
}

bool connected() { return online() && host_interface().address; }

HostSocket::~HostSocket() {
    if (fd >= 0) net::close_socket(fd);
}

std::shared_ptr<HostSocket> process_socket(int32_t fd) {
    if (fd < 0 || fd >= kSocketCount) return nullptr;
    // The newest session of the process, as a process opens /dev/socket once.
    for (auto it = g_sessions.rbegin(); it != g_sessions.rend(); ++it)
        if (it->second.process == tls_process) return it->second.sockets[fd];
    return nullptr;
}

} // namespace net
