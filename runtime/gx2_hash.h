#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gx2 {

// In-process fingerprints only. The driver cache needs a single-threaded hash during shutdown.
// Four independent lanes keep the multiplies from waiting on each other.
inline uint64_t hash_words(const uint8_t *data, size_t size, uint64_t seed = 0) {
    auto mix = [](uint64_t hash, uint64_t word) {
        hash = (hash ^ word) * 0xFF51AFD7ED558CCDull;
        return hash ^ (hash >> 29);
    };
    uint64_t a = 0x9E3779B97F4A7C15ull, b = 0xC2B2AE3D27D4EB4Full, c = 0x165667B19E3779F9ull, d = 0x27D4EB2F165667C5ull;
    a ^= seed;
    size_t n = 0;
    for (; n + 32 <= size; n += 32) {
        uint64_t words[4];
        std::memcpy(words, data + n, 32);
        a = mix(a, words[0]);
        b = mix(b, words[1]);
        c = mix(c, words[2]);
        d = mix(d, words[3]);
    }
    uint64_t hash = mix(mix(mix(a, b), c), d);
    for (; n + 8 <= size; n += 8) {
        uint64_t word;
        std::memcpy(&word, data + n, 8);
        hash = mix(hash, word);
    }
    for (; n < size; n++) hash = (hash ^ data[n]) * 0x100000001B3ull;
    return hash;
}

}
