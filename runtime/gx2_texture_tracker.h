#pragma once
#include "gx2_page_table.h"
#include "host_workers.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(__x86_64__) && defined(__GNUC__)
#include <immintrin.h>
#elif defined(__aarch64__) && defined(__ARM_NEON) && defined(__AARCH64EL__)
#include <arm_neon.h>
#endif
#ifdef __linux__
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/userfaultfd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace gx2 {

constexpr uint32_t kBlockBytes = GuestPageTable::page_size;
constexpr uint32_t kWrittenChecksBeforeHashing = 4;
constexpr uint32_t kStableFramesBeforeTracking = 32;

namespace hash_impl {

// Eight 64-bit lanes per 64-byte stripe, held in two AVX2 or four NEON registers.
constexpr uint64_t kLaneKeys[8] = {0x27D4EB2F165667C5ull, 0x165667B19E3779F9ull, 0xC2B2AE3D27D4EB4Full, 0x9E3779B97F4A7C15ull,
                                   0x94D049BB133111EBull, 0xC4CEB9FE1A85EC53ull, 0xFF51AFD7ED558CCDull, 0x85EBCA77C2B2AE63ull};
constexpr uint64_t kStripeStep = 0x9E3779B97F4A7C15ull;

// Four independent lanes keep the multiplies from waiting on each other.
inline uint64_t hash_small(const uint8_t *data, uint32_t size, uint64_t seed) {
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

inline uint64_t fold_stripes(const uint64_t (&lanes)[8], const uint8_t *tail, uint32_t tail_size, uint32_t size) {
    const uint64_t hash = hash_small(reinterpret_cast<const uint8_t *>(lanes),sizeof lanes,size);
    return tail_size ? hash_small(tail,tail_size,hash) : hash;
}

// The lanes and keys a seed starts from.
inline void seed_lanes(uint64_t seed, uint64_t (&lanes)[8]) {
    std::copy(std::begin(kLaneKeys),std::end(kLaneKeys),lanes);
    lanes[0] ^= seed;
}

// The scalar, AVX2 and NEON kernels add the same values. Each lane takes a position-dependent
// key, so reordered stripes hash differently, and adds the product of the halves of its word and the
// neighbor lane's word. Stripe first's keys are start plus first steps. A stripe adds to the lanes
// without reading them, so sums over separate runs of stripes add up to one pass over all of them.
inline void add_stripes_scalar(const uint8_t *data, size_t count, uint64_t first, const uint64_t (&start)[8],
                               uint64_t (&lanes)[8]) {
    uint64_t keys[8];
    for (int i = 0; i < 8; ++i) keys[i] = start[i] + first * kStripeStep;
    for (size_t n = 0; n < count * 64; n += 64) {
        uint64_t words[8];
        memcpy(words,data+n,64);
        for (int i = 0; i < 8; ++i) {
            const uint64_t x = words[i] ^ keys[i];
            lanes[i] += uint64_t(uint32_t(x)) * (x >> 32) + words[i ^ 1];
            keys[i] += kStripeStep;
        }
    }
}

inline uint64_t hash_stripes_scalar(const uint8_t *data, uint32_t size, uint64_t seed) {
    uint64_t start[8], lanes[8];
    seed_lanes(seed,start);
    std::copy(std::begin(start),std::end(start),lanes);
    add_stripes_scalar(data,size/64,0,start,lanes);
    const uint32_t n = size & ~63u;
    return fold_stripes(lanes,data+n,size-n,size);
}

#if defined(__x86_64__) && defined(__GNUC__)
inline bool has_avx2() {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2");
}

__attribute__((target("avx2"))) inline void add_stripes_avx2(const uint8_t *data, size_t count, uint64_t first,
                                                              const uint64_t (&start)[8], uint64_t (&lanes)[8]) {
    const __m256i offset = _mm256_set1_epi64x(int64_t(first * kStripeStep));
    __m256i low_keys = _mm256_add_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(start)),offset);
    __m256i high_keys = _mm256_add_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(start+4)),offset);
    __m256i low = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(lanes));
    __m256i high = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(lanes+4));
    const __m256i step = _mm256_set1_epi64x(int64_t(kStripeStep));
    for (size_t n = 0; n < count * 64; n += 64) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(data+n));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(data+n+32));
        const __m256i x = _mm256_xor_si256(a,low_keys), y = _mm256_xor_si256(b,high_keys);
        low_keys = _mm256_add_epi64(low_keys,step);
        high_keys = _mm256_add_epi64(high_keys,step);
        const __m256i px = _mm256_mul_epu32(x,_mm256_srli_epi64(x,32)), py = _mm256_mul_epu32(y,_mm256_srli_epi64(y,32));
        // Swaps the two 64-bit words of each 128-bit pair.
        low = _mm256_add_epi64(low,_mm256_add_epi64(px,_mm256_shuffle_epi32(a,_MM_SHUFFLE(1,0,3,2))));
        high = _mm256_add_epi64(high,_mm256_add_epi64(py,_mm256_shuffle_epi32(b,_MM_SHUFFLE(1,0,3,2))));
    }
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes),low);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes+4),high);
}

