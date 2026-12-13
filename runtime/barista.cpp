// Barista AppHook media protocol, Linux MUG1. The service owns the radio and the encoder.
#include "barista.h"
#include "display_gamepad.h"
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
using Clock = std::chrono::steady_clock;
constexpr uint32_t kMagic = 0x3147554d, kImu = 0x31554d49;
enum Type : uint32_t { Video = 1, Active = 3, Pcm = 4, Input = 5, Reject = 6, Rumble = 7 };
struct Header {
    uint32_t magic, type, id, offset;
};
static_assert(sizeof(Header) == 16 && std::endian::native == std::endian::little);
constexpr size_t kChunk = 16384, kPitch = 864;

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

bool convert(std::span<const uint8_t> rgba, std::vector<uint8_t> &yuv) {
    if (rgba.size() != kWidth * kHeight * 4) return false;
    yuv.resize(kPitch * kHeight * 3 / 2);
    if (!SDL_ConvertPixels(kWidth, kHeight, SDL_PIXELFORMAT_RGBA32, rgba.data(), kWidth * 4,
                           SDL_PIXELFORMAT_IYUV, yuv.data(), kPitch)) {
        log_line("GamePad: video conversion failed (%s)", SDL_GetError());
        yuv.clear();
        return false;
    }
    // The encoder consumes whole macroblocks. Repeat the last visible column in each plane.
    auto row = yuv.begin();
    for (int subsample : {1, 2, 2}) {
        for (int y = 0; y < kHeight / subsample; ++y) {
            auto edge = row + kWidth / subsample;
            std::fill(edge, row + kPitch / subsample, edge[-1]);
            row += kPitch / subsample;
        }
    }
    return true;
}

int16_t axis(const uint8_t *p) {
    int raw = p[0] | (p[1] << 8);
    return std::clamp(raw - 2050, -1150, 1150) * 32767 / 1150;
}

std::optional<pad::Touch> touch(const uint8_t *p) {
    int x = 0, y = 0, pressure = 0;
    for (int i = 0; i < 10; ++i, p += 4) {
        x += p[0] | ((p[1] & 15) << 8);
        y += p[2] | ((p[3] & 15) << 8);
        if (i < 4) pressure |= p[1] & 0x70;
    }
    if (!pressure) return {};
    // Nominal libdrc calibration anchors. Panel Y runs up from the bottom.
    auto point = [](float v, int pixels, int extent) {
        return uint16_t(std::clamp(int(v * extent / pixels), 0, extent - 1));
    };
    return pad::Touch{point(20 + (x / 10.f - 195) * 814 / 3682, kWidth, 1280),
                      point(20 + (3818 - y / 10.f) * 440 / 3445, kHeight, 720)};
}

void decode(pad::Sample &sample, std::span<const uint8_t> data, float seconds) {
    auto p = data.data();
    auto &state = sample.pad;
    state.buttons = (p[2] << 8) | (p[3] & 0xfe);
    if (p[80] & 0x80) state.buttons |= pad::kStickL;
    if (p[80] & 0x40) state.buttons |= pad::kStickR;
    if (p[80] & 0x20) state.buttons |= 0x10000; // TV
    state.left_x = axis(p + 6) / 32767.f;
    state.left_y = axis(p + 8) / 32767.f;
    state.right_x = axis(p + 10) / 32767.f;
    state.right_y = axis(p + 12) / 32767.f;
    sample.touch = touch(p + 36);

    // IMU1 reports calibrated SDL axes. Legacy reports carry signed 16/24-bit UIC samples.
    auto accel = [&](int i) { return int16_t(p[i] | p[i + 1] << 8) / (800.f * SDL_STANDARD_GRAVITY); };
    auto gyro = [&](int i) {
        int raw = p[i] | p[i + 1] << 8 | p[i + 2] << 16;
        return ((raw ^ 0x800000) - 0x800000) * (1200.f / 154000);
    };
    pad::Vec3 gravity{-accel(17), -accel(19), accel(15)}, rate{gyro(24), gyro(27), gyro(21)};
    if (data.size() == 152) {
        float values[6];
        std::memcpy(values, p + 128, sizeof values);
        auto [ax, ay, az, gx, gy, gz] = values;
        if (std::abs(ax) <= 16 && std::abs(ay) <= 16 && std::abs(az) <= 16 &&
            std::abs(gx) <= 100000 && std::abs(gy) <= 100000 && std::abs(gz) <= 100000) {
            gravity = {ax, ay, az};
            rate = {gx, gy, gz};
        }
    }
    // Match Aim::sensor's conversion from SDL to VPAD axes, with turns as the angular unit.
    gravity.y = -gravity.y;
    rate = pad::Vec3{-rate.x, rate.y, -rate.z} * (1.f / 360);
    auto &motion = sample.motion;
    if (seconds > 0 && seconds <= 0.1f) motion.move(rate * seconds, seconds);
    motion.gyro = rate;
    motion.acc = gravity;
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
                if (!convert(rgba, yuv)) return;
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
