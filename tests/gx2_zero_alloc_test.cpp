// Synthetic PM4 frames through the real CP, renderer and both offscreen scan outputs.
#include "audio_output.h"
#include "avm.h"
#include "gx2.h"
#include "gx2_frame_stats.h"
#include "gx2_texture_tracker.h"
#include "gx2_vk_recorder.h"
#include "latte_cp.h"
#include "latte_render.h"
#include <SDL3/SDL_hints.h>
#include <bit>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <thread>
#include <utility>
#ifdef _WIN32
#include <malloc.h>
#endif
#ifdef GX2_WRAP_MALLOC
#include <execinfo.h>
extern "C" void *__real_malloc(size_t);
extern "C" void __real_free(void *);
#endif

namespace {
thread_local volatile bool g_track_allocs;
thread_local size_t g_alloc_count, g_alloc_bytes, g_free_count;
thread_local volatile bool self_check;

void allocated(size_t bytes) {
    if (!g_track_allocs) return;
    ++g_alloc_count;
    g_alloc_bytes += bytes;
    if (!self_check && g_alloc_count <= 3) {
        g_track_allocs = false;
        std::fprintf(stderr,"Unexpected allocation of %zu bytes\n",bytes);
#ifdef GX2_WRAP_MALLOC
        void *frames[14];
        backtrace_symbols_fd(frames,backtrace(frames,14),2);
#endif
        g_track_allocs = true;
    }
}

void *allocate(size_t bytes, size_t alignment = 0) {
    allocated(bytes);
    const size_t size = std::max<size_t>(1,bytes);
    void *p = nullptr;
    if (alignment) {
        if (size > SIZE_MAX - (alignment-1)) throw std::bad_alloc();
#ifdef _WIN32
        p = _aligned_malloc(size,alignment);
#else
        p = std::aligned_alloc(alignment,(size+alignment-1) & ~(alignment-1));
#endif
    } else {
#ifdef GX2_WRAP_MALLOC
        p = __real_malloc(size);
#else
        p = std::malloc(size);
#endif
    }
    if (!p) throw std::bad_alloc();
    return p;
}

void *try_allocate(size_t bytes, size_t alignment = 0) noexcept {
    try { return allocate(bytes,alignment); }
    catch (const std::bad_alloc &) { return nullptr; }
}

void release(void *p) noexcept {
    if (p && g_track_allocs) ++g_free_count;
#ifdef GX2_WRAP_MALLOC
    __real_free(p);
#else
    std::free(p);
#endif
}

void release_aligned(void *p) noexcept {
#ifdef _WIN32
    if (p && g_track_allocs) ++g_free_count;
    _aligned_free(p);
#else
    release(p);
#endif
}
}

