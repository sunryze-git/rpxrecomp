// Host test of /dev/socket and /dev/nsec/nssl over loopback: the requests nsysnet builds, sent through
// the IOS layer to a host peer, with stand-ins for the rest of the runtime. Also /dev/net/ifmgr/ncl and
// the connection profiles. `net_test offline` checks the devices with RECOMP_NETWORK=0,
// `net_test default` without it, and `net_test policy` which destinations they refuse by default.
#include "check.h"
#include "fs.h"
#include "ios.h"
#include "net.h"
#include "process_stubs.h"
#include "ucdb.h"
#include <arpa/inet.h>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

// The parts of the runtime the devices use.
namespace {
std::map<std::string, ppc_func_t *> g_functions;
std::mutex g_lock;
std::condition_variable_any g_wake;
thread_local bool tls_locked = false;

struct GuestCall {
    uint32_t function, args[2];
};
std::mutex g_calls_lock;
std::condition_variable g_calls_changed;
std::vector<GuestCall> g_calls;

std::string g_vol;
std::string g_logged; // every line logged, formats only
} // namespace

__thread Process *tls_process;
__thread uint8_t *ppc_mem;
thread_local const char *tls_host_function;

HleFunction::HleFunction(const char *name, ppc_func_t *fn) { g_functions[name] = fn; }
void log_line(const char *format, ...) {
    g_logged += format;
    g_logged += '\n';
    if (!getenv("NET_TEST_LOG")) return;
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
}
namespace kernel {
void complete_ipc(uint32_t, uint32_t) {}
} // namespace kernel
void sched_enter() {
    g_lock.lock();
    tls_locked = true;
}
void sched_leave() {
    tls_locked = false;
    g_lock.unlock();
}
bool sched_unlock_raw() {
    if (!tls_locked) return false;
    sched_leave();
    return true;
}
void sched_relock_raw(bool was_locked) {
    if (was_locked) sched_enter();
}
void sched_wait(const void *) { g_wake.wait(g_lock); }
void sched_notify(const void *) { g_wake.notify_all(); }
void fatal(const char *format, ...) { throw std::runtime_error(format); }
void start_system_thread(const char *, void (*body)(PPCContext *), int, uint32_t) {
    std::thread([body, process = tls_process] {
        ProcessScope scope(process);
        PPCContext context{};
        body(&context);
    }).detach();
}
uint32_t guest_call(PPCContext *, uint32_t function, uint32_t a0, uint32_t a1, uint32_t, uint32_t) {
    std::lock_guard lock(g_calls_lock);
    g_calls.push_back({function, {a0, a1}});
    g_calls_changed.notify_all();
    return 0;
}
Nand &nand() {
    static std::unique_ptr<Nand> instance = Nand::vol(g_vol);
    return *instance;
}
UcDb &ucdb() {
    static UcDb instance(g_vol + "/slc");
    return instance;
}

namespace {

int32_t call(const char *name, std::initializer_list<uint32_t> args) {
    PPCContext c{};
    int reg = 3;
    for (uint32_t arg : args) c.r[reg++] = arg;
    g_functions.at(name)(&c);
    return (int32_t)c.r[3];
}

// Guest memory: names, request blocks, vector arrays and data.
constexpr uint32_t kName = 0x10000000, kBlock = 0x10000100, kAnswer = 0x10000200, kVectors = 0x10000400,
                   kData = 0x10001000, kData2 = 0x10002000, kDns = 0x10003000, kCert = 0x10004000;

constexpr int32_t socket_error(uint32_t code) { return (int32_t)(0xFFF50000u | code); }
constexpr int32_t kWouldBlock = socket_error(6), kAborted = socket_error(50), kBadFd = socket_error(49),
                  kNetUnreach = socket_error(30);
constexpr int32_t kNsslWantRead = -0x280007, kNsslWantWrite = -0x280008, kNsslHandshakeError = -0x28000e;

int32_t open_device(const char *path) {
    memcpy(host(kName), path, strlen(path) + 1);
    return call("IOS_Open", {kName, 0});
}

void put_words(uint32_t address, std::initializer_list<uint32_t> words) {
    for (uint32_t word : words) {
        st32(address, word);
        address += 4;
    }
}

int32_t ioctl(int32_t handle, uint32_t command, uint32_t in, uint32_t in_size, uint32_t out = 0,
              uint32_t out_size = 0) {
    return call("IOS_Ioctl", {(uint32_t)handle, command, in, in_size, out, out_size});
}

struct Vector {
    uint32_t addr, len;
};
void put_vectors(std::initializer_list<Vector> vectors) {
    uint32_t entry = kVectors;
    for (const Vector &vector : vectors) {
        put_words(entry, {vector.addr, vector.len, vector.addr});
        entry += 12;
    }
}
int32_t ioctlv(int32_t handle, uint32_t command, uint32_t in_count, uint32_t out_count) {
    return call("IOS_Ioctlv", {(uint32_t)handle, command, in_count, out_count, kVectors});
}

void put_address(uint32_t address, uint16_t port, uint32_t ip = INADDR_LOOPBACK) {
    memset(host(address), 0, 16);
    st16(address, 2);
    uint16_t net_port = htons(port);
    uint32_t net_ip = htonl(ip);
    memcpy(host(address + 2), &net_port, 2);
    memcpy(host(address + 4), &net_ip, 4);
}
uint16_t guest_port(uint32_t address) {
    uint16_t port;
    memcpy(&port, host(address + 2), 2);
    return ntohs(port);
}

int32_t guest_socket(int32_t handle, uint32_t type) {
    put_words(kBlock, {2, type, 0});
    return ioctl(handle, 0x11, kBlock, 0xC);
}
int32_t guest_bind(int32_t handle, int32_t fd, uint16_t port, uint32_t ip = INADDR_LOOPBACK) {
    put_words(kBlock, {(uint32_t)fd});
    put_address(kBlock + 4, port, ip);
    st32(kBlock + 0x14, 16);
    return ioctl(handle, 0x02, kBlock, 0x18);
}
int32_t guest_listen(int32_t handle, int32_t fd) {
    put_words(kBlock, {(uint32_t)fd, 4});
    return ioctl(handle, 0x0A, kBlock, 8);
}
int32_t guest_sendto(int32_t handle, int32_t fd, uint16_t port, uint32_t ip = INADDR_LOOPBACK) {
    memcpy(host(kData2), "ping", 4);
    put_words(kBlock, {(uint32_t)fd, 0});
    put_address(kBlock + 8, port, ip);
    st32(kBlock + 0x18, 16);
    put_vectors({{kBlock, 0x1C}, {kData2, 4}, {0, 0}, {0, 0}});
    return ioctlv(handle, 0x0F, 4, 0);
}
uint16_t guest_bound_port(int32_t handle, int32_t fd) {
    put_words(kBlock, {(uint32_t)fd});
    CHECK(ioctl(handle, 0x07, kBlock, 0x18, kAnswer, 0x18) == 0);
    return guest_port(kAnswer + 4);
}
int32_t guest_connect(int32_t handle, int32_t fd, uint16_t port, uint32_t ip = INADDR_LOOPBACK) {
    put_words(kBlock, {(uint32_t)fd});
    put_address(kBlock + 4, port, ip);
    st32(kBlock + 0x14, 16);
    return ioctl(handle, 0x04, kBlock, 0x18);
}
int32_t guest_close(int32_t handle, int32_t fd) {
    put_words(kBlock, {(uint32_t)fd});
    return ioctl(handle, 0x03, kBlock, 4);
}
// recv: {fd, flags}, then three output vectors that split the buffer.
void put_recv(int32_t fd, uint32_t flags, uint32_t size) {
    put_words(kBlock, {(uint32_t)fd, flags});
    put_vectors({{kBlock, 8}, {kData, 3}, {kData + 3, size - 3}, {kData + size, 0}});
}
int32_t guest_recv(int32_t handle, int32_t fd, uint32_t flags, uint32_t size) {
    memset(host(kData), 0, size);
    put_recv(fd, flags, size);
    return ioctlv(handle, 0x0C, 1, 3);
}
int32_t guest_send(int32_t handle, int32_t fd, const char *text) {
    size_t size = strlen(text);
    memcpy(host(kData2), text, size);
    put_words(kBlock, {(uint32_t)fd, 0});
    put_vectors({{kBlock, 8}, {kData2, 2}, {kData2 + 2, (uint32_t)size - 2}, {0, 0}});
    return ioctlv(handle, 0x0E, 4, 0);
}
int32_t guest_setopt(int32_t handle, int32_t fd, int32_t level, uint32_t name, uint32_t value) {
    st32(kData2, value);
    put_words(kBlock + 0x18, {(uint32_t)fd, (uint32_t)level, name});
    put_vectors({{kData2, 4}, {kBlock, 0x24}});
    return ioctlv(handle, 0x09, 2, 0);
}
int32_t guest_getopt(int32_t handle, int32_t fd, int32_t level, uint32_t name, uint32_t &value) {
    put_words(kBlock + 0x24, {(uint32_t)fd, (uint32_t)level, name});
    st32(kData2, 0xFFFFFFFF);
    st32(kData2 + 0x10, 4);
    put_vectors({{kBlock, 0x30}, {kData2, 4}, {kData2 + 0x10, 4}});
    int32_t result = ioctlv(handle, 0x08, 1, 2);
    value = ld32(kData2);
    return result;
}
// select over read masks; timeout_ms < 0 waits with no limit.
int32_t guest_select(int32_t handle, uint32_t read_mask, int timeout_ms, uint32_t &ready) {
    put_words(kBlock, {32, read_mask, 0, 0, (uint32_t)std::max(timeout_ms, 0) / 1000,
                       (uint32_t)std::max(timeout_ms, 0) % 1000 * 1000, timeout_ms >= 0});
    int32_t result = ioctl(handle, 0x27, kBlock, 0x1C, kBlock, 0x1C);
    ready = ld32(kBlock + 4);
    return result;
}

// A host TCP listener on a free loopback port.
int host_listener(uint16_t &port) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(fd, (sockaddr *)&address, sizeof address);
    listen(fd, 4);
    socklen_t length = sizeof address;
    getsockname(fd, (sockaddr *)&address, &length);
    port = ntohs(address.sin_port);
    return fd;
}

