#pragma once
#include "fault_watch.h"
#include "gx2_hash.h"
#include "gx2_page_table.h"
#include "host_cores.h"
#include "host_workers.h"
#include "render_lock.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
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
#include <poll.h>
#include <sys/eventfd.h>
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
constexpr uint64_t kLaneKeys[8] = {0x27D4EB2F165667C5ull, 0x165667B19E3779F9ull, 0xC2B2AE3D27D4EB4Full,
                                   0x9E3779B97F4A7C15ull, 0x94D049BB133111EBull, 0xC4CEB9FE1A85EC53ull,
                                   0xFF51AFD7ED558CCDull, 0x85EBCA77C2B2AE63ull};
constexpr uint64_t kStripeStep = 0x9E3779B97F4A7C15ull;

inline uint64_t fold_stripes(const uint64_t (&lanes)[8], const uint8_t *tail, uint32_t tail_size, uint32_t size) {
    const uint64_t hash = hash_words(reinterpret_cast<const uint8_t *>(lanes), sizeof lanes, size);
    return tail_size ? hash_words(tail, tail_size, hash) : hash;
}

// The lanes and keys a seed starts from.
inline void seed_lanes(uint64_t seed, uint64_t (&lanes)[8]) {
    std::copy(std::begin(kLaneKeys), std::end(kLaneKeys), lanes);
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
        memcpy(words, data + n, 64);
        for (int i = 0; i < 8; ++i) {
            const uint64_t x = words[i] ^ keys[i];
            lanes[i] += uint64_t(uint32_t(x)) * (x >> 32) + words[i ^ 1];
            keys[i] += kStripeStep;
        }
    }
}

inline uint64_t hash_stripes_scalar(const uint8_t *data, uint32_t size, uint64_t seed) {
    uint64_t start[8], lanes[8];
    seed_lanes(seed, start);
    std::copy(std::begin(start), std::end(start), lanes);
    add_stripes_scalar(data, size / 64, 0, start, lanes);
    const uint32_t n = size & ~63u;
    return fold_stripes(lanes, data + n, size - n, size);
}

#if defined(__x86_64__) && defined(__GNUC__)
inline bool has_avx2() {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2");
}

__attribute__((target("avx2"))) inline void add_stripes_avx2(const uint8_t *data, size_t count, uint64_t first,
                                                             const uint64_t (&start)[8], uint64_t (&lanes)[8]) {
    const __m256i offset = _mm256_set1_epi64x(int64_t(first * kStripeStep));
    __m256i low_keys = _mm256_add_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(start)), offset);
    __m256i high_keys = _mm256_add_epi64(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(start + 4)), offset);
    __m256i low = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(lanes));
    __m256i high = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(lanes + 4));
    const __m256i step = _mm256_set1_epi64x(int64_t(kStripeStep));
    for (size_t n = 0; n < count * 64; n += 64) {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(data + n));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(data + n + 32));
        const __m256i x = _mm256_xor_si256(a, low_keys), y = _mm256_xor_si256(b, high_keys);
        low_keys = _mm256_add_epi64(low_keys, step);
        high_keys = _mm256_add_epi64(high_keys, step);
        const __m256i px = _mm256_mul_epu32(x, _mm256_srli_epi64(x, 32)),
                      py = _mm256_mul_epu32(y, _mm256_srli_epi64(y, 32));
        // Swaps the two 64-bit words of each 128-bit pair.
        low = _mm256_add_epi64(low, _mm256_add_epi64(px, _mm256_shuffle_epi32(a, _MM_SHUFFLE(1, 0, 3, 2))));
        high = _mm256_add_epi64(high, _mm256_add_epi64(py, _mm256_shuffle_epi32(b, _MM_SHUFFLE(1, 0, 3, 2))));
    }
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes), low);
    _mm256_storeu_si256(reinterpret_cast<__m256i *>(lanes + 4), high);
}

inline uint64_t hash_stripes_avx2(const uint8_t *data, uint32_t size, uint64_t seed) {
    uint64_t start[8], lanes[8];
    seed_lanes(seed, start);
    std::copy(std::begin(start), std::end(start), lanes);
    add_stripes_avx2(data, size / 64, 0, start, lanes);
    const uint32_t n = size & ~63u;
    return fold_stripes(lanes, data + n, size - n, size);
}
#elif defined(__aarch64__) && defined(__ARM_NEON) && defined(__AARCH64EL__)
inline void add_stripes_neon(const uint8_t *data, size_t count, uint64_t first, const uint64_t (&start)[8],
                             uint64_t (&lanes)[8]) {
    const uint64x2_t offset = vdupq_n_u64(first * kStripeStep), step = vdupq_n_u64(kStripeStep);
    uint64x2_t k0 = vaddq_u64(vld1q_u64(start), offset), k1 = vaddq_u64(vld1q_u64(start + 2), offset);
    uint64x2_t k2 = vaddq_u64(vld1q_u64(start + 4), offset), k3 = vaddq_u64(vld1q_u64(start + 6), offset);
    uint64x2_t s0 = vld1q_u64(lanes), s1 = vld1q_u64(lanes + 2);
    uint64x2_t s2 = vld1q_u64(lanes + 4), s3 = vld1q_u64(lanes + 6);
    auto step_pair = [&](const uint8_t *p, uint64x2_t &ka, uint64x2_t &kb, uint64x2_t &sa, uint64x2_t &sb) {
        const uint64x2_t a = vreinterpretq_u64_u8(vld1q_u8(p));
        const uint64x2_t b = vreinterpretq_u64_u8(vld1q_u8(p + 16));
        const uint32x4_t x = vreinterpretq_u32_u64(veorq_u64(a, ka));
        const uint32x4_t y = vreinterpretq_u32_u64(veorq_u64(b, kb));
        ka = vaddq_u64(ka, step);
        kb = vaddq_u64(kb, step);
        // Unzip four keyed words into matching low and high halves.
        const uint32x4_t lo = vuzp1q_u32(x, y), hi = vuzp2q_u32(x, y);
        sa = vaddq_u64(vmlal_u32(sa, vget_low_u32(lo), vget_low_u32(hi)), vextq_u64(a, a, 1));
        sb = vaddq_u64(vmlal_high_u32(sb, lo, hi), vextq_u64(b, b, 1));
    };
    for (size_t n = 0; n < count * 64; n += 64) {
        step_pair(data + n, k0, k1, s0, s1);
        step_pair(data + n + 32, k2, k3, s2, s3);
    }
    vst1q_u64(lanes, s0);
    vst1q_u64(lanes + 2, s1);
    vst1q_u64(lanes + 4, s2);
    vst1q_u64(lanes + 6, s3);
}

inline uint64_t hash_stripes_neon(const uint8_t *data, uint32_t size, uint64_t seed) {
    uint64_t start[8], lanes[8];
    seed_lanes(seed, start);
    std::copy(std::begin(start), std::end(start), lanes);
    add_stripes_neon(data, size / 64, 0, start, lanes);
    const uint32_t n = size & ~63u;
    return fold_stripes(lanes, data + n, size - n, size);
}
#endif

// Use AVX2 or NEON when available.
inline void add_stripes(const uint8_t *data, size_t count, uint64_t first, const uint64_t (&start)[8],
                        uint64_t (&lanes)[8]) {
#if defined(__x86_64__) && defined(__GNUC__)
    static const bool avx2 = has_avx2();
    if (avx2) return add_stripes_avx2(data, count, first, start, lanes);
#elif defined(__aarch64__) && defined(__ARM_NEON) && defined(__AARCH64EL__)
    return add_stripes_neon(data, count, first, start, lanes);
#endif
    add_stripes_scalar(data, count, first, start, lanes);
}

// Large ranges are summed in runs on host workers, which gives the same value as one pass.
inline uint64_t hash_stripes(const uint8_t *data, uint32_t size, uint64_t seed) {
    constexpr size_t kParallelBytes = 2u << 20, kRunStripes = (512u << 10) / 64;
    uint64_t start[8], lanes[8];
    seed_lanes(seed, start);
    std::copy(std::begin(start), std::end(start), lanes);
    const size_t stripes = size / 64;
    auto &workers = host_workers::shared();
    if (size < kParallelBytes || !workers.size()) {
        add_stripes(data, stripes, 0, start, lanes);
    } else {
        static thread_local std::vector<std::array<uint64_t, 8>> scratch;
        auto &sums = scratch;
        sums.resize((stripes + kRunStripes - 1) / kRunStripes);
        workers.parallel_for(stripes, kRunStripes, [&](size_t first, size_t end) {
            uint64_t run[8]{};
            add_stripes(data + first * 64, end - first, first, start, run);
            std::copy(std::begin(run), std::end(run), sums[first / kRunStripes].begin());
        });
        for (const auto &run : sums)
            for (int i = 0; i < 8; ++i) lanes[i] += run[i];
    }
    const uint32_t n = size & ~63u;
    return fold_stripes(lanes, data + n, size - n, size);
}

}

// A quick hash of guest memory.
// Hash values never leave the process.
inline uint64_t hash_bytes(const uint8_t *data, uint32_t size, uint64_t seed = 0) {
    return size < 64 ? hash_words(data, size, seed) : hash_impl::hash_stripes(data, size, seed);
}

inline uint64_t hash_image(uint32_t addr, uint32_t size) { return hash_bytes(MEM(addr), size); }

struct TextureSpan {
    uint32_t addr, size;

    TextureSpan page(size_t index) const {
        const uint64_t aligned = (addr & ~(kBlockBytes - 1u)) + uint64_t(index) * kBlockBytes;
        const auto begin = std::max(aligned, uint64_t(addr));
        const auto end = std::min(aligned + kBlockBytes, uint64_t(addr) + size);
        return {uint32_t(begin), uint32_t(end - begin)};
    }

    // Large allocations can share their first and last pages with a busy neighbor.
    TextureSpan interior() const {
        if (size < 2 * kBlockBytes) return *this;
        uint32_t head = -addr & (kBlockBytes - 1);
        return {addr + head, (size - head) & ~(kBlockBytes - 1)};
    }
};

// Reports whether guest pages were written since the last check. On Linux 6.4+ the default mode
// uses tiered sync+async userfaultfd write protection: cold pages live in uffd_sync (resolved by a
// leaf worker thread with zero per-frame PAGEMAP_SCAN walks), hot render-target pages demote to
// uffd_async, and hot non-target pages disarm to per-page hashing / memcmp. Setting
// RECOMP_WRITE_TRACKER=async selects the pure asynchronous WP_ASYNC fallback. Without userfaultfd, or with
// RECOMP_WRITE_TRACKER=mprotect, fault_watch.h protects the pages instead. Windows asks its write watch.
class WriteTracker {
    static constexpr size_t pages_per_group = GuestPageTable::group_pages;
    struct PageRun {
        size_t first, last;
    };
    uint8_t *base = nullptr;
    GuestPageTable *table;
#ifdef __linux__
    static constexpr size_t kTotalPages = GuestPageTable::page_count;
    static constexpr size_t kBitmapWords = kTotalPages / 64;
    static constexpr size_t kMaxFaultAroundPages = 256;
    static constexpr size_t kHotAsyncWarnThreshold = 512;
    static constexpr size_t kMaxHotAsyncPages = 4096;
    static constexpr uint8_t kTierSync = 0, kTierAsync = 1;
    static constexpr uint8_t kBrokenNone = 0, kBrokenSyncArmed = 1, kBrokenSyncReg = 2, kBrokenAsync = 3,
                             kBrokenAsyncScan = 4;

    int uffd_async = -1, uffd_sync = -1, pagemap = -1, wake_fd = -1;
    bool sync_mode = false;
    uint8_t *worker_guest_base = nullptr;
    std::atomic<bool> worker_stop{false};
    std::thread wp_worker;
    std::mutex vma_mutex;
    std::mutex fault_mutex;
    std::unique_ptr<uint64_t[]> fault_bits;
    std::array<uint64_t, 256> fault_mid{};
    std::array<std::atomic<uint64_t>, 4> fault_top{};
    std::unique_ptr<uint64_t[]> armed_sync_bits;
    std::unique_ptr<uint64_t[]> fault_around_ok_bits;
    std::unique_ptr<uint64_t[]> unprotected_sync_bits;
    std::unique_ptr<uint64_t[]> worker_failed_bits;
    std::unique_ptr<uint64_t[]> worker_unreg_bits;
    std::unique_ptr<uint64_t[]> worker_unreg_pending_bits;
    std::atomic<bool> worker_has_failures{false};
    struct PendingUnregs {
        uint64_t addrs[64];
        size_t count = 0;
    };
    uint64_t worker_last_unprotected_page = UINT64_MAX;
    size_t worker_seq_window = 1;
    std::atomic<int (*)(int, unsigned long, void *)> test_ioctl_fn{nullptr};
    std::atomic<uint64_t> sync_faults{0};
    std::atomic<uint64_t> fault_around_extra{0};

    static constexpr uint32_t slab_bytes = 2u << 20, slab_pages = slab_bytes / kBlockBytes;
    std::array<bool, GuestPageTable::page_count / slab_pages> registered_slabs{};
    bool persistent(size_t page) const { return registered_slabs[page / slab_pages]; }
    struct TextureGroup {
        uint64_t epoch{}, dirty{};
    };
    std::vector<TextureGroup> texture_groups;
    uint64_t texture_epoch = 1, texture_submission{}, texture_wait_epoch{};
    std::vector<uint8_t> page_tier;
    std::vector<uint8_t> page_wp_broken;
    std::vector<uint8_t> page_needs_sync_reg;
    size_t broken_page_count = 0;
    size_t sync_reg_missing_count = 0;
    std::vector<uint32_t> hot_async_pages;
    std::vector<PageRun> hot_async_runs;
    bool hot_async_dirty = false;
    bool warned_hot_async = false;
    std::vector<uffdio_range> scratch_registered;
    std::vector<uint32_t> scratch_drained_pages;
    std::vector<uint8_t> scratch_drained_count_fault;
    std::vector<PageRun> scratch_rearm_runs;
    std::vector<uint32_t> scratch_demote_pages;

    int do_ioctl(int fd, unsigned long req, void *arg) const {
        if (auto fn = test_ioctl_fn.load(std::memory_order_acquire)) return fn(fd, req, arg);
        return ::ioctl(fd, req, arg);
    }

    int do_ioctl_retry(int fd, unsigned long req, void *arg) const {
        for (int attempt = 0; attempt < 64; ++attempt) {
            errno = 0;
            const int rc = do_ioctl(fd, req, arg);
            if (rc >= 0) return rc;
            if (errno != EINTR && errno != EAGAIN) return rc;
        }
        return -1;
    }

    void set_needs_sync_reg(size_t p, bool missing) {
        if (p >= page_needs_sync_reg.size()) return;
        const uint8_t want = missing ? 1 : 0;
        if (page_needs_sync_reg[p] == want) return;
        page_needs_sync_reg[p] = want;
        if (want) ++sync_reg_missing_count;
        else if (sync_reg_missing_count) --sync_reg_missing_count;
    }

    bool all_slabs_registered(size_t first, size_t last) const {
        if (first >= last) return false;
        const size_t first_slab = first / slab_pages;
        const size_t last_slab = (last - 1) / slab_pages;
        if (last_slab >= registered_slabs.size()) return false;
        for (size_t s = first_slab; s <= last_slab; ++s)
            if (!registered_slabs[s]) return false;
        return true;
    }

    // True only when every page in [first, last) is currently registered in this tracker's
    // uffd_sync or uffd_async descriptor, so a coalesced PM_SCAN_WP_MATCHING scan cannot
    // observe or re-arm another tracker's uffd_async VMA in any gap.
    bool owns_range_for_coalesced_scan(size_t first, size_t last, bool all_tracked_by_caller) const {
        if (first >= last || sync_reg_missing_count != 0 || broken_page_count != 0 ||
            worker_has_failures.load(std::memory_order_acquire))
            return false;
        if (all_slabs_registered(first, last)) return true;
        return all_tracked_by_caller && last <= page_users.size();
    }

