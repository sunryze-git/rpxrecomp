// Adapted from Barista's RuntimeTransport (https://github.com/BetaZay/Barista), GPLv2. See drh/README.md.
#include "drh_transport.h"
#ifdef __linux__
#include "drh/monitor_tsf_clock.h"
#include "drh/monitor_tsf_sample.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <stdexcept>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <arpa/inet.h>
#include <netinet/in.h>

namespace drh {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using barista::drh::MotionCalibration;

constexpr size_t kCommandHeaderSize = 8;
constexpr auto kCommandTimeout = 1s;
constexpr int kCommandMaxAttempts = 10;
constexpr auto kTrafficTimeout = 3s;
constexpr int kMediaSocketPriority = 5, kMediaIpTos = 0xa0;
constexpr size_t kMaxCommandPacket = 1024;
// IOS-PAD's error for a request of the wrong size (console.md 1.4).
constexpr int32_t kCdcBadSize = int32_t(0xFFEE0067);

uint16_t ReadLe16(const uint8_t *data) { return data[0] | (data[1] << 8); }
uint32_t ReadLe32(const uint8_t *data) { return ReadLe16(data) | (uint32_t(ReadLe16(data + 2)) << 16); }
void WriteLe16(uint8_t *data, uint16_t value) {
    data[0] = uint8_t(value);
    data[1] = uint8_t(value >> 8);
}

int64_t SteadyMicroseconds() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

std::optional<uint64_t> ReadRadiotapTsf(std::span<const uint8_t> packet) {
    // Radiotap version, pad, length, then one or more presence words. TSFT is field zero and is
    // aligned to an eight-byte boundary from the start of the radiotap header.
    if (packet.size() < 8 || packet[0] != 0) return std::nullopt;
    const size_t length = ReadLe16(packet.data() + 2);
    if (length < 8 || length > packet.size() || (ReadLe32(packet.data() + 4) & 1u) == 0) return std::nullopt;
    size_t offset = 4;
    uint32_t presence;
    do {
        if (offset + 4 > length) return std::nullopt;
        presence = ReadLe32(packet.data() + offset);
        offset += 4;
    } while (presence & 0x80000000u);
    offset = (offset + 7u) & ~size_t{7u};
    if (offset + sizeof(uint64_t) > length) return std::nullopt;
    return ReadLe32(packet.data() + offset) | (uint64_t(ReadLe32(packet.data() + offset + 4)) << 32);
}

std::vector<uint8_t> BuildCommand(uint16_t type, uint16_t query_type, uint16_t sequence,
                                  std::span<const uint8_t> payload) {
    std::vector<uint8_t> packet(kCommandHeaderSize + payload.size());
    WriteLe16(packet.data(), type);
    WriteLe16(packet.data() + 2, query_type);
    WriteLe16(packet.data() + 4, uint16_t(payload.size()));
    WriteLe16(packet.data() + 6, sequence);
    std::copy(payload.begin(), payload.end(), packet.begin() + kCommandHeaderSize);
    return packet;
}

// Generic header bytes 2 and 3 hold the 12-bit txid, then the fragment bit IOS-PAD always sets.
void StampTxid(std::span<uint8_t> packet, uint16_t txid) {
    packet[2] = uint8_t(txid >> 4);
    packet[3] = uint8_t(txid << 4 | 0x08);
}
uint16_t Txid(std::span<const uint8_t> packet) { return (packet[2] << 4 | packet[3] >> 4) & 0xfff; }

// Generic peripheral commands: final fragment, query flag, destination DRC0 (0x40).
std::vector<uint8_t> BuildUicConfigQuery() {
    // Service 5, read EEPROM/config method 6.
    return {0x7e, 0x01, 0x00, 0x08, 0x00, 0x40, 0x05, 0x06, 0x00, 0x00, 0x00, 0x00};
}

std::vector<uint8_t> BuildLcdBrightnessCommand(uint8_t level) {
    // Service 5 method 0x14, one-byte level.
    return {0x7e, 0x01, 0x00, 0x08, 0x00, 0x40, 0x05, 0x14,
            0x00, 0x00, 0x00, 0x01, uint8_t(std::clamp<int>(level, 1, 5))};
}

// The real console's camera start-up: it reads a system-service value (method 9; the GamePad answered
// 0002 07de) and writes it back as 0002 0fbc (method 8) before it sets the camera bits of the UVC/UAC
// request. Observed with a Wii U opening its camera; the value's meaning is unknown.
std::vector<uint8_t> BuildCameraReadCommand() {
    return {0x7e, 0x01, 0x00, 0x08, 0x00, 0x40, 0x04, 0x09, 0x00, 0x00, 0x00, 0x00};
}

std::vector<uint8_t> BuildCameraWriteCommand() {
    return {0x7e, 0x01, 0x00, 0x08, 0x00, 0x40, 0x04, 0x08, 0x00, 0x00, 0x00, 0x04,
            0x00, 0x02, 0x0f, 0xbc};
}

// UVC/UAC request bytes 18-47, the camera's image settings, as the real console sends them while its
// camera is open. With them left at zero the camera runs but every frame is black.
constexpr std::array<uint8_t, 30> kConsoleCameraSettings{
    0x00, 0x02, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x70, 0x00, 0x00, 0x00, 0x40,
    0x40, 0x03, 0x00, 0x2d, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};

std::vector<uint8_t> BuildUvcUacQuery() {
    std::vector<uint8_t> payload(48);
    // Authenticated real-console capture uses little endian for these fields.
    WriteLe16(payload.data() + 12, 16000);
    return payload;
}

// A media switch an application set, or Unset to follow the GamePad's reply.
enum class MediaSwitch : int8_t { Unset = -1, Off = 0, On = 1 };

enum class Kind { Uic, Uvc, Lcd, Camera, Generic };
enum class Stage { Idle, AwaitingAck, AwaitingReply };
enum class Camera { Off, Reading, Writing, On };

bool ValidateGenericReply(std::span<const uint8_t> payload, uint8_t service, uint8_t method,
                          size_t inner_size, std::string &reason) {
    if (payload.size() != 12 + inner_size) {
        reason = "generic reply size " + std::to_string(payload.size());
        return false;
    }
    if (payload[0] != 0x7e || payload[1] != 0x01 || payload[6] != service || payload[7] != method ||
        payload[8] != 0 || payload[9] != 0 || ((payload[10] << 8) | payload[11]) != int(inner_size)) {
        reason = "generic-command header mismatch";
        return false;
    }
    return true;
}

bool ValidateReply(Kind kind, std::span<const uint8_t> payload, std::string &reason) {
    switch (kind) {
    case Kind::Uic: return ValidateGenericReply(payload, 0x05, 0x06, 0x304, reason);
    case Kind::Lcd: return ValidateGenericReply(payload, 0x05, 0x14, 0, reason);
    case Kind::Camera:
        if (payload.size() > 7 && payload[7] == 0x09) return ValidateGenericReply(payload, 0x04, 0x09, 4, reason);
        return ValidateGenericReply(payload, 0x04, 0x08, 0, reason);
    case Kind::Uvc:
        if (payload.size() == 16) return true;
        reason = "UVC/UAC reply size " + std::to_string(payload.size());
        return false;
    case Kind::Generic: return true;
    }
    return false;
}

void SynchronizeUvcUacRequest(std::vector<uint8_t> &request, std::span<const uint8_t> response,
                              MediaSwitch microphone, MediaSwitch camera) {
    // Compatibility experiment: the real console changes byte 0 from 0 to 1 after its first exchange.
    // Its precise meaning remains unconfirmed.
    request[0] = 1;
    // Both response and request volume fields are little endian in the authenticated real-console
    // capture (unlike the old libdrc request code).
    WriteLe16(request.data() + 6, ReadLe16(response.data()));
    WriteLe16(request.data() + 8, ReadLe16(response.data() + 2));
    request[4] = microphone == MediaSwitch::Unset ? response[12] != 0 : microphone == MediaSwitch::On;
    request[16] = response[13];
    request[17] = response[14] != 0;
    // The camera runs with byte 16 set, 17 clear and the console's image settings, as the real console
    // sends once its camera is open. While it runs the GamePad reports byte 13 as set, so turning it
    // off must clear byte 16 rather than echo the reply.
    if (camera == MediaSwitch::On) {
        request[16] = 1;
        request[17] = 0;
        std::copy(kConsoleCameraSettings.begin(), kConsoleCameraSettings.end(), request.begin() + 18);
    } else if (camera == MediaSwitch::Off) {
        request[16] = 0;
    }
}

struct Transaction {
    Kind kind = Kind::Generic;
    uint16_t query_type = 0, sequence = 0, txid = 0;
    std::vector<uint8_t> payload;
    Stage stage = Stage::Idle;
    int attempts = 0;
    Clock::time_point last_sent{}, next_due{}, deadline = Clock::time_point::max();
    std::chrono::milliseconds retry = kCommandTimeout;
    uint64_t generation = 0;
    std::function<void(CdcReply)> done;
};

struct Request {
    std::vector<uint8_t> packet;
    std::chrono::milliseconds timeout;
    Clock::time_point submitted;
    std::function<void(CdcReply)> done;
};

void Complete(std::function<void(CdcReply)> &done, int32_t result, std::vector<uint8_t> packet = {}) {
    if (done) std::exchange(done, nullptr)(CdcReply{result, std::move(packet)});
}
} // namespace