inline uint64_t hash_stripes_avx2(const uint8_t *data, uint32_t size, uint64_t seed) {
    uint64_t start[8], lanes[8];
    seed_lanes(seed,start);
    std::copy(std::begin(start),std::end(start),lanes);
    add_stripes_avx2(data,size/64,0,start,lanes);
    const uint32_t n = size & ~63u;
    return fold_stripes(lanes,data+n,size-n,size);
}
#elif defined(__aarch64__) && defined(__ARM_NEON) && defined(__AARCH64EL__)
inline void add_stripes_neon(const uint8_t *data, size_t count, uint64_t first, const uint64_t (&start)[8],
                             uint64_t (&lanes)[8]) {
    const uint64x2_t offset = vdupq_n_u64(first * kStripeStep), step = vdupq_n_u64(kStripeStep);
    uint64x2_t k0 = vaddq_u64(vld1q_u64(start),offset), k1 = vaddq_u64(vld1q_u64(start+2),offset);
    uint64x2_t k2 = vaddq_u64(vld1q_u64(start+4),offset), k3 = vaddq_u64(vld1q_u64(start+6),offset);
    uint64x2_t s0 = vld1q_u64(lanes), s1 = vld1q_u64(lanes+2);
    uint64x2_t s2 = vld1q_u64(lanes+4), s3 = vld1q_u64(lanes+6);
    auto step_pair = [&](const uint8_t *p, uint64x2_t &ka, uint64x2_t &kb, uint64x2_t &sa, uint64x2_t &sb) {
        const uint64x2_t a = vreinterpretq_u64_u8(vld1q_u8(p));
        const uint64x2_t b = vreinterpretq_u64_u8(vld1q_u8(p+16));
        const uint32x4_t x = vreinterpretq_u32_u64(veorq_u64(a,ka));
        const uint32x4_t y = vreinterpretq_u32_u64(veorq_u64(b,kb));
        ka = vaddq_u64(ka,step);
        kb = vaddq_u64(kb,step);
        // Unzip four keyed words into matching low and high halves.
        const uint32x4_t lo = vuzp1q_u32(x,y), hi = vuzp2q_u32(x,y);
        sa = vaddq_u64(vmlal_u32(sa,vget_low_u32(lo),vget_low_u32(hi)),vextq_u64(a,a,1));
        sb = vaddq_u64(vmlal_high_u32(sb,lo,hi),vextq_u64(b,b,1));
    };
    for (size_t n = 0; n < count * 64; n += 64) {
        step_pair(data+n,k0,k1,s0,s1);
        step_pair(data+n+32,k2,k3,s2,s3);
    }
    vst1q_u64(lanes,s0);
    vst1q_u64(lanes+2,s1);
    vst1q_u64(lanes+4,s2);
    vst1q_u64(lanes+6,s3);
}

inline uint64_t hash_stripes_neon(const uint8_t *data, uint32_t size, uint64_t seed) {
    uint64_t start[8], lanes[8];
    seed_lanes(seed,start);
    std::copy(std::begin(start),std::end(start),lanes);
    add_stripes_neon(data,size/64,0,start,lanes);
    const uint32_t n = size & ~63u;
    return fold_stripes(lanes,data+n,size-n,size);
}
#endif

// Use AVX2 or NEON when available.
inline void add_stripes(const uint8_t *data, size_t count, uint64_t first, const uint64_t (&start)[8],
                        uint64_t (&lanes)[8]) {
#if defined(__x86_64__) && defined(__GNUC__)
    static const bool avx2 = has_avx2();
    if (avx2) return add_stripes_avx2(data,count,first,start,lanes);
#elif defined(__aarch64__) && defined(__ARM_NEON) && defined(__AARCH64EL__)
    return add_stripes_neon(data,count,first,start,lanes);
#endif
    add_stripes_scalar(data,count,first,start,lanes);
}

// Large ranges are summed in runs on host workers, which gives the same value as one pass.
inline uint64_t hash_stripes(const uint8_t *data, uint32_t size, uint64_t seed) {
    constexpr size_t kParallelBytes = 2u << 20, kRunStripes = (512u << 10) / 64;
    uint64_t start[8], lanes[8];
    seed_lanes(seed,start);
    std::copy(std::begin(start),std::end(start),lanes);
    const size_t stripes = size / 64;
    auto &workers = host_workers::shared();
    if (size < kParallelBytes || !workers.size()) {
        add_stripes(data,stripes,0,start,lanes);
    } else {
        static thread_local std::vector<std::array<uint64_t,8>> scratch;
        auto &sums = scratch;
        sums.resize((stripes+kRunStripes-1)/kRunStripes);
        workers.parallel_for(stripes,kRunStripes,[&](size_t first, size_t end) {
            uint64_t run[8]{};
            add_stripes(data+first*64,end-first,first,start,run);
            std::copy(std::begin(run),std::end(run),sums[first / kRunStripes].begin());
        });
        for (const auto &run : sums)
            for (int i = 0; i < 8; ++i) lanes[i] += run[i];
    }
    const uint32_t n = size & ~63u;
    return fold_stripes(lanes,data+n,size-n,size);
}

}

// A quick hash of guest memory.
// Hash values never leave the process.
inline uint64_t hash_bytes(const uint8_t *data, uint32_t size, uint64_t seed = 0) {
    return size < 64 ? hash_impl::hash_small(data,size,seed) : hash_impl::hash_stripes(data,size,seed);
}

