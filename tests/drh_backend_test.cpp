// Host test of the virtual DRH (runtime/drh_backend.h) against a fake link: which commands are answered
// at home, forwarded or refused, the packets and results, the virtual pad's unchanged answers, and the
// state the ccr_cdc commands and the HLE share.
//
// c++ -std=c++20 -Wall -Iruntime tests/drh_backend_test.cpp runtime/drh_backend.cpp -o drh_backend_test
//     -lpthread && ./drh_backend_test
#include "drh_backend.h"
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <thread>

void log_line(const char *, ...) {}

namespace {

int g_failures = 0;
#define CHECK(condition)                                                            \
    do {                                                                            \
        if (!(condition)) {                                                         \
            fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #condition); \
            g_failures++;                                                           \
        }                                                                           \
    } while (0)

using Bytes = std::vector<uint8_t>;
using drh::CdcReply;
using drh::Dest;

// A GamePad that answers from a function, at once or when told. Every command it receives is kept.
class FakeLink : public drh::Link {
public:
    drh::LinkStatus state{true, true, true, uint8_t(3), 1, 5};
    std::optional<Bytes> report;
    std::chrono::milliseconds report_age{0};
    // Returns the reply, or nothing to hold the command until release().
    std::function<std::optional<CdcReply>(const Bytes &)> responder;
    std::vector<Bytes> sent;
    std::vector<std::chrono::milliseconds> timeouts;
    std::deque<std::function<void()>> held;
    std::mutex mutex;
    std::condition_variable changed;

    drh::LinkStatus status() const override { return state; }
    void command(Bytes packet, std::chrono::milliseconds timeout, std::function<void(CdcReply)> done) override {
        std::optional<CdcReply> reply;
        {
            std::lock_guard lock(mutex);
            sent.push_back(packet);
            timeouts.push_back(timeout);
            if (!state.ready) reply = CdcReply{drh::kCdcNoDevice, {}};
            else if (responder) reply = responder(packet);
            if (!reply) {
                held.push_back([done, packet, this] { done(responder_after(packet)); });
                changed.notify_all();
            }
        }
        if (reply) done(*reply);
    }
    std::optional<Bytes> input(std::chrono::milliseconds *age) const override {
        if (age) *age = report_age;
        return report;
    }
    // The reply for held commands.
    std::function<CdcReply(const Bytes &)> after;
    CdcReply responder_after(const Bytes &packet) { return after(packet); }
    void release() {
        std::function<void()> next;
        {
            std::lock_guard lock(mutex);
            if (held.empty()) return;
            next = std::move(held.front());
            held.pop_front();
        }
        next();
    }
    size_t count() {
        std::lock_guard lock(mutex);
        return sent.size();
    }
};

// A reply to a packet: the same service and method, the reply flags, a status and a payload.
CdcReply reply_to(const Bytes &request, Bytes payload, uint16_t status = 0) {
    Bytes p = {0x7e, 0x01, request[2], request[3], 0, uint8_t(1 | (request[5] >> 5) << 2), request[6], request[7],
               uint8_t(status >> 8), uint8_t(status), uint8_t(payload.size() >> 8), uint8_t(payload.size())};
    p.insert(p.end(), payload.begin(), payload.end());
    return {0, p};
}

// A typed command's object in guest memory: the destination at +0x14 and the payload from +0x18.
struct Object {
    Bytes memory = Bytes(0x31c);
    Object(uint32_t dest, const Bytes &payload = {}) {
        memory[0x17] = uint8_t(dest);
        if (!payload.empty()) memcpy(&memory[0x18], payload.data(), payload.size());
    }
    drh::Span span() { return {memory.data(), 0x10001000, uint32_t(memory.size())}; }
    Bytes reply(size_t size) const { return Bytes(memory.begin() + 0x18, memory.begin() + 0x18 + size); }
};

struct Run {
    int32_t result;
    bool waited;
};

// Runs one typed command whose object is its input and output vector, as nsysccr passes it. Waits
// for a held answer: it is released by the caller's thread.
Run typed(uint32_t cmd, Object &object, bool with_output = true) {
    drh::Backend &backend = drh::Backend::get();
    drh::Span in[1] = {object.span()}, out[1] = {object.span()};
    drh::Completion now;
    std::mutex mutex;
    std::condition_variable cv;
    std::optional<drh::Completion> later;
    bool done = backend.ioctlv(cmd, in, std::span<const drh::Span>(out, with_output ? 1 : 0), now,
                               [&](drh::Completion c) {
                                   std::lock_guard lock(mutex);
                                   later = std::move(c);
                                   cv.notify_all();
                               });
    if (!done) {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return later.has_value(); });
        now = std::move(*later);
    }
    now.apply();
    return {now.result, !done};
}

