// Optional frame-locked guest clock (RECOMP_FRAME_CLOCK) for deterministic title captures.
// When enabled, guest timebase and calendar time start from a fixed RTC epoch and advance from
// the rendered frame count (at the console rate unless overridden) instead of host wall time, so
// slower boots and shader compiles reach each capture frame at the same guest timestamp.
// Without it, guest time is host time less the spans in which it was held.
#pragma once

#include "platform.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

namespace guest_clock {

inline constexpr int64_t kEpochOffset = 946684800;        // 2000-01-01 00:00:00 UTC
inline constexpr int64_t kDefaultFixedEpoch = 1767268800; // 2026-01-01 12:00:00 UTC
inline constexpr uint32_t kMaxRefreshHz = 1000;
inline constexpr uint64_t kTicksPerSecond = 248625000 / 4;

struct RefreshRate {
    uint32_t numerator, denominator;

    uint64_t ticks(uint32_t frames) const {
        // Divide before scaling so even UINT32_MAX frames fit.
        const uint64_t scale = kTicksPerSecond * denominator;
        return frames / numerator * scale + frames % numerator * scale / numerator;
    }
    uint64_t period_ns() const { return 1'000'000'000ull * denominator / numerator; }
};
inline constexpr RefreshRate kConsoleRate{60'000, 1001};
inline constexpr uint64_t kIdleQuiescenceNs = 20'000'000ull;

struct State {
    bool enabled = false;
    bool refresh_hz_env_override = false;
    int64_t start_epoch = kDefaultFixedEpoch;
    std::atomic<uint32_t> refresh_hz{0}; // zero follows the display
    std::atomic<bool> screen_60hz{false};
    std::atomic<uint64_t> ticks{0};
    std::atomic<uint32_t> frame{0};
    std::atomic<uint32_t> paused{0};
    std::atomic<uint64_t> last_frame_host_ns{0};
    std::atomic<uint64_t> last_idle_ns{0};
    // The clock a program set, as ticks from the clock it had. It is kept in the file, when there is one.
    std::atomic<int64_t> adjustment{0};
    std::string adjustment_file;
    timespec boot_mono{};

    State() {
        clock_gettime(CLOCK_MONOTONIC, &boot_mono);
        configure(getenv("RECOMP_FRAME_CLOCK"));
        configure_refresh_hz(getenv("RECOMP_REFRESH_HZ"));
    }

    void configure_refresh_hz(const char *env) {
        refresh_hz_env_override = false;
        refresh_hz.store(0, std::memory_order_release);
        if (!env || !*env) return;
        char *end = nullptr;
        long long val = strtoll(env, &end, 10);
        if (end == env || *end != '\0' || val <= 0) return;
        uint32_t clamped = val > (long long)kMaxRefreshHz ? kMaxRefreshHz : (uint32_t)val;
        refresh_hz.store(clamped, std::memory_order_release);
        refresh_hz_env_override = true;
    }

    void configure(const char *env) {
        enabled = false;
        start_epoch = kDefaultFixedEpoch;
        ticks.store(0, std::memory_order_relaxed);
        frame.store(0, std::memory_order_relaxed);
        paused.store(0, std::memory_order_relaxed);
        last_frame_host_ns.store(0, std::memory_order_relaxed);
        last_idle_ns.store(0, std::memory_order_relaxed);
        adjustment.store(0, std::memory_order_relaxed);
        if (!env || !*env) return;
        char *end = nullptr;
        long long val = strtoll(env, &end, 10);
        if (end == env || val <= 0) return;
        enabled = true;
        if (val >= kEpochOffset) start_epoch = val;
    }
};

inline State &state() {
    static State s;
    return s;
}

inline uint64_t host_ns() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

inline uint64_t host_ticks() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    const timespec &boot = state().boot_mono;
    int64_t seconds = now.tv_sec - boot.tv_sec;
    int64_t nanos = now.tv_nsec - boot.tv_nsec;
    return (uint64_t)(seconds * (int64_t)kTicksPerSecond + nanos * (int64_t)kTicksPerSecond / 1000000000);
}

// Nanoseconds since the host booted the guest.
inline int64_t host_elapsed_ns() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    const timespec &boot = state().boot_mono;
    return (int64_t)(now.tv_sec - boot.tv_sec) * 1000000000ll + (now.tv_nsec - boot.tv_nsec);
}

// A clock that stands still while anyone holds it and then continues from the same time. Holds can
// overlap in any order. Readers take no lock.
template <int64_t (*Raw)()>
class HeldClock {
    std::mutex lock;
    uint32_t holds = 0;
    std::vector<int64_t> limits;
    // Even while the values below are stable, odd while a holder changes them.
    std::atomic<uint32_t> seq{0};
    std::atomic<int64_t> offset{0}, stop_at{INT64_MAX};

