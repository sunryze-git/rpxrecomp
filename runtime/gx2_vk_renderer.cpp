#include "gx2_vk_raster.h"
#include "gx2_frame_stats.h"
#include "gx2_vk_scan.h"
#include "gx2_vk_scale.h"
#include "latte_stats.h"
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>

namespace gx2::vk {
namespace {
struct Context {
    Recorder recorder;
    Resources resources;
    Raster raster;
    Display::Producer scans;
    void (*publish_work)(){};
    std::array<ImagePtr, 2> resolved_pool, scan_pool;
    Context(display::Graphics graphics, Process &process)
        : recorder(graphics.device), resources(graphics.device, recorder, process.mem),
          raster(graphics.device,recorder,resources,process.bundle ? process.bundle->title_id : 0),
          scans(graphics.display, recorder, process) {
        if (std::getenv("RECOMP_LATTE_FRAME_STATS")) recorder.enable_timings();
    }
};

void capture(Recorder &recorder, const ImagePtr &image, const char *path) {
    if (!image) throw std::runtime_error(std::string("missing scan for ") + path);
    auto bytes = recorder.readback(image);
    // Physical TV/DRC displays ignore scanout alpha (XRGB8888); keep captured PNGs opaque.
    for (size_t i = 3; i < bytes.size(); i += 4) bytes[i] = 255;
    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface(
        SDL_CreateSurfaceFrom(image->extent.width, image->extent.height, SDL_PIXELFORMAT_RGBA32,
                              bytes.data(), image->extent.width * 4), SDL_DestroySurface);
    if (!surface || !SDL_SavePNG(surface.get(), path)) throw std::runtime_error(SDL_GetError());
    log_line("wrote %s (%ux%u)", path, image->extent.width, image->extent.height);
}

std::deque<uint32_t> capture_frames() {
    const char *value = getenv("RECOMP_GX2_SHOT");
    std::deque<uint32_t> frames;
    if (!value || !*value) return frames;
    const char *end = value + std::strlen(value);
    while (value != end) {
        uint32_t frame;
        auto [next,ec] = std::from_chars(value,end,frame);
        if (ec != std::errc{} || (!frames.empty() && frame <= frames.back()) ||
            (next != end && (*next != ',' || next+1 == end)))
            throw std::invalid_argument("RECOMP_GX2_SHOT expects increasing comma-separated frame numbers");
        frames.push_back(frame);
        value = next == end ? end : next+1;
    }
    return frames;
}

class Renderer final : public Backend {
    struct RenderGuard {
        std::recursive_mutex &lock;
        guest_clock::PauseGuard clock_pause;
        bool locked = false;
        explicit RenderGuard(std::recursive_mutex &m) : lock(m) {
            if (!lock.try_lock()) {
                auto hooks = sched_lock_hooks();
                bool had = hooks.unlock_raw ? hooks.unlock_raw() : false;
                lock.lock();
                if (had && hooks.relock_raw) hooks.relock_raw(true);
            }
            locked = true;
        }
        void unlock() {
            if (locked) {
                lock.unlock();
                locked = false;
                clock_pause.release();
            }
        }
        ~RenderGuard() { unlock(); }
        RenderGuard(const RenderGuard &) = delete;
        RenderGuard &operator=(const RenderGuard &) = delete;
    };
    std::recursive_mutex render_lock;
    display::Graphics graphics = display::open_vulkan();
    std::map<Process *, std::unique_ptr<Context>> processes;
    Process *last_process{};
    Context *last_context{};
    struct Bucket {
        uint32_t address, bytes;
        std::vector<Resources::MultisampleBacking> backings;
    };
    std::optional<Bucket> bucket;
    bool shutdown_drained{};
    uint32_t frame{}, draws{};
    const bool stats = std::getenv("RECOMP_LATTE_FRAME_STATS");
    uint64_t draw_ns{}, last_swap_cpu{};
    std::thread::id last_swap_tid{};
    static uint64_t thread_time() {
        timespec t{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);
        return uint64_t(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
    }
    std::deque<uint32_t> shots = capture_frames();
    struct Tap { int x, y; unsigned frame; };
    struct Press { unsigned mask, frame; };
    std::vector<Tap> taps;
    std::vector<Press> presses;
    bool tapping{};
    uint64_t last_flip{};
    uint64_t last_pause_gen = guest_pause_generation();

    Context &context() {
        auto &p = current_process();
        // invalidate() and drain() can move the recorder to another thread, so check its owner.
        if (last_process == &p && last_context && last_context->recorder.is_owner_thread()) return *last_context;
        auto &c = processes[&p];
        if (!c) c = std::make_unique<Context>(graphics, p);
        if (!c->recorder.is_owner_thread())
            c->recorder.enter_guest_thread([&] { c->raster.flush(); });
        last_process = &p;
        last_context = c.get();
        return *c;
    }
    void drain() {
        const auto &live = ::processes();
        for (auto &[process,c] : processes) {
            const bool mapped = std::find(live.begin(),live.end(),process) != live.end() && process->mem;
            if (mapped) {
                ProcessScope scope(process);
                c->recorder.enter_guest_thread([&] { c->raster.flush(); });
                c->raster.flush();
                c->recorder.finish(true);
                if (c->publish_work) c->publish_work();
            } else {
                c->resources.detach_watches();
                c->recorder.enter_guest_thread([] {});
                c->recorder.finish(true);
            }
        }
    }
    ImagePtr clear_target(Context &c, const TextureView &view, bool discard) {
        const auto scale = render_scale();
        const auto mip = view.range.baseMipLevel;
        const VkExtent2D extent{view.image->extent.width >> mip, view.image->extent.height >> mip};
        if (!scale_size(extent, scale) || !scales(graphics.device, *view.image, scale)) return view.image;
        auto copy = scaled_target(graphics.device, c.recorder, view.image, view.range, scale, discard);
        scaled_drawn(view.image, view.range);
        return copy;
    }
    void clear_depth_plane(Context &c, const Surface &surface, uint32_t layer, float depth, uint32_t stencil, uint32_t mode) {
        auto layout = surface;
        if (!(c.resources.supported_samples(c.resources.depth_format(),VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) &
              (1u << std::min(uint32_t(layout.aa),3u)))) layout.aa = 0;
        const uint32_t base_fmt = layout.format & 63;
        const bool full_clear = (mode & 3) == 3 || ((mode & 1) && (base_fmt == 5 || base_fmt == 0x0E));
        auto view = c.resources.depth(layout, layer, {}, full_clear);
        auto image = clear_target(c, view, (mode & 3) == 3);
        c.recorder.image_access(image,view.range,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_PIPELINE_STAGE_2_CLEAR_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
        view.range.aspectMask = ((mode & 1) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | ((mode & 2) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        VkClearDepthStencilValue value{std::isnan(depth) ? 0.f : std::clamp(depth,0.f,1.f),stencil};
        vkCmdClearDepthStencilImage(c.recorder.commands(),image->handle,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    &value,1,&view.range);
        c.resources.written(surface,0,layer,true);
    }
    void script_input() {
        bool touched = false;
        for (const auto &t : taps) {
            if (frame < t.frame || frame - t.frame >= 8) continue;
            g_input.touch_x = t.x * 1280 / 854;
            g_input.touch_y = t.y * 720 / 480;
            touched = true;
        }
        if (tapping || touched) g_input.touched = touched;
        tapping = touched;
        for (const auto &p : presses) {
            if (frame == p.frame) g_input.buttons |= p.mask;
            if (frame == p.frame + 8) g_input.buttons &= ~p.mask;
        }
    }
public:
    Renderer() {
        for (auto arg = getenv("RECOMP_TAP"); arg && *arg;) {
            Tap t{};
            if (sscanf(arg, "%d,%d,%u", &t.x, &t.y, &t.frame) == 3) taps.push_back(t);
            arg = strchr(arg, ';');
            if (arg) ++arg;
        }
        for (auto arg = getenv("RECOMP_PRESS"); arg && *arg;) {
            Press p{};
            if (sscanf(arg, "%x,%u", &p.mask, &p.frame) == 2) presses.push_back(p);
            arg = strchr(arg, ';');
            if (arg) ++arg;
        }
    }
    ~Renderer() override {
        RenderGuard guard(render_lock);
        prepare_shutdown();
        bucket.reset();
        last_process = nullptr;
        last_context = nullptr;
        processes.clear();
        display::close();
    }
    void prepare_shutdown() override {
        RenderGuard guard(render_lock);
        if (std::exchange(shutdown_drained,true)) return;
        try { drain(); }
        catch (const std::exception &e) { log_line("Vulkan shutdown drain failed: %s",e.what()); }
    }
    void prepare_startup() override {
        RenderGuard guard(render_lock);
        context();
    }
    void draw(const State &s, uint32_t mode, uint32_t count, uint32_t type, uint32_t index,
              uint32_t offset, uint32_t instances) override {
        RenderGuard guard(render_lock);
        ++draws;
        const bool measure = stats || frame_stats.enabled.load(std::memory_order_relaxed);
        const uint64_t start = measure ? SDL_GetTicksNS() : 0;
        context().raster.draw(s, mode, count, type, index, offset, instances);
        if (measure) draw_ns += SDL_GetTicksNS() - start;
    }
    void clear_color(uint32_t buffer, const float rgba[4]) override {
        RenderGuard guard(render_lock);
        if (!buffer) return;
        const auto &cb = *host<ColorBuffer>(buffer);
        if (!cb.surface.image) return;
        auto &c = context();
        c.raster.flush();
        auto target = c.resources.color(cb.surface, cb.view_mip, cb.view_first_slice, {}, true);
        auto image = clear_target(c, target, true);
        c.recorder.image_access(image, target.range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkClearColorValue value{};
        for (unsigned n = 0; n < 4; ++n) {
            switch (numeric_class(target.image->format)) {
            case abi::NumericClass::Float: value.float32[n] = rgba[n]; break;
            case abi::NumericClass::UInt: value.uint32[n] = static_cast<uint32_t>(rgba[n]); break;
            case abi::NumericClass::SInt: value.int32[n] = static_cast<int32_t>(rgba[n]); break;
            }
        }
        vkCmdClearColorImage(c.recorder.commands(), image->handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &target.range);
        c.resources.written(cb.surface,cb.view_mip,cb.view_first_slice);
    }
    void clear_depth(uint32_t buffer, float depth, uint32_t stencil, uint32_t mode) override {
        RenderGuard guard(render_lock);
        if (!buffer || !(mode & 3)) return;
        const auto &db = *host<DepthBuffer>(buffer);
        if (!db.surface.image || db.view_first_slice >= db.surface.depth) return;
        auto &c = context();
        c.raster.flush();
        clear_depth_plane(c,db.surface,db.view_first_slice,depth,stencil,mode);
    }
    void clear_depth_words(const Surface &s, uint32_t word, uint32_t layer) override {
        RenderGuard guard(render_lock);
        const auto span = Resources::depth_word_span(s,layer);
        if (!span.size) return;
        auto *dest = mapped_memory(span.addr,span.size);
        if (!dest) return;
        auto &c = context();
        c.raster.flush();
        clear_depth_plane(c,s,layer,std::bit_cast<float>(word),0,1);
        c.resources.prepare_depth_words(s,span);
        const size_t bytes = span.size;
        if (word == (word & 0xff) * 0x01010101u) {
            std::memset(dest,int(word & 0xff),bytes);
        } else {
            const uint64_t pair = uint64_t(word) << 32 | word;
            size_t offset = 0;
            for (; offset + 8 <= bytes; offset += 8) std::memcpy(dest+offset,&pair,8);
            if (offset < bytes) std::memcpy(dest+offset,&word,4);
        }
        c.resources.depth_words_written(s,word,layer);
    }
    bool copy_depth(const Surface &from, uint32_t src_layer, const Surface &to, uint32_t dst_layer,
                    uint32_t mode, const std::array<uint32_t,4> &rect) override {
        RenderGuard guard(render_lock);
        auto &c = context();
        c.raster.flush();
        return c.resources.copy_depth(from,src_layer,to,dst_layer,mode,rect);
    }
    bool resolve_color(const Surface &from, const Surface &to, uint32_t width, uint32_t height) override {
        RenderGuard guard(render_lock);
        auto &c = context();
        c.raster.flush();
        return c.resources.resolve_color(from,to,{width,height});
    }
    void copy_to_scan(uint32_t buffer, uint32_t target) override {
        RenderGuard guard(render_lock);
        display::Output output;
        if (!buffer || !scan_target_output(target, output)) return;
        const auto &s = host<ColorBuffer>(buffer)->surface;
        scan_surface(s, output, s.width, s.height);
    }
    void scan_surface(const Surface &s, display::Output output, uint32_t width, uint32_t height, bool cpu = false) override {
        RenderGuard guard(render_lock);
        if (!s.image || !width || !height) return;
        auto &c = context();
        c.raster.flush();
        if (cpu) c.resources.guest_changed(s.image,s.image_size,0,0,true);
        auto source = cpu ? ImagePtr{} : c.resources.drawn_color(s);
        if (!source) source = upload_scan(graphics.device, c.recorder, s, {width, height});
        if (width > source->extent.width || height > source->extent.height)
            throw std::invalid_argument("scan exceeds its backing image");
        const VkExtent2D native{width, height};
        if (auto scaled = scaled_source(source, {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1})) {
            const auto extent = scale_extent(native, source->scaled->scale);
            width = extent.width;
            height = extent.height;
            source = std::move(scaled);
        }
        const size_t out_idx = output == display::kDrc ? 1 : 0;
        if (source->info.samples != VK_SAMPLE_COUNT_1_BIT) {
            auto &pooled = c.resolved_pool[out_idx];
            if (!pooled || pooled.use_count() > 1 || pooled->extent.width != width ||
                pooled->extent.height != height || pooled->format != source->format)
                pooled = std::make_shared<Image>(graphics.device,VkExtent2D{width,height},source->format);
            c.recorder.resolve_color(source,pooled,{width,height});
            source = pooled;
        }
        if (source->format != VK_FORMAT_R8G8B8A8_UNORM || source->extent.width != width || source->extent.height != height) {
            auto &scan = c.scan_pool[out_idx];
            if (!scan || scan.use_count() > 1 || scan->extent.width != width ||
                scan->extent.height != height || scan->format != VK_FORMAT_R8G8B8A8_UNORM)
                scan = std::make_shared<Image>(graphics.device, VkExtent2D{width, height});
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            const auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            c.recorder.queue_image_access(source, range, src, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            c.recorder.image_access(scan, range, dst, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            if (source->format == VK_FORMAT_R8G8B8A8_UNORM || source->format == VK_FORMAT_R8G8B8A8_SRGB) {
                VkImageCopy copy{layer, {}, layer, {}, {width,height,1}};
                vkCmdCopyImage(c.recorder.commands(), source->handle, src, scan->handle, dst, 1, &copy);
            } else {
                VkImageBlit copy{layer, {{},{int(width),int(height),1}}, layer, {{},{int(width),int(height),1}}};
                vkCmdBlitImage(c.recorder.commands(), source->handle, src, scan->handle, dst, 1, &copy, VK_FILTER_NEAREST);
            }
            source = scan;
        }
        c.scans.copy_scan(output, source, native);
    }
    void store_surface(const Surface &s) override {
        RenderGuard guard(render_lock);
        auto &c = context();
        c.raster.flush();
        c.resources.store_surface(s);
    }
    void store_surfaces(uint32_t address, uint32_t bytes) override {
        RenderGuard guard(render_lock);
        if (!processes.contains(&current_process())) return;
        auto &c = context();
        c.raster.flush();
        c.recorder.finish(true);
        if (c.publish_work) c.publish_work();
        bucket = Bucket{address,bytes,c.resources.store_surfaces(address,bytes)};
    }
    uint64_t submit_work(bool wait) override {
        RenderGuard guard(render_lock);
        if (!processes.contains(&current_process())) return 0;
        auto &c = context();
        c.raster.flush();
        return c.recorder.finish(wait);
    }
    uint64_t completed_work() override { return graphics.device.completed(); }
    std::optional<uint64_t> sample_occlusion(bool begin) override {
        RenderGuard guard(render_lock);
        return context().raster.sample_occlusion(begin);
    }
    std::optional<OcclusionSample> queue_occlusion(bool begin) override {
        RenderGuard guard(render_lock);
        return context().raster.queue_occlusion(begin);
    }
    void reset_occlusion() override {
        RenderGuard guard(render_lock);
        context().raster.reset_occlusion();
    }
    void set_work_publisher(void (*publish)()) override {
        RenderGuard guard(render_lock);
        context().publish_work = publish;
    }
    void discard_surfaces(uint32_t address, uint32_t bytes) override {
        RenderGuard guard(render_lock);
        auto &c = context();
        c.raster.flush();
        c.resources.bucket_acquired(address,bytes);
    }
    std::vector<Surface> acquire_surfaces(uint32_t address, uint32_t bytes) override {
        RenderGuard guard(render_lock);
        discard_surfaces(address,bytes);
        if (!bucket || bucket->address != address || bucket->bytes != bytes) return {};
        auto backings = std::move(bucket->backings);
        bucket.reset();
        return context().resources.import_surfaces(std::move(backings));
    }
    void release_process(Process &process) override {
        RenderGuard guard(render_lock);
        auto it = processes.find(&process);
        if (it == processes.end()) return;
        auto &c = *it->second;
        if (process.mem) {
            ProcessScope scope(&process);
            c.recorder.enter_guest_thread([&] { c.raster.flush(); });
            c.raster.flush();
            c.recorder.finish(true);
        } else {
            c.resources.detach_watches();
            c.recorder.enter_guest_thread([] {});
            c.recorder.finish(true);
        }
        c.resources.detach_watches();
        if (last_process == &process) {
            last_process = nullptr;
            last_context = nullptr;
        }
        processes.erase(it);
    }
    void copy_surface(uint32_t src, uint32_t src_mip, uint32_t src_layer,
                      uint32_t dst, uint32_t dst_mip, uint32_t dst_layer) override {
        RenderGuard guard(render_lock);
        if (!src || !dst) return;
        const auto &from = *host<Surface>(src), &to = *host<Surface>(dst);
        if (!to.image) return;
        auto &c = context();
        if (c.resources.drawn_color(from) || c.resources.drawn_color(to)) c.raster.flush();
        const bool copied = c.resources.copy_surface(from,src_mip,src_layer,to,dst_mip,dst_layer);
        const uint32_t keep = copied ? uint32_t(to.image) : 0;
        if (!dst_mip) c.resources.guest_changed(to.image,to.image_size,keep);
        else if (to.mipmaps && to.mipmap_size) c.resources.guest_changed(to.mipmaps,to.mipmap_size,keep);
    }
    void invalidate(uint32_t mode, uint32_t address, uint32_t size) override {
        RenderGuard guard(render_lock);
        if (!(mode & (kInvalidateTexture | kInvalidateCpu))) return;
        auto it = processes.find(&current_process());
        if (it == processes.end()) return;
        auto &c = *it->second;
        c.resources.guest_changed(address,size,0,0,(mode & kInvalidateCpu) && size && size != UINT32_MAX,[&] {
            c.recorder.enter_guest_thread([&] { c.raster.flush(); });
            c.raster.flush();
        });
    }
    void invalidate_texture_cache() override {
        RenderGuard guard(render_lock);
        auto it = processes.find(&current_process());
        if (it != processes.end()) it->second->resources.invalidate(0,0);
    }
    void begin_batch() override {
        RenderGuard guard(render_lock);
        if (auto it = processes.find(&current_process()); it != processes.end())
            it->second->resources.begin_batch();
    }
    void end_batch() override {
        RenderGuard guard(render_lock);
        if (auto it = processes.find(&current_process()); it != processes.end())
            it->second->resources.end_batch();
    }
    void bump_batch() override {
        RenderGuard guard(render_lock);
        if (auto it = processes.find(&current_process()); it != processes.end())
            it->second->resources.bump_batch();
    }
    std::vector<uint8_t> read_image(const display::Image &image) override {
        RenderGuard guard(render_lock);
        if (!image.texture) return {};
        auto &c = context();
        c.raster.flush();
        if (image.width != image.texture->extent.width || image.height != image.texture->extent.height) {
            auto native = std::make_shared<Image>(graphics.device, VkExtent2D{image.width, image.height});
            c.recorder.blit(image.texture, native, {{}, native->extent});
            return c.recorder.readback(native);
        }
        return c.recorder.readback(image.texture);
    }
    void swap() override {
        RenderGuard guard(render_lock);
        auto &c = context();
        c.raster.flush();
        auto shown = c.scans.flip();
        display::frame_ready();
        const auto now = SDL_GetTicksNS();
        const auto cur_tid = std::this_thread::get_id();
        const bool measure = stats || frame_stats.enabled.load(std::memory_order_relaxed);
        uint64_t frame_cpu_ns = 0;
        if (measure) {
            const uint64_t cpu_now = thread_time();
            if (last_swap_cpu && cur_tid == last_swap_tid) frame_cpu_ns = cpu_now - last_swap_cpu;
            last_swap_cpu = cpu_now;
            last_swap_tid = cur_tid;
        } else {
            last_swap_cpu = 0;
        }
        const auto counts = c.raster.take_counts();
        const auto activity = c.recorder.take_activity();
        const auto invalidates = c.resources.take_invalidations();
        const uint64_t pause_gen = guest_pause_generation();
        const bool after_pause = pause_gen != last_pause_gen;
        last_pause_gen = pause_gen;
        if (frame_stats.enabled.load(std::memory_order_relaxed) && !after_pause)
            frame_stats.record(now - last_flip, draws, frame_cpu_ns, draw_ns,
                               activity.wait_ns, activity.readback_wait_ns, activity.submissions,
                               counts.stages, counts.pipelines, counts.deferred);
        if (stats)
            log_line("Latte frame %u draws=%u interval=%.3f cpu=%.3f draw=%.3f gpu=%.3f programs=%llu pipelines=%llu stages=%llu pending=0 deferred=%llu flushes=%llu flush=%.3f submits=%llu submit=%.3f wait=%.3f readback=%.3f upload_bytes=%llu readback_bytes=%llu invalidates=%llu invalidate_ms=%.3f hashed_bytes=%llu invalidate_bytes=%llu invalidate_scans=%llu watch_bytes=%llu baseline_bytes=%llu gpu_batches=%llu cached_pipelines=%llu shader_wait=%.3f", frame, draws,
                     last_flip ? (now - last_flip) / 1e6 : 0., frame_cpu_ns / 1e6, draw_ns / 1e6,
                     activity.gpu_ms,
                     (unsigned long long)counts.programs,(unsigned long long)counts.pipelines,
                     (unsigned long long)counts.stages,(unsigned long long)counts.deferred,
                     (unsigned long long)counts.flushes,counts.flush_ns / 1e6,
                     (unsigned long long)activity.submissions,activity.submit_ns / 1e6,activity.wait_ns / 1e6,
                     activity.readback_wait_ns / 1e6,(unsigned long long)activity.upload_bytes,
                     (unsigned long long)activity.readback_bytes,(unsigned long long)invalidates.calls,
                     invalidates.elapsed_ns / 1e6,(unsigned long long)invalidates.target_bytes,
                     (unsigned long long)invalidates.requested_bytes,(unsigned long long)invalidates.scans,
                     (unsigned long long)invalidates.watch_bytes,(unsigned long long)invalidates.baseline_bytes,
                     (unsigned long long)activity.gpu_batches,(unsigned long long)counts.cached,
                     counts.shader_wait_ns / 1e6);
        last_flip = now;
        if (!shots.empty() && frame == shots.front()) {
            shots.pop_front();
            auto prefix = shots.empty() ? std::string("shot_") : "shot_" + std::to_string(frame) + "_";
            capture(c.recorder, shown.images[display::kTv], shot_output_path(prefix + "tv.png").c_str());
            capture(c.recorder, shown.images[display::kDrc], shot_output_path(prefix + "drc.png").c_str());
            if (shots.empty()) {
                guard.unlock();
                display::quit(0);
                return;
            }
        }
        draws = 0;
        draw_ns = 0;
        c.resources.next_frame();
        if (((frame + 1) % 120) == 0) c.raster.maybe_save_caches();
        const uint32_t next_frame = ++frame;
        script_input();
        guard.unlock();
        frame_reached(next_frame);
    }
};
}
}

gx2::Backend *gx2::create_gpu_backend() { return new gx2::vk::Renderer(); }