inline uint64_t hash_image(uint32_t addr, uint32_t size) {
    return hash_bytes(MEM(addr), size);
}

struct TextureSpan {
    uint32_t addr, size;

    TextureSpan page(size_t index) const {
        const uint64_t aligned = (addr & ~(kBlockBytes-1u)) + uint64_t(index)*kBlockBytes;
        const auto begin = std::max(aligned,uint64_t(addr));
        const auto end = std::min(aligned+kBlockBytes,uint64_t(addr)+size);
        return {uint32_t(begin),uint32_t(end-begin)};
    }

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
// protects the pages again. Without userfaultfd or Windows' write watch, every range counts as written.
#if defined(__linux__) || defined(_WIN32)
class WriteTracker {
    static constexpr size_t pages_per_group = GuestPageTable::group_pages;
    uint8_t *base = nullptr;
    GuestPageTable *table;
#ifdef __linux__
    int uffd = -1, pagemap = -1;
    static constexpr uint32_t slab_bytes = 2u << 20, slab_pages = slab_bytes / kBlockBytes;
    std::array<bool,GuestPageTable::page_count/slab_pages> registered_slabs{};
    bool persistent(size_t page) const { return registered_slabs[page/slab_pages]; }
    struct TextureGroup { uint64_t epoch{}, dirty{}; };
    std::vector<TextureGroup> texture_groups;
    uint64_t texture_epoch = 1, texture_submission{};
#else
    bool available = true;
    std::vector<uint64_t> found;
#endif
    std::vector<uint16_t> page_users;
    std::vector<uint16_t> target_users;
    std::vector<uint16_t> dl_users;
    std::vector<uint8_t> hot_disarmed;
    std::vector<uint64_t> group_hot_disarmed;
    std::vector<uint64_t> fault_last_frame;
    std::vector<uint8_t> fault_frames;
    std::vector<uint8_t> dl_fault_queued;
    std::vector<uint32_t> pending_dl_fault_pages;
    std::vector<uint8_t> scratch_drop_wp;
    std::vector<uint8_t> baseline_valid;
    std::vector<uint64_t> page_write;
    std::vector<uint64_t> group_write;
    struct Fingerprint { uint64_t epoch = UINT64_MAX, hash{}; };
    std::unordered_map<uint32_t,Fingerprint> fingerprints;
    uint64_t generation{};
    uint64_t scans{};
    uint64_t current_frame = 1;

    // Host addresses in the tracked process's guest address space.
    uint8_t *guest_base() const { return base ? base : MEM(0); }
    uint64_t page_start(uint32_t addr) const { return uint64_t(guest_base()) + (addr & ~0xFFFu); }
    uint64_t page_end(uint32_t addr, uint32_t size) const { return uint64_t(guest_base()) + (((uint64_t)addr + size + 0xFFF) & ~0xFFFull); }
    size_t page_number(uint64_t host) const { return (host - uint64_t(guest_base())) / kBlockBytes; }

    bool is_physically_armed(size_t p) const {
        return p < page_users.size() && page_users[p] > 0 &&
               (target_users[p] > 0 || dl_users[p] > 0 || !hot_disarmed[p]);
    }

    void ensure_page_capacity(size_t last) {
        if (page_users.size() >= last) return;
        page_users.resize(last);
        target_users.resize(last);
        dl_users.resize(last);
        hot_disarmed.resize(last);
        fault_last_frame.resize(last);
        fault_frames.resize(last);
        dl_fault_queued.resize(last);
        baseline_valid.resize(last);
        page_write.resize(last);
        const size_t groups = (last + pages_per_group - 1) / pages_per_group;
        group_write.resize(groups);
        group_hot_disarmed.resize(groups);
#ifdef __linux__
        texture_groups.resize(groups);
#endif
    }

