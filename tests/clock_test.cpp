#include "clock.h"
#include "keep_awake.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>

namespace {

std::atomic<int64_t> raw_ns;
int64_t raw() { return raw_ns; }

// The menu pause and compile waits hold the same clock and can end in any order.
void overlapping_holds() {
    guest_clock::HeldClock<raw> clock;
    raw_ns = 100;
    assert(!clock.held() && clock.now() == 100);

    clock.hold(); // a compile wait
    raw_ns = 150;
    assert(clock.held() && clock.now() == 100);
    clock.hold(); // the menu opens during it
    raw_ns = 200;
    clock.release(); // the compile ends
    raw_ns = 250;
    assert(clock.held() && clock.now() == 100);
    clock.hold(); // another compile begins and ends inside the pause
    clock.release();
    raw_ns = 300;
    assert(clock.held() && clock.now() == 100);
    clock.release();
    assert(!clock.held() && clock.now() == 100);
    raw_ns = 340;
    assert(clock.now() == 140);

    clock.hold();
    raw_ns = 400;
    clock.release();
    raw_ns = 410;
    assert(clock.now() == 150);
}

void recording_limits() {
    using Clock = guest_clock::HeldClock<raw>;
    Clock clock;
    raw_ns = 100;
    std::optional<Clock::Limit> first(std::in_place, clock, 20);
    raw_ns = 110;
    assert(!clock.held() && clock.now() == 110);
    clock.hold();
    raw_ns = 300;
    Clock::Limit second(clock, 20);
    clock.release();
    raw_ns = 315;
    assert(clock.held() && clock.now() == 120);
    first.reset();
    assert(!clock.held() && clock.now() == 120);
    raw_ns = 330;
    assert(clock.held() && clock.now() == 130);
    clock.hold();
    raw_ns = 350;
    clock.release();
    assert(clock.held() && clock.now() == 130);
}

void held_clock_never_goes_back() {
    guest_clock::HeldClock<guest_clock::host_elapsed_ns> clock;
    std::atomic<int> running{2};
    auto hold = [&] {
        for (int n = 0; n < 20000; n++) {
            clock.hold();
            clock.release();
        }
        running--;
    };
    std::thread first(hold), second(hold);
    int64_t last = 0;
    while (running) {
        const int64_t now = clock.now();
        assert(now >= last);
        last = now;
    }
    first.join();
    second.join();
    assert(!clock.held());
}

void compile_hold() {
    guest_clock::state().configure(nullptr);
    auto &clock = guest_clock::held_clock;
    try {
        guest_clock::CompileHold hold;
        const int64_t at = clock.now();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        assert(clock.held() && clock.now() == at);
        // Waiting for a deadline that cannot arrive yet must not spin.
        assert(guest_clock::host_wait_ticks(1) == guest_clock::kTicksPerSecond / 2000);
        throw 0;
    } catch (int) {}
    assert(!clock.held() && guest_clock::host_wait_ticks(1) == 1);
    guest_clock::state().configure("1");
    guest_clock::CompileHold frame_locked;
    assert(!clock.held());
}

} // namespace

// Runs a 60 Hz thread that works for the given part of each frame and polls through the rest.
struct Frames {
    KeepAwake awake;
    KeepAwake::Clock::time_point now = KeepAwake::Clock::now();
    std::chrono::nanoseconds cpu{};
    void run(unsigned frames, double busy_ms) {
        using namespace std::chrono;
        const auto frame = microseconds(16667);
        const auto work = duration_cast<nanoseconds>(duration<double, std::milli>(busy_ms));
        for (unsigned i = 0; i < frames; ++i) {
            awake.worked(now + work, cpu += work);
            awake.polled(cpu += frame - work);
            now += frame;
        }
    }
};

void keep_awake() {
    using namespace std::chrono_literals;
    Frames thread;
    auto &awake = thread.awake;
    thread.run(30, 9);
    assert(!awake.active);
    thread.run(30, 11);
    assert(awake.active);
    // The same work at the higher clock keeps it on.
    thread.run(30, 11 * 2.4 / 3.5);
    assert(awake.active);
    thread.run(30, 6);
    assert(!awake.active);
    // A pause ends it at the next work.
    thread.run(30, 14);
    assert(awake.active);
    thread.now += 2s;
    thread.run(1, 14);
    assert(!awake.active);

    // Blocking is not work.
    const auto before = KeepAwake::cpu_time();
    std::this_thread::sleep_for(50ms);
    assert(KeepAwake::cpu_time() - before < 25ms);

    unsigned checks = 0;
    assert(KeepAwake::poll(KeepAwake::Clock::now() + 10s, [&] { return ++checks == 3; }) && checks == 3);
    assert(!KeepAwake::poll(KeepAwake::Clock::now() + 1ms, [] { return false; }));
}

