// gx2::hash_bytes: the AVX2 kernel returns the value of its scalar emulation for every length and
// alignment, and the hash still notices a flipped bit, reordered blocks, a new seed and a new length.
#include "gx2_texture_tracker.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <random>
#include <set>
#include <sys/mman.h>
#include <tuple>
#include <unistd.h>

namespace {

// The AVX2 kernel exists only where the header builds it.
bool avx2_available() {
#if defined(__x86_64__) && defined(__GNUC__)
    return gx2::hash_impl::has_avx2();
#else
    return false;
#endif
}

uint64_t avx2_hash(const uint8_t *data, uint32_t size, uint64_t seed) {
#if defined(__x86_64__) && defined(__GNUC__)
    return gx2::hash_impl::hash_stripes_avx2(data,size,seed);
#else
    (void)data, (void)size, (void)seed;
    abort();
#endif
}

uint64_t reference(const uint8_t *data, uint32_t size, uint64_t seed) {
    return size < 64 ? gx2::hash_impl::hash_small(data,size,seed) : gx2::hash_impl::hash_stripes_scalar(data,size,seed);
}

// hash_bytes, checked against the scalar emulation.
uint64_t hash(const uint8_t *data, uint32_t size, uint64_t seed = 0) {
    const auto value = gx2::hash_bytes(data,size,seed);
    assert(value == reference(data,size,seed));
    return value;
}

void check_sizes(const std::vector<uint8_t> &buffer, uint32_t first, uint32_t last, uint32_t step, bool avx2) {
    for (const uint64_t seed : {uint64_t{0},uint64_t{0x123456789abcdefull}})
        for (uint32_t offset = 0; offset < 8; ++offset)
            for (uint32_t size = first; size <= last; size += step) {
                const auto *data = buffer.data()+offset;
                const auto expected = reference(data,size,seed);
                assert(gx2::hash_bytes(data,size,seed) == expected);
                if (avx2 && size >= 64) assert(avx2_hash(data,size,seed) == expected);
            }
}

}

// The loop counter must not wrap on the last stripe of the largest size.
void check_maximum_size(bool avx2) {
    constexpr uint32_t size = UINT32_MAX;
    void *map = mmap(nullptr,size_t{1} << 32,PROT_READ,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE,-1,0);
    if (map == MAP_FAILED) return;
    const auto *data = static_cast<const uint8_t *>(map);
    const auto expected = gx2::hash_impl::hash_stripes_scalar(data,size,0);
    assert(gx2::hash_bytes(data,size) == expected);
    if (avx2) assert(avx2_hash(data,size,0) == expected);
    munmap(map,size_t{1} << 32);
}

int main() {
    alarm(60);
    std::mt19937_64 rng(7);
    std::vector<uint8_t> buffer((4u << 20)+16);
    for (auto &byte : buffer) byte = uint8_t(rng());
    const bool avx2 = avx2_available();
    std::printf("hash_test: AVX2 kernel %s\n",avx2 ? "compared" : "unavailable, scalar only");

    check_sizes(buffer,0,4200,1,avx2);
    check_sizes(buffer,1u << 20,(1u << 20)+130,1,avx2);
    check_sizes(buffer,3686400,3686400,1,avx2);
    // Hashes from 2 MiB on are summed in runs on host workers.
    check_sizes(buffer,(2u << 20)-64,(2u << 20)+70,1,avx2);
    check_sizes(buffer,4u << 20,4u << 20,1,avx2);

    check_maximum_size(avx2);

    // Every bit of a block-sized and an odd-sized buffer takes part.
    for (const uint32_t size : {64u,100u,4096u}) {
        std::vector<uint8_t> data(buffer.begin(),buffer.begin()+size);
        const auto original = hash(data.data(),size);
        for (uint32_t bit = 0; bit < size*8; ++bit) {
            data[bit/8] ^= uint8_t(1u << (bit%8));
            assert(hash(data.data(),size) != original);
            data[bit/8] ^= uint8_t(1u << (bit%8));
        }
    }

    // Reordered data differs: whole blocks, and words within a block.
    std::vector<uint8_t> data(buffer.begin(),buffer.begin()+4096);
    const auto original = hash(data.data(),4096);
    for (const auto [a,b,length] : {std::tuple{0u,64u,64u},{128u,3968u,64u},{0u,8u,8u},{0u,16u,8u},{8u,24u,8u},{0u,32u,32u}}) {
        auto swapped = data;
        std::swap_ranges(swapped.begin()+a,swapped.begin()+a+length,swapped.begin()+b);
        assert(hash(swapped.data(),4096) != original);
    }

    assert(hash(data.data(),4096,1) != original);
    assert(hash(data.data(),100,1) != hash(data.data(),100));
    assert(hash(data.data(),16,1) != hash(data.data(),16));

    // The length is part of the hash.
    std::vector<uint8_t> zeros(1024);
    std::set<uint64_t> seen;
    for (uint32_t size = 0; size <= zeros.size(); ++size) assert(seen.insert(hash(zeros.data(),size)).second);
    std::puts("hash_test: ok");
}
