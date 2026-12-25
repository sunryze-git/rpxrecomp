// The memory a title's process shares with the window's. The window owns the sound device and the
// controllers, which a title could use to reach other programs, and the title gets by with this.
//
// The title may hold any program's code, so the window takes nothing here on trust: it copies each
// number once and bounds it, and keeps its own place in the sound.
#pragma once
#include "pad_input.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <type_traits>

struct SDL_AudioStream;

namespace title_link {

// A value one side writes and the other reads whole.
template <typename T> class Published {
    static_assert(std::is_trivially_copyable_v<T> && sizeof(T) % 4 == 0);
    using Words = std::array<uint32_t, sizeof(T) / 4>;
    std::atomic<uint32_t> sequence;
    std::atomic<uint32_t> words[sizeof(T) / 4];

public:
    void write(const T &value) {
        Words raw;
        memcpy(raw.data(), &value, sizeof value);
        const uint32_t next = sequence.load(std::memory_order_relaxed) + 1;
        sequence.store(next, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        for (size_t i = 0; i < raw.size(); i++) words[i].store(raw[i], std::memory_order_relaxed);
        sequence.store(next + 1, std::memory_order_release);
    }
    // False, with the value unchanged, if the writer stopped halfway.
    bool read(T &value) const {
        for (int tries = 0; tries < 10000; tries++) {
            const uint32_t before = sequence.load(std::memory_order_acquire);
            Words raw;
            for (size_t i = 0; i < raw.size(); i++) raw[i] = words[i].load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (before & 1 || sequence.load(std::memory_order_relaxed) != before) continue;
            memcpy(static_cast<void *>(&value), raw.data(), sizeof value);
            return true;
        }
        return false;
    }
};

// Each process of the console has a stream of its own, and the transition audio another.
constexpr uint32_t kStreams = 8;
// Stereo frames at 48 kHz: 0.7 seconds.
constexpr uint32_t kRingFrames = 1 << 15;
enum StreamState : uint32_t { kFree, kPaused, kPlaying };

struct Stream {
    std::atomic<uint32_t> state;
    // Frames since the start: put in by the title, taken out by the window, and dropped by the title.
    std::atomic<uint64_t> written, read, dropped;
    int16_t samples[kRingFrames * 2];
};

// All zero at first.
struct Shared {
    // Written by the window. The device's period is 0 without a device.
    Published<display::pad::Sample> controller;
    std::atomic<uint32_t> period_ms;
    // Written by the title.
    std::atomic<uint32_t> rumble;
    Stream streams[kStreams];
};
static_assert(std::atomic<uint64_t>::is_always_lock_free);

// In a title's process that the window started, what they share. Null in any other.
inline Shared *title_side = nullptr;
// Takes what the window's process left for this one. Called once, before other threads start.
void attach();

// The title's end of a stream, paused at first.
class Sound {
    Stream *stream;
    explicit Sound(Stream *stream) : stream(stream) {}
    // The window may not have seen the last clear yet.
    uint64_t taken() const {
        return std::max(stream->read.load(std::memory_order_acquire), stream->dropped.load(std::memory_order_relaxed));
    }

public:
    static std::optional<Sound> open(Shared &shared) {
        if (!shared.period_ms) return {};
        for (Stream &stream : shared.streams) {
            uint32_t state = kFree;
            if (!stream.state.compare_exchange_strong(state, kPaused)) continue;
            Sound sound(&stream);
            sound.clear();
            return sound;
        }
        return {};
    }
    void close() { stream->state = kFree; }
    void play(bool playing) { stream->state = playing ? kPlaying : kPaused; }
    void clear() { stream->dropped.store(stream->written.load(std::memory_order_relaxed), std::memory_order_release); }
    uint32_t queued() const { return uint32_t(stream->written.load(std::memory_order_relaxed) - taken()); }
    // Drops what does not fit.
    void put(const int16_t *samples, uint32_t frames) {
        const uint64_t at = stream->written.load(std::memory_order_relaxed);
        frames = std::min(frames, kRingFrames - queued());
        for (uint32_t done = 0; done < frames;) {
            const uint32_t from = uint32_t(at + done) % kRingFrames, count = std::min(frames - done, kRingFrames - from);
            memcpy(stream->samples + from * 2, samples + done * 2, count * 2 * sizeof(int16_t));
            done += count;
        }
        stream->written.store(at + frames, std::memory_order_release);
    }
};

// The window's end of all streams.
class Mixer {
    Shared &shared;
    uint64_t places[kStreams] = {};

public:
    explicit Mixer(Shared &shared) : shared(shared) {}
    static constexpr uint32_t kMost = 1024;
    // Adds up to kMost frames of each stream that plays. Returns how many the longest had.
    uint32_t mix(int16_t *out, uint32_t frames) {
        frames = std::min(frames, kMost);
        int32_t sum[kMost * 2] = {};
        uint32_t longest = 0;
        for (uint32_t n = 0; n < kStreams; n++) {
            Stream &stream = shared.streams[n];
            uint64_t &place = places[n];
            // In this order, so that a clear in between is not taken for sound that is yet to come.
            const uint64_t dropped = stream.dropped.load(std::memory_order_acquire);
            const uint64_t written = stream.written.load(std::memory_order_acquire);
            place = std::max(place, dropped);
            // Only a title that breaks the rules is further ahead than the ring is long, or behind.
            if (written - place > kRingFrames) place = written;
            if (stream.state.load(std::memory_order_acquire) == kPlaying) {
                const uint32_t count = uint32_t(std::min<uint64_t>(written - place, frames));
                for (uint32_t i = 0; i < count; i++)
                    for (uint32_t channel = 0; channel < 2; channel++)
                        sum[i * 2 + channel] += stream.samples[uint32_t(place + i) % kRingFrames * 2 + channel];
                place += count;
                longest = std::max(longest, count);
            }
            stream.read.store(place, std::memory_order_release);
        }
        for (uint32_t i = 0; i < longest * 2; i++) out[i] = int16_t(std::clamp(sum[i], -32768, 32767));
        return longest;
    }
};

// Whether the window's process owns the devices. Elsewhere a title's process opens them itself.
#ifdef __linux__
inline constexpr bool kWindowOwnsDevices = true;
#else
inline constexpr bool kWindowOwnsDevices = false;
#endif

// The window's side, for one title's process.
class Window {
    int descriptor = -1;
    Shared *shared = nullptr;
    std::unique_ptr<Mixer> mixer;
    SDL_AudioStream *stream = nullptr;
    Window() = default;

public:
    // Plays on the device whose name contains `device`, or the default one for an empty name. Null if it
    // fails, and where the window does not own the devices.
    static std::unique_ptr<Window> open(const char *device);
    ~Window();
    Window(const Window &) = delete;
    Window &operator=(const Window &) = delete;
    // To be inherited by the title's process under this number, which kVariable names there.
    int file() const { return descriptor; }
    Shared &memory() { return *shared; }
};
// The title's connection to its window, made before the title's process is locked, or -1.
inline int window = -1;
inline constexpr const char *kVariable = "CAFE_UI_SHARED";

} // namespace title_link