int32_t typed_result(uint32_t cmd, uint32_t dest, const Bytes &payload = {}, Bytes *reply = nullptr,
                     size_t reply_size = 0) {
    Object object(dest, payload);
    Run run = typed(cmd, object, reply_size > 0);
    if (reply) *reply = object.reply(reply_size);
    return run.result;
}

// A fresh GamePad link for a test body, cleared after.
struct Linked {
    FakeLink link;
    Linked() { drh::Backend::get().set_link(&link); }
    ~Linked() { drh::Backend::get().set_link(nullptr); }
};

Bytes uic_request() { return {0x7e, 1, 0, 0x08, 0, 0x40, 5, 6, 0, 0, 0, 0}; }

void test_packets() {
    Linked l;
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, Bytes(772, 0xab))); };
    Bytes reply;
    CHECK(typed_result(506, 2, {}, &reply, 772) == 0);
    CHECK(l.link.sent.size() == 1 && l.link.sent[0] == uic_request());
    CHECK(reply == Bytes(772, 0xab));
    CHECK(l.link.timeouts[0] == std::chrono::milliseconds(700));

    // The brightness command Barista sends: 5/0x14, one byte.
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, {})); };
    CHECK(typed_result(521, 2, {3}) == 0);
    CHECK((l.link.sent.back() == Bytes{0x7e, 1, 0, 0x08, 0, 0x40, 5, 0x14, 0, 0, 0, 1, 3}));
    // The camera command: 4/8 with four bytes.
    CHECK(typed_result(408, 2, {0, 2, 0x0f, 0xbc}) == 0);
    CHECK((l.link.sent.back() == Bytes{0x7e, 1, 0, 0x08, 0, 0x40, 4, 8, 0, 0, 0, 4, 0, 2, 0x0f, 0xbc}));
    // A wrong payload size is IOS-PAD's size error and sends nothing.
    size_t before = l.link.count();
    Object short_object(2);
    short_object.memory.resize(0x18);
    drh::Span in[1] = {short_object.span()};
    drh::Completion now;
    CHECK(drh::Backend::get().ioctlv(521, in, {}, now, nullptr) && now.result == drh::kWrongSize);
    CHECK(l.link.count() == before);
}

void test_reply_translation() {
    Linked l;
    // A nonzero GamePad status.
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, {}, 0x0004)); };
    CHECK(typed_result(521, 2, {1}) == int32_t(0xffe30004));
    CHECK(l.link.count() == 1); // a side effect is not repeated
    // A reply of another command, and of the wrong size.
    l.link.responder = [](const Bytes &p) {
        Bytes b = reply_to(p, Bytes(772)).packet;
        b[7] = 7;
        return std::optional(CdcReply{0, b});
    };
    CHECK(typed_result(506, 2, {}, nullptr, 772) == drh::kBadMethod);
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, Bytes(700))); };
    CHECK(typed_result(506, 2, {}, nullptr, 772) == drh::kBadSize);
    // A reply that does not fit the output vector.
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, Bytes(772))); };
    Object small(2);
    small.memory.resize(0x18 + 100);
    drh::Span in[1] = {small.span()}, out[1] = {small.span()};
    drh::Completion now;
    CHECK(drh::Backend::get().ioctlv(506, in, out, now, nullptr) && now.result == drh::kReplyTooLong);
    // The GamePad is not on the link: the link's own error.
    l.link.state.ready = false;
    CHECK(typed_result(506, 2, {}, nullptr, 772) == drh::kCdcNoDevice);
    CHECK(typed_result(521, 2, {1}) == drh::kCdcNoDevice);
    l.link.state.ready = true;
    // Only the first GamePad exists.
    size_t before = l.link.count();
    CHECK(typed_result(506, 3, {}, nullptr, 772) == drh::kCdcNoDevice);
    CHECK(l.link.count() == before);
}

