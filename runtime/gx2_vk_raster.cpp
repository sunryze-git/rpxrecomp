#include "gx2_vk_raster.h"
#include "clock.h"
#include "frame_timeline.h"
#include "gx2_fetch.h"
#include "gx2_flat_map.h"
#include "gx2_vk_debug.h"
#include "gx2_vk_plan.h"
#include "gx2_vk_prewarm.h"
#include "gx2_vk_scale.h"
#include "host_cores.h"
#include "latte_cp.h"
#include "latte_indices.h"
#include <SDL3/SDL_timer.h>
#include <bit>
#include <cassert>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <numeric>
#include <set>
#include <utility>

namespace gx2::vk {
namespace {
struct SchedUnlockGuard {
    void (*relock)(bool) = nullptr;
    bool had_lock = false;
    SchedUnlockGuard() {
        const auto hooks = sched_lock_hooks();
        if (hooks.unlock_raw && hooks.relock_raw) {
            had_lock = hooks.unlock_raw();
            if (had_lock) relock = hooks.relock_raw;
        }
    }
    ~SchedUnlockGuard() {
        if (had_lock && relock) relock(true);
    }
    SchedUnlockGuard(const SchedUnlockGuard &) = delete;
    SchedUnlockGuard &operator=(const SchedUnlockGuard &) = delete;
};

inline uint64_t hash_bytes_fast(const void *data, size_t bytes) noexcept {
    const auto *p = static_cast<const uint8_t *>(data);
    uint64_t h0 = 14695981039346656037ull ^ bytes;
    uint64_t h1 = 0x9E3779B97F4A7C15ull;
    size_t i = 0;
    for (; i + 16 <= bytes; i += 16) {
        uint64_t v0, v1;
        std::memcpy(&v0, p + i, 8);
        std::memcpy(&v1, p + i + 8, 8);
        h0 = (h0 ^ v0) * 0x9E3779B97F4A7C15ull;
        h1 = (h1 ^ v1) * 0xBF58476D1CE4E5B9ull;
    }
    if (i + 8 <= bytes) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        h0 = (h0 ^ v) * 0x9E3779B97F4A7C15ull;
        i += 8;
    }
    if (i + 4 <= bytes) {
        uint32_t v;
        std::memcpy(&v, p + i, 4);
        h1 = (h1 ^ v) * 0xBF58476D1CE4E5B9ull;
        i += 4;
    }
    for (; i < bytes; ++i) h0 = (h0 ^ p[i]) * 1099511628211ull;
    uint64_t h = h0 ^ (h1 >> 17) ^ (h1 << 31);
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBull;
    return h ^ (h >> 31);
}

inline uint64_t hash_u64_2(const void *data) noexcept {
    uint64_t v0, v1;
    std::memcpy(&v0, data, 8);
    std::memcpy(&v1, static_cast<const uint8_t *>(data) + 8, 8);
    uint64_t h = (v0 * 0x9E3779B97F4A7C15ull) ^ (v1 * 0xBF58476D1CE4E5B9ull);
    h ^= h >> 30;
    h *= 0x94D049BB133111EBull;
    return h ^ (h >> 31);
}

inline uint64_t hash_stage_data(const abi::StageData &d) noexcept {
    static_assert(sizeof(abi::StageData) == 64 || sizeof(abi::StageData) % 16 == 0);
    const auto *p = reinterpret_cast<const uint64_t *>(&d);
    constexpr size_t n = sizeof(abi::StageData) / 8;
    uint64_t h0 = 0x9E3779B97F4A7C15ull, h1 = 0xBF58476D1CE4E5B9ull;
    for (size_t i = 0; i < n; i += 2) {
        h0 = (h0 ^ p[i]) * 0x9E3779B97F4A7C15ull;
        h1 = (h1 ^ p[i + 1]) * 0xBF58476D1CE4E5B9ull;
    }
    uint64_t h = h0 ^ (h1 >> 17) ^ (h1 << 31);
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ull;
    return h ^ (h >> 29);
}

constexpr uint32_t kDim1Raw = __builtin_bswap32(1u);
constexpr uint32_t kDim6Raw = __builtin_bswap32(6u);
constexpr uint32_t kDim7Raw = __builtin_bswap32(7u);
constexpr uint32_t kDefaultMapRaw = __builtin_bswap32(0x00010203u);

inline bool same_surface_raw(const Surface &a, const Surface &b) noexcept {
    if (a.image.raw != b.image.raw || a.format.raw != b.format.raw || a.width.raw != b.width.raw ||
        a.height.raw != b.height.raw || a.pitch.raw != b.pitch.raw || a.image_size.raw != b.image_size.raw ||
        a.dim.raw != b.dim.raw || a.depth.raw != b.depth.raw || a.aa.raw != b.aa.raw ||
        a.tile_mode.raw != b.tile_mode.raw || a.swizzle.raw != b.swizzle.raw || a.mip_levels.raw != b.mip_levels.raw ||
        a.mipmap_size.raw != b.mipmap_size.raw || a.mipmaps.raw != b.mipmaps.raw)
        return false;
    return !a.mipmap_size.raw || std::memcmp(a.mip_offsets, b.mip_offsets, sizeof(a.mip_offsets)) == 0;
}

inline bool same_stage_data(const abi::StageData &a, const abi::StageData &b) noexcept {
    static_assert(sizeof(abi::StageData) % 8 == 0);
    const auto *pa = reinterpret_cast<const uint64_t *>(&a);
    const auto *pb = reinterpret_cast<const uint64_t *>(&b);
    constexpr size_t n = sizeof(abi::StageData) / 8;
    for (size_t i = 0; i < n; ++i)
        if (pa[i] != pb[i]) return false;
    return true;
}

inline bool same_u32_slice(const uint32_t *a, const uint32_t *b, uint32_t n) noexcept {
    uint32_t i = 0;
    for (; i + 2 <= n; i += 2) {
        uint64_t va, vb;
        std::memcpy(&va, a + i, 8);
        std::memcpy(&vb, b + i, 8);
        if (va != vb) return false;
    }
    return i == n || a[i] == b[i];
}

inline bool same_draw_state(const DrawState &a, const DrawState &b) noexcept {
    auto sf = [](float x, float y) { return std::bit_cast<uint32_t>(x) == std::bit_cast<uint32_t>(y); };
    if (a.color_count != b.color_count || a.cull != b.cull || a.front_face != b.front_face ||
        a.primitive != b.primitive || a.depth_test != b.depth_test || a.depth_write != b.depth_write ||
        a.stencil_test != b.stencil_test || a.depth_bias != b.depth_bias ||
        (a.depth_test && a.depth_compare != b.depth_compare) || a.alpha_to_coverage != b.alpha_to_coverage ||
        a.depth_clamp != b.depth_clamp || a.depth_clip_neg1_to_1 != b.depth_clip_neg1_to_1 ||
        a.provoking_last != b.provoking_last || a.mask_samples != b.mask_samples || a.sample_mask != b.sample_mask ||
        a.logic_op_enable != b.logic_op_enable || (a.logic_op_enable && a.logic_op != b.logic_op) ||
        a.scissor.offset.x != b.scissor.offset.x || a.scissor.offset.y != b.scissor.offset.y ||
        a.scissor.extent.width != b.scissor.extent.width || a.scissor.extent.height != b.scissor.extent.height ||
        !sf(a.viewport.x, b.viewport.x) || !sf(a.viewport.y, b.viewport.y) || !sf(a.viewport.width, b.viewport.width) ||
        !sf(a.viewport.height, b.viewport.height) || !sf(a.viewport.minDepth, b.viewport.minDepth) ||
        !sf(a.viewport.maxDepth, b.viewport.maxDepth) || !sf(a.line_width, b.line_width) ||
        (a.depth_bias && (a.absolute_bias != b.absolute_bias || !sf(a.bias_constant, b.bias_constant) ||
                          !sf(a.bias_clamp, b.bias_clamp) || !sf(a.bias_slope, b.bias_slope))) ||
        (a.uses_blend_constants() && std::memcmp(a.constants, b.constants, sizeof(a.constants)) != 0))
        return false;
    auto ss = [](const VkStencilOpState &x, const VkStencilOpState &y) {
        return x.failOp == y.failOp && x.passOp == y.passOp && x.depthFailOp == y.depthFailOp &&
               x.compareOp == y.compareOp && x.compareMask == y.compareMask && x.writeMask == y.writeMask &&
               x.reference == y.reference;
    };
    if (a.stencil_test && (!ss(a.front, b.front) || !ss(a.back, b.back))) return false;
    for (uint32_t i = 0; i < a.color_count; ++i) {
        if (a.color_blend_enable[i] != b.color_blend_enable[i] || a.color_write_mask[i] != b.color_write_mask[i])
            return false;
        if (a.color_blend_enable[i] &&
            std::memcmp(&a.color_blend_equation[i], &b.color_blend_equation[i], sizeof(VkColorBlendEquationEXT)) != 0)
            return false;
    }
    return true;
}

inline bool float_color(VkFormat format) noexcept {
    switch (format) {
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_R32G32B32A32_SFLOAT:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32: return true;
    default: return false;
    }
}

// Whether the written channels get the same value with blending off. Enabled blending makes some drivers give up
// early depth optimizations even then. Float targets keep it, because adding ZERO * destination turns -0 into +0.
inline bool blend_is_noop(const VkColorBlendEquationEXT &eq, VkFormat format, uint32_t mask) noexcept {
    if (float_color(format)) return false;
    const auto copies = [](VkBlendFactor src, VkBlendFactor dst, VkBlendOp op) {
        return src == VK_BLEND_FACTOR_ONE && dst == VK_BLEND_FACTOR_ZERO && op == VK_BLEND_OP_ADD;
    };
    return (!(mask & 7u) || copies(eq.srcColorBlendFactor, eq.dstColorBlendFactor, eq.colorBlendOp)) &&
           (!(mask & 8u) || copies(eq.srcAlphaBlendFactor, eq.dstAlphaBlendFactor, eq.alphaBlendOp));
}

inline bool same_pipeline_state(const PipelineState &a, const PipelineState &b, bool eds3_blend) noexcept {
    if (a.color_count != b.color_count || a.depth != b.depth || a.stencil != b.stencil || a.samples != b.samples ||
        a.primitive != b.primitive || a.logic != b.logic || a.remap_z != b.remap_z || a.clamp_z != b.clamp_z ||
        a.provoking_last != b.provoking_last || a.sample_shading != b.sample_shading || a.alpha_test != b.alpha_test ||
        a.sample_mask != b.sample_mask || a.alpha_to_coverage != b.alpha_to_coverage ||
        a.vs_soft_border != b.vs_soft_border || a.ps_textures != b.ps_textures || a.wireframe != b.wireframe)
        return false;
    for (uint32_t i = 0; i < a.color_count; ++i) {
        if (eds3_blend) {
            if (a.colors[i].format != b.colors[i].format) return false;
        } else {
            if (a.colors[i] != b.colors[i]) return false;
        }
    }
    return true;
}

class Compiler {
    using Task = std::function<void()>;
    struct Pool {
        std::mutex lock;
        std::condition_variable ready;
        std::deque<Task> queue;
        // Jobs that wait until the queue is empty, by ticket.
        std::map<size_t, Task> prewarms;
        size_t tickets{};
        bool stopping{};
        std::vector<std::thread> workers;
        explicit Pool(unsigned count) {
            workers.reserve(count);
            for (unsigned i = 0; i < count; ++i) {
                workers.emplace_back([this] {
                    host_cores::use_all();
                    std::unique_lock guard(lock);
                    for (;;) {
                        ready.wait(guard, [&] { return !queue.empty() || !prewarms.empty() || stopping; });
                        Task task;
                        if (!queue.empty()) {
                            task = std::move(queue.front());
                            queue.pop_front();
                        } else {
                            if (prewarms.empty()) return;
                            task = std::move(prewarms.extract(prewarms.begin()).mapped());
                        }
                        guard.unlock();
                        task();
                        guard.lock();
                    }
                });
            }
        }
        ~Pool() {
            {
                std::lock_guard guard(lock);
                stopping = true;
            }
            ready.notify_all();
            for (auto &w : workers) w.join();
        }
        void post(Task fn) {
            {
                std::lock_guard guard(lock);
                queue.emplace_back(std::move(fn));
            }
            ready.notify_one();
        }
        size_t prewarm(Task fn) {
            std::unique_lock guard(lock);
            const auto id = ++tickets;
            prewarms.emplace(id, std::move(fn));
            guard.unlock();
            ready.notify_one();
            return id;
        }
    };
    // Jobs in either pool can post to the other, so both must be idle before one is destroyed.
    std::atomic<size_t> unfinished{};
    Pool bg_pool;
    Pool fast_pool;

public:
    // Draw jobs have their own workers. Idle jobs wait until no background job is queued.
    enum class Priority { Draw, Background, Idle };
    Compiler()
        : bg_pool(std::thread::hardware_concurrency() >= 8 ? 2u : 1u),
          fast_pool(std::clamp(std::thread::hardware_concurrency() / 2, 2u, 6u)) {}
    ~Compiler() {
        for (size_t n; (n = unfinished.load()) != 0;) unfinished.wait(n);
    }

    void post(std::function<void()> fn, Priority priority = Priority::Draw) {
        unfinished.fetch_add(1);
        auto job = [this, fn = std::move(fn)] {
            fn();
            if (unfinished.fetch_sub(1) == 1) unfinished.notify_all();
        };
        if (priority == Priority::Idle) bg_pool.prewarm(std::move(job));
        else (priority == Priority::Background ? bg_pool : fast_pool).post(std::move(job));
    }
    // Increasing tickets keep archive order and let a draw claim a queued build.
    size_t prewarm(Task fn) { return fast_pool.prewarm(std::move(fn)); }
    void promote(size_t id) {
        std::lock_guard guard(fast_pool.lock);
        auto it = fast_pool.prewarms.find(id);
        if (it == fast_pool.prewarms.end()) return; // A worker has already claimed it.
        fast_pool.queue.emplace_back(std::move(it->second));
        fast_pool.prewarms.erase(it);
    }
    void parallel(std::function<void()> vertex, std::function<void()> fragment) {
        // A worker must never wait for work still queued on its own pool.
        struct Job {
            std::once_flag once;
            std::packaged_task<void()> task;
            void run() {
                std::call_once(once, [this] { task(); });
            }
        };
        auto job = std::make_shared<Job>();
        job->task = std::packaged_task<void()>(std::move(fragment));
        auto done = job->task.get_future();
        post([job] { job->run(); });
        try {
            vertex();
        } catch (...) {
            job->run();
            throw;
        }
        job->run();
        done.get();
    }
    template<class F>
    auto schedule(F function, Priority priority) {
        using R = std::invoke_result_t<F>;
        auto promise = std::make_shared<std::promise<R>>();
        auto future = promise->get_future().share();
        post(
            [fn = std::move(function), promise = std::move(promise)]() mutable {
                try {
                    if constexpr (std::is_void_v<R>) {
                        fn();
                        promise->set_value();
                    } else {
                        promise->set_value(fn());
                    }
                } catch (...) {
                    promise->set_exception(std::current_exception());
                }
            },
            priority);
        return future;
    }
};

// The jobs of an exact pipeline whose draw has a stopgap. They wait until the stopgap's stages were read, because the
// draw needs the exact pipeline itself when they are damaged.
class HeldJobs {
    std::mutex lock;
    std::optional<Compiler::Priority> priority;
    std::vector<std::function<void()>> jobs;

public:
    void post(Compiler &compiler, std::function<void()> job) {
        {
            std::lock_guard guard(lock);
            if (!priority) {
                jobs.push_back(std::move(job));
                return;
            }
        }
        compiler.post(std::move(job), *priority);
    }
    void release(Compiler &compiler, Compiler::Priority chosen) {
        std::vector<std::function<void()>> ready;
        {
            std::lock_guard guard(lock);
            priority = chosen;
            ready.swap(jobs);
        }
        for (auto &job : ready) compiler.post(std::move(job), chosen);
    }
};

template<typename Stage>
struct StageTask {
    std::mutex lock;
    bool done{};
    // A stopgap alone does not need a stage that the prepared set lost. The task ends without one then.
    bool needed{}, lost{};
    std::shared_future<Stage> future;
    std::vector<std::function<void()>> continuations;

    void complete() {
        std::vector<std::function<void()>> cbs;
        {
            std::lock_guard guard(lock);
            done = true;
            cbs.swap(continuations);
        }
        for (auto &cb : cbs) cb();
    }
    // False when the task has no stage for a caller that needs one.
    bool request(bool need) {
        std::lock_guard guard(lock);
        needed |= need;
        return !(need && lost);
    }
    // Whether nobody needs the stage, which ends the task.
    bool lose() {
        std::lock_guard guard(lock);
        return lost = !needed;
    }

    void on_complete(std::function<void()> cb) {
        bool already_done = false;
        {
            std::lock_guard guard(lock);
            if (done) already_done = true;
            else continuations.push_back(std::move(cb));
        }
        if (already_done) cb();
    }
};

struct PipelineChoice {
    PipelinePtr selected;
    std::shared_future<PipelinePtr> optimized;
    PipelinePtr get() {
        if (optimized.valid() && optimized.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            try {
                selected = optimized.get();
            } catch (const std::exception &e) {
                log_line("Vulkan optimized link failed: %s", e.what());
            }
            optimized = {};
        }
        return selected;
    }
    bool is_settled() const { return !optimized.valid(); }
};
using Future = std::shared_future<std::shared_ptr<PipelineChoice>>;
using PipelinePromise = std::promise<std::shared_ptr<PipelineChoice>>;
bool is_ready(const Future &future) { return future.wait_for(std::chrono::seconds(0)) == std::future_status::ready; }
// What a queued draw waits for. When its stopgap fails it uses the exact pipeline, which takes the same packet.
struct QueuedPipeline {
    Future future, exact;
    bool failed() const {
        if (!exact.valid() || !is_ready(future)) return false;
        try {
            future.get();
            return false;
        } catch (const std::exception &) {
            return true;
        }
    }
    const Future &chosen() const { return failed() ? exact : future; }
    bool ready() const { return is_ready(future) && (!failed() || is_ready(exact)); }
    void wait() const {
        future.wait();
        chosen().wait();
    }
};
struct PipelineStateHash {
    size_t operator()(const PipelineState &s) const noexcept {
        uint64_t h = s.color_count;
        auto mix = [&](uint32_t v) { h = (h ^ v) * 0x9E3779B185EBCA87ull; };
        mix(s.depth);
        mix(s.stencil);
        mix(s.samples);
        mix(s.primitive);
        mix(s.logic);
        mix(s.alpha_test);
        mix(s.sample_mask);
        mix(s.remap_z | s.clamp_z << 1 | s.provoking_last << 2 | s.sample_shading << 3 | s.alpha_to_coverage << 4 |
            s.vs_soft_border << 5 | s.wireframe << 6 | uint32_t(s.ps_textures) << 7);
        for (unsigned i = 0; i < s.color_count; ++i) {
            const auto &c = s.colors[i];
            mix(c.format);
            mix(c.mask);
            mix(c.blend_enable);
            if (c.blend_enable)
                for (auto v : c.blend) mix(v);
        }
        return size_t(h);
    }
};
struct PipelineSlot {
    PipelineState state;
    Future future;
    bool from_archive{};
    abi::TextureBinding texture_binding{};
    bool push_registers{};
    // Per stage (VS, PS), whether its shader takes the ALU constants from the push constants alone.
    std::array<bool, 2> alu_pushed{};
    abi::InlineBlocks vs_inline{}, ps_inline{};
    // Of the exact pipelines that a stopgap stands in for.
    std::shared_ptr<HeldJobs> held;
    PipelinePtr ready;
    bool settled{};
    uint64_t last_used{};
};
template<typename Stage>
struct StageVariant {
    std::optional<StageDigest> digest;
    std::shared_ptr<StageTask<Stage>> task;
};
struct PipelineSet {
    std::vector<abi::FetchLayout> fetch_formats;
    // A fragment shader can switch between packed slots and records as its sampler state changes.
    std::array<std::array<StageVariant<TranslatedVs>, 2>, 2> compiled_vs;
    SlabMap<PipelineState, PipelineSlot, PipelineStateHash> pipelines;
    uint64_t pipeline_epoch{};
    std::array<PipelineSlot *, 4> last_slots{};

