// What net_host.h and platform.h give the runtime, the same on Linux and Windows: truncated datagrams,
// out-of-band data, SO_LINGER, reads of untouched pages, and commits of part of a page.
#include "check.h"
#include "net_host.h"
#include "platform.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
extern "C" __declspec(dllexport) bool exported_frame(platform::Location *location) {
    return platform::locate((const char *)&exported_frame + 1, *location);
}
#endif

namespace {

// Binds a socket to a free loopback port, whose address it returns.
sockaddr_in bind_loopback(int fd) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(fd, (sockaddr *)&address, sizeof address) == 0);
    socklen_t length = sizeof address;
    CHECK(getsockname(fd, (sockaddr *)&address, &length) == 0);
    return address;
}

// The events of `events` that are ready within the time.
short ready(int fd, short events, int timeout_ms) {
    pollfd entry{};
    entry.fd = fd;
    entry.events = events;
    const int count = net::poll(&entry, 1, timeout_ms);
    CHECK(count == (entry.revents != 0) && entry.events == events);
    return entry.revents;
}

void test_datagrams() {
    const int receiver = net::open_socket(SOCK_DGRAM), sender = net::open_socket(SOCK_DGRAM);
    const sockaddr_in to = bind_loopback(receiver), from = bind_loopback(sender);
    auto send = [&](const char *text) {
        CHECK(sendto(sender, text, strlen(text), 0, (const sockaddr *)&to, sizeof to) == (ssize_t)strlen(text));
        CHECK(ready(receiver, POLLIN, 5000) == POLLIN);
    };
    char data[16] = {};
    sockaddr_in address{};
    socklen_t length = sizeof address;
    auto receive = [&](size_t size, int flags) {
        memset(data, '-', sizeof data);
        address = {};
        length = sizeof address;
        return net::receive_from(receiver, data, size, flags | MSG_DONTWAIT, (sockaddr *)&address, &length);
    };
    // The start of a datagram that is too long, with its sender. The rest is dropped.
    send("datagram");
    CHECK(net::queued_bytes(receiver, true) == 8);
    CHECK(receive(4, MSG_PEEK) == 4 && memcmp(data, "data----", 8) == 0);
    CHECK(net::queued_bytes(receiver, true) == 8);
    CHECK(receive(4, 0) == 4 && memcmp(data, "data----", 8) == 0);
    CHECK(length == sizeof address && address.sin_port == from.sin_port);
    CHECK(net::queued_bytes(receiver, true) == 0);
    CHECK(receive(4, 0) == -1 && net::socket_errno() == EAGAIN);
    send("datagram");
    CHECK(receive(0, 0) == 0);
    send("short");
    CHECK(receive(sizeof data, 0) == 5 && memcmp(data, "short---", 8) == 0);
    net::close_socket(sender);
    net::close_socket(receiver);
}

