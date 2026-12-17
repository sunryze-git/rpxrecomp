// Exercise the DRC transport and media front end against a fake GamePad on loopback.
#include "barista.h"
#include "drh/monitor_tsf_clock.h"
#include "drh_media.h"
#include "drh_transport.h"
#include <arpa/inet.h>
#include <cassert>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;

void log_line(const char *, ...) {}

namespace {
template<class F> void until(F condition, std::chrono::milliseconds limit = 3000ms) {
    const auto deadline = Clock::now() + limit;
    while (!condition()) {
        assert(Clock::now() < deadline && "timeout");
        std::this_thread::sleep_for(2ms);
    }
}

struct Udp {
    int fd = -1;
    uint16_t port = 0;
};

Udp bind_udp() {
    Udp udp{socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0), 0};
    sockaddr_in address{};
    address.sin_family = AF_INET;
    inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    assert(bind(udp.fd, reinterpret_cast<sockaddr *>(&address), sizeof address) == 0);
    socklen_t size = sizeof address;
    getsockname(udp.fd, reinterpret_cast<sockaddr *>(&address), &size);
    udp.port = ntohs(address.sin_port);
    return udp;
}

std::optional<Bytes> receive(int fd, std::chrono::milliseconds wait) {
    pollfd event{fd, POLLIN, 0};
    if (poll(&event, 1, int(wait.count())) <= 0) return {};
    Bytes buffer(4096);
    ssize_t n = recv(fd, buffer.data(), buffer.size(), 0);
    if (n < 0) return {};
    buffer.resize(n);
    return buffer;
}

// The console's sockets go to the transport; the GamePad's stay here.
struct Rig {
    Udp console[6]; // message, video, audio, input, command, unknown
    Udp pad_video = bind_udp(), pad_audio = bind_udp(), pad_command = bind_udp(), pad_unknown = bind_udp();
    int tx = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);

    Rig() {
        for (auto &udp : console) udp = bind_udp();
    }
    ~Rig() {
        for (int fd : {pad_video.fd, pad_audio.fd, pad_command.fd, pad_unknown.fd, tx}) close(fd);
    }
    drh::Sockets sockets() const {
        return {console[0].fd, console[1].fd, console[2].fd, console[3].fd, console[4].fd, console[5].fd, -1};
    }
    drh::Peer peer() const { return {"127.0.0.1", pad_video.port, pad_audio.port, pad_command.port, pad_unknown.port}; }
    void send(size_t console_index, const Bytes &bytes) const {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        address.sin_port = htons(console[console_index].port);
        sendto(tx, bytes.data(), bytes.size(), 0, reinterpret_cast<sockaddr *>(&address), sizeof address);
    }
};

struct Query {
    uint16_t type, query_type, size, sequence;
    Bytes body;
    Clock::time_point at;
};

Bytes frame(uint16_t type, uint16_t query_type, uint16_t sequence, const Bytes &body) {
    Bytes packet(8 + body.size());
    auto le = [&](size_t i, uint16_t v) { packet[i] = uint8_t(v), packet[i + 1] = uint8_t(v >> 8); };
    le(0, type), le(2, query_type), le(4, uint16_t(body.size())), le(6, sequence);
    std::copy(body.begin(), body.end(), packet.begin() + 8);
    return packet;
}

// What a GamePad answers: the request's ids, reply flags, and the data the stock methods return.
Bytes reply_body(const Query &q) {
    if (q.query_type == 1) return {0x00, 0x80, 0x00, 0x80, 0x00, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0x01, 0x00};
    Bytes data(q.body.begin() + 12, q.body.end());
    if (q.body[6] == 5 && q.body[7] == 6) data.assign(0x304, 0);
    else if (q.body[6] == 5 && q.body[7] == 0x14) data.clear();
    else if (q.body[6] == 4) data.assign(q.body[7] == 9 ? 4 : 0, 0);
    Bytes body{0x7e, 0x01, q.body[2], q.body[3], 0, uint8_t(((q.body[5] & 0x3c) << 3) | ((q.body[5] >> 3) & 0xfc) | 1),
               q.body[6], q.body[7], 0, 0, uint8_t(data.size() >> 8), uint8_t(data.size())};
    body.insert(body.end(), data.begin(), data.end());
    return body;
}