    PipelineSlot &lookup(const PipelineState &state, bool dynamic_blend) {
        PipelineSlot *slot = nullptr;
        unsigned i = 0;
        for (; i < last_slots.size(); ++i) {
            auto *recent = last_slots[i];
            if (recent && same_pipeline_state(recent->state, state, dynamic_blend)) {
                slot = recent;
                break;
            }
        }
        if (!slot) {
            auto [found, added] = pipelines.try_emplace(state);
            slot = found;
            if (added) slot->state = state;
            if (pipelines.size() > 256) {
                auto oldest = pipelines.end();
                for (auto it = pipelines.begin(); it != pipelines.end(); ++it)
                    if (it->second != slot &&
                        (oldest == pipelines.end() || it->second->last_used < oldest->second->last_used))
                        oldest = it;
                for (auto &recent : last_slots)
                    if (recent == oldest->second) recent = nullptr;
                pipelines.erase(oldest);
            }
            i = last_slots.size() - 1;
        }
        for (; i; --i) last_slots[i] = last_slots[i - 1];
        last_slots[0] = slot;
        slot->last_used = ++pipeline_epoch;
        return *slot;
    }
};
struct Program {
    TranslatedVs vs;
    TranslatedPs ps;
    std::array<StageVariant<TranslatedPs>, 3> compiled_ps;
    PipelineSet generic;
    std::unique_ptr<PipelineSet> specialized;
    // Pipelines that draw until the exact one is ready. Their stages are those of the generic set.
    PipelineSet stopgap;
    std::optional<std::array<StageDigest, 2>> stopgap_digests;
    uint8_t clip_distances{};
    bool fragment_clip{};
    uint16_t vs_tex_mask{}, ps_tex_mask{}, ps_shadow_mask{};
    uint8_t ps_output_mask{};
    // Whether any texture use compares depth. Such uses may need a soft border whatever the sampler says.
    bool vs_has_comparison{true}, ps_has_comparison{true};
    // Whether the fragment shader reads texture records even when it gets its slots another way.
    bool ps_reads_records{true};
    uint64_t last_used{};
};

struct WarmArchive {
    PipelineArchive file;
    std::mutex lock;
    std::mutex save_lock;
    struct Result {
        Future future;
        bool requested{};
        size_t prewarm_id{};
        Future request(Compiler &compiler) {
            if (prewarm_id) compiler.promote(std::exchange(prewarm_id, 0));
            requested = true;
            return future;
        }
    };
    using Results = std::map<WarmPipelineKey, Result>;
    Results ready;
    std::deque<Results::iterator> completed;
    // Programs with identical stages share keys, and a slot keeps its pipeline after ready drops it.
    std::map<WarmPipelineKey, std::weak_ptr<PipelineChoice>> retained;
    const size_t completed_limit = std::getenv("RECOMP_VK_TEST_SMALL_CACHE") ? 2 : 256;
    std::map<StageDigest, const TranslatedVs *> prewarmed_vs;
    std::map<StageDigest, const TranslatedPs *> prewarmed_ps;
    std::set<WarmPipelineKey> recipe_keys;
    std::vector<WarmPipelineRecipe> recipes;
    std::set<StageDigest> capture_keys;
    std::vector<std::vector<uint32_t>> captures;
    bool dirty{};
    size_t dirty_since_save{};
    bool save_pending{}, save_failed{};
    std::chrono::steady_clock::time_point next_save{};
    WarmArchive(Device &device, uint64_t title) : file(device, title) {
        // Workers and disk snapshots borrow immutable recipes while new ones are appended.
        if (!file.enabled()) return;
        recipes.reserve(PipelineArchive::limit);
        captures.reserve(PipelineArchive::capture_limit);
    }
    // The caller holds the lock and starts save_snapshot() when this is true.
    bool claim_save() {
        if (!dirty || save_pending || std::chrono::steady_clock::now() < next_save) return false;
        return save_pending = true;
    }
    void remember_capture(const StageDigest &digest, const std::vector<uint32_t> &spirv) {
        if (!file.enabled()) return;
        std::lock_guard guard(lock);
        if (captures.size() >= PipelineArchive::capture_limit || !capture_keys.insert(digest).second) return;
        captures.push_back(spirv);
        dirty = true;
    }
    bool remember(const WarmPipelineKey &key, const TranslatedVs &vs, const TranslatedPs &ps) {
        // The archive does not hold the debug view, so a recipe would come back as a normal pipeline.
        if (key.state.wireframe) return false;
        {
            std::lock_guard guard(lock);
            if (recipe_keys.size() >= PipelineArchive::limit || !recipe_keys.insert(key).second) return false;
        }
        WarmPipelineRecipe recipe{};
        recipe.key = key;
        recipe.vertex.spirv = vs.spirv;
        recipe.vertex.spirv_hash = vs.spirv_hash;
        recipe.vertex.has_spirv_hash = vs.has_spirv_hash;
        recipe.vertex.reflection = vs.reflection;
        recipe.fragment.spirv = ps.spirv;
        recipe.fragment.spirv_hash = ps.spirv_hash;
        recipe.fragment.has_spirv_hash = ps.has_spirv_hash;
        recipe.fragment.reflection = ps.reflection;
        std::lock_guard guard(lock);
        recipes.push_back(std::move(recipe));
        dirty = true;
        return ++dirty_since_save >= 16 && claim_save();
    }
    void complete(const WarmPipelineKey &key, PipelinePromise &promise, std::shared_ptr<PipelineChoice> choice) {
        std::lock_guard guard(lock);
        auto it = ready.find(key);
        it->second.prewarm_id = 0;
        completed.push_back(it);
        promise.set_value(std::move(choice));
        // A program retains its requested pipeline, even when it finishes after the next prewarm.
        if (completed.size() > completed_limit) {
            auto used = std::ranges::find_if(completed, [](auto it) { return it->second.requested; });
            if (used == completed.end()) used = completed.begin();
            else retain((*used)->first, (*used)->second.future.get());
            ready.erase(*used);
            completed.erase(used);
        }
    }
    void retain(const WarmPipelineKey &key, const std::shared_ptr<PipelineChoice> &choice) {
        if (retained.size() >= PipelineArchive::limit)
            std::erase_if(retained, [](const auto &entry) { return entry.second.expired(); });
        retained.insert_or_assign(key, choice);
    }
    std::optional<Future> live(const WarmPipelineKey &key) {
        auto found = retained.find(key);
        if (found == retained.end()) return {};
        if (auto choice = found->second.lock()) {
            PipelinePromise promise;
            promise.set_value(std::move(choice));
            return promise.get_future().share();
        }
        retained.erase(found);
        return {};
    }
    void fail(const WarmPipelineKey &key, PipelinePromise &promise) {
        std::lock_guard guard(lock);
        ready.erase(key);
        promise.set_exception(std::current_exception());
    }
    void save_snapshot(Device &device) {
        std::lock_guard io_guard(save_lock);
        const auto start = std::chrono::steady_clock::now();
        std::span<const WarmPipelineRecipe> snapshot;
        std::span<const std::vector<uint32_t>> kernels;
        {
            std::lock_guard guard(lock);
            if (!dirty) {
                save_pending = false;
                return;
            }
            snapshot = recipes;
            kernels = captures;
            dirty = false;
            dirty_since_save = 0;
        }
        bool saved = false;
        try {
            saved = store(snapshot, kernels);
            device.save_pipeline_cache();
        } catch (const std::exception &e) {
            log_line("Vulkan recipe cache save failed: %s", e.what());
        }
        // Every save rewrites the whole file, so a large archive waits longer for its next one.
        const auto end = std::chrono::steady_clock::now();
        std::lock_guard guard(lock);
        next_save = end + 20 * (end - start);
        if (!saved) {
            dirty = true;
            next_save = std::max(next_save, end + std::chrono::seconds(10));
        }
        save_pending = false;
    }
    bool store(std::span<const WarmPipelineRecipe> pipelines, std::span<const std::vector<uint32_t>> kernels) {
        const bool saved = file.store(pipelines, kernels);
        if (!saved && !std::exchange(save_failed, true))
            log_line("Vulkan recipe cache could not be saved (%zu pipelines)", pipelines.size());
        return saved;
    }
    ~WarmArchive() {
        if (!dirty) return;
        try {
            store(recipes, captures);
        } catch (const std::exception &e) {
            log_line("Vulkan recipe cache save failed: %s", e.what());
        }
    }
};

bool use_direct_emitter() {
    const char *emitter = std::getenv("RECOMP_SHADER_EMITTER");
    return !emitter || std::string_view(emitter) != "shaderc";
}

abi::StageCompileOptions compile_options(const Device &device, bool has_snapshot, bool use_demote = false) {
    abi::StageCompileOptions options;
    options.fast_math = fast_shader_math();
    options.exact_muladd = exact_multiply_add();
    if (has_snapshot && use_direct_emitter()) {
        options.emitter = abi::SpirvEmitter::Direct;
        options.use_demote = use_demote;
        options.float_controls2 = device.float_controls2;
    }
    return options;
}

class CapturePipeline {
    Device &device;

public:
    VkPipeline handle{};
    CapturePipeline(Device &device, const std::vector<uint32_t> &spirv, VkPipelineCache cache) : device(device) {
        std::optional<Module> module;
        VkShaderModuleCreateInfo mod_ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.layout = device.descriptors().compute;
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.pName = "main";
        if (device.maintenance5) {
            mod_ci.codeSize = spirv.size() * sizeof(uint32_t);
            mod_ci.pCode = spirv.data();
            info.stage.pNext = &mod_ci;
        } else {
            module.emplace(device.logical(), spirv);
            info.stage.module = module->handle;
        }
        check(vkCreateComputePipelines(device.logical(), cache, 1, &info, nullptr, &handle),
              "create stream capture pipeline");
    }
    ~CapturePipeline() { vkDestroyPipeline(device.logical(), handle, nullptr); }
    CapturePipeline(const CapturePipeline &) = delete;
    CapturePipeline &operator=(const CapturePipeline &) = delete;
};

struct CaptureProgram {
    StreamCaptureKernel kernel;
    // Empty when the kernel writes no stream.
    std::shared_ptr<CapturePipeline> pipeline;
    CaptureProgram(const Device &device, const VsTranslateInput &input)
        : kernel(translate_stream_capture_glsl(input, !use_direct_emitter())) {
        if (!kernel.recipe.error.empty()) throw std::invalid_argument(kernel.recipe.error);
        if (!kernel.recipe.active_stream_mask) return;
        compile_stage(kernel, compile_options(device, bool(kernel.source_snapshot)));
        if (!kernel.recipe.error.empty()) throw std::invalid_argument(kernel.recipe.error);
    }
};

template<class T>
abi::DeviceAddressWords upload(Recorder &r, std::span<T> data) {
    if (data.empty()) return {};
    return abi::make_bda(r.upload_data(std::as_bytes(data), std::max<size_t>(4, alignof(T))).address);
}
template<class T>
void append(std::string &key, const T &value) {
    static_assert(std::is_trivially_copyable_v<T>);
    key.append(reinterpret_cast<const char *>(&value), sizeof(value));
}
struct BytecodeMasks {
    uint16_t tex_mask{};
    uint16_t shadow_mask{};
    uint8_t color_mask{};
    uint32_t param_mask{};
};

BytecodeMasks scan_bytecode_masks(std::string_view code, bool is_vertex, bool register_draw) {
    BytecodeMasks m{};
    auto word = [&](uint32_t idx) -> uint32_t {
        if (size_t(idx) * 4 + 4 > code.size()) return 0;
        uint32_t v = 0;
        std::memcpy(&v, code.data() + size_t(idx) * 4, 4);
        return v;
    };
    const uint32_t max_pc = uint32_t(code.size() / 8);
    if (!max_pc) return m;
    std::vector<uint8_t> seen(max_pc, 0);
    std::vector<uint32_t> stack;
    stack.reserve(32);
    stack.push_back(0);
    while (!stack.empty()) {
        const uint32_t pc = stack.back();
        stack.pop_back();
        if (pc >= max_pc || seen[pc]) continue;
        seen[pc] = 1;
        const uint32_t lo = word(pc * 2), hi = word(pc * 2 + 1);
        const bool alu = (hi & (1u << 29)) != 0;
        const bool end = !alu && ((hi & (1u << 21)) != 0);
        const uint32_t op = (hi >> 23) & 0x7Fu;
        if (!end && (alu || op != 0x14)) stack.push_back(pc + 1);
        if (alu) continue;
        if ((hi >> 28) & 1u) {
            if (op == 0x27 || op == 0x28) {
                const uint32_t base = lo & 0x1FFFu, type = (lo >> 13) & 3u;
                const uint32_t burst = ((hi >> 17) & 15u) + 1u;
                for (uint32_t n = 0; n < burst; ++n) {
                    const uint32_t idx = base + n;
                    if (is_vertex && type == 2 && idx < 32) m.param_mask |= (1u << idx);
                    else if (!is_vertex && type == 0 && idx < 8) m.color_mask |= uint8_t(1u << idx);
                }
            }
        } else {
            if (op >= 4 && op <= 0x12 && op != 5 && op != 0x0E) stack.push_back(lo);
            if (op == 1 || op == 2 || op == 3) {
                const uint32_t count = (((hi >> 10) & 7u) | (register_draw ? ((hi >> 16) & 8u) : 0u)) + 1u;
                if (uint64_t(lo) * 8 + uint64_t(count) * 16 <= code.size()) {
                    for (uint32_t n = 0; n < count; ++n) {
                        const uint32_t w0 = word((lo + n * 2) * 2);
                        const uint32_t top = w0 & 31u;
                        uint32_t unit = (w0 >> 8) & 0xFFu;
                        if (top == 0 && (unit == 159 || (((w0 >> 5) & 3u) == 2 && unit >= 128 && unit < 144))) continue;
                        if (is_vertex && unit >= 160 && unit < 176) unit -= 160;
                        if (register_draw && (top == 7 || top == 8 || top == 11 || top == 12)) continue;
                        if (unit < 16) m.tex_mask |= uint16_t(1u << unit);
                        if (!is_vertex && unit < 16 && top >= 0x18) m.shadow_mask |= uint16_t(1u << unit);
                    }
                }
            }
        }
    }
    return m;
}

void canonicalize_vs_regs(std::array<uint32_t, 52> &regs, RingStage ring_stage, uint32_t param_mask) {
    std::array<uint32_t, 52> out{};
    for (uint32_t p = 0; p < 32; ++p) {
        if (!(param_mask & (1u << p))) continue;
        const uint32_t shift = 8u * (p % 4u);
        out[4 + p / 4] |= (regs[4 + p / 4] & (0xFFu << shift));
    }
    const uint32_t attr_count = (ring_stage == RingStage::Geometry || ring_stage == RingStage::Copy)
                                    ? 0u
                                    : std::min<uint32_t>(regs[16], abi::kMaxAttributes);
    out[16] = attr_count;
    for (uint32_t n = 0; n < attr_count; ++n) out[17 + n] = regs[17 + n] & 0xFFu;
    regs = out;
}

// The PARAMs in `param_mask` that the pixel shader interpolates.
uint32_t interpolated_params(const std::array<uint32_t, 52> &vs, const std::array<uint32_t, 52> &ps,
                             uint32_t param_mask) {
    uint32_t out = 0;
    for (uint32_t n = 0; n < ps[4]; ++n) {
        if (ps[5 + n] & (1u << 10)) continue;
        for (uint32_t bits = param_mask; bits; bits &= bits - 1) {
            const uint32_t p = std::countr_zero(bits);
            if (((vs[4 + p / 4] >> (8 * (p % 4))) & 0xFFu) != (ps[5 + n] & 0xFFu)) continue;
            out |= 1u << p;
            break;
        }
    }
    return out;
}

void canonicalize_ps_regs(std::array<uint32_t, 52> &regs) {
    std::array<uint32_t, 52> out{};
    out[2] = regs[2] & ((1u << 8) | (31u << 10));
    out[3] = ((regs[3] >> 8) & 1u) ? (regs[3] & 0x1FF00u) : 0u;
    const uint32_t input_count = std::min<uint32_t>(regs[4], abi::kMaxAttributes);
    out[4] = input_count;
    for (uint32_t n = 0; n < input_count; ++n) out[5 + n] = regs[5 + n] & 0x3FFFFu;
    regs = out;
}

struct ShaderBlob {
    std::string bytes;
    std::array<std::optional<BytecodeMasks>, 4> masks;
    BytecodeMasks usage(bool is_vertex, bool register_draw) {
        const size_t idx = (is_vertex ? 2u : 0u) | (register_draw ? 1u : 0u);
        if (!masks[idx]) masks[idx] = scan_bytecode_masks(bytes, is_vertex, register_draw);
        return *masks[idx];
    }
};

struct StageInput {
    uint32_t address{};
    std::shared_ptr<ShaderBlob> code;
    std::array<uint32_t, 52> regs{};
    std::array<abi::ViewClass, 16> views{};
};
// What the instructions of a stored shader say about the draws that will use it.
struct ShaderUse {
    std::array<abi::ViewClass, 16> views{};
    bool writes_stream{}, integer_or{};
};
ShaderUse predict_use(std::string_view code, bool cube_arrays) {
    ShaderUse use;
    const uint32_t size = uint32_t(code.size() / 8);
    const auto word = [&](size_t index) {
        uint32_t v = 0;
        if (index < size_t(size) * 2) std::memcpy(&v, code.data() + index * 4, 4);
        return v;
    };
    // Per unit, the most specific view any instruction needs.
    std::array<uint8_t, 16> rank{};
    std::vector<uint8_t> seen(size);
    std::vector<uint32_t> stack{0};
    while (!stack.empty()) {
        const uint32_t pc = stack.back();
        stack.pop_back();
        if (pc >= size || seen[pc]) continue;
        seen[pc] = 1;
        const uint32_t lo = word(size_t(pc) * 2), hi = word(size_t(pc) * 2 + 1), op = hi >> 23 & 127;
        const bool alu = hi >> 29 & 1;
        if (alu || (!(hi >> 21 & 1) && op != 0x14)) stack.push_back(pc + 1);
        if (alu) {
            const size_t first = lo & 0x3fffff, count = (hi >> 18 & 127) + 1;
            for (size_t k = 0; k < count;) {
                unsigned literals = 0;
                for (bool last = false; !last && k < count; ++k) {
                    const uint32_t a = word((first + k) * 2), b = word((first + k) * 2 + 1);
                    const bool op3 = (b >> 13 & 31) >= 4;
                    use.integer_or |= !op3 && (b >> 7 & 0x3ff) == 0x31;
                    if ((a & 511) == 253) literals = std::max(literals, (a >> 10 & 3) / 2 + 1);
                    if ((a >> 13 & 511) == 253) literals = std::max(literals, (a >> 23 & 3) / 2 + 1);
                    last = a >> 31;
                }
                k += literals;
            }
        } else if (hi >> 28 & 1) {
            use.writes_stream |= op >= 0x20 && op <= 0x23;
        } else if (op >= 1 && op <= 3) {
            const uint32_t count = ((hi >> 10 & 7) | (hi >> 16 & 8)) + 1;
            for (uint32_t n = 0; n < count; ++n) {
                const size_t at = (size_t(lo) + n * 2) * 2;
                const uint32_t w0 = word(at), w1 = word(at + 1), w2 = word(at + 2), tex = w0 & 31;
                uint32_t unit = w0 >> 8 & 255;
                if (unit >= 160 && unit < 176) unit -= 160;
                if (unit >= 16 || tex == 0 || tex == 7 || tex == 8 || tex == 11 || tex == 12) continue;
                const uint32_t z = w2 >> 26 & 7, w = w2 >> 29;
                uint8_t need = 0;
                if (tex == 0x0e) need = 3;
                else if (!(w1 >> 30 & 1)) need = 1;
                else if (z == 4 || z == 7 || (tex >= 3 && tex <= 5)) need = 0;
                else if ((w == 3 && z == 2) || w == 1) need = 3;
                else if (z == 2 || z == 3) need = 2;
                rank[unit] = std::max(rank[unit], need);
            }
        } else if (op >= 4 && op <= 0x12 && op != 5 && op != 0x0e) stack.push_back(lo);
    }
    for (unsigned unit = 0; unit < 16; ++unit)
        use.views[unit].dim = std::array{abi::ViewDim::D2, abi::ViewDim::D2Array, abi::ViewDim::D3,
                                         cube_arrays ? abi::ViewDim::CubeArray : abi::ViewDim::Cube}[rank[unit]];
    return use;
}

struct ShaderBytes {
    struct BoundEntry {
        uint32_t size{};
        uint64_t batch{};
        std::shared_ptr<ShaderBlob> code;
    };
    FlatMap<uint32_t, BoundEntry> bound;
    FlatMap<std::string_view, std::shared_ptr<ShaderBlob>> contents;
    size_t content_bytes{};
    // Bytes read since the last reset span [lo,hi). A flush outside it cannot have changed a bound shader.
    uint64_t lo{UINT64_MAX}, hi{0}, salt{};
    uint64_t key(uint64_t batch) const { return batch ? batch ^ salt : 0; }
    void note(uint32_t address, uint32_t size) {
        lo = std::min<uint64_t>(lo, address);
        hi = std::max<uint64_t>(hi, uint64_t(address) + size);
    }
    bool overlaps(uint64_t begin, uint64_t end) const { return begin < hi && lo < end; }
    void reset(uint64_t epoch) {
        salt = epoch * 0x9E3779B97F4A7C15ull;
        lo = UINT64_MAX;
        hi = 0;
    }
    std::shared_ptr<ShaderBlob> intern(std::string_view guest) {
        if (auto found = contents.find(guest); found != contents.end()) return found->second;
        if (contents.size() >= 4096 || content_bytes + guest.size() > (64u << 20)) {
            contents.clear();
            content_bytes = 0;
        }
        auto blob = std::make_shared<ShaderBlob>();
        blob->bytes.assign(guest);
        content_bytes += guest.size();
        contents.try_emplace(std::string_view(blob->bytes), blob);
        return blob;
    }
    const std::shared_ptr<ShaderBlob> &get(uint32_t address, uint32_t size, uint64_t batch = 0) {
        if (auto at = bound.find(address); at != bound.end()) {
            if (batch && at->second.batch == batch && at->second.size == size && at->second.code)
                return at->second.code;
            auto *bytes = mapped_memory(address, size);
            if (!bytes || !size) throw std::invalid_argument("GX2 shader byte range");
            note(address, size);
            std::string_view guest(reinterpret_cast<const char *>(bytes), size);
            if (at->second.code && at->second.code->bytes == guest) {
                at->second.batch = batch;
                return at->second.code;
            }
            at->second = {size, batch, intern(guest)};
            return at->second.code;
        }
        auto *bytes = mapped_memory(address, size);
        if (!bytes || !size) throw std::invalid_argument("GX2 shader byte range");
        note(address, size);
        std::string_view guest(reinterpret_cast<const char *>(bytes), size);
        if (bound.size() >= 8192) bound.clear();
        return bound.try_emplace(address, BoundEntry{size, batch, intern(guest)}).first->second.code;
    }
};
bool unorm_shadow_rrrr(const Texture &t) {
    const uint32_t format = t.surface.format;
    return (format == 5 || format == 0x11) && t.surface.dim == 1 && !t.surface.aa &&
           component_swizzle(format, t.component_map) == 0;
}

StageInput stage_input(const State &s, Resources &resources, ShaderBytes &bytes, bool vertex) {
    const auto *regs = s.shader_regs;
    const uint32_t shader = vertex ? s.vertex_shader : s.pixel_shader, size_offset = vertex ? 0xd0 : 0xa4;
    StageInput input{};
    input.address = regs ? shader : ld32(shader + size_offset + 4);
    const auto size = regs ? (vertex ? regs->vs_size : regs->ps_size) : ld32(shader + size_offset);
    input.code = bytes.get(input.address, size, bytes.key(resources.current_batch()));
    const auto *words = regs ? (vertex ? regs->vs : regs->ps) : nullptr;
    const unsigned word_count = vertex ? 52 : 41;
    if (words) std::copy_n(words, word_count, input.regs.begin());
    else
        for (unsigned i = 0; i < word_count; ++i) input.regs[i] = ld32(shader + i * 4);
    const auto *textures = vertex ? s.vertex_textures : s.pixel_textures;
    const auto *set = vertex ? s.vertex_texture_set : s.pixel_texture_set;
    for (unsigned i = 0; i < 16; ++i)
        if (set[i]) input.views[i] = resources.classify(textures[i]);
    return input;
}
std::array<uint32_t, 16> sampler_dims(const StageInput &s) {
    std::array<uint32_t, 16> dims{};
    for (unsigned i = 0; i < dims.size(); ++i) {
        const auto v = s.views[i];
        switch (v.dim) {
        case abi::ViewDim::D2: dims[i] = v.msaa ? kSampler2DMSAARead : kSampler2D; break;
        case abi::ViewDim::D2Array: dims[i] = v.msaa ? kSampler2DArrayMSAA : kSampler2DArray; break;
        case abi::ViewDim::D3: dims[i] = kSampler3D; break;
        case abi::ViewDim::Cube: dims[i] = kSamplerCube; break;
        case abi::ViewDim::CubeArray: dims[i] = kSamplerCubeArray; break;
        }
    }
    return dims;
}

struct RawView {
    Image *image{};
    VkImageView view{};
    VkImageSubresourceRange range{};
    VkFormat format{};
    uint32_t batch_idx = UINT32_MAX;
};

struct AttachmentSet {
    std::array<RawView, 8> colors{};
    RawView depth{};
    VkExtent2D extent{UINT32_MAX, UINT32_MAX};
    uint32_t color_count{};
    bool depth_feedback{};
    bool depth_writes{};
    // Draws go to copies of the attachments scaled by this (gx2_vk_scale.h).
    float scale = 1;
};

inline bool same_attachment_set(const AttachmentSet &a, const AttachmentSet &b) noexcept {
    if (a.color_count != b.color_count || a.depth.view != b.depth.view || (a.depth_feedback && b.depth_writes) ||
        (b.depth_feedback && a.depth_writes) || a.scale != b.scale || a.extent.width != b.extent.width ||
        a.extent.height != b.extent.height)
        return false;
    for (unsigned slot = 0; slot < a.color_count; ++slot)
        if (a.colors[slot].view != b.colors[slot].view) return false;
    return true;
}

VkImageAspectFlags depth_stencil_writes(const DrawState &draw) {
    const auto writes = [](const VkStencilOpState &s) {
        return s.writeMask && (s.failOp != VK_STENCIL_OP_KEEP || s.passOp != VK_STENCIL_OP_KEEP ||
                               s.depthFailOp != VK_STENCIL_OP_KEEP);
    };
    VkImageAspectFlags aspects = draw.depth_test && draw.depth_write ? VK_IMAGE_ASPECT_DEPTH_BIT : 0;
    if (draw.stencil_test && (writes(draw.front) || writes(draw.back))) aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
    return aspects;
}

struct Packet {
    VkPipeline ready{};
    abi::GraphicsPushConstants push{};
    Recorder::BufferSlice indices{};
    struct TextureUse {
        RawView view;
        uint32_t image_slot;
        VkSampler sampler{};
        VkPipelineStageFlags2 stages{};
        VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    };
    uint32_t deferred_idx = UINT32_MAX;
    uint32_t tex_first{}, tex_count{};
    uint32_t count{}, instances{};
    uint16_t attachment_idx{}, dynamic_idx{}, back_dynamic_idx = UINT16_MAX;
    uint8_t pushed_textures{};
    // Index into the batch's occlusion intervals.
    uint16_t query = UINT16_MAX;
};

// The Menu's edge filter gathers native luma and samples scaled color on either side of an edge.
// The two offsets in C3 must follow the color texels or they jump across thin lines.
using AaConstants = std::array<uint32_t, 6 * 4>;
std::span<const uint32_t> scale_aa_filter(const AttachmentSet &att, const abi::PsReflection &ps,
                                          std::span<const Packet::TextureUse> textures, const uint32_t *words,
                                          AaConstants &adjusted) {
    const auto &uses = ps.textures;
    if (!words || att.depth.image || att.color_count != 1 || ps.caps.alu_vector_count != adjusted.size() / 4 ||
        uses.size() != 2 || textures.size() != 2 || uses[0].texture_unit != 0 || uses[1].texture_unit != 1 ||
        uses[0].native_texels || uses[0].samplerless() || !uses[1].native_texels || uses[1].samplerless())
        return {};
    const auto &color = textures[0].view;
    const auto &luma = textures[1].view;
    const auto native = att.extent, scaled = scale_extent(native, att.scale);
    if (color.format != VK_FORMAT_R8G8B8A8_UNORM || luma.format != VK_FORMAT_R8_UNORM ||
        color.image->extent.width != scaled.width || color.image->extent.height != scaled.height ||
        luma.image->extent.width != native.width || luma.image->extent.height != native.height)
        return {};
    for (unsigned i = 0; i < 4; ++i) {
        const float distance = std::bit_cast<float>(words[12 + i]) * (i & 1 ? native.height : native.width);
        if (!(std::abs(distance - (i < 2 ? 0.5f : 0.15f)) < 1e-6f)) return {};
    }
    std::copy_n(words, adjusted.size(), adjusted.begin());
    for (unsigned i = 12; i < 16; ++i)
        adjusted[i] = std::bit_cast<uint32_t>(std::bit_cast<float>(words[i]) / att.scale);
    return adjusted;
}

// `restart` is the restart index of an indexed draw that enables it. host_last tells the host's provoking vertex.
const ConvertedIndices &indices_for(ConvertedIndices &result, latte::IndexScratch &scratch, const ShaderRegisters *regs,
                                    uint32_t mode, uint32_t count, uint32_t type, uint32_t address,
                                    std::span<const uint8_t> immediate, uint32_t offset, bool last,
                                    std::optional<uint32_t> restart = {}, bool host_last = false,
                                    std::span<const uint8_t> snapshot = {}) {
    result.primitive = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    result.max_vertex = 0;
    auto &index = result.data;
    index.clear();
    if (regs && regs->rectangle) {
        const auto corners = last ? std::array{2u, 0u, 1u, 3u, 0u, 2u} : std::array{0u, 1u, 2u, 0u, 2u, 3u};
        for (uint32_t n = 0; n + 2 < count; n += 3)
            for (unsigned corner : corners) index.push_back(((n + offset) << 2) | corner);
        result.max_vertex = offset + count - 1;
        return result;
    }
    if ((mode == 0x13 || mode == 0x14) && !address && immediate.empty() && !restart && !(regs && regs->points)) {
        result.max_vertex = latte::assemble_auto_quads(index, count, offset, mode == 0x14, last);
        return result;
    }
    index.resize(count);
    if (!immediate.empty()) {
        // PM4 packs the first 16-bit index in the low half of a big-endian word.
        const uint32_t add = restart ? 0 : offset;
        for (uint32_t n = 0; n < count;) {
            uint32_t pair;
            std::memcpy(&pair, immediate.data(), 4);
            immediate = immediate.subspan(4);
            pair = __builtin_bswap32(pair);
            if (type & 1) index[n++] = pair + add;
            else {
                index[n++] = (pair & 0xFFFF) + add;
                if (n < count) index[n++] = (pair >> 16) + add;
            }
        }
    } else if (!address) std::iota(index.begin(), index.end(), offset);
    else {
        // The console compares the restart index before adding the offset.
        const auto wide = type & 1;
        const uint32_t add = restart ? 0 : offset;
        const uint8_t *const src = snapshot.size() == size_t(count) * (wide ? 4u : 2u) ? snapshot.data() : nullptr;
        for (size_t idx = 0; idx < index.size(); ++idx) {
            uint32_t v;
            if (wide) {
                if (src) {
                    uint32_t raw;
                    std::memcpy(&raw, src + idx * 4, 4);
                    v = type == 9 ? __builtin_bswap32(raw) : raw;
                } else {
                    v = type == 9 ? ld32(address) : __builtin_bswap32(ld32(address));
                }
                address += 4;
            } else {
                if (src) {
                    uint16_t raw;
                    std::memcpy(&raw, src + idx * 2, 2);
                    v = type == 4 ? __builtin_bswap16(raw) : raw;
                } else {
                    v = type == 4 ? ld16(address) : __builtin_bswap16(ld16(address));
                }
                address += 2;
            }
            index[idx] = v + add;
        }
    }
    uint32_t primitive = 0;
    if (restart && std::ranges::find(index, *restart) != index.end()) {
        primitive = latte::assemble_restarted_indices(index, mode, last, host_last, *restart, offset, scratch);
        if (index.empty()) return result;
    } else if (restart) {
        for (auto &i : index) i += offset;
    }
    result.max_vertex = *std::max_element(index.begin(), index.end());
    if (regs && regs->points) {
        auto &quads = scratch.converted;
        quads.clear();
        quads.reserve(index.size() * 6);
        for (auto i : index)
            for (unsigned c : {0, 1, 2, 0, 2, 3}) quads.push_back((i << 2) | c);
        index.swap(quads);
        return result;
    }
    switch (primitive ? primitive : latte::assemble_indices(index, mode, last, scratch)) {
    case 1: result.primitive = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
    case 2: result.primitive = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
    case 3: result.primitive = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
    case 6: result.primitive = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    }
    return result;
}

struct FetchInputs {
    struct PreparedStream {
        uint32_t packed_format{};
        uint32_t packed_selectors{};
        uint32_t offset{};
        uint32_t divisor{};
        uint32_t bytes{};
        uint8_t buffer{};
        abi::IndexMode mode{};
        abi::FetchIndexOffset index_offset{};
    };
    struct Layout {
        std::shared_ptr<ShaderBlob> code;
        std::array<uint32_t, 2> rates{};
        std::vector<Stream> streams;
        std::vector<PreparedStream> prepared;
        std::array<int8_t, 256> by_semantic;
        std::array<uint8_t, 8> used_bufs{};
        uint8_t used_buf_count{};
        bool any_instanced{}, resource_formats{};
        std::array<uint16_t, 16> formats{};
        bool matches(const ShaderRegisters &regs) const { return !resource_formats || formats == regs.attrib_formats; }
        Layout() { by_semantic.fill(-1); }
        void rebuild_index() {
            by_semantic.fill(-1);
            prepared.resize(streams.size());
            uint16_t buf_mask = 0;
            any_instanced = resource_formats = false;
            for (size_t i = 0; i < streams.size(); ++i) {
                const auto &stream = streams[i];
                resource_formats |= stream.resource_format;
                const auto mode = !stream.divisor                ? abi::IndexMode::Vertex
                                  : stream.divisor == UINT32_MAX ? abi::IndexMode::InstanceStart
                                                                 : abi::IndexMode::InstanceDivided;
                const auto index_offset = stream.index_offset != abi::FetchIndexOffset::Natural ? stream.index_offset
                                          : mode == abi::IndexMode::Vertex ? abi::FetchIndexOffset::BaseVertex
                                                                           : abi::FetchIndexOffset::StartInstance;
                if (mode != abi::IndexMode::Vertex || index_offset == abi::FetchIndexOffset::StartInstance)
                    any_instanced = true;
                prepared[i] = {
                    abi::pack_fetch_format(stream.data_format,
                                           stream.integer  ? abi::FetchNumFormat::Integer
                                           : stream.scaled ? abi::FetchNumFormat::Scaled
                                                           : abi::FetchNumFormat::Normalized,
                                           stream.is_signed, stream.byte_swap, stream.fetch_endian, mode,
                                           stream.srf_no_zero, stream.index_offset),
                    abi::pack_fetch_selectors(stream.select[0], stream.select[1], stream.select[2], stream.select[3]),
                    stream.offset,
                    mode == abi::IndexMode::InstanceDivided ? stream.divisor : 0u,
                    stream.bytes(),
                    uint8_t(stream.buffer),
                    mode,
                    index_offset};
                if (i < 127 && stream.buffer < 16 && stream.location < 256 && by_semantic[stream.location] < 0) {
                    by_semantic[stream.location] = int8_t(i);
                    buf_mask |= uint16_t(1u << stream.buffer);
                }
            }
            used_buf_count = 0;
            for (uint16_t m = buf_mask; m; m &= uint16_t(m - 1)) {
                if (used_buf_count < used_bufs.size()) used_bufs[used_buf_count] = uint8_t(std::countr_zero(m));
                ++used_buf_count;
            }
        }
    };
    struct FastBuf {
        uint32_t addr{}, size{}, stride{};
        bool operator==(const FastBuf &) const = default;
    };
    struct FastFetchEntry {
        uint64_t dedup_epoch{}, batch{}, prog_epoch{};
        const Layout *layout{};
        const void *refl{};
        uint32_t max_vertex{};
        int32_t base_vertex{};
        std::array<FastBuf, 8> bufs{};
        abi::DeviceAddressWords bda{};
        uint32_t count{};
    };
    // Direct mapped by the hashed fetch shader address.
    struct DecodeSlot {
        uint32_t addr{};
        uint64_t batch{};
        std::array<uint32_t, 2> rates{};
        const Layout *layout{};
    };
    SlabMap<uint32_t, Layout> layouts;
    Layout hle;
    uint32_t hle_shader{};
    uint64_t hle_batch{}, hle_gen{};
    std::array<DecodeSlot, 32> decode_cache{};
    uint64_t fast_prog_epoch{1};
    std::array<FastFetchEntry, 64> fast_cache{};
    std::vector<abi::FetchRecord> records;
    std::vector<uint8_t> buffers;
    const Layout *decode(const State &s, ShaderBytes &bytes, uint64_t batch) {
        if (!s.fetch_shader) return nullptr;
        bool unsupported = false;
        const auto *regs = s.shader_regs;
        if (!regs) {
            if (batch && s.program_gen && hle.code && hle_batch == batch && hle_shader == s.fetch_shader &&
                hle_gen == s.program_gen)
                return &hle;
            const uint32_t size = ld32(s.fetch_shader + 0x08), address = ld32(s.fetch_shader + 0x0C);
            hle.streams = read_streams(s, unsupported);
            hle.rebuild_index();
            // The blob only marks the layout as cacheable.
            static const auto supported = std::make_shared<ShaderBlob>();
            hle.code = unsupported ? nullptr : supported;
            bytes.note(address, size);
            hle_shader = s.fetch_shader;
            hle_batch = batch;
            hle_gen = s.program_gen;
            ++fast_prog_epoch;
            return &hle;
        }
        const std::array rates{regs->step_rates[0], regs->step_rates[1]};
        auto &memo = decode_cache[(s.fetch_shader * 0x9E3779B1u) >> 27];
        if (batch && memo.layout && memo.addr == s.fetch_shader && memo.batch == batch && memo.rates == rates &&
            memo.layout->code && memo.layout->code->bytes.size() == regs->fs_size && memo.layout->matches(*regs))
            return memo.layout;
        if (layouts.size() >= 2048 && !layouts.get(s.fetch_shader)) {
            layouts.clear();
            decode_cache = {};
            ++fast_prog_epoch;
        }
        auto &layout = layouts[s.fetch_shader];
        const auto &code = bytes.get(s.fetch_shader, regs->fs_size, batch);
        if (layout.code != code || layout.rates != rates || !layout.matches(*regs)) {
            layout.streams = read_streams(s, unsupported);
            layout.rebuild_index();
            layout.rates = rates;
            if (layout.resource_formats) layout.formats = regs->attrib_formats;
            // Log unsupported fetches each time as the uncached decoder does.
            layout.code = unsupported ? nullptr : code;
            ++fast_prog_epoch;
        }
        if (layout.code && batch) memo = {s.fetch_shader, batch, rates, &layout};
        else if (memo.addr == s.fetch_shader) memo = {};
        return &layout;
    }
};

struct FetchRecCacheEntry {
    uint64_t epoch{}, hash{};
    uint32_t count{};
    VkDeviceAddress addr{};
    std::array<abi::FetchRecord, 16> recs{};
};

// A wide fetch checks its first aligned group, then reads the complete element.
// For instance a 16-byte position with stride 12 only checks its first word.
uint32_t fetch_tail(const abi::FetchRecord &rec, uint32_t bytes) {
    if (bytes != 8 && bytes != 16) return 0;
    const auto alignment = std::countr_zero(rec.stride | rec.attribute_offset | bytes);
    return bytes - std::max(4u, 1u << alignment);
}

void fetch_records(Recorder &r, Resources &resources, FetchInputs &inputs, const FetchInputs::Layout *layout,
                   const State &s, const auto &reflection, uint32_t max_vertex, abi::PushConstants &push,
                   uint32_t instances, std::array<FetchRecCacheEntry, 128> &rec_cache, uint64_t dedup_epoch,
                   auto &&fetch_buffer) {
    const size_t sem_count = reflection.attribute_semantics.size();
    const auto &direct = reflection.vertex_fetches;
    const size_t count = sem_count + direct.size();
    if (!count) return;
    // The fast layout cache only tracks buffers referenced by the fetch shader.
    if (!direct.empty()) dedup_epoch = 0;
    const uint64_t batch = resources.current_batch();
    FetchInputs::FastFetchEntry *fast_slot = nullptr;
    std::array<FetchInputs::FastBuf, 8> fast_bufs{};
    // A cached address alone cannot tell a new draw batch which StreamOut ranges it reads. A fetch
    // that touches a pending export resolves it again, so only the clear ones are cached.
    if (dedup_epoch && batch && layout && layout->code && !layout->any_instanced &&
        layout->used_buf_count <= fast_bufs.size()) {
        bool clear = true;
        for (unsigned i = 0; i < layout->used_buf_count; ++i) {
            const auto &b = s.attrib_buffers[layout->used_bufs[i]];
            fast_bufs[i] = {b.addr, b.size, b.stride};
            // Fetches round the address down and can read a few bytes past the binding.
            clear &= !resources.stream_overlaps(b.addr & ~3u, b.size > UINT32_MAX - 32 ? UINT32_MAX : b.size + 32);
        }
        if (clear) {
            uint64_t fh =
                (uintptr_t(layout) * 0x9E3779B97F4A7C15ull) ^ (uintptr_t(&reflection) * 0xBF58476D1CE4E5B9ull);
            fh = (fh ^ fast_bufs[0].addr ^ (uint64_t(fast_bufs[0].size) << 32)) * 0x94D049BB133111EBull;
            fh = (fh ^ (uint64_t(max_vertex) << 32 | uint32_t(push.base_vertex))) * 0xBF58476D1CE4E5B9ull;
            fh ^= fast_bufs[1].addr ^ (uint64_t(fast_bufs[0].stride) << 32) ^ (uint64_t(fast_bufs[1].size) << 16) ^
                  fast_bufs[1].stride;
            fh = (fh ^ fast_bufs[2].addr ^ (uint64_t(fast_bufs[2].size) << 32) ^ fast_bufs[2].stride) *
                 0x94D049BB133111EBull;
            fh ^= fast_bufs[3].addr ^ (uint64_t(fast_bufs[3].size) << 32) ^ (uint64_t(fast_bufs[3].stride) << 16);
            for (unsigned i = 4; i < layout->used_buf_count; ++i)
                fh = (fh ^ fast_bufs[i].addr ^ (uint64_t(fast_bufs[i].size) << 32) ^
                      (uint64_t(fast_bufs[i].stride) << 16)) *
                     0x94D049BB133111EBull;
            fh ^= fh >> 33;
            fh *= 0xFF51AFD7ED558CCDull;
            fh ^= fh >> 33;
            fast_slot = &inputs.fast_cache[fh & 63u];
            if (fast_slot->dedup_epoch == dedup_epoch && fast_slot->batch == batch &&
                fast_slot->prog_epoch == inputs.fast_prog_epoch && fast_slot->layout == layout &&
                fast_slot->refl == &reflection && fast_slot->max_vertex == max_vertex &&
                fast_slot->base_vertex == push.base_vertex && fast_slot->bufs == fast_bufs) {
                push.fetch_records = fast_slot->bda;
                push.fetch_record_count = fast_slot->count;
                return;
            }
        }
    }
    const uint64_t before_cb = r.graphics_state_epoch();
    auto &records = inputs.records;
    records.assign(count, {});
    // Interleaved attributes share one upload per guest buffer and draw.
    std::array<std::span<const uint8_t>, 16> spans{};
    std::array<abi::DeviceAddressWords, 16> addresses{};
    uint16_t used_buffers = 0;
    auto &buffers = inputs.buffers;
    buffers.resize(count);
    for (size_t n = 0; n < sem_count; ++n) {
        auto &rec = records[n];
        rec.format = uint32_t(abi::IndexMode::Missing) << abi::kFetchIndexModeShift;
        if (!layout) continue;
        const uint32_t sem = reflection.attribute_semantics[n];
        const FetchInputs::PreparedStream *ps_ptr = nullptr;
        if (sem < 256u) {
            const int8_t idx = layout->by_semantic[sem];
            if (idx >= 0) ps_ptr = &layout->prepared[size_t(idx)];
        } else {
            for (size_t si = 0; si < layout->streams.size(); ++si) {
                if (layout->streams[si].location == sem && layout->streams[si].buffer < 16) {
                    ps_ptr = &layout->prepared[si];
                    break;
                }
            }
        }
        if (!ps_ptr) continue;
        const auto &ps = *ps_ptr;
        const auto &binding = s.attrib_buffers[ps.buffer];
        rec.format = ps.packed_format;
        rec.selectors = ps.packed_selectors;
        // Fetch addresses round down from the guest address, so the upload starts at its word.
        const uint32_t misalign = binding.addr & 3;
        rec.stride = binding.stride;
        const auto fmt = ps.packed_format & abi::kFetchDataFormatMask;
        const bool bitmap = fmt == 0x25 || fmt == 0x26;
        rec.attribute_offset = ps.offset + (bitmap ? 8 * misalign : misalign);
        rec.divisor = ps.divisor;
        if (!binding.addr) continue;
        const int64_t first = ps.index_offset == abi::FetchIndexOffset::BaseVertex      ? int64_t(push.base_vertex)
                              : ps.index_offset == abi::FetchIndexOffset::StartInstance ? int64_t(push.start_instance)
                                                                                        : 0;
        const int64_t last = first + (ps.mode == abi::IndexMode::Vertex            ? int64_t(max_vertex)
                                      : ps.mode == abi::IndexMode::InstanceDivided ? (instances - 1) / ps.divisor
                                                                                   : 0);
        const uint64_t size = uint64_t(binding.size) + misalign;
        if (size > UINT32_MAX) continue;
        const uint64_t limit = std::min<uint64_t>(UINT32_MAX, size + fetch_tail(rec, ps.bytes));
        // Index and byte offset wrap at 32 bits in the shader, so a wrapped range can read anywhere.
        const uint64_t last_offset = uint64_t(last) * rec.stride + rec.attribute_offset;
        const uint64_t end = first < 0 || last > UINT32_MAX || last_offset > UINT32_MAX
                                 ? limit
                                 : (bitmap ? (last_offset >> 5) * 4 : last_offset) + ps.bytes;
        uint32_t length = std::min(limit, end > UINT32_MAX ? limit : end);
        if (length > size && !mapped_memory(binding.addr - misalign, length)) length = size;
        if (!length) continue;
        auto &span = spans[ps.buffer];
        if (length > span.size()) {
            auto *mem = mapped_memory(binding.addr - misalign, length);
            if (!mem) continue;
            span = {mem, length};
            used_buffers |= uint16_t(1u << ps.buffer);
        }
        rec.byte_length = length;
        buffers[n] = ps.buffer;
    }
    // ALU indices can reach any element of the declared buffer, independently of the draw range.
    for (size_t n = 0; n < direct.size(); ++n) {
        const auto &fetch = direct[n];
        const auto i = fetch.buffer;
        if (i >= std::size(s.attrib_buffers)) throw std::invalid_argument("vertex fetch buffer");
        const auto &binding = s.attrib_buffers[i];
        auto &rec = records[sem_count + n];
        rec.format = fetch.format;
        rec.selectors = 0x688;
        rec.stride = fetch.no_stride ? 0u : binding.stride;
        const auto misalign = binding.addr & 3u;
        rec.attribute_offset = misalign + fetch.offset;
        if (!binding.addr || !binding.size || binding.size > UINT32_MAX - misalign) continue;
        uint32_t length = binding.size + misalign;
        const auto bytes = abi::fetch_format_desc(fetch.format).bytes;
        const auto extra = fetch_tail(rec, bytes);
        if (extra && length <= UINT32_MAX - extra && mapped_memory(binding.addr - misalign, length + extra))
            length += extra;
        if (!rec.stride) length = std::min(length, rec.attribute_offset + bytes);
        auto *mem = mapped_memory(binding.addr - misalign, length);
        if (!mem) continue;
        if (length > spans[i].size()) spans[i] = {mem, length};
        used_buffers |= uint16_t(1u << i);
        rec.byte_length = length;
        buffers[sem_count + n] = i;
    }
    const bool preflight = resources.has_stream_outputs() && !std::has_single_bit(used_buffers);
    auto upload_buffer = [&](unsigned i) {
        GeometryKey key{s.attrib_buffers[i].addr & ~3u, uint32_t(spans[i].size())};
        addresses[i] = abi::make_bda(fetch_buffer(key, std::as_bytes(spans[i])).address);
    };
    for (uint16_t bm = used_buffers; bm; bm &= uint16_t(bm - 1)) {
        const unsigned i = std::countr_zero(bm);
        // Endian swaps address bytes within the last word after the logical bounds check.
        const auto base = s.attrib_buffers[i].addr & ~3u;
        const auto length = uint32_t(spans[i].size());
        if ((length & 3u) && length <= UINT32_MAX - 3) {
            const auto padded = (length + 3u) & ~3u;
            if (auto *mem = mapped_memory(base, padded)) spans[i] = {mem, padded};
        }
        if (preflight) resources.resolve_stream_geometry({base, uint32_t(spans[i].size())});
        else upload_buffer(i);
    }
    // Resolve all partial overlaps before retaining or uploading any slot-local slices.
    if (preflight)
        for (uint16_t bm = used_buffers; bm; bm &= uint16_t(bm - 1)) upload_buffer(std::countr_zero(bm));
    for (size_t i = 0; i < count; ++i)
        if (records[i].byte_length) records[i].address = addresses[buffers[i]];
    push.fetch_record_count = uint32_t(count);
    auto store_fast = [&] {
        if (fast_slot && r.graphics_state_epoch() == before_cb) {
            *fast_slot = {dedup_epoch,
                          batch,
                          inputs.fast_prog_epoch,
                          layout,
                          &reflection,
                          max_vertex,
                          push.base_vertex,
                          fast_bufs,
                          push.fetch_records,
                          uint32_t(sem_count)};
        }
    };
    if (dedup_epoch && sem_count <= 16) {
        const size_t nbytes = sem_count * sizeof(abi::FetchRecord);
        const uint64_t h = hash_bytes_fast(records.data(), nbytes);
        auto &entry = rec_cache[h & 127u];
        if (entry.epoch == dedup_epoch && entry.hash == h && entry.count == sem_count &&
            std::memcmp(entry.recs.data(), records.data(), nbytes) == 0) {
            push.fetch_records = abi::make_bda(entry.addr);
            store_fast();
            return;
        }
        const auto bda = r.upload_data(std::as_bytes(std::span(records)), alignof(abi::FetchRecord)).address;
        if (r.graphics_state_epoch() == before_cb) {
            entry.epoch = dedup_epoch;
            entry.hash = h;
            entry.count = uint32_t(sem_count);
            entry.addr = bda;
            std::memcpy(entry.recs.data(), records.data(), nbytes);
        }
        push.fetch_records = abi::make_bda(bda);
        store_fast();
        return;
    }
    push.fetch_records = upload(r, std::span(records));
    store_fast();
}

VkStencilOpState stencil_state(const uint32_t ops[4], const uint32_t masks[3]) {
    static constexpr VkStencilOp stencil[] = {VK_STENCIL_OP_KEEP,
                                              VK_STENCIL_OP_ZERO,
                                              VK_STENCIL_OP_REPLACE,
                                              VK_STENCIL_OP_INCREMENT_AND_CLAMP,
                                              VK_STENCIL_OP_DECREMENT_AND_CLAMP,
                                              VK_STENCIL_OP_INVERT,
                                              VK_STENCIL_OP_INCREMENT_AND_WRAP,
                                              VK_STENCIL_OP_DECREMENT_AND_WRAP};
    return {stencil[ops[3] & 7],
            stencil[ops[1] & 7],
            stencil[ops[2] & 7],
            VkCompareOp(ops[0] & 7),
            masks[0],
            masks[1],
            masks[2]};
}

void limit_extent(VkExtent2D &extent, const RawView &target) {
    const auto mip = target.range.baseMipLevel;
    extent.width = std::min(extent.width, std::max(1u, target.image->extent.width >> mip));
    extent.height = std::min(extent.height, std::max(1u, target.image->extent.height >> mip));
}

// The guest's constant offset counts units of 2^exponent, -16 for D16 and -24 for D24 buffers.
// With VK_EXT_depth_bias_control every attachment takes the exact offset, as a depth or in exact units
// of 2^-bits (2^-24 on float attachments), since UNORM units may be up to twice 2^-bits without
// depthBiasExact. Otherwise UNORM attachments bias in units of 2^-bits and float attachments use the
// D24 unit near 1. A float guest buffer counts
// units of 2^(e+exponent) for the primitive's largest exponent e, where Vulkan's float unit is
// 2^(e-23).
void polygon_offset(Device &dev, const State &s, VkFormat depth, DrawState &d, bool back) {
    const unsigned face = back ? 2 : 0;
    d.depth_bias = back ? s.polygon_offset_back : s.polygon_offset_front;
    d.bias_slope = s.polygon_offset[face];
    d.bias_constant = s.polygon_offset[face + 1];
    d.absolute_bias = false;
    if (d.depth_bias && s.polygon_offset_exponent < 0) {
        if (s.polygon_offset_float) {
            if (depth == VK_FORMAT_D32_SFLOAT || depth == VK_FORMAT_D32_SFLOAT_S8_UINT)
                d.bias_constant = std::ldexp(d.bias_constant, s.polygon_offset_exponent + 23);
        } else {
            const int bits = depth == VK_FORMAT_D16_UNORM ? 16 : depth == VK_FORMAT_D24_UNORM_S8_UINT ? 24 : 0;
            d.absolute_bias = dev.cmd_set_depth_bias2 != nullptr;
            const bool as_depth =
                d.absolute_bias && dev.depth_bias_representation == VK_DEPTH_BIAS_REPRESENTATION_FLOAT_EXT;
            d.bias_constant = std::ldexp(d.bias_constant, s.polygon_offset_exponent + (as_depth ? 0
                                                                                       : bits   ? bits
                                                                                                : 24));
        }
    }
    d.bias_clamp = dev.enabled.depthBiasClamp ? s.polygon_offset[4] : 0.f;
}

// The draw's clip distances: the enabled user planes, then the Z plane that depth clamping would
// stop clipping when the guest disables only the other one. Planes are in guest clip space.
uint32_t clip_planes(const ShaderRegisters *regs, std::array<float, 4 * abi::kMaxClipDistances> *planes = nullptr) {
    if (!regs) return 0;
    uint32_t count = regs->clip_planes;
    if (planes) std::copy_n(&regs->ucp[0][0], 4 * count, planes->begin());
    if (regs->depth_unclipped == 1 || regs->depth_unclipped == 2) {
        // Far: z <= w. Near: z >= 0, or z >= -w without DX_CLIP_SPACE_DEF.
        const bool far = regs->depth_unclipped == 1;
        const std::array<float, 4> plane{0, 0, far ? -1.f : 1.f, far || !regs->zero_to_one ? 1.f : 0.f};
        if (planes) std::copy(plane.begin(), plane.end(), planes->begin() + 4 * count);
        ++count;
    }
    return count;
}

bool draw_state(Device &dev, const State &s, VkExtent2D extent, VkFormat depth, DrawState &d, abi::StageData &vs) {
    const float x = s.viewport[0], y = s.viewport[1], w = s.viewport[2], h = s.viewport[3];
    const float x0 = std::min(x, x + w), y0 = std::min(y, y + h), aw = std::abs(w), ah = std::abs(h);
    const float left = std::max(0.f, x0), top = std::max(0.f, y0);
    const float width = std::min(x0 + aw, float(extent.width)) - left;
    const float height = std::min(y0 + ah, float(extent.height)) - top;
    if (!(width > 0 && height > 0 && std::isfinite(w) && std::isfinite(h))) return false;
    const auto unit = [](float depth) { return std::isnan(depth) ? 0.f : std::clamp(depth, 0.f, 1.f); };
    // The Y sign goes to the Vulkan viewport. Its width cannot be negative, so a mirrored X negates clip X
    // instead. Both reproduce the guest's window coordinates, where facing is decided, so the front face
    // needs no change.
    const bool y_down = h > 0;
    d.viewport = {
        left, y_down ? top + height : top, width, y_down ? -height : height, unit(s.viewport[4]), unit(s.viewport[5])};
    uint32_t sx = std::min(s.scissor[0], extent.width), sy = std::min(s.scissor[1], extent.height);
    d.scissor = {{int(sx), int(sy)},
                 {std::min(s.scissor[2], extent.width - sx), std::min(s.scissor[3], extent.height - sy)}};
    if (!d.scissor.extent.width || !d.scissor.extent.height) return false;
    const float y_center = (2 * (y0 - top) + ah) / height - 1;
    vs.viewport[0] = w / width;
    vs.viewport[1] = ah / height;
    vs.viewport[2] = (2 * (x0 - left) + aw) / width - 1;
    vs.viewport[3] = y_down ? -y_center : y_center;
    if (auto *regs = s.shader_regs) {
        if (regs->window_map) {
            const float *map = regs->window;
            vs.viewport[0] = 2 * map[0] / width;
            vs.viewport[1] = -2 * map[1] / height;
            vs.viewport[2] = 2 * map[2] / width - 1;
            vs.viewport[3] = 1 - 2 * map[3] / height;
        }
        if (regs->native_point_size) {
            vs.alpha[2] = regs->native_point_size;
        } else if (regs->vertex_point_size) {
            vs.alpha[0] = (regs->point_limits & 65535) / 8.f;
            vs.alpha[1] = std::max(vs.alpha[0], (regs->point_limits >> 16) / 8.f);
            vs.alpha[2] = 1.f / width;
            vs.alpha[3] = 1.f / height;
        } else if (regs->points) {
            vs.alpha[2] = (regs->point_size >> 16) / (8.f * width);
            vs.alpha[3] = (regs->point_size & 65535) / (8.f * height);
        }
    }
    d.depth_test = s.depth_test;
    d.depth_write = s.depth_test && s.depth_write;
    d.depth_compare = VkCompareOp(s.depth_func & 7);
    d.stencil_test = s.stencil_test;
    d.front = stencil_state(s.stencil_front, s.stencil_front_mask);
    d.back = s.back_stencil ? stencil_state(s.stencil_back, s.stencil_back_mask) : d.front;
    d.front_face = s.front_face_cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    d.cull = (s.cull_front ? VK_CULL_MODE_FRONT_BIT : 0) | (s.cull_back ? VK_CULL_MODE_BACK_BIT : 0);
    polygon_offset(dev, s, depth, d, s.cull_front);
    d.line_width = dev.enabled.wideLines ? std::clamp(s.line_width, dev.properties.limits.lineWidthRange[0],
                                                      dev.properties.limits.lineWidthRange[1])
                                         : 1.f;
    std::copy_n(s.blend_constant, 4, d.constants);
    return true;
}

// The pixels a draw can write (with optional padding for linear-filter/derivative borders),
// clamped to the attachment.
VkRect2D draw_scissor_rect(const State &s, VkExtent2D extent, uint32_t pad = 0) {
    const float x = s.viewport[0], y = s.viewport[1], w = s.viewport[2], h = s.viewport[3];
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h)) return {{0, 0}, extent};
    const auto span = [pad](float from, float size, uint32_t scissor, uint32_t scissor_size, uint32_t limit) {
        const float lo = std::clamp(std::floor(std::min(from, from + size)), 0.f, float(limit));
        const float hi = std::clamp(std::ceil(std::max(from, from + size)), 0.f, float(limit));
        const uint32_t first = std::max(uint32_t(lo), std::min(scissor, limit));
        const uint32_t last =
            std::min(uint32_t(hi), uint32_t(std::min<uint64_t>(uint64_t(scissor) + scissor_size, limit)));
        if (last <= first) return std::pair{first, 0u};
        const uint32_t pfirst = first > pad ? first - pad : 0u;
        const uint32_t plast = uint32_t(std::min<uint64_t>(uint64_t(last) + pad, limit));
        return std::pair{pfirst, plast - pfirst};
    };
    const auto [sx, width] = span(x, w, s.scissor[0], s.scissor[2], extent.width);
    const auto [sy, height] = span(y, h, s.scissor[1], s.scissor[3], extent.height);
    return {{int32_t(sx), int32_t(sy)}, {width, height}};
}
}