void test_retries() {
    Linked l;
    // A read whose reply is lost is asked again, 3 more times as IOS-PAD does.
    l.link.responder = [](const Bytes &) { return std::optional(CdcReply{drh::kCdcTimeout, {}}); };
    CHECK(typed_result(506, 2, {}, nullptr, 772) == drh::kCdcTimeout);
    CHECK(l.link.count() == 4);
    // A command that changes the GamePad is not: a timeout does not say it did nothing.
    l.link.sent.clear();
    CHECK(typed_result(521, 2, {2}) == drh::kCdcTimeout);
    CHECK(l.link.count() == 1);
    // A read answered on the second try.
    l.link.sent.clear();
    int calls = 0;
    l.link.responder = [&](const Bytes &p) {
        return std::optional(++calls == 1 ? CdcReply{drh::kCdcTimeout, {}} : reply_to(p, Bytes(772, 1)));
    };
    CHECK(typed_result(506, 2, {}, nullptr, 772) == 0 && l.link.count() == 2);
    // A status is final even for a read.
    l.link.sent.clear();
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, {}, 0x000f)); };
    CHECK(typed_result(506, 2, {}, nullptr, 772) == int32_t(0xffe3000f) && l.link.count() == 1);
}

void test_async() {
    Linked l;
    l.link.after = [](const Bytes &p) { return reply_to(p, Bytes(772, 7)); };
    // The GamePad answers later, from another thread: the request stays open.
    std::thread releaser([&] {
        std::unique_lock lock(l.link.mutex);
        l.link.changed.wait(lock, [&] { return !l.link.held.empty(); });
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        l.link.release();
    });
    Object object(2);
    Run run = typed(506, object);
    releaser.join();
    CHECK(run.waited && run.result == 0 && object.reply(772) == Bytes(772, 7));
}

// The command is refused whether or not the guest gives it an output vector: the one that fits it
// answers with the refusal.
bool refused(uint32_t cmd, uint32_t dest) {
    int32_t without = typed_result(cmd, dest, Bytes(300));
    int32_t with = typed_result(cmd, dest, Bytes(300), nullptr, 300);
    return without != 0 && with != 0 && (without == ios::kInvalid || with == ios::kInvalid);
}

void test_refused() {
    Linked l;
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, Bytes(1024))); };
    // Firmware update and activation, reset, EEPROM and UIC writes, shutdown, Wi-Fi settings and
    // credentials, WPS, shutdown and unknown commands.
    for (uint32_t cmd : {1u, 2u, 3u, 4u, 5u, 7u, 8u, 9u, 10u, 11u, 12u, 100u, 102u, 103u, 110u, 204u, 205u, 206u,
                         209u, 210u, 401u, 403u, 412u, 413u, 417u, 418u, 421u, 425u, 427u, 429u, 431u, 503u, 512u,
                         513u, 517u, 518u, 519u, 523u, 524u, 525u, 527u, 530u, 999u})
        CHECK(refused(cmd, 2));
    // The same for the DRH, whose own answers are only its own.
    for (uint32_t cmd : {1u, 2u, 100u, 103u, 110u, 204u, 431u, 512u}) CHECK(refused(cmd, 1));
    CHECK(l.link.count() == 0);
    // A GamePad's DRH-only command, and a DRH command that is the GamePad's.
    CHECK(typed_result(202, 2, {}, nullptr, 55) == ios::kInvalid);
    CHECK(typed_result(521, 1, {1}) == ios::kInvalid);
    CHECK(typed_result(506, 1, {}, nullptr, 772) == ios::kInvalid);
    CHECK(typed_result(506, 0, {}, nullptr, 772) == ios::kInvalid);
    CHECK(typed_result(506, 4, {}, nullptr, 772) == ios::kInvalid);
    CHECK(l.link.count() == 0);
}

// The reversible commands nsysccr's wrappers send with these payload sizes (service, method, in, out).
struct Forwarded {
    uint32_t cmd;
    uint8_t service, method;
    size_t in, out;
};

