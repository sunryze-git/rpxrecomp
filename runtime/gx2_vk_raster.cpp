#include "gx2_vk_raster.h"
#include "gx2_vk_prewarm.h"
#include "gx2_fetch.h"
#include "latte_indices.h"
#include <bit>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <numeric>
#include <set>
#include <unordered_map>
#include <utility>

namespace gx2::vk {
namespace {
std::atomic<bool (*)()> g_sched_unlock_raw{nullptr};
std::atomic<void (*)(bool)> g_sched_relock_raw{nullptr};

struct SchedUnlockGuard {
    void (*relock)(bool) = nullptr;
    bool had_lock = false;
    SchedUnlockGuard() {
        auto unlock = g_sched_unlock_raw.load(std::memory_order_acquire);
        auto rel = g_sched_relock_raw.load(std::memory_order_acquire);
        if (unlock && rel) {
            had_lock = unlock();
            if (had_lock) relock = rel;
        }
    }
    ~SchedUnlockGuard() {
        if (had_lock && relock) relock(true);
    }
    SchedUnlockGuard(const SchedUnlockGuard &) = delete;
    SchedUnlockGuard &operator=(const SchedUnlockGuard &) = delete;
};

class Compiler {
    struct Pool {
        std::mutex lock;
        std::condition_variable ready;
        std::deque<std::function<void()>> queue;
        bool stopping{};
        std::vector<std::thread> workers;
        explicit Pool(unsigned count) {
            workers.reserve(count);
            for (unsigned i = 0; i < count; ++i) {
                workers.emplace_back([this] {
                    std::unique_lock guard(lock);
                    for (;;) {
                        ready.wait(guard, [&] { return !queue.empty() || stopping; });
                        if (queue.empty()) return;
                        auto task = std::move(queue.front());
                        queue.pop_front();
                        guard.unlock();
                        task();
                        guard.lock();
                    }
                });
            }
        }
        ~Pool() {
            { std::lock_guard guard(lock); stopping = true; }
            ready.notify_all();
            for (auto &w : workers) w.join();
        }
        void post(std::function<void()> fn) {
            { std::lock_guard guard(lock); queue.emplace_back(std::move(fn)); }
            ready.notify_one();
        }
    };
    Pool fast_pool;
    Pool bg_pool;
public:
    Compiler()
        : fast_pool(std::clamp(std::thread::hardware_concurrency() / 2, 2u, 6u)),
          bg_pool(std::thread::hardware_concurrency() >= 8 ? 2u : 1u) {}

