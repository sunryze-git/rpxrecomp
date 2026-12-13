// Exercise Cafe against a local AppHook peer without a wireless adapter.
#include "barista.h"
#include "display_gamepad.h"
#include <array>
#include <cassert>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace display;

void log_line(const char *, ...) {}

namespace {
struct Packet {
    uint32_t magic = 0x3147554d, type = 5, id = 0, offset = 0;
    uint8_t bytes[16384]{};
};

template<class F> void until(F condition) {
    for (int i = 0; i < 1000; ++i) {
        if (condition()) return;
        std::this_thread::sleep_for(3ms);
    }
    assert(false && "Barista timeout");
}

int accept_client(int listener) {
    pollfd event{listener, POLLIN, 0};
    assert(poll(&event, 1, 3000) == 1);
    int fd = accept(listener, nullptr, nullptr);
    assert(fd >= 0);
    return fd;
}

size_t receive(int fd, Packet &packet) {
    pollfd event{fd, POLLIN, 0};
    assert(poll(&event, 1, 2000) == 1);
    ssize_t n = recv(fd, &packet, sizeof packet, MSG_TRUNC);
    assert(n >= 16 && n <= ssize_t(sizeof packet) && packet.magic == 0x3147554d);
    return n - 16;
}

void inputs(int fd, barista::Client &client) {
    Packet report;
    auto set = [&](int offset, int value) {
        report.bytes[offset] = value;
        report.bytes[offset + 1] = value >> 8;
    };
    report.bytes[1] = 255;
    report.bytes[2] = 0x80;
    report.bytes[3] = 0x21;
    report.bytes[80] = 0xc0;
    report.bytes[83] = 1;
    set(6, 3200);
    set(8, 2048);
    set(10, 2050);
    set(12, 900);
    for (int i = 0; i < 10; ++i) {
        set(36 + i * 4, 2036);
        set(38 + i * 4, 2095);
    }
    report.bytes[37] |= 0x10;
    float motion[] = {0.25f, 1, -0.5f, 180, 90, -360};
    memcpy(report.bytes + 128, motion, sizeof motion);
    assert(send(fd, &report, 168, 0) == 168);
    until([&] { return client.input(0.1f).has_value(); });
    auto sample = *client.input(0.1f);
    assert(client.status() == 3);
    assert(sample.pad.buttons == (pad::kA | pad::kL | pad::kStickL | pad::kStickR |
                                  pad::kLeftStickRight | pad::kRightStickDown));
    assert(sample.pad.left_x > 0.99f && sample.pad.right_y == -1);
    assert(sample.touch && sample.touch->x == 640 && sample.touch->y == 360);
    assert(sample.motion.acc.x == 0.25f && sample.motion.acc.y == -1 && sample.motion.acc.z == -0.5f);
    assert(sample.motion.gyro.x == -0.5f && sample.motion.gyro.y == 0.25f && sample.motion.gyro.z == 1);
    report.bytes[1] = report.bytes[2] = report.bytes[80] = report.bytes[83] = 0;
    report.bytes[37] &= 15;
    set(19, -7845);
    set(24, 38500);
    set(27, 19250);
    set(21, 7700);
    assert(send(fd, &report, 144, 0) == 144);
    until([&] { auto s = client.input(0.1f); return s && !s->touch && !(s->pad.buttons & pad::kA); });
    const auto raw = client.input(0.1f)->motion;
    assert(client.status() == 4);
    assert(std::abs(raw.acc.y + 1) < 0.001f);
    assert(std::abs(raw.gyro.x + 300.f / 360) < 0.001f && std::abs(raw.gyro.y - 150.f / 360) < 0.001f);
    assert(std::abs(raw.gyro.z + 60.f / 360) < 0.001f);
    until([&] { return !client.input(0.1f); });
    assert(client.status() == 2);
}

void outputs(int fd, barista::Client &client) {
    std::vector<uint8_t> image(854 * 480 * 4);
    for (size_t i = 0; i < image.size(); i += 4) image[i] = 255;
    client.video(std::move(image));
    client.vibrate(true);
    barista::audio.push(std::array<int16_t, 2>{0x1234, -2});
    bool motor = false, audio = false;
    std::vector<uint8_t> video;
    uint32_t frame = 0;
    for (int i = 0; i < 100 && !(motor && audio && video.size() == 622080); ++i) {
        Packet packet;
        size_t bytes = receive(fd, packet);
        if (packet.type == 7 && bytes == 1 && packet.bytes[0] == 1) motor = true;
        if (packet.type == 4) {
            assert(bytes == 4 && !memcmp(packet.bytes, "\x34\x12\xfe\xff", 4));
            audio = true;
        }
        if (packet.type == 1) {
            if (video.empty()) frame = packet.id;
            assert(packet.id == frame && packet.offset == video.size());
            video.insert(video.end(), packet.bytes, packet.bytes + bytes);
        }
    }
    assert(motor && audio && video.size() == 622080);
    constexpr int luma = 864 * 480;
    for (int pixel : {0, 853, 863, luma - 1}) assert(std::abs(video[pixel] - 82) <= 2);
    assert(std::abs(video[luma] - 90) <= 2 && std::abs(video[luma * 5 / 4 - 1] - 90) <= 2);
    assert(std::abs(video.back() - 240) <= 2);
}
} // namespace

int main() {
    char dir[] = "/tmp/cafe-pad-XXXXXX";
    assert(mkdtemp(dir));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof address.sun_path, "%s/media.sock", dir);
    int listener = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    assert(listener >= 0 && !bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof address));
    assert(!listen(listener, 1));
    {
        barista::Client client(address.sun_path);
        int fd = accept_client(listener);
        Packet packet;
        assert(receive(fd, packet) == 1 && packet.type == 3 && packet.id == 0x31554d49 && packet.bytes[0]);
        inputs(fd, client);
        outputs(fd, client);
        Packet malformed;
        assert(send(fd, &malformed, 143, 0) == 143);
        until([&] { return !client.connected(); });
        close(fd);
        fd = accept_client(listener);
        assert(receive(fd, packet) == 1 && packet.type == 3);
        assert(!client.input(0));
        close(fd);
    }
    assert(!barista::audio.active());
    close(listener);
    unlink(address.sun_path);
    rmdir(dir);
    puts("barista_test: ok");
}
