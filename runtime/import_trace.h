#pragma once
#include "recomp_abi.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <thread>

class ImportTrace {
    using Clock = std::chrono::steady_clock;
    struct Event {
        std::atomic<bool> ready{false};
        Clock::time_point time;
        const RecompImport *import; // Bundle tables stay loaded until exit.
        uint32_t frame, thread, lr, args[4];
        bool returning, stub;
    };

    const std::filesystem::path directory;
    const size_t capacity, file_limit;
    const Clock::time_point start = Clock::now();
    std::unique_ptr<Event[]> events;
    // Close reservations and snapshot the final position in one atomic operation.
    static constexpr uint64_t closed = uint64_t{1} << 63;
    alignas(64) std::atomic<uint64_t> head{0};
    alignas(64) std::atomic<uint64_t> tail{0};
    std::atomic<uint64_t> dropped{0};
    std::thread writer;

    void run() {
        FILE *file = nullptr;
        size_t bytes = 0;
        unsigned part = 0;
        for (;;) {
            auto pos = tail.load(std::memory_order_relaxed);
            const auto state = head.load(std::memory_order_acquire);
            const auto end = state & ~closed;
            const auto lost = dropped.exchange(0);
            if (!lost && pos == end && (state & closed)) {
                if (file && fclose(file)) break;
                return;
            }
            if (!lost && (pos == end || !events[pos % capacity].ready.load(std::memory_order_acquire))) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            if (!file || bytes >= file_limit) {
                if (file && fclose(file)) break;
                file = fopen((directory / (part++ % 2 ? "1.log" : "0.log")).string().c_str(), "wb");
                if (!file) break;
                bytes = 0;
            }
            if (lost) bytes += fprintf(file, "# dropped %llu events\n", (unsigned long long)lost);
            while (pos != end) {
                Event &e = events[pos % capacity];
                if (!e.ready.load(std::memory_order_acquire)) break;
                auto us = std::chrono::duration_cast<std::chrono::microseconds>(e.time - start).count();
                bytes += fprintf(file, "%lld f=%u t=%u %s%s::%s", (long long)us, e.frame, e.thread,
                                 e.stub ? "unimplemented " : "", e.import->lib, e.import->name);
                if (e.returning)
                    bytes += fprintf(file, " -> %08X\n", e.args[0]);
                else
                    bytes += fprintf(file, "(%08X, %08X, %08X, %08X) lr=%08X\n",
                                     e.args[0], e.args[1], e.args[2], e.args[3], e.lr);
                e.ready.store(false, std::memory_order_relaxed);
                ++pos;
                if (!(pos % 1024)) tail.store(pos, std::memory_order_release);
                if (bytes >= file_limit) break;
            }
            tail.store(pos, std::memory_order_release);
            if (fflush(file) || ferror(file)) {
                fclose(file);
                break;
            }
        }
        head.fetch_or(closed);
        fprintf(stderr, "Cannot write import trace to %s\n", directory.string().c_str());
    }

public:
    explicit ImportTrace(const char *path, size_t capacity = 524288, size_t limit = 128 * 1024 * 1024)
        : directory(path), capacity(capacity), file_limit(limit), events(new Event[capacity]) {
        writer = std::thread(&ImportTrace::run, this);
    }

    ~ImportTrace() {
        if (writer.joinable()) stop();
    }

    bool record(const RecompImport &import, const PPCContext &c, uint32_t frame, bool returning, bool stub = false) {
        static std::atomic<uint32_t> next_thread{0};
        static thread_local const uint32_t thread = ++next_thread;
        // Reserve a slot without waiting for the writer. Publish only after copying the guest state.
        auto pos = head.load(std::memory_order_relaxed);
        do {
            if (pos & closed) return false;
            if (pos - tail.load(std::memory_order_acquire) >= capacity) {
                dropped.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        } while (!head.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed));
        Event &e = events[pos % capacity];
        e.time = Clock::now();
        e.import = &import;
        e.frame = frame;
        e.thread = thread;
        e.lr = c.lr;
        for (int i = 0; i < 4; ++i) e.args[i] = c.r[3 + i];
        e.returning = returning;
        e.stub = stub;
        e.ready.store(true, std::memory_order_release);
        return true;
    }

    void stop() {
        head.fetch_or(closed);
        writer.join();
    }
};
