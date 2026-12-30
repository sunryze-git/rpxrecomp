#pragma once
#include "recomp_abi.h"
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <zlib.h>

class ImportTrace {
public:
    struct Frame {
        uint32_t frame, draws;
        uint64_t interval, cpu, draw, wait, readback, submits, upload, download, stages, pipelines, deferred,
            shader_wait, gpu_batches;
        double gpu_ms;
        bool after_pause;
        uint64_t submit, flush, cached, invalidates, invalidate, hashed, requested, scans, watched, baseline;
    };

private:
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
    std::atomic<uint64_t> empty_polls{}, yields{};
    struct Sample {
        Frame frame;
        long long us;
        uint64_t polls, yields, lost, missed;
    };
    static constexpr size_t sample_capacity = 4096;
    std::mutex sample_lock;
    std::vector<Sample> samples;
    uint64_t missed_frames{};
    std::thread writer;

    long long elapsed(Clock::time_point time) const {
        return std::chrono::duration_cast<std::chrono::microseconds>(time - start).count();
    }

    bool write_frames(FILE *&out, std::vector<Sample> &batch) {
        {
            std::lock_guard guard(sample_lock);
            if (samples.empty()) return true;
            batch.swap(samples);
        }
        if (!out) {
            out = fopen((directory / "frames.csv").string().c_str(), "wb");
            if (!out) return false;
            fputs(
                "us,frame,interval_ns,cpu_ns,draw_ns,wait_ns,readback_ns,draws,submits,upload_bytes,"
                "readback_bytes,stages,pipelines,deferred,shader_wait_ns,gpu_batches,gpu_ms,after_pause,"
                "empty_polls,yields,dropped_events,missed_frames,submit_ns,flush_ns,cached_pipelines,"
                "invalidates,invalidate_ns,hashed_bytes,invalidate_bytes,invalidate_scans,watch_bytes,baseline_bytes\n",
                out);
        }
        for (const auto &s : batch) {
            const auto &f = s.frame;
            fprintf(out,
                    "%lld,%u,%llu,%llu,%llu,%llu,%llu,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
                    "%.6f,%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
                    s.us, f.frame, (unsigned long long)f.interval, (unsigned long long)f.cpu,
                    (unsigned long long)f.draw, (unsigned long long)f.wait, (unsigned long long)f.readback, f.draws,
                    (unsigned long long)f.submits, (unsigned long long)f.upload, (unsigned long long)f.download,
                    (unsigned long long)f.stages, (unsigned long long)f.pipelines, (unsigned long long)f.deferred,
                    (unsigned long long)f.shader_wait, (unsigned long long)f.gpu_batches, f.gpu_ms, f.after_pause,
                    (unsigned long long)s.polls, (unsigned long long)s.yields, (unsigned long long)s.lost,
                    (unsigned long long)s.missed, (unsigned long long)f.submit, (unsigned long long)f.flush,
                    (unsigned long long)f.cached, (unsigned long long)f.invalidates, (unsigned long long)f.invalidate,
                    (unsigned long long)f.hashed, (unsigned long long)f.requested, (unsigned long long)f.scans,
                    (unsigned long long)f.watched, (unsigned long long)f.baseline);
        }
        batch.clear();
        return !fflush(out) && !ferror(out);
    }

    void append(std::string &out, const Event &e) const {
        auto decimal = [&](auto value) {
            char buf[24];
            out.append(buf, std::to_chars(buf, buf + sizeof(buf), value).ptr);
        };
        auto hex = [&](uint32_t value) {
            char buf[8];
            for (int i = 7; i >= 0; --i, value >>= 4) buf[i] = "0123456789ABCDEF"[value & 15];
            out.append(buf, 8);
        };
        decimal(elapsed(e.time));
        out += " f=";
        decimal(e.frame);
        out += " t=";
        decimal(e.thread);
        out += e.stub ? " unimplemented " : " ";
        out += e.import->lib;
        out += "::";
        out += e.import->name;
        if (e.returning) {
            out += " -> ";
            hex(e.args[0]);
        } else {
            for (int i = 0; i < 4; ++i) {
                out += i ? ", " : "(";
                hex(e.args[i]);
            }
            out += ") lr=";
            hex(e.lr);
        }
        out += '\n';
    }

    // Each batch is an independent gzip member. The writer commits them in reservation order.
    struct Batch {
        enum State { idle, working, done, stop };
        std::atomic<State> state{idle};
        uint64_t begin{}, end{}, lost{};
        std::string compressed;
        std::thread worker;

        void set(State next) {
            state.store(next);
            state.notify_one();
        }