    void post(std::function<void()> fn, bool background = false) {
        (background ? bg_pool : fast_pool).post(std::move(fn));
    }
    template<class F> auto schedule(F function, bool background = false) {
        using R = std::invoke_result_t<F>;
        auto promise = std::make_shared<std::promise<R>>();
        auto future = promise->get_future().share();
        post([fn = std::move(function), promise = std::move(promise)]() mutable {
            try {
                if constexpr (std::is_void_v<R>) { fn(); promise->set_value(); }
                else { promise->set_value(fn()); }
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        }, background);
        return future;
    }
};

template<typename Stage>
struct StageTask {
    std::mutex lock;
    bool done{};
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
            try { selected = optimized.get(); }
            catch (const std::exception &e) { log_line("Vulkan optimized link failed: %s",e.what()); }
            optimized = {};
        }
        return selected;
    }
    bool is_settled() const { return !optimized.valid(); }
};
using Future = std::shared_future<std::shared_ptr<PipelineChoice>>;
struct PipelineSlot {
    Future future;
    PipelinePtr ready;
    bool settled{};
    uint64_t last_used{};
};
struct Program {
    TranslatedVs vs;
    TranslatedPs ps;
    std::shared_ptr<StageTask<TranslatedVs>> compiled_vs;
    std::shared_ptr<StageTask<TranslatedPs>> compiled_ps;
    std::map<PipelineState, PipelineSlot> pipelines;
    uint64_t pipeline_epoch{};
    PipelineState last_state{};
    PipelineSlot *last_slot{};
    uint16_t vs_tex_mask{}, ps_tex_mask{};
    uint8_t ps_output_mask{};
    uint64_t last_used{};
    std::optional<std::pair<StageDigest,StageDigest>> digests;
};

struct WarmArchive {
    PipelineArchive file;
    std::mutex lock;
    std::mutex save_lock;
    std::map<WarmPipelineKey,Future> ready;
    std::map<StageDigest,TranslatedVs> prewarmed_vs;
    std::map<StageDigest,TranslatedPs> prewarmed_ps;
    std::set<WarmPipelineKey> recipe_keys;
    std::vector<WarmPipelineRecipe> recipes;
    bool dirty{};
    size_t dirty_since_save{};
    bool save_pending{};
    WarmArchive(Device &device, uint64_t title) : file(device,title) {}
    void save_snapshot(Device &device) {
        std::vector<WarmPipelineRecipe> snapshot;
        {
            std::lock_guard guard(lock);
            save_pending = false;
            if (!dirty) return;
            snapshot = recipes;
            dirty = false;
            dirty_since_save = 0;
        }
        std::lock_guard io_guard(save_lock);
        try {
            file.store(snapshot);
            device.save_pipeline_cache();
        } catch (const std::exception &e) {
            log_line("Vulkan recipe cache save failed: %s",e.what());
        }
    }
    ~WarmArchive() {
        if (!dirty) return;
        try { file.store(recipes); }
        catch (const std::exception &e) { log_line("Vulkan recipe cache save failed: %s",e.what()); }
    }
};

bool use_direct_emitter() {
    const char *emitter = std::getenv("RECOMP_SHADER_EMITTER");
    return !emitter || std::string_view(emitter) != "shaderc";
}

abi::StageCompileOptions compile_options(bool has_snapshot) {
    abi::StageCompileOptions options;
    if (has_snapshot && use_direct_emitter())
        options.emitter = abi::SpirvEmitter::Direct;
    return options;
}

struct CaptureProgram {
    Device &device;
    StreamCaptureKernel kernel;
    VkPipeline pipeline{};
    CaptureProgram(Device &device, const VsTranslateInput &input)
        : device(device), kernel(translate_stream_capture_glsl(input, !use_direct_emitter())) {
        if (!kernel.recipe.error.empty()) throw std::invalid_argument(kernel.recipe.error);
        if (!kernel.recipe.active_stream_mask) return;
        compile_stage(kernel,compile_options(bool(kernel.source_snapshot)));
        if (!kernel.recipe.error.empty()) throw std::invalid_argument(kernel.recipe.error);
        Module module(device.logical(),kernel.recipe.spirv);
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.layout = device.descriptors().compute;
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = module.handle;
        info.stage.pName = "main";
        check(vkCreateComputePipelines(device.logical(),device.pipeline_cache(),1,&info,nullptr,&pipeline),"create stream capture pipeline");
    }
    ~CaptureProgram() { if (pipeline) vkDestroyPipeline(device.logical(),pipeline,nullptr); }
};

template<class T> abi::DeviceAddressWords upload(Recorder &r, std::span<T> data) {
    if (data.empty()) return {};
    return abi::make_bda(r.upload_data(std::as_bytes(data), std::max<size_t>(4, alignof(T))).address);
}
template<class T> void append(std::string &key, const T &value) {
    static_assert(std::is_trivially_copyable_v<T>);
    key.append(reinterpret_cast<const char *>(&value), sizeof(value));
}
struct BytecodeMasks {
    uint16_t tex_mask{};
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
        ? 0u : std::min<uint32_t>(regs[16], abi::kMaxAttributes);
    out[16] = attr_count;
    for (uint32_t n = 0; n < attr_count; ++n) out[17 + n] = regs[17 + n] & 0xFFu;
    regs = out;
}

void canonicalize_ps_regs(std::array<uint32_t, 52> &regs) {
    std::array<uint32_t, 52> out{};
    out[2] = regs[2] & ((1u << 8) | (31u << 10));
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
    bool matches(const StageInput &other) const {
        return (code == other.code || code->bytes == other.code->bytes) && regs == other.regs && views == other.views;
    }
};
struct ShaderBytes {
    struct BoundEntry {
        uint32_t size{};
        uint64_t batch{};
        std::shared_ptr<ShaderBlob> code;
    };
    std::unordered_map<uint32_t,BoundEntry> bound;
    std::unordered_map<std::string_view,std::shared_ptr<ShaderBlob>> contents;
    size_t content_bytes{};
    std::shared_ptr<ShaderBlob> intern(std::string_view guest) {
        if (auto found = contents.find(guest); found != contents.end()) return found->second;
        if (contents.size() >= 4096 || content_bytes + guest.size() > (64u << 20)) {
            contents.clear();
            content_bytes = 0;
        }
        auto blob = std::make_shared<ShaderBlob>();
        blob->bytes.assign(guest);
        content_bytes += guest.size();
        contents.emplace(std::string_view(blob->bytes), blob);
        return blob;
    }
    std::shared_ptr<ShaderBlob> get(uint32_t address, uint32_t size, uint64_t batch = 0) {
        if (auto at = bound.find(address); at != bound.end()) {
            if (batch && at->second.batch == batch && at->second.size == size && at->second.code)
                return at->second.code;
            auto *bytes = mapped_memory(address,size);
            if (!bytes || !size) throw std::invalid_argument("GX2 shader byte range");
            std::string_view guest(reinterpret_cast<const char *>(bytes),size);
            if (at->second.code && at->second.code->bytes == guest) {
                at->second.batch = batch;
                return at->second.code;
            }
            auto blob = intern(guest);
            at->second = {size, batch, blob};
            return blob;
        }
        auto *bytes = mapped_memory(address,size);
        if (!bytes || !size) throw std::invalid_argument("GX2 shader byte range");
        std::string_view guest(reinterpret_cast<const char *>(bytes),size);
        if (bound.size() >= 8192) bound.clear();
        auto blob = intern(guest);
        bound.emplace(address, BoundEntry{size, batch, blob});
        return blob;
    }
};
StageInput stage_input(const State &s, Resources &resources, ShaderBytes &bytes, bool vertex) {
    const auto *regs = s.shader_regs;
    const uint32_t shader = vertex ? s.vertex_shader : s.pixel_shader, size_offset = vertex ? 0xd0 : 0xa4;
    StageInput input{};
    input.address = regs ? shader : ld32(shader + size_offset + 4);
    const auto size = regs ? (vertex ? regs->vs_size : regs->ps_size) : ld32(shader + size_offset);
    input.code = bytes.get(input.address,size,resources.current_batch());
    const auto *words = regs ? (vertex ? regs->vs : regs->ps) : nullptr;
    const unsigned word_count = vertex ? 52 : 41;
    if (words) std::copy_n(words,word_count,input.regs.begin());
    else for (unsigned i=0; i<word_count; ++i) input.regs[i] = ld32(shader + i*4);
    const auto *textures = vertex ? s.vertex_textures : s.pixel_textures;
    const auto *set = vertex ? s.vertex_texture_set : s.pixel_texture_set;
    for (unsigned i=0; i<16; ++i)
        if (set[i]) input.views[i] = resources.classify(textures[i]);
    return input;
}
std::array<uint32_t,16> sampler_dims(const StageInput &s) {
    std::array<uint32_t,16> dims{};
    for (unsigned i=0; i<dims.size(); ++i) {
        const auto v = s.views[i];
        switch (v.dim) {
        case abi::ViewDim::D2: dims[i] = v.msaa ? kSampler2DMSAARead : kSampler2D; break;
        case abi::ViewDim::D2Array: dims[i] = v.msaa ? kSampler2DArrayMSAA : kSampler2DArray; break;
        case abi::ViewDim::D3: dims[i] = kSampler3D; break;
        case abi::ViewDim::Cube: dims[i] = kSamplerCube; break;
        }
    }
    return dims;
}

struct Packet {
    Future pipeline;
    PipelinePtr ready_pipeline;
    VkPipeline ready{};
    DrawState dynamic;
    abi::PushConstants push{};
    struct TextureUse {
        TextureView view;
        Bindings::Ref image, sampler;
    };
    uint32_t tex_first{}, tex_count{};
    std::array<TextureView, 8> colors{};
    TextureView depth;
    VkExtent2D extent{UINT32_MAX, UINT32_MAX};
    uint32_t color_count{}, count{}, instances{};
    Recorder::ImmutableSlice indices;
};
bool same_attachments(const Packet &a, const Packet &b) {
    if (a.color_count != b.color_count || a.depth.view != b.depth.view ||
        a.extent.width != b.extent.width || a.extent.height != b.extent.height) return false;
    for (unsigned slot=0; slot<a.color_count; ++slot)
        if (a.colors[slot].view != b.colors[slot].view) return false;
    return true;
}
ConvertedIndices indices_for(const ShaderRegisters *regs, uint32_t mode, uint32_t count, uint32_t type,
                    uint32_t address, uint32_t offset, bool last) {
    ConvertedIndices result{};
    auto &index = result.data;
    if (regs && regs->rectangle) {
        for (uint32_t n = 0; n + 2 < count; n += 3)
            for (unsigned corner : {0,1,2,0,2,3}) index.push_back(((n + offset) << 2) | corner);
        result.max_vertex = offset + count - 1;
        return result;
    }
    index.resize(count);
    if (!address) std::iota(index.begin(), index.end(), offset);
    else {
        const auto wide = type & 1;
        for (auto &i : index) {
            if (wide) i = (type == 9 ? ld32(address) : __builtin_bswap32(ld32(address)));
            else i = (type == 4 ? ld16(address) : __builtin_bswap16(ld16(address)));
            i += offset;
            address += wide ? 4 : 2;
        }
    }
    result.max_vertex = *std::max_element(index.begin(), index.end());
    if (regs && regs->points) {
        std::vector<uint32_t> quads;
        quads.reserve(size_t(count) * 6);
        for (auto i : index) for (unsigned c : {0,1,2,0,2,3}) quads.push_back((i << 2) | c);
        index.swap(quads);
        return result;
    }
    switch (latte::assemble_indices(index, mode, last)) {
    case 1: result.primitive = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
    case 2: result.primitive = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
    case 3: result.primitive = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
    case 6: result.primitive = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    }
    return result;
}

struct FetchInputs {
    struct Layout {
        std::shared_ptr<ShaderBlob> code;
        std::array<uint32_t,2> rates{};
        std::vector<Stream> streams;
    };
    std::unordered_map<uint32_t,Layout> layouts;
    std::vector<Stream> hle;
    std::vector<abi::FetchRecord> records;
    std::vector<uint8_t> buffers;
    std::span<const Stream> decode(const State &s, ShaderBytes &bytes, uint64_t batch) {
        if (!s.fetch_shader) return {};
        bool unsupported = false;
        const auto *regs = s.shader_regs;
        if (!regs) {
            hle = read_streams(s,unsupported);
            return hle;
        }
        if (layouts.size() >= 2048 && !layouts.contains(s.fetch_shader)) layouts.clear();
        auto &layout = layouts[s.fetch_shader];
        const auto code = bytes.get(s.fetch_shader,regs->fs_size,batch);
        const std::array rates{regs->step_rates[0],regs->step_rates[1]};
        if (layout.code != code || layout.rates != rates) {
            layout.streams = read_streams(s,unsupported);
            layout.rates = rates;
            // Log unsupported fetches each time as the uncached decoder does.
            layout.code = unsupported ? nullptr : code;
        }
        return layout.streams;
    }
};

void fetch_records(Recorder &r, Resources &resources, FetchInputs &inputs, ShaderBytes &bytes,
                   const State &s, const abi::VsReflection &reflection, uint32_t max_vertex, Packet &p) {
    auto &records = inputs.records;
    records.assign(reflection.attribute_semantics.size(),{});
    if (records.empty()) return;
    const auto streams = inputs.decode(s,bytes,resources.current_batch());
    // Interleaved attributes share one immutable upload per guest buffer and draw.
    std::array<std::span<const uint8_t>,16> spans{};
    std::array<abi::DeviceAddressWords,16> addresses{};
    auto &buffers = inputs.buffers;
    buffers.resize(records.size());
    for (size_t n = 0; n < records.size(); ++n) {
        auto &rec = records[n];
        rec.format = uint32_t(abi::IndexMode::Missing) << abi::kFetchIndexModeShift;
        auto it = std::find_if(streams.begin(), streams.end(), [&](const Stream &v) {
            return v.location == reflection.attribute_semantics[n] && v.buffer < 16;
        });
        if (it == streams.end()) continue;
        const auto &stream = *it;
        const auto &binding = s.attrib_buffers[stream.buffer];
        const auto mode = !stream.divisor ? abi::IndexMode::Vertex :
            stream.divisor == UINT32_MAX ? abi::IndexMode::InstanceStart : abi::IndexMode::InstanceDivided;
        rec.format = abi::pack_fetch_format(stream.data_format, stream.integer ? abi::FetchNumFormat::Integer :
            stream.scaled ? abi::FetchNumFormat::Scaled : abi::FetchNumFormat::Normalized, stream.is_signed,
            stream.byte_swap, stream.fetch_endian, mode);
        rec.selectors = abi::pack_fetch_selectors(stream.select[0], stream.select[1], stream.select[2], stream.select[3]);
        rec.stride = binding.stride;
        rec.attribute_offset = stream.offset;
        rec.divisor = mode == abi::IndexMode::InstanceDivided ? stream.divisor : 0;
        int64_t last = mode == abi::IndexMode::Vertex ? int64_t(max_vertex) + p.push.base_vertex :
            int64_t(p.push.start_instance) + (mode == abi::IndexMode::InstanceStart ? 0 : (p.instances - 1) / stream.divisor);
        if (!binding.addr || last < 0 || last > UINT32_MAX) continue;
        uint64_t end = uint64_t(last) * rec.stride + rec.attribute_offset + stream.bytes();
        const uint32_t length = std::min<uint64_t>(binding.size, end);
        if (!length) continue;
        auto &span = spans[stream.buffer];
        if (length > span.size()) {
            auto *bytes = mapped_memory(binding.addr, length);
            if (!bytes) continue;
            span = {bytes,length};
        }
        rec.byte_length = length;
        buffers[n] = stream.buffer;
    }
    for (size_t i = 0; i < spans.size(); ++i) {
        if (spans[i].empty()) continue;
        GeometryKey key{s.attrib_buffers[i].addr,uint32_t(spans[i].size())};
        addresses[i] = abi::make_bda(resources.geometry_data(key,std::as_bytes(spans[i])).address);
    }
    for (size_t i = 0; i < records.size(); ++i)
        if (records[i].byte_length) records[i].address = addresses[buffers[i]];
    p.push.fetch_records = upload(r, std::span(records));
    p.push.fetch_record_count = records.size();
}

VkStencilOpState stencil_state(const uint32_t ops[4], const uint32_t masks[3]) {
    static constexpr VkStencilOp stencil[] = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE,
        VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_INVERT,
        VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP};
    return {stencil[ops[3] & 7], stencil[ops[1] & 7], stencil[ops[2] & 7], VkCompareOp(ops[0] & 7),
            masks[0], masks[1], masks[2]};
}

void limit_extent(Packet &p, const TextureView &target) {
    const auto mip = target.range.baseMipLevel;
    p.extent.width = std::min(p.extent.width, std::max(1u, target.image->extent.width >> mip));
    p.extent.height = std::min(p.extent.height, std::max(1u, target.image->extent.height >> mip));
}

bool draw_state(Device &dev, const State &s, Packet &p, abi::StageData &vs) {
    const float x = std::trunc(s.viewport[0]), y = std::trunc(s.viewport[1]);
    const float w = std::trunc(s.viewport[2]), h = std::trunc(s.viewport[3]);
    const float left = std::max(0.f, x), top = std::max(0.f, y);
    const float width = std::min(x+w, float(p.extent.width)) - left;
    const float height = std::min(y+h, float(p.extent.height)) - top;
    if (!(width > 0 && height > 0 && std::isfinite(w) && std::isfinite(h))) return false;
    auto &d = p.dynamic;
    const auto unit = [](float depth) { return std::isnan(depth) ? 0.f : std::clamp(depth, 0.f, 1.f); };
    d.viewport = {left, top + height, width, -height, unit(s.viewport[4]), unit(s.viewport[5])};
    uint32_t sx = std::min(s.scissor[0], p.extent.width), sy = std::min(s.scissor[1], p.extent.height);
    d.scissor = {{int(sx),int(sy)}, {std::min(s.scissor[2],p.extent.width-sx),std::min(s.scissor[3],p.extent.height-sy)}};
    if (!d.scissor.extent.width || !d.scissor.extent.height) return false;
    vs.viewport[0] = w / width;
    vs.viewport[1] = h / height;
    vs.viewport[2] = (2*(x-left)+w)/width-1;
    vs.viewport[3] = 1-(2*(y-top)+h)/height;
    if (auto *regs = s.shader_regs) {
        if (regs->window_xy) {
            vs.viewport[0] = 2/width; vs.viewport[1] = -2/height;
            vs.viewport[2] = -1; vs.viewport[3] = 1;
        }
        if (regs->points) {
            vs.alpha[2] = (regs->point_size >> 16) / (8.f * width);
            vs.alpha[3] = (regs->point_size & 65535) / (8.f * height);
        }
    }
    d.depth_test = s.depth_test;
    d.depth_write = s.depth_write;
    d.depth_compare = VkCompareOp(s.depth_func & 7);
    d.stencil_test = s.stencil_test;
    d.front = stencil_state(s.stencil_front, s.stencil_front_mask);
    d.back = s.back_stencil ? stencil_state(s.stencil_back, s.stencil_back_mask) : d.front;
    d.front_face = s.front_face_cw ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    d.cull = (s.cull_front ? VK_CULL_MODE_FRONT_BIT : 0) | (s.cull_back ? VK_CULL_MODE_BACK_BIT : 0);
    d.depth_bias = s.polygon_offset_front || s.polygon_offset_back;
    unsigned face = s.polygon_offset_front ? 0 : 2;
    d.bias_slope = s.polygon_offset[face];
    d.bias_constant = s.polygon_offset[face+1];
    d.bias_clamp = dev.enabled.depthBiasClamp ? s.polygon_offset[4] : 0.f;
    d.line_width = dev.enabled.wideLines ? std::clamp(s.line_width, dev.properties.limits.lineWidthRange[0],
                                                      dev.properties.limits.lineWidthRange[1]) : 1.f;
    std::copy_n(s.blend_constant, 4, d.constants);
    return true;
}
}

