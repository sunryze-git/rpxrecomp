#include "latte_replay.h"
#include "display.h"
#include "gx2.h"
#include "gx2_frame_stats.h"
#include "latte_blend.h"
#include "latte_render.h"
#include <cinttypes>
#include <ctime>
#include <stdexcept>
#include <utility>
#ifdef __linux__
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace latte {
namespace {

uint64_t thread_time() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);
    return uint64_t(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
}

// Counts what the constructing thread runs in user mode. Other load on the machine slows a pass down
// but hardly changes this. The counter is pinned: it counts all the time or its reads fail.
class InstructionCounter {
#ifdef __linux__
    int fd = [] {
        perf_event_attr attr{};
        attr.size = sizeof attr;
        attr.type = PERF_TYPE_HARDWARE;
        attr.config = PERF_COUNT_HW_INSTRUCTIONS;
        attr.pinned = attr.exclude_kernel = attr.exclude_hv = 1;
        return int(syscall(SYS_perf_event_open,&attr,0,-1,-1,PERF_FLAG_FD_CLOEXEC));
    }();
public:
    InstructionCounter() = default;
    InstructionCounter(const InstructionCounter &) = delete;
    InstructionCounter &operator=(const InstructionCounter &) = delete;
    ~InstructionCounter() { if (fd >= 0) close(fd); }
    // Stays 0 after a failed read.
    uint64_t read() {
        uint64_t count;
        if (fd < 0) return 0;
        if (::read(fd,&count,sizeof count) == sizeof count) return count;
        close(std::exchange(fd,-1));
        return 0;
    }
    bool working() const { return fd >= 0; }
#else
public:
    uint64_t read() { return 0; }
    bool working() const { return false; }
#endif
};

// The processor's clock and the renderer's publisher take no context.
class Player;
Player *player;

class Player {
    static constexpr uint64_t kAddressSpace = 1ull << 32;
    const CaptureFile &file;
    const ReplayOptions &options;
    Processor cp{mapped_memory, [] { return player->clock(); }, render_draw, invalidate_textures, wait_work,
                 sample_occlusion, submit_work, completed_work, invalidate_texture_cache, queue_occlusion,
                 stream_callbacks()};
    std::unique_ptr<WorkWait> gpu;
    uint8_t *initial = platform::map(kAddressSpace);
    std::vector<std::vector<uint8_t>> buffers;
    ReplayFrame frame;
    InstructionCounter instructions;
    size_t next_clock = 0;
    uint64_t flips = 0, frame_draws = 0;
    std::optional<blend::Session> blend;
    unsigned blend_pass = 0;
    bool unsubmitted = false;
    std::optional<bool> passing; // the recorded end of the next wait, and whether it had blocked

    uint64_t clock() {
        if (file.clocks.empty()) return 0;
        // Fences can complete in another order than in the recording, so the last value can repeat.
        return file.clocks[std::min(next_clock++,file.clocks.size()-1)];
    }

    template <class Work> void timed(Work &&work) {
        const auto first = instructions.read();
        const auto start = thread_time();
        work();
        frame.cp_ns += thread_time()-start;
        frame.instructions += instructions.read()-first;
    }

    void wait_gpu(uint64_t work) {
        if (completed_work() < work) gpu->wait(work,1,UINT64_MAX);
    }

    // The guest only reused memory once the GPU was done with it, so its writes wait for the GPU.
    void settle() {
        wait_gpu(submitted_work());
        timed([&] {
            if (cp.has_pending_writes() || has_pending_stream_publishes())
                cp.publish_completed_writes(completed_work());
        });
    }

    static void commit(const CaptureEvent &e) {
        if (!mapped_memory(e.address,e.value)) mem_commit(e.address,e.value);
    }

    // Plain stores, which the renderer's write trackers see. The processor's own writes are in the
    // recording too, and storing them again would only mark their pages.
    static void store(uint32_t address, std::span<const uint8_t> bytes) {
        if (std::memcmp(MEM(address),bytes.data(),bytes.size()))
            std::memcpy(MEM(address),bytes.data(),bytes.size());
    }

    void finish_gpu() {
        cp.submit_unsubmitted();
        wait_work();
        cp.publish_completed_writes(completed_work());
    }

    bool scan(const CaptureFrame &from) {
        avm::ScanBuffer scans[2]{from.scans[0],from.scans[1]};
        ++flips;
        for (auto &scan : scans)
            if (scan.flips) scan.flips = flips;
        return present_scans(cp,scans);
    }

    void rewind() {
        for (const auto &range : mapped_ranges()) {
            changed_pieces(initial,MEM(0),range,store);
            gx2::renderer().invalidate(gx2::kInvalidateCpu,uint32_t(range.begin),uint32_t(range.end-range.begin));
        }
        // Every pass starts from the recorded targets, not from the images the last pass left.
        load_targets(file.targets);
        reset_occlusion();
        display::reset_front(&current_process());
        cp.restore_state(file.state);
        next_clock = 0;
        frame_draws = cp.draws;
        CafeUiPerformance stats;
        gx2::vk::frame_stats.poll(true,stats);
        // The first frame can leave an output as it was. Its swap shows these unless it scans a new one.
        scan(file.shown);
        unsubmitted = false;
        passing.reset();
    }

    // cp_worker's choice for a burst that keeps up with the guest: submit what retired, unless
    // frame-ahead mode can leave it to a later submission.
    void submit(bool retired, bool swap) {
        bool interrupt = false;
        while (cp.take_interrupt()) interrupt = true;
        unsubmitted |= retired;
        if (speculative_retirement() && !swap && !interrupt) return;
        if (unsubmitted || interrupt || swap) {
            cp.assign_unsubmitted(submit_work());
            unsubmitted = false;
        } else cp.submit_unsubmitted();
    }

    void run() {
        for (;;) {
            Result state;
            timed([&] {
                const auto before = cp.retired;
                do state = cp.run(65536);
                while (state == Result::Busy);
                if (state != Result::Fault) submit(cp.retired != before,false);
            });
            if (state == Result::Fault) fail(cp.error);
            if (state != Result::Waiting || cp.wait_reason != Processor::Wait::Writeback) break;
            wait_gpu(cp.blocked_work);
        }
        if (passing) fail("the recording passed a wait that the replay did not reach,");
    }

    [[noreturn]] void fail(const std::string &reason) const {
        char where[96];
        std::snprintf(where,sizeof where," at %08X, header %08X, retired %" PRIu64,cp.fault_address,
                      cp.fault_header,cp.retired);
        throw std::runtime_error("Latte replay: " + reason + where);
    }

    void show(const CaptureFrame &recorded) {
        // Blended draws can change an occlusion result, and with it which predicated draws run.
        if (cp.retired != recorded.retired || (!blend && cp.draws != recorded.draws))
            fail("frame " + std::to_string(&recorded-file.frames.data()) + " has " + std::to_string(cp.draws) +
                 " draws in total, but the recording has " + std::to_string(recorded.draws) + " and retired " +
                 std::to_string(recorded.retired) + ",");
        timed([&] {
            frame.shown = scan(recorded);
            submit(false,true);
            swap_frame();
        });
        CafeUiPerformance stats;
        gx2::vk::frame_stats.poll(true,stats);
        frame.gpu_ns = stats.gpu_time;
        frame.flushes = stats.flushes;
        frame.submits = stats.submits;
        frame.draws = cp.draws-std::exchange(frame_draws,cp.draws);
        if (options.hash) frame.images = shown_images();
        if (blend) {
            if (recorded.scans[display::kTv].flips) blend->shown(recorded.scans[display::kTv].addr);
        }
    }

    static bool changes_memory(const CaptureEvent &e) {
        return e.kind == CaptureKind::Map || e.kind == CaptureKind::Memory;
    }

    std::span<const CaptureEvent> memory(std::span<const CaptureEvent> events) {
        settle();
        for (; !events.empty() && changes_memory(events.front()); events = events.subspan(1)) {
            const auto &e = events.front();
            if (e.kind == CaptureKind::Map) commit(e);
            else store(e.address,e.bytes);
        }
        return events;
    }

    void command(const CaptureEvent &e) {
        switch (e.kind) {
        case CaptureKind::Submission: {
            cp.recycle_submissions(buffers);
            std::vector<uint8_t> bytes;
            if (!buffers.empty()) {
                bytes = std::move(buffers.back());
                buffers.pop_back();
            }
            bytes.assign(e.bytes.begin(),e.bytes.end());
            bool queued;
            timed([&] {
                uint64_t stamp;
                queued = cp.submit_owned(std::move(bytes),e.value,stamp);
            });
            if (!queued) fail("the command ring is full, waiting");
            break;
        }
        case CaptureKind::Register: timed([&] { cp.write(e.address,e.value); }); break;
        case CaptureKind::Wait: passing = e.value != 0; break;
        case CaptureKind::Frame: show(file.frames[e.value]); break;
        default: break;
        }
    }

public:
    Player(const CaptureFile &file, const ReplayOptions &options) : file(file), options(options) {
        if (!initial) throw std::runtime_error("cannot map the replay's initial memory");
        player = this;
        for (const auto &e : file.initial) {
            if (e.kind == CaptureKind::Map) commit(e);
            else std::memcpy(initial+e.address,e.bytes.data(),e.bytes.size());
        }
        cp.wait_gate = [](bool, bool &blocked) {
            if (!player->passing) return false;
            blocked = *std::exchange(player->passing,{});
            return true;
        };
        prepare_renderer();
        bind_display_lists(cp);
        set_work_publisher([] { player->cp.publish_completed_writes(); });
        gpu = make_work_wait();
        if (auto from_environment = blend::Options::from_environment(); !from_environment.modes.empty()) {
            blend.emplace(std::move(from_environment));
            std::set<uint32_t> scans;
            for (const auto &f : file.frames)
                for (const auto &s : f.scans)
                    if (s.flips) scans.insert(s.addr);
            blend->set_scan_buffers(std::move(scans));
        }
    }
    ~Player() {
        blend.reset();
        set_work_publisher(nullptr);
        platform::unmap(initial,kAddressSpace);
        player = nullptr;
    }
    Player(const Player &) = delete;
    Player &operator=(const Player &) = delete;

    unsigned blend_passes() const { return blend ? blend->passes() : 0; }
    // Returns false when stopped.
    bool pass(ReplayPass &result, const std::atomic<bool> &stop) {
        rewind();
        if (blend) {
            blend->begin_pass(blend_pass++);
        }
        for (std::span<const CaptureEvent> events = file.events; !events.empty();) {
            if (stop) return false;
            const auto &e = events.front();
            if (changes_memory(e)) events = memory(events);
            else {
                command(e);
                events = events.subspan(1);
            }
            if (e.kind == CaptureKind::Frame) result.frames.push_back(std::exchange(frame,{}));
            // A new submission, or one that this event lets past its wait.
            else if (cp.queued_word_count()) run();
        }
        finish_gpu();
        if (blend) blend->end_pass();
        if (!instructions.working())
            for (auto &f : result.frames) f.instructions = 0;
        result.draws = cp.draws;
        result.retired = cp.retired;
        return true;
    }
};
}