bool wait_for_calls(size_t count) {
    std::unique_lock lock(g_calls_lock);
    return g_calls_changed.wait_for(lock, std::chrono::seconds(5), [&] { return g_calls.size() >= count; });
}

void test_tcp(int32_t handle) {
    uint16_t port;
    int listener = host_listener(port);
    int32_t fd = guest_socket(handle, 1);
    CHECK(fd == 1);
    CHECK(guest_connect(handle, fd, port) == 0);
    int peer = accept(listener, nullptr, nullptr);
    CHECK(peer >= 0);

    // getsockname answers in the output block.
    const uint16_t local = guest_bound_port(handle, fd);
    CHECK(ld16(kAnswer + 4) == 2 && local != 0 && ld32(kAnswer + 0x14) == 16);
    put_words(kBlock, {(uint32_t)fd});
    CHECK(ioctl(handle, 0x06, kBlock, 0x18, kAnswer, 0x18) == 0);
    CHECK(guest_port(kAnswer + 4) == port);

    // Data crosses the split vectors both ways.
    CHECK(write(peer, "hello", 5) == 5);
    CHECK(guest_recv(handle, fd, 0, 16) == 5);
    CHECK(memcmp(host(kData), "hello", 5) == 0);
    CHECK(guest_send(handle, fd, "world!") == 6);
    char text[16] = {};
    CHECK(read(peer, text, sizeof text) == 6 && memcmp(text, "world!", 6) == 0);

    // select: nothing to read at once, then the peer's data within the timeout.
    uint32_t ready = 0;
    CHECK(guest_select(handle, 1u << fd, 0, ready) == 0 && ready == 0);
    std::thread later([peer] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(write(peer, "x", 1) == 1);
    });
    CHECK(guest_select(handle, 1u << fd, 2000, ready) == 1 && ready == 1u << fd);
    later.join();
    CHECK(guest_recv(handle, fd, 0, 16) == 1);
    // A descriptor that is not open is BadFd.
    CHECK(guest_select(handle, 1u << 9, 0, ready) == kBadFd);

    // Options: the type, no pending error, then non-blocking receive.
    uint32_t value = 0;
    CHECK(guest_getopt(handle, fd, -1, 0x1008, value) == 0 && value == 1);
    CHECK(guest_getopt(handle, fd, -1, 0x1007, value) == 0 && value == 0);
    CHECK(guest_setopt(handle, fd, 6, 0x2004, 1) == 0);
    CHECK(guest_getopt(handle, fd, 6, 0x2004, value) == 0 && value != 0);
    CHECK(guest_setopt(handle, fd, -1, 0x1014, 0) == 0);
    CHECK(guest_recv(handle, fd, 0, 16) == kWouldBlock);
    CHECK(guest_setopt(handle, fd, -1, 0x1015, 0) == 0);
    // MSG_DONTWAIT on a blocking socket.
    CHECK(guest_recv(handle, fd, 0x20, 16) == kWouldBlock);

    // A blocking receive, asked asynchronously, is kept and answered when data arrives.
    size_t delivered = g_calls.size();
    memset(host(kData), 0, 16);
    put_recv(fd, 0, 16);
    CHECK(call("IOS_IoctlvAsync", {(uint32_t)handle, 0x0C, 1, 3, kVectors, 0xCB000001, 0x1111}) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(g_calls.size() == delivered);
    CHECK(write(peer, "late", 4) == 4);
    CHECK(wait_for_calls(delivered + 1));
    CHECK(g_calls[delivered].function == 0xCB000001 && g_calls[delivered].args[0] == 4 &&
          g_calls[delivered].args[1] == 0x1111);
    CHECK(memcmp(host(kData), "late", 4) == 0);

    // Closing the socket ends a receive that waits on it.
    put_recv(fd, 0, 16);
    CHECK(call("IOS_IoctlvAsync", {(uint32_t)handle, 0x0C, 1, 3, kVectors, 0xCB000002, 0x2222}) == 0);
    CHECK(guest_close(handle, fd) == 0);
    CHECK(wait_for_calls(delivered + 2));
    CHECK(g_calls[delivered + 1].function == 0xCB000002 && (int32_t)g_calls[delivered + 1].args[0] == kAborted);
    CHECK(guest_close(handle, fd) == kBadFd);

    // A blocking receive on the calling thread returns when the peer closes.
    fd = guest_socket(handle, 1);
    CHECK(guest_connect(handle, fd, port) == 0);
    int second = accept(listener, nullptr, nullptr);
    std::thread closer([second] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(write(second, "bye", 3) == 3);
        close(second);
    });
    CHECK(guest_recv(handle, fd, 0, 16) == 3);
    CHECK(guest_recv(handle, fd, 0, 16) == 0);
    closer.join();
    CHECK(guest_close(handle, fd) == 0);

    // Connecting to a closed port is refused.
    close(listener);
    fd = guest_socket(handle, 1);
    CHECK(guest_connect(handle, fd, port) == socket_error(7));
    CHECK(guest_close(handle, fd) == 0);
    close(peer);
}

// Closing the session answers a receive it keeps.
void test_session_close() {
    uint16_t port;
    int listener = host_listener(port);
    int32_t handle = open_device("/dev/socket");
    int32_t fd = guest_socket(handle, 1);
    CHECK(guest_connect(handle, fd, port) == 0);
    int peer = accept(listener, nullptr, nullptr);
    size_t delivered = g_calls.size();
    put_recv(fd, 0, 16);
    CHECK(call("IOS_IoctlvAsync", {(uint32_t)handle, 0x0C, 1, 3, kVectors, 0xCB000003, 0x3333}) == 0);
    CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);
    CHECK(wait_for_calls(delivered + 1));
    CHECK(g_calls[delivered].function == 0xCB000003 && (int32_t)g_calls[delivered].args[0] == kAborted);
    // The waiting thread finds the request answered and leaves it.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(g_calls.size() == delivered + 1);
    close(peer);
    close(listener);
}