struct Raster::Impl {
    Device &device;
    Recorder &r;
    Resources &resources;
    PipelineFactory pipeline_factory;
    WarmArchive archive;
    struct CaptureEntry {
        std::shared_ptr<CaptureProgram> program;
        uint64_t last_used{};
    };
    std::map<std::string, Program> programs;
    std::map<std::string, CaptureEntry> capture_programs;
    uint64_t capture_epoch{};
    ShaderBytes shader_bytes;
    FetchInputs fetch_inputs;
    struct Selected {
        StageInput vs,ps;
        std::array<abi::NumericClass,8> numeric{};
        uint32_t flags{};
        Program *value{};
    };
    std::unordered_map<uint64_t,std::vector<Selected>> selected;
    template<typename Stage> struct ModuleCacheEntry {
        std::shared_ptr<StageTask<Stage>> task;
        uint64_t last_used{};
    };
    std::map<StageDigest,ModuleCacheEntry<TranslatedVs>> vertex_modules;
    std::map<StageDigest,ModuleCacheEntry<TranslatedPs>> pixel_modules;
    uint64_t module_epoch{};
    uint64_t program_epoch{};
    const size_t program_limit = std::getenv("RECOMP_VK_TEST_SMALL_CACHE") ? 2 : 4096;
    std::vector<Packet> pending;
    std::vector<Packet::TextureUse> pending_textures, draw_textures;
    std::vector<abi::TextureRecord> vs_tex_records, ps_tex_records;
    std::vector<Bindings::Ref> issue_slots;
    uint64_t last_cb_epoch{};
    VkPipeline last_pipeline{};
    VkBuffer last_ib{};
    VkDeviceSize last_ib_off{};
    bool has_last_dynamic{};
    DrawState last_dynamic{};
    uint64_t staged_cb_epoch{}, staged_batch{};
    std::unordered_map<uint64_t,VkDeviceAddress> staged_ubos;
    std::array<std::array<uint32_t,1024>,2> last_alu_words{};
    std::array<uint32_t,2> last_alu_count{};
    std::array<VkDeviceAddress,2> last_alu_bda{};
    struct OcclusionScope {
        Device &device;
        VkQueryPool pool{};
        std::shared_ptr<const uint64_t> receipt;
        explicit OcclusionScope(Device &device) : device(device) {
            VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            info.queryType = VK_QUERY_TYPE_OCCLUSION;
            info.queryCount = 1;
            check(vkCreateQueryPool(device.logical(),&info,nullptr,&pool),"create occlusion query");
        }
        ~OcclusionScope() { vkDestroyQueryPool(device.logical(),pool,nullptr); }
    };
    std::vector<std::shared_ptr<OcclusionScope>> occlusion_scopes;
    uint64_t occlusion_samples{};
    unsigned open_queries{};
    std::vector<TextureSpan> pending_writes;
    std::vector<uint64_t> image_scope, sampler_scope;
    struct Unit {
        VkImageView view{};
        std::array<uint32_t,3> sampler_key{};
        std::weak_ptr<const Bindings::Slot> image, sampler;
    };
    std::array<Unit,32> units;
    uint64_t scope{};
    Counts counts{};
    const bool profile = std::getenv("RECOMP_LATTE_FRAME_STATS");
    const bool shader_times = std::getenv("RECOMP_LATTE_SHADER_TIMES");
    const bool sync = getenv("RECOMP_LATTE_SYNC_SHADERS") && std::string_view(getenv("RECOMP_LATTE_SYNC_SHADERS")) == "1";
    Compiler compiler;
    Impl(Device &dev, Recorder &rec, Resources &res, uint64_t title)
        : device(dev), r(rec), resources(res), pipeline_factory(dev), archive(dev,title),
        image_scope(dev.descriptors().capacity.images), sampler_scope(dev.descriptors().capacity.samplers) {
        r.on_descriptor_pressure([this] { flush(); },[this] { return !pending.empty(); },[this] {
            pending.clear();
            pending_textures.clear();
            pending_writes.clear();
        });
        resources.on_texture_overwrite([this] { flush(); });
        if (archive.file.enabled()) {
            auto loaded = archive.file.load();
            for (auto &saved : loaded) {
                if (archive.recipes.size() >= PipelineArchive::limit) break;
                if (!archive.recipe_keys.insert(saved.key).second) continue;
                archive.prewarmed_vs.try_emplace(saved.key.vertex, saved.vertex);
                archive.prewarmed_ps.try_emplace(saved.key.fragment, saved.fragment);
                WarmPipelineRecipe copy = saved;
                archive.recipes.push_back(std::move(saved));
                auto key = copy.key;
                auto fut = compiler.schedule([this,recipe=std::move(copy)] {
                    try {
                        return build_pipeline(recipe.key.state,recipe.vertex,recipe.fragment);
                    } catch (...) {
                        std::lock_guard lock(archive.lock);
                        archive.ready.erase(recipe.key);
                        throw;
                    }
                });
                archive.ready.emplace(key, std::move(fut));
            }
        }
    }
    ~Impl() {
        resources.on_texture_overwrite({});
        r.on_descriptor_pressure({});
    }

    void maybe_save_caches() {
        if (!archive.file.enabled()) return;
        bool trigger = false;
        {
            std::lock_guard lock(archive.lock);
            if (archive.dirty && !archive.save_pending) {
                archive.save_pending = true;
                trigger = true;
            }
        }
        if (trigger) compiler.post([this] { archive.save_snapshot(device); }, true);
    }

    std::shared_ptr<PipelineChoice> build_pipeline(const PipelineState &state,
                                                    const TranslatedVs &vs,const TranslatedPs &ps) {
        auto build = pipeline_factory.build(state,vs,ps);
        auto choice = std::make_shared<PipelineChoice>();
        choice->selected = std::move(build.pipeline);
        if (build.libraries.front())
            choice->optimized = compiler.schedule([this,parts=std::move(build.libraries)] {
                return pipeline_factory.link(parts,true);
            },true);
        return choice;
    }

    template<typename Stage,typename Cache,typename Prewarmed>
    std::shared_ptr<StageTask<Stage>> compile(const Stage &source, Cache &cache, Prewarmed &prewarmed) {
        const auto options = compile_options(bool(source.source_snapshot));
        const auto digest = make_stage_module_digest(source,options);
        auto [it,new_module] = cache.try_emplace(digest);
        it->second.last_used = ++module_epoch;
        if (new_module) {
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
            it->second.task = task;
            if (archive.file.enabled()) {
                std::optional<Stage> reused;
                {
                    std::lock_guard lock(archive.lock);
                    if (auto found = prewarmed.find(digest); found != prewarmed.end()) {
                        Stage merged = source;
                        merged.spirv = found->second.spirv;
                        merged.spirv_hash = found->second.spirv_hash;
                        merged.has_spirv_hash = found->second.has_spirv_hash;
                        merged.compile_options = options;
                        reused = std::move(merged);
                    }
                }
                if (reused) {
                    std::promise<Stage> promise;
                    promise.set_value(std::move(*reused));
                    task->future = promise.get_future().share();
                    task->done = true;
                    return task;
                }
            }
            ++counts.stages;
            auto promise = std::make_shared<std::promise<Stage>>();
            task->future = promise->get_future().share();
            compiler.post([stage=source,options,measure=shader_times,promise,task]() mutable {
                try {
                    const auto start = measure ? SDL_GetTicksNS() : 0;
                    compile_stage(stage,options);
                    if (!stage.error.empty()) throw std::invalid_argument(stage.error);
                    if (measure)
                        std::fprintf(stderr,"Latte %s %s bytes=%zu ms=%.3f\n",
                                     options.emitter == abi::SpirvEmitter::Direct ? "direct" : "shaderc",
                                     std::is_same_v<Stage,TranslatedVs> ? "VS" : "PS",
                                     stage.glsl.empty() ? stage.spirv.size() * sizeof(uint32_t) : stage.glsl.size(),
                                     (SDL_GetTicksNS()-start)/1e6);
                    promise->set_value(std::move(stage));
                } catch (...) {
                    promise->set_exception(std::current_exception());
                }
                task->complete();
            });
        }
        return it->second.task;
    }

