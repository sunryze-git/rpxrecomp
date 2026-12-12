#pragma once
// A small pool of host threads that helps one caller split a loop. The caller runs chunks too, so a
// loop finishes even when every worker is busy with another caller's loop. Chunks run in the caller's
// floating-point environment, since guest threads set their own rounding and flush-to-zero modes.
#include <algorithm>
#include <atomic>
#include <cfenv>
#include <charconv>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace host_workers {

class Pool {
    struct Job {
        const std::function<void(size_t, size_t)> &body;
        const size_t count, grain, chunks;
        std::atomic<size_t> next{}, done{};
        std::mutex lock;
        std::condition_variable finished;
        std::exception_ptr error;
        std::fenv_t environment;
        Job(const std::function<void(size_t, size_t)> &body, size_t count, size_t grain)
            : body(body), count(count), grain(grain), chunks((count + grain - 1) / grain) {
            std::fegetenv(&environment);
        }
        // Runs one unclaimed chunk. Returns false once all chunks are claimed.
        bool run_one() {
            const size_t chunk = next.fetch_add(1, std::memory_order_relaxed);
            if (chunk >= chunks) return false;
            try {
                body(chunk * grain, std::min(count, (chunk + 1) * grain));
            } catch (...) {
                std::lock_guard guard(lock);
                if (!error) error = std::current_exception();
            }
            if (done.fetch_add(1, std::memory_order_acq_rel) + 1 == chunks) {
                std::lock_guard guard(lock);
                finished.notify_all();
            }
            return true;
        }
    };
    std::mutex lock;
    std::condition_variable ready;
    std::deque<std::shared_ptr<Job>> jobs;
    std::vector<std::thread> threads;
    bool stopping{};

    void work() {
        std::unique_lock guard(lock);
        for (;;) {
            ready.wait(guard, [&] { return stopping || !jobs.empty(); });
            if (stopping) return;
            auto job = jobs.front();
            guard.unlock();
            std::fenv_t own;
            std::fegetenv(&own);
            std::fesetenv(&job->environment);
            while (job->run_one()) {}
            std::fesetenv(&own);
            guard.lock();
            if (!jobs.empty() && jobs.front() == job) jobs.pop_front();
        }
    }

public:
    explicit Pool(unsigned count) {
        threads.reserve(count);
        for (unsigned i = 0; i < count; ++i) threads.emplace_back([this] { work(); });
    }
    ~Pool() {
        {
            std::lock_guard guard(lock);
            stopping = true;
        }
        ready.notify_all();
        for (auto &thread : threads) thread.join();
    }
    Pool(const Pool &) = delete;
    Pool &operator=(const Pool &) = delete;

    unsigned size() const { return unsigned(threads.size()); }

    // Calls body(begin, end) over [0, count) in chunks of grain items, then returns once all ran.
    // The first exception a chunk throws is rethrown after the others finish.
    void parallel_for(size_t count, size_t grain, const std::function<void(size_t, size_t)> &body) {
        grain = std::max<size_t>(grain, 1);
        if (threads.empty() || count <= grain) {
            if (count) body(0, count);
            return;
        }
        auto job = std::make_shared<Job>(body, count, grain);
        {
            std::lock_guard guard(lock);
            jobs.push_back(job);
        }
        if (job->chunks > 2) ready.notify_all();
        else ready.notify_one();
        while (job->run_one()) {}
        {
            std::lock_guard guard(lock);
            if (auto it = std::find(jobs.begin(), jobs.end(), job); it != jobs.end()) jobs.erase(it);
        }
        std::unique_lock guard(job->lock);
        job->finished.wait(guard, [&] { return job->done.load(std::memory_order_acquire) == job->chunks; });
        if (job->error) std::rethrow_exception(job->error);
    }
};

// RECOMP_HOST_WORKERS sets the worker count; 0 runs every loop on its caller.
inline unsigned default_workers() {
    if (const char *value = std::getenv("RECOMP_HOST_WORKERS"); value && *value) {
        unsigned count = 0;
        const char *end = value + std::strlen(value);
        if (auto [ptr, ec] = std::from_chars(value, end, count); ec == std::errc{} && ptr == end)
            return std::min(count, 16u);
    }
    return std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u);
}

// Never destroyed: guest threads can still detile or hash while exit() runs static destructors.
inline Pool &shared() {
    static Pool &pool = *new Pool(default_workers());
    return pool;
}

} // namespace host_workers
