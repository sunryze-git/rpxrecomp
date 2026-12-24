// host_workers::Pool: every item runs once, chunks see the caller's rounding and flush-to-zero modes,
// a chunk's exception reaches the caller, and several callers can share the pool.
#include "host_workers.h"
#include <cassert>
#include <cfenv>
#include <cstdio>
#include <stdexcept>
#include <xmmintrin.h>

namespace {

// Depends on the rounding mode, and on flush-to-zero for the underflowing product.
float probe(size_t i) {
    volatile float third = 1.0f / float(3 + i % 7), tiny = 1e-30f;
    return third + tiny * tiny;
}

void check_modes(host_workers::Pool &pool, int rounding, unsigned flush) {
    std::fesetround(rounding);
    _MM_SET_FLUSH_ZERO_MODE(flush);
    std::vector<float> expected(4096), got(4096);
    for (size_t i = 0; i < expected.size(); ++i) expected[i] = probe(i);
    pool.parallel_for(got.size(), 64, [&](size_t first, size_t end) {
        for (size_t i = first; i < end; ++i) got[i] = probe(i);
    });
    assert(got == expected);
    std::fesetround(FE_TONEAREST);
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_OFF);
}

} // namespace

// The fastest cores keep near equals together, and equal cores leave the scheduler free.
void check_cores() {
    using host_cores::Core;
    const Core mixed[] = {{0, 216}, {1, 216}, {2, 855}, {3, 803}, {4, 1024}};
    assert(host_cores::fastest(mixed) == std::vector{4});
    const Core close[] = {{0, 500}, {2, 1024}, {3, 990}};
    assert((host_cores::fastest(close) == std::vector{2, 3}));
    const Core equal[] = {{0, 1024}, {1, 1000}};
    assert(host_cores::fastest(equal).empty());
    assert(host_cores::fastest({}).empty());

    // Only cores under half the speed of the fastest are dropped, and only while enough are left.
    assert((host_cores::without_slow(mixed, 3) == std::vector{2, 3, 4}));
    assert(host_cores::without_slow(mixed, 4).empty());
    assert((host_cores::without_slow(close, 2) == std::vector{2, 3}));
    const Core near[] = {{0, 600}, {1, 1024}};
    assert(host_cores::without_slow(near, 1).empty());
    assert(host_cores::without_slow({}, 0).empty());
}

int main() {
    check_cores();
    host_workers::Pool pool(4);

    std::vector<std::atomic<int>> seen(10007);
    pool.parallel_for(seen.size(), 100, [&](size_t first, size_t end) {
        for (size_t i = first; i < end; ++i) seen[i].fetch_add(1);
    });
    for (auto &count : seen) assert(count == 1);

    check_modes(pool, FE_UPWARD, _MM_FLUSH_ZERO_ON);
    check_modes(pool, FE_DOWNWARD, _MM_FLUSH_ZERO_OFF);
    check_modes(pool, FE_TOWARDZERO, _MM_FLUSH_ZERO_ON);

    bool thrown = false;
    try {
        pool.parallel_for(1000, 10, [](size_t first, size_t) {
            if (first == 500) throw std::runtime_error("chunk");
        });
    } catch (const std::runtime_error &) {
        thrown = true;
    }
    assert(thrown);

    std::vector<std::thread> callers;
    std::atomic<size_t> total{};
    for (int c = 0; c < 4; ++c)
        callers.emplace_back([&] {
            for (int round = 0; round < 50; ++round)
                pool.parallel_for(256, 8, [&](size_t first, size_t end) { total += end - first; });
        });
    for (auto &caller : callers) caller.join();
    assert(total == 4 * 50 * 256);

    host_workers::Pool serial(0);
    size_t calls = 0;
    serial.parallel_for(100, 10, [&](size_t first, size_t end) { calls += first == 0 && end == 100; });
    assert(calls == 1);
    std::puts("host_workers_test: ok");
}