struct Transport::Impl {
    Sockets fds;
    int wake = -1;
    sockaddr_in peer{};
    Peer ports;
    InputHandler on_input;
    std::thread thread;
    std::atomic_bool stopping{false}, associated{false}, left{false}, ready{false}, session{false}, link_reset{false};
    std::atomic_bool resync{false}, waiting{true}, battery_valid{false};
    std::atomic_uint8_t battery{0}, power_status{0}, volume{0};
    std::atomic_uint64_t retries{0}, timeouts{0}, input_packets{0}, video_sent{0}, audio_sent{0},
        send_errors{0}, resyncs{0};
    std::atomic<MediaSwitch> requested_camera{MediaSwitch::Unset}, requested_microphone{MediaSwitch::Unset};
    std::atomic_uint8_t requested_brightness{3};
    std::atomic_uint64_t brightness_generation{0};
    std::atomic_bool refresh_uic{false};

    std::mutex stop_mutex;
    mutable std::mutex mutex; // submitted and closed
    std::deque<Request> submitted;
    bool closed = false;

    mutable std::mutex data_mutex; // input report and calibration
    std::vector<uint8_t> report;
    Clock::time_point report_at{};
    MotionCalibration calibration;

    mutable std::mutex clock_mutex;
    barista::drh::MonitorTsfClock monitor_clock;
    Clock::time_point clock_origin = Clock::now();

