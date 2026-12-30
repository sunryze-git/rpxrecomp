#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace gx2 {

// Chunks never move. Only the current chunk's cursor is live, so reset need not visit them.
class FrameArena {
    struct Chunk {
        std::unique_ptr<std::byte[]> data;
        size_t size, used{};
    };
    std::vector<Chunk> chunks;
    size_t current{};
    void grow(size_t size) { chunks.push_back({std::make_unique_for_overwrite<std::byte[]>(size), size}); }

public:
    explicit FrameArena(size_t bytes = 4096) { grow(bytes); }
    void reset() noexcept { current = 0; }

    template<typename T>
    T *alloc(size_t count = 1) {
        static_assert(std::is_trivially_destructible_v<T>);
        if (!count) return nullptr;
        if (count > (size_t(-1) - alignof(T) + 1) / sizeof(T)) throw std::bad_array_new_length();
        const size_t bytes = count * sizeof(T);
        for (;;) {
            if (!current) {
                current = 1;
                chunks[0].used = 0;
            }
            auto &chunk = chunks[current - 1];
            void *p = chunk.data.get() + chunk.used;
            size_t space = chunk.size - chunk.used;
            if (std::align(alignof(T), bytes, p, space)) {
                chunk.used = chunk.size - space + bytes;
                auto *typed = static_cast<T *>(p);
                std::uninitialized_value_construct_n(typed, count);
                return typed;
            }
            if (current == chunks.size()) grow(std::max(chunk.size, bytes + alignof(T) - 1));
            chunks[current++].used = 0;
        }
    }
    template<typename T>
    std::span<T> span(size_t count) {
        return {alloc<T>(count), count};
    }
};

// Contiguous storage for small, copyable range lists. Keep spill capacity after clearing.
template<typename T, size_t N>
class SmallVector {
    static_assert(N && std::is_trivially_destructible_v<T>);
    std::array<T, N> local{};
    size_t count{};
    std::vector<T> spill;

public:
    size_t size() const { return spill.empty() ? count : spill.size(); }
    bool empty() const { return !size(); }
    T *begin() { return spill.empty() ? local.data() : spill.data(); }
    const T *begin() const { return spill.empty() ? local.data() : spill.data(); }
    T *end() { return begin() + size(); }
    const T *end() const { return begin() + size(); }
    T &operator[](size_t i) { return begin()[i]; }
    const T &operator[](size_t i) const { return begin()[i]; }
    T &back() { return end()[-1]; }
    void clear() {
        count = 0;
        spill.clear();
    }
    T *erase(T *first, T *last) {
        if (first == last) return first;
        const auto index = first - begin();
        if (!spill.empty()) spill.erase(spill.begin() + index, spill.begin() + (last - begin()));
        else {
            std::move(last, end(), first);
            count -= last - first;
        }
        return begin() + index;
    }
    T *erase(T *pos) { return erase(pos, pos + 1); }
    void insert(T *pos, T value) {
        if (spill.empty() && count < N) {
            std::move_backward(pos, end(), end() + 1);
            *pos = std::move(value);
            ++count;
            return;
        }
        const auto index = pos - begin();
        if (spill.empty()) {
            spill.reserve(2 * N);
            spill.assign(local.begin(), local.end());
            count = 0;
        }
        spill.insert(spill.begin() + index, std::move(value));
    }
    template<typename... Args>
    void emplace_back(Args &&...args) {
        insert(end(), T(std::forward<Args>(args)...));
    }
};

}