void test_forwarded() {
    Linked l;
    l.link.responder = [](const Bytes &p) {
        size_t size = p[6] == 4 && p[7] == 0x18 ? 2 : p[6] == 4 && p[7] == 0x1f ? 0x100 : 0;
        return std::optional(reply_to(p, Bytes(size, 0x33)));
    };
    for (Forwarded f : {Forwarded{410, 4, 0x0a, 1, 0}, {514, 5, 0x0e, 5, 0}, {529, 5, 0x1d, 0x20, 0},
                        {419, 4, 0x14, 4, 0}, {423, 4, 0x18, 2, 2}, {428, 4, 0x1f, 0x20, 0x100},
                        {522, 5, 0x16, 1, 0}}) {
        size_t before = l.link.count();
        Bytes reply;
        CHECK(typed_result(f.cmd, 2, Bytes(f.in, 0x5a), &reply, f.out) == 0);
        CHECK(l.link.count() == before + 1);
        const Bytes &sent = l.link.sent.back();
        CHECK(sent.size() == 12 + f.in && sent[5] == 0x40 && sent[6] == f.service && sent[7] == f.method);
        CHECK(sent[10] == f.in >> 8 && sent[11] == (f.in & 0xff));
        if (f.out) CHECK(reply == Bytes(f.out, 0x33));
        // An object too short for the payload is IOS-PAD's size error and sends nothing.
        Object short_object(2);
        short_object.memory.resize(0x18 + f.in - 1);
        drh::Span short_in[1] = {short_object.span()};
        drh::Span short_out[1] = {short_object.span()};
        drh::Completion now;
        CHECK(drh::Backend::get().ioctlv(f.cmd, short_in, std::span<const drh::Span>(short_out, f.out ? 1 : 0), now,
                                         nullptr) &&
              now.result == drh::kWrongSize);
        CHECK(l.link.count() == before + 1);
        // Not for the DRH.
        CHECK(typed_result(f.cmd, 1, Bytes(f.in), nullptr, f.out) == ios::kInvalid);
    }

    // The virtual surround parameter: a 0x20-byte request in the object and a separate, caller-sized reply.
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, Bytes(12, 0x44))); };
    Object object(2, Bytes(0x20, 0x11));
    Bytes reply(12, 0);
    drh::Span in[1] = {object.span()};
    drh::Span out[1] = {{reply.data(), 0x10007000, 12}};
    drh::Completion now;
    CHECK(drh::Backend::get().ioctlv(528, in, out, now, nullptr));
    now.apply();
    CHECK(now.result == 0 && reply == Bytes(12, 0x44));
    CHECK(l.link.sent.back().size() == 12 + 0x20 && l.link.sent.back()[6] == 5 && l.link.sent.back()[7] == 0x1c);
}

// The raw command: header (frag flag, frag low, destination, flags, type, service, method, timeout, retries).
int32_t raw(Linked &l, uint8_t dest, uint8_t service, uint8_t method, const Bytes &payload, Bytes &reply,
            bool only_out = true) {
    (void)only_out;
    Bytes header = {1, 0, dest, 0, 0, service, method, 0, 0, 0, 0, 0, 0, 0, 0};
    Bytes request = payload;
    reply.assign(1024, 0);
    drh::Span in[2] = {{header.data(), 0x10002000, 15}, {request.data(), 0x10003000, uint32_t(request.size())}};
    drh::Span out[1] = {{reply.data(), 0x10004000, uint32_t(reply.size())}};
    drh::Completion now;
    std::mutex mutex;
    std::condition_variable cv;
    std::optional<drh::Completion> later;
    bool done = drh::Backend::get().ioctlv(900, in, out, now, [&](drh::Completion c) {
        std::lock_guard lock(mutex);
        later = std::move(c);
        cv.notify_all();
    });
    if (!done) {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return later.has_value(); });
        now = std::move(*later);
    }
    now.apply();
    (void)l;
    return now.result;
}

void test_raw() {
    Linked l;
    Bytes reply;
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, Bytes(772, 9))); };
    // A permitted command: the whole reply packet comes back.
    CHECK(raw(l, 2, 5, 6, {}, reply) == 0);
    CHECK(l.link.sent.size() == 1 && l.link.sent[0] == uic_request());
    CHECK(reply[0] == 0x7e && reply[6] == 5 && reply[7] == 6 && reply[10] == 3 && reply[11] == 4 && reply[12] == 9);
    // The header's timeout is not used.
    CHECK(l.link.timeouts[0] == std::chrono::milliseconds(700));
    // A GamePad's status is not an error of a raw command.
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, {}, 0x0400)); };
    CHECK(raw(l, 2, 5, 6, {}, reply) == 0 && reply[8] == 0x04 && reply[9] == 0);
    // The DRH answers its own, as a packet.
    size_t before = l.link.count();
    CHECK(raw(l, 1, 0, 0, {}, reply) == 0);
    CHECK(reply[5] == 0x05 && reply[6] == 0 && reply[7] == 0 && reply[11] == 8 && reply[12] == 0x19);
    CHECK(raw(l, 1, 2, 0, {}, reply) == 0 && reply[11] == 0);
    CHECK(l.link.count() == before);
    // Update start and data, reset, UIC and EEPROM writes, state changes, unknown methods.
    for (auto [service, method] : std::initializer_list<std::pair<int, int>>{
             {0, 2}, {0, 3}, {0, 1}, {0, 4}, {0, 5}, {1, 0}, {1, 10}, {5, 12}, {5, 13}, {5, 27}, {4, 0}, {4, 26},
             {4, 14}, {5, 99}, {9, 9}})
        CHECK(raw(l, 2, service, method, Bytes(32), reply) == ios::kInvalid);
    CHECK(raw(l, 1, 4, 26, {}, reply) == ios::kInvalid);
    CHECK(raw(l, 4, 5, 6, {}, reply) == ios::kInvalid);
    CHECK(l.link.count() == before);
    // A raw command's reply is cut to the output vector.
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, Bytes(772, 9))); };
    Bytes header = {1, 0, 2, 0, 0, 5, 6, 0, 0, 0, 0, 0, 0, 0, 0}, request, small(20, 0xee);
    drh::Span in[2] = {{header.data(), 0x10002000, 15}, {request.data(), 0x10003000, 0}};
    drh::Span out[1] = {{small.data(), 0x10004000, 20}};
    drh::Completion now;
    CHECK(drh::Backend::get().ioctlv(900, in, out, now, nullptr) && now.result == 0);
    now.apply();
    CHECK(small[0] == 0x7e && small[19] == 9);
    // A header of the wrong length.
    in[0].len = 14;
    CHECK(drh::Backend::get().ioctlv(900, in, out, now, nullptr) && now.result == drh::kWrongSize);
}

