#pragma once
#include <chrono>
#include <ctime>

// Power management lowers the clock of a core whose thread keeps sleeping, even when that thread is late
// with every frame. A busy thread polls through the waits inside a frame instead. This costs power (about
// 4 W on a Steam Deck), so a thread with time to spare keeps sleeping.
struct KeepAwake {
    using Clock = std::chrono::steady_clock;
    static constexpr auto kWindow = std::chrono::milliseconds(100);
    // About one 60 Hz frame. A Steam Deck raises the clock only for a core that hardly ever sleeps: up to
    // 4 ms did nothing and 8 ms was unreliable. A paused title costs at most one of these.
    static constexpr auto kLongestPoll = std::chrono::milliseconds(16);
    // The gap is wider than the clock change (2.4 to 3.5 GHz), so the same work does not switch it off again.
    static constexpr int kStartPercent = 60;
    static constexpr int kStopPercent = 40;

    // CPU time of the calling thread. Unlike elapsed time it leaves out blocking on the GPU or display.
    static std::chrono::nanoseconds cpu_time() {
        timespec t{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        return std::chrono::seconds(t.tv_sec) + std::chrono::nanoseconds(t.tv_nsec);
    }

    // The thread is about to wait. cpu is its cpu_time().
    void worked(Clock::time_point now, std::chrono::nanoseconds cpu) {
        busy += cpu - counted;
        counted = cpu;
        const auto elapsed = now - window;
        if (elapsed < kWindow) return;
        active = busy * 100 >= elapsed * (active ? kStopPercent : kStartPercent);
        busy = {};
        window = now;
    }

    // Leaves the CPU time spent polling out of the work.
    void polled(std::chrono::nanoseconds cpu) { counted = cpu; }

    // Returns whether done() came true before the deadline.
    template<class Done>
    static bool poll(Clock::time_point deadline, Done done) {
        do {
            if (done()) return true;
            for (int i = 0; i < 64; ++i) relax();
        } while (Clock::now() < deadline);
        return false;
    }

    static void relax() {
#if defined(__x86_64__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ volatile("isb");
#endif
    }

    bool active = false;

private:
    Clock::time_point window{};
    std::chrono::nanoseconds counted{}, busy{};
};