// Answers the command port: 0 stays silent, 1 acks only, 2 acks and replies. Copy counts how many times
// this sequence has arrived.
class Pad {
    Rig &rig;
    std::mutex mutex;
    std::vector<Query> queries, reply_acks;
    std::map<std::pair<int, int>, int> copies;
    std::function<int(const Query &, int)> policy = [](const Query &, int) { return 2; };
    std::atomic_bool stopping{false};
    std::mutex report_mutex;
    Bytes report;
    uint16_t report_sequence = 0;
    std::thread command_thread, input_thread;

    void answer(const Query &q, bool reply) {
        rig.send(4, frame(1, q.query_type, q.sequence, {}));
        if (reply) rig.send(4, frame(2, q.query_type, q.sequence, reply_body(q)));
    }

public:
    explicit Pad(Rig &rig) : rig(rig) {
        command_thread = std::thread([this] {
            while (!stopping) {
                auto packet = receive(this->rig.pad_command.fd, 5ms);
                if (!packet || packet->size() < 8) continue;
                Query q{uint16_t(packet->at(0)), uint16_t(packet->at(2)), uint16_t(packet->at(4)),
                        uint16_t(packet->at(6) | packet->at(7) << 8), Bytes(packet->begin() + 8, packet->end()), Clock::now()};
                std::function<int(const Query &, int)> rule;
                int copy = 0;
                {
                    std::lock_guard guard(mutex);
                    if (q.type == 3) {
                        reply_acks.push_back(q);
                        continue;
                    }
                    queries.push_back(q);
                    copy = ++copies[{q.query_type, q.sequence}];
                    rule = policy;
                }
                if (int action = rule(q, copy)) answer(q, action == 2);
            }
        });
    }
    ~Pad() {
        stopping = true;
        command_thread.join();
        if (input_thread.joinable()) input_thread.join();
    }
    void set_policy(std::function<int(const Query &, int)> rule) {
        std::lock_guard guard(mutex);
        policy = std::move(rule);
    }
    // Sends the report every 20 ms from now on, each with a new sequence number.
    void stream_input(Bytes bytes) {
        {
            std::lock_guard guard(report_mutex);
            report = std::move(bytes);
        }
        if (input_thread.joinable()) return;
        input_thread = std::thread([this] {
            while (!stopping) {
                {
                    std::lock_guard guard(report_mutex);
                    report[0] = uint8_t(report_sequence >> 8);
                    report[1] = uint8_t(report_sequence++);
                    rig.send(3, report);
                }
                std::this_thread::sleep_for(20ms);
            }
        });
    }
    std::vector<Query> seen() {
        std::lock_guard guard(mutex);
        return queries;
    }
    template<class F> bool saw(F match) {
        auto all = seen();
        return std::any_of(all.begin(), all.end(), match);
    }
    std::vector<Query> acks() {
        std::lock_guard guard(mutex);
        return reply_acks;
    }
    void reply(const Query &q) { answer(q, true); }
};

Bytes generic(uint8_t service, uint8_t method, Bytes data = {}) {
    Bytes packet{0x7e, 0x01, 0xab, 0xcd, 0x00, 0x40, service, method, 0, 0, uint8_t(data.size() >> 8), uint8_t(data.size())};
    packet.insert(packet.end(), data.begin(), data.end());
    return packet;
}

uint16_t txid(const Bytes &packet) { return (packet[2] << 4 | packet[3] >> 4) & 0xfff; }

