#pragma once
#include "runtime.h"
#include <algorithm>
#include <cstring>
#include <iterator>
#include <unordered_map>
#include <vector>
#ifdef __linux__
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace gx2 {

constexpr uint32_t kBlockBytes = 4096;
constexpr uint32_t kWrittenChecksBeforeHashing = 4;
constexpr uint32_t kStableFramesBeforeTracking = 32;

// A quick hash of guest memory, eight bytes at a time. Four independent lanes keep the multiplies
// from waiting on each other: whole textures are hashed again after each texture invalidation.
inline uint64_t hash_bytes(const uint8_t *data, uint32_t size, uint64_t seed = 0) {
    auto mix = [](uint64_t hash, uint64_t word) {
        hash = (hash ^ word) * 0xFF51AFD7ED558CCDull;
        return hash ^ (hash >> 29);
    };
    uint64_t a = 0x9E3779B97F4A7C15ull, b = 0xC2B2AE3D27D4EB4Full, c = 0x165667B19E3779F9ull, d = 0x27D4EB2F165667C5ull;
    a ^= seed;
    size_t n = 0;
    for (; n + 32 <= size; n += 32) {
        uint64_t words[4];
        memcpy(words, data + n, 32);
        a = mix(a, words[0]);
        b = mix(b, words[1]);
        c = mix(c, words[2]);
        d = mix(d, words[3]);
    }
    uint64_t hash = mix(mix(mix(a, b), c), d);
    for (; n + 8 <= size; n += 8) {
        uint64_t word;
        memcpy(&word, data + n, 8);
        hash = mix(hash, word);
    }
    for (; n < size; n++) hash = (hash ^ data[n]) * 0x100000001B3ull;
    return hash;
}

inline uint64_t hash_image(uint32_t addr, uint32_t size) {
    return hash_bytes(MEM(addr), size);
}

struct TextureSpan {
    uint32_t addr, size;

    // Large allocations can share their first and last pages with a busy neighbor.
    TextureSpan interior() const {
        if (size < 2 * kBlockBytes) return *this;
        uint32_t head = -addr & (kBlockBytes - 1);
        return {addr + head, (size - head) & ~(kBlockBytes - 1)};
    }

    uint64_t edge_hash() const {
        auto middle = interior();
        uint32_t head = middle.addr - addr, tail = size - head - middle.size;
        uint64_t hash = head ? hash_image(addr, head) : 0;
        return tail ? hash ^ hash_image(middle.addr + middle.size, tail) * 0x9E3779B97F4A7C15ull : hash;
    }
};

// Reports whether guest pages were written since the last check, through asynchronous userfaultfd
// write protection: the kernel resolves a write fault itself and marks the page written. Checking
// protects the pages again. Without userfaultfd, every range counts as written.
#ifdef __linux__
class WriteTracker {
    static constexpr size_t pages_per_group = 64;
    int uffd = -1, pagemap = -1;
    std::vector<uint16_t> page_users;
    std::vector<uint64_t> page_write;
    std::vector<uint64_t> group_write;
    struct Fingerprint { uint64_t epoch = UINT64_MAX, hash{}; };
    std::unordered_map<uint32_t,Fingerprint> fingerprints;
    uint64_t generation{};
    uint64_t scans{};

    // Host addresses in the calling thread's process.
    static uint64_t page_start(uint32_t addr) { return (uint64_t)MEM(addr & ~0xFFFu); }
    static uint64_t page_end(uint32_t addr, uint32_t size) { return (uint64_t)MEM(0) + (((uint64_t)addr + size + 0xFFF) & ~0xFFFull); }
    static size_t page_number(uint64_t host) { return (host - uint64_t(MEM(0))) / kBlockBytes; }

public:
    enum class Dirty { Clean, Edges, Image };
    WriteTracker() {
        uffd = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
        uffdio_api api{UFFD_API, UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED, 0};
        if (uffd >= 0 && ioctl(uffd, UFFDIO_API, &api) == 0) pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        if (pagemap < 0 && uffd >= 0) {
            close(uffd);
            uffd = -1;
        }
    }
    ~WriteTracker() {
        if (pagemap >= 0) close(pagemap);
        if (uffd >= 0) close(uffd);
    }

    // Starts tracking a range. Returns false when it cannot be tracked.
    bool track(TextureSpan span, uint64_t *seen = nullptr) {
        auto [addr, size] = span;
        if (pagemap < 0 || !size || uint64_t(addr)+size > (1ull << 32)) return false;
        uint64_t start = page_start(addr), end = page_end(addr, size);
        size_t first = page_number(start), last = page_number(end);
        if (page_users.size() < last) {
            page_users.resize(last);
            page_write.resize(last);
            group_write.resize((last+pages_per_group-1)/pages_per_group);
        }
        for (size_t p = first; p < last; ++p)
            if ((!seen && page_users[p]) || page_users[p] == UINT16_MAX) return false;
        std::vector<uffdio_range> registered;
        for (size_t p = first; p < last;) {
            if (page_users[p]) { ++p; continue; }
            const size_t begin = p++;
            while (p < last && !page_users[p]) ++p;
            uffdio_register reg{{start+(begin-first)*kBlockBytes,(p-begin)*kBlockBytes}, UFFDIO_REGISTER_MODE_WP, 0};
            if (ioctl(uffd, UFFDIO_REGISTER, &reg) != 0) {
                for (auto range : registered) ioctl(uffd, UFFDIO_UNREGISTER, &range);
                return false;
            }
            registered.push_back(reg.range);
        }
        for (size_t p = first; p < last; ++p) ++page_users[p];
        written(span);
        if (seen) *seen = generation;
        return true;
    }

    void untrack(TextureSpan span) {
        auto [addr, size] = span;
        if (!size) return;
        const uint64_t start = page_start(addr);
        const auto first = page_number(start), last = page_number(page_end(addr,size));
        for (size_t p = first; p < last; ++p)
            if (!--page_users[p]) fingerprints.erase(p);
        for (size_t p = first; p < last;) {
            if (page_users[p]) { ++p; continue; }
            const size_t begin = p++;
            while (p < last && !page_users[p]) ++p;
            uffdio_range range{start+(begin-first)*kBlockBytes,(p-begin)*kBlockBytes};
            ioctl(uffd, UFFDIO_UNREGISTER, &range);
        }
    }

    uint64_t page_epoch(uint32_t addr) const { return page_write[addr / kBlockBytes]; }
    uint64_t current_epoch() const { return generation; }
    uint64_t scan_count() const { return scans; }
    size_t next_written_page(size_t first, size_t last, uint64_t epoch) const {
        while (first < last) {
            const auto group = first/pages_per_group;
            const auto end = std::min(last,(group+1)*pages_per_group);
            if (group_write[group] > epoch)
                for (; first < end; ++first)
                    if (page_write[first] > epoch) return first;
            first = end;
        }
        return last;
    }
    uint64_t hash_page(TextureSpan part, const uint8_t *data, bool tracked, uint64_t &hashed_bytes) {
        if (tracked && part.size == kBlockBytes) {
            auto &fingerprint = fingerprints[part.addr/kBlockBytes];
            const auto epoch = page_epoch(part.addr);
            if (fingerprint.epoch != epoch) {
                hashed_bytes += part.size;
                fingerprint = {epoch,hash_bytes(data,part.size)};
            }
            return fingerprint.hash;
        }
        hashed_bytes += part.size;
        return hash_bytes(data,part.size);
    }

    Dirty written(TextureSpan span, uint64_t *seen = nullptr, bool *scan_ok = nullptr) {
        auto [addr, size] = span;
        if (scan_ok) *scan_ok = false;
        if (pagemap < 0) return Dirty::Image;
        page_region regions[256];
        pm_scan_arg scan{};
        scan.size = sizeof scan;
        scan.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
        scan.end = page_end(addr, size);
        scan.vec = (uintptr_t)regions;
        scan.vec_len = std::size(regions);
        scan.category_mask = scan.return_mask = PAGE_IS_WRITTEN;
        Dirty dirty = Dirty::Clean;
        const auto middle = span.interior();
        const uint64_t inner_start = uint64_t(MEM(middle.addr)), inner_end = inner_start + middle.size;
        // The scan stops when its output is full; continue so every written page is protected again.
        for (uint64_t start = page_start(addr); start < scan.end; start = scan.walk_end) {
            scan.start = start;
            ++scans;
            long found = ioctl(pagemap, PAGEMAP_SCAN, &scan);
            if (found < 0) return Dirty::Image;
            if (!found) continue;
            ++generation;
            for (long i = 0; i < found; ++i) {
                const auto &region = regions[i];
                const auto first = page_number(region.start), last = page_number(region.end);
                std::fill(page_write.begin()+first,page_write.begin()+last,generation);
                std::fill(group_write.begin()+first/pages_per_group,group_write.begin()+(last-1)/pages_per_group+1,generation);
                if (region.start < inner_end && inner_start < region.end) dirty = Dirty::Image;
                else if (dirty == Dirty::Clean) dirty = Dirty::Edges;
            }
        }
        if (seen && *seen < generation) {
            const auto last = page_number(scan.end);
            auto index = page_number(page_start(addr));
            while (dirty != Dirty::Image && (index = next_written_page(index,last,*seen)) < last) {
                const auto page = uint64_t(MEM(0)) + index++ * kBlockBytes;
                if (page < inner_end && inner_start < page + kBlockBytes) dirty = Dirty::Image;
                else if (dirty == Dirty::Clean) dirty = Dirty::Edges;
            }
            *seen = generation;
        }
        if (scan_ok) *scan_ok = true;
        return dirty;
    }
};
#else
class WriteTracker {
public:
    enum class Dirty { Clean, Edges, Image };
    bool track(TextureSpan, uint64_t * = nullptr) { return false; }
    void untrack(TextureSpan) {}
    uint64_t page_epoch(uint32_t) const { return 0; }
    uint64_t current_epoch() const { return 0; }
    uint64_t scan_count() const { return 0; }
    size_t next_written_page(size_t, size_t last, uint64_t) const { return last; }
    uint64_t hash_page(TextureSpan part, const uint8_t *data, bool, uint64_t &hashed_bytes) {
        hashed_bytes += part.size;
        return hash_bytes(data,part.size);
    }
    Dirty written(TextureSpan, uint64_t * = nullptr, bool *scan_ok = nullptr) {
        if (scan_ok) *scan_ok = false;
        return Dirty::Image;
    }
};
#endif

}