    void set_page_broken(size_t p, uint8_t kind) {
        if (p >= page_wp_broken.size()) return;
        if (!page_wp_broken[p]) ++broken_page_count;
        if (kind == kBrokenSyncReg ||
            (page_wp_broken[p] != kBrokenSyncReg && !(page_wp_broken[p] == kBrokenAsync && kind == kBrokenAsyncScan)))
            page_wp_broken[p] = kind;
    }

    void clear_page_broken(size_t p) {
        if (p < page_wp_broken.size() && page_wp_broken[p]) {
            page_wp_broken[p] = kBrokenNone;
            if (broken_page_count) --broken_page_count;
        }
    }

    bool has_any_broken_state() const {
        return broken_page_count != 0 || worker_has_failures.load(std::memory_order_acquire);
    }

    static bool bit_test(const uint64_t *bits, size_t p) { return (bits[p >> 6] & (uint64_t{1} << (p & 63))) != 0; }
    static void bit_set(uint64_t *bits, size_t p) { bits[p >> 6] |= uint64_t{1} << (p & 63); }
    static void bit_clear(uint64_t *bits, size_t p) { bits[p >> 6] &= ~(uint64_t{1} << (p & 63)); }
#endif
#ifdef _WIN32
    bool available = true;
    static constexpr bool by_fault = false;
#else
    bool by_fault = false;
    size_t host_page_bytes;
    fault_watch::Space *faults = nullptr;

    bool open_faults() {
        if (!faults) faults = fault_watch::Space::at(guest_base(), host_page_bytes);
        return faults;
    }

    // Calls apply(begin, end) for each run of pages in [first, last) that match.
    template<typename Match, typename Apply>
    static void each_run(size_t first, size_t last, Match &&match, Apply &&apply) {
        for (size_t p = first; p < last;) {
            const size_t begin = p++;
            if (!match(begin)) continue;
            while (p < last && match(p)) ++p;
            apply(begin, p);
        }
    }

    // Watches the armed pages of [first, last) that are not yet. Only those with an earlier watch may have
    // been written since anyone looked.
    bool watch_faults(size_t first, size_t last) {
        bool ok = true;
        const auto added = [&](size_t p) { return is_physically_armed(p) && !faults->is_watched(p); };
        each_run(first, last, added, [&](size_t begin, size_t end) {
            faults->watch(begin, end);
            each_run(
                begin, end, [&](size_t p) { return page_users[p] == 1; },
                [&](size_t b, size_t e) { ok &= faults->take(b, e, found); });
        });
        return ok;
    }
#endif
    std::vector<uint64_t> found;

    // Sets found to the addresses of the pages in [first, last) written since the last call.
    bool take_written(size_t first, size_t last) {
#ifdef _WIN32
        return platform::take_written_pages(guest_base() + first * kBlockBytes, (last - first) * kBlockBytes, found);
#else
        return faults->take(first, last, found);
#endif
    }

    std::vector<uint16_t> page_users;
    std::vector<uint16_t> target_users;
    std::vector<uint16_t> dl_users;
    std::vector<uint16_t> non_target_hash_users;
    std::vector<uint16_t> static_users;
    std::vector<uint8_t> hot_disarmed;
    std::vector<uint64_t> group_hot_disarmed;
    static constexpr uint64_t kHotWindowFrames = 32;
    std::vector<uint64_t> fault_last_frame;
    std::vector<uint8_t> fault_frames;
    // A hot page of static geometry is protected again after this many frames in which its bytes were
    // looked at and had not changed. The wait doubles each time the page turns hot again, as a neighbor
    // on the page may be the one writing. A long time without a fault starts it over.
    static constexpr uint16_t kMinCooldownFrames = 32, kMaxCooldownFrames = 512;
    static constexpr uint32_t kRearmsPerFrame = 64;
    std::vector<uint16_t> cooldown_frames; // Zero until the page first turns hot.
    std::vector<uint16_t> stable_frames;
    std::vector<uint64_t> stable_last_frame;
    std::vector<uint32_t> scratch_cooled_pages;
    std::vector<PageRun> scratch_cooled_runs;
    uint64_t rearm_frame{}, static_rearms{};
    uint32_t rearm_budget{};
    size_t rearm_floor{}, rearm_last{};
    std::vector<uint8_t> dl_fault_queued;
    std::vector<uint32_t> pending_dl_fault_pages;
    std::vector<uint8_t> scratch_drop_wp;
    std::vector<uint8_t> baseline_valid;
    std::vector<uint64_t> page_write;
    std::vector<uint64_t> page_observed_write;
    std::vector<uint64_t> group_write;
    uint64_t generation{};
    uint64_t scans{};
    std::atomic<uint64_t> current_frame{1};

    // Host addresses in the tracked process's guest address space.
    uint8_t *guest_base() const { return base ? base : MEM(0); }
    uint64_t page_start(uint32_t addr) const { return uint64_t(guest_base()) + (addr & ~0xFFFu); }
    uint64_t page_end(uint32_t addr, uint32_t size) const {
        return uint64_t(guest_base()) + (((uint64_t)addr + size + 0xFFF) & ~0xFFFull);
    }
    size_t page_number(uint64_t host) const { return (host - uint64_t(guest_base())) / kBlockBytes; }

    bool is_physically_armed(size_t p) const {
        return p < page_users.size() && page_users[p] > 0 &&
               (target_users[p] > 0 || dl_users[p] > 0 || !hot_disarmed[p]);
    }
    bool can_fault_around(size_t p) const {
        return p < page_users.size() && page_users[p] > 0 && target_users[p] == 0 && dl_users[p] == 0 &&
               non_target_hash_users[p] == page_users[p] && !hot_disarmed[p];
    }

    void ensure_page_capacity(size_t last) {
        if (page_users.size() >= last) return;
        page_users.resize(last);
        target_users.resize(last);
        dl_users.resize(last);
        non_target_hash_users.resize(last);
        static_users.resize(last);
        hot_disarmed.resize(last);
        fault_last_frame.resize(last);
        fault_frames.resize(last);
        cooldown_frames.resize(last);
        stable_frames.resize(last);
        stable_last_frame.resize(last);
        dl_fault_queued.resize(last);
        baseline_valid.resize(last);
        page_write.resize(last);
        page_observed_write.resize(last);
        const size_t groups = (last + pages_per_group - 1) / pages_per_group;
        group_write.resize(groups);
        group_hot_disarmed.resize(groups);
#ifdef __linux__
        texture_groups.resize(groups);
        page_tier.resize(last, kTierSync);
        page_wp_broken.resize(last, kBrokenNone);
        page_needs_sync_reg.resize(last, 0);
#endif
    }

    void clear_hot(size_t p) {
        hot_disarmed[p] = 0;
        group_hot_disarmed[p / pages_per_group] &= ~(uint64_t{1} << (p % pages_per_group));
        if (table) table->set_page_hot_disarmed(uint32_t(p), false);
    }

    void restart_cooldown(size_t p) {
        cooldown_frames[p] = std::clamp<uint16_t>(cooldown_frames[p] * 2, kMinCooldownFrames, kMaxCooldownFrames);
        stable_frames[p] = 0;
        stable_last_frame[p] = current_frame.load(std::memory_order_relaxed);
    }

    // Targets, textures and display lists on the page have checks of their own that rely on it staying hot.
    bool can_rearm_static(size_t p) const {
        return hot_disarmed[p] && stable_frames[p] >= cooldown_frames[p] &&
               stable_last_frame[p] != current_frame.load(std::memory_order_relaxed) && static_users[p] &&
               static_users[p] == page_users[p] && table->page_has_only(uint32_t(p), PageKind::StaticGeom);
    }

    // Protects the pages in scratch_cooled_pages and fills scratch_cooled_runs with those that are armed.
    void protect_cooled_pages() {
        scratch_cooled_runs.clear();
#ifdef __linux__
        if (!by_fault) {
            protect_cooled_uffd();
            return;
        }
#endif
        // Taking the pages drops the writes made while they were hot. Windows never stopped watching them.
        for (const size_t p : scratch_cooled_pages) {
#ifndef _WIN32
            faults->watch(p, p + 1);
#endif
            if (take_written(p, p + 1)) {
                clear_hot(p);
                scratch_cooled_runs.push_back({p, p + 1});
                continue;
            }
#ifndef _WIN32
            faults->release(p, p + 1);
#endif
            restart_cooldown(p);
        }
    }

#ifdef __linux__
    void protect_cooled_uffd() {
        std::lock_guard<std::mutex> vma_lock(vma_mutex);
        if (sync_mode) absorb_worker_failures_vma_locked();
        ++texture_epoch;
        PendingUnregs unregs{};
        {
            // The worker must not see a fault on these pages before armed_sync_bits is set.
            std::lock_guard<std::mutex> lock(fault_mutex);
            drain_uffd_queue_locked(unregs);
            auto registered = [&](size_t p) {
                return !sync_mode ||
                       (page_tier[p] == kTierSync && (!page_wp_broken[p] || page_wp_broken[p] == kBrokenSyncArmed) &&
                        !page_needs_sync_reg[p] && !bit_test(worker_unreg_bits.get(), p) &&
                        !bit_test(worker_unreg_pending_bits.get(), p));
            };
            const int fd = sync_mode ? uffd_sync : uffd_async;
            const uint64_t base_addr = uint64_t(guest_base());
            for (size_t i = 0; i < scratch_cooled_pages.size();) {
                const size_t first = scratch_cooled_pages[i++];
                if (!registered(first)) {
                    restart_cooldown(first);
                    continue;
                }
                size_t last = first + 1;
                while (i < scratch_cooled_pages.size() && scratch_cooled_pages[i] == last && registered(last))
                    ++last, ++i;
                uffdio_writeprotect protect{{base_addr + first * kBlockBytes, (last - first) * kBlockBytes},
                                            UFFDIO_WRITEPROTECT_MODE_WP};
                if (do_ioctl_retry(fd, UFFDIO_WRITEPROTECT, &protect) == 0) {
                    for (size_t p = first; p < last; ++p) {
                        clear_hot(p);
                        if (!sync_mode) continue;
                        if (page_wp_broken[p] == kBrokenSyncArmed) clear_page_broken(p);
                        bit_set(armed_sync_bits.get(), p);
                        update_fault_around_locked(p);
                        // An older fault is covered by the write recorded for the new baseline.
                        clear_fault_bit_locked(p);
                        bit_clear(unprotected_sync_bits.get(), p);
                    }
                    scratch_cooled_runs.push_back({first, last});
                    continue;
                }
                // Part of the run may be protected. Leave the pages hot and writable. One that stays
                // protected keeps its armed bit so the worker still resolves a fault on it, and is
                // marked broken so later watches recover protection before trusting it.
                for (size_t p = first; p < last; ++p) {
                    uffdio_writeprotect clear{{base_addr + p * kBlockBytes, kBlockBytes}, 0};
                    const bool cleared = do_ioctl_retry(fd, UFFDIO_WRITEPROTECT, &clear) == 0;
                    if (sync_mode && !cleared) {
                        bit_set(armed_sync_bits.get(), p);
                        bit_clear(fault_around_ok_bits.get(), p);
                        set_page_broken(p, kBrokenSyncArmed);
                    }
                    restart_cooldown(p);
                }
            }
        }
        if (unregs.count) {
            flush_emergency_unregs_vma_locked(unregs);
            absorb_worker_failures_vma_locked();
        }
    }

    void set_fault_bit_locked(size_t p) {
        const size_t w = p >> 6;
        fault_bits[w] |= uint64_t{1} << (p & 63);
        const size_t m = w >> 6;
        fault_mid[m] |= uint64_t{1} << (w & 63);
        const size_t t = m >> 6;
        const uint64_t next = fault_top[t].load(std::memory_order_relaxed) | (uint64_t{1} << (m & 63));
        fault_top[t].store(next, std::memory_order_release);
    }

    void clear_fault_bit_locked(size_t p) {
        const size_t w = p >> 6;
        const uint64_t bit = uint64_t{1} << (p & 63);
        if (!(fault_bits[w] & bit)) return;
        fault_bits[w] &= ~bit;
        if (!fault_bits[w]) {
            const size_t m = w >> 6;
            fault_mid[m] &= ~(uint64_t{1} << (w & 63));
            if (!fault_mid[m]) {
                const size_t t = m >> 6;
                const uint64_t next = fault_top[t].load(std::memory_order_relaxed) & ~(uint64_t{1} << (m & 63));
                fault_top[t].store(next, std::memory_order_release);
            }
        }
    }

    void update_fault_around_locked(size_t p) {
        if (bit_test(armed_sync_bits.get(), p) && can_fault_around(p)) bit_set(fault_around_ok_bits.get(), p);
        else bit_clear(fault_around_ok_bits.get(), p);
    }

    bool any_pending_sync_fault() const {
        return (fault_top[0].load(std::memory_order_acquire) | fault_top[1].load(std::memory_order_acquire) |
                fault_top[2].load(std::memory_order_acquire) | fault_top[3].load(std::memory_order_acquire)) != 0;
    }

    bool has_pending_sync_fault(size_t first, size_t last) {
        if (!sync_mode || first >= last || !any_pending_sync_fault()) return false;
        std::lock_guard<std::mutex> lock(fault_mutex);
        for (size_t p = first; p < last;) {
            const size_t w = p >> 6;
            const size_t m = w >> 6;
            const size_t t = m >> 6;
            if (!(fault_top[t].load(std::memory_order_relaxed) & (uint64_t{1} << (m & 63)))) {
                p = (m + 1) << 12;
                continue;
            }
            if (!(fault_mid[m] & (uint64_t{1} << (w & 63)))) {
                p = (w + 1) << 6;
                continue;
            }
            const size_t end = std::min(last, (w + 1) << 6);
            const uint64_t mask = (~uint64_t{} << (p & 63)) & (~uint64_t{} >> (63 - ((end - 1) & 63)));
            if (fault_bits[w] & mask) return true;
            p = end;
        }
        return false;
    }

    void ensure_hot_async_runs() {
        if (!hot_async_dirty) return;
        hot_async_dirty = false;
        hot_async_runs.clear();
        if (hot_async_pages.empty()) return;
        std::sort(hot_async_pages.begin(), hot_async_pages.end());
        hot_async_pages.erase(std::unique(hot_async_pages.begin(), hot_async_pages.end()), hot_async_pages.end());
        for (uint32_t p : hot_async_pages) {
            if (!hot_async_runs.empty() && hot_async_runs.back().last == p) hot_async_runs.back().last = size_t(p) + 1;
            else hot_async_runs.push_back({size_t(p), size_t(p) + 1});
        }
    }

    bool has_hot_async_overlap(size_t first, size_t last) {
        ensure_hot_async_runs();
        if (hot_async_runs.empty() || first >= last) return false;
        auto it = std::lower_bound(hot_async_runs.begin(), hot_async_runs.end(), first,
                                   [](const PageRun &run, size_t page) { return run.last <= page; });
        return it != hot_async_runs.end() && it->first < last;
    }

    void mark_async_runs_broken(size_t fail_first, size_t fail_end) {
        auto it = std::lower_bound(hot_async_runs.begin(), hot_async_runs.end(), fail_first,
                                   [](const PageRun &run, size_t page) { return run.last <= page; });
        for (; it != hot_async_runs.end() && it->first < fail_end; ++it) {
            const size_t sb = std::max(fail_first, it->first);
            const size_t se = std::min(fail_end, it->last);
            for (size_t q = sb; q < se; ++q) {
                if (q < page_users.size() && page_users[q] > 0 && page_tier[q] == kTierAsync && is_physically_armed(q))
                    set_page_broken(q, kBrokenAsyncScan);
            }
        }
    }

