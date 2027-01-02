// Record synthetic PM4 frames from the live command processor thread, then replay the file through
// the real renderer in a second process.
#include "avm.h"
#include "gpu_host_stubs.h"
#include "gx2.h"
#include "gx2_texture_tracker.h"
#include "gx2_vk_device.h"
#include "latte_capture.h"
#include "latte_cp.h"
#include "latte_render.h"
#include "latte_replay.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

#include "../runtime/latte_tcl.cpp"

namespace {
constexpr uint32_t kMemory = 0x80000;
alignas(4096) uint8_t live_ram[kMemory], replay_ram[kMemory];
constexpr uint32_t tv = 0x10000, other = 0x18000, reused = 0x1A000, early = 0x1C000, depth = 0x1E000, multi = 0x50000,
                   vs = 0x1000, fs = 0x1100, green = 0x1200, red = 0x1300;
constexpr uint32_t cover = 0x20000, vertices = 0x20100, indices = 0x20200, once_vtx = 0x70000, once_neighbor = 0x70800;
constexpr uint32_t fence = 0x30000, clock_word = 0x30010, gate = 0x30020, seen = 0x30030, late = 0x40000,
                   last = 0x40100, query = 0x30100;
constexpr uint32_t kFrames = 4;
constexpr uint32_t kDraws[kFrames] = {7, 6, 6, 7};

std::unique_ptr<gx2::Backend> gpu;
std::atomic<uint64_t> flips{}, shown{}, ticks{1000};
std::vector<std::array<uint64_t, 2>> live_images;
bool live = true;
PPCContext cpu{};
std::thread worker;
void (*wake_worker)(Process *);

void instruction(uint32_t addr, uint32_t lo, uint32_t hi) {
    std::memcpy(MEM(addr), &lo, 4);
    std::memcpy(MEM(addr + 4), &hi, 4);
}
void triangle(uint32_t at, float right) {
    for (float pos : {right, -4.f, right, 4.f, -4.f, 0.f}) {
        st32(at, std::bit_cast<uint32_t>(pos));
        at += 4;
    }
}
void setup() {
    constexpr uint32_t end = (0x28u << 23) | (1u << 21);
    instruction(fs, 2, (2u << 23) | (1u << 21));
    instruction(fs + 16, 160 << 8, (0x1Eu << 22) | (1 << 12) | (4 << 15) | (5 << 18));
    instruction(fs + 24, 2u << 16, 0);
    instruction(vs, 0, 0x13u << 23);
    instruction(vs + 8, 60 | (1 << 13) | (1 << 15), end | (1 << 3) | (4 << 6) | (5 << 9));
    instruction(green, 0, end | 4 | (5 << 3) | (4 << 6) | (5 << 9));
    instruction(red, 0, end | 5 | (4 << 3) | (4 << 6) | (5 << 9));
    triangle(cover, 8.f);
    triangle(once_vtx, -0.75f);
    const uint16_t tri[] = {0, 1, 2};
    std::memcpy(MEM(indices), tri, sizeof tri);
}
void call(ppc_func_t *fn, std::initializer_list<uint32_t> args) {
    std::copy(args.begin(), args.end(), &cpu.r[3]);
    fn(&cpu);
    assert(!cpu.r[3]);
}
template<class Done>
void until(Done done) {
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!done()) {
        assert(std::chrono::steady_clock::now() < limit);
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
}
uint64_t submit(const std::vector<uint32_t> &words) {
    uint32_t at = 0x200;
    for (auto word : words) {
        st32(at, word);
        at += 4;
    }
    assert(at <= 0x1000);
    st32(0x40, 0x20200000);
    call(host_TCLSubmitToRing, {0x200, uint32_t(words.size()), 0x40, 0x48});
    return ld64(0x48);
}
void retire(uint64_t stamp) {
    until([&] {
        call(host_TCLReadTimestamp, {1, 0x58});
        return ld64(0x58) >= stamp;
    });
}
void reg(std::vector<uint32_t> &words, uint32_t address, uint32_t value) {
    words.insert(words.end(), {address / 4, value});
}
void draw(std::vector<uint32_t> &words, uint32_t buffer, uint32_t shader) {
    constexpr uint32_t attrib = 0x38000 + 320 * 28;
    reg(words, attrib, buffer);
    reg(words, attrib + 4, 23);
    reg(words, attrib + 8, 8 << 8);
    reg(words, attrib + 24, 3u << 30);
    reg(words, 0x28840, shader >> 8);
    reg(words, 0x28844, 1);
    words.insert(words.end(), {0xC0032B00, indices, 0, 3, 0});
}
// Register state set only before the window, so a replay needs the saved processor.
std::vector<uint32_t> state() {
    std::vector<uint32_t> words;
    reg(words, 0x287A0, 255);
    reg(words, 0x2823C, UINT32_MAX);
    reg(words, 0x28238, 15);
    reg(words, 0x28040, tv >> 8);
    reg(words, 0x28060, (15 << 10) | 3);
    reg(words, 0x280A0, 0x1A << 2);
    reg(words, 0x28808, 0x00CC0000);
    reg(words, 0x28818, 15);
    reg(words, 0x28380, 0);
    reg(words, 0x8958, 4);
    for (auto address : {0x2843C, 0x28440, 0x28444, 0x28448}) reg(words, address, std::bit_cast<uint32_t>(16.f));
    reg(words, 0x28244, (32 << 16) | 32);
    reg(words, 0x28894, fs >> 8);
    reg(words, 0x28898, 4);
    reg(words, 0x28858, vs >> 8);
    reg(words, 0x2885C, 2);
    return words;
}
void depth_test(std::vector<uint32_t> &words, uint32_t control) {
    reg(words, 0x28000, (15 << 10) | 3);
    reg(words, 0x28004, 0);
    reg(words, 0x2800C, depth >> 8);
    reg(words, 0x28010, (2 << 15) | 1);
    reg(words, 0x28800, control);
}
void multisample(std::vector<uint32_t> &words, uint32_t buffer, uint32_t shader) {
    reg(words, 0x28C04, 2);
    reg(words, 0x280A0, (0x1A << 2) | (2 << 18));
    reg(words, 0x28040, multi >> 8);
    draw(words, buffer, shader);
    reg(words, 0x28C04, 0);
    reg(words, 0x280A0, 0x1A << 2);
    reg(words, 0x28040, tv >> 8);
}
void show_frame() {
    const auto before = shown.load();
    ++flips;
    driver->wake();
    until([&] { return shown != before; });
}
void play_frame(uint32_t frame) {
    // The guest moves the triangle between two submissions that draw it.
    triangle(vertices, -0.5f + frame / 8.f);
    std::vector<uint32_t> words;
    if (frame) draw(words, cover, red);
    else {
        // The first frame keeps the pixels from before the window, in one and in several samples,
        // and the old depth hides this draw.
        depth_test(words, 2 | (1 << 4));
        draw(words, cover, green);
        reg(words, 0x28800, 0);
        multisample(words, vertices, green);
    }
    // Written once in the recording; rewinding between passes must not mark its page hot.
    if (frame == 1) st32(once_neighbor, 0x13579BDF);
    draw(words, once_vtx, green);
    draw(words, vertices, green);
    words.insert(words.end(), {0xC0044700, 0x528, fence | 2, 0x20000000, frame + 1, 0});
    retire(submit(words));
    assert(ld32(fence) == frame + 1);
    triangle(vertices, -0.25f + frame / 8.f);
    ticks += kTicksPerSecond;
    st32(gate, 0);
    // The rest waits for a guest write that comes after the submission.
    // The processor then closes the gate itself, before anything else can see it open.
    words = {0xC0053C00, 0x13, gate | 2, 0, frame + 1, 0xFFFFFFFF, 4, 0xC0033D00, gate | 2, 0x40000, 0, 0};
    draw(words, vertices, green);
    draw(words, late, green);
    words.insert(words.end(),
                 {0xC0033D00, clock_word | 2, 0x10000, 0, 0, 0xC0033D00, seen | 2, 0x40000, frame + 100, 0});
    auto stamp = submit(words);
    until([] { return driver->cp_queued_words != 0; });
    // The data lies above the gate, so a scan finds the gate first.
    triangle(late, frame / 8.f);
    st32(gate, frame + 1);
    retire(stamp);
    assert(ld32(seen) == frame + 100);
    // A register write ends the next wait, after the guest wrote what the draw reads.
    words = {0xC0053C00, 3, 0x28430 / 4, 0, frame + 1, 0xFFFFFFFF, 4};
    // Its samples are written after the last scan of memory, so only a replayed query repeats them.
    words.insert(words.end(), {0xC0024600, 0x115, query, 0});
    draw(words, last, green);
    words.insert(words.end(), {0xC0024600, 0x115, query + 8, 0});
    if (frame == kFrames - 1) {
        reg(words, 0x28040, other >> 8);
        draw(words, cover, red);
        reg(words, 0x28040, tv >> 8);
    }
    stamp = submit(words);
    until([] {
        std::lock_guard guard(driver->cp_lock);
        return driver->cp.queued_word_count() && driver->cp.wait_reason == latte::Processor::Wait::Register;
    });
    triangle(last, 0.5f + frame / 8.f);
    call(host_TCLWriteRegister, {0x28430 / 4, frame + 1});
    retire(stamp);
    show_frame();
}

latte::CaptureFile record(Process &process, const std::string &path, uint64_t &retired, uint64_t &draws) {
    ProcessScope scope(&process);
    setenv("RECOMP_LATTE_CAPTURE", path.c_str(), 1);
    setenv("RECOMP_LATTE_CAPTURE_START", "1", 1);
    setenv("RECOMP_LATTE_CAPTURE_FRAMES", std::to_string(kFrames).c_str(), 1);
    setup();
    auto words = state();
    depth_test(words, 2 | 4 | (7 << 4));
    draw(words, cover, red);
    reg(words, 0x28800, 0);
    for (auto address : {reused, early}) {
        reg(words, 0x28040, address >> 8);
        draw(words, cover, red);
    }
    multisample(words, cover, red);
    retire(submit(words));
    // The guest reuses part of a target's memory, which storing the target must not undo.
    st32(reused, 0x12345678);
    show_frame();
    until([&] { return std::filesystem::exists(path + ".partial"); });
    live_images.clear();
    for (uint32_t frame = 0; frame < kFrames; ++frame) play_frame(frame);
    until([&] { return std::filesystem::exists(path); });
    std::lock_guard guard(driver->cp_lock);
    retired = driver->cp.retired;
    draws = driver->cp.draws;
    assert(live_images.size() == kFrames && live_images[0] != live_images[1] && live_images[0][0]);
    assert(live_images[0][1] && live_images[1][1] == live_images[0][1] && live_images[2][1] != live_images[1][1]);
    assert(live_images[3][1] != live_images[2][1] && ld64(query + 8));
    const auto file = latte::read_capture(path);
    // What the GPU drew before the window is in the initial memory.
    auto initial = [&](uint32_t address) {
        for (const auto &e : file.initial) {
            if (e.kind != latte::CaptureKind::Memory || e.address > address || address - e.address >= e.bytes.size())
                continue;
            uint32_t value;
            std::memcpy(&value, e.bytes.data() + (address - e.address), 4);
            return __builtin_bswap32(value);
        }
        return 0u;
    };
    assert(initial(tv) && initial(reused) == 0x12345678);
    // The guest wrote over only one of the targets.
    for (const auto &target : file.targets)
        if (target.kind == latte::SavedTarget::Color) assert((target.reload != 0) == (target.address == reused));
    return latte::read_capture(path);
}

void expect_error(const char *text, const std::function<void()> &body) {
    try {
        body();
    } catch (const std::runtime_error &e) {
        if (std::strstr(e.what(), text)) return;
        std::fprintf(stderr, "%s\n", e.what());
    }
    assert(!"expected an error");
}

void exercise(Process &recorded, Process &replayed) {
    const std::string path = (std::filesystem::temp_directory_path() / "latte_replay_test.").string() +
                             std::to_string(platform::process_id());
    uint64_t retired, draws;
    auto file = record(recorded, path, retired, draws);
    std::filesystem::resize_file(path, std::filesystem::file_size(path) - 8);
    expect_error("truncated", [&] { latte::read_capture(path); });
    std::filesystem::remove(path);
    live = false;
    ProcessScope scope(&replayed);
    gx2::WriteTracker probe;
    const bool trackable = probe.track({once_vtx, 24});
    if (trackable) probe.untrack({once_vtx, 24});
    auto check_tracking = [&] {
        auto tracker = gx2::renderer().display_list_tracker().lock();
        assert(!trackable || tracker);
        if (!tracker) return;
        assert(tracker->pages.range_has_flag(once_vtx, 24, gx2::PageKind::StaticGeom) == trackable);
        if (!trackable) return;
        assert(!tracker->writes.is_hot_disarmed(once_vtx / gx2::kBlockBytes));
        assert(tracker->writes.is_hot_disarmed(cover / gx2::kBlockBytes));
    };
    std::atomic<bool> stop{};
    unsigned passes = 0;
    auto replay = [&](const latte::CaptureFile &from) {
        latte::replay(from, {2, true, 1}, stop, [&](unsigned pass, const latte::ReplayPass &result) {
            assert(pass == passes++ && result.frames.size() == kFrames);
            assert(result.retired == retired && result.draws == draws);
            for (uint32_t i = 0; i < kFrames; ++i) {
                const auto &frame = result.frames[i];
                assert(frame.draws == kDraws[i] && frame.shown && frame.images == live_images[i] && frame.cp_ns);
                assert(!frame.instructions == !result.frames[0].instructions);
                if (pass) assert(frame.flushes && frame.submits);
            }
            // Page 0 is the test's own mailbox. The last fence is not in the file, only its packet.
            assert(!std::memcmp(replay_ram + 4096, live_ram + 4096, kMemory - 4096));
            check_tracking();
        });
    };
    replay(file);
    assert(passes == 3);
    // A recording longer than the hot window: only rewind's stores could pair with the single game write.
    {
        auto long_file = file;
        latte::CaptureFrame idle{};
        idle.retired = long_file.frames.back().retired;
        idle.draws = long_file.frames.back().draws;
        for (uint32_t i = 0; i < 34; ++i) {
            const uint32_t idx = uint32_t(long_file.frames.size());
            long_file.frames.push_back(idle);
            long_file.events.push_back({latte::CaptureKind::Frame, 0, idx, {}});
        }
        unsigned long_passes = 0;
        latte::replay(long_file, {3, true, 2}, stop, [&](unsigned pass, const latte::ReplayPass &result) {
            assert(pass == long_passes++ && result.frames.size() == kFrames + 34);
            assert(result.retired == retired && result.draws == draws);
            for (uint32_t i = 0; i < kFrames; ++i) {
                const auto &frame = result.frames[i];
                assert(frame.draws == kDraws[i] && frame.shown && frame.images == live_images[i]);
            }
            check_tracking();
        });
        assert(long_passes == 5);
    }
    // Frames that only add to the image start each pass from the same one.
    const auto covering = std::ranges::find_if(file.initial, [](const latte::CaptureEvent &e) {
        return e.kind == latte::CaptureKind::Memory && e.address <= cover && cover - e.address < e.bytes.size();
    });
    assert(covering != file.initial.end());
    std::memset(file.storage.data() + (covering->bytes.data() - file.storage.data()) + (cover - covering->address), 0,
                24);
    std::vector<latte::ReplayPass> kept;
    latte::replay(file, {2, true, 1}, stop, [&](unsigned, const latte::ReplayPass &result) { kept.push_back(result); });
    assert(kept.size() == 3 && kept[0].frames[0].images != kept[0].frames[kFrames - 1].images);
    for (const auto &pass : kept)
        for (uint32_t i = 0; i < kFrames; ++i) assert(pass.frames[i].images == kept[0].frames[i].images);
    // Work that lands in another frame than in the recording is an error.
    ++file.frames[1].draws;
    expect_error("frame 1 has", [&] { replay(file); });
    --file.frames[1].draws;
    // A draw that is left out if the GPU has seen the triangle by then is always there, however fast the GPU is.
    // The other draws give it time to answer. The first query is empty, so that the second one starts without a wait.
    constexpr uint32_t busy = 400, unseen = 1 << 16;
    std::vector<uint32_t> words{0xC0024600, 0x115, query,      0,     0xC0024600, 0x115,
                                query + 8,  0,     0xC0024600, 0x115, query,      0};
    draw(words, last, red);
    words.insert(words.end(), {0xC0024600, 0x115, query + 8, 0, 0xC0012000, query, unseen});
    words.insert(words.end(), {0xC0012000, 0, 0});
    for (uint32_t i = 0; i < busy; ++i) draw(words, cover, red);
    words.insert(words.end(), {0xC0012000, query, unseen});
    draw(words, cover, green);
    words.insert(words.end(), {0xC0012000, 0, 0});
    for (auto &word : words) word = __builtin_bswap32(word);
    auto asking = file;
    auto submission = *std::ranges::find(asking.events, latte::CaptureKind::Submission, &latte::CaptureEvent::kind);
    submission.bytes = {reinterpret_cast<const uint8_t *>(words.data()), words.size() * 4};
    assert(asking.events.back().kind == latte::CaptureKind::Frame);
    asking.events.insert(asking.events.end() - 1, submission);
    asking.frames.back().draws += busy + 2;
    asking.frames.back().retired++;
    passes = 0;
    latte::replay(asking, {2, true, 1}, stop, [&](unsigned, const latte::ReplayPass &result) {
        assert(result.frames.back().draws == kDraws[kFrames - 1] + busy + 2);
        ++passes;
    });
    assert(passes == 3);
    // Without the end of a wait, the replay stops there.
    auto waiting = file;
    std::erase_if(waiting.events, [](const latte::CaptureEvent &e) { return e.kind == latte::CaptureKind::Wait; });
    expect_error("frame 0 has", [&] { replay(waiting); });
}
}