std::array<uint64_t, 2> shown_images() {
    std::array<uint64_t, 2> hashes{};
    const auto front = display::flip(&current_process());
    for (unsigned i = 0; i < 2; ++i) {
        const auto &image = front.images[i];
        auto pixels = gx2::renderer().read_image(image);
        if (pixels.empty()) continue;
        pixels.resize((pixels.size()+7) & ~size_t(7));
        CaptureChecksum sum;
        const uint32_t size[] = {image.width,image.height};
        sum.add(size,sizeof size);
        sum.add(pixels.data(),pixels.size());
        hashes[i] = sum.value;
    }
    return hashes;
}

void replay(const CaptureFile &file, const ReplayOptions &options, const std::atomic<bool> &stop,
            const std::function<void(unsigned, const ReplayPass &)> &report) {
    Player player(file,options);
    const unsigned passes = player.blend_passes() ? player.blend_passes() : options.warmups+options.passes;
    for (unsigned i = 0; i < passes; ++i) {
        ReplayPass result;
        if (!player.pass(result,stop)) return;
        report(i,result);
    }
}

void replay_and_print(const CaptureFile &file, const ReplayOptions &options, const std::atomic<bool> &stop) {
    double least = 0, most = 0, total = 0, instructions = 0;
    bool counted = true;
    unsigned measured = 0;
    replay(file,options,stop,[&](unsigned pass, const ReplayPass &result) {
        ReplayFrame sum;
        size_t hidden = 0;
        for (size_t i = 0; i < result.frames.size(); ++i) {
            const auto &f = result.frames[i];
            sum.cp_ns += f.cp_ns;
            sum.instructions += f.instructions;
            sum.gpu_ns += f.gpu_ns;
            sum.draws += f.draws;
            sum.flushes += f.flushes;
            sum.submits += f.submits;
            hidden += !f.shown;
            std::printf("pass %u frame %zu cp=%.3f minstr=%.3f gpu=%.3f draws=%" PRIu64 " flushes=%" PRIu64 " submits=%" PRIu64,
                        pass,i,f.cp_ns/1e6,f.instructions/1e6,f.gpu_ns/1e6,f.draws,f.flushes,f.submits);
            if (options.hash) std::printf(" tv=%016" PRIx64 " drc=%016" PRIx64,f.images[0],f.images[1]);
            std::putchar('\n');
        }
        const double frames = double(result.frames.size()), cp = sum.cp_ns/1e6/frames;
        std::printf("pass %u%s frames=%zu cp=%.4f ms/frame minstr=%.4f gpu=%.4f ms/frame draws=%" PRIu64 " flushes=%" PRIu64
                    " submits=%" PRIu64 "\n",pass,pass < options.warmups ? " (warm-up)" : "",result.frames.size(),cp,
                    sum.instructions/1e6/frames,sum.gpu_ns/1e6/frames,sum.draws,sum.flushes,sum.submits);
        if (hidden) std::printf("pass %u could not show %zu frames\n",pass,hidden);
        if (pass >= options.warmups) {
            least = measured ? std::min(least,cp) : cp;
            most = std::max(most,cp);
            total += cp;
            instructions += sum.instructions/1e6/frames;
            counted = counted && sum.instructions;
            ++measured;
        }
        std::fflush(stdout);
    });
    if (measured) {
        const double mean = total/measured;
        std::printf("measured passes=%u cp=%.4f ms/frame spread=%.2f%% minstr=%.4f\n",measured,mean,
                    mean ? (most-least)/mean*100 : 0.,counted ? instructions/measured : 0.);
    }
}
}