    template<typename OnDirty>
    bool scan_async_subrange(size_t run_begin, size_t run_end, bool count_faults, bool &bumped_gen, OnDirty &&on_dirty,
                             bool coalesced = false) {
        page_region regions[256];
        pm_scan_arg scan{};
        scan.size = sizeof scan;
        // When spanning multiple hot_async_runs across uffd_sync gaps, PAGE_IS_WPALLOWED selects
        // only UFFD_FEATURE_WP_ASYNC VMAs in pagemap_scan_test_walk() so uffd_sync VMAs are
        // skipped in O(1) without walking or modifying their PTEs.
        scan.flags = coalesced ? PM_SCAN_WP_MATCHING : (PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC);
        scan.vec = uintptr_t(regions);
        scan.vec_len = std::size(regions);
        scan.category_mask = coalesced ? (PAGE_IS_WPALLOWED | PAGE_IS_WRITTEN) : PAGE_IS_WRITTEN;
        scan.return_mask = PAGE_IS_WRITTEN;
        scan.end = uint64_t(guest_base()) + run_end * kBlockBytes;
        for (uint64_t start = uint64_t(guest_base()) + run_begin * kBlockBytes; start < scan.end;
             start = scan.walk_end) {
            scan.start = start;
            ++scans;
            const long found = do_ioctl_retry(pagemap, PAGEMAP_SCAN, &scan);
            if (found < 0 || scan.walk_end <= start) {
                mark_async_runs_broken(page_number(start), run_end);
                return false;
            }
            if (!found) continue;
            for (long i = 0; i < found; ++i) {
                const auto &region = regions[i];
                const auto r_first = page_number(region.start), r_last = page_number(region.end);
                for (size_t q = r_first; q < r_last;) {
                    if (q >= page_users.size() || page_users[q] == 0 || page_tier[q] != kTierAsync) {
                        ++q;
                        continue;
                    }
                    const size_t sb = q++;
                    while (q < r_last && q < page_users.size() && page_users[q] > 0 && page_tier[q] == kTierAsync) ++q;
                    if (!bumped_gen) {
                        ++generation;
                        bumped_gen = true;
                    }
                    record_write(sb, q, count_faults);
                    on_dirty(uint64_t(guest_base()) + sb * kBlockBytes, uint64_t(guest_base()) + q * kBlockBytes);
                }
            }
        }
        return true;
    }

    template<typename OnDirty>
    bool scan_async_range(size_t first, size_t last, bool count_faults, OnDirty &&on_dirty,
                          bool all_tracked_by_caller = true, bool holds_vma_lock = false) {
        ensure_hot_async_runs();
        if (hot_async_runs.empty() || first >= last) return true;
        auto it = std::lower_bound(hot_async_runs.begin(), hot_async_runs.end(), first,
                                   [](const PageRun &run, size_t page) { return run.last <= page; });
        if (it == hot_async_runs.end() || it->first >= last) return true;
        const size_t scan_first = std::max(first, it->first);
        auto last_it = it;
        for (auto next = std::next(it); next != hot_async_runs.end() && next->first < last; ++next) last_it = next;
        const size_t scan_last = std::min(last, last_it->last);
        bool bumped = false;
        if (last_it != it) {
            // Hold vma_mutex across the ownership check and coalesced PAGEMAP_SCAN so wp_worker
            // cannot emergency-unregister an intervening sync page while the scan is in flight.
            std::unique_lock<std::mutex> vma_lock;
            if (!holds_vma_lock) vma_lock = std::unique_lock<std::mutex>(vma_mutex);
            if (owns_range_for_coalesced_scan(scan_first, scan_last, all_tracked_by_caller))
                return scan_async_subrange(scan_first, scan_last, count_faults, bumped, on_dirty, /*coalesced=*/true);
            if (vma_lock.owns_lock()) vma_lock.unlock();
            bool ok = true;
            for (; it != hot_async_runs.end() && it->first < last; ++it) {
                const size_t sf = std::max(first, it->first);
                const size_t sl = std::min(last, it->last);
                ok &= scan_async_subrange(sf, sl, count_faults, bumped, on_dirty, /*coalesced=*/false);
            }
            return ok;
        }
        return scan_async_subrange(scan_first, scan_last, count_faults, bumped, on_dirty, /*coalesced=*/false);
    }

    void ensure_worker() {
        if (!sync_mode || wp_worker.joinable() || uffd_sync < 0 || wake_fd < 0) return;
        if (!worker_guest_base) worker_guest_base = guest_base();
        if (!worker_guest_base) return;
        worker_stop.store(false, std::memory_order_release);
        wp_worker = std::thread([this] { worker_loop(); });
    }