    void record_write(size_t first, size_t last, bool count_faults = true) {
        std::fill(baseline_valid.begin()+first,baseline_valid.begin()+last,0);
        std::fill(page_write.begin()+first,page_write.begin()+last,generation);
        std::fill(group_write.begin()+first/pages_per_group,group_write.begin()+(last-1)/pages_per_group+1,generation);
        if (table) table->mark_dirty_pages(uint32_t(first),uint32_t(last),generation,false);
        if (!count_faults) return;
        size_t disarm_begin = last;
        auto flush_disarm = [&](size_t end) {
            if (disarm_begin >= end) return;
#ifdef __linux__
            uffdio_writeprotect protect{{uint64_t(guest_base()) + disarm_begin * kBlockBytes,
                                         (end - disarm_begin) * kBlockBytes}, 0};
            ioctl(uffd, UFFDIO_WRITEPROTECT, &protect);
            ++texture_epoch;
#endif
            disarm_begin = last;
        };
        for (size_t p = first; p < last; ++p) {
            if (fault_last_frame[p] != current_frame) {
                fault_last_frame[p] = current_frame;
                if (fault_frames[p] < 255) ++fault_frames[p];
            }
            if (fault_frames[p] >= 2 && !hot_disarmed[p]) {
                hot_disarmed[p] = 1;
                group_hot_disarmed[p / pages_per_group] |= uint64_t{1} << (p % pages_per_group);
                if (table) table->set_page_hot_disarmed(uint32_t(p), true);
                if (target_users[p] == 0 && dl_users[p] == 0) {
                    if (disarm_begin == last) disarm_begin = p;
                } else {
                    flush_disarm(p);
                }
            } else {
                flush_disarm(p);
            }
            if (dl_users[p] > 0 && !dl_fault_queued[p]) {
                dl_fault_queued[p] = 1;
                pending_dl_fault_pages.push_back(uint32_t(p));
            }
        }
        flush_disarm(last);
    }

public:
    enum class Dirty { Clean, Edges, Image };
    enum class WatchKind : uint8_t { Other, Target, DisplayList, StaticGeom, Texture };
    explicit WriteTracker(uint8_t *base = nullptr, GuestPageTable *table = nullptr) : base(base), table(table) {
#ifdef __linux__
        if (sysconf(_SC_PAGESIZE) != kBlockBytes) return;
        uffd = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
        uffdio_api api{UFFD_API, UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED, 0};
        if (uffd >= 0 && ioctl(uffd, UFFDIO_API, &api) == 0) pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        if (pagemap < 0 && uffd >= 0) {
            ::close(uffd);
            uffd = -1;
        }
#endif
    }
    WriteTracker(const WriteTracker &) = delete;
    WriteTracker &operator=(const WriteTracker &) = delete;
    bool is_available() const {
#ifdef __linux__
        return pagemap >= 0;
#else
        return available;
#endif
    }
    bool refresh_tracked_pages(std::span<const GuestPageTable::PageRange> ranges);
    bool sync_tracked_static_pages();
    void publish(TextureSpan span);
    void close() {
#ifdef __linux__
        if (pagemap >= 0) {
            ::close(pagemap);
            pagemap = -1;
        }
        if (uffd >= 0) {
            ::close(uffd);
            uffd = -1;
        }
#else
        available = false;
#endif
    }
    ~WriteTracker() { close(); }

#ifdef __linux__
    // Only the renderer owns a process's mappings. Standalone trackers can share a
    // mapping, so they register exact ranges, as do watches outside these arenas.
    void register_arenas() {
        if (!base || !is_available()) return;
        auto mapped = [&](uint32_t addr) {
            return uintptr_t(mapped_memory(addr,slab_bytes)) == uintptr_t(base)+addr;
        };
        for (size_t i = 0; i < registered_slabs.size();) {
            const auto begin = i;
            while (i < registered_slabs.size() && mapped(i*slab_bytes)) ++i;
            if (i != begin) {
                uffdio_register reg{{uint64_t(base)+begin*slab_bytes,(i-begin)*slab_bytes},UFFDIO_REGISTER_MODE_WP,0};
                if (ioctl(uffd,UFFDIO_REGISTER,&reg) == 0)
                    std::fill(registered_slabs.begin()+begin,registered_slabs.begin()+i,true);
            }
            ++i;
        }
    }
#endif

    void set_frame(uint64_t f) { current_frame = f ? f : 1; }
    uint64_t frame() const { return current_frame; }
    bool is_hot_disarmed(size_t page) const { return page < hot_disarmed.size() && hot_disarmed[page] != 0; }
    bool range_has_hot_disarmed(TextureSpan span) const {
        if (!span.size || hot_disarmed.empty()) return false;
        const size_t first = span.addr / kBlockBytes;
        const size_t last = std::min<size_t>((uint64_t(span.addr) + span.size + kBlockBytes - 1) / kBlockBytes,
                                             hot_disarmed.size());
        for (size_t p = first; p < last;) {
            const size_t group = p / pages_per_group;
            const size_t end = std::min(last, (group + 1) * pages_per_group);
            const uint64_t mask = (~uint64_t{} << (p % pages_per_group)) &
                                  (~uint64_t{} >> (63 - (end - 1) % pages_per_group));
            if (group_hot_disarmed[group] & mask) return true;
            p = end;
        }
        return false;
    }
    void take_dl_fault_pages(std::vector<uint32_t> &out) {
        out.clear();
        for (uint32_t p : pending_dl_fault_pages) {
            if (p < dl_fault_queued.size()) dl_fault_queued[p] = 0;
            out.push_back(p);
        }
        pending_dl_fault_pages.clear();
    }
    void reset_hot_pages(TextureSpan span) {
        if (!span.size || page_users.empty()) return;
        const size_t first = span.addr / kBlockBytes;
        const size_t last = std::min<size_t>((uint64_t(span.addr) + span.size + kBlockBytes - 1) / kBlockBytes,
                                             page_users.size());
        for (size_t p = first; p < last; ++p) {
            if (page_users[p] || dl_users[p]) continue;
            fault_frames[p] = 0;
            fault_last_frame[p] = 0;
            if (hot_disarmed[p]) {
                hot_disarmed[p] = 0;
                group_hot_disarmed[p / pages_per_group] &= ~(uint64_t{1} << (p % pages_per_group));
                if (table) table->set_page_hot_disarmed(uint32_t(p), false);
            }
        }
    }