// Command results in completion order.
struct Results {
    std::mutex mutex;
    std::vector<std::pair<int, drh::CdcReply>> done;
    std::vector<Clock::time_point> at;
    std::function<void(drh::CdcReply)> callback(int tag) {
        return [this, tag](drh::CdcReply reply) {
            std::lock_guard guard(mutex);
            done.emplace_back(tag, std::move(reply));
            at.push_back(Clock::now());
        };
    }
    size_t count() {
        std::lock_guard guard(mutex);
        return done.size();
    }
};

bool is_internal(const Query &q, uint8_t service, uint8_t method) {
    return q.query_type == 0 && q.body.size() >= 12 && q.body[6] == service && q.body[7] == method;
}

// A report with the A button and the left stick halfway right, as a GamePad streaming video sends it.
Bytes input_report() {
    Bytes report(128);
    report[2] = 0x80;
    report[5] = 90;
    const int raw = 2050 + 575;
    report[6] = raw & 255, report[7] = raw >> 8;
    report[8] = 2050 & 255, report[9] = 2050 >> 8;
    report[10] = 2050 & 255, report[11] = 2050 >> 8;
    report[12] = 2050 & 255, report[13] = 2050 >> 8;
    for (int i = 0; i < 10; ++i) { // A touch panel sample in the middle of the screen.
        report[36 + i * 4] = 2000 & 255, report[37 + i * 4] = (2000 >> 8) | (i < 4 ? 0x10 : 0);
        report[38 + i * 4] = 2000 & 255, report[39 + i * 4] = 2000 >> 8;
    }
    return report; // Byte 83 bit 0 is clear: the GamePad is showing the stream.
}

void test_commands() {
    Rig rig;
    Pad pad(rig);
    pad.set_policy([](const Query &, int) { return 0; });
    drh::Transport transport(rig.sockets(), rig.peer());
    Results results;

    // Nothing has been heard from the GamePad yet.
    assert(!transport.status().ready);
    transport.command(generic(7, 1), 500ms, results.callback(0));
    until([&] { return results.count() == 1; });
    assert(results.done[0].second.result == drh::kCdcNoDevice);
    transport.command({1, 2, 3}, 500ms, results.callback(1));
    until([&] { return results.count() == 2; });
    assert(results.done[1].second.result != 0 && results.done[1].second.result != drh::kCdcNoDevice);

    pad.set_policy([](const Query &, int) { return 2; });
    for (const auto &q : pad.seen()) pad.reply(q);
    pad.stream_input(input_report());
    until([&] { return transport.status().ready; });
    until([&] { return transport.session_ready(); });
    assert(transport.status().streaming && transport.status().battery == 90);
    // The transport read the UIC configuration and answered the UVC/UAC keepalive on its own.
    assert(pad.saw([](const Query &q) { return is_internal(q, 5, 6); }));
    assert(pad.saw([](const Query &q) { return q.query_type == 1; }));
    until([&] { return transport.eeprom().size() == 0x300; });
    auto seen = pad.seen();

    // Four steps: query, ack, reply, reply ack. The transport assigns the txid and matches on it.
    const size_t before = results.count();
    transport.command(generic(7, 1, {1, 2, 3}), 1000ms, results.callback(2));
    until([&] { return results.count() == before + 1; });
    const auto &first = results.done.back();
    assert(first.first == 2 && first.second.result == 0);
    assert(first.second.packet.size() == 15 && first.second.packet[6] == 7 && first.second.packet[12] == 1);
    seen = pad.seen();
    auto found = std::find_if(seen.begin(), seen.end(), [](const Query &q) { return is_internal(q, 7, 1); });
    assert(found != seen.end());
    const Query query = *found;
    assert(query.size == 15);
    assert(txid(query.body) != 0 && (query.body[3] & 15) == 8 && txid(query.body) != 0xabc);
    assert(txid(first.second.packet) == txid(query.body));
    until([&] {
        auto acks = pad.acks();
        return std::any_of(acks.begin(), acks.end(), [&](const Query &a) { return a.sequence == query.sequence && a.query_type == 0; });
    });
    transport.command(generic(7, 2), 1000ms, results.callback(3));
    until([&] { return results.count() == before + 2; });
    seen = pad.seen();
    auto second = std::find_if(seen.begin(), seen.end(), [](const Query &q) { return is_internal(q, 7, 2); });
    assert(second != seen.end() && txid(second->body) != txid(query.body) && second->sequence != query.sequence);

    // Replies with another sequence or txid are ignored; the matching one completes the command.
    pad.set_policy([&](const Query &q, int) {
        if (!is_internal(q, 7, 3)) return 2;
        Query wrong_sequence = q, wrong_txid = q;
        wrong_sequence.sequence += 100;
        wrong_sequence.body[12] = 0;
        wrong_txid.body[3] ^= 0x10;
        wrong_txid.body[12] = 0;
        pad.reply(wrong_sequence);
        pad.reply(wrong_txid);
        return 2;
    });
    const size_t count = results.count();
    transport.command(generic(7, 3, {0x55}), 1000ms, results.callback(4));
    until([&] { return results.count() == count + 1; });
    assert(results.done.back().second.result == 0 && results.done.back().second.packet.back() == 0x55);
}

