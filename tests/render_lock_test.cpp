// The renderer's recursive lock: re-entry on the holding thread, exclusion of the others.
#include "render_lock.h"
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>

namespace {

bool free_for_others(gx2::RenderLock &lock) {
    bool taken = false;
    std::thread([&] {
        taken = lock.try_lock();
        if (taken) lock.unlock();
    }).join();
    return taken;
}

void reentry() {
    gx2::RenderLock lock;
    lock.lock();
    assert(lock.try_lock());
    lock.lock();
    for (unsigned held = 3; held; --held) {
        assert(!free_for_others(lock));
        lock.unlock();
    }
    assert(free_for_others(lock));
    // Another lock on the same thread is not held.
    gx2::RenderLock other;
    std::lock_guard guard(lock);
    assert(free_for_others(other));
}

void exclusion() {
    constexpr unsigned threads = 4, rounds = 20000;
    gx2::RenderLock lock;
    // Not atomic, so a thread sanitizer build reports any overlap.
    unsigned count = 0;
    std::vector<std::thread> workers;
    for (unsigned n = 0; n < threads; ++n)
        workers.emplace_back([&, n] {
            for (unsigned i = 0; i < rounds; ++i) {
                if (n & 1) lock.lock();
                else
                    while (!lock.try_lock()) std::this_thread::yield();
                const unsigned before = count;
                {
                    std::lock_guard again(lock);
                    ++count;
                }
                // Still held after the inner unlock.
                assert(count == before + 1);
                lock.unlock();
            }
        });
    for (auto &worker : workers) worker.join();
    assert(count == threads * rounds);
}

} // namespace

int main() {
    reentry();
    exclusion();
    std::puts("render_lock_test: ok");
}
