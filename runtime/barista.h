#pragma once
#include "physical_pad.h"
#include <atomic>
#include <memory>
#include <span>
#include <string>
#include <thread>

namespace display::barista {

constexpr int kWidth = 854, kHeight = 480;

// AX can run before the window opens and after it closes. Only the socket worker drains this queue.
class Audio {
    std::mutex mutex;
    std::vector<int16_t> pending;
    std::atomic<bool> enabled{false};

public:
    bool active() const { return enabled.load(std::memory_order_relaxed); }
    void enable(bool on) {
        std::lock_guard guard(mutex);
        enabled = on;
        pending.clear();
    }
    void push(std::span<const int16_t> samples) {
        std::lock_guard guard(mutex);
        if (!enabled) return;
        constexpr size_t limit = 48000 * 2 / 25; // 40 ms of stereo
        if (samples.size() > limit) samples = samples.last(limit);
        if (pending.size() + samples.size() > limit)
            pending.erase(pending.begin(), pending.begin() + (pending.size() + samples.size() - limit));
        pending.insert(pending.end(), samples.begin(), samples.end());
    }
    void take(std::vector<int16_t> &out) {
        out.clear();
        std::lock_guard guard(mutex);
        out.swap(pending);
    }
};
inline Audio audio;

class Client : public PhysicalPad {
    using Clock = std::chrono::steady_clock;
    std::mutex mutex;
    std::atomic<bool> linked{false}, rumble{false};
    std::vector<uint8_t> pending;
    pad::Sample latest;
    Clock::time_point received{};
    bool streaming = false;
    std::jthread worker;

    void run(std::stop_token stop, std::string endpoint);
    void exchange(int fd, std::stop_token stop);

public:
    explicit Client(std::string endpoint);
    bool connected() const override { return linked.load(); }
    int status() override;
    void vibrate(bool on) override { rumble = on; }
    void video(std::vector<uint8_t> rgba) override;
    std::optional<pad::Sample> input(float deadzone) override;
};

std::string socket_path();

} // namespace display::barista