struct StageOptions {
    abi::StageCompileOptions vs, ps;
    abi::InlineBlocks vs_inline, ps_inline;
};
StageOptions stage_options(const Device &device, const Program &program, const PipelineSet &set,
                           const PipelineState &state) {
    StageOptions out;
    // Avoid making the driver inline the software border taps only to specialize them away.
    const auto options = [&device](const auto &stage, bool border, abi::InlineBlocks &layout) {
        using S = std::decay_t<decltype(stage)>;
        auto opt = compile_options(device, bool(stage.source_snapshot),
                                   std::is_same_v<S, TranslatedPs> && device.shader_demote);
        opt.quad_derivatives = std::is_same_v<S, TranslatedPs> && device.fragment_quad_ops;
        const bool direct = opt.emitter == abi::SpirvEmitter::Direct;
        opt.omit_soft_border = !border && direct && !stage.reflection.textures.empty();
        layout = direct ? abi::inline_blocks(stage.reflection.caps) : abi::InlineBlocks{};
        opt.inline_blocks = layout.mask != 0;
        if (direct && stage.reflection.caps.alu_vector_count)
            opt.register_binding = device.push_registers ? abi::RegisterBinding::Push : abi::RegisterBinding::Stage;
        return opt;
    };
    out.vs = options(program.vs, state.vs_soft_border, out.vs_inline);
    out.vs.fetch_formats = set.fetch_formats;
    out.vs.clip_distances = program.clip_distances;
    out.vs.fragment_clip = program.fragment_clip;
    out.ps = options(program.ps, state.ps_textures != PsTextureMode::Normal, out.ps_inline);
    out.ps.minor_axis = state.ps_textures == PsTextureMode::MinorAxis;
    if (program.fragment_clip) {
        out.ps.clip_distances = program.clip_distances;
        out.ps.fragment_clip = true;
    }
    if (out.ps.omit_soft_border && program.ps.reflection.textures.size() <= abi::kPushTextureCount)
        out.ps.texture_binding =
            device.cmd_push_descriptor_set ? abi::TextureBinding::PushDescriptors : abi::TextureBinding::PackedSlots;
    return out;
}

struct Raster::Impl {
    Device &device;
    Recorder &r;
    Resources &resources;
    PipelineFactory pipeline_factory;
    WarmArchive archive;
    std::unique_ptr<PreparedShaders> prepared_shaders;
    std::span<const WarmPipelineRecipe> pending_prewarm;
    // Draws record without color writes, for the draw mask (gx2_vk_debug.h).
    bool mask_colors{};
    struct CaptureEntry {
        std::shared_ptr<CaptureProgram> program;
        uint64_t last_used{};
        uint16_t tex_mask{};
    };
    struct FastCaptureProg {
        uint32_t vs_addr{}, vs_size{}, copy_stride{};
        RingStage ring_stage{RingStage::None};
        uint64_t regs_gen{}, batch{};
        uint16_t bound_mask{};
        std::array<uint32_t, 16> tex_sig{};
        CaptureEntry *entry{};
    };
    std::map<std::string, Program> programs;
    std::map<std::string, CaptureEntry> capture_programs;
    struct WarmCapture {
        std::future<std::shared_ptr<CapturePipeline>> pipeline;
        size_t prewarm_id{};
    };
    std::map<StageDigest, WarmCapture> warm_captures;
    std::array<FastCaptureProg, 16> fast_capture_programs{};
    std::unique_ptr<State> gs_stage_scratch;
    std::vector<uint32_t> capture_inputs_scratch, gs_markers_scratch, gs_prim_ids_scratch;
    std::vector<uint8_t> capture_contents_scratch;
    std::vector<Packet::TextureUse> capture_textures_scratch;
    std::vector<ImagePtr> capture_images_scratch;
    StreamCaptureDispatch capture_dispatch;
    ConvertedIndices converted;
    latte::IndexScratch index_scratch;
    std::vector<uint32_t> capture_indices, gs_indices;
    uint64_t capture_epoch{};
    ShaderBytes shader_bytes;
    FetchInputs fetch_inputs;
    struct Selected {
        StageInput vs, ps;
        std::array<abi::NumericClass, 8> numeric{};
        uint64_t flags{};
        Program *value{};
    };
    struct SelectedBucket {
        Selected items[8];
        uint8_t count{};
        std::span<Selected> entries() { return {items, count}; }
    };
    FlatMap<uint64_t, SelectedBucket> selected;
    std::string program_key, capture_key;
    struct FastProg {
        uint32_t vs_addr{}, ps_addr{}, vs_size{}, ps_size{};
        uint64_t flags{};
        uint64_t regs_gen{}, batch{};
        // Nonzero when the draw's registers were keyed by content instead of regs_gen.
        uint64_t vs_regs_hash{}, ps_regs_hash{};
        uint8_t color_set_mask{};
        std::array<abi::NumericClass, 8> color_numeric{};
        uint16_t vs_bound_mask{}, ps_bound_mask{};
        // Packed view classes of the bound textures.
        std::array<uint16_t, 16> vs_tex_sig{}, ps_tex_sig{};
        Program *prog{};
    };
    std::array<std::array<FastProg, 2>, 64> fast_programs{};
    uint8_t fast_prog_rr{};
    // The entry of the program that the last call of program() returned, if it has one.
    const FastProg *selected_prog{};
    bool cube_linear_gather_823{};
    template<typename Stage>
    struct ModuleCacheEntry {
        std::shared_ptr<StageTask<Stage>> task;
        uint64_t last_used{};
    };
    std::map<StageDigest, ModuleCacheEntry<TranslatedVs>> vertex_modules;
    std::map<StageDigest, ModuleCacheEntry<TranslatedPs>> pixel_modules;
    uint64_t module_epoch{};
    uint64_t program_epoch{};
    // Counts programs erased, so pointers into a program's reflection never outlive it unnoticed.
    uint64_t program_evict_epoch{};
    const size_t program_limit = std::getenv("RECOMP_VK_TEST_SMALL_CACHE") ? 2 : 4096;
    // Draw with a stopgap pipeline that was compiled in advance until the exact one is ready. Only with a prepared set.
    bool generic_first{};
    std::vector<Packet> pending;
    unsigned recorded_draws{};
    std::vector<AttachmentSet> batch_attachments;
    std::vector<DrawState> batch_draw_states;
    std::vector<Packet::TextureUse> pending_textures;
    std::vector<abi::TextureRecord> vs_tex_records, ps_tex_records;
    // Deduplicated per-batch resource owners (eliminates per-Packet shared_ptr atomics).
    uint64_t batch_retain_epoch{1};
    std::vector<ImagePtr> batch_images;
    std::vector<PipelinePtr> batch_pipelines;
    std::vector<std::shared_ptr<void>> batch_owners;
    std::vector<QueuedPipeline> batch_futures;
    FrameArena arena;
    FlatMap<Image *, uint32_t> batch_img_seen;
    FlatSet<const void *> batch_pipe_seen, batch_owner_seen;
    using PushWords = std::array<uint32_t, abi::kGraphicsPushConstantsSize / 4>;
    PushWords last_push{};
    bool last_push_valid{};
    uint64_t last_compute_epoch{};
    std::array<VkDescriptorImageInfo, abi::kPushTextureCount> last_descriptors{};
    uint32_t last_descriptor_count{};
    uint64_t last_cb_epoch{};
    VkPipeline last_pipeline{};
    VkBuffer last_ib{};
    VkDeviceSize last_ib_off{};
    bool has_last_dynamic{};
    DrawState last_dynamic{};
    uint16_t last_dynamic_idx{UINT16_MAX};
    uint64_t staged_cb_epoch{}, staged_batch{};
    uint64_t ubo_cache_epoch{1}, stage_dedup_epoch{1};
    struct UboCacheEntry {
        uint64_t epoch{}, key{};
        VkDeviceAddress addr{};
    };
    std::array<std::array<UboCacheEntry, 2>, 1024> ubo_cache{};
    // Guest ranges the live entries cover, and which entries those are, for ranged invalidation.
    uint64_t ubo_range_lo{UINT64_MAX}, ubo_range_hi{0};
    std::array<uint16_t, 512> ubo_active_slots{};
    uint32_t ubo_active_count{};
    uint64_t shader_inval_epoch{1}, last_host_inval_seq{}, last_host_full_inval{};
    uint8_t cache_rr{};
    struct AluCacheEntry {
        uint64_t epoch{}, hash{};
        uint32_t count{};
        VkDeviceAddress bda{};
        std::array<uint32_t, 64> words{};
    };
    std::array<std::array<std::array<AluCacheEntry, 2>, 256>, 2> alu_cache{};
    struct TexRecCacheEntry {
        uint64_t epoch{}, hash{};
        uint32_t count{};
        bool soft_border{};
        VkDeviceAddress addr{};
        std::array<uint64_t, 8> slot_pairs{};
        std::array<abi::TextureRecord, 8> recs{};
    };
    std::array<TexRecCacheEntry, 256> tex_rec_cache{};
    struct BlockRefCacheEntry {
        uint64_t epoch{}, hash{};
        uint32_t count{};
        VkDeviceAddress addr{};
        std::array<abi::BlockRef, 16> blocks{};
    };
    std::array<std::array<BlockRefCacheEntry, 2>, 256> block_ref_cache{};
    struct StageDataCacheEntry {
        uint64_t epoch{}, hash{};
        VkDeviceAddress addr{};
        abi::StageData data{};
    };
    std::array<std::array<std::array<StageDataCacheEntry, 2>, 256>, 2> stage_data_cache{};
    std::array<FetchRecCacheEntry, 128> fetch_rec_cache{};
    struct FastSampMemo {
        uint32_t w0{}, w1{}, flags{};
        Resources::Sampler *sampler{};
    };
    // Direct mapped by sampler key.
    std::array<FastSampMemo, 16> fast_samp_memo{};
    static size_t samp_memo_index(const Resources::SamplerKey &k) {
        return ((k.w0 ^ k.w1 ^ k.flags) * 0x9E3779B1u) >> 28;
    }
    struct CachedAtt {
        uint64_t ver{};
        uint32_t aa{};
        uint32_t mip_raw{}, slice_raw{};
        Surface surface{};
        BorrowedView view{};
    };
    std::array<CachedAtt, 8> last_color_att{};
    CachedAtt last_depth_att{};
    struct ResolvedTargets {
        AttachmentSet att;
        std::array<const ImagePtr *, 8> color_owners{};
        std::array<void *, 8> color_tokens{};
        const ImagePtr *depth_owner{};
        void *depth_token{};
        VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
        // Only the first color_count colors are ever set.
        void reset() {
            for (unsigned i = 0; i < att.color_count; ++i) {
                att.colors[i] = {};
                color_owners[i] = nullptr;
                color_tokens[i] = nullptr;
            }
            att.depth = {};
            att.extent = {UINT32_MAX, UINT32_MAX};
            att.color_count = 0;
            att.depth_feedback = att.depth_writes = false;
            att.scale = 1;
            depth_owner = nullptr;
            depth_token = nullptr;
            samples = VK_SAMPLE_COUNT_1_BIT;
        }
    } resolved;
    struct PreparedDraw {
        PipelineState pipeline;
        DrawState dynamic;
        float viewport[4]{}, alpha[4]{};
        bool depth_writes{};
    } prepared;
    // What a lookup found for one texture use.
    enum TextureUseFlags : uint8_t {
        kUseReusable = 1,
        // Reusable, and not a render target. What a target holds and how a draw may read it depend on more than the
        // binding.
        kUseKeepsBinding = 2,
        kUseDepthFeedback = 4,
        kUseSoftBorder = 8,
        // The sampler registers and the view's format alone chose the sampler.
        kUsePlainSampler = 16,
    };
    // The sampler of the last draw's use, for a use whose sampler registers did not change.
    struct KeptSampler {
        VkSampler handle;
        uint32_t slot;
        VkFormat format;
        uint64_t graphics;
        bool mipmapped;
    };
    // A pixel texture that repeat_draw() binds in place of the last one of the use, which has the same format.
    struct NewTexture {
        uint32_t use, image_slot, batch_idx;
        BorrowedView view;
    };
    std::vector<NewTexture> new_textures;
    struct DrawIndices {
        Recorder::BufferSlice slice;
        VkPrimitiveTopology primitive;
        uint32_t count, max_vertex;
    };
    struct LastDraw {
        const State *source{};
        Program *program{};
        const FetchInputs::Layout *layout{};
        // The exact pipeline. Only a later draw's lookup can evict it, and that draw ends the reuse first.
        PipelineSlot *pipeline{};
        uint64_t batch{}, retain{}, graphics{}, targets{}, samples{}, stream{}, fetch_layout{}, dedup{}, shader_inval{};
        uint64_t program_gen{}, targets_gen{}, draw_state_gen{}, vbs_gen{};
        struct Stage {
            uint64_t textures{}, samplers{};
            bool feedback{}, reusable{}, soft{};
            std::vector<uint8_t> uses; // TextureUseFlags
            // The stage data, unless the draw changed the constants or added clip planes.
            bool staged{};
            abi::DeviceAddressWords data{}, alu{};
            uint64_t alu_gen{};
            uint32_t bools{};
            std::array<uint32_t, 2> step_rates{};
        } stages[2];
        GeometryKey index_key{};
        DrawIndices index{};
        uint64_t index_upload{}, index_evict{};
        bool has_index{};
        abi::TextureBinding texture_binding{};
        float attachment_scale{};
        uint32_t mode{}, aniso{};
        float scale{};
        bool masked{}, wire{}, depth_writes{}, push_descriptors{}, border_headroom{};
        bool dual{};
        uint32_t max_vertex{}, instances{}, start_instance{};
        int32_t base_vertex{};
        abi::DeviceAddressWords fetch_records{};
        uint32_t fetch_count{};
        std::array<uint32_t, 7> pushed_textures{};
        const ShaderRegisters *regs{};
        // A repeat can change ALU constants, pixel textures, vertex fetches and automatic index counts.
        bool repeatable{};
    } previous;
    std::vector<uint8_t> capture_uses;
    std::array<uint32_t, 1024> converted_alu{};
    std::vector<uint8_t> wrapped_ring;
    // stage() scratch. Each call clears the entries it uses.
    std::array<abi::BlockRef, 32> block_refs{};
    std::array<std::array<uint32_t, 1024>, 2> last_alu_words{};
    std::array<uint32_t, 2> last_alu_count{};
    std::array<VkDeviceAddress, 2> last_alu_bda{};
    std::array<uint64_t, 2> last_alu_gen{};
    struct OcclusionScope {
        std::shared_ptr<const uint64_t> receipt;
        // Pixels of the scope's attachments per guest pixel.
        float area = 1;
        uint32_t slot{};
        uint64_t saved{};
    };
    // Scopes drawn between two counter events. Queued draws add theirs when they are issued.
    using OcclusionInterval = std::shared_ptr<std::vector<OcclusionScope>>;
    struct OcclusionQueryRing {
        static constexpr uint32_t capacity = 2048;
        Device &device;
        VkQueryPool pool{};
        uint32_t head{};
        std::atomic<uint32_t> used{};

        explicit OcclusionQueryRing(Device &device) : device(device) {
            VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            info.queryType = VK_QUERY_TYPE_OCCLUSION;
            info.queryCount = capacity;
            check(vkCreateQueryPool(device.logical(), &info, nullptr, &pool), "create occlusion query pool");
        }
        ~OcclusionQueryRing() { vkDestroyQueryPool(device.logical(), pool, nullptr); }
        // The scope's submission has completed, so this does not block.
        void retire(OcclusionScope &scope) {
            if (scope.slot == UINT32_MAX) return;
            if (*scope.receipt)
                check(vkGetQueryPoolResults(device.logical(), pool, scope.slot, 1, sizeof(scope.saved), &scope.saved,
                                            sizeof(scope.saved), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
                      "read occlusion result");
            scope.slot = UINT32_MAX;
            --used;
        }
    };
    struct OcclusionCounter {
        std::mutex lock;
        std::shared_ptr<OcclusionQueryRing> ring;
        std::deque<OcclusionInterval> queue;
        uint64_t samples{};
        std::atomic<uint64_t> pending{0};
        uint64_t read_scopes(std::vector<OcclusionScope> &scopes) {
            for (auto &query : scopes) {
                ring->retire(query);
                const auto value = query.saved;
                // A scaled scope still counts as visible when it covers less than one guest pixel.
                samples += query.area == 1 || !value ? value : std::max<uint64_t>(1, std::llround(value / query.area));
            }
            return samples;
        }
        static uint64_t resolve(const std::shared_ptr<void> &ctx) {
            auto &self = *static_cast<OcclusionCounter *>(ctx.get());
            std::lock_guard guard(self.lock);
            if (!self.queue.empty()) {
                auto scopes = std::move(self.queue.front());
                self.queue.pop_front();
                self.pending.fetch_sub(1, std::memory_order_release);
                self.read_scopes(*scopes);
            }
            return self.samples;
        }
    };
    OcclusionInterval occlusion_scopes = std::make_shared<std::vector<OcclusionScope>>();
    bool occlusion_drawn{};
    std::vector<OcclusionInterval> batch_queries;
    std::shared_ptr<OcclusionCounter> occlusion_counter;
    unsigned open_queries{};
    std::vector<TextureSpan> pending_writes;
    SmallVector<TextureSpan, 8> pending_stream_reads;
    // A copy, clear or resolve queued between draws. Clears and resolves cover one image plane.
    struct Crop {
        size_t before_draw;
        ImagePtr from, to;
        PlanCrop::Kind kind = PlanCrop::Kind::Copy;
        VkImageSubresourceRange range{};
        VkClearValue value{};
        VkExtent2D size{};
        float scale = 1;
    };
    std::vector<Crop> pending_crops;
    // flush() scratch: what each draw writes and samples, and the order the planner chose.
    std::vector<PlanDraw> plan_draws;
    std::vector<PlanCrop> plan_crops;
    std::vector<PlanAccess> plan_images;
    size_t plan_att_count{};
    Plan plan;
    // Dead stores per step: colors (bits 0-7), depth (8) and stencil (9).
    std::vector<uint16_t> dead_stores;
    std::vector<const Crop *> step_resolves;
    std::vector<Resources::PixelCopy> crop_batch;
    uint64_t pending_writes_lo{UINT64_MAX}, pending_writes_hi{0};
    std::vector<uint64_t> image_scope;
    std::vector<VkPipelineStageFlags2> image_stages;
    std::vector<uint32_t> issue_tex_indices;
    uint64_t scope{};
    Counts counts{};
    const bool profile = frame_profiling_requested();
    const bool shader_times = std::getenv("RECOMP_LATTE_SHADER_TIMES");
    const bool sync =
        getenv("RECOMP_LATTE_SYNC_SHADERS") && std::string_view(getenv("RECOMP_LATTE_SYNC_SHADERS")) == "1";
    Compiler compiler;

    bool scales_attachments(const AttachmentSet &att, float scale) const {
        if (att.depth_feedback || !scale_size(att.extent, scale)) return false;
        for (unsigned i = 0; i < att.color_count; ++i)
            if (att.colors[i].image && !scales(device, *att.colors[i].image, scale)) return false;
        return !att.depth.image || scales(device, *att.depth.image, scale);
    }

    void clear_batch_state() {
        previous.source = nullptr;
        pending.clear();
        pending_crops.clear();
        batch_attachments.clear();
        batch_draw_states.clear();
        pending_textures.clear();
        pending_writes.clear();
        pending_stream_reads.clear();
        pending_writes_lo = UINT64_MAX;
        pending_writes_hi = 0;
        batch_images.clear();
        batch_pipelines.clear();
        batch_owners.clear();
        batch_futures.clear();
        batch_queries.clear();
        reset_retention();
        arena.reset();
    }
    void reset_retention() {
        batch_img_seen.clear();
        batch_pipe_seen.clear();
        batch_owner_seen.clear();
        ++batch_retain_epoch;
    }
    void reset_ubo_cache() {
        ++ubo_cache_epoch;
        ubo_range_lo = UINT64_MAX;
        ubo_range_hi = 0;
        ubo_active_count = 0;
    }
    void reset_shader_cache() { shader_bytes.reset(++shader_inval_epoch); }
    // Applies the guest cache flushes reported since the last draw, without ending the batch.
    [[gnu::always_inline]] inline void process_host_invalidations() {
        if (resources.host_inval_sequence() == last_host_inval_seq &&
            resources.host_full_inval() == last_host_full_inval) [[likely]]
            return;
        process_host_invalidations_slow();
    }
    [[gnu::noinline]] void process_host_invalidations_slow() {
        const uint64_t seq = resources.host_inval_sequence(), full = resources.host_full_inval();
        const bool all = full != last_host_full_inval || seq - last_host_inval_seq > Resources::host_inval_capacity();
        const uint64_t first = last_host_inval_seq;
        last_host_inval_seq = seq;
        last_host_full_inval = full;
        if (all) {
            reset_ubo_cache();
            reset_shader_cache();
            return;
        }
        for (uint64_t at = first; at < seq; ++at) {
            const auto range = resources.host_inval_at(at);
            const uint64_t begin = range.addr, end = begin + range.size;
            if (begin < ubo_range_hi && ubo_range_lo < end) {
                for (uint32_t i = 0; i < ubo_active_count; ++i) {
                    auto &entry = ubo_cache[ubo_active_slots[i] >> 1][ubo_active_slots[i] & 1u];
                    const uint64_t entry_begin = entry.key >> 32, entry_end = entry_begin + uint32_t(entry.key);
                    if (entry.epoch == ubo_cache_epoch && entry_begin < end && begin < entry_end) entry.epoch = 0;
                }
            }
            if (shader_bytes.overlaps(begin, end)) reset_shader_cache();
        }
    }
    void sync_cb_caches(uint64_t cb_epoch, uint64_t batch) {
        process_host_invalidations();
        if (staged_cb_epoch != cb_epoch) {
            staged_cb_epoch = cb_epoch;
            recorded_draws = 0;
            staged_batch = batch;
            reset_ubo_cache();
            ++stage_dedup_epoch;
            last_alu_count = {0, 0};
            last_alu_bda = {0, 0};
            last_alu_gen = {0, 0};
        } else if (staged_batch != batch) {
            staged_batch = batch;
            reset_ubo_cache();
            // ALU generations are local to a CP, and a new batch can switch processors.
            last_alu_gen = {};
        }
    }
    bool is_image_in_pending(const Image *img) const {
        if (pending.empty() && batch_images.empty() && pending_crops.empty()) return false;
        if (!img) return !pending.empty();
        if (batch_img_seen.contains(const_cast<Image *>(img))) return true;
        for (const auto &c : pending_crops)
            if (c.from.get() == img || c.to.get() == img) return true;
        return false;
    }
    bool is_image_written_in_pending(const Image *img) const {
        if (pending.empty() && pending_crops.empty()) return false;
        if (!img) return !pending.empty();
        auto matches_target = [img](const Image *target) {
            return target && (target == img || (target->scaled && target->scaled->image.get() == img));
        };
        for (const auto &att : batch_attachments) {
            for (unsigned i = 0; i < att.color_count; ++i)
                if (matches_target(att.colors[i].image)) return true;
            if (matches_target(att.depth.image)) return true;
        }
        for (const auto &c : pending_crops)
            if (matches_target(c.to.get())) return true;
        return false;
    }
    uint32_t retain_batch_image(const ImagePtr &img) {
        auto [it, added] = batch_img_seen.try_emplace(img.get(), uint32_t(batch_images.size()));
        if (added) batch_images.push_back(img);
        return it->second;
    }
    void retain_batch_pipeline(const PipelinePtr &pipe) {
        if (batch_pipe_seen.insert(pipe.get()).second) batch_pipelines.push_back(pipe);
    }
    void retain_batch_owner(const std::shared_ptr<void> &owner) {
        if (owner && batch_owner_seen.insert(owner.get()).second) batch_owners.push_back(owner);
    }
    Impl(Device &dev, Recorder &rec, Resources &res, uint64_t title)
        : device(dev), r(rec), resources(res),
          pipeline_factory(dev, [this](const StageDigest &digest) { return prepared_cache(digest); }),
          archive(dev, title), image_scope(dev.descriptors().capacity.images),
          image_stages(dev.descriptors().capacity.images) {
        cube_linear_gather_823 =
            device.optimal_features(VK_FORMAT_R32G32B32A32_SFLOAT) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        pending.reserve(1024);
        pending_textures.reserve(2048);
        batch_attachments.reserve(16);
        batch_draw_states.reserve(32);
        batch_img_seen.reserve(64);
        batch_pipe_seen.reserve(32);
        batch_owner_seen.reserve(64);
        occlusion_counter = std::make_shared<OcclusionCounter>();
        r.on_descriptor_pressure([this] { flush_queued_draws(); }, [this] { return !pending.empty(); },
                                 [this] { clear_batch_state(); });
        resources.on_texture_overwrite([this] { flush_queued_draws(); },
                                       [this](const Image *img) { return is_image_in_pending(img); },
                                       [this](const Image *img) { return is_image_written_in_pending(img); });
        if (archive.file.enabled()) {
            auto prefetched = archive.file.take_prefetched(dev);
            auto loaded = prefetched ? std::move(*prefetched) : archive.file.load();
            prepared_shaders = loaded.prepared ? std::move(loaded.prepared) : archive.file.load_prepared();
            const char *stopgaps = std::getenv("RECOMP_LATTE_GENERIC_FIRST");
            // A draw that waits for its shaders waits for the exact pipeline.
            generic_first = !sync && (!stopgaps || std::string_view(stopgaps) != "0") && prepared_shaders->size();
            const auto prepared = [&](const StageDigest &digest) {
                return prepared_shaders->state(digest) == PreparedShaders::State::Ready ? std::optional(digest)
                                                                                        : std::nullopt;
            };
            for (auto &saved : loaded.recipes) {
                if (archive.recipes.size() >= PipelineArchive::limit) break;
                if (!archive.recipe_keys.insert(saved.key).second) continue;
                saved.vertex.prepared = prepared(saved.key.vertex);
                saved.fragment.prepared = prepared(saved.key.fragment);
                const auto &recipe = archive.recipes.emplace_back(std::move(saved));
                archive.prewarmed_vs.try_emplace(recipe.key.vertex, &recipe.vertex);
                archive.prewarmed_ps.try_emplace(recipe.key.fragment, &recipe.fragment);
            }
            // Prewarming the whole file would evict the earliest pipelines before their first draw.
            pending_prewarm = archive.recipes;
            const auto count = archive.completed_limit - archive.completed_limit / 8;
            for (size_t i = 0; i < count && !pending_prewarm.empty(); ++i) prewarm_next();
            for (auto &saved : loaded.captures) prewarm_capture(std::move(saved));
        }
    }
    std::shared_ptr<PipelineCache> prepared_cache(const StageDigest &digest) {
        const auto data = prepared_shaders->driver(digest);
        return data.empty() ? nullptr : std::make_shared<PipelineCache>(device, data);
    }
    std::shared_ptr<CapturePipeline> build_capture(const StageDigest &digest, const std::vector<uint32_t> &spirv) {
        const auto cache = prepared_shaders ? prepared_cache(digest) : nullptr;
        return std::make_shared<CapturePipeline>(device, spirv, cache ? cache->handle : device.pipeline_cache());
    }
    void prewarm_capture(std::vector<uint32_t> saved) {
        const auto digest = hash_spirv_words(saved);
        if (!archive.capture_keys.insert(digest).second) return;
        const auto &spirv = archive.captures.emplace_back(std::move(saved));
        auto task = std::make_shared<std::packaged_task<std::shared_ptr<CapturePipeline>()>>(
            [this, &spirv, digest] { return build_capture(digest, spirv); });
        auto &warm = warm_captures[digest];
        warm.pipeline = task->get_future();
        warm.prewarm_id = compiler.prewarm([task] { (*task)(); });
    }
    std::shared_ptr<CapturePipeline> capture_pipeline(const std::vector<uint32_t> &spirv) {
        const auto digest = hash_spirv_words(spirv);
        if (auto warm = warm_captures.extract(digest)) {
            compiler.promote(warm.mapped().prewarm_id);
            try {
                return warm.mapped().pipeline.get();
            } catch (const std::exception &) {} // Build it again here, where the draw can report an error.
        }
        auto pipeline = build_capture(digest, spirv);
        archive.remember_capture(digest, spirv);
        return pipeline;
    }
    void prewarm_next() {
        while (!pending_prewarm.empty()) {
            const auto &recipe = pending_prewarm.front();
            auto promise = std::make_shared<PipelinePromise>();
            std::lock_guard guard(archive.lock);
            pending_prewarm = pending_prewarm.subspan(1);
            auto [it, inserted] = archive.ready.try_emplace(recipe.key, promise->get_future().share(), false);
            if (!inserted) continue;
            it->second.prewarm_id = compiler.prewarm([this, &recipe, promise = std::move(promise)] {
                try {
                    auto choice = build_pipeline(recipe.key.state, recipe.vertex, recipe.fragment);
                    archive.complete(recipe.key, *promise, std::move(choice));
                } catch (...) {
                    archive.fail(recipe.key, *promise);
                }
            });
            break;
        }
    }
    ~Impl() {
        if (occlusion_counter) {
            std::lock_guard guard(occlusion_counter->lock);
            occlusion_counter->queue.clear();
            occlusion_counter->ring.reset();
            occlusion_counter->pending.store(0, std::memory_order_release);
        }
        resources.on_texture_overwrite({});
        r.on_descriptor_pressure({});
    }

    void maybe_save_caches() {
        if (!archive.file.enabled()) return;
        bool trigger = false;
        {
            std::lock_guard lock(archive.lock);
            trigger = archive.claim_save();
        }
        if (trigger) compiler.post([this] { archive.save_snapshot(device); }, Compiler::Priority::Idle);
    }

    std::shared_ptr<PipelineChoice> build_pipeline(const PipelineState &state, const TranslatedVs &vs,
                                                   const TranslatedPs &ps, bool stopgap = false,
                                                   const PipelineFactory::StageCache &caches = {}) {
        auto build = pipeline_factory.build(
            state, vs, ps,
            [this](auto vertex, auto fragment) { compiler.parallel(std::move(vertex), std::move(fragment)); }, caches);
        auto choice = std::make_shared<PipelineChoice>();
        choice->selected = std::move(build.pipeline);
        // A stopgap is replaced before an optimized link of it would pay off.
        if (build.libraries.front() && !stopgap)
            choice->optimized = compiler.schedule(
                [this, parts = std::move(build.libraries)] { return pipeline_factory.link(parts, true); },
                Compiler::Priority::Idle);
        return choice;
    }

    void post(const std::shared_ptr<HeldJobs> &held, std::function<void()> job) {
        if (held) held->post(compiler, std::move(job));
        else compiler.post(std::move(job));
    }
    template<typename Stage, typename Cache, typename Prewarmed>
    std::shared_ptr<StageTask<Stage>> compile(const Stage &source, Cache &cache, const Prewarmed &prewarmed,
                                              const abi::StageCompileOptions &options, const StageDigest &digest,
                                              bool needed, const std::shared_ptr<HeldJobs> &held) {
        auto [it, new_module] = cache.try_emplace(digest);
        it->second.last_used = ++module_epoch;
        if (new_module || !it->second.task->request(needed)) {
            const size_t cap = std::max<size_t>(4096, 2 * program_limit);
            if (cache.size() > cap) {
                auto victim = cache.end();
                for (auto cur = cache.begin(); cur != cache.end(); ++cur) {
                    if (cur == it) continue;
                    if (victim == cache.end() || cur->second.last_used < victim->second.last_used) victim = cur;
                }
                if (victim != cache.end()) cache.erase(victim);
            }
            auto task = std::make_shared<StageTask<Stage>>();
            task->needed = needed;
            it->second.task = task;
            if (auto found = prewarmed.find(digest); found != prewarmed.end()) {
                Stage merged = source;
                merged.spirv = found->second->spirv;
                merged.spirv_hash = found->second->spirv_hash;
                merged.has_spirv_hash = found->second->has_spirv_hash;
                merged.prepared = found->second->prepared;
                merged.compile_options = options;
                std::promise<Stage> promise;
                promise.set_value(std::move(merged));
                task->future = promise.get_future().share();
                task->done = true;
                return task;
            }
            const bool stored = prepared_shaders && prepared_shaders->state(digest) == PreparedShaders::State::Ready;
            counts.stages += !stored;
            auto promise = std::make_shared<std::promise<Stage>>();
            task->future = promise->get_future().share();
            post(
                held, [this, stored, stage = source, options, digest, measure = shader_times, promise, task]() mutable {
                    try {
                        if (stored) stage.spirv = prepared_shaders->spirv(digest);
                        if (!stage.spirv.empty()) {
                            stage.spirv_hash = hash_spirv_words(stage.spirv);
                            stage.has_spirv_hash = true;
                            stage.prepared = digest;
                            stage.compile_options = options;
                            promise->set_value(std::move(stage));
                            task->complete();
                            return;
                        }
                        if (stored && task->lose()) throw std::runtime_error("a prepared stage is damaged");
                        const auto start = measure ? SDL_GetTicksNS() : 0;
                        compile_stage(stage, options);
                        if (!stage.error.empty()) throw std::invalid_argument(stage.error);
                        if (measure)
                            std::fprintf(stderr, "Latte %s %s bytes=%zu ms=%.3f\n",
                                         options.emitter == abi::SpirvEmitter::Direct ? "direct" : "shaderc",
                                         std::is_same_v<Stage, TranslatedVs> ? "VS" : "PS",
                                         stage.glsl.empty() ? stage.spirv.size() * sizeof(uint32_t) : stage.glsl.size(),
                                         (SDL_GetTicksNS() - start) / 1e6);
                        promise->set_value(std::move(stage));
                    } catch (...) {
                        promise->set_exception(std::current_exception());
                    }
                    task->complete();
                });
        }
        return it->second.task;
    }

    PipelineSet &pipelines_for(Program &program, const FetchInputs::Layout *layout) {
        const auto &semantics = program.vs.reflection.attribute_semantics;
        if (!layout || !layout->code || !program.vs.glsl.empty() || semantics.size() > 16) return program.generic;
        // Specialize one layout. Buffer addresses and strides are in the fetch records.
        // The generic pipeline handles every other layout without multiplying shader variants.
        auto &fixed = program.specialized;
        std::array<abi::FetchLayout, 16> formats;
        for (size_t n = 0; n < semantics.size(); ++n) {
            if (semantics[n] >= layout->by_semantic.size()) return program.generic;
            const auto i = layout->by_semantic[semantics[n]];
            if (i < 0) {
                formats[n].format = uint32_t(abi::IndexMode::Missing) << abi::kFetchIndexModeShift;
            } else {
                const auto &attr = layout->prepared[i];
                formats[n] = {attr.packed_format, attr.packed_selectors};
            }
            if (fixed && fixed->fetch_formats[n] != formats[n]) return program.generic;
        }
        if (!fixed) {
            auto set = std::make_unique<PipelineSet>();
            set->fetch_formats.assign(formats.begin(), formats.begin() + semantics.size());
            fixed = std::move(set);
        }
        return *fixed;
    }

    // How the set has the stopgap's stages. One that turns out to be damaged goes missing.
    std::array<PreparedShaders::State, 2> stopgap_stages(Program &program) {
        auto &digests = program.stopgap_digests;
        if (!digests) {
            const auto options = stage_options(device, program, program.stopgap, {});
            digests = {make_stage_module_digest(program.vs, options.vs),
                       make_stage_module_digest(program.ps, options.ps)};
        }
        return {prepared_shaders->state((*digests)[0]), prepared_shaders->state((*digests)[1])};
    }
    // Says why a draw that needs a new pipeline has no stopgap in spite of a set.
    void log_unprepared(Program &program) {
        const auto name = [&](PreparedShaders::State stage) {
            switch (stage) {
            case PreparedShaders::State::Ready: return "ready";
            case PreparedShaders::State::TooLarge: return "too large";
            case PreparedShaders::State::Failed: return "failed";
            case PreparedShaders::State::Missing: break;
            }
            return prepared_shaders->complete() ? "not predicted" : "not done yet";
        };
        const auto stages = stopgap_stages(program);
        const bool ready = stages[0] == PreparedShaders::State::Ready && stages[1] == PreparedShaders::State::Ready;
        log_line("Latte unprepared: vertex shader %s, pixel shader %s%s", name(stages[0]), name(stages[1]),
                 ready ? ", other draw state" : "");
    }

