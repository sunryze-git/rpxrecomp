#pragma once

#include "gx2_vk_bindings.h"
#include "gx2_vk_uma.h"
#include "gx2_frame_stats.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <thread>
#include <utility>

namespace gx2::vk {

struct ImageInfo {
    VkExtent3D extent;
    VkFormat format;
    VkImageUsageFlags usage;
    VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
    uint32_t mips = 1, layers = 1;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
    VkFormat alternate = VK_FORMAT_UNDEFINED;
    VkFormat block_view = VK_FORMAT_UNDEFINED;
};

struct ScaledCopy;

enum class ReadbackReason {
    Export, ProcessSave, StreamAlias, StreamOut, ForegroundScan, Capture, ReadImage, UiPixels, CopyDepth, Reinterpret,
    ReloadReconciled, Internal
};
inline constexpr size_t readback_reason_count = size_t(ReadbackReason::Internal) + 1;
const char *readback_reason_name(ReadbackReason);
// Maps the free-form labels older callers pass; unknown or null labels are Internal.
ReadbackReason readback_reason_from(const char *label);

// Marks a region where CPU readbacks are unexpected. Readbacks on this thread with a reason
// outside `allowed` throw std::logic_error when RECOMP_VK_READBACK_STRICT=1 and are logged
// once per reason otherwise.
class NoReadbackScope {
    const NoReadbackScope *outer;
    std::span<const ReadbackReason> allowed;
public:
    explicit NoReadbackScope(std::span<const ReadbackReason> allowed = {});
    ~NoReadbackScope();
    NoReadbackScope(const NoReadbackScope &) = delete;
    NoReadbackScope &operator=(const NoReadbackScope &) = delete;
    static void check(ReadbackReason);
};

struct ReadbackBuffer;

// A readback recorded and submitted without a wait. Its bytes are ready once that submission retires.
class PendingReadback {
    Device &device;
    std::shared_ptr<ReadbackBuffer> buffer;
    uint64_t submission;
    size_t bytes;
    friend class Recorder;
    PendingReadback(Device &, std::shared_ptr<ReadbackBuffer>, uint64_t submission, size_t bytes);
public:
    ~PendingReadback();
    PendingReadback(const PendingReadback &) = delete;
    PendingReadback &operator=(const PendingReadback &) = delete;
    bool ready() const;
    // Waits for the submission when it has not retired yet.
    std::vector<uint8_t> take();
};

struct TransferBuffer {
    Device &device;
    VkBuffer handle{};
    VmaAllocation allocation{};
    VkDeviceSize size;
    TransferBuffer(Device &, VkDeviceSize, VkBufferUsageFlags extra_usage = 0);
    VkDeviceAddress address() const;
    ~TransferBuffer();
    TransferBuffer(const TransferBuffer &) = delete;
    TransferBuffer &operator=(const TransferBuffer &) = delete;
};

class Image {
public:
    struct ViewSlots {
        Bindings::Handle read, depth, feedback, general;
        Bindings::Handle &for_layout(VkImageLayout layout);
    };
private:
    Device &device;
    VmaAllocation memory{};
    struct State {
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageAspectFlags clear_aspects{};
        VkClearValue clear{};
        VkPipelineStageFlags2 stage{};
        VkAccessFlags2 access{};
        VkPipelineStageFlags2 avail_stage{};
    };
    std::vector<State> committed;
    // Descriptor caches also own images. Only command slots imply pending device access.
    std::atomic<unsigned> active_slots{};
    std::mutex lock;
    struct ViewKey {
        VkFormat format;
        VkImageViewType type;
        VkImageAspectFlags aspects;
        uint32_t mip, mips, layer, layers;
        VkImageUsageFlags usage;
        uint32_t swizzle;
        bool operator==(const ViewKey &) const = default;
    };
    struct View { ViewKey key; VkImageView handle; ViewSlots slots{}; };
    // View memos keep pointers to the slots as other subviews are added.
    std::deque<View> views;
    friend class Recorder;
public:
    VkImage handle{};
    VkImageView view{};
    VkExtent2D extent{};
    VkFormat format{};
    ImageInfo info{};
    // Recorded writes per subresource, so a scaled copy can tell when it is out of date.
    std::vector<uint64_t> writes;
    void initialize_clear(const VkClearValue &, size_t discard = SIZE_MAX);
    std::shared_ptr<ScaledCopy> scaled;
    // A shadow map, which draws at native size.
    bool no_scale = false;
    Image(Device &device, VkExtent2D extent, VkFormat format = VK_FORMAT_R8G8B8A8_UNORM);
    Image(Device &device, VkExtent2D extent, VkFormat format, VkImageUsageFlags extra_usage);
    Image(Device &device, VkExtent2D extent, VkFormat format, VkImage borrowed);
    Image(Device &device, const ImageInfo &info);
    VkImageView subview(VkFormat fmt, VkImageViewType type, VkImageSubresourceRange range,
                        VkImageUsageFlags usage = 0, uint32_t swizzle = 0x00010203u, ViewSlots **slots = nullptr);
    ViewSlots *primary_slots{};
    bool host_copy_ready(VkImageLayout layout) {
        if (active_slots.load()) return false;
        std::lock_guard guard(lock);
        return std::ranges::all_of(committed,[&](const State &state) { return !state.clear_aspects && state.layout == layout; });
    }
    void set_host_layout(VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access) {
        std::lock_guard guard(lock);
        for (auto &st : committed) st = {.layout = layout, .stage = stage, .access = access};
        for (auto &count : writes) ++count;
    }
    Image(const Image &) = delete;
    Image &operator=(const Image &) = delete;
    ~Image();
};
using ImagePtr = std::shared_ptr<Image>;

// One recorder per recording thread. A caller sharing images between recorders
// must order recording and submission in the same guest order.
class Recorder {
public:
    struct Activity {
        uint64_t submissions{}, submit_ns{}, wait_ns{}, readback_wait_ns{}, upload_bytes{}, wc_bounce_bytes{}, readback_bytes{};
        std::array<uint64_t, readback_reason_count> readback_reason_bytes{};
        uint64_t gpu_batches{};
        double gpu_ms{};
    };
private:
    struct Slot;
    struct ImmutablePage;
    struct DepthResampler;
    std::shared_ptr<DepthResampler> depth_resampler;
    void run_depth_resampler(const ImagePtr &from, const ImagePtr &to, uint32_t mip, uint32_t src_layer,
                             uint32_t dst_layer, VkExtent2D src, VkExtent2D dst, uint32_t mode);
    std::shared_ptr<ImmutablePage> immutable_page;
    Device &device;
    HostMemoryImporter importer{device};
    std::thread::id owner;
    using Slots = std::array<std::unique_ptr<Slot>, 24>;
    Slots frames;
    std::map<std::thread::id, std::pair<Slots, size_t>> parked;
    size_t index = 0;
    uint64_t last_submission{};
    uint64_t gfx_state_epoch{1};
    uint64_t compute_epoch{};
    std::vector<uint64_t> desc_image_epoch, desc_sampler_epoch;
    uint64_t desc_epoch{};
    friend class Bindings;
    struct SlotUse { uint32_t binding, index; };
    std::vector<SlotUse> used_slots;
    std::vector<std::shared_ptr<uint64_t>> receipts;
    std::array<std::vector<uint64_t>, 2> slot_draw;
    uint64_t draw_serial{1};
    bool collecting_slots{};
    void track_slot(uint32_t binding, uint32_t index);
    const bool profile = frame_profiling_requested();
    bool collect_timings = false;
    Activity activity;
    bool recording = false;
    bool prepared = false;
    std::function<void()> drain_draws;
    std::function<bool()> has_draws;
    std::function<void()> discard_draws;
    std::function<void(bool)> finish_resources;
    std::function<void()> before_submit;
    std::function<bool()> before_wait;
    Slot &prepare();
    Slot &begin();
    std::shared_ptr<void> *retain_slot(const void *ptr);
    void discard() noexcept;
    void validate(const ImagePtr &image) const;
    bool transition(const ImagePtr &image, VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access,
                    VkImageMemoryBarrier2 &barrier, uint32_t mip = 0, uint32_t layer = 0);
    void transfer_pair(const ImagePtr &from, const ImagePtr &to);
    VkCommandBuffer bind(VkPipelineBindPoint point, VkPipelineLayout layout, std::span<const Bindings::Ref> refs);
    void use(const ImagePtr &image, VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access);
    void wait_for(uint64_t value, uint64_t &elapsed_ns);
    void harvest_timing(Slot &slot);
    void reclaim_completed(uint64_t completed);

public:
    struct BufferSlice { VkBuffer buffer; VkDeviceSize offset; VkDeviceAddress address; };
    struct ImmutableSlice { BufferSlice slice{}; std::shared_ptr<void> owner; };
private:
    BufferSlice upload_bytes(std::span<const std::byte>, VkDeviceSize alignment, size_t padding = 4);
public:
    explicit Recorder(Device &device);
    ~Recorder();
    Recorder(const Recorder &) = delete;
    Recorder &operator=(const Recorder &) = delete;
    // Only the host scheduler may transfer a guest process between threads. It
    // holds exclusive access to the process during the drain and pool change.
    void enter_guest_thread(const std::function<void()> &finish);
    uint64_t finish(bool wait);
    uint64_t submitted_work() const { return last_submission; }
    void wait_for(uint64_t value) { wait_for(value,activity.wait_ns); }
    bool is_recording() const { return recording; }
    // Like descriptors, streamed slices expire when their command slot is submitted or discarded.
    uint64_t upload_epoch() const { return recording ? desc_epoch : 0; }
    Activity take_activity();
    void clear(const ImagePtr &image, const std::array<float, 4> &rgba);
    void upload(const ImagePtr &image, std::span<const uint8_t> rgba, uint32_t pitch_pixels);
    void copy(const ImagePtr &from, const ImagePtr &to);
    void resolve_color(const ImagePtr &from, const ImagePtr &to, VkExtent2D size, uint32_t layers = 1);
    void blit(const ImagePtr &from, const ImagePtr &to, VkRect2D dest, VkFilter filter = VK_FILTER_LINEAR);
    std::vector<uint8_t> readback(const ImagePtr &image, ReadbackReason reason);
    std::vector<uint8_t> readback(const ImagePtr &image, const char *label = nullptr);
    // An RGBA8 readback that submits without waiting.
    std::shared_ptr<PendingReadback> readback_async(const ImagePtr &image, ReadbackReason reason);
    // Clears travel with the subresource layout until a rendering load or another access consumes them.
    void clear_image(const ImagePtr &, VkImageSubresourceRange, const VkClearValue &);
    void discard_plane(const ImagePtr &, uint32_t mip, uint32_t layer);
    std::optional<VkClearValue> pending_clear(const ImagePtr &, uint32_t mip, uint32_t layer);
    std::vector<uint8_t> readback_plane(const ImagePtr &, VkImageAspectFlagBits, uint32_t mip, uint32_t layer,
                                        uint32_t texel_bytes, ReadbackReason reason, const char *label = nullptr);
    std::vector<uint8_t> readback_plane(const ImagePtr &image, VkImageAspectFlagBits aspect, uint32_t mip,
                                        uint32_t layer, uint32_t texel_bytes, const char *label = nullptr) {
        return readback_plane(image,aspect,mip,layer,texel_bytes,readback_reason_from(label),label);
    }
    // Reads planes of single-sample images back in one submission.
    struct PlaneRead { ImagePtr image; VkImageAspectFlagBits aspect; uint32_t mip, layer, texel_bytes; };
    std::vector<std::vector<uint8_t>> readback_planes(std::span<const PlaneRead>, ReadbackReason reason, const char *label);
    VkSemaphore acquire_semaphore();
    // Transfer ownership of an acquired signal to the failed swapchain generation.
    VkSemaphore abandon_acquire() noexcept;
    void acquired_image(const ImagePtr &image, VkPipelineStageFlags2 wait_stage);
    void scan_source(const ImagePtr &image);
    std::shared_ptr<const uint64_t> submission_receipt();
    size_t frame_count() const { return frames.size(); }
    void to_present(const ImagePtr &image);
    void sampled(const ImagePtr &image, VkPipelineStageFlags2 stage);
    BufferSlice upload_data(std::span<const std::byte> bytes, VkDeviceSize alignment);
    ImmutableSlice immutable_data(std::span<const std::byte> bytes, VkDeviceSize alignment = 4);
    struct StageUpload { VkDeviceAddress address; std::byte *bytes; };
    StageUpload reserve_stage(size_t bytes);
    BufferSlice upload_copy_data(std::span<const std::byte> bytes);
    // The owner must cover the full aligned, guest-invisible host allocation and keep the bytes
    // unchanged until Vulkan command-buffer retirement (never import live guest RAM directly while
    // speculative frame-ahead retirement can let the guest recycle memory early).
    std::optional<BufferSlice> try_import_host_bytes(std::span<const std::byte>, VkBufferUsageFlags,
                                                     std::shared_ptr<const void> host_owner);
    void upload_plane(const ImagePtr &, VkImageAspectFlagBits, uint32_t mip, uint32_t layer,
                      std::span<const uint8_t>, std::shared_ptr<const void> host_owner = {});
    std::vector<uint8_t> readback_storage(BufferSlice, size_t bytes, ReadbackReason reason);
    struct BufferRead { VkBuffer buffer; VkDeviceSize offset, size; };
    void copy_buffers_async(std::span<const BufferRead>, std::shared_ptr<ReadbackBuffer> &);
    const uint8_t *completed_copy(const ReadbackBuffer &, size_t bytes);
    // The returned mapping lasts until the next command slot is prepared.
    std::span<const uint8_t> readback_buffers(std::span<const BufferRead>, ReadbackReason);
    void host_visible(VkBuffer, VkDeviceSize offset, VkDeviceSize bytes);
    void image_access(const ImagePtr &, VkImageSubresourceRange, VkImageLayout, VkPipelineStageFlags2, VkAccessFlags2);
    void preserve_scaled(const ImagePtr &);
    void resample_depth(const ImagePtr &from, const ImagePtr &to, uint32_t mip, uint32_t layer,
                        VkExtent2D src, VkExtent2D dst);
    // Float depth to R16 texels at the same coordinates, rounded like the CPU depth copy. The
    // destination width must be even.
    void depth_to_r16(const ImagePtr &from, uint32_t src_layer, const ImagePtr &to, uint32_t dst_layer,
                      VkExtent2D src, VkExtent2D dst);
    void queue_attachment(const ImagePtr &, VkImageSubresourceRange, VkExtent2D area, VkFormat,
                          VkRenderingAttachmentInfo &, VkRenderingAttachmentInfo *stencil = nullptr,
                          VkPipelineStageFlags2 feedback = 0);
    void queue_image_access(const ImagePtr &, VkImageSubresourceRange, VkImageLayout, VkPipelineStageFlags2, VkAccessFlags2);
    void flush_barriers();
    VkCommandBuffer commands();
    template <class T>
    void retain(const std::shared_ptr<T> &resource) {
        if (auto *owner = retain_slot(resource.get())) *owner = resource;
    }
    void bind_graphics(std::span<const Bindings::Ref> descriptors);
    void bind_graphics_bindless() { bind_graphics({}); }
    // Pressure can submit earlier draws while the current draw is still resolving textures.
    struct TextureScope {
        Recorder &rec;
        explicit TextureScope(Recorder &r) : rec(r) { ++rec.draw_serial; rec.collecting_slots = true; }
        void finish() { rec.collecting_slots = false; }
        ~TextureScope() { finish(); }
    };
    // A pressure submit must keep all slots used by the unfinished draw pinned.
    void reuse_slot(uint32_t binding, uint32_t index) {
        slot_draw[binding][index] = draw_serial;
    }
    uint32_t use_slot(uint32_t binding, Bindings::Handle &handle) {
        auto state = handle.state.load(std::memory_order_relaxed);
        for (;;) {
            const auto index = uint32_t(state);
            if (index == Bindings::kInvalidSlot) return index;
            auto &last = slot_draw[binding][index];
            if (last) {
                last = draw_serial;
                return index;
            }
            if (handle.state.compare_exchange_weak(state,state + Bindings::Handle::pin,std::memory_order_acquire)) {
                track_slot(binding,index);
                return index;
            }
        }
    }
    void storage_output(const ImagePtr &image);
    VkCommandBuffer bind_compute(std::span<const Bindings::Ref> resources);
    uint64_t graphics_state_epoch() const { return gfx_state_epoch; }
    uint64_t compute_push_epoch() const { return compute_epoch; }
    void notify_graphics_state_dirty() { ++gfx_state_epoch; }
    bool is_owner_thread() const { return owner == std::this_thread::get_id(); }
    void flush_descriptors();
    void on_descriptor_pressure(std::function<void()> drain, std::function<bool()> pending = {},
                                std::function<void()> discard = {}) {
        drain_draws = std::move(drain);
        has_draws = std::move(pending);
        discard_draws = std::move(discard);
    }
    void on_resource_completion(std::function<void(bool)> finish) { finish_resources = std::move(finish); }
    void on_before_submit(std::function<void()> hook) { before_submit = std::move(hook); }
    void on_before_wait(std::function<bool()> sync) { before_wait = std::move(sync); }
    uint64_t submit(VkSemaphore wait = {}, VkSemaphore finished = {}, uint64_t wait_value = 0,
                    VkPipelineStageFlags2 wait_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    void enable_timings();
    // Completed batch from the most recently recycled frame slot.
    struct Timing { uint64_t submission; double ms; };
    std::optional<Timing> last_timing;
};

} // namespace gx2::vk
