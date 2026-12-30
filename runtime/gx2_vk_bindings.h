#pragma once
#include "gx2_flat_map.h"
#include "gx2_vk_device.h"
#include <array>
#include <atomic>
#include <list>
#include <vector>

namespace gx2::vk {

class Recorder;
struct Capacity {
    uint32_t images, samplers;
};
Capacity descriptor_capacity(const VkPhysicalDeviceVulkan12Properties &limits);
bool fits_push_textures(const VkPhysicalDeviceVulkan12Properties &limits, Capacity capacity);
bool prefer_push_descriptors(VkDriverId driver, std::string_view mode);

// Raster resources cache handles. The display path can instead retain owning Slot references.
class Bindings {
    struct Key {
        VkImageView view;
        VkImageLayout layout;
        VkSampler sampler;
        bool operator==(const Key &) const = default;
    };
    struct KeyHash {
        size_t operator()(const Key &k) const noexcept {
            uint64_t h = uintptr_t(k.view) ^ (uintptr_t(k.sampler) * 0x9E3779B97F4A7C15ull);
            h = (h ^ (uint64_t(k.layout) * 0xC2B2AE3D27D4EB4Full)) * 0xFF51AFD7ED558CCDull;
            return size_t(h ^ (h >> 29));
        }
    };

public:
    static constexpr uint32_t kInvalidSlot = UINT32_MAX;
    class Handle {
        friend class Bindings;
        friend class Recorder;
        // Low word is the index. Each recorder pins it once until submission.
        static constexpr uint64_t pin = uint64_t{1} << 32;
        std::atomic<uint64_t> state{kInvalidSlot};

    public:
        uint32_t index() const { return uint32_t(state.load(std::memory_order_relaxed)); }
    };
    static constexpr VkShaderStageFlags stages =
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
    static constexpr VkDescriptorBindingFlags image_flags = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                                            VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                                            VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    static constexpr VkDescriptorBindingFlags sampler_flags =
        image_flags | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
    class Slot {
        friend class Bindings;
        Bindings &owner;
        uint32_t binding;
        Key key;
        std::shared_ptr<void> resource;
        Slot(Bindings &owner, uint32_t binding, Key key, uint32_t index, std::shared_ptr<void> resource);

    public:
        const uint32_t index;
        uint32_t binding_kind() const { return binding; }
        VkSampler sampler() const { return key.sampler; }
        bool belongs_to(const Bindings &bindings) const { return &owner == &bindings; }
        ~Slot();
        Slot(const Slot &) = delete;
        Slot &operator=(const Slot &) = delete;
    };
    using Ref = std::shared_ptr<const Slot>;
    struct Batch {
        uint64_t timeline{};
        std::vector<Ref> refs;
    };
    using Batches = std::list<Batch>;

private:
    Device &device;
    VkDescriptorPool pool{};
    std::mutex lock;
    std::array<std::vector<uint32_t>, 2> unused;
    FlatMap<Key, std::weak_ptr<const Slot>, KeyHash> cache;
    Batches pending;
    struct Persistent {
        Handle *handle{};
        uint64_t timeline{};
        // A rejected draw can drop the owner before its recording is submitted or discarded.
        uint32_t detached_pins{};
    };
    std::array<std::vector<Persistent>, 2> persistent;
    std::array<uint32_t, 2> cursor{};
    struct Retired {
        uint32_t binding, index;
        uint64_t timeline;
    };
    std::vector<Retired> retired;
    void make_room(uint32_t binding, Recorder &recorder);
    void update(uint32_t binding, uint32_t index, const VkDescriptorImageInfo &info);
    uint32_t acquire(uint32_t binding, VkDescriptorImageInfo info, Recorder &recorder, Handle *handle);
    void release(uint32_t binding, uint32_t index, Handle *handle);
    void retire(uint32_t binding, uint32_t index);
    friend class Recorder;
    void finish_slots(Recorder &recorder, uint64_t timeline);
    Ref write(uint32_t binding, VkDescriptorImageInfo descriptor, std::shared_ptr<void> owner, Recorder &recorder);
    explicit Bindings(Device &dev) : device(dev) {}

public:
    VkDescriptorSetLayout bindless{}, conversion{}, fragment{};
    VkPipelineLayout graphics{}, compute{};
    VkDescriptorSet set{};
    Capacity capacity{};
    Bindings(Device &dev, Capacity target);
    ~Bindings();
    Bindings(const Bindings &) = delete;
    Bindings &operator=(const Bindings &) = delete;
    // A cached handle stays at a stable address until release. Raw indices are caller-owned.
    uint32_t acquire_image_slot(VkImageView view, VkImageLayout layout, Recorder &recorder, Handle *handle = nullptr);
    uint32_t acquire_sampler_slot(VkSampler sampler, Recorder &recorder, Handle *handle = nullptr);
    void release_image_slot(uint32_t index) { release(0, index, nullptr); }
    void release_sampler_slot(uint32_t index) { release(1, index, nullptr); }
    void release_image_slot(Handle &handle) { release(0, handle.index(), &handle); }
    void release_sampler_slot(Handle &handle) { release(1, handle.index(), &handle); }
    void mark_image_slot_used(uint32_t index, uint64_t timeline);
    Ref image(VkImageView view, VkImageLayout layout, std::shared_ptr<void> owner, Recorder &recorder);
    Ref sampler(VkSampler handle, std::shared_ptr<void> owner, Recorder &recorder);
    void submitted(Batches &batch, uint64_t timeline);
    void collect(uint64_t completed);
};

} // namespace gx2::vk