void test_queue_order() {
    Rig rig;
    Pad pad(rig);
    drh::Transport transport(rig.sockets(), rig.peer());
    Results results;
    // The UIC read is acknowledged but not answered, so it holds the query type 0 slot.
    std::optional<Query> uic;
    std::mutex mutex;
    pad.set_policy([&](const Query &q, int) {
        if (!is_internal(q, 5, 6)) return 2;
        std::lock_guard guard(mutex);
        if (!uic) uic = q;
        return 1;
    });
    pad.stream_input(input_report());
    until([&] { return transport.status().ready; });
    until([&] { return pad.saw([](const Query &q) { return is_internal(q, 5, 6); }); });
    transport.command(generic(7, 1), 2000ms, results.callback(1));
    std::this_thread::sleep_for(50ms);
    transport.set_lcd_brightness(5);
    std::this_thread::sleep_for(50ms);
    transport.command(generic(7, 2), 2000ms, results.callback(2));
    std::this_thread::sleep_for(100ms);
    // Both generic commands and the brightness change wait behind the UIC read.
    for (const auto &q : pad.seen()) assert(!is_internal(q, 7, 1) && !is_internal(q, 7, 2) && !is_internal(q, 5, 0x14));
    assert(results.count() == 0);
    {
        std::lock_guard guard(mutex);
        pad.reply(*uic);
    }
    until([&] { return results.count() == 2; });
    assert(results.done[0].first == 1 && results.done[1].first == 2);
    until([&] {
        auto seen = pad.seen();
        return std::any_of(seen.begin(), seen.end(), [](const Query &q) { return is_internal(q, 5, 0x14) && q.body.back() == 5; });
    });
    std::vector<std::string> order;
    for (const auto &q : pad.seen()) {
        if (is_internal(q, 5, 6) && (order.empty() || order.back() != "uic")) order.push_back("uic");
        else if (is_internal(q, 7, 1) && (order.empty() || order.back() != "a")) order.push_back("a");
        else if (is_internal(q, 5, 0x14) && (order.empty() || order.back() != "lcd")) order.push_back("lcd");
        else if (is_internal(q, 7, 2) && (order.empty() || order.back() != "b")) order.push_back("b");
    }
    assert((order == std::vector<std::string>{"uic", "a", "lcd", "b"}));
    // The keepalive is not held back by it.
    assert(pad.saw([](const Query &q) { return q.query_type == 1; }));
}