    // Whether the libraries of the stopgap for this draw were compiled in advance. It must match Preparation::pair.
    bool stopgap_prepared(Program &program, const PipelineState &state) {
        // Values the libraries depend on. Drivers that set them while drawing leave them at their defaults here.
        if (state.vs_soft_border || state.ps_textures != PsTextureMode::Normal || state.wireframe || state.remap_z ||
            state.clamp_z || state.provoking_last || state.alpha_to_coverage ||
            state.sample_shading != program.ps.reflection.caps.uses_sample_shading ||
            (state.sample_shading && state.samples != VK_SAMPLE_COUNT_1_BIT) ||
            topology_class(state.primitive) == VK_PRIMITIVE_TOPOLOGY_LINE_LIST)
            return false;
        return stopgap_stages(program) == std::array{PreparedShaders::State::Ready, PreparedShaders::State::Ready} &&
               check_gpl_pair_compatibility(program.vs.reflection, program.ps.reflection,
                                            device.independent_interpolation)
                   .gpl_linkable;
    }

    using OpenedCaches = std::map<StageDigest, std::shared_ptr<PipelineCache>>;
    // Whether the set has the stage and its driver cache. A cache that is read to find out goes to opened.
    template<class Stage>
    bool is_prepared(StageTask<Stage> &task, OpenedCaches &opened) {
        try {
            const auto &digest = task.future.get().prepared;
            if (!digest) return false;
            if (prepared_shaders->checked(*digest)) return true;
            auto cache = prepared_cache(*digest);
            return cache && opened.emplace(*digest, std::move(cache)).second;
        } catch (const std::exception &) {
            return false;
        }
    }

    // Archived asks only for a pipeline that is there or on its way, and may get none.
    enum class PipelineUse { Draw, Archived, Stopgap };
    // A stopgap stays out of the archive, which holds the pipelines to build when the title starts. A request for
    // a draw that has a stopgap passes the held jobs of that one.
    Future request_pipeline(Program &program, PipelineSet &set, const PipelineState &state, PipelineSlot &slot,
                            PipelineUse use, const std::shared_ptr<HeldJobs> &held) {
        slot.from_archive = false;
        const auto options = stage_options(device, program, set, state);
        const auto &vs_opt = options.vs;
        const auto &ps_opt = options.ps;
        slot.vs_inline = options.vs_inline;
        slot.ps_inline = options.ps_inline;
        slot.texture_binding = ps_opt.texture_binding;
        slot.push_registers = device.push_registers;
        // A relative read goes through the stage data, and its shader reflects all 256 vectors.
        const auto alu_pushed = [](const abi::StageCompileOptions &options, const abi::StageCapabilities &caps) {
            return options.register_binding == abi::RegisterBinding::Push && caps.alu_vector_count < 256;
        };
        slot.alu_pushed = {alu_pushed(vs_opt, program.vs.reflection.caps),
                           alu_pushed(ps_opt, program.ps.reflection.caps)};
        auto &vs = set.compiled_vs[vs_opt.omit_soft_border][vs_opt.register_binding == abi::RegisterBinding::Push];
        auto &ps = program.compiled_ps[ps_opt.minor_axis ? 2 : ps_opt.omit_soft_border];
        if (!vs.digest) vs.digest = make_stage_module_digest(program.vs, vs_opt);
        if (!ps.digest) ps.digest = make_stage_module_digest(program.ps, ps_opt);
        std::optional<WarmPipelineKey> key;
        if (archive.file.enabled() && use != PipelineUse::Stopgap) {
            key = WarmPipelineKey{*vs.digest, *ps.digest, state};
            std::lock_guard lock(archive.lock);
            if (auto found = archive.ready.find(*key); found != archive.ready.end()) {
                slot.from_archive = true;
                return found->second.request(compiler);
            }
            if (auto future = archive.live(*key)) {
                slot.from_archive = true;
                return *future;
            }
        }
        if (use == PipelineUse::Archived) return {};
        const bool needed = use != PipelineUse::Stopgap;
        if (!vs.task || !vs.task->request(needed))
            vs.task = compile(program.vs, vertex_modules, archive.prewarmed_vs, vs_opt, *vs.digest, needed, held);
        if (!ps.task || !ps.task->request(needed))
            ps.task = compile(program.ps, pixel_modules, archive.prewarmed_ps, ps_opt, *ps.digest, needed, held);
        auto pipe_promise = std::make_shared<PipelinePromise>();
        auto pipe_future = pipe_promise->get_future().share();
        if (key) {
            std::lock_guard lock(archive.lock);
            auto [it, inserted] = archive.ready.try_emplace(*key, pipe_future, true);
            if (!inserted) {
                slot.from_archive = true;
                return it->second.request(compiler);
            }
        }
        auto remaining = std::make_shared<std::atomic<int>>(2);
        auto vs_task = vs.task;
        auto ps_task = ps.task;
        // Those that wait for this stopgap.
        std::shared_ptr<HeldJobs> waiting;
        if (use == PipelineUse::Stopgap) waiting = slot.held = std::make_shared<HeldJobs>();
        auto on_stage = [this, state, key, vs_task, ps_task, pipe_promise, remaining, held, waiting]() mutable {
            if (remaining->fetch_sub(1, std::memory_order_acq_rel) != 1) return;
            post(held, [this, state, key, waiting, vs_task = std::move(vs_task), ps_task = std::move(ps_task),
                        pipe_promise = std::move(pipe_promise)]() mutable {
                try {
                    OpenedCaches opened;
                    if (waiting) {
                        const bool good = is_prepared(*vs_task, opened) && is_prepared(*ps_task, opened);
                        waiting->release(compiler, good ? Compiler::Priority::Background : Compiler::Priority::Draw);
                        if (!good) throw std::runtime_error("a prepared stage is damaged");
                    }
                    const auto &vs = vs_task->future.get();
                    const auto &ps = ps_task->future.get();
                    auto choice = build_pipeline(state, vs, ps, bool(waiting), [&](const StageDigest &digest) {
                        const auto it = opened.find(digest);
                        return it == opened.end() ? prepared_cache(digest) : it->second;
                    });
                    if (key) archive.complete(*key, *pipe_promise, std::move(choice));
                    else pipe_promise->set_value(std::move(choice));
                } catch (...) {
                    if (key) archive.fail(*key, *pipe_promise);
                    else pipe_promise->set_exception(std::current_exception());
                    return;
                }
                try {
                    if (key && archive.remember(*key, vs_task->future.get(), ps_task->future.get()))
                        compiler.post([this] { archive.save_snapshot(device); }, Compiler::Priority::Idle);
                } catch (const std::exception &e) {
                    log_line("Vulkan recipe cache update failed: %s", e.what());
                }
            });
        };
        vs_task->on_complete(on_stage);
        ps_task->on_complete(on_stage);
        return pipe_future;
    }

    static uint32_t pack_tex_sig(const Texture &t) {
        const bool cube_array = t.surface.dim == 3 && t.surface.depth > 6;
        return (uint32_t(unorm_shadow_rrrr(t)) << 31) | (uint32_t(t.surface.format) << 8) |
               (uint32_t(cube_array) << 7) | (uint32_t(t.surface.dim) << 4) | uint32_t(t.surface.aa);
    }

    // Textures whose class a FastProg cannot take from the descriptor alone: depth-capable and multisampled.
    static bool fast_prog_excluded(const Texture &t) {
        return (t.surface.format & 63u) == 0x0eu || t.surface.aa || t.surface.dim >= 6;
    }
    // Equals resources.classify(t).pack() for every texture fast_prog_excluded accepts, without calling out.
    [[gnu::always_inline]] inline uint16_t tex_view_pack(const Texture &t, bool shadow) const {
        auto view = texture_class(t);
        apply_cube_rules(view, t.surface.format, device.enabled.imageCubeArray, cube_linear_gather_823);
        if (shadow) view.unorm_shadow_rrrr = unorm_shadow_rrrr(t);
        return uint16_t(view.pack());
    }

    // Whether the textures that a stage changed since the last draw keep the view classes that chose its program.
    bool same_views(const State &s, const Program &prog, unsigned st) const {
        const uint64_t seen = previous.stages[st].textures;
        if (seen == s.textures_gen[st]) return true;
        if (!selected_prog || selected_prog->prog != &prog) return false;
        const auto *textures = st ? s.pixel_textures : s.vertex_textures;
        const auto *set = st ? s.pixel_texture_set : s.vertex_texture_set;
        const auto bound_mask = st ? selected_prog->ps_bound_mask : selected_prog->vs_bound_mask;
        const auto &views = st ? selected_prog->ps_tex_sig : selected_prog->vs_tex_sig;
        for (uint32_t mask = st ? prog.ps_tex_mask : prog.vs_tex_mask; mask; mask &= mask - 1) {
            const unsigned i = std::countr_zero(mask);
            const uint64_t gen = s.texture_slot_gen[st][i];
            if (gen && gen <= seen) continue;
            if (set[i] != bool((bound_mask >> i) & 1u)) return false;
            if (set[i] && (fast_prog_excluded(textures[i]) ||
                           tex_view_pack(textures[i], st && (prog.ps_shadow_mask & (1u << i))) != views[i]))
                return false;
        }
        return true;
    }

    Program &program(const State &s) {
        const uint32_t dual = (s.blend_enable_mask & 1u) && uses_second_source(s.blend[0]);
        if (dual && !device.enabled.dualSrcBlend) throw std::invalid_argument("unsupported GX2 dual-source draw");
        auto regs = s.shader_regs;
        const uint32_t copy_stride = regs && regs->ring_stage == RingStage::Copy ? regs->geometry->vertex_stride : 0;
        const RingStage ring_stage = copy_stride ? RingStage::Copy : RingStage::None;
        const auto exports = regs ? regs->clip_exports : ClipExports{};
        const uint32_t clips = clip_planes(regs) + exports.count();
        if (clips + exports.culls() > abi::kMaxClipDistances)
            throw std::invalid_argument("too many GX2 clip and cull distances");
        if (exports.cull && !device.enabled.shaderCullDistance)
            throw std::invalid_argument("unsupported GX2 vertex cull distances");
        const bool fragment_clip = clips && !device.enabled.shaderClipDistance;
        const uint64_t flags = (uint64_t(exports.key()) << 32) | dual | (uint32_t(regs != nullptr) << 1) |
                               (uint32_t(regs && regs->rectangle) << 2) | (uint32_t(regs && regs->points) << 3) |
                               (clips << 4) | (uint32_t(fragment_clip) << 25) | (copy_stride << 8) |
                               (uint32_t(regs && regs->native_point_size) << 23) |
                               (uint32_t(regs && regs->vertex_point_size) << 24);
        const uint32_t vs_addr = regs ? s.vertex_shader : ld32(s.vertex_shader + 0xd4);
        const uint32_t ps_addr = regs ? s.pixel_shader : ld32(s.pixel_shader + 0xa8);
        const uint32_t vs_size = regs ? regs->vs_size : ld32(s.vertex_shader + 0xd0);
        const uint32_t ps_size = regs ? regs->ps_size : ld32(s.pixel_shader + 0xa4);
        const uint64_t batch = shader_bytes.key(resources.current_batch());
        std::array<FastProg, 2> *fp_set = nullptr;
        ++counts.program_lookups;
        selected_prog = nullptr;
        // GX2's shader structures start with the registers.
        const uint64_t vs_regs_hash = regs ? regs->vs_regs_hash : hash_bytes_fast(MEM(s.vertex_shader), 52 * 4) | 1;
        const uint64_t ps_regs_hash = regs ? regs->ps_regs_hash : hash_bytes_fast(MEM(s.pixel_shader), 41 * 4) | 1;
        const uint64_t regs_gen = regs ? regs->regs_gen : 0;
        const bool hashed = vs_regs_hash && ps_regs_hash;
        if ((!regs || regs_gen) && batch) {
            const uint32_t fh = ((vs_addr >> 4) * 0x9E3779B1u) ^ ((ps_addr >> 4) * 0x85EBCA6Bu) ^ flags;
            fp_set = &fast_programs[(fh ^ (fh >> 16)) & 63u];
            const auto same_key = [&](const FastProg &fp) {
                return fp.prog && fp.vs_addr == vs_addr && fp.ps_addr == ps_addr && fp.vs_size == vs_size &&
                       fp.ps_size == ps_size && fp.flags == flags && fp.batch == batch &&
                       (hashed ? fp.vs_regs_hash == vs_regs_hash && fp.ps_regs_hash == ps_regs_hash
                               : !fp.vs_regs_hash && fp.regs_gen == regs_gen);
            };
            for (const auto &fp : *fp_set) {
                if (!same_key(fp)) continue;
                Program *p = fp.prog;
                bool ok = true;
                for (uint32_t om = p->ps_output_mask; om; om &= om - 1) {
                    const unsigned i = std::countr_zero(om);
                    const bool set = s.color_set[i];
                    if (set != bool((fp.color_set_mask >> i) & 1u) ||
                        (set &&
                         numeric_class(guest_format(s.color_buffers[i].surface.format)) != fp.color_numeric[i])) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    for (uint32_t vm = p->vs_tex_mask; vm; vm &= vm - 1) {
                        const unsigned i = std::countr_zero(vm);
                        const bool bound = s.vertex_texture_set[i];
                        if (bound != bool((fp.vs_bound_mask >> i) & 1u) ||
                            (bound && (fast_prog_excluded(s.vertex_textures[i]) ||
                                       tex_view_pack(s.vertex_textures[i], false) != fp.vs_tex_sig[i]))) {
                            ok = false;
                            break;
                        }
                    }
                }
                if (ok) {
                    for (uint32_t pm = p->ps_tex_mask; pm; pm &= pm - 1) {
                        const unsigned i = std::countr_zero(pm);
                        const bool bound = s.pixel_texture_set[i];
                        if (bound != bool((fp.ps_bound_mask >> i) & 1u) ||
                            (bound &&
                             (fast_prog_excluded(s.pixel_textures[i]) ||
                              tex_view_pack(s.pixel_textures[i], p->ps_shadow_mask & (1u << i)) != fp.ps_tex_sig[i]))) {
                            ok = false;
                            break;
                        }
                    }
                }
                if (ok) {
                    p->last_used = ++program_epoch;
                    selected_prog = &fp;
                    return *p;
                }
            }
        }
        auto store_fast_prog = [&](Program *p) {
            if (!fp_set || !p->vs.error.empty() || !p->ps.error.empty()) return;
            FastProg fp{};
            fp.vs_addr = vs_addr;
            fp.ps_addr = ps_addr;
            fp.vs_size = vs_size;
            fp.ps_size = ps_size;
            fp.flags = flags;
            fp.regs_gen = regs_gen;
            fp.batch = batch;
            if (hashed) {
                fp.vs_regs_hash = vs_regs_hash;
                fp.ps_regs_hash = ps_regs_hash;
            }
            for (uint32_t om = p->ps_output_mask; om; om &= om - 1) {
                const unsigned i = std::countr_zero(om);
                if (s.color_set[i]) {
                    fp.color_set_mask |= uint8_t(1u << i);
                    fp.color_numeric[i] = numeric_class(guest_format(s.color_buffers[i].surface.format));
                }
            }
            for (uint32_t vm = p->vs_tex_mask; vm; vm &= vm - 1) {
                const unsigned i = std::countr_zero(vm);
                if (s.vertex_texture_set[i]) {
                    const auto &t = s.vertex_textures[i];
                    if (fast_prog_excluded(t)) return;
                    fp.vs_bound_mask |= uint16_t(1u << i);
                    fp.vs_tex_sig[i] = tex_view_pack(t, false);
                }
            }
            for (uint32_t pm = p->ps_tex_mask; pm; pm &= pm - 1) {
                const unsigned i = std::countr_zero(pm);
                if (s.pixel_texture_set[i]) {
                    const auto &t = s.pixel_textures[i];
                    if (fast_prog_excluded(t)) return;
                    fp.ps_bound_mask |= uint16_t(1u << i);
                    fp.ps_tex_sig[i] = tex_view_pack(t, p->ps_shadow_mask & (1u << i));
                }
            }
            fp.prog = p;
            // Replace the same key first, then an empty way, then the older one.
            auto &ways = *fp_set;
            unsigned way = ways[0].prog && ways[0].vs_addr == vs_addr && ways[0].ps_addr == ps_addr &&
                                   ways[0].flags == flags && ways[0].vs_regs_hash == fp.vs_regs_hash &&
                                   ways[0].ps_regs_hash == fp.ps_regs_hash && ways[0].prog == p
                               ? 0u
                           : ways[1].prog && ways[1].vs_addr == vs_addr && ways[1].ps_addr == ps_addr &&
                                   ways[1].flags == flags && ways[1].vs_regs_hash == fp.vs_regs_hash &&
                                   ways[1].ps_regs_hash == fp.ps_regs_hash && ways[1].prog == p
                               ? 1u
                           : !ways[0].prog ? 0u
                           : !ways[1].prog ? 1u
                                           : (fast_prog_rr++ & 1u);
            ways[way] = fp;
            selected_prog = &ways[way];
        };
        const auto address_key = (uint64_t(vs_addr) << 32) | ps_addr;
        if (auto it = selected.find(address_key); it != selected.end()) {
            const auto &vertex = shader_bytes.get(vs_addr, vs_size, batch);
            // Inserting a new binding can move the table. The same address can also be rebound.
            std::shared_ptr<ShaderBlob> saved;
            if (vs_addr == ps_addr || !shader_bytes.bound.contains(ps_addr)) saved = vertex;
            const auto &ps_code = shader_bytes.get(ps_addr, ps_size, batch);
            const auto &vs_code = saved ? saved : vertex;
            const auto vs_masks = vs_code->usage(true, regs != nullptr);
            const auto ps_masks = ps_code->usage(false, regs != nullptr);
            std::array<uint32_t, 52> vs_reg_buf{};
            std::array<uint32_t, 52> ps_reg_buf{};
            if (regs) {
                std::copy_n(regs->vs, 52, vs_reg_buf.begin());
                std::copy_n(regs->ps, 41, ps_reg_buf.begin());
            } else {
                for (unsigned i = 0; i < 52; ++i) vs_reg_buf[i] = ld32(s.vertex_shader + i * 4);
                for (unsigned i = 0; i < 41; ++i) ps_reg_buf[i] = ld32(s.pixel_shader + i * 4);
            }
            canonicalize_vs_regs(vs_reg_buf, ring_stage, vs_masks.param_mask);
            canonicalize_ps_regs(ps_reg_buf);
            for (const auto &last : it->second.entries()) {
                if (last.flags != flags) continue;
                if (last.vs.code != vs_code && last.vs.code->bytes != vs_code->bytes) continue;
                if (last.ps.code != ps_code && last.ps.code->bytes != ps_code->bytes) continue;
                if (last.vs.regs != vs_reg_buf) continue;
                if (last.ps.regs != ps_reg_buf) continue;
                bool ok = true;
                for (uint32_t om = last.value->ps_output_mask; om; om &= om - 1) {
                    const unsigned i = std::countr_zero(om);
                    const auto nc = s.color_set[i] ? numeric_class(guest_format(s.color_buffers[i].surface.format))
                                                   : abi::NumericClass{};
                    if (last.numeric[i] != nc) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) continue;
                for (uint32_t vm = last.value->vs_tex_mask; vm; vm &= vm - 1) {
                    const unsigned i = std::countr_zero(vm);
                    const auto vc =
                        s.vertex_texture_set[i] ? resources.classify(s.vertex_textures[i]) : abi::ViewClass{};
                    if (last.vs.views[i] != vc) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) continue;
                for (uint32_t pm = last.value->ps_tex_mask; pm; pm &= pm - 1) {
                    const unsigned i = std::countr_zero(pm);
                    auto vc = s.pixel_texture_set[i] ? resources.classify(s.pixel_textures[i]) : abi::ViewClass{};
                    if ((ps_masks.shadow_mask & (1u << i)) && s.pixel_texture_set[i])
                        vc.unorm_shadow_rrrr = unorm_shadow_rrrr(s.pixel_textures[i]);
                    if (last.ps.views[i] != vc) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) continue;
                last.value->last_used = ++program_epoch;
                store_fast_prog(last.value);
                return *last.value;
            }
        }
        auto vs = stage_input(s, resources, shader_bytes, true);
        auto ps = stage_input(s, resources, shader_bytes, false);
        const auto vs_masks = vs.code->usage(true, regs != nullptr);
        const auto ps_masks = ps.code->usage(false, regs != nullptr);
        canonicalize_vs_regs(vs.regs, ring_stage, vs_masks.param_mask);
        canonicalize_ps_regs(ps.regs);
        for (unsigned i = 0; i < 16; ++i) {
            if (!(vs_masks.tex_mask & (1u << i))) vs.views[i] = {};
            if (!(ps_masks.tex_mask & (1u << i))) ps.views[i] = {};
            if ((ps_masks.shadow_mask & (1u << i)) && s.pixel_texture_set[i])
                ps.views[i].unorm_shadow_rrrr = unorm_shadow_rrrr(s.pixel_textures[i]);
        }
        std::array<abi::NumericClass, 8> numeric{};
        const uint8_t color_mask = uint8_t(ps_masks.color_mask | (dual ? 1u : 0u));
        for (unsigned i = 0; i < 8; ++i)
            if ((color_mask & (1u << i)) && s.color_set[i])
                numeric[i] = numeric_class(guest_format(s.color_buffers[i].surface.format));
        auto &key = program_key;
        key.clear();
        key.reserve(640);
        for (auto *input : {&vs, &ps}) {
            append(key, input->code->bytes.size());
            key.append(input->code->bytes);
            append(key, input->regs);
            for (auto view : input->views) append(key, view.pack());
        }
        append(key, numeric);
        append(key, flags);
        auto [it, fresh] = programs.try_emplace(std::move(key));
        auto &out = it->second;
        out.last_used = ++program_epoch;
        if (programs.size() > program_limit) {
            auto victim =
                std::ranges::min_element(programs, {}, [](const auto &entry) { return entry.second.last_used; });
            const Program *victim_ptr = &victim->second;
            if (previous.program == victim_ptr) previous.program = nullptr;
            fast_programs = {};
            ++fetch_inputs.fast_prog_epoch;
            ++program_evict_epoch;
            for (auto sit = selected.begin(); sit != selected.end();) {
                auto &bucket = sit->second;
                auto tail = std::ranges::remove(bucket.entries(), victim_ptr, &Selected::value);
                bucket.count -= tail.size();
                for (auto &entry : tail) entry = {};
                if (!bucket.count) sit = selected.erase(sit);
                else ++sit;
            }
            programs.erase(victim);
        }
        auto vd = sampler_dims(vs), pd = sampler_dims(ps);
        auto code = [](const StageInput &input) { return reinterpret_cast<const uint8_t *>(input.code->bytes.data()); };
        VsTranslateInput v{code(vs), uint32_t(vs.code->bytes.size()), vs.regs.data(), 52, vd.data(), vs.views.data()};
        v.vertex_id = v.register_draw = regs != nullptr;
        v.rectangle = regs && regs->rectangle;
        if (v.rectangle && vs.regs[16]) v.rectangle_params = interpolated_params(vs.regs, ps.regs, vs_masks.param_mask);
        v.points = regs && regs->points;
        v.native_points = regs && regs->native_point_size;
        v.vertex_point_size = regs && regs->vertex_point_size;
        if (copy_stride) {
            v.ring_stage = RingStage::Copy;
            v.copy_stride = copy_stride;
        }
        v.clip_distances = clips;
        v.clip_exports = exports;
        v.fragment_clip = fragment_clip;
        if (fresh) {
            ++counts.programs;
            out.clip_distances = uint8_t(clips);
            out.fragment_clip = fragment_clip;
            const bool emit_glsl = !use_direct_emitter();
            out.vs = translate_vs_glsl(v, emit_glsl);
            PsTranslateInput f{code(ps),
                               uint32_t(ps.code->bytes.size()),
                               ps.regs.data(),
                               41,
                               out.vs.reflection.varyings,
                               pd.data(),
                               ps.views.data(),
                               numeric.data(),
                               regs != nullptr,
                               false,
                               dual};
            f.clip_distances = fragment_clip ? clips : 0;
            out.ps = translate_ps_glsl(f, emit_glsl);
            if (dual && out.ps.error.empty() && !out.ps.reflection.caps.uses_dual_source_blend)
                out.ps.error = "GX2 dual-source draw lacks a second fragment export";
            for (const auto *list : {&out.vs.unsupported, &out.ps.unsupported})
                for (const auto &name : *list) latte::count_feature(name);
            if (out.vs.error.empty() && out.ps.error.empty()) {
                out.ps_shadow_mask = ps_masks.shadow_mask;
                out.vs_has_comparison =
                    std::ranges::any_of(out.vs.reflection.textures, &abi::TextureUseDesc::comparison);
                out.ps_has_comparison =
                    std::ranges::any_of(out.ps.reflection.textures, &abi::TextureUseDesc::comparison);
                // General comparisons need the component map and the depth reference mode.
                out.ps_reads_records = std::ranges::any_of(out.ps.reflection.textures, [](const auto &use) {
                    return (use.comparison && !use.view_class.unorm_shadow_rrrr) || use.gather || use.half_offset ||
                           use.size_query || use.lod_query || use.view_class.snorm_rgb10() ||
                           use.view_class.dim == abi::ViewDim::D2Array || use.explicit_volume_lod ||
                           (use.level_zero_only && use.view_class.dim == abi::ViewDim::D3);
                });
                for (const auto &u : out.vs.reflection.textures)
                    if (u.texture_unit < 16) out.vs_tex_mask |= uint16_t(1u << u.texture_unit);
                out.ps_tex_mask |= out.ps.typed_constant_mask;
                for (const auto &u : out.ps.reflection.textures)
                    if (u.texture_unit < 16) out.ps_tex_mask |= uint16_t(1u << u.texture_unit);
                for (const auto &o : out.ps.reflection.outputs)
                    if (o.guest_cb_slot < 8) out.ps_output_mask |= uint8_t(1u << o.guest_cb_slot);
                if (dual) out.ps_output_mask |= 1u;
            } else {
                out.vs_tex_mask = out.ps_tex_mask = 0xFFFFu;
                out.ps_output_mask = 0xFFu;
            }
        }
        if (selected.size() >= 8192) selected.clear();
        auto &bucket = selected[address_key];
        if (bucket.count == std::size(bucket.items)) {
            std::move(bucket.items + 1, std::end(bucket.items), bucket.items);
            --bucket.count;
        }
        bucket.items[bucket.count++] = {std::move(vs), std::move(ps), numeric, flags, &out};
        store_fast_prog(&out);
        return out;
    }

