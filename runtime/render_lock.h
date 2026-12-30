#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>

namespace gx2 {

// The renderer's recursive lock. A thread that holds it takes it again with a compare and an increment, which matters
// because every draw of a display list does.
class RenderLock {
    std::mutex mutex;
    // Only the holder ever stores its own tag, so a thread that reads its tag here holds the mutex.
    std::atomic<const void *> owner{};
    uint32_t depth{};
    static const void *thread_tag() {
        static thread_local const char tag{};
        return &tag;
    }
    bool enter_again() {
        if (owner.load(std::memory_order_relaxed) != thread_tag()) return false;
        ++depth;
        return true;
    }
    void enter() {
        owner.store(thread_tag(), std::memory_order_relaxed);
        depth = 1;
    }

public:
    RenderLock() = default;
    RenderLock(const RenderLock &) = delete;
    RenderLock &operator=(const RenderLock &) = delete;
    void lock() {
        if (enter_again()) return;
        mutex.lock();
        enter();
    }
    bool try_lock() {
        if (enter_again()) return true;
        if (!mutex.try_lock()) return false;
        enter();
        return true;
    }
    void unlock() {
        if (--depth) return;
        owner.store(nullptr, std::memory_order_relaxed);
        mutex.unlock();
    }
};

} // namespace gx2