void test_timeout_and_cancel() {
    Rig rig;
    Pad pad(rig);
    drh::Transport transport(rig.sockets(), rig.peer());
    Results results;
    pad.stream_input(input_report());
    until([&] { return transport.session_ready(); });
    pad.set_policy([](const Query &q, int copy) {
        if (is_internal(q, 7, 1)) return 0; // Never answered.
        if (is_internal(q, 7, 2)) return copy == 3 ? 2 : 0; // Answered on the third copy.
        return 2;
    });

    const auto started = Clock::now();
    transport.command(generic(7, 1), 300ms, results.callback(1));
    until([&] { return results.count() == 1; });
    const auto elapsed = results.at[0] - started;
    assert(results.done[0].second.result == drh::kCdcTimeout);
    assert(elapsed >= 290ms && elapsed < 900ms);
    int copies = 0;
    Bytes first_copy;
    for (const auto &q : pad.seen())
        if (is_internal(q, 7, 1)) {
            if (!copies++) first_copy = q.body;
            assert(q.body == first_copy); // A retry resends the same query.
        }
    assert(copies >= 3);

    transport.command(generic(7, 2), 2000ms, results.callback(2));
    until([&] { return results.count() == 2; });
    assert(results.done[1].second.result == 0);
    assert(transport.stats().command_retries >= 2 && transport.stats().command_timeouts >= 1);

    // Stopping cancels the one in flight and the ones waiting behind it.
    transport.command(generic(7, 1), 30s, results.callback(3));
    transport.command(generic(7, 1), 30s, results.callback(4));
    std::this_thread::sleep_for(50ms);
    assert(results.count() == 2);
    transport.stop();
    assert(results.count() == 4);
    assert(results.done[2].second.result == drh::kCdcCancelled && results.done[3].second.result == drh::kCdcCancelled);
    transport.command(generic(7, 1), 30s, results.callback(5));
    assert(results.count() == 5 && results.done[4].second.result == drh::kCdcCancelled);
}

void test_link_loss() {
    Rig rig;
    Pad pad(rig);
    drh::Transport transport(rig.sockets(), rig.peer());
    Results results;
    pad.stream_input(input_report());
    until([&] { return transport.session_ready(); });
    pad.set_policy([](const Query &, int) { return 0; });
    transport.command(generic(7, 1), 30s, results.callback(1));
    std::this_thread::sleep_for(50ms);
    transport.set_associated(false);
    until([&] { return results.count() == 1; });
    assert(results.done[0].second.result == drh::kCdcNoDevice);
    assert(!transport.session_ready() && !transport.status().associated);
}

// An astrm datagram: format, mono and type in byte 0, the payload size, then the 16-bit samples.
Bytes audio_packet(const std::vector<int16_t> &samples, uint8_t first = 6 << 5 | 0x10) {
    Bytes packet{first, 0, uint8_t(samples.size() * 2 >> 8), uint8_t(samples.size() * 2), 0, 0, 0, 0};
    for (int16_t sample : samples) packet.push_back(uint8_t(sample)), packet.push_back(uint8_t(uint16_t(sample) >> 8));
    return packet;
}

std::vector<int16_t> take_all(drh::Transport &transport) {
    std::vector<int16_t> samples;
    transport.take_microphone(samples);
    return samples;
}

// The microphone byte of the last UVC/UAC keepalive the GamePad saw.
int requested_microphone(Pad &pad) {
    int value = -1;
    for (const auto &q : pad.seen())
        if (q.query_type == 1 && q.body.size() > 4) value = q.body[4];
    return value;
}