    // Starts tracking a range. Returns false when it cannot be tracked.
    bool track(TextureSpan span, uint64_t *seen = nullptr, WatchKind kind = WatchKind::Other) {
        auto [addr, size] = span;
        if (!is_available() || !size || uint64_t(addr)+size > (1ull << 32)) return false;
        uint64_t start = page_start(addr), end = page_end(addr, size);
        size_t first = page_number(start), last = page_number(end);
        ensure_page_capacity(last);
        for (size_t p = first; p < last; ++p) {
            if ((!seen && page_users[p]) || page_users[p] == UINT16_MAX) return false;
            if (kind == WatchKind::Target && target_users[p] == UINT16_MAX) return false;
            if (kind == WatchKind::DisplayList && dl_users[p] == UINT16_MAX) return false;
        }
#ifdef __linux__
        ++texture_epoch;
        std::vector<uffdio_range> registered;
        for (size_t p = first; p < last;) {
            if (page_users[p] || persistent(p)) { ++p; continue; }
            const size_t begin = p++;
            while (p < last && !page_users[p] && !persistent(p)) ++p;
            uffdio_register reg{{start+(begin-first)*kBlockBytes,(p-begin)*kBlockBytes}, UFFDIO_REGISTER_MODE_WP, 0};
            if (ioctl(uffd, UFFDIO_REGISTER, &reg) != 0) {
                for (auto range : registered) ioctl(uffd, UFFDIO_UNREGISTER, &range);
                return false;
            }
            registered.push_back(reg.range);
        }
#endif
        for (size_t p = first; p < last; ++p) {
            ++page_users[p];
            if (kind == WatchKind::Target) ++target_users[p];
            else if (kind == WatchKind::DisplayList) ++dl_users[p];
        }
        bool ok;
        written_impl(span,nullptr,&ok,false);
        if (!ok) {
            untrack(span,kind);
            return false;
        }
        if (seen) *seen = generation;
        return true;
    }

    bool track_page(uint32_t page, WatchKind kind, uint64_t *seen = nullptr) {
        if (page >= GuestPageTable::page_count) return false;
        return track({page * kBlockBytes, kBlockBytes}, seen, kind);
    }

    void untrack(TextureSpan span, WatchKind kind = WatchKind::Other) {
        auto [addr, size] = span;
        if (!is_available() || !size) return;
        const uint64_t start = page_start(addr);
        const auto first = page_number(start), last = page_number(page_end(addr,size));
        if (last > page_users.size()) return;
        scratch_drop_wp.assign(last - first, 0);
        for (size_t p = first; p < last; ++p) {
            const bool was_armed = is_physically_armed(p);
            if (kind == WatchKind::Target && target_users[p]) --target_users[p];
            else if (kind == WatchKind::DisplayList && dl_users[p]) --dl_users[p];
            if (!--page_users[p]) {
                baseline_valid[p] = 0;
                fingerprints.erase(uint32_t(p));
            } else if (was_armed && !is_physically_armed(p)) {
                scratch_drop_wp[p - first] = 1;
            }
        }
#ifdef __linux__
        ++texture_epoch;
        for (size_t p = first; p < last;) {
            if (page_users[p] && !scratch_drop_wp[p - first]) { ++p; continue; }
            const bool unreg = !page_users[p] && !persistent(p);
            const size_t begin = p++;
            while (p < last && (!page_users[p] || scratch_drop_wp[p - first]) && (!page_users[p] && !persistent(p)) == unreg) ++p;
            uffdio_range range{start+(begin-first)*kBlockBytes,(p-begin)*kBlockBytes};
            if (unreg) {
                ioctl(uffd, UFFDIO_UNREGISTER, &range);
            } else {
                uffdio_writeprotect protect{range,0};
                ioctl(uffd,UFFDIO_WRITEPROTECT,&protect);
            }
        }
#endif
    }

    void untrack_page(uint32_t page, WatchKind kind) {
        if (page >= GuestPageTable::page_count) return;
        untrack({page * kBlockBytes, kBlockBytes}, kind);
    }

    // Drops write protection from tracked pages ahead of a bulk CPU write that would otherwise
    // fault once per page. The next scan reports the pages as written, as after a faulting write.
    bool unprotect(TextureSpan span) {
        auto [addr, size] = span;
        if (!is_available() || !size || uint64_t(addr)+size > (1ull << 32)) return false;
        const uint64_t start = page_start(addr), end = page_end(addr, size);
        const auto first = page_number(start), last = page_number(end);
        if (page_users.size() < last) return false;
        for (size_t p = first; p < last; ++p)
            if (!page_users[p]) return false;
#ifdef __linux__
        ++texture_epoch;
        for (size_t p = first; p < last;) {
            if (!is_physically_armed(p)) { ++p; continue; }
            const size_t begin = p++;
            while (p < last && is_physically_armed(p)) ++p;
            uffdio_writeprotect protect{{start+(begin-first)*kBlockBytes,(p-begin)*kBlockBytes},0};
            if (ioctl(uffd, UFFDIO_WRITEPROTECT, &protect) != 0) return false;
        }
        return true;
#else
        return true;
#endif
    }