thread_local const char *tls_host_function;
// Runs on the renderer's thread after each swap.
void frame_reached(uint32_t) {
    if (!live) return;
    live_images.push_back(latte::shown_images());
    ++shown;
}
gx2::Backend &gx2::renderer() {
    if (!gpu) gpu.reset(gx2::create_gpu_backend());
    return *gpu;
}
bool avm::scan_buffers(avm::ScanBuffer (&out)[2]) {
    out[0] = {tv, 32, 32, 128, 0, flips};
    // Before the window, the GamePad shows a target that stays on screen in the first frame, which asks
    // for one that only the last frame draws. It then shows two targets from before the window, of which
    // only the second is drawn to again.
    if (flips == 1) out[1] = {early, 32, 32, 128, 0, flips};
    else if (flips == 2) out[1] = {other, 32, 32, 128, 0, flips};
    else if (flips == 3) out[1] = {early, 32, 32, 128, 0, flips};
    else if (flips == 4) out[1] = {multi, 32, 32, 128, 0, flips};
    else if (flips == kFrames + 1) out[1] = {tv, 32, 32, 128, 0, flips};
    else out[1] = {};
    return true;
}
void avm::set_flip_wake(void (*)()) {}
uint8_t *mapped_memory(uint32_t address, uint32_t size) {
    return address && uint64_t(address) + size <= kMemory ? MEM(address) : nullptr;
}
MappedRange mapped_largest_range() { return {0, kMemory}; }
std::vector<MappedRange> mapped_ranges() { return {{0, kMemory}}; }
void mem_commit(uint32_t address, uint32_t size) { assert(uint64_t(address) + size <= kMemory); }
static std::mutex scheduler;
void sched_enter() { scheduler.lock(); }
void sched_leave() { scheduler.unlock(); }
bool sched_unlock_raw() { return false; }
void sched_relock_raw(bool) {}
uint64_t os_ticks() { return ticks; }
bool hle_wait_until(PPCContext *, uint64_t) { std::abort(); }
uint32_t bundle_link(const char *) { std::abort(); }
uint32_t guest_call(PPCContext *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { std::abort(); }
void start_system_thread(const char *, void (*)(PPCContext *), int, uint32_t) {}
void system_thread_sleep(PPCContext *, std::chrono::nanoseconds) { std::abort(); }
namespace kernel {
void signal_event(const void *) {}
void wait_event(PPCContext *, const void *, uint64_t) { std::abort(); }
}
bool start_host_worker(const char *, void (*body)(Process *), void (*wake)(Process *)) {
    wake_worker = wake;
    worker = std::thread([process = tls_process, body] {
        ProcessScope scope(process);
        body(process);
    });
    return true;
}

int main() {
    setenv("RECOMP_LATTE_SYNC_SHADERS", "1", 1);
    setenv("RECOMP_LATTE_CACHE_DIR", "", 1);
    Process recorded, replayed;
    recorded.mem = live_ram;
    replayed.mem = replay_ram;
    procs = {&recorded, &replayed};
    std::thread guest([&] {
        exercise(recorded, replayed);
        recorded.exiting = true;
        wake_worker(&recorded);
        worker.join();
        display::quit(0);
    });
    const int result = display::run();
    guest.join();
    gx2::shutdown_renderer(gpu);
    display::close();
    assert(display::validation_results().clean());
    puts("latte_replay_test: ok");
    return result;
}