void test_nfc() {
    Linked l;
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, Bytes(592, 0))); };
    auto nfc = [&](uint8_t operation) {
        Object object(2);
        Bytes request(592, 0), reply(592, 0xff);
        request[0] = operation;
        drh::Span in[2] = {object.span(), {request.data(), 0x10005000, 592}};
        drh::Span out[1] = {{reply.data(), 0x10006000, 592}};
        drh::Completion now;
        bool done = drh::Backend::get().ioctlv(516, in, out, now, nullptr);
        now.apply();
        return std::pair(done ? now.result : 1, reply[0]);
    };
    for (uint8_t operation : {0x00, 0x04, 0x05, 0x06, 0x14, 0x15}) CHECK(nfc(operation) == std::pair(0, uint8_t(0)));
    size_t sent = l.link.count();
    CHECK(sent == 6);
    // The tag write and unknown operations stay home.
    CHECK(nfc(0x16).first == ios::kInvalid);
    CHECK(nfc(0x40).first == ios::kInvalid);
    CHECK(l.link.count() == sent);
    // A request longer than IOS-PAD's buffer is not sent.
    Bytes oversize(70000, 0);
    CHECK(drh::Backend::get().perform_wait(516, Dest::Drc0, oversize).result == drh::kWrongSize);
    CHECK(l.link.count() == sent);
    // The request carries the whole body, from the second vector.
    CHECK(l.link.sent[0].size() == 12 + 592 && l.link.sent[0][5] == 0x40 && l.link.sent[0][6] == 5 &&
          l.link.sent[0][7] == 0x10 && l.link.sent[0][10] == 0x02 && l.link.sent[0][11] == 0x50);
    // Without a read of the input report, no status.
    CHECK(drh::Backend::get().nfc_status() == 0);
    l.link.report = Bytes(128, 0);
    (*l.link.report)[80] = 0xe5;
    CHECK(drh::Backend::get().nfc_status() == 5);
    CHECK(!drh::Backend::get().tv_menu());
    (*l.link.report)[80] = 0x10;
    CHECK(drh::Backend::get().tv_menu());
    l.link.report_age = std::chrono::seconds(2);
    CHECK(!drh::Backend::get().tv_menu() && drh::Backend::get().nfc_status() == 0);
    // The HLE form.
    l.link.report_age = {};
    Bytes body(592, 0);
    body[0] = 0x14;
    auto answer = drh::Backend::get().perform_wait(516, Dest::Drc0, body);
    CHECK(answer.result == 0 && answer.payload().size() == 592);
    body[0] = 0x16;
    CHECK(drh::Backend::get().perform_wait(516, Dest::Drc0, body).result == ios::kInvalid);
}

