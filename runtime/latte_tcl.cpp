// Host side of the recompiled TCL hardware exports. AddrLib runs in the bundle.
#include "avm.h"
#include "host_cores.h"
#include "keep_awake.h"
#include "kernel.h"
#include "latte_capture.h"
#include "latte_cp.h"
#include "latte_render.h"
#include "runtime.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace {

constexpr unsigned kInvalid = 3, kNotReady = 5, kFull = 6, kTimeout = 22;
constexpr size_t kRingWords = 65536;
// TCL's fallback on the emulated BSP and reset PLL.
constexpr uint32_t kRevision = 0x47, kClockHz = 27000000;
// Frame-ahead mode retires pure GPU submissions at most this many submissions ahead of the GPU
// (keeping ~1 frame in flight without letting latency or staging memory grow unboundedly).
constexpr uint64_t kMaxSpeculativeSubmissions = 2;
// Deferred retirements and writebacks are submitted at most this long after they were first deferred.
// Tests raise it so a descheduled test thread cannot force an early flush.
#ifndef LATTE_TCL_MAX_DEFERRAL_US
#define LATTE_TCL_MAX_DEFERRAL_US 500
#endif
constexpr auto kMaxDeferral = std::chrono::microseconds(LATTE_TCL_MAX_DEFERRAL_US);
// A test build polls at every wait, busy or not.
#ifndef LATTE_TCL_ALWAYS_POLL
#define LATTE_TCL_ALWAYS_POLL false
#endif
bool const trace = getenv("RECOMP_LATTE_LOG") != nullptr;
uint64_t gpu_clock();

struct Handler {
    uint32_t function = 0, context = 0;
};

struct Interrupt {
    std::array<Handler, 4> slots{};
    bool enabled = false;
};

bool const render = latte::render_enabled();

struct Driver {
    latte::Processor cp{mapped_memory,
                        gpu_clock,
                        render ? latte::render_draw : nullptr,
                        render ? latte::invalidate_textures : nullptr,
                        render ? latte::wait_work : nullptr,
                        render ? latte::sample_occlusion : nullptr,
                        render ? latte::submit_work : nullptr,
                        render ? latte::completed_work : nullptr,
                        render ? latte::invalidate_texture_cache : nullptr,
                        render ? latte::queue_occlusion : nullptr,
                        render ? latte::stream_callbacks() : latte::StreamCallbacks{}};
    std::array<Interrupt, 256> handlers{};
    struct Retirement {
        uint64_t stamp, work;
        size_t interrupt_count;
        // CP memory writes were pending when this queued, so the guest may read their results from RAM.
        bool has_writebacks;
    };
    struct PendingSubmit {
        std::vector<uint8_t> bytes;
        uint32_t flags;
    };
    std::mutex cp_lock;
    std::mutex inbox_lock;
    std::condition_variable work_cv;
    latte::WorkWait *armed = nullptr;
    uint64_t interrupt = 0;
    // Counts notify_locked calls, for a worker that polls without inbox_lock.
    std::atomic<uint32_t> notices{0};
    std::vector<PendingSubmit> inbox, batch;
    std::vector<std::vector<uint8_t>> buffers;
    size_t inbox_words = 0;
    uint64_t next_submitted = 0;
    std::atomic<uint32_t> cp_queued_words{0};
    std::atomic<bool> cp_faulted{false};
    std::atomic<bool> flip_pending_atomic{false};
    // A vsync or flip may have left a frame to present.
    std::atomic<bool> scans_changed{false};
    std::atomic<bool> flush_requested{false};
    uint64_t deferred_retired{};
    std::chrono::steady_clock::time_point deferred_since{};
    bool flip_pending = false;

    std::mutex retire_lock;
    bool signal_ih = false;
    // Only the guest scheduler lock protects the list. The CP samples its minimum
    // while publishing under retire_lock, then wakes the matching contexts outside it.
    struct Waiter {
        PPCContext *context;
        uint64_t goal;
    };
    std::vector<Waiter> waiters;
    std::atomic<uint64_t> first_goal{0};
    bool signal_stamp = false;
    uint64_t retired{};
    uint64_t reset_gen{};
    std::atomic<uint64_t> retired_atomic{0};
    std::atomic<bool> has_retirements{false};
    std::atomic<bool> has_ready_interrupts{false};
    latte::Queue<Retirement> retirements;
    latte::Queue<uint32_t> pending_interrupts, ready_interrupts;
    std::vector<uint32_t> writeback_interrupts;
    std::optional<uint64_t> recording_since;
    uint64_t recording_ticks = 0;