    // Worker state.
    Clock::time_point last_traffic{};
    uint16_t next_sequence = 0, next_txid = 0;
    std::optional<Transaction> active;
    std::deque<Transaction> queue;
    Transaction uvc;
    std::array<bool, 5> inflight{};
    std::array<Clock::time_point, 5> retry_at{};
    bool uic_seen = false, uvc_seen = false, input_seen = false;
    uint64_t brightness_done = 0;
    Camera camera_state = Camera::Off;
    MediaSwitch applied_camera = MediaSwitch::Unset, applied_microphone = MediaSwitch::Unset;
    std::vector<uint8_t> uvc_response;
    bool waiting_logged = false;

    Impl(Sockets sockets, Peer p, InputHandler handler) : fds(sockets), ports(std::move(p)), on_input(std::move(handler)) {
        peer.sin_family = AF_INET;
        if (inet_pton(AF_INET, ports.address.c_str(), &peer.sin_addr) != 1) {
            close_all();
            throw std::invalid_argument("invalid GamePad address");
        }
        for (int fd : {fds.message, fds.video, fds.audio, fds.input, fds.command, fds.unknown, fds.tsf})
            if (fd >= 0) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        for (int fd : {fds.video, fds.audio}) {
            if (fd < 0) continue;
            if (setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &kMediaSocketPriority, sizeof kMediaSocketPriority) ||
                setsockopt(fd, IPPROTO_IP, IP_TOS, &kMediaIpTos, sizeof kMediaIpTos))
                log_line("GamePad: media socket QoS not applied (%s)", strerror(errno));
        }
        wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        const auto now = Clock::now();
        uvc = {.kind = Kind::Uvc, .query_type = 1, .payload = BuildUvcUacQuery(), .next_due = now};
        refresh_uic = true;
        log_line(fds.tsf >= 0 ? "GamePad: media clock waiting for hardware TSF from the monitor interface"
                              : "GamePad: media clock is transport relative (no monitor interface)");
    }

    // Started once the owning Transport is complete, as the input handler can reach back into it.
    void start() {
        thread = std::thread([this] { run(); });
    }

    ~Impl() {
        stop();
        close_all();
    }

    void close_all() {
        for (int *fd : {&fds.message, &fds.video, &fds.audio, &fds.input, &fds.command, &fds.unknown, &fds.tsf, &wake}) {
            if (*fd >= 0) close(*fd);
            *fd = -1;
        }
    }

    void stop() {
        stopping = true;
        poke();
        if (std::this_thread::get_id() == thread.get_id()) return; // From a callback: the worker exits on its own.
        std::lock_guard guard(stop_mutex);
        if (thread.joinable()) thread.join();
    }

    void poke() {
        if (wake < 0) return;
        const uint64_t one = 1;
        (void)!write(wake, &one, sizeof one);
    }

    void submit(std::vector<uint8_t> packet, std::chrono::milliseconds timeout, std::function<void(CdcReply)> done) {
        {
            std::lock_guard guard(mutex);
            if (!closed) {
                submitted.push_back({std::move(packet), timeout, Clock::now(), std::move(done)});
                poke();
                return;
            }
        }
        Complete(done, kCdcCancelled);
    }

    // Worker thread.
    void run() {
        while (!stopping) {
            std::array<pollfd, 8> events{{{wake, POLLIN, 0}, {fds.tsf, POLLIN, 0}, {fds.message, POLLIN, 0},
                                          {fds.video, POLLIN, 0}, {fds.audio, POLLIN, 0}, {fds.input, POLLIN, 0},
                                          {fds.command, POLLIN, 0}, {fds.unknown, POLLIN, 0}}};
            const int wait = active || !queue.empty() ? 5 : 100;
            if (poll(events.data(), events.size(), wait) > 0) {
                if (events[0].revents & POLLIN) {
                    uint64_t drained;
                    (void)!read(wake, &drained, sizeof drained);
                }
                if (events[1].revents & POLLIN) drain_tsf();
                static constexpr Channel channels[] = {Channel::Message, Channel::Video, Channel::Audio,
                                                       Channel::Input, Channel::Command, Channel::Unknown};
                for (size_t i = 0; i < std::size(channels); ++i)
                    if (events[2 + i].revents & POLLIN)
                        for (int n = 0; n < 32 && receive_one(events[2 + i].fd, channels[i]); ++n) {}
            }
            const auto now = Clock::now();
            service(now);
            if (link_reset.exchange(false) ||
                (ready && last_traffic != Clock::time_point{} && now - last_traffic > kTrafficTimeout)) {
                if (ready) log_line("GamePad: DRC link lost");
                lose_link(now);
            }
        }
        cancel_all();
    }

    void cancel_all() {
        std::deque<Request> pending;
        {
            std::lock_guard guard(mutex);
            closed = true;
            pending.swap(submitted);
        }
        for (auto &request : pending) Complete(request.done, kCdcCancelled);
        if (active) Complete(active->done, kCdcCancelled);
        for (auto &transaction : queue) Complete(transaction.done, kCdcCancelled);
        active.reset();
        queue.clear();
    }

    // The station left or the traffic stopped: drop the session and everything waiting on the pad.
    void lose_link(Clock::time_point now) {
        ready = false;
        session = false;
        input_seen = uvc_seen = false;
        last_traffic = {};
        waiting = true;
        waiting_logged = false;
        battery_valid = false;
        {
            std::lock_guard guard(data_mutex);
            report.clear();
            calibration = {};
        }
        refresh_uic = true;
        brightness_done = 0;
        if (active) Complete(active->done, kCdcNoDevice);
        for (auto &transaction : queue) Complete(transaction.done, kCdcNoDevice);
        active.reset();
        queue.clear();
        inflight = {};
        camera_state = Camera::Off;
        uvc.stage = Stage::Idle;
        uvc.next_due = now;
    }

    void enqueue(Kind kind, std::vector<uint8_t> payload, uint64_t generation = 0) {
        queue.push_back({.kind = kind, .payload = std::move(payload), .generation = generation});
        inflight[size_t(kind)] = true;
    }

    void drop(Kind kind) {
        std::erase_if(queue, [kind](const Transaction &t) { return t.kind == kind; });
        if (active && active->kind == kind) active.reset();
        inflight[size_t(kind)] = false;
    }

    void take_submitted() {
        std::deque<Request> batch;
        {
            std::lock_guard guard(mutex);
            batch.swap(submitted);
        }
        for (auto &request : batch) {
            if (request.packet.size() < 12 || request.packet.size() > kMaxCommandPacket)
                Complete(request.done, kCdcBadSize);
            else if (!ready)
                Complete(request.done, kCdcNoDevice);
            else {
                Transaction transaction{.kind = Kind::Generic, .payload = std::move(request.packet),
                                        .deadline = request.submitted + request.timeout,
                                        .retry = std::clamp(request.timeout / 3, 20ms, 1000ms),
                                        .done = std::move(request.done)};
                transaction.txid = next_txid = next_txid % 0xfff + 1;
                StampTxid(transaction.payload, transaction.txid);
                queue.push_back(std::move(transaction));
            }
        }
    }

    void service(Clock::time_point now) {
        take_submitted();
        service_internal(now);
        for (auto it = queue.begin(); it != queue.end();) {
            if (it->kind == Kind::Generic && now >= it->deadline) {
                ++timeouts;
                Complete(it->done, kCdcTimeout);
                it = queue.erase(it);
            } else {
                ++it;
            }
        }
        for (;;) {
            if (!active) {
                if (queue.empty()) break;
                active = std::move(queue.front());
                queue.pop_front();
                send_attempt(*active, now);
            }
            if (!expired(*active, now)) break;
            ++timeouts;
            if (active->kind == Kind::Generic) {
                Complete(active->done, kCdcTimeout);
            } else {
                log_line("GamePad: command timeout (service %d)", int(active->kind));
                inflight[size_t(active->kind)] = false;
                retry_at[size_t(active->kind)] = now + kCommandTimeout;
            }
            active.reset();
        }
        if (active && now >= active->next_due) retry(*active, now);
        if (uvc.stage == Stage::Idle) {
            if (now >= uvc.next_due) send_attempt(uvc, now);
        } else if (now >= uvc.next_due) {
            if (expired(uvc, now)) {
                ++timeouts;
                log_line("GamePad: UVC/UAC timeout");
                uvc.stage = Stage::Idle;
                uvc.next_due = now + kCommandTimeout;
            } else {
                retry(uvc, now);
            }
        }
    }

    static bool expired(const Transaction &t, Clock::time_point now) {
        if (now < t.next_due) return false;
        return t.kind == Kind::Generic ? now >= t.deadline : t.attempts >= kCommandMaxAttempts;
    }

    void retry(Transaction &transaction, Clock::time_point now) {
        if (now < transaction.next_due) return;
        ++retries;
        send_attempt(transaction, now);
    }

    void send_attempt(Transaction &transaction, Clock::time_point now) {
        if (transaction.stage == Stage::Idle) {
            transaction.sequence = next_sequence++;
            transaction.attempts = 0;
        }
        ++transaction.attempts;
        transaction.stage = Stage::AwaitingAck;
        transaction.last_sent = now;
        transaction.next_due = std::min(now + transaction.retry, transaction.deadline);
        std::string error;
        if (!send(Channel::Command, BuildCommand(0, transaction.query_type, transaction.sequence, transaction.payload), error))
            log_line("GamePad: command send failed (%s)", error.c_str());
    }

    // Queue the transport's own query type 0 transactions behind whatever generic commands wait.
    void service_internal(Clock::time_point now) {
        if (refresh_uic.exchange(false)) {
            uic_seen = false;
            retry_at[size_t(Kind::Uic)] = now;
        }
        auto wanted = [&](Kind kind) { return !inflight[size_t(kind)] && now >= retry_at[size_t(kind)]; };
        if (!uic_seen && wanted(Kind::Uic)) enqueue(Kind::Uic, BuildUicConfigQuery());
        const uint64_t brightness = brightness_generation;
        if (brightness != brightness_done && wanted(Kind::Lcd))
            enqueue(Kind::Lcd, BuildLcdBrightnessCommand(requested_brightness), brightness);

        // Camera start-up commands, then keep the UVC/UAC request in step with the switches.
        const MediaSwitch camera = requested_camera;
        if (camera == MediaSwitch::On && camera_state == Camera::Off && uvc_seen) {
            camera_state = Camera::Reading;
            retry_at[size_t(Kind::Camera)] = now;
            log_line("GamePad: camera starting");
        } else if (camera != MediaSwitch::On && camera_state != Camera::Off) {
            camera_state = Camera::Off;
            drop(Kind::Camera);
        }
        if ((camera_state == Camera::Reading || camera_state == Camera::Writing) && wanted(Kind::Camera))
            enqueue(Kind::Camera, camera_state == Camera::Reading ? BuildCameraReadCommand() : BuildCameraWriteCommand());

        const MediaSwitch applied = camera_state == Camera::On ? MediaSwitch::On
                                    : camera == MediaSwitch::Unset ? MediaSwitch::Unset : MediaSwitch::Off;
        const MediaSwitch microphone = requested_microphone;
        if (applied == applied_camera && microphone == applied_microphone) return;
        applied_camera = applied;
        applied_microphone = microphone;
        if (!uvc_response.empty()) SynchronizeUvcUacRequest(uvc.payload, uvc_response, microphone, applied);
        if (uvc.stage == Stage::Idle) uvc.next_due = now;
    }

    Transaction *find(uint16_t query_type, uint16_t sequence) {
        for (Transaction *t : {&uvc, active ? &*active : nullptr})
            if (t && t->query_type == query_type && t->sequence == sequence && t->stage != Stage::Idle) return t;
        return nullptr;
    }

    bool handle_command(std::span<const uint8_t> packet) {
        if (packet.size() < kCommandHeaderSize) return false;
        const uint16_t type = ReadLe16(packet.data()), query_type = ReadLe16(packet.data() + 2),
                       size = ReadLe16(packet.data() + 4), sequence = ReadLe16(packet.data() + 6);
        if (type > 3 || query_type > 2 || packet.size() != kCommandHeaderSize + size) return false;
        std::string error;
        if (type == 2 && !send(Channel::Command, BuildCommand(3, query_type, sequence, {}), error))
            log_line("GamePad: reply ack send failed (%s)", error.c_str());
        Transaction *transaction = find(query_type, sequence);
        if (!transaction) return true; // Stale or duplicate.
        if (type == 1) {
            // Once acked, the query is only resent after Barista's one second, not the short generic interval.
            if (size == 0 && transaction->stage == Stage::AwaitingAck) {
                transaction->stage = Stage::AwaitingReply;
                transaction->next_due = std::max(transaction->next_due,
                                                 std::min(transaction->last_sent + kCommandTimeout, transaction->deadline));
            }
            return true;
        }
        if (type != 2) return true;
        const auto response = packet.subspan(kCommandHeaderSize);
        const auto now = Clock::now();
        if (transaction->kind == Kind::Generic) {
            if (response.size() < 12 || Txid(response) != transaction->txid) return true;
            auto done = std::move(transaction->done);
            active.reset();
            Complete(done, 0, {response.begin(), response.end()});
            return true;
        }
        std::string reason;
        if (!ValidateReply(transaction->kind, response, reason)) {
            log_line("GamePad: reply rejected (%s)", reason.c_str());
            return true;
        }
        const Kind kind = transaction->kind;
        if (kind == Kind::Uvc) {
            transaction->stage = Stage::Idle;
            transaction->next_due = now + kCommandTimeout;
            uvc_response.assign(response.begin(), response.end());
            SynchronizeUvcUacRequest(transaction->payload, response, applied_microphone, applied_camera);
            if (!std::exchange(uvc_seen, true)) log_line("GamePad: UVC/UAC keepalive synchronized");
            update_session();
            return true;
        }
        const uint64_t generation = transaction->generation;
        const uint8_t level = transaction->payload.back();
        active.reset();
        inflight[size_t(kind)] = false;
        if (kind == Kind::Uic) {
            // The generic header (12 bytes) and UIC firmware version (4 bytes) precede the EEPROM.
            const auto calibration_data = barista::drh::ReadMotionCalibration(response.subspan(16));
            {
                std::lock_guard guard(data_mutex);
                calibration = calibration_data;
            }
            if (!std::exchange(uic_seen, true)) log_line("GamePad: UIC configuration synchronized");
        } else if (kind == Kind::Lcd) {
            brightness_done = generation;
            log_line("GamePad: LCD brightness set to level %d", level);
        } else if (camera_state == Camera::Reading) {
            camera_state = Camera::Writing;
            retry_at[size_t(Kind::Camera)] = now;
        } else if (camera_state == Camera::Writing) {
            camera_state = Camera::On;
        }
        return true;
    }

    void update_session() {
        if (session || !input_seen || !uvc_seen) return;
        session = true;
        log_line("GamePad: session ready, input active and UVC/UAC synchronized");
    }

    bool receive_one(int fd, Channel channel) {
        std::array<uint8_t, 4096> buffer;
        sockaddr_in source{};
        socklen_t source_size = sizeof source;
        const ssize_t count = recvfrom(fd, buffer.data(), buffer.size(), 0, reinterpret_cast<sockaddr *>(&source), &source_size);
        if (count <= 0) return false;
        if (source.sin_addr.s_addr != peer.sin_addr.s_addr || left) return true;
        const std::span<const uint8_t> payload(buffer.data(), size_t(count));
        switch (channel) {
        case Channel::Command:
            if (!handle_command(payload)) return true;
            break;
        case Channel::Input:
            if (payload.size() != 128) return true;
            ++input_packets;
            take_input(payload);
            break;
        case Channel::Message:
            if (payload.size() == 4 && payload[0] == 1 && !payload[1] && !payload[2] && !payload[3]) {
                resync = true;
                if (const auto n = ++resyncs; n == 1 || n % 100 == 0)
                    log_line("GamePad: video IDR resync requests: %llu", static_cast<unsigned long long>(n));
            }
            break;
        default: break; // Camera video, microphone audio and the unknown service are not decoded.
        }
        last_traffic = Clock::now();
        if (!ready.exchange(true)) log_line("GamePad: DRC protocol traffic active");
        if (channel == Channel::Input) {
            input_seen = true;
            update_session();
        }
        return true;
    }

    void take_input(std::span<const uint8_t> payload) {
        {
            std::lock_guard guard(data_mutex);
            report.assign(payload.begin(), payload.end());
            report_at = Clock::now();
        }
        power_status = payload[4];
        battery = payload[5];
        volume = payload[14];
        battery_valid = true;
        const bool waiting_now = payload[83] & 1;
        if (waiting.exchange(waiting_now) != waiting_now || !waiting_logged) {
            log_line("GamePad: streaming state %s", waiting_now ? "waiting" : "active");
            waiting_logged = true;
        }
        if (on_input) on_input(payload);
    }

    bool send(Channel channel, std::span<const uint8_t> payload, std::string &error, bool *would_block = nullptr) {
        int fd;
        uint16_t port;
        switch (channel) {
        case Channel::Video: fd = fds.video, port = ports.video; break;
        case Channel::Audio: fd = fds.audio, port = ports.audio; break;
        case Channel::Command: fd = fds.command, port = ports.command; break;
        case Channel::Unknown: fd = fds.unknown, port = ports.unknown; break;
        default: error = "channel is not outbound"; return false;
        }
        if (fd < 0) {
            error = "transport is closed";
            return false;
        }
        sockaddr_in destination = peer;
        destination.sin_port = htons(port);
        if (sendto(fd, payload.data(), payload.size(), 0, reinterpret_cast<sockaddr *>(&destination), sizeof destination) < 0) {
            const bool transient = errno == EAGAIN || errno == EWOULDBLOCK;
            if (would_block) *would_block = transient;
            ++send_errors;
            error = strerror(errno);
            return false;
        }
        if (channel == Channel::Video) ++video_sent;
        else if (channel == Channel::Audio) ++audio_sent;
        return true;
    }

    // The monitor interface hears the GamePad's frames with the radio's TSF in the radiotap header.
    // SO_TIMESTAMPNS gives the kernel receive time, which removes the socket queue delay.
    void drain_tsf() {
        std::array<uint8_t, 8192> packet;
        for (;;) {
            alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(timespec))> control{};
            iovec buffer{packet.data(), packet.size()};
            msghdr message{};
            message.msg_iov = &buffer;
            message.msg_iovlen = 1;
            message.msg_control = control.data();
            message.msg_controllen = control.size();
            const ssize_t size = recvmsg(fds.tsf, &message, 0);
            if (size < 0 && errno == EINTR) continue;
            if (size <= 0) break;
            if (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) continue;
            std::optional<int64_t> received_ns;
            for (auto *header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
                if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_TIMESTAMPNS &&
                    header->cmsg_len >= CMSG_LEN(sizeof(timespec))) {
                    timespec received{};
                    std::memcpy(&received, CMSG_DATA(header), sizeof received);
                    received_ns = int64_t(received.tv_sec) * 1000000000 + received.tv_nsec;
                }
            }
            if (!received_ns) continue;
            const auto steady_before = SteadyMicroseconds();
            const auto realtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            const auto steady_after = SteadyMicroseconds();
            if (steady_after - steady_before > 100) continue;
            const auto sampled_at = barista::drh::MonitorTsfSampleTime(
                steady_before + (steady_after - steady_before) / 2, realtime_ns, *received_ns);
            const auto tsf = ReadRadiotapTsf({packet.data(), size_t(size)});
            if (!sampled_at || !tsf) continue;
            std::lock_guard guard(clock_mutex);
            const bool first = !monitor_clock.Initialized();
            if (monitor_clock.Update(*tsf, *sampled_at) && first)
                log_line("GamePad: media clock synchronized to hardware TSF %llu", static_cast<unsigned long long>(*tsf));
        }
    }
};