    // Reads Raw() once readers can no longer accept a later time under the old values.
    template <class Change>
    void update(Change change) {
        const uint32_t s = seq.load(std::memory_order_relaxed);
        seq.store(s + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const int64_t raw = Raw();
        const int64_t now = std::min(stop_at.load(std::memory_order_relaxed),
                                     std::max<int64_t>(0, raw - offset.load(std::memory_order_relaxed)));
        offset.store(raw - now, std::memory_order_relaxed);
        change(now);
        const int64_t limit = limits.empty() ? INT64_MAX : *std::min_element(limits.begin(), limits.end());
        stop_at.store(holds ? now : limit, std::memory_order_relaxed);
        seq.store(s + 2, std::memory_order_release);
    }

public:
    void hold() {
        std::lock_guard guard(lock);
        if (holds++) return;
        update([](int64_t) {});
    }
    void release() {
        std::lock_guard guard(lock);
        if (--holds) return;
        update([](int64_t) {});
    }
    // Concurrent recorders can finish in either order. Only the earliest live limit stops time.
    class Limit {
        HeldClock &clock;
        int64_t until;
    public:
        Limit(HeldClock &clock, int64_t budget) : clock(clock) {
            std::lock_guard guard(clock.lock);
            clock.limits.emplace_back();
            clock.update([&](int64_t now) { clock.limits.back() = until = now + budget; });
        }
        ~Limit() {
            std::lock_guard guard(clock.lock);
            clock.limits.erase(std::find(clock.limits.begin(), clock.limits.end(), until));
            clock.update([](int64_t) {});
        }
        Limit(const Limit &) = delete;
        Limit &operator=(const Limit &) = delete;
    };
    bool held() const {
        const int64_t limit = stop_at.load(std::memory_order_acquire);
        return limit != INT64_MAX && now() >= limit;
    }
    int64_t now() const {
        for (;;) {
            const uint32_t s = seq.load(std::memory_order_acquire);
            if (s & 1) continue;
            const int64_t at = stop_at.load(std::memory_order_relaxed);
            const int64_t skipped = offset.load(std::memory_order_relaxed);
            const int64_t raw = Raw();
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq.load(std::memory_order_relaxed) == s) return std::min(at, std::max<int64_t>(0, raw - skipped));
        }
    }
};

inline HeldClock<host_elapsed_ns> held_clock;

// Host ticks to wait for a guest deadline this far ahead. The deadline comes no closer while guest
// time is held, so poll instead of spinning on a short remainder.
inline uint64_t host_wait_ticks(uint64_t ticks) {
    return held_clock.held() ? std::max(ticks, kTicksPerSecond / 2000) : ticks;
}

inline bool enabled() { return state().enabled; }

// The console has no time zone: its clock and saves hold the wall time its owner set, so the guest's
// calendar runs on the host's local time. RTC_COUNTER stays in UTC, since setting the clock does not
// change the console's counter either, and ACP's saved network time counts from it.
inline int64_t utc_offset() {
    static const int64_t offset = [] {
        time_t now = time(nullptr);
        tm local;
        localtime_r(&now, &local);
        return (int64_t)timegm(&local) - now;
    }();
    return offset;
}

// Reads the clock that a program set in an earlier run, in seconds from the host's, and keeps later changes.
inline void keep_adjustment(const std::string &file) {
    if (enabled()) return;
    auto &s = state();
    s.adjustment_file = file;
    constexpr long long kLimit = 200ll * 366 * 86400; // further than any date the console can show
    long long seconds;
    char rest;
    if (FILE *in = fopen(file.c_str(), "r")) {
        if (fscanf(in, "%lld %c", &seconds, &rest) == 1 && seconds >= -kLimit && seconds <= kLimit)
            s.adjustment = seconds * (int64_t)kTicksPerSecond;
        fclose(in);
    }
}

inline void adjust(int64_t delta) {
    auto &s = state();
    int64_t ticks = s.adjustment.fetch_add(delta, std::memory_order_acq_rel) + delta;
    if (s.adjustment_file.empty()) return;
    FILE *out = fopen(s.adjustment_file.c_str(), "w");
    bool written = out && fprintf(out, "%lld\n", (long long)(ticks / (int64_t)kTicksPerSecond)) > 0;
    if (out && fclose(out)) written = false;
    if (!written) fprintf(stderr, "cannot save the console's clock in %s\n", s.adjustment_file.c_str());
}

// The adjustment in microseconds.
inline int64_t adjustment_us() {
    int64_t ticks = state().adjustment.load(std::memory_order_acquire);
    return ticks / (int64_t)kTicksPerSecond * 1000000 + ticks % (int64_t)kTicksPerSecond * 1000000 / (int64_t)kTicksPerSecond;
}
inline int64_t fixed_epoch() { return state().start_epoch; }

inline uint32_t refresh_override_hz() { return state().refresh_hz.load(std::memory_order_acquire); }
inline bool refresh_hz_from_env() { return state().refresh_hz_env_override; }

inline void set_refresh_hz(uint32_t hz) {
    state().refresh_hz.store(std::min(hz, kMaxRefreshHz), std::memory_order_release);
}

// On a 60.00 Hz screen, matching the scanout avoids one repeated frame every 1000 frames.
// Captures must have the same timestamps on every monitor.
inline void set_screen_rate(double hz) { state().screen_60hz = hz >= 59.995 && hz < 60.005; }

inline RefreshRate refresh_rate() {
    if (uint32_t hz = refresh_override_hz()) return {hz, 1};
    if (!enabled() && state().screen_60hz) return {60, 1};
    return kConsoleRate;
}

// Each vsync thread carries the fractional nanoseconds into its next deadline.
class VsyncPeriod {
    uint32_t divisor = 0, remainder = 0;

public:
    uint64_t next_ns() {
        const auto rate = refresh_rate();
        if (divisor != rate.numerator) {
            divisor = rate.numerator;
            remainder = 0;
        }
        const uint64_t ns = 1'000'000'000ull * rate.denominator + remainder;
        remainder = ns % divisor;
        return ns / divisor;
    }
};

inline uint64_t ticks_per_frame() { return refresh_rate().ticks(1); }
inline uint64_t max_frame_ticks() {
    const auto rate = refresh_rate();
    return (kTicksPerSecond * rate.denominator + rate.numerator - 1) / rate.numerator;
}
inline uint64_t catchup_step_ticks() { return std::max<uint64_t>(1, ticks_per_frame() / 4); }
inline uint64_t vsync_period_ns() { return refresh_rate().period_ns(); }

inline uint64_t ticks() {
    if (!enabled()) return host_ticks();
    return state().ticks.load(std::memory_order_acquire);
}

inline uint64_t frame_target_ticks(uint32_t frame) {
    return refresh_rate().ticks(frame);
}

inline uint64_t advance_to(uint64_t target) {
    auto &t = state().ticks;
    uint64_t cur = t.load(std::memory_order_acquire);
    while (target > cur &&
           !t.compare_exchange_weak(cur, target, std::memory_order_acq_rel, std::memory_order_acquire)) {}
    return cur > target ? cur : target;
}

inline void on_frame(uint32_t frame) {
    auto &s = state();
    if (!s.enabled) return;
    uint64_t now = host_ns();
    s.frame.store(frame, std::memory_order_release);
    s.last_frame_host_ns.store(now, std::memory_order_release);
    s.last_idle_ns.store(now, std::memory_order_release);
    uint64_t target = frame_target_ticks(frame);
    uint64_t cur = s.ticks.load(std::memory_order_acquire);
    // Once frame_target_ticks catches up to any boot idle ticks, lock directly onto frame time.
    // While boot idle ticks are still ahead, step by 1/4 frame so vsync keeps progressing while
    // closing the gap by 3/4 of a frame on every swap.
    if (target > cur) advance_to(target);
    else advance_to(cur + catchup_step_ticks());
}

// Guest sleep duration for avm::vsync_thread in frame-clock mode: matches on_frame()'s step.
inline uint64_t vsync_sleep_ns() {
    auto &s = state();
    uint32_t frame = s.frame.load(std::memory_order_acquire);
    uint64_t cur = s.ticks.load(std::memory_order_acquire);
    uint64_t next_target = frame_target_ticks(frame + 1);
    uint64_t step =
        next_target > cur ? std::min(next_target - cur, max_frame_ticks()) : catchup_step_ticks();
    // Sleep converts back with floor division. Preserve even a one-tick remainder.
    return (step * 1'000'000'000ull + kTicksPerSecond - 1) / kTicksPerSecond;
}

struct PauseGuard {
    bool active;
    PauseGuard() : active(enabled()) {
        if (active) state().paused.fetch_add(1, std::memory_order_acq_rel);
    }
    void release() {
        if (active) {
            auto &s = state();
            if (s.paused.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                // Exclude the paused GPU/shader-compile window from subsequent idle elapsed time.
                s.last_idle_ns.store(host_ns(), std::memory_order_release);
            }
            active = false;
        }
    }
    ~PauseGuard() { release(); }
    PauseGuard(const PauseGuard &) = delete;
    PauseGuard &operator=(const PauseGuard &) = delete;
};

// Holds guest time while the command processor waits for a shader or pipeline compile. The console
// has no such wait, and guest threads that sleep instead of waiting for the GPU rely on that. The
// frame-locked clock does not follow host time, so it needs no hold.
struct CompileHold {
    const bool active;
    CompileHold() : active(!enabled()) {
        if (active) held_clock.hold();
    }
    ~CompileHold() {
        if (active) held_clock.release();
    }
    CompileHold(const CompileHold &) = delete;
    CompileHold &operator=(const CompileHold &) = delete;
};

inline bool is_paused() { return state().paused.load(std::memory_order_acquire) != 0; }

// How long a timer waiter should sleep in host ticks before re-checking in frame-clock mode.
inline uint64_t timer_wait_ticks(uint64_t deadline, uint64_t now) {
    if (deadline <= now) return 0;
    uint64_t delta = deadline - now;
    if (delta <= 1) return kTicksPerSecond / 2000; // 0.5 ms poll for TCLWaitTimestamp
    const uint64_t frame_ticks = ticks_per_frame();
    return delta < frame_ticks ? delta : frame_ticks;
}

// Advances the virtual clock during quiescence (boot, foreground switch, or multi-vsync frame)
// at most 1x real host time since the last clock update and never while GPU work is paused.
inline bool maybe_advance_idle(uint64_t deadline) {
    auto &s = state();
    if (!s.enabled || is_paused()) return false;
    uint64_t cur = s.ticks.load(std::memory_order_acquire);
    if (deadline <= cur) return false;
    uint64_t now_ns = host_ns();
    if (deadline - cur <= 1) {
        advance_to(deadline);
        return true;
    }
    uint64_t last = s.last_frame_host_ns.load(std::memory_order_acquire);
    if (last && (now_ns <= last || now_ns - last < kIdleQuiescenceNs)) return false;
    uint64_t prev_ns = s.last_idle_ns.load(std::memory_order_acquire);
    while (now_ns > prev_ns &&
           !s.last_idle_ns.compare_exchange_weak(prev_ns, now_ns, std::memory_order_acq_rel,
                                                 std::memory_order_acquire)) {}
    if (!prev_ns || now_ns <= prev_ns) return false;
    uint64_t elapsed_ns = now_ns - prev_ns;
    const uint64_t frame_ticks = ticks_per_frame();
    uint64_t max_step = elapsed_ns >= vsync_period_ns()
                            ? frame_ticks
                            : elapsed_ns * kTicksPerSecond / 1'000'000'000ull;
    if (max_step > frame_ticks) max_step = frame_ticks;
    if (max_step == 0) return false;
    uint64_t step = std::min(deadline - cur, max_step);
    advance_to(cur + step);
    return true;
}

inline uint64_t fixed_os_time() {
    auto &s = state();
    return (uint64_t)(s.start_epoch - kEpochOffset) * kTicksPerSecond +
           s.ticks.load(std::memory_order_acquire) +
           (uint64_t)s.adjustment.load(std::memory_order_acquire);
}

inline uint64_t ticks_to_us(uint64_t t) {
    return (t / kTicksPerSecond) * 1000000ull + (t % kTicksPerSecond) * 1000000ull / kTicksPerSecond;
}

} // namespace guest_clock
