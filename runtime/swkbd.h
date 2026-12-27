// The window queues Unicode characters for the foreground process. The guest thread applies them in SwkbdCalc.
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>

struct Process;

namespace swkbd {

class Input {
    inline static std::atomic<uint64_t> next{1};
    std::mutex lock;
    std::atomic<uint64_t> form{0};
    std::u32string pending;

public:
    uint64_t id() const { return form.load(); }

    void open() {
        std::lock_guard guard(lock);
        pending.clear();
        form = next++;
    }
    void close() {
        std::lock_guard guard(lock);
        form = 0;
        pending.clear();
    }
    void post(uint64_t id, char32_t key) {
        std::lock_guard guard(lock);
        if (id && id == form && pending.size() < 4096) pending.push_back(key);
    }
    bool has_keys() {
        std::lock_guard guard(lock);
        return !pending.empty();
    }
    std::u32string take() {
        std::lock_guard guard(lock);
        return std::exchange(pending, {});
    }
};

void bind(Process &process);

} // namespace swkbd