    uint32_t addr_lib = 0;
    bool creating = false;
    bool started = false;
    bool host_worker = false;
    bool registered_publisher = false;
    bool pumping = false;
    std::unique_ptr<latte::Capture> capture;
    Driver() { handlers[177].enabled = true; } // GX2 registers its IB interrupt at startup.

    // GX2 resets the ring on timeout. Host command translation, shader compilation
    // and readbacks can take longer than the entire guest wait budget.
    static uint64_t now() { return guest_clock::enabled() ? guest_clock::host_ticks() : os_ticks(); }

    void begin_recording() {
        std::lock_guard guard(retire_lock);
        recording_since = now();
    }

    void end_recording() {
        std::lock_guard guard(retire_lock);
        recording_ticks += now() - *recording_since;
        recording_since.reset();
    }

    uint64_t wait_ticks() {
        std::lock_guard guard(retire_lock);
        return (recording_since ? *recording_since : now()) - recording_ticks;
    }

    // Protected by inbox_lock. A signal arriving before the Vulkan wait is latched
    // on the host timeline and does not advance the GPU's completion counter.
    void notify_locked() {
        notices.fetch_add(1, std::memory_order_release);
        if (armed) std::exchange(armed, nullptr)->signal(++interrupt);
        else work_cv.notify_one();
    }

    void wake() {
        flip_pending_atomic.store(true, std::memory_order_release);
        std::lock_guard guard(inbox_lock);
        flip_pending = true;
        notify_locked();
    }

    // Moves all queued submissions from inbox into cp under cp_lock.
    bool drain_inbox_locked() {
        {
            std::lock_guard guard(inbox_lock);
            if (inbox.empty()) return false;
            batch.swap(inbox);
            const size_t moved = std::exchange(inbox_words, 0);
            cp_queued_words.fetch_add(uint32_t(moved), std::memory_order_acq_rel);
        }
        if (capture) [[unlikely]] {
            capture->memory();
            for (const auto &item : batch) capture->submission(item.flags, item.bytes);
        }
        for (auto &item : batch) {
            uint64_t stamp = 0;
            const bool ok = cp.submit_owned(std::move(item.bytes), item.flags, stamp);
            assert(ok);
            (void)ok;
        }
        batch.clear();
        cp_queued_words.store(cp.queued_word_count(), std::memory_order_release);
        return true;
    }

    // For the guest's direct register access. While recording, only the worker drains: it finishes the
    // GPU work before the memory scan, and no submission is then queued but not run at a register write.
    bool drain_for_guest() { return !(capture && capture->recording()) && drain_inbox_locked(); }

    // Called with retire_lock held. Interrupt storage is shared across all queued retirements.
    void retire_later(uint64_t stamp, uint64_t work, std::span<const uint32_t> interrupts, bool writebacks) {
        for (auto source : interrupts) pending_interrupts.push_back(source);
        retirements.push_back({stamp, work, interrupts.size(), writebacks});
        has_retirements.store(true, std::memory_order_release);
    }

    uint64_t collect() {
        const bool pending_ret = has_retirements.load(std::memory_order_acquire);
        const bool pending_wb = cp.has_pending_writes() || (render && latte::has_pending_stream_publishes());
        if (!pending_ret && !pending_wb) return latte::kNextSubmission;
        bool need_done = pending_wb;
        if (pending_ret && !need_done) {
            std::lock_guard guard(retire_lock);
            for (const auto &entry : retirements) {
                if (entry.work) {
                    need_done = true;
                    break;
                }
            }
        }
        const uint64_t done = need_done ? latte::completed_work() : 0;
        if (pending_wb) cp.publish_completed_writes(done);
        writeback_interrupts.clear();
        while (uint32_t source = cp.take_writeback_interrupt()) writeback_interrupts.push_back(source);
        const bool speculate = render && latte::speculative_retirement() && !cp.has_pending_writes();
        uint64_t progress = cp.next_writeback();
        if (pending_wb && render && latte::has_pending_stream_publishes()) progress = std::min(progress, done + 1);
        auto ready = [&](const Retirement &next) {
            if (next.work <= done) return true;
            return speculate && !next.has_writebacks && next.work - done <= kMaxSpeculativeSubmissions;
        };
        std::lock_guard guard(retire_lock);
        for (auto source : writeback_interrupts) ready_interrupts.push_back(source);
        const size_t queued = retirements.size();
        while (!retirements.empty() && ready(retirements.front())) {
            const auto &next = retirements.front();
            retired = next.stamp;
            retired_atomic.store(retired, std::memory_order_release);
            for (size_t i = 0; i < next.interrupt_count; ++i) {
                ready_interrupts.push_back(pending_interrupts.front());
                pending_interrupts.pop_front();
            }
            retirements.pop_front();
        }
        has_retirements.store(!retirements.empty(), std::memory_order_release);
        if (!ready_interrupts.empty() && !has_ready_interrupts.exchange(true, std::memory_order_release))
            signal_ih = true;
        if (retirements.size() != queued) check_waiters();
        if (!retirements.empty()) {
            const auto &head = retirements.front();
            const auto ahead = speculate && !head.has_writebacks ? kMaxSpeculativeSubmissions : 0;
            progress = std::min(progress, head.work - ahead);
        }
        return progress;
    }