// What the virtual pad has always answered, with no link.
void test_virtual() {
    drh::Backend &backend = drh::Backend::get();
    CHECK(!backend.has_link());
    // 802: a count of one and zeros, in one output vector of 0x37 bytes.
    Bytes list(0x37, 0xee);
    drh::Span out[1] = {{list.data(), 0x10000100, 0x37}};
    drh::Completion now;
    CHECK(backend.ioctlv(802, {}, out, now, nullptr) && now.result == 0);
    now.apply();
    Bytes expected(0x37, 0);
    expected[0] = 1;
    CHECK(list == expected);
    CHECK(backend.ioctlv(802, out, out, now, nullptr) && now.result == int32_t(0xFFEE0066));
    CHECK(backend.ioctlv(802, {}, {}, now, nullptr) && now.result == int32_t(0xFFEE0066));
    out[0].len = 0x38;
    CHECK(backend.ioctlv(802, {}, out, now, nullptr) && now.result == int32_t(0xFFEE0069));
    // 502: one input vector, whatever it holds, and no output.
    Bytes pattern(8, 1);
    drh::Span led[1] = {{pattern.data(), 0x10000200, 8}};
    CHECK(backend.ioctlv(502, led, {}, now, nullptr) && now.result == 0);
    CHECK(backend.ioctlv(502, {}, {}, now, nullptr) && now.result == int32_t(0xFFEE0066));
    CHECK(backend.ioctlv(502, led, led, now, nullptr) && now.result == int32_t(0xFFEE0066));
    // Anything else for a GamePad has no stand-in, as before.
    for (auto [cmd, output] : std::initializer_list<std::pair<uint32_t, bool>>{
             {506, true}, {507, true}, {521, false}, {800, false}, {999, false}}) {
        Object object(2, {1});
        CHECK(typed(cmd, object, output).result == ios::kInvalid);
    }
    // The HLE's settings are the same without a link.
    CHECK(backend.lcd_power() == 1 && backend.lcd_mode() == 1 && backend.cabc_mode() == 0);
    CHECK(backend.nfc_status() == 0 && !backend.tv_menu() && backend.pairing_state() == 0);
    CHECK(backend.start_pairing(600) == 0 && backend.pairing_state() == 0 && backend.stop_pairing() == drh::kNotPairing);
    CHECK(backend.associated());
    backend.set_lcd_mode(4);
    CHECK(backend.lcd_mode() == 4);
    backend.reset_lcd_settings();
    CHECK(backend.lcd_mode() == 1);
    CHECK(backend.perform_wait(516, Dest::Drc0, Bytes(592)).result == ios::kInvalid);
}

void test_drh_local() {
    drh::Backend &backend = drh::Backend::get();
    Bytes reply;
    // Version: running and active, 8 bytes.
    CHECK(typed_result(0, 1, {}, &reply, 8) == 0 && reply == (Bytes{0x19, 0x0c, 0x01, 0x17, 0x19, 0x0c, 0x01, 0x17}));
    CHECK(typed_result(200, 1) == 0);
    CHECK(typed_result(201, 1, {}, &reply, 7) == 0 && reply[0] == 1);
    CHECK(typed_result(202, 1, {}, &reply, 55) == 0 && reply[0] == 1 && reply[1] == 0);
    CHECK(typed_result(208, 1, {}, &reply, 4) == 0 && reply == Bytes(4, 0));
    CHECK(typed_result(404, 1, {}, &reply, 28) == 0 && reply.size() == 28 && reply[3] == 0x0b && reply[7] == 0x40);
    // The DRH's state is shared with the backend.
    CHECK(backend.drh_state() == drh::Backend::kStateCafe && !backend.eco());
    CHECK(typed_result(406, 1, {}, &reply, 1) == 0 && reply[0] == 0xff);
    CHECK(typed_result(400, 1, {4}) == 0);
    CHECK(backend.eco() && backend.drh_state() == 4);
    CHECK(typed_result(406, 1, {}, &reply, 1) == 0 && reply[0] == 4);
    CHECK(typed_result(400, 1, {drh::Backend::kStateCafe}) == 0 && !backend.eco());
    CHECK(typed_result(402, 1, {0, 0, 0, 1}) == 0);
    // The local controls: one 4-byte input vector.
    Bytes value = {0, 0, 0, 0};
    drh::Span in[1] = {{value.data(), 0x10007000, 4}};
    drh::Completion now;
    for (uint32_t cmd : {901u, 902u, 903u}) CHECK(backend.ioctlv(cmd, in, {}, now, nullptr) && now.result == 0);
    in[0].len = 3;
    CHECK(backend.ioctlv(901, in, {}, now, nullptr) && now.result == drh::kWrongSize);
    // The command that updates nothing for a DRH with a GamePad link is still a DRH command.
    Linked l;
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, Bytes(8, 2))); };
    CHECK(typed_result(0, 1, {}, &reply, 8) == 0 && reply[0] == 0x19 && l.link.count() == 0);
    CHECK(typed_result(0, 2, {}, &reply, 8) == 0 && reply == Bytes(8, 2) && l.link.count() == 1);
}

