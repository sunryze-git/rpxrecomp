#include "frame_timeline.h"
#include "gx2_vk_raster.h"
#include "gx2_vk_prewarm.h"
#include "gx2_frame_stats.h"
#include "gx2_vk_debug.h"
#include "import_trace.h"
#include "gx2_vk_scan.h"
#include "gx2_vk_scale.h"
#include "render_lock.h"
#include "latte_stats.h"
#include "pad_script.h"
#include <bit>
#include <charconv>
#include <cmath>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace gx2::vk {
namespace {
struct Context {
    Recorder recorder;
    Resources resources;
    Raster raster;
    Display::Producer scans;
    void (*publish_work)(){};
    std::array<ImagePtr, 2> resolved_pool, upload_pool;
    std::vector<uint8_t> scan_rows;
    Context(display::Graphics graphics, Process &process)
        : recorder(graphics.device), resources(graphics.device, recorder, process.mem),
          raster(graphics.device,recorder,resources,process.bundle ? process.bundle->title_id : 0),
          scans(graphics.display, recorder, process) {
        if (g_import_trace || std::getenv("RECOMP_LATTE_FRAME_STATS")) recorder.enable_timings();
    }
};

// A scan capture copies the image now and writes its PNG once the copy retires.
struct Capture {
    std::shared_ptr<PendingReadback> pixels;
    VkExtent2D extent;
    std::string path;
};

Capture capture(Recorder &recorder, const ImagePtr &image, std::string path) {
    if (!image) throw std::runtime_error("missing scan for " + path);
    return {recorder.readback_async(image, ReadbackReason::Capture), image->extent, std::move(path)};
}

void write_capture(Capture &shot) {
    auto bytes = shot.pixels->take();
    // Physical TV/DRC displays ignore scanout alpha (XRGB8888); keep captured PNGs opaque.
    for (size_t i = 3; i < bytes.size(); i += 4) bytes[i] = 255;
    const auto [width, height] = shot.extent;
    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> surface(
        SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_RGBA32, bytes.data(), width * 4), SDL_DestroySurface);
    if (!surface || !SDL_SavePNG(surface.get(), shot.path.c_str())) throw std::runtime_error(SDL_GetError());
    log_line("wrote %s (%ux%u)", shot.path.c_str(), width, height);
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
        RenderLock &lock;
        guest_clock::PauseGuard clock_pause;
        bool locked = false;
        explicit RenderGuard(RenderLock &m) : lock(m) {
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
    RenderLock render_lock;
    static display::Graphics open_graphics() {
        if (!tls_process || !tls_process->bundle) return display::open_vulkan();
        return display::open_vulkan([title = tls_process->bundle->title_id](Device &device) {
            PipelineArchive::prefetch(device, title);
        });
    }
    display::Graphics graphics = open_graphics();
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
    const bool stats = frame_timeline::enabled;
    uint64_t last_guest_cpu{}, last_process_cpu{};
    uint64_t draw_ns{}, last_swap_cpu{};
    std::thread::id last_swap_tid{};
#ifdef _WIN32
    ULONG64 last_swap_cycles{};
#endif
    static uint64_t thread_time() {
        timespec t{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);
        return uint64_t(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
    }
    std::deque<uint32_t> shots = capture_frames();
    std::deque<Capture> captures;
    void write_captures(bool wait) {
        while (!captures.empty() && (wait || captures.front().pixels->ready())) {
            auto shot = std::move(captures.front());
            captures.pop_front();
            write_capture(shot);
        }
    }
    struct Tap { int x, y; unsigned frame; };
    struct Press { unsigned mask, frame; };
    std::vector<Tap> taps;
    std::vector<Press> presses;
    display::pad::Script pad_script{getenv("RECOMP_STICKS"), getenv("RECOMP_MOTION")};
    bool tapping{};
    uint64_t last_flip{};
    uint64_t last_pause_gen = guest_pause_generation();

    Context *existing_context() {
        auto *process = &current_process();
        if (last_process == process && last_context) return last_context;
        auto it = processes.find(process);
        if (it == processes.end()) return nullptr;
        last_process = process;
        last_context = it->second.get();
        return last_context;
    }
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
    void script_input() {
        pad_script.apply(g_input.controller, frame);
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
        pad_script.apply(g_input.controller, 0);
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
        try { write_captures(true); }
        catch (const std::exception &e) { log_line("Vulkan capture failed: %s",e.what()); }
        captures.clear();
    }
    void prepare_startup() override {
        RenderGuard guard(render_lock);
        context();
    }
    void run_batch(const std::function<void()> &commands) override {
        RenderGuard guard(render_lock);
        commands();
    }
    std::weak_ptr<DisplayListTracker> display_list_tracker() override {
        RenderGuard guard(render_lock);
        return context().resources.display_list_tracker(render_lock);
    }
    void draw(const State &s, uint32_t mode, uint32_t count, uint32_t type, uint32_t index,
              uint32_t offset, uint32_t instances, std::span<const uint8_t> immediate) override {
        RenderGuard guard(render_lock);
        const bool masked = draw_masked(draws++);
        const bool measure = stats || g_import_trace || frame_stats.enabled.load(std::memory_order_relaxed);
        const uint64_t start = measure ? SDL_GetTicksNS() : 0;
        context().raster.draw(s, mode, count, type, index, offset, instances, masked, immediate);
        if (measure) draw_ns += SDL_GetTicksNS() - start;
    }
    void clear_color(uint32_t buffer, const float rgba[4]) override {
        RenderGuard guard(render_lock);
        ColorBuffer cb;
        if (!buffer || !load_surface(buffer, cb) || !cb.surface.image) return;
        context().raster.clear_color(cb.surface, cb.view_mip, cb.view_first_slice, rgba);
    }
    void clear_depth(uint32_t buffer, float depth, uint32_t stencil, uint32_t mode) override {
        RenderGuard guard(render_lock);
        DepthBuffer db;
        if (!buffer || !(mode & 3) || !load_surface(buffer, db)) return;
        if (!db.surface.image || db.view_first_slice >= db.surface.depth) return;
        context().raster.clear_depth(db.surface, db.view_first_slice, depth, stencil, mode);
    }
    void clear_depth_words(const Surface &s, uint32_t word, uint32_t layer) override {
        RenderGuard guard(render_lock);
        const auto span = Resources::depth_word_span(s,layer);
        if (!span.size) return;
        if (!mapped_memory(span.addr,span.size)) return;
        auto &c = context();
        // The guest words change now, so the clear may not wait behind queued draws.
        c.raster.flush();
        c.raster.clear_depth(s,layer,std::bit_cast<float>(word),0,1);
        c.resources.depth_words_written(s,word,layer,c.resources.fill_depth_words(s,span,word));
    }
    bool clear_depth_surface(const Surface &s, uint32_t layer, float depth, uint32_t stencil, uint32_t mode) override {
        RenderGuard guard(render_lock);
        if (!s.image || layer >= s.depth || !(mode & 3)) return false;
        auto &c = context();
        if (c.raster.has_open_queries()) return false;
        c.raster.clear_depth(s,layer,depth,stencil,mode);
        return true;
    }
    bool copy_depth(const Surface &from, uint32_t src_layer, const Surface &to, uint32_t dst_layer,
                    uint32_t mode, const std::array<uint32_t,4> &rect) override {
        RenderGuard guard(render_lock);
        NoReadbackScope gpu_only(gpu_readbacks());
        auto &c = context();
        c.raster.flush();
        return c.resources.copy_depth(from,src_layer,to,dst_layer,mode,rect);
    }
    bool resolve_color(const Surface &from, const Surface &to, uint32_t width, uint32_t height) override {
        RenderGuard guard(render_lock);
        return context().raster.resolve_color(from,to,{width,height});
    }
    void copy_to_scan(uint32_t buffer, uint32_t target) override {
        RenderGuard guard(render_lock);
        display::Output output;
        ColorBuffer cb;
        if (!buffer || !scan_target_output(target, output) || !load_surface(buffer, cb)) return;
        scan_surface(cb.surface, output, cb.surface.width, cb.surface.height);
    }
    void scan_surface(const Surface &s, display::Output output, uint32_t width, uint32_t height, bool cpu = false) override {
        RenderGuard guard(render_lock);
        if (!s.image || !width || !height) return;
        auto &c = context();
        c.raster.flush();
        if (cpu) c.resources.guest_changed(s.image,s.image_size,0,0,true);
        else c.resources.materialize_stream_outputs(surface_spans(s));
        auto source = cpu ? ImagePtr{} : c.resources.drawn_color(s);
        const size_t out_idx = output == display::kDrc ? 1 : 0;
        if (!source) {
            auto &upload = c.upload_pool[out_idx];
            upload_scan(graphics.device,c.recorder,s,{width,height},upload,c.scan_rows);
            source = upload;
        }
        if (width > source->extent.width || height > source->extent.height)
            throw std::invalid_argument("scan exceeds its backing image");
        const VkExtent2D native{width, height};
        if (auto scaled = scaled_source(source, {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1})) {
            const auto extent = scale_extent(native, source->scaled->scale);
            width = extent.width;
            height = extent.height;
            source = std::move(scaled);
        }
        if (source->info.samples != VK_SAMPLE_COUNT_1_BIT) {
            auto &pooled = c.resolved_pool[out_idx];
            // Each resolve is copied to a private scan snapshot before the next resolve on this queue.
            if (!pooled || pooled->extent.width != width ||
                pooled->extent.height != height || pooled->format != source->format)
                pooled = std::make_shared<Image>(graphics.device,VkExtent2D{width,height},source->format);
            c.recorder.resolve_color(source,pooled,{width,height});
            source = pooled;
        }
        c.scans.copy_scan(output, source, native, {width, height});
    }
    void store_color_range(uint32_t address, uint32_t bytes) override {
        RenderGuard guard(render_lock);
        auto *c = existing_context();
        if (!c || !c->resources.guest_page_table().range_has_flag(address,bytes,PageKind::ColorTarget)) return;
        c->recorder.enter_guest_thread([&] { c->raster.flush(); });
        c->raster.flush();
        c->resources.store_color_range({address,bytes});
    }
    void store_surface(const Surface &s) override {
        RenderGuard guard(render_lock);
        auto &c = context();
        c.raster.flush();
        c.resources.store_surface(s);
    }
    void store_surfaces(uint32_t address, uint32_t bytes) override {
        RenderGuard guard(render_lock);
        if (!existing_context()) return;
        auto &c = context();
        c.raster.flush();
        c.recorder.finish(true);
        if (c.publish_work) c.publish_work();
        bucket = Bucket{address,bytes,c.resources.store_surfaces(address,bytes)};
    }
    unsigned store_targets(std::vector<latte::SavedTarget> &saved) override {
        RenderGuard guard(render_lock);
        if (!existing_context()) return 0;
        auto &c = context();
        c.raster.flush();
        c.recorder.finish(true);
        if (c.publish_work) c.publish_work();
        return c.resources.store_targets(saved);
    }
    unsigned load_targets(std::span<const latte::SavedTarget> saved) override {
        RenderGuard guard(render_lock);
        auto &c = context();
        c.raster.flush();
        c.recorder.finish(true);
        const unsigned failed = c.resources.load_targets(saved);
        c.recorder.finish(true);
        return failed;
    }
    uint64_t submit_work(bool wait) override {
        RenderGuard guard(render_lock);
        if (!existing_context()) return 0;
        auto &c = context();
        c.raster.flush();
        if (!wait && c.recorder.is_recording()) c.scans.prepare_scans();
        return c.recorder.finish(wait);
    }
    uint64_t completed_work() override { return graphics.device.completed(); }
    uint64_t submitted_work() override { return graphics.device.last_submitted(); }
    std::unique_ptr<latte::WorkWait> make_work_wait() override { return graphics.device.make_work_wait(); }
    void request_stream_publish() override {
        RenderGuard guard(render_lock);
        if (existing_context()) context().resources.request_stream_publish();
    }
    bool has_pending_stream_publishes() override {
        RenderGuard guard(render_lock);
        auto *c = existing_context();
        return c && c->resources.has_pending_stream_publishes();
    }
    void publish_completed_stream_outputs(uint64_t done) override {
        RenderGuard guard(render_lock);
        if (auto *c = existing_context()) c->resources.publish_completed_stream_outputs(done);
    }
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
        Surface from, to;
        if (!src || !dst || !load_surface(src, from) || !load_surface(dst, to) || !to.image) return;
        NoReadbackScope gpu_only(gpu_readbacks());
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
        auto *found = existing_context();
        if (!found) return;
        auto &c = *found;
        c.resources.guest_changed(address,size,0,0,(mode & kInvalidateCpu) && size && size != UINT32_MAX,[&] {
            c.recorder.enter_guest_thread([&] { c.raster.flush(); });
            c.raster.flush();
        });
    }
    void invalidate_host_range(uint32_t address, uint32_t size) override {
        RenderGuard guard(render_lock);
        if (auto *c = existing_context()) c->resources.invalidate_host_range(address,size);
    }
    void invalidate_texture_cache() override {
        RenderGuard guard(render_lock);
        if (auto *c = existing_context()) c->resources.invalidate_textures_only();
    }
    void begin_batch(bool pages_synced) override {
        RenderGuard guard(render_lock);
        if (auto *c = existing_context()) c->resources.begin_batch(pages_synced);
    }
    void end_batch() override {
        RenderGuard guard(render_lock);
        if (auto *c = existing_context()) c->resources.end_batch();
    }
    void bump_batch() override {
        RenderGuard guard(render_lock);
        if (auto *c = existing_context()) c->resources.bump_batch();
    }
    void submission_draw() override {
        RenderGuard guard(render_lock);
        if (auto *c = existing_context()) c->resources.submission_draw();
    }
    std::vector<uint8_t> read_image(const display::Image &image) override {
        RenderGuard guard(render_lock);
        if (!image.texture) return {};
        auto &c = context();
        c.raster.flush();
        if (image.width != image.texture->extent.width || image.height != image.texture->extent.height) {
            auto native = std::make_shared<Image>(graphics.device, VkExtent2D{image.width, image.height});
            c.recorder.blit(image.texture, native, {{}, native->extent});
            return c.recorder.readback(native, ReadbackReason::ReadImage);
        }
        return c.recorder.readback(image.texture, ReadbackReason::ReadImage);
    }
    void swap() override {
        RenderGuard guard(render_lock);
        auto &c = context();
        c.raster.flush();
        auto shown = c.scans.flip();
        display::frame_ready();
        const auto now = SDL_GetTicksNS();
        const auto cur_tid = std::this_thread::get_id();
        const bool measure = stats || g_import_trace || frame_stats.enabled.load(std::memory_order_relaxed);
        uint64_t frame_cpu_ns = 0;
#ifdef _WIN32
        // A CPU's cycle counter need not run at a fixed frequency. Keep it separate from cpu= (ms).
        char cycle_stats[40]{};
        if (stats) {
            ULONG64 cycles;
            if (QueryThreadCycleTime(GetCurrentThread(), &cycles)) {
                if (last_swap_cycles && cur_tid == last_swap_tid && cycles >= last_swap_cycles)
                    snprintf(cycle_stats, sizeof cycle_stats, " cycles=%llu", cycles - last_swap_cycles);
                last_swap_cycles = cycles;
            } else {
                last_swap_cycles = 0;
            }
        }
#else
        constexpr const char *cycle_stats = "";
#endif
        if (measure) {
            const uint64_t cpu_now = thread_time();
            if (last_swap_cpu && cur_tid == last_swap_tid) frame_cpu_ns = cpu_now - last_swap_cpu;
            last_swap_cpu = cpu_now;
            last_swap_tid = cur_tid;
        } else {
            last_swap_cpu = 0;
        }
        const auto counts = c.raster.take_counts();
        if (frame_stats.enabled.load(std::memory_order_relaxed)) c.recorder.enable_timings();
        const auto activity = c.recorder.take_activity();
        const auto invalidates = c.resources.take_invalidations();
        const uint64_t pause_gen = guest_pause_generation();
        const bool after_pause = pause_gen != last_pause_gen;
        last_pause_gen = pause_gen;
        if (g_import_trace)
            g_import_trace->frame({frame, draws, last_flip ? now - last_flip : 0, frame_cpu_ns, draw_ns,
                                   activity.wait_ns, activity.readback_wait_ns, activity.submissions,
                                   activity.upload_bytes, activity.readback_bytes, counts.stages, counts.pipelines,
                                   counts.deferred, counts.shader_wait_ns, activity.gpu_batches, activity.gpu_ms,
                                   after_pause, activity.submit_ns, counts.flush_ns, counts.cached, invalidates.calls,
                                   invalidates.elapsed_ns, invalidates.target_bytes, invalidates.requested_bytes,
                                   invalidates.scans, invalidates.watch_bytes, invalidates.baseline_bytes});
        if (frame_stats.enabled.load(std::memory_order_relaxed) && !after_pause)
            frame_stats.record(now - last_flip, draws, frame_cpu_ns, draw_ns,
                               activity.wait_ns, activity.readback_wait_ns, activity.submissions, counts.flushes,
                               counts.stages, counts.pipelines, counts.deferred,
                               activity.upload_bytes, activity.readback_bytes, counts.cached,
                               uint64_t(activity.gpu_ms * 1e6));
        if (stats) {
            const auto guest = frame_timeline::Guest::total();
            const auto process_cpu = frame_timeline::process_cpu();
            const auto present = frame_timeline::present_ns.exchange(0, std::memory_order_relaxed);
            log_line("Latte frame %u draws=%u interval=%.3f cpu=%.3f draw=%.3f gpu=%.3f programs=%llu pipelines=%llu stages=%llu pending=0 deferred=%llu stopgaps=%llu flushes=%llu flush=%.3f submits=%llu submit=%.3f wait=%.3f readback=%.3f upload_bytes=%llu readback_bytes=%llu invalidates=%llu invalidate_ms=%.3f hashed_bytes=%llu invalidate_bytes=%llu invalidate_scans=%llu watch_bytes=%llu baseline_bytes=%llu gpu_batches=%llu cached_pipelines=%llu shader_wait=%.3f guest=%.3f present=%.3f vsync=%.3f wakes=%llu handovers=%llu process=%.3f%s", frame, draws,
                     last_flip ? (now - last_flip) / 1e6 : 0., frame_cpu_ns / 1e6, draw_ns / 1e6,
                     activity.gpu_ms,
                     (unsigned long long)counts.programs,(unsigned long long)counts.pipelines,
                     (unsigned long long)counts.stages,(unsigned long long)counts.deferred,(unsigned long long)counts.stopgaps,
                     (unsigned long long)counts.flushes,counts.flush_ns / 1e6,
                     (unsigned long long)activity.submissions,activity.submit_ns / 1e6,activity.wait_ns / 1e6,
                     activity.readback_wait_ns / 1e6,(unsigned long long)activity.upload_bytes,
                     (unsigned long long)activity.readback_bytes,(unsigned long long)invalidates.calls,
                     invalidates.elapsed_ns / 1e6,(unsigned long long)invalidates.target_bytes,
                     (unsigned long long)invalidates.requested_bytes,(unsigned long long)invalidates.scans,
                     (unsigned long long)invalidates.watch_bytes,(unsigned long long)invalidates.baseline_bytes,
                     (unsigned long long)activity.gpu_batches,(unsigned long long)counts.cached,
                     counts.shader_wait_ns / 1e6, (guest - last_guest_cpu) / 1e6, present / 1e6,
                     frame_timeline::vsync_ns.exchange(0, std::memory_order_relaxed) / 1e6,
                     (unsigned long long)frame_timeline::wakes.exchange(0, std::memory_order_relaxed),
                     (unsigned long long)frame_timeline::handovers.exchange(0, std::memory_order_relaxed),
                     (process_cpu - last_process_cpu) / 1e6, cycle_stats);
            last_process_cpu = process_cpu;
            last_guest_cpu = guest;
        }
        last_flip = now;
        if (!shots.empty() && frame == shots.front()) {
            shots.pop_front();
            auto prefix = shots.empty() ? std::string("shot_") : "shot_" + std::to_string(frame) + "_";
            captures.push_back(capture(c.recorder, shown.images[display::kTv], shot_output_path(prefix + "tv.png")));
            captures.push_back(capture(c.recorder, shown.images[display::kDrc], shot_output_path(prefix + "drc.png")));
            if (shots.empty()) {
                write_captures(true);
                guard.unlock();
                display::quit(0);
                return;
            }
        }
        write_captures(false);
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