    // Strict leaf helper: called only with fault_mutex held. Touches only preallocated bitmaps,
    // worker_guest_base, and uffd_sync. Zero heap allocations, zero MEM(), zero other locks.
    // Returns true if any single-page WP clear failed and queued an emergency UNREGISTER.
    bool handle_worker_msgs_locked(const uffd_msg *msgs, size_t count, PendingUnregs &unregs) {
        const uint64_t base_addr = uint64_t(worker_guest_base);
        bool had_clear_failure = false;
        for (size_t i = 0; i < count; ++i) {
            if (msgs[i].event != UFFD_EVENT_PAGEFAULT) continue;
            const uint64_t fault_addr = msgs[i].arg.pagefault.address & ~uint64_t(kBlockBytes - 1);
            if (fault_addr < base_addr) continue;
            const uint64_t diff = (fault_addr - base_addr) / kBlockBytes;
            if (diff >= kTotalPages) continue;
            const size_t p = size_t(diff);

            if (bit_test(armed_sync_bits.get(), p)) {
                size_t run_end = p + 1;
                if (bit_test(fault_around_ok_bits.get(), p)) {
                    if (worker_last_unprotected_page != UINT64_MAX && p == worker_last_unprotected_page + 1)
                        worker_seq_window = std::min<size_t>(worker_seq_window * 2, kMaxFaultAroundPages);
                    else worker_seq_window = 1;
                    const size_t limit = std::min(kTotalPages, p + worker_seq_window);
                    while (run_end < limit && bit_test(fault_around_ok_bits.get(), run_end)) ++run_end;
                    worker_last_unprotected_page = run_end - 1;
                } else {
                    worker_seq_window = 1;
                    worker_last_unprotected_page = UINT64_MAX;
                }
                for (size_t q = p; q < run_end; ++q) {
                    bit_clear(armed_sync_bits.get(), q);
                    bit_clear(fault_around_ok_bits.get(), q);
                    set_fault_bit_locked(q);
                }
                sync_faults.fetch_add(1, std::memory_order_release);
                if (run_end - p > 1) fault_around_extra.fetch_add((run_end - p) - 1, std::memory_order_release);
                uffdio_writeprotect wp{{fault_addr, (run_end - p) * kBlockBytes}, 0};
                if (do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &wp) != 0) {
                    worker_seq_window = 1;
                    worker_last_unprotected_page = UINT64_MAX;
                    for (size_t q = p + 1; q < run_end; ++q) {
                        bit_set(armed_sync_bits.get(), q);
                        bit_set(worker_failed_bits.get(), q);
                    }
                    bool page_resolved = false;
                    if (run_end - p > 1) {
                        uffdio_writeprotect wp1{{fault_addr, kBlockBytes}, 0};
                        page_resolved = (do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &wp1) == 0);
                    }
                    if (!page_resolved) {
                        // Leave armed_sync_bits[p] cleared and queue an emergency UFFDIO_UNREGISTER
                        // outside fault_mutex so persistent WP-clear failures cannot livelock writers.
                        bit_set(worker_failed_bits.get(), p);
                        bit_set(worker_unreg_pending_bits.get(), p);
                        if (unregs.count < std::size(unregs.addrs)) unregs.addrs[unregs.count++] = fault_addr;
                        had_clear_failure = true;
                    }
                    worker_has_failures.store(true, std::memory_order_release);
                }
            } else {
                worker_seq_window = 1;
                worker_last_unprotected_page = UINT64_MAX;
                // Never issue UFFDIO_WRITEPROTECT for an unarmed, migrating, or unregistered page:
                // mwriteprotect_range does not verify ctx ownership of the VMA. UFFDIO_WAKE only
                // wakes straggler waiters on this uffd_sync descriptor and touches zero PTEs.
                uffdio_range wake_range{fault_addr, kBlockBytes};
                do_ioctl_retry(uffd_sync, UFFDIO_WAKE, &wake_range);
            }
        }
        return had_clear_failure;
    }

    bool drain_uffd_queue_once_locked(PendingUnregs &unregs, bool &had_clear_failure) {
        if (uffd_sync < 0 || !worker_guest_base) return false;
        uffd_msg msgs[64];
        for (;;) {
            const ssize_t n = ::read(uffd_sync, msgs, sizeof msgs);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                return false;
            }
            if (handle_worker_msgs_locked(msgs, size_t(n) / sizeof(uffd_msg), unregs)) had_clear_failure = true;
            return true;
        }
    }

    void drain_uffd_queue_locked(PendingUnregs &unregs) {
        bool had_clear_failure = false;
        for (int round = 0; round < 16; ++round) {
            if (!drain_uffd_queue_once_locked(unregs, had_clear_failure)) break;
            if (had_clear_failure || unregs.count >= std::size(unregs.addrs)) break;
        }
    }

    // Caller must hold vma_mutex and must not hold fault_mutex.
    void flush_emergency_unregs_vma_locked(PendingUnregs &unregs) {
        if (!unregs.count) return;
        const uint64_t base_addr = uint64_t(worker_guest_base ? worker_guest_base : guest_base());
        for (size_t i = 0; i < unregs.count; ++i) {
            const uint64_t fault_addr = unregs.addrs[i];
            const size_t p = size_t((fault_addr - base_addr) / kBlockBytes);
            bool pending = false;
            {
                std::lock_guard<std::mutex> lock(fault_mutex);
                pending = bit_test(worker_unreg_pending_bits.get(), p);
            }
            if (!pending) continue;
            uffdio_range range{fault_addr, kBlockBytes};
            const bool unreg_ok = (do_ioctl_retry(uffd_sync, UFFDIO_UNREGISTER, &range) == 0);
            // Linux 6.4..6.12 UFFDIO_UNREGISTER only wakes MISSING-mode waiters; explicitly wake
            // WP-mode waiters on this descriptor unconditionally after unregister too.
            do_ioctl_retry(uffd_sync, UFFDIO_WAKE, &range);
            {
                std::lock_guard<std::mutex> lock(fault_mutex);
                bit_clear(worker_unreg_pending_bits.get(), p);
                if (unreg_ok) {
                    bit_set(worker_unreg_bits.get(), p);
                } else {
                    bit_set(armed_sync_bits.get(), p);
                }
                bit_set(worker_failed_bits.get(), p);
                worker_has_failures.store(true, std::memory_order_release);
            }
        }
        unregs.count = 0;
    }

    // Caller must hold vma_mutex and must not hold fault_mutex.
    void absorb_worker_failures_vma_locked() {
        if (!sync_mode || !worker_has_failures.load(std::memory_order_acquire)) return;
        const uint64_t base_addr = uint64_t(worker_guest_base ? worker_guest_base : guest_base());
        for (;;) {
            PendingUnregs pending{};
            {
                std::lock_guard<std::mutex> lock(fault_mutex);
                for (size_t w = 0; w < kBitmapWords && pending.count < std::size(pending.addrs); ++w) {
                    uint64_t bits = worker_unreg_pending_bits[w];
                    while (bits && pending.count < std::size(pending.addrs)) {
                        const size_t b = size_t(std::countr_zero(bits));
                        bits &= bits - 1;
                        const size_t p = (w << 6) | b;
                        pending.addrs[pending.count++] = base_addr + p * kBlockBytes;
                    }
                }
            }
            if (!pending.count) break;
            flush_emergency_unregs_vma_locked(pending);
        }
        std::lock_guard<std::mutex> lock(fault_mutex);
        bool any_still_pending = false;
        for (size_t w = 0; w < kBitmapWords; ++w) {
            if (worker_unreg_pending_bits[w]) any_still_pending = true;
            uint64_t unreg = worker_unreg_bits[w];
            uint64_t failed = worker_failed_bits[w];
            if (!unreg && !failed) continue;
            worker_unreg_bits[w] = 0;
            worker_failed_bits[w] = 0;
            while (unreg) {
                const size_t b = size_t(std::countr_zero(unreg));
                unreg &= unreg - 1;
                const size_t p = (w << 6) | b;
                if (p < page_needs_sync_reg.size()) {
                    // Always record lost registration so final untrack() cannot double-unregister
                    // a page that another tracker already claimed after emergency unregister.
                    set_needs_sync_reg(p, true);
                    if (page_users[p] > 0 && page_tier[p] == kTierSync && is_physically_armed(p))
                        set_page_broken(p, kBrokenSyncReg);
                }
            }
            while (failed) {
                const size_t b = size_t(std::countr_zero(failed));
                failed &= failed - 1;
                const size_t p = (w << 6) | b;
                if (p < page_users.size() && page_users[p] > 0 && page_tier[p] == kTierSync && is_physically_armed(p))
                    set_page_broken(p, kBrokenSyncArmed);
            }
        }
        if (!any_still_pending) worker_has_failures.store(false, std::memory_order_release);
    }

    bool has_broken_in_range(size_t first, size_t last) {
        if (!has_any_broken_state()) return false;
        if (worker_has_failures.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> vma_lock(vma_mutex);
            absorb_worker_failures_vma_locked();
        }
        if (!broken_page_count) return false;
        const size_t end = std::min(last, page_wp_broken.size());
        for (size_t p = first; p < end; ++p)
            if (page_wp_broken[p]) return true;
        return false;
    }

    template<typename OnDirty>
    bool try_recover_broken_range_vma_locked(size_t first, size_t last, OnDirty &&on_dirty) {
        if (!sync_mode || !has_any_broken_state()) return true;
        absorb_worker_failures_vma_locked();
        if (!broken_page_count) return true;
        const uint64_t base_addr = uint64_t(worker_guest_base ? worker_guest_base : guest_base());
        const size_t end = std::min(last, page_wp_broken.size());
        bool all_ok = true;
        bool bumped = false;
        for (size_t p = first; p < end; ++p) {
            const uint8_t state = page_wp_broken[p];
            if (!state) continue;
            if (page_users[p] == 0 || !is_physically_armed(p)) {
                if (state == kBrokenSyncArmed && page_tier[p] == kTierSync && !page_needs_sync_reg[p]) {
                    bool still_armed = false;
                    PendingUnregs unregs{};
                    {
                        std::lock_guard<std::mutex> lock(fault_mutex);
                        drain_uffd_queue_locked(unregs);
                        if (bit_test(armed_sync_bits.get(), p) && !bit_test(worker_unreg_bits.get(), p) &&
                            !bit_test(worker_unreg_pending_bits.get(), p)) {
                            uffdio_writeprotect clear{{base_addr + p * kBlockBytes, kBlockBytes}, 0};
                            if (do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &clear) == 0) {
                                bit_clear(armed_sync_bits.get(), p);
                                bit_clear(fault_around_ok_bits.get(), p);
                                clear_fault_bit_locked(p);
                                bit_clear(unprotected_sync_bits.get(), p);
                            } else {
                                still_armed = true;
                            }
                        }
                    }
                    if (unregs.count) flush_emergency_unregs_vma_locked(unregs);
                    if (still_armed) {
                        all_ok = false;
                        continue;
                    }
                }
                clear_page_broken(p);
                continue;
            }
            uffdio_range range{base_addr + p * kBlockBytes, kBlockBytes};
            bool had_observed_fault = false;
            if (state == kBrokenAsync || state == kBrokenAsyncScan) {
                if (target_users[p] == 0) {
                    if (do_ioctl_retry(uffd_async, UFFDIO_UNREGISTER, &range) != 0) {
                        all_ok = false;
                        continue;
                    }
                    page_tier[p] = kTierSync;
                    std::erase(hot_async_pages, uint32_t(p));
                    hot_async_dirty = true;
                    uffdio_register reg{range, UFFDIO_REGISTER_MODE_WP, 0};
                    if (do_ioctl_retry(uffd_sync, UFFDIO_REGISTER, &reg) != 0) {
                        set_needs_sync_reg(p, true);
                        set_page_broken(p, kBrokenSyncReg);
                        all_ok = false;
                        continue;
                    }
                    set_needs_sync_reg(p, false);
                    bool armed_ok = false;
                    PendingUnregs unregs{};
                    {
                        std::lock_guard<std::mutex> lock(fault_mutex);
                        drain_uffd_queue_locked(unregs);
                        if (!bit_test(worker_unreg_bits.get(), p) && !bit_test(worker_unreg_pending_bits.get(), p)) {
                            uffdio_writeprotect wp{range, UFFDIO_WRITEPROTECT_MODE_WP};
                            if (do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &wp) == 0) {
                                bit_set(armed_sync_bits.get(), p);
                                update_fault_around_locked(p);
                                had_observed_fault =
                                    bit_test(fault_bits.get(), p) || bit_test(unprotected_sync_bits.get(), p);
                                clear_fault_bit_locked(p);
                                bit_clear(unprotected_sync_bits.get(), p);
                                armed_ok = true;
                            } else {
                                bit_clear(armed_sync_bits.get(), p);
                                bit_clear(fault_around_ok_bits.get(), p);
                            }
                        }
                    }
                    if (unregs.count) flush_emergency_unregs_vma_locked(unregs);
                    if (!armed_ok) {
                        set_page_broken(p, kBrokenSyncArmed);
                        all_ok = false;
                        continue;
                    }
                } else if (state == kBrokenAsyncScan) {
                    // Async WP remained armed when PAGEMAP_SCAN failed; retry the scan so real
                    // writes are observed and clean or still-failing pages never fabricate epochs.
                    page_region region{};
                    pm_scan_arg scan{};
                    scan.size = sizeof scan;
                    scan.flags = PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC;
                    scan.start = range.start;
                    scan.end = range.start + range.len;
                    scan.vec = uintptr_t(&region);
                    scan.vec_len = 1;
                    scan.category_mask = scan.return_mask = PAGE_IS_WRITTEN;
                    ++scans;
                    const long found = do_ioctl_retry(pagemap, PAGEMAP_SCAN, &scan);
                    if (found < 0 || scan.walk_end != scan.end) {
                        all_ok = false;
                        continue;
                    }
                    clear_page_broken(p);
                    if (found > 0) {
                        if (!bumped) {
                            ++generation;
                            bumped = true;
                        }
                        record_write(p, p + 1, /*count_faults=*/false, /*observed=*/true);
                        on_dirty(range.start, range.start + kBlockBytes);
                    }
                    continue;
                } else {
                    uffdio_writeprotect wp{range, UFFDIO_WRITEPROTECT_MODE_WP};
                    if (do_ioctl_retry(uffd_async, UFFDIO_WRITEPROTECT, &wp) != 0) {
                        all_ok = false;
                        continue;
                    }
                }
            } else {
                if (page_tier[p] == kTierAsync) {
                    clear_page_broken(p);
                    continue;
                }
                if (state == kBrokenSyncReg || page_needs_sync_reg[p]) {
                    uffdio_register reg{range, UFFDIO_REGISTER_MODE_WP, 0};
                    if (do_ioctl_retry(uffd_sync, UFFDIO_REGISTER, &reg) != 0) {
                        all_ok = false;
                        continue;
                    }
                    set_needs_sync_reg(p, false);
                }
                bool armed_ok = false;
                PendingUnregs unregs{};
                {
                    std::lock_guard<std::mutex> lock(fault_mutex);
                    drain_uffd_queue_locked(unregs);
                    if (!bit_test(worker_unreg_bits.get(), p) && !bit_test(worker_unreg_pending_bits.get(), p)) {
                        uffdio_writeprotect wp{range, UFFDIO_WRITEPROTECT_MODE_WP};
                        if (do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &wp) == 0) {
                            bit_set(armed_sync_bits.get(), p);
                            update_fault_around_locked(p);
                            had_observed_fault =
                                bit_test(fault_bits.get(), p) || bit_test(unprotected_sync_bits.get(), p);
                            clear_fault_bit_locked(p);
                            bit_clear(unprotected_sync_bits.get(), p);
                            armed_ok = true;
                        } else {
                            // Keep armed_sync_bits intact if it was already set so wp_worker can
                            // still resolve a write fault on a partially protected page, while
                            // kBrokenSyncArmed prevents callers from trusting the watch.
                            bit_clear(fault_around_ok_bits.get(), p);
                        }
                    }
                }
                if (unregs.count) flush_emergency_unregs_vma_locked(unregs);
                if (!armed_ok) {
                    all_ok = false;
                    continue;
                }
            }
            const bool had_valid_baseline = p < baseline_valid.size() && baseline_valid[p] != 0;
            clear_page_broken(p);
            if (!bumped) {
                ++generation;
                bumped = true;
            }
            record_write(p, p + 1, /*count_faults=*/false, /*observed=*/had_observed_fault || had_valid_baseline);
            on_dirty(range.start, range.start + kBlockBytes);
        }
        absorb_worker_failures_vma_locked();
        return all_ok;
    }

    template<typename OnDirty>
    bool try_recover_broken_range(size_t first, size_t last, OnDirty &&on_dirty) {
        if (!sync_mode || !has_any_broken_state()) return true;
        std::lock_guard<std::mutex> vma_lock(vma_mutex);
        return try_recover_broken_range_vma_locked(first, last, std::forward<OnDirty>(on_dirty));
    }

    void worker_loop() {
        host_cores::use_all();
        pollfd fds[2] = {
            {uffd_sync, POLLIN, 0},
            {wake_fd, POLLIN, 0},
        };
        for (;;) {
            const int rc = ::poll(fds, 2, -1);
            if (rc < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (fds[0].revents & POLLIN) {
                for (int round = 0; round < 16; ++round) {
                    if (worker_stop.load(std::memory_order_acquire)) break;
                    PendingUnregs unregs{};
                    bool more = false;
                    bool had_clear_failure = false;
                    {
                        std::lock_guard<std::mutex> lock(fault_mutex);
                        more = drain_uffd_queue_once_locked(unregs, had_clear_failure);
                    }
                    if (unregs.count) {
                        std::lock_guard<std::mutex> vma_lock(vma_mutex);
                        flush_emergency_unregs_vma_locked(unregs);
                    }
                    if (!more || had_clear_failure) break;
                }
            }
            if (fds[1].revents & POLLIN) {
                uint64_t v = 0;
                while (::read(wake_fd, &v, sizeof v) > 0) {}
            }
            if (worker_stop.load(std::memory_order_acquire)) break;
            if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        }
    }

    // Drains pending sync WP faults matching [min_page, max_page) && match_page(p), rearms
    // staying-sync pages under fault_mutex before releasing it, then demotes newly-hot target
    // pages to uffd_async outside fault_mutex, and finally records writes into page_write/table.
    // Returns false if any rearm or demotion rollback fails (leaving affected pages marked broken).
    template<typename Match, typename OnDirty>
    bool sync_drain_matching_impl(Match &&match_page, size_t min_page, size_t max_page, bool count_faults,
                                  OnDirty &&on_dirty, bool holds_vma_lock) {
        if (!sync_mode || min_page >= max_page) return true;
        max_page = std::min(max_page, kTotalPages);
        if (min_page >= max_page || !any_pending_sync_fault()) return true;

        scratch_drained_pages.clear();
        scratch_drained_count_fault.clear();
        scratch_rearm_runs.clear();
        scratch_demote_pages.clear();

        bool drain_ok = true;
        const uint64_t cur_frame = current_frame.load(std::memory_order_relaxed);
        const uint64_t base_addr = uint64_t(worker_guest_base ? worker_guest_base : guest_base());
        PendingUnregs unregs{};
        {
            std::lock_guard<std::mutex> lock(fault_mutex);
            drain_uffd_queue_locked(unregs);
            const size_t t_begin = min_page >> 18;
            const size_t t_end = (max_page - 1) >> 18;
            for (size_t t = t_begin; t <= t_end; ++t) {
                uint64_t tmask = fault_top[t].load(std::memory_order_relaxed);
                if (!tmask) continue;
                const size_t m_lo = (t == t_begin) ? ((min_page >> 12) & 63) : 0;
                const size_t m_hi = (t == t_end) ? (((max_page - 1) >> 12) & 63) : 63;
                tmask &= (~uint64_t{} << m_lo) & (~uint64_t{} >> (63 - m_hi));
                while (tmask) {
                    const size_t mb = size_t(std::countr_zero(tmask));
                    tmask &= tmask - 1;
                    const size_t m = (t << 6) | mb;
                    uint64_t mmask = fault_mid[m];
                    const size_t w_lo = (m == (min_page >> 12)) ? ((min_page >> 6) & 63) : 0;
                    const size_t w_hi = (m == ((max_page - 1) >> 12)) ? (((max_page - 1) >> 6) & 63) : 63;
                    mmask &= (~uint64_t{} << w_lo) & (~uint64_t{} >> (63 - w_hi));
                    while (mmask) {
                        const size_t wb = size_t(std::countr_zero(mmask));
                        mmask &= mmask - 1;
                        const size_t w = (m << 6) | wb;
                        uint64_t bits = fault_bits[w];
                        const size_t b_lo = (w == (min_page >> 6)) ? (min_page & 63) : 0;
                        const size_t b_hi = (w == ((max_page - 1) >> 6)) ? ((max_page - 1) & 63) : 63;
                        bits &= (~uint64_t{} << b_lo) & (~uint64_t{} >> (63 - b_hi));
                        uint64_t cleared = 0;
                        while (bits) {
                            const size_t b = size_t(std::countr_zero(bits));
                            bits &= bits - 1;
                            const size_t p = (w << 6) | b;
                            if (!match_page(p)) continue;
                            cleared |= uint64_t{1} << b;
                            const bool was_unprotected = bit_test(unprotected_sync_bits.get(), p);
                            if (was_unprotected) bit_clear(unprotected_sync_bits.get(), p);
                            if (p >= page_users.size() || page_users[p] == 0 || page_tier[p] != kTierSync) continue;
                            const bool do_count = count_faults && !was_unprotected;
                            scratch_drained_pages.push_back(uint32_t(p));
                            scratch_drained_count_fault.push_back(do_count ? 1 : 0);

                            if (page_needs_sync_reg[p] || bit_test(worker_unreg_bits.get(), p) ||
                                bit_test(worker_unreg_pending_bits.get(), p)) {
                                bit_clear(armed_sync_bits.get(), p);
                                bit_clear(fault_around_ok_bits.get(), p);
                                if (is_physically_armed(p)) {
                                    set_page_broken(p, kBrokenSyncReg);
                                    drain_ok = false;
                                }
                                continue;
                            }

                            uint8_t next_ff = fault_frames[p];
                            if (do_count && fault_last_frame[p] != cur_frame) {
                                if (fault_last_frame[p] != 0 && cur_frame > fault_last_frame[p] &&
                                    cur_frame - fault_last_frame[p] <= kHotWindowFrames) {
                                    if (next_ff < 255) ++next_ff;
                                } else {
                                    next_ff = 1;
                                }
                            }
                            const bool will_hot_disarm = hot_disarmed[p] || (do_count && next_ff >= 2);
                            const bool will_stay_armed = target_users[p] > 0 || dl_users[p] > 0 || !will_hot_disarm;
                            const bool will_demote_async =
                                do_count && target_users[p] > 0 && next_ff >= 3 && !page_wp_broken[p] &&
                                !bit_test(armed_sync_bits.get(), p) &&
                                hot_async_pages.size() + scratch_demote_pages.size() < kMaxHotAsyncPages;
                            if (will_demote_async) {
                                scratch_demote_pages.push_back(uint32_t(p));
                            } else if (will_stay_armed) {
                                if (!bit_test(armed_sync_bits.get(), p)) {
                                    if (!scratch_rearm_runs.empty() && scratch_rearm_runs.back().last == p)
                                        scratch_rearm_runs.back().last = p + 1;
                                    else scratch_rearm_runs.push_back({p, p + 1});
                                    bit_set(armed_sync_bits.get(), p);
                                }
                                update_fault_around_locked(p);
                            }
                        }
                        if (cleared) {
                            fault_bits[w] &= ~cleared;
                            if (!fault_bits[w]) {
                                fault_mid[m] &= ~(uint64_t{1} << wb);
                                if (!fault_mid[m]) {
                                    const uint64_t next_top =
                                        fault_top[t].load(std::memory_order_relaxed) & ~(uint64_t{1} << mb);
                                    fault_top[t].store(next_top, std::memory_order_release);
                                }
                            }
                        }
                    }
                }
            }
            for (const auto &run : scratch_rearm_runs) {
                uffdio_writeprotect protect{{base_addr + run.first * kBlockBytes, (run.last - run.first) * kBlockBytes},
                                            UFFDIO_WRITEPROTECT_MODE_WP};
                if (do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &protect) != 0) {
                    drain_ok = false;
                    for (size_t q = run.first; q < run.last; ++q) {
                        bit_clear(armed_sync_bits.get(), q);
                        bit_clear(fault_around_ok_bits.get(), q);
                        set_page_broken(q, kBrokenSyncArmed);
                    }
                }
            }
        }

        if (unregs.count || !scratch_demote_pages.empty()) {
            std::unique_lock<std::mutex> vma_lock;
            if (!holds_vma_lock) vma_lock = std::unique_lock<std::mutex>(vma_mutex);
            if (unregs.count) {
                flush_emergency_unregs_vma_locked(unregs);
                absorb_worker_failures_vma_locked();
            }
            // Demote newly-hot target pages from uffd_sync -> uffd_async one page at a time
            // outside fault_mutex so every UFFDIO_UNREGISTER / UFFDIO_REGISTER covers one VMA
            // (atomic, zero partial-VMA failure or foreign-tracker unregister on Linux 6.4..6.17).
            for (uint32_t q : scratch_demote_pages) {
                if (page_needs_sync_reg[q]) {
                    drain_ok = false;
                    set_page_broken(q, kBrokenSyncReg);
                    continue;
                }
                uffdio_range r1{base_addr + size_t(q) * kBlockBytes, kBlockBytes};
                bool need_sync_reg = false;
                if (do_ioctl_retry(uffd_sync, UFFDIO_UNREGISTER, &r1) == 0) {
                    do_ioctl_retry(uffd_sync, UFFDIO_WAKE, &r1);
                    uffdio_register reg{r1, UFFDIO_REGISTER_MODE_WP, 0};
                    if (do_ioctl_retry(uffd_async, UFFDIO_REGISTER, &reg) == 0) {
                        uffdio_writeprotect wp{r1, UFFDIO_WRITEPROTECT_MODE_WP};
                        if (do_ioctl_retry(uffd_async, UFFDIO_WRITEPROTECT, &wp) == 0) {
                            page_tier[q] = kTierAsync;
                            clear_page_broken(q);
                            hot_async_pages.push_back(q);
                            hot_async_dirty = true;
                            continue;
                        }
                        // This tracker owns q in uffd_async (UFFDIO_REGISTER returned 0).
                        if (do_ioctl_retry(uffd_async, UFFDIO_UNREGISTER, &r1) != 0) {
                            drain_ok = false;
                            page_tier[q] = kTierAsync;
                            hot_async_pages.push_back(q);
                            hot_async_dirty = true;
                            set_page_broken(q, kBrokenAsync);
                            continue;
                        }
                    }
                    need_sync_reg = true;
                }
                if (need_sync_reg) {
                    uffdio_register back{r1, UFFDIO_REGISTER_MODE_WP, 0};
                    if (do_ioctl_retry(uffd_sync, UFFDIO_REGISTER, &back) != 0) {
                        drain_ok = false;
                        set_needs_sync_reg(q, true);
                        set_page_broken(q, kBrokenSyncReg);
                        continue;
                    }
                    set_needs_sync_reg(q, false);
                }
                PendingUnregs rb_unregs{};
                {
                    std::lock_guard<std::mutex> lock(fault_mutex);
                    drain_uffd_queue_locked(rb_unregs);
                    const bool lost = page_needs_sync_reg[q] || bit_test(worker_unreg_bits.get(), q) ||
                                      bit_test(worker_unreg_pending_bits.get(), q);
                    uffdio_writeprotect wp1{r1, UFFDIO_WRITEPROTECT_MODE_WP};
                    if (!lost && do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &wp1) == 0) {
                        bit_set(armed_sync_bits.get(), q);
                        update_fault_around_locked(q);
                    } else {
                        drain_ok = false;
                        bit_clear(armed_sync_bits.get(), q);
                        bit_clear(fault_around_ok_bits.get(), q);
                        set_page_broken(q, lost ? kBrokenSyncReg : kBrokenSyncArmed);
                    }
                }
                if (rb_unregs.count) flush_emergency_unregs_vma_locked(rb_unregs);
            }
            if (worker_has_failures.load(std::memory_order_acquire)) absorb_worker_failures_vma_locked();
        }
        if (!warned_hot_async && hot_async_pages.size() >= kHotAsyncWarnThreshold) {
            warned_hot_async = true;
            std::fprintf(stderr, "gx2: WriteTracker hot_async_pages reached %zu pages\n", hot_async_pages.size());
        }

        if (!scratch_drained_pages.empty()) {
            ++generation;
            for (size_t i = 0; i < scratch_drained_pages.size();) {
                const size_t run_first = scratch_drained_pages[i];
                const bool do_count = scratch_drained_count_fault[i] != 0;
                size_t run_last = run_first + 1;
                ++i;
                while (i < scratch_drained_pages.size() && scratch_drained_pages[i] == run_last &&
                       (scratch_drained_count_fault[i] != 0) == do_count) {
                    ++run_last;
                    ++i;
                }
                record_write(run_first, run_last, do_count);
                on_dirty(base_addr + run_first * kBlockBytes, base_addr + run_last * kBlockBytes);
            }
        }
        return drain_ok;
    }

    template<typename OnDirty>
    bool sync_drain_range(size_t first, size_t last, bool count_faults, OnDirty &&on_dirty) {
        return sync_drain_matching_impl([](size_t) { return true; }, first, last, count_faults,
                                        std::forward<OnDirty>(on_dirty), /*holds_vma_lock=*/false);
    }

    template<typename OnDirty>
    bool sync_drain_range_vma_locked(size_t first, size_t last, bool count_faults, OnDirty &&on_dirty) {
        return sync_drain_matching_impl([](size_t) { return true; }, first, last, count_faults,
                                        std::forward<OnDirty>(on_dirty), /*holds_vma_lock=*/true);
    }