    void check_waiters() {
        if (const uint64_t goal = first_goal.load(); goal && retired >= goal) signal_stamp = true;
    }

    void wake_retired(uint64_t stamp) {
        for (auto &wait : waiters)
            if (wait.goal <= stamp) kernel::signal_event(wait.context);
    }

    void signal_waiters() {
        if (!signal_ih && !signal_stamp) return;
        sched_enter();
        if (std::exchange(signal_ih, false)) kernel::signal_event(&ready_interrupts);
        if (std::exchange(signal_stamp, false)) wake_retired(retired_atomic.load());
        sched_leave();
    }
};
ProcessLocal<Driver> driver;

uint64_t gpu_clock() {
    const uint64_t t = os_ticks();
    const uint64_t clock = (t / kTicksPerSecond) * kClockHz + (t % kTicksPerSecond) * kClockHz / kTicksPerSecond;
    if (driver->capture) driver->capture->clock(clock);
    return clock;
}

// Replay finishes the GPU work before it changes memory, so capture reads memory in the same state.
void settle(latte::Processor &cp) {
    cp.submit_unsubmitted();
    latte::wait_work();
    cp.publish_completed_writes(latte::completed_work());
}

struct CpGuard {
    std::mutex &lock;
    bool locked = false;
    explicit CpGuard(std::mutex &m) : lock(m) {
        if (!lock.try_lock()) {
            const bool had = sched_unlock_raw();
            lock.lock();
            if (had) sched_relock_raw(true);
        }
        locked = true;
    }
    ~CpGuard() {
        if (locked) lock.unlock();
    }
    CpGuard(const CpGuard &) = delete;
    CpGuard &operator=(const CpGuard &) = delete;
};

void lock_cp() {
    auto &lock = driver->cp_lock;
    if (!lock.try_lock()) {
        const bool had = sched_unlock_raw();
        lock.lock();
        if (had) sched_relock_raw(true);
    }
}
void unlock_cp() { driver->cp_lock.unlock(); }
void wake_cp() {
    driver->scans_changed.store(true, std::memory_order_release);
    driver->wake();
}

// TCL supplies the callbacks from its own slot allocator. The rest of its
// hardware bring-up is represented by the processor's initial registers.
uint32_t addr_lib(PPCContext *c) {
    if (driver->addr_lib || driver->creating) return driver->addr_lib;
    driver->creating = true;
    uint32_t old_sp = c->r[1], sp = old_sp - 0x80, input = sp + 0x20, output = sp + 0x68;
    st32(sp, old_sp);
    c->r[1] = sp;
    memset(host(input), 0, 0x50);
    st32(input, 0x44);
    st32(input + 4, 6);
    st32(input + 8, 0x51);
    st32(input + 12, kRevision);
    st32(input + 16, bundle_link("AddrAlloc"));
    st32(input + 20, bundle_link("AddrFree"));
    st32(input + 24, bundle_link("AddrDebug"));
    uint32_t cfg0, cfg1;
    {
        CpGuard guard(driver->cp_lock);
        cfg0 = driver->cp.read(0x98F0);
        cfg1 = driver->cp.read(0x98F4) & 0xFF;
    }
    st32(input + 32, cfg0);
    st32(input + 36, cfg1);
    st32(output, 8);
    uint32_t create = bundle_link("AddrCreate");
    sched_leave();
    uint32_t status = guest_call(c, create, input, output);
    sched_enter();
    if (!status) driver->addr_lib = ld32(output + 4);
    c->r[1] = old_sp;
    driver->creating = false;
    if (trace) log_line("TCL AddrCreate status=%u handle=%08X", status, driver->addr_lib);
    return driver->addr_lib;
}