void test_linked_state() {
    drh::Backend &backend = drh::Backend::get();
    Linked l;
    // The associated list follows the link.
    Bytes reply;
    CHECK(typed_result(202, 1, {}, &reply, 55) == 0 && reply[0] == 1);
    l.link.state.associated = false;
    CHECK(typed_result(202, 1, {}, &reply, 55) == 0 && reply[0] == 0);
    Bytes list(0x37, 0xee);
    drh::Span out[1] = {{list.data(), 0x10000100, 0x37}};
    drh::Completion now;
    CHECK(backend.ioctlv(802, {}, out, now, nullptr) && now.result == 0);
    now.apply();
    CHECK(list[0] == 0 && list[1] == 0 && !backend.associated());
    l.link.state.associated = true;
    l.link.state.ready = false;
    CHECK(!backend.associated());
    l.link.state.ready = true;
    CHECK(backend.associated());
    // The message LED goes to the GamePad when there is one.
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, {})); };
    Object led(2, Bytes(102, 1));
    CHECK(typed(502, led, false).result == 0);
    CHECK(l.link.count() == 1 && l.link.sent[0][6] == 5 && l.link.sent[0][7] == 2 && l.link.sent[0][11] == 102);

    // The LCD mode is the GamePad's brightness: the first read asks it and the rest are the cache.
    l.link.sent.clear();
    l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, p[7] == 0x15 ? Bytes{4} : Bytes{})); };
    CHECK(backend.lcd_mode() == 4 && backend.lcd_mode() == 4);
    CHECK(l.link.count() == 1 && l.link.sent[0][7] == 0x15);
    // Setting it goes to the GamePad as 5/0x14, and a shared read sees it.
    backend.set_lcd_mode(2);
    CHECK(l.link.count() == 2 && l.link.sent[1] == (Bytes{0x7e, 1, 0, 0x08, 0, 0x40, 5, 0x14, 0, 0, 0, 1, 2}));
    CHECK(backend.lcd_mode() == 2 && l.link.count() == 2);
    // A GamePad that does not answer leaves the setting.
    l.link.responder = [](const Bytes &) { return std::optional(CdcReply{drh::kCdcTimeout, {}}); };
    backend.set_lcd_mode(3);
    CHECK(backend.lcd_mode() == 3);
    // LCD power and the cabc mode are the host's: no command.
    size_t before = l.link.count();
    backend.set_lcd_power(0);
    backend.set_cabc_mode(1);
    CHECK(backend.lcd_power() == 0 && backend.cabc_mode() == 1 && l.link.count() == before);
    backend.set_lcd_power(1);
    backend.set_cabc_mode(0);
}

class FakePairing : public drh::PairingControl {
public:
    bool ready = true;
    // The radio's worker ends the pairing before start returns.
    std::optional<bool> finish_at_once;
    int started = 0, stopped = 0, seconds = 0;
    uint64_t token = 0;
    bool start(int s, uint64_t t) override {
        if (!ready) return false;
        ++started;
        seconds = s;
        token = t;
        if (finish_at_once) drh::Backend::get().pairing_ended(t, *finish_at_once);
        return true;
    }
    void stop() override { ++stopped; }
};