void test_out_of_band() {
    const int listener = net::open_socket(SOCK_STREAM), client = net::open_socket(SOCK_STREAM);
    const sockaddr_in to = bind_loopback(listener);
    CHECK(listen(listener, 1) == 0);
    CHECK(net::connect(client, (const sockaddr *)&to, sizeof to) == 0 || net::socket_errno() == EINPROGRESS);
    CHECK(ready(listener, POLLIN, 5000) == POLLIN);
    const int server = net::accept_socket(listener, nullptr, nullptr);
    CHECK(server >= 0);
    CHECK(ready(client, POLLOUT, 5000) == POLLOUT);
    CHECK(ready(server, POLLIN | POLLPRI, 0) == 0);

    // Urgent data alone does not make a socket readable.
    char data[16];
    CHECK(send(client, "!", 1, MSG_OOB) == 1);
    CHECK(ready(server, POLLIN | POLLPRI, 5000) == POLLPRI);
    CHECK(ready(server, POLLIN, 0) == 0);
    CHECK(net::receive_from(server, data, sizeof data, MSG_OOB, nullptr, nullptr) == 1 && data[0] == '!');
    CHECK(net::receive_from(server, data, sizeof data, MSG_DONTWAIT, nullptr, nullptr) == -1 &&
          net::socket_errno() == EAGAIN);
    CHECK(ready(server, POLLIN | POLLPRI, 0) == 0);

    CHECK(send(client, "text", 4, 0) == 4);
    CHECK(ready(server, POLLIN | POLLPRI, 5000) == POLLIN);
    CHECK(net::queued_bytes(server, true) == 4);
    CHECK(net::receive_from(server, data, 1, MSG_DONTWAIT, nullptr, nullptr) == 1 && data[0] == 't');
    CHECK(net::queued_bytes(server, true) == 3);
    CHECK(net::receive_from(server, data, sizeof data, MSG_DONTWAIT, nullptr, nullptr) == 3 && !memcmp(data, "ext", 3));
    CHECK(net::queued_bytes(server, true) == 0);
    net::close_socket(client);
    net::close_socket(server);
    net::close_socket(listener);
}

void test_linger() {
    const int fd = net::open_socket(SOCK_STREAM);
    // The option as the host then has it.
    auto set = [fd](uint32_t on, uint32_t seconds) {
        linger option = net::linger_option(on, seconds);
        CHECK(setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&option, sizeof option) == 0);
        socklen_t length = sizeof option;
        CHECK(getsockopt(fd, SOL_SOCKET, SO_LINGER, (char *)&option, &length) == 0);
        return option;
    };
    CHECK(set(1, 5).l_onoff && set(1, 5).l_linger == 5);
    CHECK(set(1, 0).l_onoff && set(1, 0).l_linger == 0);
    // A time of 0 would reset the connection on close.
    CHECK(set(1, 0xFFFF).l_linger == 0xFFFF);
#ifdef _WIN32
    CHECK(set(1, 0x10000).l_linger == 0xFFFF);
#else
    CHECK(set(1, 0x10000).l_linger == 0x10000);
#endif
    CHECK(set(0x10000, 5).l_onoff);
    CHECK(!set(0, 0).l_onoff);
    net::close_socket(fd);
}

#ifdef _WIN32
// Closing frees the socket even with a linger time and unsent data, for which Winsock can refuse.
void test_close() {
    const int listener = net::open_socket(SOCK_STREAM), client = net::open_socket(SOCK_STREAM);
    const sockaddr_in to = bind_loopback(listener);
    CHECK(listen(listener, 1) == 0);
    CHECK(net::connect(client, (const sockaddr *)&to, sizeof to) == 0 || net::socket_errno() == EINPROGRESS);
    CHECK(ready(client, POLLOUT, 5000) == POLLOUT);
    const linger option = net::linger_option(1, 5);
    CHECK(setsockopt(client, SOL_SOCKET, SO_LINGER, (const char *)&option, sizeof option) == 0);
    static char data[1 << 16];
    int sent = 0;
    for (int i = 0; i < 4096; i++) {
        sent = send(client, data, sizeof data, 0);
        if (sent <= 0) break;
    }
    CHECK(sent == -1 && net::socket_errno() == EAGAIN);
    net::close_socket(client);
    int type;
    socklen_t length = sizeof type;
    CHECK(getsockopt(client, SOL_SOCKET, SO_TYPE, (char *)&type, &length) != 0 && WSAGetLastError() == WSAENOTSOCK);
    net::close_socket(listener);
}
#endif