    const std::shared_ptr<CaptureProgram> &capture_program(const State &s) {
        const auto &regs = *s.shader_regs;
        const uint32_t copy_stride = regs.ring_stage == RingStage::Copy ? regs.geometry->vertex_stride : 0;
        const uint64_t batch = shader_bytes.key(resources.current_batch());
        FastCaptureProg *fc_slot = nullptr;
        if (batch && regs.regs_gen) {
            const uint32_t fh =
                ((s.vertex_shader >> 4) * 0x9E3779B1u) ^ (uint32_t(regs.ring_stage) * 0x85EBCA6Bu) ^ copy_stride;
            fc_slot = &fast_capture_programs[(fh ^ (fh >> 16)) & 15u];
            if (fc_slot->entry && fc_slot->vs_addr == s.vertex_shader && fc_slot->vs_size == regs.vs_size &&
                fc_slot->ring_stage == regs.ring_stage && fc_slot->copy_stride == copy_stride &&
                fc_slot->regs_gen == regs.regs_gen && fc_slot->batch == batch) {
                bool ok = true;
                for (uint32_t vm = fc_slot->entry->tex_mask; vm; vm &= vm - 1) {
                    const unsigned i = std::countr_zero(vm);
                    const bool bound = s.vertex_texture_set[i];
                    if (bound != bool((fc_slot->bound_mask >> i) & 1u) ||
                        (bound && pack_tex_sig(s.vertex_textures[i]) != fc_slot->tex_sig[i])) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    fc_slot->entry->last_used = ++capture_epoch;
                    return fc_slot->entry->program;
                }
            }
        }
        auto store_fast_cap = [&](CaptureEntry *entry) {
            if (!fc_slot) return;
            FastCaptureProg fc{};
            fc.vs_addr = s.vertex_shader;
            fc.vs_size = regs.vs_size;
            fc.copy_stride = copy_stride;
            fc.ring_stage = regs.ring_stage;
            fc.regs_gen = regs.regs_gen;
            fc.batch = batch;
            for (uint32_t vm = entry->tex_mask; vm; vm &= vm - 1) {
                const unsigned i = std::countr_zero(vm);
                if (s.vertex_texture_set[i]) {
                    const auto &t = s.vertex_textures[i];
                    if ((t.surface.format & 63u) == 0x0eu || t.surface.aa) return;
                    fc.bound_mask |= uint16_t(1u << i);
                    fc.tex_sig[i] = pack_tex_sig(t);
                }
            }
            fc.entry = entry;
            *fc_slot = fc;
        };
        auto stage = stage_input(s, resources, shader_bytes, true);
        const auto masks = stage.code->usage(true, true);
        canonicalize_vs_regs(stage.regs, regs.ring_stage, masks.param_mask);
        for (unsigned i = 0; i < 16; ++i)
            if (!(masks.tex_mask & (1u << i))) stage.views[i] = {};
        auto dimensions = sampler_dims(stage);
        auto *bytes = reinterpret_cast<const uint8_t *>(stage.code->bytes.data());
        VsTranslateInput input{
            bytes, uint32_t(stage.code->bytes.size()), stage.regs.data(), 52, dimensions.data(), stage.views.data()};
        input.vertex_id = input.register_draw = true;
        input.ring_stage = regs.ring_stage;
        if (input.ring_stage == RingStage::Copy) input.copy_stride = copy_stride;
        auto &key = capture_key;
        key.clear();
        append(key, abi::kShaderAbiVersion);
        append(key, stage.code->bytes.size());
        key.append(stage.code->bytes);
        append(key, stage.regs);
        for (auto view : stage.views) append(key, view.pack());
        append(key, input.ring_stage);
        append(key, input.copy_stride);
        if (auto it = capture_programs.find(key); it != capture_programs.end()) {
            it->second.last_used = ++capture_epoch;
            store_fast_cap(&it->second);
            return it->second.program;
        }
        if (capture_programs.size() >= 256) {
            auto victim =
                std::ranges::min_element(capture_programs, {}, [](const auto &e) { return e.second.last_used; });
            fast_capture_programs = {};
            capture_programs.erase(victim);
        }
        std::shared_ptr<CaptureProgram> program;
        {
            SchedUnlockGuard unlock;
            guest_clock::CompileHold hold;
            const auto start = profile ? SDL_GetTicksNS() : 0;
            program = std::make_shared<CaptureProgram>(device, input);
            if (program->kernel.recipe.active_stream_mask)
                program->pipeline = capture_pipeline(program->kernel.recipe.spirv);
            if (start) counts.shader_wait_ns += SDL_GetTicksNS() - start;
        }
        for (const auto &name : program->kernel.unsupported) latte::count_feature(name);
        auto &entry =
            capture_programs
                .emplace(std::move(key), CaptureEntry{std::move(program), ++capture_epoch, uint16_t(masks.tex_mask)})
                .first->second;
        store_fast_cap(&entry);
        return entry.program;
    }
    void push_constants(VkCommandBuffer cmd, const abi::GraphicsPushConstants &push) {
        const auto words = std::bit_cast<PushWords>(push);
        uint32_t first = 0, end = device.graphics_push_constants_size / 4;
        if (last_push_valid) {
            while (first < end && words[first] == last_push[first]) ++first;
            if (first == end) return;
            while (words[end - 1] == last_push[end - 1]) --end;
        }
        vkCmdPushConstants(cmd, device.descriptors().graphics, Bindings::stages, first * 4, (end - first) * 4,
                           words.data() + first);
        last_push = words;
        last_push_valid = true;
    }
    void push_descriptors(VkCommandBuffer cmd, std::span<const Packet::TextureUse> textures) {
        std::array<VkDescriptorImageInfo, abi::kPushTextureCount> info;
        VkSampler sampler{};
        const auto count = uint32_t(textures.size());
        for (uint32_t i = 0; i < count; ++i) {
            const auto &t = textures[i];
            info[i] = {t.sampler, t.view.view, t.layout};
            if (t.sampler) sampler = info[i].sampler;
        }
        // A fetch without a sampler can share a table with sampled images.
        // Keep its unused slot valid when writing the entire sampler array.
        if (sampler)
            for (uint32_t i = 0; i < count; ++i)
                if (!info[i].sampler) info[i].sampler = sampler;
        if (count == last_descriptor_count &&
            std::equal(info.begin(), info.begin() + count, last_descriptors.begin(), [](const auto &a, const auto &b) {
                return a.sampler == b.sampler && a.imageView == b.imageView && a.imageLayout == b.imageLayout;
            }))
            return;
        std::copy_n(info.begin(), count, last_descriptors.begin());
        last_descriptor_count = count;
        const VkWriteDescriptorSet writes[] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, abi::kBindlessImageBinding, 0, count,
             VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, info.data()},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, abi::kBindlessSamplerBinding, 0, count,
             VK_DESCRIPTOR_TYPE_SAMPLER, info.data()}};
        device.cmd_push_descriptor_set(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, device.descriptors().graphics,
                                       abi::kFragmentTextureSet, sampler ? 2 : 1, writes);
    }
    void issue(std::span<Packet> group, const AttachmentSet &att, std::span<const DrawState> draw_states,
               std::span<const Packet::TextureUse> all_textures, std::span<const ImagePtr> images,
               std::span<const QueuedPipeline> futures, std::span<const OcclusionInterval> queries, uint16_t dead = 0,
               std::span<const Crop *const> resolves = {}) {
        if (!++scope) {
            std::ranges::fill(image_scope, 0);
            ++scope;
        }
        bool any_unready = false;
        if (!futures.empty()) {
            for (const auto &draw : group) {
                if (draw.deferred_idx != UINT32_MAX && !futures[draw.deferred_idx].ready()) {
                    any_unready = true;
                    break;
                }
            }
            if (any_unready) {
                const auto start = profile ? SDL_GetTicksNS() : 0;
                SchedUnlockGuard unlock;
                guest_clock::CompileHold hold;
                for (const auto &draw : group) {
                    if (draw.deferred_idx != UINT32_MAX) futures[draw.deferred_idx].wait();
                }
                if (start) counts.shader_wait_ns += SDL_GetTicksNS() - start;
            }
        }
        bool active = false;
        VkImageAspectFlags ds_writes = 0;
        std::array<const Packet::TextureUse *, abi::kPushTextureCount> pushed{};
        issue_tex_indices.clear();
        uint32_t prev_tex_first = UINT32_MAX, prev_tex_count = 0;
        for (auto &draw : group) {
            if (draw.deferred_idx != UINT32_MAX) {
                try {
                    PipelinePtr pipeline = futures[draw.deferred_idx].chosen().get()->get();
                    r.retain(pipeline);
                    draw.ready = pipeline->handle;
                } catch (const std::invalid_argument &e) {
                    if (latte::count_feature(e.what()) == 1) log_line("Vulkan unsupported draw: %s", e.what());
                    continue;
                }
            }
            if (!draw.ready) continue;
            active = true;
            if (att.depth.image) ds_writes |= depth_stencil_writes(draw_states[draw.dynamic_idx]);
            if (!draw.tex_count || (draw.tex_first == prev_tex_first && draw.tex_count == prev_tex_count)) continue;
            prev_tex_first = draw.tex_first;
            prev_tex_count = draw.tex_count;
            // Each descriptor slot identifies a particular image view and layout.
            for (uint32_t ti = draw.tex_first, te = draw.tex_first + draw.tex_count; ti < te; ++ti) {
                const auto &t = all_textures[ti];
                const auto img_idx = t.image_slot;
                if (img_idx == Bindings::kInvalidSlot) {
                    // Set 1 only has fragment reads. Coalesce repeated views by push array element.
                    auto &prev = pushed[te - 1 - ti];
                    if (!prev || prev->view.view != t.view.view || prev->layout != t.layout) {
                        issue_tex_indices.push_back(ti);
                        prev = &t;
                    }
                    continue;
                }
                if (std::exchange(image_scope[img_idx], scope) != scope) {
                    image_stages[img_idx] = t.stages;
                    issue_tex_indices.push_back(ti);
                } else {
                    image_stages[img_idx] |= t.stages;
                }
            }
        }
        if (!active) {
            for (const auto *op : resolves) r.resolve_color(op->from, op->to, op->size);
            return;
        }
        VkPipelineStageFlags2 depth_feedback_stages = 0;
        for (uint32_t ti : issue_tex_indices) {
            const auto &t = all_textures[ti];
            const auto stages = t.image_slot == Bindings::kInvalidSlot ? t.stages : image_stages[t.image_slot];
            if (t.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
                depth_feedback_stages |= stages;
                continue;
            }
            r.queue_image_access(images[t.view.batch_idx], t.view.range, t.layout, stages,
                                 VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea.extent = att.scale != 1 ? scale_extent(att.extent, att.scale) : att.extent;
        // A scaled scope draws to the copies; the textures above may have blitted copies back already.
        const auto target = [&](const RawView &v) -> std::pair<const ImagePtr &, VkImageView> {
            const auto &image = images[v.batch_idx];
            if (att.scale == 1) {
                // A native draw also frees the copy once the setting has moved away from its scale.
                if (image->scaled) [[unlikely]]
                    retire_scaled(r, image, render_scale());
                return {image, v.view};
            }
            const auto &copy = scaled_target(device, r, image, v.range, att.scale);
            return {copy, copy->subview(v.format, VK_IMAGE_VIEW_TYPE_2D, v.range)};
        };
        rendering.layerCount = 1;
        std::array<VkRenderingAttachmentInfo, 8> colors;
        for (unsigned i = 0; i < att.color_count; ++i) {
            auto &color = colors[i];
            color = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            color.storeOp = dead & (1u << i) ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
            const auto &v = att.colors[i];
            if (!v.image) continue;
            const auto [image, view] = target(v);
            color.imageView = view;
            for (const auto *op : resolves) {
                if (inline_slot(att, *op) != int(i)) continue;
                constexpr VkImageSubresourceRange plane{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                color.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
                color.resolveImageView = op->to->subview(op->to->format, VK_IMAGE_VIEW_TYPE_2D, plane);
                color.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                r.queue_image_access(op->to, plane, color.resolveImageLayout,
                                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                     VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            }
            r.queue_attachment(image, v.range, rendering.renderArea.extent, v.format, color);
        }
        rendering.colorAttachmentCount = att.color_count;
        rendering.pColorAttachments = colors.data();
        VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, stencil = depth;
        if (att.depth.image) {
            const auto [image, view] = target(att.depth);
            const auto store = [&](VkImageAspectFlagBits aspect, uint16_t bit) {
                if (!(ds_writes & aspect)) return VK_ATTACHMENT_STORE_OP_NONE;
                return dead & bit ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
            };
            depth.imageView = stencil.imageView = view;
            depth.storeOp = store(VK_IMAGE_ASPECT_DEPTH_BIT, 0x100);
            stencil.storeOp = store(VK_IMAGE_ASPECT_STENCIL_BIT, 0x200);
            const bool has_stencil = image->info.aspects & VK_IMAGE_ASPECT_STENCIL_BIT;
            r.queue_attachment(image, att.depth.range, rendering.renderArea.extent, att.depth.format, depth,
                               has_stencil ? &stencil : nullptr, depth_feedback_stages);
            rendering.pDepthAttachment = &depth;
            if (has_stencil) rendering.pStencilAttachment = &stencil;
        }
        r.flush_barriers();
        auto cmd = r.commands();
        const uint64_t cb_epoch = r.graphics_state_epoch();
        if (last_cb_epoch != cb_epoch) {
            last_cb_epoch = cb_epoch;
            last_push_valid = false;
            last_descriptor_count = 0;
            last_pipeline = VK_NULL_HANDLE;
            last_ib = VK_NULL_HANDLE;
            last_ib_off = 0;
            has_last_dynamic = false;
            last_dynamic_idx = UINT16_MAX;
        }
        // Compute commands also push with Bindings::stages and can overwrite the graphics prefix.
        if (last_compute_epoch != r.compute_push_epoch()) {
            last_compute_epoch = r.compute_push_epoch();
            last_push_valid = false;
        }
        auto &ring = occlusion_counter->ring;
        uint32_t scopes = 0;
        for (uint16_t open = UINT16_MAX; const auto &draw : group)
            if (draw.ready && std::exchange(open, draw.query) != draw.query && draw.query != UINT16_MAX) ++scopes;
        if (scopes) {
            if (!ring) ring = std::make_shared<OcclusionQueryRing>(device);
            r.retain(ring);
            // Reset every slot this pass uses; a pass cannot reset queries itself.
            const uint32_t first = ring->head % OcclusionQueryRing::capacity;
            const uint32_t tail = std::min(scopes, OcclusionQueryRing::capacity - first);
            vkCmdResetQueryPool(cmd, ring->pool, first, tail);
            if (tail < scopes) vkCmdResetQueryPool(cmd, ring->pool, 0, scopes - tail);
        }
        uint16_t query = UINT16_MAX;
        uint32_t slot = 0;
        const auto count_samples = [&](uint16_t next) {
            if (next == query) return;
            if (query != UINT16_MAX) vkCmdEndQuery(cmd, ring->pool, slot);
            query = next;
            if (next == UINT16_MAX) return;
            slot = ring->head++ % OcclusionQueryRing::capacity;
            queries[next]->push_back({r.submission_receipt(), att.scale * att.scale, slot});
            ++ring->used;
            vkCmdBeginQuery(cmd, ring->pool, slot, VK_QUERY_CONTROL_PRECISE_BIT);
        };
        device.cmd_begin_rendering(cmd, &rendering);
        for (const auto &draw : group) {
            if (!draw.ready) continue;
            count_samples(draw.query);
            if (last_pipeline != draw.ready) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.ready);
                last_pipeline = draw.ready;
            }
            const auto &indices = draw.indices;
            if (last_ib != indices.buffer || last_ib_off != indices.offset) {
                vkCmdBindIndexBuffer(cmd, indices.buffer, indices.offset, VK_INDEX_TYPE_UINT32);
                last_ib = indices.buffer;
                last_ib_off = indices.offset;
            }
            if (draw.pushed_textures) {
                // Fragment uses follow the vertex uses in reflection order.
                auto textures = all_textures.subspan(draw.tex_first, draw.tex_count);
                push_descriptors(cmd, textures.last(draw.pushed_textures));
            }
            push_constants(cmd, draw.push);
            if (draw.back_dynamic_idx != UINT16_MAX) {
                // Keep primitive order for blending and stencil. Only one of the two passes survives culling.
                const bool strip = draw_states[draw.dynamic_idx].primitive == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
                for (uint32_t instance = 0; instance < draw.instances; ++instance) {
                    for (uint32_t first = 0; first + 2 < draw.count; first += strip ? 1 : 3) {
                        for (auto idx : {draw.dynamic_idx, draw.back_dynamic_idx}) {
                            auto dyn = draw_states[idx];
                            if (strip && (first & 1))
                                dyn.front_face = dyn.front_face == VK_FRONT_FACE_CLOCKWISE
                                                     ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                     : VK_FRONT_FACE_CLOCKWISE;
                            dyn.record(device, cmd, has_last_dynamic ? &last_dynamic : nullptr);
                            last_dynamic = dyn;
                            has_last_dynamic = true;
                            vkCmdDrawIndexed(cmd, 3, 1, first, 0, instance);
                        }
                    }
                }
                last_dynamic_idx = UINT16_MAX;
                continue;
            }
            if (!has_last_dynamic || draw.dynamic_idx != last_dynamic_idx) {
                const auto &dyn = draw_states[draw.dynamic_idx];
                dyn.record(device, cmd, has_last_dynamic ? &last_dynamic : nullptr);
                last_dynamic = dyn;
                has_last_dynamic = true;
                last_dynamic_idx = draw.dynamic_idx;
            }
            vkCmdDrawIndexed(cmd, draw.count, draw.instances, 0, 0, 0);
        }
        count_samples(UINT16_MAX);
        device.cmd_end_rendering(cmd);
        if (att.scale != 1) {
            for (unsigned i = 0; i < att.color_count; ++i)
                if (att.colors[i].image) scaled_drawn(images[att.colors[i].batch_idx], att.colors[i].range);
            if (att.depth.image && (ds_writes || depth.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ||
                                    (rendering.pStencilAttachment && stencil.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR)))
                scaled_drawn(images[att.depth.batch_idx], att.depth.range);
        }
    }
    // Texture uploads and descriptor pressure can flush while a draw is still collecting textures.
    // Only completed packets consume their bindings. Carry the unfinished draw into the next batch.
    void flush_queued_draws() {
        if (pending.empty()) return;
        const auto &last = pending.back();
        const size_t first = last.tex_first + last.tex_count;
        flush(first);
    }
    static PlanAccess access(const Image *image, const VkImageSubresourceRange &range) {
        return {image, range.aspectMask, range.baseMipLevel, range.baseArrayLayer, range.levelCount, range.layerCount};
    }
    // Include both names of a scaled target when ordering reads against writes.
    void plan_batch(std::span<const Packet> group, std::span<const Crop> crops,
                    std::span<const AttachmentSet> attachments, std::span<const Packet::TextureUse> textures,
                    std::span<const ImagePtr> images) {
        plan_draws.clear();
        plan_crops.clear();
        plan_images.clear();
        plan_att_count = 0;
        if (crops.empty()) {
            for (const auto &draw : group) plan_draws.push_back({draw.attachment_idx, {}, {}});
            return plan_submission(plan_draws, plan_crops, plan);
        }
        // Spans point into plan_images, so it must not grow past this.
        size_t texture_reads = 0;
        for (const auto &draw : group) texture_reads += draw.tex_count;
        plan_images.reserve(attachments.size() * 18 + texture_reads * 3 + crops.size());
        const size_t plan_images_cap = plan_images.capacity();
        const auto add = [&](const RawView &view) {
            const auto &image = images[view.batch_idx];
            plan_images.push_back(access(image.get(), view.range));
            if (image->scaled) plan_images.push_back(access(image->scaled->image.get(), view.range));
            if (view.image != image.get()) plan_images.push_back(access(view.image, view.range));
        };
        const auto since = [this](size_t first) { return std::span<const PlanAccess>(plan_images).subspan(first); };
        for (const auto &crop : crops) {
            PlanCrop op{crop.before_draw, crop.from.get(), crop.to.get(), crop.kind};
            if (crop.kind == PlanCrop::Kind::Clear) {
                op.to = access(crop.to.get(), crop.range);
                if (crop.to->scaled) {
                    plan_images.push_back(access(crop.to->scaled->image.get(), crop.range));
                    op.writes = since(plan_images.size() - 1);
                }
            }
            plan_crops.push_back(op);
        }
        // Attachment writes, one run per attachment set; the draws share them.
        for (const auto &att : attachments) {
            const size_t first = plan_images.size();
            for (unsigned i = 0; i < att.color_count; ++i)
                if (att.colors[i].image) add(att.colors[i]);
            if (att.depth.image) add(att.depth);
            plan_draws.push_back({0, since(first), {}});
        }
        const size_t att_count = plan_att_count = plan_draws.size();
        const Packet *previous_draw = nullptr;
        for (const auto &draw : group) {
            const size_t first = plan_images.size();
            // Draws that reuse a texture range share the span too.
            const bool same = previous_draw && previous_draw->tex_first == draw.tex_first &&
                              previous_draw->tex_count == draw.tex_count;
            if (!same)
                for (uint32_t t = draw.tex_first; t < draw.tex_first + draw.tex_count; ++t) add(textures[t].view);
            plan_draws.push_back({draw.attachment_idx, plan_draws[draw.attachment_idx].writes,
                                  same ? plan_draws.back().reads : since(first)});
            previous_draw = &draw;
        }
        assert(plan_images.capacity() == plan_images_cap);
        plan_submission(std::span(plan_draws).subspan(att_count), plan_crops, plan,
                        [&](uint16_t att, size_t op) { return resolves_inline(attachments[att], crops[op]); });
    }
    // A resolve can run as the resolve attachment of a native scope whose render area it covers exactly.
    static bool resolves_inline(const AttachmentSet &att, const Crop &op) {
        if (op.kind != PlanCrop::Kind::Resolve || att.scale != 1 || op.from->scaled || op.to->scaled) return false;
        const auto &from = *op.from, &to = *op.to;
        if (to.info.samples != VK_SAMPLE_COUNT_1_BIT || to.format != from.format ||
            !(to.info.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ||
            numeric_class(from.format) != abi::NumericClass::Float || op.size.width != att.extent.width ||
            op.size.height != att.extent.height)
            return false;
        const int slot = inline_slot(att, op);
        if (slot < 0) return false;
        const auto &v = att.colors[slot];
        return v.format == from.format && !v.range.baseMipLevel && !v.range.baseArrayLayer;
    }
    // The color attachment an inline resolve reads: the first one that draws to its source.
    static int inline_slot(const AttachmentSet &att, const Crop &op) {
        for (unsigned i = 0; i < att.color_count; ++i)
            if (att.colors[i].image == op.from.get()) return int(i);
        return -1;
    }
    void find_dead_stores(const Plan &steps, std::span<const Crop> crops, std::span<const AttachmentSet> attachments) {
        dead_stores.assign(steps.steps.size(), 0);
        if (std::ranges::none_of(crops, [](const Crop &op) { return op.kind == PlanCrop::Kind::Clear; })) return;
        const auto draws = std::span<const PlanDraw>(plan_draws).subspan(plan_att_count);
        const auto dead = [&](size_t step, const RawView &view, VkImageAspectFlagBits aspect) {
            if (!(view.range.aspectMask & aspect)) return false;
            auto plane = access(view.image, view.range);
            plane.aspects = aspect;
            if (!plan_discards(steps, draws, plan_crops, step, plane)) return false;
            if (!view.image->scaled) return true;
            plane.image = view.image->scaled->image.get();
            return plan_discards(steps, draws, plan_crops, step, plane);
        };
        for (size_t k = 0; k < steps.steps.size(); ++k) {
            const auto &step = steps.steps[k];
            if (step.kind != PlanStep::Kind::Draws) continue;
            const auto &att = attachments[step.attachment_idx];
            for (unsigned i = 0; i < att.color_count; ++i) {
                const auto &v = att.colors[i];
                if (v.image && dead(k, v, VK_IMAGE_ASPECT_COLOR_BIT)) dead_stores[k] |= uint16_t(1u << i);
            }
            if (dead(k, att.depth, VK_IMAGE_ASPECT_DEPTH_BIT)) dead_stores[k] |= 0x100;
            if (dead(k, att.depth, VK_IMAGE_ASPECT_STENCIL_BIT)) dead_stores[k] |= 0x200;
        }
    }
    void run_crops(const Plan &steps, const PlanStep &step, std::span<const Crop> crops) {
        crop_batch.clear();
        const auto copy_queued = [this] {
            if (crop_batch.size() == 1) resources.copy_pixels(crop_batch[0].from, crop_batch[0].to);
            else if (!crop_batch.empty()) resources.copy_pixels_batch(crop_batch);
            crop_batch.clear();
        };
        for (size_t i = step.first; i < step.first + step.count; ++i) {
            const size_t index = steps.crop_order[i];
            if (steps.inlined[index]) continue;
            const auto &op = crops[index];
            if (op.kind == PlanCrop::Kind::Copy) {
                crop_batch.push_back({op.from, op.to});
                continue;
            }
            copy_queued();
            if (op.kind == PlanCrop::Kind::Clear) clear_target(op.to, op.range, op.value, op.scale);
            else r.resolve_color(op.from, op.to, op.size);
        }
        copy_queued();
    }
    void flush(size_t carry_first = SIZE_MAX) {
        previous.source = nullptr;
        if (pending.empty()) return;
        const auto start = profile ? SDL_GetTicksNS() : 0;
        auto group = std::move(pending);
        auto crops = std::move(pending_crops);
        auto attachments = std::move(batch_attachments);
        auto draw_states = std::move(batch_draw_states);
        auto textures = std::move(pending_textures);
        auto images = std::move(batch_images);
        auto pipelines = std::move(batch_pipelines);
        auto owners = std::move(batch_owners);
        auto futures = std::move(batch_futures);
        auto queries = std::move(batch_queries);
        pending_writes.clear();
        pending_stream_reads.clear();
        pending_writes_lo = UINT64_MAX;
        pending_writes_hi = 0;
        last_dynamic_idx = UINT16_MAX;
        reset_retention();
        for (const auto &pipe : pipelines) r.retain(pipe);
        for (const auto &owner : owners) r.retain(owner);
        r.bind_graphics_bindless();
        if (!textures.empty()) resources.retain_samplers();
        plan_batch(group, crops, attachments, textures, images);
        auto steps = std::move(plan);
        find_dead_stores(steps, crops, attachments);
        auto dead = std::move(dead_stores);
        auto resolves = std::move(step_resolves);
        for (size_t k = 0; k < steps.steps.size(); ++k) {
            const auto &step = steps.steps[k];
            if (step.kind == PlanStep::Kind::Crops) {
                run_crops(steps, step, crops);
                continue;
            }
            resolves.clear();
            if (k + 1 < steps.steps.size() && steps.steps[k + 1].kind == PlanStep::Kind::Crops) {
                const auto &next = steps.steps[k + 1];
                for (size_t i = next.first; i < next.first + next.count; ++i)
                    if (steps.inlined[steps.crop_order[i]]) resolves.push_back(&crops[steps.crop_order[i]]);
            }
            try {
                issue(std::span(group).subspan(step.first, step.count), attachments[step.attachment_idx], draw_states,
                      textures, images, futures, queries, dead[k], resolves);
            } catch (const std::invalid_argument &e) {
                // This failure belongs to previously accepted packets, even
                // when allocation during the current draw triggered the flush.
                throw std::logic_error(std::string("issuing queued Vulkan draws: ") + e.what());
            }
        }
        dead_stores = std::move(dead);
        resolves.clear();
        step_resolves = std::move(resolves);
        plan = std::move(steps);
        group.clear();
        pending.swap(group);
        crops.clear();
        pending_crops.swap(crops);
        attachments.clear();
        batch_attachments.swap(attachments);
        draw_states.clear();
        batch_draw_states.swap(draw_states);
        if (carry_first < textures.size()) {
            // Compact in place. A texture can occur more than once in the unfinished packet.
            textures.erase(textures.begin(), textures.begin() + carry_first);
            auto remap = arena.span<uint32_t>(images.size());
            for (const auto &use : textures) remap[use.view.batch_idx] = 1;
            uint32_t kept = 0;
            for (size_t i = 0; i < images.size(); ++i) {
                if (!remap[i]) continue;
                if (kept != i) images[kept] = std::move(images[i]);
                batch_img_seen.try_emplace(images[kept].get(), kept);
                remap[i] = kept++;
            }
            images.resize(kept);
            for (auto &use : textures) use.view.batch_idx = remap[use.view.batch_idx];
        } else {
            textures.clear();
            images.clear();
        }
        pending_textures.swap(textures);
        batch_images.swap(images);
        arena.reset();
        pipelines.clear();
        batch_pipelines.swap(pipelines);
        owners.clear();
        batch_owners.swap(owners);
        futures.clear();
        batch_futures.swap(futures);
        queries.clear();
        batch_queries.swap(queries);
        ++counts.flushes;
        if (start) counts.flush_ns += SDL_GetTicksNS() - start;
    }
    void next_occlusion_interval() {
        occlusion_scopes = std::make_shared<std::vector<OcclusionScope>>();
        occlusion_drawn = false;
    }
    std::optional<uint64_t> sample_occlusion(bool begin) {
        if (!device.enabled.occlusionQueryPrecise) return {};
        flush();
        if (occlusion_drawn || occlusion_counter->pending.load(std::memory_order_acquire) > 0) r.finish(true);
        uint64_t total = 0;
        {
            std::lock_guard guard(occlusion_counter->lock);
            while (!occlusion_counter->queue.empty()) {
                auto scopes = std::move(occlusion_counter->queue.front());
                occlusion_counter->queue.pop_front();
                occlusion_counter->pending.fetch_sub(1, std::memory_order_release);
                occlusion_counter->read_scopes(*scopes);
            }
            total = occlusion_counter->read_scopes(*occlusion_scopes);
        }
        next_occlusion_interval();
        if (begin) ++open_queries;
        else if (open_queries) --open_queries;
        return total;
    }
    std::optional<OcclusionSample> queue_occlusion(bool begin) {
        if (!device.enabled.occlusionQueryPrecise) return {};
        OcclusionSample out{};
        if (!occlusion_drawn && occlusion_counter->pending.load(std::memory_order_acquire) == 0) {
            std::lock_guard guard(occlusion_counter->lock);
            out.samples = occlusion_counter->samples;
        } else {
            // The draws stay queued, so a pass can span the event. Each sample resolves in queue order
            // once the command processor's next submission completes.
            {
                std::lock_guard guard(occlusion_counter->lock);
                occlusion_counter->queue.push_back(occlusion_scopes);
                occlusion_counter->pending.fetch_add(1, std::memory_order_release);
            }
            next_occlusion_interval();
            out.work = latte::kNextSubmission;
            out.state = occlusion_counter;
            out.resolve = &OcclusionCounter::resolve;
        }
        if (begin) ++open_queries;
        else if (open_queries) --open_queries;
        return out;
    }
    void reset_occlusion() {
        open_queries = 0;
        for (auto &draw : pending) draw.query = UINT16_MAX;
        batch_queries.clear();
        next_occlusion_interval();
        if (occlusion_counter) {
            std::lock_guard guard(occlusion_counter->lock);
            occlusion_counter->queue.clear();
            occlusion_counter->ring.reset();
            occlusion_counter->samples = 0;
            occlusion_counter->pending.store(0, std::memory_order_release);
        }
        occlusion_counter = std::make_shared<OcclusionCounter>();
    }
    void reserve_occlusion() {
        const auto &ring = occlusion_counter->ring;
        if (!ring || ring->used.load() + pending.size() < OcclusionQueryRing::capacity) return;
        // Each queued draw can require at most one scope. Never split a batch during issue().
        flush();
        if (ring->used.load() < OcclusionQueryRing::capacity) return;
        // Keep sample boundaries intact even if the CP has not consumed the completed events.
        auto harvest = [&](uint64_t done) {
            std::lock_guard guard(occlusion_counter->lock);
            auto retire = [&](auto &scopes) {
                for (auto &scope : scopes) {
                    if (scope.slot == UINT32_MAX) continue;
                    if (done != UINT64_MAX && (!*scope.receipt || *scope.receipt > done)) return false;
                    ring->retire(scope);
                }
                return true;
            };
            for (auto &scopes : occlusion_counter->queue)
                if (!retire(*scopes)) return;
            retire(*occlusion_scopes);
        };
        harvest(device.completed());
        if (ring->used.load() == OcclusionQueryRing::capacity) {
            r.finish(true);
            harvest(UINT64_MAX);
        }
    }
    bool reads_pending(TextureSpan read) const {
        if (!read.size || uint64_t(read.addr) + read.size <= pending_writes_lo || read.addr >= pending_writes_hi)
            return false;
        return std::ranges::any_of(pending_writes, [&](auto write) { return overlaps(read, write); });
    }
    bool samples_pending(const Surface &surface) const {
        return !pending_writes.empty() &&
               std::ranges::any_of(surface_spans(surface), [&](auto read) { return reads_pending(read); });
    }
    // Without VK_EXT_depth_range_unrestricted a D32F image clamps the guest's float depths to [0, 1], so the
    // shader compares the texels of the color view itself.
    bool software_compare(const Texture &texture, const abi::TextureUseDesc &use) const {
        const uint32_t base = uint32_t(texture.surface.format) & 63u;
        return use.comparison && !device.depth_range_unrestricted && (base == 0x0eu || base == 0x1cu) &&
               texture.surface.dim.raw == kDim1Raw && use.view_class.dim == abi::ViewDim::D2 && !use.view_class.msaa;
    }
    BorrowedView sample_texture(const Texture &texture, const abi::TextureUseDesc &use) {
        const float scale = use.native_texels ? 1 : render_scale();
        if (samples_pending(texture.surface)) {
            // Direct reads get their barrier when the consumer's rendering scope starts. Resolves,
            // conversions and alias copies record commands now and need their producer first.
            SampleCopy crop;
            const bool same_scale =
                scale == 1 ||
                std::ranges::all_of(batch_attachments, [scale](const AttachmentSet &a) { return a.scale == scale; });
            auto direct =
                same_scale ? resources.sample_fast(texture, use.comparison, scale != 1, &crop) : BorrowedView{};
            if (crop.from) {
                if (crop.to) pending_crops.push_back({pending.size(), std::move(crop.from), std::move(crop.to)});
                return direct;
            }
            if (direct.target_token) {
                if (use.native_texels || (scale == 1 && !direct.image()->scaled)) return direct;
                if (scale != 1 && scaled_source(*direct.owner, direct.range)) return direct;
            }
            flush_queued_draws();
        }
        return resources.sample_fast(texture, use.comparison, scale != 1);
    }
    static std::array<uint32_t, 3> sampler_words(const uint32_t *words, bool one_dimensional, uint8_t texel_axes) {
        uint32_t mode = words[0];
        // In texel units, repeat clamps and mirrored repeat reflects only once.
        if ((texel_axes & 1) && (mode & 7) < 2) mode |= 2;
        if ((texel_axes & 2) && ((mode >> 3) & 7) < 2) mode |= 2u << 3;
        // A 1D image occupies a single row of a Vulkan 2D view. Y cannot select the border.
        if (one_dimensional) mode = (mode & ~(7u << 3)) | (2u << 3);
        return {mode, words[1], words[2]};
    }
    // The border bits each lane of a texture use reads.
    static std::array<uint32_t, 4> sampler_border(const State &s, bool vertex, const abi::TextureUseDesc &use,
                                                  bool bound, uint32_t view_swizzle) {
        const auto *words = (vertex ? s.vertex_samplers : s.pixel_samplers)[use.sampler_unit];
        const auto *borders =
            s.shader_regs ? (vertex ? s.shader_regs->vs_borders : s.shader_regs->ps_borders) : nullptr;
        const uint32_t numeric = use.view_class.numeric == abi::NumericClass::SInt   ? 0x300u
                                 : use.view_class.numeric == abi::NumericClass::UInt ? 0x100u
                                                                                     : 0u;
        const uint32_t format =
            bound ? uint32_t((vertex ? s.vertex_textures : s.pixel_textures)[use.texture_unit].surface.format)
                  : 0x1au | numeric;
        return lane_border(format, view_swizzle, words[0] >> 22 & 3,
                           borders ? borders + use.sampler_unit * 4 : nullptr);
    }
    static const Texture &sampling_view(const Texture &texture, const abi::TextureUseDesc &use,
                                        std::optional<Texture> &view) {
        // RGBA8 comparisons interpret the complete stored word as float depth.
        if (use.comparison && texture.surface.format == 0x1a && texture.surface.dim == 1 && !use.view_class.msaa) {
            view = texture;
            view->surface.format = 0x80e;
            return *view;
        }
        // A scalar gather reads the stored channel even when ordinary selectors are constants.
        if (!use.gather || texture.component_map.raw == kDefaultMapRaw) return texture;
        switch (uint32_t(texture.surface.format) & 63u) {
        case 1:
        case 5:
        case 6:
        case 0xd:
        case 0xe:
            view = texture;
            view->component_map.raw = kDefaultMapRaw;
            return *view;
        default: return texture;
        }
    }
    // The texture without the levels that the sampler never selects. `texture` can be the one in `view`.
    static const Texture &visible_levels(const Texture &texture, const abi::TextureUseDesc &use,
                                         const uint32_t (*samplers)[3], std::optional<Texture> &view) {
        if (texture.view_num_mips <= 1 || texture.surface.mip_levels <= 1 || use.samplerless() || use.size_query ||
            use.lod_query || use.explicit_volume_lod)
            return texture;
        const auto *sw = samplers[use.sampler_unit];
        // The console adds the LOD bias to SAMPLE_LZ too, so a positive one can select a smaller level.
        const bool base_level = use.level_zero_only && int32_t(sw[1]) >> 20 <= 0;
        if ((sw[1] & 1023u) == 0 && (base_level || ((sw[0] >> 17) & 3u) == 0 || ((sw[1] >> 10) & 1023u) == 0)) {
            if (!view) view = texture;
            view->view_num_mips = 1;
            return *view;
        }
        return texture;
    }
    // Fills the records and flags of these uses, which can be part of a stage. The caller sizes records for all of it.
    void texture_records(const State &s, bool vertex, std::span<const abi::TextureUseDesc> uses,
                         std::span<uint8_t> flags, const AttachmentSet &att, std::vector<abi::TextureRecord> &records,
                         std::vector<Packet::TextureUse> &tex_out, bool push_descriptors = false,
                         std::vector<ImagePtr> *extra_images = nullptr, bool depth_writes = false,
                         bool allow_depth_feedback = false, const std::optional<KeptSampler> &kept = {}) {
        for (size_t n = 0; n < uses.size(); ++n) {
            const auto &use = uses[n];
            auto &found = flags[n];
            const size_t crops = pending_crops.size();
            const auto unit = use.texture_unit;
            std::optional<Texture> view;
            const auto &source = (vertex ? s.vertex_textures : s.pixel_textures)[unit];
            const bool bound = (vertex ? s.vertex_texture_set : s.pixel_texture_set)[unit];
            const auto &base_tex = sampling_view(source, use, view);
            const auto &texture =
                bound ? visible_levels(base_tex, use, vertex ? s.vertex_samplers : s.pixel_samplers, view) : base_tex;
            BorrowedView bview{};
            TextureView owned_snap{};
            const uint32_t base_format = uint32_t(texture.surface.format) & 63u;
            const bool soft_compare = bound && s.shader_regs && software_compare(texture, use);
            if (soft_compare) {
                // The shader routes the compare result through the component map, so the view keeps an identity one.
                auto plain = use;
                plain.comparison = false;
                auto identity = texture;
                identity.component_map.raw = kDefaultMapRaw;
                bview = sample_texture(identity, plain);
            } else if (!bound) bview = resources.dummy_fast(use.view_class);
            else if (!use.view_class.msaa &&
                     (texture.surface.dim.raw == kDim6Raw || texture.surface.dim.raw == kDim7Raw)) {
                auto filtered = texture;
                filtered.surface.dim = texture.surface.dim.raw == kDim6Raw ? 1 : 5;
                filtered.surface.aa = 0;
                bview = sample_texture(filtered, use);
            } else bview = sample_texture(texture, use);
            found = (bound && !bview.reusable) || pending_crops.size() != crops ? 0
                    : bview.target_token                                        ? kUseReusable
                                                                                : kUseReusable | kUseKeepsBinding;
            Image *v_img = bview.image();
            auto *slots = bview.slots;
            VkImageView v_handle = bview.view;
            VkImageSubresourceRange v_range = bview.range;
            VkFormat v_fmt = bview.format;
            if (use.comparison && !soft_compare &&
                (v_range.aspectMask != VK_IMAGE_ASPECT_DEPTH_BIT || !resources.supports_depth_comparison(v_fmt)))
                throw std::invalid_argument("unsupported GX2 shadow texture comparison");
            const ImagePtr *v_owner = bview.owner;
            VkImageLayout tex_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            if (bview.target_token) {
                auto overlaps_att = [&](const RawView &attachment) {
                    if (attachment.image != v_img) return false;
                    auto &a = attachment.range;
                    return (a.aspectMask & v_range.aspectMask) &&
                           a.baseMipLevel < v_range.baseMipLevel + v_range.levelCount &&
                           v_range.baseMipLevel < a.baseMipLevel + a.levelCount &&
                           a.baseArrayLayer < v_range.baseArrayLayer + v_range.layerCount &&
                           v_range.baseArrayLayer < a.baseArrayLayer + a.layerCount;
                };
                const bool overlaps_depth = overlaps_att(att.depth);
                bool overlaps_color = false;
                for (unsigned ci = 0; !overlaps_color && ci < att.color_count; ++ci)
                    if (overlaps_att(att.colors[ci])) overlaps_color = true;
                const auto &depth = att.depth.range;
                const bool use_depth_feedback =
                    overlaps_depth && !overlaps_color && !depth_writes && !(v_range.aspectMask & ~depth.aspectMask) &&
                    v_range.baseMipLevel == depth.baseMipLevel && v_range.levelCount == depth.levelCount &&
                    v_range.baseArrayLayer == depth.baseArrayLayer && v_range.layerCount == depth.layerCount &&
                    allow_depth_feedback;
                if (use_depth_feedback) {
                    // The pass only tests depth and stencil, so it can bind and sample them at once.
                    found |= kUseDepthFeedback;
                    tex_layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
                } else if (overlaps_depth || overlaps_color) {
                    if (samples_pending(texture.surface)) flush_queued_draws();
                    std::optional<VkRect2D> region;
                    // Pad by 2 px so linear filtering and 2x2 quad derivatives at scissor edges read fresh texels.
                    if (tight_feedback_snapshots()) region = draw_scissor_rect(s, att.extent, 2);
                    owned_snap = resources.snapshot({*v_owner, v_handle, v_range, v_fmt}, texture, region);
                } else if (!use.native_texels && v_img->scaled) {
                    if (auto copy = scaled_source(*v_owner, v_range))
                        owned_snap = resources.view(copy, texture, v_fmt, v_range.aspectMask, !use.comparison);
                }
                if (owned_snap.image) {
                    found &= ~kUseReusable;
                    v_img = owned_snap.image.get();
                    slots = owned_snap.slots;
                    v_handle = owned_snap.view;
                    v_range = owned_snap.range;
                    v_fmt = owned_snap.format;
                    v_owner = &owned_snap.image;
                }
            }
            if (bound && use.view_class.dim == abi::ViewDim::D2Array && texture.surface.dim == 3) {
                const auto swizzle = component_swizzle(texture.surface.format, texture.component_map);
                v_handle = v_img->subview(v_fmt, VK_IMAGE_VIEW_TYPE_2D_ARRAY, v_range, VK_IMAGE_USAGE_SAMPLED_BIT,
                                          swizzle, &slots);
            }
            auto &rec = records[use.record_index];
            rec = {};
            const uint32_t img_batch_idx = extra_images
                                               ? (extra_images->push_back(*v_owner), uint32_t(extra_images->size() - 1))
                                               : retain_batch_image(*v_owner);
            const RawView raw_view{v_img, v_handle, v_range, v_fmt, img_batch_idx};
            tex_out.emplace_back(
                raw_view, Bindings::kInvalidSlot, VkSampler{},
                vertex ? VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, tex_layout);
            rec.image_slot = use.record_index;
            if (!push_descriptors) {
                auto &handle = slots->for_layout(tex_layout);
                rec.image_slot = r.use_slot(abi::kBindlessImageBinding, handle);
                if (rec.image_slot == Bindings::kInvalidSlot)
                    rec.image_slot = device.descriptors().acquire_image_slot(v_handle, tex_layout, r, &handle);
                tex_out.back().image_slot = rec.image_slot;
            }
            // Compare views keep an identity swizzle; the shader routes the result through rec.map instead.
            uint32_t view_swizzle = 0x00010203u;
            rec.map[0] = 0;
            rec.map[1] = 1;
            rec.map[2] = 2;
            rec.map[3] = 3;
            if (bound) {
                const uint32_t swizzle = component_swizzle(source.surface.format, texture.component_map);
                for (unsigned i = 0; i < 4; ++i) rec.map[i] = (swizzle >> (24 - i * 8)) & 255u;
                if (!use.comparison) view_swizzle = swizzle;
            }
            // Only UNORM depth clamps the comparison reference.
            // The slots do not determine this map, so the records are cached by content as with soft borders.
            if (use.comparison) {
                if (base_format != 0x0eu && base_format != 0x12u && base_format != 0x1cu)
                    rec.map[2] |= abi::kTexMapClampDref;
                found |= kUseSoftBorder;
            }
            if (use.size_query && bound && (texture.surface.dim == 0 || texture.surface.dim == 4)) {
                rec.map[2] |= abi::kTexMap1D;
                if (texture.surface.dim == 4)
                    rec.map[2] |= uint32_t(texture.view_num_slices) << abi::kTexMap1DSlicesShift;
                found |= kUseSoftBorder;
            }
            // On multichannel color views GATHER4 returns a bilinear sample at level 0 regardless of
            // the sampler filter, or the nearest texel for integer formats.
            if (use.gather && bound && !use.view_class.cube_linear_gather) {
                const uint32_t base = uint32_t(texture.surface.format) & 63u;
                const bool plane =
                    use.view_class.dim == abi::ViewDim::D2 || use.view_class.dim == abi::ViewDim::D2Array;
                const bool depth = base == 0x11u || base == 0x12u || base == 0x1cu;
                uint32_t mode = 0;
                if (plane && !depth && guest_channels(texture.surface.format) > 1) {
                    mode = use.view_class.numeric == abi::NumericClass::Float ? abi::kTexGatherLinear
                                                                              : abi::kTexGatherNearest;
                } else if (use.view_class.numeric == abi::NumericClass::Float &&
                           (base == 0x19u || base == 0x1au || base == 0x1bu || base == 0x1fu || base == 0x20u ||
                            base == 0x23u)) {
                    mode = abi::kTexGatherAverage;
                }
                rec.map[3] |= mode << abi::kTexMapGatherShift;
                found |= kUseSoftBorder;
            }
            if (use.view_class.snorm_rgb10()) found |= kUseSoftBorder;
            if (use.samplerless()) continue;
            // sampler_words() depends on the texture only by whether it is 1D; anisotropy also needs 2D+ mips.
            const bool planar = bound && texture.surface.dim != 0;
            const bool mipmapped = planar && texture.surface.dim != 4 && v_range.levelCount > 1;
            if (kept && planar && kept->format == v_fmt && kept->graphics == r.graphics_state_epoch() &&
                kept->mipmapped == mipmapped) {
                tex_out.back().sampler = kept->handle;
                rec.sampler_slot = kept->slot;
                if (!push_descriptors) r.reuse_slot(abi::kBindlessSamplerBinding, kept->slot);
                found |= kUsePlainSampler;
                continue;
            }
            ++counts.sampler_lookups;
            auto sampler = sampler_words((vertex ? s.vertex_samplers : s.pixel_samplers)[use.sampler_unit],
                                         bound && texture.surface.dim == 0, use.texel_axes);
            // RGBA cube gathers filter at level zero independently of the guest sampler.
            if (use.gather && use.view_class.cube_linear_gather) {
                sampler[0] = (sampler[0] & 0x1ffu) | (1u << 9) | (1u << 12);
                sampler[1] = 0;
            }
            const auto *words = sampler.data();
            // Without mip filtering only the minimum level is visible to GX2 queries.
            const uint32_t lod_limits = (words[0] >> 17 & 3) ? (words[1] & 0xfffff) : (words[1] & 1023) * 1025;
            const bool minor = use.implicit_lod_2d && bound && (words[0] & (1u << 31));
            if (minor) {
                rec.map[2] |= abi::kTexMapMinorAxis;
                found |= kUseSoftBorder;
            }
            if (use.lod_query || minor)
                rec.map[3] |= (words[1] & 0xfff00000u) | (((words[0] >> 17) & 3u) << abi::kTexMapMipShift);
            if (use.half_offset || use.lod_query || use.explicit_volume_lod) {
                rec.map[1] |= lod_limits << abi::kTexMapLodLimitsShift;
                found |= kUseSoftBorder;
            }
            const bool linear =
                (device.optimal_features(v_fmt) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
            const bool is_int = use.view_class.numeric != abi::NumericClass::Float;
            if (use.explicit_volume_lod) {
                const int limit = int(device.properties.limits.maxSamplerLodBias * 64.f);
                const int bias = std::clamp(int32_t(words[1]) >> 20, -limit, limit);
                rec.map[3] |= uint32_t(bias) << 20;
                if (linear && ((words[0] >> 17) & 3u) <= 1 && ((words[0] >> 15) & 3u) == 1) {
                    // The shader resolves the biased and clamped level once for both Z and the native fetch.
                    sampler[0] |= 1u << 17;
                    sampler[1] = 1023u << 10;
                    rec.map[3] |= 4u << abi::kTexMapVolumePointShift;
                    const unsigned mode = (words[0] >> 6) & 7u;
                    if (mode == 5 || mode == 7) rec.map[3] |= 4u << abi::kTexMapVolumeMirrorShift;
                    if (mode == 4 || mode == 5) sampler[0] = (sampler[0] & ~(7u << 6)) | (2u << 6);
                }
            }
            if (use.view_class.dim == abi::ViewDim::D3 && use.level_zero_only && linear && !is_int &&
                !(words[1] & 1023u) && !(words[0] & ((6u << 9) | (6u << 12)))) {
                const bool xy = words[0] & (1u << 9);
                const auto filter = (words[0] >> 15) & 3u;
                const bool z = filter == 0 ? xy : filter == 2;
                if (xy || z) sampler[0] |= (1u << 9) | (1u << 12);
                const unsigned point = (xy ? 0u : 3u) | (z ? 0u : 4u);
                rec.map[3] |= point << abi::kTexMapVolumePointShift;
                for (unsigned axis = 0; axis < 3; ++axis) {
                    const unsigned shift = 3 * axis, mode = (sampler[0] >> shift) & 7u;
                    if (mode == 5 || mode == 7) rec.map[3] |= 1u << (abi::kTexMapVolumeMirrorShift + axis);
                    if (mode != 4 && mode != 5) continue;
                    // A half border reads the edge texel for point filtering and half the border for linear.
                    if (point & (1u << axis)) sampler[0] = (sampler[0] & ~(7u << shift)) | (2u << shift);
                    else rec.map[3] |= 1u << (abi::kTexMapVolumeClampShift + axis);
                }
                found |= kUseSoftBorder;
            }
            const uint32_t w0 = words[0];
            if (use.view_class.dim == abi::ViewDim::D2Array && !use.view_class.msaa) {
                rec.map[3] |= ((w0 >> 6) & 7u) << abi::kTexMapLayerWrapShift;
                const auto border = sampler_border(s, vertex, use, bound, view_swizzle);
                std::memcpy(rec.border, border.data(), sizeof rec.border);
                found |= kUseSoftBorder;
            }
            if (use.view_class.snorm_rgb10() && !(w0 & ((1u << 9) | (1u << 12) | (2u << 17))))
                rec.map[3] |= abi::kTexMapPoint;
            const uint32_t max_fast_wrap = device.sampler_mirror_clamp ? 3u : 2u;
            Resources::SamplerResolution resolved{};
            if ((w0 & 7u) <= max_fast_wrap && ((w0 >> 3) & 7u) <= max_fast_wrap && ((w0 >> 6) & 7u) <= max_fast_wrap) {
                resolved.key = Resources::plain_sampler_key(words, linear, use.comparison, is_int, mipmapped);
                // The other uses also put sampler fields into their record.
                if (planar && texture.surface.dim != 4 && use.view_class.dim == abi::ViewDim::D2 &&
                    !use.view_class.msaa && !use.view_class.snorm_rgb10() && !use.comparison && !use.gather &&
                    !use.half_offset && !use.lod_query && !use.explicit_volume_lod && !minor)
                    found |= kUsePlainSampler;
            } else {
                const bool can_soft_border = s.shader_regs && bound && !use.comparison && texture.surface.dim <= 1 &&
                                             use.view_class.dim == abi::ViewDim::D2 && !use.view_class.msaa;
                resolved =
                    resources.resolve_sampler(words, linear, use.comparison, is_int, can_soft_border, view_swizzle,
                                              sampler_border(s, vertex, use, bound, view_swizzle),
                                              !bound || border_exact(texture.surface.format, v_fmt), v_fmt, mipmapped);
            }
            Resources::Sampler *cached = nullptr;
            const bool custom = (resolved.key.flags & 0x38u) == 0x38u;
            if (!custom) {
                const auto &memo = fast_samp_memo[samp_memo_index(resolved.key)];
                if (memo.sampler && memo.w0 == resolved.key.w0 && memo.w1 == resolved.key.w1 &&
                    memo.flags == resolved.key.flags)
                    cached = memo.sampler;
            }
            if (!cached) {
                cached = &resources.sampler_fast(resolved.key);
                if (!custom)
                    fast_samp_memo[samp_memo_index(resolved.key)] = {resolved.key.w0, resolved.key.w1,
                                                                     resolved.key.flags, cached};
            }
            tex_out.back().sampler = cached->handle;
            if (push_descriptors) rec.sampler_slot = use.record_index;
            else {
                rec.sampler_slot = r.use_slot(abi::kBindlessSamplerBinding, cached->bindless_slot);
                if (rec.sampler_slot == Bindings::kInvalidSlot)
                    rec.sampler_slot =
                        device.descriptors().acquire_sampler_slot(cached->handle, r, &cached->bindless_slot);
            }
            if (soft_compare || (use.comparison && use.view_class.dim == abi::ViewDim::D2Array))
                rec.map[2] |= ((words[0] >> 26 & 7u) + 1u) << abi::kTexMapCompareShift;
            if (resolved.soft_border || soft_compare) {
                found |= kUseSoftBorder;
                const auto mode = words[0], x = mode & 7, y = mode >> 3 & 7;
                // Bit 6 holds the magnification filter and bit 9 the minification one, which the shader swaps in above
                // LOD 0.
                rec.map[0] |=
                    (x | (y << 3) | ((mode >> 9 & 1) << 6) | ((mode >> 17 & 3) << 7) | ((mode >> 12 & 1) << 9)) << 8;
                if (!use.half_offset) rec.map[1] |= lod_limits << abi::kTexMapLodLimitsShift;
                const auto border = sampler_border(s, vertex, use, bound, view_swizzle);
                std::memcpy(rec.border, border.data(), sizeof rec.border);
            }
        }
    }
    // Four words of image slots, then three of sampler slots.
    using PushedTextures = std::array<uint32_t, 7>;
    static PushedTextures pack_textures(std::span<const abi::TextureRecord> textures) {
        PushedTextures words{};
        constexpr uint32_t mask = (1u << abi::kPushSamplerBits) - 1;
        for (size_t i = 0; i < textures.size(); ++i) {
            words[i / 2] |= textures[i].image_slot << (16 * (i % 2));
            words[4 + i / 3] |= (textures[i].sampler_slot & mask) << (abi::kPushSamplerBits * (i % 3));
        }
        return words;
    }
    static void push_textures(abi::PushConstants &push, const PushedTextures &words) {
        push.compute_stage = {words[0], words[1]};
        push.job_records = {words[2], words[3]};
        push.copy_image_slot = words[4];
        push.reserved[0] = words[5];
        push.reserved[1] = words[6];
    }
    static void copy_inline_blocks(std::byte *dest, const Binding *blocks, const abi::StageCapabilities &caps,
                                   uint32_t mask) {
        for (; mask; mask &= mask - 1) {
            const unsigned i = std::countr_zero(mask);
            const auto &block = blocks[i];
            const uint32_t size = caps.block_entries[i] * 16;
            const uint32_t bytes = std::min(block.size, size);
            const auto *src = block.addr && bytes ? mapped_memory(block.addr, bytes) : nullptr;
            const uint32_t copied = src ? bytes : 0;
            if (copied) std::memcpy(dest, src, copied);
            if (copied < size) std::memset(dest + copied, 0, size - copied);
            dest += size;
        }
    }
    auto &pick_way(auto &set, uint64_t epoch) {
        if (set[0].epoch != epoch) return set[0];
        if (set[1].epoch != epoch) return set[1];
        return set[cache_rr++ & 1u];
    }
    struct AluWords {
        std::span<const uint32_t> words; // Unset when the generation alone found the address.
        uint64_t gen{}, hash{};
        VkDeviceAddress staged{};
    };
    // Stages are numbered VS, PS. Zero when only the words can tell whether the constants changed.
    static uint64_t alu_generation(const State &s, unsigned st) {
        const auto *regs = s.shader_regs;
        return regs ? (st ? regs->ps_alu_gen : regs->vs_alu_gen) : s.uniforms_gen[st];
    }
    // A stage's ALU constants, and where this command buffer already has them.
    AluWords find_alu(const State &s, unsigned st, uint32_t word_count) {
        AluWords alu;
        alu.gen = alu_generation(s, st);
        const bool comparable = last_alu_bda[st] && last_alu_count[st] == word_count;
        if (alu.gen && comparable && last_alu_gen[st] == alu.gen) {
            alu.staged = last_alu_bda[st];
            return alu;
        }
        const auto *regs = s.shader_regs;
        const auto *words = regs ? (st ? regs->ps_constants : regs->vs_constants) : nullptr;
        if (!words) {
            const auto *raw = st ? s.pixel_uniforms : s.vertex_uniforms;
            for (unsigned i = 0; i < word_count; ++i) converted_alu[i] = __builtin_bswap32(raw[i]);
            words = converted_alu.data();
        }
        alu.words = {words, word_count};
        if (word_count > 64) {
            if (comparable && std::memcmp(last_alu_words[st].data(), words, word_count * sizeof(uint32_t)) == 0) {
                last_alu_gen[st] = alu.gen;
                alu.staged = last_alu_bda[st];
            }
            return alu;
        }
        alu.hash = word_count == 4 ? hash_u64_2(words) : hash_bytes_fast(words, word_count * sizeof(uint32_t));
        for (const auto &ac : alu_cache[st][alu.hash & 255u]) {
            if (ac.epoch != stage_dedup_epoch || ac.hash != alu.hash || ac.count != word_count ||
                !same_u32_slice(ac.words.data(), words, word_count))
                continue;
            alu.staged = last_alu_bda[st] = ac.bda;
            last_alu_count[st] = word_count;
            last_alu_gen[st] = alu.gen;
            break;
        }
        return alu;
    }
    void keep_alu(unsigned st, const AluWords &alu, VkDeviceAddress address) {
        const auto &words = alu.words;
        last_alu_bda[st] = address;
        last_alu_count[st] = uint32_t(words.size());
        last_alu_gen[st] = alu.gen;
        if (words.size() > 64) {
            std::ranges::copy(words, last_alu_words[st].begin());
            return;
        }
        auto &ac = pick_way(alu_cache[st][alu.hash & 255u], stage_dedup_epoch);
        ac.epoch = stage_dedup_epoch;
        ac.hash = alu.hash;
        ac.count = uint32_t(words.size());
        ac.bda = address;
        std::ranges::copy(words, ac.words.begin());
    }
    // Brings the ALU constants of the last draw's stage up to date, if its stage data can stay.
    bool move_alu(const State &s, const PipelineSlot &slot, unsigned st, const abi::StageCapabilities &caps) {
        auto &last = previous.stages[st];
        if (!caps.alu_vector_count) return true;
        const uint64_t gen = alu_generation(s, st);
        if (gen && gen == last.alu_gen) return true;
        if (!slot.alu_pushed[st]) return false;
        const uint32_t words = std::min(caps.alu_vector_count, 256u) * 4;
        auto alu = find_alu(s, st, words);
        if (!alu.staged) {
            const auto upload = r.reserve_stage(words * sizeof(uint32_t));
            // The last stage data belongs to the command buffer that this one replaced.
            if (r.graphics_state_epoch() != staged_cb_epoch) return false;
            std::memcpy(upload.bytes, alu.words.data(), alu.words.size_bytes());
            alu.staged = upload.address;
            keep_alu(st, alu, upload.address);
        }
        last.alu = abi::make_bda(alu.staged);
        last.alu_gen = gen;
        return true;
    }
    abi::DeviceAddressWords stage(const State &s, bool vertex, const abi::StageCapabilities &caps, abi::StageData &data,
                                  std::span<const abi::TextureRecord> textures, bool tex_soft_border = false,
                                  VkDeviceAddress ring_address = 0, abi::InlineBlocks layout = {},
                                  std::span<const uint32_t> adjusted_alu = {},
                                  std::span<const float> clip_plane_values = {}) {
        const uint64_t cb_epoch = r.graphics_state_epoch();
        const uint64_t batch = resources.current_batch();
        process_host_invalidations();
        if (staged_cb_epoch != cb_epoch || staged_batch != batch) sync_cb_caches(cb_epoch, batch);
        struct Payload {
            const void *source;
            size_t size, offset;
            abi::DeviceAddressWords *address;
            uint64_t ubo_key;
        };
        // Up to 32 individual blocks, plus ALU constants, block table, loops, texture
        // records and clip planes. Resolve every address before copying the table.
        std::array<Payload, 37> parts;
        unsigned count = 0;
        size_t size = sizeof(data) + layout.vectors * 16;
        auto add = [&](abi::DeviceAddressWords &field, auto span, uint64_t ubo_key = 0) {
            if (span.empty()) return;
            parts[count++] = {span.data(), span.size_bytes(), size, &field, ubo_key};
            size += (span.size_bytes() + 15) & ~size_t(15);
        };
        auto &blocks = block_refs;
        const auto *regs = s.shader_regs;
        const unsigned stage_idx = vertex ? 0u : 1u;
        int alu_part_idx = -1;
        AluWords alu;
        data.alu_vector_count = std::min(caps.alu_vector_count, 256u);
        if (!adjusted_alu.empty()) {
            // Derived constants must not enter the guest register generation cache.
            add(data.alu_constants, adjusted_alu);
        } else if (data.alu_vector_count) {
            alu = find_alu(s, stage_idx, data.alu_vector_count * 4);
            if (alu.staged) {
                data.alu_constants = abi::make_bda(alu.staged);
            } else {
                alu_part_idx = int(count);
                add(data.alu_constants, alu.words);
            }
        }
        int blk_part_idx = -1;
        int blk_cache_slot = -1;
        uint64_t blk_cache_hash = 0;
        unsigned blk_count = 0;
        if (const auto refs = caps.block_mask & ~layout.mask) {
            const unsigned block_count = 32u - std::countl_zero(refs);
            blk_count = block_count;
            for (unsigned i = 0; i < block_count; ++i) blocks[i] = {};
            bool all_ubos_resolved = true;
            for (uint32_t mask = refs; mask; mask &= mask - 1) {
                unsigned i = std::countr_zero(mask);
                const auto &block = (vertex ? s.vertex_blocks : s.pixel_blocks)[i];
                if (!block.addr) continue;
                const bool ring = i == 15 && caps.uses_ring_read;
                const auto limit = (ring ? caps.block_entries[i] : std::min(caps.block_entries[i], 4096u)) * 16;
                auto bsize = std::min(block.size, limit);
                if (!bsize) continue;
                uint32_t tail_size = ring && regs ? std::min(regs->ring_tail.size, limit - bsize) : 0;
                if (ring && ring_address && !tail_size) {
                    blocks[i].address = abi::make_bda(ring_address);
                    blocks[i].vector_count = bsize / 16;
                    continue;
                }
                const uint64_t ubo_key = (batch && !tail_size) ? ((uint64_t(block.addr) << 32) | bsize) : 0;
                if (ubo_key) {
                    const size_t uh = ((ubo_key ^ (ubo_key >> 27)) * 0x9E3779B97F4A7C15ull) >> 54;
                    const auto &uset = ubo_cache[uh];
                    if (uset[0].epoch == ubo_cache_epoch && uset[0].key == ubo_key) {
                        blocks[i].address = abi::make_bda(uset[0].addr);
                        blocks[i].vector_count = (bsize + 15) / 16;
                        continue;
                    }
                    if (uset[1].epoch == ubo_cache_epoch && uset[1].key == ubo_key) {
                        blocks[i].address = abi::make_bda(uset[1].addr);
                        blocks[i].vector_count = (bsize + 15) / 16;
                        continue;
                    }
                }
                auto bytes = mapped_memory(block.addr, bsize);
                if (bytes) {
                    all_ubos_resolved = false;
                    if (tail_size) {
                        auto *tail = mapped_memory(regs->ring_tail.addr, tail_size);
                        if (!tail) throw std::invalid_argument("unmapped geometry ring tail");
                        wrapped_ring.assign(bytes, bytes + bsize);
                        wrapped_ring.insert(wrapped_ring.end(), tail, tail + tail_size);
                        add(blocks[i].address, std::span(wrapped_ring));
                    } else {
                        add(blocks[i].address, std::span(bytes, bsize), ubo_key);
                    }
                    blocks[i].vector_count = (bsize + tail_size + 15) / 16;
                }
            }
            bool blk_hit = false;
            if (all_ubos_resolved && block_count <= 16) {
                const size_t nbytes = block_count * sizeof(abi::BlockRef);
                const uint64_t bh =
                    block_count == 1 ? hash_u64_2(blocks.data()) : hash_bytes_fast(blocks.data(), nbytes);
                auto &bset = block_ref_cache[bh & 255u];
                for (unsigned w = 0; w < 2u; ++w) {
                    auto &bc = bset[w];
                    if (bc.epoch == stage_dedup_epoch && bc.hash == bh && bc.count == block_count &&
                        same_u32_slice(reinterpret_cast<const uint32_t *>(bc.blocks.data()),
                                       reinterpret_cast<const uint32_t *>(blocks.data()), uint32_t(nbytes / 4))) {
                        data.blocks = abi::make_bda(bc.addr);
                        blk_hit = true;
                        break;
                    }
                }
                if (!blk_hit) {
                    blk_cache_slot = int(bh & 255u);
                    blk_cache_hash = bh;
                }
            }
            if (!blk_hit) {
                blk_part_idx = int(count);
                add(data.blocks, std::span(blocks).first(block_count));
            }
        }
        if (regs) {
            data.bool_mask = vertex ? regs->vs_bools : regs->ps_bools;
            if (vertex) std::copy_n(regs->step_rates, 2, data.step_rates);
            auto *loops = vertex ? regs->vs_loops : regs->ps_loops;
            if (caps.uses_flow_constants && loops) add(data.loops, std::span(loops, 32));
        }
        if (vertex) add(data.clip_planes, clip_plane_values);
        int tex_part_idx = -1;
        int tex_cache_slot = -1;
        uint64_t tex_cache_hash = 0;
        std::array<uint64_t, 8> cur_slot_pairs{};
        if (!textures.empty()) {
            bool tex_hit = false;
            if (textures.size() <= 8) {
                if (!tex_soft_border) {
                    uint64_t th = 14695981039346656037ull ^ (textures.size() * 0x9E3779B97F4A7C15ull);
                    for (size_t i = 0; i < textures.size(); ++i) {
                        const uint64_t pair = (uint64_t(textures[i].sampler_slot) << 32) | textures[i].image_slot;
                        cur_slot_pairs[i] = pair;
                        th = (th ^ pair) * 0x9E3779B97F4A7C15ull;
                        th ^= th >> 32;
                    }
                    th *= 0xBF58476D1CE4E5B9ull;
                    th ^= th >> 29;
                    auto &tc = tex_rec_cache[th & 255u];
                    if (tc.epoch == stage_dedup_epoch && tc.hash == th && tc.count == textures.size() &&
                        !tc.soft_border) {
                        bool same = true;
                        for (size_t i = 0; i < textures.size(); ++i)
                            if (tc.slot_pairs[i] != cur_slot_pairs[i]) {
                                same = false;
                                break;
                            }
                        if (same) {
                            data.textures = abi::make_bda(tc.addr);
                            tex_hit = true;
                        }
                    }
                    if (!tex_hit) {
                        tex_cache_slot = int(th & 255u);
                        tex_cache_hash = th;
                    }
                } else {
                    const size_t nbytes = textures.size_bytes();
                    const uint64_t th = hash_bytes_fast(textures.data(), nbytes);
                    auto &tc = tex_rec_cache[th & 255u];
                    if (tc.epoch == stage_dedup_epoch && tc.hash == th && tc.count == textures.size() &&
                        tc.soft_border && std::memcmp(tc.recs.data(), textures.data(), nbytes) == 0) {
                        data.textures = abi::make_bda(tc.addr);
                        tex_hit = true;
                    } else {
                        tex_cache_slot = int(th & 255u);
                        tex_cache_hash = th;
                    }
                }
            }
            if (!tex_hit) {
                tex_part_idx = int(count);
                add(data.textures, textures);
            }
        }
        if (count == 0 && !layout.mask) {
            const uint64_t sh = hash_stage_data(data);
            auto &sset = stage_data_cache[stage_idx][sh & 255u];
            for (unsigned w = 0; w < 2u; ++w) {
                auto &sc = sset[w];
                if (sc.epoch == stage_dedup_epoch && sc.hash == sh && same_stage_data(sc.data, data))
                    return abi::make_bda(sc.addr);
            }
            const auto upload = r.reserve_stage(sizeof(data));
            const uint64_t after_epoch = r.graphics_state_epoch();
            if (after_epoch != staged_cb_epoch) sync_cb_caches(after_epoch, batch);
            std::memcpy(upload.bytes, &data, sizeof(data));
            auto &sc2 = pick_way(stage_data_cache[stage_idx][sh & 255u], stage_dedup_epoch);
            sc2.epoch = stage_dedup_epoch;
            sc2.hash = sh;
            sc2.addr = upload.address;
            sc2.data = data;
            return abi::make_bda(upload.address);
        }
        const auto upload = r.reserve_stage(size);
        // reserve_stage may start a new command buffer; keep caches synced with the active CB.
        const uint64_t after_epoch = r.graphics_state_epoch();
        if (after_epoch != staged_cb_epoch) sync_cb_caches(after_epoch, batch);
        const auto payloads = std::span(parts).first(count);
        for (size_t pi = 0; pi < payloads.size(); ++pi) {
            const auto &part = payloads[pi];
            const VkDeviceAddress addr = upload.address + part.offset;
            *part.address = abi::make_bda(addr);
            if (part.ubo_key) {
                const size_t uh = ((part.ubo_key ^ (part.ubo_key >> 27)) * 0x9E3779B97F4A7C15ull) >> 54;
                if (ubo_active_count == ubo_active_slots.size()) reset_ubo_cache();
                auto &ue = pick_way(ubo_cache[uh], ubo_cache_epoch);
                ue = {ubo_cache_epoch, part.ubo_key, addr};
                ubo_active_slots[ubo_active_count++] = uint16_t(uh * 2 + (&ue != &ubo_cache[uh][0]));
                ubo_range_lo = std::min<uint64_t>(ubo_range_lo, part.ubo_key >> 32);
                ubo_range_hi = std::max<uint64_t>(ubo_range_hi, (part.ubo_key >> 32) + uint32_t(part.ubo_key));
            }
            if (int(pi) == alu_part_idx) keep_alu(stage_idx, alu, addr);
            if (int(pi) == blk_part_idx && blk_cache_slot >= 0 && blk_count <= 16) {
                auto &bc = pick_way(block_ref_cache[size_t(blk_cache_slot)], stage_dedup_epoch);
                bc.epoch = stage_dedup_epoch;
                bc.hash = blk_cache_hash;
                bc.count = blk_count;
                bc.addr = addr;
                std::memcpy(bc.blocks.data(), blocks.data(), blk_count * sizeof(abi::BlockRef));
            }
            if (int(pi) == tex_part_idx && tex_cache_slot >= 0 && textures.size() <= 8) {
                auto &tc = tex_rec_cache[size_t(tex_cache_slot)];
                tc.epoch = stage_dedup_epoch;
                tc.hash = tex_cache_hash;
                tc.count = uint32_t(textures.size());
                tc.soft_border = tex_soft_border;
                tc.addr = addr;
                if (!tex_soft_border) tc.slot_pairs = cur_slot_pairs;
                else std::memcpy(tc.recs.data(), textures.data(), textures.size_bytes());
            }
        }
        std::memcpy(upload.bytes, &data, sizeof(data));
        for (const auto &part : payloads) {
            auto dest = upload.bytes + part.offset;
            std::memcpy(dest, part.source, part.size);
            const auto padding = -part.size & 15;
            if (padding) std::memset(dest + part.size, 0, padding);
        }
        if (layout.mask) {
            copy_inline_blocks(upload.bytes + sizeof(data), vertex ? s.vertex_blocks : s.pixel_blocks, caps,
                               layout.mask);
        } else {
            const uint64_t sh = hash_stage_data(data);
            auto &sc = pick_way(stage_data_cache[stage_idx][sh & 255u], stage_dedup_epoch);
            sc.epoch = stage_dedup_epoch;
            sc.hash = sh;
            sc.addr = upload.address;
            sc.data = data;
        }
        return abi::make_bda(upload.address);
    }

    void capture_vertices(const State &s, std::span<const uint32_t> vertices, uint32_t per, uint32_t instances,
                          uint32_t first_instance, const Recorder::ImmutableSlice &ring = {},
                          Recorder::ImmutableSlice *produced = nullptr) {
        if (vertices.empty() || !instances) return;
        process_host_invalidations();
        const auto &regs = *s.shader_regs;
        auto &stream = *regs.stream_out;
        const auto &program = capture_program(s);
        const auto &kernel = program->kernel;
        const auto mask = kernel.recipe.active_stream_mask;
        if (!mask) return;
        const uint32_t host_only = stream.emit_flags ? 2u : 0u;
        std::array<uint32_t, 4> sizes{}, strides{};
        uint64_t stride_sum = 0;
        for (unsigned i = 0; i < 4; ++i) {
            sizes[i] = stream.buffers[i].size;
            strides[i] = stream.buffers[i].stride;
            if (mask & (1u << i)) stride_sum += strides[i];
        }
        const auto plan = plan_stream_capture(
            mask, uint64_t(vertices.size()) * instances, per, sizes, strides,
            {stream.written[0], stream.written[1], stream.written[2], stream.written[3]}, host_only);
        stream.primitives_needed += plan.primitives_needed;
        if (!plan.vertex_count) return;
        const uint32_t input_words = regs.ring_stage == RingStage::Geometry ? 8 : 4;
        // A short stride advances the guest cursor without clipping a later export.
        // Keep the GPU writes disjoint and publish the selected words in export order.
        auto capture_stride = plan.stride;
        if (!produced && !host_only) {
            for (unsigned i = 0; i < 4; ++i) {
                const auto &layout = kernel.exports[i];
                const uint32_t stride = plan.stride[i], width = std::bit_width(layout.words);
                if (!stride || width <= stride) continue;
                if (plan.vertex_count > (2u << 20) / std::max<uint64_t>(input_words, stride_sum + width - stride))
                    continue;
                capture_stride[i] = width;
                stride_sum += width - stride;
            }
        }
        const size_t batch_capacity = (2u << 20) / std::max<uint64_t>(input_words, stride_sum);
        const size_t max_batch = batch_capacity / per * per;
        if (!max_batch) throw std::invalid_argument("stream capture stride exceeds batch");
        const auto max_vertex = *std::ranges::max_element(vertices);
        for (size_t first = 0; first < plan.vertex_count;) {
            const uint32_t n = std::min<size_t>(plan.vertex_count - first, max_batch);
            auto &inputs = capture_inputs_scratch;
            inputs.resize(size_t(n) * input_words);
            for (uint32_t i = 0; i < n; ++i) {
                auto *row = inputs.data() + size_t(i) * input_words;
                const uint32_t vertex = vertices[(first + i) % vertices.size()],
                               instance = first_instance + (first + i) / vertices.size();
                row[0] = vertex;
                row[1] = regs.step_rates[0] ? instance / regs.step_rates[0] : 0;
                row[2] = regs.step_rates[1] ? instance / regs.step_rates[1] : 0;
                row[3] = instance;
                if (regs.ring_stage == RingStage::Copy) row[0] *= regs.geometry->vertex_stride;
                if (regs.ring_stage == RingStage::Geometry) {
                    const auto stride = regs.geometry->input.stride, slots = regs.primitive_vertices;
                    const uint32_t base = vertex * stride * slots;
                    row[0] = base;
                    row[1] = base + (slots > 1 ? stride : 0);
                    row[2] = regs.primitive_base + vertex;
                    row[3] = base + (slots > 2 ? 2 * stride : 0);
                    for (unsigned slot = 3; slot < slots; ++slot) row[slot + 1] = base + slot * stride;
                }
            }
            StreamCaptureTarget target{};
            target.active_mask = plan.active_mask;
            target.stride = capture_stride;
            std::array<TextureSpan, 4> ranges{};
            std::array<uint8_t *, 4> dest{};
            uint32_t total = 0;
            for (unsigned i = 0; i < 4; ++i) {
                target.start[i] = total;
                const uint32_t words = n * target.stride[i];
                if (!words) continue;
                total += words;
                target.written_words[i] = stream.written[i];
                if (host_only & (1u << i)) {
                    if (uint64_t(stream.written[i]) + words > stream.emit_flags->size())
                        throw std::invalid_argument("geometry marker range");
                    continue;
                }
                const uint64_t address = uint64_t(stream.buffers[i].addr) + 4ull * stream.written[i];
                const uint32_t span =
                    std::min(sizes[i] / 4 - stream.written[i], (n - 1) * plan.stride[i] + target.stride[i]);
                if (!stream.buffers[i].addr || address + 4ull * span > (1ull << 32) ||
                    !(dest[i] = mapped_memory(address, 4 * span)))
                    throw std::invalid_argument("unmapped stream capture output");
                ranges[i] = {uint32_t(address), 4 * span};
                target.guest_address[i] = stream.buffers[i].addr;
            }
            const bool resident =
                !host_only && target.stride == plan.stride && std::ranges::none_of(ranges, [&](auto span) {
                    return span.size && resources.stream_target_overlap(span);
                });
            const auto overwrites_fetch = [&] {
                if (pending_stream_reads.empty()) return false;
                for (size_t i = 0; i < ranges.size(); ++i) {
                    if (!ranges[i].size) continue;
                    const auto output = resources.stream_write_span(stream.buffers[i], ranges[i]);
                    for (auto read : pending_stream_reads)
                        if (overlaps(output, read)) return true;
                }
                return false;
            };
            const auto samples_target = [&](const auto &use) {
                return s.vertex_texture_set[use.texture_unit] &&
                       samples_pending(s.vertex_textures[use.texture_unit].surface);
            };
            if (!resident || (!pending.empty() &&
                              (overwrites_fetch() || std::ranges::any_of(kernel.recipe.textures, samples_target))))
                flush();
            if (!resident) resources.materialize_stream(ranges);
            if (regs.ring_stage == RingStage::Geometry && !ring.owner) {
                const auto &input = s.vertex_blocks[15];
                resources.materialize_stream_outputs(std::array{TextureSpan{input.addr, input.size},
                                                                TextureSpan{regs.ring_tail.addr, regs.ring_tail.size}});
            }
            auto &contents = capture_contents_scratch;
            const size_t capture_bytes = size_t(total) * 4;
            if (!resident) {
                contents.assign(capture_bytes, 0);
                for (unsigned i = 0; i < 4; ++i)
                    if (dest[i] && target.stride[i] == plan.stride[i])
                        std::memcpy(contents.data() + 4 * target.start[i], dest[i], ranges[i].size);
            }
            AttachmentSet empty_att{};
            auto &capture_textures = capture_textures_scratch;
            Recorder::TextureScope texture_scope(r);
            auto &capture_images = capture_images_scratch;
            capture_textures.clear();
            capture_images.clear();
            (void)r.commands();
            sync_cb_caches(r.graphics_state_epoch(), resources.current_batch());
            vs_tex_records.resize(kernel.recipe.textures.size());
            capture_uses.resize(kernel.recipe.textures.size());
            texture_records(s, true, kernel.recipe.textures, capture_uses, empty_att, vs_tex_records, capture_textures,
                            false, &capture_images);
            const bool cap_soft =
                std::ranges::any_of(capture_uses, [](uint8_t found) { return found & kUseSoftBorder; });
            abi::PushConstants push{};
            abi::StageData cap_stage{};
            push.base_vertex = std::bit_cast<int32_t>(regs.base_vertex);
            push.start_instance = regs.start_instance;
            const auto *layout =
                kernel.attribute_semantics.empty()
                    ? nullptr
                    : fetch_inputs.decode(s, shader_bytes, shader_bytes.key(resources.current_batch()));
            fetch_records(r, resources, fetch_inputs, layout, s, kernel, max_vertex, push, first_instance + instances,
                          fetch_rec_cache, 0, [&](const GeometryKey &key, auto bytes) {
                              if (reads_pending({key.address, key.size})) flush();
                              return resources.geometry_data(key, bytes);
                          });
            for (const auto &texture : capture_textures) {
                r.queue_image_access(capture_images[texture.view.batch_idx], texture.view.range,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                     VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
            r.flush_barriers();
            if (ring.owner) r.retain(ring.owner);
            push.compute_stage = stage(s, true, kernel.caps, cap_stage, vs_tex_records, cap_soft, ring.slice.address);
            auto in = r.upload_data(std::as_bytes(std::span(inputs)), 16);
            Recorder::BufferSlice capture;
            // Only a complete, contiguous stream zero can serve as the next stage's ring.
            const bool complete = produced && n == plan.vertex_count && ranges[0].size && !(ranges[0].size & 15) &&
                                  ranges[0].size == stream.buffers[0].size;
            // In-place transforms must finish reading every source vertex before publishing any output.
            const bool scratch =
                !std::has_single_bit(plan.active_mask) || std::ranges::any_of(s.attrib_buffers, [&](const Binding &b) {
                    return b.size && overlaps({b.addr, b.size}, ranges[std::countr_zero(plan.active_mask)]);
                });
            bool markers = false;
            for (unsigned i = 0; i < 4; ++i) markers |= ranges[i].size && !kernel.exports[i].words;
            uint32_t marker_offset = 0;
            std::array<Recorder::BufferSlice, 4> outputs{};
            auto copy_stream = [&](unsigned i, bool publish) {
                const auto &dst = outputs[i];
                VkBufferCopy copies[2]{{dst.offset, 4ull * target.start[i], ranges[i].size}};
                if (markers) {
                    copies[1] = copies[0];
                    copies[1].srcOffset += resources.stream_marker_offset(ranges[i]);
                    copies[1].dstOffset += marker_offset;
                }
                if (publish) {
                    for (unsigned j = 0; j < i; ++j)
                        if (overlaps(ranges[i], ranges[j])) {
                            resources.stream_barrier();
                            break;
                        }
                    for (auto &copy : copies) std::swap(copy.srcOffset, copy.dstOffset);
                }
                vkCmdCopyBuffer(r.commands(), publish ? capture.buffer : dst.buffer,
                                publish ? dst.buffer : capture.buffer, markers ? 2 : 1, copies);
            };
            if (resident) {
                resources.prepare_stream_buffers(stream.buffers, ranges, markers);
                if (scratch) {
                    capture = resources.stream_scratch(capture_bytes * (markers ? 2 : 1));
                    if (markers) marker_offset = capture_bytes;
                }
                for (unsigned i = 0; i < 4; ++i) {
                    if (!ranges[i].size) continue;
                    outputs[i] = resources.stream_output(ranges[i], complete && !i ? &produced->owner : nullptr);
                    if (scratch) copy_stream(i, false);
                    else {
                        capture = outputs[i];
                        if (markers) marker_offset = resources.stream_marker_offset(ranges[i]);
                    }
                }
                if (scratch) resources.stream_barrier();
                if (complete) produced->slice = outputs[0];
            } else if (complete) {
                *produced = r.immutable_data(std::as_bytes(std::span(contents)), 16);
                r.retain(produced->owner);
                capture = produced->slice;
            } else {
                capture = r.upload_data(std::as_bytes(std::span(contents)), 16);
            }
            auto &dispatch = capture_dispatch;
            pack_stream_capture_dispatch(dispatch, mask, n, input_words, in.address, capture.address, target);
            dispatch.job.reserved[0] = marker_offset / 4;
            if (!dispatch.recipe.error.empty()) throw std::invalid_argument(dispatch.recipe.error);
            for (const auto &output : dispatch.recipe.publication_ranges) {
                const auto i = output.stream_index;
                if (i >= ranges.size() || output.guest_address != ranges[i].addr ||
                    output.capture_offset_bytes > capture_bytes ||
                    output.size_bytes > capture_bytes - output.capture_offset_bytes ||
                    output.size_bytes != 4ull * n * target.stride[i] ||
                    (dest[i] && target.stride[i] == plan.stride[i] && output.size_bytes != ranges[i].size))
                    throw std::invalid_argument("stream capture publication range");
            }
            push.job_records = upload(r, std::span(&dispatch.job, 1));
            r.retain(program);
            auto cmd = r.bind_compute({});
            if (!capture_textures.empty()) resources.retain_samplers();
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, program->pipeline->handle);
            vkCmdPushConstants(cmd, device.descriptors().compute, Bindings::stages, 0, sizeof(push), &push);
            vkCmdDispatch(cmd, dispatch.recipe.group_count[0], dispatch.recipe.group_count[1],
                          dispatch.recipe.group_count[2]);
            texture_scope.finish();
            capture_images.clear();
            if (resident) {
                resources.stream_barrier();
                for (const auto &output : dispatch.recipe.publication_ranges) {
                    const auto i = output.stream_index;
                    if (scratch) copy_stream(i, true);
                    resources.stream_written(ranges[i], plan.stride[i], kernel.exports[i].words);
                    stream.written[i] += n * plan.stride[i];
                }
                if (scratch) resources.stream_barrier();
                stream.primitives_written += n / per;
                first += n;
                continue;
            }
            auto result = r.readback_storage(capture, contents.size(), ReadbackReason::StreamOut);
            for (const auto &output : dispatch.recipe.publication_ranges) {
                const auto i = output.stream_index;
                auto *data = dest[i];
                if (host_only & (1u << i))
                    data = reinterpret_cast<uint8_t *>(stream.emit_flags->data() + output.cursor_offset_words);
                const auto *source = result.data() + output.capture_offset_bytes;
                if (target.stride[i] == plan.stride[i]) {
                    std::memcpy(data, source, output.size_bytes);
                } else {
                    // Within a single export GX2 can pick either overlapping vertex.
                    // Publish high offsets first so the later vertex wins each tie.
                    auto words = kernel.exports[i].words;
                    for (auto ends = kernel.exports[i].export_ends; ends; ends &= ends - 1) {
                        const uint64_t end = ends & -ends;
                        auto lanes = words & (end | (end - 1));
                        words ^= lanes;
                        while (lanes) {
                            const uint32_t offset = std::bit_width(lanes) - 1;
                            lanes ^= uint64_t(1) << offset;
                            for (uint32_t v = 0; v < n; ++v) {
                                const uint32_t dst = v * plan.stride[i] + offset;
                                if (dst >= ranges[i].size / 4) break;
                                std::memcpy(data + 4 * dst, source + 4 * (v * target.stride[i] + offset), 4);
                            }
                        }
                    }
                }
                stream.written[i] += n * plan.stride[i];
            }
            resources.reload_stream(ranges);
            stream.primitives_written += n / per;
            first += n;
        }
    }

    bool geometry_batch(const State &s, std::span<const uint32_t> vertices, unsigned instance, unsigned first_primitive,
                        unsigned per, Binding input, Binding tail, Binding output) {
        const auto &g = *s.shader_regs->geometry;
        const unsigned primitives = vertices.size() / per, max_emit = g.output.stride / g.vertex_stride;
        if (!gs_stage_scratch) gs_stage_scratch = std::make_unique<State>();
        State &stage = *gs_stage_scratch;
        stage = s;
        ShaderRegisters regs = *s.shader_regs;
        stage.shader_regs = &regs;
        stage.pixel_shader = regs.ps_size = 0;
        stage.vertex_shader = g.es;
        regs.vs_size = g.es_size;
        regs.ring_stage = RingStage::Export;
        regs.rectangle = regs.points = false;
        StreamOut es;
        es.buffers[0] = input;
        regs.stream_out = &es;
        const unsigned head = input.size / (4 * input.stride);
        Recorder::ImmutableSlice es_ring, gs_ring;
        const bool contiguous = !tail.size && !overlaps({input.addr, input.size}, {output.addr, output.size});
        capture_vertices(stage, vertices.first(head), 1, 1, instance, {}, contiguous ? &es_ring : nullptr);
        if (es.written[0] != input.size / 4) return false;
        if (tail.size) {
            es.buffers[0] = tail;
            es.written[0] = 0;
            capture_vertices(stage, vertices.subspan(head), 1, 1, instance);
            if (es.written[0] != tail.size / 4) return false;
        }

        stage.vertex_shader = g.gs;
        regs.vs_size = g.gs_size;
        stage.fetch_shader = regs.fs_size = regs.vs[16] = 0;
        regs.vs_regs_hash = regs.ps_regs_hash = 0;
        regs.base_vertex = regs.start_instance = 0;
        regs.ring_stage = RingStage::Geometry;
        regs.primitive_vertices = per;
        regs.primitive_base = first_primitive;
        regs.ring_tail = tail;
        regs.vs_borders = g.borders;
        std::ranges::copy(g.blocks, stage.vertex_blocks);
        std::ranges::copy(g.textures, stage.vertex_textures);
        std::ranges::copy(g.texture_set, stage.vertex_texture_set);
        std::memcpy(stage.vertex_samplers, g.samplers, sizeof(g.samplers));
        stage.vertex_blocks[15] = input;
        StreamOut gs;
        auto &markers = gs_markers_scratch;
        markers.assign(size_t(primitives) * max_emit, 0);
        gs.emit_flags = &markers;
        gs.buffers[0] = output;
        gs.buffers[1] = {0, uint32_t(markers.size() * 4), max_emit};
        regs.stream_out = &gs;
        auto &primitive_ids = gs_prim_ids_scratch;
        primitive_ids.resize(primitives);
        std::iota(primitive_ids.begin(), primitive_ids.end(), 0);
        const auto *stream = s.shader_regs->stream_out;
        const bool aliases_output =
            stream && std::ranges::any_of(stream->buffers, [&](Binding buffer) {
                return buffer.size && overlaps({buffer.addr, buffer.size}, {output.addr, output.size});
            });
        capture_vertices(stage, primitive_ids, 1, 1, 0, es_ring, aliases_output ? nullptr : &gs_ring);
        if (!gs.written[1]) return true;
        if (gs.written[1] != markers.size()) return false;

        stage.vertex_shader = s.vertex_shader;
        stage.pixel_shader = s.pixel_shader;
        regs.vs_size = s.shader_regs->vs_size;
        regs.ps_size = s.shader_regs->ps_size;
        regs.vs_borders = s.shader_regs->vs_borders;
        std::ranges::copy(s.vertex_blocks, stage.vertex_blocks);
        std::ranges::copy(s.vertex_textures, stage.vertex_textures);
        std::ranges::copy(s.vertex_texture_set, stage.vertex_texture_set);
        std::memcpy(stage.vertex_samplers, s.vertex_samplers, sizeof(s.vertex_samplers));
        stage.vertex_blocks[15] = output;
        regs.ring_stage = RingStage::Copy;
        if (g.primitive == 0 && regs.point_size != 0x00080008) {
            const auto &limits = device.properties.limits;
            const uint32_t width = regs.point_size >> 16, height = regs.point_size & 0xFFFF;
            const float size = width / 8.f;
            // Keep ordinary indices for native points. Expanded points use four corner vertices.
            if (device.enabled.largePoints && width == height && width && !(width & 7) &&
                size >= limits.pointSizeRange[0] && size <= limits.pointSizeRange[1] &&
                limits.pointSizeGranularity <= 1 && render_scale() == 1)
                regs.native_point_size = size;
            else regs.points = true;
        }
        regs.ring_tail = {};
        regs.stream_out = s.shader_regs->stream_out;
        constexpr unsigned output_modes[]{1, 3, 6};
        for (size_t base = 0; base < markers.size(); base += max_emit) {
            unsigned first = 0;
            for (unsigned i = 0; i < max_emit && markers[base + i]; ++i) {
                if (markers[base + i] == 1 && i + 1 < max_emit && markers[base + i + 1]) continue;
                draw(stage, output_modes[g.primitive], i + 1 - first, 0, 0, base + first, 1, gs_ring);
                first = i + 1;
            }
        }
        return true;
    }

    void draw_geometry(const State &s, uint32_t mode, uint32_t count, uint32_t type, uint32_t address, uint32_t offset,
                       uint32_t instances, std::span<const uint8_t> immediate) {
        const auto &g = *s.shader_regs->geometry;
        const uint32_t per = latte::geometry_arity(mode), in_item = g.input.stride * 4, out_item = g.output.stride * 4;
        if (!per || !in_item || !out_item || !g.vertex_stride || g.output.stride % g.vertex_stride || g.primitive > 2)
            throw std::invalid_argument("geometry primitive or ring strides");
        const unsigned in_slots = g.input.size / in_item, out_slots = g.output.size / out_item;
        if (in_slots < per || !out_slots) throw std::invalid_argument("geometry ring capacity");
        const bool restart = (address || !immediate.empty()) && s.primitive_restart_enable;
        const auto &raw = indices_for(converted, index_scratch, nullptr, 1, count, type, address, immediate,
                                      restart ? 0 : offset, false);
        auto &vertices = gs_indices;
        vertices.clear();
        if (restart)
            latte::restarted_geometry_vertices(raw.data, mode, s.primitive_restart, offset, vertices,
                                               index_scratch.run);
        else latte::append_geometry_vertices(raw.data, mode, vertices);
        unsigned in_slot = 0, out_slot = 0;
        for (unsigned instance = 0; instance < instances; ++instance) {
            for (size_t first = 0; first < vertices.size();) {
                unsigned primitives = std::min<size_t>({(vertices.size() - first) / per, out_slots - out_slot,
                                                        std::max(1u, (in_slots - in_slot) / per),
                                                        (16u << 20) / std::max(per * in_item, out_item)});
                if (!primitives) throw std::invalid_argument("geometry ring batch capacity");
                const unsigned n = primitives * per, head = std::min(n, in_slots - in_slot);
                const Binding input{g.input.addr + in_slot * in_item, head * in_item, g.input.stride};
                const Binding tail{g.input.addr, (n - head) * in_item, g.input.stride};
                const Binding output{g.output.addr + out_slot * out_item, primitives * out_item, g.output.stride};
                if (!geometry_batch(s, std::span(vertices).subspan(first, n), instance, first / per, per, input, tail,
                                    output))
                    throw std::invalid_argument("incomplete geometry ring capture");
                first += n;
                in_slot = (in_slot + n) % in_slots;
                out_slot = (out_slot + primitives) % out_slots;
            }
        }
    }

    void note_pending_write(TextureSpan span) {
        if (!span.size) return;
        for (auto previous : pending_writes)
            if (previous.addr == span.addr && previous.size == span.size) return;
        pending_writes.push_back(span);
        pending_writes_lo = std::min(pending_writes_lo, uint64_t(span.addr));
        pending_writes_hi = std::max(pending_writes_hi, uint64_t(span.addr) + span.size);
    }
    void note_pending_write(const Surface &surface) {
        note_pending_write(TextureSpan{surface.image, surface.image_size});
        if (surface.mipmap_size.raw) note_pending_write(TextureSpan{surface.mipmaps, surface.mipmap_size});
    }
    std::function<void()> flush_first() {
        return [this] { flush(); };
    }
    void clear_target(const ImagePtr &image, VkImageSubresourceRange range, const VkClearValue &value, float scale) {
        const auto mip = range.baseMipLevel;
        const VkExtent2D extent{image->extent.width >> mip, image->extent.height >> mip};
        if (!scale_size(extent, scale) || !scales(device, *image, scale)) return r.clear_image(image, range, value);
        auto copy = scaled_target(device, r, image, range, scale, range.aspectMask == image->info.aspects);
        r.clear_image(copy, range, value);
        scaled_drawn(image, range);
    }
    // Choose the scaled destination in plan order, after any earlier draws to the native target.
    void clear(const ImagePtr &image, const VkImageSubresourceRange &range, const VkClearValue &value,
               const Surface &surface) {
        previous.source = nullptr;
        const auto scale = render_scale();
        if (!pending.empty()) {
            pending_crops.push_back({pending.size(), nullptr, image, PlanCrop::Kind::Clear, range, value, {}, scale});
            note_pending_write(surface);
            return;
        }
        clear_target(image, range, value, scale);
    }
    void clear_color(const Surface &surface, uint32_t mip, uint32_t layer, const float rgba[4]) {
        if (!Resources::has_plane(surface, mip, layer)) return;
        auto target = resources.color(surface, mip, layer, flush_first(), true);
        VkClearValue value{};
        for (unsigned n = 0; n < 4; ++n) {
            switch (numeric_class(target.image->format)) {
            case abi::NumericClass::Float: value.color.float32[n] = rgba[n]; break;
            case abi::NumericClass::UInt: value.color.uint32[n] = static_cast<uint32_t>(rgba[n]); break;
            case abi::NumericClass::SInt: value.color.int32[n] = static_cast<int32_t>(rgba[n]); break;
            }
        }
        clear(target.image, target.range, value, surface);
        resources.written(surface, mip, layer);
    }
    void clear_depth(const Surface &surface, uint32_t layer, float depth, uint32_t stencil, uint32_t mode) {
        if (!Resources::has_depth_plane(surface, layer)) return;
        auto layout = surface;
        if (!(resources.supported_samples(resources.depth_format(layout.format),
                                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) &
              (1u << std::min(uint32_t(layout.aa), 3u))))
            layout.aa = 0;
        const uint32_t base_fmt = layout.format & 63;
        const bool full_clear = (mode & 3) == 3 || ((mode & 1) && (base_fmt == 5 || base_fmt == 0x0E));
        auto view = resources.depth(layout, layer, flush_first(), full_clear);
        view.range.aspectMask =
            (((mode & 1) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | ((mode & 2) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)) &
            view.image->info.aspects;
        if (!view.range.aspectMask) return;
        VkClearValue value{};
        value.depthStencil = {
            depth_clear_value(view.image->format, std::isnan(depth) ? 0.f : std::clamp(depth, 0.f, 1.f)), stencil};
        clear(view.image, view.range, value, surface);
        resources.written(surface, 0, layer, true);
    }
    // A resolve of a native multisampled target into a same-format plane waits in the batch.
    bool resolve_color(const Surface &from, const Surface &to, VkExtent2D size) {
        previous.source = nullptr;
        if (!pending.empty() && render_scale() == 1 && from.image != to.image) {
            auto source = resources.drawn_color(from);
            const auto fits = [&](const Image &image) {
                return size.width && size.height && size.width <= image.extent.width &&
                       size.height <= image.extent.height;
            };
            if (source && !pending.empty() && source->info.samples != VK_SAMPLE_COUNT_1_BIT && !source->scaled &&
                fits(*source) && size.width <= to.width && size.height <= to.height) {
                auto dest = resources.color(to, 0, 0, flush_first());
                const auto &image = dest.image;
                if (!pending.empty() && image != source && !image->scaled &&
                    image->info.samples == VK_SAMPLE_COUNT_1_BIT && image->format == source->format && fits(*image)) {
                    pending_crops.push_back({pending.size(), source, image, PlanCrop::Kind::Resolve, {}, {}, size});
                    note_pending_write(to);
                    resources.written(to);
                    return true;
                }
            }
        }
        flush();
        return resources.resolve_color(from, to, size);
    }
    void resolve_targets(const State &s, const Program &prog, bool color_write) {
        const auto *regs = s.shader_regs;
        resolved.reset();
        auto &att = resolved.att;
        att.color_count = prog.ps.reflection.attachment_count();
        auto aa = regs ? regs->sample_log2 : 0u;
        if (aa) {
            const auto requested = 1u << std::min(aa, 3u);
            for (const auto &output : prog.ps.reflection.outputs) {
                const auto slot = output.guest_cb_slot;
                if (output.index || !s.color_set[slot] || !color_write || !(s.channel_masks[slot] & 15)) continue;
                const auto &surface = s.color_buffers[slot].surface;
                if (!surface.aa ||
                    !(resources.supported_samples(guest_format(surface.format), VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &
                      requested))
                    aa = 0;
            }
            if (s.depth_set && (s.depth_test || s.stencil_test) &&
                !(resources.supported_samples(resources.depth_format(s.depth_buffer.surface.format),
                                              VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) &
                  requested))
                aa = 0;
            if (!aa && latte::count_feature("single-sample attachment fallback", requested) == 1)
                log_line("Vulkan uses single-sample backing for unsupported %ux attachment combination", requested);
        }
        auto flush_cb = +[](void *ctx) { static_cast<Impl *>(ctx)->flush(); };
        for (const auto &output : prog.ps.reflection.outputs) {
            unsigned i = output.location, slot = output.guest_cb_slot;
            if (output.index || !s.color_set[slot] || !color_write || !(s.channel_masks[slot] & 15)) continue;
            const auto &cb = s.color_buffers[slot];
            BorrowedView target;
            auto &ca = last_color_att[slot];
            if (ca.ver == resources.target_version() && ca.aa == aa && ca.mip_raw == cb.view_mip.raw &&
                ca.slice_raw == cb.view_first_slice.raw && same_surface_raw(ca.surface, cb.surface)) {
                target = ca.view;
            } else {
                if (regs && cb.surface.aa != aa) {
                    auto layout = cb.surface;
                    layout.aa = aa;
                    target = resources.color_fast(layout, cb.view_mip, cb.view_first_slice, flush_cb, this);
                } else {
                    target = resources.color_fast(cb.surface, cb.view_mip, cb.view_first_slice, flush_cb, this);
                }
                ca = {resources.target_version(), aa, cb.view_mip.raw, cb.view_first_slice.raw, cb.surface, target};
            }
            Image *timg = target.image();
            bool duplicate = false;
            for (unsigned j = 0; j < i; ++j) {
                const auto &v = att.colors[j];
                if (v.image == timg && v.range.baseMipLevel == target.range.baseMipLevel &&
                    v.range.baseArrayLayer == target.range.baseArrayLayer) {
                    duplicate = true;
                    break;
                }
            }
            if (duplicate) continue;
            att.colors[i] = {timg, target.view, target.range, target.format, UINT32_MAX};
            resolved.color_owners[i] = target.owner;
            resolved.color_tokens[i] = target.target_token;
            limit_extent(att.extent, att.colors[i]);
            resolved.samples = timg->info.samples;
        }
        if (s.depth_set && (s.depth_test || s.stencil_test)) {
            BorrowedView dv;
            const auto &dbuf = s.depth_buffer;
            if (last_depth_att.ver == resources.target_version() && last_depth_att.aa == aa &&
                last_depth_att.slice_raw == dbuf.view_first_slice.raw &&
                same_surface_raw(last_depth_att.surface, dbuf.surface)) {
                dv = last_depth_att.view;
            } else {
                if (regs && dbuf.surface.aa != aa) {
                    auto layout = dbuf.surface;
                    layout.aa = aa;
                    dv = resources.depth_fast(layout, dbuf.view_first_slice, flush_cb, this);
                } else {
                    dv = resources.depth_fast(dbuf.surface, dbuf.view_first_slice, flush_cb, this);
                }
                last_depth_att = {resources.target_version(), aa, 0, dbuf.view_first_slice.raw, dbuf.surface, dv};
            }
            att.depth = {dv.image(), dv.view, dv.range, dv.format, UINT32_MAX};
            resolved.depth_owner = dv.owner;
            resolved.depth_token = dv.target_token;
            resolved.samples = att.depth.image->info.samples;
            limit_extent(att.extent, att.depth);
        }
    }

    struct IndexSource {
        GeometryKey key;
        bool provoking_last, rotate_last, restart;
    };
    IndexSource index_source(const State &s, uint32_t mode, uint32_t count, uint32_t type, uint32_t address,
                             uint32_t offset, bool immediate) const {
        const auto *regs = s.shader_regs;
        const bool last = regs && regs->provoking_last;
        // Fans and quads choose their provoking vertex while expanding to triangles.
        const bool provoking_last = last && device.provoking_last && mode != 5 && mode != 0x13 && mode != 0x14;
        const bool rotate_last = last && !provoking_last && (!regs->rectangle || regs->vs[16]);
        const bool rectangle = regs && regs->rectangle, points = regs && regs->points;
        const bool guest_indices = address && !rectangle;
        const bool restart = (guest_indices || immediate) && s.primitive_restart_enable;
        return {{guest_indices ? address : 0, guest_indices ? count * ((type & 1) ? 4u : 2u) : 0, count, mode, type,
                 offset,
                 uint32_t(rectangle) | (uint32_t(points) << 1) | (uint32_t(rotate_last) << 2) |
                     (uint32_t(restart) << 3) | (uint32_t(provoking_last) << 4),
                 restart ? s.primitive_restart : 0},
                provoking_last,
                rotate_last,
                restart};
    }
    DrawIndices bind_indices(const State &s, const IndexSource &source, uint32_t address,
                             std::span<const uint8_t> immediate) {
        const auto &[key, provoking_last, rotate_last, restart] = source;
        auto assemble = [&](std::span<const uint8_t> snapshot = {}) -> const ConvertedIndices & {
            return indices_for(converted, index_scratch, s.shader_regs, key.mode, key.count, key.type, address,
                               immediate, key.offset, rotate_last, restart ? std::optional(key.restart) : std::nullopt,
                               provoking_last, snapshot);
        };
        if (immediate.empty()) {
            ++counts.index_lookups;
            const auto &binding = resources.index_data(key, assemble);
            retain_batch_owner(binding.owner);
            return {binding.slice, binding.primitive, binding.count, binding.max_vertex};
        }
        // Packet contents have no guest address to key or invalidate a cached binding.
        const auto &indices = assemble();
        if (indices.data.empty()) return {};
        return {r.upload_data(std::as_bytes(std::span(indices.data)), 4), indices.primitive,
                uint32_t(indices.data.size()), indices.max_vertex};
    }
    static constexpr uint32_t max_index_count = UINT32_MAX / 24;
    static constexpr size_t max_pending_draws = 1024;
    // Tells the resources what a draw writes. Queue the surfaces too unless the last draw already did.
    void note_writes(const State &s, const Program &prog, bool depth_writes, bool queue) {
        for (const auto &output : prog.ps.reflection.outputs) {
            if (output.index || !resolved.att.colors[output.location].image) continue;
            const auto &buffer = s.color_buffers[output.guest_cb_slot];
            resources.written_fast(resolved.color_tokens[output.location], buffer.surface,
                                   buffer.view_mip.raw ? uint32_t(buffer.view_mip) : 0u,
                                   buffer.view_first_slice.raw ? uint32_t(buffer.view_first_slice) : 0u, false);
            if (queue) note_pending_write(buffer.surface);
        }
        if (depth_writes) {
            const auto &buffer = s.depth_buffer;
            resources.written_fast(resolved.depth_token, buffer.surface, 0u,
                                   buffer.view_first_slice.raw ? uint32_t(buffer.view_first_slice) : 0u, true);
            if (queue) note_pending_write(buffer.surface);
        }
    }
    // Start GPU work while the command processor is still recording the rest of
    // a long submission. Don't force a wait on a pipeline that's still compiling.
    void submit_recorded() {
        constexpr unsigned draws_per_submission = 128;
        if (++recorded_draws < draws_per_submission || !std::ranges::all_of(batch_futures, &QueuedPipeline::ready))
            return;
        flush();
        r.finish(false);
        recorded_draws = 0;
    }
    // Whether the open batch and what the last draw looked up still stand.
    bool last_draw_stands() const {
        const auto &last = previous;
        return last.batch == resources.current_batch() && last.retain == batch_retain_epoch &&
               last.graphics == r.graphics_state_epoch() && last.targets == resources.target_version() &&
               last.samples == resources.sample_version() && last.stream == resources.stream_out_epoch();
    }
    // Puts the pixel textures that changed since the last draw into new_textures. False unless each can replace the
    // last one of its use with nothing but another image: the same view class, format and sampler, no render target,
    // and a slot that it already has.
    bool find_new_textures(const State &s, const Program &prog, const PipelineSlot &slot) {
        new_textures.clear();
        const auto &last = previous.stages[1];
        if (slot.texture_binding == abi::TextureBinding::Records || prog.ps_reads_records || !same_views(s, prog, 1))
            return false;
        constexpr uint8_t plain = kUseReusable | kUseKeepsBinding | kUsePlainSampler;
        const auto &uses = prog.ps.reflection.textures;
        for (uint32_t i = 0; i < uses.size(); ++i) {
            const auto &use = uses[i];
            const uint64_t gen = s.texture_slot_gen[1][use.texture_unit];
            if (gen && gen <= last.textures) continue;
            const auto &source = s.pixel_textures[use.texture_unit];
            if (last.uses[i] != plain || !s.pixel_texture_set[use.texture_unit] || source.surface.dim.raw != kDim1Raw ||
                samples_pending(source.surface))
                return false;
            std::optional<Texture> levels;
            const auto view = resources.sample_fast(visible_levels(source, use, s.pixel_samplers, levels), false,
                                                    !use.native_texels && previous.scale != 1);
            // The lookup can have uploaded the texture, which may submit the last draw.
            if (!last_draw_stands() || !view.reusable || view.target_token) return false;
            const auto &old = pending_textures[pending.back().tex_first + vs_tex_records.size() + i];
            if (view.format != old.view.format || (view.range.levelCount > 1) != (old.view.range.levelCount > 1))
                return false;
            uint32_t image_slot = old.image_slot;
            if (slot.texture_binding == abi::TextureBinding::PackedSlots) {
                image_slot = r.use_slot(abi::kBindlessImageBinding, view.slots->for_layout(old.layout));
                if (image_slot == Bindings::kInvalidSlot) return false;
            }
            new_textures.push_back({i, image_slot, retain_batch_image(*view.owner), view});
        }
        return true;
    }
    // Gives the packet, a copy of the last one, its own texture range with the new textures in it.
    void bind_new_textures(Packet &pkt, const Program &prog, const PipelineSlot &slot) {
        if (new_textures.empty()) return;
        const uint32_t from = std::exchange(pkt.tex_first, uint32_t(pending_textures.size()));
        for (uint32_t i = 0; i < pkt.tex_count; ++i) pending_textures.push_back(pending_textures[from + i]);
        for (const auto &[use, image_slot, batch_idx, view] : new_textures) {
            auto &binding = pending_textures[pkt.tex_first + vs_tex_records.size() + use];
            binding.view.image = view.image();
            binding.view.view = view.view;
            binding.view.range = view.range;
            binding.view.batch_idx = batch_idx;
            binding.image_slot = image_slot;
            if (slot.texture_binding != abi::TextureBinding::PackedSlots) continue;
            // The shader reads nothing else of the record.
            const uint32_t index = prog.ps.reflection.textures[use].record_index, shift = 16 * (index % 2);
            ps_tex_records[index].image_slot = image_slot;
            auto &word = previous.pushed_textures[index / 2];
            word = (word & ~(0xffffu << shift)) | image_slot << shift;
        }
        if (slot.texture_binding == abi::TextureBinding::PackedSlots)
            push_textures(pkt.push.base, previous.pushed_textures);
    }
    void bind_fetches(const State &s, const Program &prog, const FetchInputs::Layout *layout, uint32_t max_vertex,
                      abi::PushConstants &push, uint32_t instances) {
        fetch_records(r, resources, fetch_inputs, layout, s, prog.vs.reflection, max_vertex, push, instances,
                      fetch_rec_cache, stage_dedup_epoch + resources.stream_out_epoch(),
                      [&](const GeometryKey &key, auto bytes) {
                          bool resident;
                          auto slice = resources.geometry_data(key, bytes, &resident);
                          const TextureSpan span{key.address, key.size};
                          if (resident && std::ranges::none_of(pending_stream_reads, [&](auto read) {
                                  return read.addr == span.addr && read.size == span.size;
                              }))
                              pending_stream_reads.emplace_back(span);
                          return slice;
                      });
    }
    // Queue the last packet again if its bindings can be brought up to date.
    // Otherwise draw() compares the state in detail.
    bool repeat_draw(const State &s, uint32_t mode, uint32_t count, uint32_t type, uint32_t address, uint32_t offset,
                     uint32_t instances) {
        const auto &last = previous;
        const auto *regs = s.shader_regs;
        if (last.source != &s || !last.repeatable || last.regs != regs || open_queries || pending.empty() ||
            pending.size() >= max_pending_draws)
            return false;
        if (last.program_gen != s.program_gen || last.targets_gen != s.targets_gen ||
            last.draw_state_gen != s.draw_state_gen || !s.vbs_gen)
            return false;
        if (last.stages[0].textures != s.textures_gen[0] || last.stages[0].samplers != s.samplers_gen[0] ||
            !s.textures_gen[1] || last.stages[1].samplers != s.samplers_gen[1])
            return false;
        if (!last_draw_stands() || resources.has_stream_outputs() || last.shader_inval != shader_inval_epoch ||
            last.dedup != stage_dedup_epoch || last.fetch_layout != fetch_inputs.fast_prog_epoch ||
            last.index_upload != r.upload_epoch() || last.index_evict != resources.geometry_evict_version())
            return false;
        if (last.masked != mask_colors || last.wire != wireframe() || last.scale != render_scale() ||
            last.aniso != anisotropy() || last.border_headroom != resources.has_custom_border_headroom())
            return false;
        if (last.instances != instances) return false;
        auto key = last.index_key;
        const bool resized = count != key.count;
        if (resized) {
            // Automatic indices have no guest byte range that depends on count.
            if (address || count > max_index_count || (regs && regs->rectangle)) return false;
            key.count = count;
        }
        const auto source = index_source(s, mode, count, type, address, offset, false);
        if (source.key != key) return false;
        if (regs && (regs->geometry || regs->stream_out || last.start_instance != regs->start_instance ||
                     last.stages[0].bools != regs->vs_bools || last.stages[1].bools != regs->ps_bools ||
                     !std::ranges::equal(last.stages[0].step_rates, regs->step_rates)))
            return false;
        const bool rebound = last.vbs_gen != s.vbs_gen;
        if (rebound && regs && last.layout && !last.layout->matches(*regs)) return false;
        const auto &prog = *last.program;
        const auto &slot = *last.pipeline;
        const bool same_textures = last.stages[1].textures == s.textures_gen[1];
        if (!same_textures && !find_new_textures(s, prog, slot)) return false;
        if (!move_alu(s, slot, 0, prog.vs.reflection.caps) || !move_alu(s, slot, 1, prog.ps.reflection.caps))
            return false;
        const int32_t base = regs ? std::bit_cast<int32_t>(regs->base_vertex) : 0;
        const bool refresh_fetches = rebound || resized || base != last.base_vertex;
        if (refresh_fetches) {
            auto index = last.index;
            if (resized) {
                index = bind_indices(s, source, 0, {});
                if (!index.count || index.primitive != last.index.primitive || !last_draw_stands() ||
                    last.index_upload != r.upload_epoch())
                    return false;
            }
            abi::PushConstants push{};
            push.base_vertex = base;
            push.start_instance = last.start_instance;
            bind_fetches(s, prog, last.layout, index.max_vertex, push, instances);
            if (!last_draw_stands() || last.index_upload != r.upload_epoch()) return false;
            // This batch holds the index buffer even if fetching vertices evicted
            // its page watch. Only a later draw needs to look up the indices again.
            if (last.index_evict != resources.geometry_evict_version())
                previous.has_index = previous.repeatable = false;
            if (resized) {
                previous.index_key = source.key;
                previous.index = index;
                previous.max_vertex = index.max_vertex;
            }
            previous.vbs_gen = s.vbs_gen;
            previous.base_vertex = base;
            previous.fetch_records = push.fetch_records;
            previous.fetch_count = push.fetch_record_count;
        }
        auto &pkt = pending.emplace_back(pending.back());
        if (resized) {
            pkt.indices = last.index.slice;
            pkt.count = last.index.count;
        }
        if (refresh_fetches) {
            pkt.push.base.base_vertex = base;
            pkt.push.base.fetch_records = last.fetch_records;
            pkt.push.base.fetch_record_count = last.fetch_count;
        }
        if (!same_textures) {
            bind_new_textures(pkt, prog, slot);
            previous.stages[1].textures = s.textures_gen[1];
        }
        pkt.query = UINT16_MAX;
        if (slot.push_registers) {
            pkt.push.vs_alu_constants = last.stages[0].alu;
            pkt.push.ps_alu_constants = last.stages[1].alu;
        }
        note_writes(s, prog, last.depth_writes, false);
        ++counts.repeated;
        submit_recorded();
        return true;
    }

    void draw(const State &s, uint32_t mode, uint32_t count, uint32_t type, uint32_t address, uint32_t offset,
              uint32_t instances, const Recorder::ImmutableSlice &ring = {}, std::span<const uint8_t> immediate = {}) {
        if (!count || !instances || !s.vertex_shader) return;
        process_host_invalidations();
        if (immediate.empty() && !ring.owner && repeat_draw(s, mode, count, type, address, offset, instances)) return;
        if (open_queries) reserve_occlusion();
        auto regs = s.shader_regs;
        if (regs && (regs->geometry || regs->stream_out)) {
            previous.source = nullptr;
            if (address && (count > UINT32_MAX / 4 || !mapped_memory(address, count * ((type & 1) ? 4 : 2))))
                throw std::invalid_argument("GX2 compute index range");
            if (address) resources.materialize_stream_input({address, count * ((type & 1) ? 4u : 2u)});
            if (regs->geometry && regs->ring_stage == RingStage::None)
                return draw_geometry(s, mode, count, type, address, offset, instances, immediate);
            if (regs->stream_out) {
                const bool restart = (address || !immediate.empty()) && s.primitive_restart_enable;
                const uint32_t arity = latte::stream_arity(mode);
                if (arity) {
                    const auto &raw =
                        indices_for(converted, index_scratch, nullptr, 1, count, type, address, immediate, 0, false);
                    latte::stream_vertices(raw.data, mode, restart, s.primitive_restart, offset, capture_indices);
                } else {
                    indices_for(converted, index_scratch, regs, mode, count, type, address, immediate, offset, false,
                                restart ? std::optional(s.primitive_restart) : std::nullopt);
                }
                // The console writes rect list vertices without advancing the filled sizes.
                auto &stream = *regs->stream_out;
                const auto written = std::to_array(stream.written);
                capture_vertices(s, arity ? capture_indices : converted.data, arity ? arity : 3, instances, 0, ring);
                if (mode == 0x11) std::ranges::copy(written, stream.written);
                if (!stream.rasterize) return;
            }
        }
        if (!s.pixel_shader) return;
        const auto batch = resources.current_batch();
        const bool tracked = batch && s.program_gen && (!regs || (!regs->geometry && !regs->stream_out));
        const bool continuous =
            std::exchange(previous.source, nullptr) == &s && tracked && previous.batch == batch &&
            previous.shader_inval == shader_inval_epoch && previous.retain == batch_retain_epoch && !pending.empty() &&
            previous.graphics == r.graphics_state_epoch() && previous.stream == resources.stream_out_epoch() &&
            previous.targets == resources.target_version() && previous.samples == resources.sample_version();
        const bool dual = (s.blend_enable_mask & 1u) && uses_second_source(s.blend[0]);
        const bool same_program = continuous && previous.program && previous.program_gen == s.program_gen &&
                                  s.targets_gen && s.textures_gen[0] && s.textures_gen[1] &&
                                  previous.targets_gen == s.targets_gen && previous.dual == dual &&
                                  same_views(s, *previous.program, 0) && same_views(s, *previous.program, 1);
        auto &prog = same_program ? *previous.program : program(s);
        if (same_program) prog.last_used = ++program_epoch;
        const bool color_write = s.color_write && !mask_colors;
        if (!prog.vs.error.empty() || !prog.ps.error.empty())
            throw std::invalid_argument(prog.vs.error + prog.ps.error);
        if (count > max_index_count) throw std::invalid_argument("GX2 index count");
        const auto indices = index_source(s, mode, count, type, address, offset, !immediate.empty());
        const auto &index_key = indices.key;
        // A batch checks the guest's indices once, and the open one already holds the owner of the last binding.
        const bool same_index = continuous && immediate.empty() && previous.has_index &&
                                previous.index_key == index_key && previous.index_upload == r.upload_epoch() &&
                                previous.index_evict == resources.geometry_evict_version();
        auto index = same_index ? previous.index : bind_indices(s, indices, address, immediate);
        const auto index_batch = batch_retain_epoch;
        auto index_epoch = r.upload_epoch();
        auto index_evict = resources.geometry_evict_version();
        if (!index.count) return;
        const float scale = render_scale();
        const bool wire = wireframe();
        const uint32_t aniso = anisotropy();
        const uint64_t att_ver = resources.target_version();
        const bool reuse_targets = continuous && previous.program == &prog && s.targets_gen &&
                                   previous.targets_gen == s.targets_gen && previous.masked == mask_colors &&
                                   previous.wire == wire && previous.scale == scale && previous.targets == att_ver &&
                                   previous.retain == batch_retain_epoch &&
                                   previous.graphics == r.graphics_state_epoch() &&
                                   bool(resolved.att.depth.image) == (s.depth_set && (s.depth_test || s.stencil_test));
        if (!reuse_targets) resolve_targets(s, prog, color_write);
        auto &att = resolved.att;
        if (att.extent.width == UINT32_MAX) return;
        const bool reuse_draw = reuse_targets && s.draw_state_gen && previous.draw_state_gen == s.draw_state_gen &&
                                previous.mode == mode && prepared.dynamic.primitive == index.primitive;
        auto &state = prepared.pipeline;
        auto &dyn = prepared.dynamic;
        abi::StageData vs{}, ps{};
        ps.viewport[0] = ps.viewport[1] = 1;
        ps.alpha[0] = s.alpha_test ? s.alpha_func : 7;
        ps.alpha[1] = s.alpha_ref;
        if (!reuse_draw) {
            prepared = {};
            state.provoking_last = indices.provoking_last;
            state.primitive = topology_class(index.primitive);
            state.remap_z = regs && !regs->zero_to_one;
            state.clamp_z = regs && regs->depth_unclipped;
            state.logic = s.logic_op;
            state.wireframe = wire;
            state.sample_shading = prog.ps.reflection.caps.uses_sample_shading;
            const bool writes_color0 = prog.ps.reflection.caps.uses_alpha_test;
            if (writes_color0 && s.alpha_test && (s.alpha_func & 7u) != 7u) state.alpha_test = abi::kAlphaTestEnable;
            state.color_count = dyn.color_count = att.color_count;
            state.samples = resolved.samples;
            if (att.depth.image) {
                state.depth = att.depth.image->format;
                if (att.depth.image->info.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) state.stencil = state.depth;
            }
            bool any_color_write = false;
            for (const auto &output : prog.ps.reflection.outputs) {
                unsigned i = output.location, slot = output.guest_cb_slot;
                if (output.index || !att.colors[i].image) continue;
                const auto &b = s.blend[slot];
                auto &c = state.colors[i];
                c.format = att.colors[i].format;
                c.mask = color_write ? s.channel_masks[slot] : 0;
                if (c.mask) any_color_write = true;
                dyn.color_write_mask[i] = c.mask & 0xFu;
                if (s.blend_enable_mask & (1u << slot)) {
                    c.blend_enable = device.optimal_features(c.format) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
                    if (slot && c.blend_enable && uses_second_source(b))
                        throw std::invalid_argument("GX2 dual-source blending outside CB0");
                    if (c.blend_enable) {
                        const std::array<uint32_t, 6> blend{b.color_src,
                                                            b.color_dst,
                                                            b.color_op,
                                                            b.separate_alpha ? b.alpha_src : b.color_src,
                                                            b.separate_alpha ? b.alpha_dst : b.color_dst,
                                                            b.separate_alpha ? b.alpha_op : b.color_op};
                        const auto equation = make_blend_equation(blend);
                        c.blend_enable = !blend_is_noop(equation, c.format, c.mask);
                        if (c.blend_enable) {
                            c.blend = blend;
                            dyn.color_blend_enable[i] = VK_TRUE;
                            dyn.color_blend_equation[i] = equation;
                        }
                    }
                }
            }
            // The logic op only acts on written color; without one the key must not ask for it.
            if (!any_color_write) state.logic = 0xcc;
            if (state.logic != 0xcc && (state.logic >> 4) != (state.logic & 15u))
                throw std::invalid_argument("unsupported GX2 logic operation");
            if (state.logic != 0xcc && !device.enabled.logicOp)
                throw std::invalid_argument("unsupported GX2 logic operation or sample shading");
            dyn.logic_op_enable = state.logic != 0xcc;
            dyn.logic_op = make_logic_op(state.logic);
            dyn.depth_clamp = state.clamp_z && device.enabled.depthClamp;
            dyn.depth_clip_neg1_to_1 = state.remap_z;
            dyn.provoking_last = state.provoking_last;
            // PA_SC_AA_MASK has one byte per pixel in a 2x2 group. Vulkan has one mask per draw.
            if (regs && (state.samples == VK_SAMPLE_COUNT_2_BIT || state.samples == VK_SAMPLE_COUNT_4_BIT)) {
                const uint32_t active = (1u << state.samples) - 1;
                const uint32_t mask = regs->sample_mask & active;
                if ((regs->sample_mask & (active * 0x01010101u)) == mask * 0x01010101u)
                    state.sample_mask = mask | ~active;
            }
            // DB_ALPHA_TO_MASK dithers by its offsets at one sample. With more, Vulkan's coverage
            // pattern stands in for the guest's.
            if (writes_color0 && (s.alpha_to_mask & 1)) {
                if (state.samples == VK_SAMPLE_COUNT_1_BIT)
                    state.alpha_test |= abi::kAlphaToMaskDiscard | (s.alpha_to_mask & abi::kAlphaToMaskOffsets);
                else
                    state.alpha_to_coverage = std::ranges::any_of(prog.ps.reflection.outputs, [](const auto &o) {
                        return o.location == 0 && o.index == 0 && o.numeric == abi::NumericClass::Float;
                    });
            }
            dyn.alpha_to_coverage = state.alpha_to_coverage;
            state = canonicalize_pipeline_state(device, state);
            if (!draw_state(device, s, att.extent, state.depth, dyn, vs)) return;
            if (!state.stencil) dyn.stencil_test = false;
            dyn.primitive = index.primitive;
            if (state.dynamic_sample_mask(device)) {
                dyn.mask_samples = state.samples;
                dyn.sample_mask = state.sample_mask;
                state.sample_mask = ~0u;
            }
            std::copy_n(vs.viewport, 4, prepared.viewport);
            std::copy_n(vs.alpha, 4, prepared.alpha);
            prepared.depth_writes = att.depth.image && depth_stencil_writes(dyn);
        } else {
            std::copy_n(prepared.viewport, 4, vs.viewport);
            std::copy_n(prepared.alpha, 4, vs.alpha);
        }
        const bool depth_writes = prepared.depth_writes;
        const bool hw_border_headroom = resources.has_custom_border_headroom();
        const bool same_sampling =
            reuse_targets && previous.aniso == aniso && previous.border_headroom == hw_border_headroom;
        const auto same_stage = [&](unsigned st) {
            return same_sampling && s.textures_gen[st] && s.samplers_gen[st] &&
                   previous.stages[st].textures == s.textures_gen[st] &&
                   previous.stages[st].samplers == s.samplers_gen[st];
        };
        // Another texture or sampler keeps the pipeline unless the shader has to read it in another way.
        const auto old_ps_textures = state.ps_textures;
        const bool old_vs_soft_border = state.vs_soft_border;
        if (!reuse_draw || !same_stage(0) || !same_stage(1)) {
            const uint32_t border_min = device.sampler_mirror_clamp ? 4u : 3u;
            auto stage_needs_soft_border = [&](bool vertex, const std::vector<abi::TextureUseDesc> &uses) {
                if (!regs || uses.empty()) return false;
                // No sampler of the stage names a border and no use compares depth in software.
                if (regs->sampler_masks_valid && !regs->sampler_border_mask[vertex ? 0 : 1] &&
                    !(vertex ? prog.vs_has_comparison : prog.ps_has_comparison))
                    return false;
                const auto *samplers = vertex ? s.vertex_samplers : s.pixel_samplers;
                const auto *borders = vertex ? regs->vs_borders : regs->ps_borders;
                for (const auto &use : uses) {
                    if (use.samplerless()) continue;
                    const bool bound = (vertex ? s.vertex_texture_set : s.pixel_texture_set)[use.texture_unit];
                    std::optional<Texture> view;
                    const auto &tex =
                        sampling_view((vertex ? s.vertex_textures : s.pixel_textures)[use.texture_unit], use, view);
                    if (bound && software_compare(tex, use)) return true;
                    const auto sampler =
                        sampler_words(samplers[use.sampler_unit], bound && tex.surface.dim == 0, use.texel_axes);
                    const auto *words = sampler.data();
                    const uint32_t w0 = words[0];
                    const uint32_t x = w0 & 7u, y = (w0 >> 3) & 7u;
                    if (x < border_min && y < border_min) continue;
                    if (use.comparison || use.view_class.dim != abi::ViewDim::D2 || use.view_class.msaa) continue;
                    const bool is_int = use.view_class.numeric != abi::NumericClass::Float;
                    if (!bound) continue;
                    if (tex.surface.dim > 1) continue;
                    if (hw_border_headroom && (Resources::shader_border_mode(x) || Resources::shader_border_mode(y)))
                        return true;
                    // Packed formats may have a native view; assume the RGBA8 one here.
                    const bool exact = border_exact(tex.surface.format, VK_FORMAT_R8G8B8A8_UNORM);
                    // A component map can leave no hardware border that matches.
                    if (hw_border_headroom && tex.component_map.raw == kDefaultMapRaw && exact) continue;
                    const uint32_t view_swizzle = component_swizzle(tex.surface.format, tex.component_map);
                    const uint32_t *border_words = borders ? (borders + use.sampler_unit * 4) : nullptr;
                    const auto border = lane_border(tex.surface.format, view_swizzle, w0 >> 22 & 3, border_words);
                    if (resources.resolve_sampler(words, !is_int, false, is_int, true, view_swizzle, border, exact)
                            .soft_border)
                        return true;
                }
                return false;
            };
            state.ps_textures = PsTextureMode::Normal;
            state.vs_soft_border = stage_needs_soft_border(true, prog.vs.reflection.textures);
            const auto &ps_uses = prog.ps.reflection.textures;
            if ((!regs || !regs->sampler_masks_valid || regs->sampler_minor_mask[1]) &&
                std::ranges::any_of(ps_uses, [&](const auto &use) {
                    return use.implicit_lod_2d && s.pixel_texture_set[use.texture_unit] &&
                           (s.pixel_samplers[use.sampler_unit][0] & (1u << 31));
                }))
                state.ps_textures = PsTextureMode::MinorAxis;
            else if (stage_needs_soft_border(false, ps_uses)) state.ps_textures = PsTextureMode::SoftBorder;
        }
        const auto *layout = prog.vs.reflection.attribute_semantics.empty()
                                 ? nullptr
                                 : fetch_inputs.decode(s, shader_bytes, shader_bytes.key(resources.current_batch()));
        const auto request = [&](PipelineSet &set, const PipelineState &state, PipelineSlot &slot, PipelineUse use,
                                 const std::shared_ptr<HeldJobs> &held = {}) {
            if (!slot.future.valid()) {
                slot.future = request_pipeline(prog, set, state, slot, use, held);
                if (!slot.future.valid()) return;
                ++counts.pipelines;
                counts.cached += slot.from_archive;
                if (!pending_prewarm.empty()) prewarm_next();
            }
            // A draw can retain an in-flight prewarm even after the archive drops a failed build.
            if (slot.from_archive && is_ready(slot.future)) {
                slot.from_archive = false;
                try {
                    slot.future.get();
                } catch (...) {
                    slot.future = request_pipeline(prog, set, state, slot, use, held);
                }
            }
        };
        const auto ready = [](const PipelineSlot &slot) {
            return slot.settled || (slot.future.valid() && is_ready(slot.future));
        };
        // Only a lookup in the same set can evict a slot, so look up each set at most once per draw.
        const auto lookup = [&](PipelineSet &set, const PipelineState &state) -> PipelineSlot & {
            ++counts.pipeline_lookups;
            return set.lookup(state, device.eds3_blend);
        };
        const bool same_layout = previous.program == &prog && previous.layout == layout && (!layout || layout->code) &&
                                 previous.fetch_layout == fetch_inputs.fast_prog_epoch;
        const bool same_pipeline = reuse_draw && same_layout && state.ps_textures == old_ps_textures &&
                                   state.vs_soft_border == old_vs_soft_border && previous.pipeline &&
                                   previous.pipeline->settled;
        auto *chosen = same_pipeline ? previous.pipeline : nullptr;
        Future exact;
        if (!chosen) {
            auto &set = pipelines_for(prog, layout);
            auto &own = lookup(set, state);
            chosen = &own;
            if (generic_first && !ready(own) && prepared_shaders->size()) {
                request(set, state, own, PipelineUse::Archived);
                if (!ready(own)) {
                    if (stopgap_prepared(prog, state)) {
                        // The stopgap does not depend on the vertex layout or on whether the draw tests alpha.
                        auto open = state;
                        if (prog.ps.reflection.caps.uses_alpha_test) open.alpha_test |= abi::kAlphaTestEnable;
                        if (&set != &prog.generic || open.alpha_test != state.alpha_test) {
                            // It goes first, so the fragment stage the two share is not left to the background.
                            auto &stopgap = lookup(prog.stopgap, open);
                            request(prog.stopgap, open, stopgap, PipelineUse::Stopgap);
                            request(set, state, own, PipelineUse::Draw, stopgap.held);
                            if (!QueuedPipeline{stopgap.future, own.future}.failed()) {
                                exact = own.future;
                                chosen = &stopgap;
                                ++counts.stopgaps;
                            }
                        }
                    } else if (frame_timeline::enabled && !own.future.valid()) {
                        log_unprepared(prog);
                    }
                }
            }
            if (chosen == &own) request(set, state, own, PipelineUse::Draw);
        }
        auto &slot = *chosen;
        if (pending.size() >= max_pending_draws) flush();
        (void)r.commands();
        sync_cb_caches(r.graphics_state_epoch(), resources.current_batch());
        const uint64_t draw_batch_epoch = batch_retain_epoch;
        const uint64_t graphics_epoch = r.graphics_state_epoch();
        const uint64_t sample_epoch = resources.sample_version();
        const uint64_t stream_epoch = resources.stream_out_epoch();
        const bool push_descriptors = slot.texture_binding == abi::TextureBinding::PushDescriptors;
        // The last draw's texture uses still stand, apart from bindings that changed since.
        auto uses_valid = [&](unsigned st) {
            return same_sampling && previous.depth_writes == depth_writes &&
                   (!st || previous.push_descriptors == push_descriptors) && previous.retain == batch_retain_epoch &&
                   previous.graphics == r.graphics_state_epoch() && previous.samples == resources.sample_version() &&
                   previous.stream == resources.stream_out_epoch() && previous.targets == resources.target_version();
        };
        auto can_reuse = [&](unsigned st) { return same_stage(st) && previous.stages[st].reusable && uses_valid(st); };
        // Keep the old contiguous packet range on a full hit. On a partial hit append the
        // reused stage so a pressure flush can carry the unfinished packet into the next batch.
        const bool share_range = can_reuse(0) && can_reuse(1) && !resources.has_stream_outputs();
        Recorder::TextureScope texture_scope(r, share_range);
        const uint32_t old_first =
            reuse_targets && previous.retain == batch_retain_epoch ? pending.back().tex_first : 0;
        std::array<bool, 2> kept_records{};
        auto textures = [&](unsigned st, const auto &uses, auto &records) {
            auto &cached = previous.stages[st];
            if (share_range) {
                kept_records[st] = true;
                return cached.soft;
            }
            const bool descriptors = st && push_descriptors;
            const uint32_t first = old_first + (st ? uint32_t(vs_tex_records.size()) : 0);
            const auto pin = [&](const abi::TextureRecord &record) {
                if (descriptors) return;
                r.reuse_slot(abi::kBindlessImageBinding, record.image_slot);
                if (record.sampler_slot != abi::kSamplerlessSlot)
                    r.reuse_slot(abi::kBindlessSamplerBinding, record.sampler_slot);
            };
            if (can_reuse(st)) {
                kept_records[st] = true;
                for (uint32_t i = 0; i < records.size(); ++i) {
                    pending_textures.push_back(pending_textures[first + i]);
                    pin(records[i]);
                }
            } else {
                records.resize(uses.size());
                cached.uses.resize(uses.size());
                const std::span<const abi::TextureUseDesc> all(uses);
                const std::span flags(cached.uses);
                bool valid = uses_valid(st);
                // Slots take their generations from the counter of their stage.
                const auto older = [](uint64_t slot, uint64_t stage) { return slot && slot <= stage; };
                const auto same_sampler = [&](size_t i) {
                    return older(s.sampler_slot_gen[st][uses[i].sampler_unit], cached.samplers);
                };
                const auto unchanged = [&](size_t i) {
                    const auto &use = uses[i];
                    return valid && (flags[i] & kUseKeepsBinding) &&
                           older(s.texture_slot_gen[st][use.texture_unit], cached.textures) &&
                           (use.samplerless() || same_sampler(i));
                };
                for (size_t i = 0; i < uses.size();) {
                    if (unchanged(i)) {
                        pending_textures.push_back(pending_textures[first + i]);
                        pin(records[uses[i].record_index]);
                        ++i;
                        continue;
                    }
                    size_t end = i + 1;
                    while (end < uses.size() && !unchanged(end)) ++end;
                    std::optional<KeptSampler> kept;
                    if (end == i + 1 && valid && (flags[i] & kUsePlainSampler) && same_sampler(i)) {
                        const auto &use = pending_textures[first + i];
                        kept = {use.sampler, records[uses[i].record_index].sampler_slot, use.view.format,
                                r.graphics_state_epoch(), use.view.range.levelCount > 1};
                    }
                    texture_records(s, st == 0, all.subspan(i, end - i), flags.subspan(i, end - i), att, records,
                                    pending_textures, descriptors, nullptr, depth_writes, true, kept);
                    // A lookup can submit the last draw or replace a texture that another use shares.
                    i = end;
                    valid = valid && i < uses.size() && uses_valid(st);
                }
                uint8_t any = 0, all_of = kUseReusable;
                for (const uint8_t found : flags) {
                    any |= found;
                    all_of &= found;
                }
                cached.feedback = any & kUseDepthFeedback;
                cached.reusable = all_of;
                cached.soft = any & kUseSoftBorder;
            }
            cached.textures = s.textures_gen[st];
            cached.samplers = s.samplers_gen[st];
            return cached.soft;
        };
        const bool vs_soft = textures(0, prog.vs.reflection.textures, vs_tex_records);
        const bool ps_soft = textures(1, prog.ps.reflection.textures, ps_tex_records);
        const bool depth_feedback = previous.stages[0].feedback || previous.stages[1].feedback;
        abi::GraphicsPushConstants graphics_push{};
        auto &push = graphics_push.base;
        push.base_vertex = regs ? std::bit_cast<int32_t>(regs->base_vertex) : 0;
        push.start_instance = regs ? regs->start_instance : 0;
        // Sampling or a partial StreamOut fetch may submit the previous command slot.
        (void)r.commands();
        sync_cb_caches(r.graphics_state_epoch(), resources.current_batch());
        if (continuous && same_layout && s.vbs_gen && previous.vbs_gen == s.vbs_gen &&
            previous.dedup == stage_dedup_epoch && previous.stream == resources.stream_out_epoch() &&
            previous.retain == batch_retain_epoch && previous.max_vertex == index.max_vertex &&
            previous.instances == instances && previous.base_vertex == push.base_vertex &&
            previous.start_instance == push.start_instance) {
            push.fetch_records = previous.fetch_records;
            push.fetch_record_count = previous.fetch_count;
        } else {
            bind_fetches(s, prog, layout, index.max_vertex, push, instances);
        }
        if (index_batch != batch_retain_epoch || index_epoch != r.upload_epoch()) {
            index = bind_indices(s, indices, address, immediate);
            index_epoch = r.upload_epoch();
            index_evict = resources.geometry_evict_version();
        }
        const bool same_feedback = att.depth_feedback == depth_feedback;
        att.depth_feedback = depth_feedback;
        att.depth_writes = depth_writes;
        if (!reuse_targets || !same_feedback) att.scale = scale != 1 && scales_attachments(att, scale) ? scale : 1;
        if (att.scale != 1) ps.viewport[0] = ps.viewport[1] = 1 / att.scale;
        const uint32_t tex_count = uint32_t(vs_tex_records.size() + ps_tex_records.size());
        const uint32_t tex_first = share_range ? old_first : uint32_t(pending_textures.size()) - tex_count;
        const bool same_att = reuse_targets && same_feedback && previous.retain == batch_retain_epoch &&
                              !(depth_writes && batch_attachments.back().depth_feedback);
        uint16_t att_idx;
        if (same_att) {
            att_idx = pending.back().attachment_idx;
        } else if (!batch_attachments.empty() && batch_retain_epoch == draw_batch_epoch &&
                   same_attachment_set(batch_attachments.back(), att)) {
            att_idx = uint16_t(batch_attachments.size() - 1);
        } else {
            for (unsigned i = 0; i < att.color_count; ++i)
                if (auto *owner = resolved.color_owners[i]) att.colors[i].batch_idx = retain_batch_image(*owner);
            if (resolved.depth_owner) att.depth.batch_idx = retain_batch_image(*resolved.depth_owner);
            att_idx = uint16_t(batch_attachments.size());
            batch_attachments.push_back(att);
        }
        batch_attachments[att_idx].depth_feedback |= att.depth_feedback;
        batch_attachments[att_idx].depth_writes |= depth_writes;
        uint16_t dyn_idx, back_dyn_idx = UINT16_MAX;
        if (reuse_draw && same_att) {
            dyn_idx = pending.back().dynamic_idx;
            back_dyn_idx = pending.back().back_dynamic_idx;
        } else {
            auto applied = dyn;
            if (att.scale != 1) scale_draw_state(device, applied, att.scale, att.extent);
            if (!applied.cull && topology_class(applied.primitive) == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST &&
                (s.polygon_offset_front != s.polygon_offset_back ||
                 (s.polygon_offset_front &&
                  (s.polygon_offset[0] != s.polygon_offset[2] || s.polygon_offset[1] != s.polygon_offset[3])))) {
                auto back = applied;
                back.cull = VK_CULL_MODE_FRONT_BIT;
                polygon_offset(device, s, state.depth, back, true);
                back.bias_slope *= att.scale;
                back_dyn_idx = uint16_t(batch_draw_states.size());
                batch_draw_states.push_back(back);
                applied.cull = VK_CULL_MODE_BACK_BIT;
            }
            if (batch_draw_states.empty() || !same_draw_state(batch_draw_states.back(), applied))
                batch_draw_states.push_back(applied);
            dyn_idx = uint16_t(batch_draw_states.size() - 1);
        }
        if (ring.owner) retain_batch_owner(ring.owner);
        AaConstants aa_constants;
        std::span<const uint32_t> adjusted;
        if (att.scale > 1 && regs && count == 3 && tex_count == 2)
            adjusted =
                scale_aa_filter(att, prog.ps.reflection, std::span(pending_textures).subspan(tex_first, tex_count),
                                regs->ps_constants, aa_constants);
        std::array<float, 4 * abi::kMaxClipDistances> planes;
        const uint32_t clips = prog.clip_distances ? clip_planes(regs, &planes) : 0;
        // Finds what the last draw staged, or stages again. The ALU constants may move alone if the shader finds
        // them through the push constants.
        const auto last_stage = [&](unsigned st, const abi::StageCapabilities &caps, abi::StageData &data,
                                    bool records) {
            auto &last = previous.stages[st];
            // Blocks and loops have no generation: the guest can write a block between two draws of a batch.
            if (!reuse_draw || !last.staged || caps.block_mask || caps.uses_flow_constants ||
                (records && !kept_records[st]) || previous.texture_binding != slot.texture_binding ||
                previous.retain != batch_retain_epoch || previous.graphics != r.graphics_state_epoch() ||
                previous.dedup != stage_dedup_epoch || batch != resources.current_batch() ||
                (st && previous.attachment_scale != att.scale))
                return false;
            if (regs && (last.bools != (st ? regs->ps_bools : regs->vs_bools) ||
                         (!st && !std::ranges::equal(last.step_rates, regs->step_rates))))
                return false;
            if (!move_alu(s, slot, st, caps)) return false;
            data.alu_constants = last.alu;
            return true;
        };
        const auto stage_data = [&](unsigned st, const abi::StageCapabilities &caps, abi::StageData &data,
                                    std::span<const abi::TextureRecord> records, bool soft, abi::InlineBlocks blocks,
                                    std::span<const float> clip_values) {
            auto &last = previous.stages[st];
            const auto constants = st ? adjusted : std::span<const uint32_t>{};
            const bool plain = constants.empty() && clip_values.empty();
            if (plain && last_stage(st, caps, data, !records.empty())) return last.data;
            ++counts.stage_lookups;
            last.data =
                stage(s, !st, caps, data, records, soft, st ? 0 : ring.slice.address, blocks, constants, clip_values);
            last.staged = plain;
            last.alu = data.alu_constants;
            last.alu_gen = alu_generation(s, st);
            if (regs) {
                last.bools = data.bool_mask;
                std::ranges::copy(regs->step_rates, last.step_rates.begin());
            }
            return last.data;
        };
        push.vertex_stage = stage_data(0, prog.vs.reflection.caps, vs, vs_tex_records, vs_soft, slot.vs_inline,
                                       std::span(planes).first(4 * clips));
        std::span<const abi::TextureRecord> ps_textures = ps_tex_records;
        if (slot.texture_binding != abi::TextureBinding::Records) {
            if (slot.texture_binding == abi::TextureBinding::PackedSlots) {
                if (!kept_records[1] || previous.texture_binding != abi::TextureBinding::PackedSlots)
                    previous.pushed_textures = pack_textures(ps_textures);
                push_textures(push, previous.pushed_textures);
            }
            if (!prog.ps_reads_records) ps_textures = {};
        }
        push.fragment_stage = stage_data(1, prog.ps.reflection.caps, ps, ps_textures, ps_soft, slot.ps_inline, {});
        if (slot.push_registers) {
            graphics_push.vs_alu_constants = vs.alu_constants;
            graphics_push.ps_alu_constants = ps.alu_constants;
        }
        VkPipeline ready_pipe = VK_NULL_HANDLE;
        uint32_t deferred_idx = UINT32_MAX;
        const auto defer = [&] {
            deferred_idx = uint32_t(batch_futures.size());
            batch_futures.push_back({slot.future, exact});
        };
        if (slot.settled && slot.ready) {
            ready_pipe = slot.ready->handle;
            // The open batch already holds the last draw's pipeline.
            if (!same_pipeline || previous.retain != batch_retain_epoch) retain_batch_pipeline(slot.ready);
        } else {
            const auto use_choice = [&] {
                auto choice = slot.future.get();
                auto ready = choice->get();
                if (!choice->is_settled()) return defer();
                slot.ready = std::move(ready);
                slot.settled = true;
                ready_pipe = slot.ready->handle;
                retain_batch_pipeline(slot.ready);
            };
            const QueuedPipeline queued{slot.future, exact};
            if (sync) {
                if (!queued.ready()) {
                    const auto start = profile ? SDL_GetTicksNS() : 0;
                    SchedUnlockGuard unlock;
                    guest_clock::CompileHold hold;
                    queued.wait();
                    if (start) counts.shader_wait_ns += SDL_GetTicksNS() - start;
                }
                // The slot must not keep the exact pipeline, which fits only one vertex layout.
                if (queued.failed()) defer();
                else use_choice();
            } else if (!queued.ready()) {
                ++counts.deferred;
                defer();
            } else {
                try {
                    use_choice();
                } catch (...) {
                    defer();
                } // issue() reports the failure.
            }
        }
        const bool skip_notes = same_att && (!depth_writes || previous.depth_writes);
        note_writes(s, prog, depth_writes, !skip_notes);
        // Publish only a complete draw. Rejected draws and submissions during collection
        // must not leave reusable pointers or indices into the old packet arrays.
        if (tracked && draw_batch_epoch == batch_retain_epoch && graphics_epoch == r.graphics_state_epoch() &&
            att_ver == resources.target_version() && sample_epoch == resources.sample_version() &&
            stream_epoch == resources.stream_out_epoch() && batch == resources.current_batch()) {
            previous.source = &s;
            // These were compared to reuse all of the last draw's state.
            if (!same_pipeline || !same_att || !share_range) {
                previous.program = &prog;
                previous.pipeline = exact.valid() ? nullptr : &slot;
                previous.batch = batch;
                previous.retain = batch_retain_epoch;
                previous.graphics = graphics_epoch;
                previous.targets = att_ver;
                previous.samples = sample_epoch;
                previous.stream = stream_epoch;
                previous.targets_gen = s.targets_gen;
                previous.draw_state_gen = s.draw_state_gen;
                previous.mode = mode;
                previous.masked = mask_colors;
                previous.wire = wire;
                previous.scale = scale;
                previous.aniso = aniso;
                previous.depth_writes = depth_writes;
                previous.push_descriptors = push_descriptors;
                previous.border_headroom = hw_border_headroom;
                previous.dual = dual;
                previous.layout = layout;
                previous.fetch_layout = fetch_inputs.fast_prog_epoch;
                previous.shader_inval = shader_inval_epoch;
                previous.texture_binding = slot.texture_binding;
                previous.attachment_scale = att.scale;
            }
            previous.vbs_gen = s.vbs_gen;
            previous.program_gen = s.program_gen;
            previous.regs = regs;
            previous.dedup = stage_dedup_epoch;
            previous.max_vertex = index.max_vertex;
            previous.instances = instances;
            previous.base_vertex = push.base_vertex;
            previous.start_instance = push.start_instance;
            previous.fetch_records = push.fetch_records;
            previous.fetch_count = push.fetch_record_count;
            if (!same_index) previous.index_key = index_key;
            previous.index = index;
            previous.index_upload = index_epoch;
            previous.index_evict = index_evict;
            previous.has_index = immediate.empty() && index_evict == resources.geometry_evict_version();
            // Uniform blocks, loop constants and clip planes have no generation that tells whether they changed.
            const auto keeps_stage = [&](unsigned st, const abi::StageCapabilities &caps) {
                const auto &last = previous.stages[st];
                return last.staged && last.reusable && s.textures_gen[st] && s.samplers_gen[st] && !caps.block_mask &&
                       !caps.uses_flow_constants && !caps.uses_ring_read;
            };
            previous.repeatable = ready_pipe && previous.pipeline && previous.has_index && !ring.owner &&
                                  s.targets_gen && s.draw_state_gen && s.vbs_gen && (!layout || layout->code) &&
                                  att.scale == 1 && back_dyn_idx == UINT16_MAX && !prog.clip_distances &&
                                  !(depth_writes && batch_attachments[att_idx].depth_feedback) &&
                                  keeps_stage(0, prog.vs.reflection.caps) && keeps_stage(1, prog.ps.reflection.caps);
        }
        auto &pkt = pending.emplace_back();
        pkt.ready = ready_pipe;
        pkt.push = graphics_push;
        pkt.indices = index.slice;
        pkt.deferred_idx = deferred_idx;
        pkt.tex_first = tex_first;
        pkt.tex_count = tex_count;
        if (slot.texture_binding == abi::TextureBinding::PushDescriptors)
            pkt.pushed_textures = uint8_t(ps_tex_records.size());
        pkt.count = index.count;
        pkt.instances = instances;
        pkt.attachment_idx = att_idx;
        pkt.dynamic_idx = dyn_idx;
        pkt.back_dynamic_idx = back_dyn_idx;
        if (open_queries) {
            if (batch_queries.empty() || batch_queries.back() != occlusion_scopes)
                batch_queries.push_back(occlusion_scopes);
            pkt.query = uint16_t(batch_queries.size() - 1);
            occlusion_drawn = true;
        }
        texture_scope.finish();
        submit_recorded();
    }
};

Raster::Raster(Device &device, Recorder &r, Resources &resources, uint64_t title)
    : impl(std::make_unique<Impl>(device, r, resources, title)) {}
Raster::~Raster() = default;
void Raster::flush() {
    NoReadbackScope gpu_only(gpu_readbacks());
    impl->flush();
}
void Raster::clear_color(const Surface &surface, uint32_t mip, uint32_t layer, const float rgba[4]) {
    NoReadbackScope gpu_only(gpu_readbacks());
    impl->clear_color(surface, mip, layer, rgba);
}
void Raster::clear_depth(const Surface &surface, uint32_t layer, float depth, uint32_t stencil, uint32_t mode) {
    NoReadbackScope gpu_only(gpu_readbacks());
    impl->clear_depth(surface, layer, depth, stencil, mode);
}
bool Raster::resolve_color(const Surface &from, const Surface &to, VkExtent2D size) {
    NoReadbackScope gpu_only(gpu_readbacks());
    return impl->resolve_color(from, to, size);
}
void Raster::maybe_save_caches() { impl->maybe_save_caches(); }
std::optional<uint64_t> Raster::sample_occlusion(bool begin) { return impl->sample_occlusion(begin); }
std::optional<OcclusionSample> Raster::queue_occlusion(bool begin) { return impl->queue_occlusion(begin); }
void Raster::reset_occlusion() { impl->reset_occlusion(); }
bool Raster::has_open_queries() const { return impl->open_queries != 0; }
Raster::Counts Raster::take_counts() { return std::exchange(impl->counts, {}); }
void Raster::draw(const State &s, uint32_t mode, uint32_t count, uint32_t type, uint32_t address, uint32_t offset,
                  uint32_t instances, bool mask_colors, std::span<const uint8_t> immediate) {
    NoReadbackScope gpu_only(gpu_readbacks());
    impl->mask_colors = mask_colors;
    // The console reads indices from the address rounded down to 2 bytes.
    try {
        if (!immediate.empty() &&
            (address || immediate.size() != ((uint64_t(count) * ((type & 1) ? 4 : 2) + 3) & ~3ull)))
            throw std::invalid_argument("GX2 immediate index range");
        impl->draw(s, mode, count, type, address & ~1u, offset, instances, {}, immediate);
    } catch (const std::invalid_argument &e) {
        if (latte::count_feature(e.what()) == 1) log_line("Vulkan unsupported draw: %s", e.what());
    }
}

namespace {
// A stored shader as draws would bind it, with the views its instructions ask for.
struct StoredStage {
    StageInput input;
    ShaderUse use;
    std::array<uint32_t, 16> dims;
    StoredStage(const Device &device, const StoredShader &shader, bool vertex)
        : use(predict_use(shader.code, device.enabled.imageCubeArray)) {
        input.code = std::make_shared<ShaderBlob>();
        input.code->bytes = shader.code;
        input.regs = shader.regs;
        const auto masks = input.code->usage(vertex, true);
        if (vertex) canonicalize_vs_regs(input.regs, RingStage::None, masks.param_mask);
        else canonicalize_ps_regs(input.regs);
        for (unsigned i = 0; i < 16; ++i)
            if (masks.tex_mask & (1u << i)) input.views[i] = use.views[i];
        dims = sampler_dims(input);
    }
    const uint8_t *code() const { return reinterpret_cast<const uint8_t *>(input.code->bytes.data()); }
    uint32_t size() const { return uint32_t(input.code->bytes.size()); }
    VsTranslateInput vertex() const {
        VsTranslateInput out{code(), size(), input.regs.data(), 52, dims.data(), input.views.data()};
        out.vertex_id = out.register_draw = true;
        return out;
    }
};

class Preparation {
    struct Item {
        uint32_t vs, ps;
        bool integer_target;
    };
    static constexpr uint32_t no_pixel = UINT32_MAX;
    enum class Outcome { Done, Stopped };
    Device &device;
    PipelineArchive archive;
    std::unique_ptr<PreparedShaders> set;
    std::vector<StoredStage> vertex, pixel;
    std::vector<Item> items;
    // Capture kernels for the archive: what it has or will get, those of the workers, and those being saved.
    std::set<StageDigest> kernel_digests;
    std::vector<std::vector<uint32_t>> kernels, unsaved_kernels;
    std::mutex lock;
    std::condition_variable changed, room;
    // Stages that an item has taken on, so that others leave them alone.
    std::set<StageDigest> taken;
    size_t compiling_words{};
    std::atomic<bool> stop{};
    PrepareResult result;

    Outcome too_large(const StageDigest &digest) {
        set->skip(digest, PreparedShaders::State::TooLarge);
        std::lock_guard guard(lock);
        ++result.too_large;
        return Outcome::Done;
    }
    template<class Build>
    Outcome make(const StageDigest &digest, const std::vector<uint32_t> &spirv, const Build &build) {
        if (spirv.size() > max_prepared_words) return too_large(digest);
        {
            // The budget is for what the driver compiles at a time.
            std::unique_lock guard(lock);
            room.wait(guard, [&] { return stop || compiling_words + spirv.size() <= max_prepared_words; });
            if (stop) return Outcome::Stopped;
            compiling_words += spirv.size();
        }
        std::vector<std::byte> driver;
        std::exception_ptr error;
        try {
            const auto cache = std::make_shared<PipelineCache>(device);
            build(cache);
            driver = cache->data();
        } catch (...) {
            error = std::current_exception();
        }
        {
            std::lock_guard guard(lock);
            compiling_words -= spirv.size();
        }
        room.notify_all();
        if (error) std::rethrow_exception(error);
        if (driver.size() <= sizeof(VkPipelineCacheHeaderVersionOne))
            throw std::runtime_error("the driver put nothing into its pipeline cache");
        if (driver.size() > max_prepared_driver) return too_large(digest);
        const bool added = set->add(digest, spirv, driver);
        std::lock_guard guard(lock);
        if (added) ++result.compiled;
        else result.full = true;
        return Outcome::Done;
    }
    // Compiles a stage with a cache of its own and adds it, unless that was done before. emit returns its SPIR-V. A
    // full set gets no new stages, but looking up those it has keeps them from counting as unused.
    template<class Emit, class Build>
    Outcome stage(const StageDigest &digest, const Emit &emit, const Build &build) {
        bool full;
        {
            std::lock_guard guard(lock);
            if (!taken.insert(digest).second) return Outcome::Done;
            full = result.full;
        }
        const auto known = set->state(digest);
        if (known == PreparedShaders::State::TooLarge) return too_large(digest);
        if (set->intact(digest)) return Outcome::Done;
        if (full) {
            if (known == PreparedShaders::State::Failed) set->skip(digest, known);
            return Outcome::Done;
        }
        try {
            return make(digest, emit(), build);
        } catch (...) {
            set->skip(digest, PreparedShaders::State::Failed);
            throw;
        }
    }
    Outcome capture(const Item &item) {
        CaptureProgram program(device, vertex[item.vs].vertex());
        if (!program.kernel.recipe.active_stream_mask) return Outcome::Done;
        auto &spirv = program.kernel.recipe.spirv;
        const auto digest = hash_spirv_words(spirv);
        const auto outcome = stage(
            digest, [&]() -> auto & { return spirv; },
            [&](const auto &cache) { CapturePipeline(device, spirv, cache->handle); });
        if (set->state(digest) != PreparedShaders::State::Ready) return outcome;
        std::lock_guard guard(lock);
        if (kernel_digests.size() < PipelineArchive::capture_limit && kernel_digests.insert(digest).second) {
            kernels.push_back(std::move(spirv));
            ++result.kernels;
        }
        return outcome;
    }
    // Builds the stopgap libraries of one pair.
    Outcome pair(const Item &item) {
        const auto &ps = pixel[item.ps];
        const bool emit_glsl = !use_direct_emitter();
        Program program;
        program.vs = translate_vs_glsl(vertex[item.vs].vertex(), emit_glsl);
        std::array<abi::NumericClass, 8> numeric{};
        if (item.integer_target) numeric[0] = abi::NumericClass::UInt;
        program.ps = translate_ps_glsl({ps.code(), ps.size(), ps.input.regs.data(), 41, program.vs.reflection.varyings,
                                        ps.dims.data(), ps.input.views.data(), numeric.data(), true, false, 0},
                                       emit_glsl);
        if (!program.vs.error.empty() || !program.ps.error.empty())
            throw std::invalid_argument(program.vs.error + program.ps.error);
        const auto compatibility = check_gpl_pair_compatibility(program.vs.reflection, program.ps.reflection,
                                                                device.independent_interpolation);
        if (!compatibility.gpl_linkable) throw std::invalid_argument(compatibility.diagnostic);
        PipelineState state{};
        state.color_count = program.ps.reflection.attachment_count();
        for (unsigned i = 0; i < state.color_count; ++i)
            state.colors[i].format = i == 0 && item.integer_target ? VK_FORMAT_R32_UINT : VK_FORMAT_R8G8B8A8_UNORM;
        state.sample_shading = program.ps.reflection.caps.uses_sample_shading;
        if (program.ps.reflection.caps.uses_alpha_test) state.alpha_test = abi::kAlphaTestEnable;
        const auto options = stage_options(device, program, program.stopgap, state);
        const auto prepare = [&](auto &translated, const abi::StageCompileOptions &opt) {
            const auto digest = make_stage_module_digest(translated, opt);
            const auto emit = [&]() -> auto & {
                compile_stage(translated, opt);
                if (!translated.error.empty()) throw std::invalid_argument(translated.error);
                return translated.spirv;
            };
            return stage(digest, emit, [&](const auto &cache) {
                translated.prepared = digest;
                PipelineFactory(device, [&](const StageDigest &) {
                    return cache;
                }).build(state, program.vs, program.ps, [&](auto build_vertex, auto build_fragment) {
                    if constexpr (std::is_same_v<decltype(translated), TranslatedVs &>) build_vertex();
                    else build_fragment();
                });
            });
        };
        const auto outcome = prepare(program.vs, options.vs);
        return outcome == Outcome::Done ? prepare(program.ps, options.ps) : outcome;
    }
    void work(const Item &item) {
        Outcome outcome = Outcome::Done;
        std::string error;
        try {
            outcome = item.ps == no_pixel ? capture(item) : pair(item);
        } catch (const std::exception &e) {
            error = e.what();
        }
        std::lock_guard guard(lock);
        if (outcome == Outcome::Stopped) return;
        if (!error.empty()) {
            ++result.failed;
            ++result.errors[error];
        }
        ++result.done;
    }
    bool save(bool complete) {
        try {
            {
                std::lock_guard guard(lock);
                std::ranges::move(kernels, std::back_inserter(unsaved_kernels));
                kernels.clear();
            }
            if (!unsaved_kernels.empty()) {
                // The title builds the kernels in its archive when it starts.
                auto saved = archive.load();
                for (const auto &spirv : unsaved_kernels)
                    if (saved.captures.size() < PipelineArchive::capture_limit &&
                        std::ranges::find(saved.captures, spirv) == saved.captures.end())
                        saved.captures.push_back(spirv);
                if (!archive.store(saved.recipes, saved.captures)) return false;
                unsaved_kernels.clear();
            }
            return set->save(complete);
        } catch (const std::exception &e) {
            log_line("Saving the prepared shaders failed: %s", e.what());
            return false;
        }
    }

public:
    Preparation(Device &device, uint64_t title, const ShaderFiles &files, PreparedLimits limits)
        : device(device), archive(device, title), set(archive.load_prepared(limits)) {
        set->open_for_writing();
        for (const auto &spirv : archive.load().captures) kernel_digests.insert(hash_spirv_words(spirv));
        for (const auto &shader : files.vertex) vertex.emplace_back(device, shader, true);
        for (const auto &shader : files.pixel) pixel.emplace_back(device, shader, false);
        // Kernels that capture streams, then pairs. Pixel shaders with an integer OR may draw to integer targets.
        for (uint32_t i = 0; i < vertex.size(); ++i)
            if (vertex[i].use.writes_stream) items.push_back({i, no_pixel, false});
        for (const auto &[v, p] : files.pairs) {
            items.push_back({v, p, false});
            if (pixel[p].use.integer_or) items.push_back({v, p, true});
        }
        result.total = items.size();
    }
    PrepareResult run(unsigned workers, const std::atomic<bool> &cancel, const ShaderProgress &progress,
                      const std::function<void(const PrepareResult &)> &leave) {
        using Clock = std::chrono::steady_clock;
        constexpr auto save_interval = std::chrono::seconds(30), grace = std::chrono::seconds(2);
        auto next_save = Clock::now() + save_interval;
        // The workers only compile. This thread reports, saves and notices cancel, also while they are in the driver.
        std::atomic<size_t> next{};
        unsigned running = 0;
        std::vector<std::jthread> pool;
        pool.reserve(workers);
        try {
            std::unique_lock guard(lock);
            while (pool.size() < workers) {
                try {
                    pool.emplace_back([&] {
                        host_cores::use_all();
                        for (size_t i; !stop && (i = next++) < items.size();) work(items[i]);
                        std::lock_guard guard(lock);
                        --running;
                        changed.notify_one();
                    });
                } catch (const std::system_error &) {
                    if (pool.empty()) throw;
                    break;
                }
                ++running;
            }
            auto deadline = Clock::time_point::max();
            bool cancelled = false;
            while (running) {
                changed.wait_for(guard, std::chrono::milliseconds(200));
                const auto now = Clock::now();
                if (cancel && !std::exchange(cancelled, true)) {
                    stop = true;
                    deadline = now + grace;
                }
                if (stop) room.notify_all();
                const bool late = running && now >= deadline;
                const uint64_t done = result.done;
                guard.unlock();
                if (progress) progress(done, result.total);
                bool saved = false;
                const bool saving = late || (!stop && now >= next_save);
                if (saving) {
                    saved = save(false);
                    next_save = Clock::now() + save_interval;
                }
                guard.lock();
                if (saving) result.saved = saved;
                if (late) {
                    leave(result);
                    deadline = Clock::time_point::max();
                }
            }
        } catch (...) {
            // The workers may wait for room.
            {
                std::lock_guard guard(lock);
                stop = true;
            }
            room.notify_all();
            throw;
        }
        result.complete = result.done == result.total;
        result.saved = save(result.complete);
        if (progress) progress(result.done, result.total);
        return result;
    }
};
}

PrepareResult prepare_shaders(Device &device, uint64_t title, const ShaderFiles &files, unsigned workers,
                              const std::atomic<bool> &cancel, const ShaderProgress &progress,
                              const std::function<void(const PrepareResult &)> &leave, PreparedLimits limits) {
    return Preparation(device, title, files, limits).run(workers, cancel, progress, leave);
}
}
