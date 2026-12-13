// Barista AppHook media protocol, Linux MUG1. The service owns the radio and the encoder.
#include "barista.h"
#include "drc_report.h"
#include "runtime.h"
#include <algorithm>
#include <bit>
#include <cstring>
#ifdef __linux__
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace display::barista {
#ifdef __linux__
namespace {
using namespace std::chrono_literals;
using drc::convert, drc::decode;
using Clock = std::chrono::steady_clock;
constexpr uint32_t kMagic = 0x3147554d, kImu = 0x31554d49;
enum Type : uint32_t { Video = 1, Active = 3, Pcm = 4, Input = 5, Reject = 6, Rumble = 7 };
struct Header {
    uint32_t magic, type, id, offset;
};
static_assert(sizeof(Header) == 16 && std::endian::native == std::endian::little);
constexpr size_t kChunk = 16384;

bool send_packet(int fd, Type type, std::span<const uint8_t> data, uint32_t id = 0, uint32_t offset = 0) {
    Header header{kMagic, type, id, offset};
    iovec parts[] = {{&header, sizeof header}, {const_cast<uint8_t *>(data.data()), data.size()}};
    msghdr message{};
    message.msg_iov = parts;
    message.msg_iovlen = 2;
    const auto deadline = Clock::now() + 100ms;
    for (;;) {
        auto sent = sendmsg(fd, &message, MSG_NOSIGNAL);
        if (sent >= 0) return sent == ssize_t(sizeof header + data.size());
        if (errno == EINTR) continue;
        if (errno != EAGAIN || type == Video) return false;
        // A partial frame can fill the socket just before sound or a heartbeat is due.
        if (Clock::now() >= deadline) {
            log_line("GamePad: Barista stopped draining the media socket");
            return false;
        }
        pollfd event{fd, POLLOUT, 0};
        if (poll(&event, 1, 2) < 0 && errno != EINTR) return false;
    }
}
} // namespace

std::string socket_path() {
    if (const char *path = getenv("BARISTA_MUG_SOCKET"); path && *path) return path;
    return "/run/barista/media-" + std::to_string(getuid()) + ".sock";
}

Client::Client(std::string endpoint)
    : worker([this, endpoint](std::stop_token stop) { run(stop, endpoint); }) {}

void Client::run(std::stop_token stop, std::string endpoint) {
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (endpoint.size() >= sizeof addr.sun_path) {
        log_line("GamePad: Barista socket path is too long");
        return;
    }
    std::memcpy(addr.sun_path, endpoint.c_str(), endpoint.size() + 1);
    int last_error = 0;
    while (!stop.stop_requested()) {
        int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        if (fd >= 0 && connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) == 0) {
            // Match AppHook's buffer request so a frame fits even when the encoder is busy.
            int bytes = 2 * 1024 * 1024;
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof bytes);
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof bytes);
            last_error = 0;
            log_line("GamePad: connected to Barista at %s", endpoint.c_str());
            linked = true;
            audio.enable(true);
            exchange(fd, stop);
            linked = false;
            audio.enable(false);
            std::lock_guard guard(mutex);
            received = {};
            latest = {};
            pending.clear();
            log_line("GamePad: disconnected from Barista");
        } else if (errno != last_error) {
            last_error = errno;
            log_line("GamePad: waiting for Barista at %s (%s)", endpoint.c_str(), strerror(last_error));
        }
        if (fd >= 0) close(fd);
        for (int i = 0; i < 50 && !stop.stop_requested(); ++i) std::this_thread::sleep_for(20ms);
    }
}

void Client::exchange(int fd, std::stop_token stop) {
    Clock::time_point heartbeat{};
    std::vector<uint8_t> rgba, yuv;
    std::vector<int16_t> pcm;
    uint32_t frame = 0;
    size_t offset = 0;
    bool motor = false;
    uint16_t sequence = 0;
    while (!stop.stop_requested()) {
        auto now = Clock::now();
        uint8_t active = 1, buzz = rumble.load();
        if (now >= heartbeat || buzz != motor) {
            if (!send_packet(fd, Active, {&active, 1}, kImu) || !send_packet(fd, Rumble, {&buzz, 1})) return;
            motor = buzz;
            heartbeat = now + 100ms;
        }
        audio.take(pcm);
        if (!pcm.empty() && !send_packet(fd, Pcm, {reinterpret_cast<uint8_t *>(pcm.data()), pcm.size() * 2}))
            return;
        if (offset == yuv.size()) {
            rgba.clear();
            {
                std::lock_guard guard(mutex);
                rgba.swap(pending);
            }
            if (!rgba.empty()) {
                if (!convert(rgba, yuv)) {
                    log_line("GamePad: video conversion failed (%s)", SDL_GetError());
                    return;
                }
                ++frame;
                offset = 0;
            }
        }
        while (offset < yuv.size()) {
            auto part = std::span(yuv).subspan(offset, std::min(kChunk, yuv.size() - offset));
            if (!send_packet(fd, Video, part, frame, offset)) {
                if (errno == EAGAIN) break;
                return;
            }
            offset += part.size();
        }
        pollfd event{fd, short(POLLIN | (offset < yuv.size() ? POLLOUT : 0)), 0};
        if (poll(&event, 1, 2) < 0 && errno != EINTR) return;
        if (!(event.revents & POLLIN)) {
            if (event.revents & (POLLHUP | POLLERR | POLLNVAL)) return;
            continue;
        }
        struct { Header header; uint8_t payload[kChunk]; } packet;
        ssize_t n = recv(fd, &packet, sizeof packet, MSG_TRUNC);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n < ssize_t(sizeof(Header)) || n > ssize_t(sizeof packet) || packet.header.magic != kMagic) return;
        n -= sizeof(Header);
        if (packet.header.type == Reject) {
            log_line("GamePad: Barista rejected Cafe (%.*s)", int(n), reinterpret_cast<char *>(packet.payload));
            return;
        }
        if (packet.header.type != Input || packet.header.offset || (n != 128 && n != 152)) return;
        now = Clock::now();
        const uint16_t next = packet.payload[0] << 8 | packet.payload[1];
        std::lock_guard guard(mutex);
        if (now - received > 500ms) {
            latest = {};
            received = {};
            log_line("GamePad: receiving input");
        } else if (sequence == next) continue;
        decode(latest, {packet.payload, size_t(n)}, std::chrono::duration<float>(now - received).count());
        streaming = !(packet.payload[83] & 1);
        sequence = next;
        received = now;
    }
}

void Client::video(std::vector<uint8_t> rgba) {
    std::lock_guard guard(mutex);
    pending = std::move(rgba);
}

int Client::status() {
    std::lock_guard guard(mutex);
    if (!linked) return 1;
    if (received == Clock::time_point{} || Clock::now() - received > 500ms) return 2;
    return streaming ? 4 : 3;
}

std::optional<pad::Sample> Client::input(float deadzone) {
    std::lock_guard guard(mutex);
    if (!linked || received == Clock::time_point{} || Clock::now() - received > 500ms) return {};
    auto result = latest;
    auto &s = result.pad;
    pad::stick(std::lround(s.left_x * 32767), std::lround(-s.left_y * 32767), s.left_x, s.left_y, deadzone);
    pad::stick(std::lround(s.right_x * 32767), std::lround(-s.right_y * 32767), s.right_x, s.right_y, deadzone);
    s.buttons |= pad::directions(s);
    return result;
}
#endif
} // namespace display::barista