void test_microphone() {
    Rig rig;
    Pad pad(rig);
    drh::Transport transport(rig.sockets(), rig.peer());
    pad.stream_input(input_report());
    until([&] { return transport.session_ready(); });

    // The switch rides on the UVC/UAC request.
    transport.set_microphone(true);
    until([&] { return requested_microphone(pad) == 1; });
    transport.set_microphone(false);
    until([&] { return requested_microphone(pad) == 0; });

    // Nothing is kept while the microphone is off.
    rig.send(2, audio_packet({1, 2, 3}));
    std::this_thread::sleep_for(100ms);
    assert(take_all(transport).empty());

    // Valid packets become samples in order, little endian.
    transport.set_microphone(true);
    rig.send(2, audio_packet({1, -2, 0x1234}));
    rig.send(2, audio_packet({-32768, 32767}));
    std::vector<int16_t> samples;
    until([&] {
        transport.take_microphone(samples);
        return samples.size() >= 5;
    });
    assert((samples == std::vector<int16_t>{1, -2, 0x1234, -32768, 32767}));
    assert(take_all(transport).empty());

    // Other types, formats, stereo and bad sizes are dropped; the next valid packet still arrives.
    rig.send(2, audio_packet({9, 9}, 6 << 5 | 0x10 | 0x04)); // Type 1.
    rig.send(2, audio_packet({9, 9}, 6 << 5));               // Not mono.
    rig.send(2, audio_packet({9, 9}, 5 << 5 | 0x10));        // Another format.
    rig.send(2, audio_packet({}));                           // No payload.
    Bytes odd = audio_packet({9, 9});
    odd.pop_back();
    odd[3] = 3;
    rig.send(2, odd); // An odd size.
    Bytes mismatched = audio_packet({9, 9});
    mismatched[3] = 2;
    rig.send(2, mismatched); // The header disagrees with the datagram.
    rig.send(2, Bytes(5, 0)); // Shorter than the header.
    rig.send(2, audio_packet({7}));
    samples.clear();
    until([&] {
        transport.take_microphone(samples);
        return !samples.empty();
    });
    std::this_thread::sleep_for(50ms);
    transport.take_microphone(samples);
    assert((samples == std::vector<int16_t>{7}));

    // Disabling clears the queue, and so does losing the link.
    rig.send(2, audio_packet({4, 5}));
    std::this_thread::sleep_for(100ms);
    transport.set_microphone(false);
    assert(take_all(transport).empty());
    transport.set_microphone(true);
    rig.send(2, audio_packet({4, 5}));
    std::this_thread::sleep_for(100ms);
    transport.set_associated(false);
    until([&] { return !transport.session_ready(); });
    assert(take_all(transport).empty());
}

void test_microphone_cap() {
    Rig rig;
    Pad pad(rig);
    drh::Transport transport(rig.sockets(), rig.peer());
    pad.stream_input(input_report());
    until([&] { return transport.session_ready(); });
    transport.set_microphone(true);
    // 250 ms is 4000 samples; five packets of 1000 keep the newest four.
    for (int packet = 0; packet < 5; ++packet) {
        std::vector<int16_t> samples(1000, int16_t(packet));
        rig.send(2, audio_packet(samples));
    }
    std::this_thread::sleep_for(300ms);
    const auto samples = take_all(transport);
    assert(samples.size() == 4000);
    assert(samples.front() == 1 && samples.back() == 4);
}

// A datagram larger than the receive buffer is invalid even when its first 4096 bytes look right.
void test_microphone_truncated() {
    Rig rig;
    Pad pad(rig);
    drh::Transport transport(rig.sockets(), rig.peer());
    pad.stream_input(input_report());
    until([&] { return transport.session_ready(); });
    transport.set_microphone(true);
    Bytes packet = audio_packet(std::vector<int16_t>(2044, 1));  // 8 + 4088 bytes
    packet.push_back(0);
    assert(packet.size() == 4097);
    rig.send(2, packet);
    std::this_thread::sleep_for(100ms);
    assert(take_all(transport).empty());
}

// Splits what the video port received into frames at each frame-begin packet.
struct Frame {
    std::vector<Bytes> packets;
    bool idr() const { return packets.at(0)[8] == 0x80; }
};

