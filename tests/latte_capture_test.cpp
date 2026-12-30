// The recorded command stream format: round trip, and rejection of damaged or malformed files.
#include "latte_capture.h"
#include "runtime.h"
#include <algorithm>
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <stdexcept>

namespace {
using latte::CaptureKind;
using latte::CaptureWriter;
using Bytes = std::vector<uint8_t>;

const std::string directory =
    (std::filesystem::temp_directory_path() / "latte_capture_test.").string() + std::to_string(platform::process_id());
const std::string path = directory + "/stream";

Bytes contents() {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
void store(const Bytes &bytes) {
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(bytes.data()), bytes.size());
}
void rejected(const char *reason) {
    try {
        latte::read_capture(path);
    } catch (const std::runtime_error &e) {
        if (std::strstr(e.what(), reason) && std::strstr(e.what(), path.c_str())) return;
        std::fprintf(stderr, "expected \"%s\", got \"%s\"\n", reason, e.what());
        std::abort();
    }
    std::fprintf(stderr, "accepted a file that should fail with \"%s\"\n", reason);
    std::abort();
}

latte::ProcessorState sample_state() {
    latte::ProcessorState state{};
    auto &r = state.fixed;
    r.registers[0x28380 / 4] = 0xFF;
    r.registers.back() = 0x12345678;
    r.submitted = r.retired = 7;
    r.draws = 90;
    r.sampled_clock = 1ull << 40;
    r.read_index = r.write_index = 65535;
    r.instances = 3;
    r.shadow_base[7] = 0x10001000;
    r.predicate_active = 1;
    state.open_queries = {0x100};
    state.queries = {{0x100, 5}};
    state.query_samples = {{0x200, 1ull << 33}, {0x300, 0}};
    return state;
}

const Bytes piece(64, 0xAB), packet{0xC0, 0x00, 0x10, 0x00, 0, 0, 0, 0};
constexpr uint32_t base = 0x10000000;

latte::SavedTarget sample_target() {
    latte::SavedTarget target{latte::SavedTarget::Color, base, {}, {{0, 0}, {1, 0}}, 2};
    auto field = [&](unsigned i, uint32_t value) { target.surface[i] = __builtin_bswap32(value); };
    for (unsigned i : {1, 2, 3}) field(i, 32);
    field(4, 2);
    field(8, 0x1000);
    field(9, base);
    field(10, 0x800);
    field(11, base + 0x1000);
    return target;
}

void write_sample() {
    CaptureWriter out(path, 0x0005000010101010);
    out.map(base, 0x2000);
    out.memory(base + 0x40, piece);
    out.target(sample_target());
    out.target({latte::SavedTarget::MultisampleDepth, 0x1234, {}, {}});
    latte::CaptureFrame shown{};
    shown.scans[0] = {0x15000000, 1280, 720, 5120, 0, 7};
    out.frame(shown);
    out.state(sample_state());
    out.map(0xF4000000, 0x1000);
    out.memory(0xF4000FC0, piece);
    out.submission(0x20000000, packet);
    out.write_register(0x8958, 4);
    out.clock(99);
    out.wait(true);
    latte::CaptureFrame frame{};
    frame.scans[1] = {0x14000000, 854, 480, 3584, 0, 1};
    frame.draws = 95;
    frame.retired = 8;
    out.frame(frame);
    out.finish();
}

void round_trip() {
    write_sample();
    const auto in = latte::read_capture(path);
    assert(in.title_id == 0x0005000010101010);
    const auto expected = sample_state();
    assert(!std::memcmp(&in.state.fixed, &expected.fixed, sizeof expected.fixed));
    assert(in.state.open_queries == expected.open_queries && in.state.queries == expected.queries);
    assert(in.state.query_samples == expected.query_samples);
    assert(in.initial.size() == 2);
    assert(in.initial[0].kind == CaptureKind::Map && in.initial[0].address == base && in.initial[0].value == 0x2000);
    assert(in.initial[1].kind == CaptureKind::Memory && in.initial[1].address == base + 0x40);
    assert(std::ranges::equal(in.initial[1].bytes, piece));
    const auto target = sample_target();
    assert(in.targets.size() == 2 && in.targets[0].kind == target.kind && in.targets[0].address == base);
    assert(in.targets[0].surface == target.surface && in.targets[0].planes == target.planes);
    assert(in.targets[0].reload == 2 && !in.targets[1].reload);
    assert(in.targets[1].kind == latte::SavedTarget::MultisampleDepth && in.targets[1].address == 0x1234);
    assert(in.events.size() == 6);
    assert(in.events[0].kind == CaptureKind::Map && in.events[1].address == 0xF4000FC0);
    assert(in.events[2].kind == CaptureKind::Submission && in.events[2].value == 0x20000000);
    assert(std::ranges::equal(in.events[2].bytes, packet));
    assert(in.events[3].kind == CaptureKind::Register && in.events[3].address == 0x8958 && in.events[3].value == 4);
    assert(in.events[4].kind == CaptureKind::Wait && in.events[4].value == 1);
    assert(in.events[5].kind == CaptureKind::Frame && in.events[5].value == 0);
    assert(in.clocks == std::vector<uint64_t>{99} && in.frames.size() == 1);
    assert(in.shown.scans[0].addr == 0x15000000 && in.shown.scans[0].flips && !in.shown.scans[1].flips);
    const auto &frame = in.frames[0];
    assert(frame.draws == 95 && frame.retired == 8 && !frame.scans[0].flips && frame.scans[1].flips);
    assert(frame.scans[1].addr == 0x14000000 && frame.scans[1].width == 854 && frame.scans[1].height == 480 &&
           frame.scans[1].pitch == 3584);
}

void damaged() {
    write_sample();
    const auto good = contents();
    for (size_t size : {size_t(0), size_t(7), size_t(39), size_t(40), good.size() / 2, good.size() - 1}) {
        store({good.begin(), good.begin() + size});
        rejected("truncated");
    }
    auto bad = good;
    bad[0] ^= 1;
    store(bad);
    rejected("not a Latte capture");
    bad = good;
    ++bad[8];
    store(bad);
    rejected("version 4");
    // Reserved, title, size, checksum and payload bytes.
    for (size_t at : {size_t(12), size_t(16), size_t(24), size_t(32), size_t(40), good.size() / 2, good.size() - 1}) {
        bad = good;
        bad[at] ^= 0x10;
        store(bad);
        rejected(at == 24 ? "size" : "damaged");
    }
    bad = good;
    bad.push_back(0);
    store(bad);
    rejected("size");
    std::filesystem::remove(path);
    rejected("cannot open");
}

// Files with a valid checksum whose content is out of range.
void malformed() {
    auto check = [](const char *reason, const std::function<void(CaptureWriter &)> &events, bool state = true) {
        CaptureWriter out(path, 0);
        out.map(base, 0x1000);
        if (state) out.state(sample_state());
        events(out);
        out.frame({});
        out.finish();
        rejected(reason);
    };
    check("memory", [](auto &out) { out.memory(base + 0xFC4, piece); });
    check("memory", [](auto &out) { out.memory(0xFFFFFFE0, piece); });
    check("memory", [](auto &out) { out.memory(base, {}); });
    check("mapping", [](auto &out) { out.map(base + 4, 0x1000); });
    check("mapping", [](auto &out) { out.map(base, 0); });
    check("mapping", [](auto &out) { out.map(0xFFFFF000, 0x2000); });
    check("submission", [](auto &out) { out.submission(0, {}); });
    check("submission", [](auto &out) { out.submission(0, std::span(packet).first(7)); });
    check("submission", [](auto &out) { out.submission(0x00800000, packet); });
    check("submission", [](auto &out) { out.submission(0, Bytes(65536 * 4)); });
    check("register", [](auto &out) { out.write_register(0x40000, 0); });
    check("register", [](auto &out) { out.write_register(0x8959, 0); });
    // The file maps one page, and the sample's mips lie in the next.
    check(
        "target outside",
        [](auto &out) {
            out.target(sample_target());
            out.state(sample_state());
        },
        false);
    check(
        "target size",
        [](auto &out) {
            auto target = sample_target();
            target.surface[1] = 0;
            out.target(target);
            out.state(sample_state());
        },
        false);
    using Planes = std::vector<std::pair<uint32_t, uint32_t>>;
    auto planes = [&](latte::SavedTarget::Kind kind, const Planes &planes) {
        check(
            "bad target plane",
            [&](auto &out) {
                auto target = sample_target();
                target.kind = kind;
                target.surface[10] = 0;
                target.planes = planes;
                out.target(target);
                out.state(sample_state());
            },
            false);
    };
    for (auto kind : {latte::SavedTarget::Color, latte::SavedTarget::Depth})
        for (const auto &bad : {Planes{}, Planes{{2, 0}}, Planes{{0, 0}, {0, 1}}}) planes(kind, bad);
    planes(latte::SavedTarget::Described, {{0, 0}});
    // 32 pixels have six mips.
    check(
        "bad target plane",
        [](auto &out) {
            auto target = sample_target();
            target.surface[4] = __builtin_bswap32(7);
            target.surface[10] = 0;
            target.planes = {{5, 0}, {6, 0}};
            out.target(target);
            out.state(sample_state());
        },
        false);
    check(
        "second frame",
        [](auto &out) {
            out.frame({});
            out.frame({});
            out.state(sample_state());
        },
        false);
    check("bad target", [](auto &out) { out.target({latte::SavedTarget::Count, 0, {}, {}}); }, false);
    check("target after", [](auto &out) { out.target(sample_target()); });
    check("second processor state", [](auto &out) { out.state(sample_state()); });
    check("before the processor state", [](auto &out) { out.write_register(0x8958, 0); }, false);
    check(
        "ring index",
        [](auto &out) {
            auto state = sample_state();
            state.fixed.read_index = 65536;
            out.state(state);
        },
        false);
    CaptureWriter out(path, 0);
    out.state(sample_state());
    out.finish();
    rejected("no frames");
}

void unfinished() {
    std::filesystem::remove(path);
    {
        CaptureWriter out(path, 0);
        out.state(sample_state());
        assert(!std::filesystem::exists(path) && !std::filesystem::is_empty(directory));
    }
    assert(std::filesystem::is_empty(directory));
    try {
        CaptureWriter out(directory + "/missing/stream", 0);
    } catch (const std::runtime_error &) {
        return;
    }
    assert(!"a capture in a missing directory must fail");
}

// The pieces that differ are joined into runs, within a page.
void changes() {
    alignas(64) static uint8_t now[0x3000], before[0x3000];
    std::vector<std::pair<uint32_t, size_t>> runs;
    auto scan = [&] {
        runs.clear();
        latte::changed_pieces(now, before, {0x1000, 0x3000}, [&](uint32_t address, std::span<const uint8_t> bytes) {
            assert(!std::memcmp(bytes.data(), now + address, bytes.size()));
            runs.emplace_back(address, bytes.size());
            std::memcpy(before + address, bytes.data(), bytes.size());
        });
    };
    now[0xFFF] = now[0x1000] = now[0x107F] = now[0x1FFF] = now[0x2000] = 1;
    scan();
    assert((runs == std::vector<std::pair<uint32_t, size_t>>{{0x1000, 128}, {0x1FC0, 64}, {0x2000, 64}}));
    scan();
    assert(runs.empty());
}
}

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
void ppc_no_process(const char *) { std::abort(); }
std::vector<MappedRange> mapped_ranges() { return {}; }
void log_line(const char *, ...) {}
void fatal(const char *, ...) { std::abort(); }

int main() {
    std::filesystem::create_directories(directory);
    round_trip();
    damaged();
    malformed();
    unfinished();
    changes();
    std::filesystem::remove_all(directory);
    puts("latte_capture_test: ok");
}
