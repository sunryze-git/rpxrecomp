// Render an oversized triangle covering a 32x32 target, then flip the AVM address.
// The two pixel shaders differ only in their export swizzle.
#include "audio_output.h"
#include "console_tiling.h"
#include "gx2.h"
#include "gx2_frame_stats.h"
#include "latte_cp.h"
#include "latte_formats.h"
#include "latte_indices.h"
#include "latte_render.h"
#include "latte_stats.h"
#include "avm.h"
#include <SDL3/SDL_hints.h>
#include <cassert>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <fstream>
#include <functional>
#include <random>
#include <set>
#include <thread>
#include "gx2_vk_raster.h"
#include "gx2_vk_prewarm.h"
#include "gx2_vk_pipeline.h"
#include "gx2_vk_bindings.h"
#include "gx2_vk_debug.h"
#include "gx2_vk_scale.h"
#include "gx2_vk_texel.h"
#include "gx2_shader.h"
#include <sys/mman.h>
#include <sys/resource.h>
#ifdef __linux__
#include <poll.h>
#include <sys/eventfd.h>
#endif
void check_pipeline_archive(gx2::vk::Device &);
void check_archive_size(gx2::vk::Device &);
namespace {
using ProfileClock = std::chrono::steady_clock;
const bool profile_conformance = std::getenv("RECOMP_CONFORMANCE_PROFILE") != nullptr;

ProfileClock::time_point profile_start() {
    return profile_conformance ? ProfileClock::now() : ProfileClock::time_point{};
}

long long profile_ns(ProfileClock::time_point start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(ProfileClock::now() - start).count();
}
}
#ifdef GX2_TEST_WRAP_PIPELINE
#include <condition_variable>
#include <optional>
#include <utility>
#include <shaderc/shaderc.h>

namespace {
std::mutex pipeline_mutex;
std::condition_variable pipeline_ready;
bool hold_pipeline{}, entered_pipeline{};
struct PrewarmOrder {
    const unsigned workers = std::clamp(std::thread::hardware_concurrency()/2,2u,6u);
    unsigned started{};
    bool resume{};
};
std::optional<PrewarmOrder> prewarm_order;
// Called before the driver compiles a pipeline or a library with shader stages.
std::function<void(VkPipelineCache, const VkGraphicsPipelineCreateInfo &)> before_stages;
// Compiles with a cache other than this one that found their result there, as far as the driver tells.
VkPipelineCache device_cache{};
// Returns whether the sync succeeds.
std::function<bool()> before_sync;
// Called once, before the next write to a file.
std::function<void()> before_write;
// The index of a prepared set: 21 words of header, then the stages.
struct PreparedIndex {
    static constexpr size_t header = 21, entry = 8 + sizeof(gx2::vk::PreparedShaders::Stage)/4;
    std::filesystem::path path;
    std::vector<uint32_t> words;
    explicit PreparedIndex(const std::filesystem::path &path) : path(path), words(std::filesystem::file_size(path)/4) {
        std::ifstream(path,std::ios::binary).read(reinterpret_cast<char *>(words.data()),std::streamsize(words.size()*4));
    }
    size_t size() const { return (words.size()-header)/entry; }
    gx2::vk::StageDigest digest(size_t i) const {
        gx2::vk::StageDigest out;
        std::copy_n(words.begin()+header+i*entry,8,out.begin());
        return out;
    }
    gx2::vk::PreparedShaders::Stage stage(size_t i) const {
        gx2::vk::PreparedShaders::Stage out;
        std::memcpy(&out,words.data()+header+i*entry+8,sizeof(out));
        return out;
    }
    // Writes a stage with digests that match.
    void write(size_t i, const gx2::vk::PreparedShaders::Stage &stage) {
        std::memcpy(words.data()+header+i*entry+8,&stage,sizeof(stage));
        const auto put = [&](size_t at, std::span<const uint32_t> of) { std::ranges::copy(gx2::hash_spirv_words(of),words.begin()+at); };
        put(header-8,std::span(words).subspan(header));
        put(0,std::span(words).subspan(8,header-8));
        std::ofstream(path,std::ios::binary).write(reinterpret_cast<const char *>(words.data()),std::streamsize(words.size()*4));
    }
};
void flip_byte(const std::filesystem::path &file, uintmax_t at) {
    std::fstream stream(file,std::ios::in|std::ios::out|std::ios::binary);
    stream.seekg(std::streamoff(at));
    const char flipped = char(stream.get() ^ 1);
    stream.seekp(std::streamoff(at));
    stream.put(flipped);
}
std::atomic<unsigned> cache_hits{};
bool hold_optimization{}, entered_optimization{};
VkShaderStageFlags compiling_stages{};
const void *first_stage_rendering{};
std::atomic<unsigned> libraries_created{}, fast_links{}, optimized_binds{};
std::atomic<unsigned> base_pipelines_created{}, compute_pipelines_created{};
std::atomic<unsigned> fixture_stage_compiles{}, fixture_compute_compiles{};
std::atomic<unsigned> compute_dispatches{};
std::atomic<VkPipeline> optimized_pipeline{};
std::atomic<unsigned> render_scopes{}, viewports{}, format_queries{};
std::atomic<unsigned> color_load_clears{};
std::atomic<unsigned> depth_load_clears{}, depth_dropped_stores{}, color_dropped_stores{}, inline_resolves{};
std::atomic<unsigned> transfer_depth_clears{}, transfer_color_clears{}, transfer_resolves{}, color_discard_loads{};
std::atomic<unsigned> stencil_load_clears{}, depth_none{}, stencil_none{}, read_only_scopes{};
thread_local VkImageAspectFlags last_clear_aspects{};
thread_local VkImageLayout last_depth_layout{};
struct DynamicCalls {
    unsigned constants{}, bias{}, reference{}, compare_mask{}, write_mask{}, stencil_op{}, depth_compare{};
    unsigned logic{}, equation{}, coverage{};
    bool operator==(const DynamicCalls &) const = default;
};
thread_local DynamicCalls dynamic_calls;
// While set, D per dispatch and R per rendering scope, in recording order.
thread_local std::string *command_order{};
std::atomic<float> last_min_depth{-1.f}, last_max_depth{-1.f};
std::atomic<unsigned> depth_clip_states{}, depth_clip_disabled{};
std::set<VkQueryPool> occlusion_pools;
unsigned allocated_occlusion_pools{};
bool imprecise_occlusion{};
std::atomic<bool> reject_fragment{};
std::atomic<bool> reject_prewarm{}, prewarm_failure_released{};
struct PrewarmFailure : std::invalid_argument {
    PrewarmFailure() : std::invalid_argument("fixture prewarm failure") {}
    ~PrewarmFailure() override { prewarm_failure_released = true; }
};
thread_local bool fail_staging{};
struct TilingProbe {
    bool active{}, missing_srgb{};
    unsigned linear{}, optimal{};
};
thread_local TilingProbe tiling;
thread_local unsigned fail_scope{};
thread_local unsigned sampled_copies{};
thread_local unsigned image_copies{};
thread_local unsigned sampled_depth_layers{};
void count_barrier(const VkDependencyInfo *info) {
    for (uint32_t i = 0; i < info->imageMemoryBarrierCount; ++i) {
        const auto &barrier = info->pImageMemoryBarriers[i];
        const auto &range = barrier.subresourceRange;
        if ((range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) && barrier.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            for (unsigned layer = 0; layer < 2; ++layer)
                if (layer >= range.baseArrayLayer && layer-range.baseArrayLayer < range.layerCount)
                    sampled_depth_layers |= 1u << layer;
        }
        if (barrier.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL &&
            barrier.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
            (barrier.dstStageMask & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT))
            ++sampled_copies;
    }
}
void count_render_scope(const VkRenderingInfo *info) {
    if (fail_scope && --fail_scope == 0) throw std::invalid_argument("fixture failure issuing queued scope");
    ++render_scopes;
    if (command_order) *command_order += 'R';
    for (unsigned i = 0; i < info->colorAttachmentCount; ++i) {
        const auto &color = info->pColorAttachments[i];
        if (!color.imageView) continue;
        if (color.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) ++color_load_clears;
        if (color.loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE) ++color_discard_loads;
        if (color.storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE) ++color_dropped_stores;
        if (color.resolveImageView) ++inline_resolves;
    }
    if (const auto *depth = info->pDepthAttachment; depth && depth->imageView) {
        last_depth_layout = depth->imageLayout;
        if (depth->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) ++depth_load_clears;
        if (depth->storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE) ++depth_dropped_stores;
        if (depth->storeOp == VK_ATTACHMENT_STORE_OP_NONE) ++depth_none;
        if (depth->imageLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) ++read_only_scopes;
    }
    if (const auto *stencil = info->pStencilAttachment; stencil && stencil->imageView) {
        if (stencil->loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) ++stencil_load_clears;
        if (stencil->storeOp == VK_ATTACHMENT_STORE_OP_NONE) ++stencil_none;
    }
}
// A Vulkan 1.2 device (RECOMP_VK_HIDE=Vulkan1.3) loads the extension commands instead of the linked ones.
PFN_vkCmdPipelineBarrier2 barrier2_khr;
PFN_vkCmdBeginRendering begin_rendering_khr;
VKAPI_ATTR void VKAPI_CALL counted_barrier2_khr(VkCommandBuffer cmd, const VkDependencyInfo *info) {
    count_barrier(info);
    barrier2_khr(cmd,info);
}
VKAPI_ATTR void VKAPI_CALL counted_begin_rendering_khr(VkCommandBuffer cmd, const VkRenderingInfo *info) {
    count_render_scope(info);
    begin_rendering_khr(cmd,info);
}
}
extern "C" decltype(vkCmdPipelineBarrier2) __real_vkCmdPipelineBarrier2;
extern "C" decltype(vkCmdSetBlendConstants) __real_vkCmdSetBlendConstants;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdSetBlendConstants(VkCommandBuffer cmd, const float *values) {
    ++dynamic_calls.constants;
    __real_vkCmdSetBlendConstants(cmd,values);
}
extern "C" decltype(vkCmdSetDepthBias) __real_vkCmdSetDepthBias;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdSetDepthBias(VkCommandBuffer cmd, float bias, float clamp, float slope) {
    ++dynamic_calls.bias;
    __real_vkCmdSetDepthBias(cmd,bias,clamp,slope);
}
extern "C" decltype(vkCmdSetStencilReference) __real_vkCmdSetStencilReference;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdSetStencilReference(VkCommandBuffer cmd, VkStencilFaceFlags face, uint32_t v) {
    ++dynamic_calls.reference;
    __real_vkCmdSetStencilReference(cmd,face,v);
}
extern "C" decltype(vkCmdSetStencilCompareMask) __real_vkCmdSetStencilCompareMask;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdSetStencilCompareMask(VkCommandBuffer cmd, VkStencilFaceFlags face, uint32_t v) {
    ++dynamic_calls.compare_mask;
    __real_vkCmdSetStencilCompareMask(cmd,face,v);
}
extern "C" decltype(vkCmdSetStencilWriteMask) __real_vkCmdSetStencilWriteMask;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdSetStencilWriteMask(VkCommandBuffer cmd, VkStencilFaceFlags face, uint32_t v) {
    ++dynamic_calls.write_mask;
    __real_vkCmdSetStencilWriteMask(cmd,face,v);
}
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdPipelineBarrier2(VkCommandBuffer cmd, const VkDependencyInfo *info) {
    count_barrier(info);
    __real_vkCmdPipelineBarrier2(cmd,info);
}
extern "C" decltype(vkGetDeviceProcAddr) __real_vkGetDeviceProcAddr;
extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL __wrap_vkGetDeviceProcAddr(VkDevice device, const char *name) {
    auto function = __real_vkGetDeviceProcAddr(device,name);
    if (function && !strcmp(name,"vkCmdPipelineBarrier2KHR")) {
        barrier2_khr = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(counted_barrier2_khr);
    }
    if (function && !strcmp(name,"vkCmdBeginRenderingKHR")) {
        begin_rendering_khr = reinterpret_cast<PFN_vkCmdBeginRendering>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(counted_begin_rendering_khr);
    }
    return function;
}
extern "C" decltype(vkCreateQueryPool) __real_vkCreateQueryPool;
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateQueryPool(VkDevice device, const VkQueryPoolCreateInfo *info,
    const VkAllocationCallbacks *allocation, VkQueryPool *pool) {
    auto result = __real_vkCreateQueryPool(device,info,allocation,pool);
    if (result == VK_SUCCESS && info->queryType == VK_QUERY_TYPE_OCCLUSION) {
        occlusion_pools.insert(*pool);
        ++allocated_occlusion_pools;
    }
    return result;
}
extern "C" decltype(vkDestroyQueryPool) __real_vkDestroyQueryPool;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkDestroyQueryPool(VkDevice device, VkQueryPool pool,
    const VkAllocationCallbacks *allocation) {
    occlusion_pools.erase(pool);
    __real_vkDestroyQueryPool(device,pool,allocation);
}
extern "C" decltype(vkGetQueryPoolResults) __real_vkGetQueryPoolResults;
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetQueryPoolResults(VkDevice device, VkQueryPool pool,
    uint32_t first, uint32_t count, size_t size, void *data, VkDeviceSize stride, VkQueryResultFlags flags) {
    if (imprecise_occlusion && occlusion_pools.contains(pool)) {
        assert(first == 0 && count == 1 && size == sizeof(uint64_t) && (flags & VK_QUERY_RESULT_64_BIT));
        const uint64_t any = 1;
        std::memcpy(data,&any,sizeof any);
        return VK_SUCCESS;
    }
    return __real_vkGetQueryPoolResults(device,pool,first,count,size,data,stride,flags);
}
extern "C" decltype(shaderc_compile_into_spv) __real_shaderc_compile_into_spv;
extern "C" shaderc_compilation_result_t __wrap_shaderc_compile_into_spv(shaderc_compiler_t compiler,
    const char *source, size_t size, shaderc_shader_kind kind, const char *file, const char *entry,
    shaderc_compile_options_t options) {
    if (kind == shaderc_vertex_shader || kind == shaderc_fragment_shader) ++fixture_stage_compiles;
    if (kind == shaderc_compute_shader) ++fixture_compute_compiles;
    if (kind == shaderc_fragment_shader && reject_fragment.exchange(false)) {
        source = "#version 460\n#error raster_fixture_rejected_ps\n";
        size = std::strlen(source);
    }
    const auto start = profile_start();
    auto result = __real_shaderc_compile_into_spv(compiler,source,size,kind,file,entry,options);
    if (profile_conformance) printf("GX2BUILD shaderc %lld\n",profile_ns(start));
    return result;
}
extern "C" decltype(vmaCreateBufferWithAlignment) __real_vmaCreateBufferWithAlignment;
extern "C" VkResult __wrap_vmaCreateBufferWithAlignment(VmaAllocator allocator, const VkBufferCreateInfo *info,
    const VmaAllocationCreateInfo *allocation, VkDeviceSize alignment, VkBuffer *buffer, VmaAllocation *memory,
    VmaAllocationInfo *mapping) {
    if (std::exchange(fail_staging,false)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return __real_vmaCreateBufferWithAlignment(allocator,info,allocation,alignment,buffer,memory,mapping);
}
extern "C" VKAPI_ATTR void VKAPI_CALL __real_vkCmdSetViewport(VkCommandBuffer,uint32_t,uint32_t,const VkViewport *);
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdSetViewport(VkCommandBuffer cmd,uint32_t first,uint32_t count,const VkViewport *state) {
    ++viewports;
    last_min_depth = state->minDepth;
    last_max_depth = state->maxDepth;
    __real_vkCmdSetViewport(cmd,first,count,state);
}
extern "C" VKAPI_ATTR void VKAPI_CALL __real_vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice,VkFormat,VkFormatProperties *);
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkGetPhysicalDeviceFormatProperties(VkPhysicalDevice gpu,VkFormat format,VkFormatProperties *properties) {
    ++format_queries;
    __real_vkGetPhysicalDeviceFormatProperties(gpu,format,properties);
    if (tiling.active)
        properties->linearTilingFeatures = tiling.missing_srgb && format == VK_FORMAT_R8G8B8A8_SRGB ?
            0 : properties->optimalTilingFeatures;
}
extern "C" decltype(vkGetPhysicalDeviceImageFormatProperties2) __real_vkGetPhysicalDeviceImageFormatProperties2;
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice gpu,
    const VkPhysicalDeviceImageFormatInfo2 *info, VkImageFormatProperties2 *properties) {
    if (tiling.active && info->tiling == VK_IMAGE_TILING_LINEAR) {
        properties->imageFormatProperties = {{64,64,1},1,1,VK_SAMPLE_COUNT_1_BIT,65536};
        return VK_SUCCESS;
    }
    return __real_vkGetPhysicalDeviceImageFormatProperties2(gpu,info,properties);
}
extern "C" decltype(vmaCreateImage) __real_vmaCreateImage;
extern "C" VkResult __wrap_vmaCreateImage(VmaAllocator allocator, const VkImageCreateInfo *info,
    const VmaAllocationCreateInfo *allocation, VkImage *image, VmaAllocation *memory, VmaAllocationInfo *mapping) {
    if (tiling.active) {
        if (info->tiling == VK_IMAGE_TILING_LINEAR) {
            ++tiling.linear;
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        ++tiling.optimal;
    }
    return __real_vmaCreateImage(allocator,info,allocation,image,memory,mapping);
}
extern "C" VKAPI_ATTR void VKAPI_CALL __real_vkCmdBeginRendering(VkCommandBuffer,const VkRenderingInfo *);
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdBeginRendering(VkCommandBuffer cmd,const VkRenderingInfo *info) {
    count_render_scope(info);
    __real_vkCmdBeginRendering(cmd,info);
}
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreateComputePipelines(VkDevice, VkPipelineCache,
    uint32_t, const VkComputePipelineCreateInfo *, const VkAllocationCallbacks *, VkPipeline *);
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateComputePipelines(VkDevice device, VkPipelineCache cache,
    uint32_t count, const VkComputePipelineCreateInfo *info, const VkAllocationCallbacks *alloc, VkPipeline *out) {
    const auto result = __real_vkCreateComputePipelines(device,cache,count,info,alloc,out);
    ++compute_pipelines_created;
    return result;
}
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __real_vkCreateGraphicsPipelines(VkDevice, VkPipelineCache,
    uint32_t, const VkGraphicsPipelineCreateInfo *, const VkAllocationCallbacks *, VkPipeline *);
extern "C" VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkCreateGraphicsPipelines(VkDevice device, VkPipelineCache cache,
    uint32_t count, const VkGraphicsPipelineCreateInfo *info, const VkAllocationCallbacks *alloc, VkPipeline *out) {
    const bool optimize = info->flags & VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT;
    if (!optimize && reject_prewarm.exchange(false)) {
        std::unique_lock lock(pipeline_mutex);
        entered_pipeline = true;
        pipeline_ready.notify_all();
        assert(pipeline_ready.wait_for(lock, std::chrono::seconds(15), [] { return !hold_pipeline; }));
        throw PrewarmFailure{};
    }
    if (info->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) ++libraries_created;
    else if (!optimize) ++base_pipelines_created;
    for (auto *next = static_cast<const VkBaseInStructure *>(info->pNext); next; next = next->pNext)
        if (!optimize && next->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) ++fast_links;
    const void *raster_next = info->pRasterizationState ? info->pRasterizationState->pNext : nullptr;
    for (auto *next = static_cast<const VkBaseInStructure *>(raster_next); next; next = next->pNext) {
        if (next->sType != VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT) continue;
        ++depth_clip_states;
        if (!reinterpret_cast<const VkPipelineRasterizationDepthClipStateCreateInfoEXT *>(next)->depthClipEnable)
            ++depth_clip_disabled;
    }
    {
        std::unique_lock lock(pipeline_mutex);
        if (prewarm_order) {
            // With monolithic pipelines each worker makes exactly one call per recipe.
            // Let one worker finish, then check what it picked before releasing the rest.
            auto &order = *prewarm_order;
            const unsigned n = ++order.started;
            pipeline_ready.notify_all();
            if (n <= order.workers) {
                assert(pipeline_ready.wait_for(lock,std::chrono::seconds(15),[&] {
                    return order.started > order.workers || (n == 1 && order.resume);
                }));
            } else if (n == order.workers + 1) {
                assert(info->pMultisampleState && !info->pMultisampleState->pSampleMask);
            }
        }
        if (hold_optimization && (info->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) && info->stageCount) {
            const auto *library = static_cast<const VkGraphicsPipelineLibraryCreateInfoEXT *>(info->pNext);
            assert(library->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT);
            assert(library->pNext && library->pNext != first_stage_rendering);
            first_stage_rendering = library->pNext;
            compiling_stages |= info->pStages[0].stage;
            pipeline_ready.notify_all();
            assert(pipeline_ready.wait_for(lock, std::chrono::seconds(15), [] {
                return compiling_stages == (VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
            }));
        }
        if (hold_pipeline) {
            entered_pipeline = true;
            pipeline_ready.notify_all();
            assert(pipeline_ready.wait_for(lock, std::chrono::seconds(15), [] { return !hold_pipeline; }));
        }
        if (optimize && hold_optimization) {
            entered_optimization = true;
            pipeline_ready.notify_all();
            assert(pipeline_ready.wait_for(lock,std::chrono::seconds(15),[] { return !hold_optimization; }));
        }
    }
    if (before_stages && info->stageCount) before_stages(cache,*info);
    VkPipelineCreationFeedback feedback{};
    VkPipelineCreationFeedbackCreateInfo feedback_info{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,info->pNext,&feedback,0,nullptr};
    auto watched = *info;
    watched.pNext = &feedback_info;
    if (device_cache && cache != device_cache && info->stageCount) info = &watched;
    const auto start = profile_start();
    const auto result = __real_vkCreateGraphicsPipelines(device,cache,count,info,alloc,out);
    if (feedback.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) ++cache_hits;
    if (profile_conformance) printf("GX2BUILD pipeline %lld\n",profile_ns(start));
    if (optimize && result == VK_SUCCESS) {
        optimized_pipeline = out[0];
    }
    return result;
}
static thread_local VkDescriptorSet watched_set;
static thread_local VkPipelineLayout watched_layout;
static thread_local unsigned bindless_writes[2], graphics_pushes, push_offset, push_size;
extern "C" size_t __real_fwrite(const void *, size_t, size_t, FILE *);
extern "C" size_t __wrap_fwrite(const void *data, size_t size, size_t count, FILE *file) {
    if (before_write) std::exchange(before_write,{})();
    return __real_fwrite(data,size,count,file);
}
extern "C" int __real_fsync(int);
extern "C" int __wrap_fsync(int fd) { return before_sync && !before_sync() ? -1 : __real_fsync(fd); }
extern "C" decltype(vkUpdateDescriptorSets) __real_vkUpdateDescriptorSets;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkUpdateDescriptorSets(VkDevice device, uint32_t count,
    const VkWriteDescriptorSet *writes, uint32_t copies, const VkCopyDescriptorSet *copy) {
    for (uint32_t i = 0; i < count; ++i)
        if (writes[i].dstSet == watched_set) bindless_writes[writes[i].dstBinding] += writes[i].descriptorCount;
    __real_vkUpdateDescriptorSets(device,count,writes,copies,copy);
}
extern "C" decltype(vkCmdPushConstants) __real_vkCmdPushConstants;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdPushConstants(VkCommandBuffer cmd, VkPipelineLayout layout,
    VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void *data) {
    if (layout == watched_layout) {
        ++graphics_pushes;
        push_offset = offset;
        push_size = size;
    }
    __real_vkCmdPushConstants(cmd,layout,stages,offset,size,data);
}
extern "C" decltype(vkCmdBindPipeline) __real_vkCmdBindPipeline;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdBindPipeline(VkCommandBuffer cmd,VkPipelineBindPoint point,VkPipeline pipeline) {
    if (pipeline == optimized_pipeline) ++optimized_binds;
    __real_vkCmdBindPipeline(cmd,point,pipeline);
}
extern "C" decltype(vkCmdClearDepthStencilImage) __real_vkCmdClearDepthStencilImage;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdClearDepthStencilImage(VkCommandBuffer cmd, VkImage image,
    VkImageLayout layout, const VkClearDepthStencilValue *value, uint32_t count, const VkImageSubresourceRange *ranges) {
    ++transfer_depth_clears;
    last_clear_aspects = ranges[0].aspectMask;
    __real_vkCmdClearDepthStencilImage(cmd,image,layout,value,count,ranges);
}
extern "C" decltype(vkCmdClearColorImage) __real_vkCmdClearColorImage;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdClearColorImage(VkCommandBuffer cmd, VkImage image,
    VkImageLayout layout, const VkClearColorValue *value, uint32_t count, const VkImageSubresourceRange *ranges) {
    ++transfer_color_clears;
    __real_vkCmdClearColorImage(cmd,image,layout,value,count,ranges);
}
extern "C" decltype(vkCmdCopyImage) __real_vkCmdCopyImage;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdCopyImage(VkCommandBuffer cmd, VkImage from, VkImageLayout from_layout,
    VkImage to, VkImageLayout to_layout, uint32_t count, const VkImageCopy *regions) {
    ++image_copies;
    __real_vkCmdCopyImage(cmd,from,from_layout,to,to_layout,count,regions);
}
extern "C" decltype(vkCmdResolveImage) __real_vkCmdResolveImage;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdResolveImage(VkCommandBuffer cmd, VkImage from, VkImageLayout from_layout,
    VkImage to, VkImageLayout to_layout, uint32_t count, const VkImageResolve *regions) {
    ++transfer_resolves;
    __real_vkCmdResolveImage(cmd,from,from_layout,to,to_layout,count,regions);
}
extern "C" decltype(vkCmdDispatch) __real_vkCmdDispatch;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdDispatch(VkCommandBuffer cmd,uint32_t x,uint32_t y,uint32_t z) {
    ++compute_dispatches;
    if (command_order) *command_order += 'D';
    __real_vkCmdDispatch(cmd,x,y,z);
}
#endif

namespace {
struct Type { void *(*make)(); void (*drop)(void *); };
std::vector<Type> &types() { static std::vector<Type> t; return t; }
std::vector<Process *> procs;
std::unique_ptr<gx2::Backend> gpu;
bool shutdown_owner_teardown{};
std::atomic<unsigned> mapped_calls{};
bool lookup_window{}, mem1_alias{}, depth_window{}, conformance_window{};
constexpr uint32_t target = 0x10000, vs = 0x1000, ps = 0x1200, fs = 0x1400, positions = 0x2000;
alignas(4096) uint8_t low_ram[0x50000];
uint8_t *ram = low_ram;
uint32_t frame = 0;
uint32_t scan_address = target;
void gpu_word(uint32_t ea, uint32_t value) { memcpy(ram + ea, &value, 4); }
void submit(latte::Processor &cp, const std::vector<uint32_t> &commands, bool flip = true) {
    for (unsigned i = 0; i < commands.size(); ++i) st32(0x3000 + 4*i, commands[i]);
    uint64_t stamp;
    assert(cp.submit({ram + 0x3000, commands.size()*4}, 0x20000000, stamp));
    assert(cp.pump(200) == latte::Result::Idle && cp.retired == frame + 1);
    ++frame;
    if (flip) latte::present(cp);
}
std::vector<uint32_t> triangle_commands(bool green, unsigned edge_samples = 0, uint32_t output = target,
                                        uint32_t width = 32) {
    constexpr uint32_t export_done = (0x28u << 23) | (1u << 21);
    gpu_word(ps, 0);
    gpu_word(ps + 4, export_done | (green ? 4 | 5 << 3 : 5 | 4 << 3) | (4 << 6) | (5 << 9));
    // Bind and draw using PM4 rather than the GX2 frontend.
    std::vector<uint32_t> commands;
    auto reg = [&](uint32_t address, uint32_t value) {
        commands.insert(commands.end(), {address / 4, value});
    };
    reg(0x28040, output >> 8);
    reg(0x28060, (15 << 10) | 3);
    reg(0x280A0, (0x1A << 2) | (edge_samples ? 2 << 18 : 0));
    reg(0x28238, 0xF);
    reg(0x28808, 0x00CC0000);
    reg(0x28C04, edge_samples);
    reg(0x28244, (32 << 16) | width);
    for (uint32_t addr : {0x2843C, 0x28440, 0x28444, 0x28448}) reg(addr, std::bit_cast<uint32_t>(16.f));
    reg(0x28818, 0x0F);
    reg(0x28894, fs >> 8); reg(0x28898, 4);
    reg(0x28858, vs >> 8); reg(0x2885C, 2);
    reg(0x28840, ps >> 8); reg(0x28844, 1);
    reg(0x28380, 0);
    uint32_t resource = 0x38000 + 320 * 28;
    reg(resource, positions); reg(resource + 4, 23); reg(resource + 8, 8 << 8); reg(resource + 24, 3u << 30);
    reg(0x8958, 4);
    commands.insert(commands.end(), {0xC0012D00, 3, 2});
    return commands;
}
void submit_triangle(latte::Processor &cp, bool green, unsigned edge_samples = 0,
                     uint32_t output = target, bool flip = true) {
    submit(cp, triangle_commands(green, edge_samples, output), flip);
}

void draw(latte::Processor &cp, bool green, unsigned edge_samples = 0) {
    submit_triangle(cp,green,edge_samples);
    auto front = display::flip(tls_process).images[display::kTv];
    auto pixels = gx2::renderer().read_image(front);
    assert(front.width == 32 && front.height == 32 && pixels.size() == 32*32*4);
    if (edge_samples) {
        unsigned red = 0, green = 0, mixed = 0;
        for (size_t i = 0; i < pixels.size(); i += 4) {
            red += pixels[i] == 255;
            green += pixels[i+1] == 255;
            mixed += pixels[i] > 0 && pixels[i+1] > 0;
        }
        assert(red > 400 && green > 400 && mixed >= 16);
        return;
    }
    for (unsigned i = 0; i < pixels.size(); i += 4) {
        assert(pixels[i] == (green ? 0 : 255) && pixels[i+1] == (green ? 255 : 0));
        assert(pixels[i+2] == 0 && pixels[i+3] == 255);
    }
}

void one_shot_icon(latte::Processor &cp, bool async) {
    // Write an icon once, then overwrite the same guest shader address for the
    // scan-out draw. The flip and the later icon read must see both writes.
    constexpr uint32_t icon = 0x18000;
#ifdef GX2_TEST_WRAP_PIPELINE
    if (async) { std::lock_guard lock(pipeline_mutex); hold_pipeline = true; }
#endif
    submit_triangle(cp, false, 0, icon, false);
    submit_triangle(cp, true, 0, target, false);
#ifdef GX2_TEST_WRAP_PIPELINE
    if (async) {
        std::unique_lock lock(pipeline_mutex);
        assert(pipeline_ready.wait_for(lock, std::chrono::seconds(15), [] { return entered_pipeline; }));
        hold_pipeline = false;
    }
    pipeline_ready.notify_all();
#endif
    latte::present(cp);
    for (bool green : {true, false}) {
        if (!green) {
            scan_address = icon;
            submit(cp, {0x28238 / 4, 0}); // Flip to the icon without drawing it again.
        }
        auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 32*32*4);
        for (unsigned i = 0; i < pixels.size(); i += 4) {
            if (pixels[i] != (green ? 0 : 255) || pixels[i+1] != (green ? 255 : 0))
                std::fprintf(stderr,"%s pixel %u: got red %u green %u\n",
                             green ? "first scan" : "one-shot icon", i/4, pixels[i], pixels[i+1]);
            assert(pixels[i] == (green ? 0 : 255) && pixels[i+1] == (green ? 255 : 0));
            assert(pixels[i+2] == 0 && pixels[i+3] == 255);
        }
    }
    // Quit with work outstanding. The device must outlive the workers.
    submit_triangle(cp, true, 2, target, false);
}

void null_export(latte::Processor &cp) {
    submit_triangle(cp, false);
    // Export green to CB0 and red to CB2 from one PS. Only CB0 is bound.
    gpu_word(ps, 0);
    gpu_word(ps + 4, (0x27u << 23) | 4 | (5 << 3) | (4 << 6) | (5 << 9));
    gpu_word(ps + 8, 2);
    gpu_word(ps + 12, (0x28u << 23) | (1u << 21) | 5 | (4 << 3) | (4 << 6) | (5 << 9));
    submit(cp, {0x28844/4, 2, 0xC0012D00, 3, 2});
    const auto image = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(image.size() == 32*32*4);
    for (size_t i = 0; i < image.size(); i+=4)
        assert(image[i] == 0 && image[i+1] == 255 && image[i+2] == 0 && image[i+3] == 255);
}

gx2::Surface fixture_surface(uint32_t address, uint32_t format = 0x1a, unsigned aa = 0) {
    gx2::Surface s{};
    s.image = address;
    s.dim = aa ? 6 : 1;
    s.mip_levels = s.depth = 1;
    s.width = s.height = 32;
    s.format = format;
    s.aa = aa;
    s.tile_mode = 1;
    gx2::calc_surface(s);
    return s;
}

uint16_t d16(float z) { return uint16_t(std::lround(std::clamp(double(z),0.,1.)*65535)); }

uint32_t depth_texel_bytes(VkFormat format) { return format == VK_FORMAT_D16_UNORM ? 2 : 4; }

// A depth texel of an image of this format, as its depth aspect copies to a buffer.
uint32_t depth_word(VkFormat format, float z) {
    if (format == VK_FORMAT_D16_UNORM) return d16(z);
    if (format == VK_FORMAT_D24_UNORM_S8_UINT) return uint32_t(std::lround(std::clamp(double(z),0.,1.)*16777215));
    return std::bit_cast<uint32_t>(z);
}

float depth_value(VkFormat format, const uint8_t *texel) {
    uint32_t word = 0;
    std::memcpy(&word,texel,depth_texel_bytes(format));
    if (format == VK_FORMAT_D16_UNORM) return word / 65535.f;
    if (format == VK_FORMAT_D24_UNORM_S8_UINT) return (word & 0xffffffu) / 16777215.f;
    return std::bit_cast<float>(word);
}

std::vector<uint8_t> depth_plane(VkFormat format, std::span<const float> z) {
    const uint32_t bytes = depth_texel_bytes(format);
    std::vector<uint8_t> plane(z.size()*bytes);
    for (size_t i = 0; i < z.size(); ++i) {
        const uint32_t word = depth_word(format,z[i]);
        std::memcpy(&plane[i*bytes],&word,bytes);
    }
    return plane;
}

void expect_rgba(const std::vector<uint8_t> &pixels, std::array<uint8_t,4> rgba) {
    assert(pixels.size() == 32*32*4);
    for (size_t i = 0; i < pixels.size(); i += 4) {
        if (!std::equal(rgba.begin(),rgba.end(),pixels.begin()+i)) {
            std::fprintf(stderr,"pixel %zu is %u,%u,%u,%u, expected %u,%u,%u,%u\n",i/4,
                pixels[i],pixels[i+1],pixels[i+2],pixels[i+3],rgba[0],rgba[1],rgba[2],rgba[3]);
            assert(false);
        }
    }
}

gx2::State triangle_state(gx2::ShaderRegisters &regs) {
    regs.fs_size = 32; regs.vs_size = 16; regs.ps_size = 8;
    regs.vs[16] = 1;
    gx2::State state;
    state.shader_regs = &regs;
    state.vertex_shader = vs; state.fetch_shader = fs; state.pixel_shader = ps;
    state.attrib_buffers[0] = {positions,24,8};
    state.color_set[0] = true;
    state.color_buffers[0].surface = fixture_surface(target);
    state.viewport[2] = state.viewport[3] = 32;
    return state;
}

#ifdef GX2_TEST_WRAP_PIPELINE
void dynamic_state_calls() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    if (std::getenv("RECOMP_VK_DISABLE_EDS3")) assert(!dev.eds3_alpha_to_coverage && !dev.eds3_blend);
    PipelineState pipeline{};
    pipeline.alpha_to_coverage = true;
    assert(canonicalize_pipeline_state(dev,pipeline).alpha_to_coverage == !dev.eds3_alpha_to_coverage);
    assert(bool(dev.eds3_mask() & 128) == dev.eds3_alpha_to_coverage);
    static const auto stencil = dev.cmd_set_stencil_op;
    static const auto depth = dev.cmd_set_depth_compare_op;
    static const auto logic = dev.cmd_set_logic_op;
    static const auto equation = dev.cmd_set_color_blend_equation;
    static const auto coverage = dev.cmd_set_alpha_to_coverage_enable;
    dev.cmd_set_stencil_op = +[](VkCommandBuffer cmd, VkStencilFaceFlags face, VkStencilOp fail, VkStencilOp pass,
                                 VkStencilOp zfail, VkCompareOp compare) {
        ++dynamic_calls.stencil_op;
        stencil(cmd,face,fail,pass,zfail,compare);
    };
    dev.cmd_set_depth_compare_op = +[](VkCommandBuffer cmd, VkCompareOp op) {
        ++dynamic_calls.depth_compare;
        depth(cmd,op);
    };
    if (logic) dev.cmd_set_logic_op = +[](VkCommandBuffer cmd, VkLogicOp op) {
        ++dynamic_calls.logic;
        logic(cmd,op);
    };
    if (equation) dev.cmd_set_color_blend_equation = +[](VkCommandBuffer cmd, uint32_t first, uint32_t n,
                                                         const VkColorBlendEquationEXT *eq) {
        assert(first == 1 && n == 1);
        ++dynamic_calls.equation;
        equation(cmd,first,n,eq);
    };
    if (coverage) dev.cmd_set_alpha_to_coverage_enable = +[](VkCommandBuffer cmd, VkBool32 enable) {
        ++dynamic_calls.coverage;
        coverage(cmd,enable);
    };
    Recorder rec(dev);
    const auto cmd = rec.commands();
    DrawState state{};
    state.viewport = {0,0,32,32,0,1};
    state.scissor.extent = {32,32};
    state.color_count = 2;
    state.record(dev,cmd);
    auto previous = state;
    auto record = [&](DynamicCalls expected) {
        dynamic_calls = {};
        state.record(dev,cmd,&previous);
        assert(dynamic_calls == expected);
        previous = state;
    };
    state.front = state.back = {VK_STENCIL_OP_REPLACE,VK_STENCIL_OP_KEEP,VK_STENCIL_OP_KEEP,VK_COMPARE_OP_EQUAL,3,7,9};
    state.depth_compare = VK_COMPARE_OP_LESS;
    state.bias_constant = 2;
    state.constants[1] = 1;
    state.logic_op = VK_LOGIC_OP_XOR;
    state.color_blend_equation[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
    state.color_blend_equation[1].srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
    record({});
    const DynamicCalls full{1,1,2,2,2,2,1,dev.eds3_logic_op,dev.eds3_blend,dev.eds3_alpha_to_coverage};
    auto enable = [&](bool on) {
        state.depth_test = state.stencil_test = state.depth_bias = on;
        state.color_blend_enable[1] = state.logic_op_enable = state.alpha_to_coverage = on;
    };
    enable(true);
    record(full);
    ++state.front.reference;
    record({.reference=1});
    ++state.back.writeMask;
    record({.write_mask=1});
    ++state.front.compareMask;
    record({.compare_mask=1});
    state.front.passOp = VK_STENCIL_OP_ZERO;
    record({.stencil_op=1});
    enable(false);
    record({.coverage=dev.eds3_alpha_to_coverage});
    ++state.back.reference;
    state.constants[0] = 0.25f;
    state.bias_slope = 1;
    state.depth_compare = VK_COMPARE_OP_ALWAYS;
    state.logic_op = VK_LOGIC_OP_AND;
    state.color_blend_equation[1].srcColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    record({});
    enable(true);
    record(full);
    record({});
    dev.cmd_set_stencil_op = stencil;
    dev.cmd_set_depth_compare_op = depth;
    dev.cmd_set_logic_op = logic;
    dev.cmd_set_color_blend_equation = equation;
    dev.cmd_set_alpha_to_coverage_enable = coverage;
    rec.finish(true);
}
#endif

void fetch_formats() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    gpu_word(ps,0);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    // Reuse the VS with another format, different selectors and an unaligned stride.
    constexpr uint32_t x_only = fs+0x100, flat = fs+0x200, wide = fs+0x300, odd = positions+0x100;
    std::memcpy(ram+x_only,ram+fs,regs.fs_size);
    gpu_word(x_only+20,(0x0eu << 22) | 1 << 12 | 4 << 15 | 5 << 18);
    std::memcpy(ram+flat,ram+fs,regs.fs_size);
    gpu_word(flat+20,(0x1eu << 22) | 4 << 12 | 4 << 15 | 5 << 18);
    // Four floats at an 8-byte stride: the last vertex's element ends past the buffer, but the console
    // checks only its first 4 bytes.
    std::memcpy(ram+wide,ram+fs,regs.fs_size);
    gpu_word(wide+20,(0x23u << 22) | 1 << 12 | 4 << 15 | 5 << 18);
    // At a 9-byte stride each element reads from the word its address rounds down to.
    for (unsigned n = 0; n < 3; ++n) std::memcpy(ram+odd+(9*n & ~3u),ram+positions+8*n,8);
    std::array<ImagePtr,6> images;
    resources.begin_batch();
    for (unsigned i = 0; i < images.size(); ++i) {
        state.fetch_shader = i == 1 ? x_only : i == 2 ? flat : i == 5 ? wide : fs;
        if (i == 3) state.attrib_buffers[0] = {odd,26,9};
        if (i == 4) state.attrib_buffers[0] = {positions,24,8};
        auto &s = state.color_buffers[0].surface;
        s = fixture_surface(target + 0x4000*i);
        images[i] = resources.color(s).image;
        rec.clear(images[i],{1,0,0,1});
        resources.written(s);
        raster.draw(state,4,3,0,0,0,1);
    }
    raster.flush();
    resources.end_batch();
    expect_rgba(rec.readback(images[0]),{0,255,0,255});
    expect_rgba(rec.readback(images[1]),{255,0,0,255});
    expect_rgba(rec.readback(images[2]),{255,0,0,255});
    expect_rgba(rec.readback(images[3]),{0,255,0,255});
    expect_rgba(rec.readback(images[4]),{0,255,0,255});
    expect_rgba(rec.readback(images[5]),{0,255,0,255});
}

// Fetch shaders 256 bytes apart, each reading five buffers, decode and draw right in any order.
void fetch_shader_slots() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    gpu_word(ps,0);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    constexpr unsigned shaders = 8, buffers = 5;
    regs.fs_size = 16 + 16*buffers;
    // The first fetch is the position, and odd shaders read it as one float so the triangle is empty. The others
    // fetch semantics the vertex shader never reads.
    for (unsigned k = 0; k < shaders; ++k) {
        const uint32_t address = fs + 0x100*(k+1);
        gpu_word(address,2);
        gpu_word(address+4,(2u<<23) | (1u<<21) | ((buffers-1)<<10));
        for (unsigned i = 0; i < buffers; ++i) {
            const uint32_t format = i == 0 && (k & 1) ? 0x0eu : 0x1eu;
            gpu_word(address+16+16*i,(160+i) << 8);
            gpu_word(address+20+16*i,(i ? 10+i : 0) | (format << 22) | 1 << 12 | 4 << 15 | 5 << 18);
            gpu_word(address+24+16*i,2u << 16);
            gpu_word(address+28+16*i,0);
        }
    }
    std::vector<ImagePtr> images;
    resources.begin_batch();
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (unsigned i = 1; i < buffers; ++i) state.attrib_buffers[i] = {positions+0x100*(pass+i),24,8};
        for (unsigned k = 0; k < shaders; ++k) {
            state.fetch_shader = fs + 0x100*(k+1);
            auto &surface = state.color_buffers[0].surface;
            surface = fixture_surface(target + 0x1000*uint32_t(images.size()));
            images.push_back(resources.color(surface).image);
            rec.clear(images.back(),{1,0,0,1});
            resources.written(surface);
            raster.draw(state,4,3,0,0,0,1);
        }
    }
    raster.flush();
    resources.end_batch();
    for (unsigned i = 0; i < images.size(); ++i)
        expect_rgba(rec.readback(images[i]),i & 1 ? std::array<uint8_t,4>{255,0,0,255} : std::array<uint8_t,4>{0,255,0,255});
}

void long_draw_batch() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    Raster raster(device,recorder,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    gpu_word(ps,0);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    auto &surface = state.color_buffers[0].surface;
    auto first = resources.color(surface).image;
    recorder.clear(first,{1,0,0,1});
    auto receipt = recorder.submission_receipt();
    resources.begin_batch();
#ifdef GX2_TEST_WRAP_PIPELINE
    // The fast link is usable even while the optimized link is still pending.
    {
        std::lock_guard lock(pipeline_mutex);
        hold_optimization = device.fast_pipeline_link;
    }
#endif
    // A resource batch can span many render scopes. Work should reach the queue
    // before the guest asks for completion, even when each scope is small.
    for (unsigned i = 0; i < 512; ++i) {
        raster.draw(state,4,3,0,0,0,1);
        if (i%64 == 63) raster.flush();
    }
    assert(*receipt);
#ifdef GX2_TEST_WRAP_PIPELINE
    {
        std::lock_guard lock(pipeline_mutex);
        hold_optimization = false;
    }
    pipeline_ready.notify_all();
#endif
    surface = fixture_surface(target+0x4000);
    auto second = resources.color(surface).image;
    recorder.clear(second,{1,0,0,1});
    raster.draw(state,4,3,0,0,0,1);
    raster.flush();
    resources.end_batch();
    assert(recorder.finish(true) > *receipt);
    expect_rgba(recorder.readback(first),{0,255,0,255});
    expect_rgba(recorder.readback(second),{0,255,0,255});
}

void geometry_eviction(bool byte_limit) {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    gpu_word(ps,0);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    // The triangle's indices hit the limit. Its first vertex upload evicts the cache.
    if (byte_limit) {
        constexpr unsigned count = (64u << 20)/4-3;
        resources.index_data({0,0,count},[] { return ConvertedIndices{std::vector<uint32_t>(count)}; });
    } else {
        for (unsigned i = 1; i < 16384; ++i)
            resources.index_data({0,0,i},[] { return ConvertedIndices{}; });
    }
    raster.draw(state,4,3,0,0,0,1);
    raster.flush();
    expect_rgba(rec.readback(resources.drawn_color(state.color_buffers[0].surface)),{0,255,0,255});
}

void initial_color_clear() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    {
        const auto s = fixture_surface(0x40000,0x122);
        const std::array<uint32_t,4> color{0x12345678,0xabcdef01,0x80000000,0xffffffff};
        for (uint32_t i = 0; i < s.image_size; i += sizeof(color))
            std::memcpy(ram+s.image+i,color.data(),sizeof(color));
        resources.guest_changed(s.image,s.image_size,0,0,true,[]{});
        const auto bytes = rec.readback_plane(resources.color(s).image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,16);
        assert(bytes.size() == 32*32*sizeof(color));
        for (size_t i = 0; i < bytes.size(); i += sizeof(color))
            assert(std::memcmp(bytes.data()+i,color.data(),sizeof(color)) == 0);
    }
    gpu_word(ps,0);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    constexpr uint32_t word = 0xef753213;
    constexpr std::array<uint8_t,4> clear{0x13,0x32,0x75,0xef}, green{0,255,0,255};
    enum FirstUse { Draw, Read, Partial, Srgb, Discard, Copy, Scaled };
    for (auto first : {Draw,Read,Partial,Srgb,Discard,Copy,Scaled}) {
        // The raw depth clear supplies a nonzero initial color for the new target.
        auto &surface = state.color_buffers[0].surface;
        surface = fixture_surface(target + first*0x4000);
        auto depth = fixture_surface(surface.image,0x0e);
        resources.depth(depth);
        resources.written(depth,0,0,true);
        assert(resources.fill_depth_words(depth,resources.depth_word_span(depth,0),word));
        resources.depth_words_written(depth,word);
        const auto view = resources.color(surface);
        const auto &image = view.image;
        rec.finish(false);
        if (first == Discard) {
            raster.draw(state,4,3,0,0,0,1);
            raster.flush();
            rec.abandon_acquire();
        }
        if (first == Read || first == Discard) expect_rgba(rec.readback(image),clear);
        if (first == Copy) {
            auto copy = std::make_shared<Image>(device,image->extent);
            rec.copy(image,copy);
            expect_rgba(rec.readback(copy),clear);
        }
        if (first == Scaled) {
            auto copy = scaled_target(device,rec,image,view.range,2);
            const auto pixels = rec.readback(copy);
            assert(pixels.size() == 64*64*4);
            for (size_t i = 0; i < pixels.size(); i += 4)
                assert(std::equal(clear.begin(),clear.end(),pixels.begin()+i));
        }
        if (first == Srgb) surface.format = 0x41a;
        state.depth_set = state.depth_test = first == Partial;
        if (state.depth_set) {
            auto &small = state.depth_buffer.surface;
            small = fixture_surface(0x30000,0x0e);
            small.height = 16;
            gx2::calc_surface(small);
            state.depth_func = 7;
        }
#ifdef GX2_TEST_WRAP_PIPELINE
        const auto before = color_load_clears.load();
#endif
        state.scissor[2] = 8;
        for (unsigned i = 0; i < 2; ++i) {
            state.scissor[0] = 8*i;
            raster.draw(state,4,3,0,0,0,1);
            raster.flush();
        }
#ifdef GX2_TEST_WRAP_PIPELINE
        assert(color_load_clears == before + (first == Draw || first == Scaled));
#endif
        const auto pixels = rec.readback(image);
        assert(pixels.size() == 32*32*4);
        for (unsigned y = 0; y < 32; ++y)
            for (unsigned x = 0; x < 32; ++x) {
                auto &expected = x < 16 && (first != Partial || y < 16) ? green : clear;
                assert(std::equal(expected.begin(),expected.end(),pixels.begin() + 4*(y*32+x)));
            }
    }
}

// Clears and resolves wait in the draw batch. The scope after a full clear loads it, a scope whose depth
// or samples the next use clears drops its store, and a multisampled scope resolves as it ends.
void tbdr_render_passes() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    gpu_word(ps,0);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    constexpr std::array<uint8_t,4> green{0,255,0,255}, red{255,0,0,255};
#ifdef GX2_TEST_WRAP_PIPELINE
    struct Counts { unsigned load_depth, drop_depth, load_color, drop_color, resolve_views, clears, resolves; };
    const auto counts = [] {
        return Counts{depth_load_clears, depth_dropped_stores, color_load_clears, color_dropped_stores,
                      inline_resolves, transfer_depth_clears, transfer_resolves};
    };
    // Other render scales draw to scaled copies, so only native scopes keep these counts.
    const auto expect = [](const Counts &before, const Counts &after, Counts delta) {
        if (render_scale() != 1) return;
        assert(after.load_depth - before.load_depth == delta.load_depth);
        assert(after.drop_depth - before.drop_depth == delta.drop_depth);
        assert(after.load_color - before.load_color == delta.load_color);
        assert(after.drop_color - before.drop_color == delta.drop_color);
        assert(after.resolve_views - before.resolve_views == delta.resolve_views);
        assert(after.clears - before.clears == delta.clears);
        assert(after.resolves - before.resolves == delta.resolves);
    };
#endif
    const auto draw = [&](uint32_t width) {
        state.scissor[2] = width;
        raster.draw(state,4,3,0,0,0,1);
    };

    auto &depth = state.depth_buffer.surface;
    depth = fixture_surface(0x30000,0x0e);
    state.depth_set = state.depth_test = state.depth_write = true;
    state.depth_func = 7;
    const auto image = resources.depth(depth).image;
    const auto format = image->format;
    const auto read_depth = [&] {
        return rec.readback_plane(image,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,depth_texel_bytes(format),ReadbackReason::Internal);
    };
    // Left of x = 16 holds the drawn depth, the rest the given value.
    const auto expect_depth = [&](float drawn, float rest) {
        const auto plane = read_depth();
        for (unsigned y = 0; y < 32; ++y)
            for (unsigned x = 0; x < 32; ++x)
                assert(depth_value(format,&plane[(y*32+x)*depth_texel_bytes(format)]) == (x < 16 ? drawn : rest));
    };
#ifdef GX2_TEST_WRAP_PIPELINE
    auto before = counts();
#endif
    // The new depth target's initial clear loads with its first scope.
    draw(32);
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto first = counts();
    assert(render_scale() != 1 || (first.load_depth - before.load_depth == 1 && first.clears == before.clears));
#endif
    const float z = depth_value(format,read_depth().data());
    assert(z != 0.25f && z != 0.75f);
    expect_depth(z,z);

    // Draw, clear, draw in one batch: the clear replaces the first scope's depth unread.
#ifdef GX2_TEST_WRAP_PIPELINE
    before = counts();
#endif
    draw(32);
    raster.clear_depth(depth,0,0.25f,0,3);
    draw(16);
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    expect(before, counts(), {1,1,0,0,0,0,0});
#endif
    expect_depth(z,0.25f);

    // A clear with no draws before it still loads with the next scope, which keeps its store.
#ifdef GX2_TEST_WRAP_PIPELINE
    before = counts();
#endif
    raster.clear_depth(depth,0,0.75f,0,3);
    draw(16);
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    expect(before, counts(), {1,0,0,0,0,0,0});
#endif
    expect_depth(z,0.75f);

    // A readback of a cleared target records the clear first.
#ifdef GX2_TEST_WRAP_PIPELINE
    before = counts();
#endif
    raster.clear_depth(depth,0,0.125f,0,3);
    const auto cleared = read_depth();
    for (size_t i = 0; i < cleared.size(); i += depth_texel_bytes(format)) assert(depth_value(format,&cleared[i]) == 0.125f);
#ifdef GX2_TEST_WRAP_PIPELINE
    expect(before, counts(), {0,0,0,0,0,1,0});
#endif

    // Resolve, clear and draw a multisampled target in one batch.
    state.depth_set = state.depth_test = state.depth_write = false;
    regs.sample_log2 = 2;
    auto &color = state.color_buffers[0].surface;
    color = fixture_surface(0x40000,0x1a,2);
    const auto resolved = fixture_surface(0x48000), later = fixture_surface(0x4c000);
    const auto halves = [](const std::vector<uint8_t> &pixels, std::array<uint8_t,4> left, std::array<uint8_t,4> right) {
        assert(pixels.size() == 32*32*4);
        for (unsigned y = 0; y < 32; ++y)
            for (unsigned x = 0; x < 32; ++x) {
                const auto &expected = x < 16 ? left : right;
                assert(std::equal(expected.begin(),expected.end(),pixels.begin() + 4*(y*32+x)));
            }
    };
    draw(32);
    raster.flush();
    assert(resources.drawn_color(color)->info.samples == VK_SAMPLE_COUNT_4_BIT);
#ifdef GX2_TEST_WRAP_PIPELINE
    before = counts();
#endif
    const float clear_red[4] = {1,0,0,1};
    draw(32);
    assert(raster.resolve_color(color,resolved,{32,32}));
    raster.clear_color(color,0,0,clear_red);
    draw(16);
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    expect(before, counts(), {0,0,1,1,1,0,0});
#endif
    expect_rgba(rec.readback(resources.color(resolved).image),green);
    // With no scope before it the resolve records on its own, and the samples it reads were stored.
#ifdef GX2_TEST_WRAP_PIPELINE
    before = counts();
#endif
    assert(raster.resolve_color(color,later,{32,32}));
#ifdef GX2_TEST_WRAP_PIPELINE
    expect(before, counts(), {0,0,0,0,0,0,1});
#endif
    halves(rec.readback(resources.color(later).image),green,red);
    // A partial resolve stays a separate resolve after the scope, which keeps its samples.
#ifdef GX2_TEST_WRAP_PIPELINE
    before = counts();
#endif
    draw(32);
    assert(raster.resolve_color(color,resolved,{16,32}));
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    expect(before, counts(), {0,0,0,0,0,0,1});
#endif
    expect_rgba(rec.readback(resources.color(resolved).image),green);

    // A tiled texture load queued between two draws to one target records before their one scope.
    regs.sample_log2 = 0;
    color = fixture_surface(target);
    gx2::Texture texture{};
    texture.surface = fixture_surface(0xe3500000);
    texture.surface.width = texture.surface.height = 512;
    texture.surface.tile_mode = 4;
    texture.surface.swizzle = 0x300;
    gx2::calc_surface(texture.surface);
    texture.view_num_mips = texture.view_num_slices = 1;
    std::vector<uint8_t> texels(512*512*4);
    for (size_t i = 0; i < texels.size(); ++i) texels[i] = (i ^ (i / 503)) & 255;
    gx2::write_level(texture.surface,0,0,texels);
    resources.invalidate(texture.surface.image,texture.surface.image_size);
    draw(32);
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    std::string order;
    command_order = &order;
#endif
    draw(32);
    const auto loaded = resources.sample(texture).image;
    draw(16);
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    command_order = nullptr;
    if (render_scale() == 1) assert(order == (gpu_guest_upload(device) ? "DR" : "R"));
#endif
    assert(rec.readback(loaded) == texels);
    expect_rgba(rec.readback(resources.drawn_color(color)),green);
    // Single-sample stores can be dropped at native size and on the scaled copy.
#ifdef GX2_TEST_WRAP_PIPELINE
    before = counts();
#endif
    draw(32);
    raster.clear_color(color,0,0,clear_red);
    draw(16);
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(color_dropped_stores == before.drop_color + 1 && color_load_clears == before.load_color + 1);
#endif
    halves(rec.readback(resources.drawn_color(color)),green,red);
    std::printf("tbdr-render-passes: clears load in scopes, dead stores dropped, resolves inline\n");
}

void tbdr_extended() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    gpu_word(ps,0);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    const auto draw = [&] { raster.draw(state,4,3,0,0,0,1); };
    auto &cb = state.color_buffers[0];
    constexpr std::array<uint8_t,4> green{0,255,0,255}, red{255,0,0,255};
    constexpr float clear_red[]{1,0,0,1};

    // No initial value is needed for a discarded plane. The second pass must preserve the first.
    const auto fresh = resources.color(cb.surface,0,0,{},true).image;
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto discarded = color_discard_loads.load();
#endif
    draw();
    raster.flush();
    state.scissor[2] = 16;
    draw();
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(color_discard_loads == discarded + 1);
#endif
    expect_rgba(rec.readback(fresh),green);
    state.scissor[2] = 32;
    state.depth_set = state.depth_test = true;
    state.depth_write = false;
    state.depth_func = VK_COMPARE_OP_ALWAYS;
    auto &depth = state.depth_buffer.surface;
    for (auto format : {0x11u,0x1cu}) {
        depth = fixture_surface(format == 0x11 ? 0x30000 : 0x34000,format);
        const auto image = resources.depth(depth).image;
        const auto stencil = [&] { return rec.readback_plane(image,VK_IMAGE_ASPECT_STENCIL_BIT,0,0,1); };
        const auto check_depth = [&] {
            const auto plane = rec.readback_plane(image,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,4);
            for (size_t i = 0; i < plane.size(); i += 4)
                assert(std::abs(depth_value(image->format,plane.data()+i)-0.25f) < 1e-6f);
        };
        raster.clear_depth(depth,0,1,0x5a,3);
        draw();
        raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
        const auto clears = transfer_depth_clears.load(), z = depth_load_clears.load(), s = stencil_load_clears.load();
        const auto z_none = depth_none.load(), s_none = stencil_none.load(), ro = read_only_scopes.load();
#endif
        raster.clear_depth(depth,0,0.25f,0,1);
        rec.finish(false);
        draw();
        raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
        assert(transfer_depth_clears == clears && depth_load_clears == z+1 && stencil_load_clears == s);
        assert(depth_none == z_none && stencil_none == s_none+1);
        assert(last_depth_layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL);
#endif
        assert(std::ranges::all_of(stencil(), [](uint8_t x) { return x == 0x5a; }));
        check_depth();
        draw();
        raster.clear_depth(depth,0,0,0xa5,2);
        draw();
        raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
        assert(transfer_depth_clears == clears && depth_load_clears == z+1 && stencil_load_clears == s+1);
        assert(depth_none == z_none+2 && stencil_none == s_none+2 && read_only_scopes == ro+1);
        assert(last_depth_layout == VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL);
#endif
        check_depth();
        assert(std::ranges::all_of(stencil(), [](uint8_t x) { return x == 0xa5; }));
        raster.clear_depth(depth,0,1,0x33,2);
        rec.finish(false);
        raster.clear_depth(depth,0,1,0x44,2);
        rec.abandon_acquire();
        assert(std::ranges::all_of(stencil(), [](uint8_t x) { return x == 0x33; }));
#ifdef GX2_TEST_WRAP_PIPELINE
        assert(transfer_depth_clears == clears+1 && last_clear_aspects == VK_IMAGE_ASPECT_STENCIL_BIT);
#endif
        check_depth();
        // A write in the middle of an otherwise read-only scope must survive the final draw.
        draw();
        state.stencil_test = true;
        state.stencil_front[1] = VK_STENCIL_OP_REPLACE;
        state.stencil_front_mask[2] = 0x9c;
        draw();
        state.stencil_test = false;
        draw();
        raster.flush();
        assert(std::ranges::all_of(stencil(), [](uint8_t x) { return x == 0x9c; }));
        check_depth();
    }

    state.depth_set = state.depth_test = false;
    cb.surface = fixture_surface(0x20000);
    cb.surface.width = cb.surface.height = 64;
    cb.surface.depth = cb.surface.mip_levels = 2;
    cb.surface.dim = 5;
    cb.surface.mipmaps = 0x29000;
    gx2::calc_surface(cb.surface);
    cb.view_mip = cb.view_first_slice = 1;
    const auto array = resources.color(cb.surface,1,1).image;
    for (const auto &[mip, layer] : {std::pair{0u, 2u}, std::pair{2u, 0u}, std::pair{13u, 2047u}}) {
        bool refused = false;
        try { resources.color(cb.surface,mip,layer); } catch (const std::invalid_argument &) { refused = true; }
        assert(refused);
        raster.clear_color(cb.surface,mip,layer,clear_red);
    }
    {
        auto volume = depth;
        volume.dim = 2;
        volume.depth = 4;
        volume.image = 0x60000;
        gx2::calc_surface(volume);
        bool refused = false;
        try { resources.depth(volume,1); } catch (const std::invalid_argument &) { refused = true; }
        assert(refused);
        raster.clear_depth(volume,1,0,0,3);
    }
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto scopes = render_scopes.load(), loads = color_load_clears.load(), drops = color_dropped_stores.load();
    const auto transfers = transfer_color_clears.load();
#endif
    draw();
    raster.clear_color(cb.surface,1,0,clear_red);
    draw();
    raster.clear_color(cb.surface,1,1,clear_red);
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(render_scopes == scopes);
#endif
    state.scissor[2] = 16;
    draw();
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(render_scopes == scopes+2 && color_load_clears == loads+2 && color_dropped_stores == drops+1);
    assert(transfer_color_clears == transfers);
#endif
    expect_rgba(rec.readback_plane(array,VK_IMAGE_ASPECT_COLOR_BIT,1,0,4),red);
    const auto plane = rec.readback_plane(array,VK_IMAGE_ASPECT_COLOR_BIT,1,1,4);
    for (size_t i = 0; i < plane.size(); i += 4) {
        const auto &expected = i/4%32 < 16 ? green : red;
        assert(std::equal(expected.begin(),expected.end(),plane.begin()+i));
    }

    cb.view_mip = cb.view_first_slice = 0;
    for (uint32_t base : {0x1au,0x41au}) {
        const auto surface = fixture_surface(base == 0x1a ? 0x40000 : 0x44000,base);
        const auto image = resources.color(surface).image;
        cb.surface = surface;
        cb.surface.format = base ^ 0x400;
        for (float c : {1.f,0.25f}) {
            const std::array<float,4> rgba{c,0,0,0.5f};
            auto reference = std::make_shared<Image>(device,image->info);
            rec.clear(reference,rgba);
            const auto expected = rec.readback_plane(reference,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4);
#ifdef GX2_TEST_WRAP_PIPELINE
            const auto before = color_load_clears.load(), copies = transfer_color_clears.load();
#endif
            raster.clear_color(surface,0,0,rgba.data());
            rec.finish(false);
            draw();
            raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
            assert(color_load_clears == before+(c == 1.f) && transfer_color_clears == copies+(c != 1.f));
#endif
            const auto pixels = rec.readback_plane(image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4);
            for (size_t i = 0; i < pixels.size(); i += 4)
                if (i/4%32 >= 16) assert(!std::memcmp(pixels.data()+i,expected.data()+i,4));
        }
    }
    // Alternate plain and comparison draws on the same read-only depth attachment.
    cb.surface = fixture_surface(target);
    depth = fixture_surface(0x30000,0x11);
    state.depth_set = state.depth_test = true;
    state.pixel_texture_set[0] = true;
    state.pixel_samplers[0][0] = VK_COMPARE_OP_LESS << 26;
    auto &tex = state.pixel_textures[0];
    tex.surface = depth;
    tex.view_num_mips = tex.view_num_slices = 1;
    constexpr uint32_t shadow = 0x1a00;
    gpu_word(shadow,2); gpu_word(shadow+4,1u<<23);
    gpu_word(shadow+8,0); gpu_word(shadow+12,(0x28u<<23) | (1u<<21) | 0x688);
    gpu_word(shadow+16,0x18); gpu_word(shadow+20,(0x688u<<9) | (0xfu<<28));
    gpu_word(shadow+24,0x924u<<20); gpu_word(shadow+28,0);
    const auto sample = [&] {
        state.pixel_shader = shadow;
        regs.ps_size = 32;
        state.scissor[0] = 16;
        draw();
        state.scissor[0] = 0;
        state.pixel_shader = ps;
        regs.ps_size = 8;
    };
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto read_only = read_only_scopes.load(), start = render_scopes.load();
#endif
    draw();
    sample();
    draw();
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(render_scopes == start+1 && read_only_scopes == read_only+1);
#endif
    const auto result = rec.readback(fresh);
    for (size_t i = 0; i < result.size(); ++i) assert(result[i] == (i/4%32 < 16 ? green[i%4] : 255));
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto written = render_scopes.load();
#endif
    state.depth_write = true;
    draw();
    state.depth_write = false;
    sample();
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(render_scopes == written+2);
#endif
    // A pending clear must reach the texture as well as the depth test.
    for (float clear : {0.f,1.f}) {
        raster.clear_depth(depth,0,clear,0,3);
#ifdef GX2_TEST_WRAP_PIPELINE
        const auto clears = depth_load_clears.load(), scopes = read_only_scopes.load();
#endif
        sample();
        raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
        assert(depth_load_clears == clears && read_only_scopes == scopes+1);
#endif
        const auto pixels = rec.readback(fresh);
        for (size_t i = 0; i < pixels.size(); ++i)
            if (i/4%32 >= 16) assert(pixels[i] == (clear != 0.f ? 255 : 0));
        // A write right after a sample gets its own pass, and the next sample reads it.
        sample();
        state.depth_write = true;
        draw();
        state.depth_write = false;
        sample();
        raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
        assert(read_only_scopes == scopes+3);
#endif
        // After a clear to 0 this is only white if the write landed.
        const auto rewritten = rec.readback(fresh);
        for (size_t i = 0; i < rewritten.size(); ++i)
            if (i/4%32 >= 16) assert(rewritten[i] == 255);
    }
    std::puts("tbdr-extended: aspect and layered loads, read-only stores, discarded loads, feedback and sRGB passed");
}

void inline_uniform_blocks() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    regs.ps_size = 32;
    // Copy red from bank 2 vector 16 and green from bank 5 vector 0.
    gpu_word(ps,2 | (2u<<22) | (5u<<26) | (1u<<30));
    gpu_word(ps+4,(8u<<26) | (1<<18) | (1<<2) | 1);
    gpu_word(ps+8,0);
    gpu_word(ps+12,(0x28u<<23) | (1u<<21) | (1<<3) | (4<<6) | (5<<9));
    gpu_word(ps+16,128); gpu_word(ps+20,(0x19<<7) | (1<<4));
    gpu_word(ps+24,(1u<<31) | 160); gpu_word(ps+28,(0x19<<7) | (1<<4) | (1<<29));
    auto &out = state.color_buffers[0].surface;
    auto draw = [&](uint32_t address) {
        out = fixture_surface(address);
        raster.draw(state,4,3,0,0,0,1);
        return resources.drawn_color(out);
    };
    resources.begin_batch();
    gpu_word(0x7100,std::bit_cast<uint32_t>(0.25f));
    gpu_word(0x7200,std::bit_cast<uint32_t>(0.75f));
    state.pixel_blocks[2] = {0x7000,260};
    state.pixel_blocks[5] = {0x7200,4};
    auto full = draw(target);
    state.pixel_blocks[2].size = 256;
    auto short_block = draw(target+0x1000);
    state.pixel_blocks[2].size = 260;
    state.pixel_blocks[5] = {};
    auto missing = draw(target+0x2000);
    state.pixel_blocks[2] = {UINT32_MAX,260};
    auto unmapped = draw(target+0x3000);
    raster.flush();
    resources.end_batch();
    expect_rgba(rec.readback(full),{64,191,0,255});
    expect_rgba(rec.readback(short_block),{0,191,0,255});
    expect_rgba(rec.readback(missing),{64,0,0,255});
    expect_rgba(rec.readback(unmapped),{0,0,0,255});

    // Bank 2 supplies red and bank 5 selects a vector in dynamically indexed bank 19.
    const uint32_t mixed = ps+0x100;
    state.pixel_shader = mixed;
    regs.ps_size = 56;
    gpu_word(mixed,3 | (2u<<22) | (5u<<26) | (1u<<30));
    gpu_word(mixed+4,(8u<<26) | (1<<18) | (1<<2) | 1);
    gpu_word(mixed+8,5); gpu_word(mixed+12,1<<23);
    std::memcpy(ram+mixed+16,ram+ps+8,24);
    gpu_word(mixed+40,(2<<5) | (131<<8) | (1<<24));
    gpu_word(mixed+44,(7<<9) | (7<<15) | (7<<18));
    gpu_word(mixed+48,16); gpu_word(mixed+52,0);
    gpu_word(0x7220,1);
    gpu_word(0x7230,0);
    gpu_word(0x7410,std::bit_cast<uint32_t>(0.5f));
    gpu_word(0x7420,std::bit_cast<uint32_t>(0.75f));
    resources.begin_batch();
    state.pixel_blocks[2] = {0x7000,260};
    state.pixel_blocks[5] = {0x7220,4};
    state.pixel_blocks[19] = {0x7400,36};
    auto indexed = draw(target+0x4000);
    state.pixel_blocks[19].size = 32;
    auto outside = draw(target+0x5000);
    state.pixel_blocks[5] = {0x7230,4};
    auto previous = draw(target+0x6000);
    state.pixel_blocks[19] = {};
    auto unbound = draw(target+0x7000);
    raster.flush();
    resources.end_batch();
    expect_rgba(rec.readback(indexed),{64,191,0,255});
    expect_rgba(rec.readback(outside),{64,0,0,255});
    expect_rgba(rec.readback(previous),{64,128,0,255});
    expect_rgba(rec.readback(unbound),{64,0,0,255});

    // An indexed bank before a static one takes no space in the inline payload.
    state.pixel_shader = ps+0x80;
    regs.ps_size = 32;
    std::memcpy(ram+state.pixel_shader,ram+ps,32);
    gpu_word(state.pixel_shader+16,128 | (1<<9) | (4<<26));
    state.pixel_blocks[5] = {0x7200,4};
    auto relative = draw(target+0x8000);
    raster.flush();
    expect_rgba(rec.readback(relative),{64,191,0,255});
}

// Only a flush that overlaps a cached uniform block makes the next draw read it again.
void ubo_range_invalidation() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    regs.ps_size = 32;
    gpu_word(ps,2 | (2u<<22) | (5u<<26) | (1u<<30));
    gpu_word(ps+4,(8u<<26) | (1<<18) | (1<<2) | 1);
    gpu_word(ps+8,0);
    gpu_word(ps+12,(0x28u<<23) | (1u<<21) | (1<<3) | (4<<6) | (5<<9));
    gpu_word(ps+16,128); gpu_word(ps+20,(0x19<<7) | (1<<4));
    gpu_word(ps+24,(1u<<31) | 160); gpu_word(ps+28,(0x19<<7) | (1<<4) | (1<<29));
    auto &out = state.color_buffers[0].surface;
    auto draw = [&](uint32_t address) {
        out = fixture_surface(address);
        raster.draw(state,4,3,0,0,0,1);
        return resources.drawn_color(out);
    };
    // Bank 2 supplies red and bank 5 selects a vector in dynamically indexed bank 19, which is not inlined.
    const uint32_t mixed = ps+0x100;
    state.pixel_shader = mixed;
    regs.ps_size = 56;
    gpu_word(mixed,3 | (2u<<22) | (5u<<26) | (1u<<30));
    gpu_word(mixed+4,(8u<<26) | (1<<18) | (1<<2) | 1);
    gpu_word(mixed+8,5); gpu_word(mixed+12,1<<23);
    std::memcpy(ram+mixed+16,ram+ps+8,24);
    gpu_word(mixed+40,(2<<5) | (131<<8) | (1<<24));
    gpu_word(mixed+44,(7<<9) | (7<<15) | (7<<18));
    gpu_word(mixed+48,16); gpu_word(mixed+52,0);
    gpu_word(0x7100,std::bit_cast<uint32_t>(0.25f));
    gpu_word(0x7220,1);
    gpu_word(0x7410,std::bit_cast<uint32_t>(0.5f));
    gpu_word(0x7420,std::bit_cast<uint32_t>(0.75f));
    resources.begin_batch();
    state.pixel_blocks[2] = {0x7000,260};
    state.pixel_blocks[5] = {0x7220,4};
    state.pixel_blocks[19] = {0x7400,36};
    auto first = draw(target);
    gpu_word(0x7420,std::bit_cast<uint32_t>(0.5f));
    const auto batch = resources.current_batch(), version = resources.sample_version();
    resources.invalidate(0x9000,4);
    resources.invalidate_host_range(0x7500,0x100);
    assert(resources.current_batch() == batch && resources.sample_version() == version);
    auto unrelated = draw(target+0x1000);
    resources.invalidate_host_range(0x7420,4);
    auto overlapped = draw(target+0x2000);
    gpu_word(0x7420,std::bit_cast<uint32_t>(0.25f));
    resources.begin_batch();
    auto next_batch = draw(target+0x3000);
    raster.flush();
    resources.end_batch();
    expect_rgba(rec.readback(first),{64,191,0,255});
    expect_rgba(rec.readback(unrelated),{64,191,0,255});
    expect_rgba(rec.readback(overlapped),{64,128,0,255});
    expect_rgba(rec.readback(next_batch),{64,64,0,255});
}

// Repeated draws that bind the same constants through the ALU cache must not stage them again. Inline uniform
// stages copy their blocks per draw, and a guest flush or a new batch must bring changes in to both.
void staged_constant_dedup() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    regs.ps_size = 32;
    auto &out = state.color_buffers[0].surface;
    uint32_t next_target = target;
    auto draw = [&] {
        out = fixture_surface(next_target);
        next_target += 0x1000;
        raster.draw(state,4,3,0,0,0,1);
        return resources.drawn_color(out);
    };
    // Bytes staged by n draws in a fresh batch.
    auto staged = [&](unsigned n) {
        rec.finish(false);
        rec.take_activity();
        resources.begin_batch();
        for (unsigned i = 0; i < n; ++i) draw();
        raster.flush();
        resources.end_batch();
        rec.finish(false);
        return rec.take_activity().upload_bytes;
    };
    // Copy red from the first vector of KC0 line `first` of bank 2 and green from vector 0 of bank 5.
    auto block_shader = [&](uint32_t address, uint32_t first) {
        gpu_word(address,2 | (2u<<22) | (5u<<26) | (1u<<30));
        gpu_word(address+4,(8u<<26) | (1<<18) | (first<<2) | 1);
        gpu_word(address+8,0);
        gpu_word(address+12,(0x28u<<23) | (1u<<21) | (1<<3) | (4<<6) | (5<<9));
        gpu_word(address+16,128); gpu_word(address+20,(0x19<<7) | (1<<4));
        gpu_word(address+24,(1u<<31) | 160); gpu_word(address+28,(0x19<<7) | (1<<4) | (1<<29));
        state.pixel_shader = address;
    };
    const auto blocks = [&](uint32_t red_offset, uint32_t red_size) {
        gpu_word(0x7000+red_offset,std::bit_cast<uint32_t>(0.25f));
        gpu_word(0x7200,std::bit_cast<uint32_t>(0.75f));
        state.pixel_blocks[2] = {0x7000,red_size};
        state.pixel_blocks[5] = {0x7200,4};
    };
    // Bank 2 vector 16 plus bank 5 vector 0 is 18 vectors, and vector 0 of each is two. Both stay inline stages
    // and must follow a flush of the block bytes and a change of batch.
    for (const bool large : {true,false}) {
        block_shader(large ? 0x3000 : 0x3100,large ? 1 : 0);
        const uint32_t red_offset = large ? 0x100 : 0;
        blocks(red_offset,large ? 272 : 16);
        const auto one = staged(2), many = staged(8);
        std::fprintf(stderr,"staged-constant-dedup: %s 2 draws %llu bytes, 8 draws %llu bytes\n",large ? "large ubo" : "small inline",
                    (unsigned long long)one,(unsigned long long)many);
        // Inline stages copy their blocks for each draw, so only the flush and batch behavior is checked here.

        resources.begin_batch();
        auto first = draw();
        gpu_word(0x7000+red_offset,std::bit_cast<uint32_t>(0.5f));
        resources.invalidate_host_range(0x7000+red_offset,4);
        auto second = draw();
        auto third = draw();
        gpu_word(0x7000+red_offset,std::bit_cast<uint32_t>(0.75f));
        resources.begin_batch();
        auto next_batch = draw();
        raster.flush();
        resources.end_batch();
        expect_rgba(rec.readback(first),{64,191,0,255});
        expect_rgba(rec.readback(second),{128,191,0,255});
        expect_rgba(rec.readback(third),{128,191,0,255});
        expect_rgba(rec.readback(next_batch),{191,191,0,255});
    }

    // Two 16 word constant sets used alternately stay cached beyond the last-used slot.
    std::array<uint32_t,16> constants{};
    regs.ps_constants = constants.data();
    gpu_word(0x3200,2); gpu_word(0x3204,(8u<<26) | (1<<18));
    gpu_word(0x3208,0);
    gpu_word(0x320c,(0x28u<<23) | (1u<<21) | (1<<3) | (4<<6) | (5<<9));
    gpu_word(0x3210,256+3); gpu_word(0x3214,(0x19<<7) | (1<<4));
    gpu_word(0x3218,(1u<<31) | 256); gpu_word(0x321c,(0x19<<7) | (1<<4) | (1<<29));
    state.pixel_shader = 0x3200;
    state.pixel_blocks[2] = state.pixel_blocks[5] = {};
    auto set = [&](bool b) {
        constants[3*4] = std::bit_cast<uint32_t>(b ? 0.5f : 0.25f);
        constants[0] = std::bit_cast<uint32_t>(b ? 0.25f : 0.75f);
        ++regs.ps_alu_gen;
    };
    auto alternate = [&](unsigned n, std::vector<ImagePtr> *images) {
        rec.finish(false);
        rec.take_activity();
        resources.begin_batch();
        for (unsigned i = 0; i < n; ++i) {
            set(i & 1);
            auto image = draw();
            if (images) images->push_back(image);
        }
        raster.flush();
        resources.end_batch();
        rec.finish(false);
        return rec.take_activity().upload_bytes;
    };
    const auto two = alternate(2,nullptr);
    std::vector<ImagePtr> images;
    const auto eight = alternate(8,&images);
    std::fprintf(stderr,"staged-constant-dedup: alu 2 draws %llu bytes, 8 draws %llu bytes\n",
                (unsigned long long)two,(unsigned long long)eight);
    // Each re-staged constant set would add 64 bytes.
    assert(eight <= two + 128);
    for (size_t i = 0; i < images.size(); ++i)
        expect_rgba(rec.readback(images[i]),i & 1 ? std::array<uint8_t,4>{128,64,0,255} : std::array<uint8_t,4>{64,191,0,255});

    // The same shaders through GX2 shader structures, with the constants in the uniform registers.
    constexpr uint32_t vertex_struct = 0x4000, pixel_struct = 0x4100, fetch_struct = 0x4200;
    for (uint32_t i = 0; i < 52; ++i) st32(vertex_struct+4*i,regs.vs[i]);
    st32(vertex_struct+0xd0,regs.vs_size); st32(vertex_struct+0xd4,vs);
    for (uint32_t i = 0; i < 41; ++i) st32(pixel_struct+4*i,regs.ps[i]);
    st32(pixel_struct+0xa4,regs.ps_size); st32(pixel_struct+0xa8,state.pixel_shader);
    st32(fetch_struct+8,regs.fs_size); st32(fetch_struct+12,fs);
    state.shader_regs = nullptr;
    state.vertex_shader = vertex_struct; state.pixel_shader = pixel_struct; state.fetch_shader = fetch_struct;
    images.clear();
    resources.begin_batch();
    for (unsigned i = 0; i < 4; ++i) {
        set(i & 1);
        for (unsigned word = 0; word < constants.size(); ++word)
            state.pixel_uniforms[word] = __builtin_bswap32(constants[word]);
        images.push_back(draw());
    }
    raster.flush();
    resources.end_batch();
    for (size_t i = 0; i < images.size(); ++i)
        expect_rgba(rec.readback(images[i]),i & 1 ? std::array<uint8_t,4>{128,64,0,255} : std::array<uint8_t,4>{64,191,0,255});
}

// Writes a 128-byte pixel shader that samples a cube in direction c0.xyz at level c0.w.
void write_cube_shader(uint32_t address) {
    // PS: CUBE R1 from direction c0.xyz, RCP_e R2.x = 1/|R1.z|;
    //     MULADD R3.x = R1.y*R2.x + 1.5, R3.y = R1.x*R2.x + 1.5, MOV R3.z = R1.w, MOV R3.w = c0.w;
    //     SAMPLE_L R0 = tex0(R3); EXP R0.
    auto put = [&](uint32_t off, uint32_t w) { gpu_word(address + off, w); };
    put(0, 3u); put(4, (8u << 26) | (9u << 18));  // CF_ALU at q3, 10 qwords (q3..q12)
    put(8, 14u); put(12, (1u << 23));             // CF_TEX at q14, 1 inst
    put(16, 0u); put(20, (0x28u << 23) | (1u << 21) | 0u | (1u << 3) | (2u << 6) | (3u << 9));
    auto aw0 = [](uint32_t s0, uint32_t c0, uint32_t s1, uint32_t c1, bool last) {
        return (s0 & 0x1FFu) | ((c0 & 3u) << 10) | ((s1 & 0x1FFu) << 13) | ((c1 & 3u) << 23) | (last ? (1u << 31) : 0u);
    };
    auto aw1_op2 = [](uint32_t op, uint32_t dst, uint32_t ch) {
        return ((op & 0x7FFu) << 7) | (1u << 4) | ((dst & 0x7Fu) << 21) | ((ch & 3u) << 29);
    };
    auto aw1_op3 = [](uint32_t op, uint32_t s2, uint32_t dst, uint32_t ch) {
        return (s2 & 0x1FFu) | ((op & 31u) << 13) | ((dst & 0x7Fu) << 21) | ((ch & 3u) << 29);
    };
    put(24, aw0(256, 2, 256, 1, false)); put(28, aw1_op2(0x52, 1, 0));
    put(32, aw0(256, 2, 256, 0, false)); put(36, aw1_op2(0x52, 1, 1));
    put(40, aw0(256, 0, 0, 0, false)); put(44, aw1_op2(0x52, 1, 2));
    put(48, aw0(256, 1, 256, 2, true)); put(52, aw1_op2(0x52, 1, 3));
    put(56, aw0(1, 2, 0, 0, true));    put(60, aw1_op2(0x65, 2, 0) | 1u);
    put(64, aw0(1, 1, 2, 0, false));   put(68, aw1_op3(0x10, 253, 3, 0));
    put(72, aw0(1, 0, 2, 0, false));   put(76, aw1_op3(0x10, 253, 3, 1));
    put(80, aw0(1, 3, 0, 0, false));   put(84, aw1_op2(0x19, 3, 2));
    put(88, aw0(256, 3, 0, 0, true));  put(92, aw1_op2(0x19, 3, 3));
    put(96, 0x3FC00000u);              put(100, 0u);
    put(104, 0u);                      put(108, 0u);
    put(112, 0x11u | (3u << 16));
    put(116, 0u | (0u << 9) | (1u << 12) | (2u << 15) | (3u << 18) | (0xFu << 28));
    put(120, (0u << 20) | (1u << 23) | (2u << 26) | (3u << 29));
    put(124, 0u);
}

void cube_address_fold() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    uint32_t pixel_alu[4]{};
    regs.ps_constants = pixel_alu;
    // 4x4x6 linear RGBA8 cubemap, one distinct solid color per face.
    gx2::Texture cube{};
    auto &cs = cube.surface;
    cs.dim = 3; cs.width = 4; cs.height = 4; cs.depth = 6; cs.mip_levels = 1;
    cs.format = 0x1A; cs.use = 1; cs.tile_mode = 16; cs.image = 0x40000;
    gx2::calc_surface(cs);
    cube.view_num_mips = 1; cube.view_num_slices = 6; cube.component_map = 0x00010203;
    const std::array<std::array<uint8_t,4>,6> face_colors{{
        {200, 10, 20, 255}, {10, 200, 20, 255}, {10, 20, 200, 255},
        {200, 200, 10, 255}, {200, 10, 200, 255}, {10, 200, 200, 255},
    }};
    for (uint32_t face = 0; face < 6; ++face) {
        std::vector<uint8_t> pixels(4 * 4 * 4);
        for (size_t p = 0; p < 16; ++p) std::copy_n(face_colors[face].data(), 4, pixels.data() + p * 4);
        gx2::write_level(cs, 0, face, pixels);
    }
    state.pixel_textures[0] = cube;
    state.pixel_texture_set[0] = true;
    state.pixel_samplers[0][0] = 2u | (2u << 3);

    const uint32_t cube_ps = 0x1C00;
    state.pixel_shader = cube_ps;
    write_cube_shader(cube_ps);
    regs.ps_size = 128;

    struct DirCase { float x, y, z; uint32_t face; };
    const DirCase cases[] = {
        { 2.0f,  0.3f, -0.2f, 0},
        {-2.0f,  0.3f,  0.2f, 1},
        { 0.1f,  3.0f, -0.4f, 2},
        {-0.1f, -3.0f,  0.4f, 3},
        { 0.2f, -0.1f,  4.0f, 4},
        {-0.2f,  0.1f, -4.0f, 5},
        // Ties go to z, then y, then x.
        { 0.0f,  0.0f,  0.0f, 4},
        {-0.0f, -0.0f, -0.0f, 4},
        { 1.0f,  1.0f,  0.0f, 2},
        {-1.0f, -1.0f,  0.0f, 3},
        { 1.0f,  1.0f,  1.0f, 4},
        { 1.0f,  0.5f, -1.0f, 5},
        {-0.5f, -1.0f, -1.0f, 5},
    };
    auto &out = state.color_buffers[0].surface;
    resources.begin_batch();
    for (size_t i = 0; i < std::size(cases); ++i) {
        pixel_alu[0] = std::bit_cast<uint32_t>(cases[i].x);
        pixel_alu[1] = std::bit_cast<uint32_t>(cases[i].y);
        pixel_alu[2] = std::bit_cast<uint32_t>(cases[i].z);
        pixel_alu[3] = 0u;
        ++regs.ps_alu_gen;
        out = fixture_surface(target + uint32_t(i) * 0x1000u);
        raster.draw(state, 4, 3, 0, 0, 0, 1);
        auto img = resources.drawn_color(out);
        raster.flush();
        expect_rgba(rec.readback(img), face_colors[cases[i].face]);
    }
    resources.end_batch();
}

// Blending switches on and off between draws in one batch. Every color is an exact code or clamps to one, so the
// result does not depend on how the driver rounds.
void blend_switch() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    // MOV R0, C0 and export it.
    gpu_word(ps,2); gpu_word(ps+4,(8u<<26) | (3<<18));
    gpu_word(ps+8,0); gpu_word(ps+12,(0x28u<<23) | (1u<<21) | 0x688);
    for (uint32_t i = 0; i < 4; ++i) {
        gpu_word(ps+16+8*i,256 | (i<<10) | (i == 3 ? 1u<<31 : 0));
        gpu_word(ps+20+8*i,(0x19<<7) | (1<<4) | (i<<29));
    }
    regs.ps_size = 48;
    uint32_t pixel[1024]{};
    regs.ps_constants = pixel;
    state.blend[0] = {.color_src = 1,.color_dst = 1,.color_op = 0};
    const std::array<float,4> base{64/255.f,32/255.f,16/255.f,8/255.f}, added{51/255.f,102/255.f,153/255.f,204/255.f};
    const std::array<float,4> color{200/255.f,10/255.f,-0.5f,2};
    const std::array<uint8_t,4> sum{115,134,169,212}, stored{200,10,0,255};
    const struct { uint32_t format, channels; } formats[] = {{0x1a,4},{1,1},{7,2}};
    constexpr uint32_t blended = 0x20000, unblended = 0x21000;
    auto draw = [&](uint32_t address, uint32_t format, const std::array<float,4> &color, bool blend) {
        std::ranges::transform(color,pixel,[](float v) { return std::bit_cast<uint32_t>(v); });
        ++regs.ps_alu_gen;
        state.color_buffers[0].surface = fixture_surface(address,format);
        state.blend_enable_mask = blend;
        raster.draw(state,4,3,0,0,0,1);
        return resources.drawn_color(state.color_buffers[0].surface);
    };
    for (auto [format,channels] : formats) {
        // Each target starts with a color that a wrong switch would leave in the result.
        draw(blended,format,base,false);
        draw(unblended,format,base,false);
        const auto blended_image = draw(blended,format,added,true);
        const auto unblended_image = draw(unblended,format,color,false);
        raster.flush();
        for (bool blend : {true,false}) {
            const auto &expected = blend ? sum : stored;
            const auto bytes = rec.readback_plane(blend ? blended_image : unblended_image,
                                                  VK_IMAGE_ASPECT_COLOR_BIT,0,0,channels);
            assert(bytes.size() == 32*32*channels);
            for (size_t i = 0; i < bytes.size(); ++i) {
                if (bytes[i] == expected[i%channels]) continue;
                std::fprintf(stderr,"format %x, %s: %g stored %u, expected %u\n",format,blend ? "blended" : "unblended",
                             double((blend ? added : color)[i%channels]),bytes[i],expected[i%channels]);
                assert(false);
            }
        }
    }
}

void translate_vertex_x(gx2::ShaderRegisters &regs, const uint32_t *vertex) {
    regs.vs_constants = vertex;
    regs.vs_size = 32;
    // Translate R1.x by VS C0.x before the position export.
    gpu_word(vs+8,3); gpu_word(vs+12,8u<<26);
    gpu_word(vs+16,60 | (1<<13) | (1<<15));
    gpu_word(vs+20,(0x28u<<23) | (1u<<21) | (1<<3) | (4<<6) | (5<<9));
    gpu_word(vs+24,(1u<<31) | 1 | (256<<13));
    gpu_word(vs+28,(1<<4) | (1<<21));
}

void raster_registers() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    uint32_t vertex[4]{}, pixel[256*4]{};
    translate_vertex_x(regs,vertex);
    regs.ps_constants = pixel;
    regs.ps_size = 40;
    // Mix a static read of the last vector with a relative read of C[AR.x+2].
    gpu_word(ps,2); gpu_word(ps+4,(8u<<26) | (2<<18));
    gpu_word(ps+8,0);
    gpu_word(ps+12,(0x28u<<23) | (1u<<21) | (1<<3) | (4<<6) | (5<<9));
    gpu_word(ps+16,(1u<<31) | 256); gpu_word(ps+20,0x15<<7);
    gpu_word(ps+24,511); gpu_word(ps+28,(0x19<<7) | (1<<4));
    gpu_word(ps+32,(1u<<31) | 258 | (1<<9) | (1<<10));
    gpu_word(ps+36,(0x19<<7) | (1<<4) | (1<<29));
    auto draw = [&](uint32_t address, float x, float red, float offset) {
        auto &out = state.color_buffers[0].surface;
        out = fixture_surface(address);
        rec.clear(resources.color(out).image,{0,0,1,1});
        vertex[0] = std::bit_cast<uint32_t>(x);
        pixel[255*4] = std::bit_cast<uint32_t>(red);
        pixel[0] = std::bit_cast<uint32_t>(offset);
        pixel[2*4+1] = std::bit_cast<uint32_t>(0.75f);
        pixel[3*4+1] = std::bit_cast<uint32_t>(0.25f);
        ++regs.vs_alu_gen;
        ++regs.ps_alu_gen;
        raster.draw(state,4,3,0,0,0,1);
        return resources.drawn_color(out);
    };
    resources.begin_batch();
    auto first = draw(target,0,0.25f,0);
    auto clipped = draw(target+0x1000,4,1,1);
    auto last = draw(target+0x2000,0,0.5f,1);
    auto below = draw(target+0x3000,0,1,-3);
    auto above = draw(target+0x4000,0,1,254);
    raster.flush();
    resources.end_batch();
    expect_rgba(rec.readback(first),{64,191,0,255});
    expect_rgba(rec.readback(clipped),{0,0,255,255});
    expect_rgba(rec.readback(last),{128,64,0,255});
    expect_rgba(rec.readback(below),{255,0,0,255});
    expect_rgba(rec.readback(above),{255,0,0,255});
}

// Signed viewport scales move a quadrant triangle, and facing follows the mirrored window winding.
void signed_viewport(latte::Processor &cp) {
    constexpr uint32_t export_done = (0x28u << 23) | (1u << 21);
    const auto f = [](float v) { return std::bit_cast<uint32_t>(v); };
    struct Case { float xs, ys; bool drawn; };
    // NDC x < 0, y > 0, counterclockwise in NDC and in the default window space.
    const float quadrant[] = {-3.f,0.f, 0.f,0.f, 0.f,3.f};
    for (Case c : {Case{16,-16,true}, Case{16,16,false}, Case{-16,-16,false}, Case{-16,16,true}}) {
        unsigned n = 0;
        for (float v : {-1.f,-1.f, 3.f,-1.f, -1.f,3.f}) st32(positions+4*n++,f(v));
        submit(cp,{0x28814/4,0},false);
        submit_triangle(cp,false,0,target,false);
        n = 0;
        for (float v : quadrant) st32(positions+4*n++,f(v));
        gpu_word(ps+4,export_done | 4 | (5 << 3) | (4 << 6) | (5 << 9));
        // Counterclockwise front faces, cull back faces.
        submit(cp,{0x2843C/4,f(c.xs), 0x28444/4,f(c.ys), 0x28814/4,2, 0xC0012D00,3,2});
        auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        for (unsigned y = 0; y < 32; ++y)
            for (unsigned x = 0; x < 32; ++x) {
                const bool inside = c.drawn && (x < 16) == (c.xs > 0) && (y < 16) == (c.ys < 0);
                const auto *p = &pixels[4*(32*y+x)];
                if (p[0] != (inside ? 0 : 255) || p[1] != (inside ? 255 : 0)) {
                    std::fprintf(stderr,"scale %g,%g pixel %u,%u is %u,%u\n",c.xs,c.ys,x,y,p[0],p[1]);
                    assert(false);
                }
            }
        // The unculled draw lands in the mirrored quadrant.
        submit(cp,{0x28814/4,0, 0xC0012D00,3,2});
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        const unsigned qx = c.xs > 0 ? 4 : 28, qy = c.ys < 0 ? 4 : 28;
        assert(pixels[4*(32*qy+qx)+1] == 255 && pixels[4*(32*(31-qy)+(31-qx))] == 255);
    }
    unsigned n = 0;
    for (float v : {-1.f,-1.f, 3.f,-1.f, -1.f,3.f}) st32(positions+4*n++,f(v));
    submit(cp,{0x28814/4,0},false);
}

void fragment_texture_slots() {
    using namespace gx2::vk;
    assert(!prefer_push_descriptors(VK_DRIVER_ID_MESA_RADV,{}));
    assert(!prefer_push_descriptors(VK_DRIVER_ID_MESA_TURNIP,{}));
    assert(prefer_push_descriptors(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA,{}));
    assert(prefer_push_descriptors(VK_DRIVER_ID_NVIDIA_PROPRIETARY,{}));
    assert(prefer_push_descriptors(VK_DRIVER_ID_MESA_RADV,"1"));
    assert(!prefer_push_descriptors(VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA,"0"));
    assert(!prefer_push_descriptors(VK_DRIVER_ID_MESA_TURNIP,"invalid"));
    VkPhysicalDeviceVulkan12Properties limits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    limits.maxDescriptorSetUpdateAfterBindSampledImages = limits.maxPerStageDescriptorUpdateAfterBindSampledImages = 72;
    limits.maxDescriptorSetUpdateAfterBindSamplers = limits.maxPerStageDescriptorUpdateAfterBindSamplers = 72;
    limits.maxPerStageUpdateAfterBindResources = 81;
    assert(fits_push_textures(limits,{64,64}));
    assert(!fits_push_textures(limits,{65,64}) && !fits_push_textures(limits,{64,65}));
    limits.maxPerStageUpdateAfterBindResources = 79;
    assert(!fits_push_textures(limits,{64,64}));
    auto &device = display::open_vulkan().device;
    if (hidden_by_environment(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) assert(!device.cmd_push_descriptor_set);
    if (const char *mode = std::getenv("RECOMP_VK_PUSH_DESCRIPTORS"); mode && std::string_view(mode) == "0")
        assert(!device.cmd_push_descriptor_set);
    const char *registers = std::getenv("RECOMP_VK_PUSH_REGISTERS");
    const bool expanded = !hidden_by_environment("graphicsPushConstants");
    assert(device.graphics_push_constants_size == (expanded ? 80 : 64));
    assert(device.push_registers == (expanded && (!registers || std::string_view(registers) != "0")));
    static PFN_vkCmdPushDescriptorSetKHR push;
    static unsigned pushed, push_calls;
    const char *emitter = std::getenv("RECOMP_SHADER_EMITTER");
    const bool direct = !emitter || std::string_view(emitter) != "shaderc";
    push = device.cmd_push_descriptor_set;
    std::fprintf(stderr,"fragment_texture_slots: direct=%d push=%d\n",direct,push != nullptr);
    if (push)
        device.cmd_push_descriptor_set = +[](VkCommandBuffer cmd, VkPipelineBindPoint point, VkPipelineLayout layout,
                                            uint32_t set, uint32_t count, const VkWriteDescriptorSet *writes) {
            assert(point == VK_PIPELINE_BIND_POINT_GRAPHICS && set == 1 && count == 2);
            assert(writes[0].descriptorCount == writes[1].descriptorCount);
            pushed = writes[0].descriptorCount;
            ++push_calls;
            push(cmd,point,layout,set,count,writes);
        };
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    for (unsigned i = 0; i < 9; ++i) {
        auto &tex = state.pixel_textures[i];
        tex.surface = fixture_surface(0x20000+i*0x1000,0xe);
        tex.view_num_mips = tex.view_num_slices = 1;
        state.pixel_texture_set[i] = true;
        state.pixel_samplers[i][0] = (i == 8 ? VK_COMPARE_OP_LESS : VK_COMPARE_OP_NEVER) << 26;
        for (uint32_t offset = 0; offset < tex.surface.image_size; offset += 4)
            gpu_word(tex.surface.image+offset,i == 8 ? 0x3f000000u : 0);
    }
    // Only the last image and sampler together pass SAMPLE_C. Start with the
    // table fallback so neither passing slot is zero in the packed draws.
    const auto &out = state.color_buffers[0].surface;
    uint32_t vertex[4]{};
    translate_vertex_x(regs,vertex);
    uint32_t pixel[4]{std::bit_cast<uint32_t>(0.25f)};
    regs.ps_constants = pixel;
    for (unsigned count = 9; count; --count) {
        pushed = 0;
        const unsigned last = count-1;
        regs.ps_size = 32+16*count;
        gpu_word(ps,4);
        gpu_word(ps+4,(1u<<23) | ((last&7)<<10) | ((last&8)<<16));
        // Replace green with C0.x while reading all packed texture indices.
        gpu_word(ps+8,3); gpu_word(ps+12,8u<<26);
        gpu_word(ps+16,last<<15);
        gpu_word(ps+20,(0x28u<<23) | (1u<<21) | 0x688);
        gpu_word(ps+24,(1u<<31) | 256);
        gpu_word(ps+28,(0x19<<7) | (1<<4) | (last<<21) | (1<<29));
        for (unsigned i = 0; i < count; ++i) {
            const bool load = i == 0 && count == 5;
            const uint32_t unit = i == last || load ? 8 : i;
            const uint32_t op = ps+32+16*i;
            gpu_word(op,(load ? 3 : 0x18) | (unit<<8));
            gpu_word(op+4,i | (0x688u<<9) | (0xfu<<28));
            gpu_word(op+8,(0x924u<<20) | (unit<<15));
            gpu_word(op+12,0);
        }
        if (count == 8) {
            // Minor-axis filtering uses records. Reuse this program with packed slots below.
            state.pixel_samplers[8][0] |= 1u<<31;
            vertex[0] = std::bit_cast<uint32_t>(4.f);
            ++regs.vs_alu_gen;
            rec.clear(resources.color(out).image,{0,0,1,1});
            raster.draw(state,4,3,0,0,0,1);
            raster.flush();
            expect_rgba(rec.readback(resources.drawn_color(out)),{0,0,255,255});
            state.pixel_samplers[8][0] &= ~(1u<<31);
            vertex[0] = 0;
            ++regs.vs_alu_gen;
            pushed = 0;
        }
        rec.clear(resources.color(out).image,{1,0,0,1});
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(out)),{255,64,255,255});
        // Without unrestricted depth the shader compares the D32F texels itself, which the pushed layout omits.
        assert(pushed == (push && direct && count <= 8 && device.depth_range_unrestricted ? count : 0));
        if (count == 8) {
#ifdef GX2_TEST_WRAP_PIPELINE
            watched_set = device.descriptors().set;
            watched_layout = device.descriptors().graphics;
            bindless_writes[0] = bindless_writes[1] = graphics_pushes = 0;
#endif
            push_calls = 0;
            for (unsigned frame = 0; frame < 5; ++frame) {
                device.descriptors().collect(device.completed());
                for (unsigned draw = 0; draw < 4; ++draw) raster.draw(state,4,3,0,0,0,1);
                raster.flush();
                expect_rgba(rec.readback(resources.drawn_color(out)),{255,64,255,255});
            }
            assert(push_calls == (pushed ? 5u : 0u));
#ifdef GX2_TEST_WRAP_PIPELINE
            assert(!bindless_writes[0] && !bindless_writes[1] && graphics_pushes == 5);
            assert(!push_offset && push_size == device.graphics_push_constants_size);
            raster.draw(state,4,3,0,0,0,1);
            ++regs.start_instance;
            raster.draw(state,4,3,0,0,0,1);
            raster.flush();
            assert(graphics_pushes == 7 && push_offset == offsetof(gx2::abi::PushConstants,start_instance) && push_size == 4);
            regs.start_instance = 0;
            expect_rgba(rec.readback(resources.drawn_color(out)),{255,64,255,255});
            watched_layout = {};
#endif
            if (pushed) {
                // Neither this image nor this sampler has a Set 0 slot.
                const auto saved = state.pixel_textures[8].surface;
                auto &surface = state.pixel_textures[8].surface;
                surface = fixture_surface(0x30000,0xe);
                for (uint32_t off = 0; off < surface.image_size; off += 4) gpu_word(surface.image+off,0x3f000000u);
                state.pixel_samplers[8][1] = 127u << 10;
                raster.draw(state,4,3,0,0,0,1);
                raster.flush();
                expect_rgba(rec.readback(resources.drawn_color(out)),{255,64,255,255});
#ifdef GX2_TEST_WRAP_PIPELINE
                assert(!bindless_writes[0] && !bindless_writes[1]);
#endif
                surface = saved;
                state.pixel_samplers[8][1] = 0;
            }
            if (hidden_by_environment("largeBindlessHeap")) {
                assert(device.descriptors().capacity.images == 64 && device.descriptors().capacity.samplers == 64);
                const auto saved = state.pixel_textures[8].surface;
                for (unsigned i = 0; i < 140; ++i) {
                    auto &surface = state.pixel_textures[8].surface;
                    surface = fixture_surface(0xe3500000 + i*0x1000,0xe);
                    for (uint32_t off = 0; off < surface.image_size; off += 4)
                        gpu_word(surface.image+off,0x3f000000u);
                    state.pixel_samplers[8][1] = (i+1)<<10;
                    raster.draw(state,4,3,0,0,0,1);
                }
                raster.flush();
                expect_rgba(rec.readback(resources.drawn_color(out)),{255,64,255,255});
#ifdef GX2_TEST_WRAP_PIPELINE
                if (pushed) assert(!bindless_writes[0] && !bindless_writes[1]);
                else assert(bindless_writes[0] >= 140 && bindless_writes[1] >= 140);
#endif
                state.pixel_textures[8].surface = saved;
                state.pixel_samplers[8][1] = 0;
            }
#ifdef GX2_TEST_WRAP_PIPELINE
            watched_set = {};
#endif
        }
        if (count == 5) {
            // Export the samplerless LD from the same table as SAMPLE_C.
            gpu_word(ps+16,0);
            gpu_word(ps+20,(0x28u<<23) | (1u<<21));
            raster.draw(state,4,3,0,0,0,1);
            raster.flush();
            expect_rgba(rec.readback(resources.drawn_color(out)),{128,128,128,128});
        }
    }
    device.cmd_push_descriptor_set = push;
}

void shadow_draws() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    regs.ps_size = 32;
    // SAMPLE_C compares zero against the sampled depth and exports the result.
    gpu_word(ps,2); gpu_word(ps+4,1u<<23);
    gpu_word(ps+8,0); gpu_word(ps+12,(0x28u<<23) | (1u<<21) | 0x688);
    gpu_word(ps+16,0x18); gpu_word(ps+20,(0x688u<<9) | (0xfu<<28));
    gpu_word(ps+24,0x924u<<20); gpu_word(ps+28,0);
    state.pixel_texture_set[0] = true;
    state.pixel_samplers[0][0] = VK_COMPARE_OP_LESS << 26;
    auto &tex = state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    const auto &out = state.color_buffers[0].surface;
    auto draw = [&] { raster.draw(state,4,3,0,0,0,1); };
    auto pixels = [&] { raster.flush(); return rec.readback(resources.drawn_color(out)); };
    for (uint32_t format : {5u,0xeu}) {
        tex.surface = fixture_surface(0x20000,format);
        const uint32_t word = format == 5 ? 0x80008000u : 0x3f000000u;
        for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,word);
        resources.invalidate(tex.surface.image,tex.surface.image_size);
        auto plain = resources.sample(tex);
        auto shadow = resources.sample(tex,true);
        assert(plain.range.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT);
        assert(shadow.range.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT && shadow.image != plain.image);
        assert(resources.sample(tex).image == plain.image);
        draw();
        expect_rgba(pixels(),{255,255,255,255});
    }
    // The same D24 shader alternates between broadcast and routed comparisons in one batch.
    tex.surface = fixture_surface(0x20000,0x11);
    for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,0x00800000);
    resources.invalidate(tex.surface.image,tex.surface.image_size);
    state.scissor[2] = 8;
    for (uint32_t map : {0u, 0x00010203u, 0x05000400u, 0u}) {
        tex.component_map = map;
        draw();
        state.scissor[0] += 8;
    }
    const auto mapped = pixels();
    const uint8_t expected[4][4] = {{255,255,255,255}, {255,0,255,0}, {255,255,0,255}, {255,255,255,255}};
    for (size_t i = 0; i < mapped.size(); ++i) assert(mapped[i] == expected[i/4%32/8][i%4]);
    state.scissor[0] = 0;
    state.scissor[2] = 32;
    // A D16 depth target has no stencil aspect and compares its own texels.
    auto d16_target = fixture_surface(0x24000,5);
    for (float z : {0.5f,0.f}) {
        auto target_view = resources.depth(d16_target,0,{},true);
        assert(target_view.format == VK_FORMAT_D16_UNORM && target_view.range.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT);
        rec.image_access(target_view.image,target_view.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkClearDepthStencilValue value{z,0};
        vkCmdClearDepthStencilImage(rec.commands(),target_view.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    &value,1,&target_view.range);
        resources.written(d16_target,0,0,true);
        tex.surface = d16_target;
        assert(resources.sample(tex,true).image == target_view.image);
        draw();
        const uint8_t lit = z > 0 ? 255 : 0;
        expect_rgba(pixels(),{lit,lit,lit,lit});
    }
    // A copy to a tiled texture uses color addressing even when sampled with comparison.
    auto source = fixture_surface(0x28000,0xe);
    auto depth_view = resources.depth(source);
    std::vector<uint8_t> depth_data(32*32*4);
    for (unsigned i = 0; i < 32*32; ++i) {
        const float z = (i & 2) ? 0.75f : 0.25f;
        const uint32_t bits = depth_view.format == VK_FORMAT_D24_UNORM_S8_UINT
            ? uint32_t(std::lround(z*16777215.f)) : std::bit_cast<uint32_t>(z);
        std::memcpy(depth_data.data()+4*i,&bits,4);
    }
    rec.upload_plane(depth_view.image,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,depth_data);
    resources.written(source,0,0,true);
    tex.surface = fixture_surface(0x2c000,0xe);
    tex.surface.tile_mode = 4;
    gx2::calc_surface(tex.surface);
    assert(resources.copy_depth(source,0,tex.surface,0,4,{0,0,32,32}));
    auto sampled = rec.readback_plane(resources.sample(tex,true).image,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,4);
    for (unsigned i = 0; i < 32*32; ++i) {
        float z;
        std::memcpy(&z,sampled.data()+4*i,4);
        assert(std::abs(z - ((i & 2) ? 0.75f : 0.25f)) < 1e-6f);
    }
    auto &s = tex.surface;
    s = fixture_surface(0x30000,0xe);
    s.dim = 5;
    s.depth = 2;
    gx2::calc_surface(s);
    auto clear_layer = [&](uint32_t layer) {
        auto v = resources.depth(s,layer);
        rec.image_access(v.image,v.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkClearDepthStencilValue value{float(layer),0};
        vkCmdClearDepthStencilImage(rec.commands(),v.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&value,1,&v.range);
        resources.written(s,0,layer,true);
    };
    clear_layer(0);
    clear_layer(1);
#ifdef GX2_TEST_WRAP_PIPELINE
    sampled_depth_layers = 0;
#endif
    for (uint32_t layer : {0u,1u}) {
        tex.view_first_slice = layer;
        state.scissor[0] = layer*16;
        state.scissor[2] = 16;
        draw();
    }
    auto split = pixels();
    for (size_t i = 0; i < split.size(); ++i) assert(split[i] == (i/4%32 < 16 ? 0 : 255));
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(sampled_depth_layers == 3);
    sampled_depth_layers = 0;
#endif
    // Sample layer one through a two-layer view while layer zero is bound read-only.
    clear_layer(1);
    gpu_word(ps+20,(0x688u<<9) | (0xbu<<28));
    gpu_word(ps+24,0x964u<<20);
    tex.view_first_slice = 0;
    tex.view_num_slices = 2;
    state.scissor[0] = 0;
    state.scissor[2] = 32;
    state.depth_set = state.depth_test = true;
    state.depth_func = VK_COMPARE_OP_ALWAYS;
    state.depth_buffer.surface = s;
    draw();
    expect_rgba(pixels(),{255,255,255,255});
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(sampled_depth_layers == 3);
#endif
}

// A non-comparison TEX of a depth target honors the descriptor's DST_SEL.
void depth_component_maps() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    regs.ps_size = 32;
    // SAMPLE reads the texel at (0,0) and exports it.
    gpu_word(ps,2); gpu_word(ps+4,1u<<23);
    gpu_word(ps+8,0); gpu_word(ps+12,(0x28u<<23) | (1u<<21) | 0x688);
    gpu_word(ps+16,0x10); gpu_word(ps+20,(0x688u<<9) | (0xfu<<28));
    gpu_word(ps+24,0x924u<<20); gpu_word(ps+28,0);
    state.pixel_texture_set[0] = true;
    auto &tex = state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.surface = fixture_surface(0x24000,0xe);
    auto target = resources.depth(tex.surface,0,{},true);
    rec.image_access(target.image,target.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkClearDepthStencilValue value{0.2f,0};
    vkCmdClearDepthStencilImage(rec.commands(),target.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                &value,1,&target.range);
    resources.written(tex.surface,0,0,true);
    const auto &out = state.color_buffers[0].surface;
    const std::pair<uint32_t,std::array<uint8_t,4>> maps[] = {
        {0x00010203u,{51,51,51,51}}, {0x00000000u,{51,51,51,51}}, {0x05000400u,{255,51,0,51}},
    };
    for (auto [map,rgba] : maps) {
        tex.component_map = map;
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(out)),rgba);
    }
}

// Through a view swizzle other than the identity only transparent black and opaque white are defined, unless
// the device swizzles borders. Opaque black under an RGB permutation needs a software border, and opaque black
// with alpha forced to one reads like transparent black.
void swizzled_border_kinds() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    // CLAMP_BORDER on every axis with a custom border.
    const uint32_t words[3] = {6u | (6u << 3) | (6u << 6) | (3u << 22), 0, 0};
    const uint32_t one = std::bit_cast<uint32_t>(1.f), black[4] = {0,0,0,one};
    struct Case { uint32_t swizzle; bool hw; uint32_t kind; };
    for (const Case &c : {Case{0x02010003u,false,0}, Case{0x00010205u,true,0}, Case{0x05050505u,true,2}}) {
        std::array<uint32_t,4> bits;
        for (unsigned i = 0; i < 4; ++i) {
            const uint32_t sel = (c.swizzle >> (24 - i * 8)) & 255u;
            bits[i] = sel < 4 ? black[sel] : sel == 5 ? one : 0u;
        }
        const auto resolved = resources.resolve_sampler(words,true,false,false,true,c.swizzle,bits,true);
        if (device.border_color_swizzle_from_image) {
            assert(resolved.hw_border != resolved.soft_border);
        } else {
            assert(resolved.hw_border == c.hw && resolved.soft_border == !c.hw);
            if (c.hw) assert((resolved.key.flags >> 4 & 3) == c.kind);
        }
    }
}

// A depth compare reads only the red channel of a custom border, which maps to a fixed border.
void shadow_border_colors() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    // CLAMP_BORDER on every axis, a custom border color and LESS.
    const uint32_t words[3] = {6u | (6u << 3) | (6u << 6) | (3u << 22) | (VK_COMPARE_OP_LESS << 26), 0, 0};
    const std::pair<std::array<float,4>,uint32_t> borders[] = {
        {{1,0,0,0},2}, {{1,0,0,1},2}, {{0,1,1,0},1}, {{0,0,0,0},1},
    };
    for (auto [color,kind] : borders) {
        std::array<uint32_t, 4> bits;
        for (unsigned i = 0; i < 4; ++i) bits[i] = std::bit_cast<uint32_t>(color[i]);
        const auto resolved = resources.resolve_sampler(words,true,true,false,false,0x00010203u,bits,true);
        assert(resolved.hw_border && !resolved.soft_border && (resolved.key.flags >> 4 & 3) == kind);
        resources.sampler(resolved.key);
    }
}

// Compare and gradient TEX variants pick level 0 (0.0) or level 1 (1.0) by where they read the LOD.
void shadow_lod_ops() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    regs.ps_size = 64;
    auto &tex = state.pixel_textures[0];
    tex.surface = fixture_surface(0x20000,0xe);
    tex.surface.mip_levels = 2;
    gx2::calc_surface(tex.surface);
    tex.surface.mipmaps = tex.surface.image + tex.surface.image_size;
    for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,0);
    for (uint32_t i = 0; i < tex.surface.mipmap_size; i += 4) gpu_word(tex.surface.mipmaps+i,0x3f800000);
    resources.invalidate(tex.surface.image,tex.surface.image_size);
    resources.invalidate(tex.surface.mipmaps,tex.surface.mipmap_size);
    tex.view_num_mips = 2;
    tex.view_num_slices = 1;
    state.pixel_texture_set[0] = true;
    // Point mip filter with a maximum LOD of one; sampler 0 compares with LESS.
    state.pixel_samplers[0][0] = (VK_COMPARE_OP_LESS << 26) | (1u << 17);
    state.pixel_samplers[1][0] = 1u << 17;
    state.pixel_samplers[0][1] = state.pixel_samplers[1][1] = 64u << 10;
    const auto &out = state.color_buffers[0].surface;
    // Source selects: 4 is 0.0 and 5 is 1.0.
    auto sel = [](unsigned x, unsigned y, unsigned z, unsigned w) { return x | (y << 3) | (z << 6) | (w << 9); };
    auto tex_op = [](uint32_t at, uint32_t op, uint32_t sampler, uint32_t source) {
        gpu_word(at,op); gpu_word(at+4,(0x688u << 9) | (0xfu << 28));
        gpu_word(at+8,(sampler << 15) | (source << 20)); gpu_word(at+12,0);
    };
    gpu_word(ps,2); gpu_word(ps+4,(1u << 23) | (2u << 10));
    gpu_word(ps+8,0); gpu_word(ps+12,(0x28u << 23) | (1u << 21) | 0x688);
    struct Case { uint32_t op; unsigned gradient, level; bool one; };
    const Case cases[] = {
        {0x18,0,1,false}, {0x19,0,1,true}, {0x19,0,0,false}, {0x1A,0,1,false}, {0x1B,1,1,false},
        {0x1C,1,0,true}, {0x1C,0,0,false}, {0x1D,0,1,true}, {0x1E,1,0,true}, {0x1E,0,1,false}, {0x1F,1,1,false},
        {0x15,0,1,true}, {0x15,1,0,false}, {0x16,1,0,true}, {0x16,0,1,false}, {0x17,1,1,false},
    };
    for (const Case &c : cases) {
        const bool compare = c.op >= 0x18;
        const unsigned g = 4 + c.gradient, l = 4 + c.level;
        tex_op(ps+16,0x0B,0,sel(g,g,g,g));
        tex_op(ps+32,0x0C,0,sel(g,g,g,g));
        // Explicit levels and biases use w, leaving z for the reference.
        tex_op(ps+48,c.op,compare ? 0 : 1,sel(4,4,4,l));
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        auto pixels = rec.readback(resources.drawn_color(out));
        // The compare result and the zero component map both fill every channel.
        const uint8_t v = c.one ? 255 : 0;
        expect_rgba(pixels,{v,v,v,v});
    }
}

// Behavior measured on a Wii U console. Shaders write to an RGBA32F target or export a 0/1 result.
namespace hw {
constexpr uint32_t export_rgba = (0x28u << 23) | (1u << 21) | (1u << 3) | (2u << 6) | (3u << 9);
uint32_t alu_w0(uint32_t s0, uint32_t c0, uint32_t s1, uint32_t c1, bool last) {
    return (s0 & 0x1FFu) | ((c0 & 3u) << 10) | ((s1 & 0x1FFu) << 13) | ((c1 & 3u) << 23) | (last ? (1u << 31) : 0u);
}
uint32_t alu_op2(uint32_t op, uint32_t dst, uint32_t ch) {
    return ((op & 0x7FFu) << 7) | (1u << 4) | ((dst & 0x7Fu) << 21) | ((ch & 3u) << 29);
}
uint32_t f(float v) { return std::bit_cast<uint32_t>(v); }
void write_ps(gx2::ShaderRegisters &regs, const std::vector<uint32_t> &words) {
    for (size_t i = 0; i < words.size(); ++i) gpu_word(ps + 4*uint32_t(i), words[i]);
    regs.ps_size = uint32_t(words.size()*4);
}
void expect_f32(const std::vector<uint8_t> &pixels, std::array<float,4> want, float tolerance, const char *what) {
    assert(pixels.size() == 32*32*16);
    for (size_t i = 0; i < pixels.size(); i += 16) {
        float got[4];
        std::memcpy(got,pixels.data()+i,16);
        for (unsigned k = 0; k < 4; ++k) {
            if (!(std::abs(got[k] - want[k]) <= tolerance)) {
                std::fprintf(stderr,"%s pixel %zu: %g %g %g %g, expected %g %g %g %g\n",what,i/16,
                             got[0],got[1],got[2],got[3],want[0],want[1],want[2],want[3]);
                assert(false);
            }
        }
    }
}

// SIN and COS take revolutions.
void transcendental_turns() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    struct Op { uint32_t op; float in, out; };
    const std::array<std::array<Op,4>,2> cases{{
        {{{0x6E,0.25f,1.f}, {0x6F,0.25f,0.f}, {0x6E,0.5f,0.f}, {0x6F,0.5f,-1.f}}},
        {{{0x6E,1.25f,1.f}, {0x6E,-0.25f,-1.f}, {0x6E,1.5707963f,-0.430300742f}, {0x6F,0.f,1.f}}},
    }};
    auto &out = state.color_buffers[0].surface;
    for (unsigned n = 0; n < cases.size(); ++n) {
        // One transcendental per group, each with its argument as a literal.
        std::vector<uint32_t> words{2, (8u << 26) | (7u << 18), 0, export_rgba};
        for (unsigned k = 0; k < 4; ++k)
            words.insert(words.end(), {alu_w0(253,0,248,0,true), alu_op2(cases[n][k].op,0,k), f(cases[n][k].in), 0});
        write_ps(regs,words);
        out = fixture_surface(0x40000,0x23);
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        std::array<float,4> want;
        for (unsigned k = 0; k < 4; ++k) want[k] = cases[n][k].out;
        // Vulkan bounds sin and cos to 2^-11 absolute error.
        expect_f32(rec.readback_plane(resources.drawn_color(out),VK_IMAGE_ASPECT_COLOR_BIT,0,0,16),want,5e-4f,"SIN/COS");
    }
}

// Draws a quad whose attribute from resource 161 reaches PS R0 unchanged.
struct AttributeDraw {
    gx2::vk::Recorder rec;
    gx2::vk::Resources resources;
    gx2::vk::Raster raster;
    gx2::ShaderRegisters regs{};
    gx2::State state;
    static constexpr uint32_t fetch = fs + 0x100, data = positions + 0x100;
    explicit AttributeDraw(gx2::vk::Device &device) : rec(device), resources(device,rec), raster(device,rec,resources) {
        state = triangle_state(regs);
        // Position from resource 160 into R1, the attribute into R2.
        std::memcpy(ram+fetch,ram+fs,32);
        gpu_word(fetch+4,(2u << 23) | (1u << 21) | (1u << 10));
        gpu_word(fetch+44,0);
        regs.fs_size = 48;
        state.fetch_shader = fetch;
        regs.vs[16] = 2;
        regs.vs[18] = 1;
        // Export the position, then R2 as PARAM0 with semantic 7, read flat into PS R0.
        constexpr uint32_t attribute_vs = vs + 0x100;
        gpu_word(attribute_vs,0); gpu_word(attribute_vs+4,0x13u << 23);
        gpu_word(attribute_vs+8,60 | (1 << 13) | (1 << 15));
        gpu_word(attribute_vs+12,(0x27u << 23) | (1 << 3) | (4 << 6) | (5 << 9));
        gpu_word(attribute_vs+16,(2 << 13) | (2 << 15)); gpu_word(attribute_vs+20,export_rgba);
        regs.vs_size = 24;
        state.vertex_shader = attribute_vs;
        regs.vs[4] = 7 | (99 << 8) | (99 << 16) | (99u << 24);
        regs.ps[4] = 1;
        regs.ps[5] = 7 | (1 << 10);
        regs.provoking_last = true;
        write_ps(regs,{0,export_rgba});
    }
    // Fetch word 1 takes the format bits from bit 22 up. The provoking last vertex reads `words` and the
    // others their complement, so a fetch that reads the wrong vertex shows.
    uint32_t endian = 2, size_trim = 0, base_shift = 0, index_bits = 0, index_address = 0, instances = 1;
    uint32_t mode = 4, count = 3, index_type = 0;
    // An integer target keeps every bit the shader exports, a float target may not keep NaN payloads.
    std::vector<uint8_t> draw(uint32_t format_bits, std::span<const uint32_t> words, uint32_t target_format = 0x23) {
        gpu_word(fetch+32,(161 << 8) | index_bits);
        gpu_word(fetch+40,endian << 16);
        gpu_word(fetch+36,format_bits | 1 | (1 << 12) | (2 << 15) | (3 << 18));
        const uint32_t stride = uint32_t(words.size()*4);
        for (unsigned n = 0; n < 3; ++n)
            for (size_t k = 0; k < words.size(); ++k) st32(data+n*stride+4*uint32_t(k),n == 2 ? words[k] : ~words[k]);
        state.attrib_buffers[1] = {data+base_shift,3*stride-size_trim,stride};
        resources.invalidate(data,3*stride);
        auto &out = state.color_buffers[0].surface;
        out = fixture_surface(0x40000,target_format);
        raster.draw(state,mode,count,index_type,index_address,0,instances);
        raster.flush();
        return rec.readback_plane(resources.drawn_color(out),VK_IMAGE_ASPECT_COLOR_BIT,0,0,16);
    }
    void expect(uint32_t format_bits, std::span<const uint32_t> words, std::array<float,4> want, const char *what) {
        expect_f32(draw(format_bits,words),want,1e-6f,what);
    }
    void expect_bits(uint32_t format_bits, std::span<const uint32_t> words, std::array<uint32_t,4> want, const char *what) {
        const auto pixels = draw(format_bits,words,0x122);
        assert(pixels.size() == 32*32*16);
        for (size_t i = 0; i < pixels.size(); i += 16) {
            std::array<uint32_t,4> got;
            std::memcpy(got.data(),pixels.data()+i,16);
            if (got != want) {
                std::fprintf(stderr,"%s format %08X pixel %zu: %08X %08X %08X %08X, expected %08X %08X %08X %08X\n",what,
                             format_bits,i/16,got[0],got[1],got[2],got[3],want[0],want[1],want[2],want[3]);
                assert(false);
            }
        }
    }
};
enum Number : uint32_t { Unorm = 0, Snorm = 1u << 30, Uint = 1u << 28, Sscaled = (2u << 28) | (1u << 30), Uscaled = 2u << 28 };

void flat_rectangles() {
    AttributeDraw draw(display::open_vulkan().device);
    constexpr uint32_t xy = positions + 0x200;
    unsigned n = 0;
    for (float x : {-1.f,-1.f,0.5f,0.25f,1.f,1.f}) st32(xy + 4*n++,f(x));
    draw.state.attrib_buffers[0] = {xy,24,8};
    draw.mode = 0x11;
    draw.regs.rectangle = true;
    const std::array words{1u,2u,3u,4u};
    draw.expect_bits((0x22u << 22) | Uint,words,words,"flat rectangle last vertex");
    draw.regs.provoking_last = false;
    draw.expect_bits((0x22u << 22) | Uint,words,{~1u,~2u,~3u,~4u},"flat rectangle first vertex");
}

// 0x19 keeps the 2-bit field in w and 0x1B in x. The 2-bit field always reads unsigned.
void packed_vertex_formats() {
    AttributeDraw draw(display::open_vulkan().device);
    struct Case { uint32_t format, word; Number number; std::array<float,4> want; };
    // 0x19: x 511, y -512 (512 unsigned), z 1, w 2. 0x1B: x 3, y 511, z -512, w 1.
    const uint32_t w19 = 511 | (0x200 << 10) | (1 << 20) | (2u << 30);
    const uint32_t w1b = 3 | (511 << 2) | (0x200 << 12) | (1u << 22);
    const Case cases[] = {
        {0x19,w19,Unorm,{511/1023.f,512/1023.f,1/1023.f,2/3.f}},
        {0x19,w19,Snorm,{1.f,-1.f,1/511.f,2/3.f}},
        {0x19,w19,Sscaled,{511.f,-512.f,1.f,2.f}},
        {0x19,w19 | (3u << 30),Snorm,{1.f,-1.f,1/511.f,1.f}},
        {0x19,w19 | (3u << 30),Sscaled,{511.f,-512.f,1.f,3.f}},
        {0x1B,w1b,Unorm,{1.f,511/1023.f,512/1023.f,1/1023.f}},
        {0x1B,w1b,Snorm,{1.f,1.f,-1.f,1/511.f}},
        {0x1B,w1b,Sscaled,{3.f,511.f,-512.f,1.f}},
        {0x1B,(w1b & ~3u) | 2,Snorm,{2/3.f,1.f,-1.f,1/511.f}},
        {0x1B,(w1b & ~3u) | 2,Sscaled,{2.f,511.f,-512.f,1.f}},
    };
    for (const Case &c : cases) draw.expect((c.format << 22) | c.number,std::array{c.word},c.want,"packed vertex format");
}

// 32-bit integer formats pass their bits through in every number format.
void raw_r32_vertex_format() {
    AttributeDraw draw(display::open_vulkan().device);
    const uint32_t bits = f(3.25f);
    for (Number number : {Unorm,Snorm,Uscaled,Sscaled}) {
        draw.expect((0x0Du << 22) | number,std::array{bits},{3.25f,3.25f,3.25f,3.25f},"32-bit vertex format");
        draw.expect_bits((0x1Du << 22) | number,std::array{2u,0x80000001u},{2,0x80000001u,2,0x80000001u},"32_32 vertex format");
        draw.expect_bits((0x2Fu << 22) | number,std::array{2u,3u,0xFFFFFFFFu},{2,3,0xFFFFFFFFu,2},"32_32_32 vertex format");
        draw.expect_bits((0x22u << 22) | number,std::array{1u,2u,3u,0x7FFFFFFFu},{1,2,3,0x7FFFFFFFu},"32_32_32_32 vertex format");
    }
}

void vertex_resource_format() {
    AttributeDraw draw(display::open_vulkan().device);
    constexpr uint32_t fetch = (1u << 21) | (0x23u << 22);
    draw.endian = 0;
    // Only word 2 changes. The cached fetch must follow the new format and swap.
    for (uint16_t fmt : {0x1a, 0x0f, 0x1a}) {
        draw.regs.attrib_formats[1] = fmt | (1u << 6) | (2u << 10);
        const std::array<uint32_t,4> bytes{4,3,2,1}, halves{0x304,0x102,0x304,0x102};
        draw.expect_bits(fetch,std::array{0x01020304u},fmt == 0x1a ? bytes : halves,"resource format");
    }
}

// A lane the format does not store repeats stored component k mod n, on the console in every number format.
void missing_vertex_components() {
    auto &device = display::open_vulkan().device;
    AttributeDraw generic(device);
    generic.expect(0x23u << 22,std::array{f(1),f(2),f(3),f(4)},{1.f,2.f,3.f,4.f},"generic fetch primer");
    struct Case { uint32_t bits; std::vector<uint32_t> words; std::array<uint32_t,4> want; };
    const Case cases[] = {
        {0x0Eu << 22,{f(5)},{f(5),f(5),f(5),f(5)}},
        {0x1Eu << 22,{f(1),f(2)},{f(1),f(2),f(1),f(2)}},
        {0x30u << 22,{f(1),f(2),f(3)},{f(1),f(2),f(3),f(1)}},
        {(0x01u << 22) | Uint,{0x7Fu},{0x7F,0x7F,0x7F,0x7F}},
        {(0x07u << 22) | Uint,{0x0201u},{1,2,1,2}},
        {(0x0Fu << 22) | Uscaled,{0x00030004u},{f(4),f(3),f(4),f(3)}},
        {(0x1Du << 22) | Uint,{5,6},{5,6,5,6}},
    };
    for (const Case &c : cases) {
        AttributeDraw(device).expect_bits(c.bits,c.words,c.want,"specialized missing component");
        generic.expect_bits(c.bits,c.words,c.want,"generic missing component");
    }
}

// Packed lanes sit back to back from bit 0. Lanes narrower than 6 bits read unsigned in signed formats.
// 3_3_2 reads a zero lane. 10_11_11_FLOAT holds unsigned floats with 6 and 5 mantissa bits.
void packed_vertex_lanes() {
    auto &device = display::open_vulkan().device;
    AttributeDraw generic(device);
    generic.expect(0x23u << 22,std::array{f(1),f(2),f(3),f(4)},{1.f,2.f,3.f,4.f},"generic fetch primer");
    constexpr uint32_t Sint = Uint | (1u << 30);
    struct Case { uint32_t bits, word; std::array<uint32_t,4> want; };
    const Case cases[] = {
        {(0x02u << 22) | Uint,0xA5,{5,0xA,5,0xA}},
        {(0x08u << 22) | Uint,3 | (0x2Au << 5) | (0x11u << 11),{3,0x2A,0x11,3}},
        {(0x09u << 22) | Uint,3 | (0x15u << 5) | (0x2Au << 10),{3,0x15,0x2A,3}},
        {(0x0Au << 22) | Uint,1 | (2u << 5) | (3u << 10) | (1u << 15),{1,2,3,1}},
        {(0x0Bu << 22) | Uint,0x4321,{1,2,3,4}},
        {(0x0Cu << 22) | Uint,1 | (2u << 1) | (3u << 6) | (4u << 11),{1,2,3,4}},
        {(0x08u << 22) | Sint,0x1F | (0x3Fu << 5) | (0x10u << 11),{0x1F,0xFFFFFFFF,0x10,0x1F}},
        {(0x03u << 22) | Uint,0xFF,{0,0,0,0}},
        {(0x11u << 22) | Snorm | (1u << 31),0xFFFFFFFFu,{0,0,0,0}},
        {(0x14u << 22) | Uint,0x98765432u,{0,0,0,0}},
        {(0x36u << 22) | Uscaled,0xFEDCBA98u,{0,0,0,0}},
        // Vertex two is eight bits into the first (complemented) word.
        {(0x25u << 22) | Uint,0xFFFFFEFFu,{1,1,1,1}},
        {(0x26u << 22) | Uint,0xFFFF7FFFu,{1,1,1,1}},
        {(0x27u << 22) | Uint,0x44332211u,{0x11,0x22,0x33,0}},
        {(0x28u << 22) | Uint,0x44332211u,{0x22,0x11,0x44,0}},
        {(0x1Cu << 22) | Sint,0x443322FEu,{0xFFFFFFFE,0xFFFFFFFE,0xFFFFFFFE,0xFFFFFFFE}},
        {(0x1Cu << 22) | Uscaled,0x443322FEu,{0x443322FE,0x443322FE,0x443322FE,0x443322FE}},
        {(0x2Bu << 22) | Uint,(24u << 27) | (3u << 18) | (2u << 9) | 1,{f(1),f(2),f(3),f(1)}},
        {0x2Bu << 22,1,{f(0x1p-24f),0,0,f(0x1p-24f)}},
        {0x16u << 22,0x3C0 | (0x400u << 11) | (0x1C0u << 22),{f(1),f(2),f(0.5f),f(1)}},
        {0x16u << 22,1,{0x35800000,0,0,0x35800000}},
    };
    for (const Case &c : cases) {
        AttributeDraw(device).expect_bits(c.bits,std::array{c.word},c.want,"packed vertex lanes");
        generic.expect_bits(c.bits,std::array{c.word},c.want,"generic packed vertex lanes");
    }
}

// Normalized lanes are correctly rounded quotients. These values round the other way as x * (1 / max).
void exact_normalized_vertex_lanes() {
    auto &device = display::open_vulkan().device;
    AttributeDraw generic(device);
    generic.expect(0x23u << 22,std::array{f(1),f(2),f(3),f(4)},{1.f,2.f,3.f,4.f},"generic fetch primer");
    constexpr uint32_t no_zero = 1u << 31;
    struct Case { uint32_t bits, word; std::array<uint32_t,4> want; };
    const Case cases[] = {
        {(0x1Au << 22) | Unorm,0x0C070603,{0x3C40C0C1,0x3CC0C0C1,0x3CE0E0E1,0x3D40C0C1}},
        {(0x1Au << 22) | Snorm,0x1A120D09,{0x3D912245,0x3DD1A347,0x3E112245,0x3E51A347}},
        {(0x1Au << 22) | Snorm,0x7F818000,{0,0xBF800000,0xBF800000,0x3F800000}},
        {(0x1Au << 22) | Snorm | no_zero,0x7FFC0380,{0xBF800000,0x3CE0E0E1,0xBCE0E0E1,0x3F800000}},
        {(0x0Fu << 22) | Unorm,0x01050101,{0x3B808081,0x3B828083,0x3B808081,0x3B828083}},
        {(0x19u << 22) | Unorm,17 | (21u << 10) | (25u << 20) | (1u << 30),{0x3C882209,0x3CA82A0B,0x3CC8320D,0x3EAAAAAB}},
    };
    for (const Case &c : cases) {
        AttributeDraw(device).expect_bits(c.bits,std::array{c.word},c.want,"specialized normalized lanes");
        generic.expect_bits(c.bits,std::array{c.word},c.want,"generic normalized lanes");
    }
}

// Half lanes widen exactly, denormals included. Any NaN reads 0xFFC00000.
void exact_half_vertex_lanes() {
    auto &device = display::open_vulkan().device;
    AttributeDraw generic(device);
    generic.expect(0x23u << 22,std::array{f(1),f(2),f(3),f(4)},{1.f,2.f,3.f,4.f},"generic fetch primer");
    for (uint32_t format : {0x10u,0x20u}) {
        const std::array words{0x80010001u,0x7E01FC00u};
        const std::array<uint32_t,4> want{0x33800000,0xB3800000,0xFF800000,0xFFC00000};
        const auto got = format == 0x10 ? std::array{want[0],want[1],want[0],want[1]} : want;
        const auto bits = format << 22;
        AttributeDraw(device).expect_bits(bits,std::span(words).first(format == 0x10 ? 1 : 2),got,"specialized half lanes");
        generic.expect_bits(bits,std::span(words).first(format == 0x10 ? 1 : 2),got,"generic half lanes");
    }
}

// An element that does not end inside the buffer reads zero in every lane, w included. The 4-byte
// check of 32_32_32_32_FLOAT below a 16-byte stride lets its last element read past the end.
void vertex_element_bounds() {
    auto &device = display::open_vulkan().device;
    AttributeDraw generic(device);
    generic.expect(0x23u << 22,std::array{f(1),f(2),f(3),f(4)},{1.f,2.f,3.f,4.f},"generic fetch primer");
    generic.size_trim = 1;
    AttributeDraw specialized(device);
    specialized.size_trim = 1;
    const std::array words{f(1),f(2),f(3),f(4)};
    specialized.expect_bits(0x23u << 22,words,{0,0,0,0},"specialized element past the end");
    generic.expect_bits((0x22u << 22) | Uint,words,{0,0,0,0},"generic element past the end");
    generic.expect_bits((0x1Au << 22) | Snorm | (1u << 31),std::array{0u},{0,0,0,0},"generic NO_ZERO element past the end");
    st32(AttributeDraw::data + 36,f(9));
    AttributeDraw(device).expect_bits(0x23u << 22,std::array{f(1),f(2),f(3)},{f(1),f(2),f(3),f(9)},
                                      "32_32_32_32_FLOAT at a 12-byte stride");
}

// The fetch address rounds down to the element size, or to a word for elements of 4 bytes or more,
// whatever the buffer base.
void vertex_address_alignment() {
    auto &device = display::open_vulkan().device;
    AttributeDraw generic(device);
    generic.expect(0x23u << 22,std::array{f(1),f(2),f(3),f(4)},{1.f,2.f,3.f,4.f},"generic fetch primer");
    AttributeDraw specialized(device);
    for (AttributeDraw *draw : {&specialized,&generic}) {
        draw->base_shift = 2;
        draw->expect_bits(0x23u << 22,std::array{f(1),f(2),f(3),f(4)},{f(1),f(2),f(3),f(4)},"word-aligned element");
    }
    generic.base_shift = 1;
    generic.endian = 1;
    generic.expect_bits((0x05u << 22) | Uint,std::array{0x12345678u},{0x1234,0x1234,0x1234,0x1234},"half-aligned element");
}

// The fetch index is R0 = (vertex, instance / step rate 0, instance / step rate 1, instance)[SRC_SEL_X] plus the
// base vertex (FETCH_TYPE 0), the start instance (1) or nothing (2). An instance divided by a zero step rate is
// 0. Each case below reads element 2, the last vertex's.
void vertex_fetch_index_modes() {
    auto &device = display::open_vulkan().device;
    struct Case { uint32_t type, sel, base_vertex, start_instance, step_rate; };
    const Case cases[] = {
        {2,0,5,0,1},
        {1,0,5,0,1},
        {0,3,2,7,1},
        {1,1,5,2,0},
        {0,2,2,9,0},
    };
    const std::array words{1u,2u,3u,4u};
    for (const Case &c : cases) {
        AttributeDraw draw(device);
        // The position fetch reads its vertex without an offset.
        gpu_word(AttributeDraw::fetch+16,(160 << 8) | (2 << 5));
        draw.index_bits = (c.type << 5) | (c.sel << 24);
        draw.regs.base_vertex = c.base_vertex;
        draw.regs.start_instance = c.start_instance;
        draw.regs.step_rates[0] = draw.regs.step_rates[1] = c.step_rate;
        const auto what = std::format("fetch type {} select {}",c.type,c.sel);
        draw.expect_bits((0x22u << 22) | Uint,words,{1,2,3,4},what.c_str());
    }
    // A 12-byte stride checks only the first word of the final four-word fetch.
    AttributeDraw wide(device);
    const std::array triple{17u,21u,33u};
    st32(AttributeDraw::data+36,55);
    wide.size_trim = 8;
    wide.expect_bits((0x22u << 22) | Uint,triple,{17,21,33,55},"wide fetch first word in range");
    wide.size_trim = 9;
    wide.expect_bits((0x22u << 22) | Uint,triple,{0,0,0,0},"wide fetch first word truncated");
    // Instance indices wrap at 32 bits: the second instance after UINT32_MAX fetches element 0.
    AttributeDraw draw(device);
    gpu_word(AttributeDraw::fetch+16,(160 << 8) | (2 << 5));
    draw.index_bits = 1 << 5;
    draw.regs.start_instance = UINT32_MAX;
    draw.regs.step_rates[0] = draw.regs.step_rates[1] = 1;
    draw.instances = 2;
    draw.expect_bits((0x22u << 22) | Uint,words,{~1u,~2u,~3u,~4u},"wrapped start instance");
}

void indexed_vertex_clause() {
    AttributeDraw draw(display::open_vulkan().device);
    // Only position comes from CALL_FS. The VS itself pulls buffer 1 with R0.x.
    draw.regs.vs[16] = 1;
    constexpr uint32_t code = vs + 0x100;
    std::memmove(ram+code+16,ram+code+8,16);
    gpu_word(code+8,4); gpu_word(code+12,2u << 23);
    gpu_word(code+32,(161 << 8) | (2 << 5) | (15u << 26));
    gpu_word(code+36,(0x22u << 22) | Uint | 2 | (0x688u << 9));
    gpu_word(code+40,(2 << 16) | (1 << 19)); gpu_word(code+44,0);
    draw.regs.vs_size = 48;
    const std::array words{17u,21u,33u,55u};
    draw.expect_bits((0x22u << 22) | Uint,words,words,"VS buffer fetch");
    draw.size_trim = 1;
    draw.expect_bits((0x22u << 22) | Uint,words,{0,0,0,0},"VS buffer bound");
    draw.size_trim = 0;
    draw.expect_bits((0x22u << 22) | Uint,words,words,"VS buffer rebound");
    // A no-stride fetch can only reach one element, even with a large binding.
    gpu_word(code+40,32 | (2 << 16) | (1 << 18) | (1 << 19));
    draw.state.attrib_buffers[1].size = 65536;
    draw.rec.take_activity();
    draw.raster.draw(draw.state,4,3,0,0,0,1);
    draw.raster.flush();
    const auto &out = draw.state.color_buffers[0].surface;
    const auto pixels = draw.rec.readback_plane(draw.resources.drawn_color(out),VK_IMAGE_ASPECT_COLOR_BIT,0,0,16);
    assert(pixels.size() == 32*32*16 && !std::memcmp(pixels.data(),words.data(),16));
    const auto bytes = draw.rec.take_activity().upload_bytes;
    assert(bytes < 65536);
}

// The console reads 16-bit indices from the address rounded down to 2 bytes.
void odd_index_address() {
    auto &device = display::open_vulkan().device;
    AttributeDraw draw(device);
    constexpr uint32_t indices = AttributeDraw::data + 0x100;
    // Index type 0 reads little-endian indices.
    for (uint16_t n = 0; n < 4; ++n) std::memcpy(ram + indices + 2*n,&n,2);
    draw.index_address = indices + 1;
    draw.expect_bits((0x22u << 22) | Uint,std::array{1u,2u,3u,4u},{1,2,3,4},"u16 indices at an odd address");
}

// A restart index ends the primitive in progress, so the triangle list {0, R, 0, 1, 2} draws (0, 1, 2).
void rasterized_primitive_restart() {
    auto &device = display::open_vulkan().device;
    AttributeDraw draw(device);
    constexpr uint32_t indices = AttributeDraw::data + 0x100;
    const std::array<uint32_t,5> raw{0,UINT32_MAX,0,1,2};
    for (size_t n = 0; n < raw.size(); ++n) st32(indices + 4*uint32_t(n),raw[n]);
    draw.index_address = indices;
    draw.index_type = 9;
    draw.count = uint32_t(raw.size());
    draw.state.primitive_restart_enable = true;
    draw.state.primitive_restart = UINT32_MAX;
    draw.expect_bits((0x22u << 22) | Uint,std::array{1u,2u,3u,4u},{1,2,3,4},"restarted triangle list");
    // The odd triangle (1, 0, 2) of the strip after the restart index provokes from vertex 2.
    AttributeDraw strip(device);
    const std::array<uint32_t,6> strip_raw{0,UINT32_MAX,0,1,0,2};
    for (size_t n = 0; n < strip_raw.size(); ++n) st32(indices + 4*uint32_t(n),strip_raw[n]);
    strip.index_address = indices;
    strip.index_type = 9;
    strip.mode = 6;
    strip.count = uint32_t(strip_raw.size());
    strip.state.primitive_restart_enable = true;
    strip.state.primitive_restart = UINT32_MAX;
    strip.expect_bits((0x22u << 22) | Uint,std::array{1u,2u,3u,4u},{1,2,3,4},"restarted triangle strip");
}

// The console swaps 8IN64 like 8IN16.
void endian_8in64_vertex_fetch() {
    auto &device = display::open_vulkan().device;
    AttributeDraw generic(device);
    generic.expect(0x23u << 22,std::array{f(1),f(2),f(3),f(4)},{1.f,2.f,3.f,4.f},"generic fetch primer");
    generic.endian = 3;
    AttributeDraw specialized(device);
    specialized.endian = 3;
    const std::array words{0x11223344u,0x55667788u};
    const std::array want{0x33441122u,0x77885566u,0x33441122u,0x77885566u};
    specialized.expect_bits(0x1Eu << 22,words,want,"specialized 8IN64");
    generic.expect_bits((0x1Du << 22) | Uint,words,want,"generic 8IN64");
    generic.endian = 2;
    generic.base_shift = 1;
    generic.size_trim = 3;
    generic.expect_bits((0x01u << 22) | Uint,std::array{0x11223344u},{0x33,0x33,0x33,0x33},"swapped byte at bound");
    generic.size_trim = 4;
    generic.expect_bits((0x01u << 22) | Uint,std::array{0x11223344u},{0,0,0,0},"swapped byte outside bound");
}

// SRF_MODE_ALL (fetch word 1 bit 31) NO_ZERO reads signed normalized x as (2x+1)/(2^n-1).
// ZERO_CLAMP reads max(x/(2^(n-1)-1), -1). The 2-bit field of 0x19 stays unsigned.
void signed_normalized_modes() {
    auto &device = display::open_vulkan().device;
    // A program specializes the first attribute layout it draws and fetches later ones generically.
    AttributeDraw generic(device);
    generic.expect(0x23u << 22,std::array{f(1),f(2),f(3),f(4)},{1.f,2.f,3.f,4.f},"generic fetch primer");
    struct Case { uint32_t format; std::vector<uint32_t> words; bool no_zero; std::array<float,4> want; };
    // x, y, z, w = -128, -127, 0, 127 and -32768, -32767, 0, 32767.
    const std::vector<uint32_t> s8{0x7F008180u}, s16{0x80018000u, 0x7FFF0000u};
    // x 511, y -512, z 1, w 2.
    const std::vector<uint32_t> s10{511 | (0x200 << 10) | (1 << 20) | (2u << 30)};
    const Case cases[] = {
        {0x1A,s8,true,{-1.f,-253/255.f,1/255.f,1.f}},
        {0x1A,s8,false,{-1.f,-1.f,0.f,1.f}},
        {0x1F,s16,true,{-1.f,-65533/65535.f,1/65535.f,1.f}},
        {0x1F,s16,false,{-1.f,-1.f,0.f,1.f}},
        {0x19,s10,true,{1.f,-1.f,3/1023.f,2/3.f}},
        {0x19,s10,false,{1.f,-1.f,1/511.f,2/3.f}},
    };
    for (const Case &c : cases) {
        const uint32_t bits = (c.format << 22) | Snorm | (c.no_zero ? 1u << 31 : 0u);
        AttributeDraw(device).expect(bits,c.words,c.want,"specialized signed normalized fetch");
        generic.expect(bits,c.words,c.want,"generic signed normalized fetch");
    }
}

// The PS writes (1, 1, 1, alpha) to R0 with one MOV of a literal per channel.
void write_constant_ps(gx2::ShaderRegisters &regs, float alpha) {
    std::vector<uint32_t> words{2, (8u << 26) | (7u << 18), 0, export_rgba};
    for (unsigned k = 0; k < 4; ++k)
        words.insert(words.end(), {alu_w0(253,0,248,0,true), alu_op2(0x19,0,k), f(k == 3 ? alpha : 1.f), 0});
    write_ps(regs,words);
}

// DB_ALPHA_TO_MASK at one sample keeps a pixel once alpha + OFFSETn / 4 reaches 1, OFFSET0-3 covering
// a 2x2 quad in row order. NON_DITHERED keeps alpha 0.5 and drops 0.49. DITHER_0 keeps 1, 2 or 3
// pixels of each quad at 0.25, 0.5 or 0.75, and DITHER_90, 180 and 270 rotate its pattern.
void alpha_to_mask() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    auto &out = state.color_buffers[0].surface;
    const float black[4] = {0,0,0,0};
    // GX2SetAlphaToMask offsets for NON_DITHERED and DITHER_0, 90, 180 and 270.
    const uint32_t modes[5] = {0xAA, 0x78, 0xC6, 0x2D, 0x93};
    auto enabled = [&](unsigned mode) { return 1 | (modes[mode] << 8); };
    // The kept pixels of one quad, bit x + 2y, or -1 when quads differ.
    auto draw_quads = [&](uint32_t alpha_to_mask, float alpha) {
        write_constant_ps(regs,alpha);
        state.alpha_to_mask = alpha_to_mask;
        out = fixture_surface(0x30000);
        raster.clear_color(out,0,0,black);
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        const auto pixels = rec.readback(resources.drawn_color(out));
        assert(pixels.size() == 32*32*4);
        int pattern = -1;
        for (unsigned y = 0; y < 32; y += 2)
            for (unsigned x = 0; x < 32; x += 2) {
                int quad = 0;
                for (unsigned k = 0; k < 4; ++k) quad |= (pixels[4*((y + k/2)*32 + x + k%2)] == 255) << k;
                if (pattern >= 0 && quad != pattern) return -1;
                pattern = quad;
            }
        return pattern;
    };
    assert(draw_quads(enabled(0),0.49f) == 0);
    assert(draw_quads(enabled(0),0.5f) == 15);
    // Quad bit x + 2y: rotating a quarter turn maps (x, y) to (y, 1 - x).
    auto rotate = [](int quad) {
        int turned = 0;
        for (unsigned k = 0; k < 4; ++k)
            if (quad & (1 << k)) turned |= 1 << ((k >> 1) | ((1 - (k & 1)) << 1));
        return turned;
    };
    for (float alpha : {0.f, 0.25f, 0.5f, 0.75f, 1.f}) {
        int quads[4];
        for (unsigned n = 0; n < 4; ++n) {
            quads[n] = draw_quads(enabled(n+1),alpha);
            if (quads[n] < 0 || std::popcount(unsigned(quads[n])) != int(alpha*4)) {
                std::fprintf(stderr,"alpha to mask mode %u alpha %g: quad pattern %d\n",n+1,alpha,quads[n]);
                assert(false);
            }
        }
        assert(quads[2] == rotate(rotate(quads[0])));
        assert((quads[1] == rotate(quads[0]) && quads[3] == rotate(quads[2])) ||
               (quads[3] == rotate(quads[0]) && quads[1] == rotate(quads[2])));
        // The quarter turns differ from DITHER_0 whenever a quad is partly kept.
        if (alpha == 0.25f) assert(quads[1] != quads[0]);
    }
    // Disabled, the offsets have no effect.
    assert(draw_quads(modes[1] << 8,0.f) == 15);

    // With samples, coverage follows alpha: none at 0, all at 1, part at 0.5.
    regs.sample_log2 = 2;
    const auto resolved = fixture_surface(0x48000);
    for (float alpha : {0.f, 0.5f, 1.f}) {
        write_constant_ps(regs,alpha);
        state.alpha_to_mask = enabled(0);
        out = fixture_surface(0x40000,0x1a,2);
        raster.clear_color(out,0,0,black);
        raster.draw(state,4,3,0,0,0,1);
        assert(raster.resolve_color(out,resolved,{32,32}));
        raster.flush();
        assert(resources.drawn_color(out)->info.samples == VK_SAMPLE_COUNT_4_BIT);
        const auto pixels = rec.readback(resources.color(resolved).image);
        assert(pixels.size() == 32*32*4);
        uint64_t red = 0;
        for (size_t i = 0; i < pixels.size(); i += 4) red += pixels[i];
        const double mean = double(red) / (32*32);
        if (alpha == 0.f) assert(mean == 0);
        else if (alpha == 1.f) assert(mean == 255);
        else assert(mean > 32 && mean < 224);
    }
    regs.sample_log2 = 0;
}

// The TEX instruction LOD bias (word 1 bits 21-27, sixteenths) adds to the computed, explicit or operand LOD.
void tex_lod_bias() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    // Level 0 holds 0.0 and level 1 holds 1.0.
    auto &tex = state.pixel_textures[0];
    tex.surface = fixture_surface(0x20000,0xe);
    tex.surface.mip_levels = 2;
    gx2::calc_surface(tex.surface);
    tex.surface.mipmaps = tex.surface.image + tex.surface.image_size;
    for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,0);
    for (uint32_t i = 0; i < tex.surface.mipmap_size; i += 4) gpu_word(tex.surface.mipmaps+i,0x3f800000);
    resources.invalidate(tex.surface.image,tex.surface.image_size);
    resources.invalidate(tex.surface.mipmaps,tex.surface.mipmap_size);
    tex.view_num_mips = 2;
    tex.view_num_slices = 1;
    state.pixel_texture_set[0] = true;
    // Point mip filter with a maximum LOD of one; sampler 0 compares with LESS.
    state.pixel_samplers[0][0] = (VK_COMPARE_OP_LESS << 26) | (1u << 17);
    state.pixel_samplers[1][0] = 1u << 17;
    state.pixel_samplers[0][1] = state.pixel_samplers[1][1] = 64u << 10;
    // R1 = gl_FragCoord, so R2.xy = R1.xy / 32 computes LOD 0 on the 32x32 level.
    regs.ps[2] = (1u << 8) | (1u << 10);
    const auto &out = state.color_buffers[0].surface;
    auto sel = [](unsigned x, unsigned y, unsigned z, unsigned w) { return x | (y << 3) | (z << 6) | (w << 9); };
    struct Case { uint32_t op, bias; unsigned z, w; bool one; };
    // Selects 4 and 5 read 0.0 and 1.0.
    const Case cases[] = {
        {0x10,0,4,4,false}, {0x10,16,4,4,true}, {0x10,0x70,4,4,false},
        {0x11,16,4,4,true}, {0x11,0x70,4,5,false}, {0x11,0x74,4,5,false}, {0x11,4,4,5,true},
        {0x12,16,4,4,true}, {0x12,0x70,4,5,false}, {0x12,0,4,5,true},
        {0x13,16,4,4,true}, {0x13,63,4,4,true}, {0x13,64,4,5,false}, {0x13,0x7f,4,5,false},
        {0x0F,63,4,4,false}, {0x0F,64,4,4,false},
        {0x18,0,4,4,false}, {0x18,16,4,4,true},
        {0x19,16,4,4,true}, {0x19,0x70,4,5,false},
        {0x1A,16,4,4,true}, {0x1A,0x70,4,5,false},
    };
    for (const Case &c : cases) {
        const bool compare = c.op >= 0x18;
        write_ps(regs,{
            3, (8u << 26) | (2u << 18), 6, 1u << 23, 0, export_rgba,
            alu_w0(1,0,253,0,false), alu_op2(0x01,2,0), alu_w0(1,1,253,0,true), alu_op2(0x01,2,1), f(1/32.f), 0,
            c.op | (2u << 16), (0x688u << 9) | (c.bias << 21) | (0xfu << 28),
            ((compare ? 0u : 1u) << 15) | (sel(0,1,c.z,c.w) << 20), 0,
        });
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        const uint8_t v = c.one ? 255 : 0;
        expect_rgba(rec.readback(resources.drawn_color(out)),{v,v,v,v});
    }
    // The footprint spans four texels across and one down. Alternate the same shader between
    // major and minor axes, including a sampler bias and a fractional mip blend.
    for (auto [op,minor,bias,w,want] : {std::array{0x10u,0u,0u,4u,255u},
                                       {0x10u,1u,0u,4u,0u}, {0x10u,1u,16u,4u,64u},
                                       {0x10u,0u,0u,4u,255u}, {0x12u,1u,0u,5u,255u},
                                       {0x11u,1u,0u,5u,255u}, {0x13u,1u,0u,5u,0u},
                                       {0x13u,0u,64u,4u,255u}, {0x13u,0u,16u,4u,64u}}) {
        state.pixel_samplers[1][0] = (minor << 31) | (2u << 17);
        state.pixel_samplers[1][1] = (64u << 10) | (bias << 20);
        write_ps(regs,{
            3, (8u << 26) | (2u << 18), 6, 1u << 23, 0, export_rgba,
            alu_w0(1,0,253,0,false), alu_op2(0x01,2,0), alu_w0(1,1,253,1,true), alu_op2(0x01,2,1), f(1/8.f), f(1/32.f),
            op | (2u << 16), (0x688u << 9) | (0xfu << 28), (1u << 15) | (sel(0,1,4,w) << 20), 0,
        });
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        const auto v = uint8_t(want);
        expect_rgba(rec.readback(resources.drawn_color(out)),{v,v,v,v});
    }
}

// SAMPLE_C routes its result through the component map as red, with green, blue and alpha reading 0.
// D16 clamps the reference to [0, 1]; D32F and D32F_S8 compare it unclamped, with texels outside [0, 1] too.
void compare_results() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    auto &tex = state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    state.pixel_texture_set[0] = true;
    const auto &out = state.color_buffers[0].surface;
    struct Case { uint32_t format; float depth, dref; uint32_t func, map; std::array<uint8_t,4> want; };
    constexpr uint32_t rrrr = 0, r001 = 0x00040405, one_r00 = 0x05000404;
    const Case cases[] = {
        {0x0e,1.f,1.5f,VK_COMPARE_OP_LESS_OR_EQUAL,rrrr,{0,0,0,0}},
        {0x05,1.f,1.5f,VK_COMPARE_OP_LESS_OR_EQUAL,rrrr,{255,255,255,255}},
        {0x1c,1.f,1.5f,VK_COMPARE_OP_LESS_OR_EQUAL,rrrr,{0,0,0,0}},
        {0x0e,1.5f,1.25f,VK_COMPARE_OP_LESS,rrrr,{255,255,255,255}},
        {0x0e,-0.5f,-0.25f,VK_COMPARE_OP_LESS,rrrr,{0,0,0,0}},
        {0x0e,0.f,-0.5f,VK_COMPARE_OP_GREATER_OR_EQUAL,rrrr,{0,0,0,0}},
        {0x05,0.f,-0.5f,VK_COMPARE_OP_GREATER_OR_EQUAL,rrrr,{255,255,255,255}},
        {0x0e,1.f,0.5f,VK_COMPARE_OP_LESS_OR_EQUAL,r001,{255,0,0,255}},
        {0x0e,1.f,1.5f,VK_COMPARE_OP_LESS_OR_EQUAL,r001,{0,0,0,255}},
        {0x05,1.f,0.5f,VK_COMPARE_OP_LESS_OR_EQUAL,r001,{255,0,0,255}},
        {0x0e,0.5f,0.75f,VK_COMPARE_OP_LESS,one_r00,{255,0,0,0}},
        {0x1a,0.75f,0.5f,VK_COMPARE_OP_LESS,0x00010203,{255,0,0,0}},
        {0x1a,-2.f,-1.f,VK_COMPARE_OP_GREATER,0x03020100,{0,0,0,255}},
    };
    uint32_t address = 0x20000;
    for (const Case &c : cases) {
        // R1.w = dref, then SAMPLE_C R0 = compare(tex0(0, 0), R1.w).
        write_ps(regs,{
            3, (8u << 26) | (1u << 18), 6, 1u << 23, 0, export_rgba,
            alu_w0(253,0,248,0,true), alu_op2(0x19,1,3), f(c.dref), 0, 0, 0,
            0x18 | (1u << 16), (0x688u << 9) | (0xfu << 28), (4u << 20) | (4u << 23) | (4u << 26) | (3u << 29), 0,
        });
        tex.surface = fixture_surface(address,c.format);
        address += 0x2000;
        const uint32_t word = c.format == 5 ? (c.depth ? 0xffffffffu : 0u) : f(c.depth);
        for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,word);
        resources.invalidate(tex.surface.image,tex.surface.image_size);
        tex.component_map = c.map;
        state.pixel_samplers[0][0] = c.func << 26;
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(out)),c.want);
    }
}

// Check D16 and D24 comparison order away from implementation-dependent rounding boundaries.
void unorm_compare_refs() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    auto &tex = state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    state.pixel_texture_set[0] = true;
    const auto &out = state.color_buffers[0].surface;
    struct Case { uint32_t format, word; float dref; uint32_t func; uint8_t want; };
    const Case cases[] = {
        {0x05,36351u * 0x10001u,0.5f,VK_COMPARE_OP_LESS,255},
        {0x05,36351u * 0x10001u,0.6f,VK_COMPARE_OP_LESS,0},
        {0x05,0xffffffffu,1.f,VK_COMPARE_OP_EQUAL,255},
        {0x11,131072u | (0x5Au << 24),0.007f,VK_COMPARE_OP_LESS,255},
        {0x11,131072u | (0x5Au << 24),0.008f,VK_COMPARE_OP_LESS,0},
        {0x11,0x5A000000u,0.f,VK_COMPARE_OP_EQUAL,255},
    };
    uint32_t address = 0x20000;
    for (const Case &c : cases) {
        // R1.w = dref, then SAMPLE_C R0 = compare(tex0(0, 0), R1.w).
        write_ps(regs,{
            3, (8u << 26) | (1u << 18), 6, 1u << 23, 0, export_rgba,
            alu_w0(253,0,248,0,true), alu_op2(0x19,1,3), f(c.dref), 0, 0, 0,
            0x18 | (1u << 16), (0x688u << 9) | (0xfu << 28), (4u << 20) | (4u << 23) | (4u << 26) | (3u << 29), 0,
        });
        tex.surface = fixture_surface(address,c.format);
        address += 0x2000;
        for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,c.word);
        resources.invalidate(tex.surface.image,tex.surface.image_size);
        tex.component_map = 0;
        if (c.format == 0x11) {
            constexpr auto d24 = VK_FORMAT_D24_UNORM_S8_UINT;
            constexpr auto required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            const bool native = (device.optimal_features(d24) & required) == required && device.depth_comparison(d24);
            const auto view = resources.sample(tex,true);
            assert(view.range.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT);
            assert(view.format == (native ? d24 : VK_FORMAT_D32_SFLOAT));
            const auto plane = rec.readback_plane(view.image,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,4);
            uint32_t word;
            std::memcpy(&word,plane.data(),4);
            if (native) assert((word & 0xffffffu) == (c.word & 0xffffffu));
            else assert(std::bit_cast<float>(word) == (c.word & 0xffffffu) / 16777215.f);
        }
        state.pixel_samplers[0][0] = c.func << 26;
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(out)),{c.want,c.want,c.want,c.want});
    }
}

// DB_ALPHA_TO_MASK reaches draws from the command stream: NON_DITHERED drops alpha 0.
void alpha_to_mask_register(latte::Processor &cp) {
    for (bool enable : {false,true}) {
        submit_triangle(cp,false);
        auto commands = triangle_commands(true);
        gpu_word(ps+4,(0x28u << 23) | (1u << 21) | 4 | (5 << 3) | (4 << 6) | (4 << 9));
        commands.insert(commands.end()-3,{0x28D44/4,enable ? 0xAA01u : 0u});
        submit(cp,commands);
        const auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 32*32*4);
        for (size_t i = 0; i < pixels.size(); i += 4)
            assert(pixels[i] == (enable ? 255 : 0) && pixels[i+1] == (enable ? 0 : 255) && pixels[i+2] == 0);
    }
    cp.write(0x28D44,0);
}

// CB_COLORn_INFO BLEND_BYPASS writes the shader color even while the target's blending is enabled.
void blend_bypass(latte::Processor &cp) {
    submit_triangle(cp,false);
    for (bool bypass : {false,true}) {
        // ZERO * source + ONE * destination keeps the red target while blending applies.
        auto commands = triangle_commands(true);
        commands.insert(commands.end()-3,{0x280A0/4,(0x1Au << 2) | (bypass ? 1u << 22 : 0u),
                                          0x28808/4,0x00CC0100,0x28780/4,1u << 8});
        submit(cp,commands);
        expect_rgba(gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]),
                    bypass ? std::array<uint8_t,4>{0,255,0,255} : std::array<uint8_t,4>{255,0,0,255});
    }
    cp.write(0x28780,0);
    cp.write(0x28808,0x00CC0000);
}

struct AluOp { uint32_t op; float a, b; uint32_t w1 = 0; };
// Runs one two-operand ALU instruction per channel on the literals (a, b) and returns the bits of the RGBA32F result.
struct AluRig {
    gx2::vk::Recorder rec{display::open_vulkan().device};
    gx2::vk::Resources resources{display::open_vulkan().device,rec};
    gx2::vk::Raster raster;
    gx2::ShaderRegisters regs{};
    gx2::State state = triangle_state(regs);
    explicit AluRig(uint64_t title = 0) : raster(display::open_vulkan().device,rec,resources,title) {}
    // ALU constants c0..c3 (sources 256..259), which drivers cannot fold like literals.
    std::array<uint32_t,16> constants{};

    // Draws a pixel shader over the 32x32 target and returns its RGBA32F readback.
    std::vector<uint8_t> draw(const std::vector<uint32_t> &words) {
        write_ps(regs,words);
        regs.ps_constants = constants.data();
        ++regs.ps_alu_gen;
        auto &out = state.color_buffers[0].surface;
        out = fixture_surface(0x40000,0x23);
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        auto pixels = rec.readback_plane(resources.drawn_color(out),VK_IMAGE_ASPECT_COLOR_BIT,0,0,16);
        assert(pixels.size() == 32*32*16);
        return pixels;
    }
    // Runs ALU instructions in one clause that exports R0, and returns the bits every pixel shares.
    std::array<uint32_t, 4> render(std::vector<uint32_t> alu) {
        std::vector<uint32_t> words{2, (8u << 26) | ((uint32_t(alu.size())/2 - 1) << 18), 0, export_rgba};
        words.insert(words.end(),alu.begin(),alu.end());
        const auto pixels = draw(words);
        for (size_t i = 16; i < pixels.size(); i += 16) assert(!std::memcmp(pixels.data(),pixels.data()+i,16));
        std::array<uint32_t, 4> bits;
        std::memcpy(bits.data(),pixels.data(),16);
        return bits;
    }
    std::array<uint32_t, 4> run(const std::array<AluOp,4> &ops) {
        std::vector<uint32_t> alu;
        for (unsigned k = 0; k < 4; ++k)
            alu.insert(alu.end(), {alu_w0(253,0,253,1,true), alu_op2(ops[k].op,0,k) | ops[k].w1, f(ops[k].a), f(ops[k].b)});
        return render(std::move(alu));
    }
    // Compares exactly, including the sign of zero. Any NaN matches any NaN.
    void expect(const std::array<AluOp,4> &ops, std::array<float,4> want, const char *what) {
        const auto got = run(ops);
        for (unsigned k = 0; k < 4; ++k) {
            const float value = std::bit_cast<float>(got[k]);
            if (std::isnan(want[k]) ? std::isnan(value) : got[k] == f(want[k])) continue;
            std::fprintf(stderr,"%s op %02X(%g, %g): %g, expected %g\n",what,ops[k].op,ops[k].a,ops[k].b,value,want[k]);
            assert(false);
        }
    }
};

// PRED_SET* keep the predicate as the comparison but write 0.0 to the destination when it holds and 1.0 when it fails.
void predicate_destination() {
    AluRig rig;
    rig.expect({{{0x20,1.f,1.f},{0x21,2.f,1.f},{0x22,1.f,1.f},{0x23,1.f,2.f}}},{0.f,0.f,0.f,0.f},"PRED_SET true");
    rig.expect({{{0x20,1.f,2.f},{0x21,1.f,2.f},{0x22,0.f,1.f},{0x23,1.f,1.f}}},{1.f,1.f,1.f,1.f},"PRED_SET false");
    // The integer forms compare the operand bits and invert the destination the same way.
    rig.expect({{{0x42,1.f,1.f},{0x43,2.f,1.f},{0x44,1.f,1.f},{0x45,1.f,2.f}}},{0.f,0.f,0.f,0.f},"PRED_SET_INT true");
    rig.expect({{{0x42,1.f,2.f},{0x43,1.f,2.f},{0x44,0.f,1.f},{0x45,1.f,1.f}}},{1.f,1.f,1.f,1.f},"PRED_SET_INT false");

    rig.expect({{{0x1E,-1.f,1.f},{0x1E,1.f,-1.f},{0x1F,1.f,1.f},{0x1E,1.f,1.f}}},
               {0.f,1.f,0.f,1.f},"PRED_SET_UINT");
    rig.expect({{{0x24,0.f},{0x24,1.f},{0x25,3.f,2.f},{0x27,2.f}}},
               {1.f,0.f,1.f,2.f},"predicate stack");
    rig.expect({{{0x28,0.f,0.f},{0x29,0.f,1.f},{0x2a,2.f,-1.f},{0x2b,0.f,0.f}}},
               {0.f,0.f,3.f,1.f},"predicate push");
    rig.expect({{{0x4a,0.f,-0.f},{0x4b,0.f,-1.f},{0x4e,0.f,-1.f},{0x4f,1.f,1.f}}},
               {1.f,1.f,0.f,2.f},"integer predicate push");

    // The predicate is the comparison, not the destination: R0.y runs when it holds and R0.z when it fails.
    for (bool holds : {true,false}) {
        const auto used = rig.render({
            alu_w0(253,0,253,1,true), alu_op2(0x20,0,0) | (1u << 3), f(1.f), f(holds ? 1.f : 2.f),
            alu_w0(253,0,248,0,true) | (3u << 29), alu_op2(0x19,0,1), f(5.f), 0,
            alu_w0(253,0,248,0,true) | (2u << 29), alu_op2(0x19,0,2), f(7.f), 0,
        });
        assert(used[1] == f(holds ? 5.f : 0.f) && used[2] == f(holds ? 0.f : 7.f));
    }
}

// NOP leaves its destination unwritten.
void nop_destination() {
    AluRig rig;
    const auto got = rig.render({
        alu_w0(253,0,248,0,true), alu_op2(0x19,0,0), f(5.f), 0,
        alu_w0(248,0,248,0,true), alu_op2(0x1A,0,0),
    });
    assert(got[0] == f(5.f));
}

// MOVA rounds as floor(x + 0.5) and MOVA_FLOOR reads subnormals as zero. Both give -256 outside [-256, 255].
// MOVA_INT writes its source bits to the destination.
void mova_destination() {
    AluRig rig;
    const auto as_f = [](uint32_t bits) { return std::bit_cast<float>(bits); };
    const auto nan = std::numeric_limits<float>::quiet_NaN();
    auto got = rig.run({{{0x15,2.5f,0.f},{0x15,-3.5f,0.f},{0x15,as_f(0x3EFFFFFFu),0.f},{0x15,300.f,0.f}}});
    assert(got[0] == 3u && got[1] == 0xFFFFFFFDu && got[2] == 0u && got[3] == 0xFFFFFF00u);
    got = rig.run({{{0x16,-1e-40f,0.f},{0x16,-0.5f,0.f},{0x16,255.5f,0.f},{0x16,nan,0.f}}});
    assert(got[0] == 0u && got[1] == 0xFFFFFFFFu && got[2] == 255u && got[3] == 0xFFFFFF00u);
    const auto inf = std::numeric_limits<float>::infinity();
    got = rig.run({{{0x15,inf,0.f},{0x15,-inf,0.f},{0x15,nan,0.f},{0x16,-inf,0.f}}});
    for (uint32_t bits : got) assert(bits == 0xFFFFFF00u);
    got = rig.run({{{0x18,as_f(0x80000000u),0.f},{0x18,as_f(0x00001000u),0.f},{0x18,-0.f,0.f},{0x18,1.f,0.f}}});
    assert(got[0] == 0x80000000u && got[1] == 0x1000u && got[2] == 0x80000000u && got[3] == f(1.f));

    // AR from MOVA -3.5 is -3, so R[8 + AR] reads R5.
    got = rig.render({
        alu_w0(253,0,248,0,true), alu_op2(0x19,5,0), f(7.f), 0,
        alu_w0(253,0,248,0,true), alu_op2(0x15,0,0), f(-3.5f), 0,
        alu_w0(248,0,248,0,true), alu_op2(0x1A,0,0) & ~(1u << 4),
        alu_w0(8,0,248,0,true) | (1u << 9), alu_op2(0x19,0,1),
    });
    assert(got[1] == f(7.f));
}

// LSHL_INT, LSHR_INT and ASHR_INT use the low 5 bits of the shift count.
void shift_counts() {
    AluRig rig;
    const auto as_f = [](uint32_t bits) { return std::bit_cast<float>(bits); };
    const auto got = rig.run({{{0x72,as_f(0x80000003u),as_f(33u)},{0x71,as_f(0x80000000u),as_f(36u)},
                               {0x70,as_f(0x80000000u),as_f(0xFFFFFFFFu)},{0x71,as_f(0x12345678u),as_f(32u)}}});
    assert(got[0] == 6u && got[1] == 0x08000000u && got[2] == 0xFFFFFFFFu && got[3] == 0x12345678u);
}

// Source NEG and ABS change only the sign bit, also for subnormals and NaN payloads.
void source_modifiers() {
    AluRig rig;
    constexpr uint32_t neg = 1u << 12, abs = 1u;
    rig.constants = {0x00000001u, 0xFFC12345u, 0x7F812345u, 0x807FFFFFu};
    const uint32_t mods[4][2] = {{neg, 0}, {0, abs}, {neg, abs}, {neg, 0}};
    std::vector<uint32_t> alu;
    for (unsigned k = 0; k < 4; ++k)
        alu.insert(alu.end(), {alu_w0(256,k,248,0,k == 3) | mods[k][0], alu_op2(0x19,0,k) | mods[k][1]});
    const auto got = rig.render(std::move(alu));
    assert(got[0] == 0x80000001u && got[1] == 0x7FC12345u && got[2] == 0xFF812345u && got[3] == 0x007FFFFFu);
}

// Literals keep their bits, signaling NaNs included.
void literal_bits() {
    AluRig rig;
    const uint32_t in[4] = {0x7F800001u, 0xFF812345u, 0x7FA00000u, 0x00000001u};
    std::vector<uint32_t> alu;
    for (unsigned k = 0; k < 4; ++k)
        alu.insert(alu.end(), {alu_w0(253,k,248,0,k == 3) | (k == 2 ? 1u << 12 : 0u), alu_op2(0x19,0,k)});
    alu.insert(alu.end(), in, in + 4);
    const auto got = rig.render(std::move(alu));
    assert(got[0] == 0x7F800001u && got[1] == 0xFF812345u && got[2] == 0xFFA00000u && got[3] == 0x00000001u);
    rig.constants = {f(1),0xff800002u,0x7f800000u};
    const auto sum = rig.render({
        alu_w0(256,0,253,0,false), alu_op2(0,0,0),
        alu_w0(256,1,253,0,false), alu_op2(0,0,1),
        alu_w0(253,1,256,1,false) | (1u << 12), alu_op2(0,0,2),
        alu_w0(256,2,253,1,true), alu_op2(0,0,3),
        0x7fc12345u,0x7f800003u});
    for (auto bits : sum) assert(std::isnan(std::bit_cast<float>(bits)));
}

// CNDE, CNDGT and CNDGE read a subnormal condition as zero and pass the raw bits of the operand they choose.
void conditional_moves() {
    AluRig rig;
    rig.constants = {0x00000001u, 0x80000001u, 0x7F800001u, 0x7F800000u, 0x00000005u, 0x7F812345u};
    const auto cnd = [](uint32_t op, uint32_t cond, uint32_t ch) {
        const uint32_t w1 = (257u | (1u << 10)) | (op << 13) | (ch << 29);
        return std::array<uint32_t,2>{alu_w0(256,cond,257,0,ch == 3), w1};
    };
    const auto run = [&](std::array<std::array<uint32_t,2>,4> ops) {
        std::vector<uint32_t> alu;
        for (const auto &op : ops) alu.insert(alu.end(), op.begin(), op.end());
        return rig.render(std::move(alu));
    };
    constexpr uint32_t b = 0x00000005u, c = 0x7F812345u;
    auto got = run({cnd(0x18,0,0), cnd(0x19,0,1), cnd(0x1A,1,2), cnd(0x19,3,3)});
    assert(got[0] == b && got[1] == c && got[2] == b && got[3] == b);
    got = run({cnd(0x18,2,0), cnd(0x19,2,1), cnd(0x1A,2,2), cnd(0x1A,3,3)});
    assert(got[0] == c && got[1] == c && got[2] == c && got[3] == b);
}

// FRACT is x - floor(x) rounded, so it gives 1.0 for negative x down to -2^-25.
void fract_rounding() {
    AluRig rig;
    rig.constants = {0x80800000u, 0xB3000000u, 0xB3000001u, f(-0.25f)};
    // c + R0.x * 0 keeps the inputs per pixel.
    std::vector<uint32_t> alu;
    for (unsigned k = 0; k < 4; ++k) alu.insert(alu.end(), {alu_w0(0,0,248,0,k == 3), alu_op2(0x02,1,k)});
    for (unsigned k = 0; k < 4; ++k) alu.insert(alu.end(), {alu_w0(256,k,1,k,k == 3), alu_op2(0x00,1,k)});
    for (unsigned k = 0; k < 4; ++k) alu.insert(alu.end(), {alu_w0(1,k,248,0,k == 3), alu_op2(0x10,0,k)});
    const auto got = rig.render(std::move(alu));
    assert(got[0] == f(1.f) && got[1] == f(1.f) && got[2] == 0x3F7FFFFFu && got[3] == f(0.75f));
    rig.constants = {0xb3800001u,0xbe800001u,0xbf000000u,0x80000000u};
    alu.clear();
    for (unsigned k = 0; k < 4; ++k) alu.insert(alu.end(), {alu_w0(256,k,248,0,k == 3), alu_op2(0x10,0,k)});
    const auto rounded = rig.render(std::move(alu));
    assert(rounded[0] == f(1.f - 0x1.000002p-24f) && rounded[1] == f(1.f - 0x1.000002p-2f));
    assert(rounded[2] == f(0.5f) && rounded[3] == 0);
}

// SIN and COS reduce their turns exactly, give exact 0.0 and +-1.0 on quarter turns and +0.0 and 1.0 from
// 256 turns on. The reduction itself is checked in gx2_shader_abi_test.
void sin_cos_range() {
    AluRig rig;
    // x + 0.5 rounds for these, which moved the old fract(x + 0.5) - 0.5 reduction by half an ulp. That error is
    // within the 2^-11 Vulkan allows for Sin and Cos.
    const float turns[2] = {std::bit_cast<float>(0x427E0001u), std::bit_cast<float>(0x41FE0001u)};
    rig.constants = {f(turns[0]), f(turns[1]), f(256.f), f(-1.e6f)};
    std::vector<uint32_t> alu;
    for (unsigned k = 0; k < 4; ++k) alu.insert(alu.end(), {alu_w0(256,k,248,0,k == 3), alu_op2(k % 2 ? 0x6F : 0x6E,0,k)});
    const auto got = rig.render(std::move(alu));
    const double pi = 3.14159265358979323846;
    assert(std::fabs(std::bit_cast<float>(got[0]) - std::sin(2 * pi * turns[0])) < 0x1p-11);
    assert(std::fabs(std::bit_cast<float>(got[1]) - std::cos(2 * pi * turns[1])) < 0x1p-11);
    assert(got[2] == 0u && got[3] == f(1.f));

    // 0.5 turns scale to 3.14159274, past pi, where sin gives -8.7e-8 and the console +0.0.
    rig.constants = {f(0.5f), f(-0.5f), f(0.25f), f(-0.75f), f(200.75f), f(0.25f), f(0.5f), f(-0.75f)};
    const auto run = [&](std::array<uint32_t, 4> ops, unsigned first) {
        std::vector<uint32_t> quarter;
        for (unsigned k = 0; k < 4; ++k)
            quarter.insert(quarter.end(), {alu_w0(256 + (first + k) / 4,(first + k) % 4,248,0,k == 3), alu_op2(ops[k],0,k)});
        return rig.render(std::move(quarter));
    };
    auto quarters = run({0x6E,0x6E,0x6E,0x6E}, 0);
    assert(quarters[0] == 0u && quarters[1] == 0u && quarters[2] == f(1.f) && quarters[3] == f(1.f));
    quarters = run({0x6E,0x6F,0x6F,0x6F}, 4);
    assert(quarters[0] == f(-1.f) && quarters[1] == 0u && quarters[2] == f(-1.f) && quarters[3] == 0u);
    rig.constants = {0x337fffffu,0xb37fffffu,0x33800000u,0x80000001u};
    const auto tiny = run({0x6E,0x6E,0x6E,0x6E}, 0);
    assert(tiny[0] == 0 && tiny[1] == 0 && tiny[2] != 0 && tiny[3] == 0x80000000u);
    rig.constants = {f(1.f),f(-2.f),f(255.75f),f(256.25f)};
    const auto whole = run({0x6E,0x6E,0x6E,0x6E}, 0);
    assert((whole == std::array<uint32_t,4>{0,0,f(-1.f),0}));
}

// Unary float ops read subnormals as signed zeros, pass NaN inputs unchanged and give 0xFFC00000 for invalid inputs.
// Rounding a negative value to zero gives -0.0.
void unary_special_inputs() {
    AluRig rig;
    rig.constants = {0xC0800000u, 0x7F812345u, 0x80000001u, 0x00000001u, 0x7F800000u, 0x80000000u, 0x80000001u, 0xFF800000u,
                     0xBF000000u, 0xBE99999Au};
    const auto run = [&](std::array<std::pair<uint32_t,uint32_t>,4> ops) {
        std::vector<uint32_t> alu;
        for (unsigned k = 0; k < 4; ++k)
            alu.insert(alu.end(), {alu_w0(256 + ops[k].second / 4,ops[k].second % 4,248,0,k == 3), alu_op2(ops[k].first,0,k)});
        return rig.render(std::move(alu));
    };
    // SQRT(-4), LOG_IEEE(NaN), FRACT(-subnormal), RECIP_IEEE(+subnormal).
    auto got = run({{{0x6A,0},{0x63,1},{0x10,2},{0x66,3}}});
    assert(got[0] == 0xFFC00000u && got[1] == 0x7F812345u && got[2] == 0u && got[3] == 0x7F800000u);
    // SIN(+inf), RECIPSQRT_CLAMPED(-0), FLOOR(-subnormal), LOG_CLAMPED(-inf).
    got = run({{{0x6E,4},{0x67,5},{0x14,6},{0x62,7}}});
    assert(got[0] == 0xFFC00000u && got[1] == 0xFF7FFFFFu && got[2] == 0x80000000u && got[3] == 0xFFC00000u);
    // TRUNC(-0.5), CEIL(-0.5), RNDNE(-0.3), TRUNC(-0.3).
    for (uint32_t bits : run({{{0x11,8},{0x12,8},{0x13,9},{0x11,9}}})) assert(bits == 0x80000000u);
}

// INT_TO_FLT and UINT_TO_FLT round to nearest even: 2^24 + 3 gives 2^24 + 4, where truncation gives 2^24 + 2.
void int_to_float_rounding() {
    AluRig rig;
    rig.constants = {0x01000003u, 0xFEFFFFFDu, 0x80000000u, 0xFFFFFFFFu};
    std::vector<uint32_t> alu;
    for (unsigned k = 0; k < 4; ++k) alu.insert(alu.end(), {alu_w0(256,k,248,0,k == 3), alu_op2(k == 3 ? 0x6D : 0x6C,0,k)});
    const auto got = rig.render(std::move(alu));
    assert(got[0] == f(16777220.f) && got[1] == f(-16777220.f) && got[2] == f(-2147483648.f) && got[3] == f(4294967296.f));
}

// MUL, MULADD and DOT4 take a product as +0.0 when either operand is zero or subnormal, even times infinity or NaN.
void zero_operand_products() {
    AluRig rig;
    constexpr std::array<uint32_t,14> values{
        0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x007FFFFFu, 0x807FFFFFu, 0x00800000u,
        0x3F800000u, 0xC0000000u, 0x7F7FFFFFu, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7F812345u};
    const auto product = [](uint32_t a, uint32_t b) {
        return !(a & 0x7F800000u) || !(b & 0x7F800000u) ? 0.f : std::bit_cast<float>(a)*std::bit_cast<float>(b);
    };
    const auto check = [](const char *op, uint32_t a, uint32_t b, uint32_t got, float want) {
        if (std::isnan(want) ? std::isnan(std::bit_cast<float>(got)) : got == f(want)) return;
        std::fprintf(stderr,"%s %08X * %08X: %08X, expected %08X\n",op,a,b,got,f(want));
        assert(false);
    };
    for (uint32_t b : values) {
        for (size_t first = 0; first < values.size(); first += 4) {
            for (unsigned k = 0; k < 4; ++k) {
                rig.constants[k] = values[(first+k) % values.size()];
                rig.constants[4+k] = b;
                rig.constants[8+k] = f(3.f);
            }
            // The second pass multiplies all four lanes by one register component.
            for (bool shared : {false,true}) {
                std::vector<uint32_t> mul, muladd;
                for (unsigned k = 0; k < 4; ++k) {
                    const auto w0 = alu_w0(256,k,257,shared ? 0 : k,k == 3);
                    mul.insert(mul.end(),{w0,alu_op2(0x01,0,k)});
                    muladd.insert(muladd.end(),{w0,258u | (k << 10) | (0x10u << 13) | (k << 29)});
                }
                const auto products = rig.render(std::move(mul)), sums = rig.render(std::move(muladd));
                for (unsigned k = 0; k < 4; ++k) {
                    const auto a = rig.constants[k];
                    check("MUL",a,b,products[k],product(a,b));
                    check("MULADD",a,b,sums[k],product(a,b)+3.f);
                }
            }
        }
        for (uint32_t a : values) {
            rig.constants = {a,f(1.f),f(1.f),f(1.f),b,f(1.f),f(2.f),0};
            std::vector<uint32_t> dot;
            for (unsigned k = 0; k < 4; ++k) dot.insert(dot.end(),{alu_w0(256,k,257,k,k == 3),alu_op2(0x50,0,k)});
            for (uint32_t bits : rig.render(std::move(dot))) check("DOT4",a,b,bits,product(a,b)+3.f);
        }
    }
}

// A MUL or MUL_IEEE result is rounded before a later ADD reads it, so no driver may fuse them. The console gives
// 0x29800000 here, where a fused multiply-add gives 0x298B7748.
void unfused_products() {
    AluRig rig;
    rig.constants = {0x37CE93C1u, 0x3CD4D64Fu, 0xB52BBF4Au};
    constexpr uint32_t pv = 254;
    const auto got = rig.render({alu_w0(256,0,256,1,false), alu_op2(0x02,0,0), alu_w0(256,0,256,1,true), alu_op2(0x01,0,1),
                                 alu_w0(pv,0,256,2,false), alu_op2(0x00,0,2), alu_w0(pv,1,256,2,true), alu_op2(0x00,0,3)});
    assert(got[2] == 0x29800000u && got[3] == 0x29800000u);
}

// MULADD truncates the product to 26 bits and the exact sum toward zero, then rounds. DOT4 adds its products
// from w to x the same way. Console results that neither a fused nor an unfused multiply-add gives; the
// product does not overflow, so -2 * FLT_MAX + infinity is infinity. Needs RECOMP_LATTE_EXACT_MULADD=1.
void muladd_dot_rounding() {
    assert(gx2::vk::exact_multiply_add());
    AluRig rig;
    rig.constants = {0xC27732FDu, 0xBE6A47B1u, 0xC0000000u, 0x49CC1809u, 0x42714D4Eu, 0xC417E263u, 0x7F7FFFFFu,
                     0x3C5084EDu, 0x456901A6u, 0xC30AFF76u, 0x7F800000u, 0xC6A63D80u};
    const uint32_t ops[4] = {0x10, 0x14, 0x10, 0x11};
    std::vector<uint32_t> alu;
    for (uint32_t k = 0; k < 4; ++k)
        alu.insert(alu.end(), {alu_w0(256, k, 257, k, k == 3), 258u | (k << 10) | (ops[k] << 13) | (k << 29)});
    auto got = rig.render(std::move(alu));
    assert(got[0] == 0x38800000u && got[1] == 0x37A00000u && got[2] == 0x7F800000u && got[3] == 0x3B000000u);

    const auto dot = [&](uint32_t op, std::array<uint32_t, 8> vectors) {
        std::copy(vectors.begin(), vectors.end(), rig.constants.begin());
        std::vector<uint32_t> words;
        for (uint32_t k = 0; k < 4; ++k) words.insert(words.end(), {alu_w0(256, k, 257, k, k == 3), alu_op2(op, 0, k)});
        return rig.render(std::move(words));
    };
    // (1, 2, -3, 2^126) . (4, -1, 0.25, 1): the -0.75 and -2 each borrow below 2^126 before the 4 comes in.
    for (uint32_t bits : dot(0x50, {f(1.f), f(2.f), f(-3.f), 0x7E800000u, f(4.f), f(-1.f), f(0.25f), f(1.f)}))
        assert(bits == 0x7E7FFFFFu);
    for (uint32_t bits : dot(0x51, {f(1.f), f(2.f), 0x3EAAAAABu, f(0.5f), f(4.f), f(-1.f), f(0.25f), f(1.f)}))
        assert(bits == 0x40255556u);
}

void integer_reciprocals() {
    AluRig rig;
    auto run = [&](unsigned op, std::array<uint32_t,4> inputs) {
        std::copy(inputs.begin(),inputs.end(),rig.constants.begin());
        std::vector<uint32_t> alu;
        for (unsigned k = 0; k < 4; ++k)
            alu.insert(alu.end(),{alu_w0(256,k,248,0,true),alu_op2(op,0,k)});
        return rig.render(std::move(alu));
    };
    assert((run(0x77,{0,1,~0u,~1u}) == std::array<uint32_t,4>{0x7fffffff,0x7fffffff,0x80000000,0xc0000000}));
    assert((run(0x78,{0,1,2,~0u}) == std::array<uint32_t,4>{~0u,~0u,0x80000000,1}));
}

void max4_reduction() {
    AluRig rig;
    auto run = [&](unsigned width, std::array<uint32_t,4> inputs, unsigned twice = 4) {
        std::copy(inputs.begin(),inputs.end(),rig.constants.begin());
        std::vector<uint32_t> alu;
        for (unsigned k = 0; k < width; ++k)
            alu.insert(alu.end(),{alu_w0(256,k,248,0,k+1 == width),alu_op2(0x53,0,k) | (k == twice ? 32u : 0u)});
        return rig.render(std::move(alu));
    };
    const auto pair = run(2,{1,0x80000000,0,0});
    assert(pair[0] == 1 && pair[1] == 0x80000000);
    assert(run(2,{f(1),f(3),0,0},1)[1] == f(6));
    const std::array<uint32_t,4> inputs = {f(2),0x7fc01234,f(-3),f(1)};
    assert(run(1,inputs)[0] == f(2));
    assert(run(3,inputs,0)[2] == f(4));
    for (auto value : run(4,inputs,2)) assert(value == f(2));
    for (auto value : run(4,{f(2),f(3),f(-1),f(1)},0)) assert(value == f(6));
}

void scaled_muladd_ieee() {
    AluRig rig;
    rig.constants = {f(2),f(-3),f(4),f(5), f(3),f(1),f(0),f(2), f(1),f(2),f(3),f(-4)};
    for (auto [op,scale] : {std::pair{0x15u,2.f}, {0x16u,4.f}, {0x17u,0.5f}}) {
        std::vector<uint32_t> alu;
        for (uint32_t k = 0; k < 4; ++k)
            alu.insert(alu.end(),{alu_w0(256,k,257,k,k == 3),258u | (k << 10) | (op << 13) | (k << 29)});
        const auto out = rig.render(std::move(alu));
        assert((out == std::array<uint32_t,4>{f(7*scale),f(-scale),f(3*scale),f(6*scale)}));
    }
}

void multiply_lit() {
    AluRig rig;
    auto run = [&](uint32_t op, std::array<uint32_t,12> constants) {
        std::copy(constants.begin(),constants.end(),rig.constants.begin());
        std::vector<uint32_t> alu;
        for (uint32_t k = 0; k < 4; ++k)
            alu.insert(alu.end(),{alu_w0(256,k,257,k,k == 3),258u | (k << 10) | (op << 13) | (k << 29)});
        return rig.render(std::move(alu));
    };
    const auto out = run(0x0c,{f(2),f(1),0x7fc01234,f(4), f(3),0xff800000,f(1),f(1), f(1),f(1),f(1),1});
    assert((out == std::array<uint32_t,4>{f(6),0xff7fffff,0x7fc01234,0xff7fffff}));
    for (uint32_t op = 0x0d; op <= 0x0f; ++op) {
        const float scale = op == 0x0d ? 2.f : op == 0x0e ? 4.f : 0.5f;
        auto v = run(op,{f(3),0,1,f(2), f(2),0x7f800000,f(1),f(2), f(1),f(1),f(1),f(-1)});
        assert(v[0] == f(6*scale) && !v[1] && !v[2] && v[3] == (op == 0x0f ? 0xfeffffff : 0xff800000));
    }
}

// DOT4 gives every lane slot x's OMOD and CLAMP, and ignores the other slots'.
void dot4_output_modifiers() {
    AluRig rig;
    rig.constants = {f(1.f), f(2.f), f(-3.f), f(0.5f), f(4.f), f(-1.f), f(0.25f), f(1.f)};
    const auto dot = [&](std::array<uint32_t, 4> modifiers) {
        std::vector<uint32_t> words;
        for (uint32_t k = 0; k < 4; ++k)
            words.insert(words.end(), {alu_w0(256, k, 257, k, k == 3), alu_op2(0x50, 0, k) | modifiers[k]});
        return rig.render(std::move(words));
    };
    constexpr uint32_t times_two = 1u << 5, half = 3u << 5, clamp = 1u << 31;
    for (uint32_t bits : dot({0, times_two, clamp, half})) assert(bits == f(1.75f));
    for (uint32_t bits : dot({times_two, 0, 0, half})) assert(bits == f(3.5f));
    for (uint32_t bits : dot({clamp, times_two, 0, 0})) assert(bits == f(1.f));
    // The middle terms cancel before X is added, preserving its low bit.
    rig.constants = {f(0x1.000002p0f),f(1.f),f(-1.f),0,f(1.f),f(1.f),f(1.f),f(1.f)};
    for (uint32_t bits : dot({})) assert(bits == f(0x1.000002p0f));
}

// OMOD gives +0.0 for zero and subnormal results and keeps NaN bits. Halving flushes results below FLT_MIN
// before rounding, so 0x00FFFFFF / 2 is 0.0 and not FLT_MIN.
void output_modifiers() {
    AluRig rig;
    constexpr uint32_t times_two = 1u << 5, times_four = 2u << 5, half = 3u << 5;
    rig.expect({{{0x02,0.f,-0.f,times_two},{0x02,3.f,0.5f,half},{0x19,1.5f,0.f,times_four},{0x19,-0.f,0.f,half}}},
               {0.f,0.75f,6.f,0.f},"OMOD");
    rig.constants = {0x00000001u, 0x00FFFFFFu, 0x80800000u, 0x7F812345u};
    const uint32_t modes[4] = {times_two, half, half, times_four};
    std::vector<uint32_t> alu;
    for (unsigned k = 0; k < 4; ++k) alu.insert(alu.end(), {alu_w0(256,k,248,0,k == 3), alu_op2(0x19,0,k) | modes[k]});
    const auto got = rig.render(std::move(alu));
    assert(got[0] == 0u && got[1] == 0u && got[2] == 0x80000000u && got[3] == 0x7F812345u);
}

// OMOD and CLAMP leave integer results unchanged.
void integer_modifiers() {
    AluRig rig;
    const auto as_f = [](uint32_t bits) { return std::bit_cast<float>(bits); };
    constexpr uint32_t clamp = 1u << 31, times_two = 1u << 5, half = 3u << 5;
    const auto got = rig.run({{{0x34,as_f(1u),as_f(2u),times_two},{0x34,as_f(0xFFFFFFFFu),as_f(0u),clamp},
                               {0x0D,2.f,1.f,clamp},{0x0D,2.f,1.f,half}}});
    assert(got[0] == 3u && got[1] == 0xFFFFFFFFu && got[2] == 0xFFFFFFFFu && got[3] == 0xFFFFFFFFu);
}

// RECIP_FF and RECIPSQRT_FF return +-0.0 for +-0.0 and subnormal inputs, where the IEEE forms return infinity.
void reciprocal_ff() {
    AluRig rig;
    constexpr float tiny = 1e-40f;
    rig.expect({{{0x65,0.f,0.f},{0x65,-0.f,0.f},{0x65,tiny,0.f},{0x65,-tiny,0.f}}},{0.f,-0.f,0.f,-0.f},"RECIP_FF zero");
    rig.expect({{{0x68,0.f,0.f},{0x68,-0.f,0.f},{0x68,tiny,0.f},{0x68,-tiny,0.f}}},{0.f,-0.f,0.f,-0.f},"RECIPSQRT_FF zero");
    // Vulkan leaves division by zero and inversesqrt of x <= 0 undefined, so other inputs stay in range.
    rig.expect({{{0x65,4.f,0.f},{0x65,-0.5f,0.f},{0x68,4.f,0.f},{0x68,0.25f,0.f}}},{0.25f,-2.f,0.5f,2.f},"FF");
    rig.expect({{{0x66,-0.5f,0.f},{0x66,2.f,0.f},{0x69,0.25f,0.f},{0x69,4.f,0.f}}},{-2.f,0.5f,2.f,0.5f},"IEEE");
}

// MAX and MIN return src1 when an operand is NaN, so MAX(2, NaN) is NaN. MAX_DX10 and MIN_DX10 return the other operand.
void minmax_nan() {
    AluRig rig;
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    rig.expect({{{0x03,2.f,nan},{0x04,2.f,nan},{0x03,nan,2.f},{0x04,nan,2.f}}},{nan,nan,2.f,2.f},"MAX/MIN NaN");
    rig.expect({{{0x05,2.f,nan},{0x06,2.f,nan},{0x05,nan,2.f},{0x06,nan,2.f}}},{2.f,2.f,2.f,2.f},"MAX_DX10/MIN_DX10 NaN");
    rig.expect({{{0x05,nan,nan},{0x06,nan,nan},{0x03,nan,nan},{0x04,nan,nan}}},{nan,nan,nan,nan},"MAX/MIN both NaN");
    rig.expect({{{0x03,1.f,3.f},{0x04,1.f,3.f},{0x05,-2.f,-1.f},{0x06,-2.f,-1.f}}},{3.f,1.f,-1.f,-2.f},"MAX/MIN");

    // Subnormals compare as zero but keep their bits. DX9 orders -0.0 equal to +0.0, DX10 below it.
    rig.constants = {0x80000000u, 0x00000000u, 0x00521897u, 0x7FC00001u, 0x00000001u, 0x80000001u, 0x3544D332u, 0x7FC00002u};
    const auto run = [&](std::array<uint32_t, 4> ops) {
        std::vector<uint32_t> alu;
        for (unsigned k = 0; k < 4; ++k) alu.insert(alu.end(), {alu_w0(256, k, 257, k, k == 3), alu_op2(ops[k],0,k)});
        return rig.render(std::move(alu));
    };
    auto got = run({0x05,0x06,0x06,0x05});
    assert(got[0] == 0x00000001u && got[1] == 0x80000001u && got[2] == 0x00521897u && got[3] == 0x7FC00001u);
    got = run({0x03,0x04,0x04,0x03});
    assert(got[0] == 0x80000000u && got[1] == 0x80000001u && got[2] == 0x00521897u && got[3] == 0x7FC00002u);
    // Both NaN: MIN_DX10 returns src0 and MIN src1, with their payloads.
    assert(run({0x06,0x06,0x06,0x06})[3] == 0x7FC00001u);
    assert(run({0x04,0x04,0x04,0x04})[3] == 0x7FC00002u);
}

// The output CLAMP bit gives 0.0 for NaN and +0.0 for -0.0, after the output modifier.
void output_clamp() {
    AluRig rig;
    constexpr float nan = std::numeric_limits<float>::quiet_NaN();
    constexpr uint32_t clamp = 1u << 31, times_two = 1u << 5;
    rig.expect({{{0x19,nan,0.f,clamp},{0x19,-0.f,0.f,clamp},{0x19,2.f,0.f,clamp},{0x19,0.75f,0.f,clamp | times_two}}},
               {0.f,0.f,1.f,1.f},"MOV clamp");
    rig.expect({{{0x19,-3.f,0.f,clamp},{0x19,0.25f,0.f,clamp},{0x19,0.25f,0.f,clamp | times_two},{0x19,-nan,0.f,clamp}}},
               {0.f,0.25f,0.5f,0.f},"MOV clamp");
    // Positive subnormals stay, from constants the driver cannot fold.
    rig.constants = {0x00000001u, 0x007FFFFFu, 0x7F812345u, 0x80000001u};
    std::vector<uint32_t> alu;
    for (unsigned k = 0; k < 4; ++k) alu.insert(alu.end(), {alu_w0(256,k,248,0,k == 3), alu_op2(0x19,0,k) | clamp});
    const auto got = rig.render(std::move(alu));
    assert(got[0] == 0x00000001u && got[1] == 0x007FFFFFu && got[2] == 0u && got[3] == 0u);
    // DOT4_IEEE spreads one result over four lanes, CUBE gives NaN in all of its parts.
    for (bool one : {false,true}) {
        std::vector<uint32_t> dot, cube;
        for (unsigned k = 0; k < 4; ++k) {
            dot.insert(dot.end(), {alu_w0(253,0,253,1,k == 3), alu_op2(0x51,0,k) | (one ? 0u : clamp)});
            cube.insert(cube.end(), {alu_w0(253,0,253,0,k == 3), alu_op2(0x52,0,k) | (one ? 0u : clamp)});
        }
        dot.insert(dot.end(), {f(nan),f(1.f)});
        cube.insert(cube.end(), {f(one ? -nan : nan),0});
        const auto dotted = rig.render(std::move(dot)), cubed = rig.render(std::move(cube));
        assert(cubed[3] == 0u);
        for (unsigned k = 0; k < 4; ++k) {
            assert(std::isnan(std::bit_cast<float>(dotted[k])) == one);
            assert(k == 3 || std::isnan(std::bit_cast<float>(cubed[k])) == one);
            assert(one || (dotted[k] == 0u && (k == 3 || cubed[k] == 0u)));
        }
    }
}

// GET_GRADIENTS_H and GET_GRADIENTS_V take coarse derivatives, one per 2x2 quad: the fine derivative at its
// top-left pixel. Of x * y at pixel centers that is y + 0.5 across and x + 0.5 down from the quad origin (x, y).
void coarse_gradients() {
    AluRig rig;
    rig.regs.ps[2] = (1u << 8) | (1u << 10); // R1 = gl_FragCoord
    for (uint32_t op : {0x07u,0x08u}) {
        // R2.x = x * y, so a per-pixel derivative would differ across the rows or columns of a quad.
        const auto pixels = rig.draw({
            3, (8u << 26), 4, 1u << 23, 0, export_rgba,
            alu_w0(1,0,1,1,true), alu_op2(0x02,2,0),
            op | (2u << 16), (0x688u << 9) | (0xfu << 28), (4u << 23) | (4u << 26) | (4u << 29), 0,
        });
        auto value = [&](unsigned x, unsigned y) { float v; std::memcpy(&v,pixels.data() + (y*32 + x)*16,4); return v; };
        for (unsigned y = 0; y < 32; y += 2) {
            for (unsigned x = 0; x < 32; x += 2) {
                const float want = (op == 0x07u ? y : x) + 0.5f;
                for (unsigned k = 0; k < 4; ++k) {
                    if (value(x + (k & 1),y + (k >> 1)) == want) continue;
                    std::fprintf(stderr,"GET_GRADIENTS %02X quad %u,%u: pixel %u reads %g, expected %g\n",
                                 op,x,y,k,value(x + (k & 1),y + (k >> 1)),want);
                    assert(false);
                }
            }
        }
    }
}

// GET_LOD returns (computed, clamped, computed, clamped).
void get_lod() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.surface = fixture_surface(0x20000,0x1a);
    tex.surface.mip_levels = 2;
    gx2::calc_surface(tex.surface);
    tex.surface.mipmaps = tex.surface.image + tex.surface.image_size;
    tex.view_num_mips = 2;
    tex.view_num_slices = 1;
    rig.state.pixel_texture_set[0] = true;
    // Sampler 1 has a point mip filter and a maximum LOD of one.
    rig.state.pixel_samplers[1][0] = 1u << 17;
    rig.state.pixel_samplers[1][1] = 64u << 10;
    rig.regs.ps[2] = (1u << 8) | (1u << 10); // R1 = gl_FragCoord
    // R2.xy = R1.xy / 8 steps four texels of the 32x32 level per pixel, which is LOD 2.
    const auto pixels = rig.draw({
        3, (8u << 26) | (2u << 18), 6, 1u << 23, 0, export_rgba,
        alu_w0(1,0,253,0,false), alu_op2(0x01,2,0), alu_w0(1,1,253,0,true), alu_op2(0x01,2,1), f(1/8.f), 0,
        0x06 | (2u << 16), (0x688u << 9) | (0xfu << 28), (1u << 15) | (0u << 20) | (1u << 23) | (4u << 26) | (4u << 29), 0,
    });
    expect_f32(pixels,{2.f,1.f,2.f,1.f},0.05f,"GET_LOD");
    // Equal slopes along one axis contribute half a level. Apply the instruction
    // and sampler biases before the nearest-level clamp.
    rig.state.pixel_samplers[1][1] = (64u << 10) | (8u << 20);
    const auto diagonal = rig.draw({
        3, (8u << 26) | (2u << 18), 6, 1u << 23, 0, export_rgba,
        alu_w0(1,0,253,0,false), alu_op2(0x01,2,0), alu_w0(1,0,253,0,true), alu_op2(0x01,2,1), f(1/32.f), 0,
        0x06 | (2u << 16), (0x688u << 9) | (1u << 21) | (0xfu << 28),
        (1u << 15) | (1u << 23) | (4u << 26) | (4u << 29), 0,
    });
    expect_f32(diagonal,{0.6875f,1.f,0.6875f,1.f},0.f,"GET_LOD diagonal");
    // Three equal gradients add 32 and 16 steps of 1/64 to the major axis.
    tex.surface = fixture_surface(0x60000);
    tex.surface.dim = 2;
    tex.surface.depth = 32;
    gx2::calc_surface(tex.surface);
    tex.view_num_mips = 1;
    rig.state.pixel_samplers[1][1] = 64u << 10;
    const auto volume = rig.draw({
        3, (8u << 26) | (1u << 18), 5, 1u << 23, 0, export_rgba,
        alu_w0(1,0,253,0,true), alu_op2(0x01,2,0), f(1/32.f), 0,
        0x06 | (2u << 16), (0x688u << 9) | (0xfu << 28), (1u << 15) | (4u << 29), 0,
    });
    expect_f32(volume,{0.75f,0.f,0.75f,0.f},0.f,"GET_LOD volume");
}

// R1.xy = (u, v), then TEX op R0 = tex0(R1.xyzw) with sampler 0. Selects 4 and 5 read 0.0 and 1.0.
std::vector<uint32_t> tex_at(uint32_t op, float u, float v, uint32_t w2 = 0, unsigned z = 4, unsigned w = 4) {
    return {
        3, (8u << 26) | (2u << 18), 6, 1u << 23, 0, export_rgba,
        alu_w0(253,0,248,0,false), alu_op2(0x19,1,0), alu_w0(253,1,248,0,true), alu_op2(0x19,1,1), f(u), f(v),
        op | (1u << 16), (0x688u << 9) | (0xfu << 28), w2 | (1u << 23) | (z << 26) | (w << 29), 0,
    };
}

// A cube, and one cube of an array, must sample the same bits whether the shader sees a cube or a cube array.
void cube_view_types() {
    auto &enabled = display::open_vulkan().device.enabled;
    if (!enabled.imageCubeArray) return;
    struct Scan { float scale_y, face_scale, face; };
    enum { Plain, Array, Layer };
    const auto draw_all = [&](int kind) {
        enabled.imageCubeArray = kind != Plain;
        AluRig rig;
        auto &tex = rig.state.pixel_textures[0];
        tex.component_map = 0x00010203;
        rig.state.pixel_texture_set[0] = true;
        rig.regs.ps[2] = (1u << 8) | (1u << 10); // R1 = gl_FragCoord
        std::vector<std::vector<uint8_t>> results;
        auto &rejected = latte::feature_stats().features;
        for (unsigned format : {0x1au,0x823u,0x11au,0x80eu}) {
            tex.surface = fixture_surface(0x10000,format);
            const unsigned side = format == 0x823 ? 8 : 16;
            tex.surface.dim = 3;
            tex.surface.width = tex.surface.height = side;
            tex.surface.depth = tex.view_num_slices = kind == Layer ? 12 : 6;
            tex.surface.mip_levels = tex.view_num_mips = 3;
            gx2::calc_surface(tex.surface);
            tex.surface.mipmaps = 0x10000+((tex.surface.image_size+0xfffu) & ~0xfffu);
            assert(tex.surface.mipmaps+tex.surface.mipmap_size <= 0x40000);
            const unsigned texel = format == 0x823 ? 16 : 4;
            for (unsigned level = 0; level < 3; ++level) {
                for (unsigned face = 0; face < tex.surface.depth; ++face) {
                    std::vector<uint8_t> data(size_t(texel)*(side>>level)*(side>>level));
                    uint32_t seed = level*97 + face%6*31 + (kind == Layer && face < 6 ? 5000 : 1);
                    for (size_t i = 0; i < data.size(); i += 4) {
                        seed = seed*1664525u + 1013904223u;
                        const uint32_t value = format == 0x1a || format == 0x11a ? seed : f(float(seed >> 8)*0x1p-24f);
                        std::memcpy(data.data()+i,&value,4);
                    }
                    gx2::write_level(tex.surface,level,face,data);
                }
            }
            rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
            rig.resources.invalidate(tex.surface.mipmaps,tex.surface.mipmap_size);
            const bool depth = format == 0x80e, integer = format == 0x11a;
            const std::vector<unsigned> ops = depth ? std::vector<unsigned>{0x18,0x1b}
                : integer ? std::vector<unsigned>{0x03,0x04,0x13}
                : std::vector<unsigned>{0x03,0x04,0x06,0x0f,0x10,0x11,0x12,0x13,0x14};
            for (unsigned op : ops) for (unsigned filter = 0; filter < 5; ++filter) {
                if ((integer || op == 0x03 || op == 0x04) && filter) continue;
                // Point, trilinear with a biased and limited LOD, mirror, border and anisotropic sampling.
                static constexpr std::array<std::array<uint32_t,2>,5> samplers{{
                    {2u | (2u << 3), 1023u << 10},
                    {2u | (2u << 3) | (1u << 9) | (1u << 12) | (2u << 17), 16u | (160u << 10) | (24u << 20)},
                    {1u | (1u << 3) | (1u << 9) | (1u << 12) | (1u << 17), 1023u << 10},
                    {6u | (6u << 3) | (1u << 9) | (1u << 12) | (2u << 22), 1023u << 10},
                    {2u | (2u << 3) | (1u << 9) | (1u << 12) | (2u << 17) | (2u << 19), 1023u << 10}}};
                rig.state.pixel_samplers[0][0] = samplers[filter][0] | (depth ? 3u << 26 : 0u);
                rig.state.pixel_samplers[0][1] = samplers[filter][1];
                // One face past its edges, a face change inside quads, and steep gradients.
                for (const auto scan : {Scan{1.3f/32,0,2}, Scan{1.f/32,7.f/32,-0.5f}, Scan{0.37f,0.41f,0}}) {
                    const bool load = op == 0x03 || op == 0x04;
                    const float k = load ? 16 : 1;
                    rig.constants = {f(1.3f/32*k),f(scan.scale_y*k),f(scan.face_scale),f(4.f/32),
                                     f(load ? 0 : 0.85f),f(load ? 0 : 0.85f),f(scan.face),f(-0.5f)};
                    std::vector<uint32_t> words{3,(8u << 26) | ((load ? 11u : 7u) << 18),load ? 16u : 12u,(1u << 23) | (1u << 10),0,export_rgba};
                    for (unsigned c = 0; c < 4; ++c)
                        words.insert(words.end(),{alu_w0(1,c == 1 || c == 2,256,c,c == 3),alu_op2(0x01,2,c)});
                    for (unsigned c = 0; c < 4; ++c)
                        words.insert(words.end(),{alu_w0(2,c,257,c,c == 3),alu_op2(0x00,2,c)});
                    // LD and the size query take integers. FLT_TO_INT runs in the t slot, one per group.
                    if (load) for (unsigned c = 0; c < 4; ++c)
                        words.insert(words.end(),{alu_w0(2,c,248,0,true),alu_op2(0x6b,2,c)});
                    while (words.size() < (load ? 32u : 24u)) words.push_back(0);
                    words.insert(words.end(),{0x0eu | (2u << 16),0,(kind == Layer ? 5u : 4u) << 20,0});
                    words.insert(words.end(),{op | (2u << 16),(0x688u << 9) | (0xfu << 28),
                                              (0u << 20) | (1u << 23) | (2u << 26) | (3u << 29),0});
                    std::map<std::pair<std::string,uint32_t>,uint64_t> before;
                    for (const auto &[key,count] : rejected) before[{key.first,key.second}] = count;
                    auto pixels = rig.draw(words);
                    bool supported = true;
                    for (const auto &[key,count] : rejected) {
                        const bool more = count != before[{key.first,key.second}];
                        if (more && op != 0x14) std::fprintf(stderr,"format %x op %x: %s\n",format,op,key.first.c_str());
                        supported &= !more;
                    }
                    assert(supported == (op != 0x14)); // Both reject user gradients on a cube.
                    // LD takes the face of the whole array, so the cube index does not reach it.
                    if (kind == Layer && op == 0x03) pixels.clear();
                    if (supported) results.push_back(std::move(pixels));
                }
            }
        }
        enabled.imageCubeArray = true;
        return results;
    };
    const auto plain = draw_all(Plain);
    std::set<std::vector<uint8_t>> distinct(plain.begin(),plain.end());
    std::fprintf(stderr,"cube-view-types: %zu images, %zu distinct\n",plain.size(),distinct.size());
    assert(distinct.size() > plain.size()/2);
    for (int kind : {Array,Layer}) {
        const auto other = draw_all(kind);
        assert(other.size() == plain.size());
        unsigned bad = 0;
        for (size_t i = 0; i < plain.size(); ++i) if (!other[i].empty() && plain[i] != other[i]) { ++bad; std::fprintf(stderr,"kind %d image %zu differs\n",kind,i); }
        assert(!bad);
    }
}

// Every alpha comparison, with NaN on either side.
const std::vector<uint32_t> &alpha_program() {
    // MOV R0, c0
    static const auto words = [] {
        std::vector<uint32_t> out{2,(8u << 26) | (3u << 18),0,export_rgba};
        for (unsigned c = 0; c < 4; ++c) out.insert(out.end(),{alu_w0(256,c,248,0,c == 3),alu_op2(0x19,0,c)});
        return out;
    }();
    return words;
}
void alpha_compare(AluRig &rig) {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float clear[4]{-1,-1,-1,-1};
    for (bool enabled : {false,true}) for (uint32_t func = 0; func < 8; ++func)
        for (float ref : {0.5f,nan}) for (float alpha : {0.25f,0.5f,0.75f,nan,-nan}) {
            rig.state.alpha_test = enabled;
            rig.state.alpha_func = func;
            rig.state.alpha_ref = ref;
            rig.constants = {f(1),f(2),f(3),f(alpha)};
            rig.raster.clear_color(fixture_surface(0x40000,0x23),0,0,clear);
            const auto pixels = rig.draw(alpha_program());
            const bool passes[8]{false,alpha < ref,alpha == ref,alpha <= ref,alpha > ref,alpha != ref,alpha >= ref,true};
            float got[4];
            std::memcpy(got,pixels.data(),16);
            const bool drawn = got[0] == 1;
            if (drawn != (!enabled || passes[func]) || (drawn && std::isnan(got[3]) != std::isnan(alpha))) {
                std::fprintf(stderr,"alpha test %d func %u: alpha %g, reference %g drew %d\n",enabled,func,alpha,ref,drawn);
                assert(false);
            }
        }
}

struct EnvGuard {
    const char *name;
    std::optional<std::string> previous;
    explicit EnvGuard(const char *name) : name(name) {
        if (const char *value = std::getenv(name)) previous = value;
    }
    ~EnvGuard() {
        if (previous) setenv(name,previous->c_str(),1);
        else unsetenv(name);
    }
};

// Draws use a prepared stopgap until the exact pipeline is ready, then the exact one, and both test alpha alike.
// A pair missing from the set never gets a stopgap.
void stopgap_pipelines() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    if (!device.fast_pipeline_link) return;
    EnvGuard generic_env("RECOMP_LATTE_GENERIC_FIRST");
    EnvGuard sync_env("RECOMP_LATTE_SYNC_SHADERS");
    unsetenv("RECOMP_LATTE_GENERIC_FIRST");
    unsetenv("RECOMP_LATTE_SYNC_SHADERS");
    constexpr uint64_t title = 13;
    const auto stored = [](uint32_t address, uint32_t size, const uint32_t *regs, unsigned count) {
        gx2::StoredShader out{std::string(reinterpret_cast<const char *>(ram+address),size),{}};
        std::copy_n(regs,count,out.regs.begin());
        return out;
    };
    {
        gx2::ShaderRegisters regs{};
        triangle_state(regs);
        write_ps(regs,alpha_program());
        const gx2::ShaderFiles files{.vertex = {stored(vs,regs.vs_size,regs.vs,52)},.pixel = {stored(ps,regs.ps_size,regs.ps,41)},.pairs = {{0,0}}};
        const std::atomic<bool> cancel{};
        const auto result = prepare_shaders(device,title,files,1,cancel,{},[](const auto &) { assert(false); });
        assert(result.complete && result.saved && result.compiled == 2 && !result.failed);
    }
    bool held = true;
    std::atomic<unsigned> waiting{};
    before_stages = [&](VkPipelineCache cache, const VkGraphicsPipelineCreateInfo &) {
        if (cache != device.pipeline_cache()) return;
        std::unique_lock lock(pipeline_mutex);
        ++waiting;
        assert(pipeline_ready.wait_for(lock,std::chrono::seconds(60),[&] { return !held; }));
    };
    {
        AluRig rig(title);
        // Nothing but the prepared libraries can be compiled while these draw.
        alpha_compare(rig);
        auto counts = rig.raster.take_counts();
        assert(counts.stopgaps == 160 && waiting && !optimized_pipeline);
        {
            std::lock_guard lock(pipeline_mutex);
            held = false;
        }
        pipeline_ready.notify_all();
        for (bool enabled : {false,true}) {
            rig.state.alpha_test = enabled;
            const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(15);
            do {
                assert(std::chrono::steady_clock::now() < deadline);
                rig.draw(alpha_program());
            } while (rig.raster.take_counts().stopgaps);
        }
        alpha_compare(rig);
        counts = rig.raster.take_counts();
        assert(!counts.stopgaps && !counts.pipelines);
        // MOV R0, -c0 is not in the set.
        auto other = alpha_program();
        for (size_t i = 4; i < other.size(); i += 2) other[i] |= 1u << 12;
        const auto links = fast_links.load();
        rig.state.alpha_test = false;
        rig.draw(other);
        counts = rig.raster.take_counts();
        assert(!counts.stopgaps && counts.pipelines == 1 && fast_links == links+1);
    }
    before_stages = {};
    // A later start takes the exact pipelines from the archive as soon as they are built.
    const auto links = fast_links.load();
    const auto recipes = PipelineArchive(device,title).load().recipes.size();
    AluRig rig(title);
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(15);
    while (fast_links < links + recipes && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    rig.raster.take_counts();
    alpha_compare(rig);
    assert(recipes && !rig.raster.take_counts().stopgaps);

    // With damaged stages the draws compile what they do without a set, and only the first one tries the stopgap.
    namespace fs = std::filesystem;
    fs::path archive;
    for (const auto &entry : fs::directory_iterator(fs::path(std::getenv("RECOMP_LATTE_CACHE_DIR"))/"vulkan"))
        if (entry.path().extension() == ".shaders") archive = entry.path();
    const auto file = [&](const char *extension) { return fs::path(archive).replace_extension(extension); };
    const auto index = archive, data = file(".shaderdata"), whole = file(".whole"), recipes_file = file(".recipes");
    const auto compiled = [&](unsigned max_stopgaps) {
        fs::remove(recipes_file);
        std::atomic<unsigned> stages{};
        before_stages = [&](VkPipelineCache, const VkGraphicsPipelineCreateInfo &) { ++stages; };
        {
            AluRig damaged(title);
            alpha_compare(damaged);
            assert(damaged.raster.take_counts().stopgaps <= max_stopgaps);
        }
        before_stages = {};
        return stages.load();
    };
    PreparedIndex stages(index);
    assert(stages.size() == 2);
    fs::rename(data,whole);
    const auto without = compiled(0);
    fs::copy_file(whole,data);
    fs::resize_file(data,stages.stage(0).spirv.offset + 4);
    assert(compiled(0) == without);
    for (size_t i = 0; i < 2; ++i)
        for (const auto &part : {stages.stage(i).spirv,stages.stage(i).driver}) {
            fs::copy_file(whole,data,fs::copy_options::overwrite_existing);
            flip_byte(data,part.offset + part.packed/2);
            const auto count = compiled(1);
            if (count != without) std::fprintf(stderr,"stage %zu: compiled %u libraries, %u without a set\n",i,count,without);
            assert(count == without);
        }
    // An index with digests that match can still give the wrong size for a part.
    fs::copy_file(whole,data,fs::copy_options::overwrite_existing);
    for (size_t i = 0; i < 2; ++i) {
        const auto good = stages.stage(i);
        for (auto part : {&PreparedShaders::Stage::spirv,&PreparedShaders::Stage::driver})
            for (const int by : {-4,-1,1,4}) {
                if (part == &PreparedShaders::Stage::spirv && by%4) continue;
                auto bad = good;
                (bad.*part).size += uint32_t(by);
                stages.write(i,bad);
                assert(PreparedShaders(archive).size() == 2);
                assert(compiled(1) == without);
            }
        stages.write(i,good);
    }
    assert(compiled(~0u) != without);

    // The first draw without an archived pipeline takes a stopgap, unless they are off or draws wait for their shaders.
    const auto draws_stopgaps = [&] {
        fs::remove(recipes_file);
        AluRig rig(title);
        alpha_compare(rig);
        return rig.raster.take_counts().stopgaps != 0;
    };
    assert(draws_stopgaps());
    setenv("RECOMP_LATTE_GENERIC_FIRST","0",1);
    assert(!draws_stopgaps());
    setenv("RECOMP_LATTE_GENERIC_FIRST","",1);
    assert(draws_stopgaps());
    setenv("RECOMP_LATTE_GENERIC_FIRST","1",1);
    assert(draws_stopgaps());
    setenv("RECOMP_LATTE_SYNC_SHADERS","1",1);
    assert(!draws_stopgaps());
    unsetenv("RECOMP_LATTE_GENERIC_FIRST");
    assert(!draws_stopgaps());
    unsetenv("RECOMP_LATTE_SYNC_SHADERS");
    assert(draws_stopgaps());
}

void dirty_draw() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources resources(dev,rec);
    Raster raster(dev,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    state.targets_gen = state.program_gen = state.draw_state_gen = state.vbs_gen = 1;
    for (unsigned i = 0; i < 2; ++i) state.textures_gen[i] = state.samplers_gen[i] = 1;
    auto &out = state.color_buffers[0].surface;
    auto first = resources.color(out).image;
    const auto other = fixture_surface(target + 0x4000);
    auto second = resources.color(other).image;
    rec.clear(second,{0,0,0,1});
    auto &t = state.pixel_textures[0];
    t.surface = fixture_surface(0x20000);
    t.view_num_mips = t.view_num_slices = 1;
    t.component_map = 0x00010203;
    state.pixel_texture_set[0] = true;
    for (unsigned i = 0; i < t.surface.image_size; i += 4) {
        gpu_word(0x20000+i,0xff0000ff);
        gpu_word(0x24000+i,0xff00ff00);
    }
    write_ps(regs,tex_at(0x10,-0.5f,-0.5f));
    constexpr unsigned blue = ps+0x100;
    gpu_word(blue,0);
    gpu_word(blue+4,(0x28u<<23) | (1u<<21) | 4 | (4<<3) | (5<<6) | (5<<9));
    resources.begin_batch();
    auto draw = [&] { raster.draw(state,4,3,0,0,0,1); };
    auto band = [&](unsigned x) {
        state.scissor[0] = x;
        ++state.draw_state_gen;
        draw();
        draw();
    };
    band(0);
    band(4);
    t.surface.image = 0x24000;
    ++state.textures_gen[1];
    draw();
    band(8);
    state.pixel_samplers[0][0] = 6 | (6 << 3) | (2 << 22);
    ++state.samplers_gen[1];
    draw();
    band(12);
    state.pixel_shader = blue;
    ++state.program_gen;
    draw();
    band(16);
    state.attrib_buffers[0].addr = positions+0x100;
    std::fill_n(ram + positions+0x100,24,0);
    ++state.vbs_gen;
    draw();
    state.pixel_shader = ps;
    ++state.program_gen;
    draw();
    band(20);
    state.attrib_buffers[0].addr = positions;
    ++state.vbs_gen;
    draw();
    band(24);
    state.pixel_samplers[0][0] = 0;
    ++state.samplers_gen[1];
    draw();
    draw();
    band(28);
    out = other;
    ++state.targets_gen;
    draw();
    draw();
    raster.flush();
    resources.end_batch();
    const auto pixels = rec.readback(first);
    const auto next = rec.readback(second);
    constexpr uint32_t expected[] = {0xff0000ff,0xff00ff00,0xffffffff,0xffff0000,
                                     0xffff0000,0xffffffff,0xff00ff00,0xff00ff00};
    assert(pixels.size() == 4096 && next.size() == 4096);
    for (unsigned i = 0; i < 1024; ++i) {
        uint32_t a, b;
        std::memcpy(&a,pixels.data() + 4*i,4);
        std::memcpy(&b,next.data() + 4*i,4);
        assert(a == expected[(i%32)/4]);
        assert(b == (i%32 >= 28 ? 0xff00ff00 : 0xff000000));
    }
    // The same descriptor now names changed guest bytes. A clear also splits packets
    // that share a single range of texture uses.
    resources.begin_batch();
    band(0);
    for (unsigned i = 0; i < 32; ++i) draw();
    const float black[4] = {0,0,0,1};
    raster.clear_color(out,0,0,black);
    draw();
    for (unsigned i = 0; i < t.surface.image_size; i += 4) gpu_word(t.surface.image+i,0xffff0000);
    resources.invalidate(t.surface.image,t.surface.image_size);
    draw();
    draw();
    raster.flush();
    resources.end_batch();
    expect_rgba(rec.readback(second),{0,0,255,255});
}

// Draw-state reuse caches must keep following guest state. A StreamOut export that is still on the GPU
// blocks only the fetches and samples that overlap it.
void stream_out_fast_paths() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{}, capture_regs{}, textured_regs{};
    constexpr uint32_t output = 0x8000, direct = 0x1600, capture_vs = 0x1900, green = ps+0x100;
    constexpr uint32_t plain_texture = 0x28000;
    std::memcpy(ram+direct,ram+fs,32);
    gpu_word(direct+24,0);
    gpu_word(green,0);
    gpu_word(green+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    auto capture = triangle_state(capture_regs);
    gx2::StreamOut stream{};
    capture_regs.stream_out = &stream;
    stream.rasterize = false;
    capture.vertex_shader = capture_vs;
    capture_regs.vs_size = 24;
    std::memcpy(ram+capture_vs,ram+vs,8);
    gpu_word(capture_vs+8,1u<<15);
    gpu_word(capture_vs+12,(0x20u<<23) | (3<<12) | 1);
    std::memcpy(ram+capture_vs+16,ram+vs+8,8);
    stream.buffers[0] = {output,112,4};
    stream.written[0] = 1;
    for (unsigned i = 0; i < fixture_surface(plain_texture).image_size; i += 4) gpu_word(plain_texture+i,0xff0000ff);
    auto fetch_plain = triangle_state(regs);
    fetch_plain.pixel_shader = green;
    auto fetch_stream = triangle_state(regs);
    fetch_stream.pixel_shader = green;
    fetch_stream.fetch_shader = direct;
    fetch_stream.attrib_buffers[0] = {output+4,48,16};
    auto sample = triangle_state(textured_regs);
    write_ps(textured_regs,tex_at(0x10,-0.5f,-0.5f));
    auto &t = sample.pixel_textures[0];
    t.surface = fixture_surface(plain_texture);
    t.view_num_mips = t.view_num_slices = 1;
    t.component_map = 0x00010203;
    sample.pixel_texture_set[0] = true;
    resources.begin_batch();
    std::memset(ram+output,0x55,112);
    resources.guest_changed(output,112,0,0,true);
    raster.draw(capture,4,3,0,0,0,1);
    assert(resources.has_stream_outputs());
    assert(resources.stream_overlaps(output+4,8) && resources.stream_overlaps(output-64,128));
    assert(!resources.stream_overlaps(output+112,16) && !resources.stream_overlaps(0x30000,16));
    assert(!resources.stream_overlaps(output,0));
    const auto draw = [&](gx2::State &state, uint32_t address) {
        state.color_buffers[0].surface = fixture_surface(address);
        raster.draw(state,4,3,0,0,0,1);
        return resources.drawn_color(state.color_buffers[0].surface);
    };
    rec.take_activity();
    std::array<ImagePtr,4> images;
    {
        NoReadbackScope no_readback;
        // Repeated fetches away from the export keep reusing their records.
        for (unsigned i = 0; i < 3; ++i) images[0] = draw(fetch_plain,target);
        images[1] = draw(fetch_stream,target+0x1000);
        images[2] = draw(sample,target+0x2000);
        draw(sample,target+0x2000);
        assert(resources.has_stream_outputs());
    }
    assert(!rec.take_activity().readback_reason_bytes[size_t(ReadbackReason::StreamOut)]);
    // A texture that includes the export must see its bytes first.
    t.surface = fixture_surface(output);
    images[3] = draw(sample,target+0x3000);
    raster.flush();
    resources.end_batch();
    assert(rec.take_activity().readback_reason_bytes[size_t(ReadbackReason::StreamOut)]);
    assert(!resources.has_stream_outputs());
    expect_rgba(rec.readback(images[0]),{0,255,0,255});
    expect_rgba(rec.readback(images[1]),{0,255,0,255});
    expect_rgba(rec.readback(images[2]),{255,0,0,255});
}

// Formats of one view class share a program. Another class selects another one.
void fast_program_views() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources resources(dev,rec);
    Raster raster(dev,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    regs.regs_gen = 1;
    regs.vs_regs_hash = 0x1234;
    regs.ps_regs_hash = 0x5678;
    constexpr uint32_t blue = ps+0x100, texels = 0x20000;
    gpu_word(blue,0);
    gpu_word(blue+4,(0x28u<<23) | (1u<<21) | 4 | (4<<3) | (5<<6) | (5<<9));
    write_ps(regs,tex_at(0x10,-0.5f,-0.5f));
    const auto textured_size = regs.ps_size;
    auto &t = state.pixel_textures[0];
    t.surface = fixture_surface(texels);
    t.view_num_mips = t.view_num_slices = 1;
    t.component_map = 0x00010203;
    state.pixel_texture_set[0] = true;
    for (unsigned i = 0; i < t.surface.image_size; i += 4) gpu_word(texels+i,0xff0000ff);
    resources.begin_batch();
    std::vector<ImagePtr> images;
    auto draw = [&](bool textured, uint32_t format) {
        state.pixel_shader = textured ? ps : blue;
        regs.ps_size = textured ? textured_size : 8;
        t.surface.format = format;
        auto &out = state.color_buffers[0].surface = fixture_surface(target+0x1000*uint32_t(images.size()));
        images.push_back(resources.color(out).image);
        raster.draw(state,4,3,0,0,0,1);
    };
    raster.take_counts();
    draw(true,0x1a);
    draw(false,0x1a);
    draw(true,0x41a);
    draw(false,0x41a);
    draw(true,0x1a);
    draw(true,0x41a);
    const auto settled = raster.take_counts().programs;
    assert(settled == 2 || settled == 3);
    // Only an integer view needs a different shader.
    draw(true,0x11a);
    assert(raster.take_counts().programs == 1);
    draw(true,0x1a);
    draw(false,0x1a);
    assert(raster.take_counts().programs == 0);
    raster.flush();
    resources.end_batch();
    const std::array<std::array<uint8_t,4>,6> expected{{{255,0,0,255},{0,0,255,255},{255,0,0,255},{0,0,255,255},
                                                          {255,0,0,255},{255,0,0,255}}};
    for (unsigned i = 0; i < expected.size(); ++i) expect_rgba(rec.readback(images[i]),expected[i]);
    expect_rgba(rec.readback(images[7]),{255,0,0,255});
    expect_rgba(rec.readback(images[8]),{0,0,255,255});
}

// Two materials that alternate in one batch follow their texels, and a texture that is also a render target
// follows the latest pass over it.
void alternating_materials() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources resources(dev,rec);
    Raster raster(dev,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    state.targets_gen = state.program_gen = state.draw_state_gen = state.vbs_gen = 1;
    for (unsigned i = 0; i < 2; ++i) state.textures_gen[i] = state.samplers_gen[i] = 1;
    constexpr uint32_t material_a = 0x20000, material_b = 0x24000, source = 0x2c000;
    auto &t = state.pixel_textures[0];
    t.surface = fixture_surface(material_a);
    t.view_num_mips = t.view_num_slices = 1;
    t.component_map = 0x00010203;
    state.pixel_texture_set[0] = true;
    for (unsigned i = 0; i < t.surface.image_size; i += 4) {
        gpu_word(material_a+i,0xff0000ff);
        gpu_word(material_b+i,0xff00ff00);
    }
    write_ps(regs,tex_at(0x10,-0.5f,-0.5f));
    resources.begin_batch();
    std::vector<ImagePtr> images;
    auto draw = [&](uint32_t material) {
        t.surface.image = material;
        ++state.textures_gen[1];
        ++state.targets_gen;
        auto &out = state.color_buffers[0].surface = fixture_surface(target+0x1000*uint32_t(images.size()));
        images.push_back(resources.color(out).image);
        raster.draw(state,4,3,0,0,0,1);
    };
    for (unsigned i = 0; i < 3; ++i) {
        draw(material_a);
        draw(material_b);
    }
    for (unsigned i = 0; i < t.surface.image_size; i += 4) gpu_word(material_a+i,0xffff0000);
    resources.invalidate(material_a,t.surface.image_size);
    draw(material_a);
    draw(material_b);
    draw(material_a);
    // A texture that is also a render target follows the latest pass over it.
    const auto src_surface = fixture_surface(source);
    state.pixel_shader = ps+0x100;
    gpu_word(ps+0x100,0);
    gpu_word(ps+0x104,(0x28u<<23) | (1u<<21) | 5 | (4<<3) | (4<<6) | (5<<9));
    regs.ps_size = 8;
    state.color_buffers[0].surface = src_surface;
    ++state.targets_gen;
    raster.draw(state,4,3,0,0,0,1);
    state.pixel_shader = ps;
    write_ps(regs,tex_at(0x10,-0.5f,-0.5f));
    t.surface = src_surface;
    auto sample_source = [&] {
        ++state.textures_gen[1];
        ++state.targets_gen;
        auto &out = state.color_buffers[0].surface = fixture_surface(target+0x1000*uint32_t(images.size()));
        images.push_back(resources.color(out).image);
        raster.draw(state,4,3,0,0,0,1);
        state.color_buffers[0].surface = src_surface;
    };
    sample_source();
    // The batch keeps the bytes of a shader address it has read, so the blue one lives elsewhere.
    gpu_word(ps+0x120,0);
    gpu_word(ps+0x124,(0x28u<<23) | (1u<<21) | 4 | (4<<3) | (5<<6) | (5<<9));
    regs.ps_size = 8;
    state.pixel_shader = ps+0x120;
    ++state.targets_gen;
    raster.draw(state,4,3,0,0,0,1);
    state.pixel_shader = ps;
    write_ps(regs,tex_at(0x10,-0.5f,-0.5f));
    sample_source();
    raster.flush();
    resources.end_batch();
    const std::array<std::array<uint8_t,4>,6> loop{{{255,0,0,255},{0,255,0,255}}};
    for (unsigned i = 0; i < 6; ++i) expect_rgba(rec.readback(images[i]),loop[i & 1]);
    expect_rgba(rec.readback(images[6]),{0,0,255,255});
    expect_rgba(rec.readback(images[7]),{0,255,0,255});
    expect_rgba(rec.readback(images[8]),{0,0,255,255});
    expect_rgba(rec.readback(images[9]),{255,0,0,255});
    expect_rgba(rec.readback(images[10]),{0,0,255,255});
}

// A clamp-to-edge sampler skips the soft border test. Binding a border sampler must still turn it on.
void soft_border_skip() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources resources(dev,rec);
    Raster raster(dev,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    state.targets_gen = state.program_gen = state.draw_state_gen = state.vbs_gen = 1;
    for (unsigned i = 0; i < 2; ++i) state.textures_gen[i] = state.samplers_gen[i] = 1;
    regs.sampler_masks_valid = true;
    auto &t = state.pixel_textures[0];
    t.surface = fixture_surface(0x20000);
    t.view_num_mips = t.view_num_slices = 1;
    t.component_map = 0x00010203;
    state.pixel_texture_set[0] = true;
    for (unsigned i = 0; i < t.surface.image_size; i += 4) gpu_word(0x20000+i,0xff0000ff);
    write_ps(regs,tex_at(0x10,-0.5f,-0.5f));
    resources.begin_batch();
    std::vector<ImagePtr> images;
    auto draw = [&](uint32_t sampler, uint16_t border_mask) {
        state.pixel_samplers[0][0] = sampler;
        regs.sampler_border_mask[1] = border_mask;
        ++state.samplers_gen[1];
        auto &out = state.color_buffers[0].surface = fixture_surface(target+0x1000*uint32_t(images.size()));
        images.push_back(resources.color(out).image);
        raster.draw(state,4,3,0,0,0,1);
    };
    draw(0,0);
    draw(2 | (2 << 3),0);
    draw(6 | (6 << 3) | (2 << 22),1);
    draw(2 | (2 << 3),0);
    draw(6 | (6 << 3) | (2 << 22),1);
    raster.flush();
    resources.end_batch();
    const std::array<std::array<uint8_t,4>,5> expected{{{255,0,0,255},{255,0,0,255},{255,255,255,255},
                                                          {255,0,0,255},{255,255,255,255}}};
    for (unsigned i = 0; i < expected.size(); ++i) expect_rgba(rec.readback(images[i]),expected[i]);
}

// A texture is read again only when a flush overlaps it, and an unrelated flush leaves the sample caches alone.
void texture_range_invalidation() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources resources(dev,rec);
    Raster raster(dev,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    auto &out = state.color_buffers[0].surface;
    auto &t = state.pixel_textures[0];
    t.surface = fixture_surface(0x20000);
    t.view_num_mips = t.view_num_slices = 1;
    t.component_map = 0x00010203;
    state.pixel_texture_set[0] = true;
    for (unsigned i = 0; i < t.surface.image_size; i += 4) gpu_word(0x20000+i,0xff0000ff);
    write_ps(regs,tex_at(0x10,-0.5f,-0.5f));
    auto draw = [&](uint32_t address) {
        out = fixture_surface(address);
        raster.draw(state,4,3,0,0,0,1);
        return resources.drawn_color(out);
    };
    resources.begin_batch();
    auto first = draw(target);
    for (unsigned i = 0; i < t.surface.image_size; i += 4) gpu_word(t.surface.image+i,0xff00ff00);
    const auto version = resources.sample_version(), batch = resources.current_batch();
    resources.invalidate(0x30000,4);
    resources.invalidate(t.surface.image+t.surface.image_size,4);
    assert(resources.sample_version() == version && resources.current_batch() == batch);
    resources.invalidate(t.surface.image+8,4);
    assert(resources.sample_version() != version);
    auto changed = draw(target+0x1000);
    raster.flush();
    resources.end_batch();
    expect_rgba(rec.readback(first),{255,0,0,255});
    expect_rgba(rec.readback(changed),{0,255,0,255});
}

// A bounded flush of one texture refreshes its views and leaves the other textures' cached views in use.
void bounded_texture_invalidation() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources resources(dev,rec);
    Raster raster(dev,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    constexpr uint32_t first_texture = 0x20000, second_texture = 0x24000;
    auto &t = state.pixel_textures[0];
    t.surface = fixture_surface(first_texture);
    t.view_num_mips = t.view_num_slices = 1;
    t.component_map = 0x00010203;
    state.pixel_texture_set[0] = true;
    const uint32_t size = t.surface.image_size;
    auto fill = [&](uint32_t address, uint32_t color) {
        for (unsigned i = 0; i < size; i += 4) gpu_word(address+i,color);
    };
    fill(first_texture,0xff0000ff);
    fill(second_texture,0xff00ff00);
    write_ps(regs,tex_at(0x10,-0.5f,-0.5f));
    std::vector<ImagePtr> images;
    auto draw = [&](uint32_t texture) {
        t.surface.image = texture;
        auto &out = state.color_buffers[0].surface = fixture_surface(target+0x1000*uint32_t(images.size()));
        images.push_back(resources.color(out).image);
        raster.draw(state,4,3,0,0,0,1);
    };
    resources.begin_batch();
    for (unsigned i = 0; i < 2; ++i) {
        draw(first_texture);
        draw(second_texture);
    }
    fill(first_texture,0xffff0000);
    const auto batch = resources.current_batch(), version = resources.sample_version();
    resources.invalidate(first_texture+4,4);
    assert(resources.sample_version() != version && resources.current_batch() == batch);
    for (unsigned i = 0; i < 2; ++i) {
        draw(first_texture);
        draw(second_texture);
    }
    // A flush that finds the bytes unchanged leaves the texture as it was.
    resources.invalidate(second_texture,size);
    draw(second_texture);
    draw(first_texture);
    raster.flush();
    resources.end_batch();
    const std::array<uint8_t,4> red{255,0,0,255}, green{0,255,0,255}, blue{0,0,255,255};
    const std::array<std::array<uint8_t,4>,10> expected{{red,green,red,green,blue,green,blue,green,green,blue}};
    for (unsigned i = 0; i < expected.size(); ++i) expect_rgba(rec.readback(images[i]),expected[i]);
}

// A tiled texture that no target overlaps keeps its cached view across target updates and frames, still follows
// a bounded flush of its bytes, and gives way to a target that later covers it.
void static_sample_epoch() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources resources(dev,rec);
    Raster raster(dev,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    constexpr uint32_t first_texture = 0x20000, second_texture = 0x28000;
    auto &t = state.pixel_textures[0];
    t.surface = fixture_surface(first_texture);
    t.surface.tile_mode = 4;
    gx2::calc_surface(t.surface);
    t.view_num_mips = t.view_num_slices = 1;
    t.component_map = 0x00010203;
    state.pixel_texture_set[0] = true;
    auto fill = [&](uint32_t address, std::array<uint8_t,4> color) {
        auto surface = t.surface;
        surface.image = address;
        std::vector<uint8_t> pixels(32*32*4);
        for (size_t i = 0; i < pixels.size(); i += 4) std::copy(color.begin(),color.end(),pixels.begin()+i);
        gx2::write_level(surface,0,0,pixels);
    };
    const std::array<uint8_t,4> red{255,0,0,255}, green{0,255,0,255}, blue{0,0,255,255};
    fill(first_texture,red);
    fill(second_texture,blue);
    write_ps(regs,tex_at(0x10,-0.5f,-0.5f));
    std::vector<ImagePtr> images;
    auto draw = [&](uint32_t texture, uint32_t destination) {
        t.surface.image = texture;
        auto &out = state.color_buffers[0].surface = fixture_surface(destination);
        raster.draw(state,4,3,0,0,0,1);
        images.push_back(resources.drawn_color(out));
    };
    resources.begin_batch();
    draw(first_texture,target);
    draw(first_texture,target+0x1000);
    // Target updates and a new frame leave the texture's bytes alone.
    resources.next_frame();
    draw(first_texture,target+0x1000);
    draw(first_texture,target+0x2000);
    // A bounded flush of the texture refreshes it.
    fill(first_texture,green);
    resources.invalidate(first_texture+4,4);
    draw(first_texture,target+0x3000);
    // A second texture that is rewritten and flushed shows its new bytes, and the static one is unaffected.
    constexpr uint32_t dynamic_texture = 0x30000;
    fill(dynamic_texture,red);
    draw(dynamic_texture,target+0x5000);
    fill(dynamic_texture,blue);
    resources.invalidate(dynamic_texture+4,4);
    draw(dynamic_texture,target+0x6000);
    draw(first_texture,target+0x7000);
    // A target drawn over the texture's bytes supplies them from then on.
    draw(second_texture,first_texture);
    draw(first_texture,target+0x4000);
    raster.flush();
    resources.end_batch();
    const std::array<std::array<uint8_t,4>,10> expected{{red,red,red,red,green,red,blue,green,blue,blue}};
    assert(images.size() == expected.size());
    for (size_t i = 0; i < expected.size(); ++i) expect_rgba(rec.readback(images[i]),expected[i]);
}

// Target coverage changes invalidate only overlapping cached textures, leaving unrelated static
// textures live in sample_cache and on try_fast while still catching base, mip, depth, and
// delayed first-write overlaps.
void scoped_target_coverage_invalidation() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources resources(dev,rec);
    Raster raster(dev,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    const std::array<uint8_t,4> red{255,0,0,255}, green{0,255,0,255}, blue{0,0,255,255};
    auto fill_solid = [](const gx2::Surface &s, uint32_t mip, std::array<uint8_t,4> color) {
        const uint32_t w = std::max(1u, uint32_t(s.width) >> mip);
        const uint32_t h = std::max(1u, uint32_t(s.height) >> mip);
        std::vector<uint8_t> pixels(size_t(w) * h * 4);
        for (size_t i = 0; i < pixels.size(); i += 4) std::copy(color.begin(), color.end(), pixels.begin() + i);
        gx2::write_level(s, mip, 0, pixels);
    };
    auto make_tiled = [](uint32_t addr, uint32_t w = 32, uint32_t h = 32, uint32_t mips = 1, uint32_t mip_addr = 0) {
        auto s = fixture_surface(addr);
        s.width = w;
        s.height = h;
        s.mip_levels = mips;
        s.tile_mode = 4;
        gx2::calc_surface(s);
        if (mips > 1 && mip_addr) s.mipmaps = mip_addr;
        return s;
    };

    // 1. Cache an unrelated static tiled texture and verify unrelated target churn does not bump
    //    static_sample_epoch or target_coverage_epoch.
    gx2::Texture tex_a{};
    tex_a.surface = make_tiled(0x20000);
    tex_a.view_num_mips = tex_a.view_num_slices = 1;
    tex_a.component_map = 0x00010203;
    fill_solid(tex_a.surface, 0, red);
    resources.begin_batch();
    auto view_a0 = resources.sample(tex_a);
    const uint64_t static_ep = resources.static_sample_version();
    const uint64_t cov_ep = resources.target_coverage_version();

    // Unrelated color target creation, coverage resize, first write, depth target, and full overwrite.
    auto rt_unrel = make_tiled(0x40000, 32, 32);
    rec.clear(resources.color(rt_unrel).image, {0,1,0,1});
    resources.written(rt_unrel);
    auto rt_unrel_wide = make_tiled(0x40000, 64, 32);
    rec.clear(resources.color(rt_unrel_wide).image, {0,0,1,1});
    resources.written(rt_unrel_wide);
    auto ds_unrel = make_tiled(0x48000, 32, 32);
    ds_unrel.format = 5;
    ds_unrel.use = 4;
    gx2::calc_surface(ds_unrel);
    raster.clear_depth(ds_unrel, 0, 1.f, 0, 1);
    resources.guest_changed(rt_unrel_wide.image, rt_unrel_wide.image_size);
    assert(resources.static_sample_version() == static_ep);
    assert(resources.target_coverage_version() == cov_ep);

    // Global uniform invalidation must still let tex_a stay on the fast path.
    resources.invalidate_textures_only();
    auto view_a1 = resources.sample(tex_a);
    assert(view_a1.image == view_a0.image);
    assert(resources.static_sample_version() == static_ep);
    assert(resources.target_coverage_version() == cov_ep);

    // 2. Overlapping base target invalidates tex_a's cached static view.
    auto rt_over_a = tex_a.surface;
    rec.clear(resources.color(rt_over_a).image, {0,1,0,1});
    resources.written(rt_over_a);
    expect_rgba(rec.readback(resources.sample(tex_a).image), green);

    // 3. Target overlapping ONLY a texture's separate mipmap allocation invalidates the mip view.
    gx2::Texture tex_b{};
    tex_b.surface = fixture_surface(0x28000);
    tex_b.surface.width = 32;
    tex_b.surface.height = 32;
    tex_b.surface.mip_levels = 2;
    gx2::calc_surface(tex_b.surface);
    tex_b.surface.mipmaps = 0x2C000;
    tex_b.view_first_mip = 1;
    tex_b.view_num_mips = 1;
    tex_b.view_num_slices = 1;
    tex_b.component_map = 0x00010203;
    fill_solid(tex_b.surface, 0, red);
    fill_solid(tex_b.surface, 1, blue);
    write_ps(regs, tex_at(0x10, -0.5f, -0.5f));
    state.pixel_textures[0] = tex_b;
    state.pixel_texture_set[0] = true;
    state.color_buffers[0].surface = fixture_surface(target);
    raster.draw(state, 4, 3, 0, 0, 0, 1);
    auto mip_before = resources.drawn_color(state.color_buffers[0].surface);
    raster.flush();
    expect_rgba(rec.readback(mip_before), blue);

    auto rt_mip1 = fixture_surface(0x2C000);
    rt_mip1.width = 16;
    rt_mip1.height = 16;
    gx2::calc_surface(rt_mip1);
    rec.clear(resources.color(rt_mip1).image, {0,1,0,1});
    resources.written(rt_mip1);
    state.color_buffers[0].surface = fixture_surface(target + 0x1000);
    raster.draw(state, 4, 3, 0, 0, 0, 1);
    auto mip_after = resources.drawn_color(state.color_buffers[0].surface);
    raster.flush();
    expect_rgba(rec.readback(mip_after), green);

    // 4. Offset texture cached while an overlapping target exists at revision == 0 must be invalidated
    //    when written() promotes that target's revision from 0 to >0.
    auto rt_big = make_tiled(0x30000, 64, 64);
    auto rt_big_view = resources.color(rt_big); // revision is still 0
    gx2::Texture tex_off{};
    tex_off.surface = make_tiled(0x31000, 32, 32);
    tex_off.view_num_mips = tex_off.view_num_slices = 1;
    tex_off.component_map = 0x00010203;
    fill_solid(tex_off.surface, 0, red);
    auto off_before = resources.sample(tex_off);
    expect_rgba(rec.readback(off_before.image), red);
    // Now draw to rt_big and call written() (0 -> >0).
    rec.clear(rt_big_view.image, {0,1,0,1});
    resources.written(rt_big);
    auto off_after = resources.sample(tex_off);
    expect_rgba(rec.readback(off_after.image), green);

    // 5. Overlapping depth target at same base address invalidates a previously cached static texture.
    gx2::Texture tex_d{};
    tex_d.surface = make_tiled(0x38000, 32, 32);
    tex_d.surface.format = 0x80e;
    tex_d.surface.use = 4;
    gx2::calc_surface(tex_d.surface);
    tex_d.view_num_mips = tex_d.view_num_slices = 1;
    tex_d.component_map = 0x00010203;
    std::fill_n(MEM(0x38000), tex_d.surface.image_size, uint8_t(0));
    auto d_before = resources.sample(tex_d);
    auto ds_over = tex_d.surface;
    raster.clear_depth(ds_over, 0, 0.5f, 0, 1);
    raster.flush();
    auto ds_over_view = resources.depth(ds_over);
    auto d_after = resources.sample(tex_d);
    assert(d_after.image == ds_over_view.image);
    assert(d_after.image != d_before.image);

    resources.end_batch();
    rec.finish(true);
}

// Overwriting a cached texture that is not referenced in the pending batch does not flush queued
// draws, and overwriting a texture that is referenced in pending renames to a spare image instead
// of flushing while preserving earlier queued draws' texels and steady-state image reuse.
void texture_overwrite_renaming() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources resources(dev, rec);
    Raster raster(dev, rec, resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    write_ps(regs, tex_at(0x10, -0.5f, -0.5f));
    state.pixel_texture_set[0] = true;
    const std::array<uint8_t, 4> red{255, 0, 0, 255}, green{0, 255, 0, 255},
        blue{0, 0, 255, 255}, yellow{255, 255, 0, 255}, cyan{0, 255, 255, 255}, white{255, 255, 255, 255};
    auto fill_solid = [](const gx2::Surface &s, std::array<uint8_t, 4> color) {
        std::vector<uint8_t> pixels(32 * 32 * 4);
        for (size_t i = 0; i < pixels.size(); i += 4) std::copy(color.begin(), color.end(), pixels.begin() + i);
        gx2::write_level(s, 0, 0, pixels);
    };
    auto make_tex = [](uint32_t addr) {
        gx2::Texture tex{};
        tex.surface = fixture_surface(addr);
        tex.view_num_mips = tex.view_num_slices = 1;
        tex.component_map = 0x00010203;
        return tex;
    };
    const auto tex_a = make_tex(0x20000);
    const auto tex_b = make_tex(0x24000);
    const auto rt0 = fixture_surface(0x28000);
    const auto rt1 = fixture_surface(0x2C000);
    const auto rt2 = fixture_surface(0x30000);
    const auto rt3 = fixture_surface(0x34000);
    const auto rt4 = fixture_surface(0x38000);
    auto draw_tex = [&](const gx2::Texture &tex, const gx2::Surface &rt) {
        state.pixel_textures[0] = tex;
        state.color_buffers[0].surface = rt;
        ++state.textures_gen[1];
        raster.draw(state, 4, 3, 0, 0, 0, 1);
    };

    // Warm up both textures so subsequent updates take the reuse_image path.
    fill_solid(tex_a.surface, red);
    fill_solid(tex_b.surface, blue);
    resources.begin_batch();
    draw_tex(tex_a, rt0);
    draw_tex(tex_b, rt1);
    raster.flush();
    resources.end_batch();
    rec.finish(true);
    raster.take_counts();

    // 1. Overwriting an unrelated cached texture (tex_b) while draw 1 (tex_a) is queued must not flush.
    resources.begin_batch();
    draw_tex(tex_a, rt0);
    fill_solid(tex_b.surface, green);
    resources.guest_changed(tex_b.surface.image, tex_b.surface.image_size);
    draw_tex(tex_b, rt1);
    assert(raster.take_counts().flushes == 0);
    raster.flush();
    resources.end_batch();
    expect_rgba(rec.readback(resources.drawn_color(rt0)), red);
    expect_rgba(rec.readback(resources.drawn_color(rt1)), green);
    rec.finish(true);
    raster.take_counts();

    // 2. Overwriting tex_a while an earlier queued draw reads tex_a renames to a spare image without flushing.
    resources.begin_batch();
    draw_tex(tex_a, rt0); // reads red
    fill_solid(tex_a.surface, yellow);
    resources.guest_changed(tex_a.surface.image, tex_a.surface.image_size);
    draw_tex(tex_a, rt1); // reads yellow
    assert(raster.take_counts().flushes == 0);
    raster.flush();
    resources.end_batch();
    expect_rgba(rec.readback(resources.drawn_color(rt0)), red);
    expect_rgba(rec.readback(resources.drawn_color(rt1)), yellow);
    rec.finish(true);
    raster.take_counts();

    // 3. Five overwrites of tex_a in a single batch (exceeds spare cap, falls back cleanly to flush)
    //    must preserve every draw's exact texel color.
    resources.begin_batch();
    fill_solid(tex_a.surface, red);
    resources.guest_changed(tex_a.surface.image, tex_a.surface.image_size);
    draw_tex(tex_a, rt0);
    fill_solid(tex_a.surface, green);
    resources.guest_changed(tex_a.surface.image, tex_a.surface.image_size);
    draw_tex(tex_a, rt1);
    fill_solid(tex_a.surface, blue);
    resources.guest_changed(tex_a.surface.image, tex_a.surface.image_size);
    draw_tex(tex_a, rt2);
    fill_solid(tex_a.surface, cyan);
    resources.guest_changed(tex_a.surface.image, tex_a.surface.image_size);
    draw_tex(tex_a, rt3);
    fill_solid(tex_a.surface, white);
    resources.guest_changed(tex_a.surface.image, tex_a.surface.image_size);
    draw_tex(tex_a, rt4);
    raster.flush();
    resources.end_batch();
    expect_rgba(rec.readback(resources.drawn_color(rt0)), red);
    expect_rgba(rec.readback(resources.drawn_color(rt1)), green);
    expect_rgba(rec.readback(resources.drawn_color(rt2)), blue);
    expect_rgba(rec.readback(resources.drawn_color(rt3)), cyan);
    expect_rgba(rec.readback(resources.drawn_color(rt4)), white);
    rec.finish(true);
    raster.take_counts();

    // 4. Subsequent batch reusing the same two images ping-pongs with zero flushes.
    resources.begin_batch();
    fill_solid(tex_a.surface, red);
    resources.guest_changed(tex_a.surface.image, tex_a.surface.image_size);
    draw_tex(tex_a, rt0);
    const auto img0 = resources.sample(tex_a).image;
    fill_solid(tex_a.surface, blue);
    resources.guest_changed(tex_a.surface.image, tex_a.surface.image_size);
    draw_tex(tex_a, rt1);
    const auto img1 = resources.sample(tex_a).image;
    assert(img0 != img1);
    assert(raster.take_counts().flushes == 0);
    raster.flush();
    resources.end_batch();
    expect_rgba(rec.readback(resources.drawn_color(rt0)), red);
    expect_rgba(rec.readback(resources.drawn_color(rt1)), blue);
    rec.finish(true);
}

// Tracked non-hot static geometry stays on the inline find_geometry fast path across synced batches
// and texture/uniform invalidations while still detecting writes and targeted/global invalidations.
void static_geometry_epoch_fast_path() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources resources(dev, rec, ram);
    std::recursive_mutex lock;
    auto binding = resources.display_list_tracker(lock).lock();
    const bool tracked = binding && binding->writes.is_available();
    constexpr uint32_t vb_addr = 0x22000;
    constexpr uint32_t vb_size = 256;
    std::fill_n(MEM(vb_addr), vb_size, uint8_t(0x11));
    const GeometryKey key{vb_addr, vb_size, 0, 0};
    auto span = std::as_bytes(std::span(MEM(vb_addr), vb_size));

    // Batch 1: initial upload and tracking.
    resources.begin_batch(false);
    const auto s0 = resources.geometry_data(key, span);
    assert(s0.buffer != VK_NULL_HANDLE);
    // Batch 2: synced batch validates once and arms the static_geom_epoch fast path.
    resources.begin_batch(false);
    const auto s1 = resources.geometry_data(key, span);
    assert(s1.address == s0.address);

    // Batch 3..5: synced batches and uniform/texture invalidations must stay on the inline fast path.
    const auto before = resources.geometry_stats();
    for (int i = 0; i < 3; ++i) {
        resources.invalidate_textures_only();
        resources.begin_batch(true);
        const auto s2 = resources.geometry_data(key, span);
        assert(s2.address == s0.address);
    }
    if (tracked) assert(resources.geometry_stats().slow_lookups == before.slow_lookups);

    // A targeted invalidation after modifying the buffer must still re-upload fresh bytes.
    std::fill_n(MEM(vb_addr), vb_size, uint8_t(0x22));
    resources.invalidate(vb_addr, vb_size);
    const auto s3 = resources.geometry_data(key, span);
    assert(s3.address != s0.address);

    // A write detected via WriteTracker on a new unsynced batch must also re-upload fresh bytes.
    resources.begin_batch(false);
    const auto s4 = resources.geometry_data(key, span);
    assert(s4.address == s3.address);
    std::fill_n(MEM(vb_addr), vb_size, uint8_t(0x33));
    resources.begin_batch(false);
    const auto s5 = resources.geometry_data(key, span);
    assert(s5.address != s3.address);

    resources.end_batch();
    rec.finish(true);
}

// GATHER4 returns the taps (x+1,y), (x,y+1), (x+1,y+1) and (x,y) in x, y, z and w. One-channel formats
// gather red whatever the component map says; RGBA8 returns the average of the taps in each component.
void gather4_taps() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    auto &tex = state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    state.pixel_texture_set[0] = true;
    tex.surface = fixture_surface(0x20000,0x0e);
    // Texel (x, y) holds ((x & 1) + 2 * (y & 1)) / 3.
    for (uint32_t y = 0; y < 32; ++y)
        for (uint32_t x = 0; x < 32; ++x)
            gpu_word(tex.surface.image + 4*(y*tex.surface.pitch + x),f(float((x & 1) + 2*(y & 1))/3));
    resources.invalidate(tex.surface.image,tex.surface.image_size);
    // (1/32, 1/32) is the corner shared by texels (0, 0) to (1, 1).
    write_ps(regs,tex_at(0x0F,1/32.f,1/32.f));
    const auto &out = state.color_buffers[0].surface;
    for (uint32_t map : {0x00010203u, 0x04040400u, 0x05050005u, 0x04040404u, 0x05050505u}) {
        tex.component_map = map;
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(out)),{85,170,255,0});
    }
    // MIRROR_ONCE_BORDER with an opaque white border: at -1/32 the footprint mirrors onto texels 1 and 0, and (3, 3)
    // reads only border.
    tex.component_map = 0x00010203;
    state.pixel_samplers[0][0] = 7 | (7 << 3) | (2u << 22);
    for (const auto &[u, want] : {std::pair{-1/32.f,std::array<uint8_t,4>{0,255,170,85}}, std::pair{3.f,std::array<uint8_t,4>{255,255,255,255}}}) {
        write_ps(regs,tex_at(0x0F,u,u < 0 ? 1/32.f : u));
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(out)),want);
    }
    state.pixel_samplers[0][0] = 0;
    write_ps(regs,tex_at(0x0F,1/32.f,1/32.f));
    // RGBA8 texel n = (x & 1) + 2 * (y & 1) holds (68n, 255 - 68n, 0, 255).
    tex.surface = fixture_surface(0x24000,0x1a);
    for (uint32_t y = 0; y < 32; ++y)
        for (uint32_t x = 0; x < 32; ++x) {
            const uint32_t n = (x & 1) + 2*(y & 1);
            gpu_word(tex.surface.image + 4*(y*tex.surface.pitch + x),(68*n) | ((255 - 68*n) << 8) | (255u << 24));
        }
    resources.invalidate(tex.surface.image,tex.surface.image_size);
    tex.component_map = 0x00010203;
    raster.draw(state,4,3,0,0,0,1);
    raster.flush();
    expect_rgba(rec.readback(resources.drawn_color(out)),{102,153,0,255});
}

// Border routing with repeated channels, both channel orders and constant selectors.
void border_component_maps() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    const uint32_t borders[4] = {f(0.2f),f(0.4f),f(0.6f),f(1)};
    regs.ps_borders = borders;
    auto state = triangle_state(regs);
    auto &tex = state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    state.pixel_texture_set[0] = true;
    tex.surface = fixture_surface(0x20000);
    for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,0x80808080u);
    resources.invalidate(tex.surface.image,tex.surface.image_size);
    write_ps(regs,tex_at(0x10,-0.5f,-0.5f));
    struct Case { uint32_t color, map; std::array<uint8_t,4> want; };
    const Case cases[] = {
        {3,0x00010203,{51,102,153,255}}, {3,0x02010005,{51,102,153,255}}, {3,0x03020100,{51,102,153,255}},
        {3,0x00030102,{102,255,153,51}}, {3,0x02020202,{102,102,102,102}},
        {3,0x04000005,{0,51,51,255}}, {1,0x03020100,{0,0,0,255}}, {2,0x04050100,{0,255,255,255}},
    };
    for (const Case &c : cases) {
        // CLAMP_BORDER on every axis.
        state.pixel_samplers[0][0] = 6u | (6u << 3) | (6u << 6) | (c.color << 22);
        tex.component_map = c.map;
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(state.color_buffers[0].surface)),c.want);
    }
}

// UINT 10_10_10_2 reads its raw fields, and 32_32 is an integer format whatever its numeric flags say.
void integer_formats() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    struct Case { uint32_t format, even, odd; std::array<uint32_t,4> want; };
    const Case cases[] = {
        {0x119,0xc0300401u,0xc0300401u,{1,1,3,3}},
        {0x319,0xffd803ffu,0xffd803ffu,{~0u,uint32_t(-512),uint32_t(-3),3}},
        {0x11d,5,7,{5,7,5,7}},
        {0x31d,~0u,9,{~0u,9,~0u,9}},
    };
    for (const Case &c : cases) {
        tex.surface = fixture_surface(0x20000,c.format);
        for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,i & 4 ? c.odd : c.even);
        rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
        const auto pixels = rig.draw(tex_at(0x10,0.5f,0.5f));
        std::array<uint32_t,4> got;
        std::memcpy(got.data(),pixels.data(),16);
        if (got == c.want) continue;
        std::fprintf(stderr,"format %03X: %u %u %u %u\n",c.format,got[0],got[1],got[2],got[3]);
        assert(false);
    }
    tex.surface = fixture_surface(0x20000,0x219);
    for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,0xffd803ffu);
    rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
    tex.component_map = 0x03020100;
    for (unsigned op : {0x03,0x13})
        expect_f32(rig.draw(tex_at(op,0,0)),{1.f,-3.f/511,-1.f,-1.f/511},0,"signed RGB10 with unsigned alpha");
    // The border generator encodes signed one in two bits. Texel reads interpret that code as unsigned.
    tex.component_map = 0x00010203;
    rig.state.pixel_samplers[0][0] = 6u | (1u << 22);
    expect_f32(rig.draw(tex_at(0x13,-0.5f,0)),{0,0,0,1.f/3},0,"signed RGB10 opaque border");
}

void depth_texel_scale() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010405;
    rig.state.pixel_texture_set[0] = true;
    for (unsigned format : {0x811,0x11}) {
        tex.surface = fixture_surface(0x20000,format);
        for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,0x80abcdefu);
        rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
        const float z = 0xabcdef, s = 128;
        for (unsigned op : {0x03,0x13})
            expect_f32(rig.draw(tex_at(op,0,0)),{format == 0x811 ? z : z/16777215.f,
                format == 0x811 ? s : s/255.f,0,1},0,"depth texture scale");
    }
}

void texture_coordinate_units() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0;
    rig.state.pixel_texture_set[0] = true;
    for (unsigned dim : {1,2}) {
        tex.surface = fixture_surface(0x20000,0x80e);
        tex.surface.dim = dim;
        tex.surface.depth = dim == 2 ? 4 : 1;
        gx2::calc_surface(tex.surface);
        for (unsigned z = 0; z < tex.surface.depth; ++z) {
            std::vector<uint8_t> pixels(32*32*4);
            for (unsigned i = 0; i < 32*32; ++i) {
                const float value = i + 1024*z;
                std::memcpy(pixels.data()+i*4,&value,4);
            }
            gx2::write_level(tex.surface,0,z,pixels);
        }
        rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
        if (dim == 1) {
            for (uint32_t wrap : {1u,3u}) {
                rig.state.pixel_samplers[0][0] = wrap | (2u << 3);
                expect_f32(rig.draw(tex_at(0x13,-2.5f/32,0.5f/32)),{2,2,2,2},0,"mirrored texel center");
                rig.state.pixel_samplers[0][0] = 2u | (wrap << 3);
                expect_f32(rig.draw(tex_at(0x13,0.5f/32,-2.5f/32)),{64,64,64,64},0,"mirrored Y center");
            }
            rig.state.pixel_samplers[0][0] = 0;
            auto words = tex_at(0x13,37.5f,1.5f/32);
            words[13] &= ~(1u << 28);
            expect_f32(rig.draw(words),{63,63,63,63},0,"texel units clamp repeat");
            rig.state.pixel_samplers[0][0] = 1;
            expect_f32(rig.draw(words),{63,63,63,63},0,"texel units mirror only once");
            rig.state.pixel_samplers[0][0] = 0;
            auto mixed = tex_at(0x13,37.5f,1.5f/32);
            mixed[3] |= 1u << 10;
            mixed.insert(mixed.end(),{words[12],words[13] | (7u << 9),words[14],0});
            expect_f32(rig.draw(mixed),{48,63,63,63},0,"same sampler in normalized and texel units");
        }
        for (unsigned axis = 0; axis <= dim; ++axis) {
            auto words = tex_at(0x13,axis == 0 ? 12.5f : 12.5f/32,axis == 1 ? 20.5f : 20.5f/32,0,axis == 2 ? 0 : 4);
            words[13] &= ~(1u << (28+axis));
            expect_f32(rig.draw(words),{652,652,652,652},0,"independent texture coordinate units");
        }
        if (dim == 2) {
            auto filtered = [&](unsigned xy, unsigned z, float expected) {
                rig.state.pixel_samplers[0][0] = (xy << 9) | (xy << 12) | (z << 15);
                expect_f32(rig.draw(tex_at(0x13,0.25f,20.5f/32,0,0)),{expected,expected,expected,expected},0,"volume filter");
            };
            filtered(0,2,1160.f);
            filtered(1,1,1671.5f);
            filtered(1,0,1159.5f);
            auto border = [&](unsigned mode, unsigned linear, float z, float expected) {
                rig.state.pixel_samplers[0][0] = 2u | (mode << 6) | (linear << 9) | (linear << 12);
                expect_f32(rig.draw(tex_at(0x13,z,20.5f/32,0,0)),{expected,expected,expected,expected},0,"volume border");
            };
            border(4,0,-2.f,640.f);
            border(4,1,-2.f,320.f);
            border(5,0,-2.f,3712.f);
            border(5,1,-2.f,1856.f);
            border(7,0,-0.375f,1664.f);
            border(7,1,-0.0625f,640.f);
            border(7,0,-2.f,0.f);
            border(7,0,2.f,0.f);
            rig.state.pixel_samplers[0][0] = 5u | (4u << 3) | (2u << 6);
            expect_f32(rig.draw(tex_at(0x13,-0.25f,2.f,2)),{998,998,998,998},0,"volume offset before mirror");
        }
    }
}

void volume_mip_filter() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.surface = fixture_surface(0x20000,0x80e);
    tex.surface.dim = 2;
    tex.surface.depth = 8;
    tex.surface.mip_levels = tex.view_num_mips = 3;
    tex.view_num_slices = 1;
    tex.component_map = 0;
    gx2::calc_surface(tex.surface);
    tex.surface.mipmaps = tex.surface.image + tex.surface.image_size;
    rig.state.pixel_texture_set[0] = true;
    for (unsigned mip = 0; mip < 3; ++mip) {
        const unsigned width = 32 >> mip;
        for (unsigned z = 0; z < (8u >> mip); ++z) {
            std::vector<uint8_t> data(width*width*4);
            for (unsigned i = 0; i < width*width; ++i) {
                const float value = 100*mip + 10*z + i%width;
                std::memcpy(data.data()+i*4,&value,4);
            }
            gx2::write_level(tex.surface,mip,z,data);
        }
    }
    // At 9/16 the point slice is 4, 2 or 1. X still interpolates between adjacent texels.
    auto sample = [&](unsigned op, float lod, int bias, unsigned lo, unsigned hi, float want, unsigned mip = 1) {
        auto &sampler = rig.state.pixel_samplers[0];
        sampler[0] = (1u << 9) | (1u << 12) | (1u << 15) | (mip << 17);
        sampler[1] = lo | (hi << 10) | (uint32_t(bias) << 20);
        expect_f32(rig.draw(tex_at(op,9.f/16,lod,0,0,1)),{want,want,want,want},0,"volume mip filter");
    };
    for (unsigned op : {0x11,0x15}) {
        sample(op,0.f,0,0,1023,57.5f);
        sample(op,0.49f,0,0,1023,57.5f);
        sample(op,0.493f,0,0,1023,128.5f);
        sample(op,0.75f,0,0,1023,128.5f);
        sample(op,1.f,64,0,1023,214.f);
        sample(op,2.f,-64,0,1023,128.5f);
        sample(op,0.f,0,64,1023,128.5f);
        sample(op,2.f,0,0,64,128.5f);
        sample(op,8.f,0,0,1023,214.f);
        sample(op,2.f,0,64,1023,128.5f,0);
        sample(op,1.f,0,0,1023,126.f,2);
        sample(op,1.f,0,0,1023,128.5f);
        auto &mode = rig.state.pixel_samplers[0][0];
        mode |= 5u << 6;
        const auto words = tex_at(op,9.f/16,1.f,24u << 10,0,1);
        expect_f32(rig.draw(words),{118.5f,118.5f,118.5f,118.5f},0,"volume mip offset before mirror");
    }
    auto words = tex_at(0x11,9.f/16,0.f,31u << 10,0,1);
    words[13] |= 16u << 21;
    expect_f32(rig.draw(words),{118.5f,118.5f,118.5f,118.5f},0,"volume mip instruction bias and half offset");
}

void array_layers() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.surface = fixture_surface(0x20000,0x80e);
    tex.surface.dim = 5;
    tex.surface.depth = tex.view_num_slices = 4;
    tex.view_num_mips = 1;
    tex.component_map = 0;
    gx2::calc_surface(tex.surface);
    rig.state.pixel_texture_set[0] = true;
    for (unsigned i = 0; i < 4; ++i) {
        std::vector<uint8_t> data(32*32*4);
        const float value = i + 1;
        for (size_t j = 0; j < data.size(); j += 4) std::memcpy(data.data()+j,&value,4);
        gx2::write_level(tex.surface,0,i,data);
    }
    auto sample = [&](unsigned op, float z, bool norm, unsigned wrap, float want, unsigned offset = 0) {
        rig.state.pixel_samplers[0][0] = wrap << 6;
        auto words = tex_at(op,z,0.5f,offset << 10,0);
        if (!norm) words[13] &= ~(1u << 30);
        expect_f32(rig.draw(words),{want,want,want,want},0,"array layer");
    };
    for (unsigned op = 0x10; op <= 0x17; ++op) {
        sample(op,0.65f,true,0,3);
        sample(op,0.5f,false,0,1);
        sample(op,0.75f,false,0,1);
        sample(op,0.75f,false,0,2,2);
        sample(op,1.f,true,0,1);
        sample(op,1.f,true,2,4);
        sample(op,1.f,true,6,0);
    }
    tex.component_map = 0x00040405;
    for (unsigned op : {0x18,0x1b,0x1c,0x1f}) {
        rig.state.pixel_samplers[0][0] = (6u << 6) | (VK_COMPARE_OP_GREATER << 26);
        auto words = tex_at(op,0.75f,1.5f,0,0,1);
        words[13] &= ~(1u << 30);
        expect_f32(rig.draw(words),{1,0,0,1},0,"array depth layer");
        words[10] = f(4.f);
        expect_f32(rig.draw(words),{1,0,0,1},0,"array depth border");
    }
}

// Packed texels read c / (2^bits - 1).
void packed_precision() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    struct Case { uint32_t format, texel; std::array<float,4> want; };
    const Case cases[] = {
        {0x08,23u | (49u << 5) | (19u << 11),{23/31.f,49/63.f,19/31.f,23/31.f}},
        {0x0a,23u | (17u << 5) | (7u << 10) | (1u << 15),{23/31.f,17/31.f,7/31.f,1}},
        {0x09,23u | (17u << 5) | (49u << 10),{23/31.f,17/31.f,49/63.f,23/31.f}},
        {0x0b,7u | (11u << 4) | (2u << 8) | (13u << 12),{7/15.f,11/15.f,2/15.f,13/15.f}},
        {0x0c,1u | (23u << 1) | (17u << 6) | (7u << 11),{1,23/31.f,17/31.f,7/31.f}},
    };
    for (const Case &c : cases) {
        tex.surface = fixture_surface(0x20000,c.format);
        for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,c.texel * 0x10001u);
        rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
        const bool floats = rig.resources.native_packed_format(c.format,VK_FORMAT_R8G8B8A8_UNORM) == VK_FORMAT_R32G32B32A32_SFLOAT;
        // LD, since some drivers filter packed formats at 8 bits.
        expect_f32(rig.draw(tex_at(0x03,0,0)),c.want,floats ? 0 : 0x1p-24f,"packed texel");
        if (c.format == 8 || c.format == 0x0a) {
            tex.component_map = 0x01020001;
            const std::array<float,4> swizzled{c.want[1],c.want[2],c.want[0],c.want[1]};
            for (unsigned op : {0x03,0x13})
                expect_f32(rig.draw(tex_at(op,0,0)),swizzled,op == 0x03 ? 0x1p-24f : 1.f/255,"swizzled packed point read");
            tex.component_map = 0x00010203;
        }
    }
}

// A custom border takes the precision of the format: normalized channels round to their bits, integer channels
// take round(b * max) of the clamped value and 32-bit integer channels read 0. Two-channel formats hold the
// border alpha in their second channel. Format 0x0C stores red in its low bit.
void border_formats() {
    AluRig rig;
    const uint32_t borders[4] = {f(0.25f),f(0.5f),f(0.75f),f(1)};
    rig.regs.ps_borders = borders;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    rig.state.pixel_samplers[0][0] = 6u | (6u << 3) | (6u << 6) | (3u << 22);
    struct Case { uint32_t format; std::array<uint32_t,4> want; };
    const Case cases[] = {
        {0x08,{f(8/31.f),f(32/63.f),f(23/31.f),f(8/31.f)}},
        {0x0c,{0,f(16/31.f),f(23/31.f),f(1)}},
        {0x07,{f(64/255.f),f(1),f(64/255.f),f(1)}},
        {0x11a,{64,128,191,255}},
        {0x31a,{32,64,95,127}},
        {0x122,{0,0,0,0}},
    };
    for (const Case &c : cases) {
        tex.surface = fixture_surface(0x20000,c.format);
        rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
        const auto pixels = rig.draw(tex_at(0x10,-0.5f,0.5f));
        std::array<uint32_t,4> got;
        std::memcpy(got.data(),pixels.data(),16);
        if (got == c.want) continue;
        std::fprintf(stderr,"border of format %03X: %08x %08x %08x %08x\n",c.format,got[0],got[1],got[2],got[3]);
        assert(false);
    }
}

// Devices without customBorderColorWithoutFormat create custom borders for the view format, and devices
// without custom borders take an integer border in the shader.
void custom_border_view_format() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    // CLAMP_BORDER on every axis with a custom border.
    const uint32_t words[3] = {6u | (6u << 3) | (6u << 6) | (3u << 22), 0, 0};
    const auto resolved = resources.resolve_sampler(words,false,false,true,true,0x00010203u,{64,128,191,255},true,
                                                    VK_FORMAT_R8G8B8A8_UINT);
    if (!device.custom_border_color) {
        assert(!resolved.hw_border && resolved.soft_border);
        return;
    }
    assert(resolved.hw_border && !resolved.soft_border);
    assert(resolved.key.format == (device.custom_border_color_without_format ? VK_FORMAT_UNDEFINED : VK_FORMAT_R8G8B8A8_UINT));
    resources.sampler(resolved.key);
    const auto packed = resources.resolve_sampler(words,true,false,false,true,0x00010203u,
                                                  {f(0.25f),f(0.5f),f(0.75f),0},true,VK_FORMAT_B5G6R5_UNORM_PACK16);
    assert(packed.hw_border && packed.key.format == VK_FORMAT_B5G6R5_UNORM_PACK16);
    resources.sampler(packed.key);
}

// A lane that selects a channel the format does not store reads channel k mod n, in texels and in borders.
void missing_channels() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    const uint32_t borders[4] = {f(0.2f),f(0.4f),f(0.6f),f(1)};
    regs.ps_borders = borders;
    auto state = triangle_state(regs);
    auto &tex = state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    state.pixel_texture_set[0] = true;
    struct Case { uint32_t format, word, map; float u; std::array<uint8_t,4> want; };
    // Selectors 6 and 7 read the words 1 and 0, which a float view takes as 0.
    const Case cases[] = {
        {0x01,0x33333333u,0x00010203,0.5f,{51,51,51,51}}, {0x07,0x66336633u,0x00010203,0.5f,{51,102,51,102}},
        {0x01,0x66666666u,0x00010203,-0.5f,{51,51,51,51}}, {0x01,0x33333333u,0x00070605,0.5f,{51,0,0,255}},
        {0x01,0x66666666u,0x04000005,-0.5f,{0,255,255,255}},
        {0x07,0x66336633u,0x01000400,-0.5f,{51,102,0,102}},
        {0x09,0xffe0ffe0u,0x00010203,0.5f,{0,255,255,0}},
    };
    for (const Case &c : cases) {
        tex.component_map = c.map;
        tex.surface = fixture_surface(0x20000,c.format);
        for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,c.word);
        resources.invalidate(tex.surface.image,tex.surface.image_size);
        // CLAMP_BORDER on every axis with the custom border.
        state.pixel_samplers[0][0] = 6u | (6u << 3) | (6u << 6) | (3u << 22);
        write_ps(regs,tex_at(0x10,c.u,0.5f));
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(state.color_buffers[0].surface)),c.want);
    }
}

// GET_TEXTURE_RESINFO returns a zero size for a mip outside the view.
void resinfo_out_of_range() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.surface = fixture_surface(0x20000,0x1a);
    tex.surface.mip_levels = 2;
    gx2::calc_surface(tex.surface);
    tex.surface.mipmaps = tex.surface.image + tex.surface.image_size;
    tex.view_num_mips = 2;
    tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    auto bits = [](const std::vector<uint8_t> &pixels) {
        std::array<uint32_t,4> out;
        std::memcpy(out.data(),pixels.data(),16);
        return out;
    };
    // The mip is 0 from source select 4, or the bits of 2.0 in R1.y.
    assert((bits(rig.draw(tex_at(0x05,0,0))) == std::array<uint32_t,4>{32,32,0,1}));
    assert((bits(rig.draw(tex_at(0x05,0,0,0,4,5))) == std::array<uint32_t,4>{16,16,0,1}));
    for (const auto &[w, want] : {std::pair{4u,std::array<uint32_t,4>{32,32,0,2}}, std::pair{1u,std::array<uint32_t,4>{0,0,0,2}}}) {
        const auto got = bits(rig.draw(tex_at(0x04,0,2,0,4,w)));
        if (got == want) continue;
        std::fprintf(stderr,"RESINFO mip select %u: %u %u %u %u\n",w,got[0],got[1],got[2],got[3]);
        assert(false);
    }
    tex.view_num_mips = 1;
    const float black[4] = {};
    const auto supported = rig.resources.supported_samples(VK_FORMAT_R8G8B8A8_UNORM,VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    for (unsigned aa : {1u,2u}) {
        const unsigned samples = 1u << aa;
        if (!(supported & samples)) continue;
        tex.surface = fixture_surface(0x50000+aa*0x10000,0x1a,aa);
        rig.raster.clear_color(tex.surface,0,0,black);
        assert((bits(rig.draw(tex_at(0x04,0,0))) == std::array<uint32_t,4>{32,32,0,1}));
        assert((bits(rig.draw(tex_at(0x04,0,0,0,4,5))) == std::array<uint32_t,4>{0,0,0,1}));
        assert((bits(rig.draw(tex_at(0x05,0,0,0,4,5))) == std::array<uint32_t,4>{32,32,0,samples}));
        assert((bits(rig.draw(tex_at(0x05,0,2,0,4,1))) == std::array<uint32_t,4>{0,0,0,samples}));
    }
}

void texture_zero_selects() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.surface = fixture_surface(0x20000);
    tex.view_num_mips = tex.view_num_slices = 1;
    rig.state.pixel_texture_set[0] = true;
    for (unsigned op : {0x03,0x13}) {
        for (uint32_t mask : {0x06070405u,0x07060504u,0x06070405u}) {
            tex.component_map = mask;
            const auto pixels = rig.draw(tex_at(op,0,0));
            const std::array<uint32_t,4> expected = {0,0,mask == 0x07060504u ? f(1) : 0,mask == 0x06070405u ? f(1) : 0};
            assert(std::memcmp(pixels.data(),expected.data(),16) == 0);
        }
    }
    rig.state.pixel_texture_set[0] = false;
    for (uint32_t op : {9,10,13,14}) {
        auto words = tex_at(op,2.f,3.f);
        words[13] = 1u | ((1u | (7u << 3) | (5u << 6) | (4u << 9)) << 9) | (15u << 28);
        words[4] = 1u << 15;
        expect_f32(rig.draw(words),{0,3,1,0},0,"TEX zero result selectors");
        auto &tex = rig.state.pixel_textures[0];
        rig.state.pixel_texture_set[0] = true;
        tex.view_num_mips = tex.view_num_slices = 1;
        for (unsigned format : {0x11a,0x1a,0x31a,0x11a}) {
            tex.surface = fixture_surface(0x20000,format);
            const auto pixels = rig.draw(words);
            const std::array<uint32_t,4> want{0,f(3),op == 9 || format == 0x1a ? f(1) : 1u,0};
            assert(std::memcmp(pixels.data(),want.data(),16) == 0);
        }
        rig.state.pixel_texture_set[0] = false;
    }
}

void fragment_position_w() {
    AluRig rig;
    constexpr uint32_t fetch = fs+0x100, shader = vs+0x100, data = positions+0x100;
    std::memcpy(ram+fetch,ram+fs,rig.regs.fs_size);
    std::memcpy(ram+shader,ram+vs,rig.regs.vs_size);
    gpu_word(fetch+20,(0x23u << 22) | (1 << 12) | (2 << 15) | (3 << 18));
    gpu_word(shader+12,export_rgba);
    unsigned n = 0;
    for (float v : {-2.f,-2.f,0.f,2.f, 6.f,-2.f,0.f,2.f, -2.f,6.f,0.f,2.f}) st32(data+4*n++,f(v));
    rig.state.fetch_shader = fetch;
    rig.state.vertex_shader = shader;
    rig.state.attrib_buffers[0] = {data,48,16};
    rig.regs.ps[2] = (1u << 28) | (1u << 8) | 1;
    expect_f32(rig.draw({0,export_rgba | 0x6dbu}),{2,2,2,2},0,"fragment position W");
}

void native_texture_views() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    rig.state.pixel_texture_set[0] = true;
    for (unsigned format : {1,5,8,0x1a,0x21a,0x806,0x816,0x81e,0x820,0x823}) {
        tex.surface = fixture_surface(0x20000,format);
        for (unsigned map : {0x00010203u,0x01000201u,0x06070405u}) {
            tex.component_map = map;
            assert(rig.resources.classify(tex) == gx2::abi::ViewClass{});
        }
    }
    tex.component_map = 0x00010203;
    for (unsigned format : {1,0x806,0x10d,0x81e,0x820,0x823}) {
        tex.surface = fixture_surface(0x20000,format);
        auto &rejected = latte::feature_stats().features[{"unsupported GX2 shadow texture format",0}];
        const auto before = rejected;
        write_ps(rig.regs,tex_at(0x1b,0,0));
        rig.raster.draw(rig.state,4,3,0,0,0,1);
        rig.raster.flush();
        assert(rejected == before + 1);
    }
}

void cube_face_index() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.surface = fixture_surface(0x20000);
    tex.surface.dim = 3;
    tex.surface.depth = tex.view_num_slices = 6;
    gx2::calc_surface(tex.surface);
    tex.view_num_mips = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    for (unsigned face = 0; face < 6; ++face)
        gx2::write_level(tex.surface,0,face,std::vector<uint8_t>(32*32*4,face*51));
    expect_f32(rig.draw(tex_at(0x03,0,0,0,5)),{0.2f,0.2f,0.2f,0.2f},0x1p-26f,"integer cube face load");
    std::vector<uint8_t> ramp(32*32*4);
    for (unsigned i = 0; i < ramp.size(); ++i) ramp[i] = ((i / 4) % 32) * 8;
    gx2::write_level(tex.surface,0,0,ramp);
    rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
    const float filtered = 34.f/255;
    expect_f32(rig.draw(tex_at(0x0F,1.f+4.751f/32,1.5f)),{filtered,filtered,filtered,filtered},1.f/255,"cube gather with point sampler");
    const float boundary = 160.f/255;
    expect_f32(rig.draw(tex_at(0x13,1.625f,1.5f)),{boundary,boundary,boundary,boundary},0x1p-24f,"cube interior texel boundary");
    for (float index : {1.75f,1.984375f,1.9921875f,2.f}) {
        const float expected = index < 1.9921875f ? 0.2f : 0.4f;
        expect_f32(rig.draw(tex_at(0x13,index,1.5f,0,0)),{expected,expected,expected,expected},0x1p-25f,"cube face index");
    }
}

void gather_filter_precision() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    for (unsigned format : {0x1a,0x21a}) {
        tex.surface = fixture_surface(0x20000,format);
        gpu_word(tex.surface.image,format == 0x1a ? 0u : 0x81u);
        gpu_word(tex.surface.image+4,format == 0x1a ? 255u : 127u);
        rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
        const float want = format == 0x1a ? 1.f/64 : -1.f + 2.f/64;
        rig.state.pixel_samplers[0][0] = 0;
        expect_f32(rig.draw(tex_at(0x0f,(0.5f+1.f/64)/32,0.5f/32)),{want,0,0,0},0,"8-bit gather precision");
        rig.state.pixel_samplers[0][0] = 4 | (4 << 3) | (1 << 9) | (1 << 12);
        expect_f32(rig.draw(tex_at(0x13,(0.5f+1.f/64)/32,0.5f/32)),{want,0,0,0},0,"8-bit border precision");
        rig.state.pixel_samplers[0][0] = (1 << 9) | (1 << 12);
        expect_f32(rig.draw(tex_at(0x13,(0.5f+1.f/64)/32,0.5f/32)),{want,0,0,0},1.f/255,"8-bit native filter precision");
    }
    rig.state.pixel_samplers[0][0] = 4 | (4 << 3) | (1 << 9) | (1 << 12);
    tex.surface = fixture_surface(0x20000,0x1a);
    gpu_word(tex.surface.image,0);
    gpu_word(tex.surface.image+4,1);
    rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
    expect_f32(rig.draw(tex_at(0x13,(0.5f+4.f/64)/32,0.5f/32)),{1.f/(16*255),0,0,0},0x1p-30f,
               "fractional UNORM8 border sample");
    for (unsigned format : {1,0x201}) {
        tex.surface = fixture_surface(0x20000,format);
        gpu_word(tex.surface.image,format == 1 ? 255u : 127u);
        rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
        const float want = 0.5f + 1.f/64;
        expect_f32(rig.draw(tex_at(0x13,1.f/64/32,0.5f/32)),{want,want,want,want},0,"scalar half border");
    }
}

void normalized_filters() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.surface = fixture_surface(0x20000,5);
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0;
    rig.state.pixel_texture_set[0] = true;
    rig.state.pixel_samplers[0][0] = (1u << 9) | (1u << 12);
    for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,0xffff0000u);
    for (float c : {1.f/64,15.f/64,0.25f,0.5f}) {
        expect_f32(rig.draw(tex_at(0x13,(0.5f+c)/32,0.5f/32)),{c,c,c,c},1.f/65535,"UNORM16 linear filter");
    }
    gpu_word(tex.surface.image,3112u);
    rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
    rig.state.pixel_samplers[0][0] = 0;
    const float c = 3112.f / 65535.f;
    expect_f32(rig.draw(tex_at(0x13,0,0)),{c,c,c,c},0x1p-28f,"UNORM16 point precision");
    rig.state.pixel_samplers[0][0] = (1u << 9) | (1u << 12);
    for (unsigned format : {0x205,0x0c,0x19}) {
        tex.surface = fixture_surface(0x20000,format);
        tex.component_map = format == 0x0c ? 0x01010101 : 0;
        if (format == 0x19) {
            gpu_word(tex.surface.image,0);
            gpu_word(tex.surface.image+4,1023);
        } else {
            gpu_word(tex.surface.image,format == 0x205 ? 0x7fff0000 : 62u << 16);
        }
        rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
        expect_f32(rig.draw(tex_at(0x13,0.75f/32,0.5f/32)),{0.25f,0.25f,0.25f,0.25f},1.f/255,"normalized linear filter");
    }
    tex.surface = fixture_surface(0x20000,0x08);
    gpu_word(tex.surface.image,0x07e0f81fu);
    rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
    tex.component_map = 0x01000201;
    expect_f32(rig.draw(tex_at(0x13,0.75f/32,0.5f/32)),{0.25f,0.75f,0.75f,0.25f},1.f/255,"swizzled RGB565 filter");
    tex.component_map = 0x00010200;
    expect_f32(rig.draw(tex_at(0x13,0.75f/32,0.5f/32)),{0.75f,0.25f,0.75f,0.75f},1.f/255,"remapped RGB565 filter");
}

void filtered_depth_comparison() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0;
    rig.state.pixel_texture_set[0] = true;
    rig.state.pixel_samplers[0][0] = (VK_COMPARE_OP_LESS << 26) | (1u << 9) | (1u << 12);
    for (unsigned format : {5,0x11}) {
        tex.surface = fixture_surface(0x20000,format);
        for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,0);
        gpu_word(tex.surface.image,format == 5 ? 0xffffu : 0xffffffu);
        rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
        const float d = 0.75f * 0.75f;
        expect_f32(rig.draw(tex_at(0x1b,0.75f/32,0.75f/32)),{d,d,d,d},0,"filtered depth comparison");
    }
}

void float_texture_bits() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    auto check = [&](uint32_t format, uint32_t word, float expected) {
        tex.surface = fixture_surface(0x20000,format);
        gpu_word(tex.surface.image,word);
        rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
        for (unsigned op : {0x03,0x13}) {
            uint32_t got;
            std::memcpy(&got,rig.draw(tex_at(op,0,0)).data(),4);
            if (std::isnan(expected)) assert(std::isnan(std::bit_cast<float>(got)));
            else assert(got == f(expected));
        }
    };
    check(0x806,0x7e15,NAN);
    check(0x806,0xbc00,-1.f);
    check(0x80e,0x7fc01234,NAN);
    for (unsigned format : {0x80e,0x81e,0x823}) check(format,0x80800001,std::bit_cast<float>(0x80800001u));
}

// RESINFO of a 1D texture returns no height.
void resinfo_1d() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    tex.view_num_slices = 1;
    tex.surface = fixture_surface(0x20000,0x1a);
    tex.surface.dim = 0;
    tex.surface.height = 1;
    gx2::calc_surface(tex.surface);
    gpu_word(tex.surface.image,0xffffffffu);
    rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
    rig.state.pixel_samplers[0][0] = 6u | (6u << 3);
    expect_f32(rig.draw(tex_at(0x13,0.5f/32,-2.f)),{1,1,1,1},0,"1D ignores Y border");
    expect_f32(rig.draw(tex_at(0x13,-2.f,0.5f)),{0,0,0,0},0,"1D keeps X border");
    std::array<uint32_t,4> got;
    std::memcpy(got.data(),rig.draw(tex_at(0x04,0,0)).data(),16);
    assert((got == std::array<uint32_t,4>{32,0,0,1}));

    // The Y result for a 1D array counts visible layers, even for a slice view.
    tex.surface.dim = 4;
    tex.surface.depth = 8;
    gx2::calc_surface(tex.surface);
    for (uint32_t count : {8u, 3u, 1u}) {
        tex.view_first_slice = count == 8 ? 0 : 2;
        tex.view_num_slices = count;
        std::memcpy(got.data(),rig.draw(tex_at(0x04,0,2,0,4,4)).data(),16);
        assert((got == std::array<uint32_t,4>{32,count,0,1}));
        std::memcpy(got.data(),rig.draw(tex_at(0x04,0,2,0,4,1)).data(),16);
        assert((got == std::array<uint32_t,4>{0,0,0,1}));
    }
}

// TEX leaves a lane with DST_SEL 6 unchanged.
void tex_dst_sel6() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    tex.surface = fixture_surface(0x20000,0x01);
    for (uint32_t i = 0; i < tex.surface.image_size; i += 4) gpu_word(tex.surface.image+i,~0u);
    rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
    // SAMPLE writes R0, then a second SAMPLE writes R0 with DST_SEL (6, 1, 6, 0).
    auto words = tex_at(0x10,0.5f,0.5f);
    words[3] |= 1u << 10;
    words.insert(words.end(),{words[12], (6u | (5u << 3) | (6u << 6) | (4u << 9)) << 9 | (0xfu << 28), words[14], 0});
    const auto pixels = rig.draw(words);
    std::array<uint32_t,4> got;
    std::memcpy(got.data(),pixels.data(),16);
    const std::array<uint32_t,4> want{f(1),f(1),f(1),0};
    if (got != want) {
        std::fprintf(stderr,"DST_SEL 6: %08x %08x %08x %08x\n",got[0],got[1],got[2],got[3]);
        assert(false);
    }
}

// GATHER4 of a color format with more than one channel returns a bilinear sample at level 0, or the nearest
// texel for integer formats.
void gather4_filters() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    rig.state.pixel_samplers[0][0] = 0;
    // Texel (x, y) holds (x, y, 0, 7). (1.25, 1.75) texels sit 3/4 of the way from texel 0 to 1 across and 1/4
    // of the way from texel 1 to 2 down; texel (1, 1) is the nearest.
    for (const uint32_t format : {0x23u, 0x11au}) {
        tex.surface = fixture_surface(0x20000,format);
        const uint32_t bytes = format == 0x23u ? 16 : 4;
        for (uint32_t y = 0; y < 32; ++y)
            for (uint32_t x = 0; x < 32; ++x) {
                const uint32_t at = tex.surface.image + bytes*(y*tex.surface.pitch + x);
                if (format == 0x23u) {
                    for (uint32_t k = 0; k < 4; ++k) gpu_word(at + 4*k,f(std::array{float(x),float(y),0.f,7.f}[k]));
                } else {
                    gpu_word(at,x | (y << 8) | (7u << 24));
                }
            }
        rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
        const auto pixels = rig.draw(tex_at(0x0F,1.25f/32,1.75f/32));
        std::array<uint32_t,4> got;
        std::memcpy(got.data(),pixels.data(),16);
        const std::array<uint32_t,4> want = format == 0x23u ? std::array{f(0.75f),f(1.25f),0u,f(7)}
                                                             : std::array<uint32_t,4>{1,1,0,7};
        if (got == want) continue;
        std::fprintf(stderr,"GATHER4 format %03X: %08x %08x %08x %08x\n",format,got[0],got[1],got[2],got[3]);
        assert(false);
    }
    // The filter rounds the position to 1/64 texel and takes its taps from the rounded position: 1.8 texels
    // weighs texel 2 by 19/64, and 2.495 texels rounds onto texel 2.
    tex.surface = fixture_surface(0x20000,0x23);
    for (uint32_t y = 0; y < 32; ++y)
        for (uint32_t x = 0; x < 32; ++x)
            for (uint32_t k = 0; k < 4; ++k)
                gpu_word(tex.surface.image + 16*(y*tex.surface.pitch + x) + 4*k,f(std::array{float(x),float(y),0.f,7.f}[k]));
    rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
    expect_f32(rig.draw(tex_at(0x0F,1.8f/32,2.495f/32)),{1 + 19/64.f,2,0,7},0,"GATHER4 filter weights");
    // The same through CLAMP_BORDER with a custom border, which devices without custom borders filter in the shader.
    const uint32_t borders[4] = {f(0.25f),f(0.5f),f(0.75f),f(1)};
    rig.regs.ps_borders = borders;
    rig.state.pixel_samplers[0][0] = 6u | (6u << 3) | (6u << 6) | (3u << 22);
    expect_f32(rig.draw(tex_at(0x0F,1.8f/32,2.495f/32)),{1 + 19/64.f,2,0,7},0,"GATHER4 filter weights in border mode");
    rig.state.pixel_samplers[0][0] = 0;
    rig.regs.ps_borders = nullptr;
}

// A point sample in CLAMP_HALF_BORDER (4) or MIRROR_ONCE_HALF_BORDER (5) reads the edge texel past the edge, and
// mode 5 mirrors the texel index: u = -0.75 on 32 texels reads texel 23.
void half_border_points() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    tex.surface = fixture_surface(0x20000,0x0e);
    for (uint32_t y = 0; y < 32; ++y)
        for (uint32_t x = 0; x < 32; ++x) gpu_word(tex.surface.image + 4*(y*tex.surface.pitch + x),f(float(x + 1)));
    rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
    for (const auto &[mode, u, want] : {std::tuple{4u,1.5f,32.f}, std::tuple{5u,1.5f,32.f}, std::tuple{5u,-0.75f,24.f}}) {
        rig.state.pixel_samplers[0][0] = mode | (mode << 3) | (mode << 6);
        expect_f32(rig.draw(tex_at(0x10,u,0.5f)),{want,want,want,want},0,"half border point");
    }
    // The texel index rounds u * width before it adds the offset: 0.7f * 10 is 7.0, and the -3 texel offset
    // reads texel 4 (value 5), where a fused 6.99999988 - 3 would read texel 3.
    tex.surface.width = 10;
    gx2::calc_surface(tex.surface);
    for (uint32_t y = 0; y < 32; ++y)
        for (uint32_t x = 0; x < 10; ++x) gpu_word(tex.surface.image + 4*(y*tex.surface.pitch + x),f(float(x + 1)));
    rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
    rig.state.pixel_samplers[0][0] = 4u | (4u << 3) | (4u << 6);
    expect_f32(rig.draw(tex_at(0x10,0.7f,0.5f,uint32_t(-6) & 31u)),{5,5,5,5},0,"half border point offset");
}

// LD offsets are in half texels like SAMPLE ones, but an odd offset reads offset >> 1 texels away: from
// texel 5, offsets 1, 3, -1 and -3 read texels 5, 6, 4 and 3.
void ld_odd_offsets() {
    AluRig rig;
    auto &tex = rig.state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    rig.state.pixel_texture_set[0] = true;
    tex.surface = fixture_surface(0x20000,0x0e);
    for (uint32_t y = 0; y < 32; ++y)
        for (uint32_t x = 0; x < 32; ++x) gpu_word(tex.surface.image + 4*(y*tex.surface.pitch + x),f(float(x)));
    rig.resources.invalidate(tex.surface.image,tex.surface.image_size);
    for (const auto &[offset, want] : {std::pair{1,5.f}, std::pair{3,6.f}, std::pair{-1,4.f}, std::pair{-3,3.f}}) {
        const auto pixels = rig.draw(tex_at(0x03,std::bit_cast<float>(5),0,uint32_t(offset) & 31u));
        expect_f32(pixels,{want,want,want,want},0,"LD odd offset");
    }
    for (uint32_t op : {0x13u, 0x17u}) {
        expect_f32(rig.draw(tex_at(op,(5.f - 1.f/128)/32,0.5f)),{4,4,4,4},0,"LZ below texel boundary");
        expect_f32(rig.draw(tex_at(op,(5.f + 1.f/128)/32,0.5f)),{5,5,5,5},0,"LZ above texel boundary");
    }
}

// MIRROR_ONCE_HALF_BORDER (5) and MIRROR_ONCE_BORDER (7) mirror [-1, 0] onto [0, 1] before the border.
// Linear taps past the edge in mode 5 take half the border, as in CLAMP_HALF_BORDER (4).
void mirror_once_borders() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    auto &tex = state.pixel_textures[0];
    tex.view_num_mips = tex.view_num_slices = 1;
    state.pixel_texture_set[0] = true;
    tex.surface = fixture_surface(0x20000);
    // Column x holds (8x + 4, 0, 0, 255).
    for (uint32_t y = 0; y < 32; ++y)
        for (uint32_t x = 0; x < 32; ++x)
            gpu_word(tex.surface.image + 4*(y*tex.surface.pitch + x),(8*x + 4) | (255u << 24));
    resources.invalidate(tex.surface.image,tex.surface.image_size);
    tex.component_map = 0x00010203;
    struct Case { uint32_t mode; bool linear; float u; uint8_t red; };
    const Case cases[] = {
        {7,false,-2.5f/32,20}, {7,false,-1.25f,0}, {7,true,-0.25f/32,4}, {7,true,-1.25f,0},
        {5,false,-2.5f/32,20}, {5,true,-2.5f/32,20}, {5,true,-1.25f,126}, {4,true,1.25f,126},
    };
    for (const Case &c : cases) {
        // Opaque black border; y and z clamp to the last texel.
        state.pixel_samplers[0][0] = c.mode | (2u << 3) | (2u << 6) | (c.linear ? (1u << 9) | (1u << 12) : 0u) | (1u << 22);
        write_ps(regs,tex_at(0x10,c.u,0.5f/32));
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(state.color_buffers[0].surface)),{c.red,0,0,255});
    }
    // Linear magnification with point minification: SAMPLE_L at LOD 0 blends texels 0 and 1 at their shared edge,
    // and at LOD 1 picks texel 1.
    state.pixel_samplers[0][0] = 7 | (2u << 3) | (2u << 6) | (1u << 9) | (1u << 17) | (1u << 22);
    state.pixel_samplers[0][1] = 64u << 10;
    for (const auto &[lod, red] : {std::pair{4u,uint8_t(8)}, std::pair{5u,uint8_t(12)}}) {
        write_ps(regs,tex_at(0x11,1/32.f,0.5f/32,0,4,lod));
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(state.color_buffers[0].surface)),{red,0,0,255});
    }
}

// Odd TEX offsets move the coordinates by half a texel of the sampled level, not of level 0.
void mip_half_texel_offsets() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    // Texel x of the 32x32 level 0 and of the 16x16 level 1 holds x & 1.
    auto &tex = state.pixel_textures[0];
    tex.surface = fixture_surface(0x20000,0xe);
    tex.surface.mip_levels = 2;
    gx2::calc_surface(tex.surface);
    tex.surface.mipmaps = tex.surface.image + tex.surface.image_size;
    for (uint32_t y = 0; y < 32; ++y)
        for (uint32_t x = 0; x < 32; ++x) gpu_word(tex.surface.image + 4*(y*tex.surface.pitch + x),f(float(x & 1)));
    const uint32_t pitch1 = tex.surface.mipmap_size / 4 / 16;
    for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 16; ++x) gpu_word(tex.surface.mipmaps + 4*(y*pitch1 + x),f(float(x & 1)));
    resources.invalidate(tex.surface.image,tex.surface.image_size);
    resources.invalidate(tex.surface.mipmaps,tex.surface.mipmap_size);
    tex.view_num_mips = 2;
    tex.view_num_slices = 1;
    tex.component_map = 0x00040405;
    state.pixel_texture_set[0] = true;
    // Point filters with a maximum LOD of one.
    state.pixel_samplers[0][0] = 1u << 17;
    state.pixel_samplers[0][1] = 64u << 10;
    const auto &out = state.color_buffers[0].surface;
    // SAMPLE_L at LOD 1 (select 5): +0.5 texel moves 0.6 to texel 1, -0.5 moves 1.4 to texel 0.
    struct Case { float u; uint32_t half; uint8_t red; };
    for (const Case &c : {Case{0.6f,1,255}, Case{1.4f,31,0}}) {
        write_ps(regs,tex_at(0x11,c.u/16,0.5f/16,c.half,4,5));
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(out)),{c.red,0,0,255});
    }
    // Sample either side of the nearest-mip transition without relying on the driver's tie rule.
    for (auto [level,red] : {std::pair{0.49f,255u},std::pair{0.51f,0u}}) {
        write_ps(regs,tex_at(0x11,0.6f/16,level,0,4,1));
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(out)),{uint8_t(red),0,0,255});
    }
    // A MAX_LOD of 0, or no mip filter, samples level 0 at LOD 1, where +0.5 texel moves 0.3 to 0.8, still texel 0.
    for (const auto &sampler : {std::array<uint32_t,2>{1u << 17, 0}, std::array<uint32_t,2>{0, 64u << 10}}) {
        state.pixel_samplers[0][0] = sampler[0];
        state.pixel_samplers[0][1] = sampler[1];
        write_ps(regs,tex_at(0x11,0.3f/32,0.5f/32,1,4,5));
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        expect_rgba(rec.readback(resources.drawn_color(out)),{0,0,0,255});
    }
    state.pixel_samplers[0][0] = 1u << 17;
    state.pixel_samplers[0][1] = 64u << 10;
    // R1 = gl_FragCoord, and SAMPLE reads (R1.xy + 0.2) / 16, which computes LOD 1. Pixel x lands at x + 0.7
    // on level 1, which +0.5 texel moves to texel x + 1.
    regs.ps[2] = (1u << 8) | (1u << 10);
    write_ps(regs,{
        3, (8u << 26) | (5u << 18), 10, 1u << 23, 0, export_rgba,
        alu_w0(1,0,253,0,false), alu_op2(0x00,2,0), alu_w0(1,1,253,0,true), alu_op2(0x00,2,1), f(0.2f), 0,
        alu_w0(2,0,253,0,false), alu_op2(0x01,2,0), alu_w0(2,1,253,0,true), alu_op2(0x01,2,1), f(1/16.f), 0,
        0, 0,
        0x10 | (2u << 16), (0x688u << 9) | (0xfu << 28), 1u | (1u << 23) | (4u << 26) | (4u << 29), 0,
    });
    raster.draw(state,4,3,0,0,0,1);
    raster.flush();
    const auto pixels = rec.readback(resources.drawn_color(out));
    assert(pixels.size() == 32*32*4);
    for (size_t i = 0; i < pixels.size(); i += 4) {
        const uint8_t red = (i/4 % 32 + 1) & 1 ? 255 : 0;
        if (pixels[i] != red || pixels[i+1] || pixels[i+2] || pixels[i+3] != 255) {
            std::fprintf(stderr,"pixel %zu is %u,%u,%u,%u, expected %u,0,0,255\n",i/4,pixels[i],pixels[i+1],pixels[i+2],pixels[i+3],red);
            assert(false);
        }
    }
}
}

void hardware_measurements(latte::Processor &cp) {
    hw::transcendental_turns();
    hw::flat_rectangles();
    hw::packed_vertex_formats();
    hw::raw_r32_vertex_format();
    hw::vertex_resource_format();
    hw::missing_vertex_components();
    hw::endian_8in64_vertex_fetch();
    hw::packed_vertex_lanes();
    hw::exact_normalized_vertex_lanes();
    hw::exact_half_vertex_lanes();
    hw::vertex_element_bounds();
    hw::vertex_address_alignment();
    hw::vertex_fetch_index_modes();
    hw::indexed_vertex_clause();
    hw::odd_index_address();
    hw::rasterized_primitive_restart();
    hw::signed_normalized_modes();
    hw::alpha_to_mask();
    hw::tex_lod_bias();
    hw::compare_results();
    hw::unorm_compare_refs();
    hw::blend_bypass(cp);
    hw::predicate_destination();
    hw::nop_destination();
    hw::mova_destination();
    hw::shift_counts();
    hw::source_modifiers();
    hw::literal_bits();
    hw::conditional_moves();
    hw::fract_rounding();
    hw::sin_cos_range();
    hw::unary_special_inputs();
    hw::int_to_float_rounding();
    hw::zero_operand_products();
    hw::unfused_products();
    hw::dot4_output_modifiers();
    hw::output_modifiers();
    hw::integer_modifiers();
    hw::reciprocal_ff();
    hw::minmax_nan();
    hw::output_clamp();
    hw::coarse_gradients();
    hw::get_lod();
    hw::alpha_to_mask_register(cp);
    hw::gather4_taps();
    hw::gather4_filters();
    hw::border_component_maps();
    hw::missing_channels();
    hw::border_formats();
    hw::custom_border_view_format();
    hw::packed_precision();
    hw::integer_reciprocals();
    hw::max4_reduction();
    hw::scaled_muladd_ieee();
    hw::multiply_lit();
    hw::array_layers();
    hw::volume_mip_filter();
    hw::texture_coordinate_units();
    hw::depth_texel_scale();
    hw::integer_formats();
    hw::resinfo_out_of_range();
    hw::resinfo_1d();
    hw::float_texture_bits();
    hw::filtered_depth_comparison();
    hw::normalized_filters();
    hw::texture_zero_selects();
    hw::fragment_position_w();
    hw::native_texture_views();
    hw::cube_face_index();
    hw::gather_filter_precision();
    hw::tex_dst_sel6();
    hw::half_border_points();
    hw::ld_odd_offsets();
    hw::mirror_once_borders();
    hw::mip_half_texel_offsets();
}

// Runs a suite from tests/conformance through the translator and the raster path and writes the
// result file the compare tool reads. Suite and result words are little endian GPU memory images.
namespace conformance {
constexpr uint32_t program = 0x200000, blank_program = 0x210000, output = 0x800000, inputs = 0x1000000;
constexpr uint64_t input_end = 0x10000000;

uint32_t crc32(const std::vector<uint8_t> &data) {
    uint32_t crc = 0xffffffff;
    for (uint8_t byte : data) {
        crc ^= byte;
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xedb88320 & -(crc & 1));
    }
    return ~crc;
}

struct Reader {
    std::vector<uint8_t> data;
    size_t pos = 0;
    const uint8_t *take(size_t bytes) {
        if (pos + bytes > data.size()) throw std::runtime_error("truncated suite");
        pos += bytes;
        return data.data() + pos - bytes;
    }
    uint32_t next() { uint32_t v; std::memcpy(&v,take(4),4); return v; }
};

gx2::Surface surface(uint32_t address, uint32_t width, uint32_t height, uint32_t format, uint32_t tile = 1) {
    gx2::Surface s{};
    s.image = address;
    s.dim = 1;
    s.mip_levels = s.depth = 1;
    s.width = width;
    s.height = height;
    s.format = format;
    s.tile_mode = tile;
    gx2::calc_surface(s);
    return s;
}

auto features() {
    auto &stats = latte::feature_stats();
    std::lock_guard guard(stats.lock);
    return stats.features;
}

void write_ps(gx2::ShaderRegisters &regs, uint32_t address, const uint8_t *words, uint32_t count) {
    std::memcpy(ram+address,words,count*4);
    regs.ps_size = count*4;
}

// Elements per row, rows and slices of one mip level, as tests/conformance/latte.py lays them out.
std::array<uint32_t,3> level_extent(const gx2::Surface &s, uint32_t level) {
    const uint32_t dim = s.dim;
    uint32_t w = std::max<uint32_t>(uint32_t(s.width) >> level, 1);
    uint32_t h = dim == 0 || dim == 4 ? 1 : std::max<uint32_t>(uint32_t(s.height) >> level, 1);
    const uint32_t slices = dim == 2 ? std::max<uint32_t>(uint32_t(s.depth) >> level, 1) : uint32_t(s.depth);
    if (gx2::is_block_compressed(s.format)) w = (w + 3) / 4, h = (h + 3) / 4;
    return {w, h, slices};
}

// Version 2 textures: each level, slice and row tightly packed, stored here in the surface's layout.
std::vector<gx2::Surface> load_textures(Reader &suite, uint32_t count, gx2::vk::Resources &resources) {
    std::vector<gx2::Surface> out;
    for (uint32_t i = 0, address = inputs; i < count; ++i) {
        gx2::Surface s{};
        s.dim = suite.next();
        s.format = suite.next();
        s.width = suite.next();
        s.height = suite.next();
        s.depth = suite.next();
        s.mip_levels = suite.next();
        const uint32_t tile = suite.next();
        const bool offsets = tile & 0x100; // no data: every element holds its own byte offset
        s.tile_mode = offsets ? tile & 0xff : tile;
        if (offsets) s.swizzle = (tile >> 16) << 8;
        const uint32_t size = suite.next();
        const uint8_t *data = suite.take((size + 3) & ~3u);
        s.image = address;
        gx2::calc_surface(s);
        if (s.mip_levels > 1) s.mipmaps = address + s.mip_offsets[0];
        const uint32_t total = s.mip_levels > 1 ? uint32_t(s.mip_offsets[0]) + uint32_t(s.mipmap_size) : uint32_t(s.image_size);
        if (uint64_t(address) + total > input_end) throw std::runtime_error("suite textures do not fit");
        const uint32_t bytes = gx2::format_bits(s.format) / 8;
        size_t pos = 0;
        if (offsets) {
            const uint32_t shift = tile >> 9 & 31, step = std::min(bytes, 4u);
            for (uint32_t at = 0; at < total; at += step) {
                const uint32_t value = at >> shift;
                std::memcpy(ram+address+at, &value, step);
            }
        }
        for (uint32_t level = 0; !offsets && level < s.mip_levels; ++level) {
            const auto [w, h, slices] = level_extent(s, level);
            const size_t level_slice = size_t(w) * h * bytes;
            for (uint32_t slice = 0; slice < slices; ++slice, pos += level_slice) {
                if (pos + level_slice > size) throw std::runtime_error("short texture data");
                gx2::write_level(s, level, slice, std::vector<uint8_t>(data + pos, data + pos + level_slice));
            }
        }
        if (pos != size) throw std::runtime_error("texture data size");
        resources.invalidate(address, total);
        out.push_back(s);
        address += (total + 0xffff) & ~0xffffu;
    }
    return out;
}

std::vector<uint8_t> read_all(const char *path) {
    std::vector<uint8_t> data;
    FILE *file = fopen(path,"rb");
    if (!file) throw std::runtime_error(std::string("cannot read ") + path);
    uint8_t buffer[65536];
    for (size_t n; (n = fread(buffer,1,sizeof buffer,file)) > 0;) data.insert(data.end(),buffer,buffer+n);
    fclose(file);
    return data;
}

// Version 3 runs on the command processor: each case replays the GX2 command words the console
// recorded for it, with every console address moved to the host copy of its object.
struct ConsoleCase {
    uint32_t status;
    std::vector<uint32_t> fetch, commands, segments, addresses;
};

std::vector<uint32_t> take_words(Reader &r) {
    const uint32_t n = r.next();
    const uint8_t *p = r.take(size_t(n)*4);
    std::vector<uint32_t> out(n);
    std::memcpy(out.data(),p,size_t(n)*4);
    return out;
}

std::vector<ConsoleCase> read_console(const char *path, uint32_t crc, uint32_t case_count,
                                      std::vector<uint32_t> &context) {
    Reader r{read_all(path)};
    if (std::memcmp(r.take(4),"GX2R",4) || r.next() != 3) throw std::runtime_error("not a version 3 result");
    if (r.next() != case_count || r.next() != crc) throw std::runtime_error("console result is for another suite");
    context = take_words(r);
    if (context.size() != 0x400) throw std::runtime_error("console context size");
    std::vector<ConsoleCase> cases(case_count);
    for (auto &c : cases) {
        c.status = r.next();
        const uint32_t width = r.next(), height = r.next();
        r.take(size_t(width)*height*16);
        const uint32_t bytes = r.next();
        r.take((size_t(bytes) + 3) & ~size_t(3));
        c.fetch = take_words(r);
        c.commands = take_words(r);
        c.segments = take_words(r);
        c.addresses = take_words(r);
    }
    return cases;
}

struct Relocation {
    struct Object { uint32_t console, size, host; };
    std::vector<Object> objects;
    std::vector<uint32_t> missed;
    bool byte(uint32_t &v) const {
        for (const auto &o : objects)
            if (o.console && v >= o.console && v - o.console < o.size) {
                v = o.host + (v - o.console);
                return true;
            }
        return false;
    }
    // A byte address whose low bits select a byte swap.
    void tagged(uint32_t &v, uint32_t tag_mask) {
        uint32_t a = v & ~tag_mask;
        if (!v) return;
        if (byte(a)) v = a | (v & tag_mask);
        else missed.push_back(v);
    }
    void shifted(uint32_t &v, bool shader = false) {
        if (!v) return;
        uint32_t a = v << 8;
        if (v < (1u << 24) && byte(a)) v = a >> 8;
        else if (shader) v = input_end >> 8;
        else missed.push_back(v);
    }
};

bool address_register(uint32_t reg) {
    return reg == 0x2800C || (reg >= 0x28040 && reg < 0x28060) || (reg >= 0x280C0 && reg < 0x28100) || reg == 0x28840 ||
           reg == 0x28858 || reg == 0x2886C || reg == 0x28880 || reg == 0x28894 ||
           (reg >= 0x28AD8 && reg <= 0x28B08 && (reg - 0x28AD8) % 16 == 0);
}

// Moves the address fields of the packets GX2 writes. Throws on packet types GX2 does not write.
void relocate(std::vector<uint32_t> &words, Relocation &rel) {
    for (size_t i = 0; i < words.size();) {
        const uint32_t header = words[i], type = header >> 30;
        if (type == 2) {
            ++i;
            continue;
        }
        if (header == 0x2010 && i + 1 < words.size() && words[i+1] == 0x8000) {
            // GX2 waits for idle before switching shader mode or ring buffers.
            i += 2;
            continue;
        }
        if (type != 3) throw std::runtime_error("unsupported console type 0 or 1 packet");
        const uint32_t n = ((header >> 16) & 0x3FFF) + 1, op = (header >> 8) & 0xFF;
        if (i + 1 + n > words.size()) throw std::runtime_error("truncated console packet");
        uint32_t *b = words.data() + i + 1;
        switch (op) {
        case 0x68: // SET_CONFIG_REG: ES and GS ring bases, in units of 256 bytes.
            for (uint32_t j = 1; j < n; ++j) {
                const uint32_t reg = 0x8000 + (b[0] & 0xFFFF)*4 + 4*(j-1);
                if (reg == 0x8C40 || reg == 0x8C48) rel.shifted(b[j]);
            }
            break;
        case 0x69:
            for (uint32_t j = 1; j < n; ++j) {
                const uint32_t reg = 0x28000 + (b[0] & 0xFFFF)*4 + 4*(j-1);
                if (address_register(reg)) rel.shifted(b[j], reg == 0x28840 || reg == 0x28858);
            }
            break;
        case 0x6D: // SET_RESOURCE: vertex buffers hold a byte address, textures two shifted ones.
            for (uint32_t r = 0; 1 + 7*r + 7 <= n; ++r) {
                uint32_t *w = b + 1 + 7*r;
                if (w[6] >> 30 == 3) rel.tagged(w[0],0);
                else rel.shifted(w[2]), rel.shifted(w[3]);
            }
            break;
        case 0x72: if (n >= 2) rel.shifted(b[1]); break;
        case 0x34:
            if (n >= 4) {
                if (b[0] & 1) rel.tagged(b[1],3);
                if (((b[0] >> 1) & 3) == 2) rel.tagged(b[3],3);
            }
            break;
        case 0x27: if (n >= 2) rel.tagged(b[1],0); break;
        case 0x3B: if (n >= 2) rel.tagged(b[1],3); break;
        case 0x3C: if (n >= 2 && (b[0] & 16)) rel.tagged(b[1],3); break;
        case 0x3D: rel.tagged(b[0],3); break;
        case 0x43: if (n >= 3) rel.shifted(b[2]); break;
        case 0x46: if (n >= 2) rel.tagged(b[1],7); break;
        case 0x47: if (n >= 2) rel.tagged(b[1],7); break;
        case 0x32: case 0x3F: throw std::runtime_error("console command words call another list");
        }
        i += 1 + n;
    }
}

// GX2 binds internal programs for SPECIAL_RESOLVE_BOX. The renderer resolves CB0 to CB1
// without fetching either program. An ordinary draw must never use a missing program.
void replay_draw(latte::Processor &cp) {
    if (cp.last_draw.vertex == input_end || cp.last_draw.pixel == input_end) {
        if (((cp.reg(0x28808) >> 4) & 7) != 7 || !cp.last_draw.primitive)
            throw std::invalid_argument("unrelocated shader address");
        std::printf("GX2 replay: fixed-function box resolve with internal shaders\n");
    }
    latte::render_draw(cp);
}

// Runs one display list's words and waits like GX2DrawDone. Returns the CP error, if any.
const char *replay(latte::Processor &cp, const uint32_t *words, size_t count) {
    std::vector<uint8_t> bytes(count*4);
    for (size_t i = 0; i < count; ++i) {
        const uint32_t be = __builtin_bswap32(words[i]);
        std::memcpy(bytes.data() + 4*i,&be,4);
    }
    uint64_t stamp;
    if (count && !cp.submit(bytes,0x20000000,stamp)) return cp.error ? cp.error : "submission refused";
    for (unsigned k = 0; k < 10000; ++k) {
        const auto r = cp.pump(4096);
        if (r == latte::Result::Fault) return cp.error ? cp.error : "fault";
        if (r == latte::Result::Idle) break;
        if (r == latte::Result::Waiting) gx2::renderer().submit_work(true);
    }
    if (cp.retired != cp.submitted) return "command processor did not retire the list";
    frame = uint32_t(cp.retired);
    gx2::renderer().submit_work(true);
    cp.publish_completed_writes();
    return nullptr;
}

void load_context(latte::Processor &cp, const std::vector<uint32_t> &context) {
    std::vector<uint32_t> packet{0xC0006900u | (uint32_t(context.size()) << 16), 0};
    packet.insert(packet.end(),context.begin(),context.end());
    if (const char *error = replay(cp,packet.data(),packet.size()))
        throw std::runtime_error(std::string("context load: ") + error);
}

void run_vtx(latte::Processor &cp, Reader &suite, const char *console_path, const char *result_path,
             const char *notes_path) {
    if (!console_path || !*console_path) throw std::runtime_error("version 3 suites need RECOMP_CONFORMANCE_CONSOLE");
    const uint32_t blob_count = suite.next(), case_count = suite.next();
    suite.take(32);
    std::vector<std::pair<const uint8_t *,uint32_t>> blobs;
    for (uint32_t i = 0; i < blob_count; ++i) {
        const uint32_t size = suite.next();
        blobs.emplace_back(suite.take((size_t(size) + 3) & ~size_t(3)),size);
    }
    const uint32_t crc = crc32(suite.data);
    std::vector<uint32_t> context;
    const auto console = read_console(console_path,crc,case_count,context);
    auto &backend = gx2::renderer();

    FILE *results = fopen(result_path,"wb");
    FILE *notes = notes_path && *notes_path ? fopen(notes_path,"w") : nullptr;
    if (!results) throw std::runtime_error(std::string("cannot write ") + result_path);
    auto put_words = [&](const std::vector<uint32_t> &w) {
        const uint32_t n = uint32_t(w.size());
        fwrite(&n,4,1,results);
        fwrite(w.data(),4,w.size(),results);
    };
    const uint32_t header[] = {0x52325847, 3, case_count, crc};
    fwrite(header,1,sizeof header,results);
    load_context(cp,context);
    put_words(context);

    // Objects go to fresh host pages each case, so no case reads what an earlier one left.
    uint32_t next = inputs;
    auto place = [&](uint32_t size) {
        size = (std::max(size,1u) + 0xFFF) & ~0xFFFu;
        if (uint64_t(next) + size > input_end) next = inputs;
        if (uint64_t(next) + size > input_end) throw std::runtime_error("case does not fit the input window");
        const uint32_t at = next;
        next += size;
        return at;
    };
    for (uint32_t n = 0; n < case_count; ++n) {
        const std::string name(reinterpret_cast<const char *>(suite.take(48)));
        const uint32_t width = suite.next(), height = suite.next(), slot_count = suite.next(), read_count = suite.next();
        const uint8_t *slots = suite.take(size_t(slot_count)*12), *reads = suite.take(size_t(read_count)*12);
        suite.take(12);
        const uint32_t stream_count = suite.next(), fs_count = suite.next();
        suite.take(size_t(stream_count)*32);
        const uint8_t *fs_words = suite.take(size_t(fs_count)*4);
        suite.take(57*4);
        const uint32_t vs_count = suite.next();
        const uint8_t *vs_words = suite.take(size_t(vs_count)*4);
        suite.take(41*4);
        const uint32_t ps_count = suite.next();
        const uint8_t *ps_words = suite.take(size_t(ps_count)*4);
        const uint32_t op_count = suite.next();
        const uint8_t *ops = suite.take(size_t(op_count)*4);
        const ConsoleCase &cc = console[n];
        auto word = [](const uint8_t *p, uint32_t i) { uint32_t v; std::memcpy(&v,p+4*i,4); return v; };

        // Slots, then the fetch, vertex and pixel programs and the target, as the console lists them.
        Relocation rel;
        std::vector<uint32_t> sizes;
        for (uint32_t i = 0; i < slot_count; ++i) sizes.push_back(word(slots,3*i));
        const bool gx2_fetch = !cc.fetch.empty();
        sizes.push_back(uint32_t(gx2_fetch ? cc.fetch.size() : fs_count)*4);
        sizes.push_back(vs_count*4);
        sizes.push_back(ps_count*4);
        const bool custom = op_count >= 3 && word(ops,0) == 21;
        const uint32_t format = custom ? word(ops,1) : 0x122;
        const uint32_t tile = custom ? word(ops,2) : 1;
        if (tile != 1 && tile != 2 && tile != 4) throw std::runtime_error("unsupported target tiling");
        const uint32_t pixel_bytes = gx2::format_bits(format) / 8;
        if (pixel_bytes != 4 && pixel_bytes != 8 && pixel_bytes != 16)
            throw std::runtime_error("unsupported conformance color format");
        auto target = surface(0,width ? width : 8,height ? height : 8,format,tile);
        sizes.push_back(target.image_size);
        if (cc.addresses.size() != sizes.size()) throw std::runtime_error("console address count");
        for (size_t i = 0; i < sizes.size(); ++i) rel.objects.push_back({cc.addresses[i],sizes[i],place(sizes[i])});
        auto host = [&](size_t i) { return rel.objects[i].host; };
        for (uint32_t i = 0; i < slot_count; ++i) {
            const uint32_t size = word(slots,3*i), blob = word(slots,3*i+1), fill = word(slots,3*i+2);
            for (uint32_t k = 0; k + 4 <= size; k += 4) std::memcpy(ram+host(i)+k,&fill,4);
            if (blob != 0xFFFFFFFF) {
                if (blob >= blobs.size() || blobs[blob].second > size) throw std::runtime_error("bad slot blob");
                std::memcpy(ram+host(i),blobs[blob].first,blobs[blob].second);
            }
        }
        if (gx2_fetch) std::memcpy(ram+host(slot_count),cc.fetch.data(),cc.fetch.size()*4);
        else std::memcpy(ram+host(slot_count),fs_words,size_t(fs_count)*4);
        std::memcpy(ram+host(slot_count+1),vs_words,size_t(vs_count)*4);
        std::memcpy(ram+host(slot_count+2),ps_words,size_t(ps_count)*4);
        target.image = host(slot_count+3);
        std::memset(ram+target.image,0xCD,target.image_size);
        for (const auto &o : rel.objects) backend.invalidate(0x1FF,o.host,o.size);

        auto commands = cc.commands;
        uint32_t status = cc.status;
        const auto before = features();
        try {
            relocate(commands,rel);
        } catch (const std::runtime_error &e) {
            if (!status) status = 3;
            if (notes) fprintf(notes,"%u\t%s\thost error: %s\n",n,name.c_str(),e.what());
        }
        for (uint32_t v : rel.missed)
            if (notes) fprintf(notes,"%u\t%s\tunrelocated address %08X\n",n,name.c_str(),v);
        const auto start = profile_start();
        if (!status) {
            size_t pos = 0;
            for (uint32_t count : cc.segments) {
                if (pos + count > commands.size()) throw std::runtime_error("console segment size");
                const char *error = nullptr;
                try {
                    error = replay(cp,commands.data() + pos,count);
                } catch (const std::logic_error &e) {
                    error = e.what();
                }
                pos += count;
                if (error) {
                    status = 3;
                    if (notes) fprintf(notes,"%u\t%s\thost error: %s\n",n,name.c_str(),error);
                    cp.reset();
                    load_context(cp,context);
                    break;
                }
            }
        }
        if (profile_conformance) printf("GX2REPLAY %u %zu %lld\n",n,cc.segments.size(),profile_ns(start));
        for (const auto &[key,total] : features()) {
            auto it = before.find(key);
            if (it != before.end() && it->second == total) continue;
            // An unsupported attachment skips the draw and leaves the initial fill in RAM.
            if (custom && !status && key.first == "color format") status = 3;
            if (notes) fprintf(notes,"%u\t%s\t%s %X\n",n,name.c_str(),key.first.c_str(),key.second);
        }

        backend.store_surfaces(target.image,target.image_size);
        const uint32_t head[] = {status, width, height};
        fwrite(head,1,sizeof head,results);
        if (width && height) {
            uint32_t w, h;
            const auto rows = gx2::read_level(target,0,0,w,h);
            if (rows.size() != size_t(width)*height*pixel_bytes) throw std::runtime_error("short target readback");
            if (pixel_bytes == 16) fwrite(rows.data(),1,rows.size(),results);
            else {
                std::vector<uint8_t> packed(size_t(width)*height*16);
                for (size_t i = 0; i < size_t(width)*height; ++i)
                    std::memcpy(packed.data()+i*16,rows.data()+i*pixel_bytes,pixel_bytes);
                fwrite(packed.data(),1,packed.size(),results);
            }
        }
        uint32_t total = 0;
        for (uint32_t i = 0; i < read_count; ++i) total += word(reads,3*i+2);
        fwrite(&total,4,1,results);
        for (uint32_t i = 0; i < read_count; ++i) {
            const uint32_t slot = word(reads,3*i), offset = word(reads,3*i+1), bytes = word(reads,3*i+2);
            if (slot >= slot_count || offset > sizes[slot] || bytes > sizes[slot] - offset)
                throw std::runtime_error("bad readback");
            fwrite(ram+host(slot)+offset,1,bytes,results);
        }
        static const uint8_t zeros[4]{};
        fwrite(zeros,1,-total & 3,results);
        std::vector<uint32_t> fetch_used(gx2_fetch ? cc.fetch : std::vector<uint32_t>{});
        put_words(fetch_used);
        put_words(commands);
        put_words(cc.segments);
        std::vector<uint32_t> addresses;
        for (const auto &o : rel.objects) addresses.push_back(o.host);
        put_words(addresses);
        if (tile != 1 || (cp.reg(0x28A40) & 3)) load_context(cp,context);
    }
    fclose(results);
    if (notes) fclose(notes);
    printf("conformance: %u cases from version 3 suite written to %s\n",case_count,result_path);
}

void run(latte::Processor &cp, const char *suite_path, const char *result_path, const char *notes_path,
         const char *console_path) {
    Reader suite{read_all(suite_path)};
    conformance_window = true;
    if (std::memcmp(suite.take(4),"GX2S",4)) throw std::runtime_error("not a suite");
    const uint32_t version = suite.next();
    const bool benchmark = std::getenv("RECOMP_CONFORMANCE_TIMINGS") != nullptr;
    if (version == 3 && benchmark) throw std::runtime_error("timings require an ALU or texture suite");
    if (version == 3) return run_vtx(cp,suite,console_path,result_path,notes_path);
    if (version != 1 && version != 2) throw std::runtime_error("unknown suite version");
    const uint32_t blob_count = suite.next(), case_count = suite.next();
    suite.take(32);

    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder rec(device);
    gx2::vk::Resources resources(device,rec);
    gx2::vk::Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{}, blank_regs{};
    if (benchmark) {
        if (!device.timestamp_bits || !std::getenv("RECOMP_LATTE_FRAME_STATS"))
            throw std::runtime_error("timings require GPU timestamps and RECOMP_LATTE_FRAME_STATS");
        rec.enable_timings();
    }
    auto state = triangle_state(regs);
    // Like the console runner's VS: the position in R1 goes to PARAM0 as well as POS0.
    constexpr uint32_t position_vs = vs + 0x100;
    gpu_word(position_vs,0); gpu_word(position_vs+4,0x13u << 23);
    gpu_word(position_vs+8,(2 << 13) | (1 << 15));
    gpu_word(position_vs+12,(0x27u << 23) | (1 << 3) | (2 << 6) | (3 << 9));
    gpu_word(position_vs+16,60 | (1 << 13) | (1 << 15));
    gpu_word(position_vs+20,(0x28u << 23) | (1u << 21) | (1 << 3) | (4 << 6) | (5 << 9));
    state.vertex_shader = position_vs;
    regs.vs_size = 24;
    regs.vs[4] = 0xffffff8a;
    std::vector<gx2::Surface> blobs;
    if (version == 2) blobs = load_textures(suite,blob_count,resources);
    for (uint32_t i = 0, address = inputs; version == 1 && i < blob_count; ++i) {
        const uint32_t format = suite.next(), width = suite.next(), height = suite.next(), words = suite.next();
        const uint8_t *data = suite.take(size_t(words)*4);
        if (words != width*height*4) throw std::runtime_error("unsupported input format");
        auto s = surface(address,width,height,format);
        for (uint32_t y = 0; y < height; ++y) std::memcpy(ram+address+y*s.pitch*16,data+y*width*16,width*16);
        resources.invalidate(address,s.image_size);
        blobs.push_back(s);
        address += (s.image_size + 0xffff) & ~0xffffu;
    }

    // Fills the target with 0xCDCDCDCD like the console runner, so pixels the case leaves alone show.
    const uint32_t blank[] = {2, (8u << 26) | (4u << 18), 0, hw::export_rgba,
                              hw::alu_w0(253,0,248,0,false), hw::alu_op2(0x19,0,0), hw::alu_w0(253,0,248,0,false), hw::alu_op2(0x19,0,1),
                              hw::alu_w0(253,0,248,0,false), hw::alu_op2(0x19,0,2), hw::alu_w0(253,0,248,0,true), hw::alu_op2(0x19,0,3),
                              0xCDCDCDCDu, 0};
    std::memcpy(ram+blank_program,blank,sizeof blank);
    blank_regs.ps_size = sizeof blank;
    blank_regs.vs_size = regs.vs_size;
    blank_regs.fs_size = regs.fs_size;
    blank_regs.vs[16] = regs.vs[16];
    blank_regs.vs[4] = regs.vs[4];
    // Border colors per sampler unit, as the console runner sets them with GX2SetPixelSamplerBorderColor.
    std::array<uint32_t,16*4> borders{};
    regs.ps_borders = borders.data();
    // GX2InitSampler(CLAMP, POINT), which the console runner gives every bound unit first.
    constexpr uint32_t default_sampler[3] = {2 | (2 << 3) | (2 << 6), 0x3ffu << 10, 0x80000000u};

    FILE *results = fopen(result_path,"wb");
    FILE *notes = notes_path && *notes_path ? fopen(notes_path,"w") : nullptr;
    if (!results) throw std::runtime_error(std::string("cannot write ") + result_path);
    const uint32_t header[] = {0x52325847, 1, case_count, crc32(suite.data)};
    fwrite(header,1,sizeof header,results);
    for (uint32_t n = 0; n < case_count; ++n) {
        const std::string name(reinterpret_cast<const char *>(suite.take(48)));
        const uint32_t width = suite.next(), height = suite.next(), format = suite.next();
        // Version 1: the input blob of units 0 and 1. Version 2: the binding and sampler counts.
        const uint32_t used[2] = {suite.next(), suite.next()};
        uint32_t ps_regs[9];
        for (auto &r : ps_regs) r = suite.next();
        const uint8_t *bindings = version == 2 ? suite.take(size_t(used[0])*32) : nullptr;
        const uint8_t *samplers = version == 2 ? suite.take(size_t(used[1])*32) : nullptr;
        const uint32_t count = suite.next();
        const uint8_t *words = suite.take(size_t(count)*4);

        auto &out = state.color_buffers[0].surface;
        out = surface(output,width,height,format);
        state.viewport[2] = float(width);
        state.viewport[3] = float(height);
        state.pixel_shader = blank_program;
        state.shader_regs = &blank_regs;
        std::fill(std::begin(state.pixel_texture_set),std::end(state.pixel_texture_set),false);
        raster.draw(state,4,3,0,0,0,1);

        write_ps(regs,program,words,count);
        for (unsigned i = 0; i < 6; ++i) regs.ps[i] = ps_regs[i];
        for (unsigned i = 0; i < 3; ++i) regs.ps[37+i] = ps_regs[6+i];
        state.pixel_shader = program;
        state.shader_regs = &regs;
        for (unsigned i = 0; version == 1 && i < 2; ++i) {
            if (used[i] >= blobs.size()) continue;
            auto &tex = state.pixel_textures[i];
            tex.surface = blobs[used[i]];
            tex.view_num_mips = tex.view_num_slices = 1;
            tex.component_map = 0x00010203;
            state.pixel_texture_set[i] = true;
        }
        for (uint32_t i = 0; version == 2 && i < used[0]; ++i) {
            uint32_t b[8];
            std::memcpy(b,bindings+32*i,32);
            if (b[0] >= 16 || b[1] >= blobs.size()) throw std::runtime_error("bad texture binding");
            auto &tex = state.pixel_textures[b[0]];
            tex = {};
            tex.surface = blobs[b[1]];
            if (b[2]) tex.surface.format = b[2];
            const uint32_t mips = tex.surface.mip_levels, dim = tex.surface.dim, depth = tex.surface.depth;
            tex.view_first_mip = b[3];
            tex.view_num_mips = b[4] ? b[4] : mips - b[3];
            tex.view_first_slice = b[5];
            tex.view_num_slices = b[6] ? b[6] : dim == 2 ? 1 : depth - b[5];
            tex.component_map = b[7];
            state.pixel_texture_set[b[0]] = true;
            std::copy(std::begin(default_sampler),std::end(default_sampler),state.pixel_samplers[b[0]]);
        }
        borders.fill(0);
        for (uint32_t i = 0; version == 2 && i < used[1]; ++i) {
            uint32_t v[8];
            std::memcpy(v,samplers+32*i,32);
            if (v[0] >= 16) throw std::runtime_error("bad sampler unit");
            std::copy(v+1,v+4,state.pixel_samplers[v[0]]);
            std::copy(v+4,v+8,borders.begin()+4*v[0]);
        }
        const auto before = features();
        // A renderer error fails only its case: status 3, the target as the blank draw left it.
        uint32_t case_status = 0;
        try {
            if (benchmark) {
                raster.flush();
                rec.finish(true);
                rec.take_activity();
            }
            // Separate the first use of this state from repeated batches.
            for (unsigned pass = 0; pass < (benchmark ? 10u : 1u); ++pass) {
                const unsigned draws = pass ? 8 : 1;
                using Clock = std::chrono::steady_clock;
                const auto start = benchmark ? Clock::now() : Clock::time_point{};
                for (unsigned i = 0; i < draws; ++i) raster.draw(state,4,3,0,0,0,1);
                raster.flush();
                if (!benchmark) break;
                const auto recorded = Clock::now();
                rec.finish(true);
                const auto finished = Clock::now();
                const auto activity = rec.take_activity();
                using Ns = std::chrono::duration<double,std::nano>;
                printf("GX2TIME %u %u %u %.0f %.0f %.0f %llu %llu %.0f %.0f\n",n,pass,draws,
                       Ns(recorded-start).count(),Ns(finished-start).count(),activity.gpu_ms*1e6,
                       (unsigned long long)activity.gpu_batches,(unsigned long long)activity.submissions,
                       double(activity.submit_ns),double(activity.wait_ns));
            }
        } catch (const std::logic_error &e) {
            case_status = 3;
            if (notes) fprintf(notes,"%u\t%s\thost error: %s\n",n,name.c_str(),e.what());
        }
        const auto pixels = rec.readback_plane(resources.drawn_color(out),VK_IMAGE_ASPECT_COLOR_BIT,0,0,16);
        if (pixels.size() != size_t(width)*height*16) throw std::runtime_error("short readback");
        for (const auto &[key,total] : features()) {
            auto it = before.find(key);
            if (notes && (it == before.end() || it->second != total))
                fprintf(notes,"%u\t%s\t%s %X\n",n,name.c_str(),key.first.c_str(),key.second);
        }
        const uint32_t status[] = {case_status, width, height};
        fwrite(status,1,sizeof status,results);
        fwrite(pixels.data(),1,pixels.size(),results);
    }
    fclose(results);
    if (notes) fclose(notes);
    printf("conformance: %u cases from %s written to %s\n",case_count,suite_path,result_path);
}
}

void sample_texel(latte::Processor &cp, uint32_t address, uint32_t output, uint32_t pitch = 32,
                  uint32_t format = 0x1a, bool adjacent = false, uint32_t height = 32) {
    // LD a texel from the selected address into all four export channels.
    gpu_word(ps,2); gpu_word(ps+4,1u<<23);
    gpu_word(ps+8,0); gpu_word(ps+12,(0x28u<<23) | (1u<<21) | 0x688);
    gpu_word(ps+16,3); gpu_word(ps+20,0x688u<<9);
    gpu_word(ps+24,(adjacent ? 0x925u : 0x924u)<<20); gpu_word(ps+28,0);
    const uint32_t tile_mode = pitch == 32 ? 0 : 1;
    submit(cp,{0x28040/4,output>>8,0x28844/4,4,0x38000/4,1 | (tile_mode<<3) | ((pitch/8-1)<<8) | (31<<19),
               0x38004/4,(format<<26) | (height-1),
               0x38008/4,address>>8,0x38010/4,0x688u<<16,0x38018/4,2u<<30,0xC0012D00,3,2},false);
}

void expect_scan(const gx2::Surface &surface, std::array<uint8_t,4> rgba) {
    auto &backend = gx2::renderer();
    backend.scan_surface(surface,display::kTv,32,32);
    backend.swap();
    expect_rgba(backend.read_image(display::flip(tls_process).images[display::kTv]),rgba);
}

void srgb_msaa(latte::Processor &cp, bool scan) {
    draw(cp,false);
    auto s = fixture_surface(0x18000,0x41a,2);
    constexpr uint32_t cb = 0x8000;
    host<gx2::ColorBuffer>(cb)->surface = s;
    const float gray[]{0.25f,0.25f,0.25f,1.f};
    gx2::renderer().clear_color(cb,gray);
    if (!scan) sample_texel(cp,s.image,target);
    expect_scan(scan ? s : fixture_surface(target),{137,137,137,255});
}

void degamma_srgb(latte::Processor &cp) {
    draw(cp,false);
    auto src = fixture_surface(0x18000,0x1a);
    constexpr uint32_t cb = 0x8000;
    host<gx2::ColorBuffer>(cb)->surface = src;
    const float gray[]{0.25f,0.25f,0.25f,1.f};
    gx2::renderer().clear_color(cb,gray);
    // CB_COLOR_CONTROL bit 3 (DEGAMMA_ENABLE) encodes linear outputs into sRGB on UNORM COLOR_8_8_8_8.
    cp.write(0x28808,0x00CC0008);
    sample_texel(cp,src.image,target);
    expect_scan(fixture_surface(target),{137,137,137,255});
    // Clearing bit 3 returns to linear UNORM on the same target without rewriting CB_COLOR0_INFO.
    cp.write(0x28808,0x00CC0000);
    sample_texel(cp,src.image,target);
    expect_scan(fixture_surface(target),{64,64,64,255});
    assert(!latte::feature_stats().context_bits[(0x28808 - 0x28000) / 4][3]);
}

void foreground_cache(latte::Processor &cp, bool bucket) {
    constexpr uint32_t saved = 0xe3500000, alias = saved + 256;
    draw(cp,false);
    auto &backend = gx2::renderer();
    constexpr uint32_t cb = 0x8000;
    auto &s = host<gx2::ColorBuffer>(cb)->surface;
    s = fixture_surface(saved);
    const float green[]{0,1,0,1};
    if (bucket) {
        backend.clear_color(cb,green);
        sample_texel(cp,saved,0x18000);
        std::fill_n(MEM(saved),uint32_t(s.image_size),uint8_t(99));
        backend.discard_surfaces(saved,s.image_size);
        sample_texel(cp,saved,target);
        expect_scan(fixture_surface(0x18000),{0,255,0,255});
        expect_scan(fixture_surface(target),{99,99,99,99});
    } else {
        sample_texel(cp,alias,0x18000);
        backend.clear_color(cb,green);
        backend.store_surface(s);
        assert(MEM(alias)[1] == 255);
        sample_texel(cp,alias,target);
        expect_scan(fixture_surface(0x18000),{0,0,0,0});
        expect_scan(fixture_surface(target),{0,255,0,255});
    }
}

void cpu_target_write(latte::Processor &cp, bool same_value) {
    constexpr uint32_t image = 0x18000;
    auto s = fixture_surface(image);
    std::fill_n(MEM(image), uint32_t(s.image_size), uint8_t(23));
    submit_triangle(cp, true, 0, image, false);
    auto &backend = gx2::renderer();
    backend.invalidate(gx2::kInvalidateTexture, image, s.image_size);
    sample_texel(cp, image, target);
    expect_scan(fixture_surface(target), {0,255,0,255});
    const uint8_t value = same_value ? 23 : 97;
    std::fill_n(MEM(image), 4, value);
    // The sync starts before the target and ends in its first row.
    backend.invalidate(gx2::kInvalidateTexture | (same_value ? gx2::kInvalidateCpu : 0), image - 32, 36);
    sample_texel(cp, image, target, 40);
    expect_scan(fixture_surface(target), {value,value,value,value});
    sample_texel(cp, image, target, 40, 1);
    expect_scan(fixture_surface(target), {value,value,value,value});
    sample_texel(cp,image,target,40,0x1a,true);
    expect_scan(fixture_surface(target), {0,255,0,255});
}

// An invalidate on another guest thread moves the recorder there. The drawing
// thread must take it back on its next call instead of reusing a stale context.
void guest_thread_invalidate(latte::Processor &cp) {
    constexpr uint32_t image = 0x18000;
    std::fill_n(MEM(image),uint32_t(fixture_surface(image).image_size),uint8_t(23));
    submit_triangle(cp,true,0,image,false);
    std::fill_n(MEM(image),4,uint8_t(97));
    std::thread([process = tls_process] {
        ProcessScope scope(process);
        gx2::renderer().invalidate(gx2::kInvalidateTexture,image-32,36);
    }).join();
    sample_texel(cp,image,target,40);
    expect_scan(fixture_surface(target),{97,97,97,97});
}

void global_uniform_sync(latte::Processor &cp) {
    constexpr uint32_t image = 0x18000;
    std::fill_n(MEM(image),uint32_t(fixture_surface(image).image_size),uint8_t(23));
    submit_triangle(cp,true,0,image,false);
    std::fill_n(MEM(image),4,uint8_t(97));
    submit(cp,{0xC0034300,0x88800000,0x00FFFFFF,0,4});
    sample_texel(cp,image,target);
    expect_scan(fixture_surface(target),{0,255,0,255});
    submit(cp,{0xC0034300,0x80800000,1,image >> 8,4});
    sample_texel(cp,image,target);
    expect_scan(fixture_surface(target),{97,97,97,97});
}

// CPU writes that restore a byte's earlier value must still win over the target.
void cpu_restored_byte(latte::Processor &cp) {
    constexpr uint32_t image = 0x18000;
    const auto s = fixture_surface(image);
    std::fill_n(MEM(image),uint32_t(s.image_size),uint8_t(23));
    submit_triangle(cp,true,0,image,false);
    auto &backend = gx2::renderer();
    backend.submit_work(true);
    st8(image,97);
    st8(image+1,23);
    backend.invalidate(gx2::kInvalidateCpu,image,2);
    backend.store_surface(s);
    assert(MEM(image)[0] == 97);
    assert(MEM(image)[1] == 23);
    assert(MEM(image)[2] == 0 && MEM(image)[3] == 255);
    // A bounded texture invalidation claims the written pages of its range.
    gx2::WriteTracker tracker;
    const gx2::TextureSpan probe{image+uint32_t(s.image_size),gx2::kBlockBytes};
    if (!tracker.track(probe)) return;
    tracker.untrack(probe);
    submit_triangle(cp,false,0,image,false);
    backend.submit_work(true);
    st8(image+4,0);
    backend.invalidate(gx2::kInvalidateTexture,image+4,4);
    backend.store_surface(s);
    assert(MEM(image)[0] == 255);
    assert(MEM(image)[4] == 0 && MEM(image)[5] == 255);
    assert(MEM(image)[8] == 255 && MEM(image)[9] == 0);
    // Invalidating all memory claims every written page, also when the CPU wrote the bytes it held.
    submit_triangle(cp,true,0,image,false);
    backend.submit_work(true);
    st8(image,255);
    backend.invalidate(gx2::kInvalidateTexture,0,UINT32_MAX);
    backend.store_surface(s);
    assert(MEM(image)[0] == 255 && MEM(image)[8] == 255);
}

void cpu_target_rebind(latte::Processor &cp) {
    submit_triangle(cp,true,0,target,false);
    auto &backend = gx2::renderer();
    backend.submit_work(true);
    std::fill_n(MEM(target),4,uint8_t(99));
    backend.invalidate(gx2::kInvalidateCpu | gx2::kInvalidateTexture,target,4);
    auto surface = fixture_surface(target);
    backend.store_surface(surface);
    assert(MEM(target)[0] == 99);
    submit(cp,{0x28808/4,0x00cc0100,0x28780/4,0x100,0xC0012D00,3,2},false);
    backend.scan_surface(surface,display::kTv,32,32);
    backend.swap();
    const auto pixels = backend.read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels.size() == 32*32*4);
    assert(std::equal(pixels.begin(),pixels.begin()+4,std::array<uint8_t,4>{99,99,99,99}.begin()));
    for (size_t n = 4; n < pixels.size(); n += 4)
        assert(std::equal(pixels.begin()+n,pixels.begin()+n+4,std::array<uint8_t,4>{0,255,0,255}.begin()));
}

void offset_target_alias(latte::Processor &cp, std::string_view mode) {
    constexpr uint32_t base = 0x18000, alias = base + 256;
    std::fill_n(MEM(base),uint32_t(fixture_surface(base).image_size)+256,uint8_t(23));
    const bool reverse = mode == "offset-target-reverse";
    if (reverse) submit_triangle(cp,true,0,base,false);
    if (reverse || mode == "offset-target-latest") submit_triangle(cp,false,0,alias,false);
    if (!reverse) submit_triangle(cp,true,0,base,false);
    if (mode == "offset-target-resident" || mode == "offset-target-readback") gx2::renderer().submit_work(true);
    constexpr uint32_t independent = 0x1c000;
    if (mode == "offset-target-readback") submit_triangle(cp,false,0,independent,false);
    sample_texel(cp,alias,target);
    expect_scan(fixture_surface(target),reverse ? std::array<uint8_t,4>{255,0,0,255}
                                                : std::array<uint8_t,4>{0,255,0,255});
    if (mode == "offset-target-readback") expect_scan(fixture_surface(independent),{255,0,0,255});
    sample_texel(cp,alias,target,40);
    expect_scan(fixture_surface(target),reverse ? std::array<uint8_t,4>{255,0,0,255}
                                                : std::array<uint8_t,4>{0,255,0,255});
}

void unannounced_cpu_write(latte::Processor &cp) {
    constexpr uint32_t source = 0x18000;
    std::fill_n(MEM(source),uint32_t(fixture_surface(source).image_size),uint8_t(23));
    submit_triangle(cp,true,0,source,false);
    gx2::renderer().submit_work(true);
    // Heap reuse without an invalidate. Reinterpreting the target must not store over the CPU's byte.
    st8(source,7);
    sample_texel(cp,source,target,32,1,true);
    assert(MEM(source)[0] == 7);
}

// A sub-page invalidate must not mark the rest of a dirty page clean and let a later target store
// overwrite unannounced CPU heap writes (including zero-valued struct fields) on that 4 KiB page.
void subpage_cpu_write(latte::Processor &cp) {
    auto &backend = gx2::renderer();
    auto check_case = [&](uint32_t base, uint32_t mode, bool second_full_invalidate) {
        // Two-page linear target (pitch=64, 32x32, 0x2000 bytes): page 0 is reused by CPU, page 1 untouched.
        std::fill_n(MEM(base),0x2000,uint8_t(0));
        submit_triangle(cp,false,0,base,false);
        // Bind pitch=64 slice so the target spans two 4 KiB pages.
        submit(cp,{0x28040/4,base>>8,0x28060/4,(31<<10)|7,0xC0012D00,3,2},false);
        backend.submit_work(true);
        // Unannounced CPU heap write on page 0 [0..0x200) and [0x400..0x600) with zero-filled gap [0x200..0x400),
        // plus announced sub-page write on [0x600..0x700).
        std::fill_n(MEM(base),0x200,uint8_t(0x42));
        std::fill_n(MEM(base)+0x400,0x200,uint8_t(0x42));
        std::fill_n(MEM(base)+0x600,0x100,uint8_t(0x11));
        backend.invalidate(mode,base+0x600,0x100);
        if (second_full_invalidate) backend.invalidate(gx2::kInvalidateTexture,base,0x2000);
        sample_texel(cp,base,target,40,0x1a,true);
        for (uint32_t i = 0; i < 0x200; ++i) assert(MEM(base)[i] == 0x42);
        for (uint32_t i = 0x200; i < 0x400; ++i) assert(MEM(base)[i] == 0x00);
        for (uint32_t i = 0x400; i < 0x600; ++i) assert(MEM(base)[i] == 0x42);
        for (uint32_t i = 0x600; i < 0x700; ++i) assert(MEM(base)[i] == 0x11);
        // Untouched second page [0x1000..0x2000) still gets GPU red unless fully invalidated.
        if (!second_full_invalidate)
            assert(MEM(base+0x1000)[0] == 255 && MEM(base+0x1000)[1] == 0 && MEM(base+0x1000)[3] == 255);
    };
    check_case(0x18000,gx2::kInvalidateTexture,false);
    check_case(0x1c000,gx2::kInvalidateCpu,false);
    check_case(0x20000,gx2::kInvalidateTexture,true);
}

// A CPU write elsewhere on a page the target only partly covers must not discard the GPU pixels.
void shared_page_cpu_write(latte::Processor &cp) {
    constexpr uint32_t base = 0x18800, other = 0x18000;
    const auto s = fixture_surface(base);
    std::fill_n(MEM(other),uint32_t(s.image_size)+0x1000,uint8_t(23));
    auto &backend = gx2::renderer();
    submit_triangle(cp,true,0,base,false);
    backend.submit_work(true);
    st8(other,7);
    backend.invalidate(gx2::kInvalidateTexture,base,s.image_size);
    backend.store_surface(s);
    assert(MEM(other)[0] == 7);
    assert(MEM(base)[0] == 0 && MEM(base)[1] == 255 && MEM(base)[2] == 0 && MEM(base)[3] == 255);
    // A write that changes the target's own bytes still wins.
    submit_triangle(cp,false,0,base,false);
    backend.submit_work(true);
    st8(base,9);
    backend.invalidate(gx2::kInvalidateTexture,base,s.image_size);
    backend.store_surface(s);
    assert(MEM(base)[0] == 9);
}

// Storing a target that ends mid-page must not drop an adjacent target's GPU pixels on that shared
// page, nor hide an unannounced CPU write to an adjacent or overlapping target on that page.
void adjacent_target_store(latte::Processor &cp) {
    auto &backend = gx2::renderer();
    // Part 1: adjacent 2 KiB-aligned targets sharing page 0x19000..0x1A000.
    constexpr uint32_t a = 0x18800, b = 0x19800;
    std::fill_n(MEM(a),0x2000,uint8_t(0x22));
    submit_triangle(cp,false,0,a,false);
    submit_triangle(cp,true,0,b,false);
    backend.submit_work(true);
    sample_texel(cp,a,target,40);
    sample_texel(cp,b,target,40);
    assert(MEM(b)[0] == 0 && MEM(b)[1] == 255 && MEM(b)[2] == 0 && MEM(b)[3] == 255);
    // Part 2: CPU writes to adjacent target b2 on shared page 0x1C000 must not be hidden by storing a2.
    constexpr uint32_t a2 = 0x1b800, b2 = 0x1c800;
    std::fill_n(MEM(a2),0x2000,uint8_t(0x22));
    submit_triangle(cp,false,0,a2,false);
    submit_triangle(cp,true,0,b2,false);
    backend.submit_work(true);
    std::fill_n(MEM(b2),4,uint8_t(0x77));
    sample_texel(cp,a2,target,40);
    sample_texel(cp,b2,target,40);
    for (uint32_t i = 0; i < 4; ++i) assert(MEM(b2)[i] == 0x77);
    assert(MEM(b2+0x800)[0] == 0 && MEM(b2+0x800)[1] == 255 && MEM(b2+0x800)[3] == 255);
    // Part 3: CPU writes to an overlapping target on page 0x1E000 must not be hidden by exporting c1.
    constexpr uint32_t c1 = 0x1e000, c2 = 0x1e100;
    std::fill_n(MEM(c1),0x1100,uint8_t(0x22));
    submit_triangle(cp,false,0,c1,false);
    submit_triangle(cp,true,0,c2,false);
    backend.submit_work(true);
    std::fill_n(MEM(c2),4,uint8_t(0x88));
    backend.store_surface(fixture_surface(c1));
    sample_texel(cp,c2,target,40);
    for (uint32_t i = 0; i < 4; ++i) assert(MEM(c2)[i] == 0x88);
    assert(MEM(c2+0xf00)[0] == 0 && MEM(c2+0xf00)[1] == 255 && MEM(c2+0xf00)[3] == 255);
}

// Shrinking a compatible target's guest coverage without reallocation must claim pending CPU writes
// before replacing the watch and must not leave out-of-coverage tail bytes in owned.
void shrunk_target_coverage() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    auto wide = fixture_surface(0x18000);
    wide.pitch = 64;
    wide.image_size = 0x2000;
    auto narrow = fixture_surface(0x18000);
    narrow.pitch = 32;
    narrow.image_size = 0x1000;
    std::fill_n(MEM(0x18000),0x2000,uint8_t(0x11));
    recorder.clear(resources.color(wide).image,{1,0,0,1});
    resources.written(wide);
    recorder.finish(true);
    // Unannounced CPU writes to both the retained half and the tail that leaves coverage.
    std::fill_n(MEM(0x18000),4,uint8_t(0x55));
    std::fill_n(MEM(0x19000),4,uint8_t(0x66));
    // Rebind narrower coverage (!allocate, !same_coverage).
    resources.color(narrow);
    // Sampling narrow with a different format forces non-exported store_target; CPU write must survive.
    gx2::Texture alias{};
    alias.surface = narrow;
    alias.surface.format = 1;
    alias.view_num_mips = alias.view_num_slices = 1;
    resources.sample(alias);
    for (uint32_t i = 0; i < 4; ++i) assert(MEM(0x18000)[i] == 0x55);
    // Tail [0x19000..0x1A000) was dropped from owned; guest_changed + rebinding wide must not overwrite it.
    resources.guest_changed(0x19000,0x1000);
    resources.color(wide);
    resources.store_surface(wide);
    for (uint32_t i = 0; i < 4; ++i) assert(MEM(0x19000)[i] == 0x66);
    // Also verify clean shrink (no prior CPU write on tail): tail leaves owned, so later CPU write +
    // guest_changed + rebind wide must not overwrite the tail.
    auto wide2 = fixture_surface(0x20000);
    wide2.pitch = 64;
    wide2.image_size = 0x2000;
    auto narrow2 = fixture_surface(0x20000);
    narrow2.pitch = 32;
    narrow2.image_size = 0x1000;
    std::fill_n(MEM(0x20000),0x2000,uint8_t(0x11));
    recorder.clear(resources.color(wide2).image,{1,0,0,1});
    resources.written(wide2);
    recorder.finish(true);
    resources.color(narrow2);
    std::fill_n(MEM(0x21000),4,uint8_t(0x77));
    resources.guest_changed(0x21000,0x1000);
    resources.color(wide2);
    resources.store_surface(wide2);
    for (uint32_t i = 0; i < 4; ++i) assert(MEM(0x21000)[i] == 0x77);
    recorder.finish(true);
}

// Layers of an array can share a page. A CPU write to one, without an invalidate, must not discard what
// the GPU drew to the others. An invalidate names the bytes the CPU wrote, and a written page whose bytes
// did not change was rewritten as a whole, so both give the CPU layers that kept their old bytes.
void shared_page_layers() {
    auto &device = display::open_vulkan().device;
    constexpr uint8_t old = 0x11;
    struct Case { bool tracked, invalidate; std::array<uint8_t,4> cpu, expected; };
    // Zero in cpu leaves the layer alone. Every layer is drawn with 30 plus its index first. Layer 0 has the
    // address of the array, so its sample reads the target and finds no CPU write without an invalidate.
    for (const auto &c : {Case{true,false,{0,77,0,0},{30,77,32,33}}, Case{false,false,{0,77,0,0},{30,77,32,33}},
                          Case{true,true,{old,old,old,old},{old,old,old,old}},
                          Case{true,true,{0x42,old,old,old},{0x42,old,old,old}},
                          Case{false,true,{0x42,old,old,old},{0x42,old,old,old}},
                          Case{true,false,{old,old,old,old},{30,old,old,old}}}) {
        gx2::vk::Recorder recorder(device);
        gx2::vk::Resources resources(device,recorder);
        if (!c.tracked) resources.detach_watches();
        auto s = fixture_surface(0x18000);
        s.dim = 5;
        s.width = s.height = 16;
        s.depth = 4;
        s.tile_mode = 2;
        gx2::calc_surface(s);
        const uint32_t layer_bytes = s.image_size/4;
        assert(s.image_size == 0x1000);
        std::fill_n(MEM(s.image),uint32_t(s.image_size),old);
        for (uint32_t layer = 0; layer < 4; ++layer) {
            auto view = resources.color(s,0,layer);
            recorder.upload_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,layer,std::vector<uint8_t>(16*16*4,uint8_t(30+layer)));
            resources.written(s,0,layer);
        }
        for (uint32_t layer = 0; layer < 4; ++layer)
            if (c.cpu[layer]) std::fill_n(MEM(s.image)+layer*layer_bytes,layer_bytes,c.cpu[layer]);
        if (c.invalidate) resources.guest_changed(s.image,s.image_size);
        for (uint32_t layer = 0; layer < 4; ++layer) {
            gx2::Texture tex{};
            tex.surface = s;
            tex.surface.image = s.image + layer*layer_bytes;
            tex.surface.dim = tex.surface.depth = 1;
            tex.view_num_mips = tex.view_num_slices = 1;
            gx2::calc_surface(tex.surface);
            auto view = resources.sample(tex);
            const auto pixels = recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4);
            if (std::ranges::count(pixels,c.expected[layer]) != ptrdiff_t(pixels.size())) {
                std::fprintf(stderr,"shared page tracked %d invalidate %d cpu %u layer %u: got %u, expected %u\n",
                             c.tracked,c.invalidate,c.cpu[0],layer,pixels[0],c.expected[layer]);
                assert(false);
            }
            if (c.expected[layer] == c.cpu[layer]) assert(MEM(s.image)[layer*layer_bytes] == c.cpu[layer]);
        }
        recorder.finish(true);
    }
}

// Acquiring the foreground bucket must discard cached targets and textures in the 40 MiB free area
// [0xE0000000, 0xE2800000), which the kernel overwrites on foreground handoff.
void foreground_free_area_discard(latte::Processor &cp) {
    constexpr uint32_t fb = 0xe0001000, tex = 0xe0004000;
    std::fill_n(MEM(fb),0x1000,uint8_t(0x12));
    std::fill_n(MEM(tex),0x1000,uint8_t(0x33));
    submit_triangle(cp,true,0,fb,false);
    sample_texel(cp,tex,0x18000);
    expect_scan(fixture_surface(0x18000),{0x33,0x33,0x33,0x33});
    latte::release_bucket();
    // Simulate another foreground title and kernel::give_copy_data overwriting the free area.
    std::fill_n(MEM(fb),0x1000,uint8_t(0x66));
    std::fill_n(MEM(tex),0x1000,uint8_t(0x77));
    latte::acquire_bucket();
    sample_texel(cp,fb,target);
    expect_scan(fixture_surface(target),{0x66,0x66,0x66,0x66});
    sample_texel(cp,tex,target);
    expect_scan(fixture_surface(target),{0x77,0x77,0x77,0x77});
}

// Releasing an exited process tears down its renderer context and prunes its display front once
// another process takes over the screen, without disturbing surviving processes.
void release_exited_process(latte::Processor &cp) {
    auto &backend = gx2::renderer();
    Process *survivor = tls_process;
    auto run_doomed = [&](Process &doomed, bool hand_over_before_release) {
        std::vector<uint8_t> memory(ram,ram+sizeof low_ram);
        doomed.mem = memory.data();
        auto *saved_ram = std::exchange(ram,doomed.mem);
        std::weak_ptr<gx2::DisplayListTracker> tracker;
        {
            ProcessScope scope(&doomed);
            display::set_owner(&doomed, 0);
            tracker = backend.display_list_tracker();
            submit_triangle(cp,false,0,target,false);
            backend.scan_surface(fixture_surface(target),display::kTv,32,32);
            backend.swap();
            assert(display::flip(&doomed).images[display::kTv].texture != nullptr);
        }
        ram = saved_ram;
        if (hand_over_before_release) {
            display::set_owner(survivor, 0);
            submit_triangle(cp,true,0,target,false);
            backend.scan_surface(fixture_surface(target),display::kTv,32,32);
            backend.swap();
        }
        backend.release_process(doomed);
        assert(tracker.expired());
        doomed.mem = nullptr;
        if (hand_over_before_release) {
            assert(display::flip(&doomed).images[display::kTv].texture == nullptr);
        } else {
            // Still shown until survivor flips its first frame as owner.
            assert(display::flip(&doomed).images[display::kTv].texture != nullptr);
            display::set_owner(survivor, 0);
            submit_triangle(cp,true,0,target,false);
            backend.scan_surface(fixture_surface(target),display::kTv,32,32);
            backend.swap();
            assert(display::flip(&doomed).images[display::kTv].texture == nullptr);
        }
        expect_scan(fixture_surface(target),{0,255,0,255});
    };
    Process doomed1, doomed2;
    run_doomed(doomed1,true);
    run_doomed(doomed2,false);
}

void target_format_alias(latte::Processor &cp) {
    constexpr uint32_t source = 0x18000;
    std::fill_n(MEM(source),uint32_t(fixture_surface(source).image_size),uint8_t(23));
    submit_triangle(cp,true,0,source,false);
    sample_texel(cp,source,target,32,1,true);
    expect_scan(fixture_surface(target),{255,255,255,255});

    // A narrower texture needs a copy. Reusing it flushes the preceding textured draw.
    auto wide = fixture_surface(0x20000);
    wide.width = wide.pitch = 64;
    wide.image_size = 64*32*4;
    constexpr uint32_t cb = 0x8000;
    host<gx2::ColorBuffer>(cb)->surface = wide;
    const float red[]{1,0,0,1}, green[]{0,1,0,1};
    gx2::renderer().clear_color(cb,red);
    sample_texel(cp,wide.image,target,64);
    expect_scan(fixture_surface(target),{255,0,0,255});
    gx2::renderer().clear_color(cb,green);
    sample_texel(cp,source,0x1c000);
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto before = sampled_copies;
#endif
    sample_texel(cp,wide.image,target,64);
    expect_scan(fixture_surface(target),{0,255,0,255});
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(sampled_copies == before + 1);
#endif
}

void bounded_target_hash(bool overlap) {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    constexpr uint32_t address = 0x30000;
    auto s = fixture_surface(address);
    s.width = s.height = s.pitch = 128;
    s.image_size = 128*128*4;
    const gx2::TextureSpan probe{address+s.image_size,gx2::kBlockBytes};
    gx2::WriteTracker tracker;
    const bool trackable = tracker.track(probe);
    if (trackable) tracker.untrack(probe);
    auto alias = s;
    alias.image = address+256;
    std::memset(MEM(address),23,uint32_t(s.image_size)+256);
    resources.color(s);
    resources.written(s);
    if (overlap) {
        resources.color(alias);
        resources.written(alias);
    }
    MEM(address)[4096] = 97;
    resources.guest_changed(address,uint32_t(s.image_size)+(overlap ? 256 : 0));
    assert(!resources.drawn_color(s));
    assert(!overlap || !resources.drawn_color(alias));
    const auto counts = resources.take_invalidations();
    assert(counts.target_bytes == (trackable ? 0u : (overlap ? 2 : 1)*uint32_t(s.image_size)));
    if (trackable) {
        assert(counts.watch_bytes == 0);
        assert(counts.scans == (tracker.is_sync_mode() ? 0u : 1u));
    }
    recorder.finish(true);
}

void replaced_target_mips(bool compatible) {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    auto old = fixture_surface(0x18000);
    old.mip_levels = 2;
    old.mipmaps = 0x23000;
    old.mipmap_size = 4096;
    resources.color(old);
    resources.written(old);
    if (compatible) {
        auto mip = resources.color(old,1);
        constexpr auto dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        recorder.image_access(mip.image,mip.range,dst,VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkClearColorValue green{{0,1,0,1}};
        vkCmdClearColorImage(recorder.commands(),mip.image->handle,dst,&green,1,&mip.range);
        resources.written(old,1);
    }

    auto next = old;
    if (!compatible) next.mip_levels = 3;
    next.mipmaps = 0x33000;
    std::memset(MEM(next.mipmaps),0x6a,next.mipmap_size);
    auto mapped = resources.color(next);
    resources.written(next);

    MEM(old.mipmaps)[0] = 97;
    resources.guest_changed(old.mipmaps,1);
    assert(resources.drawn_color(next));
    if (compatible) {
        assert(MEM(old.mipmaps)[1] == 255);
        const auto pixels = recorder.readback_plane(mapped.image,VK_IMAGE_ASPECT_COLOR_BIT,1,0,4);
        assert(std::ranges::all_of(pixels,[](uint8_t v) { return v == 0x6a; }));
    }
    MEM(next.mipmaps)[0] = 97;
    resources.guest_changed(next.mipmaps,1);
    assert(!resources.drawn_color(next));
    recorder.finish(true);
}

void cube_mips(bool reverse) {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    gx2::Texture tex{};
    auto &s = tex.surface;
    s = fixture_surface(0x20000);
    s.dim = 3;
    s.depth = tex.view_num_slices = 6;
    s.mip_levels = tex.view_num_mips = 2;
    s.tile_mode = 4;
    gx2::calc_surface(s);
    s.mipmaps = s.image + 0x6800;
    auto render = [&](uint32_t level, uint32_t first_face, uint8_t extra) {
        auto t = fixture_surface(level ? s.mipmaps : s.image);
        t.dim = 5;
        t.depth = 6;
        t.width = t.height = 32 >> level;
        t.tile_mode = gx2::surface_level_info(s,level).tile_mode;
        gx2::calc_surface(t);
        for (uint32_t face = first_face; face < 6; ++face) {
            auto view = resources.color(t,0,face);
            std::vector<uint8_t> pixels((32 >> level)*(32 >> level)*4,1+level*6+face+extra);
            recorder.upload_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,face,pixels);
            resources.written(t,0,face);
        }
    };
    render(reverse,0,0);
    render(!reverse,0,0);
    for (bool redraw : {false,true}) {
        if (redraw) render(0,5,20);
        recorder.take_activity();
#ifdef GX2_TEST_WRAP_PIPELINE
        const auto before = image_copies;
#endif
        auto view = resources.sample(tex);
#ifdef GX2_TEST_WRAP_PIPELINE
        // One copy per changed level even when it has six faces.
        assert(image_copies == before + (redraw ? 1u : 2u));
#endif
        assert(view.range.levelCount == 2 && recorder.take_activity().readback_bytes == 0);
        for (uint32_t level = 0; level < 2; ++level)
            for (uint32_t face = 0; face < 6; ++face) {
                auto pixels = recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,level,face,4);
                const auto expected = 1+level*6+face+(redraw && !level && face == 5 ? 20 : 0);
                assert(std::ranges::all_of(pixels,[&](uint8_t v) { return v == expected; }));
            }
    }
    // Partial cubemap mip chain: mips 0..1 owned by GPU targets while mips 2..3 stay in guest memory.
    gx2::Texture partial{};
    auto &ps = partial.surface;
    ps = fixture_surface(0x40000);
    ps.dim = 3;
    ps.depth = partial.view_num_slices = 6;
    ps.mip_levels = partial.view_num_mips = 4;
    ps.tile_mode = 4;
    gx2::calc_surface(ps);
    ps.mipmaps = ps.image + ps.mip_offsets[0];
    for (uint32_t level = 2; level < 4; ++level)
        for (uint32_t face = 0; face < 6; ++face)
            gx2::write_level(ps,level,face,std::vector<uint8_t>((32 >> level)*(32 >> level)*4,40+level*6+face));
    for (uint32_t level = 0; level < 2; ++level) {
        auto t = fixture_surface(level ? ps.mipmaps : ps.image);
        t.dim = 5;
        t.depth = 6;
        t.width = t.height = 32 >> level;
        t.tile_mode = gx2::surface_level_info(ps,level).tile_mode;
        gx2::calc_surface(t);
        for (uint32_t face = 0; face < 6; ++face) {
            auto v = resources.color(t,0,face);
            std::vector<uint8_t> pixels((32 >> level)*(32 >> level)*4,1+level*6+face);
            recorder.upload_plane(v.image,VK_IMAGE_ASPECT_COLOR_BIT,0,face,pixels);
            resources.written(t,0,face);
        }
    }
    recorder.take_activity();
    auto pview = resources.sample(partial);
    assert(recorder.take_activity().readback_bytes == 0);
    for (uint32_t level = 0; level < 4; ++level)
        for (uint32_t face = 0; face < 6; ++face) {
            const uint8_t want = (level < 2 ? 1 : 40) + level*6 + face;
            auto pixels = recorder.readback_plane(pview.image,VK_IMAGE_ASPECT_COLOR_BIT,level,face,4);
            assert(std::ranges::all_of(pixels,[&](uint8_t v) { return v == want; }));
        }
}

void renderer_mode_defaults() {
    const auto previous = gx2::vk::renderer_mode();
    if (!std::getenv("RECOMP_LATTE_RENDERER_MODE")) {
        assert(previous == gx2::vk::RendererMode::Performance && gx2::vk::performance_mode());
        if (!std::getenv("RECOMP_LATTE_TIGHT_SNAPSHOTS")) assert(gx2::vk::tight_feedback_snapshots());
        if (!std::getenv("RECOMP_LATTE_FRAME_AHEAD")) assert(gx2::vk::speculative_retirement());
    }
    gx2::vk::set_renderer_mode(gx2::vk::RendererMode::Accurate);
    if (!std::getenv("RECOMP_LATTE_RENDERER_MODE")) {
        assert(!gx2::vk::performance_mode());
        if (!std::getenv("RECOMP_LATTE_TIGHT_SNAPSHOTS")) assert(!gx2::vk::tight_feedback_snapshots());
        if (!std::getenv("RECOMP_LATTE_FRAME_AHEAD")) assert(!gx2::vk::speculative_retirement());
    }
    gx2::vk::set_renderer_mode(previous);
}

// A cube drawn one face at a time and sampled in between, as Splatoon and Mario Kart 8 build their
// reflection maps. The first samples write faces back to guest memory. Later samples copy every face
// on the GPU while the guest still holds those bytes, and read the guest once it does not.
struct FaceCube {
    gx2::vk::Recorder recorder;
    gx2::vk::Resources resources;
    gx2::Texture tex{};
    std::array<std::array<uint8_t,6>,2> want{};
    // Runs every draw and sample in a command buffer submission of its own.
    bool submissions = false;
    uint64_t submission = 0;

    explicit FaceCube(gx2::vk::Device &device, bool tracked = true, uint32_t size = 32, uint32_t address = 0x20000)
        : recorder(device), resources(device,recorder) {
        if (!tracked) resources.detach_watches();
        auto &s = tex.surface;
        s = fixture_surface(address);
        s.dim = 3;
        s.width = s.height = size;
        s.depth = tex.view_num_slices = 6;
        s.mip_levels = tex.view_num_mips = 2;
        s.tile_mode = size < 32 ? 2 : 4;
        gx2::calc_surface(s);
        s.mipmaps = s.image + 0x6800;
        for (uint32_t face = 0; face < 6; ++face) draw(1,face,uint8_t(100+face));
        // Every face is in guest memory after this round.
        for (uint32_t face = 0; face < 6; ++face) {
            draw(0,face,uint8_t(1+face));
            resources.sample(tex);
        }
        recorder.take_activity();
    }
    ~FaceCube() { recorder.finish(true); }
    gx2::Surface target(uint32_t level) const {
        const auto &s = tex.surface;
        auto t = fixture_surface(level ? s.mipmaps : s.image);
        t.dim = 5;
        t.depth = 6;
        t.width = t.height = uint32_t(s.width) >> level;
        t.tile_mode = gx2::surface_level_info(s,level).tile_mode;
        gx2::calc_surface(t);
        return t;
    }
    std::vector<uint8_t> pixels(uint32_t level, uint8_t value) const {
        const uint32_t edge = uint32_t(tex.surface.width) >> level;
        return std::vector<uint8_t>(edge*edge*4,value);
    }
    struct Submission {
        explicit Submission(FaceCube &cube) {
            if (!cube.submissions) return;
            latte::set_current_submission(++cube.submission);
            cube.resources.submission_draw();
        }
        ~Submission() { latte::set_current_submission(0); }
    };
    void draw(uint32_t level, uint32_t face, uint8_t value) {
        const Submission scope(*this);
        const auto t = target(level);
        auto view = resources.color(t,0,face);
        recorder.upload_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,face,pixels(level,value));
        resources.written(t,0,face);
        want[level][face] = value;
    }
    void cpu_write(uint32_t face, uint8_t value) {
        gx2::write_level(tex.surface,0,face,pixels(0,value));
        want[0][face] = value;
    }
    gx2::TextureSpan face_span(uint32_t face) const {
        const auto t = target(0);
        return {t.image+face*(t.image_size/6),t.image_size/6};
    }
    // Samples the cube, checks every face and returns the bytes read back for it.
    uint64_t sample() {
        const Submission scope(*this);
        recorder.take_activity();
        auto view = resources.sample(tex);
        const auto bytes = recorder.take_activity().readback_bytes;
        for (uint32_t level = 0; level < 2; ++level)
            for (uint32_t face = 0; face < 6; ++face) {
                const auto got = recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,level,face,4);
                const auto expected = want[level][face];
                if (!std::ranges::all_of(got,[&](uint8_t v) { return v == expected; })) {
                    std::fprintf(stderr,"cube level %u face %u: got %u, expected %u\n",level,face,got[0],expected);
                    assert(false);
                }
            }
        return bytes;
    }
};

void cube_map_reuse() {
    renderer_mode_defaults();
    const auto previous = gx2::vk::renderer_mode();
    auto &device = display::open_vulkan().device;
    for (const auto mode : {gx2::vk::RendererMode::Accurate,gx2::vk::RendererMode::Performance}) {
        gx2::vk::set_renderer_mode(mode);
        for (const uint32_t size : {32u,16u}) {
            // Faces of the smaller cube share pages, so storing or drawing one touches its neighbors' pages.
            {
                FaceCube cube(device,true,size);
                for (uint8_t round = 1; round < 3; ++round)
                    for (uint32_t face = 0; face < 6; ++face) {
                        cube.draw(0,face,uint8_t(20*round+face));
                        assert(!cube.sample());
                    }
            }
            // The CPU changes a stored face, with and without a cache flush. Redrawing it ends the slow path.
            for (const bool announced : {false,true}) {
                FaceCube cube(device,true,size);
                cube.draw(0,4,30);
                assert(!cube.sample());
                cube.cpu_write(1,77);
                const auto span = cube.face_span(1);
                if (announced) cube.resources.guest_changed(span.addr,span.size);
                cube.draw(0,5,31);
                cube.sample();
                cube.draw(0,0,32);
                cube.sample();
                for (uint32_t face = 0; face < 6; ++face) {
                    cube.draw(0,face,uint8_t(40+face));
                    cube.sample();
                }
                cube.draw(0,2,50);
                assert(!cube.sample());
            }
            // A repeated sample reuses the copy of the cube. A draw or a cache flush after a CPU write ends that.
            for (const bool announced : {false,true}) {
                FaceCube cube(device,true,size);
                cube.draw(0,4,30);
                for (unsigned n = 0; n < 3; ++n) assert(!cube.sample());
                cube.cpu_write(1,77);
                const auto span = cube.face_span(1);
                if (announced) cube.resources.guest_changed(span.addr,span.size);
                else cube.draw(0,5,31);
                cube.sample();
            }
            // The CPU changes a face and leaves the pixels drawn to its neighbor, which can share its page.
            {
                FaceCube cube(device,true,size);
                cube.draw(0,0,30);
                assert(!cube.sample());
                cube.cpu_write(1,77);
                cube.draw(0,5,31);
                cube.sample();
            }
            // The CPU changes a face of a cube that no store covers yet.
            for (const bool tracked : {true,false}) {
                FaceCube cube(device,tracked,size);
                for (uint32_t face = 0; face < 6; ++face) cube.draw(0,face,uint8_t(10+face));
                assert(!cube.sample());
                cube.draw(0,0,30);
                cube.cpu_write(1,77);
                cube.sample();
            }
            // A draw replaces what the CPU wrote to the face before it, also when the target already owned the
            // face. A write after the draw still shows.
            for (const bool tracked : {true,false})
                for (const bool submissions : {false,true})
                    for (const uint32_t owned : {1u,6u})
                        for (const uint32_t written : {1u,6u})
                            for (const bool sampled : {false,true}) {
                                if (written > owned) continue;
                                FaceCube cube(device,tracked,size);
                                cube.submissions = submissions;
                                for (uint32_t face = 0; face < owned; ++face) cube.draw(0,face,uint8_t(10+face));
                                if (sampled && owned == 6) cube.sample();
                                for (uint32_t face = 0; face < written; ++face) cube.cpu_write(face,uint8_t(80+face));
                                for (uint32_t face = 0; face < written; ++face) cube.draw(0,face,uint8_t(50+face));
                                cube.sample();
                                cube.draw(0,0,60);
                                cube.cpu_write(0,99);
                                cube.sample();
                            }
            // One byte of a face is enough, and a flush alone shows it, also when no face was stored before.
            for (const bool stored : {true,false}) {
                FaceCube cube(device,true,size);
                if (!stored)
                    for (uint32_t face = 0; face < 6; ++face) cube.draw(0,face,uint8_t(1+face));
                cube.draw(0,4,30);
                assert(!cube.sample());
                const auto span = cube.face_span(1);
                MEM(span.addr)[0] = 99;
                cube.resources.guest_changed(span.addr,span.size);
                auto view = cube.resources.sample(cube.tex);
                auto got = cube.recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,1,4);
                assert(std::ranges::count(got,99) == 1 && std::ranges::count(got,2) == ptrdiff_t(got.size())-1);
                got = cube.recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,4,4);
                assert(std::ranges::all_of(got,[](uint8_t v) { return v == 30; }));
            }
            // A write that keeps the bytes keeps the faces.
            {
                FaceCube cube(device,true,size);
                cube.draw(0,5,31);
                cube.cpu_write(1,2);
                assert(!cube.sample());
            }
            // The CPU changes the face drawn last, which no store covers yet.
            {
                FaceCube cube(device,true,size);
                cube.draw(0,5,31);
                cube.cpu_write(5,78);
                cube.sample();
            }
            // A face reloaded from the guest no longer has the stored pixels, even if the CPU restores the bytes.
            {
                FaceCube cube(device,true,size);
                const auto span = cube.face_span(1);
                cube.cpu_write(1,77);
                cube.resources.guest_changed(span.addr,span.size);
                cube.resources.color(cube.target(0),0,1);
                cube.cpu_write(1,2);
                cube.draw(0,4,30);
                cube.sample();
            }
        }
        // The cube starts in the middle of a page. An older array keeps the layer in the first half, which
        // the CPU writes all the time. Those writes change no face, and one inside a face still shows.
        {
            FaceCube cube(device,true,32,0x20800);
            auto older = cube.target(0);
            older.image = 0x20000;
            older.depth = 2;
            older.height = 16;
            older.tile_mode = 2;
            gx2::calc_surface(older);
            assert(older.image_size == 0x1000);
            for (uint32_t layer : {0u,1u}) {
                auto view = cube.resources.color(older,0,layer);
                cube.recorder.upload_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,layer,std::vector<uint8_t>(0x800,9));
                cube.resources.written(older,0,layer);
            }
            for (uint8_t round = 0; round < 4; ++round) {
                cube.draw(0,0,uint8_t(60+round));
                std::memset(MEM(uint32_t(older.image)),200+round,0x800);
                assert(!cube.sample());
            }
            cube.draw(0,0,70);
            std::memset(MEM(uint32_t(older.image)),210,0x800);
            cube.cpu_write(0,71);
            cube.sample();
            assert(std::ranges::all_of(std::span(MEM(uint32_t(older.image)),0x800),[](uint8_t v) { return v == 210; }));
        }
        // Another surface draws the stored pixels of a face over the cube's newer ones.
        {
            FaceCube cube(device);
            cube.draw(0,3,60);
            auto alias = cube.target(0);
            alias.image = cube.face_span(3).addr;
            alias.dim = 1;
            alias.depth = 1;
            gx2::calc_surface(alias);
            auto view = cube.resources.color(alias);
            cube.recorder.upload_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,cube.pixels(0,4));
            cube.resources.written(alias);
            cube.want[0][3] = 4;
            for (uint32_t face : {5u,4u}) {
                cube.draw(0,face,uint8_t(60+face));
                cube.sample();
            }
        }
        // The CPU writes a stored face while draws and samples store and check the cube. Nothing announces
        // the writes. The last one can land at any point of them, and a sample after the next draw shows it.
        {
            FaceCube cube(device);
            const auto span = cube.face_span(1);
            for (uint32_t round = 0; round < 64; ++round) {
                cube.draw(0,1,uint8_t(100+round));
                cube.cpu_write(5,uint8_t(round));
                cube.resources.sample(cube.tex);
                cube.draw(0,5,uint8_t(1+round));
                std::atomic<bool> done{};
                std::thread cpu([&done,round,bytes = MEM(span.addr),size = span.size] {
                    for (uint32_t n = 0; n <= round; ++n) std::memset(bytes,int(180+n),size);
                    done = true;
                });
                for (uint32_t n = 0; !done; ++n) {
                    cube.draw(0,2+n%4,uint8_t(n));
                    cube.resources.sample(cube.tex);
                }
                cpu.join();
                cube.want[0][1] = uint8_t(180+round);
                cube.draw(0,0,uint8_t(round));
                cube.sample();
            }
        }
        // Nothing reports CPU writes without tracking, so the faces go through guest memory.
        {
            FaceCube cube(device,false);
            cube.draw(0,4,30);
            assert(cube.sample());
            cube.cpu_write(1,77);
            cube.draw(0,5,31);
            assert(cube.sample());
        }
    }
    gx2::vk::set_renderer_mode(previous);
}

// A cube whose levels are drawn into and sampled over several frames. Each level is one array target with six
// layers, as the command processor binds faces, or six targets of one face each.
struct DrawnCube {
    enum class Faces { Layers, Separate, SeparateUnrotated };
    static constexpr uint32_t kFrames = 64; // More than a target stays out of a cube after the CPU changed it.
    gx2::vk::Recorder recorder;
    gx2::vk::Resources resources;
    gx2::Texture tex{};
    Faces faces;
    std::array<std::array<uint8_t,6>,3> want{};
    struct Work { unsigned copies; uint64_t readback; };

    DrawnCube(gx2::vk::Device &device, Faces faces, uint32_t levels, uint32_t size = 32, uint32_t tile_mode = 4,
              uint32_t address = 0x20000)
        : recorder(device), resources(device,recorder), faces(faces) {
        auto &s = tex.surface;
        s = fixture_surface(address);
        s.dim = 3;
        s.width = s.height = size;
        s.depth = tex.view_num_slices = 6;
        s.mip_levels = tex.view_num_mips = levels;
        s.tile_mode = tile_mode;
        gx2::calc_surface(s);
        if (levels > 1) s.mipmaps = s.image + s.mip_offsets[0];
    }
    ~DrawnCube() { recorder.finish(true); }
    uint32_t levels() const { return tex.surface.mip_levels; }
    gx2::Surface level(uint32_t mip) const {
        const auto &s = tex.surface;
        auto t = fixture_surface(!mip ? uint32_t(s.image) : s.mipmaps + (mip == 1 ? 0u : uint32_t(s.mip_offsets[mip-1])));
        t.dim = 5;
        t.depth = 6;
        t.width = t.height = uint32_t(s.width) >> mip;
        t.tile_mode = gx2::surface_level_info(s,mip).tile_mode;
        gx2::calc_surface(t);
        return t;
    }
    // The target a draw to a face binds, and its layer there.
    std::pair<gx2::Surface,uint32_t> target(uint32_t mip, uint32_t face) const {
        auto t = level(mip);
        if (faces == Faces::Layers) return {t,face};
        t.image = t.image + face*(t.image_size/6);
        t.dim = t.depth = 1;
        gx2::calc_surface(t);
        // Macro tiling moves each slice of an array to other banks. A face on its own needs that as a swizzle.
        if (t.tile_mode >= 4 && faces == Faces::Separate) t.swizzle = t.swizzle | (face*2 & 7) << 8;
        return {t,0};
    }
    std::vector<uint8_t> pixels(uint32_t mip, uint8_t value) const {
        const uint32_t edge = uint32_t(tex.surface.width) >> mip;
        return std::vector<uint8_t>(edge*edge*4,value);
    }
    void fill(const gx2::vk::BorrowedView &view, uint32_t mip, uint8_t value) {
        recorder.upload_plane(*view.owner,VK_IMAGE_ASPECT_COLOR_BIT,view.range.baseMipLevel,view.range.baseArrayLayer,
                              pixels(mip,value));
    }
    void draw(uint32_t mip, uint32_t face, uint8_t value) {
        const auto [t,layer] = target(mip,face);
        const auto view = resources.color_fast(t,0,layer);
        fill(view,mip,value);
        resources.written_fast(view.target_token,t,0,layer);
        want[mip][face] = value;
    }
    void draw_all(uint8_t first) {
        for (uint32_t mip = 0; mip < levels(); ++mip)
            for (uint32_t face = 0; face < 6; ++face) draw(mip,face,uint8_t(first+mip*6+face));
    }
    void cpu_write(uint32_t mip, uint32_t face, uint8_t value) {
        gx2::write_level(tex.surface,mip,face,pixels(mip,value));
        want[mip][face] = value;
    }
    void check(const gx2::vk::TextureView &view) {
        for (uint32_t mip = 0; mip < levels(); ++mip)
            for (uint32_t face = 0; face < 6; ++face) {
                const auto got = recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,view.range.baseMipLevel+mip,
                                                         view.range.baseArrayLayer+face,4);
                if (!std::ranges::all_of(got,[&](uint8_t v) { return v == want[mip][face]; })) {
                    std::fprintf(stderr,"drawn cube level %u face %u: got %u, expected %u\n",mip,face,got[0],want[mip][face]);
                    assert(false);
                }
            }
    }
    // Samples the cube, checks every pixel and returns what the sample cost.
    Work sample() {
        recorder.take_activity();
        const auto before = copies();
        const auto view = resources.sample(tex);
        const Work work{copies()-before,recorder.take_activity().readback_bytes};
        check(view);
        return work;
    }
    // One frame that draws every face and samples the cube.
    Work frame(uint8_t first) {
        resources.next_frame();
        const auto before = copies();
        draw_all(first);
        const auto drawing = copies()-before;
        auto work = sample();
        work.copies += drawing;
        return work;
    }
    static unsigned copies() {
#ifdef GX2_TEST_WRAP_PIPELINE
        return image_copies;
#else
        return 0;
#endif
    }
};

// From the second frame on, draws go straight to the sampled cube.
void cube_direct_faces() {
    using Faces = DrawnCube::Faces;
    auto &device = display::open_vulkan().device;
    const auto idle = [](DrawnCube::Work work) { return !work.copies && !work.readback; };
    struct Shape { uint32_t levels, size, tile_mode; };
    // Macro tiled, macro tiled with a micro tiled second level, micro tiled and linear.
    for (const auto [levels,size,tile_mode] : {Shape{1,32,4},Shape{2,64,4},Shape{2,32,4},Shape{3,64,2},Shape{1,64,1}})
        for (const auto faces : {Faces::Layers,Faces::Separate}) {
            DrawnCube cube(device,faces,levels,size,tile_mode);
            const auto first = cube.frame(1);
            const auto second = cube.frame(40), third = cube.frame(80);
            std::fprintf(stderr,"cube-direct %s levels=%u size=%u mode=%u: copies %u %u %u, readback %llu %llu %llu\n",
                faces == Faces::Layers ? "layers" : "separate",levels,size,tile_mode,first.copies,second.copies,third.copies,
                (unsigned long long)first.readback,(unsigned long long)second.readback,(unsigned long long)third.readback);
#ifdef GX2_TEST_WRAP_PIPELINE
            // An array with one level is a cube already.
            assert(first.copies == (faces == Faces::Separate ? 6*levels : levels > 1 ? levels : 0));
#endif
            assert(!first.readback && idle(second) && idle(third));
            // Sampling after each face costs nothing either, and a repeated sample still sees the last draw.
            for (uint32_t mip = 0; mip < levels; ++mip)
                for (uint32_t face = 0; face < 6; ++face) {
                    cube.draw(mip,face,uint8_t(120+mip*6+face));
                    assert(idle(cube.sample()) && idle(cube.sample()));
                }
            // A texture cache flush without a CPU write changes nothing.
            cube.resources.invalidate_textures_only();
            assert(idle(cube.frame(150)));
        }
    // Faces without the bank swizzle of their slice hold other texels of the cube, so they convert through memory.
    {
        DrawnCube cube(device,Faces::SeparateUnrotated,1,64);
        for (uint8_t round = 0; round < 3; ++round) {
            cube.resources.next_frame();
            for (uint32_t face = 0; face < 6; ++face) {
                const auto [t,layer] = cube.target(0,face);
                auto rows = cube.pixels(0,0);
                for (size_t i = 0; i < rows.size(); ++i) rows[i] = uint8_t(i/4/64*3+face+round);
                const auto view = cube.resources.color_fast(t,0,layer);
                cube.recorder.upload_plane(*view.owner,VK_IMAGE_ASPECT_COLOR_BIT,0,0,rows);
                cube.resources.written(t,0,layer);
            }
            const auto view = cube.resources.sample(cube.tex);
            for (uint32_t face = 0; face < 6; ++face) {
                uint32_t width, height;
                const auto got = cube.recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,face,4);
                assert(got == gx2::read_level(cube.tex.surface,0,face,width,height));
            }
        }
    }
    for (const auto faces : {Faces::Layers,Faces::Separate})
        for (const uint32_t mip : {0u,1u})
            for (const bool announced : {false,true}) {
                // The CPU replaces one face. The others keep their drawn pixels, on shared pages too.
                DrawnCube cube(device,faces,2,32,announced ? 2 : 4);
                cube.frame(1);
                assert(idle(cube.frame(20)));
                cube.cpu_write(mip,2,200);
                const auto t = cube.level(mip);
                const uint32_t bytes = t.image_size/6;
                if (announced) cube.resources.guest_changed(t.image+2*bytes,bytes);
                cube.draw(mip,4,201);
                cube.sample();
                // Redrawn faces replace what the CPU wrote, and leave the CPU's pixels elsewhere.
                cube.draw(mip,5,202);
                cube.sample();
                cube.draw(mip,2,203);
                cube.sample();
                // Surviving targets stay off the cube during the backoff window rather than thrashing.
                for (uint32_t n = 0; n < 10; ++n) cube.resources.next_frame();
                const auto backoff1 = cube.frame(40);
                const auto backoff2 = cube.frame(50);
                const auto backoff3 = cube.frame(55);
#ifdef GX2_TEST_WRAP_PIPELINE
                assert(backoff1.copies > 0 && backoff2.copies > 0 && backoff3.copies == backoff2.copies);
#else
                (void)backoff1; (void)backoff2; (void)backoff3;
#endif
                for (uint32_t n = 0; n < DrawnCube::kFrames; ++n) cube.resources.next_frame();
                cube.frame(60);
                assert(idle(cube.frame(100)));
            }
    // Another array ends on the cube's first page and the CPU rewrites it every frame.
    {
        DrawnCube cube(device,Faces::Layers,2,32,4,0x20800);
        auto older = cube.level(0);
        older.image = 0x20000;
        older.depth = 2;
        older.height = 16;
        older.tile_mode = 2;
        gx2::calc_surface(older);
        assert(older.image_size == 0x1000);
        for (uint32_t layer : {0u,1u}) {
            const auto view = cube.resources.color_fast(older,0,layer);
            cube.recorder.upload_plane(*view.owner,VK_IMAGE_ASPECT_COLOR_BIT,0,layer,std::vector<uint8_t>(0x800,9));
            cube.resources.written(older,0,layer);
        }
        cube.frame(1);
        for (uint8_t round = 0; round < 4; ++round) {
            std::memset(MEM(uint32_t(older.image)),200+round,0x800);
            assert(idle(cube.frame(uint8_t(20*round+20))));
        }
        cube.cpu_write(0,0,99);
        cube.draw(0,1,98);
        cube.sample();
        assert(std::ranges::all_of(std::span(MEM(uint32_t(older.image)),0x800),[](uint8_t v) { return v == 203; }));
    }
    for (const auto faces : {Faces::Layers,Faces::Separate}) {
        // A draw that bound its target before the sample moved it keeps its pixels.
        {
            DrawnCube cube(device,faces,2);
            cube.draw_all(1);
            const auto [t,layer] = cube.target(1,3);
            const auto view = cube.resources.color_fast(t,0,layer);
            cube.sample();
            cube.fill(view,1,77);
            cube.resources.written_fast(view.target_token,t,0,layer);
            cube.want[1][3] = 77;
            cube.sample();
            cube.frame(20);
            assert(idle(cube.frame(40)));
        }
        // Every other reader of a target finds what was drawn to the cube.
        {
            DrawnCube cube(device,faces,2);
            cube.frame(1);
            cube.frame(30);
            for (uint32_t mip : {0u,1u}) {
                const auto [t,layer] = cube.target(mip,3);
                gx2::Texture slice{};
                slice.surface = t;
                slice.view_num_mips = 1;
                slice.view_first_slice = layer;
                slice.view_num_slices = 1;
                const auto want = [&](const std::vector<uint8_t> &got) {
                    return std::ranges::all_of(got,[&](uint8_t v) { return v == cube.want[mip][3]; });
                };
                cube.draw(mip,3,uint8_t(210+mip));
                slice.surface.dim = slice.surface.depth = 1;
                gx2::calc_surface(slice.surface);
                auto view = cube.resources.sample(slice);
                if (faces == Faces::Layers) view = [&] {
                    slice.surface = t;
                    return cube.resources.sample(slice);
                }();
                assert(want(cube.recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,view.range.baseMipLevel,
                                                         view.range.baseArrayLayer,4)));
                cube.draw(mip,3,uint8_t(220+mip));
                assert(want(cube.recorder.readback_plane(cube.resources.drawn_color(t),VK_IMAGE_ASPECT_COLOR_BIT,0,layer,4)));
                cube.draw(mip,3,uint8_t(230+mip));
                cube.resources.store_surface(t);
                uint32_t width, height;
                assert(want(gx2::read_level(cube.tex.surface,mip,3,width,height)));
                // Callers of color() address the target's own image.
                cube.draw(mip,3,uint8_t(240+mip));
                const auto own = cube.resources.color(t,0,layer);
                assert(want(cube.recorder.readback_plane(own.image,VK_IMAGE_ASPECT_COLOR_BIT,0,layer,4)));
                cube.sample();
            }
        }
        // A discarded recording takes its draws and copies with it.
        for (const unsigned frames : {1u,2u,3u}) {
            DrawnCube cube(device,faces,2);
            for (unsigned n = 0; n < frames; ++n) {
                cube.frame(uint8_t(1+20*n));
                cube.recorder.finish(true);
            }
            const auto kept = cube.want;
            cube.draw(0,1,150);
            cube.draw(1,2,151);
            cube.resources.sample(cube.tex);
            cube.draw(1,2,152);
#ifdef GX2_TEST_WRAP_PIPELINE
            fail_staging = true;
            try { cube.recorder.reserve_stage(2u<<20); assert(false); }
            catch (const gx2::vk::Error &err) { assert(err.result == VK_ERROR_OUT_OF_DEVICE_MEMORY); }
            cube.want = kept;
#endif
            cube.sample();
            cube.frame(100);
            cube.frame(120);
            assert(idle(cube.frame(140)));
        }
        // Draws leave the cube at another render scale and come back.
        {
            DrawnCube cube(device,faces,2);
            cube.frame(1);
            assert(idle(cube.frame(20)));
            gx2::vk::set_render_scale(2);
            cube.frame(40);
            cube.frame(60);
            gx2::vk::set_render_scale(1);
            for (uint32_t n = 0; n < DrawnCube::kFrames; ++n) cube.resources.next_frame();
            cube.frame(80);
            assert(idle(cube.frame(100)));
        }
        // A nonresident stream export overlapping a homed cube face must leave the home before reloading.
        {
            DrawnCube cube(device,faces,2);
            cube.frame(1);
            assert(idle(cube.frame(20)));
            const auto [t,layer] = cube.target(0,2);
            const auto bytes = faces == Faces::Layers ? t.image_size / 6 : t.image_size;
            const gx2::TextureSpan span{t.image + layer * bytes, bytes};
            cube.resources.materialize_stream(std::span(&span,1));
            std::memset(MEM(span.addr), 177, span.size);
            cube.resources.reload_stream(std::span(&span,1));
            cube.want[0][2] = 177;
            cube.sample();
            // Subsequent drawn_color() sync must not overwrite the reloaded pixels with stale cube contents.
            const auto got = cube.recorder.readback_plane(cube.resources.drawn_color(t),
                                                          VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 4);
            assert(std::ranges::all_of(got,[](uint8_t v) { return v == 177; }));
        }
    }
}

// Real draws and queued clears to every face of a mipmapped cube, and a shader that samples each of them.
void cube_direct_draws() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    for (const auto faces : {DrawnCube::Faces::Layers,DrawnCube::Faces::Separate})
        for (const bool cleared : {false,true}) {
            DrawnCube cube(device,faces,2,32,2);
            auto &resources = cube.resources;
            Raster raster(device,cube.recorder,resources);
            gx2::ShaderRegisters regs{};
            auto state = triangle_state(regs);
            uint32_t alu[4]{};
            regs.ps_constants = alu;
            regs.ps_size = 128;
            const uint32_t color_ps = 0x1D00, cube_ps = 0x1C00;
            write_cube_shader(cube_ps);
            // MOV R0 = c0; EXP R0.
            gpu_word(color_ps,2); gpu_word(color_ps+4,(8u << 26) | (3u << 18));
            gpu_word(color_ps+8,0); gpu_word(color_ps+12,(0x28u << 23) | (1u << 21) | (1u << 3) | (2u << 6) | (3u << 9));
            for (uint32_t k = 0; k < 4; ++k) {
                gpu_word(color_ps+16+8*k,256u | k << 10 | (k == 3 ? 1u << 31 : 0u));
                gpu_word(color_ps+20+8*k,(0x19u << 7) | (1u << 4) | (k << 29));
            }
            state.pixel_samplers[0][0] = 2u | (2u << 3) | (1u << 17);
            state.pixel_samplers[0][1] = 1023u << 10;
            auto &out = state.color_buffers[0];
            const auto draw = [&](uint32_t shader, std::array<float,4> constants) {
                for (unsigned k = 0; k < 4; ++k) alu[k] = std::bit_cast<uint32_t>(constants[k]);
                ++regs.ps_alu_gen;
                state.pixel_shader = shader;
                raster.draw(state,4,3,0,0,0,1);
            };
            const auto color = [](uint32_t frame, uint32_t mip, uint32_t face) {
                return std::array<uint8_t,4>{uint8_t(10*frame+5),uint8_t(100+50*mip),uint8_t(30*face+15),255};
            };
            constexpr float directions[6][3] = {{1,0,0},{-1,0,0},{0,1,0},{0,-1,0},{0,0,1},{0,0,-1}};
            for (uint32_t frame = 0; frame < 4; ++frame) {
                resources.next_frame();
                resources.begin_batch();
                const auto before = DrawnCube::copies();
                cube.recorder.take_activity();
                state.pixel_texture_set[0] = false;
                for (uint32_t mip = 0; mip < 2; ++mip)
                    for (uint32_t face = 0; face < 6; ++face) {
                        const auto [t,layer] = cube.target(mip,face);
                        const auto want = color(frame,mip,face);
                        std::array<float,4> rgba;
                        for (unsigned k = 0; k < 4; ++k) rgba[k] = want[k]/255.f;
                        if (cleared) raster.clear_color(t,0,layer,rgba.data());
                        out = {};
                        out.surface = t;
                        out.view_first_slice = layer;
                        out.view_num_slices = 1;
                        // A clear alone supplies the odd faces.
                        if (!cleared || !(face & 1)) draw(color_ps,rgba);
                    }
                state.pixel_textures[0] = cube.tex;
                state.pixel_textures[0].component_map = 0x00010203;
                state.pixel_texture_set[0] = true;
                std::vector<gx2::Surface> results;
                for (uint32_t mip = 0; mip < 2; ++mip)
                    for (uint32_t face = 0; face < 6; ++face) {
                        out = {};
                        out.surface = fixture_surface(0x40000+uint32_t(results.size())*0x1000u);
                        results.push_back(out.surface);
                        draw(cube_ps,{directions[face][0],directions[face][1],directions[face][2],float(mip)});
                    }
                raster.flush();
                [[maybe_unused]] const auto copies = DrawnCube::copies()-before;
                const auto readback = cube.recorder.take_activity().readback_bytes;
                std::fprintf(stderr,"cube-direct draws %s%s frame %u: copies %u, readback %llu\n",
                    faces == DrawnCube::Faces::Layers ? "layers" : "separate",cleared ? " cleared" : "",frame,copies,
                    (unsigned long long)readback);
                for (uint32_t n = 0; n < results.size(); ++n)
                    expect_rgba(cube.recorder.readback(resources.drawn_color(results[n])),color(frame,n/6,n%6));
                assert(!readback);
#ifdef GX2_TEST_WRAP_PIPELINE
                assert(!frame || !copies);
#endif
                resources.end_batch();
            }
            // Disjoint mip sampling: draw into mip 1 while sampling mip 0 of the homed cube.
            {
                resources.begin_batch();
                const auto [t1,layer1] = cube.target(1,0);
                out = {};
                out.surface = t1;
                out.view_first_slice = layer1;
                out.view_num_slices = 1;
                state.pixel_textures[0] = cube.tex;
                state.pixel_textures[0].view_first_mip = 0;
                state.pixel_textures[0].view_num_mips = 1;
                state.pixel_textures[0].component_map = 0x00010203;
                state.pixel_texture_set[0] = true;
                draw(cube_ps,{directions[3][0],directions[3][1],directions[3][2],0.f});
                // Feedback: draw into mip 0 face 0 while sampling mip 0 face 2 of the same homed cube.
                state.pixel_textures[0] = cube.tex;
                state.pixel_textures[0].component_map = 0x00010203;
                const auto [t0,layer0] = cube.target(0,0);
                out = {};
                out.surface = t0;
                out.view_first_slice = layer0;
                out.view_num_slices = 1;
                draw(cube_ps,{directions[2][0],directions[2][1],directions[2][2],0.f});
                raster.flush();
                const auto got1 = cube.recorder.readback_plane(resources.drawn_color(t1),VK_IMAGE_ASPECT_COLOR_BIT,0,layer1,4);
                const auto want1 = color(3,0,3);
                assert(got1.size() == 16*16*4);
                for (size_t i = 0; i < got1.size(); i += 4)
                    for (size_t c = 0; c < 4; ++c) assert(got1[i+c] == want1[c]);
                expect_rgba(cube.recorder.readback_plane(resources.drawn_color(t0),VK_IMAGE_ASPECT_COLOR_BIT,0,layer0,4),
                            color(3,0,2));
                resources.end_batch();
            }
            // Real raster-draw scale switch: changing scale must invalidate cached attachments and leave the cube home.
            {
                struct RestoreScale { ~RestoreScale() { set_render_scale(1); } } restore;
                resources.begin_batch();
                const auto [t,layer] = cube.target(0,1);
                out = {};
                out.surface = t;
                out.view_first_slice = layer;
                out.view_num_slices = 1;
                state.pixel_texture_set[0] = false;
                const std::array<uint8_t,4> c1{11,22,33,255}, c2{99,88,77,255};
                draw(color_ps,{c1[0]/255.f,c1[1]/255.f,c1[2]/255.f,1.f});
                // Switch to 2x with the exact same surface still cached in Raster::last_color_att.
                set_render_scale(2);
                draw(color_ps,{c2[0]/255.f,c2[1]/255.f,c2[2]/255.f,1.f});
                raster.flush();
                const auto drawn = resources.drawn_color(t);
                assert(drawn && drawn->scaled && drawn->scaled->scale == 2.f);
                expect_rgba(cube.recorder.readback_plane(drawn,VK_IMAGE_ASPECT_COLOR_BIT,0,layer,4),c2);
                // Sampling the cube must also see the 2x-drawn face rather than stale homed pixels.
                state.pixel_textures[0] = cube.tex;
                state.pixel_textures[0].component_map = 0x00010203;
                state.pixel_texture_set[0] = true;
                out = {};
                out.surface = fixture_surface(0x58000);
                draw(cube_ps,{directions[1][0],directions[1][1],directions[1][2],0.f});
                raster.flush();
                expect_rgba(cube.recorder.readback(resources.drawn_color(out.surface)),c2);
                resources.end_batch();
            }
        }
}

// Command buffers redraw every face of a cube that its target owns after the CPU reused the memory. A
// sample of the mipmapped cube then reads the new pixels.
void cube_redraw(latte::Processor &cp) {
    constexpr uint32_t cube = 0x20000, mips = 0x28000, face_bytes = 0x1000;
    auto draw_faces = [&](uint32_t level, bool green) {
        for (uint32_t face = 0; face < 6; ++face) {
            auto commands = triangle_commands(green,0,level ? mips : cube);
            commands.insert(commands.end()-3,{0x28060/4,level ? (3u << 10) | 1 : (15u << 10) | 3,
                                              0x280A0/4,(0x1Au << 2) | (2u << 8), 0x28080/4,face | (face << 13)});
            submit(cp,commands,false);
        }
    };
    std::fill_n(MEM(cube),uint32_t(mips+0x2000-cube),uint8_t(0));
    draw_faces(1,true);
    draw_faces(0,false);
    gx2::renderer().submit_work(true);
    std::fill_n(MEM(cube),6*face_bytes,uint8_t(0x55));
    draw_faces(0,true);
    gpu_word(ps,2); gpu_word(ps+4,1u<<23);
    gpu_word(ps+8,0); gpu_word(ps+12,(0x28u<<23) | (1u<<21) | 0x688);
    gpu_word(ps+16,0x10); gpu_word(ps+20,(0x688u<<9) | (0xFu<<28));
    gpu_word(ps+24,0x924u<<20); gpu_word(ps+28,0);
    submit(cp,{0x28040/4,target >> 8, 0x28060/4,(15u << 10) | 3, 0x280A0/4,0x1Au << 2, 0x28080/4,0, 0x28844/4,4,
               0x38000/4,3 | (2u << 3) | (3u << 8) | (31u << 19), 0x38004/4,(0x1Au << 26) | 31,
               0x38008/4,cube >> 8, 0x3800C/4,mips >> 8, 0x38010/4,0x688u << 16, 0x38014/4,1 | (5u << 17),
               0x38018/4,2u << 30, 0x3C000/4,1u << 17, 0x3C004/4,64u << 10,
               0xC0012D00,3,2},false);
    expect_scan(fixture_surface(target),{0,255,0,255});
}

void array_slice_2d_view() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    auto arr = fixture_surface(0x20000,0x820);
    arr.dim = 5;
    arr.depth = 6;
    arr.width = arr.height = 32;
    arr.tile_mode = 4;
    gx2::calc_surface(arr);
    for (uint32_t slice = 0; slice < 6; ++slice) {
        auto v = resources.color(arr,0,slice);
        std::vector<uint8_t> pixels(32*32*8, uint8_t(10 + slice));
        recorder.upload_plane(v.image,VK_IMAGE_ASPECT_COLOR_BIT,0,slice,pixels);
        resources.written(arr,0,slice);
    }
    gx2::Texture tex{};
    tex.surface = fixture_surface(0x20000,0x20);
    tex.surface.dim = 1;
    tex.surface.depth = 1;
    tex.surface.width = tex.surface.height = 32;
    tex.surface.tile_mode = 4;
    gx2::calc_surface(tex.surface);
    tex.view_num_mips = 1;
    tex.view_num_slices = 1;
    for (uint32_t slice : {0u, 3u}) {
        tex.view_first_slice = slice;
        recorder.take_activity();
        auto view = resources.sample(tex);
        assert(recorder.take_activity().readback_bytes == 0);
        assert(view.image->info.type == VK_IMAGE_VIEW_TYPE_2D_ARRAY && view.range.baseArrayLayer == slice && view.range.layerCount == 1);
        auto pixels = recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,slice,8);
        assert(std::ranges::all_of(pixels,[&](uint8_t v) { return v == uint8_t(10 + slice); }));
    }
    recorder.finish(true);
}

void cube_array() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    gx2::Texture tex{};
    auto &s = tex.surface;
    s = fixture_surface(0x20000);
    s.dim = 3;
    s.depth = tex.view_num_slices = 12;
    s.mip_levels = tex.view_num_mips = 2;
    gx2::calc_surface(s);
    s.mipmaps = s.image + s.mip_offsets[0];
    for (uint32_t level = 0; level < 2; ++level)
        for (uint32_t face = 0; face < 12; ++face)
            gx2::write_level(s,level,face,std::vector<uint8_t>((32 >> level)*(32 >> level)*4,1+face+12*level));
    auto view = resources.sample(tex);
    const uint32_t faces = device.enabled.imageCubeArray ? 12 : 6;
    assert(view.image->info.type == (device.enabled.imageCubeArray ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE));
    assert(view.range.layerCount == faces);
    for (uint32_t level = 0; level < 2; ++level)
        for (uint32_t face = 0; face < faces; ++face) {
            auto pixels = recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,level,face,4);
            assert(std::ranges::all_of(pixels,[&](uint8_t v) { return v == 1+face+12*level; }));
        }
    // A view that starts in the last cube still holds a whole one.
    tex.view_first_slice = 11;
    tex.view_num_slices = 1;
    view = resources.sample(tex);
    assert(view.range.baseArrayLayer == faces - 6 && view.range.layerCount == 6);
}

// The CPU replaces a level drawn as its own target, and only a sample after that invalidates it. The
// level then comes from guest memory, also when a newer target still supplies the other level.
void replaced_mip_level(bool other) {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    gx2::Texture tex{};
    auto &s = tex.surface;
    s = fixture_surface(0x20000);
    s.tile_mode = 4;
    s.mip_levels = tex.view_num_mips = 2;
    tex.view_num_slices = 1;
    gx2::calc_surface(s);
    s.mipmaps = 0x28000;
    auto draw = [&](uint32_t level, uint8_t value) {
        auto t = fixture_surface(level ? s.mipmaps : s.image);
        t.width = t.height = 32 >> level;
        t.tile_mode = gx2::surface_level_info(s,level).tile_mode;
        gx2::calc_surface(t);
        const auto view = resources.color(t);
        recorder.upload_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,
                              std::vector<uint8_t>(t.width*t.height*4,value));
        resources.written(t);
    };
    draw(0,11);
    if (other) draw(1,12);
    std::memset(MEM(s.image),77,s.image_size);
    resources.sample(tex);
    resources.guest_changed(s.image,s.image_size);
    const auto view = resources.sample(tex);
    for (uint32_t level = 0; level < (other ? 2u : 1u); ++level) {
        const auto pixels = recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,level,0,4);
        assert(std::ranges::all_of(pixels,[&](uint8_t v) { return v == (level ? 12 : 77); }));
    }
    recorder.finish(true);
}

void render_to_mip() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    gx2::Texture tex{};
    auto &s = tex.surface;
    s.image = 0x20000;
    s.dim = 1;
    s.width = s.height = 64;
    s.depth = 1;
    s.mip_levels = 3;
    s.format = 0x1a;
    s.tile_mode = 4;
    s.swizzle = 0x200;
    gx2::calc_surface(s);
    s.mipmaps = s.image + s.mip_offsets[0];
    tex.view_num_mips = 3;
    const uint32_t end = s.mipmaps + s.mipmap_size + 0x1000;
    std::memset(MEM(s.image),0x5c,end-s.image);
    // The Menu draws each level as its own target, sized to the level's padded pitch and height.
    auto level_target = [&](uint32_t level) {
        const auto info = gx2::surface_level_info(s,level);
        gx2::Surface t{};
        t.image = level ? s.mipmaps + (level == 1 ? 0u : uint32_t(s.mip_offsets[level-1])) : uint32_t(s.image);
        t.dim = 1;
        t.width = info.pitch;
        t.height = info.height;
        t.depth = t.mip_levels = 1;
        t.format = 0x1a;
        t.tile_mode = info.tile_mode;
        t.swizzle = s.swizzle & 0x700;
        gx2::calc_surface(t);
        return t;
    };
    auto draw = [&](const gx2::Surface &t, std::array<float,4> rgba) {
        auto view = resources.color(t);
        constexpr auto dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        recorder.image_access(view.image,view.range,dst,VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkClearColorValue color{};
        std::ranges::copy(rgba,color.float32);
        vkCmdClearColorImage(recorder.commands(),view.image->handle,dst,&color,1,&view.range);
        resources.written(t);
    };
    const std::array<std::array<uint8_t,4>,3> colors{{{255,0,0,255},{0,255,0,255},{0,0,255,255}}};
    auto sample = [&](uint32_t levels) {
        recorder.take_activity();
        tex.view_num_mips = levels;
        const auto view = resources.sample(tex);
        assert(recorder.take_activity().readback_bytes == 0);
        assert(std::all_of(MEM(s.image),MEM(end),[](uint8_t v) { return v == 0x5c; }));
        for (uint32_t level = 0; level < levels; ++level) {
            const auto pixels = recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,level,0,4);
            assert(pixels.size() == size_t(64 >> level)*(64 >> level)*4);
            for (size_t i = 0; i < pixels.size(); i += 4)
                assert(std::equal(colors[level].begin(),colors[level].end(),pixels.begin()+i));
        }
    };
    // An older target over levels 1 and 2 is superseded by the level targets.
    draw(fixture_surface(level_target(1).image+0x100),{1,1,0,1});
    for (uint32_t level = 0; level < 3; ++level)
        draw(level_target(level),{colors[level][0]/255.f,colors[level][1]/255.f,colors[level][2]/255.f,1});
    sample(3);
    // A cropped sample alternates between the base target and the rebuilt mip chain.
    auto cropped = tex;
    cropped.surface.width = 60;
    auto cropped_base = cropped;
    cropped_base.view_num_mips = 1;
    draw(level_target(0),{1,0,0,1});
    const auto base = resources.sample(cropped_base).image;
    draw(level_target(1),{0,1,0,1});
    const auto chain = resources.sample(cropped).image;
    assert(base->info.mips == 1 && chain->info.mips == 3);
    draw(level_target(0),{0,0,1,1});
    assert(resources.sample(cropped_base).image == base);
    const auto first = recorder.readback_plane(base,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4);
    assert(std::equal(colors[2].begin(),colors[2].end(),first.begin()));
    draw(level_target(1),{1,0,0,1});
    assert(resources.sample(cropped).image == chain);
    const auto second = recorder.readback_plane(chain,VK_IMAGE_ASPECT_COLOR_BIT,1,0,4);
    assert(std::equal(colors[0].begin(),colors[0].end(),second.begin()));
    draw(level_target(0),{1,0,0,1});
    draw(level_target(1),{0,1,0,1});
    // A newer misaligned target over level 2 does not affect a view of levels 0 and 1.
    auto partial = level_target(2);
    partial.image = partial.image+0x100;
    draw(partial,{1,1,1,1});
    sample(2);
    // A newer target that only overlaps level 2, like a scene buffer in reused memory, is not stored.
    // The level keeps guest memory.
    gx2::Surface over{};
    over.image = level_target(2).image-0x100;
    over.dim = 1;
    over.width = over.height = 64;
    over.depth = over.mip_levels = 1;
    over.format = 0x1a;
    over.tile_mode = 1;
    gx2::calc_surface(over);
    draw(over,{1,1,1,1});
    recorder.take_activity();
    tex.view_num_mips = 3;
    const auto view = resources.sample(tex);
    assert(recorder.take_activity().readback_bytes == 0);
    assert(std::all_of(MEM(s.image),MEM(end),[](uint8_t v) { return v == 0x5c; }));
    const auto level2 = recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,2,0,4);
    assert(std::all_of(level2.begin(),level2.end(),[](uint8_t v) { return v == 0x5c; }));
    // Capacity for a second mip does not imply that the base target owns its pixels.
    s = fixture_surface(0x38000);
    s.tile_mode = 2;
    s.mip_levels = tex.view_num_mips = 3;
    gx2::calc_surface(s);
    s.mipmaps = 0x3a000;
    draw(level_target(1),{0,1,0,1});
    draw(s,{1,0,0,1});
    auto last = resources.color(s,2);
    recorder.upload_plane(last.image,VK_IMAGE_ASPECT_COLOR_BIT,2,0,std::vector<uint8_t>(8*8*4,0x72));
    resources.written(s,2);
    auto mixed = resources.sample(tex);
    expect_rgba(recorder.readback_plane(mixed.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4),{255,0,0,255});
    auto smaller = recorder.readback_plane(mixed.image,VK_IMAGE_ASPECT_COLOR_BIT,1,0,4);
    for (size_t i = 0; i < smaller.size(); i += 4)
        assert(std::equal(colors[1].begin(),colors[1].end(),smaller.begin()+i));
    const auto tail = recorder.readback_plane(mixed.image,VK_IMAGE_ASPECT_COLOR_BIT,2,0,4);
    assert(std::ranges::all_of(tail,[](uint8_t v) { return v == 0x72; }));
    // A queued probe must still defer the copies after a cache hit.
    auto prime = [&] {
        for (unsigned i = 0; i < 3; ++i) {
            const auto full = resources.sample(tex);
            assert(full.image == mixed.image && full.range.baseMipLevel == 0 && full.range.levelCount == 3);
        }
        gx2::vk::SampleCopy queued;
        assert(!resources.sample_fast(tex,false,false,&queued).owner);
    };
    auto check = [&](uint32_t level, const std::array<uint8_t,4> &expected) {
        const auto fresh = resources.sample(tex);
        assert(fresh.range.baseMipLevel == 0 && fresh.range.levelCount == 3);
        const auto mip = recorder.readback_plane(fresh.image,VK_IMAGE_ASPECT_COLOR_BIT,level,0,4);
        assert(mip.size() == size_t(32 >> level)*(32 >> level)*4);
        for (size_t i = 0; i < mip.size(); i += 4)
            assert(std::equal(expected.begin(),expected.end(),mip.begin()+i));
    };
    prime();
    draw(level_target(1),{0,0,1,1});
    check(1,colors[2]);
    prime();
    draw(s,{0,1,0,1});
    check(0,colors[1]);
    // Rewrite the same primary image through a view that excludes the base level.
    auto shifted = tex;
    shifted.view_first_mip = 1;
    shifted.view_num_mips = 2;
    prime();
    const auto sub = resources.sample(shifted);
    assert(sub.image == mixed.image && sub.range.baseMipLevel == 1 && sub.range.levelCount == 2);
    prime();
    draw(level_target(1),{1,0,0,1});
    assert(resources.sample(shifted).image == mixed.image);
    check(1,colors[0]);
    // The third target gains its first revision after the view was cached.
    const auto third = level_target(2);
    (void)resources.color(third);
    prime();
    draw(third,{1,0,0,1});
    check(2,colors[0]);
    recorder.finish(true);
}

// Like the Menu's mip level targets, a tiled target spans its padded pitch. Its store must keep
// the bytes a newer target took over.
void masked_target_store() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    gx2::Surface tiled{};
    tiled.image = 0x20000;
    tiled.dim = 1;
    tiled.width = tiled.height = 64;
    tiled.depth = tiled.mip_levels = 1;
    tiled.format = 0x1a;
    tiled.tile_mode = 4;
    tiled.swizzle = 0x200;
    gx2::calc_surface(tiled);
    const uint32_t end = tiled.image+uint32_t(tiled.image_size);
    const auto newer = fixture_surface(end-0x100);
    std::memset(MEM(tiled.image),0x5c,newer.image+uint32_t(newer.image_size)-tiled.image);
    auto draw = [&](const gx2::Surface &t, const std::array<float,4> &rgba) {
        auto view = resources.color(t);
        recorder.clear(view.image,rgba);
        resources.written(t);
    };
    draw(tiled,{1,0,0,1});
    draw(newer,{0,1,0,1});
    resources.store_surface(tiled);
    for (uint32_t addr = tiled.image; addr < newer.image; addr += 4)
        assert(MEM(addr)[0] == 255 && MEM(addr)[1] == 0 && MEM(addr)[2] == 0 && MEM(addr)[3] == 255);
    assert(std::all_of(MEM(newer.image),MEM(end),[](uint8_t v) { return v == 0x5c; }));
    resources.store_surface(newer);
    assert(MEM(newer.image)[0] == 0 && MEM(newer.image)[1] == 255);
    recorder.finish(true);
}

void retained_target_pages() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    auto s = fixture_surface(0x30000);
    s.width = s.height = s.pitch = 128;
    s.image_size = 128*128*4;
    const gx2::TextureSpan probe{s.image+s.image_size,gx2::kBlockBytes};
    gx2::WriteTracker tracker;
    const bool trackable = tracker.track(probe);
    if (trackable) tracker.untrack(probe);

    resources.color(s);
    resources.written(s);
    resources.guest_changed(s.image,s.image_size,0,0,true);
    assert(!resources.drawn_color(s));
    resources.take_invalidations();
    resources.next_frame();

    const uint32_t written = s.image+gx2::kBlockBytes;
    MEM(written)[0] = 97;
    resources.color(s);
    resources.written(s);
    const auto counts = resources.take_invalidations();
    assert(counts.watch_bytes == (trackable ? 0u : uint32_t(s.image_size)));
    assert(counts.baseline_bytes == (trackable ? gx2::kBlockBytes : uint32_t(s.image_size)));
    // A second view claims the same pages. The first and last are only partially covered.
    auto alias = s;
    alias.image = s.image+256;
    alias.height = s.height-1;
    alias.image_size = s.image_size-512;
    resources.color(alias);
    resources.written(alias);
    assert(resources.take_invalidations().baseline_bytes == (trackable ? 2*gx2::kBlockBytes-512 : uint32_t(alias.image_size)));
    resources.written(s);
    assert(resources.take_invalidations().baseline_bytes == (trackable ? 0u : uint32_t(s.image_size)));
    resources.guest_changed(written,1);
    assert(resources.drawn_color(s));
    MEM(written)[0] = 71;
    resources.guest_changed(written,1);
    assert(!resources.drawn_color(s));
    recorder.finish(true);
}

void cpu_overlap_write(latte::Processor &cp) {
    constexpr uint32_t first = 0x18000, second = first+256;
    std::fill_n(MEM(first),32*32*4+256,uint8_t(33));
    submit_triangle(cp,true,0,first,false);
    submit_triangle(cp,true,0,second,false);
    std::fill_n(MEM(first),4,uint8_t(91));
    std::fill_n(MEM(second),4,uint8_t(117));
    auto &backend = gx2::renderer();
    backend.invalidate(gx2::kInvalidateTexture,first,260);
    sample_texel(cp,first,target);
    expect_scan(fixture_surface(target),{91,91,91,91});
    sample_texel(cp,second,target);
    expect_scan(fixture_surface(target),{117,117,117,117});
}

void copy_drawn_target(latte::Processor &cp, bool gpu_source) {
    constexpr uint32_t src = 0x18000, dst = 0x1a000, src_desc = 0x8000, dst_desc = 0x8100;
    auto from = fixture_surface(src), to = fixture_surface(dst);
    *host<gx2::Surface>(src_desc) = from;
    *host<gx2::Surface>(dst_desc) = to;
    if (gpu_source) submit_triangle(cp, true, 0, src, false);
    else std::fill_n(MEM(src), uint32_t(from.image_size), uint8_t(61));
    submit_triangle(cp, false, 0, dst, false);
    MEM(dst)[-1] = 0xc9;
    MEM(dst)[to.image_size] = 0x5b;
    uint32_t width, height;
    gx2::write_level(to, 0, 0, gx2::read_level(from, 0, 0, width, height));
    gx2::renderer().copy_surface(src_desc, 0, 0, dst_desc, 0, 0);
    sample_texel(cp, dst, target);
    expect_scan(fixture_surface(target), gpu_source ? std::array<uint8_t,4>{0,255,0,255}
                                                     : std::array<uint8_t,4>{61,61,61,61});
    assert(MEM(dst)[-1] == 0xc9 && MEM(dst)[to.image_size] == 0x5b);
}

void copy_narrow_mip() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    auto from = fixture_surface(0x18000), to = fixture_surface(0x1a000);
    from.width = to.width = 1;
    from.height = 8;
    from.mip_levels = 2;
    from.mipmaps = 0x23000;
    to.height = 4;
    gx2::calc_surface(from);
    gx2::calc_surface(to);
    std::memset(MEM(from.mipmaps),23,from.mipmap_size);
    const std::vector<uint8_t> expected{255,0,0,255, 0,255,0,255, 0,0,255,255, 255,255,255,255};
    auto mip = resources.color(from,1);
    recorder.upload_plane(mip.image,VK_IMAGE_ASPECT_COLOR_BIT,1,0,expected);
    resources.written(from,1);
    assert(resources.copy_surface(from,1,0,to,0,0));
    assert(recorder.readback(resources.drawn_color(to)) == expected);
}

void color_resolve(latte::Processor &cp) {
    constexpr uint32_t image = 0x18000;
    submit_triangle(cp,true,2,image,false);
    auto from = fixture_surface(image,0x1a,2), to = fixture_surface(target);
    assert(gx2::renderer().resolve_color(from,to,32,32));
    expect_scan(to,{0,255,0,255});
}

void depth_copy_layers() {
    auto &backend = gx2::renderer();
    constexpr uint32_t desc = 0x8100;
    auto &db = *host<gx2::DepthBuffer>(desc);
    auto from = fixture_surface(0x18000,0x0e), to = fixture_surface(0x24000,0x0e);
    to.dim = 5;
    to.depth = 2;
    to.tile_mode = 16;
    to.use = 4;
    gx2::calc_surface(to);
    std::fill_n(MEM(to.image),uint32_t(to.image_size),uint8_t(0xa5));
    db.surface = from;
    db.view_first_slice = 0;
    backend.clear_depth(desc,0.75f,0,1);
    db.surface = to;
    for (uint32_t layer : {0u,1u}) {
        db.view_first_slice = layer;
        backend.clear_depth(desc,layer ? 0.5f : 0.25f,0,1);
    }
    db.view_first_slice = 0;
    assert(backend.copy_depth(from,0,to,1,4,{1,2,31,30}));
    assert(MEM(to.image)[0] == 0xa5);
    backend.store_surfaces(to.image,to.image_size);
    for (uint32_t layer : {0u,1u}) {
        uint32_t width, height;
        auto rows = gx2::read_level(to,0,layer,width,height);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x) {
                float z;
                std::memcpy(&z,rows.data()+4*(y*width+x),4);
                const bool inside = x >= 1 && x < 31 && y >= 2 && y < 30;
                assert(std::abs(z - (!layer ? 0.25f : inside ? 0.75f : 0.5f)) < 1e-6f);
            }
    }
    assert(backend.copy_depth(to,0,to,1,4,{0,0,32,32}));
    auto readback = fixture_surface(0x2c000,0x0e);
    assert(backend.copy_depth(to,1,readback,0,4,{0,0,32,32}));
    uint32_t width, height;
    const auto rows = gx2::read_level(readback,0,0,width,height);
    for (size_t i = 0; i < rows.size(); i += 4) {
        float z;
        std::memcpy(&z,rows.data()+i,4);
        assert(std::abs(z - 0.25f) < 1e-6f);
    }
}

void scaled_depth() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device, recorder);
    constexpr uint32_t width = 13, height = 7;
    for (uint32_t guest : {0x11u, 5u}) {
        const auto format = resources.depth_format(guest);
        const bool stencils = format != VK_FORMAT_D16_UNORM;
        const VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT | (stencils ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        const ImageInfo info{{width, height, 1}, format,
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, aspects, 1, 2, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_VIEW_TYPE_2D_ARRAY};
        const VkImageSubresourceRange range{aspects, 0, 1, 1, 1};
        const uint32_t texel = depth_texel_bytes(format);
        std::vector<uint8_t> depth(width * height * texel), stencil(width * height);
        for (unsigned i = 0; i < stencil.size(); ++i) {
            const uint32_t z = format == VK_FORMAT_D32_SFLOAT_S8_UINT ? std::bit_cast<uint32_t>(i / 128.f) :
                format == VK_FORMAT_D16_UNORM ? i * 601 : i << 15;
            std::memcpy(&depth[texel*i], &z, texel);
            stencil[i] = uint8_t(i * 37);
        }
        for (float scale : {0.5f, 1.5f, 2.f}) {
            auto image = std::make_shared<Image>(device, info);
            assert(scales(device, *image, scale));
            recorder.upload_plane(image, VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, depth);
            if (stencils) recorder.upload_plane(image, VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, stencil);
            // Also exercise the fallback on drivers that support depth blits.
            scaled_target(device, recorder, image, range, scale, true);
            image->scaled->compute_depth = true;
            auto copy = scaled_target(device, recorder, image, range, scale);
            scaled_drawn(image, range);
            const auto z = recorder.readback_plane(image, VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, texel);
            const auto s = stencils ? recorder.readback_plane(image, VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 1) : stencil;
            const auto round_trip = [](unsigned p, unsigned size, unsigned scaled) {
                unsigned q = (2*p + 1) * scaled / (2*size);
                return (2*q + 1) * size / (2*scaled);
            };
            for (unsigned y = 0; y < height; ++y)
                for (unsigned x = 0; x < width; ++x) {
                    const auto from = round_trip(y, height, copy->extent.height) * width + round_trip(x, width, copy->extent.width);
                    const auto to = y * width + x;
                    assert(!stencils || s[to] == stencil[from]);
                    assert(!std::memcmp(&z[texel*to], &depth[texel*from], format == VK_FORMAT_D24_UNORM_S8_UINT ? 3 : texel));
                }
        }
    }
}

// A comparison sample settles a shadow map's scaled copy, texel for texel, and keeps it native.
void native_shadow_maps() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    gx2::Texture tex{};
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.surface = fixture_surface(0x24000,0xe);
    const auto image = resources.depth(tex.surface,0,{},true).image;
    const VkImageSubresourceRange range{image->info.aspects,0,1,0,1};
    resources.written(tex.surface,0,0,true);
    assert(scales(device,*image,2));
    const auto copy = scaled_target(device,rec,image,range,2);
    scaled_drawn(image,range);
    // The copy's draw: each native texel's value sits at the copy sample a downsample keeps.
    std::vector<float> drawn(64*64,1.f), native(32*32);
    for (unsigned y = 0; y < 32; ++y)
        for (unsigned x = 0; x < 32; ++x)
            drawn[(2*y+1)*64 + 2*x+1] = native[y*32+x] = float(y*32+x) / 1024;
    rec.upload_plane(copy,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,depth_plane(image->format,drawn));
    // A plain sample leaves the target scaled.
    assert(resources.sample(tex).image == image && image->scaled && !image->no_scale);
    assert(resources.sample(tex,true).image == image);
    assert(image->no_scale && !image->scaled && !scales(device,*image,2));
    const auto texel = depth_texel_bytes(image->format);
    const auto z = rec.readback_plane(image,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,texel);
    const uint32_t mask = image->format == VK_FORMAT_D24_UNORM_S8_UINT ? 0xffffffu : ~0u;
    for (unsigned i = 0; i < native.size(); ++i) {
        uint32_t word = 0;
        std::memcpy(&word,&z[texel*i],texel);
        assert((word & mask) == depth_word(image->format,native[i]));
    }
}

void depth_readback(bool msaa) {
    if (!msaa) depth_copy_layers();
    constexpr uint32_t src = 0x18000, dst = 0x1e000, desc = 0x8100;
    auto &backend = gx2::renderer();
    auto &db = *host<gx2::DepthBuffer>(desc);
    for (auto format : {5u,0x11u,0x12u,0x1cu}) {
        auto from = fixture_surface(src,format,msaa ? 2 : 0), to = fixture_surface(dst,format);
        db.surface = from;
        // D16 has no stencil to clear or copy.
        backend.clear_depth(desc,0.75f,0x51,3);
        MEM(dst)[-1] = 0xac;
        MEM(dst)[to.image_size] = 0x7e;
        for (uint32_t mode : {4u,8u,12u}) {
            std::fill_n(MEM(dst),uint32_t(to.image_size),uint8_t(0xa6));
            assert(backend.copy_depth(from,0,to,0,mode,{1,2,31,30}));
            uint32_t width, height;
            auto rows = gx2::read_level(to,0,0,width,height);
            size_t bytes = gx2::format_bits(format) / 8;
            uint32_t depth = format == 5 ? 0xbfff : format == 0x11 ? 0xbfffff : format == 0x12 ? 0xe80000 : 0x3f400000;
            size_t stencil = format == 5 ? bytes : bytes == 4 ? 3 : 4;
            for (uint32_t y = 0; y < height; ++y)
                for (uint32_t x = 0; x < width; ++x)
                    for (size_t i = 0; i < bytes; ++i) {
                        const bool inside = x >= 1 && x < 31 && y >= 2 && y < 30;
                        uint8_t expected = 0xa6;
                        if (inside && i < stencil && (mode & 4)) expected = depth >> (8*i);
                        if (inside && i == stencil && (mode & 8)) expected = 0x51;
                        assert(rows[(y*width+x)*bytes+i] == expected);
                    }
            assert(MEM(dst)[-1] == 0xac && MEM(dst)[to.image_size] == 0x7e);
        }
    }
}

// The guest offsets depth in units of 2^-16 on D16 (DB format 1) and of the same unit on a D24S8 buffer
// (DB format 3) whose host format may be D32F_S8. D16 rounds the result to its own precision. The
// stencil test, which always passes, has no stencil attachment to use on D16.
void polygon_offset(latte::Processor &cp) {
    submit_triangle(cp,false,0,target,false);
    using gx2::vk::hidden_by_environment;
    const auto &device = display::open_vulkan().device;
    // The device must take the exact offset whenever the driver offers either form of it.
    VkPhysicalDeviceDepthBiasControlFeaturesEXT bias{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT};
    for (const auto &extension : gx2::vk::enumerate<VkExtensionProperties>([&](auto count, auto values) {
             return vkEnumerateDeviceExtensionProperties(device.gpu(),nullptr,count,values);
         },"enumerate depth bias extensions"))
        if (!strcmp(extension.extensionName,VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,&bias};
            vkGetPhysicalDeviceFeatures2(device.gpu(),&features);
        }
    const bool float_form = bias.floatRepresentation && !hidden_by_environment("floatRepresentation");
    const bool exact = bias.depthBiasControl && !hidden_by_environment("depthBiasControl") &&
        !std::getenv("RECOMP_VK_DISABLE_OPTIONAL") &&
        (float_form || (bias.leastRepresentableValueForceUnormRepresentation && bias.depthBiasExact));
    assert(bool(device.cmd_set_depth_bias2) == exact);
    if (exact) assert((device.depth_bias_representation == VK_DEPTH_BIAS_REPRESENTATION_FLOAT_EXT) == float_form);
    for (auto [db_format,guest] : {std::pair{1u,5u},std::pair{3u,0x11u}}) {
        auto depth = fixture_surface(0x18000,guest), to = fixture_surface(0x20000,0x0e);
        const float precision = guest == 5 ? 2.f/65535 : 0.00001f;
        for (uint32_t enable : {0x1800u,0u}) {
            submit(cp,{0x28000/4,(15 << 10) | 3,0x2800C/4,depth.image >> 8,0x28010/4,db_format,0x28800/4,0x777,
                       0x28818/4,0x3F,0x2844C/4,0,0x28450/4,std::bit_cast<uint32_t>(0.5f),
                       0x28814/4,enable,0x28DF8/4,0xF0,0x28E04/4,std::bit_cast<uint32_t>(180.f),
                       0x28E0C/4,std::bit_cast<uint32_t>(180.f),0xC0012D00,3,2},false);
            assert(gx2::renderer().copy_depth(depth,0,to,0,4,{0,0,32,32}));
            float value;
            std::memcpy(&value,MEM(to.image),4);
            if (enable && (guest == 5 || exact))
                assert(std::abs(value - (0.5f + 180.f/65536)) < precision);
            else if (enable) assert(value > 0.5f);
            else assert(std::abs(value - 0.5f) < precision);
        }
        // The offset must not shrink with the depth, as float attachments' own units do.
        submit(cp,{0x28450/4,std::bit_cast<uint32_t>(0.1f),0x28814/4,0x1800,0xC0012D00,3,2},false);
        assert(gx2::renderer().copy_depth(depth,0,to,0,4,{0,0,32,32}));
        float low;
        std::memcpy(&low,MEM(to.image),4);
        std::printf("polygon-offset: format %u moved 0.1 by %g\n",guest,low - 0.1f);
        if (guest == 5 || exact)
            assert(std::abs(low - (0.1f + 180.f/65536)) < precision);
        submit(cp,{0x28450/4,std::bit_cast<uint32_t>(0.5f)},false);
        const auto read_depth = [&](uint32_t enable) {
            submit(cp,{0x28814/4,enable,0x28E0C/4,std::bit_cast<uint32_t>(-180.f),0xC0012D00,3,2},false);
            assert(gx2::renderer().copy_depth(depth,0,to,0,4,{0,0,32,32}));
            float value;
            std::memcpy(&value,MEM(to.image),4);
            return value;
        };
        const auto front_only = read_depth(0x800);
        const auto both = read_depth(0x1800);
        for (unsigned n = 0; n < 8; ++n) std::swap(ram[positions+8+n],ram[positions+16+n]);
        const auto reverse_front_only = read_depth(0x800);
        const auto reverse_both = read_depth(0x1800);
        for (unsigned n = 0; n < 8; ++n) std::swap(ram[positions+8+n],ram[positions+16+n]);
        const float rest = std::min(front_only,reverse_front_only);
        assert(std::abs(rest - 0.5f) < precision);
        assert(std::max(front_only,reverse_front_only) > rest);
        assert(std::min(both,reverse_both) < rest && std::max(both,reverse_both) > rest);
        assert((front_only > rest) == (both > rest));
    }
    std::printf("polygon-offset: %s depth bias, %s\n",!exact ? "default" : float_form ? "float" : "exact unorm",
                device.optimal_features(VK_FORMAT_D24_UNORM_S8_UINT) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT ? "D24" : "D32F");
}

void depth_as_r16() {
    using namespace gx2::vk;
    depth_window = true;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    auto surface = fixture_surface(0x100000,5);
    surface.dim = 5;
    surface.depth = 2;
    surface.width = surface.height = 832;
    surface.tile_mode = 4;
    surface.use = 4;
    gx2::calc_surface(surface);
    assert(surface.image_size == 0x2a4000);
    gx2::Texture tex{};
    tex.surface = surface;
    tex.surface.use = 1;
    tex.surface.width = tex.surface.height = 824;
    gx2::calc_surface(tex.surface);
    tex.view_num_slices = 2;
    tex.view_num_mips = 1;
    std::vector<float> z(832*832);
    for (unsigned layer = 0; layer < 2; ++layer) {
        auto target = resources.depth(surface,layer);
        assert(target.format == VK_FORMAT_D16_UNORM && target.range.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT);
        for (unsigned i = 0; i < z.size(); ++i) z[i] = ((i*2654435761u + layer*73u) & 0xffffffu) / 16777215.f;
        recorder.upload_plane(target.image,VK_IMAGE_ASPECT_DEPTH_BIT,0,layer,depth_plane(target.format,z));
        resources.written(surface,0,layer,true);
    }
    recorder.finish(true);
    recorder.take_activity();
    auto view = resources.sample(tex);
    recorder.finish(true);
    const auto activity = recorder.take_activity();
    // Only the texel kernels' job records upload; the transcode stages no guest bytes.
    assert(!activity.readback_bytes && activity.upload_bytes < 1024 && activity.submissions == 1);
    assert(resources.sample(tex).image == view.image);
    resources.store_surface(surface);
    for (unsigned layer = 0; layer < 2; ++layer) {
        uint32_t width, height;
        auto expected = gx2::read_level(tex.surface,0,layer,width,height);
        assert(recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,layer,2) == expected);
    }
    // Redraw both layers, then let the CPU replace just the first one.
    std::ranges::fill(z,0.f);
    for (unsigned layer = 0; layer < 2; ++layer) {
        auto target = resources.depth(surface,layer);
        recorder.upload_plane(target.image,VK_IMAGE_ASPECT_DEPTH_BIT,0,layer,depth_plane(target.format,z));
        resources.written(surface,0,layer,true);
    }
    auto redrawn = resources.sample(tex);
    auto zero = recorder.readback_plane(redrawn.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,2);
    assert(std::ranges::all_of(zero,[](uint8_t byte) { return !byte; }));
    std::memset(MEM(surface.image),0x5a,surface.image_size/2);
    resources.guest_changed(surface.image,surface.image_size/2,0,0,true);
    auto cpu = resources.sample(tex);
    auto pixels = recorder.readback_plane(cpu.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,2);
    assert(std::ranges::all_of(pixels,[](uint8_t byte) { return byte == 0x5a; }));
    assert(recorder.readback_plane(cpu.image,VK_IMAGE_ASPECT_COLOR_BIT,0,1,2) == zero);
}

// A texture smaller than the padded depth target it reads converts the target's bytes in the element
// order its descriptor names.
void cropped_depth_order() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    std::vector<float> z(64*64);
    for (uint32_t i = 0; i < z.size(); ++i) z[i] = float(i) / 4096;
    for (uint32_t format : {5u, 0x0eu})
    for (uint32_t layers : {1u, 2u}) {
        Resources resources(device,recorder);
        auto from = fixture_surface(0x30000,format);
        from.width = from.height = 64;
        from.dim = layers > 1 ? 5 : 1;
        from.depth = layers;
        from.tile_mode = 4;
        from.use = 4;
        gx2::calc_surface(from);
        auto drawn = [&](uint32_t layer) {
            auto plane = z;
            if (layer) std::ranges::reverse(plane);
            return plane;
        };
        for (uint32_t layer = 0; layer < layers; ++layer) {
            const auto target = resources.depth(from,layer).image;
            recorder.upload_plane(target,VK_IMAGE_ASPECT_DEPTH_BIT,0,layer,depth_plane(target->format,drawn(layer)));
            resources.written(from,0,layer,true);
        }
        gx2::Texture tex{};
        tex.surface = from;
        tex.surface.width = 56;
        tex.surface.height = 60;
        gx2::calc_surface(tex.surface);
        assert(tex.surface.pitch == from.pitch && tex.surface.image_size == from.image_size);
        tex.view_num_mips = 1;
        tex.view_num_slices = layers;
        const uint32_t bytes = gx2::format_bits(format) / 8;
        std::vector<std::vector<uint8_t>> texels;
        const bool orders[] = {true,false,true};
        for (bool depth_order : orders) {
            tex.surface.use = depth_order ? 4 : 1;
            const auto view = resources.sample(tex);
            for (uint32_t layer = 0; layer < layers; ++layer)
                texels.push_back(recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,layer,bytes));
        }
        resources.store_surface(from);
        for (size_t n = 0; n < texels.size(); ++n) {
            uint32_t width, height;
            assert(gx2::read_level(tex.surface,0,n % layers,width,height,orders[n / layers]) == texels[n]);
        }
        if (format == 0x0e)
            for (uint32_t layer = 0; layer < layers; ++layer) {
                const auto expected = drawn(layer);
                for (uint32_t y = 0; y < 60; ++y)
                    assert(!std::memcmp(texels[layer].data() + y*56*4,&expected[y*64],56*4));
            }
        recorder.finish(true);
    }
}

void target_array_views(bool depth) {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    auto first = fixture_surface(0x30000,depth ? 5 : 0x1a);
    first.tile_mode = 4;
    first.use = depth ? 4 : 2;
    first.width = first.height = 64;
    gx2::calc_surface(first);
    auto array = first;
    array.dim = 5;
    array.depth = 2;
    gx2::calc_surface(array);
    assert(array.image_size == 2 * first.image_size);
    std::fill_n(MEM(first.image),uint32_t(array.image_size),uint8_t(0x55));
    auto bind = [&](const gx2::Surface &s, uint32_t layer, float z) {
        auto v = depth ? resources.depth(s,layer) : resources.color(s,0,layer);
        recorder.image_access(v.image,v.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        if (depth) {
            VkClearDepthStencilValue value{z,0};
            vkCmdClearDepthStencilImage(recorder.commands(),v.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        &value,1,&v.range);
        } else {
            VkClearColorValue value{{z,z,z,z}};
            vkCmdClearColorImage(recorder.commands(),v.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 &value,1,&v.range);
        }
        resources.written(s,0,layer,depth);
    };
    bind(first,0,0.5f);
    bind(array,1,1.f);
    recorder.take_activity();
    bind(first,0,0.f);
    assert(recorder.take_activity().readback_bytes == 0);
    resources.store_surface(first);
    assert(MEM(first.image)[0] == 0 && MEM(first.image)[first.image_size] == 0x55);
    resources.store_surface(array);
    assert(MEM(first.image)[first.image_size] == 0xff);
    // A write through the first view must not reclaim a CPU-owned second layer.
    std::fill_n(MEM(first.image)+first.image_size,uint32_t(first.image_size),uint8_t(0x77));
    resources.guest_changed(first.image+first.image_size,first.image_size);
    bind(first,0,1.f);
    resources.store_surface(array);
    assert(MEM(first.image)[0] == 0xff && MEM(first.image)[first.image_size] == 0x77);
    recorder.finish(true);
}

void depth_clear_layers(uint32_t mode, bool descriptor_pitch = false) {
    auto &backend = gx2::renderer();
    auto depth = fixture_surface(0x18000,0x0e), to = fixture_surface(0x20000,0x0e);
    depth.dim = 5;
    depth.depth = 2;
    depth.tile_mode = mode;
    gx2::calc_surface(depth);
    if (descriptor_pitch) {
        depth.pitch = 32;
        depth.image_size = 2*32*32*4;
    }
    const uint32_t half = depth.image_size / 2;
    std::fill_n(MEM(depth.image),2*half,0xa5);
    backend.clear_depth_words(depth,0,2);
    for (uint32_t i = 0; i < 2*half; ++i) assert(MEM(depth.image)[i] == 0xa5);
    backend.clear_depth_words(depth,0x3f800000,0);
    for (uint32_t i = half; i < 2*half; ++i) assert(MEM(depth.image)[i] == 0xa5);
    backend.clear_depth_words(depth,0,1);
    auto invalid = depth;
    invalid.image_size = depth.image_size - 4;
    backend.clear_depth_words(invalid,0,0);
    for (uint32_t i = 0; i < half; ++i) {
        assert(MEM(depth.image)[i] == uint8_t(0x3f800000u >> (8*(i%4))));
        assert(MEM(depth.image)[half+i] == 0);
    }
    for (uint32_t layer : {0u,1u}) {
        assert(backend.copy_depth(depth,layer,to,0,4,{0,0,32,32}));
        uint32_t width, height;
        auto rows = gx2::read_level(to,0,0,width,height);
        for (size_t i = 0; i < rows.size(); i += 4) {
            uint32_t value;
            std::memcpy(&value,rows.data()+i,4);
            assert(value == (layer ? 0u : 0x3f800000u));
        }
    }
    constexpr uint32_t raw = 0xffc12345;
    backend.clear_depth_words(depth,raw,1);
    backend.store_surfaces(depth.image,depth.image_size);
    for (uint32_t i = 0; i < half; ++i) {
        assert(MEM(depth.image)[i] == uint8_t(0x3f800000u >> (8*(i%4))));
        assert(MEM(depth.image)[half+i] == uint8_t(raw >> (8*(i%4))));
    }
}

void depth_clear_words(latte::Processor &cp, bool foreground = false) {
    submit_triangle(cp,false,0,target,false);
    auto depth = fixture_surface(target,0x0e);
    constexpr uint32_t raw = 0xef753213;
    MEM(target)[-1] = 0x51;
    MEM(target)[depth.image_size] = 0xb3;
    // A uniform word and a word with varying bytes take different fill paths.
    for (const uint32_t word : {0x3d3d3d3du,0x00ff00ffu}) {
        gx2::renderer().clear_depth_words(depth,word);
        if (foreground) gx2::renderer().store_surfaces(target,depth.image_size);
        for (uint32_t i = 0; i < depth.image_size; ++i)
            assert(MEM(target)[i] == uint8_t(word >> (8*(i % 4))));
        assert(MEM(target)[-1] == 0x51 && MEM(target)[depth.image_size] == 0xb3);
    }
    gx2::renderer().clear_depth_words(depth,raw);
    if (foreground) gx2::renderer().store_surfaces(target,depth.image_size);
    for (uint32_t i = 0; i < depth.image_size; ++i)
        assert(MEM(target)[i] == uint8_t(raw >> (8*(i % 4))));
    assert(MEM(target)[-1] == 0x51 && MEM(target)[depth.image_size] == 0xb3);
    expect_scan(fixture_surface(target),{0x13,0x32,0x75,0xef});

    // A destination-only blend reads the raw clear through a color attachment.
    submit(cp,{0x28808/4,0x00cc0100,0x28780/4,0x100,0xC0012D00,3,2},false);
    expect_scan(fixture_surface(target),{0x13,0x32,0x75,0xef});
    if (foreground) {
        constexpr uint32_t db = 0x8200;
        host<gx2::DepthBuffer>(db)->surface = depth;
        gx2::renderer().clear_depth(db,0.75f,0,1);
        gx2::renderer().store_surfaces(target,depth.image_size);
        uint32_t word;
        std::memcpy(&word,MEM(target),sizeof word);
        assert(word == std::bit_cast<uint32_t>(0.75f));
    }
}

// The raw fill must not take one write-protect fault per page of the surface.
void depth_clear_faults() {
    auto depth = fixture_surface(target,0x0e);
    depth.width = depth.height = 256;
    gx2::calc_surface(depth);
    const gx2::TextureSpan probe{target,uint32_t(depth.image_size)};
    gx2::WriteTracker tracker;
    if (!tracker.track(probe)) return;
    tracker.untrack(probe);
    auto &backend = gx2::renderer();
    constexpr uint32_t raw = 0xef753213;
    // The first clear creates the target and its watch.
    backend.clear_depth_words(depth,raw);
    rusage before, after;
    getrusage(RUSAGE_THREAD,&before);
    backend.clear_depth_words(depth,raw ^ 1);
    getrusage(RUSAGE_THREAD,&after);
    const auto faults = after.ru_minflt - before.ru_minflt;
    std::fprintf(stderr,"depth_clear_faults: %ld faults, %u pages\n",faults,depth.image_size / gx2::kBlockBytes);
    assert(faults < depth.image_size / gx2::kBlockBytes / 4);
    for (uint32_t i = 0; i < depth.image_size; ++i) assert(MEM(target)[i] == uint8_t((raw ^ 1) >> (8*(i % 4))));
}

// A raw clear ending inside a page that a color target still owns leaves the baseline of that page current:
// a later CPU write to the rest of the page must not make the color target give up its own bytes.
void depth_clear_shared_page() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    constexpr uint32_t address = 0x30000;
    std::fill_n(MEM(address),0x4000,uint8_t(0));
    auto color = fixture_surface(address);
    color.width = color.height = 64;
    gx2::calc_surface(color);
    auto depth = fixture_surface(address,0x0e);
    depth.width = 64;
    depth.height = 24;
    gx2::calc_surface(depth);
    assert(color.image_size == 0x4000 && depth.image_size == 0x1800);
    recorder.clear(resources.color(color).image,{1,0,0,1});
    resources.written(color);
    resources.depth(depth);
    resources.written(depth,0,0,true);
    std::fill_n(MEM(address),uint32_t(depth.image_size),uint8_t(0x3d));
    resources.depth_words_written(depth,0x3d3d3d3d);
    std::fill_n(MEM(address+0x1800),0x100,uint8_t(0x77));
    resources.guest_changed(address+0x1800,0x100);
    resources.store_surface(color);
    for (uint32_t i = 0x1800; i < 0x1900; ++i) assert(MEM(address)[i] == 0x77);
    for (uint32_t i = 0x1900; i < 0x4000; i += 4)
        assert(MEM(address)[i] == 0xff && MEM(address)[i+1] == 0 && MEM(address)[i+2] == 0 && MEM(address)[i+3] == 0xff);
    recorder.finish(true);
}

// A depth copy over bytes its source no longer owns, on a page a color target still owns, keeps the baseline
// of that page current like a raw clear does.
void depth_copy_shared_page() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    constexpr uint32_t address = 0x30000;
    std::fill_n(MEM(address),0x4000,uint8_t(0));
    auto color = fixture_surface(address);
    color.width = color.height = 64;
    gx2::calc_surface(color);
    auto depth = fixture_surface(address,0x0e);
    depth.width = 64;
    depth.height = 24;
    gx2::calc_surface(depth);
    auto copy = fixture_surface(address,5);
    copy.width = 64;
    copy.height = 24;
    gx2::calc_surface(copy);
    assert(color.image_size == 0x4000 && depth.image_size == 0x1800 && copy.image_size == 0x1800);
    recorder.clear(resources.color(color).image,{1,0,0,1});
    resources.written(color);
    resources.depth(depth);
    resources.written(depth,0,0,true);
    std::fill_n(MEM(address),uint32_t(depth.image_size),uint8_t(0x3d));
    resources.depth_words_written(depth,0x3d3d3d3d);
    assert(resources.copy_depth(depth,0,copy,0,4,{0,0,64,24}));
    assert(MEM(address)[0] != 0x3d);
    std::fill_n(MEM(address+0x1800),0x100,uint8_t(0x77));
    resources.guest_changed(address+0x1800,0x100);
    resources.store_surface(color);
    for (uint32_t i = 0x1800; i < 0x1900; ++i) assert(MEM(address)[i] == 0x77);
    for (uint32_t i = 0x1900; i < 0x4000; i += 4)
        assert(MEM(address)[i] == 0xff && MEM(address)[i+1] == 0 && MEM(address)[i+2] == 0 && MEM(address)[i+3] == 0xff);
    recorder.finish(true);
}

// A depth copy into a depth buffer, another one or a layer of the source array, stays on the GPU.
// Storing the buffer afterwards writes the copied depth.
void depth_copy_gpu() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    auto from = fixture_surface(0x30000,0x0e), to = fixture_surface(0x34000,0x0e), array = fixture_surface(0x38000,0x0e);
    to.use = array.use = 4;
    array.dim = 5;
    array.depth = 2;
    gx2::calc_surface(array);
    std::fill_n(MEM(to.image),uint32_t(to.image_size),uint8_t(0xa5));
    std::fill_n(MEM(array.image),uint32_t(array.image_size),uint8_t(0xa5));
    const bool unorm = resources.depth_format(0x0e) == VK_FORMAT_D24_UNORM_S8_UINT;
    auto pattern = [&](uint32_t seed) {
        std::vector<uint8_t> data(32*32*4);
        for (uint32_t i = 0; i < 32*32; ++i) {
            const float z = float((i*seed) % 1021 + 1) / 1024;
            const uint32_t bits = unorm ? uint32_t(std::lround(z*16777215.f)) : std::bit_cast<uint32_t>(z);
            std::memcpy(&data[4*i],&bits,4);
        }
        return data;
    };
    const auto first = pattern(7), second = pattern(13);
    auto upload = [&](const gx2::Surface &s, uint32_t layer, const std::vector<uint8_t> &data) {
        recorder.upload_plane(resources.depth(s,layer).image,VK_IMAGE_ASPECT_DEPTH_BIT,0,layer,data);
        resources.written(s,0,layer,true);
    };
    upload(from,0,first);
    upload(array,0,first);
    upload(array,1,second);
    recorder.take_activity();
    assert(resources.copy_depth(from,0,to,0,4,{0,0,32,32}));
    assert(resources.copy_depth(array,0,array,1,4,{0,0,32,32}));
    assert(recorder.take_activity().readback_bytes == 0);
    assert(MEM(to.image)[0] == 0xa5 && MEM(array.image)[array.image_size-1] == 0xa5);
    auto depth_bits = [&](const gx2::Surface &s, uint32_t layer) {
        gx2::Texture tex{};
        tex.surface = s;
        tex.view_num_mips = 1;
        tex.view_first_slice = layer;
        tex.view_num_slices = 1;
        auto bytes = recorder.readback_plane(resources.sample(tex,true).image,VK_IMAGE_ASPECT_DEPTH_BIT,0,layer,4);
        if (unorm) for (size_t i = 3; i < bytes.size(); i += 4) bytes[i] = 0;
        return bytes;
    };
    assert(depth_bits(to,0) == first);
    assert(depth_bits(array,0) == first && depth_bits(array,1) == first);
    resources.store_surface(to);
    resources.store_surface(array);
    auto expect_stored = [&](const gx2::Surface &s, uint32_t layer) {
        uint32_t width, height;
        const auto rows = gx2::read_level(s,0,layer,width,height,true);
        assert(rows.size() == first.size());
        for (size_t i = 0; i < rows.size(); i += 4) {
            uint32_t bits;
            std::memcpy(&bits,&first[i],4);
            const float z = unorm ? (bits & 0xffffffu) / 16777215.f : std::bit_cast<float>(bits);
            assert(!std::memcmp(&rows[i],&z,4));
        }
    };
    expect_stored(to,0);
    expect_stored(array,0);
    expect_stored(array,1);
    recorder.finish(true);
}

// A DB to CB copy into each layer of a tiled R32F color array replaces its stale color pixels on
// the GPU. Color and shadow samples read the copied depth, and a store writes color tile order.
void tiled_depth_copy_gpu() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    // The GPU path keeps float depth. A D24 backing converts on the CPU.
    if (resources.depth_format(0x0e) == VK_FORMAT_D24_UNORM_S8_UINT) return;
    auto from = fixture_surface(0x30000,0x0e), first_layer = fixture_surface(0x40000,0x0e);
    first_layer.tile_mode = 4;
    gx2::calc_surface(first_layer);
    auto to = first_layer;
    to.dim = 5;
    to.depth = 2;
    gx2::calc_surface(to);
    assert(to.use == 0 && to.image_size == 2*first_layer.image_size);
    std::fill_n(MEM(to.image),uint32_t(to.image_size),uint8_t(0xa5));
    resources.color(first_layer);
    resources.written(first_layer);
    auto pattern = [](uint32_t seed) {
        std::vector<uint8_t> data(32*32*4);
        for (uint32_t i = 0; i < 32*32; ++i) {
            const float z = float((i*seed) % 1021 + 1) / 1024;
            std::memcpy(&data[4*i],&z,4);
        }
        return data;
    };
    const std::array layers{pattern(7),pattern(13)};
    recorder.take_activity();
    for (uint32_t layer : {0u,1u}) {
        recorder.upload_plane(resources.depth(from).image,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,layers[layer]);
        resources.written(from,0,0,true);
        assert(resources.copy_depth(from,0,layer ? to : first_layer,layer,4,{0,0,32,32}));
    }
    assert(recorder.take_activity().readback_bytes == 0);
    assert(MEM(to.image)[0] == 0xa5 && MEM(to.image)[to.image_size-1] == 0xa5);
    gx2::Texture tex{};
    tex.surface = to;
    tex.view_num_mips = 1;
    tex.view_num_slices = 2;
    for (bool comparison : {false,true}) {
        const auto view = resources.sample(tex,comparison);
        assert(recorder.take_activity().readback_bytes == 0);
        assert(view.range.aspectMask == (comparison ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT));
        for (uint32_t layer : {0u,1u})
            assert(recorder.readback_plane(view.image,VkImageAspectFlagBits(view.range.aspectMask),0,layer,4) == layers[layer]);
        recorder.take_activity();
    }
    resources.store_surface(to);
    for (uint32_t layer : {0u,1u}) {
        uint32_t width, height;
        assert(gx2::read_level(to,0,layer,width,height) == layers[layer]);
    }
    recorder.finish(true);
}

// A D16 DB to CB copy into each layer of a tiled R16 color array converts on the GPU, rounding like
// the CPU copy. Color and shadow samples read those texels, and a store writes color tile order.
void tiled_d16_copy_gpu() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    auto from = fixture_surface(0x30000,5), first_layer = fixture_surface(0x40000,5);
    from.tile_mode = first_layer.tile_mode = 4;
    from.use = 4;
    gx2::calc_surface(from);
    gx2::calc_surface(first_layer);
    auto to = first_layer;
    to.dim = 5;
    to.depth = 2;
    gx2::calc_surface(to);
    assert(to.use == 0 && to.image_size == 2*first_layer.image_size);
    std::fill_n(MEM(to.image),uint32_t(to.image_size),uint8_t(0xa5));
    // Half steps, out of range values and both ends check the rounding and clamping.
    auto depth_of = [](uint32_t i, uint32_t seed) {
        switch ((i*seed) % 7) {
        case 0: return (float((i*seed) % 65535) + 0.5f) / 65535;
        case 1: return i % 2 ? 1.5f : -0.25f;
        case 2: return i % 2 ? 1.f : 0.f;
        default: return float((i*seed) % 1021 + 1) / 1024;
        }
    };
    std::array<std::vector<uint8_t>,2> depths, texels;
    for (uint32_t layer : {0u,1u}) {
        depths[layer].resize(32*32*4);
        texels[layer].resize(32*32*2);
        for (uint32_t i = 0; i < 32*32; ++i) {
            const float z = depth_of(i,layer ? 13 : 7);
            const auto value = uint16_t(std::lround(std::clamp(double(z),0.,1.) * 65535));
            std::memcpy(&depths[layer][4*i],&z,4);
            std::memcpy(&texels[layer][2*i],&value,2);
        }
    }
    recorder.take_activity();
    for (uint32_t layer : {0u,1u}) {
        const auto target = resources.depth(from).image;
        assert(target->format == VK_FORMAT_D16_UNORM);
        recorder.upload_plane(target,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,texels[layer]);
        resources.written(from,0,0,true);
        assert(resources.copy_depth(from,0,layer ? to : first_layer,layer,12,{0,0,32,32}));
    }
    assert(recorder.take_activity().readback_bytes == 0);
    assert(MEM(to.image)[0] == 0xa5 && MEM(to.image)[to.image_size-1] == 0xa5);
    gx2::Texture tex{};
    tex.surface = to;
    tex.view_num_mips = 1;
    tex.view_num_slices = 2;
    for (bool comparison : {false,true}) {
        const auto view = resources.sample(tex,comparison);
        assert(recorder.take_activity().readback_bytes == 0);
        assert(view.image->format == (comparison ? VK_FORMAT_D16_UNORM : VK_FORMAT_R16_UNORM));
        for (uint32_t layer : {0u,1u})
            assert(recorder.readback_plane(view.image,VkImageAspectFlagBits(view.range.aspectMask),0,layer,2) == texels[layer]);
        recorder.take_activity();
    }
    resources.store_surface(to);
    for (uint32_t layer : {0u,1u}) {
        uint32_t width, height;
        assert(gx2::read_level(to,0,layer,width,height) == texels[layer]);
    }
    recorder.finish(true);
}

// A CPU write makes a two-layer D16 array reload. Full clears of each layer, the first through a
// one-layer view, replace both without a readback or upload. With only the first layer cleared, the
// reload still loads the CPU bytes of the second and keeps the first.
// A shorter view of a layered depth target reuses its image only at the same sample count.
void array_prefix_samples() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    auto array = fixture_surface(0x4c000,5);
    array.dim = 5;
    array.depth = 4;
    array.tile_mode = 4;
    array.use = 4;
    gx2::calc_surface(array);
    const auto *layered = resources.depth_fast(array).image();
    auto view = array;
    view.depth = 2;
    gx2::calc_surface(view);
    assert(resources.depth_fast(view).image() == layered);
    view.aa = 1;
    view.dim = 7;
    gx2::calc_surface(view);
    const auto *msaa = resources.depth_fast(view).image();
    assert(msaa != layered && msaa->info.samples == VK_SAMPLE_COUNT_2_BIT);
    recorder.finish(true);
}

void layered_depth_discard() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    auto array = fixture_surface(0x4c000,5);
    array.dim = 5;
    array.depth = 2;
    array.tile_mode = 4;
    array.use = 4;
    gx2::calc_surface(array);
    auto first = array;
    first.depth = 1;
    gx2::calc_surface(first);
    const uint32_t half = array.image_size / 2;
    assert(first.image_size == half);
    const auto format = resources.depth_format(array.format);
    auto clear = [&](const gx2::Surface &s, uint32_t layer, float z) {
        const auto view = resources.depth(s,layer,{},true);
        recorder.image_access(view.image,view.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkClearDepthStencilValue value{depth_clear_value(view.image->format,z),0};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT,0,1,layer,1};
        vkCmdClearDepthStencilImage(recorder.commands(),view.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    &value,1,&range);
        resources.written(s,0,layer,true);
    };
    auto expect_layer = [&](const ImagePtr &image, uint32_t layer, float z) {
        const uint32_t texel = depth_texel_bytes(format), expected = depth_word(format,z);
        auto bytes = recorder.readback_plane(image,VK_IMAGE_ASPECT_DEPTH_BIT,0,layer,texel);
        for (size_t i = 0; i < bytes.size(); i += texel) {
            uint32_t value = 0;
            std::memcpy(&value,&bytes[i],texel);
            assert((format == VK_FORMAT_D24_UNORM_S8_UINT ? value & 0xffffffu : value) == expected);
        }
    };
    // Every code must survive a driver that rounds as well as one that truncates.
    for (uint32_t code = 0; code <= 65535; ++code) {
        const float z = depth_clear_value(VK_FORMAT_D16_UNORM,code/65535.f);
        assert(z <= 1 && uint32_t(double(z)*65535) == code && uint32_t(z*65535.f) == code && d16(z) == code);
    }
    assert(d16(depth_clear_value(VK_FORMAT_D16_UNORM,0.5f)) == 0x8000);
    assert(depth_clear_value(VK_FORMAT_D32_SFLOAT_S8_UINT,0.3f) == 0.3f);
    std::fill_n(MEM(array.image),uint32_t(array.image_size),uint8_t(0));
    for (uint32_t layer : {0u,1u}) clear(array,layer,0.5f);
    recorder.finish(true);
    // Both layers still own most of their bytes, so a reload would read back and upload both.
    std::memset(MEM(array.image+half),0x11,64);
    resources.guest_changed(array.image+half,64,0,0,true);
    recorder.take_activity();
    clear(first,0,0.25f);
    resources.depth(first,0);
    resources.written(first,0,0,true);
    clear(array,1,0.75f);
    recorder.finish(true);
    auto activity = recorder.take_activity();
    assert(!activity.readback_bytes && !activity.upload_bytes);
    const auto image = resources.depth(array,0).image;
    expect_layer(image,0,0.25f);
    expect_layer(image,1,0.75f);
    resources.store_surface(array);
    for (uint32_t layer : {0u,1u}) {
        uint32_t width, height;
        const auto rows = gx2::read_level(array,0,layer,width,height,true);
        assert(rows.size() == 32*32*2);
        for (size_t i = 0; i < rows.size(); i += 2) {
            uint16_t value;
            std::memcpy(&value,&rows[i],2);
            assert(value == (layer ? 0xbfff : 0x4000));
        }
    }
    // The CPU replaces the second layer, and only the first is cleared again.
    std::memset(MEM(array.image+half),0x11,half);
    resources.guest_changed(array.image+half,half,0,0,true);
    recorder.take_activity();
    clear(first,0,0.5f);
    gx2::Texture tex{};
    tex.surface = array;
    tex.view_num_mips = 1;
    tex.view_num_slices = 2;
    const auto view = resources.sample(tex,true);
    recorder.finish(true);
    assert(!recorder.take_activity().readback_bytes);
    expect_layer(view.image,0,0.5f);
    expect_layer(view.image,1,0x1111/65535.f);
    recorder.finish(true);
    // Guest clears store the same code.
    Raster raster(device,recorder,resources);
    raster.clear_depth(first,0,0.5f,0,1);
    raster.flush();
    expect_layer(resources.depth(first,0).image,0,0.5f);
    recorder.finish(true);
}

struct DepthArrayFixture {
    gx2::vk::Recorder &recorder;
    gx2::vk::Resources &resources;
    gx2::Surface array, first;
    uint32_t half;
    DepthArrayFixture(gx2::vk::Recorder &recorder, gx2::vk::Resources &resources, uint32_t address, uint32_t format,
                      uint32_t use)
        : recorder(recorder), resources(resources) {
        array = fixture_surface(address,format);
        array.dim = 5;
        array.depth = 2;
        array.tile_mode = 4;
        array.use = use;
        gx2::calc_surface(array);
        first = array;
        first.dim = 1;
        first.depth = 1;
        gx2::calc_surface(first);
        half = array.image_size / 2;
        assert(first.image_size == half);
    }
    const gx2::Surface &view(uint32_t layer) const { return layer ? array : first; }
    void clear(uint32_t layer, float z) {
        const auto &s = view(layer);
        const auto view = resources.depth(s,layer,{},true);
        recorder.image_access(view.image,view.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkClearDepthStencilValue value{gx2::vk::depth_clear_value(view.image->format,z),0};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT,0,1,layer,1};
        vkCmdClearDepthStencilImage(recorder.commands(),view.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    &value,1,&range);
        resources.written(s,0,layer,true);
    }
};

void expect_r16_layer(const std::vector<uint8_t> &rows, uint16_t expected) {
    assert(rows.size() == 32*32*2);
    for (size_t i = 0; i < rows.size(); i += 2) {
        uint16_t value;
        std::memcpy(&value,&rows[i],2);
        assert(value == expected);
    }
}

// A one-layer view of the first layer and the two-layer view of a thin depth array alternate across
// frames, each layer copied to the same layer of a tiled D16 texture. A full clear of a color target
// on the depth array's second layer reuses that memory between frames. Everything stays on the GPU.
void dim1_dim5_pingpong() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    DepthArrayFixture depth(recorder,resources,0x30000,5,4), copy(recorder,resources,0x40000,5,0);
    assert(copy.array.use == 0);
    std::fill_n(MEM(depth.array.image),uint32_t(depth.array.image_size),uint8_t(0));
    std::fill_n(MEM(copy.array.image),uint32_t(copy.array.image_size),uint8_t(0xa5));
    // Color targets of another shape on the second depth layer and the first copy layer.
    std::array<gx2::Surface,2> reuses;
    for (uint32_t n : {0u,1u}) {
        auto &reuse = reuses[n];
        reuse = fixture_surface(n ? copy.array.image : depth.array.image+depth.half,0x1a);
        reuse.tile_mode = 4;
        reuse.width = reuse.height = 16;
        gx2::calc_surface(reuse);
        assert(reuse.image_size <= depth.half);
    }
    const std::array<std::array<float,2>,4> frames{{{0.25f,0.75f},{0.5f,0.125f},{0.375f,0.625f},{0.875f,0.0625f}}};
    recorder.take_activity();
    for (const auto &z : frames) {
        for (uint32_t layer : {0u,1u}) {
            depth.clear(layer,z[layer]);
            assert(resources.copy_depth(depth.view(layer),layer,copy.view(layer),layer,12,{0,0,32,32}));
        }
        recorder.finish(true);
        assert(recorder.take_activity().readback_bytes == 0);
        if (&z == &frames.back()) break;
        for (const auto &reuse : reuses) {
            const auto view = resources.color(reuse,0,0,{},true);
            recorder.image_access(view.image,view.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
            const VkClearColorValue value{};
            vkCmdClearColorImage(recorder.commands(),view.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&value,1,&view.range);
            resources.written(reuse);
        }
        recorder.finish(true);
        assert(recorder.take_activity().readback_bytes == 0);
    }
    assert(MEM(copy.array.image)[0] == 0xa5 && MEM(copy.array.image)[copy.array.image_size-1] == 0xa5);
    gx2::Texture tex{};
    tex.surface = copy.array;
    tex.view_num_mips = 1;
    tex.view_num_slices = 2;
    const auto view = resources.sample(tex,false);
    assert(recorder.take_activity().readback_bytes == 0);
    for (uint32_t layer : {0u,1u})
        expect_r16_layer(recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,layer,2),d16(frames.back()[layer]));
    resources.store_surface(copy.array);
    for (uint32_t layer : {0u,1u}) {
        uint32_t width, height;
        expect_r16_layer(gx2::read_level(copy.array,0,layer,width,height),d16(frames.back()[layer]));
    }
    recorder.finish(true);
}

// A depth target and then a color target of another shape reuse memory that a two-layer depth array
// and its D16 copy held. Full clears replace every byte, so nothing is read back.
void mem1_reshape() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    DepthArrayFixture depth(recorder,resources,0x30000,5,4), copy(recorder,resources,0x40000,5,0);
    std::fill_n(MEM(depth.array.image),uint32_t(depth.array.image_size),uint8_t(0));
    std::fill_n(MEM(copy.array.image),uint32_t(copy.array.image_size),uint8_t(0xa5));
    recorder.take_activity();
    for (uint32_t layer : {0u,1u}) {
        depth.clear(layer,layer ? 0.75f : 0.25f);
        assert(resources.copy_depth(depth.view(layer),layer,copy.view(layer),layer,12,{0,0,32,32}));
    }
    recorder.finish(true);
    assert(recorder.take_activity().readback_bytes == 0);
    // A larger depth target and a taller color target of one layer each cover both arrays' bytes.
    auto wide = fixture_surface(depth.array.image,5);
    wide.width = wide.height = 64;
    wide.tile_mode = 4;
    wide.use = 4;
    gx2::calc_surface(wide);
    assert(wide.image_size == depth.array.image_size);
    auto tall = fixture_surface(copy.array.image,0x1a);
    tall.height = 64;
    tall.tile_mode = 4;
    gx2::calc_surface(tall);
    assert(tall.image_size == copy.array.image_size);
    {
        const auto view = resources.depth(wide,0,{},true);
        recorder.image_access(view.image,view.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkClearDepthStencilValue value{0.5f,0};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT,0,1,0,1};
        vkCmdClearDepthStencilImage(recorder.commands(),view.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    &value,1,&range);
        resources.written(wide,0,0,true);
    }
    {
        const auto view = resources.color(tall,0,0,{},true);
        recorder.image_access(view.image,view.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkClearColorValue value{.uint32 = {0x11,0x22,0x33,0x44}};
        vkCmdClearColorImage(recorder.commands(),view.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&value,1,&view.range);
        resources.written(tall);
    }
    recorder.finish(true);
    assert(recorder.take_activity().readback_bytes == 0);
    // The old shapes come back. Full clears and copies of both layers again need no readback.
    for (uint32_t layer : {0u,1u}) {
        depth.clear(layer,layer ? 0.125f : 0.625f);
        assert(resources.copy_depth(depth.view(layer),layer,copy.view(layer),layer,12,{0,0,32,32}));
    }
    recorder.finish(true);
    assert(recorder.take_activity().readback_bytes == 0);
    resources.store_surface(copy.array);
    for (uint32_t layer : {0u,1u}) {
        uint32_t width, height;
        expect_r16_layer(gx2::read_level(copy.array,0,layer,width,height),d16(layer ? 0.125f : 0.625f));
    }
    resources.store_surface(depth.array);
    for (uint32_t layer : {0u,1u}) {
        uint32_t width, height;
        expect_r16_layer(gx2::read_level(depth.array,0,layer,width,height,true),d16(layer ? 0.125f : 0.625f));
    }
    recorder.finish(true);
}

// A CPU write on the second layer of a thin depth array reloads only that layer. Draws and copies of
// the first layer keep its pixels without a readback or upload, and the copy of the first layer does
// not reload the second.
void per_layer_reload() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    DepthArrayFixture depth(recorder,resources,0x30000,5,4), copy(recorder,resources,0x40000,5,0);
    std::fill_n(MEM(depth.array.image),uint32_t(depth.array.image_size),uint8_t(0));
    std::fill_n(MEM(copy.array.image),uint32_t(copy.array.image_size),uint8_t(0xa5));
    for (uint32_t layer : {0u,1u}) depth.clear(layer,layer ? 0.75f : 0.25f);
    recorder.finish(true);
    std::memset(MEM(depth.array.image+depth.half),0x11,64);
    resources.guest_changed(depth.array.image+depth.half,64,0,0,true);
    recorder.take_activity();
    // A depth view of the first layer that is not a clear keeps its pixels.
    resources.depth(depth.first,0);
    resources.written(depth.first,0,0,true);
    assert(resources.copy_depth(depth.first,0,copy.first,0,12,{0,0,32,32}));
    recorder.finish(true);
    auto activity = recorder.take_activity();
    assert(!activity.readback_bytes && !activity.upload_bytes);
    // Sampling both layers reloads the second, which keeps the bytes the CPU left alone.
    gx2::Texture tex{};
    tex.surface = depth.array;
    tex.view_num_mips = 1;
    tex.view_num_slices = 2;
    resources.sample(tex,true);
    recorder.finish(true);
    activity = recorder.take_activity();
    assert(activity.readback_bytes <= 32*32*4 && activity.upload_bytes <= 32*32*8);
    resources.store_surface(depth.array);
    uint32_t width, height;
    expect_r16_layer(gx2::read_level(depth.array,0,0,width,height,true),d16(0.25f));
    const auto second = gx2::read_level(depth.array,0,1,width,height,true);
    size_t cpu = 0;
    for (size_t i = 0; i < second.size(); i += 2) {
        uint16_t value;
        std::memcpy(&value,&second[i],2);
        assert(value == 0x1111 || value == d16(0.75f));
        cpu += value == 0x1111;
    }
    assert(cpu == 32);
    resources.store_surface(copy.first);
    expect_r16_layer(gx2::read_level(copy.first,0,0,width,height),d16(0.25f));
    recorder.finish(true);
}

// The CPU writes bytes while sampling part of a target copies the target into guest memory, after the
// store last looked for CPU writes. Those bytes always win, the bytes next to them get the drawn pixels,
// and the target, a neighbor on its last page and the texture all see these writes in their next check.
void store_races_cpu_writes() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    auto s = fixture_surface(0x10800);
    s.width = 256;
    s.height = 192;
    gx2::calc_surface(s);
    auto neighbor = fixture_surface(s.image+s.image_size);
    neighbor.width = 64;
    neighbor.height = 16;
    gx2::calc_surface(neighbor);
    const uint32_t bytes = s.image_size+neighbor.image_size;
    gx2::Texture tex{};
    tex.surface = s;
    tex.surface.image = s.image+0x800;
    tex.surface.height = 190;
    gx2::calc_surface(tex.surface);
    tex.view_num_mips = tex.view_num_slices = 1;
    const uint32_t first = tex.surface.image-s.image, last = first+tex.surface.image_size;
    // The CPU writes from the second stored page to the end of the page that both targets share. Each
    // target keeps a page without CPU writes, as a target with none left is dropped.
    const uint32_t cpu_first = first+0x1000, cpu_last = last+0x800;
    uint8_t *const memory = MEM(s.image);
    uint64_t during_copy = 0;
    for (uint32_t round = 0; round < 200; ++round) {
        std::memset(memory,0,bytes);
        resources.guest_changed(s.image,bytes,0,0,true);
        // Drawn bytes are below 0x80. The CPU's are not.
        std::vector<uint8_t> expected(bytes), written(bytes);
        for (uint32_t n = 0; n < bytes; ++n) expected[n] = uint8_t((n*7+round) % 127 + 1);
        for (const auto &target : {s,neighbor}) {
            const auto *pixels = expected.data()+(target.image-s.image);
            recorder.upload_plane(resources.color(target).image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,
                                  {pixels,pixels+uint32_t(target.image_size)});
            resources.written(target);
        }
        std::atomic<bool> ready{}, stop{};
        std::thread cpu([&] {
            ready = true;
            // A copied byte shows that the store has made its last claim. Starting at different pages also
            // writes to pages that are already copied.
            const uint32_t start = first+round*7 % (tex.surface.image_size/0x1000)*0x1000;
            while (!__atomic_load_n(memory+start,__ATOMIC_RELAXED) && !stop) {}
            uint32_t random = round+1;
            // Bursts of different lengths also end between the copy and the scan that follows it.
            for (uint32_t count = 0; count >> round % 17 == 0 && !stop.load(std::memory_order_relaxed); ++count) {
                random = random*1664525+1013904223;
                const uint32_t n = cpu_first+uint32_t((uint64_t(random)*(cpu_last-cpu_first)) >> 32);
                if ((n*0x9E3779B1u) >> 29) continue;
                during_copy += !__atomic_load_n(memory+n,__ATOMIC_RELAXED) && n < last;
                written[n] = uint8_t(0x80 | count);
                __atomic_store_n(memory+n,written[n],__ATOMIC_RELAXED);
            }
        });
        while (!ready) std::this_thread::yield();
        resources.sample(tex);
        stop = true;
        cpu.join();
        for (uint32_t n = 0; n < bytes; ++n) {
            if (written[n]) expected[n] = written[n];
            assert(memory[n] == (written[n] || (n >= first && n < last) ? expected[n] : 0));
        }
        // The neighbor was not stored, so the CPU's page comes from guest memory as a whole.
        if (std::any_of(&written[last],&written[cpu_last],[](uint8_t value) { return value; }))
            std::copy(memory+last,memory+cpu_last,&expected[last]);
        // This invalidate claims only the pages that the write tracker reports.
        resources.guest_changed(s.image,bytes);
        for (const auto &target : {s,neighbor}) {
            const auto pixels = recorder.readback(resources.color(target).image);
            assert(!std::memcmp(pixels.data(),expected.data()+(target.image-s.image),pixels.size()));
        }
        const auto texels = recorder.readback(resources.sample(tex).image);
        assert(!std::memcmp(texels.data(),expected.data()+first,texels.size()));
        recorder.finish(true);
        resources.next_frame();
    }
    // One CPU may never run both threads during a copy.
    assert(during_copy || std::thread::hardware_concurrency() == 1);
}

// A texture over several drawn targets reads all of them back in one submission, except one that the CPU
// has overwritten without an invalidate.
void reinterpret_reads_together() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    auto s = fixture_surface(0x40000);
    s.width = 64;
    s.height = 128;
    gx2::calc_surface(s);
    std::fill_n(MEM(s.image),uint32_t(s.image_size),uint8_t(0x5a));
    std::vector<uint8_t> expected(size_t(s.image_size),uint8_t(0xa5));
    for (uint32_t n : {0u,1u,2u,3u}) {
        auto part = fixture_surface(s.image+n*0x2000,n == 1 ? 0x1e : 0x1a);
        part.width = 64;
        part.height = n == 1 ? 16 : 32;
        gx2::calc_surface(part);
        assert(part.image_size == 0x2000);
        const std::vector<uint8_t> pixels(0x2000,uint8_t(0x11*(n+1)));
        recorder.upload_plane(resources.color(part).image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,pixels);
        resources.written(part);
        if (n != 2) std::ranges::copy(pixels,expected.begin()+n*0x2000);
    }
    std::fill_n(MEM(s.image+2*0x2000),0x2000,uint8_t(0xa5));
    recorder.finish(true);
    recorder.take_activity();
    gx2::Texture tex{};
    tex.surface = s;
    tex.view_num_mips = tex.view_num_slices = 1;
    const auto view = resources.sample(tex);
    const auto activity = recorder.take_activity();
    assert(activity.readback_bytes == 3*0x2000 && activity.submissions == 1);
    assert(recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4,ReadbackReason::Internal) == expected);
    assert(!std::memcmp(MEM(s.image),expected.data(),expected.size()));
    recorder.finish(true);
}

// Tiled depth targets sampled as raw color formats of the same texel size pack their texels on the
// GPU in color microtile order. The CPU's depth store of the same target gives the expected bytes.
void depth_sampled_as_color() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    // Half steps, out of range values, both ends and values below the D24F exponent range.
    auto depth_of = [](uint32_t i) {
        switch (i % 7) {
        case 0: return (float(i*977 % 16777215) + 0.5f) / 16777215;
        case 1: return i % 2 ? 1.5f : -0.25f;
        case 2: return i % 2 ? 1.f : 0.f;
        case 3: return float(i % 61 + 1) * 1e-6f;
        case 4: return (float(i*31 % 65535) + 0.5f) / 65535;
        default: return float(i*7 % 1021 + 1) / 1024;
        }
    };
    std::vector<float> depths(32*32);
    std::vector<uint8_t> stencils(32*32);
    for (uint32_t i = 0; i < 32*32; ++i) {
        depths[i] = depth_of(i);
        stencils[i] = uint8_t(i*37 + 11);
    }
    const std::pair<uint32_t,std::array<uint32_t,2>> cases[] = {
        {5,{5,7}},{0x0e,{0x0d,0x1a}},{0x11,{0x1a,0x0d}},{0x12,{0x0d,0x41a}},
    };
    uint32_t address = 0x30000;
    for (auto [depth_format,sampled] : cases) {
        auto from = fixture_surface(address,depth_format);
        address += 0x8000;
        from.tile_mode = 4;
        from.use = 4;
        gx2::calc_surface(from);
        assert(from.image_size <= 0x8000);
        std::fill_n(MEM(from.image),uint32_t(from.image_size),uint8_t(0xa5));
        const auto target = resources.depth(from).image;
        assert(target->format == resources.depth_format(depth_format));
        recorder.upload_plane(target,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,depth_plane(target->format,depths));
        if (depth_format != 5 && depth_format != 0x0e)
            recorder.upload_plane(target,VK_IMAGE_ASPECT_STENCIL_BIT,0,0,stencils);
        resources.written(from,0,0,true);
        recorder.take_activity();
        gx2::Texture tex{};
        tex.surface = from;
        tex.surface.use = 0;
        tex.view_num_mips = tex.view_num_slices = 1;
        std::array<std::vector<uint8_t>,2> texels;
        for (size_t n = 0; n < sampled.size(); ++n) {
            tex.surface.format = sampled[n];
            const auto view = resources.sample(tex);
            assert(recorder.take_activity().readback_bytes == 0);
            assert(view.image->format == gx2::vk::guest_format(sampled[n]));
            texels[n] = recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,gx2::format_bits(sampled[n])/8);
            recorder.take_activity();
        }
        assert(MEM(from.image)[0] == 0xa5);
        resources.store_surface(from);
        for (size_t n = 0; n < sampled.size(); ++n) {
            tex.surface.format = sampled[n];
            uint32_t width, height;
            assert(gx2::read_level(tex.surface,0,0,width,height) == texels[n]);
        }
    }
    recorder.finish(true);
}

// Mipmapped views of raw color targets in another raw format of the same texel size copy each level
// on the GPU: levels of one mipmapped target, and a base-level target under a mip chain whose other
// level comes from guest memory.
void mip_texel_reinterpret_gpu() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    auto chain = [](uint32_t address, uint32_t format, uint32_t levels) {
        gx2::Surface s{};
        s.image = address;
        s.dim = 1;
        s.width = s.height = 64;
        s.depth = 1;
        s.mip_levels = levels;
        s.format = format;
        s.tile_mode = 4;
        s.swizzle = 0x200;
        gx2::calc_surface(s);
        if (levels > 1) s.mipmaps = s.image + s.mip_offsets[0];
        return s;
    };
    auto pattern = [](uint32_t level, uint32_t seed) {
        std::vector<uint8_t> texels(size_t(64 >> level)*(64 >> level)*4);
        for (size_t i = 0; i < texels.size(); ++i) texels[i] = uint8_t(i*seed + (i >> 7) + level);
        return texels;
    };
    auto expect = [&](const gx2::Texture &tex, const std::array<std::vector<uint8_t>,2> &levels) {
        recorder.take_activity();
        const auto view = resources.sample(tex);
        assert(recorder.take_activity().readback_bytes == 0);
        assert(view.image->format == gx2::vk::guest_format(tex.surface.format) && view.image->info.mips == 2);
        for (uint32_t level = 0; level < 2; ++level)
            assert(recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,level,0,4) == levels[level]);
        recorder.take_activity();
    };
    gx2::Texture tex{};
    tex.view_num_mips = 2;
    tex.view_num_slices = 1;

    auto drawn = chain(0x20000,0x19,2);
    std::fill_n(MEM(drawn.image),uint32_t(drawn.mipmaps+drawn.mipmap_size-drawn.image),uint8_t(0xa5));
    const std::array<std::vector<uint8_t>,2> texels{pattern(0,29),pattern(1,13)};
    for (uint32_t level = 0; level < 2; ++level) {
        recorder.upload_plane(resources.color(drawn,level).image,VK_IMAGE_ASPECT_COLOR_BIT,level,0,texels[level]);
        resources.written(drawn,level);
    }
    tex.surface = drawn;
    tex.surface.format = 0x1a;
    expect(tex,texels);
    assert(MEM(drawn.image)[0] == 0xa5);
    resources.store_surface(drawn);
    for (uint32_t level = 0; level < 2; ++level) {
        uint32_t width, height;
        assert(gx2::read_level(tex.surface,level,0,width,height) == texels[level]);
    }

    auto mipped = chain(0x30000,0x0d,2);
    const auto base = chain(0x30000,0x16,1);
    assert(base.image_size <= mipped.mip_offsets[0]);
    const auto guest_level = pattern(1,7);
    gx2::write_level(mipped,1,0,guest_level);
    recorder.upload_plane(resources.color(base).image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,texels[0]);
    resources.written(base);
    tex.surface = mipped;
    expect(tex,{texels[0],guest_level});
    const auto replacement = pattern(1,19);
    gx2::write_level(mipped,1,0,replacement);
    resources.invalidate(mipped.mipmaps,mipped.mipmap_size);
    expect(tex,{texels[0],replacement});
    recorder.finish(true);
}

// Full clears of color targets with a pending reload skip the stores and reloads of what they
// replace: each level of a mipmapped target, a target of another format at the same address, and a
// target whose coverage changes.
void color_discard_reloads() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    auto clear = [&](const gx2::Surface &s, uint32_t mip, std::array<float,4> rgba) {
        const auto view = resources.color(s,mip,0,{},true);
        recorder.image_access(view.image,view.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkClearColorValue value{};
        std::ranges::copy(rgba,value.float32);
        vkCmdClearColorImage(recorder.commands(),view.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             &value,1,&view.range);
        resources.written(s,mip);
    };
    auto cpu_write = [&](uint32_t address, uint32_t bytes, uint8_t value) {
        std::memset(MEM(address),value,bytes);
        resources.guest_changed(address,bytes,0,0,true);
    };
    auto expect_words = [](const std::vector<uint8_t> &bytes, uint32_t word) {
        for (size_t i = 0; i < bytes.size(); i += 4) {
            uint32_t value;
            std::memcpy(&value,&bytes[i],4);
            assert(value == word);
        }
    };
    constexpr std::array<float,4> red{1,0,0,1}, green{0,1,0,1}, blue{0,0,1,1};
    constexpr uint32_t red_word = 0xff0000ff, green_word = 0xff00ff00, blue_word = 0xffff0000;

    gx2::Surface s{};
    s.image = 0x20000;
    s.dim = 1;
    s.width = s.height = 64;
    s.depth = 1;
    s.mip_levels = 2;
    s.format = 0x1a;
    s.tile_mode = 4;
    gx2::calc_surface(s);
    s.mipmaps = s.image + s.mip_offsets[0];
    std::fill_n(MEM(s.image),uint32_t(s.mipmaps+s.mipmap_size-s.image),uint8_t(0));
    for (uint32_t mip : {0u,1u}) clear(s,mip,red);
    recorder.finish(true);
    // Both levels still own most of their bytes, so a reload would read back and upload both.
    cpu_write(s.mipmaps,64,0x11);
    recorder.take_activity();
    clear(s,0,blue);
    clear(s,1,green);
    recorder.finish(true);
    auto activity = recorder.take_activity();
    assert(!activity.readback_bytes && !activity.upload_bytes);
    auto image = resources.color(s).image;
    expect_words(recorder.readback_plane(image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4),blue_word);
    expect_words(recorder.readback_plane(image,VK_IMAGE_ASPECT_COLOR_BIT,1,0,4),green_word);
    resources.store_surface(s);
    uint32_t width, height;
    expect_words(gx2::read_level(s,0,0,width,height),blue_word);
    expect_words(gx2::read_level(s,1,0,width,height),green_word);
    // The CPU replaces the second level, and only the first is cleared again.
    cpu_write(s.mipmaps,s.mipmap_size,0x22);
    clear(s,0,red);
    recorder.take_activity();
    image = resources.color(s,1).image;
    recorder.finish(true);
    assert(!recorder.take_activity().readback_bytes);
    expect_words(recorder.readback_plane(image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4),red_word);
    expect_words(recorder.readback_plane(image,VK_IMAGE_ASPECT_COLOR_BIT,1,0,4),0x22222222);

    // A target of another format, then one of another tiling, over the same bytes clear all of them.
    auto drawn = fixture_surface(0x40000);
    clear(drawn,0,red);
    recorder.finish(true);
    cpu_write(drawn.image,64,0x11);
    recorder.take_activity();
    auto other = drawn;
    other.format = 0x19;
    clear(other,0,green);
    recorder.finish(true);
    activity = recorder.take_activity();
    assert(!activity.readback_bytes && !activity.upload_bytes);
    resources.store_surface(other);
    expect_words(gx2::read_level(other,0,0,width,height),0xc00ffc00);
    cpu_write(other.image,64,0x11);
    auto retiled = other;
    retiled.tile_mode = 4;
    gx2::calc_surface(retiled);
    assert(retiled.image_size != other.image_size);
    recorder.take_activity();
    clear(retiled,0,blue);
    recorder.finish(true);
    activity = recorder.take_activity();
    assert(!activity.readback_bytes && !activity.upload_bytes);
    resources.store_surface(retiled);
    expect_words(gx2::read_level(retiled,0,0,width,height),0xfff00000);

    // The same holds for depth targets of another size and of another tiling.
    if (resources.depth_format(0x0e) == VK_FORMAT_D24_UNORM_S8_UINT) {
        recorder.finish(true);
        return;
    }
    auto clear_depth = [&](const gx2::Surface &d, float z) {
        const auto view = resources.depth(d,0,{},true);
        recorder.image_access(view.image,view.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkClearDepthStencilValue value{z,0};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT,0,1,0,1};
        vkCmdClearDepthStencilImage(recorder.commands(),view.image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    &value,1,&range);
        resources.written(d,0,0,true);
    };
    auto depth = fixture_surface(0x30000,0x0e);
    depth.tile_mode = 2;
    depth.use = 4;
    gx2::calc_surface(depth);
    clear_depth(depth,0.5f);
    recorder.finish(true);
    // The new coverage holds the old one, so no old bytes need a store.
    auto retiled_depth = depth;
    retiled_depth.tile_mode = 1;
    gx2::calc_surface(retiled_depth);
    assert(retiled_depth.image_size > depth.image_size);
    auto wider = retiled_depth;
    wider.width = 64;
    gx2::calc_surface(wider);
    for (const auto &next : {retiled_depth,wider}) {
        cpu_write(next.image,64,0x11);
        recorder.take_activity();
        clear_depth(next,0.25f);
        recorder.finish(true);
        activity = recorder.take_activity();
        assert(!activity.readback_bytes && !activity.upload_bytes);
    }
    resources.store_surface(wider);
    expect_words(gx2::read_level(wider,0,0,width,height,true),std::bit_cast<uint32_t>(0.25f));
    recorder.finish(true);
}

// A tiled color target sampled as another raw format of the same texel size copies its bits on the GPU.
void texel_reinterpret_gpu() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    auto s = fixture_surface(0x48000,0x19);
    s.tile_mode = 4;
    gx2::calc_surface(s);
    std::fill_n(MEM(s.image),uint32_t(s.image_size),uint8_t(0xa5));
    std::vector<uint8_t> texels(32*32*4);
    for (size_t i = 0; i < texels.size(); ++i) texels[i] = uint8_t(i*29 + (i >> 7));
    recorder.upload_plane(resources.color(s).image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,texels);
    resources.written(s);
    recorder.take_activity();
    gx2::Texture tex{};
    tex.surface = s;
    tex.view_num_mips = tex.view_num_slices = 1;
    for (uint32_t format : {0x1au,0x0du,0x10u}) {
        tex.surface.format = format;
        const auto view = resources.sample(tex);
        assert(recorder.take_activity().readback_bytes == 0);
        assert(view.image->format == gx2::vk::guest_format(format));
        assert(recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4) == texels);
        recorder.take_activity();
    }
    assert(MEM(s.image)[0] == 0xa5);
    recorder.finish(true);
}

// A raw depth clear disowns the bytes it wrote, so only the claim of the next depth write copies them.
void depth_clear_baseline(bool color_overlap) {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    constexpr uint32_t address = 0x30000, word = 0x3d3d3d3d;
    const auto s = fixture_surface(address,0x0e);
    if (color_overlap) {
        const auto color = fixture_surface(address);
        resources.color(color);
        resources.written(color);
    }
    resources.depth(s);
    resources.written(s,0,0,true);
    resources.take_invalidations();
    std::fill_n(MEM(address),uint32_t(s.image_size),uint8_t(0x3d));
    resources.depth_words_written(s,word);
    resources.written(s,0,0,true);
    assert(resources.take_invalidations().baseline_bytes == uint32_t(s.image_size));
    recorder.finish(true);
    if (color_overlap) depth_clear_shared_page();
}

// Mario Kart 8 writes structs into a depth buffer while the command processor stalls inside a
// submission that clears it several times. Hardware runs the submission first, so its clears and
// stores keep CPU writes made after it began drawing.
void depth_clear_submission_order() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    constexpr uint32_t address = 0x30000, word = 0x3d3d3d3d, cpu = address+0x100;
    const auto s = fixture_surface(address,0x0e);
    const auto span = gx2::vk::Resources::depth_word_span(s,0);
    const gx2::TextureSpan probe{address+span.size,gx2::kBlockBytes};
    gx2::WriteTracker tracker;
    const bool trackable = tracker.track(probe);
    if (trackable) tracker.untrack(probe);
    auto clear = [&](uint32_t value) {
        resources.depth_words_written(s,value,0,resources.fill_depth_words(s,span,value));
    };
    auto expect = [&](bool kept) {
        for (uint32_t a = address; a < address+span.size; ++a)
            assert(MEM(a)[0] == (kept && a >= cpu && a < cpu+8 ? 0x77 : 0x3d));
    };
    resources.depth(s);
    resources.written(s,0,0,true);

    std::fill_n(MEM(cpu),8,uint8_t(0x77));
    latte::set_current_submission(1);
    resources.submission_draw();
    resources.take_invalidations();
    clear(word);
    expect(false);
    resources.written(s,0,0,true);
    assert(resources.take_invalidations().baseline_bytes == (trackable ? span.size : 2*span.size));
    std::fill_n(MEM(cpu),8,uint8_t(0x77));
    clear(word);
    expect(true);
    resources.written(s,0,0,true);
    assert(resources.take_invalidations().baseline_bytes == (trackable ? span.size : 2*span.size));
    resources.store_surface(s);
    expect(true);

    latte::set_current_submission(2);
    clear(word);
    expect(false);
    constexpr uint32_t raw = 0xef753213;
    clear(raw);
    resources.take_invalidations();
    clear(raw);
    if (trackable) assert(!resources.take_invalidations().baseline_bytes);
    clear(raw);
    clear(word);
    expect(false);
    clear(word);
    // The submission scan rearms the modified page. A matching prefix cannot vouch for the rest.
    MEM(address)[span.size-1] = 0x12;
    latte::set_current_submission(3);
    resources.submission_draw();
    assert(resources.fill_depth_words(s,{address,span.size/2},word));
    clear(word);
    expect(false);
    clear(raw);
    clear(raw);
    MEM(address)[span.size-1] = 0x12;
    latte::set_current_submission(0);
    clear(raw);
    for (uint32_t i = 0; i < span.size; i+=4) assert(!std::memcmp(MEM(address+i),&raw,4));

    // A draw's claim must not take bytes the CPU wrote while the submission stalled. The announced
    // write on the second page makes the draw claim the span again.
    const auto color = fixture_surface(0x40000);
    const uint32_t object = color.image+0x200, other = color.image+gx2::kBlockBytes;
    auto draw = [&](uint64_t submission, uint8_t value) {
        latte::set_current_submission(submission);
        resources.submission_draw();
        auto view = resources.color(color);
        recorder.clear(view.image,{1,0,0,1});
        std::fill_n(MEM(object),8,value);
        resources.written(color);
    };
    std::memset(MEM(color.image),0,color.image_size);
    draw(0,0x66);
    std::fill_n(MEM(other),8,uint8_t(0x55));
    resources.guest_changed(other,8,0,0,true);
    draw(4,0x77);
    resources.store_surface(color);
    assert(MEM(color.image)[0] == 255 && !MEM(color.image)[1] && !MEM(color.image)[2] && MEM(color.image)[3] == 255);
    assert(std::all_of(MEM(object),MEM(object+8),[](uint8_t v) { return v == 0x77; }));
    latte::set_current_submission(0);

    // At submission start the only watch on the first page is a color mip. A later
    // depth alias must still preserve CPU writes there, beside the existing depth target.
    auto mip = fixture_surface(0x46000);
    mip.mip_levels = 2;
    gx2::calc_surface(mip);
    mip.mipmaps = address-gx2::kBlockBytes;
    resources.color(mip,1);
    resources.written(mip,1);
    latte::set_current_submission(5);
    resources.submission_draw();
    const uint32_t marker = mip.mipmaps+0x100;
    std::fill_n(MEM(marker),8,uint8_t(0x54));
    const auto alias = fixture_surface(mip.mipmaps,0x0e);
    const auto alias_span = gx2::vk::Resources::depth_word_span(alias,0);
    resources.depth(alias);
    resources.depth_words_written(alias,word,0,resources.fill_depth_words(alias,alias_span,word));
    assert(MEM(marker-1)[0] == 0x3d && MEM(marker+8)[0] == 0x3d);
    assert(std::all_of(MEM(marker),MEM(marker+8),[](uint8_t v) { return v == 0x54; }));
    latte::set_current_submission(0);

    // A submission can also be the first to use a target, so nothing watched its pages as it began.
    // Its first clear or draw takes earlier CPU writes, and later ones survive the rest of it.
    if (trackable) {
        const auto fresh = fixture_surface(0x38000,0x0e);
        const auto fresh_span = gx2::vk::Resources::depth_word_span(fresh,0);
        const uint32_t before = fresh.image+0x80, after = fresh.image+0x100;
        auto clear_fresh = [&] {
            resources.depth(fresh);
            resources.written(fresh,0,0,true);
            resources.depth_words_written(fresh,word,0,resources.fill_depth_words(fresh,fresh_span,word));
        };
        latte::set_current_submission(6);
        resources.submission_draw();
        std::fill_n(MEM(before),8,uint8_t(0x55));
        clear_fresh();
        assert(MEM(before)[0] == 0x3d);
        std::fill_n(MEM(after),8,uint8_t(0x77));
        clear_fresh();
        clear_fresh();
        for (uint32_t a = fresh.image; a < fresh.image+fresh_span.size; ++a)
            assert(MEM(a)[0] == (a >= after && a < after+8 ? 0x77 : 0x3d));
        latte::set_current_submission(7);
        clear_fresh();
        assert(MEM(after)[0] == 0x3d);

        const auto drawn = fixture_surface(0x3c000);
        const uint32_t kept = drawn.image+0x200;
        std::memset(MEM(drawn.image),0,drawn.image_size);
        latte::set_current_submission(8);
        resources.submission_draw();
        for (int i = 0; i < 2; ++i) {
            auto view = resources.color(drawn);
            recorder.clear(view.image,{1,0,0,1});
            resources.written(drawn);
            if (i) break;
            std::fill_n(MEM(kept),8,uint8_t(0x77));
            // The announced write on the second page makes the next draw claim the span again.
            resources.guest_changed(drawn.image+gx2::kBlockBytes,8,0,0,true);
        }
        resources.store_surface(drawn);
        assert(MEM(drawn.image)[0] == 255 && !MEM(drawn.image)[1]);
        assert(std::all_of(MEM(kept),MEM(kept+8),[](uint8_t v) { return v == 0x77; }));
        latte::set_current_submission(0);
    }
    recorder.finish(true);
}

// Layered raw depth clears use per-span uniform tracking and merge_reconciled clears
// disowned uniform color/depth slices on the GPU without staging uploads.
void layered_depth_reconcile_clear() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    constexpr uint32_t address = 0x10000;
    auto color = fixture_surface(address,0x816);
    color.dim = 5;
    color.width = color.height = 64;
    color.depth = 2;
    color.tile_mode = 4;
    gx2::calc_surface(color);
    auto depth = fixture_surface(address,0x0e);
    depth.dim = 5;
    depth.width = depth.height = 64;
    depth.depth = 2;
    depth.tile_mode = 4;
    gx2::calc_surface(depth);
    assert(color.image_size == depth.image_size);
    const auto span0 = gx2::vk::Resources::depth_word_span(depth,0);
    const auto span1 = gx2::vk::Resources::depth_word_span(depth,1);
    assert(span0.size && span0.size == span1.size && span0.size * 2 == depth.image_size);

    // Draw non-zero pixels into both layers of the 2-layer color target.
    for (uint32_t layer : {0u,1u}) {
        auto view = resources.color(color,0,layer);
        constexpr auto dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        recorder.image_access(view.image,view.range,dst,VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkClearColorValue fill{{1.f,0.5f,0.25f,1.f}};
        vkCmdClearColorImage(recorder.commands(),view.image->handle,dst,&fill,1,&view.range);
        resources.written(color,0,layer);
    }
    // Create the 2-layer depth alias and clear both layers to zero in two submissions.
    resources.depth(depth,0);
    resources.written(depth,0,0,true);
    resources.depth(depth,1);
    resources.written(depth,0,1,true);
    std::memset(MEM(address),0,depth.image_size);
    latte::set_current_submission(1);
    resources.submission_draw();
    for (uint32_t layer : {0u,1u}) {
        const auto sp = layer ? span1 : span0;
        assert(resources.fill_depth_words(depth,sp,0));
        resources.depth_words_written(depth,0,layer,true);
    }
    recorder.finish(true);
    recorder.take_activity();
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto dispatches_before = compute_dispatches.load();
#endif
    // Rebinding the 2-layer color target reconciles both disowned all-zero layers via GPU clear.
    auto view0 = resources.color(color,0,0);
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes == 0);
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(compute_dispatches.load() == dispatches_before);
#endif
    for (uint32_t layer : {0u,1u}) {
        const auto pixels = recorder.readback_plane(view0.image,VK_IMAGE_ASPECT_COLOR_BIT,0,layer,4);
        assert(!pixels.empty() && std::ranges::all_of(pixels,[](uint8_t v) { return v == 0; }));
    }

    // Uniform depth slices (1.0f on layer 0, 0.0f on layer 1) also reconcile with zero uploads.
    constexpr uint32_t daddr = 0x20000;
    auto depth2 = depth;
    depth2.image = daddr;
    const auto dspan0 = gx2::vk::Resources::depth_word_span(depth2,0);
    const auto dspan1 = gx2::vk::Resources::depth_word_span(depth2,1);
    for (uint32_t layer : {0u,1u}) {
        auto dv = resources.depth(depth2,layer);
        constexpr auto dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        recorder.image_access(dv.image,dv.range,dst,VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkClearDepthStencilValue half{0.5f,0};
        vkCmdClearDepthStencilImage(recorder.commands(),dv.image->handle,dst,&half,1,&dv.range);
        resources.written(depth2,0,layer,true);
    }
    const uint32_t one = std::bit_cast<uint32_t>(1.f);
    for (uint32_t o = 0; o < dspan0.size; o += 4) std::memcpy(MEM(dspan0.addr + o),&one,4);
    std::memset(MEM(dspan1.addr),0,dspan1.size);
    resources.guest_changed(dspan0.addr,dspan0.size,0,0,true);
    resources.guest_changed(dspan1.addr,dspan1.size,0,0,true);
    recorder.finish(true);
    recorder.take_activity();
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto depth_dispatches = compute_dispatches.load();
#endif
    auto dv0 = resources.depth(depth2,0);
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes == 0);
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(compute_dispatches.load() == depth_dispatches);
#endif
    auto copy_out = fixture_surface(0x30000,0x0e);
    copy_out.width = copy_out.height = 64;
    gx2::calc_surface(copy_out);
    for (uint32_t layer : {0u,1u}) {
        assert(resources.copy_depth(depth2,layer,copy_out,0,4,{0,0,64,64}));
        uint32_t w = 0, h = 0;
        const auto rows = gx2::read_level(copy_out,0,0,w,h);
        const uint32_t expected = layer ? 0u : one;
        for (size_t i = 0; i < rows.size(); i += 4) {
            uint32_t got;
            std::memcpy(&got,rows.data() + i,4);
            assert(got == expected);
        }
    }

    // Non-uniform CPU write into layer 1 still uploads and merges accurately, while layer 0 stays cleared.
    resources.written(color,0,0);
    resources.written(color,0,1);
    std::memset(MEM(span0.addr),0,span0.size);
    std::memset(MEM(span1.addr),0x3c,span1.size);
    resources.guest_changed(span0.addr,span0.size,0,0,true);
    resources.guest_changed(span1.addr,span1.size,0,0,true);
    auto merged = resources.color(color,0,0);
    recorder.finish(true);
    const auto layer0_px = recorder.readback_plane(merged.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4);
    const auto layer1_px = recorder.readback_plane(merged.image,VK_IMAGE_ASPECT_COLOR_BIT,0,1,4);
    assert(std::ranges::all_of(layer0_px,[](uint8_t v) { return v == 0; }));
    assert(std::ranges::all_of(layer1_px,[](uint8_t v) { return v == 0x3c; }));

    // A CPU write after depth_words_written must invalidate any uniform_clears hint so merge_reconciled
    // uploads the new guest bytes instead of issuing a stale clear (both without and with guest_changed).
    resources.written(color,0,0);
    resources.written(color,0,1);
    std::memset(MEM(address),0,depth.image_size);
    latte::set_current_submission(2);
    resources.submission_draw();
    assert(resources.fill_depth_words(depth,span0,0));
    resources.depth_words_written(depth,0,0,true);
    assert(resources.fill_depth_words(depth,span1,0));
    resources.depth_words_written(depth,0,1,true);
    std::memset(MEM(span0.addr),0x42,span0.size);
    std::memset(MEM(span1.addr),0x63,span1.size);
    resources.guest_changed(span1.addr,span1.size,0,0,true);
    auto stale_check = resources.color(color,0,0);
    recorder.finish(true);
    const auto stale0 = recorder.readback_plane(stale_check.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4);
    const auto stale1 = recorder.readback_plane(stale_check.image,VK_IMAGE_ASPECT_COLOR_BIT,0,1,4);
    assert(std::ranges::all_of(stale0,[](uint8_t v) { return v == 0x42; }));
    assert(std::ranges::all_of(stale1,[](uint8_t v) { return v == 0x63; }));

    // Per-layer uniform cache must not hide an unannounced write to layer 1, and must keep submission-order CPU writes.
    std::memset(MEM(address),0,depth.image_size);
    latte::set_current_submission(3);
    resources.submission_draw();
    assert(resources.fill_depth_words(depth,span0,0));
    resources.depth_words_written(depth,0,0,true);
    assert(resources.fill_depth_words(depth,span1,0));
    resources.depth_words_written(depth,0,1,true);
    assert(resources.fill_depth_words(depth,span0,0));
    assert(resources.fill_depth_words(depth,span1,0));

    MEM(span1.addr)[128] = 0x55;
    latte::set_current_submission(4);
    resources.submission_draw();
    assert(resources.fill_depth_words(depth,span0,0));
    assert(MEM(span1.addr)[128] == 0x55);
    assert(resources.fill_depth_words(depth,span1,0));
    assert(MEM(span1.addr)[128] == 0);
    resources.depth_words_written(depth,0,1,true);

    latte::set_current_submission(5);
    resources.submission_draw();
    std::fill_n(MEM(span1.addr + 0x100),8,uint8_t(0x77));
    assert(!resources.fill_depth_words(depth,span1,0));
    assert(std::all_of(MEM(span1.addr + 0x100),MEM(span1.addr + 0x108),[](uint8_t v) { return v == 0x77; }));
    assert(MEM(span1.addr + 0x0fc)[0] == 0 && MEM(span1.addr + 0x108)[0] == 0);

    latte::set_current_submission(0);
    recorder.finish(true);
}

// A full, un-scissored DB_RENDER_CONTROL depth clear discards a pending reload on a multi-layer
// depth target instead of running merge_reconciled, while partial and scissored clears keep pixels outside.
void db_clear_discards_reload(latte::Processor &cp) {
    submit_triangle(cp,false,0,target,false);
    // Install a RECTLIST vertex shader reading window-space positions from c0..c3 (0x31000..0x3103C).
    constexpr uint32_t rgba = 0x688;
    auto instruction = [&](uint32_t address, uint32_t lo, uint32_t hi) {
        gpu_word(address,lo); gpu_word(address + 4,hi);
    };
    instruction(vs,2,(8u << 26) | (4u << 18));
    instruction(vs + 8,60 | (1u << 13),(0x28u << 23) | (1u << 21) | rgba);
    instruction(vs + 16,1u << 31,0x18 << 7); // MOVA_INT R0.x
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t src = 256 | (1 << 9) | (i << 10);
        instruction(vs + 24 + 8 * i,src | (i == 3 ? 1u << 31 : 0),
                    (0x19 << 7) | (1 << 4) | (i << 29));
    }
    constexpr uint32_t daddr = 0x10000, copy_addr = 0x20000;
    auto depth = fixture_surface(daddr,5);
    depth.dim = 5;
    depth.width = depth.height = 64;
    depth.depth = 2;
    depth.tile_mode = 4;
    gx2::calc_surface(depth);
    assert(depth.image_size == 0x4000);
    auto copy_out = fixture_surface(copy_addr,5);
    copy_out.width = copy_out.height = 64;
    gx2::calc_surface(copy_out);

    std::vector<uint32_t> cmds;
    auto reg = [&](uint32_t addr, uint32_t value) { cmds.push_back(addr / 4); cmds.push_back(value); };
    auto emit_db_clear = [&](uint32_t slice, float z, float rw, float rh, uint32_t sc_w, uint32_t sc_h) {
        cmds.clear();
        reg(0x28894,0);
        reg(0x28858,vs >> 8);
        reg(0x2885C,7);
        reg(0x28C04,0);
        reg(0x286CC,0);
        reg(0x28818,0x300); // window_xy=1
        reg(0x28810,0x90000);
        reg(0x8958,0x11); // RECTLIST
        // 64x64 pitch=64 -> size_reg = ((64*64/64 - 1) << 10) | (64/8 - 1) = (63 << 10) | 7
        reg(0x28000,(63u << 10) | 7u);
        reg(0x28004,slice | (slice << 13));
        reg(0x2800C,daddr >> 8);
        // fmt=5 (D16 -> info&7 == 1), tile_mode=4 -> (4 << 15) | 1
        reg(0x28010,(4u << 15) | 1u);
        reg(0x28238,0);
        reg(0x28808,0x00CC0010); // special=1 (CB_DISABLE)
        reg(0x28800,0x76);
        reg(0x28240,0);
        reg(0x28244,(sc_h << 16) | sc_w);
        reg(0x2802C,std::bit_cast<uint32_t>(z));
        reg(0x28028,0);
        reg(0x28D0C,0x801); // DEPTH_CLEAR_ENABLE + bit 11 as in Splatoon
        for (unsigned i = 0; i < 4; ++i) {
            reg(0x31000 + i * 16,std::bit_cast<uint32_t>(i == 1 || i == 2 ? rw : 0.f));
            reg(0x31004 + i * 16,std::bit_cast<uint32_t>(i >= 2 ? rh : 0.f));
            reg(0x31008 + i * 16,std::bit_cast<uint32_t>(z));
            reg(0x3100C + i * 16,std::bit_cast<uint32_t>(1.f));
        }
        cmds.insert(cmds.end(),{0xC0012D00,4,2});
        submit(cp,cmds,false);
    };

    // Prime both layers of the 2-layer D16 depth target to 0.25f.
    emit_db_clear(0,0.25f,64.f,64.f,8192,8192);
    emit_db_clear(1,0.25f,64.f,64.f,8192,8192);
    // Straddle both layers with an un-covering CPU write so depth stays alive with reload=0x3.
    for (uint32_t i = 0; i < 0x2000; ++i) MEM(daddr + 0x1000)[i] = uint8_t(0x11 + (i & 0x7f));
    gx2::renderer().invalidate(gx2::kInvalidateCpu,daddr + 0x1000,0x2000);

#ifdef GX2_TEST_WRAP_PIPELINE
    const auto dispatches_before = compute_dispatches.load();
#endif
    // Full-surface un-scissored DB_RENDER_CONTROL clears on slice 0 then slice 1 must discard reload without TexelPipe merge.
    emit_db_clear(0,1.f,64.f,64.f,8192,8192);
    emit_db_clear(1,1.f,64.f,64.f,8192,8192);
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(compute_dispatches.load() == dispatches_before);
#endif
    auto read_d16 = [&](uint32_t layer, uint32_t x, uint32_t y) {
        assert(gx2::renderer().copy_depth(depth,layer,copy_out,0,4,{0,0,64,64}));
        uint32_t w = 0, h = 0;
        auto rows = gx2::read_level(copy_out,0,0,w,h);
        uint16_t v;
        std::memcpy(&v,rows.data() + (y * w + x) * 2,2);
        return v;
    };
    assert(read_d16(0,4,4) == 0xffff && read_d16(0,48,48) == 0xffff);
    assert(read_d16(1,4,4) == 0xffff && read_d16(1,48,48) == 0xffff);

    // Partial rectangle clear updates only its sub-rectangle.
    emit_db_clear(0,0.5f,32.f,32.f,8192,8192);
    const uint16_t half0 = read_d16(0,4,4);
    assert(half0 >= 0x7ff0 && half0 <= 0x8010);
    assert(read_d16(0,48,48) == 0xffff);

    // Scissored full-rectangle clear updates only inside the scissor.
    emit_db_clear(1,0.25f,64.f,64.f,32,32);
    const uint16_t quarter1 = read_d16(1,4,4);
    assert(quarter1 >= 0x3ff0 && quarter1 <= 0x4010);
    assert(read_d16(1,48,48) == 0xffff);

    // Combined D24S8 target: depth-only (0x801) and stencil-only (0x802) clears must preserve
    // the untouched aspect across a pending reload, while combined (0x803) discards reload.
    constexpr uint32_t d24_addr = 0x30000, d24_copy_addr = 0x38000;
    auto d24 = fixture_surface(d24_addr,0x11);
    d24.width = d24.height = 64;
    d24.tile_mode = 4;
    gx2::calc_surface(d24);
    assert(d24.image_size == 0x4000);
    auto d24_copy = fixture_surface(d24_copy_addr,0x11);
    d24_copy.width = d24_copy.height = 64;
    gx2::calc_surface(d24_copy);
    auto emit_d24_clear = [&](uint32_t db_render, float z, uint32_t stencil) {
        cmds.clear();
        reg(0x28894,0);
        reg(0x28858,vs >> 8);
        reg(0x2885C,7);
        reg(0x28C04,0);
        reg(0x286CC,0);
        reg(0x28818,0x300);
        reg(0x28810,0x90000);
        reg(0x8958,0x11);
        reg(0x28000,(63u << 10) | 7u);
        reg(0x28004,0);
        reg(0x2800C,d24_addr >> 8);
        reg(0x28010,(4u << 15) | 3u); // D24S8 (info&7 == 3), tile_mode=4
        reg(0x28238,0);
        reg(0x28808,0x00CC0010);
        reg(0x28800,0x76);
        reg(0x28240,0);
        reg(0x28244,(8192u << 16) | 8192u);
        reg(0x2802C,std::bit_cast<uint32_t>(z));
        reg(0x28028,stencil);
        reg(0x28D0C,db_render);
        for (unsigned i = 0; i < 4; ++i) {
            reg(0x31000 + i * 16,std::bit_cast<uint32_t>(i == 1 || i == 2 ? 64.f : 0.f));
            reg(0x31004 + i * 16,std::bit_cast<uint32_t>(i >= 2 ? 64.f : 0.f));
            reg(0x31008 + i * 16,std::bit_cast<uint32_t>(z));
            reg(0x3100C + i * 16,std::bit_cast<uint32_t>(1.f));
        }
        cmds.insert(cmds.end(),{0xC0012D00,4,2});
        submit(cp,cmds,false);
    };
    auto fill_half_d24 = [&](uint32_t word) {
        for (uint32_t off = 0; off < 0x2000; off += 4) std::memcpy(MEM(d24_addr + off),&word,4);
        gx2::renderer().invalidate(gx2::kInvalidateCpu,d24_addr,0x2000);
    };
    auto read_d24s8 = [&](uint32_t x, uint32_t y) {
        assert(gx2::renderer().copy_depth(d24,0,d24_copy,0,12,{0,0,64,64}));
        uint32_t w = 0, h = 0;
        auto rows = gx2::read_level(d24_copy,0,0,w,h);
        uint32_t v;
        std::memcpy(&v,rows.data() + (y * w + x) * 4,4);
        return v;
    };
    // Depth-only clear (0x801) with pending reload: depth updates to 0.75f, reloaded stencil 0x5a survives.
    emit_d24_clear(0x803,0.25f,0x11);
    fill_half_d24(0x5a400000u);
    emit_d24_clear(0x801,0.75f,0x99);
    const uint32_t d_only = read_d24s8(4,4);
    assert((d_only & 0xffffffu) >= 0xbfff00u && (d_only & 0xffffffu) <= 0xc00100u);
    assert((d_only >> 24) == 0x5au);

    // Stencil-only clear (0x802) with pending reload: stencil updates to 0x33, reloaded depth 0.5f survives.
    emit_d24_clear(0x803,0.25f,0x5a);
    fill_half_d24(0x22800000u);
    emit_d24_clear(0x802,0.9f,0x33);
    const uint32_t s_only = read_d24s8(4,4);
    assert((s_only & 0xffffffu) >= 0x7fff00u && (s_only & 0xffffffu) <= 0x800100u);
    assert((s_only >> 24) == 0x33u);

    // Combined depth+stencil clear (0x803) discards the pending reload with zero compute dispatches.
    fill_half_d24(0x22800000u);
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto d24_dispatches = compute_dispatches.load();
#endif
    emit_d24_clear(0x803,1.f,0x77);
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(compute_dispatches.load() == d24_dispatches);
#endif
    const uint32_t both = read_d24s8(4,4);
    assert((both & 0xffffffu) == 0xffffffu && (both >> 24) == 0x77u);
}

// Render-to-mip chains skip uploading unviewed mips, clamp level-zero-only samplers to mip 0,
// and clear unchanged all-zero guest mips on the GPU without staging uploads.
void by_level_mip_uploads() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    gx2::Texture tex{};
    auto &s = tex.surface;
    s.image = 0x18000;
    s.dim = 1;
    s.width = s.height = 64;
    s.depth = 1;
    s.mip_levels = 3;
    s.format = 0x816;
    s.tile_mode = 4;
    s.swizzle = 0x200;
    gx2::calc_surface(s);
    s.mipmaps = s.image + s.mip_offsets[0];
    tex.view_num_mips = 3;
    const uint32_t total_end = s.mipmaps + s.mipmap_size;
    assert(total_end <= sizeof(low_ram));
    std::memset(MEM(s.image),0,total_end - s.image);

    auto level_target = [&](uint32_t level) {
        const auto info = gx2::surface_level_info(s,level);
        gx2::Surface t{};
        t.image = level ? s.mipmaps + (level == 1 ? 0u : uint32_t(s.mip_offsets[level - 1])) : uint32_t(s.image);
        t.dim = 1;
        t.width = info.pitch;
        t.height = info.height;
        t.depth = t.mip_levels = 1;
        t.format = 0x816;
        t.tile_mode = info.tile_mode;
        t.swizzle = s.swizzle & 0x700;
        gx2::calc_surface(t);
        return t;
    };
    auto draw = [&](const gx2::Surface &t, std::array<float,4> rgba) {
        auto view = resources.color(t);
        constexpr auto dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        recorder.image_access(view.image,view.range,dst,VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkClearColorValue c{};
        std::ranges::copy(rgba,c.float32);
        vkCmdClearColorImage(recorder.commands(),view.image->handle,dst,&c,1,&view.range);
        resources.written(t);
    };
    // Frame 1: render all 3 levels and sample full chain (clears cached.guest_levels to 0).
    for (uint32_t l = 0; l < 3; ++l) draw(level_target(l),{1.f,0.5f,0.25f,1.f});
    auto full = resources.sample(tex);
    recorder.finish(true);

    // Frame 2: scene target overwrites mips 1..2, then mip 0 is re-rendered and full chain is sampled.
    auto over = fixture_surface(level_target(1).image - 0x100,0x816);
    over.width = over.height = 64;
    over.tile_mode = 1;
    gx2::calc_surface(over);
    draw(over,{0.25f,0.25f,0.25f,1.f});
    draw(level_target(0),{0.5f,0.25f,0.125f,1.f});
    recorder.finish(true);
    recorder.take_activity();
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto dispatches_before = compute_dispatches.load();
#endif
    auto resampled = resources.sample(tex);
    recorder.finish(true);
    assert(resampled.image == full.image);
    assert(recorder.take_activity().upload_bytes == 0);
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(compute_dispatches.load() == dispatches_before);
#endif
    // Mips 1 and 2 must be cleared to zero, while mip 0 holds the newly rendered color.
    const auto m1 = recorder.readback_plane(resampled.image,VK_IMAGE_ASPECT_COLOR_BIT,1,0,4);
    const auto m2 = recorder.readback_plane(resampled.image,VK_IMAGE_ASPECT_COLOR_BIT,2,0,4);
    assert(!m1.empty() && std::ranges::all_of(m1,[](uint8_t v) { return v == 0; }));
    assert(!m2.empty() && std::ranges::all_of(m2,[](uint8_t v) { return v == 0; }));

    // A CPU write to guest mip 1 and mip 2 must invalidate zero_levels and upload the new bytes.
    const uint32_t mip1_addr = s.mipmaps;
    const uint32_t mip1_size = gx2::surface_level_info(s,1).size;
    const uint32_t mip2_addr = s.mipmaps + uint32_t(s.mip_offsets[1]);
    const uint32_t mip2_size = gx2::surface_level_info(s,2).size;
    std::memset(MEM(mip1_addr),0x3c,mip1_size);
    std::memset(MEM(mip2_addr),0x5a,mip2_size);
    resources.invalidate(mip1_addr,s.mipmap_size);
    auto after_cpu = resources.sample(tex);
    recorder.finish(true);
    const auto m1_cpu = recorder.readback_plane(after_cpu.image,VK_IMAGE_ASPECT_COLOR_BIT,1,0,4);
    assert(!m1_cpu.empty() && std::ranges::all_of(m1_cpu,[](uint8_t v) { return v == 0x3c; }));

    // Use a same-bpp raw alias (0x11a R8G8B8A8_UINT over 0x816 target) so view_num_mips=1 stays on
    // by_level instead of color_pixels while keeping valid 64x64 tiled TexelLevel addressing.
    auto alias_tex = tex;
    alias_tex.surface.format = 0x11a;
    // Narrow view_num_mips=1 must skip uploading unviewed non-zero guest mips 1..2.
    draw(level_target(1),{0.f,1.f,0.f,1.f});
    draw(level_target(2),{0.f,0.f,1.f,1.f});
    (void)resources.sample(alias_tex);
    draw(over,{0.25f,0.25f,0.25f,1.f});
    draw(level_target(0),{1.f,0.f,0.f,1.f});
    recorder.finish(true);
    recorder.take_activity();
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto narrow_dispatches = compute_dispatches.load();
#endif
    alias_tex.view_num_mips = 1;
    (void)resources.sample(alias_tex);
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes == 0);
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(compute_dispatches.load() == narrow_dispatches);
#endif

    // Narrow-then-widen: once non-zero guest mips 1..2 are resident in cached.guest_levels,
    // advancing alias_revision with view_num_mips=1 must not drop them when widening back to 3.
    alias_tex.view_num_mips = 3;
    (void)resources.sample(alias_tex);
    recorder.finish(true);
    draw(level_target(0),{0.25f,0.75f,0.5f,1.f});
    alias_tex.view_num_mips = 1;
    (void)resources.sample(alias_tex);
    recorder.finish(true);
    recorder.take_activity();
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto widen_dispatches = compute_dispatches.load();
#endif
    alias_tex.view_num_mips = 3;
    (void)resources.sample(alias_tex);
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes == 0);
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(compute_dispatches.load() == widen_dispatches);
#endif

    // Raster clamps view_num_mips to 1 when the pixel sampler disables mip filtering at min_lod=0.
    // Use valid 64x64 tiled tex (gpu_texels=true) with non-zero guest mips 1..2 not in guest_levels.
    draw(level_target(1),{0.f,1.f,0.f,1.f});
    draw(level_target(2),{0.f,0.f,1.f,1.f});
    (void)resources.sample(tex);
    draw(over,{0.25f,0.25f,0.25f,1.f});
    draw(level_target(0),{0.f,0.5f,1.f,1.f});
    recorder.finish(true);

    gx2::vk::Raster raster(device,recorder,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    state.color_buffers[0].surface = fixture_surface(0x40000);
    state.pixel_texture_set[0] = true;
    state.pixel_textures[0] = tex;
    state.pixel_textures[0].view_num_mips = 3;
    state.pixel_samplers[0][0] = 0; // mip_filter = 0 (NONE)
    state.pixel_samplers[0][1] = 0; // min_lod = 0, max_lod = 0
    constexpr uint32_t sample_ps = 0x1a00;
    gpu_word(sample_ps,2); gpu_word(sample_ps+4,1u<<23);
    gpu_word(sample_ps+8,0); gpu_word(sample_ps+12,(0x28u<<23) | (1u<<21) | 0x688);
    gpu_word(sample_ps+16,0x10); gpu_word(sample_ps+20,(0x688u<<9) | (0xfu<<28));
    gpu_word(sample_ps+24,0x924u<<20); gpu_word(sample_ps+28,0);
    state.pixel_shader = sample_ps;
    regs.ps_size = 32;
    recorder.take_activity();
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto clamp_dispatches = compute_dispatches.load();
#endif
    raster.draw(state,4,3,0,0,0,1);
    raster.flush();
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes < mip1_size);
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(compute_dispatches.load() == clamp_dispatches);
#endif

    // Enabling mip filtering with max_lod > 0 lifts the clamp and uploads the non-zero guest mips.
    state.pixel_samplers[0][0] = 2u << 17; // mip_filter = LINEAR
    state.pixel_samplers[0][1] = 128u << 10; // min_lod = 0, max_lod = 2.0
    ++state.samplers_gen[1];
    recorder.take_activity();
    raster.draw(state,4,3,0,0,0,1);
    raster.flush();
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes >= mip1_size + mip2_size);
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(compute_dispatches.load() > clamp_dispatches);
#endif
}

// The Menu draws a 192x192 Mii mask, then clears a 96x192 face at the same address through a depth alias.
void depth_clear_replaced_target(latte::Processor &cp) {
    submit_triangle(cp,false,0,target,false);
    auto depth = fixture_surface(target,0x0e);
    constexpr uint32_t raw = 0xef753213;

    // Direct replacement after a partial depth-alias clear.
    submit(cp,{0x28060/4,(63 << 10) | 7,0xC0012D00,3,2},false);
    gx2::renderer().clear_depth_words(depth,raw);
    submit(cp,{0x28060/4,(15 << 10) | 3,0x28808/4,0x00cc0100,0x28780/4,0x100,0xC0012D00,3,2},false);
    expect_scan(fixture_surface(target),{0x13,0x32,0x75,0xef});

    // A prior reload from a skipped draw (empty scissor) must not rule out the carried clear.
    submit(cp,{0x28060/4,(63 << 10) | 7,0x28808/4,0x00cc0000,0xC0012D00,3,2},false);
    gx2::renderer().clear_depth_words(depth,raw);
    submit(cp,{0x28244/4,0,0xC0012D00,3,2},false);
    submit(cp,{0x28244/4,(32 << 16) | 32,0x28060/4,(15 << 10) | 3,0x28808/4,0x00cc0100,0x28780/4,0x100,0xC0012D00,3,2},false);
    expect_scan(fixture_surface(target),{0x13,0x32,0x75,0xef});

    // A color draw after a depth-alias clear rules out the clear for a later incompatible target
    // both within the same command buffer and after commit.
    auto large_depth = depth;
    large_depth.width = large_depth.height = 64;
    gx2::calc_surface(large_depth);
    gx2::renderer().clear_depth_words(large_depth,raw);
    submit(cp,{0x28060/4,(63 << 10) | 7,0x28808/4,0x00cc0000,0xC0012D00,3,2,
               0x28060/4,(15 << 10) | 3,0x28808/4,0x00cc0100,0x28780/4,0x100,0xC0012D00,3,2},false);
    expect_scan(fixture_surface(target),{0,0,0,0});

    gx2::renderer().clear_depth_words(large_depth,raw);
    submit(cp,{0x28060/4,(63 << 10) | 7,0x28808/4,0x00cc0000,0xC0012D00,3,2},false);
    submit(cp,{0x28060/4,(15 << 10) | 3,0x28808/4,0x00cc0100,0x28780/4,0x100,0xC0012D00,3,2},false);
    expect_scan(fixture_surface(target),{0,0,0,0});
}

void foreground_surfaces() {
    constexpr uint32_t cb = 0x8000, db = 0x8200;
    auto color = fixture_surface(0x18000,0x41a,2);
    auto depth = fixture_surface(0x1c000,0x1c,2);
    depth.use = 4;
    auto &backend = gx2::renderer();
    host<gx2::ColorBuffer>(cb)->surface = color;
    host<gx2::DepthBuffer>(db)->surface = depth;
    const float gray[]{0.25f,0.25f,0.25f,1};
    backend.clear_color(cb,gray);
    backend.clear_depth(db,0.75f,0x51,3);
    backend.store_surface(color);
    uint32_t w, h;
    expect_rgba(gx2::read_level(color,0,0,w,h),{137,137,137,255});
    backend.store_surface(depth);
    auto saved = gx2::read_level(depth,0,0,w,h,true);
    const uint8_t first[]{0,0,0x40,0x3f,0x51,0,0,0};
    assert(std::equal(std::begin(first),std::end(first),saved.begin()));
    backend.discard_surfaces(color.image,uint32_t(depth.image)+depth.image_size-color.image);
    auto copied = fixture_surface(target,0x1c);
    assert(backend.copy_depth(depth,0,copied,0,12,{0,0,32,32}));
    assert(gx2::read_level(copied,0,0,w,h) == saved);
    expect_scan(color,{137,137,137,255});
}

void foreground_msaa_raw_depth() {
    auto depth = fixture_surface(target,0x0e,2);
    depth.use = 4;
    constexpr uint32_t word = 0xef753213;
    auto &backend = gx2::renderer();
    backend.clear_depth_words(depth,word);
    backend.store_surfaces(target,depth.image_size);
    Process receiver;
    std::vector<uint8_t> memory(ram,ram+sizeof low_ram);
    receiver.mem = memory.data();
    auto *outgoing = std::exchange(ram,receiver.mem);
    {
        ProcessScope scope(&receiver);
        assert(backend.acquire_surfaces(target,depth.image_size).size() == 1);
        backend.store_surfaces(target,depth.image_size);
        uint32_t saved;
        std::memcpy(&saved,MEM(target),sizeof saved);
        assert(saved == word);
    }
    ram = outgoing;
}

// Draws only check the state they receive, so every mapped_memory call comes from the draw translation.
struct StateBackend : gx2::Backend {
    std::function<void(const gx2::State &)> check;
    unsigned draws{};
    void draw(const gx2::State &state, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
              std::span<const uint8_t>) override {
        ++draws;
        check(state);
    }
    void clear_color(uint32_t, const float[4]) override {}
    void clear_depth(uint32_t, float, uint32_t, uint32_t) override {}
    void copy_to_scan(uint32_t, uint32_t) override {}
    void copy_surface(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override {}
    void invalidate(uint32_t, uint32_t, uint32_t) override {}
    void swap() override {}
    std::vector<uint8_t> read_image(const display::Image &) override { return {}; }
};

void draw_address_lookups(latte::Processor &cp) {
    constexpr uint32_t base = 0x02100000, window_vs = base + 0x1000, window_ps = base + 0x1200,
                       window_fs = base + 0x1400, color = base + 0x10000, depth = base + 0x20000,
                       ubo[]{base + 0x30000, base + 0x31000}, attrib[]{base + 0x40000, base + 0x41000},
                       image = base + 0x50000;
    auto backend = std::make_unique<StateBackend>();
    auto &states = *backend;
    gpu = std::move(backend);
    lookup_window = true;
    uint32_t expected_vs = window_vs;
    states.check = [&](const gx2::State &state) {
        assert(state.vertex_shader == expected_vs && state.pixel_shader == window_ps && state.fetch_shader == window_fs);
        assert(uint32_t(state.color_buffers[0].surface.image) == color && uint32_t(state.depth_buffer.surface.image) == depth);
        assert(state.pixel_blocks[0].addr == ubo[0] && state.pixel_blocks[1].addr == ubo[1]);
        assert(state.attrib_buffers[0].addr == attrib[0] && state.attrib_buffers[1].addr == attrib[1]);
        assert(state.pixel_texture_set[0] && uint32_t(state.pixel_textures[0].surface.image) == image);
    };
    std::vector<uint32_t> commands;
    auto reg = [&](uint32_t address, uint32_t value) { commands.insert(commands.end(), {address / 4, value}); };
    reg(0x28040, color >> 8); reg(0x28060, (15 << 10) | 3); reg(0x280A0, 0x1A << 2); reg(0x28238, 0xF);
    reg(0x28808, 0x00CC0000); reg(0x28244, (32 << 16) | 32);
    for (uint32_t addr : {0x2843C, 0x28440, 0x28444, 0x28448}) reg(addr, std::bit_cast<uint32_t>(16.f));
    reg(0x28894, window_fs >> 8); reg(0x28898, 4);
    reg(0x28858, window_vs >> 8); reg(0x2885C, 2);
    reg(0x28840, window_ps >> 8); reg(0x28844, 1);
    reg(0x2800C, depth >> 8); reg(0x28000, (15 << 10) | 3); reg(0x28010, 2); reg(0x28800, 2);
    for (unsigned i = 0; i < 2; ++i) {
        reg(0x28940 + 4*i, ubo[i] >> 8); reg(0x28140 + 4*i, 1);
        const uint32_t fetch = 0x38000 + 28 * (320 + i);
        reg(fetch, attrib[i]); reg(fetch + 4, 23); reg(fetch + 8, 8 << 8); reg(fetch + 24, 3u << 30);
    }
    reg(0x38000, 1 | ((32 / 8 - 1) << 8) | (31 << 19)); reg(0x38004, (0x1A << 26) | 31);
    reg(0x38008, image >> 8); reg(0x38010, 0x688u << 16); reg(0x38018, 2u << 30);
    reg(0x8958, 4);
    commands.insert(commands.end(), {0xC0012D00, 3, 2});
    submit(cp, commands, false);
    submit(cp, {0xC0012D00, 3, 2}, false);
    const unsigned before = mapped_calls;
    constexpr unsigned draws = 200;
    for (unsigned i = 0; i < draws; ++i) submit(cp, {0xC0012D00, 3, 2}, false);
    const unsigned calls = mapped_calls - before;
    std::printf("%u mapped_memory calls in %u identical draws\n", calls, draws);
    assert(states.draws == 2 + draws && calls <= 2 * draws);
    auto check_addresses = states.check;
    uint32_t expected_format = 0x21A;
    states.check = [&](const gx2::State &state) {
        assert(state.color_set[0] && uint32_t(state.color_buffers[0].surface.format) == expected_format);
    };
    submit(cp, {0x280A0/4, (1 << 12) | (0x1A << 2), 0xC0012D00, 3, 2}, false);
    expected_format = 0x1F;
    submit(cp, {0x280A0/4, 0x1F << 2, 0xC0012D00, 3, 2}, false);
    assert(states.draws == 4 + draws);
    for (uint32_t format : {0x11u, 0x1Bu, 0x1Cu}) {
        states.check = [&](const gx2::State &state) {
            assert(state.pixel_texture_set[0] && state.pixel_textures[0].surface.format == (format | 0x100));
        };
        submit(cp, {0x38004/4, (format << 26) | 31, 0x38010/4, (0x688u << 16) | 0x100, 0xC0012D00, 3, 2}, false);
    }
    assert(states.draws == 7 + draws);
    // TILE_TYPE selects the element order of a depth buffer.
    for (bool depth_order : {true, false}) {
        states.check = [&](const gx2::State &state) {
            assert(state.pixel_texture_set[0] && bool(state.pixel_textures[0].surface.use & 4) == depth_order);
        };
        submit(cp, {0x38000/4, 1u | (depth_order << 7) | ((32 / 8 - 1) << 8) | (31 << 19), 0xC0012D00, 3, 2}, false);
    }
    assert(states.draws == 9 + draws);
    uint64_t program_gen{}, targets_gen{}, draw_gen{}, vb_gen{}, tex_gen{}, sampler_gen{};
    states.check = [&](const gx2::State &s) {
        program_gen = s.program_gen;
        targets_gen = s.targets_gen;
        draw_gen = s.draw_state_gen;
        vb_gen = s.vbs_gen;
        tex_gen = s.textures_gen[1];
        sampler_gen = s.samplers_gen[1];
        assert(program_gen && targets_gen && draw_gen && vb_gen && tex_gen && sampler_gen);
        assert(!s.shader_regs->vs[16]);
    };
    submit(cp,{0xC0012D00,3,2},false);
    states.check = [&](const gx2::State &s) {
        assert(s.program_gen == program_gen && s.targets_gen == targets_gen && s.draw_state_gen == draw_gen);
        assert(s.vbs_gen == vb_gen && s.textures_gen[1] == tex_gen && s.samplers_gen[1] == sampler_gen);
    };
    submit(cp,{0x28244/4,(32<<16)|32,0xC0012D00,3,2,0xC0012D00,3,2},false);
    // No program register write. The next batch sees a direct fetch of R1.
    std::memcpy(ram+window_fs,ram+fs,32);
    gpu_word(window_fs+20,(0x1Eu<<22) | 1);
    states.check = [&](const gx2::State &s) {
        assert(s.program_gen > program_gen && s.shader_regs->vs[16] == 1 && s.shader_regs->vs[17] == 1);
        program_gen = s.program_gen;
    };
    submit(cp,{0xC0012D00,3,2},false);
    states.check = [&](const gx2::State &s) {
        assert(s.program_gen == program_gen && s.draw_state_gen > draw_gen && s.targets_gen == targets_gen);
        assert(s.scissor[0] == 3 && s.scissor[2] == 29 && s.alpha_test && s.alpha_func == 2 && s.alpha_ref == 0.5f);
        assert(s.stencil_front_mask[2] == 42 && s.shader_regs->vs_bools == 5);
    };
    submit(cp,{0x28240/4,3,0x28410/4,10,0x28438/4,hw::f(0.5f),0x28430/4,42,
               0x3E384/4,5,0xC0012D00,3,2},false);
    states.check = [&](const gx2::State &s) {
        assert(s.viewport[2] == 16 && s.cull_back && s.blend_enable_mask == 1 && s.blend_constant[0] == 0.5f);
        assert(s.shader_regs->clip_planes == 1 && s.shader_regs->ucp[0][2] == 3);
        assert(s.samplers_gen[1] > sampler_gen && s.pixel_samplers[0][0] == 7);
    };
    submit(cp,{0x28818/4,15,0x2843C/4,hw::f(8),0x28814/4,2,0x28808/4,0x00CC0100,
               0x28414/4,hw::f(0.5f),0x28810/4,32,0x28E78/4,hw::f(3),0x3C000/4,7,0xC0012D00,3,2},false);
    unsigned slice = 0;
    states.check = [&](const gx2::State &s) {
        assert(s.pixel_texture_set[0] && s.pixel_textures[0].view_first_slice == slice);
        assert(s.pixel_textures[0].view_num_slices == 1 && s.textures_gen[1] > tex_gen);
        assert(s.shader_regs->ucp[0][2] == 7);
        tex_gen = s.textures_gen[1];
    };
    cp.write(0x38000,(cp.reg(0x38000) & ~7u) | 5);
    cp.write(0x38004,(0x1Au<<26) | (1u<<13) | 31);
    cp.write(0x28E78,hw::f(7));
    for (unsigned i = 0; i < 4; ++i) {
        slice = i & 1;
        submit(cp,{0x38014/4,(slice<<4)|(slice<<17),0xC0012D00,3,2},false);
    }
    auto descriptor = std::array<uint32_t,7>{};
    std::copy_n(cp.resource(0),7,descriptor.begin());
    const auto slot = latte::texture_cache_slot(descriptor.data());
    for (unsigned change : {1u, (1u << 4) | (1u << 17)}) {
        descriptor[5] ^= change;
        assert(latte::texture_cache_slot(descriptor.data()) != slot);
        descriptor[5] ^= change;
    }
    descriptor[6] ^= 1;
    assert(latte::texture_cache_slot(descriptor.data()) != slot);
    unsigned levels = 1;
    states.check = [&](const gx2::State &s) {
        assert(s.pixel_texture_set[0] && s.pixel_textures[0].view_num_mips == levels);
    };
    cp.write(0x3800C,(image+0x10000)>>8);
    for (unsigned count : {2u,3u,1u}) {
        levels = count;
        submit(cp,{0x38014/4,(1u<<4)|(1u<<17)|(count-1),0xC0012D00,3,2},false);
    }
    constexpr uint32_t gs_tex = 0x38000 + 28*336;
    for (unsigned i = 0; i < 7; ++i) cp.write(gs_tex + i*4,cp.reg(0x38000 + i*4));
    unsigned stride = 4;
    states.check = [&](const gx2::State &s) {
        const auto *g = s.shader_regs->geometry;
        const auto *stream = s.shader_regs->stream_out;
        assert(g && g->input.stride == stride && g->blocks[0].addr == ubo[0]);
        assert(g->texture_set[0] && g->textures[0].view_first_slice == 1 && g->samplers[0][0] == stride);
        assert(stream && stream->buffers[0].addr == attrib[0] + 4*stride && !stream->written[0]);
        assert(!cp.dirty.tex[2] && !cp.dirty.sampler[2] && !cp.dirty.ubo[2]);
    };
    submit(cp,{0x28A40/4,1,0x28880/4,window_vs>>8,0x28884/4,2,0x2886C/4,window_ps>>8,0x28870/4,1,
               0x288C8/4,4,0x288A8/4,stride,0x288AC/4,4,0x8C40/4,attrib[0]>>8,0x8C44/4,1,
               0x8C48/4,attrib[1]>>8,0x8C4C/4,1,0x281C0/4,1,0x289C0/4,ubo[0]>>8,(0x3C000+36*12)/4,stride,
               0x28AB0/4,1,0x28B20/4,1,0x28AD0/4,64,0x28AD8/4,attrib[0]>>8,0x28ADC/4,stride,
               0xC0012D00,3,2,0xC0012D00,3,2},false);
    stride = 8;
    submit(cp,{0x288A8/4,stride,(0x3C000+36*12)/4,stride,0x28ADC/4,stride,0xC0012D00,3,2},false);
    assert(states.draws == 25 + draws);
    cp.write(0x28A40,0);
    cp.write(0x28AB0,0);
    cp.write(0x38000,1 | (3 << 8) | (31 << 19));
    cp.write(0x38014,0);
    states.check = check_addresses;
    submit(cp, {0x38004/4, (0x1Au << 26) | 31, 0x38010/4, 0x688u << 16}, false);
    // A low address that resolved to itself follows the MEM1 alias once that is mapped.
    expected_vs = 0x1000;
    submit(cp, {0x28858 / 4, 0x1000 >> 8, 0xC0012D00, 3, 2}, false);
    mem1_alias = true;
    expected_vs = 0xF4001000;
    for (unsigned i = 0; i < 2; ++i) submit(cp, {0xC0012D00, 3, 2}, false);
}

void hle_saved_frames() {
    auto tv = fixture_surface(0x18000), drc = fixture_surface(0x1a000);
    std::fill_n(MEM(tv.image),uint32_t(tv.image_size),uint8_t(0x71));
    std::fill_n(MEM(drc.image),uint32_t(drc.image_size),uint8_t(0x93));
    auto &backend = gx2::renderer();
    backend.scan_surface(tv,display::kTv,32,32);
    backend.scan_surface(drc,display::kDrc,32,32);
    backend.swap();
    assert(display::save_frame(tls_process,display::kTv,display::kSavedA,16,16));
    assert(display::save_frame(tls_process,display::kDrc,display::kSavedB,32,32));
    backend.scan_surface(drc,display::kTv,32,32);
    backend.swap();
    auto first = display::saved_frame(display::kTv,display::kSavedA);
    auto second = display::saved_frame(display::kDrc,display::kSavedB);
    const auto tv_pixels = backend.read_image(first);
    assert(first.width == 16 && first.height == 16 && tv_pixels == std::vector<uint8_t>(16*16*4,0x71));
    expect_rgba(backend.read_image(second),{0x93,0x93,0x93,0x93});
    display::reset_saved_frame(display::kTv,display::kSavedA);
    assert(!display::saved_frame(display::kTv,display::kSavedA).texture);
    assert(display::saved_frame(display::kDrc,display::kSavedB).texture);
}

#ifdef GX2_TEST_WRAP_PIPELINE
unsigned scopes_before_eop;
bool completed_eop;
uint64_t completion_clock() {
    assert(render_scopes.load() > scopes_before_eop);
    return 0x123456789abcdef0ull;
}

void completion_event() {
    const auto completed = +[] { return completed_eop ? latte::completed_work() : 0; };
    latte::Processor cp(mapped_memory,completion_clock,latte::render_draw,latte::invalidate_textures,
                        latte::wait_work,latte::sample_occlusion,latte::submit_work,completed);
    cp.write(0x287A0,255);
    cp.write(0x2823C,UINT32_MAX);
    frame = 0;
    scopes_before_eop = render_scopes;
    submit_triangle(cp,true,0,target,false);
    constexpr uint32_t result = 0x5200;
    std::fill_n(MEM(result)-1,10,uint8_t(0x6d));
    submit(cp,{0xc0044700,0x528,result | 3,0x60000000,0,0},false);
    cp.publish_completed_writes();
    assert(ld64(result) == 0x6d6d6d6d6d6d6d6dull);
    latte::wait_work();
    completed_eop = true;
    cp.publish_completed_writes();
    assert(ld64(result) == 0x123456789abcdef0ull && MEM(result)[-1] == 0x6d && MEM(result)[8] == 0x6d);
}

std::unique_ptr<latte::Processor> shutdown_cp;
constexpr uint32_t shutdown_address = 0x5200;
void pending_shutdown_write() {
    auto clock = +[] { return uint64_t(0x31); };
    auto completed = +[] { return completed_eop ? latte::completed_work() : 0; };
    shutdown_cp = std::make_unique<latte::Processor>(mapped_memory,clock,latte::render_draw,latte::invalidate_textures,
        latte::wait_work,latte::sample_occlusion,latte::submit_work,completed);
    auto &cp = *shutdown_cp;
    cp.write(0x287A0,255);
    cp.write(0x2823C,UINT32_MAX);
    submit_triangle(cp,true,0,target,false);
    submit(cp,{0xc0044700,0x528,shutdown_address | 3,0x60000000,0,0},false);
    assert(ld64(shutdown_address) == 0);
    gx2::renderer().set_work_publisher([] {
        completed_eop = true;
        shutdown_cp->publish_completed_writes();
    });
}

latte::Processor *foreground_cp{};
void foreground_completion() {
    constexpr uint32_t address = 0xe3505200;
    const auto completed = +[] { return completed_eop ? latte::completed_work() : 0; };
    latte::Processor cp(mapped_memory,completion_clock,latte::render_draw,latte::invalidate_textures,
                        latte::wait_work,latte::sample_occlusion,latte::submit_work,completed);
    cp.write(0x287A0,255);
    cp.write(0x2823C,UINT32_MAX);
    scopes_before_eop = render_scopes;
    submit_triangle(cp,true,0,target,false);
    submit(cp,{0xc0044700,0x528,address | 3,0x60000000,0,0},false);
    foreground_cp = &cp;
    latte::set_work_publisher([] {
        completed_eop = true;
        foreground_cp->publish_completed_writes();
    });
    assert(ld64(address) == 0);
    latte::release_bucket();

    Process receiver;
    constexpr uint64_t size = uint64_t{1} << 32;
    receiver.mem = static_cast<uint8_t *>(mmap(nullptr,size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
    assert(receiver.mem != MAP_FAILED);
    std::memcpy(receiver.mem+address,MEM(address),8);
    {
        ProcessScope scope(&receiver);
        latte::acquire_bucket();
        assert(ld64(address) == 0x123456789abcdef0ull);
    }
    munmap(receiver.mem,size);
    latte::set_work_publisher(nullptr);
    foreground_cp = nullptr;
}

constexpr uint32_t kOcclusionBytes = 16 * latte::kRenderBackends;

// GX2QueryGetOcclusionResult reports a result only when every backend's begin and end has bit 63 set.
void expect_occlusion(uint32_t result, uint64_t samples) {
    uint64_t counters[2 * latte::kRenderBackends];
    std::memcpy(counters,MEM(result),sizeof counters);
    uint64_t total = 0;
    for (uint32_t rb = 0; rb < latte::kRenderBackends; ++rb) {
        assert(counters[2*rb] >> 63 && counters[2*rb+1] >> 63);
        total += counters[2*rb+1] - counters[2*rb];
    }
    assert(total == samples && MEM(result)[-1] == 0x6d && MEM(result)[kOcclusionBytes] == 0x6d);
}

void occlusion_event(latte::Processor &cp) {
    constexpr uint32_t result = 0x5200;
    std::fill_n(MEM(result)-1,kOcclusionBytes+2,uint8_t(0x6d));
    submit(cp,{0xc0024600,0x115,result,0},false);
    submit_triangle(cp,true,0,target,false);
    submit(cp,{0xc0024600,0x115,result + 8,0},false);
    expect_occlusion(result,32*32);
    // The query passed samples, so only a draw-if-visible predicate lets the red triangle through.
    submit(cp,{0xc0012000,result,1u << 16},false);
    submit_triangle(cp,false,0,target,false);
    expect_scan(fixture_surface(target),{0,255,0,255});
    submit(cp,{0xc0012000,result,(1u << 16) | 0x100},false);
    submit_triangle(cp,false,0,target,false);
    expect_scan(fixture_surface(target),{255,0,0,255});
    // An empty query flips both, and clearing the predicate draws again.
    submit(cp,{0xc0024600,0x115,result,0},false);
    submit(cp,{0xc0024600,0x115,result + 8,0},false);
    submit_triangle(cp,true,0,target,false);
    expect_scan(fixture_surface(target),{255,0,0,255});
    submit(cp,{0xc0012000,result,1u << 16},false);
    submit_triangle(cp,true,0,target,false);
    expect_scan(fixture_surface(target),{0,255,0,255});
    submit(cp,{0xc0012000,result,(1u << 16) | 0x100},false);
    submit_triangle(cp,false,0,target,false);
    expect_scan(fixture_surface(target),{0,255,0,255});
    submit(cp,{0xc0012000,0,0},false);
    submit_triangle(cp,false,0,target,false);
    expect_scan(fixture_surface(target),{255,0,0,255});
}

void async_occlusion() {
    completed_eop = false;
    const auto completed = +[] { return completed_eop ? latte::completed_work() : 0; };
    const auto wait_and_complete = +[] {
        latte::wait_work();
        completed_eop = true;
    };
    latte::Processor cp(mapped_memory,[] { return uint64_t(0); },latte::render_draw,latte::invalidate_textures,
                        wait_and_complete,latte::sample_occlusion,latte::submit_work,completed,
                        latte::invalidate_texture_cache,latte::queue_occlusion);
    cp.write(0x287A0,255);
    cp.write(0x2823C,UINT32_MAX);
    constexpr uint32_t result = 0x5200;
    std::fill_n(MEM(result)-1,kOcclusionBytes+2,uint8_t(0x6d));
    submit(cp,{0xc0024600,0x115,result,0},false);
    submit_triangle(cp,true,0,target,false);
    submit(cp,{0xc0024600,0x115,result + 8,0},false);
    // Deferred End must not write guest memory until the GPU completes.
    cp.publish_completed_writes();
    assert(ld64(result+8) == 0x6d6d6d6d6d6d6d6dull);
    // NO_WAIT predication (bit 12 clear) draws unconditionally while the query is pending.
    submit(cp,{0xc0012000,result,1u << 16},false);
    submit_triangle(cp,false,0,target,false);
    expect_scan(fixture_surface(target),{255,0,0,255});
    // Completing GPU work resolves the exact sample count.
    wait_and_complete();
    cp.publish_completed_writes();
    expect_occlusion(result,32*32);
    uint64_t begin, end;
    // HINT_WAIT (bit 12 set) waits for a pending query and predicates accurately.
    completed_eop = false;
    submit(cp,{0xc0012000,0,0},false);
    submit(cp,{0xc0024600,0x115,result,0},false);
    submit_triangle(cp,true,0,target,false);
    submit(cp,{0xc0024600,0x115,result + 8,0},false);
    submit(cp,{0xc0012000,result,(1u << 16) | 0x1000},false);
    submit_triangle(cp,false,0,target,false);
    expect_scan(fixture_surface(target),{0,255,0,255});
    assert(completed_eop);
    std::memcpy(&begin,MEM(result),8);
    std::memcpy(&end,MEM(result+8),8);
    assert(end-begin == 32*32);
    submit(cp,{0xc0012000,0,0},false);
}

// Queries in one submission share its command buffer and still resolve to their own counts.
void batched_occlusion() {
    latte::Processor cp(mapped_memory,[] { return uint64_t(0); },latte::render_draw,latte::invalidate_textures,
                        latte::wait_work,latte::sample_occlusion,latte::submit_work,latte::completed_work,
                        latte::invalidate_texture_cache,latte::queue_occlusion);
    cp.write(0x287A0,255);
    cp.write(0x2823C,UINT32_MAX);
    constexpr uint32_t first = 0x5200, stride = 0x40, queries = 12;
    const auto result = [](uint32_t i) { return first + i * stride; };
    std::vector<uint32_t> commands;
    // The last query wraps no draw.
    for (uint32_t i = 0; i <= queries; ++i) {
        std::fill_n(MEM(result(i))-1,kOcclusionBytes+2,uint8_t(0x6d));
        // Initialize both counters of each backend on alternate queries, including the empty one.
        if (i % 2 == 0)
            for (unsigned offset = 0; offset < kOcclusionBytes; offset += 8)
                commands.insert(commands.end(),{0xc0033d00,result(i)+offset,0,0,0});
        commands.insert(commands.end(),{0xc0024600,0x115,result(i),0});
        if (i < queries) std::ranges::copy(triangle_commands(true,0,target,i + 1),std::back_inserter(commands));
        commands.insert(commands.end(),{0xc0024600,0x115,result(i) + 8,0});
    }
    const auto run = [&](const std::vector<uint32_t> &words) {
        for (unsigned i = 0; i < words.size(); ++i) st32(0x3000 + 4*i, words[i]);
        uint64_t stamp;
        assert(cp.submit({ram + 0x3000, words.size()*4}, 0x20000000, stamp));
        const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(5);
        latte::Result state;
        while ((state = cp.pump(100000)) != latte::Result::Idle) {
            assert(state == latte::Result::Waiting && std::chrono::steady_clock::now() < deadline);
            cp.publish_completed_writes();
        }
    };
    latte::wait_work();
    const uint64_t before = latte::completed_work();
    const auto scopes = render_scopes.load();
    run(commands);
    latte::wait_work();
    // Counter events do not end a pass. The first draw clears the target, so it can have its own scope.
    std::printf("%u occlusion queries in %u scopes\n",queries + 1,render_scopes - scopes);
    assert(render_scopes - scopes <= 2);
    const uint64_t submissions = latte::completed_work() - before;
    std::printf("%u occlusion queries in %llu submissions\n",queries + 1,(unsigned long long)submissions);
    assert(submissions <= 2);
    assert(allocated_occlusion_pools == 1 && occlusion_pools.size() == 1);
    cp.publish_completed_writes();
    for (uint32_t i = 0; i <= queries; ++i) expect_occlusion(result(i),i < queries ? (i + 1) * 32 : 0);

    // Reading a result in the submission that queued it, and HINT_WAIT predication on it, wait for
    // commands that were not submitted yet.
    constexpr uint32_t scratch = 0x8500;
    for (uint32_t i : {0u, 1u, queries}) std::fill_n(MEM(result(i))-1,kOcclusionBytes+2,uint8_t(0x6d));
    commands = {0xc0024600,0x115,result(0),0};
    std::ranges::copy(triangle_commands(true),std::back_inserter(commands));
    commands.insert(commands.end(),{0xc0024600,0x115,result(0) + 8,0,
                                    0xc0024600,0x115,result(queries),0,0xc0024600,0x115,result(queries) + 8,0,
                                    0xc0043b00,1,result(0) + 12,0,scratch / 4,0,
                                    0xc0012000,result(queries),(1u << 16) | 0x100 | 0x1000,
                                    0xc0024600,0x115,result(1),0});
    // The empty query predicates this draw out, so the query around it passes no samples.
    std::ranges::copy(triangle_commands(true),std::back_inserter(commands));
    commands.insert(commands.end(),{0xc0024600,0x115,result(1) + 8,0,0xc0012000,0,0});
    run(commands);
    cp.publish_completed_writes();
    expect_occlusion(result(0),32*32);
    expect_occlusion(result(1),0);
    expect_occlusion(result(queries),0);
    assert(cp.reg(scratch) >> 31);

    // Hold the CP results past a complete ring wrap. The oldest events still need their own counts.
    auto &backend = gx2::renderer();
    auto begin = backend.queue_occlusion(true);
    assert(begin && !begin->work);
    std::vector<gx2::OcclusionSample> events;
    const auto triangle = triangle_commands(true);
    for (unsigned i = 0; i < 2049; ++i) {
        if (i) events.push_back(*backend.queue_occlusion(true));
        run(triangle);
        events.push_back(*backend.queue_occlusion(false));
    }
    latte::wait_work();
    uint64_t total = begin->samples;
    for (size_t i = 0; i < events.size(); ++i) {
        const auto &event = events[i];
        if (!(i & 1)) total += 32*32;
        assert(event.resolve && event.resolve(event.state) == total);
    }
    assert(allocated_occlusion_pools == 1);
}

void pipeline_libraries(latte::Processor &cp) {
    const bool available = display::open_vulkan().device.fast_pipeline_link;
    {
        std::lock_guard lock(pipeline_mutex);
        hold_optimization = available;
    }
    draw(cp,false);
    if (!available) {
        assert(libraries_created == 0 && fast_links == 0 && optimized_pipeline == VK_NULL_HANDLE);
        return;
    }
    assert(libraries_created == 4 && fast_links == 1 && optimized_binds == 0);
    {
        std::unique_lock lock(pipeline_mutex);
        assert(pipeline_ready.wait_for(lock,std::chrono::seconds(15),[] { return entered_optimization; }));
        hold_optimization = false;
    }
    pipeline_ready.notify_all();
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while (!optimized_binds && std::chrono::steady_clock::now() < deadline) draw(cp,false);
    assert(optimized_binds > 0 && libraries_created == 4 && fast_links == 1);
}

void program_retention(latte::Processor &cp) {
    draw(cp,false);
    draw(cp,true);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (4<<3) | (5<<6) | (5<<9));
    submit(cp,{0xC0012D00,3,2},false);
    expect_scan(fixture_surface(target),{0,0,255,255});
    const auto before = base_pipelines_created.load();
    draw(cp,false);
    assert(before == 3 && base_pipelines_created == 4);
}

void pipeline_archive_retry(gx2::vk::Device &device) {
    using namespace gx2::vk;
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    constexpr uint32_t title = 4;
    const auto render = [&](Raster &raster, Recorder &rec, Resources &resources, unsigned channel) {
        gpu_word(ps,0);
        gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (4<<3) | (4<<6) | (5<<9) | (1u<<(3*channel)));
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        std::array<uint8_t,4> expected{0,0,0,255};
        expected[channel] = 255;
        expect_rgba(rec.readback(resources.drawn_color(state.color_buffers[0].surface)),expected);
    };
    // Three recipes exceed the two completed pipelines retained in this fixture.
    const auto boot = [&](std::initializer_list<unsigned> channels, bool fail = false) {
        Recorder rec(device);
        Resources resources(device,rec);
        if (fail) reject_prewarm = true;
        Raster raster(device,rec,resources,5);
        if (fail) {
            const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(15);
            while (!prewarm_failure_released && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            assert(prewarm_failure_released.exchange(false));
        }
        for (auto channel : channels) render(raster,rec,resources,channel);
        return raster.take_counts();
    };
    boot({0,1});
    boot({2});
    const auto seeded = base_pipelines_created.load();
    boot({});
    assert(base_pipelines_created == seeded + 2);
    assert(boot({0}).cached == 1);
    assert(base_pipelines_created == seeded + 2 + 3);
    // A miss outside the saved sequence must also queue the third recipe.
    assert(boot({3}).cached == 0);
    assert(base_pipelines_created == seeded + 2 + 3 + 4);
    // The failed prewarm can also fail a second link sharing its library.
    // A demand build for the last recipe must still prefetch the third one.
    assert(boot({3,2},true).cached == 1);
    {
        Recorder rec(device);
        Resources resources(device,rec);
        Raster raster(device,rec,resources,title);
        render(raster,rec,resources,0);
    }
    Recorder rec(device);
    Resources resources(device,rec);
    {
        std::lock_guard lock(pipeline_mutex);
        entered_pipeline = false;
        hold_pipeline = true;
        reject_prewarm = true;
    }
    setenv("RECOMP_LATTE_SYNC_SHADERS","0",1);
    Raster raster(device,rec,resources,title);
    setenv("RECOMP_LATTE_SYNC_SHADERS","1",1);
    {
        std::unique_lock lock(pipeline_mutex);
        assert(pipeline_ready.wait_for(lock, std::chrono::seconds(15), [] { return entered_pipeline; }));
    }
    // Capture the pending future in a program slot before the compiler fails.
    raster.draw(state,4,3,0,0,0,1);
    {
        std::lock_guard lock(pipeline_mutex);
        hold_pipeline = false;
    }
    pipeline_ready.notify_all();
    raster.flush();
    assert(!prewarm_failure_released);
    const auto before = base_pipelines_created.load();
    for (unsigned channel : {0u,1u,2u,0u}) render(raster,rec,resources,channel);
    assert(prewarm_failure_released);
    assert(base_pipelines_created == before + 4);
}

void pipeline_archive_sharing(gx2::vk::Device &device) {
    using namespace gx2::vk;
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    constexpr uint32_t title = 6, moved_fs = fs+0x100;
    // Another attribute semantic changes the program key but not its stages.
    std::memcpy(ram+moved_fs,ram+fs,regs.fs_size);
    gpu_word(moved_fs+20,(0x1Eu << 22) | 1 << 12 | 4 << 15 | 5 << 18 | 1);
    const auto render = [&](Raster &raster, Recorder &rec, Resources &resources, unsigned channel, bool moved = false) {
        state.fetch_shader = moved ? moved_fs : fs;
        regs.vs[17] = moved;
        ++regs.regs_gen;
        gpu_word(ps,0);
        gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (4<<3) | (4<<6) | (5<<9) | (1u<<(3*channel)));
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        std::array<uint8_t,4> expected{0,0,0,255};
        expected[channel] = 255;
        expect_rgba(rec.readback(resources.drawn_color(state.color_buffers[0].surface)),expected);
    };
    {
        Recorder rec(device);
        Resources resources(device,rec);
        Raster raster(device,rec,resources,title);
        for (unsigned channel : {0u,1u,2u}) render(raster,rec,resources,channel);
    }
    const auto before = base_pipelines_created.load();
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources,title);
    render(raster,rec,resources,0);
    // The third prewarm evicts the requested first recipe from the two retained.
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(15);
    while (base_pipelines_created != before + 3 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(base_pipelines_created == before + 3);
    render(raster,rec,resources,0,true);
    assert(raster.take_counts().cached == 2 && base_pipelines_created == before + 3);
}

void prewarm_priority() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    assert(!device.fast_pipeline_link);
    constexpr uint32_t title = 7;
    PipelineArchive file(device,title);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    auto pixel_shader = [](unsigned channel) {
        gpu_word(ps,0);
        gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (4<<3) | (4<<6) | (5<<9) | (1u<<(3*channel)));
    };
    {
        Recorder rec(device);
        Resources resources(device,rec);
        Raster raster(device,rec,resources,title);
        pixel_shader(0);
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        rec.finish(true);
    }
    const auto seed = file.load().recipes;
    assert(seed.size() == 1 && seed.front().key.state.sample_mask == ~0u);
    // Only the last recipe and the new shader use the default sample mask.
    std::vector<WarmPipelineRecipe> recipes(12,seed.front());
    for (unsigned i = 0; i + 1 < recipes.size(); ++i) recipes[i].key.state.sample_mask = i;
    file.store(recipes);
    for (unsigned channel : {0u,1u}) {
        auto &order = prewarm_order.emplace();
        {
            Recorder rec(device);
            Resources resources(device,rec);
            Raster raster(device,rec,resources,title);
            {
                std::unique_lock lock(pipeline_mutex);
                assert(pipeline_ready.wait_for(lock,std::chrono::seconds(15),[&] {
                    return order.started == order.workers;
                }));
            }
            pixel_shader(channel);
            raster.draw(state,4,3,0,0,0,1);
            {
                std::lock_guard lock(pipeline_mutex);
                order.resume = true;
            }
            pipeline_ready.notify_all();
            raster.flush();
            const auto counts = raster.take_counts();
            assert(counts.cached == 1-channel && counts.stages == channel && counts.deferred == 1);
            std::array<uint8_t,4> expected{0,0,0,255};
            expected[channel] = 255;
            expect_rgba(rec.readback(resources.drawn_color(state.color_buffers[0].surface)),expected);
        }
        assert(order.started == recipes.size()+channel);
        prewarm_order.reset();
    }
}

// Fails one background save of the title's archive. The driver cache is saved after it, which marks its end.
void fail_archive_save(gx2::vk::Device &device, gx2::vk::Raster &raster, uint64_t title) {
    namespace fs = std::filesystem;
    const fs::path directory = fs::path(std::getenv("RECOMP_LATTE_CACHE_DIR"))/"vulkan";
    const auto find = [&](const char *extension) {
        for (const auto &entry : fs::directory_iterator(directory))
            if (entry.path().extension() == extension) return entry.path();
        return fs::path{};
    };
    const std::vector<std::vector<uint32_t>> kernel{{0x07230203,0x00010500,0,1,0}};
    assert(gx2::vk::PipelineArchive(device,title).store({},kernel));
    const auto archive = find(".recipes");
    assert(!archive.empty() && find(".vkcache").empty());
    fs::remove(archive);
    fs::create_directories(archive/"blocked");
    raster.maybe_save_caches();
    const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(15);
    while (find(".vkcache").empty() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    assert(!find(".vkcache").empty());
    fs::remove(archive/"blocked");
    fs::remove(archive);
}

// A capture kernel seen in one run is built at the next start, before any draw asks for it. A failed save
// in between does not lose it.
void prewarm_capture() {
    using namespace gx2::vk;
    constexpr uint32_t output = 0x8000, capture_vs = 0x1900, title = 8;
    auto &device = display::open_vulkan().device;
    gx2::ShaderRegisters regs{};
    auto capture = triangle_state(regs);
    gx2::StreamOut stream{};
    regs.stream_out = &stream;
    stream.rasterize = false;
    capture.vertex_shader = capture_vs;
    regs.vs_size = 24;
    std::memcpy(ram+capture_vs,ram+vs,8);
    gpu_word(capture_vs+8,1u<<15);
    gpu_word(capture_vs+12,(0x20u<<23) | (3<<12) | 1);
    std::memcpy(ram+capture_vs+16,ram+vs+8,8);
    stream.buffers[0] = {output,112,4};
    std::array<uint8_t,112> expected;
    for (bool warm : {false,true}) {
        stream.written[0] = 1;
        std::memset(ram+output,0x55,expected.size());
        const auto before = compute_pipelines_created.load();
        Recorder rec(device);
        Resources resources(device,rec);
        Raster raster(device,rec,resources,title);
        if (warm) {
            const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(15);
            while (compute_pipelines_created == before && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        assert(compute_pipelines_created == before + warm);
        resources.begin_batch();
        resources.guest_changed(output,expected.size(),0,0,true);
        raster.draw(capture,4,3,0,0,0,1);
        raster.flush();
        rec.finish(true);
        assert(compute_pipelines_created == before + 1);
        if (!warm) {
            std::memcpy(expected.data(),ram+output,expected.size());
            fail_archive_save(device,raster,title);
        }
        assert(std::ranges::any_of(expected,[](uint8_t byte) { return byte != 0x55; }));
        assert(!std::memcmp(expected.data(),ram+output,expected.size()));
    }
    assert(PipelineArchive(device,title).load().captures.size() == 1);
}

// Shaders compiled from a title's files are found by its draws. Stopped, damaged and unusable work is safe.
void prepared_shaders() {
    using namespace gx2::vk;
    constexpr uint64_t title = 12;
    constexpr uint32_t capture_vs = 0x1900;
    std::memcpy(ram+capture_vs,ram+vs,8);
    gpu_word(capture_vs+8,1u<<15);
    gpu_word(capture_vs+12,(0x20u<<23) | (3<<12) | 1);
    std::memcpy(ram+capture_vs+16,ram+vs+8,8);
    auto &device = display::open_vulkan().device;
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    // Without an alpha test the exact fragment library is not one of the set's.
    state.alpha_test = true;
    state.alpha_func = 4;
    const auto shader = [&](uint32_t address, uint32_t size, const uint32_t *words, unsigned count) {
        gx2::StoredShader out{std::string(reinterpret_cast<const char *>(ram+address),size),{}};
        std::copy_n(words,count,out.regs.begin());
        return out;
    };
    const auto pixel_shader = [](unsigned channel) {
        gpu_word(ps,0);
        gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (4<<3) | (4<<6) | (5<<9) | (1u<<(3*channel)));
    };
    gx2::ShaderFiles files;
    files.vertex = {shader(vs,regs.vs_size,regs.vs,52),shader(capture_vs,24,regs.vs,52)};
    for (unsigned channel : {0u,1u}) {
        pixel_shader(channel);
        files.pixel.push_back(shader(ps,regs.ps_size,regs.ps,41));
        files.pairs.push_back({0,channel});
    }
    const std::atomic<bool> never{};
    const auto prepare = [&] { return prepare_shaders(device,title,files,2,never,{},[](const auto &) { assert(false); }); };
    // Returns how many stages it had to compile itself.
    const auto draw = [&](unsigned channel) {
        Recorder rec(device);
        Resources resources(device,rec);
        Raster raster(device,rec,resources,title);
        pixel_shader(channel);
        cache_hits = 0;
        device_cache = device.pipeline_cache();
        raster.draw(state,4,3,0,0,0,1);
        raster.flush();
        std::array<uint8_t,4> expected{0,0,0,255};
        expected[channel] = 255;
        expect_rgba(rec.readback(resources.drawn_color(state.color_buffers[0].surface)),expected);
        return raster.take_counts().stages;
    };
    const auto stored = [&] { return PipelineArchive(device,title).load_prepared(); };
    namespace fs = std::filesystem;
    const fs::path directory = fs::path(std::getenv("RECOMP_LATTE_CACHE_DIR"))/"vulkan";
    const auto find = [&](const char *extension) {
        for (const auto &entry : fs::directory_iterator(directory)) if (entry.path().extension() == extension) return entry.path();
        return fs::path{};
    };
    if (!device.fast_pipeline_link) return;
    // This counts what the exact pipelines take from the set.
    hw::EnvGuard generic_env("RECOMP_LATTE_GENERIC_FIRST");
    setenv("RECOMP_LATTE_GENERIC_FIRST","0",1);
    assert(!stored()->size());
    constexpr std::array names{".shaders",".shaderdata"};

    // The driver hangs in the second pair. What was done before is saved, and leave is called.
    {
        std::atomic<bool> cancel{};
        std::atomic<unsigned> compiles{}, left{};
        before_stages = [&](VkPipelineCache, const VkGraphicsPipelineCreateInfo &) {
            if (++compiles != 3) return;
            cancel = true;
            const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(15);
            while (!left && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        };
        const auto result = prepare_shaders(device,title,files,1,cancel,{},[&](const PrepareResult &so_far) {
            assert(so_far.done == 2 && so_far.compiled == 3 && so_far.saved && !so_far.complete);
            assert(stored()->size() == 3 && !stored()->complete());
            for (const char *name : names) fs::copy_file(find(name),directory/(std::string("partial")+name+".copy"));
            ++left;
        });
        before_stages = {};
        assert(left == 1 && result.saved);
        for (const char *name : names) fs::copy_file(directory/(std::string("partial")+name+".copy"),find(name),fs::copy_options::overwrite_existing);
    }
    // An incomplete set serves the pair it has.
    fs::remove(find(".recipes"));
    const auto prepared_stages = draw(0);
    const unsigned hits = cache_hits;
    std::printf("prepared-shaders: %u driver cache hits\n",hits);
    assert(hits == 1 || device.properties.vendorID != 0x1002);
    fs::remove(find(".recipes"));
    assert(draw(1) == prepared_stages + 1 && !cache_hits);
    fs::remove(find(".recipes"));

    // The rest is one pixel shader.
    auto result = prepare();
    assert(result.complete && result.saved && result.compiled == 1 && !result.failed && stored()->size() == 4 && stored()->complete());
    // The next start builds the stream-out kernel before a draw asks for it.
    assert(PipelineArchive(device,title).load().captures.size() == 1);
    // Random bytecode and register words must fail or compile, and leave the rest usable.
    std::mt19937 random(1);
    for (uint32_t i = 2; i <= 200; ++i) {
        for (auto *list : {&files.vertex,&files.pixel}) {
            auto bad = list->front();
            bad.code.resize(8*(1 + random()%16));
            for (auto &byte : bad.code) if (random()%3) byte = char(random());
            for (auto &word : bad.regs) if (random()%4 == 0) word = random();
            list->push_back(std::move(bad));
        }
        files.pairs.push_back({i,0});
        files.pairs.push_back({0,i});
    }
    result = prepare();
    assert(result.complete && result.saved && result.done == result.total && result.failed);
    std::printf("prepared-shaders: %llu of %llu failed\n",(unsigned long long)result.failed,(unsigned long long)result.total);
    assert(prepare().compiled == 0 && stored()->size() >= 4);

    fs::remove(find(".recipes"));
    assert(draw(1) == prepared_stages && cache_hits == hits);
    // The pipelines of the archive use the set as well, so a later start is not slower than without one.
    cache_hits = 0;
    {
        Recorder rec(device);
        Resources resources(device,rec);
        Raster raster(device,rec,resources,title);
        const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(15);
        while (cache_hits < hits && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        assert(cache_hits == hits);
    }
    fs::remove(find(".recipes"));

    const auto index = find(".shaders"), data = find(".shaderdata");
    for (const char *name : names) fs::copy_file(find(name),directory/(std::string("whole")+name+".copy"));
    const auto restore = [&] {
        fs::copy_file(directory/"whole.shaders.copy",index,fs::copy_options::overwrite_existing);
        fs::copy_file(directory/"whole.shaderdata.copy",data,fs::copy_options::overwrite_existing);
    };
    // A damaged index is an empty set.
    const auto count = stored()->size();
    const auto size = fs::file_size(index);
    for (const auto cut : {uintmax_t(0),uintmax_t(20),size/2,size-4,size+4}) {
        fs::resize_file(index,cut);
        assert(!stored()->size());
        restore();
    }
    for (uintmax_t at = 0; at < size; at += at < 200 ? 4 : 97) {
        flip_byte(index,at);
        assert(!stored()->size());
        restore();
    }
    // So is a stage whose place in the data makes no sense, but the others stay.
    {
        PreparedIndex entries(index);
        size_t i = 0;
        while (entries.stage(i).state != PreparedShaders::State::Ready) ++i;
        const auto good = entries.stage(i);
        for (auto part : {&PreparedShaders::Stage::spirv,&PreparedShaders::Stage::driver})
            for (const auto &[field,value] : {std::pair{&PreparedShaders::Part::offset,2u},{&PreparedShaders::Part::offset,0xfffffffcu},
                                              {&PreparedShaders::Part::packed,0u},{&PreparedShaders::Part::packed,good.spirv.packed+1},
                                              {&PreparedShaders::Part::packed,0xfffffffcu},{&PreparedShaders::Part::size,0u},
                                              {&PreparedShaders::Part::size,0xfffffffcu}}) {
                auto bad = good;
                bad.*part.*field = value;
                entries.write(i,bad);
                assert(stored()->size() == count-1);
            }
        // Enough packed data for what the index asks to unpack.
        fs::resize_file(data,8u << 20);
        for (const auto &[part,limit] : {std::pair{&PreparedShaders::Stage::spirv,uint32_t(max_prepared_words*4)},
                                         {&PreparedShaders::Stage::driver,uint32_t(max_prepared_driver)}})
            for (const uint32_t size : {limit,limit+4,0xfffffffcu}) {
                auto large = good;
                large.*part = {{},0,std::min(size,4194304u),size};
                entries.write(i,large);
                assert(stored()->size() == count - (size != limit));
            }
        entries.write(i,good);
        assert(stored()->size() == count);
        restore();
    }
    // Damaged data costs the stages it held, and the next preparation makes them again. A title reads nothing
    // but the index when it starts.
    const auto data_size = fs::file_size(data);
    const auto readable = [&] {
        auto set = stored();
        assert(set->size() == count);
        size_t good = 0;
        const PreparedIndex entries(index);
        for (size_t i = 0; i < entries.size(); ++i) good += !set->spirv(entries.digest(i)).empty() && !set->driver(entries.digest(i)).empty();
        assert(set->size() == good);
        return good;
    };
    assert(readable() == count);
    for (const auto at : {uintmax_t(0),uintmax_t(100),data_size/3,data_size/2,data_size-5}) {
        flip_byte(data,at);
        assert(readable() == count-1);
        result = prepare();
        assert(result.compiled == 1 && result.complete && readable() == count);
        restore();
    }
    fs::resize_file(data,data_size/2);
    const auto left = stored()->size();
    assert(left && left < count);
    assert(prepare().compiled == count-left && readable() == count);
    restore();
    fs::resize_file(data,0);
    assert(!stored()->size());
    draw(1);
    assert(!cache_hits);
    fs::remove(find(".recipes"));
    fs::remove(data);
    assert(!stored()->size());
    restore();
    // Data that no index covers, as an ended process leaves it, is overwritten.
    fs::resize_file(data,data_size+1000);
    flip_byte(data,data_size+10);
    assert(prepare().compiled == 0 && readable() == count);
    // One process writes at a time, and a title can read meanwhile.
    {
        auto writer = stored();
        writer->open_for_writing();
        assert(readable() == count);
        bool refused = false;
        try { prepare(); } catch (const std::runtime_error &) { refused = true; }
        assert(refused);
        const StageDigest digest{1};
        const std::array<uint32_t,5> spirv{0x07230203};
        const std::array<std::byte,3> driver{std::byte(1),std::byte(2),std::byte(3)};
        assert(writer->add(digest,spirv,driver) && readable() == count);
        writer->skip({2},PreparedShaders::State::TooLarge);
        // The data reaches the disk before the index that names it. When that fails, the old index stays.
        unsigned syncs = 0;
        bool synced = false;
        before_sync = [&] {
            ++syncs;
            assert(stored()->state(digest) == PreparedShaders::State::Missing);
            return synced;
        };
        assert(!writer->save(true) && syncs == 1 && stored()->state(digest) == PreparedShaders::State::Missing);
        synced = true;
        assert(writer->save(true) && syncs == 2);
        before_sync = {};
        auto reader = stored();
        assert(reader->driver(digest) == std::vector(driver.begin(),driver.end()));
        assert(reader->size() == count+1 && reader->complete() && reader->spirv(digest) == std::vector(spirv.begin(),spirv.end()));
        assert(reader->state({2}) == PreparedShaders::State::TooLarge && reader->spirv({2}).empty());
        assert(reader->state({3}) == PreparedShaders::State::Missing);
    }
    // An index does not accept another stage's data in the place of its own.
    {
        const fs::path other = directory/"other.recipes", other_index = directory/"other.shaders", kept = directory/"kept.copy";
        for (uint32_t version : {1u,2u}) {
            PreparedShaders set(other);
            set.open_for_writing();
            assert(!set.size() && set.add({version},std::array<uint32_t,5>{0x07230203,version},std::array<std::byte,1>{}) && set.save(true));
            if (version == 1) fs::rename(other_index,kept);
        }
        PreparedShaders set(other);
        assert(!set.spirv({2}).empty());
        fs::rename(kept,other_index);
        PreparedShaders mixed(other);
        assert(mixed.size() == 1 && mixed.spirv({1}).empty() && !mixed.size());
    }
    // A set at a limit starts over if the last preparation left its stages unused, and otherwise stays.
    {
        const fs::path archive = directory/"full.recipes", full_data = directory/"full.shaderdata", full_index = directory/"full.shaders";
        const std::array<uint32_t,5> spirv{0x07230203};
        const std::array<std::byte,1> driver{};
        constexpr uint32_t count = 16;
        const auto open = [&](PreparedLimits limits) {
            auto set = std::make_unique<PreparedShaders>(archive,limits);
            set->open_for_writing();
            return set;
        };
        const auto fill = [&](PreparedLimits limits, uint32_t stages) {
            fs::remove(full_index);
            const auto set = open(limits);
            for (uint32_t i = 0; i < stages; ++i) assert(set->add({i},spirv,driver));
            assert(set->save(true));
        };
        fill({},count);
        const PreparedLimits by_stages{.stages = count}, by_bytes{.bytes = fs::file_size(full_data)};
        for (const auto &limits : {by_stages,by_bytes}) {
            fill(limits,count);
            for (int run = 0; run < 3; ++run) {
                const auto set = open(limits);
                assert(set->size() == count);
                for (uint32_t i = 0; i + 1 < count; ++i) assert(set->intact({i}));
                assert(!set->add({count},spirv,driver) && set->save(true));
            }
            // Exactly full, with nothing refused. An unfinished preparation says nothing about what is unused.
            assert(open(limits)->save(false));
            assert(open(limits)->size() == count);
            assert(open(limits)->save(true));
            assert(PreparedShaders(archive,limits).size() == count && !open(limits)->size());
            assert(!PreparedShaders(archive,limits).size());
        }
        // The same when a note takes the last place.
        fill(by_stages,count-1);
        {
            const auto set = open(by_stages);
            set->skip({count},PreparedShaders::State::Failed);
            assert(set->save(true));
        }
        assert(!open(by_stages)->size());
        // A note cannot take the last place from a stage that is being written.
        fill(by_stages,count-1);
        {
            const auto set = open(by_stages);
            std::future<void> note;
            before_write = [&] {
                note = std::async(std::launch::async,[&] { set->skip({count+1},PreparedShaders::State::Failed); });
                note.wait_for(std::chrono::milliseconds(200));
            };
            assert(set->add({count},spirv,driver) && !before_write);
            note.get();
            assert(set->save(true));
        }
        const PreparedShaders last(archive,by_stages);
        assert(last.size() == count && last.state({count+1}) == PreparedShaders::State::Missing);
    }
    // Preparations of a full set still look at all it holds, so they do not take its stages for unused ones. The new
    // stage comes first, as one does that compiled too slowly for a place in the set.
    {
        const auto prepare_full = [&](uint64_t full_title, const gx2::ShaderFiles &before, const gx2::ShaderFiles &after, size_t count, size_t ready) {
            const PreparedLimits limits{.stages = count};
            const auto run = [&](const gx2::ShaderFiles &files) {
                return prepare_shaders(device,full_title,files,1,never,{},[](const auto &) { assert(false); },limits);
            };
            auto made = run(before);
            assert(made.complete && made.saved && !made.full && made.compiled == ready);
            before_stages = {};
            for (int again = 0; again < 3; ++again) {
                made = run(after);
                std::fprintf(stderr,"prepared-shaders: full set, run %d: %llu new stages, %llu of %llu done\n",again,
                            (unsigned long long)made.compiled,(unsigned long long)made.done,(unsigned long long)made.total);
                assert(!made.compiled && PipelineArchive(device,full_title).load_prepared(limits)->size() == ready);
            }
            assert(made.full && made.complete && made.saved && made.done == made.total);
        };
        gx2::ShaderFiles before, after;
        for (uint32_t i = 0; i <= 16; ++i) {
            gpu_word(capture_vs+8,1u<<15 | i);
            gpu_word(capture_vs+12,(0x20u<<23) | (3<<12) | 0xfff);
            after.vertex.push_back(shader(capture_vs,24,regs.vs,52));
            if (i) before.vertex.push_back(after.vertex.back());
        }
        prepare_full(15,before,after,16,16);
        // A pair's pixel shader when its vertex shader has no place, and a stage that failed.
        auto other = files.vertex[0];
        uint32_t word;
        std::memcpy(&word,other.code.data()+12,4);
        word = (word & ~0xfffu) | 5<<9 | 2<<6 | 1<<3;
        std::memcpy(other.code.data()+12,&word,4);
        const std::vector pixel(files.pixel.begin(),files.pixel.begin()+2);
        before = {.vertex = {files.vertex[0]},.pixel = pixel,.pairs = {{0,0},{0,1}}};
        after = {.vertex = {files.vertex[0],other},.pixel = pixel,.pairs = {{1,0},{0,1}}};
        unsigned compiles = 0;
        before_stages = [&](VkPipelineCache, const VkGraphicsPipelineCreateInfo &) {
            if (++compiles == 3) throw std::runtime_error("the driver failed");
        };
        prepare_full(16,before,after,3,2);
    }
    // The archive takes 256 capture kernels, and no more are kept for it.
    {
        gx2::ShaderFiles captures;
        const uint32_t kernels = PipelineArchive::capture_limit + 1;
        for (uint32_t i = 0; i < kernels; ++i) {
            // The export writes i words further into the stream.
            gpu_word(capture_vs+8,1u<<15 | i);
            gpu_word(capture_vs+12,(0x20u<<23) | (3<<12) | 0xfff);
            captures.vertex.push_back(shader(capture_vs,24,regs.vs,52));
        }
        constexpr uint64_t other_title = 14;
        for (bool again : {false,true}) {
            const auto made = prepare_shaders(device,other_title,captures,4,never,{},[](const auto &) { assert(false); });
            assert(made.complete && made.saved && made.compiled == (again ? 0 : kernels));
            assert(made.kernels == (again ? 0 : PipelineArchive::capture_limit));
        }
        assert(PipelineArchive(device,other_title).load().captures.size() == PipelineArchive::capture_limit);
    }
    device_cache = {};
}

void startup_precompile(latte::Processor &cp, bool warm) {
    static const RecompBundle bundle{};
    current_process().bundle = &bundle;
    auto &renderer = gx2::renderer();
    auto &device = display::open_vulkan().device;
    // Check the production request launched a load even on a cold or corrupt
    // cache, then exercise raster consumption with a second copy.
    auto hit = gx2::vk::PipelineArchive(device,0).take_prefetched(device);
    assert(hit && hit->recipes.empty() == !warm);
    gx2::vk::PipelineArchive::prefetch(device,0);
    const bool gpl = device.fast_pipeline_link;
    renderer.prepare_startup();
    assert(!gx2::vk::PipelineArchive(device,0).take_prefetched(device));
    check_pipeline_archive(device);
    if (warm) {
        const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while ((!base_pipelines_created || (gpl && !optimized_pipeline)) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        assert(base_pipelines_created == 1);
    }
    draw(cp,false);
    const char *emitter = std::getenv("RECOMP_SHADER_EMITTER");
    const bool shaderc = emitter && std::string_view(emitter) == "shaderc";
    assert(base_pipelines_created == 1 && fixture_stage_compiles == (!warm && shaderc ? 2 : 0));
    if (warm) {
        pipeline_archive_retry(device);
        pipeline_archive_sharing(device);
    }
    // Teardown also joins a load that no renderer consumes.
    gx2::vk::PipelineArchive::prefetch(device,3);
}

void occlusion_reset(latte::Processor &cp) {
    auto &backend = gx2::renderer();
    assert(backend.sample_occlusion(true) == 0);
    submit_triangle(cp,true,0,target,false);
    backend.submit_work(true);
    assert(allocated_occlusion_pools == 1);
    backend.reset_occlusion();
    for (unsigned i = 0; i < 5; ++i) {
        submit_triangle(cp,false,0,target,false);
        backend.submit_work(true);
    }
    assert(allocated_occlusion_pools == 1 && occlusion_pools.empty());
    assert(backend.sample_occlusion(false) == 0);
}

void occlusion_unavailable(latte::Processor &cp) {
    constexpr uint32_t result = 0x5200;
    std::fill_n(MEM(result),16,uint8_t(0x6d));
    constexpr std::array packet{0xc0024600u,0x115u,result,0u};
    for (size_t i = 0; i < packet.size(); ++i) st32(0x3000+i*4,packet[i]);
    uint64_t stamp;
    assert(cp.submit({MEM(0x3000),sizeof packet},0x20000000,stamp));
    imprecise_occlusion = true;
    const auto state = cp.pump(200);
    if (state == latte::Result::Idle) {
        ++frame;
        submit_triangle(cp,true,0,target,false);
        submit(cp,{0xc0024600,0x115,result+8,0},false);
        uint64_t begin, end;
        std::memcpy(&begin,MEM(result),8);
        std::memcpy(&end,MEM(result+8),8);
        std::fprintf(stderr,"imprecise provider reported %llu passing samples\n",(unsigned long long)(end-begin));
        assert(end-begin == 1);
    }
    imprecise_occlusion = false;
    assert(state == latte::Result::Fault && !strcmp(cp.error,"precise occlusion unavailable"));
    assert(ld64(result) == 0x6d6d6d6d6d6d6d6dull && allocated_occlusion_pools == 0);
}

void shader_failure(latte::Processor &cp) {
    draw(cp,false);
    auto front = display::flip(tls_process).images[display::kTv];
    submit_triangle(cp,true,0,target,false);
    gx2::renderer().read_image(front); // Finish compiling green before arming the hook.
    draw(cp,false);
    constexpr uint32_t export_done = (0x28u<<23) | (1u<<21);
    auto draw_export = [&](unsigned swizzle) {
        gpu_word(ps+4,export_done | swizzle);
        submit(cp,{0x28808/4,0x00cc0100,0x28780/4,13 | (1<<8),
                   0x28418/4,std::bit_cast<uint32_t>(0.25f),0xC0012D00,3,2},false);
    };
    constexpr unsigned green = 4 | (5<<3) | (4<<6) | (5<<9);
    draw_export(green);
    reject_fragment = true;
    draw_export(5 | (5<<3) | (5<<6) | (5<<9));
    draw_export(green);
    expect_scan(fixture_surface(target),{255,128,0,255});
    const auto &features = latte::feature_stats().features;
    assert(std::any_of(features.begin(),features.end(),[](const auto &entry) {
        return entry.first.first.find("raster_fixture_rejected_ps") != std::string::npos && entry.second == 1;
    }));
}

void ordered_crops(latte::Processor &cp) {
    draw(cp,false);
    const auto before = render_scopes.load();
    submit_triangle(cp,false,0,target,false);
    sample_texel(cp,target,0x18000,32,0x1a,false,24);
    submit_triangle(cp,true,0,target,false);
    sample_texel(cp,target,0x1c000,32,0x1a,false,24);
    assert(render_scopes == before);
    expect_scan(fixture_surface(0x18000),{255,0,0,255});
    expect_scan(fixture_surface(0x1c000),{0,255,0,255});
}

void interrupted_flush(latte::Processor &cp) {
    draw(cp,false);
    // Two distinct attachment groups. The first adds one quarter green to red.
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    submit(cp,{0x28808/4,0x00cc0100,0x28780/4,13 | (1<<8),
               0x28418/4,std::bit_cast<uint32_t>(0.25f),0xC0012D00,3,2},false);
    submit_triangle(cp,false,0,0x18000,false);
    fail_scope = 2;
    bool propagated = false;
    try {
        // A direct sample can stay queued. Feedback needs a snapshot of all prior writes.
        const auto before = render_scopes.load();
        sample_texel(cp,target,0x1c000);
        assert(render_scopes == before);
        sample_texel(cp,target,target);
    } catch (const std::logic_error &e) {
        propagated = std::string_view(e.what()).find("fixture failure issuing queued scope") != std::string_view::npos;
    }
    assert(propagated);
    expect_scan(fixture_surface(target),{255,64,0,255});
}

void copy_pixels_batch() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    auto image = [&] { return std::make_shared<Image>(device,VkExtent2D{32,32}); };
    auto red = image(), green = image(), a = image(), b = image();
    rec.clear(red,{1,0,0,1});
    rec.clear(green,{0,1,0,1});
    const auto writes = a->writes[0];
    const Resources::PixelCopy copies[] = {{red,a},{green,b},{a,green},{b,red}};
    resources.copy_pixels_batch(copies);
    assert(a->writes[0] == writes+1);
    expect_rgba(rec.readback(a),{255,0,0,255});
    expect_rgba(rec.readback(b),{0,255,0,255});
    expect_rgba(rec.readback(green),{255,0,0,255});
    expect_rgba(rec.readback(red),{0,255,0,255});
}

void tight_feedback_snapshot() {
    using namespace gx2::vk;
    const auto previous = renderer_mode();
    set_renderer_mode(RendererMode::Performance);
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    auto image = std::make_shared<Image>(device,VkExtent2D{32,32});
    TextureView source{image,{}, {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    gx2::Texture tex{};
    tex.surface = fixture_surface(target);
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    const VkRect2D region{{-2,7},{12,30}};
    rec.clear(image,{1,0,0,1});
    auto first = resources.snapshot(source,tex,region).image;
    expect_rgba(rec.readback(first),{255,0,0,255});
    rec.clear(image,{0,1,0,1});
    auto next = resources.snapshot(source,tex,region).image;
    assert(next == first);
    const auto pixels = rec.readback(next);
    assert(pixels.size() == 32*32*4);
    for (size_t i=0; i<32*32; ++i) {
        const bool updated = !tight_feedback_snapshots() || (i%32 < 10 && i/32 >= 7);
        assert(pixels[4*i] == (updated ? 0 : 255) && pixels[4*i+1] == (updated ? 255 : 0));
        assert(pixels[4*i+2] == 0 && pixels[4*i+3] == 255);
    }
    expect_rgba(rec.readback(resources.snapshot(source,tex).image),{0,255,0,255});
    set_renderer_mode(previous);
}

void scaled_recording() {
    using namespace gx2::vk;
    if (std::getenv("RECOMP_LATTE_RENDER_SCALE")) return;
    set_render_scale(2);
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources cache(dev,rec);
    Raster raster(dev,rec,cache);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    const auto &s = state.color_buffers[0].surface;
    auto native = cache.color(s).image;
    rec.clear(native,{1,0,0,1});
    cache.written(s);
    gx2::Texture tex{};
    tex.surface = s;
    tex.view_num_mips = tex.view_num_slices = 1;
    tex.component_map = 0x00010203;
    auto snapshot = [&] { return cache.snapshot(cache.sample(tex),tex).image; };
    snapshot();
    rec.submit();

    auto fail = [&] {
        fail_staging = true;
        try { rec.reserve_stage(2u<<20); assert(false); }
        catch (const Error &err) { assert(err.result == VK_ERROR_OUT_OF_DEVICE_MEMORY); }
    };
    raster.draw(state,4,3,0,0,0,1);
    raster.flush();
    assert(native->scaled && native->scaled->pending);
    snapshot();
    fail();
    expect_rgba(rec.readback(native),{255,0,0,255});

    static std::vector<float> slopes;
    auto bias = std::exchange(dev.cmd_set_depth_bias2, +[](VkCommandBuffer cmd, const VkDepthBiasInfoEXT *info) {
        slopes.push_back(info->depthBiasSlopeFactor);
        vkCmdSetDepthBias(cmd,0,0,info->depthBiasSlopeFactor);
    });
    state.polygon_offset_front = state.polygon_offset_back = true;
    state.polygon_offset_exponent = -16;
    state.polygon_offset[0] = 1;
    state.polygon_offset[2] = 3;
    raster.draw(state,4,3,0,0,0,1);
    raster.flush();
    dev.cmd_set_depth_bias2 = bias;
    assert((slopes == std::vector<float>{2,6}));
    rec.submit();
    retire_scaled(rec,native,1);
    fail();
    expect_rgba(rec.readback(native),{0,255,0,255});
    expect_rgba(rec.readback(snapshot()),{0,255,0,255});
    set_render_scale(1);
}

void discarded_recording() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources cache(dev,rec);
    Raster raster(dev,rec,cache);
    auto s = fixture_surface(target);
    auto committed = cache.color(s);
    rec.clear(committed.image,{1,0,0,1});
    cache.written(s);
    expect_rgba(rec.readback(committed.image),{255,0,0,255});
    gx2::Texture t{};
    t.surface = fixture_surface(0x8000);
    t.view_num_mips = t.view_num_slices = 1;
    std::fill_n(MEM(t.surface.image),uint32_t(t.surface.image_size),uint8_t(83));
    auto first = cache.sample(t);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    raster.draw(state,4,3,0,0,0,1);
    fail_staging = true;
    try { rec.reserve_stage(2u<<20); assert(false); }
    catch (const Error &err) { assert(err.result == VK_ERROR_OUT_OF_DEVICE_MEMORY); }
    auto before = render_scopes.load();
    raster.flush();
    assert(render_scopes.load() == before);
    assert(cache.drawn_color(s) == committed.image);
    auto retry = cache.sample(t);
    assert(retry.image != first.image);
    expect_rgba(rec.readback(retry.image),{83,83,83,83});
    expect_rgba(rec.readback(committed.image),{255,0,0,255});
    raster.draw(state,4,3,0,0,0,1);
    raster.flush();
    expect_rgba(rec.readback(committed.image),{0,255,0,255});

    auto depth = fixture_surface(0x1e000,0x0e);
    auto color = fixture_surface(depth.image);
    cache.depth(depth);
    cache.written(depth,0,0,true);
    std::fill_n(MEM(depth.image),uint32_t(depth.image_size),uint8_t(61));
    cache.depth_words_written(depth,0x3d3d3d3d);
    fail_staging = true;
    try { rec.reserve_stage(2u<<20); assert(false); }
    catch (const Error &err) { assert(err.result == VK_ERROR_OUT_OF_DEVICE_MEMORY); }
    expect_rgba(rec.readback(cache.color(color).image),{61,61,61,61});
}

// A discarded draw gives back the bytes it took from an older target.
void discarded_ownership() {
    using namespace gx2::vk;
    auto &dev = display::open_vulkan().device;
    Recorder rec(dev);
    Resources cache(dev,rec);
    const auto old = fixture_surface(0x20000), newer = fixture_surface(old.image+256);
    const uint32_t end = newer.image+uint32_t(newer.image_size);
    std::memset(MEM(old.image),0x5c,end-old.image);
    auto draw = [&](const gx2::Surface &s, const std::array<float,4> &rgba) {
        rec.clear(cache.color(s).image,rgba);
        cache.written(s);
    };
    draw(old,{1,0,0,1});
    rec.finish(true);
    draw(newer,{0,1,0,1});
    rec.finish(true);
    draw(old,{0,0,1,1});
    fail_staging = true;
    try { rec.reserve_stage(2u<<20); assert(false); }
    catch (const Error &err) { assert(err.result == VK_ERROR_OUT_OF_DEVICE_MEMORY); }
    cache.store_surface(old);
    assert(MEM(old.image)[0] == 255 && MEM(old.image)[2] == 0);
    assert(std::all_of(MEM(newer.image),MEM(end),[](uint8_t v) { return v == 0x5c; }));
    cache.store_surface(newer);
    assert(MEM(newer.image)[0] == 0 && MEM(newer.image)[1] == 255);
}

// A discarded redraw of a cube face gives the face back to the CPU, which wrote it before the draw.
void discarded_face_redraw() {
    auto &device = display::open_vulkan().device;
    for (const uint32_t size : {32u,16u})
        for (const bool tracked : {true,false})
            for (const bool submissions : {false,true}) {
                FaceCube cube(device,tracked,size);
                for (uint32_t face = 0; face < 6; ++face) cube.draw(0,face,uint8_t(10+face));
                cube.recorder.finish(true);
                cube.submissions = submissions;
                cube.cpu_write(1,77);
                cube.draw(0,1,50);
                fail_staging = true;
                try { cube.recorder.reserve_stage(2u<<20); assert(false); }
                catch (const gx2::vk::Error &err) { assert(err.result == VK_ERROR_OUT_OF_DEVICE_MEMORY); }
                cube.want[0][1] = 77;
                cube.sample();
                const auto guest = MEM(cube.face_span(1).addr);
                assert(std::all_of(guest,guest+cube.face_span(1).size,[](uint8_t v) { return v == 77; }));
            }
}
#endif

void consecutive_draws(latte::Processor &cp) {
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto before = render_scopes.load();
    const auto previous_viewports = viewports.load();
#endif
    submit_triangle(cp,false,0,target,false);
    gpu_word(ps+4,(0x28u << 23) | (1u << 21) | 4 | (5 << 3) | (4 << 6) | (5 << 9));
    submit(cp,{0x28240/4,16,0xC0012D00,3,2});
    auto bytes = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(bytes.size() == 32*32*4);
    for (unsigned i=0; i<32*32; ++i) {
        const bool green = i % 32 >= 16;
        assert(bytes[4*i] == (green ? 0 : 255) && bytes[4*i+1] == (green ? 255 : 0));
    }
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(render_scopes.load() == before + 1);
    assert(viewports.load() == previous_viewports + 1);
#endif
    cp.write(0x28240,0);
}

#ifdef GX2_TEST_WRAP_PIPELINE
// Strip and list draws of one program share a pipeline, and the logic op of a depth-only draw
// does not matter (it is also unsupported with RECOMP_VK_DISABLE_OPTIONAL=1).
void canonical_pipeline_key(latte::Processor &cp, bool async) {
    submit_triangle(cp,false,0,target,false);
    gx2::renderer().submit_work(true);
    auto before_pipelines = base_pipelines_created.load(), before_scopes = render_scopes.load();
    submit(cp,{0x8958/4,6,0xC0012D00,3,2},false);
    gx2::renderer().submit_work(true);
    assert(render_scopes == before_scopes + 1);
    // Background builds from earlier draws can land in the window.
    assert(async || base_pipelines_created == before_pipelines);
    // Blend registers of a slot with blending disabled do not change the pipeline either.
    before_scopes = render_scopes.load();
    submit(cp,{0x8958/4,4,0x28780/4,0x00030503,0xC0012D00,3,2},false);
    gx2::renderer().submit_work(true);
    assert(render_scopes == before_scopes + 1);
    assert(async || base_pipelines_created == before_pipelines);
    submit(cp,{0x28780/4,0},false);

    // EDS3 dynamic states (blend enable/equation, write mask, depth clamp, provoking vertex)
    // must render exact pixels and create zero additional pipelines when EDS3 is enabled.
    const auto &dev = display::open_vulkan().device;
    const bool all_eds3 = dev.eds3_blend && dev.eds3_depth_clamp && dev.eds3_provoking_vertex && dev.eds3_logic_op;
    // Use a single constant white pixel shader across all dynamic-state transitions.
    gpu_word(ps+4,(0x28u << 23) | (1u << 21) | 5 | (5 << 3) | (5 << 6) | (5 << 9));
    // Clear target to (0,0,0,0) with ZERO + ZERO blend.
    submit(cp,{0x8958/4,4,0x28238/4,15,0x28808/4,0x00cc0100,0x28780/4,0,0xC0012D00,3,2},false);
    gx2::renderer().submit_work(true);
    before_pipelines = base_pipelines_created.load();
    // Disable blend, write only R (mask=1) -> expect (255,0,0,0).
    submit(cp,{0x28808/4,0x00cc0000,0x28238/4,1,0xC0012D00,3,2});
    auto r_only = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(r_only[0] == 255 && r_only[1] == 0 && r_only[2] == 0 && r_only[3] == 0);
    // Enable CONSTANT_COLOR(13) + ONE(1) blend with (0, 1, 0.5, 1) -> expect (255,255,128,255).
    submit(cp,{0x28238/4,15,0x28808/4,0x00cc0100,0x28780/4,13u | (1u << 8),
               0x28414/4,0,0x28418/4,std::bit_cast<uint32_t>(1.f),
               0x2841C/4,std::bit_cast<uint32_t>(0.5f),0x28420/4,std::bit_cast<uint32_t>(1.f),
               0xC0012D00,3,2});
    auto blended = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(blended[0] == 255 && blended[1] == 255 && (blended[2] == 127 || blended[2] == 128) && blended[3] == 255);
    // Disable blend, write only B (mask=4) -> expect (255,255,255,255).
    submit(cp,{0x28808/4,0x00cc0000,0x28780/4,0,0x28238/4,4,0xC0012D00,3,2});
    auto masked = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(masked[0] == 255 && masked[1] == 255 && masked[2] == 255 && masked[3] == 255);
    if (dev.enabled.logicOp) {
        // GX2 ROP3 0x66 is XOR. White XOR white must clear the destination.
        submit(cp,{0x28808/4,0x00660000,0x28238/4,15,0xC0012D00,3,2});
        auto logic_xor = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(logic_xor[0] == 0 && logic_xor[1] == 0 && logic_xor[2] == 0 && logic_xor[3] == 0);
        submit(cp,{0x28808/4,0x00cc0000,0xC0012D00,3,2});
    }
    // Toggle depth clamp (clip_disabled) and provoking vertex last -> expect (255,255,255,255).
    submit(cp,{0x28238/4,15,0x28810/4,1u<<16,0x28814/4,1u<<19,0xC0012D00,3,2});
    auto clamped = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(clamped[0] == 255 && clamped[1] == 255 && clamped[2] == 255 && clamped[3] == 255);
    if (!async && all_eds3) assert(base_pipelines_created == before_pipelines);
    submit(cp,{0x28810/4,0,0x28814/4,0,0x28414/4,0,0x28418/4,0,0x2841C/4,0,0x28420/4,0},false);
    gpu_word(ps+4,(0x28u << 23) | (1u << 21) | 5 | (4 << 3) | (4 << 6) | (5 << 9));

    constexpr uint32_t depth = 0x14000;
    before_scopes = render_scopes.load();
    submit(cp,{0x8958/4,4,0x28238/4,0,0x28808/4,0x00880000,0x28000/4,(15 << 10) | 3,0x2800C/4,depth >> 8,
               0x28010/4,3,0x28800/4,0x76,0xC0012D00,3,2},false);
    gx2::renderer().submit_work(true);
    assert(render_scopes == before_scopes + 1);
    submit(cp,{0x28238/4,15,0x28808/4,0x00cc0000,0x28800/4,0,0x2800C/4,0,0x28010/4,0},false);
}

// A NaN viewport offset drops the draw before vkCmdSetViewport, and a NaN depth range is replaced.
void non_finite_viewport(latte::Processor &cp) {
    constexpr uint32_t nan = 0x7fc00000;
    submit_triangle(cp,false,0,target,false);
    gx2::renderer().submit_work(true);
    const auto before = viewports.load();
    submit(cp,{0x28440/4,nan,0xC0012D00,3,2},false);
    gx2::renderer().submit_work(true);
    assert(viewports == before);
    // The draw still runs and both depth bounds fall back to 0.
    submit(cp,{0x28440/4,std::bit_cast<uint32_t>(16.f),0x28818/4,0x3F,0x2844C/4,nan,0xC0012D00,3,2},false);
    gx2::renderer().submit_work(true);
    assert(viewports == before + 1);
    assert(last_min_depth == 0.f && last_max_depth == 0.f);
    submit(cp,{0x28818/4,0x0F},false);
}

// PA_CL_CLIP_CNTL Z clip disables keep XY clipping, user clip planes clip, and each PA_CL_VTE_CNTL
// enable bit acts alone.
void clip_control(latte::Processor &cp) {
    using gx2::vk::hidden_by_environment;
    constexpr uint32_t export_done = (0x28u << 23) | (1u << 21), resource = 0x38000 + 320 * 28, cb = 0x8000;
    const auto f = [](float v) { return std::bit_cast<uint32_t>(v); };
    const auto &device = display::open_vulkan().device;
    if (hidden_by_environment("depthClipEnable")) assert(!device.depth_clip_enable);
    if (hidden_by_environment("shaderClipDistance")) assert(!device.enabled.shaderClipDistance);
    if (hidden_by_environment("depthClamp")) assert(!device.enabled.depthClamp);
    std::fprintf(stderr,"clip_control: depth_clip_enable=%d dynamic_clamp=%d depth_clamp=%d clip_distance=%d\n",
                 device.depth_clip_enable,device.eds3_depth_clamp,device.enabled.depthClamp != VK_FALSE,
                 device.enabled.shaderClipDistance != VK_FALSE);
    submit_triangle(cp,false,0,target,false);
    // Fetch XYZW and export all four components, so the vertices choose clip-space z and w.
    gpu_word(vs + 12,export_done | (1 << 3) | (2 << 6) | (3 << 9));
    gpu_word(fs + 20,(0x23u << 22) | (1 << 12) | (2 << 15) | (3 << 18));
    gpu_word(ps + 4,export_done | 4 | (5 << 3) | (4 << 6) | (5 << 9));
    const auto vertices = [&](float z0, float z1) {
        // The full-target triangle, with z0 on its left vertices and z1 on the right one.
        unsigned n = 0;
        for (float v : {-1.f,-1.f,z0,1.f, 3.f,-1.f,z1,1.f, -1.f,3.f,z0,1.f}) st32(positions + 4*n++,f(v));
    };
    host<gx2::ColorBuffer>(cb)->surface = fixture_surface(target);
    const float red[]{1,0,0,1};
    // Draws green over red and compares each pixel, skipping those an edge passes through.
    const auto draw = [&](const char *name, std::vector<uint32_t> regs, auto inside) {
        gx2::renderer().clear_color(cb,red);
        regs.insert(regs.end(),{resource/4 + 1,47, resource/4 + 2,16 << 8, 0xC0012D00,3,2});
        submit(cp,regs);
        auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 32*32*4);
        for (unsigned y = 0; y < 32; ++y)
            for (unsigned x = 0; x < 32; ++x) {
                const bool center = inside(x + 0.5f,y + 0.5f);
                bool edge = false;
                for (float dx : {0.05f,0.95f}) for (float dy : {0.05f,0.95f}) edge |= inside(x + dx,y + dy) != center;
                const auto *p = &pixels[4*(32*y + x)];
                if (edge || (p[0] == (center ? 0 : 255) && p[1] == (center ? 255 : 0))) continue;
                std::fprintf(stderr,"clip_control %s: pixel %u,%u is %u,%u\n",name,x,y,p[0],p[1]);
                assert(false);
            }
    };
    const auto columns = [](float first, float last) {
        return [=](float x, float) { return x >= first && x < last; };
    };

    // z = 2x reaches the -1..1 Z planes at columns 8 and 24, and z = 0 / z = w at 16 and 24.
    vertices(-2,6);
    constexpr uint32_t near = 1u << 26, far = 1u << 27, off = 1u << 16, dx = 1u << 19;
    const unsigned states_before = depth_clip_states;
    draw("z clipped",{0x28810/4,0},columns(8,24));
    draw("near unclipped",{0x28810/4,near},columns(0,24));
    draw("far unclipped",{0x28810/4,far},columns(8,32));
    draw("z unclipped",{0x28810/4,near | far},columns(0,32));
    draw("clip disabled",{0x28810/4,off},columns(0,32));
    draw("dx z clipped",{0x28810/4,dx},columns(16,24));
    draw("dx near unclipped",{0x28810/4,dx | near},columns(0,24));
    draw("dx far unclipped",{0x28810/4,dx | far},columns(16,32));
    // Unclipped Z still leaves the X clip at a narrower viewport.
    draw("xy clip, z unclipped",{0x28810/4,near | far,0x2843C/4,f(8)},columns(8,24));
    draw("xy clip, clip disabled",{0x28810/4,off},columns(8,24));
    gx2::renderer().submit_work(true);
    if (device.depth_clip_enable && !device.eds3_depth_clamp) assert(depth_clip_disabled > 0);
    if (!device.depth_clip_enable) assert(depth_clip_states == states_before);

    // UCP_ENA_0 keeps x >= -0.25 (column 12) and UCP_ENA_2, packed second, y <= 0.5 (row 24).
    vertices(0,0);
    std::vector<uint32_t> planes{0x2843C/4,f(16), 0x28E20/4,f(1), 0x28E2C/4,f(0.25f),
                                 0x28E44/4,f(-1), 0x28E4C/4,f(0.5f)};
    const auto ucp = [&](uint32_t clip) {
        auto regs = planes;
        regs.insert(regs.end(),{0x28810/4,clip});
        return regs;
    };
    draw("ucp",ucp(1 | 4),[](float x, float y) { return x >= 12 && y < 24; });
    draw("ucp with clip disabled",ucp(1 | 4 | off),columns(0,32));
    // A user plane and the kept near plane together.
    vertices(-2,6);
    draw("ucp far unclipped",ucp(1 | far),columns(12,32));
    vertices(0,0);
    // CLIP_DIST_ENA_0 or CULL_DIST_ENA_2 hands that plane to the shader, which writes no distance here.
    auto shader_planes = ucp(1 | 4);
    shader_planes.insert(shader_planes.end(),{0x2881C/4,1});
    draw("ucp 0 from shader",shader_planes,[](float, float y) { return y < 24; });
    shader_planes.back() = 1u << 10;
    draw("ucp 2 from shader",shader_planes,columns(12,32));
    shader_planes.back() = 0;
    draw("ucp from registers",shader_planes,[](float x, float y) { return x >= 12 && y < 24; });

    // POS1 supplies x and y to the first distance vector. Reuse the shader with different masks.
    gpu_word(vs + 12, (0x27u << 23) | 0x688);
    gpu_word(vs + 16, 61 | 1 << 13 | 1 << 15);
    gpu_word(vs + 20, export_done | 0x688);
    constexpr uint32_t vec0 = 1u << 22;
    draw("clip x",{0x28810/4,0,0x2885C/4,3,0x2881C/4,vec0 | 1},columns(16,32));
    draw("clip y",{0x2881C/4,vec0 | 2},[](float, float y) { return y >= 16; });
    draw("clip x with ucp 2",{0x28810/4,4,0x2881C/4,vec0 | 1},[](float x, float y) { return x >= 16 && y < 24; });
    if (device.enabled.shaderCullDistance) {
        vertices(-0.5f,-0.5f);
        draw("cull z",{0x28810/4,0,0x2881C/4,vec0 | (4 << 8)},columns(0,0));
        vertices(0,0);
    }
    gpu_word(vs + 12, export_done | 0x688);
    submit(cp, {0x2881C/4,0,0x2885C/4,2});
    // Each VPORT enable alone: a disabled scale is 1 and a disabled offset 0, with no viewport clip.
    const auto mapped = [](float sx, float ox, float sy, float oy) {
        return [=](float px, float py) {
            const float x = (px - ox) / sx, y = (py - oy) / sy;
            return x >= -1 && y >= -1 && x + y <= 2;
        };
    };
    draw("vte all",{0x28810/4,0,0x28818/4,0x0F},columns(0,32));
    draw("vte no x offset",{0x28818/4,0x0D},mapped(16,0,16,16));
    draw("vte no y offset",{0x28818/4,0x07},mapped(16,16,16,0));
    draw("vte no x scale",{0x28818/4,0x0E},mapped(1,16,16,16));
    draw("vte no y scale",{0x28818/4,0x0B},mapped(16,16,1,16));
    draw("vte bypass",{0x28818/4,0},mapped(1,0,1,0));
    draw("vte window xy",{0x28818/4,0x100},mapped(1,0,1,0));
    const auto depth_range = [&](uint32_t vte, uint32_t clip, float min, float max) {
        draw("vte z",{0x28818/4,vte,0x28810/4,clip,0x2844C/4,f(0.25f),0x28450/4,f(0.5f)},columns(0,32));
        gx2::renderer().submit_work(true);
        if (last_min_depth != min || last_max_depth != max) {
            std::fprintf(stderr,"clip_control: vte %#x clip %#x depth %g..%g\n",vte,clip,
                         last_min_depth.load(),last_max_depth.load());
            assert(false);
        }
    };
    depth_range(0x0F,0,0,1);
    depth_range(0x3F,0,0.25f,0.75f);
    depth_range(0x1F,dx,0,0.25f);
    depth_range(0x2F,dx,0.5f,1);
    depth_range(0x1F,0,0,0.25f);

    submit(cp,{0x28818/4,0x0F,0x28810/4,0,0x2844C/4,0,0x28450/4,0,0x28E20/4,0,0x28E2C/4,0,0x28E44/4,0,0x28E4C/4,0,
               resource/4 + 1,23,resource/4 + 2,8 << 8},false);
    gpu_word(vs + 12,export_done | (1 << 3) | (4 << 6) | (5 << 9));
    gpu_word(fs + 20,(0x1Eu << 22) | (1 << 12) | (4 << 15) | (5 << 18));
    unsigned n = 0;
    for (float v : {-1.f,-1.f, 3.f,-1.f, -1.f,3.f}) st32(positions + 4*n++,f(v));
}
#endif

void backed_texture_view() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    gx2::Surface color{};
    color.image = target;
    color.dim = color.depth = color.mip_levels = 1;
    color.width = color.height = color.pitch = 32;
    color.format = 0x1a;
    auto attachment = resources.color(color);
    recorder.clear(attachment.image,{0,1,0,1});
    resources.written(color);
    gx2::Texture tex{};
    tex.surface = color;
    tex.surface.width = tex.surface.pitch = 64;
    tex.view_num_mips = tex.surface.mip_levels = 6;
    tex.view_num_slices = 1;
    auto sampled = resources.sample(tex);
    assert(sampled.image->extent.width == 32 && sampled.image->extent.height == 32);
    assert(sampled.image->info.mips == 1 && sampled.range.levelCount == 1);
    tex.surface = color;
    // The GamePad UI switches a sampled target to its alternate encoding for drawing.
    auto srgb = tex;
    srgb.surface.format = 0x41a;
    srgb.component_map = 0x00010203;
    auto srgb_sample = resources.sample(srgb);
    auto srgb_target = resources.color(srgb.surface);
    assert(srgb_target.image == attachment.image && srgb_sample.image == attachment.image);
    assert(srgb_target.view == attachment.image->subview(VK_FORMAT_R8G8B8A8_SRGB, VK_IMAGE_VIEW_TYPE_2D, srgb_target.range));
    auto copy = resources.snapshot(resources.sample(tex),tex);
    recorder.clear(attachment.image,{1,0,0,1});
    for (auto &image : {sampled.image,copy.image}) {
        auto bytes = recorder.readback(image);
        assert(bytes.size() == 32*32*4);
        for (size_t n=0; n<bytes.size(); n+=4)
            assert(bytes[n] == 0 && bytes[n+1] == 255 && bytes[n+2] == 0 && bytes[n+3] == 255);
    }
    // Repeated feedback draws reuse one snapshot, refreshed with what was written since.
    for (const auto &rgba : {std::array{1.f,0.f,0.f,1.f},std::array{0.f,0.f,1.f,1.f},std::array{0.f,0.f,1.f,1.f}}) {
        recorder.clear(attachment.image,rgba);
        for (int unchanged = 0; unchanged < 2; ++unchanged) {
            auto again = resources.snapshot(resources.sample(tex),tex);
            assert(again.image == copy.image && again.view == copy.view);
            auto bytes = recorder.readback(again.image);
            for (size_t n=0; n<bytes.size(); ++n) assert(bytes[n] == uint8_t(rgba[n%4]*255));
        }
    }
    // Each RGBA16_UINT target texel holds one BC1 block of mip zero.
    // A descriptor starting at mip two must clamp to the initialized level.
    auto blocks = fixture_surface(0x18000,0x11f);
    blocks.width = blocks.height = 8;
    gx2::calc_surface(blocks);
    resources.color(blocks);
    resources.written(blocks);
    tex.surface = fixture_surface(blocks.image,0x31);
    tex.surface.mip_levels = 4;
    tex.view_first_mip = 2;
    tex.view_num_mips = 2;
    auto bc = resources.sample(tex);
    assert(bc.image->info.mips == 1 && bc.range.baseMipLevel == 0 && bc.range.levelCount == 1);
    if (bc.image->info.block_view != VK_FORMAT_UNDEFINED) {
        tex.surface = blocks;
        tex.view_first_mip = 0;
        tex.view_num_mips = 1;
        auto raw = resources.sample(tex);
        assert(raw.image == bc.image && raw.view != bc.view);
        assert(bc.supports_linear_filtering(device));
        assert(!raw.supports_linear_filtering(device));
        std::puts("BC1 sampled view and integer block filtering capabilities passed");
    }
    device.wait(recorder.submit());
}

void texture_alias_reuse() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    if (device.optimal_features(VK_FORMAT_A2R10G10B10_UNORM_PACK32) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) {
        gx2::Texture tex{};
        tex.surface = fixture_surface(0x1C000, 0x1B);
        tex.view_num_mips = tex.view_num_slices = 1;
        tex.component_map = 0x03020100;
        auto target = resources.color(tex.surface);
        recorder.clear(target.image, {1,0,0,1});
        resources.written(tex.surface);
        assert(resources.sample(tex).image == target.image);
        resources.store_surface(tex.surface);
        uint32_t word;
        std::memcpy(&word, MEM(0x1C000), 4);
        assert(word == 0xFFC00003);
        gpu_word(0x1C000, 0x00000FFC);
        resources.guest_changed(0x1C000, 4, 0, 0, true);
        auto reloaded = resources.sample(tex);
        auto bytes = recorder.readback_plane(reloaded.image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 4, ReadbackReason::Internal);
        std::memcpy(&word, bytes.data(), 4);
        assert(word == 0x3FF);
    }
    auto sample = [&](unsigned width) {
        gx2::Texture texture{};
        texture.surface = fixture_surface(0x18000);
        texture.surface.width = width;
        gx2::calc_surface(texture.surface);
        texture.view_num_mips = texture.view_num_slices = 1;
        return resources.sample(texture).image;
    };
    sample(32);
    const auto recent = sample(40);
    for (unsigned width : {48,56,64}) sample(width);
    resources.next_frame();
    assert(sample(40) == recent);
    MEM(0x18000)[0] = 97;
    resources.invalidate(0x18000,1);
    sample(72);
    assert(sample(40) == recent);
    assert(recorder.readback(recent)[0] == 97);
    recorder.finish(true);
}

void tiled_texture_upload() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    gx2::Texture texture{};
    auto &surface = texture.surface;
    surface = fixture_surface(0xe3500000);
    surface.width = surface.height = 512;
    surface.tile_mode = 4;
    surface.swizzle = 0x300;
    gx2::calc_surface(surface);
    texture.view_num_mips = texture.view_num_slices = 1;
    std::vector<uint8_t> expected(512*512*4);
    for (size_t i = 0; i < expected.size(); ++i) expected[i] = (i ^ (i / 503)) & 255;
    double first_ms{};
    std::vector<double> ms;
    const auto *mode = std::getenv("RECOMP_VK_GPU_DETILE");
    const bool forced = mode && !std::strcmp(mode,"1"), disabled = mode && !std::strcmp(mode,"0");
    const bool gpu = forced || (!disabled && !device.hardware.is_uma &&
                                device.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
    assert(gpu_guest_upload(device) == gpu && gpu_guest_upload(device,true) == forced);
    assert(gpu_detile() == !disabled);
    for (auto reason : {ReadbackReason::CopyDepth, ReadbackReason::Reinterpret, ReadbackReason::ReloadReconciled})
        assert((std::ranges::find(gpu_readbacks(),reason) != gpu_readbacks().end()) == disabled);
    for (unsigned i = 0; i < 9; ++i) {
        expected[i] ^= 0xff;
        gx2::write_level(surface,0,0,expected);
        resources.invalidate(surface.image,surface.image_size);
        const auto before = std::chrono::steady_clock::now();
        const auto image = resources.sample(texture).image;
        const auto actual = recorder.readback(image);
        const auto elapsed = std::chrono::steady_clock::now()-before;
        assert(actual == expected);
        const double time_ms = std::chrono::duration<double,std::milli>(elapsed).count();
        if (i) ms.push_back(time_ms);
        else first_ms = time_ms;
    }
    std::ranges::sort(ms);
#ifdef GX2_TEST_WRAP_PIPELINE
    assert(compute_dispatches == (forced ? 9u : unsigned(gpu)));
#endif
    std::printf("512x512 tiled RGBA8 %s upload and exact readback first %.3f ms, steady median %.3f ms\n",
                gpu ? "GPU" : "CPU",first_ms,ms[ms.size()/2]);
}

void dirty_texture_levels() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    gx2::Texture tex{};
    auto &s = tex.surface;
    s = fixture_surface(0xe3500000);
    s.width = s.height = 256;
    s.dim = 5;
    s.depth = tex.view_num_slices = 3;
    s.mip_levels = tex.view_num_mips = 5;
    s.tile_mode = 4;
    s.swizzle = 0x700;
    gx2::calc_surface(s);
    s.mipmaps = 0xe3600080;
    const auto image = resources.sample(tex).image;
    recorder.finish(true);
    auto verify = [&](uint32_t max_bytes) {
        recorder.take_activity();
        assert(resources.sample(tex).image == image);
        recorder.finish(true);
        auto activity = recorder.take_activity();
        // Compute uploads also stage a small dispatch record per slice.
        assert(!activity.readback_bytes && activity.upload_bytes <= max_bytes + (max_bytes ? 1024 : 0));
        for (uint32_t mip = 0; mip < s.mip_levels; ++mip)
            for (uint32_t slice = 0; slice < s.depth; ++slice) {
                uint32_t width, height;
                assert(recorder.readback_plane(image,VK_IMAGE_ASPECT_COLOR_BIT,mip,slice,4) ==
                       gx2::read_level(s,mip,slice,width,height));
            }
    };
    const uint32_t page = s.image + 256*256*4 + 9*4096;
    ram[page+11] ^= 0xff;
    resources.invalidate(page,4096);
    verify(gpu_guest_upload(device,true) ? 256*256*4 : 256*16*4);
    resources.invalidate(0,0);
    verify(0);
    ram[s.image+1] ^= 1;
    ram[s.image+2*256*256*4+1] ^= 2;
    resources.invalidate(s.image,2);
    resources.invalidate(s.image+2*256*256*4,2);
    verify(2*(gpu_guest_upload(device,true) ? 256*256*4 : 256*16*4));
    // Two tail levels share a host page. A single invalidation crosses their boundary.
    const uint32_t boundary = s.mipmaps + s.mip_offsets[3];
    std::fill_n(ram+boundary-8192,12288,0x7c);
    resources.invalidate(boundary-8192,12288);
    verify(3*(32*32+16*16)*4);
    ram[s.image+5] ^= 0xaa;
    ram[s.mipmaps+7] ^= 0x55;
    resources.invalidate(0,0);
    verify((256*256+128*128)*4);
    // Repeated full-base rewrites disarm page tracking; a global invalidation must still reload.
    for (unsigned round = 0; round < 5; ++round) {
        std::fill_n(ram+s.image,s.image_size,uint8_t(0x20 + round));
        resources.invalidate(s.image,s.image_size);
        verify(s.image_size);
    }
    ram[s.image+19] ^= 0x3c;
    ram[s.mipmaps+13] ^= 0xc3;
    resources.invalidate(0,0);
    verify(gpu_guest_upload(device,true) ? (256*256+128*128)*4 : (256*16+128*16)*4);

    gx2::Texture linear{};
    linear.surface = fixture_surface(0xe36f0000);
    linear.view_num_mips = linear.view_num_slices = 1;
    const auto source = resources.sample(linear).image;
    recorder.sampled(source,VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
    recorder.finish(true);
    recorder.take_activity();
    ram[linear.surface.image] = 47;
    resources.invalidate(linear.surface.image,1);
    assert(resources.sample(linear).image == source);
    recorder.finish(true);
    if (!gpu_guest_upload(device) && (source->info.usage & VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT))
        assert(recorder.take_activity().upload_bytes == 0);
    // A pending copy must see the old texels even if the committed layout permits host writes.
    auto previous = std::make_shared<Image>(device,VkExtent2D{32,32});
    recorder.copy(source,previous);
    ram[linear.surface.image] = 91;
    resources.invalidate(linear.surface.image,1);
    assert(resources.sample(linear).image == source);
    assert(recorder.readback(previous)[0] == 47 && recorder.readback(source)[0] == 91);

    // A volume uses one Vulkan subresource for all its z slices.
    gx2::Texture volume{};
    volume.surface = fixture_surface(0xe3610000);
    auto &v = volume.surface;
    v.dim = 2;
    v.depth = 4;
    v.width = v.height = 128;
    v.tile_mode = 7;
    v.swizzle = 0x300;
    gx2::calc_surface(v);
    volume.view_num_mips = volume.view_num_slices = 1;
    auto volume_image = resources.sample(volume).image;
    recorder.finish(true);
    recorder.take_activity();
    const auto write = v.image + 2*128*128*4 + 4095;
    std::fill_n(ram+write,5000,0xab);
    resources.invalidate(write,5000);
    assert(resources.sample(volume).image == volume_image);
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes < 128*128*4);
    auto plane = std::make_shared<Image>(device,VkExtent2D{128,128});
    constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
    constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    recorder.image_access(volume_image,{color,0,1,0,1},src,VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_READ_BIT);
    for (uint32_t z = 0; z < 4; ++z) {
        recorder.image_access(plane,{color,0,1,0,1},dst,VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageCopy copy{{color,0,0,1},{0,0,int32_t(z)},{color,0,0,1},{},{128,128,1}};
        vkCmdCopyImage(recorder.commands(),volume_image->handle,src,plane->handle,dst,1,&copy);
        uint32_t width, height;
        assert(recorder.readback(plane) == gx2::read_level(v,0,z,width,height));
    }

    for (uint32_t format : {0x31u,0x33u,5u,0x11u}) {
        const bool depth = !gx2::is_block_compressed(format);
        gx2::Texture t{};
        auto &surface = t.surface;
        surface = fixture_surface(0xe3650000,format);
        surface.width = 253;
        surface.height = 251;
        surface.tile_mode = 4;
        surface.swizzle = 0x500;
        surface.use = depth ? 5 : 1;
        gx2::calc_surface(surface);
        t.view_num_mips = t.view_num_slices = 1;
        resources.sample(t,depth);
        recorder.finish(true);
        std::fill_n(ram+surface.image+8191,4217,uint8_t(format));
        resources.invalidate(surface.image+8191,4217);
        const auto updated = resources.sample(t,depth).image;
        Resources fresh(device,recorder);
        const auto full = fresh.sample(t,depth).image;
        auto read = [&](const ImagePtr &source) {
            const auto aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            auto data = recorder.readback_plane(source,aspect,0,0,depth ? depth_texel_bytes(source->format) : 4);
            if (source->format == VK_FORMAT_D24_UNORM_S8_UINT)
                for (size_t i = 3; i < data.size(); i += 4) data[i] = 0;
            if (source->format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK || source->format == VK_FORMAT_BC3_UNORM_BLOCK)
                data.resize(64*63*(gx2::format_bits(format)/8));
            return data;
        };
        assert(read(updated) == read(full));
    }
}

void geometry_uploads() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
#ifdef GX2_TEST_WRAP_PIPELINE
    const auto queries = format_queries.load();
    for (auto format : {VK_FORMAT_R8G8B8A8_UNORM,VK_FORMAT_R32_SINT,VK_FORMAT_D24_UNORM_S8_UINT,VK_FORMAT_BC1_RGBA_SRGB_BLOCK}) {
        VkFormatProperties properties{};
        __real_vkGetPhysicalDeviceFormatProperties(device.gpu(),format,&properties);
        assert(device.optimal_features(format) == properties.optimalTilingFeatures);
    }
    assert(format_queries.load() == queries);
#endif
    Recorder recorder(device);
    Resources resources(device,recorder);
    constexpr uint32_t base = 0x8000, length = 3*gx2::kBlockBytes;
    std::fill_n(ram+base,length,0);
    GeometryKey key{base,length};
    auto bytes = std::as_bytes(std::span(ram+base,length));
    auto original = resources.geometry_data(key,bytes);
    recorder.finish(true);
    auto reused = resources.geometry_data(key,bytes);
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes == length);
    assert(reused.address == original.address);
    assert(resources.geometry_data(key,bytes).address == original.address);
    ram[base+gx2::kBlockBytes] = 173;
    auto changed = resources.geometry_data(key,bytes);
    assert(changed.address != original.address);
    assert(resources.geometry_data(key,bytes).address == changed.address);
    assert(recorder.take_activity().upload_bytes == length);
    // Record both reads after the guest write. The old buffer remains valid when
    // the cache relinquishes it, even while a delayed draw still refers to it.
    auto sample = [&](Recorder::BufferSlice slice) {
        auto image = std::make_shared<Image>(device,VkExtent2D{1,1});
        recorder.image_access(image,{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1},VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy region{};
        region.bufferOffset = slice.offset + gx2::kBlockBytes;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
        region.imageExtent = {1,1,1};
        vkCmdCopyBufferToImage(recorder.commands(),slice.buffer,image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&region);
        return image;
    };
    auto first = sample(original), second = sample(changed);
    assert(recorder.readback(first)[0] == 0);
    assert(recorder.readback(second)[0] == 173);
}

#ifdef GX2_TEST_WRAP_PIPELINE
void small_target_tiling() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    const bool saved = std::exchange(device.linear_small_targets, true);
    ImageInfo info{{32,32,1}, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    info.alternate = VK_FORMAT_R8G8B8A8_SRGB;
    auto check = [&](bool missing_srgb, unsigned attempts) {
        tiling = {true,missing_srgb};
        Image image(device,info);
        assert(image.view && tiling.linear == attempts && tiling.optimal == 1);
        tiling = {};
    };
    check(false,1); // Allocation fails after the linear capability query succeeds.
    check(true,0);
    info.mips = 2;
    check(false,0);
    device.linear_small_targets = saved;
}
#endif

// A depth target that fails to allocate must leave no image-less entry for a later sample to find.
void depth_allocation_failure() {
    auto &device = display::open_vulkan().device;
    gx2::vk::Recorder recorder(device);
    gx2::vk::Resources resources(device,recorder);
    const auto small = fixture_surface(0x20000,0x0e);
    auto huge = small;
    huge.width = 8;
    huge.height = 1u << 16;
    gx2::calc_surface(huge);
    bool threw = false;
    try {
        resources.depth(huge);
    } catch (const std::invalid_argument &) {
        threw = true;
    }
    assert(threw);
    gx2::Texture texture{};
    texture.surface = small;
    texture.view_num_mips = texture.view_num_slices = 1;
    assert(resources.sample(texture,true).image);
    recorder.finish(true);
}

// Aligned vertex buffers must not share a low-bit pattern, as a power-of-two bucket count would use only that.
void geometry_key_hash() {
    constexpr uint32_t keys = 4096;
    std::set<size_t> low_bits;
    for (uint32_t i = 0; i < keys; ++i)
        low_bits.insert(gx2::vk::GeometryHash{}(gx2::vk::GeometryKey{0x10000000+i*gx2::kBlockBytes,gx2::kBlockBytes}) & 0xFFF);
    // Random hashes would fill about 2600 of the 4096 values.
    assert(low_bits.size() > 2200);
}

// A buffer rewritten at a fixed address must not use up the geometry cache's byte budget.
void geometry_rewrites() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    constexpr uint32_t still = 0x10000, rewritten = 0x18000, still_length = gx2::kBlockBytes, rewritten_length = 0x30000;
    std::fill_n(ram+still,still_length,7);
    const GeometryKey still_key{still,still_length}, rewritten_key{rewritten,rewritten_length};
    const auto still_bytes = std::as_bytes(std::span(ram+still,still_length));
    const auto rewritten_bytes = std::as_bytes(std::span(ram+rewritten,rewritten_length));
    resources.begin_batch();
    resources.geometry_data(still_key,still_bytes);
    const auto cached = resources.geometry_data(still_key,still_bytes);
    // 400 rewrites of 192 KiB pass the 64 MiB limit twice if every rewrite is counted again.
    for (unsigned i = 0; i < 400; ++i) {
        resources.begin_batch();
        std::fill_n(ram+rewritten,rewritten_length,uint8_t(i));
        resources.geometry_data(rewritten_key,rewritten_bytes);
        resources.geometry_data(rewritten_key,rewritten_bytes);
    }
    resources.begin_batch();
    assert(resources.geometry_data(still_key,still_bytes).address == cached.address);
    ram[still+still_length-1] ^= 1;
    resources.bump_batch();
    assert(resources.geometry_data(still_key,still_bytes).address != cached.address);
    assert(recorder.take_activity().upload_bytes == 2*(still_length+rewritten_length));
    recorder.finish(true);
}

// A buffer confirmed clean is reused across batches, and a write is found by the next rescan whichever buffer
// asks first.
void geometry_static_epoch() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    constexpr GeometryKey first{0x20000,128}, second{0x22000,16384};
    auto vertex = [&](GeometryKey key) {
        return resources.geometry_data(key,std::as_bytes(std::span(ram+key.address,key.size)));
    };
    std::fill_n(ram+first.address,first.size,1);
    std::fill_n(ram+second.address,second.size,2);
    resources.begin_batch();
    const auto v0 = vertex(first), v1 = vertex(second);
    recorder.finish(true);
    recorder.take_activity();
    // New batches without a rescan, and repeats inside one, reuse both buffers.
    for (unsigned i = 0; i < 3; ++i) {
        resources.bump_batch(false);
        assert(vertex(first).address == v0.address && vertex(second).address == v1.address);
        assert(vertex(first).address == v0.address && vertex(second).address == v1.address);
    }
    assert(!recorder.take_activity().upload_bytes);
    // The first buffer to ask after a rescan finds the other one's write.
    ram[second.address+9] ^= 1;
    resources.bump_batch();
    assert(vertex(first).address == v0.address);
    const auto changed = vertex(second);
    assert(changed.address != v1.address && vertex(first).address == v0.address && vertex(second).address == changed.address);
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes == second.size);
    // Written again, a new batch notices it once and then settles.
    ram[first.address] ^= 1;
    resources.bump_batch();
    const auto rewritten = vertex(first);
    assert(rewritten.address != v0.address && vertex(first).address == rewritten.address);
    assert(vertex(second).address == changed.address);
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes == first.size);
    resources.end_batch();
}

void geometry_tracking() {
    using namespace gx2::vk;
    using gx2::PageKind;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder);
    auto &pages = resources.guest_page_table();
    constexpr GeometryKey small{0x20000,128}, large{0x22000,16384};
    constexpr GeometryKey small_indices{0x21000,64,16}, large_indices{0x26000,16384,4096};
    gx2::WriteTracker probe;
    const bool trackable = probe.track({small.address,small.size});
    if (trackable) probe.untrack({small.address,small.size});
    auto vertex = [&](GeometryKey key) {
        return resources.geometry_data(key,std::as_bytes(std::span(ram+key.address,key.size)));
    };
    unsigned assembled = 0;
    auto indices = [&](GeometryKey key) {
        return resources.index_data(key,[&] {
            ++assembled;
            ConvertedIndices result;
            result.data.resize(key.count);
            std::memcpy(result.data.data(),ram+key.address,key.size);
            return result;
        });
    };
    resources.begin_batch();
    const auto v0 = vertex(small), v1 = vertex(large);
    const auto i0 = indices(small_indices), i1 = indices(large_indices);
    assert(i0.owner && i1.owner && assembled == 2);
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes == small.size+large.size+small_indices.size+large_indices.size);
    const bool tracked = pages.range_has_flag(small.address,1,PageKind::StaticGeom);
    assert(tracked == trackable);
    for (auto k : {small,large,small_indices,large_indices})
        assert(pages.range_has_flag(k.address,k.size,PageKind::StaticGeom) == tracked);
    for (int pass = 0; pass < 4; ++pass) {
        resources.next_frame();
        const auto before = resources.geometry_stats();
        resources.begin_batch();
        const auto swept = resources.geometry_stats();
        assert(swept.scans == before.scans);
        assert(vertex(small).address == v0.address && vertex(large).address == v1.address);
        assert(indices(small_indices).slice.address == i0.slice.address && indices(large_indices).slice.address == i1.slice.address);
        const auto after = resources.geometry_stats();
        if (tracked) assert(after.hashed_bytes == before.hashed_bytes && after.scans == swept.scans + (probe.is_sync_mode() ? 0u : 1u));
        assert(assembled == 2 && after.entries == 4);
        recorder.finish(true);
        assert(!recorder.take_activity().upload_bytes);
    }
    const auto before = resources.geometry_stats();
    ram[small.address+small.size] ^= 1;
    resources.bump_batch();
    assert(vertex(small).address == v0.address && vertex(large).address == v1.address);
    if (tracked) assert(resources.geometry_stats().hashed_bytes == before.hashed_bytes+small.size);
    assert(!recorder.take_activity().upload_bytes);
    const auto scans = resources.geometry_stats().scans;
    for (unsigned i = 0; i < 50; ++i) resources.invalidate(0x40000+i*64,64);
    resources.invalidate_textures_only();
    assert(vertex(large).address == v1.address && resources.geometry_stats().scans == scans);
    ram[large.address+7] ^= 1;
    resources.invalidate(large.address+7,1);
    assert(vertex(large).address != v1.address);
    if (tracked) assert(resources.geometry_stats().scans == scans + (probe.is_sync_mode() ? 0u : 1u));
    recorder.finish(true);
    recorder.take_activity();

    // Keep the vertex extent fixed. The selected corner alternates, and every third triangle is degenerate.
    Raster raster(device,recorder,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    gpu_word(ps,0);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    constexpr GeometryKey moving{0x30000,32}, order{0x31000,12,3,4,1};
    state.primitive_restart_enable = false;
    state.attrib_buffers[0] = {moving.address,moving.size,8};
    auto &surface = state.color_buffers[0].surface;
    auto image = resources.color(surface).image;
    assert(pages.range_has_flag(surface.image,surface.image_size,PageKind::ColorTarget));
    uint64_t streamed_hashes = 0;
    for (unsigned pass = 0; pass < 8; ++pass) {
        const bool visible = pass%3 != 2;
        std::memcpy(ram+moving.address,ram+positions+8,8);
        std::memcpy(ram+moving.address+8,ram+positions+8,8);
        std::memcpy(ram+moving.address+16,ram+positions+8,16);
        if (visible) std::memcpy(ram+moving.address+8*(pass%2),ram+positions,8);
        const uint32_t corners[]{pass%2,2,3};
        std::memcpy(ram+order.address,corners,sizeof corners);
        resources.next_frame();
        resources.begin_batch();
        recorder.clear(image,{1,0,0,1});
        resources.written(surface);
        if (!pass) vertex({moving.address,16}); // A second key holds a watch on the same page.
        raster.draw(state,4,3,1,order.address,0,1);
        raster.flush();
        if (pass >= 2) {
            const auto stats = resources.geometry_stats();
            assert(stats.entries == before.entries && stats.bytes == before.bytes);
            assert(pages.is_dynamic(moving.address) && pages.is_dynamic(order.address));
            assert(!pages.range_has_flag(moving.address,0x2000,PageKind::StaticGeom));
            if (pass == 2) streamed_hashes = stats.hashed_bytes;
            assert(stats.hashed_bytes == streamed_hashes);
            const auto v = vertex(moving);
            const auto i = indices(order);
            assert(!i.owner && i.slice.buffer && indices(order).slice.address == i.slice.address);
            assert(vertex(moving).address == v.address && assembled == 2);
        }
        expect_rgba(recorder.readback(image),visible ? std::array<uint8_t,4>{0,255,0,255}
                                                   : std::array<uint8_t,4>{255,0,0,255});
    }
    // A resource batch may outlive the command slot that held a streamed slice.
    recorder.take_activity();
    vertex(moving);
    assert(!indices(order).owner && assembled == 3);
    recorder.finish(true);
    assert(recorder.take_activity().upload_bytes == moving.size+order.size);
    if (tracked) {
        assert(probe.track({moving.address,0x2000}));
        probe.untrack({moving.address,0x2000});
    }
    const std::array<uint8_t,12> immediate{0,0,0,1,0,0,0,2,0,0,0,3};
    recorder.clear(image,{1,0,0,1});
    resources.written(surface);
    raster.draw(state,4,3,1,0,0,1,false,immediate);
    raster.flush();
    assert(!recorder.take_activity().upload_bytes);
    expect_rgba(recorder.readback(image),{0,255,0,255});
    const auto moving_epoch = pages.page_dirty_epoch(moving.address);
    resources.bucket_acquired(moving.address,0x2000);
    assert(pages.page_dirty_epoch(moving.address) > moving_epoch);
    assert(!pages.is_dynamic(moving.address) && !pages.is_dynamic(order.address));
    auto depth = fixture_surface(0x33000,0x0e);
    resources.depth(depth);
    gx2::Texture texture{};
    texture.surface = fixture_surface(0x36000);
    texture.view_num_mips = texture.view_num_slices = 1;
    resources.sample(texture);
    recorder.finish(true);
    assert(pages.range_has_flag(depth.image,1,PageKind::DepthTarget));
    assert(pages.range_has_flag(texture.surface.image,1,PageKind::Texture));
    resources.bucket_acquired(0x33000,0x4000);
    assert(!pages.range_has_flag(depth.image,1,PageKind::DepthTarget));
    assert(!pages.range_has_flag(texture.surface.image,1,PageKind::Texture));
    const auto before_publish = pages.page_dirty_epoch(0x40000);
    resources.guest_changed(0x40000,4,0,0,true);
    assert(pages.page_dirty_epoch(0x40000) > before_publish);
    std::recursive_mutex lock;
    latte::Processor cp(mapped_memory,[] { return uint64_t(0); });
    cp.set_display_list_tracker(resources.display_list_tracker(lock));
    st32(0x40000,0xC0012D00);
    st32(0x40004,9);
    st32(0x40008,2);
    const uint32_t call[] = {__builtin_bswap32(0xC0023200),__builtin_bswap32(0x40000),0,__builtin_bswap32(3)};
    auto run = [&] {
        uint64_t stamp;
        assert(cp.submit({reinterpret_cast<const uint8_t *>(call),sizeof call},0,stamp));
        assert(cp.run(10) == latte::Result::Idle);
    };
    run();
    run();
    assert(pages.range_has_flag(0x40000,4,PageKind::DisplayList) == tracked);
    resources.detach_watches();
    assert(!pages.range_has_flag(0x40000,4,PageKind::DisplayList));
    st32(0x40004,13);
    run();
    assert(cp.last_draw.count == 13 && !cp.display_list_hits());
    std::printf("geometry-tracking: %s, streaming verified\n",tracked ? "clean epoch hits" : "hash fallback");
}

void sparse_color_exports(latte::Processor &cp) {
    submit_triangle(cp,false);
    // Only CB1 participates. The shader's first export must reach it.
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    submit(cp,{0x28044/4,target>>8,0x28064/4,(15<<10) | 3,0x280a4/4,0x1a<<2,
               0x28238/4,0xf0,0x2823c/4,0xf0,0x287a0/4,2,0xC0012D00,3,2});
    auto pixels = [] { return gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]); };
    expect_rgba(pixels(),{0,255,0,255});
    // CB0 now consumes export 0 even though its writes are disabled.
    gpu_word(ps+4,(0x27u<<23) | 4 | (5<<3) | (4<<6) | (5<<9));
    gpu_word(ps+8,1);
    gpu_word(ps+12,(0x28u<<23) | (1u<<21) | 5 | (4<<3) | (4<<6) | (5<<9));
    submit(cp,{0x2823c/4,0xff,0x287a0/4,3,0x28844/4,2,0xC0012D00,3,2});
    expect_rgba(pixels(),{255,0,0,255});
    // Preserve both floating-point channels on an RG32 color attachment.
    auto rg = fixture_surface(0x18000,0x81e);
    rg.tile_mode = 16;
    gx2::calc_surface(rg);
    submit(cp,{0x28044/4,rg.image>>8,0x280a4/4,(7<<12) | (0x1e<<2),0xC0012D00,3,2},false);
    gx2::renderer().store_surface(rg);
    for (uint32_t i = 0; i < rg.image_size; i += 8) {
        float values[2];
        std::memcpy(values,MEM(rg.image)+i,8);
        assert(values[0] == 1.f && values[1] == 0.f);
    }
}

void dual_source(latte::Processor &cp) {
    submit_triangle(cp, false);
    // CB1 has SRC1 blend factors but this shader writes only CB0.
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    submit(cp,{0x28044/4,0x18000>>8,0x28064/4,(15<<10) | 3,0x280a4/4,0x1a<<2,
               0x28238/4,0xff,0x28808/4,0x00cc0200,0x28784/4,15,0xC0012D00,3,2});
    expect_rgba(gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]),{0,255,0,255});
    cp.write(0x28044,0);
    cp.write(0x280a4,0);
    cp.write(0x28784,0);
    submit_triangle(cp,false);
    // Multiply white at location 0 by the green SRC1 color from export slot 1.
    gpu_word(ps, 0);
    gpu_word(ps+4,(0x27u << 23) | 5 | (5 << 3) | (5 << 6) | (5 << 9));
    gpu_word(ps+8,1);
    gpu_word(ps+12,(0x28u << 23) | (1u << 21) | 4 | (5 << 3) | (4 << 6) | (5 << 9));
    submit(cp,{0x28844/4,2,0x28808/4,0x00cc0100,0x28780/4,15,0xC0012D00,3,2});
    bool supported = display::open_vulkan().device.enabled.dualSrcBlend;
    auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels.size() == 32*32*4);
    for (size_t n=0; n<pixels.size(); n+=4)
        assert(pixels[n] == (supported ? 0 : 255) && pixels[n+1] == (supported ? 255 : 0) &&
               pixels[n+2] == 0 && pixels[n+3] == 255);
    if (!supported) assert(latte::feature_stats().features.at({"unsupported GX2 dual-source draw",0}) == 1);
    cp.write(0x28780,0);
    cp.write(0x28808,0x00cc0000);
}

void jump(latte::Processor &cp) {
    auto instruction = [](unsigned i, uint32_t lo, uint32_t hi) {
        gpu_word(ps + 8*i, lo); gpu_word(ps + 8*i + 4, hi);
    };
    instruction(0, 5, 9u << 26);                 // ALU_PUSH_BEFORE predicate
    instruction(1, 4, (0xAu << 23) | (1 << 22) | 1); // valid pixels, skip both clauses and pop
    instruction(2, 6, 10u << 26);                // ALU_POP_AFTER
    instruction(3, 7, 8u << 26);
    instruction(4, 1 << 15, (0x28u << 23) | (1u << 21) | (5 << 9) | (4 << 6) | (1 << 3));
    instruction(6, (1u << 31) | 249, (0x19 << 7) | (1 << 4) | (1 << 21));             // R1.x = 1
    instruction(7, (1u << 31) | 249, (0x19 << 7) | (1 << 4) | (1 << 21) | (1 << 29)); // R1.y = 1
    for (bool active : {true, false}) {
        instruction(5, (1u << 31) | (248 << 13) | (active ? 248 : 249), (0x20 << 7) | 4);
        submit(cp, {0x28844/4, 8, 0xC0012D00, 3, 2});
        auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 32*32*4);
        for (unsigned i = 0; i < pixels.size(); i += 4) {
            assert(pixels[i] == (active ? 255 : 0) && pixels[i+1] == (active ? 255 : 0));
            assert(!pixels[i+2] && pixels[i+3] == 255);
        }
    }
    gpu_word(ps, 0);
}

void unsupported_shader(latte::Processor &cp) {
    // R700 has no assigned half-conversion opcodes at the Evergreen numbers.
    gpu_word(ps, 2);
    gpu_word(ps + 4, (8u << 26) | (1 << 18));
    gpu_word(ps + 8, 0);
    gpu_word(ps + 12, (0x28u << 23) | (1u << 21));
    gpu_word(ps + 16, 1u << 31); gpu_word(ps + 20, 0xA2 << 7);
    gpu_word(ps + 24, 1u << 31); gpu_word(ps + 28, 0xA3 << 7);
    submit(cp, {0x28844/4, 4, 0xC0012D00, 3, 2});
    gpu_word(ps, 0);
    gpu_word(ps + 4, (0x20u << 23) | (1u << 21)); // MEM_STREAM0
    submit(cp, {0x28844/4, 1, 0xC0012D00, 3, 2});
    const auto &counts = latte::feature_stats().features;
    for (const char *name : {"PS opcode A2", "PS opcode A3", "PS memory instruction 20 type 0 element 1"})
        assert(counts.at({name, 0}) == 1);
    draw(cp, false);
}

void front_face_input(latte::Processor &cp) {
    // Verify SPI_PS_IN_CONTROL_1 (0x286D0) populates gl_FrontFacing in the
    // configured GPR channel without clobbering sibling channels, for both
    // float sign mode (FRONT_FACE_ALL_BITS=0) and integer mode (=1).
    auto cf = [](unsigned pc, uint32_t lo, uint32_t hi) {
        gpu_word(ps + 8 * pc, lo);
        gpu_word(ps + 8 * pc + 4, hi);
    };
    // 1. Float mode: FRONT_FACE_ENA=1, CHAN=3 (.w), ALL_BITS=0, ADDR=1.
    // SPI_PS_INPUT_CNTL_1 (0x28648) uses unmapped semantic 0x7F with default (1,1,1,0)
    // so R[1].z stays 1.0 while R[1].w receives +1.0 (front) or -1.0 (back).
    // ALU clause at qword 2 (2 slots, 2 groups):
    //   slot 0: SETGT R2.x, R1.w, 0.0   (1.0 if front, 0.0 if back)
    //   slot 1: SETGT R2.y, 0.0, R1.w   (1.0 if back, 0.0 if front)
    //   slot 2: MOV   R2.z, R1.z        (1.0 if sibling channel preserved)
    // Export R2.xyz1 to color 0.
    cf(0, 2, (8u << 26) | (2u << 18)); // ALU addr=2, count=3 slots
    cf(1, 2u << 15, (0x28u << 23) | (1u << 21) | 0u | (1u << 3) | (2u << 6) | (5u << 9));
    cf(2, (1u << 0) | (3u << 10) | (248u << 13), (0x09u << 7) | (1u << 4) | (2u << 21) | (0u << 29));
    cf(3, (248u << 0) | (1u << 13) | (3u << 23), (0x09u << 7) | (1u << 4) | (2u << 21) | (1u << 29));
    cf(4, (1u << 31) | (1u << 0) | (2u << 10), (0x19u << 7) | (1u << 4) | (2u << 21) | (2u << 29));

    const uint32_t ff_float = (1u << 8) | (3u << 9) | (0u << 11) | (1u << 12);
    // Input 0..1 enabled, R1 unmapped default mode 2 -> (1, 1, 1, 0).
    // With the fixture's (+16, +16) viewport scale, the CCW NDC triangle is CW
    // in screen space: back-facing for FACE=CCW (0) and front-facing for FACE=CW (1<<2).
    submit(cp, {0x286CC / 4, 2u, 0x28648 / 4, 0x7Fu | (2u << 8), 0x286D0 / 4, ff_float,
                0x28814 / 4, 0u, 0x28844 / 4, 5u, 0xC0012D00, 3u, 2u});
    auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels[0] == 0 && pixels[1] == 255 && pixels[2] == 255 && pixels[3] == 255);

    // Flip PA_SU_SC_MODE_CNTL FACE to CW: same triangle is now front-facing.
    submit(cp, {0x28814 / 4, 1u << 2, 0xC0012D00, 3u, 2u});
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels[0] == 255 && pixels[1] == 0 && pixels[2] == 255 && pixels[3] == 255);

    // 2. Integer mode: FRONT_FACE_ENA=1, CHAN=1 (.y), ALL_BITS=1, ADDR=1.
    //   slot 0: CNDE_INT R2.x, R1.y, 0.0 (248), 1.0 (249) -> 1.0 if front (1u), 0.0 if back (0u)
    //   slot 1: CNDE_INT R2.y, R1.y, 1.0 (249), 0.0 (248) -> 0.0 if front (1u), 1.0 if back (0u)
    //   slot 2: MOV      R2.z, R1.x                       -> 1.0 if sibling channel preserved
    cf(0, 2, (8u << 26) | (2u << 18));
    cf(1, 2u << 15, (0x28u << 23) | (1u << 21) | 0u | (1u << 3) | (2u << 6) | (5u << 9));
    cf(2, (1u << 0) | (1u << 10) | (248u << 13), (249u << 0) | (0x1Cu << 13) | (2u << 21) | (0u << 29));
    cf(3, (1u << 0) | (1u << 10) | (249u << 13), (248u << 0) | (0x1Cu << 13) | (2u << 21) | (1u << 29));
    cf(4, (1u << 31) | (1u << 0) | (0u << 10), (0x19u << 7) | (1u << 4) | (2u << 21) | (2u << 29));

    const uint32_t ff_int = (1u << 8) | (1u << 9) | (1u << 11) | (1u << 12);
    submit(cp, {0x286D0 / 4, ff_int, 0x28814 / 4, 0u, 0x28844 / 4, 5u, 0xC0012D00, 3u, 2u});
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels[0] == 0 && pixels[1] == 255 && pixels[2] == 255 && pixels[3] == 255);

    submit(cp, {0x28814 / 4, 1u << 2, 0xC0012D00, 3u, 2u});
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels[0] == 255 && pixels[1] == 0 && pixels[2] == 255 && pixels[3] == 255);

    // Restore clean PS/cull state.
    gpu_word(ps, 0);
    submit(cp, {0x286CC / 4, 0u, 0x286D0 / 4, 0u, 0x28814 / 4, 0u});
    draw(cp, false);
}

void whole_quad_gradient(latte::Processor &cp) {
    auto cf = [](unsigned pc, uint32_t lo, uint32_t hi) {
        gpu_word(ps+8*pc,lo); gpu_word(ps+8*pc+4,hi);
    };
    constexpr unsigned wqm = 1u << 30;
    cf(0,5,9u << 26);                       // PUSH: activate x < 15.
    cf(1,6,(8u << 26) | wqm);               // Include the other lane when copying x.
    cf(2,8,(1u << 23) | wqm);               // GET_GRADIENTS_H R3, R2
    cf(3,0,(0xEu << 23) | 1);               // Restore before export.
    cf(4,3 << 15,(0x28u << 23) | (1u << 21) | (4 << 3) | (4 << 6) | (5 << 9));
    cf(5,(1u << 31) | 256,(0x21 << 7) | 4);
    cf(6,1u << 31,(0x19 << 7) | (1 << 4) | (2 << 21));
    cf(8,7 | (2 << 16),3 | (0x688 << 9)); cf(9,0,0);
    submit(cp,{0x286CC/4,1 << 8, 0x30000/4,std::bit_cast<uint32_t>(15.f), 0x28844/4,10, 0xC0012D00,3,2});
    auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    for (unsigned y = 0; y < 32; ++y)
        for (unsigned x = 0; x < 32; ++x)
            assert(pixels[(32*y+x)*4] == (x < 16 ? 255 : 0));
    // Leave a single active lane in the quad at (14,14). A whole-quad MOV
    // must also write the diagonally opposite lane.
    cf(1,6,9u << 26);
    cf(2,7,(8u << 26) | wqm);
    cf(3,0,(0xEu << 23) | 2);
    cf(4,2 << 15,(0x28u << 23) | (1u << 21) | (4 << 3) | (4 << 6) | (5 << 9));
    cf(6,(1u << 31) | 256 | (1u << 23),(0x21 << 7) | 4);
    cf(7,(1u << 31) | 249,(0x19 << 7) | (1 << 4) | (2 << 21));
    submit(cp,{0x28844/4,8,0xC0012D00,3,2});
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    for (unsigned y = 0; y < 32; ++y)
        for (unsigned x = 0; x < 32; ++x)
            assert(pixels[(32*y+x)*4] == (x < 16 && y < 16 ? 255 : 0));
    // Kill x >= 15, or leave that half outside the triangle. In each case
    // column 14 needs column 15's X coordinate to get a gradient of one.
    for (bool raster_edge : {false, true}) {
        gpu_word(ps,0);
        draw(cp,true);
        if (raster_edge) {
            unsigned i = 0;
            for (float v : {-16.f,-8.f, -0.0625f,-8.f, -0.0625f,8.f})
                st32(positions+4*i++,std::bit_cast<uint32_t>(v));
        }
        cf(0,4,8u << 26);
        cf(1,5,(8u << 26) | wqm);
        cf(2,6,(1u << 23) | (1u << 22)); // Valid pixels store the horizontal gradient.
        cf(3,3 << 15,(0x28u << 23) | (1u << 21) | (4 << 3) | (4 << 6) | (5 << 9));
        cf(4,(1u << 31) | (256 << 13),0x2Du << 7); // KILLGT R0.x, C0.x
        cf(5,1u << 31,(0x19 << 7) | (1 << 4) | (2 << 21));
        cf(6,7 | (2 << 16),3 | (0x688 << 9)); cf(7,0,0);
        submit(cp,{0x30000/4,std::bit_cast<uint32_t>(raster_edge ? 32.f : 15.f),0x28844/4,8,0xC0012D00,3,2});
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        for (unsigned y = 0; y < 32; ++y)
            for (unsigned x = 0; x < 32; ++x) {
                const auto *p = &pixels[4*(y*32+x)];
                assert(p[0] == (x < 15 ? 255 : 0) && p[1] == (x < 15 ? 0 : 255));
            }
    }
    unsigned i = 0;
    for (float v : {-1.f,-1.f, 3.f,-1.f, -1.f,3.f})
        st32(positions+4*i++,std::bit_cast<uint32_t>(v));
    gpu_word(ps,0);
    submit(cp,{0x286CC/4,0});
    draw(cp,false);
}

// Leave only the first subpixel of the first guest pixel red, so that a normalized read can distinguish it
// from a native texel. The colors are multiples of four, so the average at 2x is exact on any driver.
void scaled_crop(latte::Processor &cp) {
    submit(cp,{0x286CC/4,0},false);
    auto triangle = [&](bool green) {
        constexpr uint32_t color = std::bit_cast<uint32_t>(252/255.f);
        auto commands = triangle_commands(green);
        // Multiply the source by the blend constant.
        commands.insert(commands.end()-3,{0x28808/4,0x00CC0100,0x28780/4,0x0D,0x28414/4,color,0x28418/4,color,
                                          0x28420/4,std::bit_cast<uint32_t>(1.f)});
        submit(cp,commands,false);
    };
    auto sample = [&](uint32_t height) {
        // Nearest normalized SAMPLE at (0,0) sees the first subpixel.
        gpu_word(ps,2); gpu_word(ps+4,1u<<23);
        gpu_word(ps+8,0); gpu_word(ps+12,(0x28u<<23) | (1u<<21) | 0x688);
        gpu_word(ps+16,0x10); gpu_word(ps+20,(0x688u<<9) | (0xfu<<28));
        gpu_word(ps+24,0x924u<<20); gpu_word(ps+28,0);
        submit(cp,{0x28040/4,0x18000>>8,0x28844/4,4,0x38000/4,1 | (3<<8) | (31<<19),
                   0x38004/4,(0x1au<<26) | (height-1),0x38008/4,target>>8,0x38010/4,0x688u<<16,
                   0x28808/4,0x00CC0000,0x38018/4,2u<<30,0xC0012D00,3,2},false);
        expect_scan(fixture_surface(0x18000),{252,0,0,255});
    };
    for (bool flush : {false,true}) {
        triangle(false);
        for (auto edge : {std::array{0,16},std::array{4,12}}) { // The left edge, then the top one.
            for (auto offset : edge) st32(positions+offset,std::bit_cast<uint32_t>(-0.96875f));
            triangle(true);
            for (auto offset : edge) st32(positions+offset,std::bit_cast<uint32_t>(-1.f));
        }
        if (flush) gx2::renderer().submit_work(true);
        sample(24);
        sample(32);
        if (gx2::vk::render_scale() == 2) {
            sample_texel(cp,target,0x18000,32,0x1a,false,24);
            expect_scan(fixture_surface(0x18000),{63,189,0,255});
        }
    }
}

void scaled_aa_filter() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    const auto color = fixture_surface(0x18000);
    auto source = resources.color(color);
    const float scale = render_scale();
    if (scale > 1) {
        rec.clear(scaled_target(device,rec,source.image,source.range,scale,true),{0,0,0,1});
        scaled_drawn(source.image,source.range);
    } else rec.clear(source.image,{0,0,0,1});
    resources.written(color);
    for (unsigned i : {0,1}) {
        state.pixel_texture_set[i] = true;
        auto &tex = state.pixel_textures[i];
        tex.view_num_mips = tex.view_num_slices = 1;
        tex.component_map = 0x00010203;
    }
    state.pixel_textures[0].surface = color;
    // SAMPLE color, GATHER4 luma, then export the sample distance C3.x times C5.x.
    auto cf = [](unsigned pc, uint32_t lo, uint32_t hi) {
        gpu_word(ps+8*pc,lo); gpu_word(ps+8*pc+4,hi);
    };
    cf(0,4,(1u<<23) | (1u<<10));
    cf(1,3,8u<<26);
    cf(2,0,(0x28u<<23) | (1u<<21) | (4<<3) | (4<<6) | (5<<9));
    cf(3,(1u<<31) | 259 | (261<<13),(1<<7) | (1<<4));
    cf(4,0x10,(0x688u<<9) | (0xfu<<28)); cf(5,0x924u<<20,0);
    cf(6,0x0f | (1<<8),1 | (0x688u<<9) | (0xfu<<28)); cf(7,0x924u<<20,0);
    std::array<uint32_t,24> words{};
    words[12] = words[13] = std::bit_cast<uint32_t>(0.5f/32);
    words[14] = words[15] = std::bit_cast<uint32_t>(0.15f/32);
    words[20] = std::bit_cast<uint32_t>(24.f);
    regs.ps_size = 64;
    regs.ps_constants = words.data();
    auto draw = [&](uint32_t address, uint32_t format) {
        state.pixel_textures[1].surface = fixture_surface(format == 1 ? 0x20000 : 0x24000,format);
        state.color_buffers[0].surface = fixture_surface(address);
        raster.draw(state,4,3,0,0,0,1);
    };
    // Changing just the gather format must not leak the correction through the ALU cache.
    draw(target,0x1a);
    draw(0x28000,1);
    draw(0x2c000,0x1a);
    // A different C3.w leaves even a matching pair of textures alone.
    words[15] = 0;
    ++regs.ps_alu_gen;
    draw(0x30000,1);
    raster.flush();
    auto check = [&](uint32_t address, uint8_t red) {
        expect_rgba(rec.readback(resources.drawn_color(fixture_surface(address))),{red,0,0,255});
    };
    check(target,96);
    check(0x28000,uint8_t(std::lround(255.f*0.375f/std::max(scale,1.f))));
    check(0x2c000,96);
    check(0x30000,96);
    assert(words[12] == std::bit_cast<uint32_t>(0.5f/32));
}

// Titles measure exposure by shrinking the scene to one pixel, with sample positions chosen for the native
// sizes. A scaled small target would make them miss pixels, so the result must not depend on the scale.
void reduction_chain() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto state = triangle_state(regs);
    // SAMPLE at gl_FragCoord.xy * C0.x.
    regs.ps[2] = 1u << 8;
    auto cf = [](unsigned pc, uint32_t lo, uint32_t hi) {
        gpu_word(ps+8*pc,lo); gpu_word(ps+8*pc+4,hi);
    };
    cf(0,4,(8u<<26) | (1<<18));
    cf(1,6,1u<<23);
    cf(2,0,(0x28u<<23) | (1u<<21) | 0x688); cf(3,0,0);
    cf(4,256u<<13,(1<<7) | (1<<4));
    cf(5,(1u<<31) | (1<<10) | (256u<<13),(1<<7) | (1<<4) | (1u<<29));
    cf(6,0x10,(0x688u<<9) | (0xfu<<28)); cf(7,0x908u<<20,0);
    regs.ps_size = 64;
    uint32_t constants[1024]{};
    regs.ps_constants = constants;
    auto surface = [](uint32_t address, uint32_t size) {
        auto s = fixture_surface(address);
        s.width = s.height = size;
        gx2::calc_surface(s);
        return s;
    };
    // One texel in each 2x2 block is lit, so a quarter of it is the average.
    auto source = surface(0x20000,32);
    std::memset(ram+source.image,0,source.image_size);
    for (uint32_t y = 0; y < 32; y += 2)
        for (uint32_t x = 0; x < 32; x += 2) std::memset(ram+source.image+4*(y*source.pitch+x),252,4);
    state.pixel_texture_set[0] = true;
    auto &texture = state.pixel_textures[0];
    texture.view_num_mips = texture.view_num_slices = 1;
    texture.component_map = 0x00010203;
    constexpr uint32_t clamp = 2 | (2<<3), linear = (1u<<9) | (1u<<12);
    auto shrink = [&](const gx2::Surface &from, const gx2::Surface &to, uint32_t sampler) {
        texture.surface = from;
        state.pixel_samplers[0][0] = clamp | sampler;
        state.color_buffers[0].surface = to;
        state.viewport[2] = state.viewport[3] = float(to.width);
        state.scissor[2] = state.scissor[3] = to.width;
        constants[0] = std::bit_cast<uint32_t>(1.f/float(to.width));
        ++regs.ps_alu_gen;
        raster.draw(state,4,3,0,0,0,1);
    };
    // The bilinear pass averages each block. The nearest pass then reads one of the equal averages.
    const auto blocks = surface(0x24000,16), last = surface(0x28000,1);
    shrink(source,blocks,linear);
    shrink(blocks,last,0);
    raster.flush();
    const auto pixel = rec.readback(resources.drawn_color(last));
    if (pixel != std::vector<uint8_t>(4,63)) {
        std::fprintf(stderr,"reduction_chain: %u at scale %g, expected 63\n",pixel.at(0),double(gx2::vk::render_scale()));
        assert(false);
    }
}

// At any render scale gl_FragCoord counts guest pixels: KILLGT R0.x, C0.x keeps the columns left of C0.x.
void render_scale(latte::Processor &cp) {
    using gx2::vk::parse_render_scale;
    assert(parse_render_scale(nullptr) == 1 && parse_render_scale("0.5") == 0.5f && parse_render_scale("4") == 4);
    assert(parse_render_scale("0.7") == 1 && parse_render_scale("4.5") == 1 && parse_render_scale("2x") == 1);
    auto cf = [](unsigned pc, uint32_t lo, uint32_t hi) {
        gpu_word(ps+8*pc,lo); gpu_word(ps+8*pc+4,hi);
    };
    draw(cp,false);
    gpu_word(ps,0);
    draw(cp,true);
    constexpr unsigned wqm = 1u << 30;
    cf(0,4,8u << 26);
    cf(1,5,(8u << 26) | wqm);
    cf(2,6,(1u << 23) | (1u << 22));
    cf(3,3 << 15,(0x28u << 23) | (1u << 21) | (4 << 3) | (4 << 6) | (5 << 9));
    cf(4,(1u << 31) | (256 << 13),0x2Du << 7);
    cf(5,1u << 31,(0x19 << 7) | (1 << 4) | (2 << 21));
    cf(6,7 | (2 << 16),3 | (0x688 << 9)); cf(7,0,0);
    // Below 1x the columns next to the edge mix both sides.
    auto check = [](unsigned size, bool green, unsigned edge) {
        const auto frame = display::flip(tls_process).images[display::kTv];
        const auto scale = gx2::vk::render_scale();
        const auto expected = size < 128 && scale < 1 ? size : unsigned(size * scale);
        assert(frame.texture->extent.width == expected && frame.texture->extent.height == expected);
        const auto pixels = gx2::renderer().read_image(frame);
        assert(pixels.size() == 4*size*size);
        for (unsigned y = 0; y < size; ++y)
            for (unsigned x = 0; x < size; ++x) {
                const auto *p = &pixels[4*(y*size+x)];
                if (x <= edge - 2) assert(p[0] && !p[1]);
                if (x >= edge + 2) assert(!p[0] && p[1] == (green ? 255 : 0));
            }
    };
    submit(cp,{0x286CC/4,1 << 8, 0x30000/4,std::bit_cast<uint32_t>(15.f),0x28844/4,8,0xC0012D00,3,2});
    check(32,true,15);
    // Targets below 128 px stay native below 1x, so repeat on a cleared 128 px one.
    constexpr uint32_t wide = 0x40000, size = 128;
    auto s = fixture_surface(wide);
    s.width = s.height = size;
    gx2::calc_surface(s);
    std::memset(ram + wide,0,s.image_size);
    const auto half = std::bit_cast<uint32_t>(float(size/2));
    auto draw_wide = [&](unsigned edge) {
        submit(cp,{0x28040/4,wide >> 8,0x28060/4,(255 << 10) | 15,0x28244/4,(size << 16) | size,
                   0x2843C/4,half,0x28440/4,half,0x28444/4,half,0x28448/4,half,
                   0x30000/4,std::bit_cast<uint32_t>(float(edge)),0xC0012D00,3,2},false);
        gx2::renderer().scan_surface(s,display::kTv,size,size);
        gx2::renderer().swap();
        check(size,false,edge);
    };
    draw_wide(15);
    // Without RECOMP_LATTE_RENDER_SCALE, the host's setting changes the scale between draws, replacing
    // the target's copy. Each draw moves the edge right, so each must draw its own columns.
    if (!std::getenv("RECOMP_LATTE_RENDER_SCALE")) {
        unsigned edge = 15;
        for (const double scale : {2.0,0.5,1.0}) {
            gx2::vk::set_render_scale(scale);
            assert(gx2::vk::render_scale() == scale);
            draw_wide(edge += 16);
        }
        for (const double scale : {1.5,2.0,3.0,4.0}) {
            gx2::vk::set_render_scale(scale);
            scaled_crop(cp);
            scaled_aa_filter();
        }
        gx2::vk::set_render_scale(1);
        scaled_aa_filter();
        for (const double scale : {0.5,1.5,2.0,3.0,4.0,1.0}) {
            gx2::vk::set_render_scale(scale);
            reduction_chain();
        }
    } else {
        if (gx2::vk::render_scale() > 1) {
            scaled_crop(cp);
            scaled_aa_filter();
        }
        reduction_chain();
    }
}

void anisotropic_samplers() {
    using namespace gx2::vk;
    assert(parse_anisotropy(nullptr) == 1 && parse_anisotropy("2") == 2 && parse_anisotropy("16") == 16);
    assert(parse_anisotropy("3") == 1 && parse_anisotropy("32") == 1 && parse_anisotropy("0") == 1 &&
           parse_anisotropy("4x") == 1);
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    // Linear minification with linear mips, the same with point minification, and a depth comparison.
    const uint32_t trilinear[3] = {(1u << 9) | (1u << 12) | (2u << 17), 0, 0};
    const uint32_t point[3] = {(1u << 9) | (2u << 17), 0, 0};
    const uint32_t shadow[3] = {(1u << 9) | (1u << 12) | (2u << 17) | (VK_COMPARE_OP_LESS << 26), 0, 0};
    // Both ways a draw resolves its samplers: wraps that need a border and wraps that do not.
    for (const uint32_t wrap : {0u, 4u}) {
        auto key = [&](const uint32_t *base, bool compare = false) {
            const uint32_t words[3] = {base[0] | wrap | (wrap << 3), base[1], base[2]};
            return wrap ? resources.resolve_sampler(words,true,compare,false,false,0x00010203u,{},true).key
                        : Resources::plain_sampler_key(words,true,compare,false);
        };
        assert(anisotropy() == 1);
        const auto off = key(trilinear), plain = key(point), depth = key(shadow,true);
        set_anisotropy(12);
        assert(anisotropy() == 8);
        const auto on = key(trilinear);
        assert(!(on == off) && key(point) == plain && key(shadow,true) == depth);
        // Validation checks the anisotropic sampler against the device's limits.
        resources.sampler(on);
        resources.sampler(off);
        set_anisotropy(1);
        assert(key(trilinear) == off);
    }
}

// Guest memory for a cleared 32x32 target, drawn to and read back as the TV picture.
gx2::Surface cleared_target(uint32_t address) {
    const auto s = fixture_surface(address);
    std::memset(ram + address,0,s.image_size);
    return s;
}

std::vector<uint8_t> shown(const gx2::Surface &s) {
    gx2::renderer().scan_surface(s,display::kTv,32,32);
    gx2::renderer().swap();
    return gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
}

std::vector<bool> lit_pixels(const std::vector<uint8_t> &pixels) {
    assert(pixels.size() == 32*32*4);
    std::vector<bool> lit(32*32);
    for (unsigned i = 0; i < lit.size(); ++i) lit[i] = pixels[4*i] || pixels[4*i+1];
    return lit;
}

// A triangle inside the target is drawn filled, or as three lines when wireframe is on and the device
// can: the interior stays empty and every lit pixel is on the filled triangle's edge.
void wireframe_view(latte::Processor &cp) {
    using namespace gx2::vk;
    assert(parse_flag("1") == true && parse_flag("0") == false);
    assert(!parse_flag(nullptr) && !parse_flag("") && !parse_flag("2") && !parse_flag("on") &&
           !parse_flag("10"));
    unsigned n = 0;
    for (float v : {-0.75f,-0.75f, 0.75f,-0.75f, -0.75f,0.75f}) st32(positions+4*n++,std::bit_cast<uint32_t>(v));
    uint32_t address = 0x20000;
    auto render = [&] {
        const auto target = cleared_target(address);
        address += 0x2000;
        submit_triangle(cp,true,0,target.image,false);
        return lit_pixels(shown(target));
    };
    auto count = [](const std::vector<bool> &lit) { return std::count(lit.begin(),lit.end(),true); };
    auto near_edge = [](const std::vector<bool> &lit, int x, int y, int radius) {
        for (int v = std::max(0,y-radius); v <= std::min(31,y+radius); ++v)
            for (int u = std::max(0,x-radius); u <= std::min(31,x+radius); ++u)
                if (!lit[v*32+u]) return true;
        return false;
    };
    const bool supported = display::open_vulkan().device.enabled.fillModeNonSolid;
    // Nothing to compare with when RECOMP_LATTE_WIREFRAME=1 starts the run drawing lines.
    std::vector<bool> filled;
    if (!wireframe()) {
        filled = render();
        assert(count(filled) > 250 && !filled[0] && !filled[32*32-1]);
    }
    auto check = [&] {
        const auto drawn = render();
        if (!(supported && wireframe())) {
            assert(count(drawn) > 250 && (filled.empty() || drawn == filled));
            return;
        }
        // The outline of a triangle with 24 pixel legs is under 100 pixels.
        assert(count(drawn) > 40 && count(drawn) < 130);
        if (filled.empty()) return;
        unsigned interior = 0;
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) {
                const bool inside = filled[y*32+x] && !near_edge(filled,x,y,2);
                interior += inside;
                assert(!(inside && drawn[y*32+x]));
                assert(!drawn[y*32+x] || near_edge(filled,x,y,1));
            }
        assert(interior > 100);
    };
    check();
    for (const double on : {1.0,0.0,1.0}) {
        set_wireframe(on);
        check();
    }
    n = 0;
    for (float v : {-1.f,-1.f, 3.f,-1.f, -1.f,3.f}) st32(positions+4*n++,std::bit_cast<uint32_t>(v));
}

// Draws 0 to 2 of a frame go to separate cleared targets. The masked ones draw no color.
void draw_mask(latte::Processor &cp) {
    using namespace gx2::vk;
    assert((parse_draw_range("7") == std::pair<uint32_t,uint32_t>(7,7)));
    assert((parse_draw_range("0-12") == std::pair<uint32_t,uint32_t>(0,12)));
    assert(!parse_draw_range(nullptr) && !parse_draw_range("") && !parse_draw_range("-3") && !parse_draw_range("3-") &&
           !parse_draw_range("5-4") && !parse_draw_range("1-2-3") && !parse_draw_range("x") && !parse_draw_range("1 ") &&
           !parse_draw_range("+1") && !parse_draw_range("9999999"));
    const auto forced = parse_draw_range(std::getenv("RECOMP_LATTE_MASK_DRAWS"));
    uint32_t address = 0x20000;
    // The first frame only resets the draw count.
    shown(cleared_target(address));
    auto frame = [&](bool masking) {
        if (!forced) {
            set_mask_first(1);
            set_mask_last(1);
            set_mask_draws(masking);
        }
        gx2::Surface targets[3];
        for (auto &target : targets) {
            address += 0x2000;
            target = cleared_target(address);
            submit_triangle(cp,true,0,target.image,false);
        }
        for (unsigned i = 0; i < 3; ++i) {
            const bool masked = forced ? i >= forced->first && i <= forced->second : masking && i == 1;
            assert(draw_masked(i) == masked);
            const auto lit = lit_pixels(shown(targets[i]));
            assert(std::count(lit.begin(),lit.end(),true) == (masked ? 0 : 32*32));
        }
    };
    frame(true);
    // Without a mask every draw shows, which the check above would catch.
    if (!forced) frame(false);
}

void stream_out_gpu_resident() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder rec(device);
    Resources resources(device,rec);
    Raster raster(device,rec,resources);
    gx2::ShaderRegisters regs{};
    auto draw = triangle_state(regs);
    constexpr uint32_t output = 0x8000, other = 0xa000, direct = 0x1600;
    std::memcpy(ram+direct,ram+fs,32);
    gpu_word(direct+24,0);
    gpu_word(ps+4,(0x28u<<23) | (1u<<21) | 4 | (5<<3) | (4<<6) | (5<<9));
    draw.fetch_shader = direct;
    gx2::ShaderRegisters capture_regs{};
    auto capture = triangle_state(capture_regs);
    gx2::StreamOut stream{};
    capture_regs.stream_out = &stream;
    stream.rasterize = false;
    VkBuffer persistent{};
    for (unsigned count : {1u,2u}) {
        const uint32_t shader = 0x1800 + count*0x100;
        capture.vertex_shader = shader;
        capture_regs.vs_size = 8*(count+2);
        std::memcpy(ram+shader,ram+vs,8);
        for (unsigned i = 0; i < count; ++i) {
            gpu_word(shader+8*(i+1),1u<<15);
            gpu_word(shader+8*(i+1)+4,((0x20u+i)<<23) | (3<<12) | 1);
        }
        std::memcpy(ram+shader+8*(count+1),ram+vs+8,8);
        for (unsigned i = 0; i < count; ++i) {
            const auto base = i ? other : output;
            stream.buffers[i] = {base,112,4};
            stream.written[i] = 1;
            std::memset(ram+base,0x55,112);
            resources.guest_changed(base,112,0,0,true);
        }
        resources.begin_batch();
        auto image = resources.color(draw.color_buffers[0].surface).image;
        const auto appended = fixture_surface(target+0x4000);
        auto second = resources.color(appended).image;
        rec.clear(second,{1,0,0,1});
        draw.attrib_buffers[0] = {output+4,48,16};
        raster.draw(draw,4,3,0,0,0,1);
        raster.flush();
        rec.clear(image,{1,0,0,1});
        rec.take_activity();
        {
            NoReadbackScope no_readback;
            auto independent = triangle_state(regs);
            independent.scissor[2] = 16;
            draw.scissor[0] = draw.scissor[2] = 16;
#ifdef GX2_TEST_WRAP_PIPELINE
            std::string order;
            command_order = &order;
#endif
            raster.draw(independent,4,3,0,0,0,1);
            raster.draw(capture,4,3,0,0,0,1);
            const auto hashed = resources.geometry_stats().hashed_bytes;
            const auto slice = resources.geometry_data({output+4,40},std::as_bytes(std::span(ram+output+4,40)));
            assert(slice.offset == 4 && (!persistent || slice.buffer == persistent));
            persistent = slice.buffer;
            raster.draw(draw,4,3,0,0,0,1);
            assert(resources.geometry_stats().hashed_bytes == hashed);
            raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
            command_order = nullptr;
            assert(order == "DR");
#endif
            draw.scissor[0] = 0;
            draw.scissor[2] = 32;
            raster.draw(capture,4,3,0,0,0,1);
            draw.color_buffers[0].surface = appended;
            draw.attrib_buffers[0] = {stream.buffers[count-1].addr+52,48,16};
            raster.draw(draw,4,3,0,0,0,1);
            draw.color_buffers[0].surface = fixture_surface(target);
            raster.flush();
            const auto activity = rec.take_activity();
            std::printf("%u streams: %llu bytes read back in %llu submissions\n",count,
                        (unsigned long long)activity.readback_bytes,(unsigned long long)activity.submissions);
            assert(!activity.readback_bytes && !activity.submissions);
            assert(!activity.readback_reason_bytes[size_t(ReadbackReason::StreamOut)]);
            assert(ld32(output+4) == 0x55555555);
        }
        resources.end_batch();
        ram[output+12] = 0x37;
        rec.finish(true);
        assert(rec.take_activity().submissions == 1);
        expect_rgba(rec.readback(image),{0,255,0,255});
        expect_rgba(rec.readback(second),{0,255,0,255});
        for (unsigned i = 0; i < count; ++i) {
            const auto base = stream.buffers[i].addr;
            assert(stream.written[i] == 25);
            std::array<uint8_t,112> expected;
            expected.fill(0x55);
            if (!i) expected[12] = 0x37;
            for (unsigned v = 0; v < 6; ++v)
                for (unsigned lane = 0; lane < 2; ++lane) {
                    const auto word = ld32(positions+8*(v%3)+4*lane);
                    std::memcpy(expected.data()+4+16*v+4*lane,&word,4);
                }
            assert(!std::memcmp(ram+base,expected.data(),expected.size()));
        }
    }
    auto capture_again = [&](bool both = false) {
        for (unsigned i = 0; i < 2; ++i) {
            const auto base = i ? other : output;
            stream.buffers[i] = i && !both ? gx2::Binding{} : gx2::Binding{base,112,4};
            stream.written[i] = 1;
            std::memset(ram+base,0x55,112);
            resources.guest_changed(base,112,0,0,true);
        }
        rec.take_activity();
        raster.draw(capture,4,3,0,0,0,1);
    };
    const auto dirty = [&](uint32_t base) {
        return resources.guest_page_table().range_has_flag(base,112,gx2::PageKind::StreamOut);
    };
    const uint32_t x = ld32(positions);
    auto async_copy = [&] {
        capture_again();
        resources.request_stream_publish();
        const auto work = rec.finish(false);
        assert(resources.has_pending_stream_publishes());
        return work;
    };
    auto check_overwrite = [&] {
        const auto work = async_copy();
        ram[output+6] = 0x12;
        resources.guest_changed(output+6,1,0,0,true);
        assert(resources.has_pending_stream_publishes() && ld32(output+8) == 0x55555555);
        device.wait(work);
        resources.publish_completed_stream_outputs(work);
        uint8_t expected[4];
        std::memcpy(expected,&x,4);
        expected[2] = 0x12;
        assert(!std::memcmp(ram+output+4,expected,4) && !std::memcmp(ram+output+8,&x,4));
        assert(ld32(output+12) == 0x55555555 && !resources.has_pending_stream_publishes());
        rec.finish(true);
        const auto activity = rec.take_activity();
        assert(activity.submissions == 1 && !activity.readback_wait_ns && !activity.readback_bytes);
    };
#ifdef GX2_TEST_WRAP_PIPELINE
    capture_again();
    resources.request_stream_publish();
    fail_staging = true;
    try { rec.finish(false); assert(false); }
    catch (const Error &err) { assert(err.result == VK_ERROR_OUT_OF_DEVICE_MEMORY); }
    assert(!resources.has_pending_stream_publishes() && !dirty(output) && ld32(output+4) == 0x55555555);
#endif
    check_overwrite();
    // Growing a binding must keep a CPU patch even while the original export is in flight.
    async_copy();
    ram[output+6] = 0x12;
    resources.guest_changed(output+6,1,0,0,true);
    stream.buffers[0].size = 144;
    stream.written[0] = 13;
    raster.draw(capture,4,3,0,0,0,1);
    raster.flush();
    const auto slice = resources.stream_output({output+4,8});
    const Recorder::BufferRead read{slice.buffer,slice.offset,8};
    const auto seeded = rec.readback_buffers(std::span(&read,1),ReadbackReason::Internal);
    assert(seeded[2] == 0x12 && !std::memcmp(seeded.data()+4,&x,4));
    rec.finish(true);
    assert(ram[output+6] == 0x12);
    const auto initial = async_copy();
    stream.written[0] = 13;
    raster.draw(capture,4,3,0,0,0,1);
    resources.request_stream_publish();
    const auto appended = rec.finish(false);
    device.wait(appended);
    resources.publish_completed_stream_outputs(initial);
    assert(!std::memcmp(ram+output+4,&x,4) && ld32(output+52) == 0x55555555);
    resources.materialize_stream_input({output+52,4});
    assert(!std::memcmp(ram+output+52,&x,4) && !resources.has_pending_stream_publishes());
    assert(resources.resolve_stream_geometry({output+4,96}));
    rec.finish(true);
    assert(!rec.take_activity().readback_bytes);
    // Overwriting the exact bytes of a queued vertex fetch must wait until that draw has run.
    capture_again();
    const auto image = resources.color(draw.color_buffers[0].surface).image;
    rec.clear(image,{1,0,0,1});
    draw.attrib_buffers[0] = {output+4,48,16};
#ifdef GX2_TEST_WRAP_PIPELINE
    std::string order;
    command_order = &order;
#endif
    raster.draw(draw,4,3,0,0,0,1);
    stream.written[0] = 1;
    capture.attrib_buffers[0] = {positions+0x100,24,8};
    raster.draw(capture,4,3,0,0,0,1);
    capture.attrib_buffers[0] = {positions,24,8};
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    command_order = nullptr;
    assert(order == "RD");
#endif
    expect_rgba(rec.readback(image),{0,255,0,255});
    rec.finish(true);
    assert(!ld32(output+4));
    // An input overlapping the queued render target keeps the dispatch behind its producer.
    auto producer = triangle_state(regs);
    capture.attrib_buffers[0] = {target,24,8};
    stream.written[0] = 1;
#ifdef GX2_TEST_WRAP_PIPELINE
    order.clear();
    command_order = &order;
#endif
    raster.draw(producer,4,3,0,0,0,1);
    raster.draw(capture,4,3,0,0,0,1);
    raster.flush();
#ifdef GX2_TEST_WRAP_PIPELINE
    command_order = nullptr;
    assert(order == "RD");
#endif
    rec.finish(true);
    capture.attrib_buffers[0] = {positions,24,8};
    capture_again();
    assert(dirty(output));
    std::memset(ram+output+4,0x76,40);
    resources.guest_changed(output+4,40,0,0,true);
    assert(!dirty(output) && !rec.take_activity().readback_bytes);
    rec.finish(true);
    assert(ld32(output+4) == 0x76767676);

    capture_again();
    ram[output+6] = 0x12;
    resources.guest_changed(output+6,1,0,0,true);
    uint8_t patched[4];
    std::memcpy(patched,&x,4);
    patched[2] = 0x12;
    assert(!dirty(output) && !std::memcmp(ram+output+4,patched,4));
    assert(!std::memcmp(ram+output+8,&x,4) && ld32(output+12) == 0x55555555);
    assert(rec.take_activity().submissions == 1);

    gx2::Texture tex{};
    tex.surface = fixture_surface(output);
    tex.view_num_mips = tex.view_num_slices = 1;
    resources.sample(tex);
    capture_again(true);
    const auto before_materialize = resources.guest_page_table().page_dirty_epoch(output);
    auto sampled = resources.sample(tex);
    assert(resources.guest_page_table().page_dirty_epoch(output) > before_materialize);
    assert(!dirty(output) && dirty(other) && !std::memcmp(ram+output+4,&x,4));
    assert(ld32(other+4) == 0x55555555);
    auto texels = rec.readback(sampled.image);
    assert(!std::memcmp(texels.data()+4,&x,4));
    resources.index_data({other+4,4,1},[&] {
        assert(!dirty(other) && !std::memcmp(ram+other+4,&x,4));
        return ConvertedIndices{{0}};
    });

    capture_again();
    resources.geometry_data({output-4,48},std::as_bytes(std::span(ram+output-4,48)));
    assert(!dirty(output) && !std::memcmp(ram+output+4,&x,4));
    assert(rec.take_activity().submissions == 1);

    capture_again();
    resources.bucket_acquired(output,112);
    rec.finish(true);
    assert(!dirty(output) && ld32(output+4) == 0x55555555);
    capture_again();
    stream.buffers[0].size = 160;
    raster.draw(capture,4,3,0,0,0,1);
    stream.buffers[0] = {output+100,60,4};
    stream.written[0] = 0;
    raster.draw(capture,4,3,0,0,0,1);
    assert(!rec.take_activity().submissions);
    rec.finish(true);
    for (unsigned offset : {4u,52u,100u}) assert(!std::memcmp(ram+output+offset,&x,4));

    // Relative register selection prevents static export reflection. Only shader-marked words may change.
    capture.vertex_shader = 0x1b00;
    capture_regs.vs_size = 24;
    std::memcpy(ram+capture.vertex_shader,ram+0x1900,24);
    gpu_word(capture.vertex_shader+8,(1u<<15) | (1u<<22));
    check_overwrite();
    capture_again();
    ram[output+12] = 0x61;
    rec.finish(true);
    assert(!std::memcmp(ram+output+4,&x,4) && ram[output+12] == 0x61);
#ifdef GX2_TEST_WRAP_PIPELINE
    capture_again();
    rec.finish(false);
    stream.buffers[0].size = 256;
    raster.draw(capture,4,3,0,0,0,1);
    fail_staging = true;
    try { rec.reserve_stage(2u<<20); assert(false); }
    catch (const Error &err) { assert(err.result == VK_ERROR_OUT_OF_DEVICE_MEMORY); }
    rec.finish(true);
    assert(!std::memcmp(ram+output+4,&x,4) && ld32(output+52) == 0x55555555);
#endif
}

void async_stream_capture() {
    using namespace gx2::vk;
    constexpr uint32_t address = 0x8000, saved = 0x4100, capture = 0x1800, replay = 0x1a00;
    constexpr uint32_t r = 0x38000+320*28;
    latte::Processor cp(mapped_memory,[] { return uint64_t(0); },latte::render_draw,latte::invalidate_textures,
                        latte::wait_work,latte::sample_occlusion,latte::submit_work,latte::completed_work,
                        latte::invalidate_texture_cache,latte::queue_occlusion,latte::stream_callbacks());
    cp.write(0x287A0,255);
    cp.write(0x2823C,UINT32_MAX);
    CafeUiPerformance activity{};
    frame_stats.poll(true,activity);
    submit_triangle(cp,false);
    const auto before = latte::submit_work(true);
    std::memcpy(ram+capture,ram+vs,8);
    gpu_word(capture+8,1u<<15);
    gpu_word(capture+12,(0x21u<<23) | (3<<12) | 1);
    std::memcpy(ram+capture+16,ram+vs+8,8);
    std::memcpy(ram+replay,ram+fs,32);
    gpu_word(replay+24,0);
    std::memset(ram+address,0x55,64);
    st32(saved,0xDEADBEEF);
    auto commands = triangle_commands(true);
    commands.resize(commands.size()-3);
    commands.insert(commands.end(),{
        0x28858/4,capture>>8, 0x2885C/4,3, 0x28AB0/4,1, 0x28B20/4,2,
        0x28AE0/4,15, 0x28AE4/4,4, 0x28AE8/4,address>>8, 0xC0043400,0x100,0,0,1,0,
        0x28238/4,0, 0x28840/4,0, 0x28844/4,0, 0xC0012D00,3,2,
        0xC0043400,0x107,saved|2,0,0,0, 0x28AB0/4,0, 0x28238/4,15,
        0x28858/4,vs>>8, 0x2885C/4,2, 0x28840/4,ps>>8, 0x28844/4,1, 0x28894/4,replay>>8,
        r/4,address+4, (r+4)/4,47, (r+8)/4,16<<8, 0x28B28/4,1, 0x28B30/4,4,
        0xC0043B00,1,saved|2,0,0x28B2C/4,0, 0xC0012D01,0,66});
    for (auto &word : commands) word = __builtin_bswap32(word);
    uint64_t stamp;
    assert(cp.submit({reinterpret_cast<const uint8_t *>(commands.data()),commands.size()*4},0x20200000,stamp));
    {
        NoReadbackScope scope;
        assert(cp.run(200) == latte::Result::Idle && cp.last_draw.count == 3);
        assert(ld32(saved) == 0xDEADBEEF && ld32(address+4) == 0x55555555);
        ++frame;
        assert(latte::present_scans(cp));
        const auto work = latte::submit_work(false);
        assert(work == before+1 && latte::has_pending_stream_publishes());
        cp.assign_unsubmitted(work);
        cp.publish_completed_writes(work-1);
        assert(ld32(saved) == 0xDEADBEEF && ld32(address+4) == 0x55555555);
        display::open_vulkan().device.wait(work);
        cp.publish_completed_writes(work);
        assert(!cp.has_pending_writes() && !latte::has_pending_stream_publishes() && ld32(saved) == 13);
        latte::swap_frame();
    }
    frame_stats.poll(true,activity);
    assert(activity.frames == 1 && !activity.readback && !activity.downloaded);
    std::array<uint8_t,64> expected;
    expected.fill(0x55);
    for (unsigned n = 0; n < 3; ++n) {
        const uint32_t xy[]{ld32(positions+8*n),ld32(positions+8*n+4)};
        std::memcpy(expected.data()+4+n*16,xy,8);
    }
    assert(!std::memcmp(ram+address,expected.data(),expected.size()));
    expect_rgba(gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]),{0,255,0,255});

    // Saving over resident vertex data must affect a later fetch, even before the next explicit submit.
    cp.write(0x8960,std::bit_cast<uint32_t>(3.f));
    constexpr uint32_t red = 0x1c00;
    gpu_word(red,0);
    gpu_word(red+4,(0x28u<<23) | (1u<<21) | 5 | (4<<3) | (4<<6) | (5<<9));
    submit(cp,{0xC0043400,7,address+4,0,0,0, 0x28840/4,red>>8, 0xC0012D00,3,2});
    assert(!cp.has_pending_writes());
    expect_rgba(gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]),{0,255,0,255});

    // In the opposite order, the later export owns the word.
    cp.write(0x8960,0xBAADF00D);
    submit(cp,{0xC0043400,7,address+4,0,0,0, 0x28858/4,capture>>8, 0x2885C/4,3, 0x28894/4,fs>>8,
               r/4,positions, (r+4)/4,23, (r+8)/4,8<<8, 0x28AB0/4,1, 0xC0043400,0x100,0,0,1,0,
               0x28238/4,0, 0x28840/4,0, 0x28844/4,0, 0xC0012D00,3,2,
               0xC0043400,0x107,saved|2,0,0,0},false);
    latte::wait_work();
    cp.publish_completed_writes();
    assert(!std::memcmp(ram+address,expected.data(),expected.size()));

    // Scanout snapshots guest memory after the counter save even without another draw.
    cp.write(0x8960,0xFF0000FF);
    submit(cp,{0xC0043400,7,target,0,0,0});
    const auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels.size() == 32*32*4 && pixels[0] == 255 && !pixels[1] && !pixels[2] && pixels[3] == 255);
}

void stream_capture(latte::Processor &cp) {
    constexpr uint32_t address = 0x8000, saved = 0x4100;
    // VTX_FETCH can write R1 with every semantic disabled.
    constexpr uint32_t fetch_xy = (0x1Eu << 22) | 1 << 12 | 4 << 15 | 5 << 18;
    gpu_word(fs+20,fetch_xy | 1);
    auto direct = triangle_commands(true);
    direct.insert(direct.end()-3,{0x288E0/4,UINT32_MAX});
    submit(cp,direct);
    const auto direct_pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(direct_pixels.size() == 32*32*4);
    for (size_t k = 0; k < direct_pixels.size(); k += 4) assert(direct_pixels[k+1] == 255);
    gpu_word(fs+20,fetch_xy);
    draw(cp,false);
    uint32_t end = (0x28u << 23) | (1u << 21) | (1 << 3) | (4 << 6) | (5 << 9);
    gpu_word(vs + 8, 1 << 15);
    gpu_word(vs + 12, (0x21u << 23) | (3 << 12) | 1); // stream 1, R1.xy
    gpu_word(vs + 16, 60 | (1 << 13) | (1 << 15)); gpu_word(vs + 20, end);
    memset(ram + address, 0x55, 64);
    submit(cp, {0x2885C/4, 3, 0x28AB0/4, 1, 0x28B20/4, 2,
                0x28AE0/4, 15, 0x28AE4/4, 4, 0x28AE8/4, address >> 8,
                0xC0043400, 0x100, 0, 0, 1, 0,
                0x28238/4, 0, 0x28840/4, 0, 0x28844/4, 0, 0xC0012D00, 3, 2,
                0xC0043400, 0x107, saved | 2, 0, 0, 0});
    assert(ld32(saved) == 13 && cp.read(0x28AEC) == 13);
    for (unsigned n = 0; n < 3; n++) {
        uint32_t xy[2];
        memcpy(xy, ram + address + 4 + n*16, 8);
        assert(xy[0] == ld32(positions + 8*n) && xy[1] == ld32(positions + 8*n + 4));
        assert(ld32(address + 12 + n*16) == 0x55555555 && ld32(address + 16 + n*16) == 0x55555555);
    }
    submit(cp, {0xC0012D00, 3, 2, 0x28AB0/4, 0});
    assert(cp.read(0x28AEC) == 13 && ld32(address) == 0x55555555 && ld32(address+52) == 0x55555555);
    gpu_word(vs + 8, 60 | (1 << 13) | (1 << 15)); gpu_word(vs + 12, end);
    // Replay the capture through a no-swap fetch and GX2's opaque-count packet sequence.
    gpu_word(fs + 24, 0);
    gpu_word(ps,0); gpu_word(ps+4,(0x28u << 23) | (1u << 21) | 4 | (5 << 3) | (4 << 6) | (5 << 9));
    uint32_t r = 0x38000 + 320*28;
    submit(cp, {0x28238/4,15, 0x2885C/4,2, 0x28840/4,ps >> 8, 0x28844/4,1,
                r/4,address+4, (r+4)/4,47, (r+8)/4,16 << 8, 0x28B28/4,1, 0x28B30/4,4,
                0xC0043B00,1,saved | 2,0,0x28B2C/4,0, 0xC0012D01,0,66});
    assert(cp.last_draw.count == 3);
    auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    for (size_t i = 0; i < pixels.size(); i += 4) assert(!pixels[i] && pixels[i+1] == 255);
    gpu_word(fs + 24, 2u << 16);
    draw(cp, false);
    std::vector<uint32_t> cmds{0xC0014600,0x320,0x4403, 0x28AB0/4,1, 0x28B20/4,15, 0x2885C/4,6};
    for (unsigned slot = 0; slot < 4; ++slot) {
        // Exercise every ELEM_SIZE on a direct single-register stream write.
        gpu_word(vs+8*(slot+1), (1u << 15) | (slot << 30));
        gpu_word(vs+8*(slot+1)+4, ((0x20u+slot) << 23) | (1 << 12));
        uint32_t reg = 0x28AD0 + slot*16, addr = 0x8800 + slot*256;
        cmds.insert(cmds.end(), {reg/4,3u, (reg+4)/4,1, 0xC0017200,slot,addr >> 8,
                                 0xC0043400,slot << 8,0,0,0,0});
    }
    gpu_word(vs+40,60 | (1 << 13) | (1 << 15)); gpu_word(vs+44,end);
    cmds.insert(cmds.end(), {0xC0012D00,3,2, 0xC0012D00,3,2, 0xC0014600,0x320,0x4413, 0x28AB0/4,0});
    submit(cp,cmds);
    assert(ld64(0x4410)-ld64(0x4400) == 2 && ld64(0x4418)-ld64(0x4408) == 1);
    assert(ld64(0x4410) >> 63 && ld64(0x4418) >> 63);
    for (unsigned slot = 0; slot < 4; ++slot) {
        uint32_t raw;
        memcpy(&raw,ram+0x8800+256*slot+4,4);
        assert(raw == ld32(positions+8) && cp.read(0x28ADC+16*slot) == 3);
    }
    // Two lanes in one export share a one-word stride. The tail has a single writer.
    gpu_word(vs+8,1u << 15); gpu_word(vs+12,(0x20u << 23) | (3u << 12) | 1u);
    gpu_word(vs+16,60 | (1 << 13) | (1 << 15)); gpu_word(vs+20,end);
    memset(ram+address,0x55,20);
    submit(cp,{0x2885C/4,3, 0x28AB0/4,1, 0x28B20/4,1, 0x28AD0/4,4, 0x28AD4/4,1,
               0x28AD8/4,address >> 8, 0xC0043400,0,0,0,0,0, 0xC0012D00,3,2, 0x28AB0/4,0});
    assert(cp.read(0x28ADC) == 3);
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t word;
        std::memcpy(&word,ram+address+4*i,4);
        assert((i < 3 && word == ld32(positions+8*i)) || (i && word == ld32(positions+8*i-4)));
    }
    assert(ld32(address+16) == 0x55555555);
    // The second export overlaps the next vertex's first word. It can reach
    // beyond the filled size but must stop at the end of the buffer.
    gpu_word(vs+8,1u << 15); gpu_word(vs+12,(0x20u << 23) | (1u << 12));
    gpu_word(vs+16,1u << 15); gpu_word(vs+20,(0x20u << 23) | (2u << 12) | 1u);
    gpu_word(vs+24,60 | (1 << 13) | (1 << 15)); gpu_word(vs+28,end);
    for (uint32_t capacity : {3u,4u}) {
        memset(ram+address,0x55,20);
        submit(cp,{0x2885C/4,4, 0x28AB0/4,1, 0x28B20/4,1, 0x28AD0/4,capacity, 0x28AD4/4,1,
                   0x28AD8/4,address >> 8, 0xC0043400,0,0,0,0,0, 0xC0012D00,3,2, 0x28AB0/4,0});
        assert(cp.read(0x28ADC) == 3);
        for (unsigned i = 0; i < capacity; ++i) {
            const auto expected = ld32(positions + (i ? 8*i-4 : 0));
            assert(!memcmp(ram+address+4*i,&expected,4));
        }
        assert(ld32(address+4*capacity) == 0x55555555);
    }
    gpu_word(vs + 8,60 | (1 << 13) | (1 << 15)); gpu_word(vs + 12,end);
    draw(cp,false);
    // Capture into the interior of the red target. Each stride preserves one
    // GPU-written texel. Reading the same scan target must see the patch.
    gpu_word(vs+8,1 << 15); gpu_word(vs+12,(0x20u << 23) | (1 << 12));
    gpu_word(vs+16,60 | (1 << 13) | (1 << 15)); gpu_word(vs+20,end);
    submit(cp,{0x2885C/4,3, 0x28AB0/4,1, 0x28B20/4,1, 0x28AD0/4,6, 0x28AD4/4,2,
               0x28AD8/4,(target+256) >> 8, 0xC0043400,0,0,0,0,0, 0x28238/4,0,
               0xC0012D00,3,2});
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    for (unsigned i = 0; i < 32*32; ++i) {
        uint32_t expected = i >= 64 && i < 70 && !(i&1) ? ld32(positions+(i-64)*4) : 0xFF0000FF;
        assert(!memcmp(pixels.data()+4*i,&expected,4));
        assert(!memcmp(ram+target+4*i,&expected,4));
    }
    // A 3D transfer selects Z within layer zero. Keep independent colors in
    // two slices and read the first export back from the GPU on the next draw.
    constexpr uint32_t volume = 0xC000, cb_address = 0xB000;
    auto &cb = *reinterpret_cast<gx2::ColorBuffer *>(ram + cb_address);
    cb = {};
    cb.surface.dim = 2;
    cb.surface.depth = 2;
    cb.surface.mip_levels = 1;
    cb.surface.width = cb.surface.height = cb.surface.pitch = 8;
    cb.surface.format = 0x1A;
    cb.surface.tile_mode = 16;
    cb.surface.image = volume;
    cb.surface.image_size = gx2::surface_level_info(cb.surface, 0).size;
    for (unsigned slice = 0; slice < 2; ++slice) {
        cb.view_first_slice = slice;
        float color[4] = {float(!slice), float(slice), 0, 1};
        gx2::renderer().clear_color(cb_address, color);
    }
    for (unsigned slice : {1u,0u}) {
        memset(ram + volume, 0x55, cb.surface.image_size);
        submit(cp,{0x28AD8/4,(volume >> 8) + slice, 0xC0043400,0,0,0,0,0, 0xC0012D00,3,2});
        for (unsigned i = 0; i < 128; ++i) {
            unsigned z = i / 64, texel = i % 64;
            uint32_t expected = (z || !slice) && texel < 6 && !(texel & 1)
                ? ld32(positions + texel*4) : z ? 0xFF00FF00 : 0xFF0000FF;
            assert(!memcmp(ram + volume + i*4, &expected, 4));
        }
    }
    // Sparse exports into packed float depth also update stencil. Clearing
    // guest RAM between draws makes the second pass depend on both GPU planes.
    constexpr uint32_t z_address = 0xC800, db_address = 0xB100;
    auto &db = *reinterpret_cast<gx2::DepthBuffer *>(ram + db_address);
    db = {};
    db.surface = cb.surface;
    db.surface.dim = db.surface.depth = 1;
    db.surface.height = 16;
    db.surface.format = 0x12;
    db.surface.image = z_address;
    db.surface.image_size = gx2::surface_level_info(db.surface, 0).size;
    gx2::renderer().clear_depth(db_address, 0.5f, 0xA5, 3);
    for (unsigned block = 0; block < 2; ++block) {
        memset(ram + z_address, 0x55, db.surface.image_size);
        submit(cp,{0x28AD8/4,(z_address >> 8) + block, 0xC0043400,0,0,0,0,0, 0xC0012D00,3,2});
        for (unsigned i = 0; i < 128; ++i) {
            unsigned texel = i % 64;
            uint32_t expected = i/64 <= block && texel < 6 && !(texel & 1) ?
                ld32(positions + texel*4) : 0xA5E00000;
            assert(!memcmp(ram + z_address + i*4, &expected, 4));
        }
    }
    db.surface.height = 8;
    db.surface.tile_mode = 2;
    db.surface.image = 0xD000;
    db.surface.image_size = gx2::surface_level_info(db.surface, 0).size;
    gx2::renderer().clear_depth(db_address, 0.5f, 0xA5, 3);
    submit(cp,{0x28AD8/4,0xD0, 0xC0043400,0,0,0,0,0, 0xC0012D00,3,2});
    gx2::Surface linear = db.surface;
    linear.tile_mode = 16;
    linear.image = 0xD400;
    assert(gx2::renderer().copy_depth(db.surface, 0, linear, 0, 12, {0,0,8,8}));
    for (unsigned i = 0; i < 64; ++i) {
        // Physical elements 0, 2, 4 occupy (0,0), (0,1), (2,0) in DB order.
        uint32_t expected = i == 0 ? ld32(positions) : i == 8 ? ld32(positions + 8) :
                            i == 2 ? ld32(positions + 16) : 0xA5E00000;
        assert(!memcmp(ram + linear.image + i*4, &expected, 4));
    }
    submit(cp,{0x28AB0/4,0});
    gpu_word(vs+8,60 | (1 << 13) | (1 << 15)); gpu_word(vs+12,end);
    draw(cp,false);
}

// A draw that assembles a primitive sets every stream-out filled size, disabled buffers included, to
// the buffer offset plus what the draw wrote. One that assembles none leaves them. Expects a vertex
// shader that streams one word per vertex.
void stream_filled_sizes(latte::Processor &cp) {
    constexpr uint32_t stream = 0x8800, saved = 0x8A00;
    auto save = [&](uint32_t slot) {
        submit(cp,{0xC0043400,(slot << 8) | 7,saved,0,0,0});
        uint32_t value;
        std::memcpy(&value,ram+saved,4);
        return value;
    };
    auto run = [&](uint32_t count) {
        submit(cp,{0x28AB0/4,1, 0x28B20/4,1, 0x28AD0/4,64, 0x28AD4/4,1, 0x28AD8/4,stream>>8,
                   0xC0012D00,count,2});
    };
    submit(cp,{0xC0043400,0,0,0,0,0, 0xC0043400,1u << 8,0,0,0,0});
    run(3);
    assert(save(0) == 3);
    submit(cp,{0xC0043400,0,0,0,0,0});
    run(2);
    assert(save(0) == 3);
    cp.write(0x8964,5);
    run(3);
    assert(save(0) == 3 && save(1) == 0);
    cp.write(0x8964,5);
    submit(cp,{0x28B20/4,0, 0xC0012D00,2,2});
    assert(save(1) == 5);
    submit(cp,{0xC0012D00,3,2});
    assert(save(0) == 3 && save(1) == 0);
    submit(cp,{0x28AB0/4,0});
}

void stream_statistics(latte::Processor &cp) {
    draw(cp,false);
    constexpr uint32_t stream = 0x8800;
    auto measure = [&](uint64_t needed) {
        submit(cp,{0xC0014600,0x320,0x4403, 0x28AB0/4,1, 0x28B20/4,1,
                   0x28AD0/4,1, 0x28AD4/4,1, 0x28AD8/4,stream>>8,
                   0xC0043400,0,0,0,0,0, 0xC0012D00,3,2,
                   0xC0014600,0x320,0x4413, 0x28AB0/4,0});
        assert(ld64(0x4410)-ld64(0x4400) == needed && ld64(0x4418) == ld64(0x4408));
    };
    measure(0);
    gpu_word(vs+8,1u<<15);
    gpu_word(vs+12,(0x20u<<23) | (1u<<12));
    gpu_word(vs+16,60 | (1<<13) | (1<<15));
    gpu_word(vs+20,(0x28u<<23) | (1u<<21) | (1<<3) | (4<<6) | (5<<9));
    cp.write(0x2885C,3);
    measure(1);
    stream_filled_sizes(cp);
}

void geometry_rings(latte::Processor &cp, bool high = false) {
    constexpr unsigned es = 0x1800, gs = 0x1A00, copy = 0x1C00;
    const unsigned input = high ? 0x1e000 : 0x9000, input_stride = high ? 1024 : 4;
    const unsigned input_blocks = high ? (input_stride*4*6)/256 : 1;
    const unsigned output = high ? 0x26000 : 0xa000, stride = high ? 0x5000 : 12;
    const unsigned ring_blocks = high ? (stride*4*2)/256 : 1;
    constexpr uint32_t rgba = 0x688, eop = 1u << 21;
    auto cf = [](unsigned base, unsigned pc, uint32_t lo, uint32_t hi) {
        gpu_word(base+8*pc,lo); gpu_word(base+8*pc+4,hi);
    };
    auto fetch = [&](unsigned base, unsigned pc, unsigned component, unsigned dst) {
        cf(base,pc,(159 << 8) | (2 << 5) | (component << 24), (0x23u << 22) | (rgba << 9) | dst);
        cf(base,pc+1,0,0);
    };
    cf(es,0,0,0x13u << 23);
    cf(es,1,(3u << 30) | (1 << 15),(0x26u << 23) | eop | 0xFFFF);
    for (unsigned i = 0; i < 3; i++) {
        cf(gs,i*4,14+2*i,2u << 23);
        fetch(gs,14+2*i,i == 2 ? 3 : i,2);
        cf(gs,i*4+1,(1u << 30) | 22,8u << 26);
        cf(gs,i*4+2,(3u << 30) | (2 << 15) | (4*i),(0x26u << 23) | 0xFFFF);
        cf(gs,i*4+3,0,(i == 2 ? 0x16u : 0x15u) << 23);
    }
    cf(gs,12,0,(0x17u << 23) | eop);
    cf(gs,22,(1u << 31) | 128,(0x19 << 7) | (1 << 4) | (2 << 21) | (2 << 29));
    constexpr unsigned depth = 0x3E800000;
    gpu_word(0xC000, depth);
    cf(copy,0,4,2u << 23);
    fetch(copy,4,0,1);
    cf(copy,1,1 << 15,(0x20u << 23) | (1 << 12));
    cf(copy,2,60 | (1 << 13) | (1 << 15),(0x28u << 23) | rgba | eop);
    cf(ps,0,0,(0x28u << 23) | eop | 4 | (5 << 3) | (4 << 6) | (5 << 9));
    memset(ram+input,0xCA,input_blocks*256); memset(ram+output,0xDA,ring_blocks*256); memset(ram+0xB000,0xEA,256);
    if (high) {
        std::copy_n(MEM(positions),24,MEM(positions+24));
        st32(positions+24,std::bit_cast<uint32_t>(-2.f));
        const uint32_t resource = 0x38000 + 320*28;
        submit(cp,{(resource+4)/4,47},false);
    }
    submit(cp,{0x28A40/4,3, 0x28A6C/4,2, 0x28880/4,es >> 8, 0x28884/4,2,
               0x2886C/4,gs >> 8, 0x28870/4,23, 0x28858/4,copy >> 8, 0x2885C/4,6,
               0x289C0/4,0xC0, 0x281C0/4,1,
               0x8C40/4,input >> 8, 0x8C44/4,input_blocks, 0x8C48/4,output >> 8, 0x8C4C/4,ring_blocks,
               0x288A8/4,input_stride, 0x288AC/4,stride, 0x288C8/4,4,
               0x28AB0/4,1, 0x28B20/4,1, 0x28AD0/4,64, 0x28AD4/4,1, 0x28AD8/4,0xB0,
               0xC0043400,0,0,0,0,0, 0xC0012D00,high ? 6u : 3u,2});
    assert(cp.read(0x28ADC) == (high ? 6u : 3u));
    auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    for (unsigned i = 0; i < 3; i++) {
        uint32_t xy[2];
        const auto *vertex = ram+input+input_stride*4*i;
        memcpy(xy,vertex,8);
        assert(xy[0] == ld32(positions+8*i) && xy[1] == ld32(positions+8*i+4));
        uint32_t z;
        memcpy(&z, ram+output+16*i+8, 4);
        assert(z == depth && !memcmp(vertex,ram+output+16*i,8));
        assert(!memcmp(vertex+12,ram+output+16*i+12,4) && !memcmp(ram+0xB000+4*i,xy,4));
    }
    assert(pixels.size() == 4096);
    for (size_t i = 0; i < pixels.size(); i += 4) assert(!pixels[i] && pixels[i+1] == 255);
    if (high) {
        CafeUiPerformance sample{};
        gx2::vk::frame_stats.poll(true,sample);
        // Allow both initial rings, one marker per output vertex and less than a second input ring.
        const auto initial = (input_blocks+ring_blocks)*256 + (stride/4)*2*4;
        assert(sample.frames == 1 && sample.uploaded < initial + input_blocks*256);
        assert(ld32(input+input_stride*4-4) == 0xcacacaca);
        uint32_t ring_x, stream_x;
        memcpy(&ring_x,MEM(output+stride*4),4);
        memcpy(&stream_x,MEM(0xb000+12),4);
        assert(ring_x == ld32(positions+24) && stream_x == ring_x);
        assert(ld32(output+stride*4-4) == 0xdadadada && ld32(0xb000+24) == 0xeaeaeaea);
        return;
    }
    // Nine triangle-adjacency inputs wrap the 16-vertex ES ring and the
    // five-primitive GS ring independently. Read inputs 3,4,5 from R1.xyz.
    for (unsigned i = 0; i < 3; ++i)
        gpu_word(gs + 8*(14+2*i), (159 << 8) | (2 << 5) | (1 << 16) | (i << 24));
    constexpr unsigned attr = 0xC400, resource = 0x38000 + 320*28;
    for (unsigned i = 0; i < 54; ++i) {
        st32(attr+8*i,std::bit_cast<uint32_t>(float(i)));
        st32(attr+8*i+4,0);
    }
    submit(cp,{resource/4,attr, (resource+4)/4,54*8-1, 0x8958/4,12, 0xC0043400,0,0,0,0,0,
               0xC0012D00,54,2});
    assert(cp.read(0x28ADC) == 27);
    latte::wait_work();
    for (unsigned i = 0; i < 27; ++i) {
        float x;
        memcpy(&x,ram+0xB000+4*i,4);
        assert(x == float(6*(i/3)+3+i%3));
    }
    for (unsigned i = 38; i < 54; ++i) {
        float x;
        memcpy(&x,ram+input+16*(i%16),4);
        assert(x == float(i));
    }
    assert(ram[input+256] == 0 && ram[output+240] == 0xDA);
    // A restart index ends the primitive in progress, so the second primitive starts at vertex 6.
    const uint16_t indices[] = {0,1,2,3,4,5,0xFFFF,6,7,8,9,10,11};
    memcpy(ram+0x4700,indices,sizeof indices);
    submit(cp,{0x28A94/4,1, 0x2840C/4,0xFFFF, 0xC0043400,0,0,0,0,0,
               0xC0002A00,0, 0xC0032B00,0x4700,0,uint32_t(std::size(indices)),0});
    assert(cp.read(0x28ADC) == 6);
    latte::wait_work();
    for (unsigned i = 0; i < 6; ++i) {
        float x;
        memcpy(&x,ram+0xB000+4*i,4);
        assert(x == float(6*(i/3)+3+i%3));
    }
    submit(cp,{0x28A40/4,0, 0x28AB0/4,0, 0x28A94/4,0});
    draw(cp,false);
}

void sample_edge(latte::Processor &cp, uint32_t source = target, bool samples_only = false) {
    constexpr uint32_t rgba = 0x688;
    scan_address = 0x18000;
    gpu_word(ps, 3);
    gpu_word(ps + 4, (8u << 26) | (3 << 18));
    gpu_word(ps + 8, 7);
    gpu_word(ps + 12, 1u << 23);
    gpu_word(ps + 16, 0);
    gpu_word(ps + 20, (0x28u << 23) | (1 << 21) | rgba);
    for (unsigned k = 0; k < 4; k++) {
        gpu_word(ps + 24 + 8*k, 256 | (k << 10) | (k == 3 ? 1u << 31 : 0));
        gpu_word(ps + 28 + 8*k, (0x19 << 7) | (1 << 4) | (k << 29));
    }
    gpu_word(ps + 56, 3);
    gpu_word(ps + 60, rgba << 9);
    gpu_word(ps + 64, rgba << 20);
    std::vector<uint32_t> setup{
        0x28844/4, 9, 0x28C04/4, 0, 0x28040/4, scan_address >> 8,
        0x280A0/4, 0x1A << 2, 0x38000/4, 6 | (3 << 8) | (31 << 19),
        0x38004/4, (0x1Au << 26) | 31, 0x38008/4, source >> 8,
        0x38010/4, rgba << 16, 0x38014/4, 2, 0x38018/4, 2u << 30,
        0x30000/4, 15, 0x30004/4, 16};
    unsigned greens = 0;
    bool green_zero = false;
    for (unsigned sample = 0; sample < 4; sample++) {
        // Mii Maker's two LDs use xy0z and xy0w. The unused source and the
        // swizzled Z coordinate must not pick the sample.
        const bool use_w = sample & 1;
        gpu_word(ps + 64, (8u | (4 << 6) | ((use_w ? 3u : 2u) << 9)) << 20);
        setup.insert(setup.end(), {0x30008/4, use_w ? 0u : sample, 0x3000C/4, use_w ? sample : 0u,
                                    0xC0012D00, 3, 2});
        submit(cp, setup);
        setup.clear();
        auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 32*32*4);
        assert((pixels[0] == 255 && !pixels[1]) || (!pixels[0] && pixels[1] == 255));
        greens += pixels[1] == 255;
        if (!sample) green_zero = pixels[1] == 255;
    }
    assert(greens > 0 && greens < 4);
    if (samples_only) return;
    // Read unit 0 twice in one draw. LD writes sample 0's red to R1.x,
    // and SAMPLE writes the resolved green from the same texel to R1.y.
    constexpr uint32_t mixed_ps = 0x1C00;
    memcpy(ram + mixed_ps, ram + ps, 72);
    gpu_word(mixed_ps + 12, (1u << 23) | (1u << 10));
    gpu_word(mixed_ps + 16, 1u << 15);
    gpu_word(mixed_ps + 20, (0x28u << 23) | (1u << 21) | (1u << 3) | (4u << 6) | (5u << 9));
    gpu_word(mixed_ps + 56, 3);
    gpu_word(mixed_ps + 60, 1u | ((7u << 3 | 7u << 6 | 7u << 9) << 9));
    gpu_word(mixed_ps + 64, (1u << 3 | 4u << 6 | 4u << 9) << 20);
    gpu_word(mixed_ps + 72, 0x10);
    gpu_word(mixed_ps + 76, 1u | ((7u | 1u << 3 | 7u << 6 | 7u << 9) << 9) | (0xFu << 28));
    gpu_word(mixed_ps + 80, (2u | 3u << 3 | 4u << 6 | 4u << 9) << 20);
    submit(cp, {0x28840/4, mixed_ps >> 8, 0x28844/4, 11,
                0x30008/4, std::bit_cast<uint32_t>(15.5f/32), 0x3000C/4, std::bit_cast<uint32_t>(16.5f/32),
                0xC0012D00, 3, 2});
    const auto mixed_pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    const int expected_red = green_zero ? 0 : 255;
    const int expected_green = (greens * 255 + 2) / 4;
    assert(mixed_pixels.size() == 32*32*4);
    for (size_t i = 0; i < mixed_pixels.size(); i += 4) {
        assert(mixed_pixels[i] == expected_red && std::abs(mixed_pixels[i+1] - expected_green) <= 1);
        assert(mixed_pixels[i+2] == 0 && mixed_pixels[i+3] == 255);
    }
    printf("MSAA unit 0 LD + resolved SAMPLE passed (RGBA %u %u %u %u)\n",
           mixed_pixels[0], mixed_pixels[1], mixed_pixels[2], mixed_pixels[3]);
    constexpr uint32_t blue = 0x1600;
    gpu_word(blue, 0);
    gpu_word(blue+4, (0x28u << 23) | (1u << 21) | 4 | (4 << 3) | (5 << 6) | (5 << 9));
    submit(cp, {0x28040/4,target >> 8, 0x28080/4,1 | (1 << 13), 0x280A0/4,(0x1A << 2) | (2 << 18),
                0x28C04/4,2, 0x28840/4,blue >> 8, 0x28844/4,1, 0xC0012D00,3,2});
    gpu_word(ps + 64, rgba << 20);
    for (unsigned first : {0,1}) {
        unsigned green = 0;
        for (unsigned layer = first; layer < 2; ++layer) {
            for (unsigned sample = 0; sample < 4; ++sample) {
                submit(cp, {0x28040/4,scan_address >> 8, 0x28080/4,0, 0x280A0/4,0x1A << 2, 0x28C04/4,0,
                            0x28840/4,ps >> 8, 0x28844/4,9, 0x38000/4,7 | (3 << 8) | (31 << 19),
                            0x38004/4,(0x1Au << 26) | (1 << 13) | 31, 0x38014/4,2 | (first << 4) | (1 << 17),
                            0x30008/4,layer-first, 0x3000C/4,sample, 0xC0012D00,3,2});
                auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
                assert(pixels.size() == 4096 && pixels[3] == 255);
                if (layer) assert(pixels[2] == 255 && !pixels[0] && !pixels[1]);
                else {
                    assert(pixels[0] + pixels[1] == 255 && !pixels[2]);
                    green += pixels[1] == 255;
                }
            }
        }
        if (!first) assert(green == greens);
    }
    // Use the same half-covered pixel to check which depth/stencil sample the blitter stores.
    uint32_t depth_addr = 0x14000, copy = 0x8000;
    gpu_word(ps,0); gpu_word(ps+4,(0x28u << 23) | (1u << 21) | rgba);
    submit(cp, {0x28040/4,target >> 8, 0x280A0/4,(0x1A << 2) | (2 << 18), 0x28C04/4,2,
                0x28000/4,(15 << 10) | 3, 0x2800C/4,depth_addr >> 8, 0x28010/4,7, 0x28800/4,0x8777,
                0x28430/4,0xFFFF51, 0x28818/4,0x3F, 0x2844C/4,0, 0x28450/4,std::bit_cast<uint32_t>(0.75f),
                0x28844/4,1, 0xC0012D00,3,2});
    st32(positions,std::bit_cast<uint32_t>(-4.f));
    st32(positions+8,std::bit_cast<uint32_t>(-0.03125f));
    st32(positions+16,std::bit_cast<uint32_t>(-0.03125f));
    submit(cp, {0x28430/4,0xFFFFA5, 0x28450/4,std::bit_cast<uint32_t>(0.25f), 0xC0012D00,3,2});
    submit(cp, {0x28C04/4,0, 0x28040/4,copy >> 8, 0x280A0/4,0x1C << 2, 0x28D0C/4,12, 0xC0012D00,3,2});
    for (unsigned x : {1,15,30}) {
        const uint8_t *p = ram + copy + (16*32+x)*8;
        float z;
        memcpy(&z,p,4);
        bool covered = x == 1 || (x == 15 && green_zero);
        assert(z == (covered ? 0.25f : 0.75f) && p[4] == (covered ? 0xA5 : 0x51));
    }
    st32(positions,std::bit_cast<uint32_t>(-1.f));
    st32(positions+8,std::bit_cast<uint32_t>(3.f));
    st32(positions+16,std::bit_cast<uint32_t>(-1.f));
    submit(cp, {0x28D0C/4,0, 0x28004/4,1 | (1 << 13), 0x28C04/4,2, 0x28040/4,target >> 8,
                0x280A0/4,(0x1A << 2) | (2 << 18), 0x28450/4,std::bit_cast<uint32_t>(0.5f), 0xC0012D00,3,2});
    gpu_word(ps,3); gpu_word(ps+4,(8u << 26) | (3 << 18)); gpu_word(ps+64,rgba << 20);
    for (unsigned layer : {0,1}) {
        submit(cp,{0x28004/4,0, 0x2800C/4,0, 0x28800/4,0, 0x28818/4,0x0F, 0x28C04/4,0,
                   0x28040/4,scan_address >> 8, 0x280A0/4,0x1A << 2, 0x28844/4,9,
                   0x38000/4,7 | (3 << 8) | (31 << 19), 0x38004/4,(0x0Eu << 26) | (1 << 13) | 31,
                   0x38008/4,depth_addr >> 8, 0x38014/4,2 | (1 << 17), 0x30008/4,layer, 0x3000C/4,3,
                   0xC0012D00,3,2});
        auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        unsigned expected = layer ? 128 : green_zero ? 64 : 191;
        assert(pixels.size() == 4096);
        if (pixels[0] != expected) std::fprintf(stderr,"depth sample 0, layer %u: got %u, expected %u\n",layer,pixels[0],expected);
        assert(pixels[0] == expected);
    }
    submit(cp, {0x38000/4,1 | (3 << 8) | (31 << 19), 0x38004/4,(0x1Cu << 26) | 31,
            0x38008/4,copy >> 8, 0x38014/4,0, 0x30008/4,0, 0x3000C/4,0, 0xC0012D00,3,2});
    auto converted = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(converted.size() == 4096 && converted[0] == (green_zero ? 64 : 191));
    assert(converted[1] == (green_zero ? 0xA5 : 0x51));
    gpu_word(copy+(16*32+15)*4,0x53E80000);
    submit(cp,{0x38000/4,1 | (3 << 8) | (31 << 19), 0x38004/4,(0x12u << 26) | 31,
               0x38008/4,copy >> 8, 0x38014/4,0, 0x30008/4,0, 0x3000C/4,0, 0xC0012D00,3,2});
    converted = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(converted[0] == 191 && converted[1] == 0x53);
    submit(cp,{0x38018/4,0});
    scan_address = target;
    gpu_word(ps, 0);
}

void foreground_msaa(latte::Processor &cp) {
    constexpr uint32_t saved = 0xe3500000;
    submit_triangle(cp,false,2,saved,false);
    st32(positions,std::bit_cast<uint32_t>(-4.f));
    st32(positions+8,std::bit_cast<uint32_t>(-0.03125f));
    st32(positions+16,std::bit_cast<uint32_t>(-0.03125f));
    submit_triangle(cp,true,2,saved,false);
    latte::release_bucket();

    Process receiver;
    constexpr uint64_t address_space = uint64_t{1} << 32;
    receiver.mem = static_cast<uint8_t *>(mmap(nullptr,address_space,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
    assert(receiver.mem != MAP_FAILED);
    std::memcpy(receiver.mem,ram,sizeof low_ram);
    std::memcpy(receiver.mem+saved,ram+saved,0x10000);
    auto *outgoing = std::exchange(ram,receiver.mem);
    {
        ProcessScope scope(&receiver);
        latte::acquire_bucket();
        st32(positions,std::bit_cast<uint32_t>(-1.f));
        st32(positions+8,std::bit_cast<uint32_t>(3.f));
        st32(positions+16,std::bit_cast<uint32_t>(-1.f));
        latte::Processor second(mapped_memory,[] { return uint64_t(0); },latte::render_draw,latte::invalidate_textures);
        second.write(0x287A0,255);
        second.write(0x2823C,UINT32_MAX);
        frame = 0;
        submit_triangle(second,false,0,target,false);
        sample_edge(second,saved,true);
    }
    ram = outgoing;
    munmap(receiver.mem,address_space);
}

void high_multiply(latte::Processor &cp) {
    // (-2 * 3) >> 32 = -1; (0xfffffffeu * 3u) >> 32 = 2.
    // The two predicate selectors choose red or green from the equality result.
    gpu_word(ps, 2);
    gpu_word(ps + 4, (8u << 26) | (3 << 18));
    gpu_word(ps + 8, 1 << 15);
    gpu_word(ps + 12, (0x28u << 23) | (1u << 21) | (5 << 9) | (4 << 6) | (1 << 3));
    auto alu = [&](unsigned i, unsigned src, unsigned instruction) {
        gpu_word(ps + 16 + i*8, (1u << 31) | src);
        gpu_word(ps + 20 + i*8, instruction);
    };
    for (unsigned op : {0x74u, 0x76u}) {
        alu(0, 256 | (257 << 13), (op << 7) | (1 << 4));
        alu(1, 258 << 13, (0x42 << 7) | 8);
        alu(2, 249 | (2u << 29), (0x19 << 7) | (1 << 4) | (1 << 21));
        alu(3, 249 | (3u << 29), (0x19 << 7) | (1 << 4) | (1 << 21) | (1 << 29));
        for (bool match : {false, true}) {
            uint32_t expected = op == 0x74 ? ~0u : 2;
            submit(cp, {0x28844/4, 6, 0x30000/4, ~1u, 0x30010/4, 3, 0x30020/4, expected ^ !match,
                        0xC0012D00, 3, 2});
            auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
            assert(pixels.size() == 32*32*4);
            for (size_t i = 0; i < pixels.size(); i += 4)
                assert(pixels[i] == (match ? 0 : 255) && pixels[i+1] == (match ? 255 : 0));
        }
    }
    gpu_word(ps, 0);
}

void subroutines(latte::Processor &cp) {
    constexpr uint32_t end = (0x28u << 23) | (1u << 21) | (4 << 6) | (5 << 9) | (1 << 3);
    auto cf = [](unsigned pc, uint32_t lo, uint32_t hi) {
        gpu_word(ps + pc*8, lo); gpu_word(ps + pc*8 + 4, hi);
    };
    cf(0, 3, (0x12u << 23) | (2 << 8) | (1 << 13)); // CALL on B0
    cf(1, 0, (0x18u << 23) | (2 << 8) | (1 << 3)); // KILL on B1
    cf(2, 1 << 15, end);
    cf(3, 6, (0x12u << 23) | (1 << 13));
    cf(4, 12, 8u << 26);
    cf(5, 0, 0x14u << 23);
    cf(6, (3u << 30) | (1u << 15) | 2, (0x24u << 23) | (1 << 12));
    cf(7, 0, 0x25u << 23);
    cf(8, 13, 8u << 26);
    cf(9, 0, 0x14u << 23);
    cf(12, (1u << 31) | 249, (0x19 << 7) | (1 << 4) | (1 << 21) | (1 << 29)); // R1.y = 1
    cf(13, (1u << 31) | 248, (0x19 << 7) | (1 << 4) | (1 << 21)); // R1.x = 0
    for (uint32_t cond : {1, 2, 0}) {
        submit(cp, {0x28844/4,14, 0x3E380/4,cond, 0xC0012D00,3,2});
        auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        for (unsigned i = 0; i < pixels.size(); i += 4)
            assert(!pixels[i] && pixels[i+1] == (cond ? 255 : 0) && !pixels[i+2] && pixels[i+3] == 255);
    }
    // In each trip, PUSH twice then continue the inner loop or break the outer one.
    cf(0, 9, 4u << 23); cf(1, 6, (4u << 23) | (1 << 3));
    cf(2, 5, 0x0Bu << 23); cf(3, 5, 0x0Bu << 23);
    cf(4, 5, 8u << 23); cf(5, 2, 5u << 23);
    cf(6, 12, 8u << 26); cf(7, 8, 9u << 23); cf(8, 1, 5u << 23);
    cf(9, 1 << 15, end);
    submit(cp, {0x3E200/4,2, 0x3E204/4,3, 0xC0012D00,3,2});
    auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels.size() == 4096 && pixels[0] == 0 && pixels[1] == 255);
    // The ELSE's taken edge skips ALU_POP_AFTER and must perform its pop instead.
    cf(0, 10, 9u << 26);
    cf(1, 3, 0x0Au << 23);
    cf(2, 11, 8u << 26);
    cf(3, 5, (0x0Du << 23) | 1);
    cf(4, 12, 10u << 26);
    cf(5, 1 << 15, end);
    cf(11, (1u << 31) | 249, (0x19 << 7) | (1 << 4) | (1 << 21));
    for (bool active : {false, true}) {
        cf(10, (1u << 31) | (248 << 13) | (active ? 248 : 249), (0x20 << 7) | 4);
        submit(cp, {0x28844/4,13, 0xC0012D00,3,2});
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 4096 && pixels[0] == (active ? 255 : 0) && pixels[1] == (active ? 0 : 255));
    }
    // The two forward JUMPs cross. Inputs 1 and 2 skip different color writes.
    cf(0, 3, (0x0Au << 23) | (2 << 8));
    cf(1, 4, (0x0Au << 23) | (2 << 8) | (1 << 3));
    cf(2, 11, 8u << 26);
    cf(3, 12, 8u << 26);
    cf(4, 1 << 15, end);
    for (unsigned cond : {0, 1, 2, 3}) {
        submit(cp, {0x3E380/4,cond, 0xC0012D00,3,2});
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 4096 && pixels[0] == (cond == 3 ? 255 : 0));
        assert(pixels[1] == (cond == 1 ? 0 : 255));
    }
    // An ordinary backwards JUMP decrements R2.x to zero before exporting green.
    cf(0, 8, 8u << 26);
    cf(1, 9, 8u << 26);
    cf(2, 10, 9u << 26);
    cf(3, 1, (0x0Au << 23) | 1);
    cf(4, 12, 10u << 26);
    cf(5, 1 << 15, end);
    cf(8, (1u << 31) | 256, (0x19 << 7) | (1 << 4) | (2 << 21));
    cf(9, (1u << 31) | 2 | (250 << 13), (0x35 << 7) | (1 << 4) | (2 << 21));
    cf(10, (1u << 31) | 2 | (248 << 13), (0x42 << 7) | 4);
    submit(cp, {0x30000/4,3, 0xC0012D00,3,2});
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels.size() == 4096 && pixels[0] == 0 && pixels[1] == 255);
    // Predicated KILLE runs only if the preceding instruction set PRED.
    cf(0, 8, (8u << 26) | (1 << 18));
    cf(1, 0, (end & ~63u) | 5 | (4 << 3));
    cf(9, (1u << 31) | (3u << 29) | 248 | (248 << 13), 0x2Cu << 7);
    for (bool pred : {true, false}) {
        cf(8, (1u << 31) | (pred ? 248 : 249) | (248 << 13), (0x20 << 7) | 8);
        submit(cp, {0xC0012D00,3,2});
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 4096 && pixels[0] == (pred ? 0 : 255) && pixels[1] == (pred ? 255 : 0));
    }
    // Unsigned -1 exceeds 1. Equal operands discard only for KILLGE_UINT.
    cf(0, 8, 8u << 26);
    cf(1, 0, (end & ~63u) | 4 | (5 << 3));
    for (auto [op,rhs] : {std::pair{0x40u,250u},std::pair{0x41u,251u},std::pair{0x40u,251u}}) {
        cf(8, (1u << 31) | 251 | (rhs << 13), op << 7);
        submit(cp, {0xC0012D00,3,2});
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        const bool keep = op == 0x40 && rhs == 251;
        assert(pixels.size() == 4096 && pixels[0] == (keep ? 0 : 255) && pixels[1] == (keep ? 255 : 0));
    }
    for (unsigned pc = 0; pc < 20; pc++) cf(pc, 28, 9u << 26);
    cf(20,0,(0x0Eu << 23) | 7); cf(21,0,(0x0Eu << 23) | 7); cf(22,0,(0x0Eu << 23) | 6);
    cf(23,29,8u << 26); cf(24,1 << 15,end);
    cf(28,(1u << 31) | 248 | (248 << 13),(0x20 << 7) | 4);
    cf(29,(1u << 31) | 249,(0x19 << 7) | (1 << 4) | (1 << 21) | (1 << 29));
    submit(cp,{0x28844/4,30, 0xC0012D00,3,2});
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels.size() == 4096 && !pixels[0] && pixels[1] == 255);
    gpu_word(ps, 0);
    draw(cp, false);
}

void osscreen() {
    constexpr unsigned page = 0x4000;
    for (unsigned i = 0; i < 2; i++) {
        uint32_t pipe = page + i*0x800, address = 0x6000 + 0x400*i;
        st32(pipe + 0x100, 1); st32(pipe + 0x104, 0x100002);
        st32(pipe + 0x110, address | 1); st32(pipe + 0x120, 16);
        st32(pipe + 0x134, 13); st32(pipe + 0x138, 4); st32(pipe + 0x84, 0);
        for (unsigned y = 0; y < 4; y++)
            for (unsigned x = 0; x < 16; x++) st32(address + (y*16+x)*4,(x << 24) | (y << 16) | (i << 8) | 255);
    }
    for (unsigned pass = 0; pass < 2; pass++) {
        st32(0x6000, pass ? 0xFA8800FF : 0x000000FF);
        latte::present_osscreen(page);
        auto shown = display::flip(tls_process);
        for (unsigned i = 0; i < 2; i++) {
            auto pixels = gx2::renderer().read_image(shown.images[i]);
            assert(pixels.size() == 13*4*4 && pixels[0] == (pass && !i ? 250 : 0));
            unsigned last = pixels.size()-4;
            assert(pixels[last] == 12 && pixels[last+1] == 3 && pixels[last+2] == i && pixels[last+3] == 255);
        }
    }
}

void tracked_arena() {
#ifdef __linux__
    using namespace gx2::vk;
    constexpr uint32_t base = 0x02000000, page = gx2::kBlockBytes;
    constexpr gx2::TextureSpan left{base+page,page}, right{base+3*page,page}, gap{base+2*page,page};
    gx2::WriteTracker other(ram);
    if (!other.track(left)) {
        std::puts("tracked-arena: asynchronous write tracking unavailable");
        return;
    }
    other.untrack(left);
    lookup_window = true;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder,ram);
    std::recursive_mutex lock;
    auto binding = resources.display_list_tracker(lock).lock();
    assert(binding && binding->writes.track(left));
    {
        auto &writes = binding->writes;
        auto &pages = binding->pages;
        uint64_t shared;
        assert(writes.track(right) && writes.track(left,&shared));
        // The unarmed gap shares the registration. A broad flush must not arm it.
        assert(!writes.pages_clean(gap.addr,gap.addr+page));
        ram[left.addr] = ram[right.addr] = 17;
        writes.written({left.addr,3*page});
        assert(!writes.pages_clean(gap.addr,gap.addr+page));
        assert(!pages.page_dirty_epoch(gap.addr));
        writes.untrack(left);
        assert(writes.written(left,&shared) == gx2::WriteTracker::Dirty::Image);
        assert(writes.written(left,&shared) == gx2::WriteTracker::Dirty::Clean);
        ram[left.addr] = 23;
        assert(writes.written(left,&shared) == gx2::WriteTracker::Dirty::Image && ram[left.addr] == 23);
        writes.untrack(left);
        assert(!writes.pages_clean(left.addr,left.addr+page));
        assert(writes.track(left) && writes.written(left) == gx2::WriteTracker::Dirty::Clean);
        constexpr gx2::TextureSpan distant{base+0x80000,page};
        assert(writes.track(distant));
        const gx2::GuestPageTable::PageRange ranges[] = {
            {left.addr,left.addr+page},{right.addr,right.addr+page},{distant.addr,distant.addr+page}
        };
        writes.written(right);
        const auto before = writes.scan_count();
        assert(writes.refresh_tracked_pages(ranges) && writes.scan_count() == before + (writes.is_sync_mode() ? 0u : 1u));
        ram[right.addr] = 29;
        ram[distant.addr] = 31;
        const auto epoch = writes.current_epoch();
        assert(writes.refresh_tracked_pages(ranges));
        assert(writes.page_epoch(right.addr) > epoch && writes.page_epoch(left.addr) <= epoch);
        assert(writes.page_epoch(distant.addr) > epoch);
        writes.untrack(distant);
        assert(!pages.page_dirty_epoch(gap.addr) && !writes.pages_clean(gap.addr,gap.addr+page));
        // A watch straddles the arena edge, another live page and a foreign
        // registration. Roll back only the exact range acquired in this call.
        constexpr uint32_t end = 0x02200000;
        assert(other.track({end+2*page,page}));
        assert(writes.track({end+page,page}));
        assert(!writes.track({end-page,4*page},&shared));
        assert(other.track({end,page}));
        ram[end+page] = 37;
        assert(writes.written({end+page,page}) == gx2::WriteTracker::Dirty::Image);
        writes.untrack({end+page,page});
        writes.untrack(left);
        writes.untrack(right);
        writes.close();
        assert(other.track(gap));
    }
    lookup_window = false;
#endif
}

void ordered_texture_watches() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder,ram);
    std::recursive_mutex lock;
    auto binding = resources.display_list_tracker(lock).lock();
    std::array<gx2::Texture,4> textures{};
    for (unsigned i = 0; i < textures.size(); ++i) {
        auto &tex = textures[i];
        tex.surface = fixture_surface(0x20000+i*0x2000);
        tex.surface.mip_levels = tex.view_num_mips = 2;
        tex.view_num_slices = 1;
        gx2::calc_surface(tex.surface);
        tex.surface.mipmaps = i == 1 ? 0x21000u : tex.surface.image+0x1000;
        resources.sample(tex);
    }
    const auto color = fixture_surface(0x30000), depth = fixture_surface(0x38000,0x0e);
    resources.color(color);
    resources.depth(depth);
    recorder.finish(true);
    auto &s = textures.back().surface;
    uint8_t value = 0;
    auto patch = [&] {
        ++value;
        ram[s.image] = ram[s.mipmaps] = ram[color.image] = ram[depth.image] = value;
    };
    static std::function<void(bool)> draw;
    draw = [&](bool first) {
        const auto before = binding ? binding->writes.current_epoch() : 0;
        resources.submission_draw();
        if (first) {
            resources.invalidate_textures_only();
            resources.sample(textures.front());
            return;
        }
        if (binding) {
            assert(binding->writes.page_epoch(color.image) > before);
            assert(binding->writes.page_epoch(depth.image) > before);
        }
        auto image = resources.sample(textures.back()).image;
        for (unsigned mip : {0,1})
            assert(recorder.readback_plane(image,VK_IMAGE_ASPECT_COLOR_BIT,mip,0,4)[0] == value);
    };
    latte::Processor cp(mapped_memory,[] { return uint64_t(0); },
                        [](latte::Processor &cp) { draw(cp.last_draw.count == 3); });
    auto queue = [&](std::initializer_list<uint32_t> words) {
        unsigned n = 0;
        for (auto word : words) st32(0x3000+4*n++,word);
        uint64_t stamp;
        assert(cp.submit({ram+0x3000,4*n},0,stamp));
    };
    for (bool memory : {true,false}) {
        st32(0x4000,0);
        assert(cp.write(0x8958,0));
        queue({0xC0012D00,3,2, 0xC0053C00,memory ? 0x13u : 3u,memory ? 0x4002u : 0x8958u/4,0,1,1,1,
               0xC0012D00,6,2});
        assert(cp.run(20) == latte::Result::Waiting);
        patch();
        if (memory) st32(0x4000,1);
        else assert(cp.write(0x8958,1));
        assert(cp.run(20) == latte::Result::Idle);
    }
    queue({0xC0012D00,3,2});
    assert(cp.run(20) == latte::Result::Idle);
    patch();
    queue({0xC0012D00,6,2});
    assert(cp.run(20) == latte::Result::Idle);
    // Another consumer has already rearmed the mip shared by the first two
    // textures. Both views must see it even though the group now probes clean.
    ram[0x21000] = 71;
    if (binding) assert(binding->writes.written({0x21000,1}) == gx2::WriteTracker::Dirty::Image);
    resources.invalidate_textures_only();
    uint64_t submission = 0;
    draw = [&](bool first) {
        if (first) submission = latte::current_submission();
        else assert(submission && latte::current_submission() == submission);
        auto image = resources.sample(textures[first ? 0 : 1]).image;
        assert(recorder.readback_plane(image,VK_IMAGE_ASPECT_COLOR_BIT,1,0,4)[0] == 71);
    };
    assert(cp.write(0x8958,1));
    queue({0xC0012D00,3,2, 0xC0053C00,3,0x8958/4,0,1,1,1, 0xC0012D00,6,2});
    assert(cp.run(20) == latte::Result::Idle);
    draw = {};
    latte::set_current_submission(1);
    resources.invalidate_textures_only();
#ifdef __linux__
    const auto scans = binding ? binding->writes.scan_count() : 0;
#endif
    for (const auto &tex : textures) resources.sample(tex);
#ifdef __linux__
    if (binding) assert(binding->writes.scan_count() == scans + (binding->writes.is_sync_mode() ? 0u : 1u));
#endif
    ram[s.mipmaps] = 33;
    resources.invalidate(s.mipmaps,1);
    assert(recorder.readback_plane(resources.sample(textures.back()).image,VK_IMAGE_ASPECT_COLOR_BIT,1,0,4)[0] == 33);
    // Linear textures are checked again on a new frame even if the CP is
    // still executing the same submission and no new invalidate was issued.
    ram[s.image] = 42;
    resources.next_frame();
    assert(recorder.readback(resources.sample(textures.back()).image)[0] == 42);
    latte::set_current_submission(0);
    // An already-satisfied memory wait (blocked == false) still establishes an ordering boundary
    // and must invalidate cached multi-group texture probes in async mode.
    {
        auto make_straddle = [](uint32_t addr) {
            gx2::Texture t{};
            t.surface = fixture_surface(addr);
            t.surface.width = 64;
            t.surface.height = 32;
            t.surface.tile_mode = 4;
            gx2::calc_surface(t.surface);
            t.view_num_mips = t.view_num_slices = 1;
            t.component_map = 0x00010203;
            return t;
        };
        auto fill_solid = [](const gx2::Surface &surf, std::array<uint8_t,4> c) {
            std::vector<uint8_t> px(size_t(surf.width) * surf.height * 4);
            for (size_t i = 0; i < px.size(); i += 4) std::copy(c.begin(),c.end(),px.begin()+i);
            gx2::write_level(surf,0,0,px);
        };
        auto write_group0_only = [](uint32_t addr, uint32_t limit, std::array<uint8_t,4> c) {
            assert(addr < limit);
            for (uint32_t a = addr; a < limit; a += 4) std::memcpy(MEM(a), c.data(), 4);
        };
        auto tex_a = make_straddle(0x3B000); // group 0 (0x3B000..0x3CFFF)
        auto tex_b = make_straddle(0x3F000); // straddles group 0 & group 1 (0x3F000..0x40FFF)
        assert(tex_b.surface.image == 0x3F000 && tex_b.surface.image + tex_b.surface.image_size > 0x40000);
        const std::array<uint8_t,4> red{255,0,0,255}, green{0,255,0,255}, blue{0,0,255,255};
        fill_solid(tex_a.surface, red);
        fill_solid(tex_b.surface, red);
        resources.sample(tex_a);
        const auto base_b = recorder.readback(resources.sample(tex_b).image);
        recorder.finish(true);

        st32(0x4000, 1); // already satisfied BEFORE CP reaches WAIT_REG_MEM(memory)!
        resources.invalidate_textures_only();
        draw = [&](bool first) {
            if (first) {
                // Prime group 0 clean via tex_a, then edit ONLY tex_b's group-0 page before WAIT_REG_MEM.
                resources.sample(tex_a);
                write_group0_only(0x3F000, 0x40000, green);
                return;
            }
            const auto after_b = recorder.readback(resources.sample(tex_b).image);
            assert(after_b != base_b);
            size_t green_px = 0;
            for (size_t i = 0; i < after_b.size(); i += 4)
                if (after_b[i] == 0 && after_b[i+1] == 255 && after_b[i+2] == 0 && after_b[i+3] == 255) ++green_px;
            assert(green_px >= 1024);
        };
        queue({0xC0012D00,3,2, 0xC0053C00,0x13u,0x4002u,0,1,1,1, 0xC0012D00,6,2});
        assert(cp.run(20) == latte::Result::Idle);
        draw = {};

        // Resuming a budget-paused submission before an already-satisfied WAIT_REG_MEM on a brand-new
        // host thread keeps current_submission() identical and must not collide with an earlier
        // wait epoch cached by a fresh first thread (which would both observe TLS epoch == 1 under
        // the old thread-local counter).
        fill_solid(tex_b.surface, red);
        resources.invalidate_textures_only();
        resources.sample(tex_a);
        resources.sample(tex_b);
        recorder.finish(true);

        st32(0x4000, 1); // already satisfied -> blocked == false, submission ID stays identical
        resources.invalidate_textures_only();
        uint64_t mig_sub = 0, mig_wait1 = 0, mig_wait2 = 0;
#ifdef __linux__
        bool mig_clean_after = true;
#endif
        draw = [&](bool first) {
            if (first) {
                mig_sub = latte::current_submission();
                mig_wait1 = latte::memory_wait_epoch();
#ifdef __linux__
                if (binding && binding->writes.is_available())
                    assert(binding->writes.texture_pages_clean({0x3B000, 8192}, mig_sub, mig_wait1));
#endif
                write_group0_only(0x3F000, 0x40000, blue);
                return;
            }
            assert(latte::current_submission() == mig_sub);
            mig_wait2 = latte::memory_wait_epoch();
#ifdef __linux__
            if (binding && binding->writes.is_available())
                mig_clean_after = binding->writes.texture_pages_clean({0x3F000, 8192}, mig_sub, mig_wait2);
#endif
        };
        // Queue a single satisfied wait before the first draw so Thread 1 has exactly 1 completed wait
        // (TLS == 1 under a per-thread counter), then pause before the second satisfied wait and
        // resume on Thread 2 (which would also increment TLS 0 -> 1 and collide!).
        queue({0xC0053C00,0x13u,0x4002u,0,1,1,1, 0xC0012D00,3,2,
               0xC0053C00,0x13u,0x4002u,0,1,1,1, 0xC0012D00,6,2});
        std::thread([&] { ppc_mem = ram; assert(cp.run(2) == latte::Result::Busy); }).join();
        std::thread([&] { ppc_mem = ram; assert(cp.run(20) == latte::Result::Idle); }).join();
        assert(mig_wait1 != 0 && mig_wait2 != 0 && mig_wait2 != mig_wait1);
#ifdef __linux__
        if (binding && binding->writes.is_available()) assert(!mig_clean_after);
#endif
        draw = {};
    }
    recorder.finish(true);
}

void lazy_uniform_invalidation() {
    using namespace gx2::vk;
    lookup_window = true;
    struct ResetWindow { ~ResetWindow() { lookup_window = false; latte::set_current_submission(0); } } reset_window;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder,ram);
    std::recursive_mutex lock;
    auto binding = resources.display_list_tracker(lock).lock();
    const bool tracked = binding && binding->writes.is_available();

    auto make_tiled = [](uint32_t addr, uint32_t w = 64, uint32_t h = 64) {
        gx2::Texture tex{};
        tex.surface = fixture_surface(addr);
        tex.surface.width = w;
        tex.surface.height = h;
        tex.surface.tile_mode = 4;
        gx2::calc_surface(tex.surface);
        tex.view_num_mips = tex.view_num_slices = 1;
        tex.component_map = 0x00010203;
        return tex;
    };
    auto fill_tiled = [](const gx2::Surface &s, std::array<uint8_t,4> color) {
        std::vector<uint8_t> pixels(size_t(s.width) * s.height * 4);
        for (size_t i = 0; i < pixels.size(); i += 4) std::copy(color.begin(),color.end(),pixels.begin()+i);
        gx2::write_level(s,0,0,pixels);
    };

    // 1. Four tiled textures straddling the 256 KiB group boundary at 0x02040000.
    // Under multi-group texture_pages_clean + lazy global invalidation, all four share 2 group probes.
    std::array<gx2::Texture,4> straddle = {
        make_tiled(0x0203E000, 64, 64),
        make_tiled(0x0203D000, 64, 64),
        make_tiled(0x0203F000, 64, 64),
        make_tiled(0x0203C000, 128, 64),
    };
    const std::array<uint8_t,4> red{255,0,0,255}, green{0,255,0,255}, blue{0,0,255,255};
    for (auto &t : straddle) {
        fill_tiled(t.surface,red);
        resources.sample(t);
    }
    recorder.finish(true);
    latte::set_current_submission(1);
    resources.invalidate_textures_only();
#ifdef __linux__
    const auto straddle_scans = tracked ? binding->writes.scan_count() : 0;
#endif
    for (auto &t : straddle) resources.sample(t);
#ifdef __linux__
    if (tracked) assert(binding->writes.scan_count() == straddle_scans + (binding->writes.is_sync_mode() ? 0u : 2u));
#endif
    auto expect_solid = [](const std::vector<uint8_t> &pixels, uint32_t w, uint32_t h, std::array<uint8_t,4> c) {
        assert(pixels.size() == size_t(w) * h * 4);
        for (size_t i = 0; i < pixels.size(); i += 4)
            assert(std::equal(c.begin(),c.end(),pixels.begin()+i));
    };
    // Edits on both the high-group side and the low-group side of the boundary must be detected.
    fill_tiled(straddle[0].surface,green);
    latte::set_current_submission(2);
    resources.invalidate_textures_only();
    expect_solid(recorder.readback(resources.sample(straddle[0]).image),64,64,green);
    fill_tiled(straddle[1].surface,blue);
    latte::set_current_submission(3);
    resources.invalidate_textures_only();
    expect_solid(recorder.readback(resources.sample(straddle[1]).image),64,64,blue);

    // 2. Disarmed GuestWatch (after kWrittenChecksBeforeHashing full rewrites) still refreshes on uniform sync.
    auto dyn = make_tiled(0x02080000, 32, 32);
    fill_tiled(dyn.surface,red);
    resources.sample(dyn);
    for (unsigned step = 0; step < 5; ++step) {
        const std::array<uint8_t,4> c{uint8_t(20 + step * 30), uint8_t(40 + step * 20), 90, 255};
        fill_tiled(dyn.surface,c);
        resources.invalidate(dyn.surface.image,dyn.surface.image_size);
        expect_rgba(recorder.readback(resources.sample(dyn).image),c);
    }
    const std::array<uint8_t,4> final_dyn{17, 222, 88, 255};
    fill_tiled(dyn.surface,final_dyn);
    latte::set_current_submission(4);
    resources.invalidate_textures_only();
    expect_rgba(recorder.readback(resources.sample(dyn).image),final_dyn);

    // 3. Aliased depth transcode (cached.guest == nullptr) still runs claim_written on uniform sync.
    auto depth_src = fixture_surface(0x020A0000,0x0e);
    depth_src.width = 64;
    depth_src.tile_mode = 4;
    depth_src.use = 4;
    gx2::calc_surface(depth_src);
    std::fill_n(MEM(depth_src.image),uint32_t(depth_src.image_size),uint8_t(0x11));
    auto depth_img = resources.depth(depth_src).image;
    std::vector<float> init_depth(64*32, 0.25f);
    recorder.upload_plane(depth_img,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,depth_plane(depth_img->format,init_depth));
    resources.written(depth_src,0,0,true);
    gx2::Texture alias{};
    alias.surface = depth_src;
    alias.surface.use = 0;
    alias.surface.format = 0x1a;
    alias.view_num_mips = alias.view_num_slices = 1;
    alias.component_map = 0x00010203;
    const auto before_alias = recorder.readback(resources.sample(alias).image);
    std::fill_n(MEM(depth_src.image),uint32_t(depth_src.image_size),uint8_t(0xEE));
    latte::set_current_submission(5);
    resources.invalidate_textures_only();
    const auto after_alias = recorder.readback(resources.sample(alias).image);
    assert(after_alias != before_alias);
    assert(after_alias[0] == 0xEE && after_alias[1] == 0xEE && after_alias[2] == 0xEE && after_alias[3] == 0xEE);

    // 4. Retained draw state in Raster must not reuse stale stage textures across invalidate_textures_only().
    {
        Raster raster(device,recorder,resources);
        gx2::ShaderRegisters regs{};
        auto state = triangle_state(regs);
        auto sampled = make_tiled(0x020C0000, 32, 32);
        fill_tiled(sampled.surface,red);
        state.pixel_textures[0] = sampled;
        state.pixel_texture_set[0] = true;
        state.textures_gen[1] = 1;
        state.samplers_gen[1] = 1;
        state.targets_gen = 1;
        state.program_gen = 1;
        hw::write_ps(regs,hw::tex_at(0x10,-0.5f,-0.5f));
        auto out0 = fixture_surface(0x020E0000);
        auto out1 = fixture_surface(0x020E4000);
        resources.begin_batch();
        state.color_buffers[0].surface = out0;
        raster.draw(state,4,3,0,0,0,1);
        auto img0 = resources.drawn_color(out0);
        fill_tiled(sampled.surface,blue);
        latte::set_current_submission(6);
        resources.invalidate_textures_only();
        state.color_buffers[0].surface = out1;
        raster.draw(state,4,3,0,0,0,1);
        auto img1 = resources.drawn_color(out1);
        raster.flush();
        resources.end_batch();
        expect_rgba(recorder.readback(img0),red);
        expect_rgba(recorder.readback(img1),blue);
    }

    // 5. claim() must not scan the claimed target span twice in a submission.
    auto ct = fixture_surface(0x02100000);
    std::memset(MEM(ct.image),0x22,ct.image_size);
    resources.color(ct);
    resources.written(ct);
    resources.guest_changed(ct.image,4,0,0,true);
    latte::set_current_submission(10);
    resources.submission_draw();
#ifdef __linux__
    const auto claim_scans = tracked ? binding->writes.scan_count() : 0;
#endif
    resources.written(ct);
#ifdef __linux__
    if (tracked) assert(binding->writes.scan_count() == claim_scans + (binding->writes.is_sync_mode() ? 0u : 1u));
#endif
    recorder.finish(true);
}

void hot_page_disarmament() {
    using namespace gx2::vk;
    using gx2::PageKind;
    lookup_window = true;
    struct ResetWindow { ~ResetWindow() { lookup_window = false; latte::set_current_submission(0); } } reset_window;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device,recorder,ram);
    std::recursive_mutex lock;
    auto binding = resources.display_list_tracker(lock).lock();
    const bool tracked = binding && binding->writes.is_available();
    auto &pages = resources.guest_page_table();
    auto minflt = []() -> long {
        struct rusage ru{};
        getrusage(RUSAGE_SELF,&ru);
        return ru.ru_minflt;
    };

    // 1. StaticGeom per-page hot disarmament: 4-page buffer sharing page 0 with a busy neighbor.
    constexpr uint32_t geom_page0 = 0x02010000;
    constexpr GeometryKey geom{geom_page0 + 0x100, 0x3F00}; // covers 4 pages: 0x02010000..0x02013FFF
    std::memset(MEM(geom_page0),0x31,0x4000);
    auto vertex = [&](GeometryKey key) {
        return resources.geometry_data(key,std::as_bytes(std::span(MEM(key.address),key.size)));
    };
    resources.begin_batch();
    const auto v0 = vertex(geom);
    assert(v0.buffer);
    recorder.finish(true);
    // Two distinct frames of neighbor writes trigger per-page disarmament on page 0.
    for (int f = 0; f < 2; ++f) {
        resources.next_frame();
        MEM(geom_page0)[0] ^= 1;
        resources.begin_batch();
        assert(vertex(geom).address == v0.address);
        recorder.finish(true);
    }
    if (tracked) {
        // Page 0 must leave tracked_static_ranges() while logical StaticGeom stays set and pages 1..3 stay armed.
        assert(pages.range_has_flag(geom.address,geom.size,PageKind::StaticGeom));
        const auto runs = pages.tracked_static_ranges();
        auto covers_page = [&](uint32_t addr) {
            for (auto [a,b] : runs) if (a <= addr && addr < b) return true;
            return false;
        };
        assert(!covers_page(geom_page0));
        assert(covers_page(geom_page0 + 0x1000) && covers_page(geom_page0 + 0x2000) && covers_page(geom_page0 + 0x3000));
        // Steady neighbor writes on page 0 must cause zero WP faults and hash only page 0 (<= 4096 B/fr).
        long faults = 0;
        for (int f = 0; f < 6; ++f) {
            resources.next_frame();
            const long m0 = minflt();
            MEM(geom_page0)[0] ^= 1;
            faults += minflt() - m0;
            const auto h0 = resources.geometry_stats().hashed_bytes;
            resources.begin_batch();
            assert(vertex(geom).address == v0.address);
            const auto h1 = resources.geometry_stats().hashed_bytes;
            assert(h1 - h0 <= gx2::kBlockBytes);
            recorder.finish(true);
        }
        assert(faults == 0);
        // Real edit inside hot-disarmed page 0 is detected.
        resources.next_frame();
        MEM(geom.address)[0] ^= 0x55;
        resources.begin_batch();
        const auto v1 = vertex(geom);
        assert(v1.address != v0.address);
        recorder.finish(true);
        // Real edit inside armed interior page 2 is detected.
        resources.next_frame();
        MEM(geom_page0 + 0x2200)[0] ^= 0xAA;
        resources.begin_batch();
        const auto v2 = vertex(geom);
        assert(v2.address != v1.address);
        recorder.finish(true);
        // Mid-batch publish() (without rescanning writes) on armed interior page 3 of a hot multi-page StaticGeom is detected.
        constexpr uint32_t geom2_page0 = 0x02014000;
        constexpr GeometryKey geom2{geom2_page0 + 0x100, 0x3F00};
        std::memset(MEM(geom2_page0),0x41,0x4000);
        resources.begin_batch();
        const auto g2_v0 = vertex(geom2);
        recorder.finish(true);
        for (int f = 0; f < 3; ++f) {
            resources.next_frame();
            MEM(geom2_page0)[0] ^= 1;
            resources.begin_batch();
            assert(vertex(geom2).address == g2_v0.address);
            recorder.finish(true);
        }
        resources.next_frame();
        MEM(geom2_page0 + 0x3200)[0] ^= 0x44;
        binding->writes.publish({geom2_page0 + 0x3200, 4});
        resources.begin_batch(true);
        const auto g2_v1 = vertex(geom2);
        assert(g2_v1.address != g2_v0.address);
        recorder.finish(true);
    }

    // 2. Texture GuestWatch per-page hot disarmament: 4-page tiled texture sharing page 0 with a hot neighbor.
    {
        constexpr uint32_t tex_page0 = 0x02020000;
        gx2::Texture tex{};
        tex.surface = fixture_surface(tex_page0 + 0x100);
        tex.surface.width = 64;
        tex.surface.height = 64;
        tex.surface.tile_mode = 4;
        gx2::calc_surface(tex.surface);
        tex.view_num_mips = tex.view_num_slices = 1;
        tex.component_map = 0x00010203;
        auto fill_solid = [&](std::array<uint8_t,4> c) {
            std::vector<uint8_t> px(size_t(tex.surface.width) * tex.surface.height * 4);
            for (size_t i = 0; i < px.size(); i += 4) std::copy(c.begin(),c.end(),px.begin()+i);
            gx2::write_level(tex.surface,0,0,px);
        };
        auto expect_solid = [&](const std::vector<uint8_t> &px, std::array<uint8_t,4> c) {
            assert(px.size() == size_t(tex.surface.width) * tex.surface.height * 4);
            for (size_t i = 0; i < px.size(); i += 4) assert(std::equal(c.begin(),c.end(),px.begin()+i));
        };
        const std::array<uint8_t,4> red{255,0,0,255}, green{0,255,0,255}, blue{0,0,255,255};
        fill_solid(red);
        resources.sample(tex);
        recorder.finish(true);
        for (int f = 0; f < 2; ++f) {
            resources.next_frame();
            MEM(tex_page0)[0] ^= 1;
            latte::set_current_submission(uint64_t(100 + f));
            resources.invalidate_textures_only();
            resources.sample(tex);
            recorder.finish(true);
        }
        if (tracked) {
            // Mixed armed/disarmed span must still return scan_ok=true from written().
            bool ok = false;
            binding->writes.written({tex.surface.image,tex.surface.image_size},nullptr,&ok);
            assert(ok);
            // Neighbor writes on hot-disarmed edge page 0 cause zero WP faults.
            long faults = 0;
            for (int f = 0; f < 6; ++f) {
                resources.next_frame();
                const long m0 = minflt();
                MEM(tex_page0)[0] ^= 1;
                faults += minflt() - m0;
                latte::set_current_submission(uint64_t(110 + f));
                resources.invalidate_textures_only();
                resources.sample(tex);
                recorder.finish(true);
            }
            assert(faults == 0);
            // Edits in disarmed edge page and armed interior pages are both picked up.
            fill_solid(green);
            resources.next_frame();
            latte::set_current_submission(120);
            resources.invalidate_textures_only();
            expect_solid(recorder.readback(resources.sample(tex).image),green);
            fill_solid(blue);
            resources.next_frame();
            latte::set_current_submission(121);
            resources.invalidate_textures_only();
            expect_solid(recorder.readback(resources.sample(tex).image),blue);
        }
    }

    // 3. DisplayList dead-DL eviction + live hot-DL needs_verify + non-bumping list_epoch + replay checks.
    if (tracked) {
        auto put_words = [](uint32_t addr, std::initializer_list<uint32_t> words) -> uint32_t {
            uint32_t p = addr;
            for (uint32_t w : words) { st32(p,w); p += 4; }
            return uint32_t(words.size());
        };
        auto submit_cp = [&](latte::Processor &cp, std::initializer_list<uint32_t> words) {
            const uint32_t n = put_words(0x02030000,words);
            uint64_t stamp{};
            assert(cp.submit({MEM(0x02030000),n*4},0x20200000,stamp));
        };
        static uint32_t patch_on_draw_addr = 0, patch_on_draw_val = 0;
        static uint64_t stub_sub = 0, stub_done = 0;
        static std::vector<uint32_t> *draw_counts = nullptr;
        auto draw_cb = [](latte::Processor &p) {
            if (draw_counts) draw_counts->push_back(p.last_draw.count);
            if (patch_on_draw_addr && p.last_draw.count == 11) {
                st32(patch_on_draw_addr,patch_on_draw_val);
                patch_on_draw_addr = 0;
            }
        };
        latte::Processor cp(mapped_memory,[] { return uint64_t(0); },draw_cb,nullptr,
                            [] { stub_done = stub_sub; },nullptr,
                            [](bool) { return ++stub_sub; },[] { return stub_done; });
        cp.set_display_list_tracker(binding);

        // 3a. Dead DL eviction on fault after >= 4 idle frames.
        constexpr uint32_t dead_page = 0x02040000;
        const uint32_t dead_n = put_words(dead_page,{0xC0012D00,7,2});
        for (int i = 0; i < 2; ++i) {
            submit_cp(cp,{0xC0023200,dead_page,0,dead_n});
            assert(cp.run(20) == latte::Result::Idle);
        }
        assert(pages.range_has_flag(dead_page,4,PageKind::DisplayList));
        for (int f = 0; f < 5; ++f) resources.next_frame();
        MEM(dead_page + 0xF00)[0] ^= 1;
        submit_cp(cp,{0xC0001000,0});
        assert(cp.run(20) == latte::Result::Idle);
        assert(!pages.range_has_flag(dead_page,4,PageKind::DisplayList));
        {
            long faults = 0;
            for (int f = 0; f < 4; ++f) {
                resources.next_frame();
                const long m0 = minflt();
                MEM(dead_page + 0xF00)[0] ^= 1;
                faults += minflt() - m0;
            }
            assert(faults == 0);
        }

        // 3b. Live hot-DL needs_verify on parent + child CallIB + zero list_epoch bumps.
        constexpr uint32_t parent_page = 0x02050000, child_page = 0x02051000;
        const uint32_t child_n = put_words(child_page,{0xC0012D00,5,2});
        const uint32_t parent_n = put_words(parent_page,{
            0xC0012D00,11,2,
            0xC0023200,child_page,0,child_n,
            0xC0012D00,22,2,
        });
        for (int i = 0; i < 2; ++i) {
            submit_cp(cp,{0xC0023200,parent_page,0,parent_n});
            assert(cp.run(40) == latte::Result::Idle && cp.last_draw.count == 22);
        }
        // Two frames of neighbor writes make both parent_page and child_page hot -> needs_verify.
        for (int f = 0; f < 2; ++f) {
            resources.next_frame();
            MEM(parent_page + 0xF00)[0] ^= 1;
            MEM(child_page + 0xF00)[0] ^= 1;
            submit_cp(cp,{0xC0023200,parent_page,0,parent_n});
            assert(cp.run(40) == latte::Result::Idle && cp.last_draw.count == 22);
        }
        assert(pages.range_has_flag(parent_page,4,PageKind::DisplayList));
        assert(pages.range_has_flag(child_page,4,PageKind::DisplayList));
        const uint64_t dl_epoch_before = pages.display_list_epoch();
        const uint64_t hits_before = cp.display_list_hits();
        long dl_faults = 0;
        for (int f = 0; f < 6; ++f) {
            resources.next_frame();
            const long m0 = minflt();
            MEM(parent_page + 0xF00)[0] ^= 1;
            MEM(child_page + 0xF00)[0] ^= 1;
            dl_faults += minflt() - m0;
            submit_cp(cp,{0xC0023200,parent_page,0,parent_n});
            assert(cp.run(40) == latte::Result::Idle && cp.last_draw.count == 22);
        }
        assert(dl_faults == 0);
        assert(pages.display_list_epoch() == dl_epoch_before);
        assert(cp.display_list_hits() == hits_before + 12);

        // (i) Edit child DL on needs_verify page -> invoking compiled parent bypasses CallIB fast path!
        put_words(child_page,{0xC0012D00,15,2});
        std::vector<uint32_t> recorded_draws;
        draw_counts = &recorded_draws;
        submit_cp(cp,{0xC0023200,parent_page,0,parent_n});
        assert(cp.run(40) == latte::Result::Idle);
        draw_counts = nullptr;
        assert((recorded_draws == std::vector<uint32_t>{11, 15, 22}));
        // (ii) Edit suspended needs_verify parent DL while blocked on WAIT_REG_MEM -> detected on resume!
        constexpr uint32_t wait_mem = 0x02052000;
        const uint32_t wait_child_n = put_words(0x02053000,{0xC0053C00,0x13,(wait_mem) | 2u,0,1,1,1});
        constexpr uint32_t susp_page = 0x02054000;
        const uint32_t susp_n = put_words(susp_page,{
            0xC0012D00,3,2,
            0xC0023200,0x02053000,0,wait_child_n,
            0xC0012D00,44,2,
        });
        st32(wait_mem,1);
        for (int i = 0; i < 2; ++i) {
            submit_cp(cp,{0xC0023200,susp_page,0,susp_n});
            assert(cp.run(40) == latte::Result::Idle && cp.last_draw.count == 44);
        }
        for (int f = 0; f < 2; ++f) {
            resources.next_frame();
            MEM(susp_page + 0xF00)[0] ^= 1;
            submit_cp(cp,{0xC0023200,susp_page,0,susp_n});
            assert(cp.run(40) == latte::Result::Idle && cp.last_draw.count == 44);
        }
        st32(wait_mem,0);
        submit_cp(cp,{0xC0023200,susp_page,0,susp_n});
        assert(cp.run(40) == latte::Result::Waiting && cp.last_draw.count == 3);
        // Patch the 2nd draw in the suspended needs_verify parent before waking WAIT_REG_MEM.
        st32(susp_page + 8 * 4, 77);
        st32(wait_mem,1);
        assert(cp.run(40) == latte::Result::Idle && cp.last_draw.count == 77);

        // (iii) Patch needs_verify DL during its own first Draw (without publish()) -> 2nd Draw sees patch!
        patch_on_draw_addr = parent_page + 8 * 4;
        patch_on_draw_val = 88;
        submit_cp(cp,{0xC0023200,parent_page,0,parent_n});
        assert(cp.run(40) == latte::Result::Idle && cp.last_draw.count == 88);

        // (iv) Target + live DL sharing a hot page: target stays armed, DL goes needs_verify, list_epoch stops bumping.
        constexpr uint32_t shared_page = 0x02060000;
        auto shared_ct = fixture_surface(shared_page);
        shared_ct.width = 16; shared_ct.height = 16; shared_ct.tile_mode = 0;
        gx2::calc_surface(shared_ct);
        resources.color(shared_ct);
        resources.written(shared_ct);
        const uint32_t shared_dl_addr = shared_page + 0x800;
        const uint32_t shared_dl_n = put_words(shared_dl_addr,{0xC0012D00,9,2});
        for (int i = 0; i < 2; ++i) {
            submit_cp(cp,{0xC0023200,shared_dl_addr,0,shared_dl_n});
            assert(cp.run(20) == latte::Result::Idle && cp.last_draw.count == 9);
        }
        for (int f = 0; f < 2; ++f) {
            resources.next_frame();
            MEM(shared_page + 0xF00)[0] ^= 1;
            latte::set_current_submission(uint64_t(200 + f));
            resources.submission_draw();
            submit_cp(cp,{0xC0023200,shared_dl_addr,0,shared_dl_n});
            assert(cp.run(20) == latte::Result::Idle);
        }
        const uint64_t shared_ep = pages.display_list_epoch();
        for (int f = 0; f < 3; ++f) {
            resources.next_frame();
            MEM(shared_page + 0xF00)[0] ^= 1;
            latte::set_current_submission(uint64_t(210 + f));
            resources.submission_draw();
            submit_cp(cp,{0xC0023200,shared_dl_addr,0,shared_dl_n});
            assert(cp.run(20) == latte::Result::Idle && cp.last_draw.count == 9);
        }
        // Target faults on shared_page must NOT bump display_list_epoch once DL transitioned to needs_verify!
        assert(pages.display_list_epoch() == shared_ep);
        // Target itself MUST still be armed and detect writes.
        const uint64_t before_t = binding->writes.current_epoch();
        MEM(shared_page)[0] ^= 0x33;
        latte::set_current_submission(220);
        resources.submission_draw();
        assert(binding->writes.page_epoch(shared_page) > before_t);
        // And DL edits on shared_page MUST still be detected via needs_verify memcmp.
        st32(shared_dl_addr + 4, 66);
        submit_cp(cp,{0xC0023200,shared_dl_addr,0,shared_dl_n});
        assert(cp.run(20) == latte::Result::Idle && cp.last_draw.count == 66);

        cp.set_display_list_tracker({});
    }
    recorder.finish(true);
}

void staged_guest_read() {
    // 0. Portable fread_staged semantics (unconditional, independent of userfaultfd availability).
    {
        uint8_t pbuf[16];
        std::memset(pbuf, 0xCC, sizeof pbuf);
        // Partial trailing element (6-byte file read as 2 x 4-byte elements): copies all 6 bytes,
        // returns 1 complete element, and leaves bytes past EOF untouched (0xCC).
        FILE *fp_partial = std::tmpfile();
        assert(fp_partial);
        const uint8_t partial_data[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
        assert(std::fwrite(partial_data, 1, sizeof partial_data, fp_partial) == sizeof partial_data);
        std::rewind(fp_partial);
        assert(platform::fread_staged(pbuf, 4, 2, fp_partial) == 1);
        std::fclose(fp_partial);
        assert(std::memcmp(pbuf, partial_data, sizeof partial_data) == 0);
        assert(pbuf[6] == 0xCC && pbuf[7] == 0xCC);

        // Oversized element at EOF must NOT attempt a huge allocation, and size*count overflow returns 0 with EOVERFLOW.
        FILE *fp_empty = std::tmpfile();
        assert(fp_empty);
        assert(platform::fread_staged(pbuf, size_t(512u) << 20, 1, fp_empty) == 0);
        errno = 0;
        assert(platform::fread_staged(pbuf, SIZE_MAX / 2 + 1, 3, fp_empty) == 0 && errno == EOVERFLOW);
        std::fclose(fp_empty);

#if defined(__linux__) && defined(__GLIBC__)
        // Real stream error (EIO after 3 bytes): preserves ferror + errno, copies only bytes read, leaves tail untouched.
        struct FailCookie {
            size_t pos = 0;
            uint8_t data[3] = {0xAA, 0xBB, 0xCC};
        };
        auto run_cookie_case = [](size_t elem_size, size_t elem_count, size_t expect_ret) {
            FailCookie cookie;
            cookie_io_functions_t funcs{};
            funcs.read = [](void *c, char *out, size_t len) -> ssize_t {
                auto *fc = static_cast<FailCookie *>(c);
                if (fc->pos < sizeof fc->data) {
                    const size_t n = std::min(len, sizeof(fc->data) - fc->pos);
                    std::memcpy(out, fc->data + fc->pos, n);
                    fc->pos += n;
                    return ssize_t(n);
                }
                errno = EIO;
                return -1;
            };
            FILE *fp_err = fopencookie(&cookie, "rb", funcs);
            assert(fp_err);
            std::setvbuf(fp_err, nullptr, _IONBF, 0);
            uint8_t err_buf[8];
            std::memset(err_buf, 0xDD, sizeof err_buf);
            errno = 0;
            const size_t got = platform::fread_staged(err_buf, elem_size, elem_count, fp_err);
            const int saved_errno = errno;
            const int has_err = std::ferror(fp_err);
            std::fclose(fp_err);
            assert(got == expect_ret);
            assert(has_err != 0);
            assert(saved_errno == EIO);
            assert(err_buf[0] == 0xAA && err_buf[1] == 0xBB && err_buf[2] == 0xCC);
            for (size_t i = 3; i < sizeof err_buf; ++i) assert(err_buf[i] == 0xDD);
        };
        run_cookie_case(4, 2, 0);
        run_cookie_case(1, 8, 3);
#endif
    }
#ifdef __linux__
    using namespace gx2::vk;
    lookup_window = true;
    struct ResetWindow { ~ResetWindow() { lookup_window = false; } } reset_window;

    // 1. Sync-UFFD WP test: read a 9,192-byte (2.24-page) file into an 8-page WP-armed buffer.
    // Direct fread fails with EFAULT; staged fread succeeds with 0 EFAULT, faults only pages 0..2,
    // and leaves pages 3..7 untouched and still WP-armed.
    constexpr size_t kPage = gx2::kBlockBytes;
    constexpr size_t kPages = 8;
    constexpr size_t kFileBytes = 9192;
    uint8_t *buf = static_cast<uint8_t *>(mmap(nullptr, kPages * kPage, PROT_READ | PROT_WRITE,
                                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(buf != MAP_FAILED);
    std::memset(buf, 0xCC, kPages * kPage);
    int uffd = int(syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY));
    if (uffd >= 0) {
        uffdio_api api{UFFD_API, UFFD_FEATURE_PAGEFAULT_FLAG_WP | UFFD_FEATURE_WP_UNPOPULATED, 0};
        if (ioctl(uffd, UFFDIO_API, &api) == 0) {
            uffdio_register reg{{uint64_t(buf), kPages * kPage}, UFFDIO_REGISTER_MODE_WP, 0};
            assert(ioctl(uffd, UFFDIO_REGISTER, &reg) == 0);
            uffdio_writeprotect arm{{uint64_t(buf), kPages * kPage}, UFFDIO_WRITEPROTECT_MODE_WP};
            assert(ioctl(uffd, UFFDIO_WRITEPROTECT, &arm) == 0);

            int wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            assert(wake >= 0);
            std::atomic<bool> stop{false};
            std::atomic<uint32_t> fault_mask{0};
            std::thread worker([&] {
                pollfd pfds[2]{{uffd, POLLIN, 0}, {wake, POLLIN, 0}};
                while (!stop.load(std::memory_order_acquire)) {
                    if (poll(pfds, 2, -1) <= 0) continue;
                    if (pfds[0].revents & POLLIN) {
                        uffd_msg msg{};
                        while (read(uffd, &msg, sizeof msg) == sizeof msg) {
                            if (msg.event == UFFD_EVENT_PAGEFAULT) {
                                const uint64_t pg = msg.arg.pagefault.address & ~(uint64_t(kPage) - 1);
                                const size_t idx = (pg - uint64_t(buf)) / kPage;
                                if (idx < kPages) fault_mask.fetch_or(1u << idx, std::memory_order_relaxed);
                                uffdio_writeprotect wp{{pg, kPage}, 0};
                                ioctl(uffd, UFFDIO_WRITEPROTECT, &wp);
                            }
                        }
                    }
                }
            });

            std::vector<uint8_t> expected(kFileBytes);
            for (size_t i = 0; i < kFileBytes; ++i) expected[i] = uint8_t((i * 73 + 19) & 0xFF);
            FILE *fp = std::tmpfile();
            assert(fp);
            assert(std::fwrite(expected.data(), 1, kFileBytes, fp) == kFileBytes);
            std::rewind(fp);

            // Staged read with size=1, count=kPages*kPage (EOF ends at page 2, before pages 3..7).
            const uint64_t efaults0 = platform::staged_read_efaults();
            const size_t got = platform::fread_staged(buf, 1, kPages * kPage, fp);
            assert(got == kFileBytes);
            assert(platform::staged_read_efaults() == efaults0);
            assert(std::memcmp(buf, expected.data(), kFileBytes) == 0);
            for (size_t i = kFileBytes; i < kPages * kPage; ++i) assert(buf[i] == 0xCC);
            assert(fault_mask.load() == 0x7u); // pages 0, 1, 2 only; pages 3..7 stayed armed

            // Reset buffer, re-arm, and test size > 1 (512-byte elements: 9192 / 512 = 17 full elements + 488-byte tail).
            std::memset(buf, 0xCC, kPages * kPage);
            assert(ioctl(uffd, UFFDIO_WRITEPROTECT, &arm) == 0);
            fault_mask.store(0);
            std::rewind(fp);
            const size_t elems = platform::fread_staged(buf, 512, 64, fp);
            assert(elems == kFileBytes / 512);
            assert(platform::staged_read_efaults() == efaults0);
            assert(std::memcmp(buf, expected.data(), kFileBytes) == 0);
            for (size_t i = kFileBytes; i < kPages * kPage; ++i) assert(buf[i] == 0xCC);
            assert(fault_mask.load() == 0x7u); // 9192 bytes touches pages 0, 1, 2 only

            std::fclose(fp);
            stop.store(true, std::memory_order_release);
            const uint64_t one = 1;
            assert(write(wake, &one, sizeof one) == sizeof one);
            worker.join();
            close(wake);
        }
        close(uffd);
    }
    munmap(buf, kPages * kPage);

    // 2. Adjacent GPU-owned color target past EOF must retain GPU ownership when fread_staged reads up to EOF.
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    Resources resources(device, recorder, ram);
    constexpr uint32_t read_addr = 0x02070000;
    constexpr uint32_t ct_addr = 0x02073000; // page 3: right after 9,192-byte file
    auto ct = fixture_surface(ct_addr);
    std::memset(MEM(ct_addr), 0x11, ct.image_size);
    auto img = resources.color(ct).image;
    recorder.clear(img, {0, 1, 0, 1});
    resources.written(ct);
    FILE *fp = std::tmpfile();
    assert(fp);
    std::vector<uint8_t> payload(kFileBytes, 0x5A);
    assert(std::fwrite(payload.data(), 1, payload.size(), fp) == payload.size());
    std::rewind(fp);
    const size_t moved = platform::fread_staged(MEM(read_addr), 1, 8 * kPage, fp);
    std::fclose(fp);
    assert(moved == kFileBytes);
    assert(MEM(read_addr)[0] == 0x5A && MEM(read_addr)[kFileBytes - 1] == 0x5A);
    assert(MEM(ct_addr)[0] == 0x11);
    resources.guest_changed(read_addr, 8 * kPage);
    expect_rgba(recorder.readback(resources.drawn_color(ct)), {0, 255, 0, 255});
    recorder.finish(true);
#endif
}

void tiered_sync_uffd() {
#ifdef __linux__
    using namespace gx2::vk;
    using Dirty = gx2::WriteTracker::Dirty;
    using WatchKind = gx2::WriteTracker::WatchKind;
    constexpr uint32_t kPage = gx2::kBlockBytes;
    const char *env_mode = std::getenv("RECOMP_WRITE_TRACKER");
    const bool expect_async = env_mode && !std::strcmp(env_mode, "async");

    auto count_vmas = [](uintptr_t start, uintptr_t end) -> size_t {
        FILE *f = std::fopen("/proc/self/maps", "r");
        assert(f);
        size_t n = 0;
        char line[512];
        while (std::fgets(line, sizeof line, f)) {
            unsigned long long a = 0, b = 0;
            if (std::sscanf(line, "%llx-%llx", &a, &b) == 2 && b > start && a < end) ++n;
        }
        std::fclose(f);
        return n;
    };

    lookup_window = true;
    struct ResetWindow { ~ResetWindow() { lookup_window = false; latte::set_current_submission(0); } } reset_window;

    // 1. Mode selection + unpopulated zero-page first write + 0 PAGEMAP_SCAN on cold sync pages.
    {
        gx2::GuestPageTable pages;
        gx2::WriteTracker tracker(ram, &pages);
        if (!tracker.is_available()) {
            std::puts("tiered-sync-uffd: write tracking unavailable");
            return;
        }
        if (expect_async) {
            assert(!tracker.is_sync_mode());
            assert(tracker.track({0x02010000, kPage}, nullptr, WatchKind::Target));
            ram[0x02010000] = 0x5A;
            assert(tracker.written({0x02010000, kPage}) == Dirty::Image);
            tracker.untrack({0x02010000, kPage}, WatchKind::Target);
            return;
        }
        assert(tracker.is_sync_mode());
        tracker.register_arenas();
        const uintptr_t arena_start = uintptr_t(ram) + 0x02000000u;
        const uintptr_t arena_end = arena_start + (2u << 20);
        assert(count_vmas(arena_start, arena_end) == 1);

        // Freshly mmapped, never-touched page inside 2 MiB slab tests UFFD_FEATURE_WP_UNPOPULATED.
        constexpr uint32_t unpop_addr = 0x021E0000;
        assert(tracker.track({unpop_addr, kPage}, nullptr, WatchKind::Target));
        assert(tracker.scan_count() == 0);
        const uint64_t f0 = tracker.sync_fault_count();
        ram[unpop_addr + 7] = 0x42;
        assert(tracker.sync_fault_count() == f0 + 1);
        assert(tracker.written({unpop_addr, kPage}) == Dirty::Image);
        assert(tracker.scan_count() == 0);
        assert(tracker.written({unpop_addr, kPage}) == Dirty::Clean);
        ram[unpop_addr + 7] = 0x43;
        assert(tracker.sync_fault_count() == f0 + 2);
        assert(tracker.written({unpop_addr, kPage}) == Dirty::Image);
        assert(tracker.scan_count() == 0);

        // 2. Duplicate concurrent faults from 4 threads on the same page.
        constexpr uint32_t race_addr = 0x021D0000;
        assert(tracker.track({race_addr, kPage}, nullptr, WatchKind::Target));
        std::atomic<int> ready{0};
        std::atomic<bool> go{false};
        std::array<std::thread, 4> writers;
        for (int t = 0; t < 4; ++t) {
            writers[t] = std::thread([&, t] {
                ready.fetch_add(1, std::memory_order_acq_rel);
                while (!go.load(std::memory_order_acquire)) {}
                for (int r = 0; r < 16; ++r) ram[race_addr + t * 64 + r] = uint8_t(0xA0 + t);
            });
        }
        while (ready.load(std::memory_order_acquire) < 4) {}
        go.store(true, std::memory_order_release);
        for (auto &w : writers) w.join();
        for (int t = 0; t < 4; ++t) assert(ram[race_addr + t * 64] == uint8_t(0xA0 + t));
        assert(tracker.written({race_addr, kPage}) == Dirty::Image);
        assert(tracker.written({race_addr, kPage}) == Dirty::Clean);
        tracker.untrack({race_addr, kPage}, WatchKind::Target);

        // 3. Explicit unprotect() on cold Sync pages reports dirty without inflating fault_frames / demoting.
        constexpr uint32_t unprot_addr = 0x021C0000;
        assert(tracker.track({unprot_addr, 4 * kPage}, nullptr, WatchKind::Target));
        for (int f = 1; f <= 5; ++f) {
            tracker.set_frame(uint64_t(f));
            const uint64_t sf_before = tracker.sync_fault_count();
            assert(tracker.unprotect({unprot_addr, 4 * kPage}));
            std::memset(ram + unprot_addr, uint8_t(f), 4 * kPage);
            assert(tracker.sync_fault_count() == sf_before);
            assert(tracker.written({unprot_addr, 4 * kPage}) == Dirty::Image);
            assert(tracker.written({unprot_addr, 4 * kPage}) == Dirty::Clean);
        }
        assert(tracker.hot_async_page_count() == 0);
        tracker.untrack({unprot_addr, 4 * kPage}, WatchKind::Target);

        // 4. Hot target demotion uffd_sync -> uffd_async after >= 3 fault frames, same-byte 0x77->0x77 detection,
        //    neighbor isolation, mixed-tier unprotect(), and VMA coalescing back to 1 VMA on untrack.
        constexpr uint32_t hot_addr = 0x02180000, cold_neighbor = 0x02181000;
        assert(tracker.track({hot_addr, kPage}, nullptr, WatchKind::Target));
        assert(tracker.track({cold_neighbor, kPage}, nullptr, WatchKind::Target));
        for (int f = 1; f <= 3; ++f) {
            tracker.set_frame(uint64_t(10 + f));
            ram[hot_addr] = uint8_t(0x70 + f);
            assert(tracker.written({hot_addr, kPage}) == Dirty::Image);
        }
        assert(tracker.hot_async_page_count() == 1);
        // Same-byte 0x77 -> 0x77 rewrites on demoted hot target must incur 0 sync faults and still bump page_epoch!
        ram[hot_addr] = 0x77;
        assert(tracker.written({hot_addr, kPage}) == Dirty::Image);
        const uint64_t sf_steady = tracker.sync_fault_count();
        for (int f = 0; f < 6; ++f) {
            tracker.set_frame(uint64_t(20 + f));
            const uint64_t ep_before = tracker.current_epoch();
            ram[hot_addr] = 0x77;
            assert(tracker.written({hot_addr, kPage}) == Dirty::Image);
            assert(tracker.page_epoch(hot_addr) > ep_before);
        }
        assert(tracker.sync_fault_count() == sf_steady);
        // Neighbor page must still be in uffd_sync and trigger a sync fault.
        ram[cold_neighbor] = 0x99;
        assert(tracker.sync_fault_count() == sf_steady + 1);
        assert(tracker.written({cold_neighbor, kPage}) == Dirty::Image);
        assert(tracker.hot_async_page_count() == 1);
        // Mixed-tier unprotect spanning both hot_addr (Async) and cold_neighbor (Sync).
        const uint64_t sf_mix = tracker.sync_fault_count();
        assert(tracker.unprotect({hot_addr, 2 * kPage}));
        std::memset(ram + hot_addr, 0x55, 2 * kPage);
        assert(tracker.sync_fault_count() == sf_mix);
        assert(tracker.written({hot_addr, 2 * kPage}) == Dirty::Image);
        assert(tracker.written({hot_addr, 2 * kPage}) == Dirty::Clean);
        // Untracking a hot Target while a surviving Texture shares the page migrates back to Sync
        // and records a handoff epoch so the surviving Texture never misses a concurrent write.
        uint64_t tex_seen = 0;
        assert(tracker.track({hot_addr, kPage}, &tex_seen, WatchKind::Texture));
        ram[hot_addr] = 0xAB;
        tracker.untrack({hot_addr, kPage}, WatchKind::Target);
        assert(tracker.hot_async_page_count() == 0);
        assert(tracker.written({hot_addr, kPage}, &tex_seen) == Dirty::Image);
        tracker.untrack({hot_addr, kPage}, WatchKind::Texture);
        tracker.untrack({cold_neighbor, kPage}, WatchKind::Target);
        tracker.untrack({unpop_addr, kPage}, WatchKind::Target);
        assert(tracker.hot_async_page_count() == 0);
        assert(count_vmas(arena_start, arena_end) == 1);

        // 5. Non-target sequential fault-around (StaticGeom) with hard boundary stop at Target and DisplayList,
        //    and dirty-epoch accounting for EVERY unprotected page.
        constexpr uint32_t seq_pages = 128;
        constexpr uint32_t seq_base = 0x02040000;
        constexpr uint32_t target_guard = seq_base + seq_pages * kPage;
        constexpr uint32_t dl_guard = target_guard + kPage;
        assert(tracker.track({seq_base, seq_pages * kPage}, nullptr, WatchKind::StaticGeom));
        pages.add_flag_range(seq_base, seq_pages * kPage, gx2::PageKind::StaticGeom);
        assert(tracker.track({target_guard, kPage}, nullptr, WatchKind::Target));
        assert(tracker.track({dl_guard, kPage}, nullptr, WatchKind::DisplayList));
        tracker.set_frame(40);
        const uint64_t sf_seq0 = tracker.sync_fault_count();
        const uint64_t fa_seq0 = tracker.fault_around_pages();
        const uint64_t ep_seq0 = tracker.current_epoch();
        for (uint32_t i = 0; i < seq_pages; ++i) ram[seq_base + i * kPage] = uint8_t(i + 1);
        const uint64_t sf_seq_delta = tracker.sync_fault_count() - sf_seq0;
        const uint64_t fa_seq_delta = tracker.fault_around_pages() - fa_seq0;
        assert(sf_seq_delta <= 16);
        assert(fa_seq_delta >= 100);
        assert(tracker.sync_tracked_static_pages());
        for (uint32_t i = 0; i < seq_pages; ++i) {
            const uint32_t a = seq_base + i * kPage;
            assert(tracker.page_epoch(a) > ep_seq0);
            assert(pages.page_dirty_epoch(a) > ep_seq0);
        }
        // Adjacent Target and DisplayList guard pages MUST remain armed and clean!
        assert(tracker.written({target_guard, kPage}) == Dirty::Clean);
        assert(tracker.written({dl_guard, kPage}) == Dirty::Clean);
        const uint64_t sf_guard = tracker.sync_fault_count();
        ram[target_guard] = 0xEE;
        assert(tracker.sync_fault_count() == sf_guard + 1);
        assert(tracker.written({target_guard, kPage}) == Dirty::Image);
        ram[dl_guard] = 0xDD;
        assert(tracker.sync_fault_count() == sf_guard + 2);
        assert(tracker.written({dl_guard, kPage}) == Dirty::Image);
        pages.remove_flag_range(seq_base, seq_pages * kPage, gx2::PageKind::StaticGeom);
        tracker.untrack({seq_base, seq_pages * kPage}, WatchKind::StaticGeom);
        tracker.untrack({target_guard, kPage}, WatchKind::Target);
        tracker.untrack({dl_guard, kPage}, WatchKind::DisplayList);

        // 6. Clean idempotent close() teardown under active concurrent writer threads.
        constexpr uint32_t close_base = 0x02100000;
        constexpr uint32_t close_pages = 64;
        assert(tracker.track({close_base, close_pages * kPage}, nullptr, WatchKind::Target));
        std::atomic<bool> stop_writers{false};
        std::array<std::thread, 4> hammer;
        for (int t = 0; t < 4; ++t) {
            hammer[t] = std::thread([&, t] {
                uint32_t idx = uint32_t(t) * 16;
                while (!stop_writers.load(std::memory_order_relaxed)) {
                    ram[close_base + (idx % close_pages) * kPage + t] ^= 1;
                    ++idx;
                }
            });
        }
        for (int i = 0; i < 8; ++i) {
            tracker.written({close_base, close_pages * kPage});
            std::this_thread::yield();
        }
        tracker.close();
        tracker.close(); // idempotent
        assert(!tracker.is_available() && !tracker.is_sync_mode());
        stop_writers.store(true, std::memory_order_relaxed);
        for (auto &w : hammer) w.join();
    }

    // 7. End-to-end Resources test: fault-around StaticGeom upload detects edit on page 100 (non-faulting page)
    //    and hot Target preserves 40da95d depth-clear-submission-order same-byte rewrite after Async demotion.
    {
        auto &device = display::open_vulkan().device;
        Recorder recorder(device);
        Resources resources(device, recorder, ram);
        std::recursive_mutex lock;
        auto binding = resources.display_list_tracker(lock).lock();
        assert(binding && binding->writes.is_sync_mode());

        // 7a. 128-page StaticGeom sequential overwrite: edit on page 100 must NOT reuse stale geometry.
        constexpr uint32_t vb_base = 0x02040000;
        constexpr uint32_t vb_size = 128 * kPage;
        std::memset(MEM(vb_base), 0x11, vb_size);
        constexpr GeometryKey vb_key{vb_base, vb_size};
        resources.begin_batch();
        const auto s0 = resources.geometry_data(vb_key, std::as_bytes(std::span(MEM(vb_base), vb_size)));
        assert(s0.buffer);
        recorder.finish(true);

        resources.next_frame();
        // Write pages 0..99 with unchanged byte 0x11 (triggers fault-around over page 100), then edit page 100!
        for (uint32_t i = 0; i < 100; ++i) MEM(vb_base + i * kPage)[0] = 0x11;
        MEM(vb_base + 100 * kPage)[0] = 0x99;
        resources.begin_batch();
        const auto s1 = resources.geometry_data(vb_key, std::as_bytes(std::span(MEM(vb_base), vb_size)));
        assert(s1.address != s0.address);
        recorder.finish(true);

        // 7b. Hot Target demoted to uffd_async preserves full 40da95d depth-clear-submission-order for 0x77 -> 0x77.
        constexpr uint32_t target_addr = 0x021A0000, word = 0x3d3d3d3d, cpu = target_addr + 0x100;
        const auto depth = fixture_surface(target_addr, 0x0e);
        const auto dspan = Resources::depth_word_span(depth, 0);
        auto clear_depth = [&](uint32_t value) {
            resources.depth_words_written(depth, value, 0, resources.fill_depth_words(depth, dspan, value));
        };
        auto expect_depth = [&](bool kept) {
            for (uint32_t a = target_addr; a < target_addr + dspan.size; ++a)
                assert(MEM(a)[0] == (kept && a >= cpu && a < cpu + 8 ? 0x77 : 0x3d));
        };
        std::memset(MEM(target_addr), 0x00, dspan.size);
        resources.depth(depth);
        resources.written(depth, 0, 0, true);
        // Fault target_addr across 3 frames so page 0 demotes to uffd_async.
        for (int f = 0; f < 3; ++f) {
            resources.next_frame();
            MEM(target_addr)[0] = uint8_t(0x10 + f);
            latte::set_current_submission(uint64_t(500 + f));
            resources.submission_draw();
        }
        assert(binding->writes.hot_async_page_count() >= 1);
        // Pre-submission write of 0x77 is overwritten by submission's depth clear; mid-submission
        // same-byte 0x77 rewrite (0 sync faults!) survives depth clear AND store_surface.
        std::fill_n(MEM(cpu), 8, uint8_t(0x77));
        latte::set_current_submission(600);
        resources.submission_draw();
        const uint64_t sf_sub = binding->writes.sync_fault_count();
        clear_depth(word);
        expect_depth(false);
        resources.written(depth, 0, 0, true);
        std::fill_n(MEM(cpu), 8, uint8_t(0x77)); // same-byte rewrite during stall!
        clear_depth(word);
        expect_depth(true);
        resources.written(depth, 0, 0, true);
        resources.store_surface(depth);
        expect_depth(true);
        assert(binding->writes.sync_fault_count() == sf_sub);

        // 7c. Permanent rearm failure during submission_draw(): pre-submission CPU writes MUST be
        //     overwritten by the submission's clear/store (never falsely preserved), while
        //     post-submission CPU writes ARE preserved across fill_depth_words / store_surface.
        constexpr uint32_t fail_addr = 0x021B0000, fail_cpu = fail_addr + 0x100;
        const auto fail_depth = fixture_surface(fail_addr, 0x0e);
        const auto fail_span = Resources::depth_word_span(fail_depth, 0);
        std::memset(MEM(fail_addr), 0x00, fail_span.size);
        latte::set_current_submission(0);
        resources.depth(fail_depth);
        resources.written(fail_depth, 0, 0, true);
        MEM(fail_addr)[0] = 0x22; // pre-submission write: triggers fault before submission_draw
        static uint64_t s_fail_rearm_start = 0;
        static uint64_t s_fail_rearm_end = 0;
        s_fail_rearm_start = uint64_t(ram) + fail_addr;
        s_fail_rearm_end = s_fail_rearm_start + fail_span.size;
        binding->writes.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
            if (req == UFFDIO_WRITEPROTECT) {
                const auto *wp = static_cast<const uffdio_writeprotect *>(arg);
                if ((wp->mode & UFFDIO_WRITEPROTECT_MODE_WP) &&
                    wp->range.start < s_fail_rearm_end &&
                    wp->range.start + wp->range.len > s_fail_rearm_start) {
                    errno = ENOMEM;
                    return -1;
                }
            }
            return ::ioctl(fd, req, arg);
        });
        // (i) With no post-submission CPU write, pre-submission 0x22 must be overwritten to 0x3d.
        latte::set_current_submission(700);
        resources.submission_draw(); // rearm fails -> broken submission snapshot captures 0x22
        resources.depth_words_written(fail_depth, word, 0, resources.fill_depth_words(fail_depth, fail_span, word));
        assert(MEM(fail_addr)[0] == 0x3d);
        resources.store_surface(fail_depth);
        assert(MEM(fail_addr)[0] == 0x3d);

        // (ii) With both pre-submission 0x22 and post-submission 0x77, 0x22 is overwritten and 0x77 survives.
        MEM(fail_addr)[0] = 0x22;
        latte::set_current_submission(701);
        resources.submission_draw(); // still broken -> snapshot captures 0x22
        std::fill_n(MEM(fail_cpu), 8, uint8_t(0x77)); // written after submission boundary while broken
        resources.depth_words_written(fail_depth, word, 0, resources.fill_depth_words(fail_depth, fail_span, word));
        resources.store_surface(fail_depth);
        assert(MEM(fail_addr)[0] == 0x3d);
        for (uint32_t a = fail_cpu; a < fail_cpu + 8; ++a) assert(MEM(a)[0] == 0x77);
        binding->writes.set_test_ioctl(nullptr);
        bool recovered = false;
        binding->writes.written(fail_span, nullptr, &recovered);
        assert(recovered);

        // 7d. Failed PAGEMAP_SCAN on a demoted hot-async target during submission_draw() marks the
        //     page broken so submission_draw() snapshots it: pre-submission 0x22 is overwritten to
        //     0x3d while post-submission 0x77 survives fill_depth_words and store_surface.
        static uint64_t s_fail_scan_start = 0, s_fail_scan_end = 0;
        s_fail_scan_start = uint64_t(ram) + target_addr;
        s_fail_scan_end = s_fail_scan_start + dspan.size;
        MEM(target_addr)[0] = 0x22;
        binding->writes.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
            if (req == PAGEMAP_SCAN) {
                const auto *sc = static_cast<const pm_scan_arg *>(arg);
                if (sc->start < s_fail_scan_end && sc->end > s_fail_scan_start) {
                    errno = ENOMEM;
                    return -1;
                }
            }
            return ::ioctl(fd, req, arg);
        });
        latte::set_current_submission(710);
        resources.submission_draw(); // PAGEMAP_SCAN on hot_async target_addr fails -> marks kBrokenAsync -> snapshots 0x22
        assert(binding->writes.is_page_broken(target_addr / kPage));
        std::fill_n(MEM(cpu), 8, uint8_t(0x88));
        clear_depth(word);
        resources.store_surface(depth);
        assert(MEM(target_addr)[0] == 0x3d);
        for (uint32_t a = cpu; a < cpu + 8; ++a) assert(MEM(a)[0] == 0x88);
        binding->writes.set_test_ioctl(nullptr);
        recovered = false;
        binding->writes.written(dspan, nullptr, &recovered);
        assert(recovered);
        assert(!binding->writes.is_page_broken(target_addr / kPage));

        // 7e. Healthy submission_draw() followed by failed PAGEMAP_SCAN inside cpu_writes_after_gpu():
        //     (i) With valid baseline (no pre-submission write), post-submission 0x99 is preserved
        //         even though page_epoch did not advance past submission_draw().
        //     (ii) With pre-submission 0x22 (clears baseline_valid at submission_draw()) and NO
        //          post-submission write, pre-submission 0x22 is NOT falsely preserved.
        latte::set_current_submission(0);
        clear_depth(word); // establish clean 0x3d baseline BEFORE submission 711
        resources.written(depth, 0, 0, true);
        recovered = false;
        binding->writes.written(dspan, nullptr, &recovered);
        assert(recovered);
        assert(binding->writes.baseline_pages()[target_addr / kPage] == 1);
        latte::set_current_submission(711);
        resources.submission_draw();
        const uint64_t ep_at_711 = binding->writes.page_epoch(target_addr);
        assert(binding->writes.baseline_pages()[target_addr / kPage] == 1);
        std::fill_n(MEM(cpu), 8, uint8_t(0x99));
        binding->writes.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
            if (req == PAGEMAP_SCAN) {
                const auto *sc = static_cast<const pm_scan_arg *>(arg);
                if (sc->start < s_fail_scan_end && sc->end > s_fail_scan_start) {
                    errno = ENOMEM;
                    return -1;
                }
            }
            return ::ioctl(fd, req, arg);
        });
        assert(binding->writes.page_epoch(target_addr) == ep_at_711);
        clear_depth(word);
        resources.store_surface(depth);
        for (uint32_t a = cpu; a < cpu + 8; ++a) assert(MEM(a)[0] == 0x99);
        binding->writes.set_test_ioctl(nullptr);
        recovered = false;
        binding->writes.written(dspan, nullptr, &recovered);
        assert(recovered);

        // (ii) Pre-submission 0x22 + healthy submission 712 + failed PAGEMAP_SCAN -> 0x22 overwritten to 0x3d.
        latte::set_current_submission(0);
        clear_depth(word);
        resources.written(depth, 0, 0, true);
        MEM(target_addr)[0] = 0x22;
        latte::set_current_submission(712);
        resources.submission_draw();
        assert(binding->writes.baseline_pages()[target_addr / kPage] == 0);
        auto fail_target_scan = [](int fd, unsigned long req, void *arg) -> int {
            if (req == PAGEMAP_SCAN) {
                const auto *sc = static_cast<const pm_scan_arg *>(arg);
                if (sc->start < s_fail_scan_end && sc->end > s_fail_scan_start) {
                    errno = ENOMEM;
                    return -1;
                }
            }
            return ::ioctl(fd, req, arg);
        };
        binding->writes.set_test_ioctl(fail_target_scan);
        clear_depth(word);
        resources.store_surface(depth);
        assert(MEM(target_addr)[0] == 0x3d);
        binding->writes.set_test_ioctl(nullptr);
        recovered = false;
        binding->writes.written(dspan, nullptr, &recovered);
        assert(recovered);

        // (iii) Intervening failed scan between healthy submission 713 and clear_depth must not
        //       fabricate a post-submission write epoch via recovery and falsely preserve 0x22.
        latte::set_current_submission(0);
        clear_depth(word);
        resources.written(depth, 0, 0, true);
        MEM(target_addr)[0] = 0x22;
        latte::set_current_submission(713);
        resources.submission_draw();
        assert(binding->writes.baseline_pages()[target_addr / kPage] == 0);
        const uint64_t obs_at_713 = binding->writes.observed_page_epoch(target_addr);
        binding->writes.set_test_ioctl(fail_target_scan);
        bool failed_mid = true;
        binding->writes.written(dspan, nullptr, &failed_mid);
        assert(!failed_mid);
        assert(binding->writes.is_page_broken(target_addr / kPage));
        clear_depth(word);
        resources.store_surface(depth);
        assert(binding->writes.observed_page_epoch(target_addr) == obs_at_713);
        assert(MEM(target_addr)[0] == 0x3d);
        binding->writes.set_test_ioctl(nullptr);
        recovered = false;
        binding->writes.written(dspan, nullptr, &recovered);
        assert(recovered);
        assert(!binding->writes.is_page_broken(target_addr / kPage));

        // (iv) Transient scan failure ending before clear_depth:
        //      (a) Clean page recovers without advancing observed_page_epoch (0x22 overwritten).
        //      (b) Genuine post-submission 0x99 is still observed on recovery and preserved.
        latte::set_current_submission(0);
        clear_depth(word);
        resources.written(depth, 0, 0, true);
        MEM(target_addr)[0] = 0x22;
        latte::set_current_submission(714);
        resources.submission_draw();
        assert(binding->writes.baseline_pages()[target_addr / kPage] == 0);
        binding->writes.set_test_ioctl(fail_target_scan);
        failed_mid = true;
        binding->writes.written(dspan, nullptr, &failed_mid);
        assert(!failed_mid);
        assert(binding->writes.is_page_broken(target_addr / kPage));
        binding->writes.set_test_ioctl(nullptr);
        clear_depth(word);
        resources.store_surface(depth);
        assert(!binding->writes.is_page_broken(target_addr / kPage));
        assert(MEM(target_addr)[0] == 0x3d);

        latte::set_current_submission(0);
        clear_depth(word);
        resources.written(depth, 0, 0, true);
        MEM(target_addr)[0] = 0x22;
        latte::set_current_submission(715);
        resources.submission_draw();
        assert(binding->writes.baseline_pages()[target_addr / kPage] == 0);
        std::fill_n(MEM(cpu), 8, uint8_t(0x99));
        binding->writes.set_test_ioctl(fail_target_scan);
        failed_mid = true;
        binding->writes.written(dspan, nullptr, &failed_mid);
        assert(!failed_mid);
        assert(binding->writes.is_page_broken(target_addr / kPage));
        binding->writes.set_test_ioctl(nullptr);
        clear_depth(word);
        resources.store_surface(depth);
        assert(!binding->writes.is_page_broken(target_addr / kPage));
        for (uint32_t a = cpu; a < cpu + 8; ++a) assert(MEM(a)[0] == 0x99);

        // (v) Cold sync target with pre-submission 0x22 (invalidating baseline_valid) followed by
        //     post-submission 0x99 whose worker WP-clear fails and emergency-unregisters: recovery
        //     must preserve the genuine pending fault as observed=true so 0x99 survives clear_depth.
        {
            constexpr uint32_t cold_addr = 0x021C0000, cold_cpu = cold_addr + 0x100;
            const auto cold_depth = fixture_surface(cold_addr, 0x0e);
            const auto cold_span = Resources::depth_word_span(cold_depth, 0);
            std::memset(MEM(cold_addr), 0x00, cold_span.size);
            auto clear_cold = [&](uint32_t w) {
                resources.depth_words_written(cold_depth, w, 0,
                                              resources.fill_depth_words(cold_depth, cold_span, w));
            };
            latte::set_current_submission(0);
            resources.depth(cold_depth);
            clear_cold(word);
            resources.written(cold_depth, 0, 0, true);
            MEM(cold_addr)[0] = 0x22;
            latte::set_current_submission(716);
            resources.submission_draw();
            assert(binding->writes.baseline_pages()[cold_addr / kPage] == 0);

            static uint64_t s_cold_fail_addr = 0;
            static std::atomic<bool> s_cold_unreg_done{false};
            s_cold_fail_addr = uint64_t(ram) + cold_addr;
            s_cold_unreg_done.store(false, std::memory_order_release);
            binding->writes.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
                if (req == UFFDIO_WRITEPROTECT) {
                    const auto *wp = static_cast<const uffdio_writeprotect *>(arg);
                    if (wp->mode == 0 &&
                        wp->range.start <= s_cold_fail_addr &&
                        wp->range.start + wp->range.len > s_cold_fail_addr) {
                        errno = EIO;
                        return -1;
                    }
                }
                const int rc = ::ioctl(fd, req, arg);
                if (req == UFFDIO_UNREGISTER && rc == 0) {
                    const auto *r = static_cast<const uffdio_range *>(arg);
                    if (r->start <= s_cold_fail_addr && r->start + r->len > s_cold_fail_addr)
                        s_cold_unreg_done.store(true, std::memory_order_release);
                }
                return rc;
            });
            std::fill_n(MEM(cold_cpu), 8, uint8_t(0x99));
            assert(s_cold_unreg_done.load(std::memory_order_acquire));
            binding->writes.set_test_ioctl(nullptr);
            clear_cold(word);
            resources.store_surface(cold_depth);
            assert(!binding->writes.is_page_broken(cold_addr / kPage));
            for (uint32_t a = cold_cpu; a < cold_cpu + 8; ++a) assert(MEM(a)[0] == 0x99);
        }
        latte::set_current_submission(0);
        recorder.finish(true);
    }

    // 7f. Failed explicit unprotect() with no subsequent write must not fabricate an observed epoch,
    //     and windowed fault_frames + coalesced PAGE_IS_WPALLOWED async scanning work cleanly.
    {
        gx2::GuestPageTable pt;
        gx2::WriteTracker tr(ram, &pt);
        if (tr.is_sync_mode()) {
            // (i) Failed explicit unprotect() with no subsequent write.
            constexpr uint32_t u_addr = 0x021E0000;
            const gx2::TextureSpan u_span{u_addr, kPage};
            uint64_t seen = 0;
            assert(tr.track(u_span, &seen, gx2::WriteTracker::WatchKind::Target));
            MEM(u_addr)[0] = 0x11;
            bool ok = false;
            assert(tr.written(u_span, &seen, &ok) != gx2::WriteTracker::Dirty::Clean);
            assert(ok);
            assert(tr.baseline_pages()[u_addr / kPage] == 0);
            const uint64_t obs_before = tr.observed_page_epoch(u_addr);

            static uint64_t s_u_addr = 0;
            s_u_addr = uint64_t(ram) + u_addr;
            tr.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
                if (req == UFFDIO_WRITEPROTECT) {
                    const auto *wp = static_cast<const uffdio_writeprotect *>(arg);
                    if (wp->mode == 0 &&
                        wp->range.start <= s_u_addr && wp->range.start + wp->range.len > s_u_addr) {
                        errno = EIO;
                        return -1;
                    }
                }
                return ::ioctl(fd, req, arg);
            });
            assert(!tr.unprotect(u_span));
            tr.set_test_ioctl(nullptr);
            ok = false;
            tr.written(u_span, nullptr, &ok);
            assert(ok);
            assert(tr.observed_page_epoch(u_addr) == obs_before);
            tr.untrack(u_span, gx2::WriteTracker::WatchKind::Target);

            // (ii) Windowed fault_frames and coalesced PAGE_IS_WPALLOWED async scanning:
            //      - Distant faults (> 32 frames apart) never demote a cold target page to async.
            //      - Across [Async0, DisarmedSync1, ArmedSync2, Async3], one coalesced PAGEMAP_SCAN
            //        detects both async writes, leaves DisarmedSync1 writable (no sync fault), leaves
            //        ArmedSync2 armed (triggers sync fault on write), and marks both async pages
            //        broken if PAGEMAP_SCAN fails.
            constexpr uint32_t sparse_addr = 0x021E2000;
            constexpr uint32_t layout_base = 0x021E4000;
            const gx2::TextureSpan s_span{sparse_addr, kPage};
            const gx2::TextureSpan p0{layout_base, kPage};
            const gx2::TextureSpan p1{layout_base + kPage, kPage};
            const gx2::TextureSpan p2{layout_base + 2 * kPage, kPage};
            const gx2::TextureSpan p3{layout_base + 3 * kPage, kPage};
            const gx2::TextureSpan all4{layout_base, 4 * kPage};
            assert(tr.track(s_span, &seen, gx2::WriteTracker::WatchKind::Target));
            assert(tr.track(p0, &seen, gx2::WriteTracker::WatchKind::Target));
            assert(tr.track(p1, &seen, gx2::WriteTracker::WatchKind::StaticGeom));
            assert(tr.track(p2, &seen, gx2::WriteTracker::WatchKind::Target));
            assert(tr.track(p3, &seen, gx2::WriteTracker::WatchKind::Target));
            for (uint64_t fr : {uint64_t(1), uint64_t(100), uint64_t(200)}) {
                tr.set_frame(fr);
                MEM(sparse_addr)[0] ^= 1;
                ok = false;
                assert(tr.written(s_span, nullptr, &ok) != gx2::WriteTracker::Dirty::Clean && ok);
            }
            assert(tr.hot_async_page_count() == 0);

            // Disarm StaticGeom p1 in 2 frames; demote Target p0 and p3 to async in 3 frames.
            for (uint64_t fr : {uint64_t(301), uint64_t(302), uint64_t(303)}) {
                tr.set_frame(fr);
                MEM(p0.addr)[0] ^= 1;
                if (fr <= 302) MEM(p1.addr)[0] ^= 1;
                MEM(p3.addr)[0] ^= 1;
                bool ok0 = false, ok1 = false, ok3 = false;
                assert(tr.written(p0, nullptr, &ok0) != gx2::WriteTracker::Dirty::Clean && ok0);
                if (fr <= 302) assert(tr.written(p1, nullptr, &ok1) != gx2::WriteTracker::Dirty::Clean && ok1);
                assert(tr.written(p3, nullptr, &ok3) != gx2::WriteTracker::Dirty::Clean && ok3);
            }
            assert(tr.hot_async_page_count() == 2);
            assert(tr.is_hot_disarmed(p1.addr / kPage));

            // Write both async pages p0 and p3, scan all4: must use exactly 1 PAGEMAP_SCAN ioctl,
            // observe both p0 and p3, and not re-arm disarmed p1 or unprotect armed p2.
            const uint64_t ep0_before = tr.observed_page_epoch(p0.addr);
            const uint64_t ep3_before = tr.observed_page_epoch(p3.addr);
            const uint64_t scans_before = tr.scan_count();
            MEM(p0.addr)[0] ^= 1;
            MEM(p3.addr)[0] ^= 1;
            ok = false;
            assert(tr.written(all4, nullptr, &ok) != gx2::WriteTracker::Dirty::Clean && ok);
            assert(tr.scan_count() == scans_before + 1);
            assert(tr.observed_page_epoch(p0.addr) > ep0_before);
            assert(tr.observed_page_epoch(p3.addr) > ep3_before);

            // p1 must still be disarmed (0 sync faults on write), while p2 must still be armed (+1 sync fault).
            const uint64_t sf_mid = tr.sync_fault_count();
            MEM(p1.addr)[0] ^= 1;
            assert(tr.sync_fault_count() == sf_mid);
            MEM(p2.addr)[0] ^= 1;
            assert(tr.sync_fault_count() == sf_mid + 1);
            ok = false;
            assert(tr.written(p2, nullptr, &ok) != gx2::WriteTracker::Dirty::Clean && ok);

            // Failure on coalesced scan must mark BOTH async pages p0 and p3 broken (leaving p2 healthy).
            static uint64_t s_coal_start = 0, s_coal_end = 0;
            s_coal_start = uint64_t(ram) + layout_base;
            s_coal_end = s_coal_start + 4 * kPage;
            tr.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
                if (req == PAGEMAP_SCAN) {
                    const auto *sc = static_cast<const pm_scan_arg *>(arg);
                    if (sc->start < s_coal_end && sc->end > s_coal_start) {
                        errno = ENOMEM;
                        return -1;
                    }
                }
                return ::ioctl(fd, req, arg);
            });
            ok = true;
            tr.written(all4, nullptr, &ok);
            assert(!ok);
            assert(tr.is_page_broken(p0.addr / kPage));
            assert(!tr.is_page_broken(p2.addr / kPage));
            assert(tr.is_page_broken(p3.addr / kPage));
            tr.set_test_ioctl(nullptr);
            ok = false;
            tr.written(all4, nullptr, &ok);
            assert(ok);
            assert(!tr.is_page_broken(p0.addr / kPage));
            assert(!tr.is_page_broken(p3.addr / kPage));

            tr.untrack(s_span, gx2::WriteTracker::WatchKind::Target);
            tr.untrack(p0, gx2::WriteTracker::WatchKind::Target);
            tr.untrack(p1, gx2::WriteTracker::WatchKind::StaticGeom);
            tr.untrack(p2, gx2::WriteTracker::WatchKind::Target);
            tr.untrack(p3, gx2::WriteTracker::WatchKind::Target);

            // (iii) Coalesced refresh_tracked_pages() ownership isolation:
            //       Coalesces across registered arena slabs, but must NOT coalesce across slabs
            //       outside registered_slabs where another tracker owns an intervening async page.
            {
                gx2::GuestPageTable pt_a, pt_b;
                gx2::WriteTracker tr_a(ram, &pt_a), tr_b(ram, &pt_b);
                assert(tr_a.is_sync_mode() && tr_b.is_sync_mode());
                tr_a.register_arenas(); // registers [0x02000000, 0x02200000)
                auto demote_async = [](gx2::WriteTracker &t, uint32_t addr, uint64_t base_frame) {
                    uint64_t s = 0;
                    const gx2::TextureSpan sp{addr, kPage};
                    assert(t.track(sp, &s, gx2::WriteTracker::WatchKind::Target));
                    for (uint64_t i = 0; i < 3; ++i) {
                        t.set_frame(base_frame + i);
                        MEM(addr)[0] ^= 1;
                        bool scan_ok = false;
                        assert(t.written(sp, &s, &scan_ok) != gx2::WriteTracker::Dirty::Clean && scan_ok);
                    }
                };

                // Inside registered arena: two disjoint async pages around a sync page coalesce to 1 scan.
                constexpr uint32_t in_a0 = 0x021E8000, in_a1 = 0x021EA000;
                demote_async(tr_a, in_a0, 400);
                demote_async(tr_a, in_a1, 400);
                MEM(in_a0)[0] ^= 1;
                MEM(in_a1)[0] ^= 1;
                const uint64_t in_scans = tr_a.scan_count();
                const uint64_t in_ep0 = tr_a.observed_page_epoch(in_a0);
                const uint64_t in_ep1 = tr_a.observed_page_epoch(in_a1);
                const gx2::GuestPageTable::PageRange in_ranges[] = {
                    {in_a0, in_a0 + kPage}, {in_a1, in_a1 + kPage},
                };
                assert(tr_a.refresh_tracked_pages(in_ranges));
                assert(tr_a.scan_count() == in_scans + 1);
                assert(tr_a.observed_page_epoch(in_a0) > in_ep0);
                assert(tr_a.observed_page_epoch(in_a1) > in_ep1);

                // Outside registered arena (0x02210000+): tr_b owns the intervening async page ext_b.
                // tr_a's refresh must not coalesce across ext_b or steal tr_b's dirty state.
                constexpr uint32_t ext_a0 = 0x02210000, ext_b = 0x02211000, ext_a1 = 0x02212000;
                demote_async(tr_a, ext_a0, 410);
                demote_async(tr_a, ext_a1, 410);
                demote_async(tr_b, ext_b, 410);
                bool ok_b = false;
                assert(tr_b.written({ext_b, kPage}, nullptr, &ok_b) == gx2::WriteTracker::Dirty::Clean && ok_b);
                MEM(ext_a0)[0] ^= 1;
                MEM(ext_b)[0] ^= 1;
                MEM(ext_a1)[0] ^= 1;
                const uint64_t ext_scans = tr_a.scan_count();
                const uint64_t ext_ep0 = tr_a.observed_page_epoch(ext_a0);
                const uint64_t ext_ep1 = tr_a.observed_page_epoch(ext_a1);
                const uint64_t b_ep = tr_b.observed_page_epoch(ext_b);
                const gx2::GuestPageTable::PageRange ext_ranges[] = {
                    {ext_a0, ext_a0 + kPage}, {ext_a1, ext_a1 + kPage},
                };
                assert(tr_a.refresh_tracked_pages(ext_ranges));
                assert(tr_a.scan_count() == ext_scans + 2);
                assert(tr_a.observed_page_epoch(ext_a0) > ext_ep0);
                assert(tr_a.observed_page_epoch(ext_a1) > ext_ep1);
                ok_b = false;
                assert(tr_b.written({ext_b, kPage}, nullptr, &ok_b) == gx2::WriteTracker::Dirty::Image && ok_b);
                assert(tr_b.observed_page_epoch(ext_b) > b_ep);

                tr_a.untrack({in_a0, kPage}, gx2::WriteTracker::WatchKind::Target);
                tr_a.untrack({in_a1, kPage}, gx2::WriteTracker::WatchKind::Target);
                tr_a.untrack({ext_a0, kPage}, gx2::WriteTracker::WatchKind::Target);
                tr_a.untrack({ext_a1, kPage}, gx2::WriteTracker::WatchKind::Target);
                tr_b.untrack({ext_b, kPage}, gx2::WriteTracker::WatchKind::Target);
            }

            // (iv) Per-page reverse migration failure, strict pages_clean(), and no claimed-prefix leak:
            //      - Strict pages_clean(require_tracking=true) enforces PM_SCAN_CHECK_WPASYNC per async run.
            //      - Untracking [q0, q1] issues per-page UFFDIO_UNREGISTER(uffd_async): q0 transitions
            //        cleanly to kTierSync when q1 fails ENOMEM, q1 refuses re-track until unregister succeeds.
            //      - Failing UFFDIO_REGISTER(uffd_sync) on r1 during [r0, r1] reverse migration with a
            //        surviving DisplayList watch does not leak r0's registration when DisplayList untracks.
            {
                constexpr uint32_t q0 = 0x02214000, q1 = 0x02215000, q2 = 0x02216000, q3 = 0x02217000;
                uint64_t qs = 0;
                assert(tr.track({q0, 2 * kPage}, &qs, gx2::WriteTracker::WatchKind::Target));
                assert(tr.track({q2, kPage}, &qs, gx2::WriteTracker::WatchKind::Target));
                assert(tr.track({q3, kPage}, &qs, gx2::WriteTracker::WatchKind::Target));
                for (uint64_t fr : {uint64_t(500), uint64_t(501), uint64_t(502)}) {
                    tr.set_frame(fr);
                    MEM(q0)[0] ^= 1;
                    MEM(q1)[0] ^= 1;
                    MEM(q3)[0] ^= 1;
                    bool qok = false;
                    assert(tr.written({q0, 2 * kPage}, nullptr, &qok) != gx2::WriteTracker::Dirty::Clean && qok);
                    assert(tr.written({q3, kPage}, nullptr, &qok) != gx2::WriteTracker::Dirty::Clean && qok);
                }
                assert(tr.hot_async_page_count() == 3);

                // Verify strict pages_clean(require_tracking=true) across [q0..q3] passes
                // PM_SCAN_CHECK_WPASYNC on every PAGEMAP_SCAN ioctl (no coalesced bypass).
                static std::atomic<int> s_strict_scans{0};
                static std::atomic<bool> s_strict_all_checked{true};
                s_strict_scans.store(0, std::memory_order_release);
                s_strict_all_checked.store(true, std::memory_order_release);
                tr.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
                    if (req == PAGEMAP_SCAN) {
                        const auto *sc = static_cast<const pm_scan_arg *>(arg);
                        s_strict_scans.fetch_add(1, std::memory_order_acq_rel);
                        if (!(sc->flags & PM_SCAN_CHECK_WPASYNC))
                            s_strict_all_checked.store(false, std::memory_order_release);
                    }
                    return ::ioctl(fd, req, arg);
                });
                assert(tr.pages_clean(q0, q3 + kPage, /*require_tracking=*/true));
                assert(s_strict_scans.load(std::memory_order_acquire) == 2);
                assert(s_strict_all_checked.load(std::memory_order_acquire));

                // Fail UFFDIO_UNREGISTER on q1 while asserting q0's real kernel unregister succeeds per-page.
                struct PartialSpec {
                    uint64_t q0_addr = 0, q1_addr = 0;
                    std::atomic<bool> fail_q1{true};
                    std::atomic<int> q0_unreg_ok{0};
                    std::atomic<int> multi_unreg{0};
                };
                static PartialSpec *s_part = nullptr;
                PartialSpec pspec{uint64_t(ram) + q0, uint64_t(ram) + q1, true, 0, 0};
                s_part = &pspec;
                tr.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
                    if (auto *ps = s_part; ps && req == UFFDIO_UNREGISTER) {
                        const auto *r = static_cast<const uffdio_range *>(arg);
                        if (r->len > kPage) ps->multi_unreg.fetch_add(1, std::memory_order_acq_rel);
                        if (r->start == ps->q1_addr && r->len == kPage && ps->fail_q1.load(std::memory_order_acquire)) {
                            errno = ENOMEM;
                            return -1;
                        }
                        const int rc = ::ioctl(fd, req, arg);
                        if (rc == 0 && r->start == ps->q0_addr && r->len == kPage)
                            ps->q0_unreg_ok.fetch_add(1, std::memory_order_acq_rel);
                        return rc;
                    }
                    return ::ioctl(fd, req, arg);
                });
                tr.untrack({q0, 2 * kPage}, gx2::WriteTracker::WatchKind::Target);
                assert(pspec.multi_unreg.load(std::memory_order_acquire) == 0);
                assert(pspec.q0_unreg_ok.load(std::memory_order_acquire) == 1);
                // q0 transitioned back to kTierSync; only q1 (stuck) and q3 remain in hot_async_pages.
                assert(tr.hot_async_page_count() == 2);

                // Re-tracking q0 must re-register it in uffd_sync and detect writes even with strict pages_clean.
                assert(tr.track({q0, kPage}, &qs, gx2::WriteTracker::WatchKind::Target));
                assert(tr.pages_clean(q0, q0 + kPage, /*require_tracking=*/true));
                const uint64_t sf_q0 = tr.sync_fault_count();
                MEM(q0)[0] ^= 1;
                assert(tr.sync_fault_count() == sf_q0 + 1);
                assert(!tr.pages_clean(q0, q0 + kPage, /*require_tracking=*/true));
                bool qok = false;
                assert(tr.written({q0, kPage}, nullptr, &qok) == gx2::WriteTracker::Dirty::Image && qok);

                // Re-tracking stuck q1 must fail while UFFDIO_UNREGISTER(q1) fails, then recover cleanly.
                assert(!tr.track({q1, kPage}, &qs, gx2::WriteTracker::WatchKind::Target));
                pspec.fail_q1.store(false, std::memory_order_release);
                assert(tr.track({q1, kPage}, &qs, gx2::WriteTracker::WatchKind::Target));
                assert(tr.hot_async_page_count() == 1); // only q3 remains in async
                assert(tr.pages_clean(q0, q3 + kPage, /*require_tracking=*/true));
                const uint64_t sf_q1 = tr.sync_fault_count();
                MEM(q1)[0] ^= 1;
                assert(tr.sync_fault_count() == sf_q1 + 1);
                assert(!tr.pages_clean(q0, q3 + kPage, /*require_tracking=*/true));
                qok = false;
                assert(tr.written({q1, kPage}, nullptr, &qok) == gx2::WriteTracker::Dirty::Image && qok);

                tr.set_test_ioctl(nullptr);
                s_part = nullptr;
                tr.untrack({q0, kPage}, gx2::WriteTracker::WatchKind::Target);
                tr.untrack({q1, kPage}, gx2::WriteTracker::WatchKind::Target);
                tr.untrack({q2, kPage}, gx2::WriteTracker::WatchKind::Target);
                tr.untrack({q3, kPage}, gx2::WriteTracker::WatchKind::Target);

                // Reverse registration failure on r1 with surviving DisplayList must NOT leave r0 leaked
                // after DisplayList untracks before recovery.
                constexpr uint32_t r0 = 0x02218000, r1 = 0x02219000;
                uint64_t rs = 0, rdl = 0;
                assert(tr.track({r0, 2 * kPage}, &rs, gx2::WriteTracker::WatchKind::Target));
                assert(tr.track({r0, 2 * kPage}, &rdl, gx2::WriteTracker::WatchKind::DisplayList));
                for (uint64_t fr : {uint64_t(520), uint64_t(521), uint64_t(522)}) {
                    tr.set_frame(fr);
                    MEM(r0)[0] ^= 1;
                    MEM(r1)[0] ^= 1;
                    bool rok = false;
                    assert(tr.written({r0, 2 * kPage}, nullptr, &rok) != gx2::WriteTracker::Dirty::Clean && rok);
                }
                assert(tr.hot_async_page_count() == 2);
                struct RevRegSpec {
                    uint64_t r0_addr = 0, r1_addr = 0;
                    std::atomic<int> r0_reg_ok{0};
                    std::atomic<int> multi_reg{0};
                };
                static RevRegSpec *s_revreg = nullptr;
                RevRegSpec rrspec{uint64_t(ram) + r0, uint64_t(ram) + r1, 0, 0};
                s_revreg = &rrspec;
                tr.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
                    if (auto *rr = s_revreg; rr && req == UFFDIO_REGISTER) {
                        const auto *reg = static_cast<const uffdio_register *>(arg);
                        if (reg->range.len > kPage) rr->multi_reg.fetch_add(1, std::memory_order_acq_rel);
                        if (reg->range.start <= rr->r1_addr && reg->range.start + reg->range.len > rr->r1_addr) {
                            errno = ENOMEM;
                            return -1;
                        }
                        const int rc = ::ioctl(fd, req, arg);
                        if (rc == 0 && reg->range.start == rr->r0_addr && reg->range.len == kPage)
                            rr->r0_reg_ok.fetch_add(1, std::memory_order_acq_rel);
                        return rc;
                    }
                    return ::ioctl(fd, req, arg);
                });
                tr.untrack({r0, 2 * kPage}, gx2::WriteTracker::WatchKind::Target);
                tr.set_test_ioctl(nullptr);
                s_revreg = nullptr;
                assert(rrspec.multi_reg.load(std::memory_order_acquire) == 0);
                assert(rrspec.r0_reg_ok.load(std::memory_order_acquire) == 1);
                tr.untrack({r0, 2 * kPage}, gx2::WriteTracker::WatchKind::DisplayList);
                // Another tracker must be able to claim both r0 and r1 with zero EBUSY.
                gx2::GuestPageTable pt_claim;
                gx2::WriteTracker tr_claim(ram, &pt_claim);
                assert(tr_claim.is_sync_mode());
                assert(tr_claim.track({r0, kPage}, nullptr, gx2::WriteTracker::WatchKind::Target));
                assert(tr_claim.track({r1, kPage}, nullptr, gx2::WriteTracker::WatchKind::Target));
                tr_claim.untrack({r0, 2 * kPage}, gx2::WriteTracker::WatchKind::Target);
            }

            // (v) Failed track() across [P, Q] where another tracker owns Q must NEVER issue
            //     UFFDIO_UNREGISTER overlapping Q (protects Linux 6.4..6.17 where UNREGISTER does
            //     not validate descriptor ownership) and must roll back P cleanly.
            {
                constexpr uint32_t p_free = 0x0221A000, q_foreign = 0x0221B000;
                gx2::GuestPageTable pt_b;
                gx2::WriteTracker tr_b(ram, &pt_b);
                assert(tr_b.is_sync_mode());
                assert(tr_b.track({q_foreign, kPage}, nullptr, gx2::WriteTracker::WatchKind::Target));

                static uint64_t s_foreign_q = 0;
                static std::atomic<int> s_foreign_unregs{0};
                s_foreign_q = uint64_t(ram) + q_foreign;
                s_foreign_unregs.store(0, std::memory_order_release);
                tr.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
                    if (req == UFFDIO_UNREGISTER) {
                        const auto *r = static_cast<const uffdio_range *>(arg);
                        if (r->start <= s_foreign_q && r->start + r->len > s_foreign_q)
                            s_foreign_unregs.fetch_add(1, std::memory_order_acq_rel);
                    }
                    return ::ioctl(fd, req, arg);
                });
                uint64_t s_try = 0;
                assert(!tr.track({p_free, 2 * kPage}, &s_try, gx2::WriteTracker::WatchKind::Target));
                tr.set_test_ioctl(nullptr);
                assert(s_foreign_unregs.load(std::memory_order_acquire) == 0);
                // P was rolled back cleanly so tr_b can claim it, and Q's WP on tr_b is intact.
                assert(tr_b.track({p_free, kPage}, nullptr, gx2::WriteTracker::WatchKind::Target));
                const uint64_t sf_b = tr_b.sync_fault_count();
                MEM(q_foreign)[0] ^= 1;
                assert(tr_b.sync_fault_count() == sf_b + 1);
                assert(!tr_b.pages_clean(q_foreign, q_foreign + kPage, /*require_tracking=*/true));
                bool ok_b = false;
                assert(tr_b.written({q_foreign, kPage}, nullptr, &ok_b) == gx2::WriteTracker::Dirty::Image && ok_b);
                tr_b.untrack({p_free, 2 * kPage}, gx2::WriteTracker::WatchKind::Target);

                // Compound cleanup rollback: a failed untrack(P) that left armed_sync_bits[P] set,
                // followed by a fault + WP-clear failure queueing worker_unreg_pending_bits[P] while
                // track([P, Q]) fails on foreign Q, must retire P's pending worker unregister on rollback
                // so wp_worker does not unregister tr_b's new ownership of P once vma_mutex releases.
                {
                    constexpr uint32_t p_cmp = 0x0221C000, q_cmp = 0x0221D000;
                    gx2::GuestPageTable pt_c1, pt_c2;
                    gx2::WriteTracker tr_c1(ram, &pt_c1), tr_c2(ram, &pt_c2);
                    assert(tr_c1.is_sync_mode() && tr_c2.is_sync_mode());
                    assert(tr_c1.track({p_cmp, kPage}, nullptr, gx2::WriteTracker::WatchKind::Target));
                    assert(tr_c2.track({q_cmp, kPage}, nullptr, gx2::WriteTracker::WatchKind::Target));

                    struct CompoundSpec {
                        uint64_t p_addr = 0, q_addr = 0;
                        std::atomic<bool> fail_untrack{true};
                        std::atomic<bool> hold_q_reg{false};
                        std::atomic<bool> q_reg_entered{false};
                        std::atomic<bool> release_q_reg{false};
                        std::atomic<bool> worker_wp_failed{false};
                        std::atomic<int> p_unregs_after_rollback{0};
                        std::atomic<bool> track_returned{false};
                    };
                    static CompoundSpec *s_cmp = nullptr;
                    CompoundSpec cspec{uint64_t(ram) + p_cmp, uint64_t(ram) + q_cmp};
                    s_cmp = &cspec;
                    tr_c1.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
                        if (auto *cs = s_cmp) {
                            if (req == UFFDIO_WRITEPROTECT) {
                                const auto *wp = static_cast<const uffdio_writeprotect *>(arg);
                                if (wp->mode == 0 && wp->range.start == cs->p_addr) {
                                    if (!cs->fail_untrack.load(std::memory_order_acquire))
                                        cs->worker_wp_failed.store(true, std::memory_order_release);
                                    errno = ENOMEM;
                                    return -1;
                                }
                            } else if (req == UFFDIO_UNREGISTER) {
                                const auto *r = static_cast<const uffdio_range *>(arg);
                                if (r->start == cs->p_addr) {
                                    if (cs->fail_untrack.load(std::memory_order_acquire)) {
                                        errno = ENOMEM;
                                        return -1;
                                    }
                                    if (cs->track_returned.load(std::memory_order_acquire))
                                        cs->p_unregs_after_rollback.fetch_add(1, std::memory_order_acq_rel);
                                }
                            } else if (req == UFFDIO_REGISTER && cs->hold_q_reg.load(std::memory_order_acquire)) {
                                const auto *reg = static_cast<const uffdio_register *>(arg);
                                if (reg->range.start == cs->q_addr) {
                                    cs->q_reg_entered.store(true, std::memory_order_release);
                                    while (!cs->release_q_reg.load(std::memory_order_acquire))
                                        std::this_thread::yield();
                                }
                            }
                        }
                        return ::ioctl(fd, req, arg);
                    });

                    // Step 1: untrack(p_cmp) fails both WP clears and UNREGISTER -> armed_sync_bits[p_cmp] stays 1.
                    tr_c1.untrack({p_cmp, kPage}, gx2::WriteTracker::WatchKind::Target);
                    cspec.fail_untrack.store(false, std::memory_order_release);
                    cspec.hold_q_reg.store(true, std::memory_order_release);

                    // Step 2: track([p_cmp, q_cmp]) registers p_cmp, then pauses right before q_cmp's EBUSY.
                    std::atomic<bool> tr_ok{true};
                    std::thread t_track([&] {
                        uint64_t sc = 0;
                        tr_ok.store(tr_c1.track({p_cmp, 2 * kPage}, &sc, gx2::WriteTracker::WatchKind::Target),
                                    std::memory_order_release);
                        cspec.track_returned.store(true, std::memory_order_release);
                    });
                    while (!cspec.q_reg_entered.load(std::memory_order_acquire)) std::this_thread::yield();

                    // Step 3: fault p_cmp so wp_worker fails WP clear and queues worker_unreg_pending_bits[p_cmp].
                    std::thread t_fault([&] { ram[p_cmp] = 0x7E; });
                    while (!cspec.worker_wp_failed.load(std::memory_order_acquire)) std::this_thread::yield();
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));

                    // Step 4: release q_cmp -> EBUSY -> rollback unregisters p_cmp, wakes writer, retires pending bit.
                    cspec.release_q_reg.store(true, std::memory_order_release);
                    t_track.join();
                    t_fault.join();
                    assert(!tr_ok.load(std::memory_order_acquire));
                    assert(ram[p_cmp] == 0x7E);

                    // Step 5: tr_c2 claims p_cmp; tr_c1's worker must NOT emit a delayed UFFDIO_UNREGISTER.
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    assert(cspec.p_unregs_after_rollback.load(std::memory_order_acquire) == 0);
                    assert(tr_c2.track({p_cmp, kPage}, nullptr, gx2::WriteTracker::WatchKind::Target));
                    const uint64_t sf_c2 = tr_c2.sync_fault_count();
                    MEM(p_cmp)[0] = 0x7F;
                    assert(tr_c2.sync_fault_count() == sf_c2 + 1);
                    bool ok_c2 = false;
                    assert(tr_c2.written({p_cmp, kPage}, nullptr, &ok_c2) == gx2::WriteTracker::Dirty::Image && ok_c2);

                    tr_c1.set_test_ioctl(nullptr);
                    s_cmp = nullptr;
                    tr_c2.untrack({p_cmp, 2 * kPage}, gx2::WriteTracker::WatchKind::Target);
                }
            }

            // (vi) Concurrent emergency unregister on a gap sync page G cannot race an approved
            //      coalesced PAGEMAP_SCAN (via both refresh_tracked_pages and written_impl): vma_mutex
            //      blocks wp_worker's emergency unregister until the scan completes.
            for (bool via_written : {false, true}) {
                gx2::GuestPageTable pt_a, pt_b;
                gx2::WriteTracker tr_a(ram, &pt_a), tr_b(ram, &pt_b);
                assert(tr_a.is_sync_mode() && tr_b.is_sync_mode());
                tr_a.register_arenas(); // registers [0x02000000, 0x02200000)
                constexpr uint32_t g0 = 0x021EC000, g_mid = 0x021ED000, g2 = 0x021EE000;
                uint64_t sa = 0;
                assert(tr_a.track({g0, kPage}, &sa, gx2::WriteTracker::WatchKind::Target));
                assert(tr_a.track({g_mid, kPage}, &sa, gx2::WriteTracker::WatchKind::Target));
                assert(tr_a.track({g2, kPage}, &sa, gx2::WriteTracker::WatchKind::Target));
                for (uint64_t fr : {uint64_t(600), uint64_t(601), uint64_t(602)}) {
                    tr_a.set_frame(fr);
                    MEM(g0)[0] ^= 1;
                    MEM(g2)[0] ^= 1;
                    bool ok_a = false;
                    assert(tr_a.written({g0, kPage}, nullptr, &ok_a) != gx2::WriteTracker::Dirty::Clean && ok_a);
                    assert(tr_a.written({g2, kPage}, nullptr, &ok_a) != gx2::WriteTracker::Dirty::Clean && ok_a);
                }
                assert(tr_a.hot_async_page_count() == 2);

                struct RaceSpec {
                    uint64_t scan_start = 0, scan_end = 0, mid_addr = 0;
                    std::atomic<bool> scan_entered{false};
                    std::atomic<bool> wp_clear_failed{false};
                    std::atomic<bool> release_scan{false};
                };
                static RaceSpec *s_race = nullptr;
                RaceSpec rspec{uint64_t(ram) + g0, uint64_t(ram) + g2 + kPage, uint64_t(ram) + g_mid};
                s_race = &rspec;
                tr_a.set_test_ioctl([](int fd, unsigned long req, void *arg) -> int {
                    if (auto *rs = s_race) {
                        if (req == PAGEMAP_SCAN) {
                            const auto *sc = static_cast<const pm_scan_arg *>(arg);
                            if (sc->start == rs->scan_start && sc->end == rs->scan_end) {
                                rs->scan_entered.store(true, std::memory_order_release);
                                while (!rs->release_scan.load(std::memory_order_acquire))
                                    std::this_thread::yield();
                            }
                        } else if (req == UFFDIO_WRITEPROTECT) {
                            const auto *wp = static_cast<const uffdio_writeprotect *>(arg);
                            if (wp->mode == 0 && wp->range.start <= rs->mid_addr &&
                                wp->range.start + wp->range.len > rs->mid_addr) {
                                rs->wp_clear_failed.store(true, std::memory_order_release);
                                errno = ENOMEM;
                                return -1;
                            }
                        }
                    }
                    return ::ioctl(fd, req, arg);
                });

                const gx2::GuestPageTable::PageRange r_end[] = {
                    {g0, g0 + kPage}, {g2, g2 + kPage},
                };
                std::atomic<bool> scan_done{false};
                std::atomic<bool> refresh_ok{false};
                std::thread t_scan([&] {
                    if (via_written) {
                        bool wok = false;
                        (void)tr_a.written({g0, 3 * kPage}, nullptr, &wok);
                        refresh_ok.store(wok, std::memory_order_release);
                    } else {
                        refresh_ok.store(tr_a.refresh_tracked_pages(r_end), std::memory_order_release);
                    }
                    scan_done.store(true, std::memory_order_release);
                });
                for (int i = 0; i < 5000 && !rspec.scan_entered.load(std::memory_order_acquire) &&
                                !scan_done.load(std::memory_order_acquire); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                assert(rspec.scan_entered.load(std::memory_order_acquire));

                // Fault g_mid while tr_a is paused inside the coalesced PAGEMAP_SCAN under vma_mutex.
                std::thread t_writer([&] { ram[g_mid] = 0x5A; });
                for (int i = 0; i < 5000 && !rspec.wp_clear_failed.load(std::memory_order_acquire); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                assert(rspec.wp_clear_failed.load(std::memory_order_acquire));
                // Give wp_worker plenty of time to reach vma_mutex (without the lock, unregister takes ~10 us).
                std::this_thread::sleep_for(std::chrono::milliseconds(10));

                // wp_worker must be blocked on vma_mutex, so g_mid is still owned by tr_a (tr_b gets EBUSY).
                assert(!tr_b.track({g_mid, kPage}, nullptr, gx2::WriteTracker::WatchKind::Target));

                rspec.release_scan.store(true, std::memory_order_release);
                t_scan.join();
                t_writer.join();
                assert(refresh_ok.load(std::memory_order_acquire));
                assert(MEM(g_mid)[0] == 0x5A);

                // After emergency unregister completes, tr_a sees worker_has_failures and must NOT coalesce.
                tr_a.set_test_ioctl(nullptr);
                s_race = nullptr;
                const uint64_t sc_after = tr_a.scan_count();
                assert(tr_a.refresh_tracked_pages(r_end));
                assert(tr_a.scan_count() == sc_after + 2);

                tr_a.untrack({g0, kPage}, gx2::WriteTracker::WatchKind::Target);
                tr_a.untrack({g_mid, kPage}, gx2::WriteTracker::WatchKind::Target);
                tr_a.untrack({g2, kPage}, gx2::WriteTracker::WatchKind::Target);
            }
        }
    }

    // 8. Stale duplicate worker notifications cannot unprotect uffd_async or a replacement sync tracker.
    {
        auto wait_sleeping = [](pid_t tid) {
            char path[64];
            std::snprintf(path, sizeof path, "/proc/self/task/%d/stat", int(tid));
            for (int iter = 0; iter < 50000; ++iter) {
                FILE *f = std::fopen(path, "r");
                if (f) {
                    char buf[256]{};
                    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
                    std::fclose(f);
                    buf[n] = '\0';
                    if (const char *rp = std::strrchr(buf, ')')) {
                        if (rp[1] == ' ' && (rp[2] == 'S' || rp[2] == 'D')) return;
                    }
                }
                std::this_thread::yield();
            }
            assert(false && "writer thread never blocked in userfaultfd");
        };

        struct HookState {
            uint64_t gate_addr = 0;
            uint64_t target_addr = 0;
            std::atomic<bool> gate_entered{false};
            std::atomic<bool> release_gate{false};
            std::atomic<int> wp_clear_count{0};
            std::atomic<int> wake_count{0};
        };
        static HookState *s_hook = nullptr;
        auto stale_hook = [](int fd, unsigned long req, void *arg) -> int {
            if (auto *h = s_hook) {
                if (req == UFFDIO_WRITEPROTECT) {
                    const auto *wp = static_cast<const uffdio_writeprotect *>(arg);
                    if (wp->mode == 0 && wp->range.start == h->gate_addr) {
                        h->gate_entered.store(true, std::memory_order_release);
                        while (!h->release_gate.load(std::memory_order_acquire)) std::this_thread::yield();
                    } else if (wp->mode == 0 && wp->range.start <= h->target_addr &&
                               wp->range.start + wp->range.len > h->target_addr) {
                        h->wp_clear_count.fetch_add(1, std::memory_order_acq_rel);
                    }
                } else if (req == UFFDIO_WAKE) {
                    const auto *r = static_cast<const uffdio_range *>(arg);
                    if (r->start <= h->target_addr && r->start + r->len > h->target_addr)
                        h->wake_count.fetch_add(1, std::memory_order_acq_rel);
                }
            }
            return ::ioctl(fd, req, arg);
        };

        // 8a. Duplicate fault on page about to demote to uffd_async: only 1 UFFDIO_WRITEPROTECT(mode=0),
        //     duplicate uses UFFDIO_WAKE, and demoted uffd_async page reports 0 spurious dirty writes.
        {
            gx2::GuestPageTable pages;
            gx2::WriteTracker tracker(ram, &pages);
            assert(tracker.is_sync_mode());
            constexpr uint32_t p_gate = 0x02170000, p_hot = 0x02171000;
            assert(tracker.track({p_gate, kPage}, nullptr, WatchKind::Target));
            assert(tracker.track({p_hot, kPage}, nullptr, WatchKind::Target));
            for (int f = 1; f <= 2; ++f) {
                tracker.set_frame(uint64_t(f));
                ram[p_hot] = uint8_t(f);
                assert(tracker.written({p_hot, kPage}) == Dirty::Image);
            }
            tracker.set_frame(3);

            HookState h;
            h.gate_addr = uint64_t(ram) + p_gate;
            h.target_addr = uint64_t(ram) + p_hot;
            s_hook = &h;
            tracker.set_test_ioctl(stale_hook);

            std::thread t_gate([&] { ram[p_gate] = 0x01; });
            while (!h.gate_entered.load(std::memory_order_acquire)) std::this_thread::yield();

            std::atomic<pid_t> tid1{0}, tid2{0};
            std::thread w1([&] {
                tid1.store(pid_t(syscall(SYS_gettid)), std::memory_order_release);
                ram[p_hot + 0] = 0x31;
            });
            std::thread w2([&] {
                tid2.store(pid_t(syscall(SYS_gettid)), std::memory_order_release);
                ram[p_hot + 1] = 0x32;
            });
            while (!tid1.load(std::memory_order_acquire) || !tid2.load(std::memory_order_acquire))
                std::this_thread::yield();
            wait_sleeping(tid1.load(std::memory_order_acquire));
            wait_sleeping(tid2.load(std::memory_order_acquire));

            h.release_gate.store(true, std::memory_order_release);
            t_gate.join();
            w1.join();
            w2.join();

            assert(tracker.written({p_hot, kPage}) == Dirty::Image);
            assert(tracker.hot_async_page_count() == 1);
            assert(h.wp_clear_count.load(std::memory_order_acquire) == 1);
            assert(h.wake_count.load(std::memory_order_acquire) >= 1);
            assert(tracker.written({p_hot, kPage}) == Dirty::Clean);

            tracker.set_test_ioctl(nullptr);
            s_hook = nullptr;
            tracker.untrack({p_hot, kPage}, WatchKind::Target);
            tracker.untrack({p_gate, kPage}, WatchKind::Target);
        }

        // 8b. Duplicate fault followed by untrack + replacement WriteTracker: zero late unprotects on tracker2.
        {
            gx2::GuestPageTable pages1, pages2;
            gx2::WriteTracker t1(ram, &pages1);
            assert(t1.is_sync_mode());
            constexpr uint32_t p_gate = 0x02172000, p2 = 0x02173000;
            assert(t1.track({p_gate, kPage}, nullptr, WatchKind::Target));
            assert(t1.track({p2, kPage}, nullptr, WatchKind::Target));

            HookState h;
            h.gate_addr = uint64_t(ram) + p_gate;
            h.target_addr = uint64_t(ram) + p2;
            s_hook = &h;
            t1.set_test_ioctl(stale_hook);

            std::thread t_gate([&] { ram[p_gate] = 0x02; });
            while (!h.gate_entered.load(std::memory_order_acquire)) std::this_thread::yield();

            std::atomic<pid_t> tid1{0}, tid2{0};
            std::thread w1([&] {
                tid1.store(pid_t(syscall(SYS_gettid)), std::memory_order_release);
                ram[p2 + 0] = 0x41;
            });
            std::thread w2([&] {
                tid2.store(pid_t(syscall(SYS_gettid)), std::memory_order_release);
                ram[p2 + 1] = 0x42;
            });
            while (!tid1.load(std::memory_order_acquire) || !tid2.load(std::memory_order_acquire))
                std::this_thread::yield();
            wait_sleeping(tid1.load(std::memory_order_acquire));
            wait_sleeping(tid2.load(std::memory_order_acquire));

            h.release_gate.store(true, std::memory_order_release);
            t_gate.join();
            w1.join();
            w2.join();

            t1.untrack({p2, kPage}, WatchKind::Target);
            gx2::WriteTracker t2(ram, &pages2);
            assert(t2.is_sync_mode());
            // A page still registered by t1 (p_gate) must be rejected (EBUSY), never stolen by t2.
            assert(!t2.track({p_gate, kPage}, nullptr, WatchKind::Target));
            assert(t2.track({p2, kPage}, nullptr, WatchKind::Target));
            assert(h.wp_clear_count.load(std::memory_order_acquire) == 1);
            assert(h.wake_count.load(std::memory_order_acquire) >= 1);
            const uint64_t f2 = t2.sync_fault_count();
            ram[p2] = 0x5E;
            assert(t2.sync_fault_count() == f2 + 1);
            assert(t2.written({p2, kPage}) == Dirty::Image);
            t2.untrack({p2, kPage}, WatchKind::Target);
            t1.set_test_ioctl(nullptr);
            s_hook = nullptr;
            t1.untrack({p_gate, kPage}, WatchKind::Target);
        }
    }

    // 9. Fault-injection coverage: failed rearm, failed demotion+rollback, failed reverse migration,
    //    and failed worker resolution all keep consumers conservative until recovery succeeds.
    {
        struct FailSpec {
            uint64_t target_addr = 0;
            std::atomic<bool> fail_wp_arm{false};
            std::atomic<bool> fail_reg{false};
            std::atomic<bool> fail_wp_clear_always{false};
            std::atomic<int> fail_wp_clear_once{0};
        };
        static FailSpec *s_fail = nullptr;
        auto fail_hook = [](int fd, unsigned long req, void *arg) -> int {
            if (auto *f = s_fail) {
                if (req == UFFDIO_WRITEPROTECT) {
                    const auto *wp = static_cast<const uffdio_writeprotect *>(arg);
                    if (wp->range.start <= f->target_addr && wp->range.start + wp->range.len > f->target_addr) {
                        if ((wp->mode & UFFDIO_WRITEPROTECT_MODE_WP) && f->fail_wp_arm.load(std::memory_order_acquire)) {
                            errno = ENOMEM;
                            return -1;
                        }
                        if (wp->mode == 0) {
                            if (f->fail_wp_clear_always.load(std::memory_order_acquire)) {
                                errno = ENOMEM;
                                return -1;
                            }
                            int cur = f->fail_wp_clear_once.load(std::memory_order_acquire);
                            while (cur > 0 && !f->fail_wp_clear_once.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {}
                            if (cur > 0) {
                                errno = ENOMEM;
                                return -1;
                            }
                        }
                    }
                } else if (req == UFFDIO_REGISTER && f->fail_reg.load(std::memory_order_acquire)) {
                    const auto *reg = static_cast<const uffdio_register *>(arg);
                    if (reg->range.start <= f->target_addr && reg->range.start + reg->range.len > f->target_addr) {
                        errno = ENOMEM;
                        return -1;
                    }
                }
            }
            return ::ioctl(fd, req, arg);
        };

        gx2::GuestPageTable pages;
        gx2::WriteTracker tracker(ram, &pages);
        assert(tracker.is_sync_mode());
        FailSpec spec;
        s_fail = &spec;
        tracker.set_test_ioctl(fail_hook);

        // 9a. Failed rearm -> scan_ok=false, pages_clean=false, texture_pages_clean=false -> recovery restores WP.
        constexpr uint32_t p_rearm = 0x02174000;
        spec.target_addr = uint64_t(ram) + p_rearm;
        uint64_t seen = 0;
        assert(tracker.track({p_rearm, kPage}, &seen, WatchKind::Target));
        ram[p_rearm] = 0x11;
        spec.fail_wp_arm.store(true, std::memory_order_release);
        bool ok = true;
        assert(tracker.written({p_rearm, kPage}, &seen, &ok) == Dirty::Image && !ok);
        assert(!tracker.pages_clean(p_rearm, p_rearm + kPage));
        assert(!tracker.texture_pages_clean({p_rearm, kPage}, 1));
        const uint64_t sf_broken = tracker.sync_fault_count();
        ram[p_rearm] = 0x79; // unobserved while broken
        assert(tracker.sync_fault_count() == sf_broken);
        assert(tracker.written({p_rearm, kPage}, &seen, &ok) == Dirty::Image && !ok);
        spec.fail_wp_arm.store(false, std::memory_order_release);
        const uint64_t ep_before_rec = tracker.page_epoch(p_rearm);
        assert(tracker.written({p_rearm, kPage}, &seen, &ok) == Dirty::Image && ok);
        assert(tracker.page_epoch(p_rearm) > ep_before_rec);
        assert(tracker.written({p_rearm, kPage}, &seen, &ok) == Dirty::Clean && ok);
        assert(tracker.pages_clean(p_rearm, p_rearm + kPage));
        ram[p_rearm] = 0x7A;
        assert(tracker.sync_fault_count() == sf_broken + 1);
        assert(tracker.written({p_rearm, kPage}, &seen, &ok) == Dirty::Image && ok);
        tracker.untrack({p_rearm, kPage}, WatchKind::Target);

        // 9b. Failed hot-target demotion + failed rollback -> conservative until recovered.
        constexpr uint32_t p_dem = 0x02175000;
        spec.target_addr = uint64_t(ram) + p_dem;
        assert(tracker.track({p_dem, kPage}, &seen, WatchKind::Target));
        for (int f = 1; f <= 2; ++f) {
            tracker.set_frame(uint64_t(100 + f));
            ram[p_dem] = uint8_t(f);
            assert(tracker.written({p_dem, kPage}, &seen, &ok) == Dirty::Image && ok);
        }
        tracker.set_frame(103);
        ram[p_dem] = 0x03;
        spec.fail_reg.store(true, std::memory_order_release);
        spec.fail_wp_arm.store(true, std::memory_order_release);
        assert(tracker.written({p_dem, kPage}, &seen, &ok) == Dirty::Image && !ok);
        assert(tracker.hot_async_page_count() == 0);
        assert(!tracker.pages_clean(p_dem, p_dem + kPage));
        ram[p_dem] = 0x88;
        spec.fail_reg.store(false, std::memory_order_release);
        spec.fail_wp_arm.store(false, std::memory_order_release);
        assert(tracker.written({p_dem, kPage}, &seen, &ok) == Dirty::Image && ok);
        const uint64_t sf_dem = tracker.sync_fault_count();
        ram[p_dem] = 0x89;
        assert(tracker.sync_fault_count() == sf_dem + 1);
        assert(tracker.written({p_dem, kPage}, &seen, &ok) == Dirty::Image && ok);
        tracker.untrack({p_dem, kPage}, WatchKind::Target);

        // 9c. Failed reverse migration (Async -> Sync) with surviving armed DisplayList watch -> conservative until recovered.
        constexpr uint32_t p_rev = 0x02176000;
        spec.target_addr = uint64_t(ram) + p_rev;
        assert(tracker.track({p_rev, kPage}, &seen, WatchKind::Target));
        for (int f = 1; f <= 3; ++f) {
            tracker.set_frame(uint64_t(200 + f));
            ram[p_rev] = uint8_t(0x20 + f);
            assert(tracker.written({p_rev, kPage}, &seen, &ok) == Dirty::Image && ok);
        }
        assert(tracker.hot_async_page_count() == 1);
        uint64_t dl_seen = 0;
        assert(tracker.track({p_rev, kPage}, &dl_seen, WatchKind::DisplayList));
        spec.fail_reg.store(true, std::memory_order_release);
        spec.fail_wp_arm.store(true, std::memory_order_release);
        tracker.untrack({p_rev, kPage}, WatchKind::Target);
        assert(!tracker.pages_clean(p_rev, p_rev + kPage));
        assert(!tracker.texture_pages_clean({p_rev, kPage}, 1));
        assert(tracker.written({p_rev, kPage}, &dl_seen, &ok) == Dirty::Image && !ok);
        spec.fail_reg.store(false, std::memory_order_release);
        spec.fail_wp_arm.store(false, std::memory_order_release);
        assert(tracker.written({p_rev, kPage}, &dl_seen, &ok) == Dirty::Image && ok);
        const uint64_t sf_rev = tracker.sync_fault_count();
        ram[p_rev] = 0xCE;
        assert(tracker.sync_fault_count() == sf_rev + 1);
        assert(tracker.written({p_rev, kPage}, &dl_seen, &ok) == Dirty::Image && ok);
        tracker.untrack({p_rev, kPage}, WatchKind::DisplayList);

        // 9d. Transient worker UFFDIO_WRITEPROTECT(mode=0) failure: emergency UNREGISTER wakes writer,
        //     page stays broken until written() re-registers and rearms WP.
        constexpr uint32_t p_wrk = 0x02177000;
        spec.target_addr = uint64_t(ram) + p_wrk;
        assert(tracker.track({p_wrk, kPage}, &seen, WatchKind::Target));
        spec.fail_wp_clear_once.store(1, std::memory_order_release);
        ram[p_wrk] = 0x33;
        assert(ram[p_wrk] == 0x33);
        assert(!tracker.pages_clean(p_wrk, p_wrk + kPage));
        assert(tracker.written({p_wrk, kPage}, &seen, &ok) == Dirty::Image && ok);
        assert(tracker.written({p_wrk, kPage}, &seen, &ok) == Dirty::Clean && ok);
        const uint64_t sf_wrk = tracker.sync_fault_count();
        ram[p_wrk] = 0x34;
        assert(tracker.sync_fault_count() == sf_wrk + 1);
        assert(tracker.written({p_wrk, kPage}, &seen, &ok) == Dirty::Image && ok);
        tracker.untrack({p_wrk, kPage}, WatchKind::Target);

        // 9e. Persistent worker UFFDIO_WRITEPROTECT(mode=0) failure: emergency UFFDIO_UNREGISTER breaks
        //     out of the fault loop without livelocking writers, and recovery restores WP once clears work.
        constexpr uint32_t p_perm = 0x02178000;
        spec.target_addr = uint64_t(ram) + p_perm;
        assert(tracker.track({p_perm, kPage}, &seen, WatchKind::Target));
        spec.fail_wp_clear_always.store(true, std::memory_order_release);
        ram[p_perm] = 0x66; // WP clear always fails -> emergency UNREGISTER releases writer without hang!
        assert(ram[p_perm] == 0x66);
        assert(tracker.is_page_broken(p_perm / kPage));
        assert(!tracker.pages_clean(p_perm, p_perm + kPage));
        assert(!tracker.texture_pages_clean({p_perm, kPage}, 1));
        spec.fail_wp_clear_always.store(false, std::memory_order_release);
        assert(tracker.written({p_perm, kPage}, &seen, &ok) == Dirty::Image && ok);
        assert(!tracker.is_page_broken(p_perm / kPage));
        const uint64_t sf_perm = tracker.sync_fault_count();
        ram[p_perm] = 0x67;
        assert(tracker.sync_fault_count() == sf_perm + 1);
        assert(tracker.written({p_perm, kPage}, &seen, &ok) == Dirty::Image && ok);
        tracker.untrack({p_perm, kPage}, WatchKind::Target);

        // 9f. Failed reverse migration (Async -> Sync) with a surviving hot-disarmed Texture must NOT
        //     let a replacement Target watch skip UFFDIO_REGISTER and corrupt another tracker's VMA.
        constexpr uint32_t p_own = 0x02179000;
        spec.target_addr = uint64_t(ram) + p_own;
        assert(tracker.track({p_own, kPage}, &seen, WatchKind::Target));
        for (int f = 1; f <= 3; ++f) {
            tracker.set_frame(uint64_t(300 + f));
            ram[p_own] = uint8_t(0x40 + f);
            assert(tracker.written({p_own, kPage}, &seen, &ok) == Dirty::Image && ok);
        }
        assert(tracker.hot_async_page_count() == 1);
        assert(tracker.is_hot_disarmed(p_own / kPage));
        uint64_t tex_seen = 0;
        assert(tracker.track({p_own, kPage}, &tex_seen, WatchKind::Texture));
        spec.fail_reg.store(true, std::memory_order_release);
        tracker.untrack({p_own, kPage}, WatchKind::Target); // UNREGISTER async succeeds; REGISTER sync fails!
        spec.fail_reg.store(false, std::memory_order_release);
        {
            gx2::GuestPageTable pages_b;
            gx2::WriteTracker tracker_b(ram, &pages_b);
            assert(tracker_b.is_sync_mode());
            assert(tracker_b.track({p_own, kPage}, nullptr, WatchKind::Target));
            uint64_t repl_seen = 0;
            // Tracker A does NOT own p_own anymore -> replacement Target watch must fail (EBUSY).
            assert(!tracker.track({p_own, kPage}, &repl_seen, WatchKind::Target));
            const uint64_t sf_b = tracker_b.sync_fault_count();
            ram[p_own] = 0x91;
            assert(tracker_b.sync_fault_count() == sf_b + 1);
            assert(tracker_b.written({p_own, kPage}) == Dirty::Image);
            tracker_b.untrack({p_own, kPage}, WatchKind::Target);
        }
        // Once Tracker B releases p_own, Tracker A re-registers and detects writes cleanly.
        uint64_t repl_seen = 0;
        assert(tracker.track({p_own, kPage}, &repl_seen, WatchKind::Target));
        const uint64_t sf_a = tracker.sync_fault_count();
        ram[p_own] = 0x92;
        assert(tracker.sync_fault_count() == sf_a + 1);
        assert(tracker.written({p_own, kPage}, &repl_seen, &ok) == Dirty::Image && ok);
        tracker.untrack({p_own, kPage}, WatchKind::Target);
        tracker.untrack({p_own, kPage}, WatchKind::Texture);

        tracker.set_test_ioctl(nullptr);
        s_fail = nullptr;
    }

    // 9g. Persistent-slab final untrack() with failed UFFDIO_WRITEPROTECT(mode=0) must NOT livelock
    //     subsequent writers (transient or persistent clear failure).
    {
        struct UntrackSpec {
            uint64_t target_addr = 0;
            std::atomic<int> fail_once{0};
            std::atomic<bool> fail_always{false};
        };
        static UntrackSpec *s_ut = nullptr;
        auto ut_hook = [](int fd, unsigned long req, void *arg) -> int {
            if (auto *u = s_ut; u && req == UFFDIO_WRITEPROTECT) {
                const auto *wp = static_cast<const uffdio_writeprotect *>(arg);
                if (wp->mode == 0 && wp->range.start <= u->target_addr &&
                    wp->range.start + wp->range.len > u->target_addr) {
                    if (u->fail_always.load(std::memory_order_acquire)) {
                        errno = ENOMEM;
                        return -1;
                    }
                    int cur = u->fail_once.load(std::memory_order_acquire);
                    while (cur > 0 && !u->fail_once.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {}
                    if (cur > 0) {
                        errno = ENOMEM;
                        return -1;
                    }
                }
            }
            return ::ioctl(fd, req, arg);
        };
        gx2::GuestPageTable pages;
        gx2::WriteTracker tracker(ram, &pages);
        assert(tracker.is_sync_mode());
        tracker.register_arenas();
        constexpr uint32_t p_slab = 0x0217A000;
        UntrackSpec u;
        u.target_addr = uint64_t(ram) + p_slab;
        s_ut = &u;
        tracker.set_test_ioctl(ut_hook);

        // Transient failure during untrack(): armed_sync_bits stays set so wp_worker resolves the next write.
        assert(tracker.track({p_slab, kPage}, nullptr, WatchKind::Target));
        u.fail_once.store(1, std::memory_order_release);
        tracker.untrack({p_slab, kPage}, WatchKind::Target);
        ram[p_slab] = 0x51;
        assert(ram[p_slab] == 0x51);

        // Persistent failure during untrack() + write: wp_worker emergency-unregisters so writer never hangs,
        // and subsequent track() re-registers the slab page and resumes tracking.
        assert(tracker.track({p_slab, kPage}, nullptr, WatchKind::Target));
        u.fail_always.store(true, std::memory_order_release);
        tracker.untrack({p_slab, kPage}, WatchKind::Target);
        ram[p_slab] = 0x52;
        assert(ram[p_slab] == 0x52);
        u.fail_always.store(false, std::memory_order_release);
        assert(tracker.track({p_slab, kPage}, nullptr, WatchKind::Target));
        const uint64_t sf_after = tracker.sync_fault_count();
        ram[p_slab] = 0x53;
        assert(tracker.sync_fault_count() == sf_after + 1);
        assert(tracker.written({p_slab, kPage}) == Dirty::Image);
        tracker.untrack({p_slab, kPage}, WatchKind::Target);

        tracker.set_test_ioctl(nullptr);
        s_ut = nullptr;
    }

    // 9h. Late fault arriving deterministically (blocked in kernel userfaultfd) between track()'s
    //     drain and final arming loop must NEVER leave a stale armed_sync_bits bit across tier
    //     demotion + reverse migration + replacement Target watch.
    {
        auto wait_sleeping = [](pid_t tid) {
            char path[64];
            std::snprintf(path, sizeof path, "/proc/self/task/%d/stat", int(tid));
            for (int iter = 0; iter < 50000; ++iter) {
                FILE *f = std::fopen(path, "r");
                if (f) {
                    char buf[256]{};
                    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
                    std::fclose(f);
                    buf[n] = '\0';
                    if (const char *rp = std::strrchr(buf, ')')) {
                        if (rp[1] == ' ' && (rp[2] == 'S' || rp[2] == 'D')) return;
                    }
                }
                std::this_thread::yield();
            }
            assert(false && "writer thread never blocked in userfaultfd");
        };
        struct LateFaultState {
            uint64_t trig_addr = 0;
            std::atomic<bool> armed_trigger{false};
            std::atomic<bool> go_write{false};
            std::atomic<pid_t> writer_tid{0};
            decltype(wait_sleeping) *wait_fn = nullptr;
        };
        static LateFaultState *s_lf = nullptr;
        auto lf_hook = [](int fd, unsigned long req, void *arg) -> int {
            const int rc = ::ioctl(fd, req, arg);
            if (auto *lf = s_lf; lf && req == UFFDIO_WRITEPROTECT) {
                const auto *wp = static_cast<const uffdio_writeprotect *>(arg);
                if ((wp->mode & UFFDIO_WRITEPROTECT_MODE_WP) &&
                    wp->range.start == lf->trig_addr &&
                    lf->armed_trigger.exchange(false, std::memory_order_acq_rel)) {
                    lf->go_write.store(true, std::memory_order_release);
                    pid_t tid = 0;
                    while (!(tid = lf->writer_tid.load(std::memory_order_acquire))) std::this_thread::yield();
                    (*lf->wait_fn)(tid);
                }
            }
            return rc;
        };
        gx2::GuestPageTable pages;
        gx2::WriteTracker tracker(ram, &pages);
        assert(tracker.is_sync_mode());
        constexpr uint32_t p_trig = 0x0217B000, p_late = 0x0217C000;
        uint64_t seen_t = 0, seen_l = 0;
        assert(tracker.track({p_trig, kPage}, &seen_t, WatchKind::Target));
        assert(tracker.track({p_late, kPage}, &seen_l, WatchKind::Target));
        for (int f = 1; f <= 2; ++f) {
            tracker.set_frame(uint64_t(400 + f));
            ram[p_late] = uint8_t(0x10 + f);
            assert(tracker.written({p_late, kPage}, &seen_l) == Dirty::Image);
        }
        tracker.set_frame(403);
        ram[p_trig] = 0x55; // primes sync_drain_range inside track() to rearm p_trig

        LateFaultState lf;
        lf.trig_addr = uint64_t(ram) + p_trig;
        lf.wait_fn = &wait_sleeping;
        lf.armed_trigger.store(true, std::memory_order_release);
        s_lf = &lf;
        tracker.set_test_ioctl(lf_hook);

        std::thread writer([&] {
            while (!lf.go_write.load(std::memory_order_acquire)) std::this_thread::yield();
            lf.writer_tid.store(pid_t(syscall(SYS_gettid)), std::memory_order_release);
            ram[p_late] = 0x77; // blocks in kernel userfaultfd while sync_drain_range still holds fault_mutex!
        });
        uint64_t tex_seen = 0;
        assert(tracker.track({p_trig, 2 * kPage}, &tex_seen, WatchKind::Texture));
        writer.join();
        tracker.set_test_ioctl(nullptr);
        s_lf = nullptr;

        // Drain the 3rd-frame fault (and trigger a 4th-frame fault if demotion was deferred because
        // p_late was already armed) so p_late transitions to hot_async and back cleanly.
        assert(tracker.written({p_late, kPage}, &seen_l) == Dirty::Image);
        if (tracker.hot_async_page_count() == 0) {
            tracker.set_frame(404);
            ram[p_late] = 0x78;
            assert(tracker.written({p_late, kPage}, &seen_l) == Dirty::Image);
        }
        assert(tracker.hot_async_page_count() == 1);
        assert(tracker.is_hot_disarmed(p_late / kPage));
        // Untrack Target leaving surviving hot-disarmed Texture -> reverse migration requires no rearm.
        tracker.untrack({p_late, kPage}, WatchKind::Target);
        assert(tracker.hot_async_page_count() == 0);
        // Replacement Target watch MUST physically install WP (no stale armed_sync_bits) and detect writes!
        uint64_t repl_seen = 0;
        assert(tracker.track({p_late, kPage}, &repl_seen, WatchKind::Target));
        const uint64_t sf_before = tracker.sync_fault_count();
        ram[p_late] = 0x88;
        assert(tracker.sync_fault_count() == sf_before + 1);
        assert(tracker.written({p_late, kPage}, &repl_seen) == Dirty::Image);
        tracker.untrack({p_late, kPage}, WatchKind::Target);
        tracker.untrack({p_trig, 2 * kPage}, WatchKind::Texture);
        tracker.untrack({p_trig, kPage}, WatchKind::Target);
    }

    // 9i. Cross-tracker handoff after emergency unregister + non-persistent untrack():
    //     (a) Tracker A emergency-unregisters non-persistent p_np; Tracker B registers & arms p_np
    //         BEFORE A absorbs worker failures; A's final untrack() MUST NOT double-unregister B!
    //     (b) Sequential failed WP-clear on non-persistent final untrack() strips WP via
    //         UFFDIO_UNREGISTER + UFFDIO_WAKE and cleanly hands off to Tracker B.
    {
        struct NonPersSpec {
            uint64_t target_addr = 0;
            std::atomic<bool> fail_clear{true};
        };
        static NonPersSpec *s_np = nullptr;
        auto np_hook = [](int fd, unsigned long req, void *arg) -> int {
            if (auto *np = s_np; np && req == UFFDIO_WRITEPROTECT) {
                const auto *wp = static_cast<const uffdio_writeprotect *>(arg);
                if (wp->mode == 0 && np->fail_clear.load(std::memory_order_acquire) &&
                    wp->range.start <= np->target_addr &&
                    wp->range.start + wp->range.len > np->target_addr) {
                    errno = ENOMEM;
                    return -1;
                }
            }
            return ::ioctl(fd, req, arg);
        };
        // (a) Emergency unregister on A -> B claims p_np -> A's unabsorbed final untrack() leaves B intact.
        {
            gx2::GuestPageTable pages_a, pages_b;
            gx2::WriteTracker ta(ram, &pages_a), tb(ram, &pages_b);
            assert(ta.is_sync_mode() && tb.is_sync_mode());
            constexpr uint32_t p_np = 0x0217D000;
            NonPersSpec np;
            np.target_addr = uint64_t(ram) + p_np;
            s_np = &np;
            ta.set_test_ioctl(np_hook);
            assert(ta.track({p_np, kPage}, nullptr, WatchKind::Target));
            ram[p_np] = 0x61; // wp_worker fails WP clear -> emergency UFFDIO_UNREGISTER + UFFDIO_WAKE!
            assert(ram[p_np] == 0x61);
            // Do NOT absorb on ta yet! Tracker B immediately registers & WP-arms p_np.
            assert(tb.track({p_np, kPage}, nullptr, WatchKind::Target));
            // Tracker A's final untrack() must see worker_unreg_bits before decrementing page_users
            // and MUST NOT call UFFDIO_UNREGISTER on B's registration!
            ta.untrack({p_np, kPage}, WatchKind::Target);
            const uint64_t sf_b = tb.sync_fault_count();
            ram[p_np] = 0x62;
            assert(tb.sync_fault_count() == sf_b + 1);
            assert(tb.written({p_np, kPage}) == Dirty::Image);
            tb.untrack({p_np, kPage}, WatchKind::Target);
            ta.set_test_ioctl(nullptr);
            s_np = nullptr;
        }
        // (b) Sequential failed WP-clear on non-persistent final untrack() leaves page writable
        //     and cleanly hands off to Tracker B.
        {
            gx2::GuestPageTable pages_a, pages_b;
            gx2::WriteTracker ta(ram, &pages_a), tb(ram, &pages_b);
            assert(ta.is_sync_mode() && tb.is_sync_mode());
            constexpr uint32_t p_np2 = 0x0217E000;
            NonPersSpec np;
            np.target_addr = uint64_t(ram) + p_np2;
            s_np = &np;
            ta.set_test_ioctl(np_hook);
            assert(ta.track({p_np2, kPage}, nullptr, WatchKind::Target));
            ta.untrack({p_np2, kPage}, WatchKind::Target);
            ram[p_np2] = 0x63;
            assert(ram[p_np2] == 0x63);
            ta.set_test_ioctl(nullptr);
            s_np = nullptr;
            assert(tb.track({p_np2, kPage}, nullptr, WatchKind::Target));
            const uint64_t sf_b = tb.sync_fault_count();
            ram[p_np2] = 0x64;
            assert(tb.sync_fault_count() == sf_b + 1);
            assert(tb.written({p_np2, kPage}) == Dirty::Image);
            tb.untrack({p_np2, kPage}, WatchKind::Target);
        }
    }
    std::puts("tiered-sync-uffd: passed");
#endif
}

void tracked_page_ranges() {
#ifdef __linux__
    constexpr uint32_t base = 0x10000, page = gx2::kBlockBytes;
    constexpr gx2::TextureSpan gap{base+page,page}, separate{base+3*page,page};
    gx2::GuestPageTable pages;
    gx2::WriteTracker tracker(nullptr,&pages), other;
    if (!tracker.track(gap)) {
        std::puts("tracked-page-ranges: asynchronous write tracking unavailable");
        return;
    }
    assert(other.track(separate));
    std::vector<std::pair<uint32_t,uint64_t>> ranges;
    for (uint32_t i : {0,2,4,6}) {
        uint32_t addr = base+i*page;
        assert(tracker.track({addr,page}));
        ranges.emplace_back(addr,addr+page);
    }
    auto before = tracker.scan_count();
    tracker.refresh_tracked_pages(ranges);
    assert(tracker.scan_count()-before == (tracker.is_sync_mode() ? 0u : 1u));

    auto epoch = tracker.current_epoch(), other_epoch = other.current_epoch();
    MEM(gap.addr)[0] = MEM(separate.addr)[0] = 1;
    MEM(base)[0] = MEM(base+7*page-1)[0] = 2;
    tracker.refresh_tracked_pages(ranges);
    assert(tracker.page_epoch(base) > epoch && tracker.page_epoch(base+6*page) > epoch);
    assert(tracker.page_epoch(base+2*page) <= epoch && tracker.page_epoch(gap.addr) <= epoch);
    assert(tracker.written(gap) == gx2::WriteTracker::Dirty::Image);
    assert(other.written(separate) == gx2::WriteTracker::Dirty::Image);
    assert(other.page_epoch(separate.addr) > other_epoch);

    epoch = tracker.current_epoch();
    tracker.refresh_tracked_pages(ranges);
    assert(tracker.current_epoch() == epoch);
    MEM(base)[0] = 3;
    tracker.refresh_tracked_pages(ranges);
    assert(tracker.page_epoch(base) > epoch);

    // A contiguous dirty run crossing a texture-only page must leave that watch armed for its owner.
    pages.add_flag_range(base,page,gx2::PageKind::StaticGeom);
    pages.add_flag_range(base+2*page,page,gx2::PageKind::DisplayList);
    MEM(base)[0] = MEM(gap.addr)[0] = MEM(base+2*page)[0] = 4;
    epoch = tracker.current_epoch();
    before = tracker.scan_count();
    assert(tracker.sync_tracked_static_pages() && tracker.scan_count() == before + (tracker.is_sync_mode() ? 0u : 3u));
    assert(tracker.page_epoch(base) > epoch && tracker.page_epoch(base+2*page) > epoch);
    assert(tracker.page_epoch(gap.addr) <= epoch && tracker.written(gap) == gx2::WriteTracker::Dirty::Image);
    pages.remove_flag_range(base,page,gx2::PageKind::StaticGeom);
    pages.remove_flag_range(base+2*page,page,gx2::PageKind::DisplayList);

    using Dirty = gx2::WriteTracker::Dirty;
    constexpr gx2::TextureSpan image{base+8*page+64,3*page-64}, mips{base+11*page,2*page};
    std::array<uint64_t,2> seen{};
    assert(tracker.track(image,&seen[0]));
    assert(tracker.track(mips,&seen[1]));
    before = tracker.scan_count();
    assert(gx2::texture_writes(tracker,image,mips,seen) == Dirty::Clean);
    assert(tracker.scan_count() == before + (tracker.is_sync_mode() ? 0u : 1u));
    MEM(mips.addr)[mips.size-1] = 4;
    assert(gx2::texture_writes(tracker,image,mips,seen) == Dirty::Image);
    assert(gx2::texture_writes(tracker,image,mips,seen) == Dirty::Clean);

    // Another view may have rearmed a page since this texture last checked it.
    for (auto span : {image,mips}) {
        MEM(span.addr)[page] = 5;
        assert(tracker.written(span) == Dirty::Image);
        assert(gx2::texture_writes(tracker,image,mips,seen) == Dirty::Image);
        assert(gx2::texture_writes(tracker,image,mips,seen) == Dirty::Clean);
    }
    MEM(image.addr)[0] = 6;
    assert(gx2::texture_writes(tracker,image,mips,seen) == Dirty::Edges);
    MEM(image.addr)[page] = 7;
    assert(gx2::texture_writes(tracker,image,{},seen) == Dirty::Image);
    assert(gx2::texture_writes(tracker,image,{},seen) == Dirty::Clean);

    std::array<uint64_t,2> split{tracker.current_epoch(),tracker.current_epoch()};
    MEM(gap.addr)[0] = 8;
    assert(gx2::texture_writes(tracker,image,gap,split) == Dirty::Image);
    MEM(image.addr)[page] = 9;
    assert(gx2::texture_writes(tracker,image,gap,split) == Dirty::Image);
    assert(gx2::texture_writes(tracker,image,gap,split) == Dirty::Clean);

    // A shared edge of the image can be a full page of the mip chain.
    constexpr gx2::TextureSpan prefix{base+7*page,2*page};
    assert(tracker.track(prefix,&seen[1]));
    seen[0] = tracker.current_epoch();
    before = tracker.scan_count();
    assert(gx2::texture_writes(tracker,image,prefix,seen) == Dirty::Clean);
    assert(tracker.scan_count() == before + (tracker.is_sync_mode() ? 0u : 1u));
    MEM(image.addr)[0] = 10;
    assert(gx2::texture_writes(tracker,image,prefix,seen) == Dirty::Image);
    tracker.untrack(prefix);
    assert(gx2::texture_writes(tracker,image,prefix,seen) == Dirty::Image);
    // A batch sweep rearms a shared page on behalf of every watch.
    pages.add_flag_range(image.addr,image.size,gx2::PageKind::StaticGeom);
    tracker.baseline_pages()[image.addr/page] = 1;
    MEM(image.addr)[0] ^= 1;
    assert(tracker.sync_tracked_static_pages());
    assert(!tracker.baseline_pages()[image.addr/page]);
    assert(pages.page_dirty_epoch(image.addr) == tracker.page_epoch(image.addr));
    assert(pages.page_dirty_epoch(image.addr) > seen[0]);
    assert(gx2::texture_writes(tracker,image,{},seen) == Dirty::Edges);
    assert(gx2::texture_writes(tracker,image,{},seen) == Dirty::Clean);
    tracker.close();
    assert(gx2::texture_writes(tracker,image,gap,split) == Dirty::Image);
#endif
}

void cpu_scan_after_draw(latte::Processor &cp, bool reuse) {
    submit_triangle(cp,true,0,target,false);
    auto surface = fixture_surface(target);
    std::fill_n(MEM(target),uint32_t(surface.image_size),uint8_t(0x88));
    auto &backend = gx2::renderer();
    backend.scan_surface(surface,display::kTv,32,32,true);
    backend.swap();
    expect_rgba(backend.read_image(display::flip(tls_process).images[display::kTv]),{0x88,0x88,0x88,0x88});
    if (reuse) {
        expect_scan(surface,{0x88,0x88,0x88,0x88});
        sample_texel(cp,target,0x18000);
        expect_scan(fixture_surface(0x18000),{0x88,0x88,0x88,0x88});
    }
}

namespace tile_reference {
// A plain copy of the tiled element walk, read_level and write_level, one element at a time: 619aa93 with the
// console's thick tiles added. The optimized versions must match it byte for byte.
constexpr uint32_t kLinearGeneral = 0, kLinearAligned = 1, kMicroThick = 3, kMacroThin1 = 4, kMacroThin2 = 5,
                   kMacroThin4 = 6, kMacroThick = 7, kLinearSpecial = 16, kMacroTileWidth = 32, kMacroTileHeight = 16;

bool is_macro(uint32_t mode) { return mode >= kMacroThin1 && mode != kLinearSpecial; }
uint32_t aspect_ratio(uint32_t mode) { return mode == kMacroThin2 ? 2 : mode == kMacroThin4 ? 4 : 1; }

uint32_t micro_tile_index(uint32_t x, uint32_t y, uint32_t bpp, bool depth_order) {
    uint32_t x0 = x & 1, x1 = (x >> 1) & 1, x2 = (x >> 2) & 1;
    uint32_t y0 = y & 1, y1 = (y >> 1) & 1, y2 = (y >> 2) & 1;
    if (depth_order) return x0 | y0 << 1 | x1 << 2 | y1 << 3 | x2 << 4 | y2 << 5;
    uint32_t bits[6];
    switch (bpp) {
    case 8: bits[0] = x0, bits[1] = x1, bits[2] = x2, bits[3] = y1, bits[4] = y0, bits[5] = y2; break;
    case 16: bits[0] = x0, bits[1] = x1, bits[2] = x2, bits[3] = y0, bits[4] = y1, bits[5] = y2; break;
    case 64: bits[0] = x0, bits[1] = y0, bits[2] = x1, bits[3] = x2, bits[4] = y1, bits[5] = y2; break;
    case 128: bits[0] = y0, bits[1] = x0, bits[2] = x1, bits[3] = x2, bits[4] = y1, bits[5] = y2; break;
    default: bits[0] = x0, bits[1] = x1, bits[2] = y0, bits[3] = x2, bits[4] = y1, bits[5] = y2; break;
    }
    return bits[0] | bits[1] << 1 | bits[2] << 2 | bits[3] << 3 | bits[4] << 4 | bits[5] << 5;
}

template <typename Visit> void for_each_element(const gx2::Surface &surface, uint32_t level, uint32_t slice, uint32_t &width, uint32_t &height, uint32_t &bytes, bool depth_order, Visit visit) {
    gx2::LevelInfo info = gx2::surface_level_info(surface, level);
    width = std::max<uint32_t>(surface.width >> level, 1);
    height = std::max<uint32_t>(surface.height >> level, 1);
    if (gx2::is_block_compressed(surface.format)) {
        width = (width + 3) / 4;
        height = (height + 3) / 4;
    }
    uint32_t base = level == 0 ? (uint32_t)surface.image
                               : surface.mipmaps + (level == 1 ? 0 : (uint32_t)surface.mip_offsets[level - 1]);
    bytes = info.bpp / 8;
    if (!level && info.tile_mode == kLinearAligned && surface.pitch >= width &&
        uint64_t(surface.pitch) * info.height * info.depth * bytes <= surface.image_size)
        info.pitch = surface.pitch;
    const uint64_t slice_bytes = (uint64_t)info.pitch * info.height * bytes;
    const uint64_t slice_offset = slice * slice_bytes;
    if (info.tile_mode == kLinearGeneral || info.tile_mode == kLinearAligned) {
        const uint64_t row_stride = (uint64_t)info.pitch * bytes;
        for (uint32_t y = 0; y < height; y++) {
            const uint32_t row_addr = base + (uint32_t)(slice_offset + (uint64_t)y * row_stride);
            const size_t row_idx = (size_t)y * width * bytes;
            for (uint32_t x = 0; x < width; x++)
                visit(row_idx + (size_t)x * bytes, row_addr + x * bytes);
        }
        return;
    }
    // A thick tile holds four slices. A macro tiled one of 4 KiB is stored as two halves, each addressed on its own.
    const uint32_t thick = info.tile_mode == kMicroThick || info.tile_mode == kMacroThick ? 4 : 1;
    const uint32_t micro_bytes = 64 * bytes * thick, micro_slice = slice % thick * 64 * bytes;
    const uint64_t tile_slice_offset = slice / thick * slice_bytes * thick;
    if (!is_macro(info.tile_mode)) {
        const uint64_t pitch_tiles = info.pitch / 8;
        for (uint32_t y = 0; y < height; y++) {
            const uint64_t y_tile = (uint64_t)(y >> 3) * pitch_tiles;
            const size_t row_idx = (size_t)y * width * bytes;
            for (uint32_t x = 0; x < width; x++) {
                const uint64_t within = (uint64_t)micro_tile_index(x, y, info.bpp, depth_order) * bytes;
                const uint64_t off = tile_slice_offset + (uint64_t)micro_bytes * ((x >> 3) + y_tile) + micro_slice + within;
                visit(row_idx + (size_t)x * bytes, base + (uint32_t)off);
            }
        }
        return;
    }
    constexpr uint32_t pipes = 2, banks = 4, group_bits = 8, pipe_bits = 1, bank_bits = 2;
    constexpr uint64_t group_mask = (1u << group_bits) - 1;
    const uint32_t pipe_swizzle = (surface.swizzle >> 8) & 1, bank_swizzle = (surface.swizzle >> 9) & 3;
    const uint32_t rotation = pipes * ((banks >> 1) - 1);
    const uint32_t swizzle_xor = pipe_swizzle + pipes * bank_swizzle + slice / thick * rotation;
    const uint32_t ratio = aspect_ratio(info.tile_mode);
    const uint32_t tile_width = kMacroTileWidth / ratio, tile_height = kMacroTileHeight * ratio;
    const uint32_t halves = micro_bytes == 4096 ? 2 : 1;
    const uint64_t tile_bytes = (uint64_t)tile_width * tile_height * bytes * thick / halves;
    const uint64_t pitch_tiles = info.pitch / tile_width;
    for (uint32_t y = 0; y < height; y++) {
        const uint32_t y3 = y >> 3, y4 = y >> 4, y5 = y >> 5;
        const uint64_t y_tile = (uint64_t)(y / tile_height) * pitch_tiles;
        const size_t row_idx = (size_t)y * width * bytes;
        for (uint32_t x = 0; x < width; x++) {
            const uint32_t x3 = x >> 3, x4 = x >> 4;
            uint32_t pipe = (y3 ^ x3) & 1;
            uint32_t bank = ((y5 ^ x3) & 1) | (((y4 ^ x4) & 1) << 1);
            const uint64_t in_tile = (uint64_t)micro_tile_index(x, y, info.bpp, depth_order) * bytes + micro_slice;
            const uint64_t half = halves == 2 ? in_tile / 2048 : 0, within = in_tile - half * 2048;
            uint32_t bank_pipe = ((pipe + pipes * bank) ^ swizzle_xor ^ (half ? 6u : 0u)) & 7u;
            pipe = bank_pipe & 1u;
            bank = bank_pipe >> 1;
            const uint64_t tile_offset = (x / tile_width + y_tile) * tile_bytes;
            const uint64_t total = within + ((tile_offset + (slice / thick + half) * slice_bytes * thick / halves) >> (bank_bits + pipe_bits));
            const uint64_t off = (uint64_t)bank << (pipe_bits + group_bits) | (uint64_t)pipe << group_bits |
                                 (total & group_mask) | (total & ~group_mask) << (bank_bits + pipe_bits);
            visit(row_idx + (size_t)x * bytes, base + (uint32_t)off);
        }
    }
}

std::vector<uint8_t> read_level(const gx2::Surface &surface, uint32_t level, uint32_t slice, uint32_t &width, uint32_t &height, bool depth_order) {
    gx2::LevelInfo info = gx2::surface_level_info(surface, level);
    width = std::max<uint32_t>(surface.width >> level, 1);
    height = std::max<uint32_t>(surface.height >> level, 1);
    if (gx2::is_block_compressed(surface.format)) {
        width = (width + 3) / 4;
        height = (height + 3) / 4;
    }
    uint32_t bytes = info.bpp / 8;
    std::vector<uint8_t> out((size_t)width * height * bytes);
    if (out.empty()) return out;
    if (info.tile_mode == kLinearGeneral || info.tile_mode == kLinearAligned) {
        if (!level && info.tile_mode == kLinearAligned && surface.pitch >= width &&
            uint64_t(surface.pitch) * info.height * info.depth * bytes <= surface.image_size)
            info.pitch = surface.pitch;
        const uint32_t base = level == 0 ? (uint32_t)surface.image
                                         : surface.mipmaps + (level == 1 ? 0 : (uint32_t)surface.mip_offsets[level - 1]);
        const uint64_t slice_offset = (uint64_t)slice * info.pitch * info.height * bytes;
        const uint64_t row_stride = (uint64_t)info.pitch * bytes;
        const size_t row_bytes = (size_t)width * bytes;
        const uint8_t *mem = MEM(0);
        for (uint32_t y = 0; y < height; y++)
            memcpy(out.data() + (size_t)y * row_bytes, mem + (uint32_t)(base + slice_offset + (uint64_t)y * row_stride), row_bytes);
        return out;
    }
    const uint8_t *mem = MEM(0);
    uint32_t w = 0, h = 0, b = 0;
    for_each_element(surface, level, slice, w, h, b, depth_order, [&](size_t index, uint32_t addr) {
        if (index + b <= out.size()) memcpy(out.data() + index, mem + addr, b);
    });
    return out;
}

void write_level(const gx2::Surface &surface, uint32_t level, uint32_t slice, const std::vector<uint8_t> &data, bool depth_order) {
    gx2::LevelInfo info = gx2::surface_level_info(surface, level);
    uint32_t width = std::max<uint32_t>(surface.width >> level, 1);
    uint32_t height = std::max<uint32_t>(surface.height >> level, 1);
    if (gx2::is_block_compressed(surface.format)) {
        width = (width + 3) / 4;
        height = (height + 3) / 4;
    }
    const uint32_t bytes = info.bpp / 8;
    if (info.tile_mode == kLinearGeneral || info.tile_mode == kLinearAligned) {
        if (!level && info.tile_mode == kLinearAligned && surface.pitch >= width &&
            uint64_t(surface.pitch) * info.height * info.depth * bytes <= surface.image_size)
            info.pitch = surface.pitch;
        const uint32_t base = level == 0 ? (uint32_t)surface.image
                                         : surface.mipmaps + (level == 1 ? 0 : (uint32_t)surface.mip_offsets[level - 1]);
        const uint64_t slice_offset = (uint64_t)slice * info.pitch * info.height * bytes;
        const uint64_t row_stride = (uint64_t)info.pitch * bytes;
        const size_t row_bytes = (size_t)width * bytes;
        uint8_t *mem = MEM(0);
        for (uint32_t y = 0; y < height; y++) {
            const size_t src_off = (size_t)y * row_bytes;
            if (src_off + row_bytes <= data.size()) {
                memcpy(mem + (uint32_t)(base + slice_offset + (uint64_t)y * row_stride), data.data() + src_off, row_bytes);
            } else if (src_off < data.size()) {
                const size_t avail = ((data.size() - src_off) / bytes) * bytes;
                if (avail) memcpy(mem + (uint32_t)(base + slice_offset + (uint64_t)y * row_stride), data.data() + src_off, avail);
            }
        }
        return;
    }
    uint8_t *mem = MEM(0);
    uint32_t w = 0, h = 0, b = 0;
    for_each_element(surface, level, slice, w, h, b, depth_order, [&](size_t index, uint32_t addr) {
        if (index + b <= data.size()) memcpy(mem + addr, data.data() + index, b);
    });
}
}

// read_level and write_level against the plain reference: every tile mode, element size, odd size,
// swizzle, slice, mip level and sample order, with short write data.
void tiled_level_copies() {
    constexpr size_t kWindow = 12u << 20;
    constexpr uint32_t kImage = 0x100000;
    auto *guest = static_cast<uint8_t *>(mmap(nullptr,uint64_t{1}<<32,PROT_READ|PROT_WRITE,
                                              MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE,-1,0));
    assert(guest != MAP_FAILED);
    uint8_t *const saved = ppc_mem;
    ppc_mem = guest;
    std::vector<uint8_t> noise(1048573);
    uint32_t state = 12345;
    for (auto &byte : noise) byte = uint8_t((state = state * 1664525u + 1013904223u) >> 24);
    auto fill = [&](size_t length) {
        for (size_t at = 0; at < length; at += noise.size())
            memcpy(guest + kImage + at,noise.data(),std::min(noise.size(),length - at));
    };
    // 8, 16, 24, 32, 48, 64, 96 and 128 bit elements, then BC1 and BC3.
    const uint32_t formats[] = {0x01,0x05,0x2C,0x1A,0x2D,0x1C,0x30,0x22,0x31,0x33};
    const uint32_t modes[] = {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    const uint32_t sizes[][2] = {{1,1},{7,7},{33,33},{130,7},{7,130},{130,33}};
    const uint32_t swizzles[] = {0,0x100,0x700};
    unsigned cases = 0, next = 0;
    for (uint32_t mode : modes) for (uint32_t format : formats) for (auto size : sizes) {
        const bool small = size[0] * size[1] <= 33 * 33;
        for (unsigned variant = 0; variant < (small ? 12u : 3u); ++variant, ++next) {
            gx2::Surface surface{};
            surface.dim = mode == 3 || mode == 7 ? 2 : 1;
            surface.width = size[0] * (gx2::is_block_compressed(format) ? 4 : 1);
            surface.height = size[1] * (gx2::is_block_compressed(format) ? 4 : 1);
            surface.depth = 8;
            surface.mip_levels = 4;
            surface.format = format;
            surface.tile_mode = mode;
            surface.swizzle = swizzles[next % 3];
            gx2::calc_surface(surface);
            surface.image = kImage;
            surface.mipmaps = kImage + ((surface.image_size + 0xFFF) & ~0xFFFu);
            const size_t extent = surface.mipmaps - kImage + surface.mipmap_size + 0x10000;
            assert(extent <= kWindow);
            const uint32_t level = next % 4, slice = next % 7 % (surface.dim == 2 ? 8 >> level : 8);
            const bool depth_order = (next / 4) & 1;
            fill(extent);
            uint32_t width = 0, height = 0, ref_width = 0, ref_height = 0;
            const auto expected = tile_reference::read_level(surface,level,slice,ref_width,ref_height,depth_order);
            const auto actual = gx2::read_level(surface,level,slice,width,height,depth_order);
            assert(width == ref_width && height == ref_height && actual == expected);
            if (next % 2) assert(gx2::read_level(surface,level,slice,width,height) ==
                                 tile_reference::read_level(surface,level,slice,ref_width,ref_height,false));
            std::vector<uint8_t> data(expected.size());
            for (size_t i = 0; i < data.size(); ++i) data[i] = noise[(i * 7 + next) % noise.size()] ^ 0x5A;
            if (next % 3 == 1) data.resize(data.size() * 3 / 5 + 1);
            if (next % 11 == 5) data.clear();
            std::fill_n(guest + kImage,extent,uint8_t(0xA5));
            tile_reference::write_level(surface,level,slice,data,depth_order);
            const std::vector<uint8_t> written(guest + kImage,guest + kImage + extent);
            std::fill_n(guest + kImage,extent,uint8_t(0xA5));
            gx2::write_level(surface,level,slice,data,depth_order);
            assert(std::equal(written.begin(),written.end(),guest + kImage));
            ++cases;
        }
    }
    assert(cases > 1000);
    ppc_mem = saved;
    munmap(guest,uint64_t{1}<<32);
}

void formats_and_indices() {
    {
        conformance::Relocation rel;
        std::vector<uint32_t> words{0xC0016900, 0x216, 0x1234, 0xC0016900, 0x10, 0x5678};
        conformance::relocate(words, rel);
        assert(words[2] == conformance::input_end >> 8 && rel.missed == std::vector<uint32_t>{0x5678});
        latte::Processor cp(mapped_memory, [] { return uint64_t(0); });
        cp.last_draw.vertex = words[2] << 8;
        try {
            conformance::replay_draw(cp);
            assert(false);
        } catch (const std::invalid_argument &e) {
            assert(!strcmp(e.what(), "unrelocated shader address"));
        }
    }
    tiled_level_copies();
    auto assemble = [](unsigned mode, bool last, std::vector<uint32_t> in, unsigned expected_mode,
                       const std::vector<uint32_t> &expected) {
        assert(latte::assemble_indices(in, mode, last) == expected_mode && in == expected);
    };
    assemble(5, true, {8,4,9,2}, 4, {9,8,4,2,8,9});
    assemble(5, false, {8,4,9,2}, 4, {4,9,8,9,2,8});
    assemble(0x13, true, {8,4,9,2}, 4, {2,8,4,2,4,9});
    assemble(0x14, true, {0,1,2,3,4,5}, 4, {3,2,0,3,0,1,5,4,2,5,2,3});
    assemble(0x14, false, {0,1,2,3,4,5}, 4, {0,1,3,0,3,2,2,3,5,2,5,4});
    assemble(0x15, true, {0,1,2,3,4}, 4, {4,0,1,4,1,2,4,2,3});
    assemble(0x12, false, {7,4,1}, 3, {7,4,1,7});
    assemble(6, true, {0,1,2,3}, 4, {2,0,1,3,2,1});
    using V = std::vector<uint32_t>;
    assert(latte::geometry_vertices({9,8,7,6,5},10) == V({9,8,7,6}));
    assert(latte::geometry_vertices({9,8,7,6,5},11) == V({9,8,7,6,8,7,6,5}));
    assert(latte::geometry_vertices({0,1,2,3,4},12).empty());
    assert(latte::geometry_vertices({0,1,2,3,4,5},13) == V({0,1,2,5,4,3}));
    assert(latte::geometry_vertices({0,1,2,3,4,5,6,7,8,9},13) ==
           V({0,1,2,6,4,3, 2,5,6,8,4,0, 4,2,6,9,8,7}));
    // Stream-out assembly as the console streams it, from captures with GX2's restart index 0xFFFF.
    constexpr uint32_t R = 0xFFFF;
    const V restarts{0,1,2,3,R,4,5,6,R,R,7,8,9,10,11,R,12,13};
    assert(latte::stream_vertices(restarts,6,true,R,0) == V({0,1,2, 2,1,3, 4,5,6, 7,8,9, 9,8,10, 9,10,11}));
    assert(latte::stream_vertices(restarts,0x12,true,R,0) ==
           V({0,1,1,2,2,3,3,0, 4,5,5,6,6,4, 7,8,8,9,9,10,10,11,11,7, 12,13,13,12}));
    assert(latte::stream_vertices(restarts,4,true,R,0) == V({0,1,2, 4,5,6, 7,8,9}));
    assert(latte::stream_vertices(restarts,5,true,R,0) == V({0,1,2, 0,2,3, 4,5,6, 7,8,9, 7,9,10, 7,10,11}));
    assert(latte::stream_vertices({0,1,2,3,4,5,6,7},0x13,false,R,0) == V({0,1,3,1,2,3, 4,5,7,5,6,7}));
    assert(latte::stream_vertices({0,1,2,3,4,5},0x14,false,R,0) == V({0,1,3,2,0,3, 2,3,5,4,2,5}));
    assert(latte::stream_vertices({0,1,2,3,4,5,6},0x11,false,R,0) == V({0,1,2, 3,4,5}));
    assert(latte::stream_vertices({0,R},1,false,R,2) == V({2,R+2}));
    // Rasterized and geometry draws end the primitive in progress at a restart index too.
    const auto restarted = [&](uint32_t mode, uint32_t offset, uint32_t want_mode, const V &want) {
        V in = restarts;
        assert(latte::assemble_restarted_indices(in,mode,false,false,R,offset) == want_mode && in == want);
    };
    restarted(6,0,4,{0,1,2, 1,3,2, 4,5,6, 7,8,9, 8,10,9, 9,10,11});
    V strips = restarts;
    assert(latte::assemble_restarted_indices(strips,6,false,true,R,0) == 4 &&
           strips == V({0,1,2, 2,1,3, 4,5,6, 7,8,9, 9,8,10, 9,10,11}));
    restarted(4,1,4,{1,2,3, 5,6,7, 8,9,10});
    restarted(3,0,2,{0,1,1,2,2,3, 4,5,5,6, 7,8,8,9,9,10,10,11, 12,13});
    restarted(1,0,1,{0,1,2,3,4,5,6,7,8,9,10,11,12,13});
    assert(latte::restarted_geometry_vertices(restarts,6,R,0) == V({0,1,2, 2,1,3, 4,5,6, 7,8,9, 9,8,10, 9,10,11}));
    assert(latte::restarted_geometry_vertices(restarts,4,R,2) == V({2,3,4, 6,7,8, 9,10,11}));
    for (uint32_t format : {1u, 7u, 8u, 0x1Au, 0x11Cu, 0x81Cu}) {
        const unsigned channels = gx2::vk::guest_channels(format);
        uint32_t expected = 0;
        for (unsigned i = 0; i < 4; ++i) expected = (expected << 8) | (i % channels);
        assert(gx2::vk::component_swizzle(format, 0x00010203) == expected);
    }
    assert(gx2::vk::component_swizzle(0x111, 0x07060302) == 0x04050100);
    assert(gx2::vk::component_swizzle(0x011, 0x07060302) == 0x04040100);
    assert((latte::expand_packed({0xE3}, 3) == std::vector<uint8_t>{255,0,255,255}));
    assert((latte::expand_packed({0xF1}, 2) == std::vector<uint8_t>{17,255,0,255}));
    assert((latte::expand_packed({0x1F,0x80}, 10) == std::vector<uint8_t>{255,0,0,255}));
    assert((latte::expand_packed({0xF0,0xF0}, 11) == std::vector<uint8_t>{0,255,0,255}));
    assert((latte::expand_packed({0x1F,0xFC}, 9) == std::vector<uint8_t>{255,0,255,255}));
    assert((latte::expand_packed({1,0}, 12) == std::vector<uint8_t>{255,0,0,0}));
    {
        // 0x09 texel (23, 17, 49) as 23/31, 17/31, 49/63 and alpha 1.
        const auto floats = latte::expand_packed_float({0x37, 0xC6}, 9);
        float v[4];
        std::memcpy(v, floats.data(), 16);
        assert(floats.size() == 16 && v[0] == 23 / 31.f && v[1] == 17 / 31.f && v[2] == 49 / 63.f && v[3] == 1);
    }
    assert((latte::expand_rgb({10,20,30,40,50,60}, 0x2C) == std::vector<uint8_t>{10,20,30,255,40,50,60,255}));
    for (unsigned fmt : {0x2D, 0x2E, 0x30}) {
        unsigned bytes = fmt == 0x30 ? 4 : 2;
        std::vector<uint8_t> image(3 * bytes, 0x5A);
        auto out = latte::expand_rgb(image, fmt);
        assert(out.size() == 4 * bytes && !memcmp(out.data(), image.data(), image.size()));
        uint32_t alpha = 0;
        memcpy(&alpha, out.data() + image.size(), bytes);
        assert(alpha == (fmt == 0x30 ? 0x3F800000 : fmt == 0x2E ? 0x3C00 : 0xFFFF));
    }
}

void shader_loop(latte::Processor &cp) {
    auto instruction = [&](unsigned i, uint32_t lo, uint32_t hi) {
        gpu_word(ps + 8*i, lo); gpu_word(ps + 8*i + 4, hi);
    };
    instruction(0, 6, 4 << 23);
    instruction(1, 7, 13u << 26);
    instruction(2, 8, 14u << 26);
    instruction(3, 9, 8u << 26);
    instruction(4, 0, 0);
    instruction(5, 1, 5 << 23);
    instruction(6, 0, (0x28u << 23) | (1 << 21) | (5 << 9) | (4 << 6) | (4 << 3));
    unsigned rel = (1u << 31) | (4 << 26) | (1 << 9) | 256;
    instruction(7, rel | (248 << 13), (0x23 << 7) | 4);
    instruction(8, rel | (249 << 13), (0x23 << 7) | 4);
    instruction(9, (1u << 31) | (4 << 26) | (1 << 23) | (1 << 22) | (256 << 13), 1 << 4);
    for (unsigned count : {1u, 4u}) {
        submit(cp, {0x28844/4, 10, 0x3E200/4, (1 << 24) | (1 << 12) | count,
                    0x30010/4, 0, 0x30020/4, 0x3F000000, 0x30024/4, 0x3E800000,
                    0x30030/4, 0x3F800000, 0x30040/4, 0x3F000000, 0x30044/4, 0x3F000000,
                    0xC0012D00, 3, 2});
        auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 32*32*4);
        for (size_t i = 0; i < pixels.size(); i += 4)
            assert(pixels[i] == (count == 1 ? 0 : 64) && !pixels[i+1] && !pixels[i+2] && pixels[i+3] == 255);
    }
    gpu_word(ps, 0);
}

void point(latte::Processor &cp) {
    draw(cp, false);
    st32(positions, 0); st32(positions + 4, 0);
    gpu_word(ps + 4, (0x28u << 23) | (1u << 21) | 4 | (5 << 3) | (4 << 6) | (5 << 9));
    submit(cp, {0x8958/4, 1, 0x28A00/4, (48 << 16) | 32, 0xC0012D00, 1, 2});
    auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels.size() == 32*32*4);
    for (unsigned y = 0; y < 32; ++y)
        for (unsigned x = 0; x < 32; ++x) {
            bool inside = x >= 13 && x < 19 && y >= 14 && y < 18;
            assert(pixels[4*(y*32+x)+1] == (inside ? 255 : 0));
        }
    // POS1.x exports one pixel. The point limits raise it to four, then two.
    for (unsigned size : {4u, 2u, 0u}) {
        st32(positions, std::bit_cast<uint32_t>(-1.f));
        st32(positions+4, std::bit_cast<uint32_t>(-1.f));
        draw(cp, false);
        st32(positions, 0); st32(positions + 4, 0);
        gpu_word(ps + 4, (0x28u << 23) | (1u << 21) | 4 | (5 << 3) | (4 << 6) | (5 << 9));
        gpu_word(vs + 12, (0x27u << 23) | 1 << 3 | 4 << 6 | 5 << 9);
        gpu_word(vs + 16, 61 | 1 << 13 | 1 << 15);
        gpu_word(vs + 20, (0x28u << 23) | (1u << 21) | 5);
        submit(cp, {0x8958/4, 1, 0x2885C/4, 3, 0x2881C/4, (1u << 16) | (size ? 1u << 21 : 0),
                    0x28A04/4, (64 << 16) | (size * 8), 0xC0012D00, 1, 2});
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 32*32*4);
        for (unsigned y = 0; y < 32; ++y)
            for (unsigned x = 0; x < 32; ++x) {
                bool inside = x >= 16-size/2 && x < 16+size/2 && y >= 16-size/2 && y < 16+size/2;
                assert(pixels[4*(y*32+x)+1] == (inside ? 255 : 0));
            }
        gpu_word(vs + 12, (0x28u << 23) | (1u << 21) | 1 << 3 | 4 << 6 | 5 << 9);
    }
    submit(cp, {0x2881C/4, 0});
    st32(positions, std::bit_cast<uint32_t>(-1.f));
    st32(positions+4, std::bit_cast<uint32_t>(-1.f));
    draw(cp, false);
}

void mesh_overwrite(latte::Processor &cp) {
    constexpr uint32_t mesh = 0x9000, r = 0x38000 + 320*28;
    // Promote an unchanged stream over three frames, then overwrite it at the same address.
    for (unsigned i = 0; i < 22; ++i) memcpy(ram + mesh + 24*i, ram + positions, 24);
    for (unsigned i = 0; i < 3; ++i)
        submit(cp, {r/4, mesh, (r+4)/4, 22*24-1, 0xC0012D00, 66, 2});
    for (unsigned i = 0; i < 66; ++i) st32(mesh + 8*i, std::bit_cast<uint32_t>(3.f));
    gpu_word(ps + 4, (0x28u << 23) | (1u << 21) | 4 | (5 << 3) | (4 << 6) | (5 << 9));
    submit(cp, {0xC0012D00, 66, 2});
    auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels.size() == 32*32*4);
    for (size_t i = 0; i < pixels.size(); i += 4) assert(pixels[i] == 255 && !pixels[i+1]);
    draw(cp, false);
}

void shader_constants(latte::Processor &cp) {
    auto instruction = [&](unsigned i, uint32_t lo, uint32_t hi) {
        gpu_word(ps + 8*i, lo); gpu_word(ps + 8*i+4, hi);
    };
    constexpr uint32_t eop = (0x28u << 23) | (1u << 21) | (5 << 9) | (4 << 6);
    auto pixel = [&] {
        return gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    };
    instruction(0, 2, (8u << 26) | (3 << 18));
    instruction(1, 0, eop | (1 << 3));
    instruction(2, 256, 0x18 << 7);
    instruction(3, (1u << 31) | (1 << 10) | 256, (0x18 << 7) | (1 << 29));
    instruction(4, (1 << 9) | 257, (0x19 << 7) | (1 << 4));
    instruction(5, (1u << 31) | (1 << 26) | (1 << 9) | 257, (0x19 << 7) | (1 << 4) | (1 << 29));
    submit(cp, {0x28844/4, 6, 0x30000/4, 1, 0x30004/4, 2, 0x30020/4, 0x3e800000,
                0x30030/4, 0x3f400000, 0xC0012D00, 3, 2});
    auto p = pixel();
    assert(p.size() == 32*32*4 && p[0] == 64 && p[1] == 191);

    // Constant cache line 1 starts at byte 256. A short binding reads zero.
    gpu_word(0x7100, 0x3f800000);
    instruction(0, (1u << 30) | 2, (8u << 26) | 4);
    instruction(1, 0, eop | (4 << 3));
    instruction(2, (1u << 31) | 128, (0x19 << 7) | (1 << 4));
    for (unsigned pages : {1u, 2u}) {
        submit(cp, {0x28844/4, 3, 0x28940/4, 0x70, 0x28140/4, pages, 0xC0012D00, 3, 2});
        p = pixel();
        assert(p[0] == (pages == 2 ? 255 : 0) && !p[1]);
    }
    // VTX_FETCH uses the buffer resource address and byte bound independently
    // of the ALU constant cache. Address register R0.x starts at zero.
    constexpr unsigned resource = 0x38000 + 28*132;
    instruction(0,2,1u << 23);
    instruction(1,1 << 15,eop | (1 << 3));
    instruction(2,(132 << 8) | (2 << 5),1 | (0x688 << 9) | (0x23 << 22));
    instruction(3,16,0);
    gpu_word(0x7310,std::bit_cast<uint32_t>(0.25f));
    gpu_word(0x7314,std::bit_cast<uint32_t>(0.75f));
    for (unsigned size : {16u, 20u, 32u}) {
        submit(cp,{0x28844/4,4, resource/4,0x7300, (resource+4)/4,size-1,
                   (resource+8)/4,0x06201000, (resource+12)/4,1, (resource+24)/4,3u << 30,
                   0xC0012D00,3,2});
        p = pixel();
        assert(p[0] == (size >= 20 ? 64 : 0) && p[1] == (size == 32 ? 191 : 0) && p[3] == 255);
    }
    // A DX10 loop exits after two additions when its ALU_BREAK masks the pixel.
    instruction(0, 4, 6u << 23);
    instruction(1, 5, 8u << 26);
    instruction(2, 6, 14u << 26);
    instruction(3, 1, 5u << 23);
    instruction(4, 0, eop | (4 << 3));
    instruction(5, (1u << 31) | (258 << 13), 1 << 4);
    instruction(6, (1u << 31) | 252, (0x21 << 7) | 4);
    submit(cp, {0x28844/4, 7, 0xC0012D00, 3, 2});
    p = pixel();
    assert(p[0] == 128 && !p[1]);
    gpu_word(ps, 0);
}

void instanced(latte::Processor &cp) {
    constexpr uint32_t rgba = 0x688, colors = 0x5000, last = 257;
    for (unsigned i = 0; i <= last; ++i) {
        ram[colors + 4*i] = 255;
        ram[colors + 4*i + 3] = 255;
    }
    memcpy(ram + 0x4010, ram + positions, 24);
    gpu_word(fs + 4, (2u << 23) | (1u << 21) | (1 << 10));
    gpu_word(fs + 36, 1 | (rgba << 9) | (0x1A << 22));
    gpu_word(vs + 12, (0x27u << 23) | 1 << 3 | 4 << 6 | 5 << 9);
    gpu_word(vs + 16, (2 << 13) | (2 << 15));
    gpu_word(vs + 20, (0x28u << 23) | (1u << 21) | rgba);
    gpu_word(ps + 4, (0x28u << 23) | (1u << 21) | rgba);
    std::vector<uint32_t> commands;
    auto reg = [&](uint32_t a, uint32_t value) { commands.insert(commands.end(), {a/4, value}); };
    reg(0x28898, 6); reg(0x2885C, 3); reg(0x28844, 1); reg(0x286CC, 1);
    for (unsigned i = 0; i < 32; ++i) reg(0x28380 + i*4, i < 2 ? i : 0xFF);
    uint32_t r = 0x38000 + 321*28;
    reg(r, colors); reg(r+4, 4*(last+1)-1); reg(r+8, 4 << 8); reg(r+24, 3u << 30);
    r -= 28;
    reg(r, 0x4000); reg(r+4, 39); reg(0x3CFF0, 2);
    reg(0x28AA0, 2); reg(0x28AA4, 3);
    for (unsigned selector : {3, 1, 2}) {
        uint32_t rate = selector == 3 ? 1 : selector + 1;
        uint32_t start = selector == 3 ? 0 : 5;
        uint8_t expected[4] = {0, uint8_t(selector == 1 ? 0 : 255), uint8_t(selector == 2 ? 0 : 255), 255};
        memcpy(ram + colors + 4*(last/rate + start), expected, 4);
        gpu_word(fs + 32, (1 << 5) | (161 << 8) | (selector << 24));
        reg(0x3CFF4, start);
        commands.insert(commands.end(), {0xC0002F00, last+1, 0xC0012D00, 3, 2, 0xC0002F00, 1});
        submit(cp, commands);
        commands.clear();
        auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 32*32*4);
        for (unsigned i = 0; i < pixels.size(); i += 4) assert(!memcmp(pixels.data() + i, expected, 4));
    }
    reg(0x3CFF0, 0); reg(0x3CFF4, 0);
    submit(cp, commands);
    for (unsigned fmt : {0x2Cu, 0x2Du, 0x2Eu}) {
        unsigned width = fmt == 0x2C ? 3 : 6;
        memset(ram + colors, 0, width);
        if (fmt == 0x2C) ram[colors+1] = 255;
        else st16(colors+2, fmt == 0x2D ? 0xffff : 0x3c00);
        gpu_word(fs + 32, (1 << 5) | (161 << 8) | (3 << 24));
        gpu_word(fs + 36, 1 | (rgba << 9) | (fmt << 22));
        gpu_word(fs + 40, fmt == 0x2C ? 0 : 1u << 16);
        submit(cp, {0x3CFF0/4, 2, (r+28+4)/4, width-1, (r+28+8)/4, width << 8, 0xC0012D00, 3, 2});
        auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels.size() == 32*32*4);
        for (size_t i = 0; i < pixels.size(); i += 4)
            assert(!pixels[i] && pixels[i+1] == 255 && !pixels[i+2] && pixels[i+3] == 255);
    }
    submit(cp, {0x3CFF0/4, 0});
    const uint8_t per_vertex[] = {255,0,0,255, 0,255,0,255, 0,0,255,255};
    memcpy(ram + colors, per_vertex, sizeof per_vertex);
    gpu_word(fs + 32, 161 << 8);
    gpu_word(fs + 40, 0);
    gpu_word(fs + 36, 1 | (rgba << 9) | (0x1A << 22));
    for (bool last_vertex : {false, true}) {
        submit(cp, {r/4, positions, (r+4)/4, 23, (r+32)/4, 11, (r+36)/4, 4 << 8,
                    0x28644/4, 1 << 10, 0x28814/4, uint32_t(last_vertex) << 19, 0xC0012D00, 3, 2});
        auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        for (size_t i = 0; i < pixels.size(); i += 4)
            assert(pixels[i] == (last_vertex ? 0 : 255) && !pixels[i+1] && pixels[i+2] == (last_vertex ? 255 : 0));
    }
    submit(cp, {0x28644/4, 0, 0x28814/4, 0});
}

// Sample (0,0) of each mip using the rectangle test's textured shader.
void swizzled_mips(latte::Processor &cp) {
    constexpr uint32_t image = 0xA000, swizzle = 0x300;
    for (unsigned level1_macro : {0u, 1u}) {
        unsigned width = 128 << level1_macro, height = width / 2;
        unsigned mips = level1_macro ? 0x1E000 : 0x1B500;
        unsigned word3 = (level1_macro ? mips ^ swizzle : mips) >> 8;
        gx2::Surface surface{};
        surface.dim = surface.depth = 1;
        surface.tile_mode = 4; surface.format = 0x31; surface.swizzle = swizzle;
        surface.width = width; surface.height = height; surface.mip_levels = 2 + level1_macro;
        gx2::calc_surface(surface);
        assert((surface.swizzle >> 16) == 1 + level1_macro);
        assert(surface.mip_offsets[0] == (level1_macro ? 0x4000u : 0x1000u));
        assert(surface.mipmap_size == (level1_macro ? 0x1700u : 0x400u));
        if (level1_macro) assert(surface.mip_offsets[1] == 0x1300);
        // BC1 endpoint 0 supplies solid red, green and blue respectively.
        gpu_word(image + swizzle, 0xF800);
        gpu_word(mips + (level1_macro ? swizzle : 0), 0x07E0);
        if (level1_macro) gpu_word(mips + 0x1300, 0x001F);
        submit(cp, {0x38000/4,1 | (4 << 3) | ((width/8-1) << 8) | ((width-1) << 19),
                    0x38004/4,(0x31u << 26) | (height-1), 0x38008/4,(image ^ swizzle) >> 8,
                    0x3800C/4,word3, 0x38014/4,1 + level1_macro, 0x3C000/4,1 << 17,
                    0x31040/4,0, 0x31044/4,0, 0x31050/4,0, 0x31054/4,0, 0x31060/4,0, 0x31064/4,0});
        for (unsigned level = 0; level <= 1 + level1_macro; ++level) {
            unsigned lod = 64 * level;
            submit(cp, {0x3C004/4,lod | (lod << 10), 0xC0012D00,4,2});
            auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
            const uint8_t *p = &pixels[4*(16*32+16)];
            for (unsigned c = 0; c < 3; ++c) assert(p[c] == (c == level ? 255 : 0));
        }
    }
    submit(cp, {0x3C000/4,0, 0x3C004/4,0});
}

void rectangle(latte::Processor &cp) {
    auto background = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(background.size() == 32*32*4);
    // Use vertex IDs to read consecutive position and UV constants. Vertex 3
    // has deliberately wrong values: hardware completes the first three.
    constexpr uint32_t xyuv = 0x688, rgba = 0x688;
    auto instruction = [&](uint32_t address, uint32_t lo, uint32_t hi) {
        gpu_word(address, lo); gpu_word(address + 4, hi);
    };
    instruction(vs, 3, (8u << 26) | (8u << 18));
    instruction(vs + 8, 60 | 1 << 13, (0x27u << 23) | rgba);
    instruction(vs + 16, (2 << 13) | (1 << 15), (0x28u << 23) | (1 << 21) | xyuv);
    instruction(vs + 24, 1u << 31, 0x18 << 7); // MOVA_INT R0.x
    for (unsigned i = 0; i < 8; ++i) {
        uint32_t channel = i & 3;
        uint32_t src = (i < 4 ? 256 : 260) | (1 << 9) | (channel << 10);
        instruction(vs + 32 + 8*i, src | (channel == 3 ? 1u << 31 : 0),
                    (0x19 << 7) | (1 << 4) | ((i / 4) << 21) | (channel << 29));
    }
    instruction(ps, 2, 1u << 23);
    instruction(ps + 8, 0, (0x28u << 23) | (1 << 21) | rgba);
    instruction(ps + 16, 0x10, (rgba << 9) | (0xFu << 28));
    instruction(ps + 24, xyuv << 20, 0);
    constexpr uint32_t tex = 0x6000;
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++) {
            unsigned pixel = tex + 4*(y*8 + x);
            ram[pixel] = x * 31;
            ram[pixel+1] = y * 29;
            ram[pixel+2] = 77;
            ram[pixel+3] = 255;
        }
    std::vector<uint32_t> commands;
    auto reg = [&](uint32_t a, uint32_t value) { commands.insert(commands.end(), {a/4, value}); };
    reg(0x28894, 0); reg(0x2885C, 12); reg(0x28844, 4);
    reg(0x28C04, 0);
    reg(0x286CC, 1); reg(0x28818, 0x300); reg(0x28810, 0x90000);
    reg(0x38000, 1 | (7 << 19)); reg(0x38004, (0x1Au << 26) | 7);
    reg(0x38008, tex >> 8); reg(0x3800C, tex >> 8);
    reg(0x38010, rgba << 16); reg(0x38014, 1); reg(0x38018, 2u << 30);
    float constants[][4] = {{4,6,0,1},{28,6,0,1},{28,22,0,1},{0,0,0,1},
                            {0,0,0,0},{1,0,0,0},{1,1,0,0},{1,0,0,0}};
    for (unsigned i = 0; i < 8; i++)
        for (unsigned k = 0; k < 4; k++)
            reg(0x31000 + 16*i + 4*k, std::bit_cast<uint32_t>(constants[i][k]));
    reg(0x8958, 0x11);
    commands.insert(commands.end(), {0xC0012D00, 4, 2});
    submit(cp, commands);
    auto pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    gx2::Surface saved{};
    saved.dim = saved.depth = saved.mip_levels = 1;
    saved.width = saved.height = saved.pitch = 32;
    saved.tile_mode = 2; saved.format = 0x1A; saved.image = target;
    saved.image_size = gx2::surface_level_info(saved, 0).size;
    gx2::renderer().store_surface(saved);
    uint32_t w, h;
    assert(gx2::read_level(saved, 0, 0, w, h) == pixels && w == 32 && h == 32);
    for (unsigned y = 0; y < 32; ++y)
        for (unsigned x = 0; x < 32; ++x) {
            const uint8_t *pixel = &pixels[4*(y*32+x)];
            bool inside = x >= 4 && x < 28 && y >= 6 && y < 22;
            if (inside) {
                assert(pixel[0] == (x-4)/3*31 && pixel[1] == (y-6)/2*29);
                assert(pixel[2] == 77 && pixel[3] == 255);
            } else {
                assert(!memcmp(pixel, &background[4*(y*32+x)], 4));
            }
        }

    // A 16x16 browser icon has 32 RGBA8 texels per row in its linear descriptor.
    constexpr uint32_t icon = 0x9000;
    memset(ram + icon, 0, 32*16*4);
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 16; ++x) {
            ram[icon + 4*(32*y+x)] = 9*y+x;
            ram[icon + 4*(32*y+x) + 3] = 255;
        }
    submit(cp, {0x38000/4,0x00780309,0x38004/4,0x6800000F,0x38008/4,icon >> 8,
                0x3800C/4,icon >> 8,0x38010/4,0x06888000,0x38014/4,0,0xC0012D00,4,2});
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    for (unsigned y = 0; y < 16; ++y)
        assert(pixels[4*((6+y)*32+16)] == 9*y+8);
    submit(cp, {0x38000/4,1 | (7 << 19),0x3800C/4,tex >> 8});

    // The same positive byte maps to different normalized values in R8 and R8_SNORM.
    memset(ram + 0x7400, 0x40, 64);
    for (unsigned sign : {0, 1}) {
        submit(cp, {0x38004/4,(1u << 26) | 7, 0x38008/4,0x74, 0x38010/4,(rgba << 16) | sign,
                    0xC0012D00,4,2});
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        unsigned red = pixels[4*(16*32+16)];
        assert(sign ? (red == 128 || red == 129) : red == 64);
    }
    for (unsigned fmt = 0x31; fmt <= 0x35; fmt++) {
        unsigned address = 0x7800 + (fmt-0x31)*0x100;
        unsigned stride = fmt == 0x31 || fmt == 0x34 ? 8 : 16;
        for (unsigned i = 0; i < 4; i++) {
            auto *p = ram + address + i*stride;
            memset(p, 0, stride);
            if (fmt <= 0x33) {
                if (fmt == 0x32) memset(p, 255, 8);
                if (fmt == 0x33) p[0] = 255;
                p[(fmt == 0x31 ? 0 : 8)+1] = 0x80; // RGB565 endpoint, red 16/31.
            } else {
                p[0] = 64;
                if (fmt == 0x35) p[8] = 127;
            }
        }
        for (bool variant : {false,true}) {
            unsigned flags = variant ? (fmt <= 0x33 ? 1 << 11 : fmt == 0x35 ? 5 : 1) : 0;
            submit(cp, {0x38004/4,(fmt << 26) | 7, 0x38008/4,address >> 8, 0x38014/4,0,
                        0x38010/4,(rgba << 16) | flags, 0xC0012D00,4,2});
            pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
            auto *p = pixels.data() + 4*(16*32+16);
            int red = fmt <= 0x33 ? (variant ? 59 : 132) : (variant ? 129 : 64);
            // BC4 and BC5 fill the lanes they lack from channel k mod n.
            assert(std::abs(int(p[0])-red) <= 1);
            if (fmt == 0x34) assert(p[1] == p[0] && p[2] == p[0] && p[3] == p[0]);
            else if (fmt == 0x35) assert(p[1] == (variant ? 255 : 127) && p[2] == p[0] && p[3] == p[1]);
            else assert(!p[1] && !p[2] && p[3] == 255);
        }
    }
    // The compression pass writes one integer pixel per BC block into a 32x16 allocation.
    // Sampling its 96x48 image must read the top-left 24x12 blocks, skipping the row padding.
    constexpr unsigned blocks = 0x14000, block_shader = 0x1500;
    instruction(block_shader, 2, (8u << 26) | (1 << 18));
    instruction(block_shader + 8, 0, (0x28u << 23) | (1 << 21) | (4 << 3) | (2 << 6) | (4 << 9));
    instruction(block_shader + 16, 256, (0x19 << 7) | (1 << 4));
    instruction(block_shader + 24, (1u << 31) | 256 | (2 << 10), (0x19 << 7) | (1 << 4) | (2 << 29));
    unsigned saved_info = cp.read(0x280A0), saved_size = cp.read(0x28060);
    for (bool bc3 : {false, true}) {
        unsigned cb_format = bc3 ? 0x22 : 0x1F, bc_format = bc3 ? 0x33 : 0x31;
        submit(cp, {0x28040/4,blocks >> 8, 0x28060/4,(7 << 10) | 3,
                    0x280A0/4,(4 << 12) | (4 << 8) | (cb_format << 2), 0x28840/4,block_shader >> 8,
                    0x30000/4,bc3 ? 255u : 0xf800u, 0x30008/4,bc3 ? 0xf800u : 0u,
                    0xC0012D00,4,2, 0x28240/4,9 << 16,
                    0x30000/4,bc3 ? 255u : 0x07e0u, 0x30008/4,bc3 ? 0x07e0u : 0u,
                    0xC0012D00,4,2, 0x28240/4,0});
        submit(cp, {0x28040/4,target >> 8, 0x28060/4,saved_size, 0x280A0/4,saved_info,
                    0x28840/4,ps >> 8, 0x38000/4,1 | (4 << 3) | (15 << 8) | (95 << 19),
                    0x38004/4,(bc_format << 26) | 47, 0x38008/4,blocks >> 8, 0x38010/4,rgba << 16,
                    0xC0012D00,4,2});
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        auto *red = &pixels[4*(16*32+16)], *green = &pixels[4*(20*32+16)];
        assert(red[0] == 255 && !red[1] && !red[2] && red[3] == 255);
        assert(!green[0] && green[1] == 255 && !green[2] && green[3] == 255);
    }
    swizzled_mips(cp);
    // The first and last 2 KiB share pages with memory outside this image.
    constexpr uint32_t atlas = 0x20800;
    submit(cp, {0x38000/4,1 | (7 << 8) | (63 << 19), 0x38004/4,(0x1Au << 26) | 63,
                0x38008/4,atlas >> 8, 0x38010/4,rgba << 16, 0x38014/4,0, 0xC0012D00,3,2});
    for (unsigned row : {0, 32, 63}) {
        ram[atlas + 4 * 64 * row] = 140 + row;
        commands.clear();
        for (unsigned i = 4; i < 7; ++i) {
            reg(0x31000 + i*16, std::bit_cast<uint32_t>(0.5f / 64));
            reg(0x31004 + i*16, std::bit_cast<uint32_t>((row + 0.5f) / 64));
        }
        commands.insert(commands.end(), {0xC0034300, 1u << 23, 64, atlas >> 8, 0, 0xC0012D00,3,2});
        submit(cp, commands);
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels[4*(16*32+16)] == 140 + row);
    }
    submit(cp, {0x38000/4,1 | (7 << 19), 0x38004/4,(0x1Au << 26) | 7, 0x38008/4,tex >> 8,
                0x38010/4,rgba << 16, 0x38014/4,1});
    // Resource 0 samples with sampler 1 and a (+1,-1) texel offset.
    commands.clear();
    gpu_word(ps + 24, (xyuv << 20) | (1 << 15) | (30 << 5) | 2);
    reg(0x3C000, 2);
    for (unsigned i = 4; i < 7; ++i) {
        reg(0x31000 + i*16, std::bit_cast<uint32_t>(1.25f));
        reg(0x31004 + i*16, std::bit_cast<uint32_t>(0.25f));
    }
    commands.insert(commands.end(), {0xC0012D00, 3, 2});
    submit(cp, commands);
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels[4*(16*32+16)] == 93 && pixels[4*(16*32+16)+1] == 29);
    // These two images share a host page. Caching the second one must preserve
    // the first one's dirty state until its SURFACE_SYNC and next sample.
    memcpy(ram + tex + 256, ram + tex, 256);
    ram[tex + 4*(8+3) + 2] = 129;
    submit(cp, {0x38008/4, (tex+256) >> 8, 0x3800C/4, (tex+256) >> 8, 0xC0012D00, 3, 2});
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels[4*(16*32+16)+2] == 77);
    submit(cp, {0xC0034300, 1u << 23, 1, tex >> 8, 0, 0x38008/4, tex >> 8,
                0x3800C/4, tex >> 8, 0xC0012D00, 3, 2});
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels[4*(16*32+16)+2] == 129);
    // The CPU plots into linear glyph atlases without sending another SURFACE_SYNC.
    ram[tex + 4*(8+3) + 2] = 201;
    submit(cp, {0xC0012D00, 3, 2});
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels[4*(16*32+16)+2] == 201);
    // Repeated writes switch the atlas to hashing. A change on the bind that
    // rearms page tracking must be uploaded, as must the first write after it.
    for (unsigned i = 0; i < 6; ++i) {
        ram[tex + 4*(8+3) + 2] = 100 + i;
        submit(cp, {0xC0012D00, 3, 2});
    }
    for (unsigned i = 0; i < 31; ++i) submit(cp, {0x28238/4, 0xF});
    for (uint8_t blue : {212, 213}) {
        ram[tex + 4*(8+3) + 2] = blue;
        submit(cp, {0xC0012D00, 3, 2});
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels[4*(16*32+16)+2] == blue);
    }
    ram[tex + 4*(8+3) + 2] = 77;
    submit(cp, {0xC0034300, 1u << 23, 1, tex >> 8, 0});
    gpu_word(ps + 24, (xyuv << 20) | (1 << 15));

    for (bool linear : {false, true}) {
        commands.clear();
        reg(0x3C00C, 6 | (3 << 22) | (linear ? (1 << 9) | (1 << 12) : 0));
        reg(0xA418, std::bit_cast<uint32_t>(1.f)); // sampler 1 border blue
        reg(0xA41C, std::bit_cast<uint32_t>(1.f));
        for (unsigned i = 4; i < 7; ++i) reg(0x31000 + i*16, std::bit_cast<uint32_t>(linear ? 1.f : 1.25f));
        commands.insert(commands.end(), {0xC0012D00, 3, 2});
        submit(cp, commands);
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        auto *p = pixels.data() + 4*(16*32+16);
        // 217/2 is exactly halfway between two UNORM8 values. The Vulkan
        // implementations choose different legal directions for this tie.
        assert((linear ? p[0] == 108 || p[0] == 109 : p[0] == 0) &&
               p[2] == (linear ? 166 : 255) && p[3] == 255);
    }
    // At the right edge, the border supplies half of each level. Blend the
    // remaining blue texel (77 at level 0, 205 at level 1) with LOD 0.5.
    memset(ram + 0x7400, 205, 256);
    commands.clear();
    reg(0x3800C, 0x74);
    reg(0x3C00C, 6 | (3 << 22) | (1 << 9) | (1 << 12) | (2 << 17));
    reg(0x3C010, 64 << 10);
    for (unsigned i = 4; i < 7; ++i) reg(0x3100C + 16*i, std::bit_cast<uint32_t>(0.5f));
    instruction(ps + 16, 0x11, (rgba << 9) | (0xFu << 28));
    commands.insert(commands.end(), {0xC0012D00, 3, 2});
    submit(cp, commands);
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels[4*(16*32+16)+2] == 198);
    commands.clear();
    reg(0x3800C, tex >> 8);
    reg(0x3C00C, 0);
    reg(0x28844, 9);
    // Set both gradients to zero, then sample mip 0 at UV (1, 1/4).
    instruction(ps, 3, (1u << 23) | (2 << 10));
    instruction(ps + 24, 11, 0);
    instruction(ps + 32, 0x924u << 20, 0);
    instruction(ps + 40, 12, 0);
    instruction(ps + 48, 0x924u << 20, 0);
    instruction(ps + 56, 0x14, (rgba << 9) | (0xFu << 28));
    instruction(ps + 64, (xyuv << 20) | (1 << 15), 0);
    commands.insert(commands.end(), {0xC0012D00, 3, 2});
    submit(cp, commands);
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    assert(pixels[4*(16*32+16)] == 0 && pixels[4*(16*32+16)+1] == 58);
    instruction(ps + 16, 0x10, (rgba << 9) | (0xFu << 28));
    instruction(ps + 24, (xyuv << 20) | (1 << 15), 0);

    // Simultaneously bind two slices of one image. Reallocating its SDL
    // texture while binding slot 1 used to leave slot 0 pointing to freed storage.
    commands.clear();
    constexpr uint32_t layered = 0x18000;
    for (unsigned slot = 0; slot < 2; slot++) {
        reg(0x28040 + 4*slot, layered >> 8);
        reg(0x28060 + 4*slot, (15 << 10) | 3);
        reg(0x28080 + 4*slot, slot | (slot << 13));
        reg(0x280A0 + 4*slot, 0x1A << 2);
    }
    reg(0x28238, 0xFF);
    instruction(ps, 0, (0x27u << 23) | 5 | (4 << 3) | (4 << 6) | (5 << 9));
    instruction(ps + 8, 1, (0x28u << 23) | (1u << 21) | 4 | (5 << 3) | (4 << 6) | (5 << 9));
    commands.insert(commands.end(), {0xC0012D00, 3, 2});
    submit(cp, commands);

    commands.clear();
    reg(0x28040, target >> 8); reg(0x28044, 0); reg(0x28238, 15);
    reg(0x38000, 5 | (3 << 8) | (31 << 19)); reg(0x38004, (0x1Au << 26) | (1 << 13) | 31);
    reg(0x38008, layered >> 8); reg(0x3800C, layered >> 8); reg(0x38014, 1 << 17);
    // All pixels sample the middle of layer 1.
    instruction(ps, 2, 1u << 23);
    instruction(ps + 8, 0, (0x28u << 23) | (1u << 21) | rgba);
    for (unsigned i = 4; i < 7; i++) {
        reg(0x31000 + 16*i, std::bit_cast<uint32_t>(0.5f));
        reg(0x31004 + 16*i, std::bit_cast<uint32_t>(0.5f));
        reg(0x31008 + 16*i, std::bit_cast<uint32_t>(0.75f));
    }
    commands.insert(commands.end(), {0xC0012D00, 3, 2});
    submit(cp, commands);
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    const uint8_t *middle = &pixels[4*(16*32+16)];
    assert(middle[0] == 0 && middle[1] == 255 && middle[2] == 0 && middle[3] == 255);
    commands.clear();
    reg(0x38000, 2 | (3 << 8) | (31 << 19));
    for (unsigned i = 4; i < 7; i++) reg(0x31008 + 16*i, std::bit_cast<uint32_t>(0.25f));
    commands.insert(commands.end(), {0xC0012D00, 3, 2});
    submit(cp, commands);
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    middle = &pixels[4*(16*32+16)];
    assert(middle[0] == 255 && middle[1] == 0 && middle[2] == 0 && middle[3] == 255);

    // The box resolve writes CB1 even though CB_TARGET_MASK enables only CB0.
    constexpr uint32_t msaa = 0x1C000;
    commands.clear();
    reg(0x28040, msaa >> 8); reg(0x280A0, (0x1A << 2) | (2 << 18)); reg(0x28C04, 1);
    for (unsigned i = 0; i < 4; ++i) {
        reg(0x31000 + i*16, std::bit_cast<uint32_t>(i == 1 || i == 2 ? 32.f : 0.f));
        reg(0x31004 + i*16, std::bit_cast<uint32_t>(i >= 2 ? 32.f : 0.f));
    }
    commands.insert(commands.end(), {0xC0012D00, 4, 2});
    submit(cp, commands);
    commands.clear();
    reg(0x28044, target >> 8); reg(0x28084, 0); reg(0x28808, 0x00CC0070);
    commands.insert(commands.end(), {0xC0012D00, 4, 2});
    submit(cp, commands);
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    for (unsigned i = 0; i < pixels.size(); i += 4)
        assert(pixels[i] == 255 && pixels[i+1] == 0 && pixels[i+2] == 0 && pixels[i+3] == 255);

    commands.clear();
    reg(0x28040, target >> 8); reg(0x28044, 0); reg(0x280A0, 0x1A << 2);
    reg(0x28808, 0x00CC0000); reg(0x28C04, 0);
    reg(0x38000, 6 | (3 << 8) | (31 << 19)); reg(0x38004, (0x1Au << 26) | 31);
    reg(0x38008, msaa >> 8); reg(0x3800C, msaa >> 8); reg(0x38010, (2 | (1 << 3) | (3 << 9)) << 16);
    reg(0x38014, 1);
    commands.insert(commands.end(), {0xC0012D00, 4, 2});
    submit(cp, commands);
    pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
    for (unsigned i = 0; i < pixels.size(); i += 4)
        assert(pixels[i] == 0 && pixels[i+1] == 0 && pixels[i+2] == 255 && pixels[i+3] == 255);

    for (bool raw : {true, false}) {
        commands.clear();
        reg(0x28000, (15 << 10) | 3); reg(0x2800C, target >> 8); reg(0x28010, 6);
        reg(0x280A0, 0); reg(0x28800, 0x76); reg(0x28808, 0x00CC0010);
        reg(0x28D10, raw ? 1 << 16 : 0); reg(0x282D4, std::bit_cast<uint32_t>(1.f));
        constexpr uint32_t packed = 0xEF753213;
        for (unsigned i = 0; i < 4; ++i) {
            reg(0x31000 + i*16, std::bit_cast<uint32_t>(i == 1 || i == 2 ? 32.f : 0.f));
            reg(0x31004 + i*16, std::bit_cast<uint32_t>(i >= 2 ? 32.f : 0.f));
            reg(0x31008 + i*16, packed);
        }
        commands.insert(commands.end(), {0xC0012D00, 4, 2});
        submit(cp, commands);
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        for (unsigned i = 0; i < pixels.size(); i++) {
            uint8_t expected = raw ? packed >> (8 * (i % 4)) : 0;
            assert(pixels[i] == expected && ram[target+i] == expected);
        }
    }
    // Partial normal-range depth clear updates only its sub-rectangle and logs no unsupported feature.
    {
        auto depth = fixture_surface(target,0x0e);
        depth.use = 4;
        gx2::renderer().clear_depth_words(depth,std::bit_cast<uint32_t>(0.25f));
        commands.clear();
        reg(0x28000,(15 << 10) | 3); reg(0x2800C,target >> 8); reg(0x28010,6);
        reg(0x280A0,0); reg(0x28800,0x76); reg(0x28808,0x00CC0010);
        reg(0x28D10,0); reg(0x282D0,0); reg(0x282D4,std::bit_cast<uint32_t>(1.f));
        for (unsigned i = 0; i < 4; ++i) {
            reg(0x31000 + i*16,std::bit_cast<uint32_t>(i == 1 || i == 2 ? 16.f : 0.f));
            reg(0x31004 + i*16,std::bit_cast<uint32_t>(i >= 2 ? 16.f : 0.f));
            reg(0x31008 + i*16,std::bit_cast<uint32_t>(0.75f));
        }
        commands.insert(commands.end(),{0xC0012D00,4,2});
        submit(cp,commands,false);
        gx2::renderer().store_surface(depth);
        uint32_t inside, outside;
        memcpy(&inside,ram + target + (4*32 + 4)*4,4);
        memcpy(&outside,ram + target + (24*32 + 24)*4,4);
        assert(inside == std::bit_cast<uint32_t>(0.75f) && outside == std::bit_cast<uint32_t>(0.25f));
        assert(!latte::feature_stats().features.contains({"partial depth clear",6u}));
        commands.clear();
        for (unsigned i = 0; i < 4; ++i) {
            reg(0x31000 + i*16,std::bit_cast<uint32_t>(i == 1 || i == 2 ? 32.f : 0.f));
            reg(0x31004 + i*16,std::bit_cast<uint32_t>(i >= 2 ? 32.f : 0.f));
        }
        submit(cp,commands,false);
    }

    // Clear depth and stencil from the DB registers, then test both values.
    commands.clear();
    reg(0x28000, (15 << 10) | 3); reg(0x2800C, 0x14000 >> 8); reg(0x28010, 3);
    reg(0x28238, 0); reg(0x28808, 0x00CC0010);
    reg(0x2802C, std::bit_cast<uint32_t>(0.75f)); reg(0x28028, 0x51);
    reg(0x28D0C, 3); reg(0x28800, 0x77);
    for (unsigned i = 0; i < 4; ++i) reg(0x31008 + 16*i, 0);
    commands.insert(commands.end(), {0xC0012D00, 4, 2});
    submit(cp, commands);
    // Copy both aspects, then stencil alone with a different destination depth word.
    for (uint32_t packed : {0x11u, 0x12u, 0x1Cu}) {
        uint32_t bytes = packed == 0x1C ? 8 : 4;
        uint32_t source_info = packed == 0x11 ? 3 : packed == 0x12 ? 5 : 7;
        uint32_t copy = 0x8000;
        submit(cp, {0x28010/4,source_info, 0x28D0C/4,3, 0xC0012D00,4,2});
        for (uint32_t mode : {12, 8, 4}) {
            memset(ram + copy, 0xA6, 32*32*bytes);
            submit(cp, {0x28040/4,copy >> 8, 0x280A0/4,packed << 2, 0x28D0C/4,mode, 0xC0012D00,4,2});
            auto *p = ram + copy + (16*32 + 16)*bytes;
            uint32_t word;
            memcpy(&word, p, 4);
            if (bytes == 4) {
                uint32_t expected = packed == 0x12 ? 0xE80000 : 0xBFFFFF;
                assert((word & 0xFFFFFF) == ((mode & 4) ? expected : 0xA6A6A6u));
                assert(p[3] == ((mode & 8) ? 0x51 : 0xA6));
            } else {
                assert(word == ((mode & 4) ? std::bit_cast<uint32_t>(0.75f) : 0xA6A6A6A6));
                assert(p[4] == ((mode & 8) ? 0x51 : 0xA6));
                assert(p[5] == 0xA6 && p[6] == 0xA6 && p[7] == 0xA6);
            }
        }
        submit(cp, {0x28040/4,target >> 8, 0x280A0/4,0, 0x28D0C/4,0});
    }
    submit(cp, {0x28010/4,3});
    for (uint32_t z : {0u, 1u, 0xFFFFFu, 0x100000u, 0xD00000u, 0xE80000u, 0xF00000u})
        assert(latte::pack_depth24_float(latte::unpack_depth24_float(z)) == z);
    assert(latte::unpack_depth24_float(1) == 0x1p-34f);
    assert(latte::unpack_depth24_float(0x100000) == 0x1p-14f);
    assert(latte::unpack_depth24_float(0xE80000) == 0.75f);
    assert(latte::pack_depth24_float(-1.f) == 0 && latte::pack_depth24_float(NAN) == 0);
    assert(latte::pack_depth24_float(INFINITY) == 0xF00000);
    for (uint32_t ref : {0x51u, 0x52u}) {
        commands.clear();
        reg(0x280A0, 0x1A << 2); reg(0x28238, 15); reg(0x28808, 0x00CC0000);
        reg(0x28D0C, 0); reg(0x28800, (2 << 8) | (1 << 4) | 3); reg(0x28430, 0xFFFF00 | ref);
        for (unsigned i = 0; i < 4; ++i) reg(0x31008 + 16*i, std::bit_cast<uint32_t>(0.5f));
        uint32_t channels = ref == 0x51 ? 5 | (4 << 3) : 4 | (5 << 3);
        instruction(ps, 0, (0x28u << 23) | (1u << 21) | channels | (4 << 6) | (5 << 9));
        commands.insert(commands.end(), {0xC0012D00, 4, 2});
        submit(cp, commands);
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        for (unsigned i = 0; i < pixels.size(); i += 4)
            assert(pixels[i] == 255 && pixels[i+1] == 0 && pixels[i+2] == 0 && pixels[i+3] == 255);
    }
    // Compare two references against the saved 0.75 depth, with depth writes disabled.
    instruction(ps, 2, 1u << 23);
    instruction(ps + 8, 0, (0x28u << 23) | (1u << 21) | rgba);
    instruction(ps + 16, 0x18, (rgba << 9) | (0xFu << 28));
    instruction(ps + 24, xyuv << 20, 0);
    for (bool pass : {true, false}) {
        commands.clear();
        reg(0x28844, 4); reg(0x28800, 0); reg(0x2800C, 0);
        reg(0x38000, 1 | (3 << 8) | (31 << 19)); reg(0x38004, (0x0Eu << 26) | 31);
        reg(0x38008, 0x14000 >> 8); reg(0x3800C, 0); reg(0x38010, rgba << 16); reg(0x38014, 0);
        reg(0x3C000, 1 << 26);
        for (unsigned i = 4; i < 7; ++i) reg(0x3100C + 16*i, std::bit_cast<uint32_t>(pass ? 0.25f : 0.875f));
        commands.insert(commands.end(), {0xC0012D00, 3, 2});
        submit(cp, commands);
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels[4*(16*32+16)] == (pass ? 255 : 0));
    }
    // Keep the previous black pixel when alpha 0 fails GREATER, then pass with alpha 1.
    for (unsigned alpha : {4u, 5u}) {
        instruction(ps, 0, (0x28u << 23) | (1u << 21) | 5 | (4 << 3) | (4 << 6) | (alpha << 9));
        submit(cp, {0x28844/4, 1, 0x28410/4, 8 | 4, 0x28438/4, std::bit_cast<uint32_t>(0.5f),
                    0xC0012D00, 3, 2});
        pixels = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixels[4*(16*32+16)] == (alpha == 4 ? 0 : 255));
    }
}
}

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
InputState g_input;
const std::vector<Process *> &processes() { return procs; }
void frame_reached(uint32_t) {}
void audio_set_volume(float) {}
void audio_set_device_volume(int, float) {}
void audio_set_latency(int) {}
void audio_set_resampler(int) {}
void audio_set_routing(int) {}
SDL_AudioStream *audio_open_device(const char *, SDL_AudioStreamCallback, void *) { return nullptr; }
int audio_device_period_ms(SDL_AudioStream *) { return 0; }
void guest_set_paused(bool) {}
uint64_t guest_pause_generation() { return 0; }
gx2::Backend &gx2::renderer() {
    if (!gpu) {
        assert(!shutdown_owner_teardown);
        gpu.reset(gx2::create_gpu_backend());
    }
    return *gpu;
}
bool avm::scan_buffers(avm::ScanBuffer (&out)[2]) {
    out[0] = {scan_address, 32, 32, 128, 0, frame};
    out[1] = {};
    return true;
}
size_t process_local_register(void *(*create)(), void (*destroy)(void *)) {
    types().push_back({create, destroy});
    return types().size() - 1;
}
Process::Process(bool) { for (size_t i = 0; i < types().size(); i++) locals[i] = types()[i].make(); }
Process::~Process() { for (size_t i = 0; i < types().size(); i++) types()[i].drop(locals[i]); }
void ppc_no_process(const char *caller) {
    fprintf(stderr, "%s runs on a host thread that has no guest process\n", caller);
    abort();
}
void fatal(const char *fmt, ...) {
    va_list args; va_start(args, fmt); vfprintf(stderr, fmt, args); va_end(args); abort();
}
void log_line(const char *fmt, ...) {
    va_list args; va_start(args, fmt); vfprintf(stderr, fmt, args); va_end(args); fputc('\n', stderr);
}
uint8_t *mapped_memory(uint32_t ea, uint32_t size) {
    ++mapped_calls;
    if (depth_window && ea >= 0x100000 && uint64_t(ea)+size <= 0x3a4000) return ram + ea;
    if (conformance_window && ea >= 0x100000 && uint64_t(ea)+size <= conformance::input_end) return ram + ea;
    if (lookup_window && ea >= 0x02000000 && uint64_t(ea)+size <= 0x02200000) return ram + ea;
    if (mem1_alias && ea >= 0xF4000000 && uint64_t(ea)+size <= 0xF4100000) return ram + ea;
    if (ram != low_ram && ea >= 0xe0000000 && uint64_t(ea)+size <= 0xe0010000) return ram + ea;
    if (ram != low_ram && ea >= 0xe3500000 && uint64_t(ea)+size <= 0xe3700000) return ram + ea;
    return ea && uint64_t(ea) + size <= sizeof low_ram ? ram + ea : nullptr;
}
MappedRange mapped_largest_range() {
    return lookup_window ? MappedRange{0x02000000, 0x02200000} : MappedRange{0, 0};
}

static void check_hardware_profile() {
    using namespace gx2::vk;
    // Synthetic UMA classifier checks: iGPU, CPU, non-ReBAR dGPU, ReBAR dGPU, and single-heap UMA.
    VkPhysicalDeviceMemoryProperties two_heap{};
    two_heap.memoryHeapCount = 2;
    two_heap.memoryHeaps[0] = {16ull << 30, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    two_heap.memoryHeaps[1] = {32ull << 30, 0};
    two_heap.memoryTypeCount = 2;
    two_heap.memoryTypes[0] = {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0};
    two_heap.memoryTypes[1] = {VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 1};
    assert(!Device::HardwareProfile::classify_uma(VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, two_heap));
    two_heap.memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    assert(!Device::HardwareProfile::classify_uma(VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, two_heap));
    assert(Device::HardwareProfile::classify_uma(VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU, two_heap));
    assert(Device::HardwareProfile::classify_uma(VK_PHYSICAL_DEVICE_TYPE_CPU, two_heap));
    VkPhysicalDeviceMemoryProperties one_heap{};
    one_heap.memoryHeapCount = 1;
    one_heap.memoryHeaps[0] = {16ull << 30, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
    assert(Device::HardwareProfile::classify_uma(VK_PHYSICAL_DEVICE_TYPE_OTHER, one_heap));
}

void device_capabilities() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    const auto missing = device.missing();
    if (!missing.empty()) {
        std::fprintf(stderr, "device-capabilities: selected GPU misses %s\n", missing.c_str());
        std::abort();
    }
    const auto caps = device.capabilities();
    const std::pair<const char *, bool> baseline[] = {
        {"Vulkan 1.2", caps.api >= VK_API_VERSION_1_2},
        {"bufferDeviceAddress", caps.buffer_device_address},
        {"dynamicRendering", caps.dynamic_rendering},
        {"synchronization2", caps.synchronization2},
        {"extendedDynamicState", caps.extended_dynamic_state},
        {"extendedDynamicState2", caps.extended_dynamic_state2},
        {"descriptorIndexing", caps.descriptor_indexing},
        {"maxColorAttachments >= 8", caps.max_color_attachments >= 8},
    };
    for (auto [name, ok] : baseline) {
        std::printf("device-capabilities: baseline %s %s\n", name, ok ? "yes" : "NO");
        assert(ok);
    }
    const std::pair<const char *, bool> optional[] = {
        {"depth_bias_control", caps.depth_bias_control},
        {"depth_clip_enable", caps.depth_clip_enable},
        {"shaderClipDistance", caps.shader_clip_distance},
        {"D16_UNORM", caps.d16_unorm},
        {"D24_UNORM_S8_UINT", caps.d24_unorm_s8_uint},
    };
    for (auto [name, ok] : optional) std::printf("device-capabilities: optional %s %s\n", name, ok ? "yes" : "no");
    std::printf("device-capabilities: API %u.%u, %u color attachments\n", VK_API_VERSION_MAJOR(caps.api),
                VK_API_VERSION_MINOR(caps.api), caps.max_color_attachments);
    assert(device.api_version >= VK_API_VERSION_1_2 && device.api_version <= std::max(caps.api, VK_API_VERSION_1_2));
    if (gx2::vk::hidden_by_environment("shaderClipDistance")) assert(!caps.shader_clip_distance);
    const auto attachment = [&](VkFormat format) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(device.gpu(), format, &properties);
        return (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
    };
    assert(caps.d16_unorm == attachment(VK_FORMAT_D16_UNORM));
    assert(caps.d24_unorm_s8_uint == attachment(VK_FORMAT_D24_UNORM_S8_UINT));
    if (!std::getenv("RECOMP_VK_DISABLE_OPTIONAL")) {
        assert(caps.depth_bias_control == (device.cmd_set_depth_bias2 != nullptr));
        assert(caps.shader_clip_distance == (device.enabled.shaderClipDistance != VK_FALSE));
    }
}

// The GPU DetileToLinear kernel against what a Wii U reads and against the CPU read_level reference. Modes listed
// in expected_fail are known GPU gaps; one that starts matching fails the test so the list shrinks.
void tiling_parity() {
    using namespace gx2::vk;
    // Modes 8-15 match only because both sides lay them out as thin macro tiles; neither
    // models bank-swapped or 3D layouts, so parity says nothing about those.
    constexpr std::array<uint32_t, 0> expected_fail{};
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    const auto recipe = gx2::build_conversion_kernel(gx2::abi::KernelId::DetileToLinear);
    assert(recipe.error.empty());
    VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    module_info.codeSize = recipe.spirv.size() * sizeof(uint32_t);
    module_info.pCode = recipe.spirv.data();
    VkShaderModule module{};
    check(vkCreateShaderModule(device.logical(), &module_info, nullptr, &module), "create parity detile module");
    VkComputePipelineCreateInfo pipeline_info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline_info.layout = device.descriptors().compute;
    pipeline_info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    pipeline_info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline_info.stage.module = module;
    pipeline_info.stage.pName = "main";
    VkPipeline pipeline{};
    check(vkCreateComputePipelines(device.logical(), {}, 1, &pipeline_info, nullptr, &pipeline),
          "create parity detile pipeline");
    vkDestroyShaderModule(device.logical(), module, nullptr);
    constexpr uint32_t base = 0x20000000;
    // One slice of a level through the kernel, in the size read_level gives.
    auto detile = [&](const gx2::Surface &s, uint32_t mip, uint32_t slice, uint32_t width, uint32_t height, bool depth_order) {
        const auto level = gx2::surface_level_info(s, mip);
        const uint32_t level_address = !mip ? uint32_t(s.image) : s.mipmaps + (mip == 1 ? 0u : uint32_t(s.mip_offsets[mip - 1]));
        const uint32_t bytes = width * height * (level.bpp / 8);
        auto output = std::make_shared<TransferBuffer>(device, (bytes + 3) & ~3u);
        VkBufferDeviceAddressInfo address_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        address_info.buffer = output->handle;
        const auto output_address = vkGetBufferDeviceAddress(device.logical(), &address_info);
        const auto source = recorder.upload_data(std::as_bytes(std::span(ram + level_address, level.size)), 4);
        const auto dispatch = gx2::pack_conversion_dispatch(gx2::abi::KernelId::DetileToLinear, width, height, slice,
            s.format, s.format, level.bpp | (depth_order ? 0x100u : 0u), level.pitch, width, level.tile_mode, s.swizzle,
            level.height, 0, level.size, bytes, source.address, output_address);
        assert(dispatch.recipe.error.empty());
        const auto job = recorder.upload_data(std::as_bytes(std::span(&dispatch.job, 1)), alignof(gx2::abi::ConversionJobRecord));
        recorder.retain(output);
        VkCommandBuffer cmd = recorder.bind_compute({});
        vkCmdFillBuffer(cmd, output->handle, 0, VK_WHOLE_SIZE, 0xcdcdcdcdu);
        VkMemoryBarrier2 fill{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        fill.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
        fill.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        fill.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        fill.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &fill;
        device.cmd_pipeline_barrier2(cmd, &dependency);
        const auto address = gx2::abi::make_bda(job.address);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdPushConstants(cmd, device.descriptors().compute, Bindings::stages,
                           offsetof(gx2::abi::PushConstants, job_records), sizeof(address), &address);
        const auto &groups = dispatch.recipe.group_count;
        vkCmdDispatch(cmd, groups[0], groups[1], groups[2]);
        return recorder.readback_storage({output->handle, 0, output_address}, bytes, ReadbackReason::Internal);
    };
    bool console = true;
    for (const auto &c : kConsoleTiling) {
        const auto s = console_volume(c, ram, base);
        std::vector<uint8_t> texels;
        for (uint32_t slice = 0; slice < c.depth >> c.level; ++slice) {
            const auto rows = detile(s, c.level, slice, c.width >> c.level, c.height >> c.level, false);
            texels.insert(texels.end(), rows.begin(), rows.end());
        }
        if (fnv1a(texels) == c.digest) continue;
        std::printf("tiling-parity: format %#x mode %u shift %u swizzle %#x level %u differs from the console\n",
                    c.format, c.tile_mode, c.shift, c.swizzle, c.level);
        console = false;
    }
    const std::pair<uint32_t, uint32_t> formats[] = {{8, 0x01}, {16, 0x07}, {32, 0x1a}, {64, 0x1f}, {128, 0x22}};
    const VkExtent2D sizes[] = {{64, 64}, {200, 40}};
    const uint32_t swizzles[] = {0, 0x100, 0x600};
    std::array<unsigned, 17> passed{}, failed{};
    uint32_t seed = 0x9e3779b9u;
    for (uint32_t mode = 0; mode <= 16; ++mode)
    for (auto [bpp, format] : formats)
    for (auto size : sizes)
    for (uint32_t swizzle : swizzles)
    for (bool depth_order : {false, true})
    for (uint32_t slice : {0u, 2u, 5u}) {
        gx2::Surface s{};
        s.image = base;
        s.dim = 2;
        s.mip_levels = 1;
        s.depth = 7;
        s.width = size.width;
        s.height = size.height;
        s.format = format;
        // calc_surface picks its own mode for 0, so lay mode 0 out after the fact.
        s.tile_mode = mode ? mode : 1;
        gx2::calc_surface(s);
        s.tile_mode = mode;
        s.swizzle = (s.swizzle & ~0x700u) | swizzle;
        const uint32_t size_bytes = gx2::surface_level_info(s, 0).size;
        for (uint32_t i = 0; i < size_bytes; ++i) {
            seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
            ram[base + i] = uint8_t(seed >> 24);
        }
        uint32_t width = 0, height = 0;
        const auto expected = gx2::read_level(s, 0, slice, width, height, depth_order);
        const auto actual = detile(s, 0, slice, width, height, depth_order);
        if (actual == expected) { ++passed[mode]; continue; }
        if (!failed[mode]++) {
            size_t first = 0;
            while (actual[first] == expected[first]) ++first;
            std::printf("tiling-parity: mode %u bpp %u %ux%u slice %u swizzle %#x depth_order %u differs at byte %zu\n",
                        mode, bpp, width, height, slice, swizzle, depth_order, first);
        }
    }
    vkDestroyPipeline(device.logical(), pipeline, nullptr);
    bool ok = console;
    for (uint32_t mode = 0; mode <= 16; ++mode) {
        const bool known = std::ranges::find(expected_fail, mode) != expected_fail.end();
        std::printf("tiling-parity: mode %u %u/%u match%s\n", mode, passed[mode], passed[mode] + failed[mode],
                    known ? " (expected_fail)" : "");
        if (failed[mode] && !known) ok = false;
        if (!failed[mode] && known) {
            std::printf("tiling-parity: mode %u now matches, remove it from expected_fail\n", mode);
            ok = false;
        }
    }
    std::fflush(stdout);
    assert(ok);
}

// TexelPipe uploads, tiling and dirty-byte merges against the CPU read_level and write_level reference.
// The pipe itself must not read back: only the checks below do.
// Each guest depth format drawn as a tiled target, then sampled as each raw color format of its texel
// size, converts on the GPU. A CPU write to part of the target first merges into it on the GPU, and the
// sample transcodes the target's guest bytes, neither with a readback. The CPU's store of the target
// gives the expected texels and keeps the CPU's bytes.
void depth_transcode_matrix() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    std::vector<float> depths(64*32);
    std::vector<uint8_t> stencils(64*32);
    for (uint32_t i = 0; i < depths.size(); ++i) {
        depths[i] = i % 9 ? float(i*977 % 65521 + 1) / 65536 : float(i % 2);
        stencils[i] = uint8_t(i*37 + 11);
    }
    // A valid element of each format: depth 0.375 and stencil 0x5a.
    auto element = [](uint32_t format) {
        std::vector<uint8_t> bytes(gx2::format_bits(format) / 8);
        uint32_t word = format == 5 ? d16(0.375f) : format == 0x11 ? 0x5a000000u | 0x600000u :
            format == 0x12 ? 0x5a000000u | latte::pack_depth24_float(0.375f) : std::bit_cast<uint32_t>(0.375f);
        std::memcpy(bytes.data(),&word,std::min<size_t>(bytes.size(),4));
        if (format == 0x1c) bytes[4] = 0x5a;
        return bytes;
    };
    const std::pair<uint32_t,std::vector<uint32_t>> formats[] = {
        {5,{5,7}},{0x0e,{0x0d,0x1a,0x19}},{0x11,{0x1a,0x0d}},{0x12,{0x0d,0x41a}},{0x1c,{0x1e,0x1f}},
    };
    // Byte ranges the CPU writes before the sample, as multiples of every element size.
    const std::pair<uint32_t,uint32_t> rects[] = {{0,0},{0,64},{1032,40}};
    uint32_t cases = 0;
    for (const auto &[format,sampled] : formats)
    for (uint32_t mode : {2u,3u,4u,7u})
    for (auto [offset,bytes] : rects)
    for (uint32_t color : sampled) {
        Resources resources(device,recorder);
        auto from = fixture_surface(0x30000,format);
        from.width = 64;
        from.tile_mode = mode;
        from.use = 4;
        gx2::calc_surface(from);
        assert(from.image_size <= 0x10000);
        std::fill_n(MEM(from.image),uint32_t(from.image_size),uint8_t(0xa5));
        const auto target = resources.depth(from).image;
        assert(target->format == resources.depth_format(format));
        recorder.upload_plane(target,VK_IMAGE_ASPECT_DEPTH_BIT,0,0,depth_plane(target->format,depths));
        if (target->info.aspects & VK_IMAGE_ASPECT_STENCIL_BIT)
            recorder.upload_plane(target,VK_IMAGE_ASPECT_STENCIL_BIT,0,0,stencils);
        resources.written(from,0,0,true);
        const auto patch = element(format);
        for (uint32_t n = 0; n < bytes; ++n) MEM(from.image+offset)[n] = patch[n % patch.size()];
        if (bytes) resources.guest_changed(from.image+offset,bytes,0,0,true);
        recorder.take_activity();
        // The next use of the target merges the CPU's bytes into it, and a draw owns them again.
        resources.depth(from);
        resources.written(from,0,0,true);
        assert(recorder.take_activity().readback_bytes == 0);
        gx2::Texture tex{};
        tex.surface = from;
        tex.surface.use = 0;
        tex.surface.format = color;
        tex.view_num_mips = tex.view_num_slices = 1;
        const auto view = resources.sample(tex);
        assert(recorder.take_activity().readback_bytes == 0);
        assert(view.image->format == guest_format(color));
        assert(resources.sample(tex).image == view.image && recorder.take_activity().readback_bytes == 0);
        const auto texels = recorder.readback_plane(view.image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,gx2::format_bits(color)/8,
                                                    ReadbackReason::Internal);
        assert(MEM(from.image)[from.image_size-1] == 0xa5);
        resources.store_surface(from);
        uint32_t width, height;
        if (gx2::read_level(tex.surface,0,0,width,height) != texels) {
            std::printf("depth-transcode: format %#x as %#x mode %u patch %u+%u differs\n",format,color,mode,offset,bytes);
            std::fflush(stdout);
            assert(false);
        }
        for (uint32_t n = 0; n < bytes; ++n) assert(MEM(from.image+offset)[n] == patch[n % patch.size()]);
        recorder.finish(true);
        ++cases;
    }
    std::printf("depth-transcode: %u cases passed\n",cases);
}

void texel_pipe_parity() {
    using namespace gx2::vk;
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    // Small enough that the larger 128-bit levels overflow it.
    TexelPipe pipe(device, recorder, 64u << 10);
    constexpr uint32_t base = 0x20000000, mips_at = 0x24000000, copy_at = 0x30000000;
    uint32_t seed = 0x2545f491u;
    auto next = [&] {
        seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
        return seed;
    };
    auto fill = [&](uint32_t address, uint32_t bytes) {
        for (uint32_t i = 0; i < bytes; ++i) ram[address + i] = uint8_t(next() >> 24);
    };
    auto level_base = [](const gx2::Surface &s, uint32_t mip) -> uint32_t {
        return mip ? s.mipmaps + (mip == 1 ? 0u : uint32_t(s.mip_offsets[mip - 1])) : uint32_t(s.image);
    };
    auto level_bytes = [&](const gx2::Surface &s, uint32_t mip) {
        return std::span<const uint8_t>(ram + level_base(s, mip), gx2::surface_level_info(s, mip).size);
    };
    auto surface = [](uint32_t format, uint32_t mode, uint32_t width, uint32_t height, uint32_t layers, uint32_t mips) {
        gx2::Surface s{};
        s.image = base;
        s.dim = layers > 1 ? 5 : 1;
        s.depth = layers;
        s.mip_levels = mips;
        s.width = width;
        s.height = height;
        s.format = format;
        s.tile_mode = mode ? mode : 1;
        gx2::calc_surface(s);
        s.tile_mode = mode;
        s.swizzle = (s.swizzle & ~0x700u) | 0x300u;
        s.mipmaps = mips > 1 ? mips_at : 0;
        return s;
    };
    // The CPU reference of a tiled write: the same surface at copy_at, starting from these bytes.
    auto relocated = [](gx2::Surface s) {
        s.image = copy_at;
        if (s.mipmaps) s.mipmaps = copy_at + 0x4000000;
        return s;
    };
    auto tiled_buffer = [&](std::span<const uint8_t> bytes) {
        auto buffer = std::make_shared<TransferBuffer>(device, (bytes.size() + 255) & ~size_t(255));
        VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        info.buffer = buffer->handle;
        Recorder::BufferSlice slice{buffer->handle, 0, vkGetBufferDeviceAddress(device.logical(), &info)};
        const auto staged = recorder.upload_data(std::as_bytes(bytes), 4);
        recorder.retain(buffer);
        const VkBufferCopy copy{staged.offset, 0, bytes.size()};
        vkCmdCopyBuffer(recorder.commands(), staged.buffer, buffer->handle, 1, &copy);
        return std::pair(buffer, slice);
    };
    auto expect_no_readback = [&] { assert(recorder.take_activity().readback_bytes == 0); };
    auto color_image = [&](VkFormat format, uint32_t width, uint32_t height, uint32_t layers, uint32_t mips) {
        ImageInfo info{{width, height, 1}, format,
                       VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
        info.layers = layers;
        info.mips = mips;
        info.type = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        return std::make_shared<Image>(device, info);
    };
    unsigned cases = 0;

    // Raw elements: upload against read_level, tile back against write_level.
    const std::pair<uint32_t, VkFormat> raw[] = {{0x01, VK_FORMAT_R8_UINT}, {0x07, VK_FORMAT_R16_UINT},
        {0x1a, VK_FORMAT_R32_UINT}, {0x1f, VK_FORMAT_R32G32_UINT}, {0x22, VK_FORMAT_R32G32B32A32_UINT}};
    const VkExtent2D sizes[] = {{13, 7}, {64, 64}, {200, 40}};
    for (uint32_t mode : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u})
    for (auto [format, vk_format] : raw)
    for (auto size : sizes) {
        auto s = surface(format, mode, size.width, size.height, 6, 2);
        fill(base, s.image_size);
        if (s.mipmap_size) fill(mips_at, s.mipmap_size);
        auto image = color_image(vk_format, size.width, size.height, 6, 2);
        const uint32_t bpe = gx2::format_bits(format) / 8;
        for (uint32_t mip : {0u, 1u})
        for (uint32_t slice : {0u, 2u, 5u}) {
            const auto level = TexelLevel::of(s, mip);
            assert(level && TexelPipe::conversion(*level, vk_format, VK_IMAGE_ASPECT_COLOR_BIT) == TexelConversion::Raw);
            uint32_t width, height;
            const auto expected = gx2::read_level(s, mip, slice, width, height);
            recorder.take_activity();
            assert(pipe.upload(*level, slice, level_bytes(s, mip), TexelConversion::Raw, image, VK_IMAGE_ASPECT_COLOR_BIT,
                               mip, slice));
            expect_no_readback();
            if (recorder.readback_plane(image, VK_IMAGE_ASPECT_COLOR_BIT, mip, slice, bpe, ReadbackReason::Internal) != expected) {
                std::printf("texel-pipe-parity: upload mode %u format %#x %ux%u mip %u slice %u differs\n", mode, format,
                            size.width, size.height, mip, slice);
                assert(false);
            }
            // Different guest bytes underneath, so a write outside the elements would show.
            const auto copy = relocated(s);
            const uint32_t bytes = gx2::surface_level_info(s, mip).size;
            fill(level_base(copy, mip), bytes);
            auto [buffer, slice_buffer] = tiled_buffer(std::span(ram + level_base(copy, mip), bytes));
            recorder.take_activity();
            assert(pipe.tile(image, mip, slice, *level, slice, slice_buffer, bytes));
            expect_no_readback();
            gx2::write_level(copy, mip, slice, expected);
            const auto actual = recorder.readback_storage(slice_buffer, bytes, ReadbackReason::Internal);
            if (!std::equal(actual.begin(), actual.end(), ram + level_base(copy, mip))) {
                std::printf("texel-pipe-parity: tile mode %u format %#x %ux%u mip %u slice %u differs\n", mode, format,
                            size.width, size.height, mip, slice);
                assert(false);
            }
            cases += 2;
        }
    }

    // Packed color widened to RGBA8, as latte::expand_packed does.
    for (uint32_t format : {0x02u, 0x08u, 0x0au, 0x0bu})
    for (uint32_t mode : {1u, 2u, 4u})
    for (auto size : sizes) {
        auto s = surface(format, mode, size.width, size.height, 1, 1);
        fill(base, s.image_size);
        auto image = color_image(VK_FORMAT_R8G8B8A8_UNORM, size.width, size.height, 1, 1);
        const auto level = TexelLevel::of(s, 0);
        assert(TexelPipe::conversion(*level, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_ASPECT_COLOR_BIT) == TexelConversion::Rgba8);
        uint32_t width, height;
        const auto expected = latte::expand_packed(gx2::read_level(s, 0, 0, width, height), format);
        recorder.take_activity();
        assert(pipe.upload(*level, 0, level_bytes(s, 0), TexelConversion::Rgba8, image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0));
        expect_no_readback();
        assert(recorder.readback_plane(image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 4, ReadbackReason::Internal) == expected);
        ++cases;
    }

    for (uint32_t format : {0x1Bu, 0x11Bu})
    for (uint32_t mode : {1u, 2u, 4u}) {
        auto s = surface(format, mode, 13, 7, 1, 1);
        fill(base, s.image_size);
        const auto level = TexelLevel::of(s, 0);
        const auto vk_format = guest_format(format);
        assert(component_swizzle(format, 0x00010203) == (format == 0x1B ? 0x03020100u : 0x03000102u));
        assert(component_swizzle(format, 0x03040500) == (format == 0x1B ? 0x00040503u : 0x02040503u));
        const auto conversion = TexelPipe::conversion(*level, vk_format, VK_IMAGE_ASPECT_COLOR_BIT);
        assert(conversion == TexelConversion::RotateA2);
        uint32_t width, height;
        auto expected = gx2::read_level(s, 0, 0, width, height);
        for (size_t i = 0; i < expected.size(); i += 4) {
            uint32_t word;
            std::memcpy(&word, expected.data() + i, 4);
            word = (word >> 2) | (word << 30);
            std::memcpy(expected.data() + i, &word, 4);
        }
        auto image = color_image(vk_format, width, height, 1, 1);
        recorder.take_activity();
        assert(pipe.upload(*level, 0, level_bytes(s, 0), *conversion, image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0));
        expect_no_readback();
        assert(recorder.readback_plane(image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 4, ReadbackReason::Internal) == expected);
        const auto copy = relocated(s);
        const uint32_t bytes = gx2::surface_level_info(s, 0).size;
        fill(level_base(copy, 0), bytes);
        auto [buffer, slice] = tiled_buffer(std::span(ram + level_base(copy, 0), bytes));
        recorder.take_activity();
        assert(pipe.tile(image, 0, 0, *level, 0, slice, bytes));
        expect_no_readback();
        gx2::write_level(copy, 0, 0, gx2::read_level(s, 0, 0, width, height));
        const auto actual = recorder.readback_storage(slice, bytes, ReadbackReason::Internal);
        assert(std::equal(actual.begin(), actual.end(), ram + level_base(copy, 0)));
        cases += 2;
    }

    // Packed color widened to RGBA32F, as latte::expand_packed_float does.
    for (uint32_t format : {0x02u, 0x08u, 0x09u, 0x0au, 0x0bu, 0x0cu})
    for (auto size : sizes) {
        auto s = surface(format, 4, size.width, size.height, 1, 1);
        fill(base, s.image_size);
        auto image = color_image(VK_FORMAT_R32G32B32A32_SFLOAT, size.width, size.height, 1, 1);
        const auto level = TexelLevel::of(s, 0);
        assert(TexelPipe::conversion(*level, VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_ASPECT_COLOR_BIT) == TexelConversion::Rgba32f);
        uint32_t width, height;
        const auto expected = latte::expand_packed_float(gx2::read_level(s, 0, 0, width, height), format);
        recorder.take_activity();
        assert(pipe.upload(*level, 0, level_bytes(s, 0), TexelConversion::Rgba32f, image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0));
        expect_no_readback();
        assert(recorder.readback_plane(image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 16, ReadbackReason::Internal) == expected);
        ++cases;
    }

    // Depth: random guest words whose depth is within 0 to 1, as D32 copies require.
    auto fill_depth = [&](const gx2::Surface &s) {
        const uint32_t format = s.format & 63;
        const uint32_t stride = gx2::format_bits(format) / 8;
        for (uint32_t at = 0; at < s.image_size; at += stride) {
            uint32_t word = next();
            const float unit = (next() >> 8) / 16777215.f;
            if (format == 0x0e || format == 0x1c) word = std::bit_cast<uint32_t>(unit);
            else if (format == 0x12) word = (word & 0xFF000000u) | latte::pack_depth24_float(unit);
            std::memcpy(ram + s.image + at, &word, std::min(stride, 4u));
            if (stride == 8) {
                const uint32_t high = next();
                std::memcpy(ram + s.image + at + 4, &high, 4);
            }
        }
    };
    auto depth_z = [](uint32_t format, const uint8_t *p) {
        switch (format) {
        case 5: return (p[0] | uint32_t(p[1]) << 8) / 65535.f;
        case 0x811: case 0x11: case 0x12: {
            const uint32_t packed = p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16;
            if (format == 0x811) return float(packed);
            return format == 0x12 ? latte::unpack_depth24_float(packed) : packed / 16777215.f;
        }
        default: {
            float z;
            std::memcpy(&z, p, 4);
            return z;
        }
        }
    };
    auto supported = [&](VkFormat format) {
        VkFormatProperties properties{};
        vkGetPhysicalDeviceFormatProperties(device.gpu(), format, &properties);
        constexpr auto needed = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        return (properties.optimalTilingFeatures & needed) == needed;
    };
    for (uint32_t format : {0x11u, 0x12u, 0x1cu, 0x811u, 0x13u})
    for (uint32_t mode : {2u, 4u})
    for (auto size : sizes) {
        auto s = surface(format, mode, size.width, size.height, 1, 1);
        fill_depth(s);
        const uint32_t stride = gx2::format_bits(format) / 8;
        // FLOAT_D24_S8 keeps both channels in their integer range.
        auto image = color_image(VK_FORMAT_R32G32_SFLOAT, size.width, size.height, 1, 1);
        const auto level = TexelLevel::of(s, 0);
        uint32_t width, height;
        const auto rows = gx2::read_level(s, 0, 0, width, height);
        std::vector<uint8_t> expected(size_t(width) * height * 8);
        for (size_t i = 0; i < size_t(width) * height; ++i) {
            const auto *p = rows.data() + i * stride;
            const float rg[2] = {format == 0x13 ? p[0] / 255.f : depth_z(format, p),
                                 format == 0x13 ? depth_z(0x11,p+1) : p[stride == 8 ? 4 : 3] / (format == 0x811 ? 1.f : 255.f)};
            std::memcpy(expected.data() + i * 8, rg, 8);
        }
        recorder.take_activity();
        assert(pipe.upload(*level, 0, level_bytes(s, 0), TexelConversion::DepthStencil, image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0));
        expect_no_readback();
        assert(recorder.readback_plane(image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 8, ReadbackReason::Internal) == expected);
        ++cases;
        if (format == 0x12 || format == 0x811 || format == 0x13) continue;
        const uint32_t bytes = format == 0x11 ? 8 : 4;
        const auto vk_format = guest_format(format | 0x100);
        auto integers = color_image(vk_format, width, height, 1, 1);
        auto conversion = TexelPipe::conversion(*level, vk_format, VK_IMAGE_ASPECT_COLOR_BIT);
        assert(conversion && vk_format == (format == 0x11 ? VK_FORMAT_R32G32_UINT : VK_FORMAT_R32_UINT));
        expected.resize(size_t(width) * height * bytes);
        for (size_t i = 0; i < size_t(width) * height; ++i) {
            uint32_t w;
            std::memcpy(&w, rows.data() + i * stride + (stride - 4), 4);
            uint32_t lanes[]{format == 0x11 ? w & 0xFFFFFFu : w & 255u, w >> 24};
            std::memcpy(expected.data() + i * bytes, lanes, bytes);
        }
        recorder.take_activity();
        assert(pipe.upload(*level, 0, level_bytes(s, 0), *conversion, integers, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0));
        expect_no_readback();
        assert(recorder.readback_plane(integers, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, bytes, ReadbackReason::Internal) == expected);
        ++cases;
    }
    for (VkFormat image_format : {VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D16_UNORM}) {
        if (!supported(image_format)) {
            std::printf("texel-pipe-parity: %s unsupported, skipped\n",
                        image_format == VK_FORMAT_D24_UNORM_S8_UINT ? "D24_UNORM_S8_UINT" :
                        image_format == VK_FORMAT_D16_UNORM ? "D16_UNORM" : "D32_SFLOAT_S8_UINT");
            continue;
        }
        const bool unorm = image_format == VK_FORMAT_D24_UNORM_S8_UINT, d16 = image_format == VK_FORMAT_D16_UNORM;
        const uint32_t texel = depth_texel_bytes(image_format);
        for (uint32_t format : {5u, 0x0eu, 0x11u, 0x12u, 0x1cu})
        for (uint32_t mode : {2u, 4u})
        for (auto size : sizes) {
            // D16 holds only the guest's D16 elements, which are its texels.
            if (d16 && format != 5) continue;
            auto s = surface(format, mode, size.width, size.height, 1, 1);
            fill_depth(s);
            const uint32_t stride = gx2::format_bits(format) / 8;
            const bool has_stencil = format == 0x11 || format == 0x12 || format == 0x1c;
            ImageInfo info{{size.width, size.height, 1}, image_format,
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                           VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT};
            info.aspects = VK_IMAGE_ASPECT_DEPTH_BIT | (d16 ? 0 : VK_IMAGE_ASPECT_STENCIL_BIT);
            auto image = std::make_shared<Image>(device, info);
            // Targets load in depth sample order, like Resources::reload_target.
            const auto level = TexelLevel::of(s, 0, true);
            const auto conversion = TexelPipe::conversion(*level, image_format, VK_IMAGE_ASPECT_DEPTH_BIT);
            assert(conversion == (d16 ? TexelConversion::Raw : unorm ? TexelConversion::DepthUnorm24 : TexelConversion::DepthFloat));
            uint32_t width, height;
            const auto rows = gx2::read_level(s, 0, 0, width, height, true);
            const size_t texels = size_t(width) * height;
            std::vector<uint8_t> depth_plane(texels * texel), stencil_plane(texels);
            for (size_t i = 0; i < texels; ++i) {
                const float z = depth_z(format, rows.data() + i * stride);
                const uint32_t word = d16 ? uint32_t(rows[i * 2] | rows[i * 2 + 1] << 8) : depth_word(image_format, z);
                std::memcpy(depth_plane.data() + i * texel, &word, texel);
                if (has_stencil) stencil_plane[i] = rows[i * stride + (stride == 8 ? 4 : 3)];
            }
            recorder.take_activity();
            assert(pipe.upload(*level, 0, level_bytes(s, 0), *conversion, image, VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, true));
            expect_no_readback();
            auto depths = recorder.readback_plane(image, VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, texel, ReadbackReason::Internal);
            if (unorm) for (size_t i = 0; i < texels; ++i) depths[i * 4 + 3] = 0;
            assert(depths == depth_plane);
            if (has_stencil)
                assert(recorder.readback_plane(image, VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1, ReadbackReason::Internal) == stencil_plane);
            ++cases;

            // Packed back into guest elements as Resources::copy_depth's CPU path packs them.
            const auto copy = relocated(s);
            fill(copy.image, s.image_size);
            auto [buffer, slice_buffer] = tiled_buffer(std::span(ram + copy.image, s.image_size));
            for (bool depth_only : {false, true}) {
                if (depth_only && !has_stencil) continue;
                recorder.take_activity();
                assert(pipe.tile_depth(image, 0, *level, 0, slice_buffer, s.image_size, true, !depth_only));
                expect_no_readback();
                auto reference = gx2::read_level(copy, 0, 0, width, height, true);
                for (size_t i = 0; i < texels; ++i) {
                    const float z = depth_value(image_format, depth_plane.data() + i * texel);
                    uint32_t value;
                    const unsigned count = format == 5 ? 2u : (format == 0x11 || format == 0x12) ? 3u : 4u;
                    if (format == 0x12) value = latte::pack_depth24_float(z);
                    else if (count < 4) value = std::lround(std::clamp(double(z), 0., 1.) * ((1u << (8 * count)) - 1));
                    else value = std::bit_cast<uint32_t>(z);
                    auto *dst = reference.data() + i * stride;
                    for (unsigned n = 0; n < count; ++n) dst[n] = uint8_t(value >> (8 * n));
                    if (has_stencil && !depth_only) dst[stride == 8 ? 4 : 3] = stencil_plane[i];
                }
                gx2::write_level(copy, 0, 0, reference, true);
                const auto actual = recorder.readback_storage(slice_buffer, s.image_size, ReadbackReason::Internal);
                if (!std::equal(actual.begin(), actual.end(), ram + copy.image)) {
                    size_t first = 0;
                    while (actual[first] == ram[copy.image + first]) ++first;
                    std::printf("texel-pipe-parity: tile_depth format %#x into %s mode %u %ux%u depth only %d differs at byte %zu\n",
                                format, d16 ? "D16" : unorm ? "D24" : "D32", mode, size.width, size.height, depth_only, first);
                    std::fflush(stdout);
                    assert(false);
                }
                ++cases;
            }
        }
    }

    // A CPU write to part of a page replaces only its bytes; the rest of the page keeps the GPU's.
    for (auto [format, vk_format] : {raw[0], raw[1], raw[2]})
    for (uint32_t mode : {2u, 4u}) {
        auto s = surface(format, mode, 128, 64, 1, 1);
        const auto level = TexelLevel::of(s, 0);
        auto image = color_image(vk_format, 128, 64, 1, 1);
        fill(base, s.image_size);
        uint32_t width, height;
        // What the GPU drew: different bytes than the guest holds.
        const auto relocated_s = relocated(s);
        fill(copy_at, s.image_size);
        const auto drawn = gx2::read_level(relocated_s, 0, 0, width, height);
        assert(pipe.upload(*level, 0, std::span<const uint8_t>(ram + copy_at, s.image_size), TexelConversion::Raw, image,
                           VK_IMAGE_ASPECT_COLOR_BIT, 0, 0));
        const std::pair<uint32_t, uint32_t> writes[] = {{4096 + 100, 37}, {8192 + 3, 1}, {8192 + 4000, 96}};
        std::vector<TexelPipe::Patch> patches;
        for (auto [offset, bytes] : writes) {
            if (offset + bytes > s.image_size) continue;
            patches.push_back({offset, std::span<const uint8_t>(ram + base + offset, bytes)});
            // The reference: the drawn bytes with the CPU's bytes over them.
            std::memcpy(ram + copy_at + offset, ram + base + offset, bytes);
        }
        recorder.take_activity();
        assert(pipe.merge(image, 0, 0, *level, 0, patches));
        expect_no_readback();
        const auto expected = gx2::read_level(relocated_s, 0, 0, width, height);
        assert(expected != drawn);
        assert(recorder.readback_plane(image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, gx2::format_bits(format) / 8,
                                       ReadbackReason::Internal) == expected);
        ++cases;
    }
    // A guest pitch can leave small 8- and 16-bit linear slices off a word boundary.
    for (auto [format, vk_format] : {raw[0], raw[1]}) {
        auto s = surface(format, 1, 5, 3, 3, 1);
        s.pitch = 5;
        fill(base, s.image_size);
        auto image = color_image(vk_format, 5, 3, 3, 1);
        const auto level = TexelLevel::of(s, 0);
        assert(level && level->pitch == 5 && level->slice_bytes % 4);
        for (uint32_t slice : {1u, 2u}) {
            uint32_t width, height;
            const auto expected = gx2::read_level(s, 0, slice, width, height);
            recorder.take_activity();
            assert(pipe.upload(*level, slice, level_bytes(s, 0), TexelConversion::Raw, image, VK_IMAGE_ASPECT_COLOR_BIT,
                               0, slice));
            expect_no_readback();
            assert(recorder.readback_plane(image, VK_IMAGE_ASPECT_COLOR_BIT, 0, slice, gx2::format_bits(format) / 8,
                                           ReadbackReason::Internal) == expected);
            ++cases;
        }
    }
    const auto stats = pipe.take_stats();
    assert(stats.ring_bytes && stats.overflow_bytes && stats.dispatches);
#ifdef GX2_TEST_WRAP_PIPELINE
#ifdef GX2_PRECOMPILED_TEXELS
    assert(fixture_compute_compiles == 0);
#else
    assert(fixture_compute_compiles > 0);
#endif
    // Several allocations of a discarded recording give their ring space back together.
    {
        TexelPipe ring(device, recorder, 64u << 10);
        auto small = surface(0x1a, 1, 32, 32, 1, 1);
        fill(base, small.image_size);
        auto image = color_image(VK_FORMAT_R32_UINT, 32, 32, 1, 1);
        const auto level = TexelLevel::of(small, 0);
        for (int n = 0; n < 2; ++n)
            assert(ring.upload(*level, 0, level_bytes(small, 0), TexelConversion::Raw, image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0));
        fail_staging = true;
        try { recorder.reserve_stage(2u << 20); assert(false); }
        catch (const Error &err) { assert(err.result == VK_ERROR_OUT_OF_DEVICE_MEMORY); }
        ring.take_stats();
        // 60 KiB fits only once the discarded 8 KiB is free.
        auto large = surface(0x1a, 1, 128, 120, 1, 1);
        fill(base, large.image_size);
        auto large_image = color_image(VK_FORMAT_R32_UINT, 128, 120, 1, 1);
        const auto large_level = TexelLevel::of(large, 0);
        assert(ring.upload(*large_level, 0, level_bytes(large, 0), TexelConversion::Raw, large_image,
                           VK_IMAGE_ASPECT_COLOR_BIT, 0, 0));
        const auto ring_stats = ring.take_stats();
        assert(ring_stats.ring_bytes && !ring_stats.overflow_bytes);
        recorder.finish(true);
    }
#endif
    std::printf("texel-pipe-parity: %u cases match, %llu KiB through the ring, %llu KiB overflow, %llu dispatches\n", cases,
                (unsigned long long)(stats.ring_bytes >> 10), (unsigned long long)(stats.overflow_bytes >> 10),
                (unsigned long long)stats.dispatches);
}

void strict_readback() {
    using namespace gx2::vk;
    const char *strict = std::getenv("RECOMP_VK_READBACK_STRICT");
    assert(strict && !std::strcmp(strict, "1"));
    assert(readback_reason_from("store_surface") == ReadbackReason::Export);
    assert(readback_reason_from("store_surfaces") == ReadbackReason::ProcessSave);
    assert(readback_reason_from("copy_depth_stencil") == ReadbackReason::CopyDepth);
    assert(readback_reason_from("reload_reconciled") == ReadbackReason::ReloadReconciled);
    assert(readback_reason_from("msaa_evict") == ReadbackReason::Internal);
    assert(readback_reason_from(nullptr) == ReadbackReason::Internal);
    assert(!std::strcmp(readback_reason_name(ReadbackReason::ReadImage), "read_image"));
    auto &device = display::open_vulkan().device;
    Recorder recorder(device);
    auto image = std::make_shared<Image>(device, VkExtent2D{4, 4});
    recorder.clear(image, {0, 1, 0, 1});
    constexpr uint64_t image_bytes = 4 * 4 * 4;
    const auto expect_green = [](const std::vector<uint8_t> &pixels) {
        assert(pixels.size() == image_bytes);
        for (size_t i = 0; i < pixels.size(); i += 4)
            assert(pixels[i] == 0 && pixels[i + 1] == 255 && pixels[i + 2] == 0 && pixels[i + 3] == 255);
    };
    const auto rejected = [](auto &&read) {
        try { read(); } catch (const std::logic_error &) { return true; }
        return false;
    };
    const std::array<std::byte, 16> words{};
    const auto storage = recorder.upload_data(words, 4);
    recorder.take_activity();
    expect_green(recorder.readback(image, ReadbackReason::Export));
    expect_green(recorder.readback(image, ReadbackReason::ReadImage));
    expect_green(recorder.readback(image, "store_surfaces"));
    {
        NoReadbackScope scope;
        assert(rejected([&] { recorder.readback(image, ReadbackReason::Internal); }));
        assert(rejected([&] { recorder.readback(image, ReadbackReason::Export); }));
        assert(rejected([&] { recorder.readback_plane(image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 4, "store_surface"); }));
        assert(rejected([&] { recorder.readback_storage(storage, words.size(), ReadbackReason::Internal); }));
        const std::array allowed{ReadbackReason::ReadImage};
        NoReadbackScope inner(allowed);
        expect_green(recorder.readback(image, ReadbackReason::ReadImage));
        assert(rejected([&] { recorder.readback(image, ReadbackReason::Capture); }));
    }
    {
        // Without strict mode a scope only logs.
        unsetenv("RECOMP_VK_READBACK_STRICT");
        NoReadbackScope scope;
        expect_green(recorder.readback(image, ReadbackReason::Capture));
        assert(recorder.readback_storage(storage, words.size(), ReadbackReason::Internal).size() == words.size());
        setenv("RECOMP_VK_READBACK_STRICT", "1", 1);
    }
    expect_green(recorder.readback(image, ReadbackReason::Internal));
    const auto activity = recorder.take_activity();
    const auto bytes = [&](ReadbackReason reason) { return activity.readback_reason_bytes[size_t(reason)]; };
    assert(bytes(ReadbackReason::Export) == image_bytes);
    assert(bytes(ReadbackReason::ReadImage) == 2 * image_bytes);
    assert(bytes(ReadbackReason::ProcessSave) == image_bytes);
    assert(bytes(ReadbackReason::Capture) == image_bytes);
    assert(bytes(ReadbackReason::Internal) == image_bytes + words.size());
    uint64_t total = 0;
    for (auto value : activity.readback_reason_bytes) total += value;
    assert(total == activity.readback_bytes);
    std::printf("strict-readback: scoped readbacks rejected, explicit Export/ReadImage allowed\n");
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "hardware-profile")) {
        check_hardware_profile();
        return 0;
    }
    bool async = argc == 2 && (!strcmp(argv[1], "async") || !strcmp(argv[1], "async-full") ||
                             !strcmp(argv[1],"prewarm-seed") || !strcmp(argv[1],"prewarm-hit") ||
                             !strcmp(argv[1],"prewarm-priority") || !strcmp(argv[1],"prewarm-capture") || !strcmp(argv[1],"prepared-shaders") || !strcmp(argv[1],"stopgap-pipelines") ||
                             !strcmp(argv[1],"async-shader-failure") || !strcmp(argv[1],"offset-target-readback"));
    bool icon_test = argc == 2 && (!strcmp(argv[1], "async") || !strcmp(argv[1], "sync-icon"));
    if (async) unsetenv("RECOMP_LATTE_SYNC_SHADERS");
    else setenv("RECOMP_LATTE_SYNC_SHADERS","1",1);
    setenv("RECOMP_LATTE_CACHE_DIR","",0);
    if (argc == 2 && !strcmp(argv[1],"prewarm-hit")) setenv("RECOMP_VK_TEST_SMALL_CACHE","1",1);
    formats_and_indices();
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    if (argc == 2 && !strcmp(argv[1],"prewarm-device-failure")) {
        struct StartupFailure {};
        std::thread request([] {
            try {
                display::open_vulkan([](gx2::vk::Device &device) {
                    gx2::vk::PipelineArchive::prefetch(device,0);
                    throw StartupFailure{};
                });
                assert(false);
            } catch (const StartupFailure &) {}
        });
        int status = display::run();
        request.join();
        assert(status == 1 && display::validation_results().clean());
        return 0;
    }
    Process process;
    if (argc == 2 && (!strcmp(argv[1],"surface-cache") || !strcmp(argv[1],"bucket-cache") ||
                     !strcmp(argv[1],"foreground-completion") || !strcmp(argv[1],"foreground-msaa") ||
                     !strcmp(argv[1],"foreground-free-area-discard") || !strcmp(argv[1],"tiled-texture-upload") ||
                     !strcmp(argv[1],"tbdr-render-passes") || !strcmp(argv[1],"dirty-texture-levels") ||
                     !strcmp(argv[1],"depth-array-views") || !strcmp(argv[1],"draw-address-lookups") ||
                     !strcmp(argv[1],"tracked-arena") || !strcmp(argv[1],"lazy-uniform-invalidation") || !strcmp(argv[1],"hot-page-disarmament") || !strcmp(argv[1],"staged-guest-read") || !strcmp(argv[1],"tiered-sync-uffd") || !strcmp(argv[1],"tiling-parity") || !strcmp(argv[1],"texel-pipe-parity") ||
                     !strcmp(argv[1],"fragment-texture-slots") || !strcmp(argv[1],"conformance"))) {
        ram = static_cast<uint8_t *>(mmap(nullptr,uint64_t{1}<<32,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
        assert(ram != MAP_FAILED);
    }
    process.mem = ram;
    procs.push_back(&process);
#ifdef GX2_TEST_WRAP_PIPELINE
    unsigned before_shutdown = 0;
#endif
    std::thread render([&] {
        ProcessScope scope(&process);
        // CALL_FS then POS0 export from R1, with z=0 and w=1.
        gpu_word(vs + 4, 0x13u << 23);
        gpu_word(vs + 8, 60 | 1 << 13 | 1 << 15);
        gpu_word(vs + 12, (0x28u << 23) | (1u << 21) | 1 << 3 | 4 << 6 | 5 << 9);
        // One VTX clause, fetch XY float from vertex resource 160.
        gpu_word(fs, 2);
        gpu_word(fs + 4, (2u << 23) | (1u << 21));
        gpu_word(fs + 16, 160 << 8);
        gpu_word(fs + 20, (0x1Eu << 22) | 1 << 12 | 4 << 15 | 5 << 18);
        gpu_word(fs + 24, 2u << 16);
        unsigned n = 0;
        for (float pos : {-1.f,-1.f, 3.f,-1.f, -1.f,3.f}) st32(positions + 4*n++, std::bit_cast<uint32_t>(pos));
        const auto draw_sink = argc == 2 && !strcmp(argv[1],"conformance") ? conformance::replay_draw : latte::render_draw;
        latte::Processor cp(mapped_memory, [] { return uint64_t(0); }, draw_sink, latte::invalidate_textures,
                            latte::wait_work,latte::sample_occlusion,nullptr,nullptr,latte::invalidate_texture_cache);
        cp.write(0x287A0, 255);
        cp.write(0x2823C, UINT32_MAX);
        if (argc == 2 && !strcmp(argv[1], "null-export")) {
            null_export(cp);
            display::quit(0);
            return;
        }
        if (icon_test) {
            one_shot_icon(cp,async);
            printf("latte_gpu_test: %s one-shot icon, guest program overwrite and first flip passed\n", async ? "async" : "sync");
            display::quit(0);
            return;
        }
        if (argc == 2 && std::string_view(argv[1]) != "async-full") {
            std::string_view name = argv[1];
            if (name == "surface-cache" || name == "bucket-cache") foreground_cache(cp,name == "bucket-cache");
            else if (name == "srgb-resolve" || name == "srgb-scan") srgb_msaa(cp,name == "srgb-scan");
            else if (name == "degamma-srgb") degamma_srgb(cp);
            else if (name == "cpu-target-write" || name == "cpu-target-same-value")
                cpu_target_write(cp,name == "cpu-target-same-value");
            else if (name.starts_with("offset-target-"))
                offset_target_alias(cp,name);
            else if (name == "target-format-alias") target_format_alias(cp);
            else if (name == "global-uniform-sync") global_uniform_sync(cp);
            else if (name == "guest-thread-invalidate") guest_thread_invalidate(cp);
            else if (name == "cpu-restored-byte") cpu_restored_byte(cp);
            else if (name == "cpu-target-rebind") cpu_target_rebind(cp);
            else if (name == "unannounced-cpu-write") unannounced_cpu_write(cp);
            else if (name == "subpage-cpu-write") subpage_cpu_write(cp);
            else if (name == "shared-page-layers") shared_page_layers();
            else if (name == "shared-page-cpu-write") shared_page_cpu_write(cp);
            else if (name == "adjacent-target-store") adjacent_target_store(cp);
            else if (name == "shrunk-target-coverage") shrunk_target_coverage();
            else if (name == "foreground-free-area-discard") foreground_free_area_discard(cp);
            else if (name == "release-exited-process") release_exited_process(cp);
            else if (name == "stream-statistics") stream_statistics(cp);
            else if (name == "stream-out-gpu-resident") stream_out_gpu_resident();
            else if (name == "async-stream-capture") async_stream_capture();
            else if (name == "bounded-target-hash" || name == "coalesced-target-scan") bounded_target_hash(name == "coalesced-target-scan");
            else if (name == "replaced-target-mips" || name == "remapped-target-mips")
                replaced_target_mips(name == "remapped-target-mips");
            else if (name == "retained-target-pages") retained_target_pages();
            else if (name == "render-to-mip") { render_to_mip(); replaced_mip_level(false); replaced_mip_level(true); }
            else if (name == "cube-mips") {
                cube_mips(false);
                cube_mips(true);
                cube_direct_faces();
                cube_direct_draws();
            }
            else if (name == "cube-map-reuse") cube_map_reuse();
            else if (name == "cube-redraw") cube_redraw(cp);
            else if (name == "cube-array") cube_array();
            else if (name == "cube-view-types") hw::cube_view_types();
            else if (name == "alpha-compare") { hw::AluRig rig; hw::alpha_compare(rig); assert(rig.raster.take_counts().pipelines == 2); }
            else if (name == "stopgap-pipelines") hw::stopgap_pipelines();
            else if (name == "array-slice-2d-view") array_slice_2d_view();
            else if (name == "depth-clear-layers") { depth_clear_layers(1); depth_clear_layers(16); depth_clear_layers(1,true); }
            else if (name == "depth-array-views") {
                target_array_views(true);
                shadow_draws();
                depth_component_maps();
                shadow_border_colors();
                swizzled_border_kinds();
                depth_as_r16();
                cropped_depth_order();
            }
            else if (name == "color-array-views") { target_array_views(false); texel_reinterpret_gpu(); mip_texel_reinterpret_gpu(); depth_sampled_as_color(); }
            else if (name == "sparse-color-exports") sparse_color_exports(cp);
            else if (name == "polygon-offset") polygon_offset(cp);
            else if (name == "masked-target-store") masked_target_store();
            else if (name == "cpu-overlap-write") cpu_overlap_write(cp);
            else if (name == "cpu-surface-copy" || name == "gpu-surface-copy") copy_drawn_target(cp,name == "gpu-surface-copy");
            else if (name == "narrow-mip-copy") copy_narrow_mip();
            else if (name == "tiled-texture-upload") tiled_texture_upload();
            else if (name == "dirty-texture-levels") dirty_texture_levels();
            else if (name == "device-capabilities") device_capabilities();
            else if (name == "tiling-parity") tiling_parity();
            else if (name == "texel-pipe-parity") texel_pipe_parity();
            else if (name == "depth-transcode") depth_transcode_matrix();
            else if (name == "strict-readback") strict_readback();
            else if (name == "color-resolve") color_resolve(cp);
            else if (name == "depth-readback" || name == "msaa-depth-readback") depth_readback(name == "msaa-depth-readback");
            else if (name == "depth-clear-words" || name == "foreground-depth-words")
                depth_clear_words(cp,name == "foreground-depth-words");
            else if (name == "geometry-rewrites") { geometry_uploads(); geometry_rewrites(); geometry_eviction(false); geometry_eviction(true); }
            else if (name == "geometry-tracking") { geometry_tracking(); geometry_static_epoch(); }
            else if (name == "geometry-key-hash") geometry_key_hash();
#ifdef GX2_TEST_WRAP_PIPELINE
            else if (name == "small-target-tiling") small_target_tiling();
#endif
            else if (name == "depth-allocation-failure") depth_allocation_failure();
            else if (name == "depth-clear-faults") depth_clear_faults();
            else if (name == "depth-clear-baseline" || name == "depth-clear-baseline-overlap")
                depth_clear_baseline(name == "depth-clear-baseline-overlap");
            else if (name == "depth-clear-submission-order") depth_clear_submission_order();
            else if (name == "layered-depth-reconcile-clear") layered_depth_reconcile_clear();
            else if (name == "db-clear-discards-reload") db_clear_discards_reload(cp);
            else if (name == "by-level-mip-uploads") by_level_mip_uploads();
            else if (name == "depth-copy-shared-page") {
                depth_copy_shared_page();
                depth_copy_gpu();
                tiled_depth_copy_gpu();
                tiled_d16_copy_gpu();
                layered_depth_discard();
                array_prefix_samples();
                dim1_dim5_pingpong();
                mem1_reshape();
                per_layer_reload();
                color_discard_reloads();
                reinterpret_reads_together();
            }
            else if (name == "store-races-cpu-writes") store_races_cpu_writes();
            else if (name == "depth-clear-replaced-target") depth_clear_replaced_target(cp);
            else if (name == "foreground-surfaces") foreground_surfaces();
            else if (name == "foreground-msaa-raw-depth") foreground_msaa_raw_depth();
            else if (name == "foreground-msaa") foreground_msaa(cp);
            else if (name == "hle-saved-frames") hle_saved_frames();
            else if (name == "draw-address-lookups") draw_address_lookups(cp);
            else if (name == "osscreen") osscreen();
            else if (name == "render-scale") render_scale(cp);
            else if (name == "anisotropy") anisotropic_samplers();
            else if (name == "wireframe") wireframe_view(cp);
            else if (name == "draw-mask") draw_mask(cp);
            else if (name == "scaled-depth") { scaled_depth(); native_shadow_maps(); }
            else if (name == "fetch-formats") { fetch_formats(); fetch_shader_slots(); }
            else if (name == "dirty-draw") {
#ifdef GX2_TEST_WRAP_PIPELINE
                dynamic_state_calls();
#endif
                hw::dirty_draw();
                hw::texture_range_invalidation();
                hw::stream_out_fast_paths();
                hw::fast_program_views();
                hw::alternating_materials();
                hw::bounded_texture_invalidation();
                hw::static_sample_epoch();
                hw::scoped_target_coverage_invalidation();
                hw::texture_overwrite_renaming();
                hw::static_geometry_epoch_fast_path();
                hw::soft_border_skip();
                hw::alpha_to_mask();
            }
            else if (name == "long-draw-batch") long_draw_batch();
            else if (name == "fragment-texture-slots") fragment_texture_slots();
            else if (name == "blend-switch") blend_switch();
            else if (name == "initial-color-clear") initial_color_clear();
            else if (name == "tbdr-render-passes") tbdr_render_passes();
            else if (name == "tbdr-extended") tbdr_extended();
            else if (name == "inline-uniform-blocks") { inline_uniform_blocks(); ubo_range_invalidation(); staged_constant_dedup(); }
            else if (name == "cube-address-fold") cube_address_fold();
            else if (name == "raster-registers") raster_registers();
            else if (name == "signed-viewport") signed_viewport(cp);
            else if (name == "shadow-lod-ops") shadow_lod_ops();
            else if (name == "hardware-measurements") hardware_measurements(cp);
            else if (name == "exact-muladd") hw::muladd_dot_rounding();
            else if (name == "conformance") {
                const char *suite = getenv("RECOMP_CONFORMANCE_SUITE"), *result = getenv("RECOMP_CONFORMANCE_RESULT");
                assert(suite && result);
                conformance::run(cp,suite,result,getenv("RECOMP_CONFORMANCE_NOTES"),
                                 getenv("RECOMP_CONFORMANCE_CONSOLE"));
            }
            else if (name == "tracked-arena") tracked_arena();
            else if (name == "ordered-texture-watches") ordered_texture_watches();
            else if (name == "lazy-uniform-invalidation") lazy_uniform_invalidation();
            else if (name == "scoped-target-coverage") hw::scoped_target_coverage_invalidation();
            else if (name == "texture-overwrite-renaming") hw::texture_overwrite_renaming();
            else if (name == "static-geometry-epoch") hw::static_geometry_epoch_fast_path();
            else if (name == "hot-page-disarmament") hot_page_disarmament();
            else if (name == "staged-guest-read") staged_guest_read();
            else if (name == "tiered-sync-uffd") tiered_sync_uffd();
            else if (name == "tracked-page-ranges") tracked_page_ranges();
            else if (name == "cpu-scan-after-draw" || name == "cpu-scan-reuse")
                cpu_scan_after_draw(cp,name == "cpu-scan-reuse");
            else if (name == "stream-capture" || name == "geometry-rings" || name == "geometry-high-ring") {
                if (name == "geometry-high-ring") gx2::vk::frame_stats.enabled = true;
                draw(cp,false);
                if (name == "stream-capture") stream_capture(cp);
                else geometry_rings(cp,name == "geometry-high-ring");
            }
#ifdef GX2_TEST_WRAP_PIPELINE
            else if (name == "shader-failure" || name == "async-shader-failure") shader_failure(cp);
            else if (name == "discarded-recording") {
                discarded_recording();
                copy_pixels_batch();
                tight_feedback_snapshot();
                scaled_recording();
            }
            else if (name == "discarded-ownership") discarded_ownership();
            else if (name == "discarded-face-redraw") discarded_face_redraw();
            else if (name == "interrupted-flush") interrupted_flush(cp);
            else if (name == "ordered-crops") ordered_crops(cp);
            else if (name == "completion-event") completion_event();
            else if (name == "occlusion-event") occlusion_event(cp);
            else if (name == "async-occlusion") {
                async_occlusion();
                batched_occlusion();
            }
            else if (name == "pipeline-libraries") pipeline_libraries(cp);
            else if (name == "program-retention") program_retention(cp);
            else if (name == "clip-control") clip_control(cp);
            else if (name == "prewarm-disabled") {
                static const RecompBundle bundle{};
                process.bundle = &bundle;
                auto &renderer = gx2::renderer();
                auto &device = display::open_vulkan().device;
                gx2::vk::PipelineArchive archive(device,0);
                assert(!archive.enabled() && !archive.take_prefetched(device));
                renderer.prepare_startup();
            }
            else if (name == "prewarm-seed" || name == "prewarm-hit") startup_precompile(cp,name == "prewarm-hit");
            else if (name == "prewarm-priority") prewarm_priority();
            else if (name == "prewarm-capture") prewarm_capture();
            else if (name == "prepared-shaders") prepared_shaders();
            else if (name == "archive-size") check_archive_size(display::open_vulkan().device);
            else if (name == "occlusion-reset") occlusion_reset(cp);
            else if (name == "occlusion-unavailable") occlusion_unavailable(cp);
            else if (name == "pending-shutdown-write" || name == "shutdown-owner") pending_shutdown_write();
            else if (name == "foreground-completion") foreground_completion();
            else if (name == "pending-shutdown") {
                before_shutdown = render_scopes;
                submit_triangle(cp,true,0,target,false);
                assert(render_scopes == before_shutdown);
            }
            else if (name == "shutdown-tracked-watches") {
                // Leave a replaced color target in previous_colors during drain() and an
                // orphaned depth clear watch in depth_clears during ~Resources().
                auto depth = fixture_surface(0x1c000,0x0e);
                gx2::renderer().clear_depth_words(depth,0x3f800000);
                gx2::renderer().swap();
                for (int i = 0; i < 6; ++i) gx2::renderer().swap();
                gx2::renderer().invalidate(gx2::kInvalidateCpu,depth.image,depth.image_size);
                // Replace a committed color target with a different format in an unsubmitted recording.
                submit_triangle(cp,true,0,target,false);
                gx2::renderer().submit_work(true);
                for (int i = 0; i < 6; ++i) gx2::renderer().swap();
                auto alias = fixture_surface(target,0x19);
                gx2::ColorBuffer cb{};
                cb.surface = alias;
                *host<gx2::ColorBuffer>(0x8000) = cb;
                const float clear_rgba[4]{0,0,1,1};
                gx2::renderer().clear_color(0x8000,clear_rgba);
            }
#endif
            else assert(false);
            display::quit(0);
            return;
        }
        backed_texture_view();
        texture_alias_reuse();
        geometry_uploads();
        dual_source(cp);
        consecutive_draws(cp);
#ifdef GX2_TEST_WRAP_PIPELINE
        canonical_pipeline_key(cp,async);
        non_finite_viewport(cp);
#endif
        // COLOR_INVALID disables CB0 even when its channel mask and base are set.
        submit(cp, {0x28040/4, target >> 8, 0x280A0/4, 0x02007000, 0x28238/4, 15,
                    0x28800/4, 0x80, 0xC0012D00, 3, 2});
        const auto &features = latte::feature_stats().features;
        assert(!features.contains({"no attachment", 0x02007000}));
        // A requested color target with a missing base still reports an error.
        submit(cp, {0x28040/4, 0, 0x280A0/4, 0x1A << 2, 0xC0012D00, 3, 2});
        assert(features.at({"no attachment", 0x1A << 2}) == 1);
        draw(cp, false);
        // Equal-length immediate packets can carry different triangles, including an odd final index.
        for (uint32_t type : {4u, 9u, 1u}) {
            auto commands = triangle_commands(true);
            commands.resize(commands.size() - 3);
            commands.insert(commands.end(), {0xC0002A00, type});
            if (type == 4) commands.insert(commands.end(), {0xC0032E00, 3, 1, 0x10000, 0xFFFF0001});
            else commands.insert(commands.end(), {0xC0042E00, 3, 1, 0, 1, 1});
            submit(cp, commands);
            auto image = display::flip(tls_process).images[display::kTv];
            assert(gx2::renderer().read_image(image).at(0) == 255);
            commands.back() += 1;
            submit(cp, commands);
            image = display::flip(tls_process).images[display::kTv];
            assert(gx2::renderer().read_image(image).at(1) == 255);
            draw(cp, false);
        }
        submit(cp, {0xC0002A00, 0}, false);
        // CB_SHADER_MASK suppresses the new green channel. Disabling RT0 in
        // CB_SHADER_CONTROL then preserves that result on the next export.
        gpu_word(ps + 4,(0x28u << 23) | (1u << 21) | 4 | (5 << 3) | (4 << 6) | (5 << 9));
        submit(cp,{0x2823C/4,1,0xC0012D00,3,2});
        auto pixel = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixel[0] == 0 && pixel[1] == 0 && pixel[3] == 255);
        submit(cp,{0x2823C/4,UINT32_MAX,0x287A0/4,0,0xC0012D00,3,2});
        pixel = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixel[0] == 0 && pixel[1] == 0 && pixel[3] == 255);
        cp.write(0x287A0,255);
        draw(cp,false);
        uint16_t triangle[] = {0,1,2};
        memcpy(ram+0x4700,triangle,sizeof triangle);
        gpu_word(ps+4,(0x28u << 23) | (1u << 21) | 4 | (5 << 3) | (4 << 6) | (5 << 9));
        submit(cp,{0xC0002A00,0,0xC0032B00,0x4700,0,3,0});
        for (int i=0; i<2; ++i) submit(cp,{0xC0032B00,0x4700,0,3,0});
        pixel = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixel[0] == 0 && pixel[1] == 255);
        // Reusing the same index address for a degenerate triangle must leave
        // the old green image intact even with a red fragment export.
        memset(ram+0x4700,0,sizeof triangle);
        gpu_word(ps+4,(0x28u << 23) | (1u << 21) | 5 | (4 << 3) | (4 << 6) | (5 << 9));
        submit(cp,{0xC0032B00,0x4700,0,3,0});
        pixel = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixel[0] == 0 && pixel[1] == 255);
        // The index address rounds down before its range check, so indices ending at the end of
        // guest memory draw from an odd address.
        memcpy(ram+sizeof low_ram-sizeof triangle,triangle,sizeof triangle);
        submit(cp,{0xC0032B00,uint32_t(sizeof low_ram-sizeof triangle+1),0,3,0});
        pixel = gx2::renderer().read_image(display::flip(tls_process).images[display::kTv]);
        assert(pixel[0] == 255 && pixel[1] == 0);
        draw(cp,false);
        // The right edge bisects a column of pixels. Its samples resolve to a mix of red and green.
        st32(positions, std::bit_cast<uint32_t>(-4.f));
        st32(positions + 8, std::bit_cast<uint32_t>(-0.03125f));
        st32(positions + 16, std::bit_cast<uint32_t>(-0.03125f));
        draw(cp, true, 2);
        st32(positions, std::bit_cast<uint32_t>(-1.f));
        st32(positions + 8, std::bit_cast<uint32_t>(3.f));
        st32(positions + 16, std::bit_cast<uint32_t>(-1.f));
        sample_edge(cp);
        draw(cp, false);
        unsupported_shader(cp);
        stream_capture(cp);
        geometry_rings(cp);
        // Quads and derivatives are in host pixels, so only native size gives the guest's.
        if (gx2::vk::render_scale() == 1) whole_quad_gradient(cp);
        front_face_input(cp);
        jump(cp);
        high_multiply(cp);
        shader_loop(cp);
        subroutines(cp);
        shader_constants(cp);
        point(cp);
        mesh_overwrite(cp);
        instanced(cp);
        rectangle(cp);
        osscreen();
        puts("Vulkan CP draw, fetch, textures, geometry, stream out, control flow, MSAA, depth, stencil and OSScreen passed");
        display::quit(0);
    });
    int status = display::run();
    render.join();
    shutdown_owner_teardown = true;
    gx2::shutdown_renderer(gpu);
#ifdef GX2_TEST_WRAP_PIPELINE
    if (argc == 2 && !strcmp(argv[1],"pending-shutdown")) assert(render_scopes > before_shutdown);
    if (argc == 2 && (!strcmp(argv[1],"pending-shutdown-write") || !strcmp(argv[1],"shutdown-owner"))) {
        ProcessScope scope(&process);
        assert(ld64(shutdown_address) == 0x31);
        shutdown_cp.reset();
    }
#endif
    display::close();
    const auto &results = display::validation_results();
    if (argc == 2 && !strcmp(argv[1], "null-export") && !results.unused_exports) return 1;
    if (!results.clean()) return 1;
    if (ram != low_ram) munmap(ram,uint64_t{1}<<32);
    return status;
}