Transport::Transport(Sockets sockets, Peer peer, InputHandler on_input)
    : impl_(std::make_unique<Impl>(sockets, std::move(peer), std::move(on_input))) {
    impl_->start();
}
Transport::~Transport() = default;
void Transport::stop() { impl_->stop(); }

LinkStatus Transport::status() const {
    const bool ready = impl_->ready;
    LinkStatus status;
    status.associated = impl_->associated;
    status.ready = ready;
    status.streaming = ready && !impl_->waiting;
    if (impl_->battery_valid) status.battery = impl_->battery.load();
    status.power_status = impl_->power_status;
    status.volume = impl_->volume;
    return status;
}

void Transport::command(std::vector<uint8_t> packet, std::chrono::milliseconds timeout,
                        std::function<void(CdcReply)> done) {
    impl_->submit(std::move(packet), timeout, std::move(done));
}

std::optional<std::vector<uint8_t>> Transport::input(std::chrono::milliseconds *age) const {
    std::lock_guard guard(impl_->data_mutex);
    if (impl_->report.empty()) return std::nullopt;
    if (age) *age = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - impl_->report_at);
    return impl_->report;
}

void Transport::set_associated(bool associated) {
    impl_->associated = associated;
    impl_->left = !associated;
    if (!associated) {
        impl_->link_reset = true;
        impl_->poke();
    }
}