void test_server(int32_t handle) {
    int32_t fd = guest_socket(handle, 1);
    CHECK(guest_bind(handle, fd, 0) == 0);
    CHECK(guest_listen(handle, fd) == 0);
    const uint16_t port = guest_bound_port(handle, fd);

    int client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    std::thread connector([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(connect(client, (sockaddr *)&address, sizeof address) == 0);
    });
    // accept waits for the client, then answers the new descriptor and the client's address.
    put_words(kBlock, {(uint32_t)fd});
    st32(kBlock + 0x14, 16);
    int32_t accepted = ioctl(handle, 0x01, kBlock, 0x18, kAnswer, 0x18);
    connector.join();
    CHECK(accepted > fd);
    CHECK(ld16(kAnswer + 4) == 2 && ld32(kAnswer + 8) == INADDR_LOOPBACK);
    CHECK(guest_send(handle, accepted, "hi") == 2);
    char text[4] = {};
    CHECK(read(client, text, sizeof text) == 2 && memcmp(text, "hi", 2) == 0);
    close(client);
    CHECK(guest_close(handle, accepted) == 0);
    CHECK(guest_close(handle, fd) == 0);
}

void test_udp(int32_t handle) {
    int32_t fd = guest_socket(handle, 2);
    CHECK(guest_bind(handle, fd, 0) == 0);
    const uint16_t guest = guest_bound_port(handle, fd);

    int peer = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(peer, (sockaddr *)&address, sizeof address);
    socklen_t length = sizeof address;
    getsockname(peer, (sockaddr *)&address, &length);
    uint16_t peer_port = ntohs(address.sin_port);

    CHECK(guest_sendto(handle, fd, peer_port) == 4);
    char text[8] = {};
    sockaddr_in from{};
    length = sizeof from;
    CHECK(recvfrom(peer, text, sizeof text, 0, (sockaddr *)&from, &length) == 4);
    CHECK(memcmp(text, "ping", 4) == 0 && ntohs(from.sin_port) == guest);

    // recvfrom answers the sender in the fourth vector.
    CHECK(sendto(peer, "pong", 4, 0, (sockaddr *)&from, sizeof from) == 4);
    put_words(kBlock, {(uint32_t)fd, 0});
    memset(host(kAnswer), 0, 16);
    put_vectors({{kBlock, 8}, {kData, 8}, {0, 0}, {0, 0}, {kAnswer, 16}});
    CHECK(ioctlv(handle, 0x0D, 1, 4) == 4);
    CHECK(memcmp(host(kData), "pong", 4) == 0 && guest_port(kAnswer) == peer_port);
    close(peer);
    CHECK(guest_close(handle, fd) == 0);
}

// Each option that is one int on both sides reaches its own host option.
void test_options(int32_t handle) {
    constexpr int32_t kSocketLevel = -1, kIp = 0, kTcp = 6;
    const int32_t stream = guest_socket(handle, 1), datagram = guest_socket(handle, 2);
    auto on_host = [](int32_t fd, int level, int name) {
        int value = -1;
        socklen_t length = sizeof value;
        getsockopt(net::process_socket(fd)->fd, level, name, &value, &length);
        return (uint32_t)value;
    };
    struct Option {
        int32_t fd, level;
        uint32_t name;
        int host_level, host_name;
        uint32_t set, read;
    };
    const uint32_t ttl = on_host(stream, IPPROTO_IP, IP_TTL) == 33 ? 34 : 33;
    // Linux doubles the buffer sizes.
    const Option options[] = {
        {stream, kSocketLevel, 0x0004, SOL_SOCKET, SO_REUSEADDR, 1, 1},
        {stream, kSocketLevel, 0x0008, SOL_SOCKET, SO_KEEPALIVE, 1, 1},
        {stream, kSocketLevel, 0x0010, SOL_SOCKET, SO_DONTROUTE, 1, 1},
        {datagram, kSocketLevel, 0x0020, SOL_SOCKET, SO_BROADCAST, 1, 1},
        {stream, kSocketLevel, 0x0100, SOL_SOCKET, SO_OOBINLINE, 1, 1},
        {stream, kSocketLevel, 0x1001, SOL_SOCKET, SO_SNDBUF, 10000, 20000},
        {stream, kSocketLevel, 0x1002, SOL_SOCKET, SO_RCVBUF, 30000, 60000},
        {stream, kSocketLevel, 0x1004, SOL_SOCKET, SO_RCVLOWAT, 7, 7},
        {stream, kTcp, 0x2004, IPPROTO_TCP, TCP_NODELAY, 1, 1},
        {stream, kTcp, 0x2003, IPPROTO_TCP, TCP_MAXSEG, 1000, 1000},
        {stream, kIp, 3, IPPROTO_IP, IP_TOS, 0x10, 0x10},
        {stream, kIp, 4, IPPROTO_IP, IP_TTL, ttl, ttl},
        {datagram, kIp, 10, IPPROTO_IP, IP_MULTICAST_TTL, 5, 5},
        {datagram, kIp, 11, IPPROTO_IP, IP_MULTICAST_LOOP, 0, 0},
    };
    uint32_t value = 0;
    for (const Option &option : options) {
        CHECK(on_host(option.fd, option.host_level, option.host_name) != option.read);
        CHECK(guest_setopt(handle, option.fd, option.level, option.name, option.set) == 0);
        CHECK(on_host(option.fd, option.host_level, option.host_name) == option.read);
        CHECK(guest_getopt(handle, option.fd, option.level, option.name, value) == 0 && value == option.read);
    }
    // The send low-water mark, the hop count (the TTL) and the longest message (the segment size) only
    // read: setting them succeeds and changes nothing.
    for (auto [name, read] : {std::pair{0x1003u, 1u}, std::pair{0x1009u, ttl}, std::pair{0x1010u, 1000u}}) {
        CHECK(guest_getopt(handle, stream, kSocketLevel, name, value) == 0 && value == read);
        CHECK(guest_setopt(handle, stream, kSocketLevel, name, 9) == 0);
        CHECK(guest_getopt(handle, stream, kSocketLevel, name, value) == 0 && value == read);
    }
    // What the host chooses itself can be set, and cannot be read.
    for (auto [level, name] :
         {std::pair{kSocketLevel, 0x0200u}, std::pair{kSocketLevel, 0x0400u}, std::pair{kSocketLevel, 0x4000u},
          std::pair{kSocketLevel, 0x10000u}, std::pair{kTcp, 0x2001u}, std::pair{kTcp, 0x2002u}}) {
        CHECK(guest_setopt(handle, stream, level, name, 1) == 0);
        CHECK(guest_getopt(handle, stream, level, name, value) == socket_error(16));
    }
    CHECK(guest_close(handle, stream) == 0);
    CHECK(guest_close(handle, datagram) == 0);
}

void test_dns(int32_t handle) {
    memset(host(kBlock), 0, 0x90);
    strcpy((char *)host(kBlock), "localhost");
    st8(kBlock + 0x80, 1);
    memset(host(kDns), 0xAA, 0x2BC);
    put_vectors({{kBlock, 0x90}, {kDns, 0x2BC}});
    CHECK(ioctlv(handle, 0x26, 1, 1) == 0);
    CHECK(ld32(kDns + 0x20) >= 1 && ld32(kDns + 0x24) == INADDR_LOOPBACK);
    CHECK(ld32(kDns + 0x290) == kDns + 0x7C && ld32(kDns + 0x2B8) == kDns && ld32(kDns + 0x74) == 0);
    CHECK(ld32(kDns + 0x298) == 2 && ld32(kDns + 0x29C) == 4);

    // A name that does not resolve fails with a zeroed answer.
    strcpy((char *)host(kBlock), "name.invalid");
    CHECK(ioctlv(handle, 0x26, 1, 1) < 0);
    CHECK(ld32(kDns + 0x20) == 0);
}