#endif

    void record_write(size_t first, size_t last, bool count_faults = true, bool observed = true) {
        std::fill(baseline_valid.begin() + first, baseline_valid.begin() + last, 0);
        std::fill(page_write.begin() + first, page_write.begin() + last, generation);
        if (observed) std::fill(page_observed_write.begin() + first, page_observed_write.begin() + last, generation);
        std::fill(group_write.begin() + first / pages_per_group, group_write.begin() + (last - 1) / pages_per_group + 1,
                  generation);
        if (table) table->mark_dirty_pages(uint32_t(first), uint32_t(last), generation, false);
        if (!count_faults) return;
        size_t disarm_begin = last;
        auto flush_disarm = [&](size_t end) {
            if (disarm_begin >= end) return;
#ifdef __linux__
            if (!sync_mode && !by_fault) {
                uffdio_writeprotect protect{
                    {uint64_t(guest_base()) + disarm_begin * kBlockBytes, (end - disarm_begin) * kBlockBytes}, 0};
                do_ioctl_retry(uffd_async, UFFDIO_WRITEPROTECT, &protect);
            }
            ++texture_epoch;
#endif
#ifndef _WIN32
            if (by_fault) faults->release(disarm_begin, end);
#endif
            disarm_begin = last;
        };
        const uint64_t cur_frame = current_frame.load(std::memory_order_relaxed);
        for (size_t p = first; p < last; ++p) {
            if (fault_last_frame[p] != cur_frame) {
                if (!hot_disarmed[p] && fault_last_frame[p] != 0 && cur_frame > fault_last_frame[p] &&
                    cur_frame - fault_last_frame[p] > kMaxCooldownFrames)
                    cooldown_frames[p] = 0;
                if (fault_last_frame[p] != 0 && cur_frame > fault_last_frame[p] &&
                    cur_frame - fault_last_frame[p] <= kHotWindowFrames) {
                    if (fault_frames[p] < 255) ++fault_frames[p];
                } else {
                    fault_frames[p] = 1;
                }
                fault_last_frame[p] = cur_frame;
            }
            if (fault_frames[p] >= 2 && !hot_disarmed[p]) {
                hot_disarmed[p] = 1;
                group_hot_disarmed[p / pages_per_group] |= uint64_t{1} << (p % pages_per_group);
                if (table) table->set_page_hot_disarmed(uint32_t(p), true);
                restart_cooldown(p);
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
    using IoctlFn = int (*)(int, unsigned long, void *);
    void set_test_ioctl(IoctlFn fn) {
#ifdef __linux__
        std::lock_guard<std::mutex> vma_lock(vma_mutex);
        std::lock_guard<std::mutex> lock(fault_mutex);
        test_ioctl_fn.store(fn, std::memory_order_release);
#else
        (void)fn;
#endif
    }
    // Tests pass host_page_bytes to stand in for a host with larger pages.
    explicit WriteTracker(uint8_t *base = nullptr, GuestPageTable *table = nullptr,
                          [[maybe_unused]] size_t host_page_bytes = 0)
        : base(base), table(table) {
#ifndef _WIN32
        this->host_page_bytes = host_page_bytes;
        by_fault = true;
#endif
#ifdef __linux__
        const char *mode_env = std::getenv("RECOMP_WRITE_TRACKER");
        if ((mode_env && !std::strcmp(mode_env, "mprotect")) || sysconf(_SC_PAGESIZE) != kBlockBytes) return;
        uffd_async = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
        uffdio_api async_api{UFFD_API, UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED, 0};
        if (uffd_async >= 0 && ioctl(uffd_async, UFFDIO_API, &async_api) == 0)
            pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
        if (pagemap < 0) {
            if (uffd_async >= 0) {
                ::close(uffd_async);
                uffd_async = -1;
            }
            return;
        }
        by_fault = false;
        const bool want_sync = !mode_env || std::strcmp(mode_env, "async") != 0;
        if (want_sync) {
            uffd_sync = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
            uffdio_api sync_api{UFFD_API, UFFD_FEATURE_PAGEFAULT_FLAG_WP | UFFD_FEATURE_WP_UNPOPULATED, 0};
            if (uffd_sync >= 0 && ioctl(uffd_sync, UFFDIO_API, &sync_api) == 0)
                wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
            if (wake_fd >= 0) {
                sync_mode = true;
                fault_bits = std::make_unique<uint64_t[]>(kBitmapWords);
                armed_sync_bits = std::make_unique<uint64_t[]>(kBitmapWords);
                fault_around_ok_bits = std::make_unique<uint64_t[]>(kBitmapWords);
                unprotected_sync_bits = std::make_unique<uint64_t[]>(kBitmapWords);
                worker_failed_bits = std::make_unique<uint64_t[]>(kBitmapWords);
                worker_unreg_bits = std::make_unique<uint64_t[]>(kBitmapWords);
                worker_unreg_pending_bits = std::make_unique<uint64_t[]>(kBitmapWords);
                scratch_drained_pages.reserve(4096);
                scratch_drained_count_fault.reserve(4096);
                scratch_rearm_runs.reserve(512);
                scratch_demote_pages.reserve(512);
                hot_async_pages.reserve(512);
                hot_async_runs.reserve(512);
            } else {
                if (uffd_sync >= 0) {
                    ::close(uffd_sync);
                    uffd_sync = -1;
                }
            }
        }
#endif
    }
    WriteTracker(const WriteTracker &) = delete;
    WriteTracker &operator=(const WriteTracker &) = delete;
    bool is_available() const {
#ifdef __linux__
        return by_fault || pagemap >= 0;
#elif defined(_WIN32)
        return available;
#else
        return by_fault;
#endif
    }
    // Whether writes are caught by protecting pages with mprotect.
    bool uses_mprotect() const { return by_fault; }
    bool refresh_tracked_pages(std::span<const GuestPageTable::PageRange> ranges);
    bool sync_tracked_static_pages();
    void publish(TextureSpan span);
    void close() {
#ifdef _WIN32
        available = false;
#else
        if (by_fault && faults)
            each_run(
                0, page_users.size(), [&](size_t p) { return page_users[p] != 0; },
                [&](size_t begin, size_t end) {
                    faults->release(begin, end);
                    faults->unclaim(begin, end);
                });
        by_fault = false;
#endif
#ifdef __linux__
        if (wp_worker.joinable()) {
            worker_stop.store(true, std::memory_order_release);
            if (wake_fd >= 0) {
                const uint64_t one = 1;
                if (::write(wake_fd, &one, sizeof one) < 0) {}
            }
            wp_worker.join();
        }
        if (pagemap >= 0) {
            ::close(pagemap);
            pagemap = -1;
        }
        if (uffd_sync >= 0) {
            ::close(uffd_sync);
            uffd_sync = -1;
        }
        if (uffd_async >= 0) {
            ::close(uffd_async);
            uffd_async = -1;
        }
        if (wake_fd >= 0) {
            ::close(wake_fd);
            wake_fd = -1;
        }
        sync_mode = false;
        registered_slabs.fill(false);
        broken_page_count = 0;
        sync_reg_missing_count = 0;
        std::fill(page_wp_broken.begin(), page_wp_broken.end(), kBrokenNone);
        std::fill(page_needs_sync_reg.begin(), page_needs_sync_reg.end(), 0);
        worker_has_failures.store(false, std::memory_order_release);
#endif
    }
    ~WriteTracker() { close(); }

#ifdef __linux__
    // Only the renderer owns a process's mappings. Standalone trackers can share a
    // mapping, so they register exact ranges, as do watches outside these arenas.
    void register_arenas() {
        if (!base || !is_available() || by_fault) return;
        if (sync_mode) ensure_worker();
        std::lock_guard<std::mutex> vma_lock(vma_mutex);
        const int reg_fd = sync_mode ? uffd_sync : uffd_async;
        auto mapped = [&](uint32_t addr) {
            return uintptr_t(mapped_memory(addr, slab_bytes)) == uintptr_t(base) + addr;
        };
        for (size_t i = 0; i < registered_slabs.size();) {
            const auto begin = i;
            while (i < registered_slabs.size() && mapped(i * slab_bytes)) ++i;
            if (i != begin) {
                uffdio_register reg{
                    {uint64_t(base) + begin * slab_bytes, (i - begin) * slab_bytes}, UFFDIO_REGISTER_MODE_WP, 0};
                if (do_ioctl_retry(reg_fd, UFFDIO_REGISTER, &reg) == 0)
                    std::fill(registered_slabs.begin() + begin, registered_slabs.begin() + i, true);
            }
            ++i;
        }
    }
#endif

    void set_frame(uint64_t f) { current_frame.store(f ? f : 1, std::memory_order_relaxed); }
    uint64_t frame() const { return current_frame.load(std::memory_order_relaxed); }
    bool is_page_broken(size_t page) {
#ifdef __linux__
        if (sync_mode && worker_has_failures.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> vma_lock(vma_mutex);
            absorb_worker_failures_vma_locked();
        }
        return page < page_wp_broken.size() && page_wp_broken[page] != kBrokenNone;
#else
        (void)page;
        return false;
#endif
    }
    bool is_hot_disarmed(size_t page) const { return page < hot_disarmed.size() && hot_disarmed[page] != 0; }
    bool range_has_hot_disarmed(TextureSpan span) const {
        if (!span.size || hot_disarmed.empty()) return false;
        const size_t first = span.addr / kBlockBytes;
        const size_t last =
            std::min<size_t>((uint64_t(span.addr) + span.size + kBlockBytes - 1) / kBlockBytes, hot_disarmed.size());
        for (size_t p = first; p < last;) {
            const size_t group = p / pages_per_group;
            const size_t end = std::min(last, (group + 1) * pages_per_group);
            const uint64_t mask =
                (~uint64_t{} << (p % pages_per_group)) & (~uint64_t{} >> (63 - (end - 1) % pages_per_group));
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
        const size_t last =
            std::min<size_t>((uint64_t(span.addr) + span.size + kBlockBytes - 1) / kBlockBytes, page_users.size());
        for (size_t p = first; p < last; ++p) {
            if (page_users[p] || dl_users[p]) continue;
            fault_frames[p] = 0;
            fault_last_frame[p] = 0;
            cooldown_frames[p] = 0;
            if (hot_disarmed[p]) clear_hot(p);
        }
    }

    // Drains writes from a replay rewind without counting them as guest faults, re-arms tracked
    // pages, and clears the prior pass's fault window so separate passes cannot combine into a hot
    // disarm.
    void finish_rewind() {
        if (!is_available()) return;
        const size_t pages = page_users.size();
        if (!pages) return;
#ifdef __linux__
        invalidate_texture_checks();
        if (sync_mode) {
            auto ignore = [](uint64_t, uint64_t) {};
            try_recover_broken_range(0, pages, ignore);
            sync_drain_range(0, pages, /*count_faults=*/false, ignore);
            scan_async_range(0, pages, /*count_faults=*/false, ignore, /*all_tracked_by_caller=*/false);
            std::fill(fault_frames.begin(), fault_frames.end(), 0);
            std::fill(fault_last_frame.begin(), fault_last_frame.end(), 0);
            return;
        }
#endif
        constexpr size_t max_chunk_pages = (UINT32_MAX & ~(kBlockBytes - 1u)) / kBlockBytes;
        for (size_t p = 0; p < pages;) {
            if (!page_users[p]) {
                ++p;
                continue;
            }
            const size_t begin = p++;
            while (p < pages && page_users[p] && (p - begin) < max_chunk_pages) ++p;
            written_impl({uint32_t(begin * kBlockBytes), uint32_t((p - begin) * kBlockBytes)}, nullptr, nullptr,
                         /*count_faults=*/false);
        }
        std::fill(fault_frames.begin(), fault_frames.end(), 0);
        std::fill(fault_last_frame.begin(), fault_last_frame.end(), 0);
    }

    // Notes what a check of static geometry found on the hot pages in [first, last). A frame counts once,
    // and a change anywhere in it starts the wait over.
    void observe_static_pages(size_t first, size_t last, bool unchanged) {
        const uint64_t cur_frame = current_frame.load(std::memory_order_relaxed);
        for (size_t p = first; p < std::min(last, hot_disarmed.size()); ++p) {
            if (!hot_disarmed[p]) continue;
            if (!unchanged) stable_frames[p] = 0;
            else if (stable_last_frame[p] != cur_frame && stable_frames[p] < kMaxCooldownFrames) ++stable_frames[p];
            stable_last_frame[p] = cur_frame;
        }
    }

    // Protects the cooled static pages of the span again. They count as written, so every buffer on them
    // is checked against bytes read after this call before it is reused without a check.
    bool rearm_static_pages(TextureSpan span) {
        if (!table || !is_available() || !span.size) return false;
        const uint64_t cur_frame = current_frame.load(std::memory_order_relaxed);
        if (rearm_frame != cur_frame) {
            rearm_frame = cur_frame;
            rearm_floor = rearm_budget == 0 ? rearm_last : 0;
            rearm_last = 0;
            rearm_budget = kRearmsPerFrame;
        }
        const size_t first = span.addr / kBlockBytes;
        const size_t last =
            std::min<size_t>((uint64_t(span.addr) + span.size + kBlockBytes - 1) / kBlockBytes, page_users.size());
        scratch_cooled_pages.clear();
        for (size_t p = std::max(first, rearm_floor); p < last && rearm_budget; ++p) {
            if (!can_rearm_static(p)) continue;
            scratch_cooled_pages.push_back(uint32_t(p));
            rearm_last = std::max(rearm_last, p + 1);
            --rearm_budget;
        }
        if (scratch_cooled_pages.empty()) return false;
        protect_cooled_pages();
        if (scratch_cooled_runs.empty()) return false;
        ++generation;
        for (const auto &run : scratch_cooled_runs) {
            static_rearms += run.last - run.first;
            record_write(run.first, run.last, /*count_faults=*/false, /*observed=*/false);
            for (size_t p = run.first; p < run.last; ++p) {
                // One fault in the next frames turns the page hot again.
                fault_frames[p] = 1;
                fault_last_frame[p] = cur_frame - 1;
            }
        }
        return true;
    }
    uint64_t static_rearm_count() const { return static_rearms; }

    // Starts tracking a range. Returns false when it cannot be tracked.
    bool track(TextureSpan span, uint64_t *seen = nullptr, WatchKind kind = WatchKind::Other) {
        auto [addr, size] = span;
        if (!is_available() || !size || uint64_t(addr) + size > (1ull << 32)) return false;
        uint64_t start = page_start(addr), end = page_end(addr, size);
        size_t first = page_number(start), last = page_number(end);
        ensure_page_capacity(last);
        for (size_t p = first; p < last; ++p) {
            if ((!seen && page_users[p]) || page_users[p] == UINT16_MAX) return false;
            if (kind == WatchKind::Target && target_users[p] == UINT16_MAX) return false;
            if (kind == WatchKind::DisplayList && dl_users[p] == UINT16_MAX) return false;
            if ((kind == WatchKind::StaticGeom || kind == WatchKind::Texture) && non_target_hash_users[p] == UINT16_MAX)
                return false;
        }
#ifndef _WIN32
        if (by_fault) {
            if (!open_faults()) return false;
            for (size_t p = first; p < last; ++p)
                if (!page_users[p] && faults->is_claimed(p)) return false;
            faults->claim(first, last);
        }
#endif
#ifdef __linux__
        if (sync_mode) ensure_worker();
        std::unique_lock<std::mutex> vma_lock(vma_mutex);
        ++texture_epoch;
        if (sync_mode) {
            absorb_worker_failures_vma_locked();
            // Finish any deferred reverse migration left stuck in kTierAsync after an earlier
            // failed UFFDIO_UNREGISTER(uffd_async) before registering uffd_sync.
            for (size_t q = first; q < last; ++q) {
                if (page_tier[q] != kTierAsync || target_users[q] != 0) continue;
                uffdio_range r1{start + (q - first) * kBlockBytes, kBlockBytes};
                if (do_ioctl_retry(uffd_async, UFFDIO_UNREGISTER, &r1) == 0) {
                    page_tier[q] = kTierSync;
                    std::erase(hot_async_pages, uint32_t(q));
                    hot_async_dirty = true;
                    if (persistent(q) || page_users[q] > 0) {
                        set_needs_sync_reg(q, true);
                        if (page_users[q] > 0 && is_physically_armed(q)) set_page_broken(q, kBrokenSyncReg);
                    } else {
                        set_needs_sync_reg(q, false);
                    }
                } else {
                    return false;
                }
            }
        }
        auto needs_reg = [&](size_t p) -> bool {
            if (sync_mode) {
                if (page_tier[p] != kTierSync) return false;
                return page_needs_sync_reg[p] != 0 || (!page_users[p] && !persistent(p));
            }
            return !page_users[p] && !persistent(p);
        };
        scratch_registered.clear();
        if (sync_mode) {
            // Register one page at a time in sync_mode so every UFFDIO_REGISTER covers one VMA:
            // failures leave no partial prefix and never unregister a foreign tracker on Linux 6.4..6.17.
            for (size_t p = first; p < last; ++p) {
                if (!needs_reg(p)) continue;
                uffdio_register reg{{start + (p - first) * kBlockBytes, kBlockBytes}, UFFDIO_REGISTER_MODE_WP, 0};
                if (do_ioctl_retry(uffd_sync, UFFDIO_REGISTER, &reg) != 0) {
                    for (auto range : scratch_registered) {
                        const size_t q = page_number(range.start);
                        if (!persistent(q) && page_users[q] == 0) {
                            bool was_armed = false;
                            {
                                std::lock_guard<std::mutex> lock(fault_mutex);
                                was_armed = bit_test(armed_sync_bits.get(), q);
                                bit_clear(armed_sync_bits.get(), q);
                                bit_clear(fault_around_ok_bits.get(), q);
                            }
                            const bool ok_u = (do_ioctl_retry(uffd_sync, UFFDIO_UNREGISTER, &range) == 0);
                            do_ioctl_retry(uffd_sync, UFFDIO_WAKE, &range);
                            std::lock_guard<std::mutex> lock(fault_mutex);
                            if (ok_u) {
                                set_needs_sync_reg(q, false);
                                bit_clear(armed_sync_bits.get(), q);
                                bit_clear(worker_unreg_pending_bits.get(), q);
                                bit_clear(worker_unreg_bits.get(), q);
                                bit_clear(worker_failed_bits.get(), q);
                                clear_fault_bit_locked(q);
                            } else if (was_armed) {
                                bit_set(armed_sync_bits.get(), q);
                            }
                        }
                    }
                    return false;
                }
                set_needs_sync_reg(p, false);
                scratch_registered.push_back(reg.range);
            }
        } else if (!by_fault) {
            for (size_t p = first; p < last;) {
                if (!needs_reg(p)) {
                    ++p;
                    continue;
                }
                const size_t begin = p++;
                while (p < last && needs_reg(p)) ++p;
                uffdio_register reg{
                    {start + (begin - first) * kBlockBytes, (p - begin) * kBlockBytes}, UFFDIO_REGISTER_MODE_WP, 0};
                if (do_ioctl_retry(uffd_async, UFFDIO_REGISTER, &reg) != 0) {
                    for (auto range : scratch_registered) do_ioctl_retry(uffd_async, UFFDIO_UNREGISTER, &range);
                    return false;
                }
                scratch_registered.push_back(reg.range);
            }
        }
#endif
        for (size_t p = first; p < last; ++p) {
            ++page_users[p];
            if (kind == WatchKind::Target) ++target_users[p];
            else if (kind == WatchKind::DisplayList) ++dl_users[p];
            else if (kind == WatchKind::StaticGeom || kind == WatchKind::Texture) ++non_target_hash_users[p];
            if (kind == WatchKind::StaticGeom) ++static_users[p];
        }
#ifdef __linux__
        if (sync_mode) {
            auto ignore = [](uint64_t, uint64_t) {};
            bool ok = try_recover_broken_range_vma_locked(first, last, ignore);
            ok &= sync_drain_range_vma_locked(first, last, /*count_faults=*/true, ignore);
            const uint64_t base_addr = uint64_t(worker_guest_base ? worker_guest_base : guest_base());
            if (ok) {
                PendingUnregs unregs{};
                {
                    std::lock_guard<std::mutex> lock(fault_mutex);
                    drain_uffd_queue_locked(unregs);
                    for (size_t p = first; p < last;) {
                        if (page_tier[p] != kTierSync || !is_physically_armed(p) ||
                            bit_test(armed_sync_bits.get(), p)) {
                            update_fault_around_locked(p);
                            ++p;
                            continue;
                        }
                        if (page_needs_sync_reg[p] || bit_test(worker_unreg_bits.get(), p) ||
                            bit_test(worker_unreg_pending_bits.get(), p)) {
                            set_page_broken(p, kBrokenSyncReg);
                            ok = false;
                            break;
                        }
                        const size_t run_begin = p++;
                        while (p < last && page_tier[p] == kTierSync && is_physically_armed(p) &&
                               !bit_test(armed_sync_bits.get(), p) && !page_needs_sync_reg[p] &&
                               !bit_test(worker_unreg_bits.get(), p) && !bit_test(worker_unreg_pending_bits.get(), p))
                            ++p;
                        uffdio_writeprotect protect{
                            {base_addr + run_begin * kBlockBytes, (p - run_begin) * kBlockBytes},
                            UFFDIO_WRITEPROTECT_MODE_WP};
                        if (do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &protect) != 0) {
                            for (size_t q = run_begin; q < p; ++q) {
                                bit_clear(armed_sync_bits.get(), q);
                                bit_clear(fault_around_ok_bits.get(), q);
                                set_page_broken(q, kBrokenSyncArmed);
                            }
                            ok = false;
                            break;
                        }
                        for (size_t q = run_begin; q < p; ++q) {
                            bit_set(armed_sync_bits.get(), q);
                            update_fault_around_locked(q);
                        }
                    }
                }
                if (unregs.count) {
                    flush_emergency_unregs_vma_locked(unregs);
                    absorb_worker_failures_vma_locked();
                }
            }
            if (ok && has_hot_async_overlap(first, last))
                ok = scan_async_range(first, last, /*count_faults=*/false, ignore,
                                      /*all_tracked_by_caller=*/true, /*holds_vma_lock=*/true);
            vma_lock.unlock();
            if (!ok) {
                untrack(span, kind);
                return false;
            }
            if (seen) *seen = generation;
            return true;
        }
        vma_lock.unlock();
#endif
        // The system also reports writes from before anyone watched a page. Drop them, or they count as new.
        bool ok = true;
#ifndef _WIN32
        if (by_fault) ok = watch_faults(first, last);
#endif
#if defined(__linux__) || defined(_WIN32)
        for (size_t p = first; p < last && !by_fault;) {
            const size_t begin = p++;
            if (page_users[begin] != 1 || !is_physically_armed(begin)) continue;
            while (p < last && page_users[p] == 1 && is_physically_armed(p)) ++p;
            const uint64_t at = start + (begin - first) * kBlockBytes, bytes = (p - begin) * kBlockBytes;
#ifdef __linux__
            uffdio_writeprotect protect{{at, bytes}, UFFDIO_WRITEPROTECT_MODE_WP};
            ok &= do_ioctl_retry(uffd_async, UFFDIO_WRITEPROTECT, &protect) == 0;
#else
            ok &= platform::take_written_pages((void *)at, bytes, found);
#endif
        }
#endif
        if (ok) written_impl(span, nullptr, &ok, false);
        if (!ok) {
            untrack(span, kind);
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
        const auto first = page_number(start), last = page_number(page_end(addr, size));
        if (last > page_users.size()) return;
#ifdef __linux__
        std::lock_guard<std::mutex> vma_lock(vma_mutex);
        if (sync_mode) absorb_worker_failures_vma_locked();
#endif
        scratch_drop_wp.assign(last - first, 0);
#ifdef __linux__
        bool any_async_demote = false;
#endif
        for (size_t p = first; p < last; ++p) {
            const bool was_armed = is_physically_armed(p);
            if (kind == WatchKind::Target && target_users[p]) --target_users[p];
            else if (kind == WatchKind::DisplayList && dl_users[p]) --dl_users[p];
            else if ((kind == WatchKind::StaticGeom || kind == WatchKind::Texture) && non_target_hash_users[p])
                --non_target_hash_users[p];
            if (kind == WatchKind::StaticGeom && static_users[p]) --static_users[p];
            const bool zero_users = (--page_users[p] == 0);
            if (zero_users) {
                baseline_valid[p] = 0;
                stable_frames[p] = 0;
                stable_last_frame[p] = 0;
            }
#ifdef __linux__
            if (sync_mode) {
                if (page_tier[p] == kTierAsync) {
                    if (target_users[p] == 0) {
                        scratch_drop_wp[p - first] = 3;
                        any_async_demote = true;
                    }
                } else if (zero_users) {
                    scratch_drop_wp[p - first] = persistent(p) ? 1 : 2;
                } else if (was_armed && !is_physically_armed(p)) {
                    scratch_drop_wp[p - first] = 1;
                }
            } else
#endif
                if ((by_fault || !zero_users) && was_armed && !is_physically_armed(p)) {
                scratch_drop_wp[p - first] = 1;
            }
        }
#ifndef _WIN32
        if (by_fault) {
            each_run(
                first, last, [&](size_t p) { return scratch_drop_wp[p - first] != 0; },
                [&](size_t begin, size_t end) { faults->release(begin, end); });
            each_run(
                first, last, [&](size_t p) { return !page_users[p]; },
                [&](size_t begin, size_t end) { faults->unclaim(begin, end); });
            return;
        }
#endif
#ifdef __linux__
        ++texture_epoch;
        if (sync_mode) {
            PendingUnregs unregs{};
            {
                std::lock_guard<std::mutex> lock(fault_mutex);
                drain_uffd_queue_locked(unregs);
                for (size_t p = first; p < last; ++p) {
                    if (page_tier[p] != kTierSync) continue;
                    const uint8_t action = scratch_drop_wp[p - first];
                    if (action == 0) {
                        update_fault_around_locked(p);
                    } else {
                        const bool can_clear_wp = (action == 1 || action == 2) && bit_test(armed_sync_bits.get(), p) &&
                                                  !page_needs_sync_reg[p] && !bit_test(worker_unreg_bits.get(), p) &&
                                                  !bit_test(worker_unreg_pending_bits.get(), p);
                        if (can_clear_wp) scratch_drop_wp[p - first] |= 0x80;
                        else bit_clear(armed_sync_bits.get(), p);
                        bit_clear(fault_around_ok_bits.get(), p);
                        if (page_users[p] == 0) {
                            bit_clear(unprotected_sync_bits.get(), p);
                            clear_fault_bit_locked(p);
                            bit_clear(worker_failed_bits.get(), p);
                            clear_page_broken(p);
                        } else if (!is_physically_armed(p)) {
                            clear_page_broken(p);
                        }
                    }
                }
                for (size_t p = first; p < last;) {
                    if (!(scratch_drop_wp[p - first] & 0x80)) {
                        ++p;
                        continue;
                    }
                    const size_t begin = p++;
                    while (p < last && (scratch_drop_wp[p - first] & 0x80)) ++p;
                    uffdio_writeprotect protect{{start + (begin - first) * kBlockBytes, (p - begin) * kBlockBytes}, 0};
                    if (do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &protect) == 0) {
                        for (size_t q = begin; q < p; ++q) bit_clear(armed_sync_bits.get(), q);
                    } else {
                        for (size_t q = begin; q < p; ++q) {
                            uffdio_writeprotect wp1{{start + (q - first) * kBlockBytes, kBlockBytes}, 0};
                            if (do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &wp1) == 0) {
                                bit_clear(armed_sync_bits.get(), q);
                            } else if ((scratch_drop_wp[q - first] & 0x3F) == 2) {
                                // Clear armed_sync_bits before releasing fault_mutex so wp_worker cannot
                                // race UFFDIO_WRITEPROTECT against another tracker after UFFDIO_UNREGISTER.
                                // UFFDIO_UNREGISTER + UFFDIO_WAKE below strips WP and wakes any waiter.
                                bit_clear(armed_sync_bits.get(), q);
                                scratch_drop_wp[q - first] |= 0x40;
                            } else {
                                // Persistent slab or remaining non-armed user: WP clear failed so
                                // armed_sync_bits stays set for fault resolution, and kBrokenSyncArmed
                                // forces recovery before any future watch can trust the page.
                                set_page_broken(q, kBrokenSyncArmed);
                            }
                        }
                    }
                }
            }
            if (unregs.count) {
                flush_emergency_unregs_vma_locked(unregs);
                absorb_worker_failures_vma_locked();
            }
            for (size_t p = first; p < last; ++p) {
                if ((scratch_drop_wp[p - first] & 0x3F) != 2) continue;
                if (page_needs_sync_reg[p]) {
                    set_needs_sync_reg(p, false);
                    continue;
                }
                uffdio_range r1{start + (p - first) * kBlockBytes, kBlockBytes};
                const bool ok_u = (do_ioctl_retry(uffd_sync, UFFDIO_UNREGISTER, &r1) == 0);
                do_ioctl_retry(uffd_sync, UFFDIO_WAKE, &r1);
                if (ok_u) {
                    std::lock_guard<std::mutex> lock(fault_mutex);
                    set_needs_sync_reg(p, false);
                    bit_clear(armed_sync_bits.get(), p);
                    bit_clear(worker_unreg_pending_bits.get(), p);
                    bit_clear(worker_unreg_bits.get(), p);
                    bit_clear(worker_failed_bits.get(), p);
                    clear_fault_bit_locked(p);
                } else if (scratch_drop_wp[p - first] & 0x40) {
                    // Registration still belongs to this tracker, so restore armed_sync_bits
                    // so wp_worker can resolve any subsequent write fault.
                    std::lock_guard<std::mutex> lock(fault_mutex);
                    bit_set(armed_sync_bits.get(), p);
                }
            }
            if (any_async_demote) {
                bool bumped_handoff = false;
                // Reverse-migrate one page at a time so every UFFDIO_UNREGISTER / UFFDIO_REGISTER
                // covers one VMA (atomic, zero partial-VMA prefix leak or foreign unregister).
                for (size_t q = first; q < last; ++q) {
                    if (scratch_drop_wp[q - first] != 3) continue;
                    uffdio_range r1{start + (q - first) * kBlockBytes, kBlockBytes};
                    if (do_ioctl_retry(uffd_async, UFFDIO_UNREGISTER, &r1) != 0) {
                        if (page_users[q] == 0) {
                            fault_frames[q] = 0;
                            fault_last_frame[q] = 0;
                            clear_page_broken(q);
                        } else if (is_physically_armed(q)) {
                            set_page_broken(q, kBrokenAsync);
                        }
                        continue;
                    }
                    const bool re_reg = persistent(q) || page_users[q] > 0;
                    bool reg_ok = true;
                    if (re_reg) {
                        uffdio_register reg{r1, UFFDIO_REGISTER_MODE_WP, 0};
                        reg_ok = (do_ioctl_retry(uffd_sync, UFFDIO_REGISTER, &reg) == 0);
                    }
                    page_tier[q] = kTierSync;
                    bool need_arm = false;
                    if (page_users[q] == 0) {
                        fault_frames[q] = 0;
                        fault_last_frame[q] = 0;
                        clear_page_broken(q);
                        set_needs_sync_reg(q, !reg_ok && persistent(q));
                    } else if (!reg_ok) {
                        set_needs_sync_reg(q, true);
                        if (is_physically_armed(q)) set_page_broken(q, kBrokenSyncReg);
                        else clear_page_broken(q);
                    } else {
                        set_needs_sync_reg(q, false);
                        if (is_physically_armed(q)) need_arm = true;
                        else clear_page_broken(q);
                    }
                    PendingUnregs arm_unregs{};
                    {
                        std::lock_guard<std::mutex> lock(fault_mutex);
                        drain_uffd_queue_locked(arm_unregs);
                        bit_clear(armed_sync_bits.get(), q);
                        bit_clear(fault_around_ok_bits.get(), q);
                        if (reg_ok && need_arm) {
                            if (page_needs_sync_reg[q] || bit_test(worker_unreg_bits.get(), q) ||
                                bit_test(worker_unreg_pending_bits.get(), q)) {
                                set_page_broken(q, kBrokenSyncReg);
                            } else {
                                uffdio_writeprotect wp{r1, UFFDIO_WRITEPROTECT_MODE_WP};
                                if (do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &wp) == 0) {
                                    bit_set(armed_sync_bits.get(), q);
                                    update_fault_around_locked(q);
                                    clear_page_broken(q);
                                } else {
                                    bit_clear(armed_sync_bits.get(), q);
                                    bit_clear(fault_around_ok_bits.get(), q);
                                    set_page_broken(q, kBrokenSyncArmed);
                                }
                            }
                        }
                    }
                    if (arm_unregs.count) {
                        flush_emergency_unregs_vma_locked(arm_unregs);
                        absorb_worker_failures_vma_locked();
                    }
                    // Any surviving watch on q must observe writes that landed before or during
                    // the Async -> Sync handoff window; record them after re-arming uffd_sync.
                    if (page_users[q]) {
                        const bool had_valid_baseline = q < baseline_valid.size() && baseline_valid[q] != 0;
                        if (!bumped_handoff) {
                            ++generation;
                            bumped_handoff = true;
                        }
                        record_write(q, q + 1, /*count_faults=*/false, /*observed=*/had_valid_baseline);
                    }
                }
                std::erase_if(hot_async_pages, [&](uint32_t p) { return page_tier[p] != kTierAsync; });
                hot_async_dirty = true;
            }
            return;
        }
        for (size_t p = first; p < last;) {
            if (page_users[p] && !scratch_drop_wp[p - first]) {
                ++p;
                continue;
            }
            const bool unreg = !page_users[p] && !persistent(p);
            const size_t begin = p++;
            while (p < last && (!page_users[p] || scratch_drop_wp[p - first]) &&
                   (!page_users[p] && !persistent(p)) == unreg)
                ++p;
            uffdio_range range{start + (begin - first) * kBlockBytes, (p - begin) * kBlockBytes};
            if (unreg) {
                do_ioctl_retry(uffd_async, UFFDIO_UNREGISTER, &range);
            } else {
                uffdio_writeprotect protect{range, 0};
                do_ioctl_retry(uffd_async, UFFDIO_WRITEPROTECT, &protect);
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
        if (!is_available() || !size || uint64_t(addr) + size > (1ull << 32)) return false;
        const uint64_t start = page_start(addr), end = page_end(addr, size);
        const auto first = page_number(start), last = page_number(end);
        if (page_users.size() < last) return false;
        for (size_t p = first; p < last; ++p)
            if (!page_users[p]) return false;
#ifndef _WIN32
        if (by_fault) {
            bool ok = true;
            each_run(
                first, last, [&](size_t p) { return is_physically_armed(p); },
                [&](size_t begin, size_t end) { ok &= faults->open(begin, end); });
            return ok;
        }
#endif
#ifdef __linux__
        ++texture_epoch;
        if (sync_mode) {
            bool ok = true;
            PendingUnregs unregs{};
            {
                std::lock_guard<std::mutex> lock(fault_mutex);
                drain_uffd_queue_locked(unregs);
                for (size_t p = first; p < last;) {
                    if (page_tier[p] != kTierSync || !is_physically_armed(p) || !bit_test(armed_sync_bits.get(), p)) {
                        ++p;
                        continue;
                    }
                    if (page_needs_sync_reg[p] || bit_test(worker_unreg_bits.get(), p) ||
                        bit_test(worker_unreg_pending_bits.get(), p)) {
                        ok = false;
                        bit_clear(armed_sync_bits.get(), p);
                        bit_clear(fault_around_ok_bits.get(), p);
                        set_page_broken(p, kBrokenSyncReg);
                        ++p;
                        continue;
                    }
                    const size_t begin = p++;
                    while (p < last && page_tier[p] == kTierSync && is_physically_armed(p) &&
                           bit_test(armed_sync_bits.get(), p) && !page_needs_sync_reg[p] &&
                           !bit_test(worker_unreg_bits.get(), p) && !bit_test(worker_unreg_pending_bits.get(), p))
                        ++p;
                    uffdio_writeprotect protect{{start + (begin - first) * kBlockBytes, (p - begin) * kBlockBytes}, 0};
                    if (do_ioctl_retry(uffd_sync, UFFDIO_WRITEPROTECT, &protect) == 0) {
                        for (size_t q = begin; q < p; ++q) {
                            bit_clear(armed_sync_bits.get(), q);
                            bit_clear(fault_around_ok_bits.get(), q);
                            if (!bit_test(fault_bits.get(), q)) {
                                bit_set(unprotected_sync_bits.get(), q);
                                set_fault_bit_locked(q);
                            }
                        }
                    } else {
                        ok = false;
                        for (size_t q = begin; q < p; ++q) {
                            bit_clear(fault_around_ok_bits.get(), q);
                            set_page_broken(q, kBrokenSyncArmed);
                        }
                    }
                }
            }
            if (unregs.count) {
                std::lock_guard<std::mutex> vma_lock(vma_mutex);
                flush_emergency_unregs_vma_locked(unregs);
                absorb_worker_failures_vma_locked();
            }
            if (!ok) return false;
            for (size_t p = first; p < last;) {
                if (page_tier[p] != kTierAsync || !is_physically_armed(p)) {
                    ++p;
                    continue;
                }
                const size_t begin = p++;
                while (p < last && page_tier[p] == kTierAsync && is_physically_armed(p)) ++p;
                uffdio_writeprotect protect{{start + (begin - first) * kBlockBytes, (p - begin) * kBlockBytes}, 0};
                if (do_ioctl_retry(uffd_async, UFFDIO_WRITEPROTECT, &protect) != 0) return false;
            }
            return true;
        }
        for (size_t p = first; p < last;) {
            if (!is_physically_armed(p)) {
                ++p;
                continue;
            }
            const size_t begin = p++;
            while (p < last && is_physically_armed(p)) ++p;
            uffdio_writeprotect protect{{start + (begin - first) * kBlockBytes, (p - begin) * kBlockBytes}, 0};
            if (do_ioctl_retry(uffd_async, UFFDIO_WRITEPROTECT, &protect) != 0) return false;
        }
        return true;
#else
        return true;
#endif
    }

    uint64_t page_epoch(uint32_t addr) const { return page_write[addr / kBlockBytes]; }
    uint64_t observed_page_epoch(uint32_t addr) const {
        const size_t i = addr / kBlockBytes;
        return i < page_observed_write.size() ? page_observed_write[i] : 0;
    }
    uint64_t current_epoch() const { return generation; }
    uint64_t scan_count() const { return scans; }
    // Whether each write to a watched page faults, so that looking for written pages takes no scan.
    bool is_sync_mode() const {
#ifdef __linux__
        return sync_mode || by_fault;
#else
        return by_fault;
#endif
    }
    uint64_t sync_fault_count() const {
#ifndef _WIN32
        if (by_fault) return faults ? faults->fault_count() : 0;
#endif
#ifdef __linux__
        return sync_faults.load(std::memory_order_acquire);
#else
        return 0;
#endif
    }
    uint64_t fault_around_pages() const {
#ifdef __linux__
        return fault_around_extra.load(std::memory_order_acquire);
#else
        return 0;
#endif
    }
    size_t hot_async_page_count() const {
#ifdef __linux__
        return hot_async_pages.size();
#else
        return 0;
#endif
    }
    std::span<uint8_t> baseline_pages() { return baseline_valid; }
    size_t next_written_page(size_t first, size_t last, uint64_t epoch) const {
        while (first < last) {
            const auto group = first / pages_per_group;
            const auto end = std::min(last, (group + 1) * pages_per_group);
            if (group_write[group] > epoch)
                for (; first < end; ++first)
                    if (page_write[first] > epoch) return first;
            first = end;
        }
        return last;
    }
    size_t next_written_or_hot_page(size_t first, size_t last, uint64_t epoch) const {
        while (first < last) {
            const auto group = first / pages_per_group;
            const auto end = std::min(last, (group + 1) * pages_per_group);
            if (group < group_write.size() && (group_write[group] > epoch || group_hot_disarmed[group]))
                for (; first < end; ++first)
                    if (page_write[first] > epoch || hot_disarmed[first]) return first;
            first = end;
        }
        return last;
    }

    void invalidate_texture_checks() {
#ifdef __linux__
        ++texture_epoch;
#endif
    }

#ifndef _WIN32
    // One read-only probe covers nearby textures. A dirty bit still needs the
    // exact rearming scan. A clean bit never supersedes another watch's epoch.
    bool texture_pages_clean(TextureSpan span, uint64_t submission, [[maybe_unused]] uint64_t wait_epoch = 0) {
        if (!submission || !is_available() || !span.size) return false;
        if (range_has_hot_disarmed(span)) return false;
        const size_t first = span.addr / kBlockBytes, last = (uint64_t(span.addr) + span.size - 1) / kBlockBytes;
        if (by_fault) return faults && faults->clean(first, last + 1);
#ifdef __linux__
        if (sync_mode) {
            if (last + 1 > page_users.size()) return false;
            if (has_broken_in_range(first, last + 1)) return false;
            if (has_pending_sync_fault(first, last + 1)) return false;
            if (has_hot_async_overlap(first, last + 1)) return false;
            return true;
        }
        const size_t first_group = first / pages_per_group, last_group = last / pages_per_group;
        if (last_group >= texture_groups.size()) return false;
        if (last_group - first_group > 4)
            return pages_clean(uint32_t(first * kBlockBytes), uint64_t(last + 1) * kBlockBytes, true);
        if (texture_submission != submission || texture_wait_epoch != wait_epoch) {
            texture_submission = submission;
            texture_wait_epoch = wait_epoch;
            ++texture_epoch;
        }
        for (size_t group = first_group; group <= last_group; ++group) {
            auto &entry = texture_groups[group];
            if (entry.epoch != texture_epoch) {
                static_assert(pages_per_group == 64);
                page_region regions[pages_per_group / 2 + 1];
                pm_scan_arg scan{};
                scan.size = sizeof scan;
                scan.start = uint64_t(guest_base()) + group * pages_per_group * kBlockBytes;
                scan.end = scan.start + pages_per_group * kBlockBytes;
                scan.vec = uintptr_t(regions);
                scan.vec_len = std::size(regions);
                scan.category_mask = scan.return_mask = PAGE_IS_WRITTEN;
                ++scans;
                const long count = do_ioctl_retry(pagemap, PAGEMAP_SCAN, &scan);
                if (count < 0 || scan.walk_end != scan.end) return false;
                entry = {texture_epoch, 0};
                for (long i = 0; i < count; ++i) {
                    const auto begin = (regions[i].start - scan.start) / kBlockBytes;
                    const auto end = (regions[i].end - scan.start) / kBlockBytes;
                    entry.dirty |= (~uint64_t{} << begin) & (~uint64_t{} >> (64 - end));
                }
            }
            const size_t g_first = std::max(first, group * pages_per_group) - group * pages_per_group;
            const size_t g_last = std::min(last, (group + 1) * pages_per_group - 1) - group * pages_per_group;
            const auto mask = (~uint64_t{} << g_first) & (~uint64_t{} >> (63 - g_last));
            if (entry.dirty & mask) return false;
        }
#endif
        return true;
    }

    // A read-only query can span gaps without rearming unrelated write watches.
    bool pages_clean(uint32_t first, uint64_t last, [[maybe_unused]] bool require_tracking = false) {
        if (!is_available() || last <= first) return false;
        if (by_fault) return faults && faults->clean(first / kBlockBytes, (last + kBlockBytes - 1) / kBlockBytes);
#ifdef __linux__
        if (sync_mode) {
            const size_t first_p = first / kBlockBytes;
            const size_t last_p = (last + kBlockBytes - 1) / kBlockBytes;
            if (last_p > page_users.size()) return false;
            if (has_broken_in_range(first_p, last_p)) return false;
            for (size_t p = first_p; p < last_p; ++p)
                if (!is_physically_armed(p) || page_needs_sync_reg[p] ||
                    (page_tier[p] == kTierAsync && target_users[p] == 0))
                    return false;
            if (has_pending_sync_fault(first_p, last_p)) return false;
            if (has_hot_async_overlap(first_p, last_p)) {
                auto it = std::lower_bound(hot_async_runs.begin(), hot_async_runs.end(), first_p,
                                           [](const PageRun &run, size_t page) { return run.last <= page; });
                if (require_tracking) {
                    // Strict mode checks VM_UFFD_WP_ASYNC per overlapping async run so no
                    // unregistered page can silently report clean across a coalesced span.
                    for (; it != hot_async_runs.end() && it->first < last_p; ++it) {
                        const size_t sf = std::max(first_p, it->first), sl = std::min(last_p, it->last);
                        page_region region{};
                        pm_scan_arg scan{};
                        scan.size = sizeof scan;
                        scan.flags = PM_SCAN_CHECK_WPASYNC;
                        scan.start = uint64_t(guest_base()) + sf * kBlockBytes;
                        scan.end = uint64_t(guest_base()) + sl * kBlockBytes;
                        scan.vec = uintptr_t(&region);
                        scan.vec_len = 1;
                        scan.category_mask = PAGE_IS_WPALLOWED | PAGE_IS_WRITTEN;
                        scan.return_mask = PAGE_IS_WRITTEN;
                        ++scans;
                        if (do_ioctl_retry(pagemap, PAGEMAP_SCAN, &scan) != 0 || scan.walk_end != scan.end)
                            return false;
                    }
                } else {
                    auto last_it = it;
                    for (auto next = std::next(it); next != hot_async_runs.end() && next->first < last_p; ++next)
                        last_it = next;
                    const size_t sf = std::max(first_p, it->first), sl = std::min(last_p, last_it->last);
                    page_region region{};
                    pm_scan_arg scan{};
                    scan.size = sizeof scan;
                    scan.start = uint64_t(guest_base()) + sf * kBlockBytes;
                    scan.end = uint64_t(guest_base()) + sl * kBlockBytes;
                    scan.vec = uintptr_t(&region);
                    scan.vec_len = 1;
                    scan.category_mask = PAGE_IS_WPALLOWED | PAGE_IS_WRITTEN;
                    scan.return_mask = PAGE_IS_WRITTEN;
                    ++scans;
                    if (do_ioctl_retry(pagemap, PAGEMAP_SCAN, &scan) != 0 || scan.walk_end != scan.end) return false;
                }
            }
            return true;
        }
        page_region region{};
        pm_scan_arg scan{};
        scan.size = sizeof scan;
        if (require_tracking) scan.flags = PM_SCAN_CHECK_WPASYNC;
        scan.start = uint64_t(guest_base()) + first;
        scan.end = uint64_t(guest_base()) + last;
        scan.vec = (uintptr_t)&region;
        scan.vec_len = 1;
        scan.category_mask = PAGE_IS_WPALLOWED | PAGE_IS_WRITTEN;
        scan.return_mask = PAGE_IS_WRITTEN;
        ++scans;
        return do_ioctl_retry(pagemap, PAGEMAP_SCAN, &scan) == 0 && scan.walk_end == scan.end;
#else
        return false;
#endif
    }

    bool texture_clean(TextureSpan image, TextureSpan mips, const std::array<uint64_t, 2> &seen) {
        if (!is_available()) return false;
        if (range_has_hot_disarmed(image) || (mips.size && range_has_hot_disarmed(mips))) return false;
        auto pages = [&](TextureSpan span) {
            return std::pair{page_number(page_start(span.addr)), page_number(page_end(span.addr, span.size))};
        };
        auto clean = [&](size_t first, size_t last) {
            return pages_clean(uint32_t(first * kBlockBytes), uint64_t(last) * kBlockBytes, true);
        };
        // A previous scan by another view may already have rearmed a page.
        const auto [first, last] = pages(image);
        if (next_written_page(first, last, seen[0]) != last) return false;
        if (!mips.size) return clean(first, last);
        const auto [begin, end] = pages(mips);
        if (next_written_page(begin, end, seen[1]) != end) return false;
        if (begin <= last && first <= end) return clean(std::min(first, begin), std::max(last, end));
        return clean(first, last) && clean(begin, end);
    }
#endif

    Dirty written(TextureSpan span, uint64_t *seen = nullptr, bool *scan_ok = nullptr) {
        return written_impl(span, seen, scan_ok, true);
    }

private:
#ifdef __linux__
    Dirty written_uffd(TextureSpan span, uint64_t *seen, bool *scan_ok, bool count_faults) {
        auto [addr, size] = span;
        if (scan_ok) *scan_ok = false;
        if (pagemap < 0 || !size || uint64_t(addr) + size > (1ull << 32)) return Dirty::Image;
        // A bounded flush can extend past the last watch or cross unarmed pages.
        // Never let WP_MATCHING arm those gaps or index them as live watches.
        const auto first = page_number(page_start(addr)), last = page_number(page_end(addr, size));
        if (last > page_users.size() ||
            std::find(page_users.begin() + first, page_users.begin() + last, 0) != page_users.begin() + last)
            return Dirty::Image;
        Dirty dirty = Dirty::Clean;
        const auto middle = span.interior();
        const uint64_t inner_start = uint64_t(guest_base()) + middle.addr, inner_end = inner_start + middle.size;
        auto mark_dirty = [&](uint64_t r_start, uint64_t r_end) {
            if (r_start < inner_end && inner_start < r_end) dirty = Dirty::Image;
            else if (dirty == Dirty::Clean) dirty = Dirty::Edges;
        };
        if (sync_mode) {
            const uint64_t base_addr = uint64_t(guest_base());
            bool ok = try_recover_broken_range(first, last, mark_dirty);
            ok &= sync_drain_range(first, last, count_faults, mark_dirty);
            if (range_has_hot_disarmed(span)) {
                for (size_t p = first; p < last; ++p)
                    if (!is_physically_armed(p))
                        mark_dirty(base_addr + p * kBlockBytes, base_addr + (p + 1) * kBlockBytes);
            }
            if (!scan_async_range(first, last, count_faults, mark_dirty)) ok = false;
            if (!ok) return Dirty::Image;
            if (seen && *seen < generation) {
                auto index = first;
                while (dirty != Dirty::Image && (index = next_written_page(index, last, *seen)) < last) {
                    const auto page = base_addr + index++ * kBlockBytes;
                    mark_dirty(page, page + kBlockBytes);
                }
                *seen = generation;
            }
            if (scan_ok) *scan_ok = true;
            return dirty;
        }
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
                mark_dirty(uint64_t(guest_base()) + begin * kBlockBytes, uint64_t(guest_base()) + p * kBlockBytes);
                continue;
            }
            const size_t run_begin = p++;
            while (p < last && is_physically_armed(p)) ++p;
            scan.end = uint64_t(guest_base()) + p * kBlockBytes;
            for (uint64_t start = uint64_t(guest_base()) + run_begin * kBlockBytes; start < scan.end;
                 start = scan.walk_end) {
                scan.start = start;
                ++scans;
                long found = do_ioctl_retry(pagemap, PAGEMAP_SCAN, &scan);
                if (found < 0 || scan.walk_end <= start) return Dirty::Image;
                if (!found) continue;
                ++generation;
                for (long i = 0; i < found; ++i) {
                    const auto &region = regions[i];
                    const auto r_first = page_number(region.start), r_last = page_number(region.end);
                    record_write(r_first, r_last, count_faults);
                    mark_dirty(region.start, region.end);
                }
            }
        }
        if (seen && *seen < generation) {
            auto index = first;
            while (dirty != Dirty::Image && (index = next_written_page(index, last, *seen)) < last) {
                const auto page = uint64_t(guest_base()) + index++ * kBlockBytes;
                mark_dirty(page, page + kBlockBytes);
            }
            *seen = generation;
        }
        if (scan_ok) *scan_ok = true;
        return dirty;
    }

#endif

    Dirty written_impl(TextureSpan span, uint64_t *seen, bool *scan_ok, bool count_faults) {
#ifdef __linux__
        if (!by_fault) return written_uffd(span, seen, scan_ok, count_faults);
#endif
        auto [addr, size] = span;
        if (scan_ok) *scan_ok = false;
        if (!is_available() || !size || uint64_t(addr) + size > (1ull << 32)) return Dirty::Image;
        const uint64_t start = page_start(addr), end = page_end(addr, size);
        const size_t first = page_number(start), last = page_number(end);
        // Hot pages are open, so they may have been written at any time.
        bool hot = false;
        if (by_fault) {
            if (last > page_users.size()) return Dirty::Image;
            for (size_t p = first; p < last; ++p) {
                if (!page_users[p]) return Dirty::Image;
                hot |= !is_physically_armed(p);
            }
        } else ++scans;
        if (!take_written(first, last)) return Dirty::Image;
        Dirty dirty = Dirty::Clean;
        const auto middle = span.interior();
        const uint64_t inner_start = uint64_t(guest_base()) + middle.addr, inner_end = inner_start + middle.size;
        const auto mark_dirty = [&](uint64_t page) {
            if (page < inner_end && inner_start < page + kBlockBytes) dirty = Dirty::Image;
            else if (dirty == Dirty::Clean) dirty = Dirty::Edges;
        };
        if (hot)
            for (size_t p = first; p < last; ++p)
                if (!is_physically_armed(p)) mark_dirty(uint64_t(guest_base()) + p * kBlockBytes);
        if (!found.empty()) ++generation;
        for (size_t i = 0; i < found.size();) {
            const size_t begin = i++;
            while (i < found.size() && found[i] == found[i - 1] + kBlockBytes) ++i;
            const size_t from = page_number(found[begin]), to = std::min(from + i - begin, page_write.size());
            if (from < to) record_write(from, to, count_faults);
        }
        for (uint64_t page : found) mark_dirty(page);
        if (seen && *seen < generation) {
            auto index = first;
            while (dirty != Dirty::Image && (index = next_written_page(index, last, *seen)) < last)
                mark_dirty(uint64_t(guest_base()) + index++ * kBlockBytes);
            *seen = generation;
        }
        if (scan_ok) *scan_ok = true;
        return dirty;
    }
};