void test_pairing() {
    drh::Backend &backend = drh::Backend::get();
    Bytes reply;
    // The AP MAC while one is known, else the DRH's own.
    CHECK(typed_result(201, 1, {}, &reply, 7) == 0 && reply == (Bytes{1, 2, 0, 0, 0, 0, 1}));
    CHECK(backend.pincode() == 1);
    backend.set_ap_mac(std::array<uint8_t, 6>{0x02, 0x11, 0x22, 0x33, 0x44, 0xe4});
    CHECK(typed_result(201, 1, {}, &reply, 7) == 0 && reply == (Bytes{1, 2, 0x11, 0x22, 0x33, 0x44, 0xe4}));
    // 0xe4 is 11 10 01 00: club, diamond, heart, spade.
    CHECK(backend.pincode() == 3210);
    backend.set_ap_mac(std::array<uint8_t, 6>{0, 0, 0, 0, 0, 0xff});
    CHECK(backend.pincode() == 3333);
    backend.set_ap_mac(std::nullopt);
    CHECK(typed_result(201, 1, {}, &reply, 7) == 0 && reply[6] == 1);

    FakePairing radio;
    backend.set_pairing(&radio);
    // Not before the radio has its sockets: the guest retries.
    radio.ready = false;
    CHECK(backend.start_pairing(600) == drh::kPairingBusy && backend.pairing_state() == 0 && radio.started == 0);
    radio.ready = true;
    CHECK(backend.stop_pairing() == drh::kNotPairing && radio.stopped == 0);
    CHECK(backend.start_pairing(600) == 0 && backend.pairing_state() == 1 && radio.started == 1 && radio.seconds == 600);
    // Again while pairing: nothing is sent.
    CHECK(backend.start_pairing(600) == 0 && backend.pairing_state() == 1 && radio.started == 1);
    backend.pairing_ended(radio.token, true);
    CHECK(backend.pairing_state() == 0);
    // A result with nothing under way changes nothing.
    backend.pairing_ended(radio.token, false);
    CHECK(backend.pairing_state() == 0);
    // The timeout, a stop from elsewhere and a failure: the console's state 2, which the guest answers by starting again.
    CHECK(backend.start_pairing(0) == 0 && radio.seconds == 1);
    backend.pairing_ended(radio.token, false);
    CHECK(backend.pairing_state() == 2);
    CHECK(backend.start_pairing(100000) == 0 && radio.seconds == 3600 && backend.pairing_state() == 1);
    // The guest's own stop.
    CHECK(backend.stop_pairing() == 0 && radio.stopped == 1 && backend.pairing_state() == 0);
    CHECK(backend.stop_pairing() == drh::kNotPairing && radio.stopped == 1);
    // The radio going away ends the pairing.
    CHECK(backend.start_pairing(60) == 0);
    backend.set_pairing(nullptr);
    CHECK(backend.pairing_state() == 2);
    CHECK(backend.start_pairing(60) == 0 && backend.pairing_state() == 0);

    // A result that arrives while start is still running is kept.
    backend.set_pairing(&radio);
    radio.finish_at_once = true;
    CHECK(backend.start_pairing(60) == 0 && backend.pairing_state() == 0);
    radio.finish_at_once = false;
    CHECK(backend.start_pairing(60) == 0 && backend.pairing_state() == 2);
    // A refusal puts the state back as it was.
    radio.finish_at_once.reset();
    radio.ready = false;
    CHECK(backend.start_pairing(60) == drh::kPairingBusy && backend.pairing_state() == 2);
    radio.ready = true;

    // A result for an earlier request, or for a pairing the guest did not ask for (token 0), leaves a newer
    // one under way.
    CHECK(backend.start_pairing(60) == 0 && backend.pairing_state() == 1);
    const uint64_t first = radio.token;
    CHECK(backend.stop_pairing() == 0);
    CHECK(backend.start_pairing(60) == 0 && radio.token != first && radio.token != 0);
    backend.pairing_ended(first, true);
    backend.pairing_ended(0, true);
    CHECK(backend.pairing_state() == 1);
    backend.pairing_ended(radio.token, false);
    CHECK(backend.pairing_state() == 2);
    backend.set_pairing(nullptr);
}

void test_link_clears() {
    drh::Backend &backend = drh::Backend::get();
    {
        Linked l;
        l.link.responder = [](const Bytes &p) { return std::optional(reply_to(p, Bytes(772))); };
        CHECK(backend.has_link());
        CHECK(typed_result(506, 2, {}, nullptr, 772) == 0);
    }
    CHECK(!backend.has_link());
    CHECK(typed_result(506, 2, {}, nullptr, 772) == ios::kInvalid);
    // A command held when the link goes is answered by the link, once.
    FakeLink link;
    link.after = [](const Bytes &) { return CdcReply{drh::kCdcCancelled, {}}; };
    backend.set_link(&link);
    int runs = 0;
    int32_t result = 0;
    Object object(2);
    drh::Span in[1] = {object.span()}, out[1] = {object.span()};
    drh::Completion now;
    CHECK(!backend.ioctlv(506, in, out, now, [&](drh::Completion c) {
        runs++;
        result = c.result;
    }));
    backend.set_link(nullptr);
    link.release();
    CHECK(runs == 1 && result == drh::kCdcCancelled);
}

} // namespace

int main() {
    test_virtual();
    test_packets();
    test_reply_translation();
    test_retries();
    test_async();
    test_refused();
    test_forwarded();
    test_raw();
    test_nfc();
    test_drh_local();
    test_linked_state();
    test_pairing();
    test_link_clears();
    if (g_failures) {
        fprintf(stderr, "%d checks failed\n", g_failures);
        return 1;
    }
    puts("drh_backend_test: ok");
    return 0;
}