void dispatch_interrupts(PPCContext *c, Driver &d) {
    for (;;) {
        uint32_t source = 0;
        {
            std::lock_guard rg(d.retire_lock);
            if (d.ready_interrupts.empty()) {
                d.has_ready_interrupts.store(false, std::memory_order_release);
                break;
            }
            source = d.ready_interrupts.front();
            d.ready_interrupts.pop_front();
            d.has_ready_interrupts.store(!d.ready_interrupts.empty(), std::memory_order_release);
        }
        if (!d.handlers[source].enabled) continue;
        uint32_t old_sp = c->r[1], sp = old_sp - 0x40, entry = sp + 0x20;
        st32(sp, old_sp);
        c->r[1] = sp;
        st32(entry, source);
        memset(host(entry + 4), 0, 12);
        for (Handler handler : d.handlers[source].slots) {
            if (!handler.function) continue;
            sched_leave();
            guest_call(c, handler.function, entry, handler.context);
            sched_enter();
        }
        c->r[1] = old_sp;
    }
}

// Host worker thread: runs Latte CP command decoding, Vulkan recording, and scanout off the
// emulated PPC cores and without holding the global scheduler lock.
template<bool Capturing>
void cp_worker(Process *process) {
    Driver &d = *driver;
    if (render) host_cores::prefer_fastest();
    auto gpu = render ? latte::make_work_wait() : nullptr;
    std::vector<uint32_t> interrupts;
    KeepAwake awake;
    bool presented = false;
    if constexpr (Capturing) {
        std::lock_guard guard(d.cp_lock);
        d.cp.wait_gate = [](bool satisfied, bool &blocked) {
            Driver &d = *driver;
            if (satisfied && d.capture->recording()) {
                settle(d.cp);
                d.capture->wait(blocked);
            }
            return satisfied;
        };
    }
    auto drain = [&] {
        if constexpr (Capturing)
            if (d.capture->recording()) settle(d.cp);
        return d.drain_inbox_locked();
    };
    // While capturing, a burst ends only at a wait or an empty queue, so replay can end its frames
    // at the same command.
    constexpr unsigned budget = Capturing ? UINT32_MAX : 65536;
    for (;;) {
        if (process->exiting.load(std::memory_order_acquire)) break;
        bool need_swap = false;
        bool busy = false;
        bool waiting = false;
        bool has_retirement = false;
        bool writebacks = false;
        uint64_t retired_after = 0, work = 0;
        uint64_t gen_before = 0;
        interrupts.clear();
        {
            std::lock_guard guard(d.cp_lock);
            if (process->exiting.load(std::memory_order_acquire)) break;
            auto &cp = d.cp;
            const uint64_t before = cp.retired;
            drain();
            d.begin_recording();
            // Drivers can compile internally even for clears and copies. Let ordinary recording
            // run in real time, but don't let guest timers race a stalled burst by many refreshes.
            std::optional<decltype(guest_clock::held_clock)::Limit> limit;
            if (render && !guest_clock::enabled())
                limit.emplace(guest_clock::held_clock, guest_clock::vsync_period_ns());
            auto state = latte::Result::Idle;
            for (unsigned bursts = 0; bursts < 64; ++bursts) {
                if (process->exiting.load(std::memory_order_acquire)) break;
                // The guest often sends its next frame right after the flip. Present before recording it, but
                // never twice without recording in between, or steady flips would starve the queue.
                if (!Capturing && render && !std::exchange(presented, false) &&
                    d.scans_changed.exchange(false, std::memory_order_acq_rel) &&
                    (need_swap = latte::present_scans(cp))) {
                    if (cp.queued_word_count()) state = latte::Result::Busy;
                    break;
                }
                d.pumping = true;
                state = cp.run(budget, render && !Capturing ? &d.scans_changed : nullptr);
                if constexpr (Capturing) {
                    while (state == latte::Result::Waiting && cp.wait_reason == latte::Processor::Wait::Writeback) {
                        settle(cp);
                        state = cp.run(budget);
                    }
                }
                d.pumping = false;
                {
                    std::lock_guard lock(d.inbox_lock);
                    cp.recycle_submissions(d.buffers);
                }
                d.cp_queued_words.store(cp.queued_word_count(), std::memory_order_release);
                if (state == latte::Result::Fault) {
                    d.cp_faulted.store(true, std::memory_order_release);
                    fatal("Latte CP %s at %08X, header %08X, retired %llu", cp.error, cp.fault_address, cp.fault_header,
                          (unsigned long long)cp.retired);
                }
                if (state == latte::Result::Waiting) {
                    waiting = true;
                    break;
                }
                if (d.flip_pending_atomic.load(std::memory_order_acquire)) break;
                const bool drained = drain();
                if (state == latte::Result::Idle && !drained) break;
            }
            busy = state == latte::Result::Busy;
            if (trace && cp.retired != before)
                log_line("Latte retired %llu draws=%llu", (unsigned long long)cp.retired, (unsigned long long)cp.draws);
            if (render && !d.registered_publisher && (cp.draws || cp.has_pending_writes())) {
                latte::set_work_publisher([] { driver->cp.publish_completed_writes(); });
                d.registered_publisher = true;
            }
            d.flip_pending_atomic.store(false, std::memory_order_release);
            if constexpr (Capturing) {
                avm::ScanBuffer scans[2];
                need_swap = render && avm::scan_buffers(scans) && latte::present_scans(cp, scans);
                if (need_swap) d.capture->frame(scans, cp);
            } else if (render && !need_swap) need_swap = latte::present_scans(cp);
            presented = need_swap;
            while (uint32_t source = cp.take_interrupt()) interrupts.push_back(source);
            const bool overdue = d.deferred_since != std::chrono::steady_clock::time_point{} &&
                                 std::chrono::steady_clock::now() >= d.deferred_since + kMaxDeferral;
            // A waiter can request a flush before its submission reaches this burst.
            const bool want_flush =
                d.flush_requested.exchange(false, std::memory_order_acq_rel) || d.first_goal.load() || overdue;
            const bool can_defer =
                render && latte::speculative_retirement() && !need_swap && interrupts.empty() && !want_flush;
            if (cp.retired != before) d.deferred_retired = std::max(d.deferred_retired, cp.retired);
            if (can_defer) {
                if (d.deferred_retired && !cp.has_pending_writes() &&
                    !d.has_retirements.load(std::memory_order_acquire) &&
                    d.retired_atomic.load(std::memory_order_acquire) < d.deferred_retired) {
                    // The deferred work lands in the next submission at the earliest.
                    const uint64_t done = latte::completed_work(), next = latte::submitted_work() + 1;
                    std::lock_guard rg(d.retire_lock);
                    if (d.retirements.empty() && d.retired < d.deferred_retired &&
                        next - done <= kMaxSpeculativeSubmissions) {
                        d.retired = d.deferred_retired;
                        d.retired_atomic.store(d.retired, std::memory_order_release);
                        d.check_waiters();
                    }
                }
            } else if (d.deferred_retired || !interrupts.empty() || need_swap ||
                       (want_flush && cp.has_unsubmitted_writes())) {
                // Include the prepared scans and publish the timeline before swap drops the CP lock.
                work = render ? latte::submit_work() : 0;
                cp.assign_unsubmitted(work);
                retired_after = d.deferred_retired ? d.deferred_retired : cp.retired;
                d.deferred_retired = 0;
                has_retirement = true;
                if (!need_swap) {
                    {
                        std::lock_guard rg(d.retire_lock);
                        d.retire_later(retired_after, work, interrupts, cp.has_pending_writes());
                    }
                    has_retirement = false;
                    if (latte::speculative_retirement()) d.collect();
                } else {
                    writebacks = cp.has_pending_writes();
                    std::lock_guard rg(d.retire_lock);
                    gen_before = d.reset_gen;
                }
            } else cp.submit_unsubmitted();
        }
        if (need_swap) {
            latte::swap_frame();
            if (has_retirement) {
                std::lock_guard rg(d.retire_lock);
                if (d.reset_gen == gen_before) {
                    d.retire_later(retired_after, work, interrupts, writebacks);
                }
            }
        }
        d.end_recording();
        bool deferred = false;
        bool poll_memory = false;
        uint64_t progress;
        {
            std::lock_guard guard(d.cp_lock);
            if constexpr (Capturing) {
                if (d.capture->due() && !d.cp.queued_word_count()) {
                    d.begin_recording();
                    settle(d.cp);
                    // Images drawn before the window reach the recording through guest memory.
                    std::vector<latte::SavedTarget> targets;
                    if (render) targets = latte::store_targets();
                    if (d.cp.idle()) d.capture->start(d.cp, targets);
                    d.end_recording();
                }
            }
            progress = d.collect();
            if (waiting) {
                poll_memory = d.cp.wait_reason == latte::Processor::Wait::Memory;
                if (d.cp.wait_reason == latte::Processor::Wait::Writeback)
                    progress = std::min(progress, d.cp.blocked_work);
            }
            deferred = d.deferred_retired != 0 || d.cp.has_unsubmitted_writes();
        }
        d.signal_waiters();
        if (!deferred) d.deferred_since = {};
        else if (d.deferred_since == std::chrono::steady_clock::time_point{})
            d.deferred_since = std::chrono::steady_clock::now();
        if (busy || !progress) continue;
        std::unique_lock lk(d.inbox_lock);
        if (!d.inbox.empty() || std::exchange(d.flip_pending, false) ||
            process->exiting.load(std::memory_order_acquire))
            continue;
        auto ready = [&] {
            // Register reads can move an entire submission into the CP before we wake.
            return !d.inbox.empty() || d.flip_pending || d.flush_requested.load(std::memory_order_acquire) ||
                   process->exiting.load() || (!waiting && d.cp_queued_words.load());
        };
        if (ready()) continue;
        using Clock = std::chrono::steady_clock;
        auto deadline = deferred ? d.deferred_since + kMaxDeferral : Clock::time_point::max();
        // Plain guest stores have no producer notification. Register writes, on the
        // other hand, go through TCLWriteRegister and can wake us directly.
        if (poll_memory || (!gpu && progress != latte::kNextSubmission))
            deadline = std::min(deadline, Clock::now() + std::chrono::microseconds(100));
        const auto wait_start = Clock::now();
        awake.worked(wait_start, KeepAwake::cpu_time());
        if (render && (LATTE_TCL_ALWAYS_POLL || awake.active) && latte::keep_awake()) {
            auto progressed = [&, seen = d.notices.load(std::memory_order_relaxed)] {
                return d.notices.load(std::memory_order_acquire) != seen ||
                       (gpu && progress != latte::kNextSubmission && latte::completed_work() >= progress);
            };
            lk.unlock();
            KeepAwake::poll(std::min(deadline, wait_start + KeepAwake::kLongestPoll), progressed);
            lk.lock();
            awake.polled(KeepAwake::cpu_time());
            // gpu->wait would miss a notice that came before it is armed.
            if (progressed()) {
                d.flip_pending = false;
                continue;
            }
        }
        if (gpu && progress != latte::kNextSubmission) {
            uint64_t timeout = UINT64_MAX;
            if (deadline != Clock::time_point::max()) {
                const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now());
                if (left.count() <= 0) continue;
                timeout = left.count();
            }
            const uint64_t interrupt = d.interrupt + 1;
            d.armed = gpu.get();
            lk.unlock();
            gpu->wait(progress, interrupt, timeout);
            lk.lock();
            d.armed = nullptr;
        } else if (deadline != Clock::time_point::max()) d.work_cv.wait_until(lk, deadline, ready);
        else d.work_cv.wait(lk, ready);
        d.flip_pending = false;
    }
    if constexpr (Capturing) {
        std::lock_guard guard(d.cp_lock);
        d.capture->fail("the title ended");
    }
}