// Explicit publications and hardware scans must advance the same clock.
inline void WriteTracker::publish(TextureSpan span) {
    if (!table || !span.size) return;
    invalidate_texture_checks();
    const uint64_t end = uint64_t(span.addr) + span.size;
    table->mark_dirty_pages(span.addr / kBlockBytes, (end + kBlockBytes - 1) / kBlockBytes, ++generation, true);
}

// The renderer owns the binding. CP lookups share its lock with guest invalidations.
struct DisplayListTracker {
    GuestPageTable &pages;
    WriteTracker &writes;
    RenderLock &lock;
    // A lookup can hold the binding across renderer teardown.
    std::shared_ptr<GuestPageTable> owner{};
    std::atomic<bool> detached{};
};

inline WriteTracker::Dirty texture_writes(WriteTracker &writes, TextureSpan base, TextureSpan mips,
                                          std::array<uint64_t, 2> &seen) {
#ifndef _WIN32
    if (writes.texture_clean(base, mips, seen)) {
        seen[0] = writes.current_epoch();
        if (mips.size) seen[1] = seen[0];
        return WriteTracker::Dirty::Clean;
    }
#endif
    auto dirty = writes.written(base, &seen[0]);
    if (mips.size) dirty = std::max(dirty, writes.written(mips, &seen[1]));
    return dirty;
}