void test_untouched_pages() {
    constexpr uint64_t kSize = 1 << 20, kPage = 0x40000;
    uint8_t *memory = platform::map(kSize);
    CHECK(memory != nullptr);
    if (!memory) return;
    uint32_t word = ~0u;
    CHECK(platform::read_memory(memory + kPage, &word, sizeof word) && word == 0);
    memory[kPage - 1] = 0x12;
    memory[0x80000] = 0x34;
    uint8_t bytes[2] = {0xFF, 0xFF};
    CHECK(platform::read_memory(memory + kPage - 1, bytes, sizeof bytes) && bytes[0] == 0x12 && bytes[1] == 0);
    CHECK(platform::read_memory(memory + 0x80000, bytes, sizeof bytes) && bytes[0] == 0x34 && bytes[1] == 0);
    platform::unmap(memory, kSize);
    CHECK(!platform::read_memory(memory, &word, sizeof word));
}

void test_covering_pages() {
    auto covers = [](uint64_t at, uint64_t size, uint64_t page_size, uint64_t begin, uint64_t end) {
        const platform::PageRange pages = platform::covering_pages(at, size, page_size);
        return pages.begin == begin && pages.end == end;
    };
    constexpr uint64_t kBase = 0x100000000;
    // Guest pages on a host with the same page size.
    CHECK(covers(kBase + 0x1000, 0x1000, 0x1000, kBase + 0x1000, kBase + 0x2000));
    CHECK(covers(kBase + 0x1FFF, 2, 0x1000, kBase + 0x1000, kBase + 0x3000));
    // Guest pages on a host with 16 KiB pages.
    CHECK(covers(kBase + 0x1000, 0x1000, 0x4000, kBase, kBase + 0x4000));
    CHECK(covers(kBase + 0x3000, 0x2000, 0x4000, kBase, kBase + 0x8000));
    CHECK(covers(kBase + 0x4000, 0x4000, 0x4000, kBase + 0x4000, kBase + 0x8000));
    // The last guest page stays within the 4 GiB window.
    CHECK(covers(kBase + 0xFFFFF000, 0x1000, 0x4000, kBase + 0xFFFFC000, kBase + 0x100000000));
    CHECK(covers(kBase + 0x5000, 0, 0x4000, kBase + 0x4000, kBase + 0x4000));
}

void test_commit() {
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const uint64_t page = info.dwPageSize;
#else
    const uint64_t page = sysconf(_SC_PAGESIZE);
#endif
    // Low enough for ARM64 hosts with 39-bit addresses.
    uint8_t *memory = platform::reserve_fixed(0x700000000, 4 * page);
    CHECK(memory != nullptr);
    if (!memory) return;
    // Two bytes across a page boundary commit both pages whole, and no others.
    CHECK(platform::commit(memory + 2 * page - 1, 2));
    uint8_t byte = 0xFF;
    CHECK(platform::read_memory(memory + page, &byte, 1) && byte == 0);
    CHECK(platform::read_memory(memory + 3 * page - 1, &byte, 1) && byte == 0);
    CHECK(!platform::read_memory(memory + page - 1, &byte, 1));
    CHECK(!platform::read_memory(memory + 3 * page, &byte, 1));
    // Committing again keeps what the pages hold.
    if (platform::read_memory(memory + page, &byte, 1)) {
        memory[page] = 0x12;
        CHECK(platform::commit(memory + page + page / 4, page / 4) && memory[page] == 0x12);
    }
    platform::unmap(memory, 4 * page);
}

} // namespace

int main() {
#ifdef _WIN32
    WSADATA data;
    CHECK(WSAStartup(MAKEWORD(2, 2), &data) == 0);
#endif
    test_datagrams();
    test_out_of_band();
    test_linger();
#ifdef _WIN32
    test_close();
    platform::Location location;
    CHECK(exported_frame(&location));
    CHECK(location.symbol && !strcmp(location.symbol, "exported_frame"));
    CHECK(location.symbol_address == (void *)&exported_frame);
    CHECK(platform::locate((void *)&WSAStartup, location));
    CHECK(!location.symbol && !location.symbol_address);
#endif
    test_untouched_pages();
    test_covering_pages();
    test_commit();
    if (g_failures) return 1;
    puts("platform_test: ok");
}