// Lightweight guest system thread: only runs guest interrupt callbacks when ready_interrupts is non-empty.
void ih_service(PPCContext *c) {
    Driver &d = *driver;
    sched_enter();
    for (;;) {
        while (!d.has_ready_interrupts.load(std::memory_order_acquire)) kernel::wait_event(c, &d.ready_interrupts);
        dispatch_interrupts(c, d);
    }
}

// Single-threaded fallback service used by deterministic unit tests (where start_host_worker returns false).
void service(PPCContext *c) {
    std::vector<uint32_t> interrupts;
    for (;;) {
        sched_enter();
        auto &cp = driver->cp;
        uint64_t before = cp.retired;
        driver->begin_recording();
        driver->pumping = true;
        auto state = cp.pump(65536);
        driver->pumping = false;
        if (trace && cp.retired != before)
            log_line("Latte retired %llu draws=%llu", (unsigned long long)cp.retired, (unsigned long long)cp.draws);
        if (state == latte::Result::Fault)
            fatal("Latte CP %s at %08X, header %08X, retired %llu", cp.error, cp.fault_address, cp.fault_header,
                  (unsigned long long)cp.retired);
        if (render) latte::present(cp);
        if (render && !driver->registered_publisher && (cp.draws || cp.has_pending_writes())) {
            latte::set_work_publisher([] { driver->cp.publish_completed_writes(); });
            driver->registered_publisher = true;
        }
        driver->collect();
        interrupts.clear();
        while (uint32_t source = cp.take_interrupt()) interrupts.push_back(source);
        if (cp.retired != before || !interrupts.empty()) {
            const uint64_t work = render ? latte::submit_work() : 0;
            std::lock_guard rg(driver->retire_lock);
            driver->retire_later(cp.retired, work, interrupts, cp.has_pending_writes());
        }
        driver->end_recording();
        driver->collect();
        dispatch_interrupts(c, *driver);
        sched_leave();
        system_thread_sleep(c, std::chrono::microseconds(state == latte::Result::Busy ? 1 : 100));
    }
}