int main() {
    keep_awake();
    overlapping_holds();
    recording_limits();
    held_clock_never_goes_back();
    compile_hold();

    auto &st = guest_clock::state();

    // Disabled by default (nullptr, empty, "0").
    st.configure(nullptr);
    assert(!guest_clock::enabled());
    st.configure("");
    assert(!guest_clock::enabled());
    st.configure("0");
    assert(!guest_clock::enabled());

    // Enabled with "1" uses the default fixed epoch (2026-01-01 12:00:00 UTC) and starts at 0 ticks.
    st.configure("1");
    assert(guest_clock::enabled());
    assert(guest_clock::fixed_epoch() == guest_clock::kDefaultFixedEpoch);
    assert(guest_clock::ticks() == 0);
    assert(guest_clock::fixed_os_time() ==
           (uint64_t)(guest_clock::kDefaultFixedEpoch - guest_clock::kEpochOffset) * guest_clock::kTicksPerSecond);

    // Wall-clock sleep does not move guest ticks when no frames have arrived.
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(guest_clock::ticks() == 0);

    // The retail console measured 16,683,326 ns over 600 vsyncs (#279).
    st.configure_refresh_hz(nullptr);
    assert(guest_clock::vsync_period_ns() == 16'683'333);
    assert(guest_clock::frame_target_ticks(60'000) == 1001 * guest_clock::kTicksPerSecond);
    assert(guest_clock::frame_target_ticks(UINT32_MAX) == 4'453'766'999'846'226ull);
    for (uint32_t frame = 1; frame <= 60; ++frame) {
        const auto slept = guest_clock::vsync_sleep_ns() * guest_clock::kTicksPerSecond / 1'000'000'000ull;
        assert(guest_clock::ticks() + slept == guest_clock::frame_target_ticks(frame));
        guest_clock::on_frame(frame);
    }
    const uint64_t after60 = guest_clock::kTicksPerSecond * 1001 / 1000;
    assert(guest_clock::ticks() == after60);
    assert(guest_clock::fixed_os_time() ==
           (uint64_t)(guest_clock::kDefaultFixedEpoch - guest_clock::kEpochOffset) * guest_clock::kTicksPerSecond +
               after60);

    // Monotonicity: if ticks are ahead of frame_target_ticks, on_frame steps by 1/4 frame and
    // converges back onto frame_target_ticks without ever moving backwards.
    guest_clock::on_frame(10);
    assert(guest_clock::ticks() == after60 + guest_clock::ticks_per_frame() / 4);
    guest_clock::on_frame(61);
    assert(guest_clock::ticks() == guest_clock::frame_target_ticks(61));

    // PauseGuard prevents idle advancement (e.g. during slow shader compilation).
    {
        guest_clock::PauseGuard pause;
        assert(guest_clock::is_paused());
        assert(!guest_clock::maybe_advance_idle(guest_clock::ticks() + 1));
        assert(!guest_clock::maybe_advance_idle(guest_clock::ticks() + guest_clock::kTicksPerSecond));
    }
    assert(!guest_clock::is_paused());

    // While frames were recently swapped (< 20 ms ago), large timers wait for on_frame(), while
    // 1-tick poll sleeps may advance by 1 tick (16 ns) and get absorbed by the next frame.
    uint64_t base = guest_clock::ticks();
    assert(!guest_clock::maybe_advance_idle(base + guest_clock::ticks_per_frame()));
    assert(guest_clock::ticks() == base);
    assert(guest_clock::maybe_advance_idle(base + 1));
    assert(guest_clock::ticks() == base + 1);
    guest_clock::on_frame(62);
    assert(guest_clock::ticks() == guest_clock::frame_target_ticks(62));

    // When no frame has swapped yet (boot/loading), idle advancement scales by real host elapsed
    // time capped at one frame per call, so early wakeups or long-horizon alarms cannot race time.
    st.configure("1700000000");
    assert(guest_clock::enabled());
    assert(guest_clock::fixed_epoch() == 1700000000);
    uint64_t long_alarm = guest_clock::kTicksPerSecond * 3600; // 1 hour
    // First call seeds last_idle_ns without teleporting.
    assert(!guest_clock::maybe_advance_idle(long_alarm));
    assert(guest_clock::ticks() == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(guest_clock::maybe_advance_idle(long_alarm));
    uint64_t stepped = guest_clock::ticks();
    assert(stepped > 0 && stepped <= guest_clock::ticks_per_frame());
    // Frame 2 == 33.37 ms: exact convergence.
    guest_clock::on_frame(2);
    assert(guest_clock::ticks() == guest_clock::frame_target_ticks(2));
    guest_clock::on_frame(240);
    assert(guest_clock::ticks() == 4 * guest_clock::kTicksPerSecond * 1001 / 1000);

    // ticks_to_us avoids overflow on large calendar timestamps.
    uint64_t us = guest_clock::ticks_to_us(guest_clock::fixed_os_time());
    assert(us == (uint64_t)(1700000000 - guest_clock::kEpochOffset + 4) * 1000000ull + 4000);

    // Very long idle pauses (> 300 s) must cap to one frame without 64-bit overflow.
    st.last_frame_host_ns.store(0, std::memory_order_release);
    st.last_idle_ns.store(1, std::memory_order_release);
    uint64_t before_long = guest_clock::ticks();
    assert(guest_clock::maybe_advance_idle(long_alarm));
    assert(guest_clock::ticks() == before_long + guest_clock::ticks_per_frame());

    // A concurrent/newer frame timestamp must not underflow the quiescence check.
    st.last_frame_host_ns.store(UINT64_MAX - 10, std::memory_order_release);
    uint64_t frozen = guest_clock::ticks();
    assert(!guest_clock::maybe_advance_idle(long_alarm));
    assert(guest_clock::ticks() == frozen);

    // After 180,000 frames the clock agrees exactly with 1,001,000 nominal AX blocks.
    assert(guest_clock::frame_target_ticks(180'000) == 1'001'000ull * 144 * guest_clock::kTicksPerSecond / 48'000);

    // Only live play follows a 60.00 Hz screen.
    guest_clock::VsyncPeriod periods;
    auto elapsed = [&](unsigned frames) {
        uint64_t ns = 0;
        for (unsigned i = 0; i < frames; ++i) ns += periods.next_ns();
        return ns;
    };
    guest_clock::set_screen_rate(60);
    assert(elapsed(60'000) == 1'001'000'000'000ull);
    st.configure(nullptr);
    assert(elapsed(60'000) == 1'000'000'000'000ull);
    for (double hz : {59.94, 120., 144., 0.}) {
        guest_clock::set_screen_rate(hz);
        assert(elapsed(60'000) == 1'001'000'000'000ull);
    }
    st.configure_refresh_hz("60");
    assert(guest_clock::frame_target_ticks(60) == guest_clock::kTicksPerSecond);
    assert(elapsed(60) == 1'000'000'000ull);

    st.configure_refresh_hz("120");
    assert(guest_clock::refresh_override_hz() == 120);
    assert(guest_clock::refresh_hz_from_env());
    assert(guest_clock::ticks_per_frame() == guest_clock::kTicksPerSecond / 120);
    assert(guest_clock::vsync_period_ns() == 1'000'000'000ull / 120);
    assert(guest_clock::frame_target_ticks(120) == guest_clock::kTicksPerSecond);

    st.configure("1");
    guest_clock::on_frame(1);
    assert(guest_clock::ticks() == guest_clock::kTicksPerSecond / 120);
    for (uint64_t remaining : {guest_clock::ticks_per_frame(), uint64_t{2}, uint64_t{1}}) {
        st.ticks = guest_clock::frame_target_ticks(2) - remaining;
        assert(guest_clock::vsync_sleep_ns() * guest_clock::kTicksPerSecond / 1'000'000'000ull == remaining);
    }

    guest_clock::set_refresh_hz(144);
    assert(guest_clock::refresh_override_hz() == 144);
    assert(guest_clock::frame_target_ticks(144) == guest_clock::kTicksPerSecond);
    assert(elapsed(144) == 1'000'000'000ull);

    // Clamping and invalid inputs.
    guest_clock::set_refresh_hz(0);
    assert(guest_clock::refresh_override_hz() == 0);
    guest_clock::set_refresh_hz(5000);
    assert(guest_clock::refresh_override_hz() == guest_clock::kMaxRefreshHz);
    st.configure_refresh_hz("not-a-number");
    assert(guest_clock::refresh_override_hz() == 0);
    assert(!guest_clock::refresh_hz_from_env());
    st.configure_refresh_hz("-30");
    assert(guest_clock::refresh_override_hz() == 0);
    assert(!guest_clock::refresh_hz_from_env());

    // The calendar has the host's offset, and a clock that a program set is there in the next run.
    setenv("TZ", "TEST+6", 1);
    assert(guest_clock::utc_offset() == -6 * 3600);
    char file[] = "/tmp/clock-test-XXXXXX";
    int fd = mkstemp(file);
    assert(fd >= 0 && close(fd) == 0);
    constexpr int64_t second = guest_clock::kTicksPerSecond;
    st.configure(nullptr);
    guest_clock::keep_adjustment(file);
    assert(st.adjustment == 0);
    guest_clock::adjust(-7200 * second);
    guest_clock::adjust(3600 * second + second / 2);
    assert(guest_clock::adjustment_us() == -3599'500'000);
    st.configure(nullptr);
    guest_clock::keep_adjustment(file);
    assert(st.adjustment == -3599 * second);
    // The fixed clock neither reads nor changes it.
    st.adjustment_file.clear();
    st.configure("1");
    guest_clock::keep_adjustment(file);
    guest_clock::adjust(second);
    assert(st.adjustment == second);
    st.configure(nullptr);
    guest_clock::keep_adjustment(file);
    assert(st.adjustment == -3599 * second);
    // A damaged file counts for nothing.
    for (const char *text : {"9223372036854775807", "-9223372036854775808", "99999999999999999999", "3600junk", ""}) {
        FILE *out = fopen(file, "w");
        assert(out && fputs(text, out) >= 0 && fclose(out) == 0);
        st.configure(nullptr);
        guest_clock::keep_adjustment(file);
        assert(st.adjustment == 0);
    }
    assert(remove(file) == 0);

    puts("clock_test: ok");
    return 0;
}
