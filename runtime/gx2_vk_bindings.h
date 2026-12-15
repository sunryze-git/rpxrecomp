#pragma once
#include "gx2_vk_device.h"
#include <array>
#include <list>
#include <unordered_map>
#include <vector>

namespace gx2::vk {

class Recorder;
struct Capacity { uint32_t images, samplers; };
Capacity descriptor_capacity(const VkPhysicalDeviceVulkan12Properties &limits);
bool fits_push_textures(const VkPhysicalDeviceVulkan12Properties &limits, Capacity capacity);
bool prefer_push_descriptors(VkDriverId driver, std::string_view mode);

// Slot references own the image view/sampler and its backing. Recorders keep
// these references in their frame slots until the last GPU use completes.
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
    static constexpr VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
                                                 VK_SHADER_STAGE_COMPUTE_BIT;
    static constexpr VkDescriptorBindingFlags image_flags = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    static constexpr VkDescriptorBindingFlags sampler_flags = image_flags | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;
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
    std::unordered_map<Key, std::weak_ptr<const Slot>, KeyHash> cache;
    Batches pending;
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
    Ref image(VkImageView view, VkImageLayout layout, std::shared_ptr<void> owner, Recorder &recorder);
    Ref sampler(VkSampler handle, std::shared_ptr<void> owner, Recorder &recorder);
    void submitted(Batches &batch, uint64_t timeline);
    void collect(uint64_t completed);
};

} // namespace gx2::vk