// Only the real TCL's recompiled bodies reference these symbols.
#define TCL(name)                                \
    static void impl_##name(PPCContext *);       \
    extern "C" void host_##name(PPCContext *c) { \
        sched_enter();                           \
        impl_##name(c);                          \
        sched_leave();                           \
    }                                            \
    static void impl_##name(PPCContext *c)
}

extern "C" void host_TCLEntry(PPCContext *c) { RETURN(0); }
extern "C" void host_TCLUnsupported(PPCContext *c) { RETURN(kInvalid); }

namespace {
TCL(TCLSubmitToRing) {
    uint32_t words = ARG(1);
    if (!words || words > 65536) RETURN(kInvalid);
    uint8_t *ring = mapped_memory(ARG(0), words * 4);
    if (!ring || !mapped_memory(ARG(2), 4) || (ARG(3) && !mapped_memory(ARG(3), 8))) RETURN(kInvalid);
    const uint32_t flags = ld32(ARG(2));
    if (!driver->started) {
        driver->started = true;
        if (render) latte::bind_display_lists(driver->cp);
        driver->capture = latte::Capture::from_environment();
        driver->host_worker =
            start_host_worker("Latte CP", driver->capture ? cp_worker<true> : cp_worker<false>, [](Process *p) {
                auto &d = driver.of(*p);
                d.wake();
            });
        if (driver->host_worker) {
            latte::set_cp_lock(lock_cp, unlock_cp);
            avm::set_flip_wake(wake_cp);
            start_system_thread("Latte IH", ih_service);
        } else {
            start_system_thread("Latte CP", service);
        }
    }
    uint64_t stamp = 0;
    if (driver->host_worker) {
        const bool fence = flags & 0x20000000;
        const size_t qwords = size_t(words) + (fence ? 6u : 0u);
        {
            std::lock_guard guard(driver->inbox_lock);
            const size_t used = driver->inbox_words + driver->cp_queued_words.load(std::memory_order_acquire);
            if (driver->cp_faulted.load(std::memory_order_acquire) || (flags & 0x00800000) || used >= kRingWords ||
                qwords >= kRingWords - used)
                RETURN(kTimeout);
            if (fence) ++driver->next_submitted;
            stamp = driver->next_submitted;
            auto &item = driver->inbox.emplace_back();
            if (!driver->buffers.empty()) {
                item.bytes = std::move(driver->buffers.back());
                driver->buffers.pop_back();
            }
            item.bytes.assign(ring, ring + words * 4u);
            item.flags = flags;
            driver->inbox_words += qwords;
            driver->notify_locked();
        }
    } else {
        if (!driver->cp.submit({ring, words * 4u}, flags, stamp)) RETURN(kTimeout);
    }
    if (ARG(3)) st64(ARG(3), stamp);
    if (trace)
        log_line("Latte submit %llu words=%u retired=%llu", (unsigned long long)stamp, words,
                 (unsigned long long)driver->retired_atomic.load(std::memory_order_relaxed));
    RETURN(0);
}
TCL(TCLReadTimestamp) {
    if (ARG(0) != 1 || !mapped_memory(ARG(1), 8)) RETURN(kInvalid);
    if (!driver->host_worker) driver->collect();
    st64(ARG(1), driver->retired_atomic.load(std::memory_order_acquire));
    RETURN(0);
}
TCL(TCLWaitTimestamp) {
    if (ARG(0) != 1) RETURN(kInvalid);
    const bool frame_clock = guest_clock::enabled();
    const uint64_t goal = arg_u64(c, 5), start = driver->wait_ticks(), timeout = arg_u64(c, 7);
    const uint64_t deadline = timeout > UINT64_MAX - start ? UINT64_MAX : start + timeout;
    if (!driver->host_worker) driver->collect();
    while (driver->retired_atomic.load(std::memory_order_acquire) < goal) {
        const uint64_t now = driver->wait_ticks();
        if (now >= deadline) RETURN(kTimeout);
        if (!driver->host_worker) {
            const uint64_t step = std::min<uint64_t>(deadline - now, kTicksPerSecond / 2000);
            hle_wait_until(c, os_ticks() + (frame_clock ? 1 : step));
            driver->collect();
            continue;
        }
        {
            std::lock_guard guard(driver->retire_lock);
            if (driver->retired >= goal) RETURN(0);
            driver->waiters.push_back({c, goal});
            const uint64_t first = driver->first_goal.load();
            if (!first || goal < first) driver->first_goal = goal;
        }
        if (!driver->flush_requested.exchange(true)) driver->wake();
        kernel::wait_event(c, c, deadline == UINT64_MAX ? UINT64_MAX : deadline - now);
        auto &waiters = driver->waiters;
        std::erase_if(waiters, [c](const auto &w) { return w.context == c; });
        driver->first_goal = waiters.empty() ? 0 : std::ranges::min(waiters, {}, &Driver::Waiter::goal).goal;
    }
    RETURN(0);
}
TCL(TCLReadRegister) {
    if (trace) log_line("TCLReadRegister %08X %08X", ARG(0), ARG(1));
    if (ARG(0) >= 0x10000 || !mapped_memory(ARG(1), 4)) RETURN(kInvalid);
    CpGuard guard(driver->cp_lock);
    // Draining advances the ring write index, which can itself satisfy a register wait.
    if (driver->drain_for_guest() && driver->cp.wait_reason == latte::Processor::Wait::Register) driver->wake();
    st32(ARG(1), driver->cp.read(ARG(0) * 4));
    RETURN(0);
}
TCL(TCLWriteRegister) {
    if (ARG(0) >= 0x10000) RETURN(kInvalid);
    CpGuard guard(driver->cp_lock);
    driver->drain_for_guest();
    if (driver->capture) driver->capture->write_register(ARG(0) * 4, ARG(1));
    if (!driver->cp.write(ARG(0) * 4, ARG(1))) RETURN(kInvalid);
    if (driver->host_worker &&
        (driver->cp.wait_reason == latte::Processor::Wait::Register || (ARG(0) == 0xC128 / 4 && (ARG(1) & 0x40000000))))
        driver->wake();
    RETURN(0);
}
TCL(TCLGetInfo) {
    uint32_t info = ARG(0);
    if (!info || !mapped_memory(info, 0x20)) RETURN(kInvalid);
    uint32_t handle = addr_lib(c);
    if (!handle) RETURN(kNotReady);
    if (render) latte::prepare_renderer();
    uint32_t words[] = {5, kRevision, 16, 4, 16, latte::kRenderBackends, handle, kClockHz};
    for (unsigned i = 0; i < 8; i++) st32(info + i * 4, words[i]);
    RETURN(0);
}
TCL(TCLIHRegister) {
    if (ARG(0) >= driver->handlers.size() || !ARG(1)) RETURN(kInvalid);
    for (auto &slot : driver->handlers[ARG(0)].slots) {
        if (!slot.function) {
            slot = {ARG(1), ARG(2)};
            RETURN(0);
        }
    }
    RETURN(kFull);
}
TCL(TCLIHUnregister) {
    if (ARG(0) >= driver->handlers.size() || !ARG(1)) RETURN(kInvalid);
    for (auto &slot : driver->handlers[ARG(0)].slots) {
        if (slot.function == ARG(1) && slot.context == ARG(2)) {
            slot = {};
            RETURN(0);
        }
    }
    RETURN(kInvalid);
}
TCL(TCLIHEnableInterrupt) {
    if (ARG(0) >= driver->handlers.size()) RETURN(kInvalid);
    driver->handlers[ARG(0)].enabled = ARG(1);
    RETURN(0);
}
TCL(TCLReset) {
    while (!driver->host_worker && driver->pumping) hle_wait_until(c, os_ticks() + kTicksPerSecond / 2000);
    CpGuard guard(driver->cp_lock);
    if (driver->capture && driver->capture->recording()) driver->capture->fail("the title reset the GPU");
    {
        std::lock_guard ig(driver->inbox_lock);
        driver->inbox.clear();
        driver->inbox_words = 0;
        driver->next_submitted = 0;
        driver->cp_queued_words.store(0, std::memory_order_release);
        driver->cp_faulted.store(false, std::memory_order_release);
    }
    if (render) {
        driver->cp.submit_unsubmitted();
        latte::wait_work();
        driver->cp.publish_completed_writes();
        latte::reset_occlusion();
    }
    driver->cp.reset();
    driver->flush_requested.store(false, std::memory_order_release);
    driver->deferred_retired = 0;
    {
        std::lock_guard rg(driver->retire_lock);
        driver->retired = 0;
        driver->retired_atomic.store(0, std::memory_order_release);
        driver->retirements.clear();
        driver->pending_interrupts.clear();
        driver->ready_interrupts.clear();
        driver->has_retirements.store(false, std::memory_order_release);
        driver->has_ready_interrupts.store(false, std::memory_order_release);
        ++driver->reset_gen;
    }
    driver->wake_retired(UINT64_MAX);
    if (driver->host_worker) driver->wake();
    RETURN(0);
}
TCL(TCLSetTimeout) { RETURN(0); }
TCL(TCLSetHangWait) { RETURN(0); }
TCL(TCLSetIHThreadPriority) { RETURN(0); }
}