bool Transport::session_ready() const { return impl_->session; }
bool Transport::take_video_resync() { return impl_->resync.exchange(false); }
bool Transport::send(Channel channel, std::span<const uint8_t> payload, std::string &error, bool *would_block) {
    if (would_block) *would_block = false;
    return impl_->send(channel, payload, error, would_block);
}

uint32_t Transport::timestamp_us() const {
    std::lock_guard guard(impl_->clock_mutex);
    if (const auto tsf = impl_->monitor_clock.Timestamp(SteadyMicroseconds())) return *tsf;
    return uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - impl_->clock_origin).count());
}

barista::drh::MotionCalibration Transport::motion_calibration() const {
    std::lock_guard guard(impl_->data_mutex);
    return impl_->calibration;
}

TransportStats Transport::stats() const {
    return {impl_->retries, impl_->timeouts, impl_->input_packets, impl_->video_sent, impl_->audio_sent,
            impl_->send_errors, impl_->resyncs};
}

void Transport::set_lcd_brightness(uint8_t level) {
    impl_->requested_brightness = uint8_t(std::clamp<int>(level, 1, 5));
    ++impl_->brightness_generation;
    impl_->poke();
}
void Transport::set_camera_enabled(bool enabled) {
    impl_->requested_camera = enabled ? MediaSwitch::On : MediaSwitch::Off;
    impl_->poke();
}
void Transport::set_microphone_enabled(bool enabled) {
    impl_->requested_microphone = enabled ? MediaSwitch::On : MediaSwitch::Off;
    impl_->poke();
}

} // namespace drh
#endif