void test_media() {
    Rig rig;
    Pad pad(rig);
    const auto report = input_report();
    pad.stream_input(report);
    drh::Media media(rig.sockets(), rig.peer());
    media.station(true);
    until([&] { return media.status() == 4; });
    assert(media.connected());

    // The report decodes as Barista's client does.
    std::optional<display::pad::Sample> sample;
    until([&] { return (sample = media.input(0.f)).has_value(); });
    assert(sample->pad.buttons & 0x8000);
    assert(std::abs(sample->pad.left_x - 0.5f) < 0.01f && sample->pad.left_y == 0.f);
    assert(sample->touch.has_value());
    std::chrono::milliseconds age{};
    auto raw = media.link().input(&age);
    assert(raw && raw->size() == 128 && (*raw)[2] == 0x80 && age < 500ms);

    media.vibrate(true);
    std::vector<uint8_t> rgba(display::barista::kWidth * display::barista::kHeight * 4, 0x80);
    media.video(rgba);

    // Collect about two seconds of video and audio.
    std::vector<Bytes> video, audio;
    const auto end = Clock::now() + 2s;
    std::vector<int16_t> tone(832, 0x1234);
    while (Clock::now() < end) {
        display::barista::audio.push(tone);
        while (auto packet = receive(rig.pad_video.fd, 0ms)) video.push_back(*packet);
        while (auto packet = receive(rig.pad_audio.fd, 0ms)) audio.push_back(*packet);
        std::this_thread::sleep_for(5ms);
    }
    assert(!video.empty());

    std::vector<Frame> frames;
    for (auto &packet : video) {
        assert(packet.size() >= 16 && packet.size() <= 16 + 1694 && (packet[0] & 0xfc) == 0xf0);
        const size_t payload = (packet[2] & 7) << 8 | packet[3];
        assert(payload == packet.size() - 16 && (packet[2] & 8));
        if (packet[2] & 0x40) frames.emplace_back();
        assert(!frames.empty());
        frames.back().packets.push_back(packet);
    }
    // Sequence numbers run on across frames, modulo 1024.
    auto sequence = [](const Bytes &packet) { return (packet[0] & 3) << 8 | packet[1]; };
    for (size_t i = 1; i < video.size(); ++i) assert((sequence(video[i - 1]) + 1) % 1024 == sequence(video[i]));
    assert(frames.size() > 10);
    const auto &idr = frames[0];
    assert(idr.idr() && (idr.packets[0][2] & 0x80)); // The first frame is an IDR with the init bit.
    for (const auto &f : frames) {
        if (&f == &frames.back() && !(f.packets.back()[2] & 0x10)) break; // Still arriving.
        // Five chunks, each ending with a chunk-end bit; the last also ends the frame.
        size_t chunk_ends = 0;
        for (const auto &packet : f.packets) {
            chunk_ends += (packet[2] & 0x20) != 0;
            assert(std::equal(packet.begin() + 4, packet.begin() + 8, f.packets[0].begin() + 4)); // One timestamp.
            const size_t option = f.idr() ? 9 : 8;
            const uint8_t tail[]{0x82, 0x00, 0x83, 0x85, 0x06};
            assert(std::equal(std::begin(tail), std::end(tail), packet.begin() + option));
        }
        assert(chunk_ends == 5 && (f.packets.back()[2] & 0x30) == 0x30);
        assert(f.idr() == (f.packets[0][8] == 0x80));
        if (&f != &idr && !f.idr()) assert(!(f.packets[0][2] & 0x80));
    }
    assert(std::count_if(frames.begin(), frames.end(), [](const Frame &f) { return f.idr(); }) < long(frames.size()));
    auto stamp = [](const Frame &f) { return uint32_t(f.packets[0][4]) << 24 | f.packets[0][5] << 16 | f.packets[0][6] << 8 | f.packets[0][7]; };
    assert(stamp(frames[1]) - stamp(frames[0]) < 100000); // About one frame period apart.

    // Format packets share the audio port with PCM, carrying the video's media clock.
    size_t formats = 0, pcm = 0;
    bool tone_seen = false, rumble_seen = false;
    for (const auto &packet : audio) {
        if (packet[0] == 0x04) {
            assert(packet.size() == 32 && packet[6] == 0x81 && packet[7] == 0x08);
            ++formats;
        } else {
            assert((packet[0] & 0xe0) == 0x20 && packet.size() == 8 + 1664 && ((packet[2] << 8) | packet[3]) == 1664);
            ++pcm;
            rumble_seen |= (packet[0] & 8) != 0;
            for (size_t i = 8; i + 1 < packet.size(); i += 2) tone_seen |= packet[i] == 0x34 && packet[i + 1] == 0x12;
        }
    }
    assert(formats > 10 && pcm > 50 && tone_seen && rumble_seen);
    assert(media.link().status().ready);

    // No periodic IDR fires unrequested; a resync request from the GamePad forces one, and an
    // immediate duplicate during the holdoff window is coalesced.
    auto next_frame_is_idr = [&] {
        for (const auto end = Clock::now() + 2s; Clock::now() < end;)
            if (auto packet = receive(rig.pad_video.fd, 5ms); packet && ((*packet)[2] & 0x40)) return (*packet)[8] == 0x80;
        assert(false && "no video");
        return false;
    };
    for (int i = 0; i < 10; ++i) assert(!next_frame_is_idr());
    rig.send(0, {1, 0, 0, 0});
    bool keyframe = false;
    for (int i = 0; i < 20 && !keyframe; ++i) keyframe = next_frame_is_idr();
    assert(keyframe);
    // Repeated resyncs right after the IDR are absorbed by the holdoff window.
    rig.send(0, {1, 0, 0, 0});
    for (int i = 0; i < 8; ++i) assert(!next_frame_is_idr());
    // Once past the holdoff window, a new resync triggers another IDR.
    rig.send(0, {1, 0, 0, 0});
    keyframe = false;
    for (int i = 0; i < 20 && !keyframe; ++i) keyframe = next_frame_is_idr();
    assert(keyframe);
}