        void run(ImportTrace &trace) {
            std::string text;
            z_stream stream{};
            const bool initialized = deflateInit2(&stream, 1, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) == Z_OK;
            for (;;) {
                auto current = state.load();
                if (current == stop) break;
                if (current != working) {
                    state.wait(current);
                    continue;
                }
                text.clear();
                if (lost) text = "# dropped " + std::to_string(lost) + " events\n";
                for (auto i = begin; i != end; ++i) {
                    Event &e = trace.events[i % trace.capacity];
                    trace.append(text, e);
                    e.ready.store(false, std::memory_order_relaxed);
                }
                compressed.clear();
                if (initialized && deflateReset(&stream) == Z_OK) {
                    compressed.resize(deflateBound(&stream, text.size()));
                    stream.next_in = reinterpret_cast<Bytef *>(text.data());
                    stream.avail_in = text.size();
                    stream.next_out = reinterpret_cast<Bytef *>(compressed.data());
                    stream.avail_out = compressed.size();
                    if (deflate(&stream, Z_FINISH) == Z_STREAM_END) compressed.resize(stream.total_out);
                    else compressed.clear();
                }
                set(done);
            }
            if (initialized) deflateEnd(&stream);
        }

        ~Batch() {
            if (worker.joinable()) {
                state.wait(working);
                set(stop);
                worker.join();
            }
        }
    };

    bool drain(FILE *&file, FILE *&frames) {
        std::vector<Sample> samples_out;
        samples_out.reserve(sample_capacity);
        const size_t count = std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u);
        auto batches = std::make_unique<Batch[]>(count);
        for (size_t i = 0; i < count; ++i) batches[i].worker = std::thread(&Batch::run, &batches[i], std::ref(*this));
        unsigned part = 0;
        size_t bytes = 0, sent = 0, saved = 0;
        uint64_t reported = 0, pos = 0;
        for (;;) {
            const auto state = head.load(std::memory_order_acquire);
            const auto end = state & ~closed;
            if (!write_frames(frames, samples_out)) return false;
            const auto total = dropped.load(std::memory_order_relaxed);
            if (sent - saved < count && (total != reported || pos != end)) {
                Batch &batch = batches[sent % count];
                batch.begin = pos;
                const auto limit = std::min<uint64_t>(end, pos + std::min<size_t>(8192, file_limit));
                while (pos != limit && events[pos % capacity].ready.load(std::memory_order_acquire)) ++pos;
                if (pos != batch.begin || total != reported) {
                    batch.end = pos;
                    batch.lost = total - reported;
                    reported = total;
                    batch.set(Batch::working);
                    ++sent;
                    continue;
                }
            }
            if (sent == saved) {
                if (pos == end && (state & closed)) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            Batch &batch = batches[saved % count];
            batch.state.wait(Batch::working);
            if (batch.compressed.empty()) return false;
            tail.store(batch.end, std::memory_order_release);
            if (!file || bytes >= file_limit) {
                if (file && fclose(file)) {
                    file = nullptr;
                    return false;
                }
                file = fopen((directory / (part++ % 2 ? "1.log.gz" : "0.log.gz")).string().c_str(), "wb");
                if (!file) return false;
                bytes = 0;
            }
            const size_t size = batch.compressed.size();
            if (fwrite(batch.compressed.data(), 1, size, file) != size || fflush(file)) return false;
            bytes += size;
            ++saved;
        }
    }

    void run() {
        FILE *file = nullptr, *frames = nullptr;
        bool ok = drain(file, frames);
        head.fetch_or(closed);
        if (file && fclose(file)) ok = false;
        if (frames && fclose(frames)) ok = false;
        if (!ok) fprintf(stderr, "Cannot write import trace to %s\n", directory.string().c_str());
    }

public:
    explicit ImportTrace(const char *path, size_t capacity = 524288, size_t limit = 128 * 1024 * 1024)
        : directory(path), capacity(capacity), file_limit(limit), events(new Event[capacity]) {
        samples.reserve(sample_capacity);
        writer = std::thread(&ImportTrace::run, this);
    }

    ~ImportTrace() {
        if (writer.joinable()) stop();
    }

    void frame(const Frame &f) {
        std::lock_guard guard(sample_lock);
        if (head.load(std::memory_order_relaxed) & closed) return;
        if (samples.size() >= sample_capacity) {
            ++missed_frames;
            return;
        }
        samples.push_back({f, elapsed(Clock::now()), empty_polls.exchange(0), yields.exchange(0),
                           dropped.load(std::memory_order_relaxed), missed_frames});
    }

    // Keep the first sample per site and frame. A successful poll always gets a call and return.
    bool root_poll(const RecompImport &import, PPCContext *c, uint32_t frame, ppc_func_t *fn) {
        struct Site {
            const RecompImport *import;
            uint32_t frame, lr, queue;
        };
        static thread_local Site receive{}, yield{};
        if (strcmp(import.lib, "coreinit")) return false;
        bool poll = !strcmp(import.name, "OSReceiveMessage") && !(c->r[5] & 1);
        if (!poll && strcmp(import.name, "OSYieldThread")) return false;
        Site &last = poll ? receive : yield;
        const uint32_t queue = poll ? c->r[3] : 0;
        if (last.import != &import || last.frame != frame || last.lr != c->lr || last.queue != queue) {
            last = {&import, frame, c->lr, queue};
            return false;
        }
        if (!poll) {
            fn(c);
            yields.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        PPCContext before;
        before.lr = c->lr;
        memcpy(before.r + 3, c->r + 3, 4 * sizeof(uint32_t));
        fn(c);
        if (c->r[3]) {
            record(import, before, frame, false);
            record(import, *c, frame, true);
        } else {
            empty_polls.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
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

inline ImportTrace *g_import_trace;