    Future request_pipeline(Program &program,const PipelineState &state) {
        std::optional<WarmPipelineKey> key;
        if (archive.file.enabled()) {
            if (!program.digests) {
                auto digest = [](const auto &stage) {
                    return make_stage_module_digest(stage,compile_options(bool(stage.source_snapshot)));
                };
                program.digests = std::pair{digest(program.vs),digest(program.ps)};
            }
            key = WarmPipelineKey{program.digests->first,program.digests->second,state};
            std::lock_guard lock(archive.lock);
            if (auto found = archive.ready.find(*key); found != archive.ready.end()) {
                return found->second;
            }
        }
        if (!program.compiled_vs) program.compiled_vs = compile(program.vs,vertex_modules,archive.prewarmed_vs);
        if (!program.compiled_ps) program.compiled_ps = compile(program.ps,pixel_modules,archive.prewarmed_ps);
        auto pipe_promise = std::make_shared<std::promise<std::shared_ptr<PipelineChoice>>>();
        auto pipe_future = pipe_promise->get_future().share();
        if (key) {
            std::lock_guard lock(archive.lock);
            auto [it,inserted] = archive.ready.try_emplace(*key,pipe_future);
            if (!inserted) return it->second;
        }
        auto remaining = std::make_shared<std::atomic<int>>(2);
        auto vs_task = program.compiled_vs;
        auto ps_task = program.compiled_ps;
        auto on_stage = [this,state,key,vs_task,ps_task,pipe_promise,remaining]() mutable {
            if (remaining->fetch_sub(1, std::memory_order_acq_rel) != 1) return;
            compiler.post([this,state,key,vs_task=std::move(vs_task),ps_task=std::move(ps_task),
                           pipe_promise=std::move(pipe_promise)]() mutable {
                try {
                    const auto &vs = vs_task->future.get();
                    const auto &ps = ps_task->future.get();
                    auto choice = build_pipeline(state,vs,ps);
                    bool trigger_save = false;
                    if (key) {
                        std::lock_guard lock(archive.lock);
                        if (archive.recipes.size() < PipelineArchive::limit &&
                            archive.recipe_keys.insert(*key).second) {
                            WarmPipelineRecipe recipe{};
                            recipe.key = *key;
                            recipe.vertex.spirv = vs.spirv;
                            recipe.vertex.spirv_hash = vs.spirv_hash;
                            recipe.vertex.has_spirv_hash = vs.has_spirv_hash;
                            recipe.vertex.reflection = vs.reflection;
                            recipe.fragment.spirv = ps.spirv;
                            recipe.fragment.spirv_hash = ps.spirv_hash;
                            recipe.fragment.has_spirv_hash = ps.has_spirv_hash;
                            recipe.fragment.reflection = ps.reflection;
                            archive.recipes.push_back(std::move(recipe));
                            archive.dirty = true;
                            ++archive.dirty_since_save;
                            if (archive.dirty_since_save >= 16 && !archive.save_pending) {
                                archive.save_pending = true;
                                trigger_save = true;
                            }
                        }
                    }
                    pipe_promise->set_value(std::move(choice));
                    if (trigger_save) {
                        compiler.post([this] { archive.save_snapshot(device); }, true);
                    }
                } catch (...) {
                    if (key) {
                        std::lock_guard lock(archive.lock);
                        archive.ready.erase(*key);
                    }
                    pipe_promise->set_exception(std::current_exception());
                }
            });
        };
        vs_task->on_complete(on_stage);
        ps_task->on_complete(on_stage);
        return pipe_future;
    }