#ifdef GX2_WRAP_MALLOC
static thread_local unsigned draws, dispatches, image_writes, sampler_writes, descriptor_updates;
extern "C" decltype(vkCmdDrawIndexed) __real_vkCmdDrawIndexed;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdDrawIndexed(VkCommandBuffer cmd, uint32_t count, uint32_t instances,
    uint32_t first, int32_t offset, uint32_t start) {
    ++draws;
    __real_vkCmdDrawIndexed(cmd,count,instances,first,offset,start);
}
extern "C" decltype(vkCmdDispatch) __real_vkCmdDispatch;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkCmdDispatch(VkCommandBuffer cmd, uint32_t x, uint32_t y, uint32_t z) {
    ++dispatches;
    __real_vkCmdDispatch(cmd,x,y,z);
}
extern "C" decltype(vkUpdateDescriptorSets) __real_vkUpdateDescriptorSets;
extern "C" VKAPI_ATTR void VKAPI_CALL __wrap_vkUpdateDescriptorSets(VkDevice device, uint32_t count,
    const VkWriteDescriptorSet *writes, uint32_t copies, const VkCopyDescriptorSet *copy) {
    ++descriptor_updates;
    for (uint32_t i = 0; i < count; ++i) {
        if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) image_writes += writes[i].descriptorCount;
        if (writes[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER) sampler_writes += writes[i].descriptorCount;
    }
    __real_vkUpdateDescriptorSets(device,count,writes,copies,copy);
}
extern "C" void *__wrap_malloc(size_t bytes) {
    allocated(bytes);
    return __real_malloc(bytes);
}
extern "C" void __wrap_free(void *p) { release(p); }
#endif
void *operator new(size_t n) { return allocate(n); }
void *operator new[](size_t n) { return allocate(n); }
void *operator new(size_t n, std::align_val_t a) { return allocate(n,size_t(a)); }
void *operator new[](size_t n, std::align_val_t a) { return allocate(n,size_t(a)); }
void *operator new(size_t n, const std::nothrow_t &) noexcept { return try_allocate(n); }
void *operator new[](size_t n, const std::nothrow_t &) noexcept { return try_allocate(n); }
void *operator new(size_t n, std::align_val_t a, const std::nothrow_t &) noexcept { return try_allocate(n,size_t(a)); }
void *operator new[](size_t n, std::align_val_t a, const std::nothrow_t &) noexcept { return try_allocate(n,size_t(a)); }
void operator delete(void *p) noexcept { release(p); }
void operator delete[](void *p) noexcept { release(p); }
void operator delete(void *p, size_t) noexcept { release(p); }
void operator delete[](void *p, size_t) noexcept { release(p); }
void operator delete(void *p, std::align_val_t) noexcept { release_aligned(p); }
void operator delete[](void *p, std::align_val_t) noexcept { release_aligned(p); }
void operator delete(void *p, size_t, std::align_val_t) noexcept { release_aligned(p); }
void operator delete[](void *p, size_t, std::align_val_t) noexcept { release_aligned(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { release(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { release(p); }
void operator delete(void *p, std::align_val_t, const std::nothrow_t &) noexcept { release_aligned(p); }
void operator delete[](void *p, std::align_val_t, const std::nothrow_t &) noexcept { release_aligned(p); }

namespace {
struct Type { void *(*make)(); void (*drop)(void *); };
std::vector<Type> &types() { static std::vector<Type> t; return t; }
std::vector<Process *> procs;
std::unique_ptr<gx2::Backend> gpu;
alignas(4096) uint8_t ram[0x80000];
uint64_t frame;
constexpr uint32_t tv = 0x10000, drc = 0x12000, depth = 0x14000, layered = 0x16000;
constexpr uint32_t vs = 0x1000, fs = 0x1100, ps = 0x1200, capture = 0x1300, replay = 0x1400;
constexpr uint32_t textured_vs = 0x1500, textured_ps = 0x1600, blocks = 0x1700;
constexpr uint32_t vertices = 0x20000, indices = 0x22000, stream = 0x24000;
constexpr uint32_t large_vb = 0x30000, large_ib = 0x38000, small_vb = 0x40000, small_ib = 0x42000;
constexpr uint32_t attrib = 0x38000 + 320*28;
constexpr uint32_t filled_size = 0x26000;
constexpr uint32_t setup_list = 0x60000, scene_list = 0x61000, stream_list = 0x64000;

void word(uint32_t address, uint32_t value) { std::memcpy(ram+address,&value,4); }
void instruction(uint32_t addr, uint32_t lo, uint32_t hi) {
    word(addr,lo);
    word(addr+4,hi);
}
void triangle(uint32_t base, float right) {
    for (float pos : {right,-4.f, right,4.f, -4.f,0.f}) {
        st32(base,std::bit_cast<uint32_t>(pos));
        base += 4;
    }
}
void setup() {
    constexpr uint32_t end = (0x28u<<23) | (1u<<21);
    constexpr uint32_t pos = 60 | (1<<13) | (1<<15);
    constexpr uint32_t xy01 = (1<<3) | (4<<6) | (5<<9);
    for (uint32_t address : {fs,replay}) {
        instruction(address,2,(2u<<23) | (1u<<21));
        instruction(address+16,160<<8,(0x1Eu<<22) | (1<<12) | (4<<15) | (5<<18));
        word(address+24,address == fs ? 2u<<16 : 0);
    }
    for (uint32_t address : {vs,capture,textured_vs}) instruction(address,0,0x13u<<23);
    instruction(vs+8,pos,end | xy01);
    instruction(ps,0,end | 4 | (5<<3) | (4<<6) | (5<<9));
    instruction(capture+8,1<<15,(0x20u<<23) | (3<<12) | 1);
    instruction(capture+16,pos,end | xy01);

    // Two texture reads in each stage. The PS also loads ALU constant C0.x.
    instruction(textured_vs+8,4,(1u<<23) | (1<<10));
    instruction(textured_vs+16,pos,end | xy01);
    instruction(textured_ps,4,(1u<<23) | (1<<10));
    instruction(textured_ps+8,3,8u<<26);
    instruction(textured_ps+16,3<<15,end | 0x688);
    instruction(textured_ps+24,(1u<<31) | 256,(0x19<<7) | (1<<4) | (3<<21) | (1<<29));
    for (auto shader : {textured_vs,textured_ps}) {
        for (unsigned i = 0; i < 2; ++i) {
            const auto op = shader+32+16*i;
            instruction(op,0x10 | (i<<8),(2+i) | (0x688u<<9) | (0xFu<<28));
            instruction(op+8,(0x924u<<20) | (i<<15),0);
        }
    }
    // Static banks 2 and 5, then a dynamically indexed fetch from bank 19.
    instruction(blocks,3 | (2u<<22) | (5u<<26) | (1u<<30),(8u<<26) | (1<<18) | (1<<2) | 1);
    instruction(blocks+8,5,1<<23);
    instruction(blocks+16,0,end | xy01);
    instruction(blocks+24,128,(0x19<<7) | (1<<4));
    instruction(blocks+32,(1u<<31) | 160,(0x19<<7) | (1<<4) | (1<<29));
    instruction(blocks+40,(2<<5) | (131<<8) | (1<<24),(7<<9) | (7<<15) | (7<<18));
    instruction(blocks+48,16,0);
    word(0x7100,std::bit_cast<uint32_t>(0.25f));
    word(0x7200,1);
    word(0x7420,std::bit_cast<uint32_t>(0.75f));
    triangle(small_vb,1.f);
    triangle(large_vb,1.f);
    for (uint32_t base : {small_ib,large_ib}) {
        const uint16_t tri[] = {0,1,2};
        std::memcpy(ram+base,tri,sizeof tri);
    }
    const uint16_t last = 2047;
    std::memcpy(ram+large_ib+16382,&last,2);
    for (uint32_t addr : {0x8000u,0x8100u,0x8200u}) {
        auto &s = host<gx2::ColorBuffer>(addr)->surface;
        s.image = addr == 0x8000 ? tv : addr == 0x8100 ? drc : depth;
        s.dim = s.depth = s.mip_levels = 1;
        s.width = s.height = s.pitch = 32;
        s.format = addr == 0x8200 ? 0x11 : 0x1a;
        s.tile_mode = 16;
        s.image_size = 4096;
    }
}

std::vector<uint32_t> commands() {
    std::vector<uint32_t> words;
    auto store = [&](uint32_t address) {
        for (auto v : words) {
            st32(address,v);
            address += 4;
        }
        const auto size = uint32_t(words.size());
        words.clear();
        return size;
    };
    auto reg = [&](uint32_t address, uint32_t value) { words.insert(words.end(),{address/4,value}); };
    auto vb = [&](uint32_t addr, uint32_t size, uint32_t stride = 8) {
        reg(attrib,addr); reg(attrib+4,size-1); reg(attrib+8,stride<<8); reg(attrib+24,3u<<30);
    };
    auto indexed = [&](uint32_t addr, uint32_t count) { words.insert(words.end(),{0xC0032B00,addr,0,count,0}); };
    reg(0x287A0,255); reg(0x2823C,UINT32_MAX); reg(0x28238,15);
    reg(0x28040,layered>>8); reg(0x28060,(15<<10) | 3); reg(0x280A0,0x1A<<2);
    reg(0x28080,1 | (1<<13));
    reg(0x28000,(15<<10) | 3); reg(0x2800C,depth>>8); reg(0x28010,3);
    reg(0x28808,0x00CC0000); reg(0x28818,15); reg(0x28380,0); reg(0x8958,4);
    for (auto address : {0x2843C,0x28440,0x28444,0x28448}) reg(address,std::bit_cast<uint32_t>(16.f));
    reg(0x28894,fs>>8); reg(0x28898,4); reg(0x28858,textured_vs>>8); reg(0x2885C,8);
    reg(0x28840,textured_ps>>8); reg(0x28844,8);
    for (unsigned stage = 0; stage < 2; ++stage) {
        for (unsigned i = 0; i < 2; ++i) {
            const auto base = 0x38000 + (stage*160+i)*28;
            const auto image = 0x50000 + (stage*2+i)*0x1000;
            std::memset(ram+image,0xff,4096);
            reg(base,1 | (3<<8) | (31<<19)); reg(base+4,(0x1Au<<26) | 31);
            reg(base+8,image>>8); reg(base+16,0x688<<16); reg(base+24,2u<<30);
            reg(0x3C000+(stage*18+i)*12,i ? (1<<9) | (1<<12) : 0);
        }
    }
    reg(0x28948,0x70); reg(0x28148,2); reg(0x28954,0x72); reg(0x28154,1);
    constexpr auto uniform = 0x38000 + 131*28;
    reg(uniform,0x7400); reg(uniform+4,35); reg(uniform+8,0x06201000);
    reg(uniform+12,1); reg(uniform+24,3u<<30);
    vb(large_vb,16384);
    indexed(large_ib,8192);
    const auto setup_words = store(setup_list);
    words.insert(words.end(),{0xC0023200,setup_list,0,setup_words});
    vb(small_vb,24);
    for (unsigned i = 0; i < 64; ++i) {
        if (i == 32) { reg(0x28840,blocks>>8); reg(0x28844,7); }
        reg(0x30000,std::bit_cast<uint32_t>(i/64.f));
        reg(0x28244,(32<<16) | (32-(i&1)));
        reg(0x2843C,std::bit_cast<uint32_t>(i&1 ? 15.f : 16.f));
        reg(0x28800,i&1 ? 0x777 : 0x76);
        reg(0x28430,0xFFFF00 | i);
        reg(0x28808,0x00CC0000 | ((i&1)<<8));
        reg(0x28780,1);
        indexed(small_ib,3);
    }
    reg(0x28080,0); reg(0x28800,0); reg(0x28808,0x00CC0000);
    reg(0x28244,(32<<16) | 32); reg(0x2843C,std::bit_cast<uint32_t>(16.f));
    // Keep the mixed uniform and texture results visible behind the dynamic triangle.
    reg(0x28040,drc>>8);
    indexed(small_ib,3);
    reg(0x28040,tv>>8); reg(0x28840,textured_ps>>8); reg(0x28844,8);
    reg(0x30000,std::bit_cast<uint32_t>(0.25f));
    indexed(small_ib,3);
    reg(0x28858,vs>>8); reg(0x2885C,2); reg(0x28840,ps>>8); reg(0x28844,1);
    vb(vertices,24);
    indexed(indices,3);
    reg(0x28238,0); reg(0x28858,capture>>8); reg(0x2885C,3); reg(0x28840,0); reg(0x28844,0);
    // Twelve disjoint XY writes exercise the spill path of the inline interval list.
    vb(vertices,96);
    reg(0x28AB0,1); reg(0x28B20,1); reg(0x28AD0,48); reg(0x28AD4,4); reg(0x28AD8,stream>>8);
    const auto scene_words = store(scene_list);
    words.insert(words.end(),{0xC0012D00,12,2});
    reg(0x28AB0,0); reg(0x28238,15); reg(0x28040,drc>>8);
    reg(0x28858,vs>>8); reg(0x2885C,2); reg(0x28840,ps>>8); reg(0x28844,1); reg(0x28894,replay>>8);
    vb(stream,48,16);
    words.insert(words.end(),{0xC0012D00,3,2});
    const auto stream_words = store(stream_list);
    // The volatile stream-out update stays on the ring between the two display lists.
    words = {0xC0023200,scene_list,0,scene_words, 0xC0043400,0,0,0,0,0,
             0xC0023200,stream_list,0,stream_words};
    for (auto &v : words) v = __builtin_bswap32(v);
    return words;
}

// Keeps the GPU from finishing work submitted after hold() until release(). Aborts the test if that takes
// too long, because a wait on held work would never return.
class GpuHold {
    gx2::vk::Device &device = display::open_vulkan().device;
    VkSemaphore gate{};
    uint64_t value = 0;
    std::mutex lock;
    std::condition_variable changed;
    uint64_t held = 0, released = 0; // Each hold has its own number, so a missed release cannot extend it.
    bool done = false;
    std::thread watchdog{[this] {
        std::unique_lock guard(lock);
        while (!done) {
            changed.wait(guard,[&] { return held != released || done; });
            const auto current = held;
            if (!changed.wait_for(guard,std::chrono::seconds(20),[&] { return released >= current; })) {
                std::fputs("The renderer waited for work that the test holds on the GPU\n",stderr);
                std::abort();
            }
        }
    }};
    template<class T> void set(T &field, T state) {
        { std::lock_guard guard(lock); field = state; }
        changed.notify_one();
    }
public:
    GpuHold() {
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        const VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,&type};
        gx2::vk::check(vkCreateSemaphore(device.logical(),&info,nullptr,&gate),"create GPU hold");
    }
    ~GpuHold() {
        set(done,true);
        watchdog.join();
        vkDestroySemaphore(device.logical(),gate,nullptr);
    }
    // Returns the timeline value that nothing can pass before release().
    uint64_t hold() {
        set(held,++value);
        return device.submit({},gate,{},value,VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    }
    void release() {
        VkSemaphoreSignalInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        info.semaphore = gate;
        info.value = value;
        gx2::vk::check(vkSignalSemaphore(device.logical(),&info),"release GPU hold");
        device.wait(device.last_submitted());
        set(released,value);
    }
};

void exercise() {
    using namespace gx2::vk;
    setup();
    auto words = commands();
    gx2::WriteTracker probe(ram);
    const gx2::TextureSpan lists{setup_list,stream_list+4096-setup_list};
    const bool trackable = probe.track(lists);
    if (trackable) probe.untrack(lists);
    latte::Processor cp(mapped_memory,[] { return uint64_t(0); },latte::render_draw,latte::invalidate_textures,
                        latte::wait_work,latte::sample_occlusion,latte::submit_work,[] { return uint64_t(0); },
                        latte::invalidate_texture_cache,latte::queue_occlusion,latte::stream_callbacks());
    latte::prepare_renderer();
    latte::bind_display_lists(cp);
    CafeUiPerformance activity{};
    frame_stats.poll(true,activity);
    auto draw = [&](bool save = false) {
        ++frame;
        triangle(vertices,float((frame-1)%15)/16.f-0.5f);
        const uint16_t tri[] = {0,uint16_t(frame&1 ? 1 : 2),uint16_t(frame&1 ? 2 : 1)};
        std::memcpy(ram+indices,tri,sizeof tri);
        gpu->invalidate(gx2::kInvalidateCpu,vertices,24);
        gpu->invalidate(gx2::kInvalidateCpu,indices,6);
        const float red[] = {1,0,0,1};
        gpu->clear_color(0x8000,red);
        gpu->clear_color(0x8100,red);
        gpu->clear_depth(0x8200,1,0,3);
        uint64_t stamp;
        assert(cp.submit({reinterpret_cast<const uint8_t *>(words.data()),words.size()*4},0x20200000,stamp));
        assert(cp.run(10000) == latte::Result::Idle && cp.retired == frame);
        assert(cp.stream_written == 4*frame);
        if (!save) {
            assert(ld32(stream) == 0);
            if (frame&1) latte::submit_work(false);
        } else assert(cp.has_pending_writes());
        assert(latte::present_scans(cp));
        const auto work = save ? latte::submit_work(false) : 0;
        if (save) cp.assign_unsubmitted(work);
        latte::swap_frame();
        return work;
    };
    // Scan images, receipts and staging chunks grow with the number of frames the GPU is behind. Submit frames
    // in pairs that it cannot start until both are queued, so that its speed does not decide how far they grow.
    const auto &device = display::open_vulkan().device;
    GpuHold gpu_hold;
    auto draw_pairs = [&](int pairs, bool save = false) {
        for (int i = 0; i < pairs; ++i) {
            const bool tracked = std::exchange(g_track_allocs,false);
            const auto held = gpu_hold.hold();
            g_track_allocs = tracked;
            if (save) st32(filled_size,0);
            uint64_t work[2];
            uint32_t position[2];
            for (int j = 0; j < 2; ++j) {
                work[j] = draw(save);
                position[j] = ld32(vertices);
            }
            // Neither frame's work has finished, so neither copy can be published.
            assert(device.last_submitted() > held && device.completed() < held);
            if (save) {
                assert(held < work[0] && work[0] < work[1] && position[0] != position[1]);
                cp.publish_completed_writes(device.completed());
                assert(cp.has_pending_writes() && !ld32(filled_size));
            }
            g_track_allocs = false;
            gpu_hold.release();
            g_track_allocs = tracked;
            if (!save) continue;
            // Both copies go to the same address. Publish them one at a time to see that each one survived.
            for (int j = 0; j < 2; ++j) {
                st32(filled_size,0);
                cp.publish_completed_writes(work[j]);
                assert(ld32(filled_size) == 48 && !std::memcmp(ram+stream,&position[j],4));
                assert(cp.has_pending_writes() == (j == 0));
            }
        }
    };
    // Per-frame uploads are small and submission is fast, so the first 1 MiB staging-chunk rollover can land
    // inside the measured frames unless warm-up has already filled the steady-state pool. The count keeps the
    // triangle position of the last frame the pixel check expects.
    draw_pairs(10);
    frame_stats.poll(true,activity);
#ifdef GX2_WRAP_MALLOC
    assert(image_writes >= 4 && sampler_writes >= 2);
    draws = dispatches = image_writes = sampler_writes = descriptor_updates = 0;
#endif
    const auto hits = cp.display_list_hits();
    g_alloc_count = g_alloc_bytes = g_free_count = 0;
    {
        NoReadbackScope scope;
        g_track_allocs = true;
        draw_pairs(5);
        g_track_allocs = false;
    }
    frame_stats.poll(true,activity);
    std::printf("gx2_zero_alloc_test: %llu frames, %llu draws, %zu allocations (%zu bytes), %zu frees, "
#ifdef GX2_WRAP_MALLOC
                "%u descriptor updates, "
#endif
                "%llu readback bytes\n",
                (unsigned long long)activity.frames,(unsigned long long)activity.draws,g_alloc_count,g_alloc_bytes,
                g_free_count,
#ifdef GX2_WRAP_MALLOC
                descriptor_updates,
#endif
                (unsigned long long)activity.downloaded);
    std::printf("gx2_zero_alloc_test: %llu display-list hits, %llu compiles, %llu invalidations\n",
                (unsigned long long)(cp.display_list_hits()-hits),(unsigned long long)cp.display_list_compiles(),
                (unsigned long long)cp.display_list_invalidations());
    std::fflush(stdout);
    assert(activity.frames == 10 && activity.draws == 700 && activity.submits >= 10);
#ifdef GX2_WRAP_MALLOC
    assert(draws == 690 && dispatches == 10 && !image_writes && !sampler_writes && !descriptor_updates);
#endif
    if (trackable) {
        assert(cp.display_list_hits()-hits == 30 && cp.display_list_compiles() == 3);
        assert(!cp.display_list_invalidations());
    } else assert(!cp.display_list_hits() && !cp.display_list_compiles());
    auto front = display::flip(tls_process);
    for (auto &image : front.images) {
        const auto pixels = gpu->read_image(image);
        assert(pixels.size() == 32*32*4);
        const auto background = &image == &front.images[display::kTv] ? std::array<uint8_t,4>{255,64,255,255}
                                                                     : std::array<uint8_t,4>{64,191,0,255};
        for (size_t i = 0; i < pixels.size(); i += 4) {
            const auto expected = i/4%32 < 22 ? std::array<uint8_t,4>{0,255,0,255} : background;
            if (!std::equal(expected.begin(),expected.end(),pixels.begin()+i)) {
                std::fprintf(stderr,"Output %td pixel %zu was %u,%u,%u,%u\n",&image-front.images,i/4,
                             pixels[i],pixels[i+1],pixels[i+2],pixels[i+3]);
                std::abort();
            }
        }
    }
    assert(!activity.downloaded && !g_alloc_count && !g_free_count);

    for (uint32_t word : {0xC0043400u,7u,filled_size | 2,0u,0u,0u}) words.push_back(__builtin_bswap32(word));
    draw_pairs(3,true);
    frame_stats.poll(true,activity);
    g_alloc_count = g_alloc_bytes = g_free_count = 0;
    {
        NoReadbackScope scope;
        g_track_allocs = true;
        draw_pairs(5,true);
        g_track_allocs = false;
    }
    frame_stats.poll(true,activity);
    assert(activity.frames == 10 && activity.draws == 700 && !activity.downloaded && !activity.readback);
    assert(!g_alloc_count && !g_free_count);
#ifdef GX2_WRAP_MALLOC
    assert(!descriptor_updates);
#endif
    std::puts("gx2_zero_alloc_test: 10 async StreamOut frames, two copies in flight, 0 allocations, 0 frees");
}
}

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
InputState g_input;
const std::vector<Process *> &processes() { return procs; }
void frame_reached(uint32_t) {}
void audio_set_volume(float) {}
void audio_set_device_volume(int,float) {}
void audio_set_latency(int) {}
void audio_set_resampler(int) {}
void audio_set_routing(int) {}
SDL_AudioStream *audio_open_device(const char *, SDL_AudioStreamCallback, void *) { return nullptr; }
int audio_device_period_ms(SDL_AudioStream *) { return 0; }
void guest_set_paused(bool) {}
uint64_t guest_pause_generation() { return 0; }
gx2::Backend &gx2::renderer() {
    if (!gpu) gpu.reset(gx2::create_gpu_backend());
    return *gpu;
}
bool avm::scan_buffers(avm::ScanBuffer (&out)[2]) {
    out[0] = {tv,32,32,128,0,frame};
    out[1] = {drc,32,32,128,0,frame};
    return true;
}
size_t process_local_register(void *(*create)(), void (*destroy)(void *)) {
    types().push_back({create,destroy});
    return types().size()-1;
}
Process::Process(bool) { for (size_t i = 0; i < types().size(); ++i) locals[i] = types()[i].make(); }
Process::~Process() { for (size_t i = 0; i < types().size(); ++i) types()[i].drop(locals[i]); }
void ppc_no_process(const char *) { std::abort(); }
void fatal(const char *fmt, ...) {
    va_list args; va_start(args,fmt); std::vfprintf(stderr,fmt,args); va_end(args); std::abort();
}
void log_line(const char *fmt, ...) {
    va_list args; va_start(args,fmt); std::vfprintf(stderr,fmt,args); va_end(args); std::fputc('\n',stderr);
}
uint8_t *mapped_memory(uint32_t address, uint32_t size) {
    return address && uint64_t(address)+size <= sizeof ram ? ram+address : nullptr;
}
MappedRange mapped_largest_range() { return {0, sizeof ram}; }

int main() {
    self_check = true;
    g_track_allocs = true;
    volatile auto *p = new int(1);
    static volatile int *volatile escaped;
    escaped = p;
    delete escaped;
    escaped = nullptr;
    assert(g_alloc_count == 1 && g_alloc_bytes == sizeof(int) && g_free_count == 1);
    auto *bytes = ::operator new[](31,std::nothrow);
    ::operator delete[](bytes);
    auto *aligned = ::operator new(64,std::align_val_t{64});
    assert(uintptr_t(aligned)%64 == 0);
    ::operator delete(aligned,std::align_val_t{64});
    g_track_allocs = false;
    self_check = false;
    assert(g_alloc_count == 3 && g_alloc_bytes == sizeof(int)+95 && g_free_count == 3);
    SDL_setenv_unsafe("RECOMP_LATTE_SYNC_SHADERS","1",1);
    SDL_setenv_unsafe("RECOMP_LATTE_CACHE_DIR","",1);
    SDL_setenv_unsafe("RECOMP_VK_PUSH_DESCRIPTORS","0",1);
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER,"offscreen");
    Process process;
    process.mem = ram;
    procs.push_back(&process);
    std::thread render([&] {
        ProcessScope scope(&process);
        exercise();
        display::quit(0);
    });
    int result = display::run();
    render.join();
    gx2::shutdown_renderer(gpu);
    display::close();
    assert(display::validation_results().clean());
    return result;
}