    uint64_t page_epoch(uint32_t addr) const { return page_write[addr / kBlockBytes]; }
    uint64_t current_epoch() const { return generation; }
    uint64_t scan_count() const { return scans; }
    std::span<uint8_t> baseline_pages() { return baseline_valid; }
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
    size_t next_written_or_hot_page(size_t first, size_t last, uint64_t epoch) const {
        while (first < last) {
            const auto group = first/pages_per_group;
            const auto end = std::min(last,(group+1)*pages_per_group);
            if (group < group_write.size() && (group_write[group] > epoch || group_hot_disarmed[group]))
                for (; first < end; ++first)
                    if (page_write[first] > epoch || hot_disarmed[first]) return first;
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

#ifdef __linux__
    void invalidate_texture_checks() { ++texture_epoch; }

    // One read-only probe covers nearby textures. A dirty bit still needs the
    // exact rearming scan. A clean bit never supersedes another watch's epoch.
    bool texture_pages_clean(TextureSpan span, uint64_t submission) {
        if (!submission || pagemap < 0 || !span.size) return false;
        if (range_has_hot_disarmed(span)) return false;
        const size_t first = span.addr/kBlockBytes, last = (uint64_t(span.addr)+span.size-1)/kBlockBytes;
        const size_t first_group = first/pages_per_group, last_group = last/pages_per_group;
        if (last_group >= texture_groups.size()) return false;
        if (last_group - first_group > 4)
            return pages_clean(uint32_t(first*kBlockBytes),uint64_t(last+1)*kBlockBytes,true);
        if (texture_submission != submission) {
            texture_submission = submission;
            ++texture_epoch;
        }
        for (size_t group = first_group; group <= last_group; ++group) {
            auto &entry = texture_groups[group];
            if (entry.epoch != texture_epoch) {
                static_assert(pages_per_group == 64);
                page_region regions[pages_per_group/2+1];
                pm_scan_arg scan{};
                scan.size = sizeof scan;
                scan.start = uint64_t(guest_base())+group*pages_per_group*kBlockBytes;
                scan.end = scan.start+pages_per_group*kBlockBytes;
                scan.vec = uintptr_t(regions);
                scan.vec_len = std::size(regions);
                scan.category_mask = scan.return_mask = PAGE_IS_WRITTEN;
                ++scans;
                const long count = ioctl(pagemap,PAGEMAP_SCAN,&scan);
                if (count < 0 || scan.walk_end != scan.end) return false;
                entry = {texture_epoch,0};
                for (long i = 0; i < count; ++i) {
                    const auto begin = (regions[i].start-scan.start)/kBlockBytes;
                    const auto end = (regions[i].end-scan.start)/kBlockBytes;
                    entry.dirty |= (~uint64_t{} << begin) & (~uint64_t{} >> (64-end));
                }
            }
            const size_t g_first = std::max(first,group*pages_per_group) - group*pages_per_group;
            const size_t g_last = std::min(last,(group+1)*pages_per_group-1) - group*pages_per_group;
            const auto mask = (~uint64_t{} << g_first) & (~uint64_t{} >> (63-g_last));
            if (entry.dirty & mask) return false;
        }
        return true;
    }

    // A read-only query can span gaps without rearming unrelated write watches.
    bool pages_clean(uint32_t first, uint64_t last, bool require_tracking = false) {
        page_region region{};
        pm_scan_arg scan{};
        scan.size = sizeof scan;
        if (require_tracking) scan.flags = PM_SCAN_CHECK_WPASYNC;
        scan.start = uint64_t(guest_base())+first;
        scan.end = uint64_t(guest_base())+last;
        scan.vec = (uintptr_t)&region;
        scan.vec_len = 1;
        scan.category_mask = PAGE_IS_WPALLOWED | PAGE_IS_WRITTEN;
        scan.return_mask = PAGE_IS_WRITTEN;
        ++scans;
        return ioctl(pagemap,PAGEMAP_SCAN,&scan) == 0 && scan.walk_end == scan.end;
    }

    bool texture_clean(TextureSpan image, TextureSpan mips, const std::array<uint64_t,2> &seen) {
        if (pagemap < 0) return false;
        if (range_has_hot_disarmed(image) || (mips.size && range_has_hot_disarmed(mips))) return false;
        auto pages = [&](TextureSpan span) {
            return std::pair{page_number(page_start(span.addr)),page_number(page_end(span.addr,span.size))};
        };
        auto clean = [&](size_t first, size_t last) {
            return pages_clean(uint32_t(first*kBlockBytes),uint64_t(last)*kBlockBytes,true);
        };
        // A previous scan by another view may already have rearmed a page.
        const auto [first,last] = pages(image);
        if (next_written_page(first,last,seen[0]) != last) return false;
        if (!mips.size) return clean(first,last);
        const auto [begin,end] = pages(mips);
        if (next_written_page(begin,end,seen[1]) != end) return false;
        if (begin <= last && first <= end) return clean(std::min(first,begin),std::max(last,end));
        return clean(first,last) && clean(begin,end);
    }

    Dirty written(TextureSpan span, uint64_t *seen = nullptr, bool *scan_ok = nullptr) {
        return written_impl(span,seen,scan_ok,true);
    }

private:
    Dirty written_impl(TextureSpan span, uint64_t *seen, bool *scan_ok, bool count_faults) {
        auto [addr, size] = span;
        if (scan_ok) *scan_ok = false;
        if (pagemap < 0 || !size || uint64_t(addr)+size > (1ull << 32)) return Dirty::Image;
        // A bounded flush can extend past the last watch or cross unarmed pages.
        // Never let WP_MATCHING arm those gaps or index them as live watches.
        const auto first = page_number(page_start(addr)), last = page_number(page_end(addr,size));
        if (last > page_users.size() ||
            std::find(page_users.begin()+first,page_users.begin()+last,0) != page_users.begin()+last)
            return Dirty::Image;
        Dirty dirty = Dirty::Clean;
        const auto middle = span.interior();
        const uint64_t inner_start = uint64_t(guest_base()) + middle.addr, inner_end = inner_start + middle.size;
        auto mark_dirty = [&](uint64_t r_start, uint64_t r_end) {
            if (r_start < inner_end && inner_start < r_end) dirty = Dirty::Image;
            else if (dirty == Dirty::Clean) dirty = Dirty::Edges;
        };
        page_region regions[256];
        pm_scan_arg scan{};
        scan.size = sizeof scan;
        scan.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
        scan.vec = (uintptr_t)regions;
        scan.vec_len = std::size(regions);
        scan.category_mask = scan.return_mask = PAGE_IS_WRITTEN;
        // Split scans across maximal physically-armed runs so hot-disarmed pages are never re-armed.
        for (size_t p = first; p < last;) {
            if (!is_physically_armed(p)) {
                const size_t begin = p++;
                while (p < last && !is_physically_armed(p)) ++p;
                mark_dirty(uint64_t(guest_base()) + begin * kBlockBytes,
                           uint64_t(guest_base()) + p * kBlockBytes);
                continue;
            }
            const size_t run_begin = p++;
            while (p < last && is_physically_armed(p)) ++p;
            scan.end = uint64_t(guest_base()) + p * kBlockBytes;
            for (uint64_t start = uint64_t(guest_base()) + run_begin * kBlockBytes; start < scan.end; start = scan.walk_end) {
                scan.start = start;
                ++scans;
                long found = ioctl(pagemap, PAGEMAP_SCAN, &scan);
                if (found < 0 || scan.walk_end <= start) return Dirty::Image;
                if (!found) continue;
                ++generation;
                for (long i = 0; i < found; ++i) {
                    const auto &region = regions[i];
                    const auto r_first = page_number(region.start), r_last = page_number(region.end);
                    record_write(r_first,r_last,count_faults);
                    mark_dirty(region.start,region.end);
                }
            }
        }
        if (seen && *seen < generation) {
            auto index = first;
            while (dirty != Dirty::Image && (index = next_written_page(index,last,*seen)) < last) {
                const auto page = uint64_t(guest_base()) + index++ * kBlockBytes;
                mark_dirty(page,page + kBlockBytes);
            }
            *seen = generation;
        }
        if (scan_ok) *scan_ok = true;
        return dirty;
    }
public:
#else
    Dirty written(TextureSpan span, uint64_t *seen = nullptr, bool *scan_ok = nullptr) {
        return written_impl(span,seen,scan_ok,true);
    }

private:
    Dirty written_impl(TextureSpan span, uint64_t *seen, bool *scan_ok, bool count_faults) {
        auto [addr, size] = span;
        if (scan_ok) *scan_ok = false;
        if (!is_available() || !size || uint64_t(addr)+size > (1ull << 32)) return Dirty::Image;
        const uint64_t start = page_start(addr), end = page_end(addr, size);
        ++scans;
        if (!platform::take_written_pages((void *)start, end - start, found)) return Dirty::Image;
        Dirty dirty = Dirty::Clean;
        const auto middle = span.interior();
        const uint64_t inner_start = uint64_t(guest_base()) + middle.addr, inner_end = inner_start + middle.size;
        if (!found.empty()) ++generation;
        for (uint64_t page : found) {
            if (const auto index = page_number(page); index < page_write.size()) record_write(index,index+1,count_faults);
            if (page < inner_end && inner_start < page + kBlockBytes) dirty = Dirty::Image;
            else if (dirty == Dirty::Clean) dirty = Dirty::Edges;
        }
        if (seen && *seen < generation) {
            const auto last = page_number(end);
            auto index = page_number(start);
            while (dirty != Dirty::Image && (index = next_written_page(index,last,*seen)) < last) {
                const auto page = uint64_t(guest_base()) + index++ * kBlockBytes;
                if (page < inner_end && inner_start < page + kBlockBytes) dirty = Dirty::Image;
                else if (dirty == Dirty::Clean) dirty = Dirty::Edges;
            }
            *seen = generation;
        }
        if (scan_ok) *scan_ok = true;
        return dirty;
    }
public:
#endif
};
#else
class WriteTracker {
    GuestPageTable *table;
    uint64_t generation{};
    uint64_t current_frame = 1;
public:
    enum class Dirty { Clean, Edges, Image };
    enum class WatchKind : uint8_t { Other, Target, DisplayList, StaticGeom, Texture };
    explicit WriteTracker(uint8_t * = nullptr, GuestPageTable *table = nullptr) : table(table) {}
    void publish(TextureSpan span);
    void set_frame(uint64_t f) { current_frame = f ? f : 1; }
    uint64_t frame() const { return current_frame; }
    bool is_hot_disarmed(size_t) const { return false; }
    bool range_has_hot_disarmed(TextureSpan) const { return false; }
    void take_dl_fault_pages(std::vector<uint32_t> &out) { out.clear(); }
    void reset_hot_pages(TextureSpan) {}
    bool is_available() const { return false; }
    bool refresh_tracked_pages(std::span<const GuestPageTable::PageRange>) { return false; }
    bool sync_tracked_static_pages() { return false; }
    void close() {}
    bool track(TextureSpan, uint64_t * = nullptr, WatchKind = WatchKind::Other) { return false; }
    bool track_page(uint32_t, WatchKind, uint64_t * = nullptr) { return false; }
    void untrack(TextureSpan, WatchKind = WatchKind::Other) {}
    void untrack_page(uint32_t, WatchKind) {}
    bool unprotect(TextureSpan) { return false; }
    uint64_t page_epoch(uint32_t) const { return 0; }
    uint64_t current_epoch() const { return generation; }
    uint64_t scan_count() const { return 0; }
    std::span<uint8_t> baseline_pages() { return {}; }
    size_t next_written_page(size_t, size_t last, uint64_t) const { return last; }
    size_t next_written_or_hot_page(size_t, size_t last, uint64_t) const { return last; }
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

// Explicit publications and hardware scans must advance the same clock.
inline void WriteTracker::publish(TextureSpan span) {
    if (!table || !span.size) return;
#ifdef __linux__
    invalidate_texture_checks();
#endif
    const uint64_t end = uint64_t(span.addr)+span.size;
    table->mark_dirty_pages(span.addr/kBlockBytes,(end+kBlockBytes-1)/kBlockBytes,++generation,true);
}

// The renderer owns the binding. CP lookups share its lock with guest invalidations.
struct DisplayListTracker {
    GuestPageTable &pages;
    WriteTracker &writes;
    std::recursive_mutex &lock;
    // A lookup can hold the binding across renderer teardown.
    std::shared_ptr<GuestPageTable> owner{};
    std::atomic<bool> detached{};
};

inline WriteTracker::Dirty texture_writes(WriteTracker &writes, TextureSpan base, TextureSpan mips,
                                          std::array<uint64_t,2> &seen) {
#ifdef __linux__
    if (writes.texture_clean(base,mips,seen)) {
        seen[0] = writes.current_epoch();
        if (mips.size) seen[1] = seen[0];
        return WriteTracker::Dirty::Clean;
    }
#endif
    auto dirty = writes.written(base,&seen[0]);
    if (mips.size) dirty = std::max(dirty,writes.written(mips,&seen[1]));
    return dirty;
}

#if defined(__linux__) || defined(_WIN32)
// Sorted, disjoint page ranges. A read-only walk can include unarmed gaps and
// other consumers' watches. Only rearm the intersections with this snapshot.
inline bool WriteTracker::refresh_tracked_pages(std::span<const GuestPageTable::PageRange> ranges) {
    bool ok = true;
    auto refresh = [&](uint64_t first, uint64_t last) {
        while (first < last) {
            const auto size = std::min<uint64_t>(last-first,UINT32_MAX & ~(kBlockBytes-1u));
            bool scanned;
            written({uint32_t(first),uint32_t(size)},nullptr,&scanned);
            ok &= scanned;
            first += size;
        }
    };
#ifdef __linux__
    constexpr uint32_t max_gap = 1u << 20;
    const uint64_t base = uint64_t(guest_base());
    page_region regions[256];
    pm_scan_arg scan{};
    scan.size = sizeof scan;
    scan.vec = uintptr_t(regions);
    scan.vec_len = std::size(regions);
    // PAGE_IS_WRITTEN alone selects the kernel's fast PTE walk. The live ranges
    // supply the membership check even when a gap reports every page as written.
    scan.category_mask = scan.return_mask = PAGE_IS_WRITTEN;
    for (size_t i = 0, j; i < ranges.size(); i = j) {
        j = i+1;
        while (j < ranges.size() && ranges[j].first-ranges[j-1].second <= max_gap) ++j;
        if (j == i+1) {
            refresh(ranges[i].first,ranges[i].second);
            continue;
        }
        scan.end = base+ranges[j-1].second;
        size_t run = i;
        for (uint64_t start = base+ranges[i].first; start < scan.end; start = scan.walk_end) {
            scan.start = start;
            ++scans;
            const long count = ioctl(pagemap,PAGEMAP_SCAN,&scan);
            if (count < 0 || scan.walk_end <= start) {
                for (auto [first,last] : ranges.subspan(i,j-i)) refresh(first,last);
                break;
            }
            for (long n = 0; n < count; ++n) {
                const uint64_t first = regions[n].start-base, end = regions[n].end-base;
                while (run < j && ranges[run].second <= first) ++run;
                for (size_t k = run; k < j && ranges[k].first < end; ++k)
                    refresh(std::max<uint64_t>(first,ranges[k].first),std::min(end,ranges[k].second));
            }
        }
    }
#else
    for (auto [first,last] : ranges) refresh(first,last);
#endif
    return ok;
}

inline bool WriteTracker::sync_tracked_static_pages() {
    return is_available() && table && refresh_tracked_pages(table->tracked_static_ranges());
}
#endif

}