// Sorted, disjoint page ranges. A read-only walk can include unarmed gaps and
// other consumers' watches. Only rearm the intersections with this snapshot.
inline bool WriteTracker::refresh_tracked_pages(std::span<const GuestPageTable::PageRange> ranges) {
    bool ok = true;
    auto refresh = [&](uint64_t first, uint64_t last) {
        while (first < last) {
            const auto size = std::min<uint64_t>(last - first, UINT32_MAX & ~(kBlockBytes - 1u));
            bool scanned;
            written({uint32_t(first), uint32_t(size)}, nullptr, &scanned);
            ok &= scanned;
            first += size;
        }
    };
    if (by_fault) {
        for (auto [first, last] : ranges) refresh(first, last);
        return ok;
    }
#ifdef __linux__
    if (sync_mode) {
        if (ranges.empty()) return true;
        const size_t min_page = ranges.front().first / kBlockBytes;
        const size_t max_page = std::min<size_t>((ranges.back().second + kBlockBytes - 1) / kBlockBytes, kTotalPages);
        size_t cursor = 0;
        auto match = [&](size_t p) {
            while (cursor < ranges.size() && ranges[cursor].second / kBlockBytes <= p) ++cursor;
            return cursor < ranges.size() && ranges[cursor].first / kBlockBytes <= p;
        };
        auto ignore = [](uint64_t, uint64_t) {};
        if (has_any_broken_state()) {
            for (const auto &r : ranges)
                ok &=
                    try_recover_broken_range(r.first / kBlockBytes, (r.second + kBlockBytes - 1) / kBlockBytes, ignore);
        }
        ok &= sync_drain_matching_impl(match, min_page, max_page, /*count_faults=*/true, ignore,
                                       /*holds_vma_lock=*/false);
        ensure_hot_async_runs();
        if (hot_async_runs.empty()) return ok;
        bool bumped = false;
        // Hold vma_mutex across ownership checks and coalesced PAGEMAP_SCAN ioctls so wp_worker
        // cannot emergency-unregister a gap page mid-scan and hand it to another tracker.
        // Coalesce overlapping hot_async_runs only across contiguous slabs registered to this
        // tracker with no missing sync registrations, broken pages, or pending worker unregs.
        std::lock_guard<std::mutex> vma_lock(vma_mutex);
        size_t r = 0;
        size_t cluster_first = 0, cluster_last = 0, cluster_spans = 0;
        auto flush_cluster = [&] {
            if (!cluster_spans) return;
            ok &= scan_async_subrange(cluster_first, cluster_last, /*count_faults=*/true, bumped, ignore,
                                      /*coalesced=*/cluster_spans > 1);
            cluster_spans = 0;
        };
        for (const auto &run : hot_async_runs) {
            while (r < ranges.size() && (ranges[r].second + kBlockBytes - 1) / kBlockBytes <= run.first) ++r;
            for (size_t k = r; k < ranges.size() && ranges[k].first / kBlockBytes < run.last; ++k) {
                const size_t sf = std::max<size_t>(run.first, ranges[k].first / kBlockBytes);
                const size_t sl = std::min<size_t>(run.last, (ranges[k].second + kBlockBytes - 1) / kBlockBytes);
                if (sf >= sl) continue;
                const bool span_owned = owns_range_for_coalesced_scan(sf, sl, /*all_tracked_by_caller=*/false);
                if (!span_owned) {
                    flush_cluster();
                    ok &= scan_async_subrange(sf, sl, /*count_faults=*/true, bumped, ignore, /*coalesced=*/false);
                    continue;
                }
                if (!cluster_spans) {
                    cluster_first = sf;
                    cluster_last = sl;
                    cluster_spans = 1;
                } else if (owns_range_for_coalesced_scan(cluster_last, sl, /*all_tracked_by_caller=*/false)) {
                    cluster_last = sl;
                    ++cluster_spans;
                } else {
                    flush_cluster();
                    cluster_first = sf;
                    cluster_last = sl;
                    cluster_spans = 1;
                }
            }
        }
        flush_cluster();
        return ok;
    }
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
        j = i + 1;
        while (j < ranges.size() && ranges[j].first - ranges[j - 1].second <= max_gap) ++j;
        if (j == i + 1) {
            refresh(ranges[i].first, ranges[i].second);
            continue;
        }
        scan.end = base + ranges[j - 1].second;
        size_t run = i;
        for (uint64_t start = base + ranges[i].first; start < scan.end; start = scan.walk_end) {
            scan.start = start;
            ++scans;
            const long count = do_ioctl_retry(pagemap, PAGEMAP_SCAN, &scan);
            if (count < 0 || scan.walk_end <= start) {
                for (auto [first, last] : ranges.subspan(i, j - i)) refresh(first, last);
                break;
            }
            for (long n = 0; n < count; ++n) {
                const uint64_t first = regions[n].start - base, end = regions[n].end - base;
                while (run < j && ranges[run].second <= first) ++run;
                for (size_t k = run; k < j && ranges[k].first < end; ++k)
                    refresh(std::max<uint64_t>(first, ranges[k].first), std::min(end, ranges[k].second));
            }
        }
    }
#else
    for (auto [first, last] : ranges) refresh(first, last);
#endif
    return ok;
}

inline bool WriteTracker::sync_tracked_static_pages() {
    return is_available() && table && refresh_tracked_pages(table->tracked_static_ranges());
}

}