// A self-signed certificate for "localhost", and its key.
struct TestCert {
    EVP_PKEY *key = nullptr;
    X509 *cert = nullptr;
    std::vector<uint8_t> der;
};
TestCert make_cert(bool expired = false) {
    TestCert made;
    made.key = EVP_EC_gen("P-256");
    made.cert = X509_new();
    X509_set_version(made.cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(made.cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(made.cert), -3600);
    X509_gmtime_adj(X509_getm_notAfter(made.cert), expired ? -60 : 3600);
    X509_set_pubkey(made.cert, made.key);
    X509_NAME *name = X509_get_subject_name(made.cert);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char *)"localhost", -1, -1, 0);
    X509_set_issuer_name(made.cert, name);
    X509V3_CTX context;
    X509V3_set_ctx(&context, made.cert, made.cert, nullptr, nullptr, 0);
    for (const char *extension : {"subjectAltName=DNS:localhost", "basicConstraints=critical,CA:TRUE"}) {
        const char *equals = strchr(extension, '=');
        std::string key(extension, equals);
        X509_EXTENSION *made_extension = X509V3_EXT_conf(nullptr, &context, key.c_str(), equals + 1);
        X509_add_ext(made.cert, made_extension, -1);
        X509_EXTENSION_free(made_extension);
    }
    X509_sign(made.cert, made.key, EVP_sha256());
    int size = i2d_X509(made.cert, nullptr);
    made.der.resize(size);
    uint8_t *cursor = made.der.data();
    i2d_X509(made.cert, &cursor);
    return made;
}