void test_monitor_tsf_clock() {
    barista::drh::MonitorTsfClock clock;
    assert(!clock.Initialized() && !clock.Timestamp(1000).has_value());

    // Normal 64-bit TSF progression.
    const uint64_t base = 0x1'0000'0000ULL + 100'000ULL;
    assert(clock.Update(base, 1'000'000));
    assert(clock.Timestamp(1'050'000) == uint32_t(base + 50'000));
    assert(clock.Update(base + 100'010, 1'100'000));

    // A single +4 s forward outlier and a single -4 s backward outlier are both ignored.
    assert(!clock.Update(base + 4'200'000, 1'200'000));
    assert(clock.Timestamp(1'200'000) == uint32_t(base + 200'010));
    assert(!clock.Update(base - 3'700'000, 1'250'000));
    assert(clock.Update(base + 300'020, 1'300'000));

    // Three consecutive consistent samples on a new TSF base re-lock (e.g. after an AP reset),
    // even with duplicate A-MPDU TSF or same-microsecond samples interleaved.
    const uint64_t reset_base = 0x2'0000'0000ULL;
    assert(!clock.Update(reset_base, 1'400'000));
    assert(!clock.Update(reset_base, 1'400'050));             // Duplicate TSF in same A-MPDU.
    assert(!clock.Update(reset_base + 100'000, 1'500'000));
    assert(!clock.Update(reset_base + 100'000, 1'500'000));   // Duplicate timestamp.
    assert(clock.Update(reset_base + 200'000, 1'600'000));
    assert(clock.Timestamp(1'610'000) == uint32_t(reset_base + 210'000));
    assert(clock.Timestamp(-100) == uint32_t(reset_base + 200'000));
    // Even after a long quiet interval, a +4 s jump is still rejected.
    assert(!clock.Update(reset_base + 500'200'000 + 4'000'000, 501'600'000));

    // 32-bit TSF rollover continues smoothly while rejecting a +4 s jump across wrap.
    barista::drh::MonitorTsfClock clock32;
    assert(clock32.Update(0xffff0000u, 1'000'000));
    assert(clock32.Update(0x00010000u, 1'131'072));
    assert(!clock32.Update(0x00010000u + 4'100'000u, 1'231'072));
    assert(clock32.Update(0x00010000u + 200'000u, 1'331'072));
}
} // namespace

int main() {
    test_commands();
    test_queue_order();
    test_timeout_and_cancel();
    test_link_loss();
    test_microphone();
    test_microphone_cap();
    test_microphone_truncated();
    test_media();
    test_monitor_tsf_clock();
    puts("drh_transport_test: ok");
}