    Program &program(const State &s) {
        const uint32_t dual = (s.blend_enable_mask & 1u) && uses_second_source(s.blend[0]);
        if (dual && !device.enabled.dualSrcBlend)
            throw std::invalid_argument("unsupported GX2 dual-source draw");
        auto regs = s.shader_regs;
        const uint32_t copy_stride = regs && regs->ring_stage == RingStage::Copy ? regs->geometry->vertex_stride : 0;
        const RingStage ring_stage = copy_stride ? RingStage::Copy : RingStage::None;
        const uint32_t flags = dual | (uint32_t(regs != nullptr)<<1) | (uint32_t(regs && regs->rectangle)<<2) |
            (uint32_t(regs && regs->points)<<3) | (copy_stride << 8);
        const uint32_t vs_addr = regs ? s.vertex_shader : ld32(s.vertex_shader + 0xd4);
        const uint32_t ps_addr = regs ? s.pixel_shader : ld32(s.pixel_shader + 0xa8);
        const auto address_key = (uint64_t(vs_addr)<<32) | ps_addr;
        if (auto it = selected.find(address_key); it != selected.end()) {
            const uint32_t vs_size = regs ? regs->vs_size : ld32(s.vertex_shader + 0xd0);
            const uint32_t ps_size = regs ? regs->ps_size : ld32(s.pixel_shader + 0xa4);
            const uint64_t batch = resources.current_batch();
            auto vs_code = shader_bytes.get(vs_addr, vs_size, batch);
            auto ps_code = shader_bytes.get(ps_addr, ps_size, batch);
            const auto vs_masks = vs_code->usage(true, regs != nullptr);
            std::array<uint32_t,52> vs_reg_buf{};
            std::array<uint32_t,52> ps_reg_buf{};
            if (regs) {
                std::copy_n(regs->vs, 52, vs_reg_buf.begin());
                std::copy_n(regs->ps, 41, ps_reg_buf.begin());
            } else {
                for (unsigned i = 0; i < 52; ++i) vs_reg_buf[i] = ld32(s.vertex_shader + i*4);
                for (unsigned i = 0; i < 41; ++i) ps_reg_buf[i] = ld32(s.pixel_shader + i*4);
            }
            canonicalize_vs_regs(vs_reg_buf, ring_stage, vs_masks.param_mask);
            canonicalize_ps_regs(ps_reg_buf);
            for (const auto &last : it->second) {
                if (last.flags != flags) continue;
                if (last.vs.code != vs_code && last.vs.code->bytes != vs_code->bytes) continue;
                if (last.ps.code != ps_code && last.ps.code->bytes != ps_code->bytes) continue;
                if (last.vs.regs != vs_reg_buf) continue;
                if (last.ps.regs != ps_reg_buf) continue;
                bool ok = true;
                for (uint32_t om = last.value->ps_output_mask; om; om &= om - 1) {
                    const unsigned i = std::countr_zero(om);
                    const auto nc = s.color_set[i] ? numeric_class(guest_format(s.color_buffers[i].surface.format)) : abi::NumericClass{};
                    if (last.numeric[i] != nc) { ok = false; break; }
                }
                if (!ok) continue;
                for (uint32_t vm = last.value->vs_tex_mask; vm; vm &= vm - 1) {
                    const unsigned i = std::countr_zero(vm);
                    const auto vc = s.vertex_texture_set[i] ? resources.classify(s.vertex_textures[i]) : abi::ViewClass{};
                    if (last.vs.views[i] != vc) { ok = false; break; }
                }
                if (!ok) continue;
                for (uint32_t pm = last.value->ps_tex_mask; pm; pm &= pm - 1) {
                    const unsigned i = std::countr_zero(pm);
                    const auto vc = s.pixel_texture_set[i] ? resources.classify(s.pixel_textures[i]) : abi::ViewClass{};
                    if (last.ps.views[i] != vc) { ok = false; break; }
                }
                if (!ok) continue;
                last.value->last_used = ++program_epoch;
                return *last.value;
            }
        }
        auto vs = stage_input(s,resources,shader_bytes,true);
        auto ps = stage_input(s,resources,shader_bytes,false);
        const auto vs_masks = vs.code->usage(true, regs != nullptr);
        const auto ps_masks = ps.code->usage(false, regs != nullptr);
        canonicalize_vs_regs(vs.regs, ring_stage, vs_masks.param_mask);
        canonicalize_ps_regs(ps.regs);
        for (unsigned i = 0; i < 16; ++i) {
            if (!(vs_masks.tex_mask & (1u << i))) vs.views[i] = {};
            if (!(ps_masks.tex_mask & (1u << i))) ps.views[i] = {};
        }
        std::array<abi::NumericClass, 8> numeric{};
        const uint8_t color_mask = uint8_t(ps_masks.color_mask | (dual ? 1u : 0u));
        for (unsigned i = 0; i < 8; ++i)
            if ((color_mask & (1u << i)) && s.color_set[i])
                numeric[i] = numeric_class(guest_format(s.color_buffers[i].surface.format));
        std::string key;
        key.reserve(640);
        for (auto *input : {&vs,&ps}) {
            append(key,input->code->bytes.size());
            key.append(input->code->bytes);
            append(key,input->regs);
            for (auto view : input->views) append(key,view.pack());
        }
        append(key,numeric); append(key,flags);
        auto [it,fresh] = programs.try_emplace(std::move(key));
        auto &out = it->second;
        out.last_used = ++program_epoch;
        if (programs.size() > program_limit) {
            auto victim = std::ranges::min_element(programs,{},[](const auto &entry) { return entry.second.last_used; });
            const Program *victim_ptr = &victim->second;
            for (auto sit = selected.begin(); sit != selected.end(); ) {
                auto &vec = sit->second;
                std::erase_if(vec,[&](const Selected &entry) { return entry.value == victim_ptr; });
                if (vec.empty()) sit = selected.erase(sit);
                else ++sit;
            }
            programs.erase(victim);
        }
        auto vd = sampler_dims(vs), pd = sampler_dims(ps);
        auto code = [](const StageInput &input) { return reinterpret_cast<const uint8_t *>(input.code->bytes.data()); };
        VsTranslateInput v{code(vs), uint32_t(vs.code->bytes.size()), vs.regs.data(), 52, vd.data(), vs.views.data()};
        v.vertex_id = v.register_draw = regs != nullptr;
        v.rectangle = regs && regs->rectangle;
        v.points = regs && regs->points;
        if (copy_stride) { v.ring_stage = RingStage::Copy; v.copy_stride = copy_stride; }
        if (fresh) {
            ++counts.programs;
            const bool emit_glsl = !use_direct_emitter();
            out.vs = translate_vs_glsl(v, emit_glsl);
            PsTranslateInput f{code(ps),uint32_t(ps.code->bytes.size()),ps.regs.data(),41,out.vs.reflection.varyings,
                               pd.data(),ps.views.data(),numeric.data(),regs != nullptr,false,dual};
            out.ps = translate_ps_glsl(f, emit_glsl);
            if (dual && out.ps.error.empty() && !out.ps.reflection.caps.uses_dual_source_blend)
                out.ps.error = "GX2 dual-source draw lacks a second fragment export";
            for (const auto *list : {&out.vs.unsupported,&out.ps.unsupported})
                for (const auto &name : *list) latte::count_feature(name);
            if (out.vs.error.empty() && out.ps.error.empty()) {
                for (const auto &u : out.vs.reflection.textures)
                    if (u.texture_unit < 16) out.vs_tex_mask |= uint16_t(1u << u.texture_unit);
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
        if (bucket.size() >= 8) bucket.erase(bucket.begin());
        bucket.push_back(Selected{std::move(vs),std::move(ps),numeric,flags,&out});
        return out;
    }

    std::shared_ptr<CaptureProgram> capture_program(const State &s) {
        auto stage = stage_input(s,resources,shader_bytes,true);
        const auto &regs = *s.shader_regs;
        const auto masks = stage.code->usage(true, true);
        canonicalize_vs_regs(stage.regs, regs.ring_stage, masks.param_mask);
        for (unsigned i = 0; i < 16; ++i)
            if (!(masks.tex_mask & (1u << i))) stage.views[i] = {};
        auto dimensions = sampler_dims(stage);
        auto *bytes = reinterpret_cast<const uint8_t *>(stage.code->bytes.data());
        VsTranslateInput input{bytes,uint32_t(stage.code->bytes.size()),stage.regs.data(),52,dimensions.data(),stage.views.data()};
        input.vertex_id = input.register_draw = true;
        input.ring_stage = regs.ring_stage;
        if (input.ring_stage == RingStage::Copy) input.copy_stride = regs.geometry->vertex_stride;
        std::string key;
        append(key,abi::kShaderAbiVersion);
        append(key,stage.code->bytes.size());
        key.append(stage.code->bytes);
        append(key,stage.regs);
        for (auto view : stage.views) append(key,view.pack());
        append(key,input.ring_stage);
        append(key,input.copy_stride);
        if (auto it = capture_programs.find(key); it != capture_programs.end()) {
            it->second.last_used = ++capture_epoch;
            return it->second.program;
        }
        if (capture_programs.size() >= 256) {
            auto victim = std::ranges::min_element(capture_programs,{},[](const auto &e) { return e.second.last_used; });
            capture_programs.erase(victim);
        }
        std::shared_ptr<CaptureProgram> program;
        {
            SchedUnlockGuard unlock;
            program = std::make_shared<CaptureProgram>(device,input);
        }
        for (const auto &name : program->kernel.unsupported) latte::count_feature(name);
        return capture_programs.emplace(std::move(key),CaptureEntry{std::move(program),++capture_epoch}).first->second.program;
    }
    void issue(std::span<Packet> group, std::span<const Packet::TextureUse> all_textures) {
        auto &slots = issue_slots;
        slots.clear();
        if (!++scope) {
            std::ranges::fill(image_scope,0);
            std::ranges::fill(sampler_scope,0);
            ++scope;
        }
        bool any_unready = false;
        for (const auto &draw : group) {
            if (!draw.ready_pipeline && draw.pipeline.valid() &&
                draw.pipeline.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                any_unready = true;
                break;
            }
        }
        if (any_unready) {
            SchedUnlockGuard unlock;
            for (const auto &draw : group) {
                if (!draw.ready_pipeline && draw.pipeline.valid())
                    draw.pipeline.wait();
            }
        }
        bool active = false;
        for (auto &draw : group) {
            try {
                PipelinePtr pipeline = draw.ready_pipeline;
                if (!pipeline) pipeline = draw.pipeline.get()->get();
                r.retain(pipeline);
                r.retain(draw.indices.owner);
                draw.ready = pipeline->handle;
            } catch (const std::invalid_argument &e) {
                if (latte::count_feature(e.what()) == 1) log_line("Vulkan unsupported draw: %s",e.what());
                continue;
            }
            active = true;
            // Slots cannot be recycled while these packets hold their refs.
            // A view needs one read transition before all draws in this scope.
            for (const auto &t : all_textures.subspan(draw.tex_first, draw.tex_count)) {
                if (std::exchange(image_scope[t.image->index],scope) != scope) {
                    r.queue_image_access(t.view.image, t.view.range, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                    slots.push_back(t.image);
                }
                if (t.sampler && std::exchange(sampler_scope[t.sampler->index],scope) != scope)
                    slots.push_back(t.sampler);
            }
        }
        if (!active) return;
        r.bind_graphics(slots);
        slots.clear();
        auto &p = group.front();
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea.extent = p.extent;
        rendering.layerCount = 1;
        std::array<VkRenderingAttachmentInfo,8> colors{};
        for (unsigned i = 0; i < p.color_count; ++i) {
            auto &color = colors[i];
            color.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            auto &v = p.colors[i];
            if (!v.image) continue;
            color.imageView = v.view;
            r.queue_image_access(v.image, v.range, color.imageLayout, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
        rendering.colorAttachmentCount = p.color_count;
        rendering.pColorAttachments = colors.data();
        VkRenderingAttachmentInfo ds{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        if (p.depth.image) {
            ds.imageView = p.depth.view;
            ds.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            ds.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            ds.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            r.queue_image_access(p.depth.image, p.depth.range, ds.imageLayout,
                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            rendering.pDepthAttachment = rendering.pStencilAttachment = &ds;
        }
        r.flush_barriers();
        auto cmd = r.commands();
        const uint64_t cb_epoch = r.graphics_state_epoch();
        if (last_cb_epoch != cb_epoch) {
            last_cb_epoch = cb_epoch;
            last_pipeline = VK_NULL_HANDLE;
            last_ib = VK_NULL_HANDLE;
            last_ib_off = 0;
            has_last_dynamic = false;
        }
        std::shared_ptr<OcclusionScope> query;
        if (open_queries) {
            query = std::make_shared<OcclusionScope>(device);
            query->receipt = r.submission_receipt();
            r.retain(query);
            vkCmdResetQueryPool(cmd,query->pool,0,1);
        }
        vkCmdBeginRendering(cmd, &rendering);
        if (query) vkCmdBeginQuery(cmd,query->pool,0,VK_QUERY_CONTROL_PRECISE_BIT);
        for (const auto &draw : group) {
            if (!draw.ready) continue;
            if (last_pipeline != draw.ready) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, draw.ready);
                last_pipeline = draw.ready;
            }
            const auto &indices = draw.indices.slice;
            if (last_ib != indices.buffer || last_ib_off != indices.offset) {
                vkCmdBindIndexBuffer(cmd, indices.buffer, indices.offset, VK_INDEX_TYPE_UINT32);
                last_ib = indices.buffer;
                last_ib_off = indices.offset;
            }
            vkCmdPushConstants(cmd, device.descriptors().graphics, Bindings::stages, 0, sizeof(draw.push), &draw.push);
            draw.dynamic.record(device, cmd, has_last_dynamic ? &last_dynamic : nullptr);
            last_dynamic = draw.dynamic;
            has_last_dynamic = true;
            vkCmdDrawIndexed(cmd, draw.count, draw.instances, 0, 0, 0);
        }
        if (query) {
            vkCmdEndQuery(cmd,query->pool,0);
            occlusion_scopes.push_back(std::move(query));
        }
        vkCmdEndRendering(cmd);
    }
    void flush() {
        if (pending.empty()) return;
        const auto start = profile ? SDL_GetTicksNS() : 0;
        auto group = std::move(pending);
        auto textures = std::move(pending_textures);
        pending_writes.clear();
        auto rest = std::span(group);
        while (!rest.empty()) {
            size_t n = 1;
            while (n < rest.size() && same_attachments(rest.front(),rest[n])) ++n;
            try { issue(rest.first(n), textures); }
            catch (const std::invalid_argument &e) {
                // This failure belongs to previously accepted packets, even
                // when allocation during the current draw triggered the flush.
                throw std::logic_error(std::string("issuing queued Vulkan draws: ") + e.what());
            }
            rest = rest.subspan(n);
        }
        group.clear();
        pending.swap(group); // Reuse the packet allocation for the next batch.
        textures.clear();
        pending_textures.swap(textures);
        ++counts.flushes;
        if (start) counts.flush_ns += SDL_GetTicksNS()-start;
    }
    std::optional<uint64_t> sample_occlusion(bool begin) {
        if (!device.enabled.occlusionQueryPrecise) return {};
        flush();
        r.finish(true);
        for (const auto &query : occlusion_scopes) {
            if (!*query->receipt) continue;
            uint64_t samples;
            check(vkGetQueryPoolResults(device.logical(),query->pool,0,1,sizeof(samples),&samples,sizeof(samples),
                                        VK_QUERY_RESULT_64_BIT),"read occlusion query");
            occlusion_samples += samples;
        }
        occlusion_scopes.clear();
        if (begin) ++open_queries;
        else if (open_queries) --open_queries;
        return occlusion_samples;
    }
    void reset_occlusion() {
        open_queries = 0;
        occlusion_samples = 0;
        occlusion_scopes.clear();
    }
    void texture_records(const State &s, bool vertex, const std::vector<abi::TextureUseDesc> &uses, Packet &p,
                         std::vector<abi::TextureRecord> &records, std::vector<Packet::TextureUse> &tex_out) {
        records.assign(uses.size(),{});
        for (const auto &use : uses) {
            const auto unit = use.texture_unit;
            const auto &texture = (vertex ? s.vertex_textures : s.pixel_textures)[unit];
            const bool bound = (vertex ? s.vertex_texture_set : s.pixel_texture_set)[unit];
            TextureView view;
            if (!bound) view = resources.dummy(use.view_class);
            else if (!use.view_class.msaa && (texture.surface.dim == 6 || texture.surface.dim == 7)) {
                auto filtered = texture;
                filtered.surface.dim = texture.surface.dim == 6 ? 1 : 5;
                filtered.surface.aa = 0;
                view = resources.sample(filtered, use.comparison);
            } else view = resources.sample(texture, use.comparison);
            auto overlaps = [&](const TextureView &attachment) {
                auto &a = attachment.range;
                auto &b = view.range;
                return attachment.image == view.image && (a.aspectMask & b.aspectMask) &&
                    a.baseMipLevel < b.baseMipLevel + b.levelCount && b.baseMipLevel < a.baseMipLevel + a.levelCount &&
                    a.baseArrayLayer < b.baseArrayLayer + b.layerCount && b.baseArrayLayer < a.baseArrayLayer + a.layerCount;
            };
            if (overlaps(p.depth) || std::any_of(p.colors.begin(),p.colors.begin()+p.color_count,overlaps))
                view = resources.snapshot(view,texture);
            auto &rec = records.at(use.record_index);
            auto &image_unit = units[(vertex ? 16 : 0) + unit];
            auto ref = image_unit.view == view.view ? image_unit.image.lock() : Bindings::Ref{};
            if (!ref) {
                ref = device.descriptors().image(view.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, view.image, r);
                image_unit.view = view.view;
                image_unit.image = ref;
            }
            rec.image_slot = ref->index;
            auto &binding = tex_out.emplace_back(view,std::move(ref),nullptr);
            auto map = !bound || use.view_class.aspect == abi::ViewAspect::Depth ? 0x00010203u : uint32_t(texture.component_map);
            for (unsigned i=0; i<4; ++i) rec.map[i] = std::min(5u, map >> (24-i*8) & 255);
            if (use.samplerless()) continue;
            const auto *words = (vertex ? s.vertex_samplers : s.pixel_samplers)[use.sampler_unit];
            const bool linear = view.supports_linear_filtering(device);
            const std::array key{words[0],words[1],uint32_t(linear) | uint32_t(use.comparison)<<1};
            auto &sampler_unit = units[(vertex ? 16 : 0) + use.sampler_unit];
            auto sampler_ref = sampler_unit.sampler_key == key ? sampler_unit.sampler.lock() : Bindings::Ref{};
            if (!sampler_ref) {
                auto [sampler, owner] = resources.sampler(words,linear,use.comparison);
                sampler_ref = device.descriptors().sampler(sampler,std::move(owner),r);
                sampler_unit.sampler_key = key;
                sampler_unit.sampler = sampler_ref;
            }
            rec.sampler_slot = sampler_ref->index;
            binding.sampler = std::move(sampler_ref);
            const auto mode = words[0], x = mode & 7, y = mode >> 3 & 7, color = mode >> 22 & 3;
            if (bound && (x >= 3 || y >= 3) && !use.comparison && texture.surface.dim == 1) {
                rec.map[0] |= (x | (y<<3) | ((mode>>9 & 1)<<6) | ((mode>>17 & 3)<<7)) << 8;
                rec.map[1] |= (words[1] & 0xfffff) << 8;
                auto borders = s.shader_regs ? (vertex ? s.shader_regs->vs_borders : s.shader_regs->ps_borders) : nullptr;
                if (color == 3 && borders) std::memcpy(rec.border, borders + use.sampler_unit*4, 16);
                else {
                    rec.border[0] = rec.border[1] = rec.border[2] = color == 2;
                    rec.border[3] = color != 0;
                }
            }
        }
    }
    abi::DeviceAddressWords stage(const State &s, bool vertex, const abi::StageCapabilities &caps,
                                  abi::StageData data, std::span<const abi::TextureRecord> textures) {
        (void)r.commands();
        const uint64_t cb_epoch = r.graphics_state_epoch();
        const uint64_t batch = resources.current_batch();
        if (staged_cb_epoch != cb_epoch) {
            staged_cb_epoch = cb_epoch;
            staged_batch = batch;
            staged_ubos.clear();
            last_alu_count = {0, 0};
            last_alu_bda = {0, 0};
        } else if (staged_batch != batch) {
            staged_batch = batch;
            staged_ubos.clear();
        }
        struct Payload {
            const void *source;
            size_t size, offset;
            abi::DeviceAddressWords *address;
            uint64_t ubo_key;
        };
        // Up to 32 individual blocks, plus ALU constants, block table, loops
        // and texture records. Resolve every address before copying the table.
        std::array<Payload,36> parts;
        unsigned count = 0;
        size_t size = sizeof(data);
        auto add = [&](abi::DeviceAddressWords &field, auto span, uint64_t ubo_key = 0) {
            if (span.empty()) return;
            parts[count++] = {span.data(),span.size_bytes(),size,&field,ubo_key};
            size += (span.size_bytes()+15) & ~size_t(15);
        };
        std::array<uint32_t,1024> converted;
        std::array<abi::BlockRef,32> blocks;
        std::vector<uint8_t> wrapped_ring;
        const auto *regs = s.shader_regs;
        const unsigned stage_idx = vertex ? 0u : 1u;
        int alu_part_idx = -1;
        data.alu_vector_count = std::min(caps.alu_vector_count,256u);
        if (data.alu_vector_count) {
            const uint32_t word_count = data.alu_vector_count * 4;
            const auto *words = regs ? (vertex ? regs->vs_constants : regs->ps_constants) : nullptr;
            if (!words) {
                auto raw = vertex ? s.vertex_uniforms : s.pixel_uniforms;
                for (unsigned i = 0; i < word_count; ++i) converted[i] = __builtin_bswap32(raw[i]);
                words = converted.data();
            }
            if (last_alu_bda[stage_idx] && last_alu_count[stage_idx] == word_count &&
                std::memcmp(last_alu_words[stage_idx].data(), words, word_count * sizeof(uint32_t)) == 0) {
                data.alu_constants = abi::make_bda(last_alu_bda[stage_idx]);
            } else {
                alu_part_idx = int(count);
                last_alu_bda[stage_idx] = 0;
                std::memcpy(last_alu_words[stage_idx].data(), words, word_count * sizeof(uint32_t));
                last_alu_count[stage_idx] = word_count;
                add(data.alu_constants,std::span(words,word_count));
            }
        }
        if (caps.block_mask) {
            const unsigned block_count = 32u - std::countl_zero(caps.block_mask);
            for (unsigned i = 0; i < block_count; ++i) blocks[i] = {};
            for (uint32_t mask = caps.block_mask; mask; mask &= mask-1) {
                unsigned i = std::countr_zero(mask);
                const auto &block = (vertex ? s.vertex_blocks : s.pixel_blocks)[i];
                if (!block.addr) continue;
                const bool ring = i == 15 && caps.uses_ring_read;
                const auto limit = (ring ? caps.block_entries[i] : std::min(caps.block_entries[i],4096u)) * 16;
                auto bsize = std::min(block.size,limit);
                if (!bsize) continue;
                uint32_t tail_size = ring && regs ? std::min(regs->ring_tail.size,limit-bsize) : 0;
                const uint64_t ubo_key = (batch && !tail_size) ? ((uint64_t(block.addr) << 32) | bsize) : 0;
                if (ubo_key) {
                    if (auto ubo_it = staged_ubos.find(ubo_key); ubo_it != staged_ubos.end()) {
                        blocks[i].address = abi::make_bda(ubo_it->second);
                        blocks[i].vector_count = (bsize + 15) / 16;
                        continue;
                    }
                }
                auto bytes = mapped_memory(block.addr, bsize);
                if (bytes) {
                    if (tail_size) {
                        auto *tail = mapped_memory(regs->ring_tail.addr,tail_size);
                        if (!tail) throw std::invalid_argument("unmapped geometry ring tail");
                        wrapped_ring.assign(bytes,bytes+bsize);
                        wrapped_ring.insert(wrapped_ring.end(),tail,tail+tail_size);
                        add(blocks[i].address,std::span(wrapped_ring));
                    } else {
                        add(blocks[i].address,std::span(bytes,bsize),ubo_key);
                    }
                    blocks[i].vector_count = (bsize+tail_size+15)/16;
                }
            }
            add(data.blocks,std::span(blocks).first(block_count));
        }
        if (regs) {
            data.bool_mask = vertex ? regs->vs_bools : regs->ps_bools;
            if (vertex) std::copy_n(regs->step_rates,2,data.step_rates);
            auto *loops = vertex ? regs->vs_loops : regs->ps_loops;
            if (caps.uses_flow_constants && loops) add(data.loops,std::span(loops,32));
        }
        add(data.textures,textures);
        const auto upload = r.reserve_stage(size);
        // reserve_stage may start a new command buffer; keep caches synced with the active CB.
        const uint64_t after_epoch = r.graphics_state_epoch();
        if (after_epoch != staged_cb_epoch) {
            staged_cb_epoch = after_epoch;
            staged_ubos.clear();
            last_alu_count = {0, 0};
            last_alu_bda = {0, 0};
        }
        const auto payloads = std::span(parts).first(count);
        for (size_t pi = 0; pi < payloads.size(); ++pi) {
            const auto &part = payloads[pi];
            const VkDeviceAddress addr = upload.address + part.offset;
            *part.address = abi::make_bda(addr);
            if (part.ubo_key && staged_ubos.size() < 2048) staged_ubos.emplace(part.ubo_key, addr);
            if (int(pi) == alu_part_idx) last_alu_bda[stage_idx] = addr;
        }
        std::memcpy(upload.bytes,&data,sizeof(data));
        for (const auto &part : payloads) {
            auto dest = upload.bytes+part.offset;
            std::memcpy(dest,part.source,part.size);
            const auto padding = -part.size & 15;
            if (padding) std::memset(dest+part.size,0,padding);
        }
        return abi::make_bda(upload.address);
    }

    void capture_vertices(const State &s, std::span<const uint32_t> vertices, uint32_t per,
                          uint32_t instances, uint32_t first_instance) {
        if (vertices.empty() || !instances) return;
        const auto &regs = *s.shader_regs;
        auto &stream = *regs.stream_out;
        auto program = capture_program(s);
        const auto &kernel = program->kernel;
        const auto mask = kernel.recipe.active_stream_mask;
        if (!mask) return;
        const uint32_t host_only = stream.emit_flags ? 2u : 0u;
        std::array<uint32_t,4> sizes{}, strides{};
        uint64_t stride_sum = 0;
        for (unsigned i = 0; i < 4; ++i) {
            sizes[i] = stream.buffers[i].size;
            strides[i] = stream.buffers[i].stride;
            if (mask & (1u << i)) stride_sum += strides[i];
        }
        const auto plan = plan_stream_capture(mask,uint64_t(vertices.size())*instances,per,sizes,strides,
                                              {stream.written[0],stream.written[1],stream.written[2],stream.written[3]},
                                              host_only);
        stream.primitives_needed += plan.primitives_needed;
        if (!plan.vertex_count) return;
        const uint32_t input_words = regs.ring_stage == RingStage::Geometry ? 8 : 4;
        const size_t batch_capacity = (2u << 20) / std::max<uint64_t>(input_words,stride_sum);
        const size_t max_batch = batch_capacity / per * per;
        if (!max_batch) throw std::invalid_argument("stream capture stride exceeds batch");
        const auto max_vertex = *std::ranges::max_element(vertices);
        for (size_t first = 0; first < plan.vertex_count;) {
            const uint32_t n = std::min<size_t>(plan.vertex_count-first,max_batch);
            std::vector<uint32_t> inputs(size_t(n)*input_words);
            for (uint32_t i = 0; i < n; ++i) {
                auto *row = inputs.data()+size_t(i)*input_words;
                const uint32_t vertex = vertices[(first+i)%vertices.size()], instance = first_instance+(first+i)/vertices.size();
                row[0] = vertex;
                row[1] = regs.step_rates[0] ? instance / regs.step_rates[0] : 0;
                row[2] = regs.step_rates[1] ? instance / regs.step_rates[1] : 0;
                row[3] = instance;
                if (regs.ring_stage == RingStage::Copy) row[0] *= regs.geometry->vertex_stride;
                if (regs.ring_stage == RingStage::Geometry) {
                    const auto stride = regs.geometry->input.stride, slots = regs.primitive_vertices;
                    const uint32_t base = vertex*stride*slots;
                    row[0] = base;
                    row[1] = base+(slots > 1 ? stride : 0);
                    row[2] = regs.primitive_base+vertex;
                    row[3] = base+(slots > 2 ? 2*stride : 0);
                    for (unsigned slot = 3; slot < slots; ++slot) row[slot+1] = base+slot*stride;
                }
            }
            StreamCaptureTarget target{};
            target.active_mask = plan.active_mask;
            target.stride = plan.stride;
            std::array<TextureSpan,4> ranges{};
            std::array<uint8_t *,4> dest{};
            uint32_t total = 0;
            for (unsigned i = 0; i < 4; ++i) {
                target.start[i] = total;
                const uint32_t words = n*target.stride[i];
                if (!words) continue;
                total += words;
                target.written_words[i] = stream.written[i];
                if (host_only & (1u << i)) {
                    if (uint64_t(stream.written[i])+words > stream.emit_flags->size())
                        throw std::invalid_argument("geometry marker range");
                    continue;
                }
                const uint64_t address = uint64_t(stream.buffers[i].addr)+4ull*stream.written[i];
                if (!stream.buffers[i].addr || address+4ull*words > (1ull << 32) ||
                    !(dest[i] = mapped_memory(address,4*words)))
                    throw std::invalid_argument("unmapped stream capture output");
                ranges[i] = {uint32_t(address),4*words};
                target.guest_address[i] = stream.buffers[i].addr;
            }
            flush();
            resources.materialize_stream(ranges);
            std::vector<uint8_t> contents(size_t(total)*4);
            for (unsigned i = 0; i < 4; ++i)
                if (dest[i]) std::memcpy(contents.data()+4*target.start[i],dest[i],ranges[i].size);
            Packet packet;
            std::vector<Packet::TextureUse> capture_textures;
            texture_records(s,true,kernel.recipe.textures,packet,vs_tex_records,capture_textures);
            std::vector<Bindings::Ref> refs;
            for (const auto &texture : capture_textures) {
                r.image_access(texture.view.image,texture.view.range,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                refs.push_back(texture.image);
                if (texture.sampler) refs.push_back(texture.sampler);
            }
            auto &push = packet.push;
            push.compute_stage = stage(s,true,kernel.caps,{},vs_tex_records);
            push.base_vertex = std::bit_cast<int32_t>(regs.base_vertex);
            push.start_instance = regs.start_instance;
            packet.instances = first_instance+instances;
            abi::VsReflection fetch;
            fetch.attribute_semantics = kernel.attribute_semantics;
            fetch_records(r,resources,fetch_inputs,shader_bytes,s,fetch,max_vertex,packet);
            auto in = r.upload_data(std::as_bytes(std::span(inputs)),16);
            auto capture = r.upload_data(std::as_bytes(std::span(contents)),16);
            const auto dispatch = pack_stream_capture_dispatch(mask,n,input_words,in.address,capture.address,target);
            if (!dispatch.recipe.error.empty()) throw std::invalid_argument(dispatch.recipe.error);
            for (const auto &output : dispatch.recipe.publication_ranges) {
                const auto i = output.stream_index;
                if (i >= ranges.size() || output.guest_address != ranges[i].addr ||
                    output.capture_offset_bytes > contents.size() || output.size_bytes > contents.size()-output.capture_offset_bytes ||
                    (dest[i] && output.size_bytes != ranges[i].size))
                    throw std::invalid_argument("stream capture publication range");
            }
            push.job_records = upload(r,std::span(&dispatch.job,1));
            r.retain(program);
            auto cmd = r.bind_compute(refs);
            vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,program->pipeline);
            vkCmdPushConstants(cmd,device.descriptors().compute,Bindings::stages,0,sizeof(push),&push);
            vkCmdDispatch(cmd,dispatch.recipe.group_count[0],dispatch.recipe.group_count[1],dispatch.recipe.group_count[2]);
            auto result = r.readback_storage(capture,contents.size());
            for (const auto &output : dispatch.recipe.publication_ranges) {
                const auto i = output.stream_index;
                auto *data = dest[i];
                if (host_only & (1u << i))
                    data = reinterpret_cast<uint8_t *>(stream.emit_flags->data()+output.cursor_offset_words);
                std::memcpy(data,result.data()+output.capture_offset_bytes,output.size_bytes);
                stream.written[i] += output.cursor_delta_words;
            }
            resources.reload_stream(ranges);
            stream.primitives_written += n/per;
            first += n;
        }
    }

    bool geometry_batch(const State &s, std::span<const uint32_t> vertices, unsigned instance,
                        unsigned first_primitive, unsigned per, Binding input, Binding tail, Binding output) {
        const auto &g = *s.shader_regs->geometry;
        const unsigned primitives = vertices.size()/per, max_emit = g.output.stride/g.vertex_stride;
        State stage = s;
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
        const unsigned head = input.size/(4*input.stride);
        capture_vertices(stage,vertices.first(head),1,1,instance);
        if (es.written[0] != input.size/4) return false;
        if (tail.size) {
            es.buffers[0] = tail;
            es.written[0] = 0;
            capture_vertices(stage,vertices.subspan(head),1,1,instance);
            if (es.written[0] != tail.size/4) return false;
        }

        stage.vertex_shader = g.gs;
        regs.vs_size = g.gs_size;
        stage.fetch_shader = regs.fs_size = regs.vs[16] = 0;
        regs.base_vertex = regs.start_instance = 0;
        regs.ring_stage = RingStage::Geometry;
        regs.primitive_vertices = per;
        regs.primitive_base = first_primitive;
        regs.ring_tail = tail;
        regs.vs_borders = g.borders;
        std::ranges::copy(g.blocks,stage.vertex_blocks);
        std::ranges::copy(g.textures,stage.vertex_textures);
        std::ranges::copy(g.texture_set,stage.vertex_texture_set);
        std::memcpy(stage.vertex_samplers,g.samplers,sizeof(g.samplers));
        stage.vertex_blocks[15] = input;
        StreamOut gs;
        std::vector<uint32_t> markers(size_t(primitives)*max_emit);
        gs.emit_flags = &markers;
        gs.buffers[0] = output;
        gs.buffers[1] = {0,uint32_t(markers.size()*4),max_emit};
        regs.stream_out = &gs;
        std::vector<uint32_t> primitive_ids(primitives);
        std::iota(primitive_ids.begin(),primitive_ids.end(),0);
        capture_vertices(stage,primitive_ids,1,1,0);
        if (!gs.written[1]) return true;
        if (gs.written[1] != markers.size()) return false;

        stage.vertex_shader = s.vertex_shader;
        stage.pixel_shader = s.pixel_shader;
        regs.vs_size = s.shader_regs->vs_size;
        regs.ps_size = s.shader_regs->ps_size;
        regs.vs_borders = s.shader_regs->vs_borders;
        std::ranges::copy(s.vertex_blocks,stage.vertex_blocks);
        std::ranges::copy(s.vertex_textures,stage.vertex_textures);
        std::ranges::copy(s.vertex_texture_set,stage.vertex_texture_set);
        std::memcpy(stage.vertex_samplers,s.vertex_samplers,sizeof(s.vertex_samplers));
        stage.vertex_blocks[15] = output;
        regs.ring_stage = RingStage::Copy;
        regs.ring_tail = {};
        regs.stream_out = s.shader_regs->stream_out;
        constexpr unsigned output_modes[]{1,3,6};
        for (size_t base = 0; base < markers.size(); base += max_emit) {
            unsigned first = 0;
            for (unsigned i = 0; i < max_emit && markers[base+i]; ++i) {
                if (markers[base+i] == 1 && i+1 < max_emit && markers[base+i+1]) continue;
                draw(stage,output_modes[g.primitive],i+1-first,0,0,base+first,1);
                first = i+1;
            }
        }
        return true;
    }

    void draw_geometry(const State &s, uint32_t mode, uint32_t count, uint32_t type,
                       uint32_t address, uint32_t offset, uint32_t instances) {
        const auto &g = *s.shader_regs->geometry;
        const uint32_t per = latte::geometry_arity(mode), in_item = g.input.stride*4, out_item = g.output.stride*4;
        if (!per || !in_item || !out_item || !g.vertex_stride || g.output.stride%g.vertex_stride || g.primitive > 2)
            throw std::invalid_argument("geometry primitive or ring strides");
        const unsigned in_slots = g.input.size/in_item, out_slots = g.output.size/out_item;
        if (in_slots < per || !out_slots) throw std::invalid_argument("geometry ring capacity");
        auto vertices = latte::geometry_vertices(indices_for(nullptr,1,count,type,address,offset,false).data,mode);
        unsigned in_slot = 0, out_slot = 0;
        for (unsigned instance = 0; instance < instances; ++instance) {
            for (size_t first = 0; first < vertices.size();) {
                unsigned primitives = std::min<size_t>({(vertices.size()-first)/per,out_slots-out_slot,
                    std::max(1u,(in_slots-in_slot)/per),(16u << 20)/std::max(per*in_item,out_item)});
                if (!primitives) throw std::invalid_argument("geometry ring batch capacity");
                const unsigned n = primitives*per, head = std::min(n,in_slots-in_slot);
                const Binding input{g.input.addr+in_slot*in_item,head*in_item,g.input.stride};
                const Binding tail{g.input.addr,(n-head)*in_item,g.input.stride};
                const Binding output{g.output.addr+out_slot*out_item,primitives*out_item,g.output.stride};
                if (!geometry_batch(s,std::span(vertices).subspan(first,n),instance,first/per,per,input,tail,output))
                    throw std::invalid_argument("incomplete geometry ring capture");
                first += n;
                in_slot = (in_slot+n)%in_slots;
                out_slot = (out_slot+primitives)%out_slots;
            }
        }
    }

    void draw(const State &s, uint32_t mode, uint32_t count, uint32_t type, uint32_t address,
              uint32_t offset, uint32_t instances) {
        if (!count || !instances || !s.vertex_shader) return;
        auto regs = s.shader_regs;
        if (regs && (regs->geometry || regs->stream_out)) {
            if (address && (count > UINT32_MAX / 4 || !mapped_memory(address,count*((type & 1) ? 4 : 2))))
                throw std::invalid_argument("GX2 compute index range");
            if (regs->geometry && regs->ring_stage == RingStage::None)
                return draw_geometry(s,mode,count,type,address,offset,instances);
            if (regs->stream_out) {
                const uint32_t per = mode == 1 ? 1 : mode <= 3 ? 2 : 3;
                auto vertices = mode <= 6 ? latte::geometry_vertices(indices_for(nullptr,1,count,type,address,offset,false).data,mode)
                                          : indices_for(regs,mode,count,type,address,offset,false).data;
                capture_vertices(s,vertices,per,instances,0);
                if (!regs->stream_out->rasterize) return;
            }
        }
        if (!s.pixel_shader) return;
        auto &prog = program(s);
        if (!prog.vs.error.empty() || !prog.ps.error.empty())
            throw std::invalid_argument(prog.vs.error + prog.ps.error);
        Packet p;
        PipelineState state;
        const bool last = regs && regs->provoking_last;
        state.provoking_last = last && device.provoking_last;
        if (count > UINT32_MAX / 24) throw std::invalid_argument("GX2 index count");
        const bool rectangle = regs && regs->rectangle, points = regs && regs->points;
        const bool guest_indices = address && !rectangle;
        GeometryKey index_key{guest_indices ? address : 0,guest_indices ? count * ((type & 1) ? 4u : 2u) : 0,
                              count,mode,type,offset,uint32_t(rectangle) | (uint32_t(points)<<1) |
                              (uint32_t(last && !device.provoking_last)<<2)};
        auto index = resources.index_data(index_key,[&] {
            return indices_for(regs,mode,count,type,address,offset,last && !device.provoking_last);
        });
        if (!index.count) return;
        state.primitive = topology_class(index.primitive);
        state.remap_z = regs && !regs->zero_to_one;
        state.clamp_z = regs && regs->clip_disabled;
        state.logic = s.logic_op;
        state.sample_shading = prog.ps.reflection.caps.uses_sample_shading;
        state.color_count = p.color_count = p.dynamic.color_count = prog.ps.reflection.attachment_count();
        auto aa = regs ? regs->sample_log2 : 0u;
        if (aa) {
            const auto requested = 1u << std::min(aa,3u);
            for (const auto &output : prog.ps.reflection.outputs) {
                const auto slot = output.guest_cb_slot;
                if (output.index || !s.color_set[slot] || !s.color_write || !(s.channel_masks[slot] & 15)) continue;
                const auto &surface = s.color_buffers[slot].surface;
                if (!surface.aa || !(resources.supported_samples(guest_format(surface.format),VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) & requested))
                    aa = 0;
            }
            if (s.depth_set && (s.depth_test || s.stencil_test) &&
                !(resources.supported_samples(resources.depth_format(),VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) & requested))
                aa = 0;
            if (!aa && latte::count_feature("single-sample attachment fallback",requested) == 1)
                log_line("Vulkan uses single-sample backing for unsupported %ux attachment combination",requested);
        }
        bool any_color_write = false;
        for (const auto &output : prog.ps.reflection.outputs) {
            unsigned i = output.location, slot = output.guest_cb_slot;
            if (output.index || !s.color_set[slot] || !s.color_write || !(s.channel_masks[slot] & 15)) continue;
            const auto &cb = s.color_buffers[slot];
            auto layout = cb.surface;
            if (regs) layout.aa = aa;
            auto target = resources.color(layout,cb.view_mip,cb.view_first_slice,[this] { flush(); });
            bool duplicate = std::any_of(p.colors.begin(),p.colors.begin()+i,[&](const TextureView &v) {
                return v.image == target.image && v.range.baseMipLevel == target.range.baseMipLevel &&
                    v.range.baseArrayLayer == target.range.baseArrayLayer;
            });
            if (duplicate) continue;
            p.colors[i] = std::move(target);
            limit_extent(p,p.colors[i]);
            state.samples = p.colors[i].image->info.samples;
            const auto &b = s.blend[slot];
            auto &c = state.colors[i];
            c.format = guest_format(cb.surface.format);
            c.mask = s.color_write ? s.channel_masks[slot] : 0;
            if (c.mask) any_color_write = true;
            p.dynamic.color_write_mask[i] = c.mask & 0xFu;
            if (s.blend_enable_mask & (1u<<slot)) {
                c.blend_enable = device.optimal_features(c.format) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
                if (slot && c.blend_enable && uses_second_source(b))
                    throw std::invalid_argument("GX2 dual-source blending outside CB0");
                if (c.blend_enable) {
                    c.blend = {b.color_src,b.color_dst,b.color_op,b.separate_alpha ? b.alpha_src : b.color_src,
                               b.separate_alpha ? b.alpha_dst : b.color_dst,b.separate_alpha ? b.alpha_op : b.color_op};
                    p.dynamic.color_blend_enable[i] = VK_TRUE;
                    p.dynamic.color_blend_equation[i] = make_blend_equation(c.blend);
                }
            }
        }
        // The logic op only acts on written color; without one the key must not ask for it.
        if (!any_color_write) state.logic = 0xcc;
        if (state.logic != 0xcc && !device.enabled.logicOp)
            throw std::invalid_argument("unsupported GX2 logic operation or sample shading");
        p.dynamic.logic_op_enable = state.logic != 0xcc;
        p.dynamic.logic_op = make_logic_op(state.logic);
        p.dynamic.depth_clamp = state.clamp_z && device.enabled.depthClamp;
        p.dynamic.provoking_last = state.provoking_last;
        state = canonicalize_pipeline_state(device, state);
        if (s.depth_set && (s.depth_test || s.stencil_test)) {
            auto layout = s.depth_buffer.surface;
            if (regs) layout.aa = aa;
            p.depth = resources.depth(layout,s.depth_buffer.view_first_slice,[this] { flush(); });
            state.depth = state.stencil = p.depth.image->format;
            state.samples = p.depth.image->info.samples;
            limit_extent(p,p.depth);
        }
        if (p.extent.width == UINT32_MAX) return;
        abi::StageData vs{}, ps{};
        ps.alpha[0] = s.alpha_test ? s.alpha_func : 7;
        ps.alpha[1] = s.alpha_ref;
        if (!draw_state(device,s,p,vs)) return;
        p.dynamic.primitive = index.primitive;
        PipelineSlot *slot_ptr = (prog.last_slot && prog.last_state == state) ? prog.last_slot : nullptr;
        if (!slot_ptr) {
            auto &slot = prog.pipelines[state];
            slot.last_used = ++prog.pipeline_epoch;
            if (!slot.future.valid()) {
                if (prog.pipelines.size() > 256) {
                    auto oldest = prog.pipelines.end();
                    for (auto cur = prog.pipelines.begin(); cur != prog.pipelines.end(); ++cur) {
                        if (&cur->second == &slot) continue;
                        if (oldest == prog.pipelines.end() || cur->second.last_used < oldest->second.last_used)
                            oldest = cur;
                    }
                    if (oldest != prog.pipelines.end()) {
                        if (prog.last_slot == &oldest->second) prog.last_slot = nullptr;
                        prog.pipelines.erase(oldest);
                    }
                }
                ++counts.pipelines;
                slot.future = request_pipeline(prog,state);
            }
            prog.last_state = state;
            prog.last_slot = &slot;
            slot_ptr = &slot;
        } else {
            slot_ptr->last_used = ++prog.pipeline_epoch;
        }
        auto &slot = *slot_ptr;
        if (slot.settled && slot.ready) {
            p.ready_pipeline = slot.ready;
        } else {
            p.pipeline = slot.future;
        }
        // A sampled render target, BC block alias or feedback snapshot needs its
        // producer first. Independent uploads populate new immutable images.
        auto samples_pending = [&](const auto &uses, const Texture *textures, const bool *bound) {
            if (pending_writes.empty()) return false;
            return std::any_of(uses.begin(),uses.end(),[&](const abi::TextureUseDesc &use) {
                auto u = use.texture_unit;
                if (!bound[u]) return false;
                for (auto read : surface_spans(textures[u].surface))
                    if (std::ranges::any_of(pending_writes,[=](auto write) { return overlaps(read,write); })) return true;
                return false;
            });
        };
        constexpr size_t max_pending_draws = 1024;
        if (pending.size() >= max_pending_draws ||
            samples_pending(prog.vs.reflection.textures,s.vertex_textures,s.vertex_texture_set) ||
            samples_pending(prog.ps.reflection.textures,s.pixel_textures,s.pixel_texture_set)) flush();
        draw_textures.clear();
        texture_records(s,true,prog.vs.reflection.textures,p,vs_tex_records,draw_textures);
        texture_records(s,false,prog.ps.reflection.textures,p,ps_tex_records,draw_textures);
        p.push.vertex_stage = stage(s,true,prog.vs.reflection.caps,vs,vs_tex_records);
        p.push.fragment_stage = stage(s,false,prog.ps.reflection.caps,ps,ps_tex_records);
        p.push.base_vertex = regs ? std::bit_cast<int32_t>(regs->base_vertex) : 0;
        p.push.start_instance = regs ? regs->start_instance : 0;
        p.instances = instances;
        fetch_records(r,resources,fetch_inputs,shader_bytes,s,prog.vs.reflection,index.max_vertex,p);
        p.indices = std::move(index.upload);
        p.count = index.count;
        if (!slot.settled) {
            if (sync) {
                if (slot.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                    SchedUnlockGuard unlock;
                    slot.future.wait();
                }
                auto choice = slot.future.get();
                auto ready = choice->get();
                if (choice->is_settled()) {
                    slot.ready = std::move(ready);
                    slot.settled = true;
                    p.ready_pipeline = slot.ready;
                    p.pipeline = {};
                }
            } else if (slot.future.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
                ++counts.deferred;
            } else {
                try {
                    auto choice = slot.future.get();
                    auto ready = choice->get();
                    if (choice->is_settled()) {
                        slot.ready = std::move(ready);
                        slot.settled = true;
                        p.ready_pipeline = slot.ready;
                        p.pipeline = {};
                    }
                } catch (...) {
                    // Leave future on packet so issue() reports the failure as before.
                }
            }
        }
        auto note_write = [&](const Surface &surface) {
            for (auto span : surface_spans(surface)) {
                if (span.size && std::ranges::none_of(pending_writes,[=](auto previous) {
                    return previous.addr == span.addr && previous.size == span.size;
                })) pending_writes.push_back(span);
            }
        };
        for (const auto &output : prog.ps.reflection.outputs) {
            if (output.index || !p.colors[output.location].image) continue;
            const auto &buffer = s.color_buffers[output.guest_cb_slot];
            resources.written(buffer.surface,buffer.view_mip,buffer.view_first_slice);
            note_write(buffer.surface);
        }
        const auto stencil_writes = [](const VkStencilOpState &stencil) {
            return stencil.writeMask && (stencil.failOp || stencil.passOp || stencil.depthFailOp);
        };
        if (p.depth.image && ((p.dynamic.depth_test && p.dynamic.depth_write) ||
            (p.dynamic.stencil_test && (stencil_writes(p.dynamic.front) || stencil_writes(p.dynamic.back))))) {
            const auto &buffer = s.depth_buffer;
            resources.written(buffer.surface,0,buffer.view_first_slice,true);
            note_write(buffer.surface);
        }
        p.tex_first = uint32_t(pending_textures.size());
        p.tex_count = uint32_t(draw_textures.size());
        for (auto &tu : draw_textures) pending_textures.push_back(std::move(tu));
        draw_textures.clear();
        pending.push_back(std::move(p));
    }
};

void set_sched_lock_hooks(SchedLockHooks hooks) {
    g_sched_relock_raw.store(hooks.relock_raw, std::memory_order_release);
    g_sched_unlock_raw.store(hooks.unlock_raw, std::memory_order_release);
}
SchedLockHooks sched_lock_hooks() {
    return {g_sched_unlock_raw.load(std::memory_order_acquire),
            g_sched_relock_raw.load(std::memory_order_acquire)};
}

Raster::Raster(Device &device, Recorder &r, Resources &resources,uint64_t title)
    : impl(std::make_unique<Impl>(device,r,resources,title)) {}
Raster::~Raster() = default;
void Raster::flush() { impl->flush(); }
void Raster::maybe_save_caches() { impl->maybe_save_caches(); }
std::optional<uint64_t> Raster::sample_occlusion(bool begin) { return impl->sample_occlusion(begin); }
void Raster::reset_occlusion() { impl->reset_occlusion(); }
Raster::Counts Raster::take_counts() { return std::exchange(impl->counts,{}); }
void Raster::draw(const State &s, uint32_t mode, uint32_t count, uint32_t type, uint32_t address, uint32_t offset, uint32_t instances) {
    try { impl->draw(s,mode,count,type,address,offset,instances); }
    catch (const std::invalid_argument &e) {
        if (latte::count_feature(e.what()) == 1) log_line("Vulkan unsupported draw: %s",e.what());
    }
}
}
