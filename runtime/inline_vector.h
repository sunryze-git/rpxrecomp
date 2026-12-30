// A vector that holds its first N elements in place, so a short one allocates nothing. One that was
// moved from may only be assigned to or destroyed.
#pragma once
#include <cstddef>
#include <initializer_list>
#include <vector>

template<class T, size_t N>
class InlineVector {
    size_t size_ = 0;
    T inline_[N]{};
    std::vector<T> all_; // once there are more than N

public:
    InlineVector() = default;
    InlineVector(std::initializer_list<T> items) {
        for (const T &item : items) push_back(item);
    }
    void push_back(const T &item) {
        if (size_ < N) {
            inline_[size_] = item;
        } else {
            if (size_ == N) {
                all_.reserve(2 * N);
                all_.assign(inline_, inline_ + N);
            }
            all_.push_back(item);
        }
        size_++;
    }
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    const T *data() const { return size_ > N ? all_.data() : inline_; }
    const T *begin() const { return data(); }
    const T *end() const { return data() + size_; }
    const T &operator[](size_t i) const { return data()[i]; }
    const T &back() const { return data()[size_ - 1]; }
};
