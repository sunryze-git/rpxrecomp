#pragma once
#include "gx2_flat_map.h"
#include "gx2_frame_arena.h"
#include "gx2_texture_tracker.h"
#include "gx2_vk_bc.h"
#include "gx2_vk_scale.h"
#include "gx2_vk_texel.h"
#include <bit>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

namespace gx2::vk {
VkFormat guest_format(uint32_t format);
inline VkImageViewType view_type(const Surface &s) {
    switch (s.dim) {
    case 2: return VK_IMAGE_VIEW_TYPE_3D;
    case 3: return s.depth > 6 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
    case 5:
    case 7: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}
// The view type to sample a surface with, matching the class apply_cube_rules gives it.
inline VkImageViewType sample_view_type(const Surface &s, bool cube_array_enabled) {
    const auto type = view_type(s);
    return type == VK_IMAGE_VIEW_TYPE_CUBE && cube_array_enabled ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : type;
}
inline abi::NumericClass numeric_class_from_guest(uint32_t format) {
    if (format == 0x111 || format == 0x11C) return abi::NumericClass::UInt;
    const uint32_t base = format & 63;
    if (base == 0xd || base == 0x1d || base == 0x22)
        return (format & 0x200) ? abi::NumericClass::SInt : abi::NumericClass::UInt;
    if (format == 0x319 || ((base == 0x19 || base == 0x1b) && (format & 0x300) == 0x100))
        return abi::NumericClass::UInt;
    if (format & 0x100) {
        switch (base) {
        case 1:
        case 5:
        case 7:
        case 0xf:
        case 0x1a:
        case 0x1f:
        case 0x2d: return (format & 0x200) ? abi::NumericClass::SInt : abi::NumericClass::UInt;
        default: break;
        }
    }
    return abi::NumericClass::Float;
}
// The view class a descriptor alone determines, before the device and the bound images refine it.
inline abi::ViewClass texture_class(const Texture &t) {
    abi::ViewClass v;
    switch (view_type(t.surface)) {
    case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: v.dim = abi::ViewDim::CubeArray; break;
    case VK_IMAGE_VIEW_TYPE_CUBE: v.dim = abi::ViewDim::Cube; break;
    case VK_IMAGE_VIEW_TYPE_3D: v.dim = abi::ViewDim::D3; break;
    case VK_IMAGE_VIEW_TYPE_2D_ARRAY: v.dim = abi::ViewDim::D2Array; break;
    default: break;
    }
    v.msaa = t.surface.dim == 6 || t.surface.dim == 7;
    v.numeric = numeric_class_from_guest(t.surface.format);
    v.signed_rgb10 = t.surface.format == 0x319 || t.surface.format == 0x219;
    return v;
}
// Device-dependent cube rules shared by Resources::classify and the draw-path fast check.
inline void apply_cube_rules(abi::ViewClass &v, uint32_t format, bool cube_array_enabled, bool linear_gather_823) {
    if (!v.is_cube()) return;
    v.cube_linear_gather = format == 0x1a || (format == 0x823 && linear_gather_823);
    // A single cube samples as an array of one, so a shader does not depend on which of the two is bound.
    v.dim = cube_array_enabled ? abi::ViewDim::CubeArray : abi::ViewDim::Cube;
}
abi::NumericClass numeric_class(VkFormat format);
// The clear value for a depth from 0 to 1. Vulkan lets a driver round a depth between two D16 codes either
// way, so this returns one that stores the nearest code, halves up.
float depth_clear_value(VkFormat format, float depth);
// Channels a guest format stores. The hardware fills the other lanes from channel k mod n.
uint32_t guest_channels(uint32_t format);
// The view swizzle for a guest component map, one byte per lane: 0-3 read that view channel, 4 reads 0
// and 5 reads 1.
uint32_t component_swizzle(uint32_t format, uint32_t component_map);
// The border bits each lane of a view with `view_swizzle` reads for a sampler border type (0 transparent
// black, 1 opaque black, 2 opaque white, 3 the custom color `custom`).
std::array<uint32_t, 4> lane_border(uint32_t format, uint32_t view_swizzle, uint32_t type, const uint32_t *custom);
// Whether a view of `view_format` holds every border lane_border gives for the guest format exactly. Packed
// formats stored as RGBA8 do not: a driver may round their border to 8 bits.
bool border_exact(uint32_t format, VkFormat view_format);
// Avoid readbacks even when guest memory uploads are cheaper on the CPU.
bool gpu_detile();
bool gpu_guest_upload(const Device &device, bool partial = false);
// The readbacks GPU-only work may make: stream-out results the guest reads at once, and the CPU tiling
// path when gpu_detile() is off.
std::span<const ReadbackReason> gpu_readbacks();
std::array<TextureSpan, 2> surface_spans(const Surface &surface);
bool overlaps(TextureSpan a, TextureSpan b);
struct TextureView {
    ImagePtr image;
    VkImageView view{};
    VkImageSubresourceRange range{};
    VkFormat format{};
    Image::ViewSlots *slots{};

    bool supports_linear_filtering(const Device &device) const {
        return device.optimal_features(format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    }
};
struct BorrowedView {
    const ImagePtr *owner{};
    VkImageView view{};
    VkImageSubresourceRange range{};
    VkFormat format{};
    void *target_token{};
    Image::ViewSlots *slots{};
    // Valid until the sample or target epoch changes. Alias copies need a fresh lookup.
    bool reusable{};

    Image *image() const { return owner ? owner->get() : nullptr; }
    bool supports_linear_filtering(const Device &device) const {
        return device.optimal_features(format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    }
};

// A padded render target can be cropped between queued rendering scopes.
struct SampleCopy {
    ImagePtr from, to;
};

// count is zero for raw vertex bytes. The remaining fields distinguish the
// assembled index streams a single guest byte range can produce.
struct GeometryKey {
    uint32_t address{}, size{}, count{}, mode{}, type{}, offset{}, flags{}, restart{};
    bool operator==(const GeometryKey &) const = default;
};
struct GeometryHash {
    size_t operator()(const GeometryKey &key) const noexcept {
        static_assert(sizeof key == 8 * sizeof(uint32_t));
        uint64_t hash = (uint64_t(key.address) << 32 | key.size) * 0x9E3779B97F4A7C15ull;
        hash ^= (uint64_t(key.count) << 32 | key.mode) * 0xC2B2AE3D27D4EB4Full;
        hash ^= (uint64_t(key.type) << 32 | key.offset) * 0x165667B19E3779F9ull;
        hash ^= (uint64_t(key.flags) << 32 | key.restart) * 0x27D4EB2F165667C5ull;
        // The products only carry low bits upward: fold the high half down so every bit depends on every field.
        hash ^= hash >> 32;
        hash *= 0xFF51AFD7ED558CCDull;
        return hash ^ (hash >> 29);
    }
};
struct ConvertedIndices {
    std::vector<uint32_t> data;
    VkPrimitiveTopology primitive = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    uint32_t max_vertex{};
};
struct IndexBinding {
    Recorder::BufferSlice slice{};
    std::shared_ptr<void> owner; // Empty for slices in the current command slot.
    VkPrimitiveTopology primitive{};
    uint32_t count{}, max_vertex{};
};

class Resources {
    Device &device;
    Recorder &recorder;
    BcDecoder bc{device, recorder};
    std::array<std::array<int8_t, 5>, 10> native_bc_cache{};
    std::unordered_map<uint64_t, bool> block_view_cache;
    std::map<std::pair<VkFormat, VkImageUsageFlags>, VkSampleCountFlags> sample_counts;
    VkFormat cached_depth_format = VK_FORMAT_UNDEFINED, cached_d24_format = VK_FORMAT_UNDEFINED;
    struct GuestWatch;
    struct TargetWatch {
        struct Page {
            uint64_t hash{}, epoch{};
        };
        struct Plane {
            TextureSpan guest{};
            std::vector<Page> pages;
            uint64_t checked_epoch{};
            bool tracked{};
            TextureSpan page(size_t index) const { return guest.page(index); }
        };
        WriteTracker &tracker;
        std::array<Plane, 2> planes;
        struct UniformSpan {
            TextureSpan span{};
            uint64_t epoch{};
            uint32_t word{};
        };
        std::array<UniformSpan, 8> uniform_spans{};
        uint8_t uniform_pos{};
        TargetWatch(WriteTracker &, const Surface &, uint64_t &hashed_bytes);
        ~TargetWatch();
        TargetWatch(const TargetWatch &) = delete;
        TargetWatch &operator=(const TargetWatch &) = delete;
        // Patches get the part of each written page inside the range, or the whole page when
        // unannounced CPU writes modified bytes outside the range on that same dirty page. With the
        // target's layout, a page that several layers share gives patches only for the changed layers, if any
        // changed, and for the layers inside a range that the title announced.
        bool changed_in_range(TextureSpan range, uint64_t &hashed_bytes, bool scanned = false,
                              std::vector<TextureSpan> *patches = nullptr, const uint8_t *baseline = nullptr,
                              const Surface *layout = nullptr, bool *scanned_range = nullptr, bool announced = false);
        void refresh(TextureSpan range = {}, const uint8_t *baseline = nullptr, bool *scanned_range = nullptr);
        void detach();
    };
    // Sorted, disjoint guest byte ranges.
    struct Intervals {
        SmallVector<std::pair<uint32_t, uint64_t>, 8> ranges;
        void add(TextureSpan);
        void remove(TextureSpan);
        bool contains(TextureSpan) const;
        bool overlaps(TextureSpan) const;
        std::vector<TextureSpan> parts(TextureSpan within = {}) const;
    };
    struct PlaneSet {
        uint64_t small{};
        std::set<std::pair<uint32_t, uint32_t>> large;
        bool empty() const { return !small && large.empty(); }
        bool contains(std::pair<uint32_t, uint32_t> p) const {
            if (p.first < 8 && p.second < 8) return (small >> (p.first * 8 + p.second)) & 1ull;
            return large.contains(p);
        }
        bool insert(std::pair<uint32_t, uint32_t> p) {
            if (p.first < 8 && p.second < 8) {
                const uint64_t bit = 1ull << (p.first * 8 + p.second);
                if (small & bit) return false;
                small |= bit;
                return true;
            }
            return large.insert(p).second;
        }
        bool has_non_zero_mip() const {
            if (small & ~0xFFull) return true;
            for (auto p : large)
                if (p.first != 0) return true;
            return false;
        }
        void erase_non_zero_mip() {
            small &= 0xFFull;
            std::erase_if(large, [](auto p) { return p.first != 0; });
        }
        void erase_zero_mip() {
            small &= ~0xFFull;
            std::erase_if(large, [](auto p) { return p.first == 0; });
        }
        template<typename F>
        void for_each(F &&fn) const {
            uint64_t bits = small;
            while (bits) {
                const unsigned b = std::countr_zero(bits);
                bits &= bits - 1;
                fn(b >> 3, b & 7u);
            }
            for (auto [m, l] : large) fn(m, l);
        }
        std::set<std::pair<uint32_t, uint32_t>> to_set() const {
            std::set<std::pair<uint32_t, uint32_t>> out = large;
            uint64_t bits = small;
            while (bits) {
                const unsigned b = std::countr_zero(bits);
                bits &= bits - 1;
                out.emplace(b >> 3, b & 7u);
            }
            return out;
        }
        static PlaneSet from_set(const std::set<std::pair<uint32_t, uint32_t>> &s) {
            PlaneSet out;
            for (auto p : s) out.insert(p);
            return out;
        }
    };
    struct ViewMemo {
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
        VkImageAspectFlags aspect = 0;
        uint32_t mip = 0, mips = 0, layer = 0, layers = 0, swizzle = 0;
        VkImageView handle = VK_NULL_HANDLE;
        Image::ViewSlots *slots{};
        bool matches(VkFormat f, VkImageViewType t, VkImageAspectFlags a, uint32_t m, uint32_t mc, uint32_t l,
                     uint32_t lc, uint32_t s) const {
            return handle != VK_NULL_HANDLE && format == f && type == t && aspect == a && mip == m && mips == mc &&
                   layer == l && layers == lc && swizzle == s;
        }
    };
    // Where a target's layers start in the image of a sampled cube.
    struct CubePlane {
        ImagePtr image;
        uint32_t mip{}, layer{};
    };
    struct Target {
        Surface layout{};
        ImagePtr image;
        uint64_t revision{};
        std::shared_ptr<TargetWatch> guest;
        PlaneSet planes;
        std::optional<uint64_t> saved_hash;
        // Planes the CPU claimed bytes of: levels of a mipmapped target, else layers, with bit 63 also
        // standing for later planes. A reload stores what they still own, then loads guest memory.
        uint64_t reload{};
        bool reloads(uint32_t plane) const { return reload >> std::min(plane, 63u) & 1; }
        // Bytes this target drew last and has not stored. A store writes only these and releases them.
        Intervals owned;
        // Cube faces this target stored whole and still holds: the hash of the stored bytes and the write
        // tracker's epoch when guest memory last matched it, zero before the first check. Drawing or
        // reloading a face forgets it.
        struct StoredFace {
            std::optional<uint64_t> hash;
            uint64_t epoch{};
        };
        std::array<StoredFace, 6> stored_faces{};
        // The last submission that drew each cube face.
        std::array<uint64_t, 6> face_submissions{};
        // Last GPU draw/clear revision (unlike revision, not bumped by guest-memory reloads).
        uint64_t drawn{};
        std::array<ViewMemo, 2> view_memos{};
        uint8_t view_memo_pos{};
        uint32_t cached_fmt_raw{};
        VkFormat cached_fmt_vk = VK_FORMAT_UNDEFINED;
        uint64_t fast_written_epoch{};
        // While home has an image, draws go there and `image` holds the pixels of image_revision. A sample
        // only offers a home, as a draw in progress may have bound `image`. The next bind moves there if
        // nothing drew since.
        CubePlane home, offer;
        uint64_t offer_revision{}, image_revision{};
        // The first frame that may offer a home again after the target left one.
        uint64_t offer_frame{};
        std::array<ViewMemo, 2> home_memos{};
        uint8_t home_memo_pos{};
    };
    struct DepthClear {
        uint32_t size, word;
        uint64_t revision;
        std::shared_ptr<TargetWatch> guest;
    };
    std::shared_ptr<GuestPageTable> pages = std::make_shared<GuestPageTable>();
    GuestPageTable &page_table = *pages;
    WriteTracker writes;
    std::shared_ptr<DisplayListTracker> display_lists;
    struct StreamWrites {
        TextureSpan written{};
        Intervals dirty_ranges, dynamic_ranges;
        bool empty() const { return dirty_ranges.ranges.empty() && dynamic_ranges.ranges.empty(); }
        void remove(TextureSpan span) {
            dirty_ranges.remove(span);
            dynamic_ranges.remove(span);
        }
        void clear() {
            dirty_ranges.ranges.clear();
            dynamic_ranges.ranges.clear();
        }
    };
    struct StreamOutBuffer : StreamWrites {
        std::shared_ptr<TransferBuffer> storage;
        VkDeviceAddress address{};
        uint32_t guest_base{}, size{};
        uint64_t synced_epoch{};
        bool seeded{}, gpu_dirty{}, publish_requested{};
        TextureSpan span() const { return {guest_base, size}; }
    };
    struct PendingStreamCopy : StreamWrites {
        std::shared_ptr<ReadbackBuffer> staging;
        uint64_t submission{};
        uint32_t guest_base{};
        bool has_markers{};
    };
    struct StreamOutCache {
        SlabMap<uint32_t, StreamOutBuffer> buffers;
        FlatMap<uint32_t, size_t> previous;
        std::vector<StreamOutBuffer> backups;
        // The active prefix is in submission order. Keep retired staging and range capacity for reuse.
        std::vector<PendingStreamCopy> copies;
        size_t pending{}, recording{};
        auto pending_copies() { return std::span(copies).first(pending); }
        size_t used{};
        Intervals keep;
        std::shared_ptr<TransferBuffer> scratch;
        uint64_t epoch{};
        size_t dirty{};
        // Covers every gpu_dirty span and queued copy since all of them were last empty.
        uint64_t bound_lo{UINT64_MAX}, bound_hi{0};
        void grow(TextureSpan span) {
            if (!span.size) return;
            bound_lo = std::min<uint64_t>(bound_lo, span.addr);
            bound_hi = std::max<uint64_t>(bound_hi, uint64_t(span.addr) + span.size);
        }
        void settle() {
            if (!dirty && !pending && !recording) {
                bound_lo = UINT64_MAX;
                bound_hi = 0;
            }
        }
        void preserve(uint32_t base, const StreamOutBuffer &buffer) {
            if (!previous.try_emplace(base, used).second) return;
            // Assignment reuses spill storage for strided exports with many disjoint writes.
            if (backups.size() == used) backups.emplace_back();
            backups[used++] = buffer;
        }
    } stream_out;
    void set_stream_range(StreamOutBuffer &, TextureSpan);
    void queue_stream_copies();
    void publish_stream_bytes(StreamWrites &, const uint8_t *bytes);
    bool stream_copy_pending(TextureSpan span);
    const Intervals &live_stream_ranges(const StreamOutBuffer &);
    void invalidate_geometry(TextureSpan);
    void invalidate_textures(uint32_t address, uint32_t bytes);
    void stream_cpu_write(TextureSpan, const std::function<void()> &consume);
    StreamOutBuffer *stream_buffer(TextureSpan);
    bool prepare_stream_buffer(TextureSpan, bool markers);
    // Guest writes survive a discarded GPU command buffer.
    FlatMap<uint32_t, DepthClear> depth_clears;
    // Drawn is the revision of the color target the new image replaces.
    uint32_t depth_clear_color(const Surface &, uint64_t drawn);
    struct GuestWatch {
        struct Level {
            TextureSpan span{}, pending{};
            std::vector<uint64_t> hashes;
            std::vector<TextureSpan> dirty;
            LevelRows rows(const Surface &, uint32_t mip, uint32_t slice) const;
        };
        std::vector<Level> levels;
        std::vector<uint32_t> pages;
        WriteTracker &tracker;
        TextureSpan base, mips;
        uint64_t stable_since{};
        std::array<uint64_t, 2> seen{};
        unsigned written_checks{};
        bool tracked{};
        GuestWatch(WriteTracker &, const Surface &, uint32_t count, uint64_t frame);
        ~GuestWatch();
        GuestWatch(const GuestWatch &) = delete;
        GuestWatch &operator=(const GuestWatch &) = delete;
        void invalidate(TextureSpan range);
        bool clean_for_global_inval();
        uint32_t changed_levels(uint64_t frame, bool check_all);

    private:
        bool arm();
        void disarm();
    };
    struct Cached {
        Surface layout{};
        ImagePtr image;
        struct Spare {
            ImagePtr image;
            std::array<ViewMemo, 2> view_memos{};
            uint8_t view_memo_pos{};
        };
        std::vector<Spare> spares;
        float scale = 1;
        uint64_t frame{}, revision{}, no_overlap_epoch{};
        // Mip levels the image holds. Render-to-mip copies can leave out levels outside the view.
        uint32_t levels{}, guest_levels{};
        // Mip levels whose guest bytes have been checked for all-zero in the current clean epoch.
        uint32_t zero_checked{}, zero_levels{};
        bool invalidated{};
        uint64_t tex_inval_ack{};
        // Moves when the image or layout is replaced, which ends every sample_cache entry that references this one.
        uint32_t generation{1};
        // Depth tile order of a shadow texture's guest upload.
        bool depth_order{};
        VkFormat view_format = VK_FORMAT_UNDEFINED;
        std::array<uint64_t, 16> level_revisions{};
        std::unique_ptr<GuestWatch> guest;
        // The target and conversion a GPU transcode loaded the image from.
        struct TranscodeKey {
            const void *source{};
            uint64_t revision{}, layers{};
            uint32_t conversion{}, aspect{};
            bool operator==(const TranscodeKey &) const = default;
        } transcode;
        std::array<ViewMemo, 2> view_memos{};
        uint8_t view_memo_pos{};
    };
    struct TextureBucket {
        Cached primary;
        std::vector<Cached> extra;
    };

public:
    struct Sampler {
        Device &device;
        VkSampler handle{};
        Bindings::Handle bindless_slot;
        Sampler(Device &device, const VkSamplerCreateInfo &info);
        ~Sampler();
    };

private:
    struct SurfaceIndex {
        struct Entry {
            uint32_t start, key;
            uint64_t end;
            bool tracked;
        };
        GuestPageTable &pages;
        PageKind kind;
        std::vector<Entry> entries;
        std::vector<uint64_t> prefix_max_end;
        uint64_t version{};
        void clear();
        void insert(const Surface &, const TargetWatch *);
        void erase(const Surface &);
        void replace(const Target &, const Surface &, const std::shared_ptr<TargetWatch> &);
        void find(TextureSpan, std::vector<uint32_t> &) const;
    };
    SlabMap<uint32_t, Target> colors, depths;
    // Preserve replaced targets until their initialization commands reach the queue.
    SlabMap<uint32_t, Target> previous_colors, previous_depths;
    struct RecentWatch {
        std::shared_ptr<TargetWatch> watch;
        uint64_t frame;
    };
    FlatMap<uint32_t, RecentWatch> recent_watches;
    SurfaceIndex color_index{page_table, PageKind::ColorTarget}, depth_index{page_table, PageKind::DepthTarget};
    SurfaceIndex texture_index{page_table, PageKind::Texture};
    // How long a target draws to its own image after the CPU or another use took it out of a cube.
    static constexpr uint64_t kHomeRestFrames = 60;
    // Copies a color target's pixels from its cube to its own image, for everything but draws and samples.
    void sync_image(Target &);
    void leave_home(Target &);
    // The view a draw binds without changing the target, or none.
    BorrowedView bind_color(Target &, const Surface &, uint32_t mip, uint32_t layer);
    std::vector<uint32_t> changed_colors, changed_depths, changed_textures;
    struct Changed {
        uint32_t base;
        Target *target;
        bool depth;
    };
    std::vector<Changed> changed_targets;
    std::vector<TextureSpan> changed_claims;
    std::vector<uint32_t> disown_keys, shared_keys;
    // CPU claims in the current recording. Guest writes survive a discarded command buffer.
    std::vector<TextureSpan> cpu_claims;
    // A 4 GiB scratch guest address space for target stores, mapped once.
    std::shared_ptr<uint8_t> shadow;
    // Recent uniform raw depth clears, reused by merge_reconciled to clear disowned slices without memcmp.
    struct UniformClear {
        TextureSpan span{};
        uint64_t epoch{};
        uint32_t word{};
        std::weak_ptr<TargetWatch> watch{}; // Once it is gone, CPU writes to the span went unseen.
    };
    std::array<UniformClear, 8> uniform_clears{};
    uint8_t uniform_clear_pos{};
    // Guest bytes at last GPU claim, indexed by guest address (pairwise disjoint owned spans).
    std::shared_ptr<uint8_t> baseline;
    void record_baseline(TextureSpan, bool scanned = false);
    // The command processor's current submission, the target planes scanned as it began drawing
    // with the write tracker's epoch after, and the bytes the CPU changed on them since. Hardware
    // finishes the submission before such CPU writes, so its clears and draws keep them.
    struct SubmissionWrites {
        uint64_t submission{}, since{}, colors{}, depths{};
        Intervals scanned, cpu;
        std::unordered_map<uint32_t, std::array<uint8_t, kBlockBytes>> broken_submission_pages;
    } submission_writes;
    const Intervals &cpu_writes_after_gpu(TextureSpan, bool *scanned_range = nullptr);
    struct Consume {
        void (*call)(void *);
        void *context;
        explicit operator bool() const { return call; }
        void operator()() const { call(context); }
    };
    void reconcile_coverage(Target &, const Surface &, bool depth, Consume consume, bool replaced);
    void store_replaced(Target &, TextureSpan cleared, bool depth);
    void claim(Target &, TextureSpan);
    // Whether the CPU wrote pages of a face that the target owns since the last check, or may have.
    bool cpu_wrote_owned(const Target &, TextureSpan face);
    std::vector<TextureSpan> claim_written(TextureSpan, const Target *skip = nullptr);
    // Runs claim_written and returns whether the CPU wrote inside the span itself.
    bool cpu_wrote(TextureSpan);
    // Whether the target's image holds the current pixels of all six faces: the CPU wrote no face the target
    // owns, and guest memory still holds what it stored of the others. When a write scan fails, only a target
    // that owns all six counts as current.
    bool faces_current(Target &, TextureSpan faces);
    std::shared_ptr<TargetWatch> watch_target(const Surface &);
    bool load_target(const latte::SavedTarget &);
    std::vector<std::pair<uint64_t, uint64_t>> target_scan_ranges;
    bool scan_target_writes(TextureSpan range, uint32_t keep_color, uint32_t keep_depth);
    void finish_recording(bool submitted);
    SlabMap<uint32_t, TextureBucket> textures;
    std::vector<std::pair<Target *, bool>> scratch_drawn, scratch_producers;
    std::vector<uint32_t> scratch_keys;
    struct OverlapKey {
        uint64_t colors{}, depths{};
        uint32_t image{}, size{}, mipmaps{}, mip_size{};
        bool operator==(const OverlapKey &) const = default;
    };
    struct SampleOverlaps {
        OverlapKey key;
        std::array<Target *, 32> targets{};
        uint8_t colors{}, count{};
    };
    std::array<SampleOverlaps, 64> sample_overlaps{};
    void find_drawn_targets(const std::array<TextureSpan, 2> &spans);
    std::vector<uint8_t> texture_rows, converted_rows;
    uint64_t target_coverage_epoch = 1;
    mutable uint64_t target_version_epoch = 1;
    mutable float target_version_scale = render_scale();
    // sample_cache entries are live while their epoch matches: static entries (tiled textures no target
    // overlaps) follow static_sample_epoch, which only moves when a texture bucket or target coverage changes;
    // every other entry follows rt_sample_epoch, which also moves on each target update and frame. The version
    // also moves on a bounded texture invalidation, which the cache survives through the per-entry
    // invalidated check.
    uint64_t static_sample_epoch = 1, rt_sample_epoch = 1, sample_version_epoch = 1;
    uint64_t global_tex_inval_epoch = 1;
    bool try_ack_global_inval(Cached &entry);
    void bump_rt_samples() {
        ++rt_sample_epoch;
        ++sample_version_epoch;
    }
    void bump_all_samples() {
        ++static_sample_epoch;
        ++rt_sample_epoch;
        ++sample_version_epoch;
    }
    uint64_t batch_epoch = 0, next_batch_epoch = 1;
    // Bounded invalidations the draw caches have not seen yet. A consumer that falls more than one
    // ring behind treats the next one as a full invalidation.
    static constexpr size_t kHostRanges = 64;
    std::array<TextureSpan, kHostRanges> host_ranges{};
    uint64_t host_range_seq = 0, host_full_epoch = 1;
    void invalidate_host(uint32_t address, uint32_t bytes, bool published);
    struct TargetCacheSlot {
        uint32_t addr_raw{};
        Target *target{};
    };
    std::array<TargetCacheSlot, 8> color_mru{};
    std::array<TargetCacheSlot, 4> depth_mru{};
    struct SampleCacheEntry {
        uint64_t epoch{};
        std::array<uint32_t, 16> hdr_raw{};
        uint32_t view_first_mip_raw{}, view_num_mips_raw{}, view_first_slice_raw{}, view_num_slices_raw{},
            component_map_raw{};
        bool comparison{};
        const Surface *cached_layout{};
        const ImagePtr *owner{};
        Target *rt_target{};
        VkImageView view{};
        VkImageSubresourceRange range{};
        VkFormat vk_format{};
        Image::ViewSlots *slots{};
        // The primary texture entry the view came from, null for a render target.
        Cached *cached_tex{};
        uint32_t cached_tex_gen{};
        struct MipSource {
            const Target *target{};
            uint64_t revision{};
        };
        std::array<MipSource, 2> mip_sources{};
        uint64_t mip_epoch{};
        bool static_entry{};
        bool live(uint64_t static_ep, uint64_t rt_ep) const { return epoch == (static_entry ? static_ep : rt_ep); }
        bool mips_current(uint64_t epoch) const {
            if (mip_epoch != epoch) return false;
            for (const auto &[target, revision] : mip_sources)
                if (target && (target->reload || target->revision != revision)) return false;
            return true;
        }
    };
    std::array<std::array<SampleCacheEntry, 2>, 512> sample_cache{};
    uint8_t sample_cache_rr{};
    void clear_target_mru() {
        color_mru = {};
        depth_mru = {};
        bump_rt_samples();
        ++target_version_epoch;
    }
    void bump_target_coverage() {
        ++target_coverage_epoch;
        bump_all_samples();
        ++target_version_epoch;
    }
    void invalidate_target_coverage(const Surface &s);
    std::function<void()> before_texture_overwrite;
    std::function<bool(const Image *)> image_in_pending;
    std::function<bool(const Image *)> image_written_in_pending;
    // Copies for draws that sample their own attachment. Each follows one source image and recopies only
    // the subresources written since, so repeated feedback draws reuse one image.
    struct Snapshot {
        std::weak_ptr<Image> source;
        ImagePtr image;
        std::vector<uint64_t> synced;
        ImagePtr spare;
        uint64_t used{};
    };
    std::array<Snapshot, 4> snapshots{};
    std::vector<VkImageCopy> snapshot_copies;
    uint64_t snapshot_uses{};
    struct Geometry {
        IndexBinding binding;
        uint64_t checked_batch{}, hash{}, validated_epoch{}, fast_geom_epoch{}, retained_upload_epoch{};
        std::vector<uint64_t> page_hashes;
        bool tracked{}, streamed{};
    };
    SlabMap<GeometryKey, Geometry, GeometryHash> geometry;
    struct GeometryCacheSlot {
        GeometryKey key{};
        Geometry *ptr{};
    };
    std::array<GeometryCacheSlot, 4096> geom_cache{};
    struct StreamSlot {
        GeometryKey key{};
        Geometry data;
    };
    std::array<StreamSlot, 64> streamed_geometry{};
    size_t geometry_bytes{}, untracked_geometry{};
    uint64_t geometry_evict_epoch{};
    uint64_t geometry_hashed_bytes{}, geometry_slow_lookups{};
    bool static_pages_synced{};
    bool static_pages_attempted{};
    void release_geometry(const GeometryKey &, Geometry &);
    void promote_geometry(const GeometryKey &, Geometry &);
    Geometry &stream_geometry(const GeometryKey &, size_t h);
    Geometry &find_geometry_slow(const GeometryKey &key, size_t h, std::vector<uint8_t> *upload_snapshot = nullptr);
    [[gnu::always_inline]] inline Geometry &find_geometry(const GeometryKey &key,
                                                          std::vector<uint8_t> *upload_snapshot = nullptr) {
        const size_t h = GeometryHash{}(key);
        auto &slot = geom_cache[h & 4095u];
        if (slot.ptr && slot.key == key && batch_epoch &&
            (slot.ptr->checked_batch == batch_epoch ||
             (static_pages_synced && slot.ptr->fast_geom_epoch == page_table.static_geom_epoch())) &&
            (!upload_snapshot || slot.ptr->binding.slice.buffer))
            return *slot.ptr;
        return find_geometry_slow(key, h, upload_snapshot);
    }
    void upload_geometry(Geometry &, std::span<const std::byte>);
    std::map<uint32_t, TextureView> dummy_views;

public:
    struct SamplerKey {
        uint32_t w0{}, w1{}, flags{};
        std::array<uint32_t, 4> border{};
        // The view format of a custom border on a device that needs one.
        VkFormat format = VK_FORMAT_UNDEFINED;
        bool operator==(const SamplerKey &) const = default;
    };
    struct SamplerKeyHash {
        size_t operator()(const SamplerKey &k) const noexcept {
            uint64_t h = (uint64_t(k.w0) << 32) ^ k.w1;
            h = (h ^ (uint64_t(k.flags) * 0x9E3779B97F4A7C15ull)) * 0xFF51AFD7ED558CCDull;
            h ^= (uint64_t(k.border[0]) << 32) | k.border[1];
            h *= 0xC4CEB9FE1A85EC53ull;
            h ^= (uint64_t(k.border[2]) << 32) | k.border[3];
            h = (h ^ uint64_t(k.format)) * 0x9E3779B97F4A7C15ull;
            return size_t(h ^ (h >> 29));
        }
    };

private:
    using SamplerMap = FlatMap<SamplerKey, std::shared_ptr<Sampler>, SamplerKeyHash>;
    std::shared_ptr<SamplerMap> samplers = std::make_shared<SamplerMap>();
    uint64_t sampler_epoch{};
    const std::shared_ptr<Sampler> &sampler_owner(const SamplerKey &key);
    static uint32_t anisotropy_flags(uint32_t mode, uint32_t lod, bool linear_allowed, bool compare, bool mipmapped);
    uint32_t custom_border_samplers{};
    std::map<abi::NumericClass, FullscreenCopyRecipe> copy_shaders;
    std::map<std::pair<VkFormat, VkSampleCountFlagBits>, std::shared_ptr<Pipeline>> copy_pipelines;
    std::unique_ptr<TexelPipe> texels;
    // Returns false when the device policy or the slice layout calls for a CPU upload.
    bool gpu_upload(const Surface &, uint32_t mip, uint32_t slice, const ImagePtr &, VkImageAspectFlagBits,
                    uint32_t dst_mip, uint32_t layer, bool depth_order, bool stencil = false);
    // Reloads a color or depth target's planes on the GPU: the guest's bytes where the target owns
    // none, its own texels elsewhere, so no store and readback precede the reload. False leaves it to
    // the store.
    bool merge_reconciled(Target &, bool depth);
    struct DepthTranscode {
        TexelLevel from, to;
        TexelConversion conversion;
        uint64_t layers;
        std::span<const uint8_t> guest;
    };
    // How transcode_depth would load a depth target into an image of this format for layout s, if it can.
    std::optional<DepthTranscode> depth_transcode(const Target &from, const Surface &s, VkFormat format) const;
    // Loads a depth target's drawn layers into to, a new image for layout s at the same coverage, on
    // the GPU through the guest bytes they store. False, with nothing recorded, when not covered.
    bool transcode_depth(const Target &from, const Surface &s, const ImagePtr &to, Consume consume);
    void reloaded(Target &, uint64_t planes);
    void expand_color(const ImagePtr &from, const ImagePtr &to, uint32_t src_layer, uint32_t dst_layer, VkExtent2D);
    bool copy_color(const ImagePtr &from, const ImagePtr &to, uint32_t src_mip, uint32_t src_layer, uint32_t dst_mip,
                    uint32_t dst_layer, VkExtent2D size);
    // The raw texels of some layers of single-sample color images with the same texel size.
    void copy_texels(const ImagePtr &from, uint32_t src_mip, uint32_t src_layer, const ImagePtr &to, uint32_t dst_mip,
                     uint32_t dst_layer, uint32_t layers, VkExtent2D size);
    std::shared_ptr<TransferBuffer> aspect_scratch;
    // Copies 32-bit, or R16 and D16, texels between a depth and a color aspect through a scratch buffer.
    void copy_aspect(const ImagePtr &from, VkImageAspectFlagBits from_aspect, uint32_t src_layer, const ImagePtr &to,
                     VkImageAspectFlagBits to_aspect, uint32_t dst_layer, uint32_t layers, VkOffset2D offset,
                     VkExtent2D size);
    // An export writes the owned bytes the guest asked for. Other stores first give up pages the CPU wrote
    // since the last check, as heap reuse can skip the invalidate. Limits restrict the store to the owned
    // bytes inside them. Pixels holds planes that were read back ahead of the store.
    using PlaneKey = std::pair<uint32_t, uint32_t>; // Mip level and layer.
    using PlanePixels = std::map<PlaneKey, std::vector<uint8_t>>;
    bool store_target(Target &, const Surface &, bool depth, bool exported, std::span<const TextureSpan> limits = {},
                      const char *reason = "store_target", PlanePixels *pixels = nullptr);
    // The owned bytes of the drawn planes inside the limits, and those planes.
    struct StoredPart {
        Intervals bytes;
        std::set<PlaneKey> planes;
    };
    static StoredPart stored_part(const Target &, const Surface &, std::span<const TextureSpan> limits);
    static bool storable(const Target &, const Surface &, bool depth);
    // Planes holds the Target::reload bits of the planes to load. The others keep their pixels.
    void reload_target(Target &, bool depth, uint64_t planes = ~0ull);
    void mark_reload(Target &, TextureSpan claimed);
    void reload_reconciled(Target &, bool depth);
    bool discard_plane(Target &, const Surface &, uint32_t mip, uint32_t layer, bool discard_reload);
    uint64_t frame = 1, revision = 0;
    BorrowedView view_borrowed(const ImagePtr &image, std::array<ViewMemo, 2> &memos, uint8_t &pos,
                               const Texture &texture, VkFormat format, VkImageAspectFlags aspect,
                               bool allow_swizzle = true);
    VkImageView resolve_view(const ImagePtr &i, std::array<ViewMemo, 2> &memos, uint8_t &pos, VkFormat format,
                             VkImageViewType vtype, VkImageSubresourceRange sub, uint32_t swizzle,
                             Image::ViewSlots **slots = nullptr);

public:
    struct InvalidationCounts {
        uint64_t calls{}, target_bytes{}, requested_bytes{}, elapsed_ns{}, scans{}, watch_bytes{}, baseline_bytes{};
    };

private:
    const bool profile = frame_profiling_requested();
    InvalidationCounts invalidation_counts;

public:
    Resources(Device &device, Recorder &recorder, uint8_t *guest_mem = nullptr);
    TextureView view(const ImagePtr &image, const Texture &texture, VkFormat format, VkImageAspectFlags aspect,
                     bool allow_swizzle = true);
    ~Resources();
    void detach_watches();
    std::weak_ptr<DisplayListTracker> display_list_tracker(RenderLock &lock) {
        if (!display_lists && writes.is_available())
            display_lists = std::make_shared<DisplayListTracker>(page_table, writes, lock, pages);
        return display_lists;
    }
    // Whether the image made for a surface has this level and layer.
    static bool has_plane(const Surface &, uint32_t mip, uint32_t layer);
    // Vulkan does not require 3D depth images, and RADV has none.
    static bool has_depth_plane(const Surface &s, uint32_t layer) {
        return view_type(s) != VK_IMAGE_VIEW_TYPE_3D && has_plane(s, 0, layer);
    }
    // Callers address the image by guest level and layer. With discard_reload they use the view's range
    // instead, which can select a plane of a sampled cube, as with color_fast.
    TextureView color(const Surface &, uint32_t mip = 0, uint32_t layer = 0, const std::function<void()> &consume = {},
                      bool discard_reload = false);
    BorrowedView color_fast(const Surface &, uint32_t mip = 0, uint32_t layer = 0, void (*consume_fn)(void *) = nullptr,
                            void *consume_ctx = nullptr, bool discard_reload = false);
    TextureView depth(const Surface &, uint32_t layer = 0, const std::function<void()> &consume = {},
                      bool discard_reload = false);
    BorrowedView depth_fast(const Surface &, uint32_t layer = 0, void (*consume_fn)(void *) = nullptr,
                            void *consume_ctx = nullptr, bool discard_reload = false);
    void written(const Surface &, uint32_t mip = 0, uint32_t layer = 0, bool depth = false);
    inline void written_fast(void *target_token, const Surface &s, uint32_t mip = 0, uint32_t layer = 0,
                             bool depth = false) {
        if (target_token && !mip && depth_clears.empty()) {
            auto &target = *static_cast<Target *>(target_token);
            if (target.fast_written_epoch == target_version_epoch && target.planes.contains({0u, layer})) {
                target.revision = target.drawn = ++revision;
                return;
            }
        }
        written(s, mip, layer, depth);
    }
    uint64_t sample_version() const noexcept { return sample_version_epoch; }
    uint64_t target_version() const noexcept {
        const float scale = render_scale();
        if (scale != target_version_scale) [[unlikely]] {
            target_version_scale = scale;
            ++target_version_epoch;
        }
        return target_version_epoch;
    }
    uint64_t static_sample_version() const noexcept { return static_sample_epoch; }
    uint64_t target_coverage_version() const noexcept { return target_coverage_epoch; }
    // Null for a target the CPU claimed bytes of. Its remaining pixels are stored first.
    ImagePtr drawn_color(const Surface &surface);
    bool resolve_color(const Surface &from, const Surface &to, VkExtent2D size);
    // Memory, when given, holds the destination in place of guest memory.
    bool copy_depth(const Surface &, uint32_t src_layer, const Surface &, uint32_t dst_layer, uint32_t mode,
                    const std::array<uint32_t, 4> &rect, bool depth_order = false, uint8_t *memory = nullptr,
                    const char *reason = "copy_depth");
    void store_color_range(TextureSpan);
    void store_surface(const Surface &);
    struct MultisampleBacking {
        Surface layout;
        ImagePtr image;
        std::set<std::pair<uint32_t, uint32_t>> planes;
        uint64_t saved_hash;
        bool depth;
        std::optional<uint32_t> raw_depth_word;
    };
    std::vector<MultisampleBacking> store_surfaces(uint32_t address, uint32_t bytes);
    unsigned store_targets(std::vector<latte::SavedTarget> &);
    // The recorder is empty.
    unsigned load_targets(std::span<const latte::SavedTarget>);
    std::vector<Surface> import_surfaces(std::vector<MultisampleBacking>);
    void materialize_stream(std::span<const TextureSpan>);
    void reload_stream(std::span<const TextureSpan>);
    uint64_t stream_out_epoch() const { return stream_out.epoch; }
    bool has_stream_outputs() const { return stream_out.dirty != 0; }
    // A cheap bound on the exports that are on the GPU or still copying back.
    bool stream_might_overlap(uint32_t addr, uint32_t size) const noexcept {
        return (stream_out.dirty || stream_out.pending) && size && uint64_t(addr) < stream_out.bound_hi &&
               uint64_t(addr) + size > stream_out.bound_lo;
    }
    bool stream_overlaps(uint32_t addr, uint32_t size) const {
        if (!stream_might_overlap(addr, size)) return false;
        if (stream_out.pending) return true;
        return page_table.range_has_flag(addr, size, PageKind::StreamOut);
    }
    bool resolve_stream_geometry(TextureSpan);
    bool stream_target_overlap(TextureSpan span) const {
        return page_table.range_has_flag(span.addr, span.size, PageKind::ColorTarget) ||
               page_table.range_has_flag(span.addr, span.size, PageKind::DepthTarget);
    }
    void stream_barrier();
    TextureSpan stream_write_span(const Binding &, TextureSpan);
    void prepare_stream_buffers(std::span<const Binding>, std::span<const TextureSpan>, bool markers);
    uint32_t stream_marker_offset(TextureSpan span) { return stream_buffer(span)->size; }
    Recorder::BufferSlice stream_output(TextureSpan, std::shared_ptr<void> *owner = nullptr);
    Recorder::BufferSlice stream_scratch(uint32_t bytes);
    void stream_written(TextureSpan, uint32_t stride, uint64_t words);
    void request_stream_publish();
    bool has_pending_stream_publishes() const { return stream_out.pending != 0; }
    void publish_completed_stream_outputs(uint64_t completed);
    bool materialize_stream_outputs(std::span<const TextureSpan> ranges = {});
    void materialize_stream_input(TextureSpan span) {
        if (stream_out.dirty && stream_might_overlap(span.addr, span.size) &&
            page_table.range_has_flag(span.addr, span.size, PageKind::StreamOut))
            materialize_stream_outputs(std::span(&span, 1));
    }
    void on_texture_overwrite(std::function<void()> fn, std::function<bool(const Image *)> in_pending = {},
                              std::function<bool(const Image *)> written_in_pending = {}) {
        before_texture_overwrite = std::move(fn);
        image_in_pending = std::move(in_pending);
        image_written_in_pending = std::move(written_in_pending);
    }
    GuestPageTable &guest_page_table() { return page_table; }
    struct GeometryStats {
        size_t entries, bytes;
        uint64_t hashed_bytes, scans, slow_lookups;
    };
    GeometryStats geometry_stats() const {
        return {geometry.size(), geometry_bytes, geometry_hashed_bytes, writes.scan_count(), geometry_slow_lookups};
    }
    void begin_batch(bool pages_synced = false) {
        batch_epoch = next_batch_epoch++;
        static_pages_synced = static_pages_attempted = pages_synced;
        if (!pages_synced) writes.invalidate_texture_checks();
    }
    void end_batch() {
        batch_epoch = 0;
        static_pages_synced = static_pages_attempted = false;
    }
    void bump_batch(bool rescan_static = true) {
        if (batch_epoch) batch_epoch = next_batch_epoch++;
        if (rescan_static) {
            static_pages_synced = static_pages_attempted = false;
            writes.invalidate_texture_checks();
        }
    }
    uint64_t current_batch() const { return batch_epoch; }
    uint64_t geometry_evict_version() const { return geometry_evict_epoch; }
    Recorder::BufferSlice geometry_data(const GeometryKey &, std::span<const std::byte> encoded,
                                        bool *stream_read = nullptr);
    template<typename Assemble>
    const IndexBinding &index_data(const GeometryKey &key, Assemble &&assemble) {
        if (key.size && !mapped_memory(key.address, key.size)) throw std::invalid_argument("GX2 index range");
        if (key.size) materialize_stream_input({key.address, key.size});
        constexpr bool takes_snapshot = std::is_invocable_v<Assemble, std::span<const uint8_t>>;
        std::vector<uint8_t> upload_snapshot;
        auto &entry = find_geometry(key, takes_snapshot ? &upload_snapshot : nullptr);
        auto &binding = entry.binding;
        if (!binding.slice.buffer) {
            auto &&indices = [&]() -> decltype(auto) {
                if constexpr (takes_snapshot) return assemble(std::span<const uint8_t>(upload_snapshot));
                else return assemble();
            }();
            if (indices.data.empty()) return binding;
            upload_geometry(entry, std::as_bytes(std::span(indices.data)));
            binding.primitive = indices.primitive;
            binding.count = uint32_t(indices.data.size());
            binding.max_vertex = indices.max_vertex;
        }
        return binding;
    }
    TextureView sample(const Texture &texture, bool comparison = false);
    struct PixelCopy {
        ImagePtr from, to;
    };
    void copy_pixels_batch(std::span<const PixelCopy> copies);
    void copy_pixels(const ImagePtr &from, const ImagePtr &to);
    BorrowedView sample_fast(const Texture &texture, bool comparison = false, bool scaled_crop = false,
                             SampleCopy *queued = nullptr);
    TextureView snapshot(const TextureView &, const Texture &, std::optional<VkRect2D> region = std::nullopt);
    TextureView dummy(abi::ViewClass);
    BorrowedView dummy_fast(abi::ViewClass);
    bool has_custom_border_headroom() const {
        return device.custom_border_color && device.custom_border_color_without_format &&
               device.border_color_swizzle_from_image &&
               custom_border_samplers < std::min(device.max_custom_border_samplers, 256u);
    }
    abi::ViewClass classify(const Texture &) const;
    VkSampleCountFlags supported_samples(VkFormat, VkImageUsageFlags attachment);
    // The host format of a depth target of guest format: D16 for 0x05, D24S8 for 0x11 where the device
    // samples and copies it, and D32F_S8 otherwise.
    VkFormat depth_format(uint32_t guest_format);
    // The host format depth() gives s. A target that changes between 0x11 and 0x12 keeps its image if the
    // GPU cannot convert it, as with multisampling, because a new image would lose the contents.
    VkFormat target_depth_format(const Target *target, const Surface &s, uint32_t layer, bool discard);
    // The image format that holds a packed guest format in its own layout when the device samples and copies
    // it, else RGBA32F for channels that RGBA8 cannot hold exactly, else `fallback`.
    VkFormat native_packed_format(uint32_t format, VkFormat fallback) const;
    bool supports_depth_comparison(VkFormat format);
    // Clamp modes that only the software border implements: the half borders and the mirror-once borders.
    static constexpr bool shader_border_mode(uint32_t mode) { return mode == 4u || mode == 5u || mode == 7u; }
    struct SamplerResolution {
        SamplerKey key{};
        bool hw_border = false;
        bool soft_border = false;
    };
    // `border` holds the lane_border bits of the view. A custom border that is not border_exact takes the soft
    // border when it can. Devices without customBorderColorWithoutFormat create custom borders for `view_format`.
    SamplerResolution resolve_sampler(const uint32_t words[3], bool linear_allowed, bool compare, bool is_int,
                                      bool can_soft_border, uint32_t view_swizzle,
                                      const std::array<uint32_t, 4> &border, bool border_exact,
                                      VkFormat view_format = VK_FORMAT_UNDEFINED, bool mipmapped = true) const;
    // The key of a sampler whose wraps need no border.
    static SamplerKey plain_sampler_key(const uint32_t words[3], bool linear_allowed, bool compare, bool is_int,
                                        bool mipmapped = true);
    Sampler &sampler_fast(const SamplerKey &key) { return *sampler_owner(key); }
    void retain_samplers();
    std::pair<VkSampler, std::shared_ptr<void>> sampler(const SamplerKey &key);
    std::pair<VkSampler, std::shared_ptr<void>> sampler(const uint32_t words[3], bool linear_allowed, bool compare);
    void next_frame();
    InvalidationCounts take_invalidations() { return std::exchange(invalidation_counts, {}); }
    void invalidate(uint32_t address, uint32_t bytes, bool published = false);
    void finish_rewind() { writes.finish_rewind(); }
    // A guest cache flush that reaches no texture or render target, such as a uniform or shader flush.
    void invalidate_host_range(uint32_t address, uint32_t bytes) { invalidate_host(address, bytes, false); }
    static constexpr size_t host_inval_capacity() { return kHostRanges; }
    uint64_t host_inval_sequence() const { return host_range_seq; }
    uint64_t host_full_inval() const { return host_full_epoch; }
    TextureSpan host_inval_at(uint64_t seq) const { return host_ranges[seq & (kHostRanges - 1)]; }
    void invalidate_textures_only() {
        bump_batch(false);
        invalidate_textures(0, 0);
    }
    // Returns whether a kept target's write watch scanned the entire range.
    bool guest_changed(uint32_t address, uint32_t bytes, uint32_t keep_color = 0, uint32_t keep_depth = 0,
                       bool published = false, const std::function<void()> &consume = {});
    static TextureSpan depth_word_span(const Surface &, uint32_t layer);
    // Returns whether every word of span now holds word.
    bool fill_depth_words(const Surface &, TextureSpan, uint32_t word);
    void depth_words_written(const Surface &, uint32_t word, uint32_t layer = 0, bool complete = true);
    void bucket_acquired(uint32_t address, uint32_t bytes);
    // The command processor's current submission is about to draw or clear. It may stall on host
    // work that hardware does not do while the guest keeps running.
    void submission_draw();
};
}