// Runs NSSLDoHandshake as nsysnet does for a non-blocking connection: again while it wants I/O.
int32_t handshake(int32_t nssl, int32_t connection) {
    for (int tries = 0; tries < 500; tries++) {
        put_words(kAnswer, {(uint32_t)connection, 1, 0});
        int32_t result = ioctl(nssl, 10, kAnswer, 0xC, kAnswer, 0xC);
        if (result != kNsslWantRead && result != kNsslWantWrite) return result;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return kNsslWantRead;
}

// NSSLExportInternalServerCertificate and NSSLExportInternalClientCertificate, and NSSLSetClientPKIExternal
// with what they answer.
void test_nssl_export(int32_t nssl, const TestCert &test) {
    constexpr int32_t kInsufficientSize = -0x280019, kNotExportable = -0x28002f, kInvalidKey = -0x280027;
    // The sizes, then the certificate.
    put_words(kBlock, {100});
    put_words(kAnswer, {0xFF, 0xFF});
    put_vectors({{kBlock, 4}, {0, 0}, {kAnswer, 8}});
    CHECK(ioctlv(nssl, 22, 1, 2) == 0 && ld32(kAnswer) == 0 && ld32(kAnswer + 4) == test.der.size());
    put_vectors({{kBlock, 4}, {kCert, (uint32_t)test.der.size()}, {kAnswer, 8}});
    CHECK(ioctlv(nssl, 22, 1, 2) == 0 && memcmp(host(kCert), test.der.data(), test.der.size()) == 0);
    put_vectors({{kBlock, 4}, {kCert, 16}, {kAnswer, 8}});
    CHECK(ioctlv(nssl, 22, 1, 2) == kInsufficientSize);
    put_words(kBlock, {101});
    put_vectors({{kBlock, 4}, {0, 0}, {kAnswer, 8}});
    CHECK(ioctlv(nssl, 22, 1, 2) == kNotExportable);
    put_words(kBlock, {6});
    CHECK(ioctlv(nssl, 22, 1, 2) == -0x280002);

    // A client certificate comes with an RSA key in DER.
    put_vectors({{kBlock, 4}, {0, 0}, {0, 0}, {kAnswer, 16}});
    CHECK(ioctlv(nssl, 23, 1, 3) == 0);
    uint32_t cert_size = ld32(kAnswer + 4), key_size = ld32(kAnswer + 0xC);
    CHECK(ld32(kAnswer) == 0 && cert_size == test.der.size() && ld32(kAnswer + 8) == 0 && key_size > 0);
    put_vectors({{kBlock, 4}, {kData, cert_size}, {kData2, key_size}, {kAnswer, 16}});
    CHECK(ioctlv(nssl, 23, 1, 3) == 0 && memcmp(host(kData), test.der.data(), cert_size) == 0);
    const uint8_t *cursor = host(kData2);
    EVP_PKEY *exported = d2i_AutoPrivateKey(nullptr, &cursor, key_size);
    CHECK(exported && EVP_PKEY_is_a(exported, "RSA"));
    EVP_PKEY_free(exported);
    put_words(kBlock, {8});
    CHECK(ioctlv(nssl, 23, 1, 3) == kNotExportable);

    // NSSLSetClientPKIExternal takes the exported pair, a matching pair and refuses a key of another.
    put_words(kBlock, {0});
    int32_t context = ioctl(nssl, 1, kBlock, 4);
    put_words(kBlock, {(uint32_t)context, 0, 0});
    put_vectors({{kData, cert_size}, {kData2, key_size}, {kBlock, 0xC}});
    CHECK(ioctlv(nssl, 4, 3, 0) == 0);
    uint8_t *key = host(kData2);
    int test_key_size = i2d_PrivateKey(test.key, &key);
    put_vectors({{kData, cert_size}, {kData2, (uint32_t)test_key_size}, {kBlock, 0xC}});
    CHECK(ioctlv(nssl, 4, 3, 0) == 0);
    EVP_PKEY *other = EVP_EC_gen("P-256");
    key = host(kData2);
    int other_size = i2d_PrivateKey(other, &key);
    EVP_PKEY_free(other);
    put_vectors({{kData, cert_size}, {kData2, (uint32_t)other_size}, {kBlock, 0xC}});
    CHECK(ioctlv(nssl, 4, 3, 0) == kInvalidKey);
    put_words(kAnswer, {(uint32_t)context});
    CHECK(ioctl(nssl, 2, kAnswer, 4) == 0);
}

// The console's store, with the test certificate as server CA 100 in group 1.
void write_store(const TestCert &test) {
    std::string content = g_vol + "/storage_mlc01/sys/title/0005001b/10054000/content";
    // It is also exportable client certificate 6, whose stored key the runtime cannot read.
    std::filesystem::create_directories(content + "/scerts");
    std::filesystem::create_directories(content + "/ccerts");
    for (const char *path : {"/scerts/TEST.der", "/ccerts/TEST.der"})
        std::ofstream(content + path, std::ios::binary).write((const char *)test.der.data(), test.der.size());
    std::ofstream(content + "/ccerts/TEST.aes") << "encrypted";
    std::ofstream(content + "/certstore_metadata.txt")
        << "# comment\n"
           "id = 1;  type = 2;  encoding = 1; paths = ccerts/X.der,ccerts/X.aes; pid= 0; groups= 0;\n"
           "id = 6;  type = 2;  encoding = 1; properties = 0x3; paths = ccerts/TEST.der,ccerts/TEST.aes; groups= 0;\n"
           "id = 8;  type = 2;  encoding = 1; properties = 0x1; paths = ccerts/TEST.der,ccerts/TEST.aes; groups= 0;\n"
           "id = 100;  type = 1;  encoding = 1; properties = 0x2; paths = scerts/TEST.der; pid= -4; groups= 1;\n"
           "id = 101;  type = 1;  encoding = 1; properties = 0x0; paths = scerts/TEST.der; pid= -4; groups= 4;\n";
}

void test_nssl(int32_t handle) {
    TestCert test = make_cert();
    write_store(test);
    SSL_CTX *server_context = SSL_CTX_new(TLS_server_method());
    int32_t nssl = open_device("/dev/nsec/nssl");
    CHECK(nssl >= 0);
    test_nssl_export(nssl, test);
    TestCert expired = make_cert(true);
    enum Trust { External, Group, None };
    struct Case {
        Trust trust;
        uint32_t options;
        const char *name;
        bool expired, success;
    };
    const Case cases[] = {
        {External, 7, "localhost", false, true},  {Group, 7, "localhost", false, true},
        {None, 2, "localhost", false, false},     {None, 0, "localhost", false, true},
        {External, 1, "wrong.test", false, true}, {External, 3, "wrong.test", false, false},
        {External, 3, "localhost", true, true},   {External, 7, "localhost", true, false},
    };
    const char *setting = getenv("RECOMP_NSSL_VERIFY");
    bool override_verify = setting && !strcmp(setting, "0");
    for (auto [trust, options, name, use_expired, success] : cases) {
        const TestCert &cert = use_expired ? expired : test;
        SSL_CTX_use_certificate(server_context, cert.cert);
        SSL_CTX_use_PrivateKey(server_context, cert.key);
        uint16_t port;
        int listener = host_listener(port);
        std::thread server([&, listener] {
            int fd = accept(listener, nullptr, nullptr);
            SSL *ssl = SSL_new(server_context);
            SSL_set_fd(ssl, fd);
            if (SSL_accept(ssl) == 1) {
                char text[16] = {};
                int size = SSL_read(ssl, text, sizeof text);
                if (size > 0) SSL_write(ssl, text, size);
                SSL_shutdown(ssl);
            }
            SSL_free(ssl);
            close(fd);
            close(listener);
        });

        put_words(kBlock, {0});
        int32_t context = ioctl(nssl, 1, kBlock, 4);
        CHECK(context > 0);
        if (trust == External) {
            // NSSLAddServerPKIExternal: the certificate, then {context, type}.
            memcpy(host(kCert), cert.der.data(), cert.der.size());
            put_words(kBlock, {(uint32_t)context, 0});
            put_vectors({{kCert, (uint32_t)cert.der.size()}, {kBlock, 8}});
            CHECK(ioctlv(nssl, 7, 2, 0) == 0);
        } else if (trust == Group) {
            // NSSLAddServerPKIGroups answers how many certificates loaded.
            put_words(kBlock, {(uint32_t)context, 1, 0xFF, 0xFF});
            CHECK(ioctl(nssl, 6, kBlock, 0x10, kBlock, 0x10) == 0);
            CHECK(ld32(kBlock + 8) == 1 && ld32(kBlock + 0xC) == 0);
            put_words(kBlock, {(uint32_t)context, 1001});
            CHECK(ioctl(nssl, 5, kBlock, 8) == -0x280002);
        }

        int32_t fd = guest_socket(handle, 1);
        CHECK(guest_connect(handle, fd, port) == 0);
        strcpy((char *)host(kName), name);
        put_words(kBlock, {(uint32_t)context, options, (uint32_t)fd, 0});
        put_vectors({{kName, uint32_t(strlen(name))}, {kBlock, 0x10}});
        int32_t connection = ioctlv(nssl, 8, 2, 0);
        CHECK(connection > 0);
        int32_t result = handshake(nssl, connection);
        if (!success && !override_verify) {
            CHECK(result == kNsslHandshakeError);
        } else {
            CHECK(result == 0);
            // NSSLGetPeerCertSize answers the size of the server's certificate.
            put_words(kAnswer, {(uint32_t)connection, 0});
            CHECK(ioctl(nssl, 17, kAnswer, 8, kAnswer, 8) == 0 && ld32(kAnswer + 4) == cert.der.size());
            // NSSLWrite: {connection} and the data, answered with the count written.
            memcpy(host(kData2), "echo", 4);
            put_words(kAnswer, {(uint32_t)connection});
            put_vectors({{kAnswer, 4}, {kData2, 4}, {kAnswer + 0x10, 4}});
            CHECK(ioctlv(nssl, 12, 2, 1) == 0 && ld32(kAnswer + 0x10) == 4);
            // NSSLRead until the echo arrives.
            int32_t read_result = kNsslWantRead;
            for (int tries = 0; tries < 500 && read_result == kNsslWantRead; tries++) {
                put_vectors({{kAnswer, 4}, {kData, 16}, {kAnswer + 0x10, 4}});
                read_result = ioctlv(nssl, 11, 1, 2);
                if (read_result == kNsslWantRead) std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            CHECK(read_result == 0 && ld32(kAnswer + 0x10) == 4 && memcmp(host(kData), "echo", 4) == 0);
        }
        put_words(kAnswer, {(uint32_t)connection});
        CHECK(ioctl(nssl, 9, kAnswer, 4) == 0);
        put_words(kAnswer, {(uint32_t)context});
        CHECK(ioctl(nssl, 2, kAnswer, 4) == 0);
        CHECK(guest_close(handle, fd) == 0);
        server.join();
    }
    SSL_CTX_use_certificate(server_context, test.cert);
    SSL_CTX_use_PrivateKey(server_context, test.key);
    X509_free(expired.cert);
    EVP_PKEY_free(expired.key);
    // Writing on after the server closed fails; it must not end the process with SIGPIPE.
    {
        uint16_t port;
        int listener = host_listener(port);
        std::thread server([&, listener] {
            int fd = accept(listener, nullptr, nullptr);
            SSL *ssl = SSL_new(server_context);
            SSL_set_fd(ssl, fd);
            SSL_accept(ssl);
            SSL_free(ssl);
            close(fd);
            close(listener);
        });
        put_words(kBlock, {0});
        int32_t context = ioctl(nssl, 1, kBlock, 4);
        memcpy(host(kCert), test.der.data(), test.der.size());
        put_words(kBlock, {(uint32_t)context, 0});
        put_vectors({{kCert, (uint32_t)test.der.size()}, {kBlock, 8}});
        CHECK(ioctlv(nssl, 7, 2, 0) == 0);
        int32_t fd = guest_socket(handle, 1);
        CHECK(guest_connect(handle, fd, port) == 0);
        strcpy((char *)host(kName), "localhost");
        put_words(kBlock, {(uint32_t)context, 7, (uint32_t)fd, 0});
        put_vectors({{kName, 9}, {kBlock, 0x10}});
        int32_t connection = ioctlv(nssl, 8, 2, 0);
        CHECK(handshake(nssl, connection) == 0);
        server.join();
        int32_t result = 0;
        for (int i = 0; i < 4; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            put_words(kAnswer, {(uint32_t)connection});
            put_vectors({{kAnswer, 4}, {kData2, 4}, {kAnswer + 0x10, 4}});
            result = ioctlv(nssl, 12, 2, 1);
        }
        CHECK(result < 0);
        put_words(kAnswer, {(uint32_t)connection});
        CHECK(ioctl(nssl, 9, kAnswer, 4) == 0);
        CHECK(guest_close(handle, fd) == 0);
    }
    // Warn when the title requested a name check without giving a name.
    {
        uint16_t port;
        int listener = host_listener(port);
        put_words(kBlock, {0});
        int32_t context = ioctl(nssl, 1, kBlock, 4);
        int32_t fd = guest_socket(handle, 1);
        CHECK(guest_connect(handle, fd, port) == 0);
        put_words(kBlock, {(uint32_t)context, 7, (uint32_t)fd, 0});
        put_vectors({{0, 0}, {kBlock, 0x10}});
        g_logged.clear();
        int32_t connection = ioctlv(nssl, 8, 2, 0);
        CHECK(connection > 0);
        CHECK((g_logged.find("without a server name") != std::string::npos) == !override_verify);
        put_words(kAnswer, {(uint32_t)connection});
        CHECK(ioctl(nssl, 9, kAnswer, 4) == 0);
        CHECK(guest_close(handle, fd) == 0);
        close(listener);
    }
    // A socket the session does not hold is refused.
    put_words(kBlock, {0});
    int32_t context = ioctl(nssl, 1, kBlock, 4);
    put_words(kBlock, {(uint32_t)context, 0, 17, 0});
    put_vectors({{kName, 0}, {kBlock, 0x10}});
    CHECK(ioctlv(nssl, 8, 2, 0) == -0x280010);
    CHECK(call("IOS_Close", {(uint32_t)nssl}) == 0);
    SSL_CTX_free(server_context);
    X509_free(test.cert);
    EVP_PKEY_free(test.key);
}

// What one request can make the host allocate, and how many requests can wait on threads.
void test_limits(int32_t handle) {
    constexpr uint32_t kBig = 0x20000000, kBigSize = 6u << 20, kMaxTransfer = 4u << 20;
    constexpr int kMaxWaiting = 256;
    CHECK(mmap((void *)(PPC_DEFAULT_MEM_BASE + kBig), kBigSize, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != MAP_FAILED);
    uint16_t port;
    int listener = host_listener(port);
    int32_t fd = guest_socket(handle, 1);
    CHECK(guest_connect(handle, fd, port) == 0);
    int peer = accept(listener, nullptr, nullptr);

    // A receive into huge vectors costs what arrives, not what the vectors claim.
    CHECK(write(peer, "tiny", 4) == 4);
    rusage before{}, after{};
    getrusage(RUSAGE_SELF, &before);
    put_words(kBlock, {(uint32_t)fd, 0});
    put_vectors({{kBlock, 8}, {kData, 64u << 20}, {kData, 64u << 20}, {kData, 64u << 20}});
    CHECK(ioctlv(handle, 0x0C, 1, 3) == 4);
    getrusage(RUSAGE_SELF, &after);
    CHECK(after.ru_maxrss - before.ru_maxrss < 64 << 10); // KiB

    // A longer send than the limit is short.
    size_t received = 0;
    std::thread reader([peer, &received] {
        std::vector<char> data(1 << 16);
        for (ssize_t size; (size = read(peer, data.data(), data.size())) > 0;) received += size;
    });
    put_words(kBlock, {(uint32_t)fd, 0});
    put_vectors({{kBlock, 8}, {kBig, kBigSize}, {0, 0}, {0, 0}});
    CHECK(ioctlv(handle, 0x0E, 4, 0) == kMaxTransfer);

    // Past the limit of waiting requests, one more that would wait is refused.
    size_t delivered = g_calls.size();
    put_recv(fd, 0, 16);
    for (int i = 0; i <= kMaxWaiting; i++)
        CHECK(call("IOS_IoctlvAsync", {(uint32_t)handle, 0x0C, 1, 3, kVectors, 0xCB000004, (uint32_t)i}) == 0);
    CHECK(wait_for_calls(delivered + 1));
    CHECK(g_calls.size() == delivered + 1 && (int32_t)g_calls[delivered].args[0] == socket_error(1) &&
          g_calls[delivered].args[1] == kMaxWaiting);
    CHECK(guest_close(handle, fd) == 0);
    CHECK(wait_for_calls(delivered + 1 + kMaxWaiting));
    reader.join();
    CHECK(received == kMaxTransfer);
    close(peer);

    // The threads are gone, so requests wait again.
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    fd = guest_socket(handle, 1);
    CHECK(guest_connect(handle, fd, port) == 0);
    peer = accept(listener, nullptr, nullptr);
    delivered = g_calls.size();
    put_recv(fd, 0, 16);
    CHECK(call("IOS_IoctlvAsync", {(uint32_t)handle, 0x0C, 1, 3, kVectors, 0xCB000005, 0}) == 0);
    CHECK(write(peer, "late", 4) == 4);
    CHECK(wait_for_calls(delivered + 1));
    CHECK(g_calls[delivered].args[0] == 4);
    CHECK(guest_close(handle, fd) == 0);
    close(peer);
    close(listener);

    // A datagram that long was never sent.
    fd = guest_socket(handle, 2);
    put_words(kBlock, {(uint32_t)fd, 0});
    put_address(kBlock + 8, 9);
    st32(kBlock + 0x18, 16);
    put_vectors({{kBlock, 0x1C}, {kBig, kBigSize}, {0, 0}, {0, 0}});
    CHECK(ioctlv(handle, 0x0F, 4, 0) == socket_error(12));
    CHECK(guest_close(handle, fd) == 0);
}

// Answers are not written past the 4 GiB window: the page after it belongs to another process.
void test_window(int32_t handle) {
    constexpr uint32_t kTop = 0xFFFFFFFC;
    uint8_t *past = (uint8_t *)(PPC_DEFAULT_MEM_BASE + (1ull << 32));
    memset(past, 0xAA, 0x20);
    int32_t fd = guest_socket(handle, 2);
    CHECK(guest_bind(handle, fd, 0) == 0);
    // getsockname and select with an output block too small for their answers.
    put_words(kBlock, {(uint32_t)fd});
    CHECK(ioctl(handle, 0x07, kBlock, 0x18, kTop, 4) == socket_error(11));
    put_words(kBlock, {32, 0, 1u << fd, 0, 0, 0, 1});
    CHECK(ioctl(handle, 0x27, kBlock, 0x1C, kTop, 4) == socket_error(11));
    CHECK(ioctl(handle, 0x2E, kBlock, 4, 0xFFFFF000, 0x2000) == -29);

    // recvfrom's sender address, in a vector at the window's end.
    const uint16_t port = guest_bound_port(handle, fd);
    int peer = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    CHECK(sendto(peer, "pong", 4, 0, (sockaddr *)&address, sizeof address) == 4);
    put_words(kBlock, {(uint32_t)fd, 0});
    put_vectors({{kBlock, 8}, {kData, 8}, {0, 0}, {0, 0}, {0xFFFFFFF8, 8}});
    CHECK(ioctlv(handle, 0x0D, 1, 4) == 4);
    close(peer);
    CHECK(guest_close(handle, fd) == 0);

    int32_t nssl = open_device("/dev/nsec/nssl");
    put_words(kBlock, {1, 0});
    CHECK(ioctl(nssl, 16, kBlock, 8, kTop, 4) == -0x28001b);
    CHECK(ioctl(nssl, 17, kBlock, 8, kTop, 4) == -0x28001b);
    CHECK(call("IOS_Close", {(uint32_t)nssl}) == 0);
    for (int i = 0; i < 0x20; i++) CHECK(past[i] == 0xAA);
}

// The profiles through /dev/net/ifmgr/ncl as netconf builds its requests, and in NETCfg<n>.xml.
void test_ncl() {
    constexpr uint32_t kGetStartup = 8, kSetStartup = 9, kNvRead = 7, kNvWrite = 0x1D, kProfileState = 0x1B,
                       kDelete = 0x15, kIfState = 0x14, kAssignedAddress = 0x16;
    int32_t ncl = open_device("/dev/net/ifmgr/ncl");
    CHECK(ncl >= 0);
    bool connected = net::connected();
    // Nothing is saved, then the host's wired connection is saved as the startup profile.
    CHECK(ioctl(ncl, kGetStartup, 0, 0) == 0);
    put_words(kBlock, {0});
    CHECK(ioctl(ncl, kProfileState, kBlock, 4, kAnswer, 4) == 0 && ld32(kAnswer) == 0);
    net::save_host_profile();
    CHECK(ioctl(ncl, kProfileState, kBlock, 4, kAnswer, 4) == 0 && ld32(kAnswer) == 1);
    CHECK(ioctl(ncl, kNvRead, kBlock, 4, kData, 0x280) == 0 && ld16(kData + 0x92) == 1);
    CHECK(ucdb().get_u32("NETCmn.valid_flag.flag0") == 1);
    put_words(kBlock, {1});
    CHECK(ioctl(ncl, kProfileState, kBlock, 4, kAnswer, 4) == 0 && ld32(kAnswer) == 0);

    // Ethernet is the interface that is up, with the host's address.
    st16(kBlock, 1);
    CHECK(ioctl(ncl, kIfState, kBlock, 2, kAnswer, 8) == 0 && ld16(kAnswer + 2) == (connected ? 1u : 2u));
    CHECK(ioctl(ncl, kAssignedAddress, kBlock, 2, kAnswer, 4) == 0 &&
          ld32(kAnswer) == (connected ? net::host_interface().address : 0));
    st16(kBlock, 0);
    CHECK(ioctl(ncl, kIfState, kBlock, 2, kAnswer, 8) == 0 && ld16(kAnswer + 2) == 2);

    // netconf_nv_write: the profile, then its ID. It reads back as written and is kept in the file.
    memset(host(kData), 0, 0x286);
    st16(kData + 2, 1);
    st32(kData + 4, 1400);
    memcpy(host(kData + 0x24), "network", 7);
    st16(kData + 0x44, 7);
    st32(kData + 0x90 + 0xC, 0xC0A80002);
    memcpy(host(kData + 0xC0), "proxy.example", 13);
    st16(kData + 0x280, 3);
    CHECK(ioctl(ncl, kNvWrite, kData, 0x286) == 0);
    put_words(kBlock, {3});
    CHECK(ioctl(ncl, kProfileState, kBlock, 4, kAnswer, 4) == 0 && ld32(kAnswer) == 1);
    CHECK(ioctl(ncl, kNvRead, kBlock, 4, kData2, 0x280) == 0 && memcmp(host(kData), host(kData2), 0x280) == 0);
    std::string file = ucdb().file_text("NETCfg3");
    CHECK(file.find("<if_sate type=\"unsignedShort\" length=\"2\" access=\"777\">1</if_sate>") != std::string::npos);
    CHECK(file.find(">proxy.example</host>") != std::string::npos);
    CHECK(ucdb().get_u32("NETCmn.profile_state.state3") == 1);
    // A saved startup profile stays as it is.
    CHECK(ioctl(ncl, kSetStartup, kBlock, 4) == 0 && ioctl(ncl, kGetStartup, 0, 0) == 3);
    net::save_host_profile();
    CHECK(ioctl(ncl, kNvRead, kBlock, 4, kData2, 0x280) == 0 && memcmp(host(kData), host(kData2), 0x280) == 0);
    put_words(kBlock, {0});
    CHECK(ioctl(ncl, kSetStartup, kBlock, 4) == 0);
    put_words(kBlock, {3});
    CHECK(ioctl(ncl, kDelete, kBlock, 4) == 0);
    CHECK(ioctl(ncl, kProfileState, kBlock, 4, kAnswer, 4) == 0 && ld32(kAnswer) == 0);

    // A request is read once: an answer written over it, or another core, changes nothing.
    constexpr uint32_t kIpv4Info = 0xB, kDnsServers = 0x29;
    st16(kBlock, 1);
    CHECK(ioctl(ncl, kIpv4Info, kBlock, 2, kBlock, 0x18) == 0);
    CHECK(ld32(kBlock + 4) == (connected ? net::host_interface().address : 0));
    st16(kBlock, 1);
    CHECK(ioctl(ncl, kDnsServers, kBlock, 2, kBlock, 8) == 0);
    CHECK(ld32(kBlock) == (connected ? net::host_interface().dns[0] : 0));
    CHECK(call("IOS_Close", {(uint32_t)ncl}) == 0);
}

// Offline, no datagram from the network reaches a guest socket, though bind still succeeds.
void test_offline_sockets(int32_t handle) {
    int32_t fd = guest_socket(handle, 2);
    CHECK(guest_bind(handle, fd, 0, INADDR_ANY) == 0);
    const uint16_t port = guest_bound_port(handle, fd);
    CHECK(port != 0 && ld32(kAnswer + 8) == INADDR_LOOPBACK);

    // A LAN sender reaches the host's address, where nothing of the guest's listens.
    if (uint32_t host_address = net::host_interface().address) {
        int sender = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(host_address);
        address.sin_port = htons(port);
        CHECK(sendto(sender, "peer", 4, 0, (sockaddr *)&address, sizeof address) == 4);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(guest_recv(handle, fd, 0x20, 16) == kWouldBlock);
        close(sender);
    }

    // No multicast membership: ip_mreq {224.0.0.251, any}.
    put_words(kData2, {0xE00000FB, 0});
    put_words(kBlock + 0x18, {(uint32_t)fd, 0, 12});
    put_vectors({{kData2, 8}, {kBlock, 0x24}});
    CHECK(ioctlv(handle, 0x09, 2, 0) == kNetUnreach);
    CHECK(guest_close(handle, fd) == 0);

    // An address the host does not have binds too.
    fd = guest_socket(handle, 2);
    CHECK(guest_bind(handle, fd, 0, 0xC0000201) == 0);
    CHECK(guest_close(handle, fd) == 0);

    // send on an unbound socket would give it a port on every interface.
    fd = guest_socket(handle, 2);
    CHECK(guest_send(handle, fd, "data") == kNetUnreach);
    CHECK(guest_bound_port(handle, fd) == 0);
    CHECK(guest_close(handle, fd) == 0);
}

// A host socket bound to `ip`, with SO_REUSEADDR, on `port` or a free one.
int host_socket(int type, uint32_t ip, uint16_t &port) {
    int fd = socket(AF_INET, type | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(ip);
    address.sin_port = htons(port);
    CHECK(bind(fd, (sockaddr *)&address, sizeof address) == 0);
    if (type == SOCK_STREAM) CHECK(listen(fd, 4) == 0);
    socklen_t length = sizeof address;
    getsockname(fd, (sockaddr *)&address, &length);
    port = ntohs(address.sin_port);
    return fd;
}
// Whether anything reached the host socket.
bool reached(int fd, int type) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (type == SOCK_DGRAM) {
        char data[8];
        return recv(fd, data, sizeof data, 0) >= 0;
    }
    int peer = accept(fd, nullptr, nullptr);
    if (peer >= 0) close(peer);
    return peer >= 0;
}

// By default a title reaches neither the host's own services nor link-local addresses, while its own
// sockets still reach each other.
void test_policy() {
    constexpr uint32_t kOther = 0x7F000002, kLinkLocal = 0xA9FE0001;
    int32_t handle = open_device("/dev/socket");
    uint32_t own = net::host_interface().address;

    // Without a descriptor left the host's addresses cannot be read, and then any address could be its own.
    if (own) {
        int32_t fd = guest_socket(handle, 2);
        rlimit before;
        CHECK(getrlimit(RLIMIT_NOFILE, &before) == 0);
        const rlimit none{0, before.rlim_max};
        CHECK(setrlimit(RLIMIT_NOFILE, &none) == 0);
        CHECK(guest_connect(handle, fd, 9, own) == kNetUnreach);
        CHECK(setrlimit(RLIMIT_NOFILE, &before) == 0);
        CHECK(guest_close(handle, fd) == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(1100)); // until they are read again
    }

    uint16_t port = 0;
    int service = host_socket(SOCK_STREAM, INADDR_ANY, port);
    for (uint32_t ip : {(uint32_t)INADDR_LOOPBACK, (uint32_t)INADDR_ANY, kOther, kLinkLocal, own}) {
        int32_t fd = guest_socket(handle, 1);
        CHECK(guest_connect(handle, fd, port, ip) == kNetUnreach);
        CHECK(guest_close(handle, fd) == 0);
        fd = guest_socket(handle, 2);
        CHECK(guest_connect(handle, fd, port, ip) == kNetUnreach);
        CHECK(guest_sendto(handle, fd, port, ip) == kNetUnreach);
        CHECK(guest_close(handle, fd) == 0);
    }
    CHECK(!reached(service, SOCK_STREAM));
    close(service);

    // The nameserver NCL reports can be a resolver on the host. Only its DNS port is open to titles.
    if (uint32_t dns = net::host_interface().dns[0]; dns >> 24 == 127) {
        int32_t fd = guest_socket(handle, 2);
        CHECK(guest_connect(handle, fd, 54, dns) == kNetUnreach);
        CHECK(guest_connect(handle, fd, 53, dns) == 0);
        CHECK(guest_close(handle, fd) == 0);
    }

    // Another host is as reachable as for the host itself. A UDP connect sends nothing.
    int probe = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    remote.sin_addr.s_addr = htonl(0xC0000201);
    remote.sin_port = htons(9);
    if (connect(probe, (sockaddr *)&remote, sizeof remote) == 0) {
        int32_t fd = guest_socket(handle, 2);
        CHECK(guest_connect(handle, fd, 9, 0xC0000201) == 0);
        CHECK(guest_close(handle, fd) == 0);
    }
    close(probe);

    // A title connects to its own listener, on loopback and on the console's address.
    int32_t server = guest_socket(handle, 1);
    CHECK(guest_setopt(handle, server, -1, 0x0004, 1) == 0);
    CHECK(guest_bind(handle, server, 0, INADDR_ANY) == 0);
    port = guest_bound_port(handle, server);
    int32_t client = guest_socket(handle, 1);
    CHECK(guest_connect(handle, client, port) == kNetUnreach); // not listening yet
    CHECK(guest_listen(handle, server) == 0);
    for (uint32_t ip : {(uint32_t)INADDR_LOOPBACK, (uint32_t)INADDR_ANY, own}) {
        int32_t fd = guest_socket(handle, 1);
        CHECK(guest_connect(handle, fd, port, ip) == 0);
        CHECK(guest_close(handle, fd) == 0);
    }
    CHECK(guest_close(handle, server) == 0);
    CHECK(guest_connect(handle, client, port) == kNetUnreach);
    CHECK(guest_close(handle, client) == 0);

    // And sends datagrams between its sockets, answers included.
    int32_t receiver = guest_socket(handle, 2), sender = guest_socket(handle, 2);
    CHECK(guest_bind(handle, receiver, 0, INADDR_LOOPBACK) == 0);
    port = guest_bound_port(handle, receiver);
    CHECK(guest_sendto(handle, sender, port) == 4);
    CHECK(guest_recv(handle, receiver, 0, 8) == 4);
    // 0.0.0.0 is the sender's own address, so only a wildcard socket surely receives.
    CHECK(guest_sendto(handle, sender, port, INADDR_ANY) == kNetUnreach);
    CHECK(guest_close(handle, sender) == 0 && guest_close(handle, receiver) == 0);

    receiver = guest_socket(handle, 2);
    sender = guest_socket(handle, 2);
    CHECK(guest_bind(handle, receiver, 0, INADDR_ANY) == 0);
    port = guest_bound_port(handle, receiver);
    CHECK(guest_sendto(handle, sender, port) == 4);
    put_words(kBlock, {(uint32_t)receiver, 0});
    memset(host(kAnswer), 0, 16);
    put_vectors({{kBlock, 8}, {kData, 8}, {0, 0}, {0, 0}, {kAnswer, 16}});
    CHECK(ioctlv(handle, 0x0D, 1, 4) == 4);
    CHECK(guest_sendto(handle, receiver, guest_port(kAnswer)) == 4);
    CHECK(guest_recv(handle, sender, 0, 8) == 4);
    CHECK(guest_close(handle, sender) == 0 && guest_close(handle, receiver) == 0);

    // A host service keeps a port the guest shares or half takes.
    port = 0;
    service = host_socket(SOCK_DGRAM, INADDR_LOOPBACK, port);
    int32_t shared = guest_socket(handle, 2);
    CHECK(guest_setopt(handle, shared, -1, 0x0004, 1) == 0);
    CHECK(guest_bind(handle, shared, port, INADDR_ANY) == 0);
    CHECK(guest_sendto(handle, shared, port) == kNetUnreach);
    CHECK(guest_setopt(handle, shared, -1, 0x0004, 0) == 0);
    CHECK(guest_sendto(handle, shared, port) == kNetUnreach);
    CHECK(guest_connect(handle, shared, port) == kNetUnreach);
    CHECK(guest_close(handle, shared) == 0);
    int32_t beside = guest_socket(handle, 2);
    CHECK(guest_bind(handle, beside, port, kOther) == 0);
    CHECK(guest_sendto(handle, beside, port) == kNetUnreach);
    CHECK(guest_close(handle, beside) == 0);
    CHECK(!reached(service, SOCK_DGRAM));
    close(service);

    port = 0;
    service = host_socket(SOCK_STREAM, INADDR_LOOPBACK, port);
    beside = guest_socket(handle, 1);
    CHECK(guest_bind(handle, beside, port, kOther) == 0 && guest_listen(handle, beside) == 0);
    client = guest_socket(handle, 1);
    CHECK(guest_connect(handle, client, port) == kNetUnreach);
    CHECK(guest_close(handle, client) == 0 && guest_close(handle, beside) == 0);
    CHECK(!reached(service, SOCK_STREAM));
    close(service);

    // 0.0.0.0 is the sender's own address, so only a wildcard socket surely receives.
    if (own) {
        port = 0;
        service = host_socket(SOCK_DGRAM, own, port);
        receiver = guest_socket(handle, 2);
        CHECK(guest_bind(handle, receiver, port, INADDR_LOOPBACK) == 0);
        sender = guest_socket(handle, 2);
        CHECK(guest_bind(handle, sender, 0, own) == 0);
        CHECK(guest_sendto(handle, sender, port, INADDR_ANY) == kNetUnreach);
        CHECK(guest_close(handle, sender) == 0 && guest_close(handle, receiver) == 0);
        CHECK(!reached(service, SOCK_DGRAM));
        close(service);
    }

    // The host gets a copy of what it broadcasts or multicasts, so that goes only to a port that a guest
    // socket holds alone.
    std::vector<uint32_t> everyone = {0x7FFFFFFF, 0xFFFFFFFF, 0xE0000001, 0xE00000FB};
    if (uint32_t mask = net::host_interface().netmask; own && ~mask > 1) everyone.push_back(own | ~mask);
    port = 0;
    service = host_socket(SOCK_DGRAM, INADDR_ANY, port);
    receiver = guest_socket(handle, 2);
    CHECK(guest_bind(handle, receiver, 0, INADDR_ANY) == 0);
    for (uint32_t ip : everyone) {
        sender = guest_socket(handle, 2);
        CHECK(guest_setopt(handle, sender, -1, 0x0020, 1) == 0);
        CHECK(guest_sendto(handle, sender, port, ip) == kNetUnreach);
        CHECK(guest_connect(handle, sender, port, ip) == kNetUnreach);
        CHECK(guest_close(handle, sender) == 0);
    }
    CHECK(!reached(service, SOCK_DGRAM));
    close(service);
    sender = guest_socket(handle, 2);
    CHECK(guest_setopt(handle, sender, -1, 0x0020, 1) == 0);
    CHECK(guest_sendto(handle, sender, guest_bound_port(handle, receiver), 0x7FFFFFFF) == 4);
    CHECK(guest_recv(handle, receiver, 0, 8) == 4);
    CHECK(guest_close(handle, sender) == 0 && guest_close(handle, receiver) == 0);
    CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);
}

void test_offline() {
    int32_t handle = open_device("/dev/socket");
    CHECK(handle >= 0);
    int32_t fd = guest_socket(handle, 1);
    CHECK(fd >= 0 && guest_connect(handle, fd, 80) == kNetUnreach && guest_close(handle, fd) == 0);
    test_offline_sockets(handle);
    int32_t nssl = open_device("/dev/nsec/nssl");
    // NSSL needs no network until a connection, which needs a socket.
    put_words(kBlock, {0});
    CHECK(ioctl(nssl, 1, kBlock, 4) >= 0);
    TestCert test = make_cert();
    write_store(test);
    put_words(kBlock, {100});
    put_vectors({{kBlock, 4}, {0, 0}, {kAnswer, 8}});
    CHECK(ioctlv(nssl, 22, 1, 2) == 0 && ld32(kAnswer + 4) == test.der.size());
    X509_free(test.cert);
    EVP_PKEY_free(test.key);
}

} // namespace

int main(int argc, char **argv) {
    bool offline = argc > 1 && strcmp(argv[1], "offline") == 0;
    bool unset = argc > 1 && strcmp(argv[1], "default") == 0;
    bool policy = argc > 1 && strcmp(argv[1], "policy") == 0;
    // As a host started from a shell has it, whatever ran the test.
    signal(SIGPIPE, SIG_DFL);
    if (unset) unsetenv("RECOMP_NETWORK");
    else setenv("RECOMP_NETWORK", offline ? "0" : "1", 1);
    // The tests talk to host peers on loopback; `net_test policy` checks the default.
    if (policy) unsetenv("RECOMP_NETWORK_HOST");
    else setenv("RECOMP_NETWORK_HOST", "1", 1);
    char vol[] = "/tmp/net_test_XXXXXX";
    if (!mkdtemp(vol)) return 2;
    g_vol = vol;
    void *memory = mmap((void *)(PPC_DEFAULT_MEM_BASE + 0x10000000), 0x10000, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (memory == MAP_FAILED) {
        perror("mmap");
        std::filesystem::remove_all(vol);
        return 2;
    }
    // The window's last page and the first one past it.
    if (mmap((void *)(PPC_DEFAULT_MEM_BASE + 0xFFFFF000), 0x2000, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED) {
        perror("mmap");
        std::filesystem::remove_all(vol);
        return 2;
    }
    Process process;
    process.mem = (uint8_t *)PPC_DEFAULT_MEM_BASE;
    ProcessScope scope(&process);
    if (offline || unset) {
        test_offline();
    } else if (policy) {
        test_policy();
    } else {
        int32_t handle = open_device("/dev/socket");
        CHECK(handle >= 0);
        test_tcp(handle);
        test_session_close();
        test_server(handle);
        test_udp(handle);
        test_options(handle);
        test_dns(handle);
        test_window(handle);
        test_limits(handle);
        test_nssl(handle);
        CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);
        test_ncl();
    }
    std::filesystem::remove_all(vol);
    if (g_failures) fprintf(stderr, "%d checks failed\n", g_failures);
    else printf("net_test%s: ok\n", offline ? " offline" : unset ? " default" : policy ? " policy" : "");
    // The callback thread is still waiting on the stand-in lock.
    fflush(nullptr);
    _Exit(g_failures ? 1 : 0);
}
