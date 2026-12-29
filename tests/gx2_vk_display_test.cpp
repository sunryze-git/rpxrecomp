#include "gx2_vk_display.h"
#include "runtime.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <thread>
#include <string_view>
#include <utility>

using namespace gx2::vk;
using Clock = std::chrono::steady_clock;
Process::Process(bool) {}
Process::~Process() = default;
__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { std::abort(); }
void check_scan_transfer(Device &, Display &, Process &, Process &);
void check_bindless(Device &device, Recorder &recorder);
void check_graphics_layout(Device &device);

#ifdef GX2_TEST_WRAP_WSI
// Acquire errors and present allocation failures do not enqueue. Out-of-date
// and surface-lost present errors enqueue waits, so submit the real present.
namespace {
thread_local VkResult next_acquire = VK_SUCCESS, next_present = VK_SUCCESS, next_submit = VK_SUCCESS, next_begin = VK_SUCCESS;
thread_local unsigned beginnings = 0;
thread_local VkImage acquired_image{};
thread_local VkSemaphore acquired_signal{};
thread_local VkPipelineStageFlags2 acquire_barrier{}, acquire_wait{};
thread_local bool trace_acquire = false;
}
extern "C" VkResult __real_vkBeginCommandBuffer(VkCommandBuffer, const VkCommandBufferBeginInfo *);
extern "C" VkResult __wrap_vkBeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo *info) {
    ++beginnings;
    if (next_begin != VK_SUCCESS) return std::exchange(next_begin, VK_SUCCESS);
    return __real_vkBeginCommandBuffer(cmd, info);
}
namespace {
void trace_barrier(const VkDependencyInfo *info) {
    for (unsigned i = 0; acquired_image && i < info->imageMemoryBarrierCount; ++i) {
        const auto &b = info->pImageMemoryBarriers[i];
        if (b.image == acquired_image) {
            acquire_barrier = b.srcStageMask;
            acquired_image = {};
            break;
        }
    }
}
// Returns false for an injected failure.
bool trace_submit(uint32_t count, const VkSubmitInfo2 *submits) {
    if (next_submit != VK_SUCCESS) return false;
    for (unsigned n = 0; n < count; ++n)
        for (unsigned i = 0; i < submits[n].waitSemaphoreInfoCount; ++i) {
            const auto &wait = submits[n].pWaitSemaphoreInfos[i];
            if (wait.semaphore == acquired_signal) acquire_wait = wait.stageMask;
        }
    return true;
}
}
extern "C" void __real_vkCmdPipelineBarrier2(VkCommandBuffer, const VkDependencyInfo *);
extern "C" void __wrap_vkCmdPipelineBarrier2(VkCommandBuffer cmd, const VkDependencyInfo *info) {
    trace_barrier(info);
    __real_vkCmdPipelineBarrier2(cmd, info);
}
extern "C" VkResult __real_vkQueueSubmit2(VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence);
extern "C" VkResult __wrap_vkQueueSubmit2(VkQueue q, uint32_t count, const VkSubmitInfo2 *submits, VkFence fence) {
    if (!trace_submit(count, submits)) return std::exchange(next_submit, VK_SUCCESS);
    return __real_vkQueueSubmit2(q, count, submits, fence);
}
namespace {
// A Vulkan 1.2 device (RECOMP_VK_HIDE=Vulkan1.3) loads the extension commands instead of the linked ones.
PFN_vkCmdPipelineBarrier2 barrier2_khr;
PFN_vkQueueSubmit2 submit2_khr;
void traced_barrier2_khr(VkCommandBuffer cmd, const VkDependencyInfo *info) {
    trace_barrier(info);
    barrier2_khr(cmd, info);
}
VkResult traced_submit2_khr(VkQueue q, uint32_t count, const VkSubmitInfo2 *submits, VkFence fence) {
    if (!trace_submit(count, submits)) return std::exchange(next_submit, VK_SUCCESS);
    return submit2_khr(q, count, submits, fence);
}
}
extern "C" PFN_vkVoidFunction __real_vkGetDeviceProcAddr(VkDevice, const char *);
extern "C" PFN_vkVoidFunction __wrap_vkGetDeviceProcAddr(VkDevice device, const char *name) {
    auto function = __real_vkGetDeviceProcAddr(device, name);
    if (function && !std::strcmp(name, "vkCmdPipelineBarrier2KHR")) {
        barrier2_khr = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(traced_barrier2_khr);
    }
    if (function && !std::strcmp(name, "vkQueueSubmit2KHR")) {
        submit2_khr = reinterpret_cast<PFN_vkQueueSubmit2>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(traced_submit2_khr);
    }
    return function;
}
extern "C" VkResult __real_vkAcquireNextImageKHR(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence, uint32_t *);
extern "C" VkResult __wrap_vkAcquireNextImageKHR(VkDevice d, VkSwapchainKHR s, uint64_t t, VkSemaphore sem, VkFence f, uint32_t *i) {
    auto fault = std::exchange(next_acquire, VK_SUCCESS);
    if (fault != VK_SUCCESS) return fault;
    auto result = __real_vkAcquireNextImageKHR(d,s,t,sem,f,i);
    if (trace_acquire && (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR)) {
        auto images = enumerate<VkImage>([&](auto n, auto p) { return vkGetSwapchainImagesKHR(d, s, n, p); }, "test acquire");
        acquired_image = images.at(*i);
        acquired_signal = sem;
        acquire_barrier = acquire_wait = 0;
    }
    return result;
}
extern "C" VkResult __real_vkQueuePresentKHR(VkQueue, const VkPresentInfoKHR *);
extern "C" VkResult __wrap_vkQueuePresentKHR(VkQueue q, const VkPresentInfoKHR *p) {
    auto fault = std::exchange(next_present, VK_SUCCESS);
    if (fault == VK_ERROR_OUT_OF_HOST_MEMORY) return fault;
    auto r = __real_vkQueuePresentKHR(q,p);
    return r == VK_SUCCESS ? fault : r;
}
#endif

namespace {
void require(bool ok, const char *message) {
    if (!ok) throw std::runtime_error(message);
}

using Pixel = std::array<uint8_t, 4>;
constexpr Pixel red{255, 0, 0, 255}, black{0, 0, 0, 255};
Pixel pattern(unsigned x, unsigned y) { return {uint8_t(11*x), uint8_t(23*y), uint8_t(31+x+y), uint8_t(255-y)}; }

template<class Expected>
void pixels(Recorder &recorder, const ImagePtr &image, Expected expected, const char *name) {
    auto rgba = recorder.readback(image);
    for (unsigned y = 0; y < image->extent.height; ++y) {
        for (unsigned x = 0; x < image->extent.width; ++x) {
            auto pos = rgba.begin() + 4 * (size_t(image->extent.width) * y + x);
            auto p = expected(x, y);
            if (!std::equal(p.begin(), p.end(), pos)) {
                std::fprintf(stderr, "%s pixel (%u,%u) expected %u,%u,%u,%u got %u,%u,%u,%u\n",
                    name, x, y, p[0], p[1], p[2], p[3], pos[0], pos[1], pos[2], pos[3]);
                throw std::runtime_error("RGBA golden mismatch");
            }
        }
    }
}

void scans(Device &device, Recorder &recorder, Display &display, Process &title, Process &overlay) {
    Display::Producer title_output(display, recorder, title), overlay_output(display, recorder, overlay);
    auto composite = std::make_shared<Image>(device, VkExtent2D{17, 8});
    display.compose_offscreen(composite);
    pixels(recorder, composite, [](auto, auto) { return black; }, "before first flip");
    auto tv = std::make_shared<Image>(device, VkExtent2D{8, 8});
    auto drc = std::make_shared<Image>(device, tv->extent);
    recorder.clear(tv, {1, 0, 0, 1});
    constexpr unsigned pitch = 13;
    std::vector<uint8_t> padded(4*(7*pitch+8), 0xcd);
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 8; ++x)
            std::ranges::copy(pattern(x,y), padded.begin() + 4*(y*pitch+x));
    recorder.upload(drc, padded, pitch);
    std::ranges::fill(padded, 0x77); // The upload must own the recorded bytes.
    title_output.copy_scan(display::kTv, tv);
    title_output.copy_scan(display::kDrc, drc);
    std::weak_ptr<Image> lifetime = tv;
    tv.reset();
    require(!lifetime.expired(), "pending scan copy lost its source");
    auto frame = title_output.flip().images;
    pixels(recorder, frame[0], [](auto, auto) { return red; }, "TV");
    pixels(recorder, frame[1], pattern, "DRC");
    auto both = [](unsigned x, unsigned y) { return x < 8 ? red : x == 8 ? black : pattern(x - 9,y); };
    display.compose_offscreen(composite);
    pixels(recorder, composite, both, "side-by-side composition");
    require(lifetime.expired(), "retired frame retained its source");
    display.set_owner(&overlay);
    overlay_output.flip();
    display.compose_offscreen(composite);
    pixels(recorder, composite, both, "foreground first flip without a copy");
    overlay_output.copy_scan(display::kDrc, drc);
    auto overlay_frame = overlay_output.flip().images;
    require(!overlay_frame[0], "unexpected overlay TV");
    display.compose_offscreen(composite);
    pixels(recorder, composite, [](unsigned x, unsigned y) {
        return x >= 4 && x < 12 ? pattern(x - 4,y) : black;
    }, "single GamePad");
    display.set_owner(&title);
    title_output.copy_scan(display::kDrc, drc);
    frame = title_output.flip().images;
    pixels(recorder, frame[0], [](auto, auto) { return red; }, "unmodified TV");
    auto stacked = std::make_shared<Image>(device, VkExtent2D{8, 17});
    display.compose_offscreen(stacked);
    pixels(recorder, stacked, [](unsigned x, unsigned y) {
        return y < 8 ? red : y == 8 ? black : pattern(x,y - 9);
    }, "stacked composition");
    // A window of its own shows each screen alone; with the GamePad out of the main window that
    // window keeps the TV, and a view of the GamePad alone still shows it.
    auto middle = [](auto picture) { return [picture](unsigned x, unsigned y) { return x >= 4 && x < 12 ? picture(x - 4, y) : black; }; };
    auto tv_only = middle([](auto, auto) { return red; });
    auto drc_only = middle(pattern);
    display.compose_offscreen(composite, 1);
    pixels(recorder, composite, tv_only, "TV alone");
    display.compose_offscreen(composite, 2);
    pixels(recorder, composite, drc_only, "GamePad alone");
    display.show_gamepad(false);
    display.compose_offscreen(composite, 3);
    pixels(recorder, composite, tv_only, "GamePad out of the window");
    display.compose_offscreen(composite, 2);
    pixels(recorder, composite, drc_only, "GamePad alone while hidden in the window");
    require(display.layout_for(2).drc.w == 8 && display.layout_for(2).tv.w == 0, "GamePad touch layout");
    require(display.layout_for(3).tv.w == 8 && display.layout_for(3).drc.w == 0, "main window touch layout");
    display.show_gamepad(true);
}

// Before any set_filter: the default must stay the bilinear blit. Each other filter must change the picture.
void filters(Device &device, Recorder &recorder, Display &display, Process &process) {
    using ::display::Filter;
    Display::Producer output(display, recorder, process);
    display.set_owner(&process);
    auto source = std::make_shared<Image>(device, VkExtent2D{8, 8});
    std::vector<uint8_t> texels;
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 8; ++x)
            texels.insert(texels.end(), {uint8_t((x + y) % 2 * 255), uint8_t(x % 3 * 120), uint8_t(y % 2 * 255), 255});
    recorder.upload(source, texels, 8);
    output.copy_scan(::display::kTv, source);
    const auto front = output.flip().images[::display::kTv];
    auto compose = [&](uint32_t size) {
        auto target = std::make_shared<Image>(device, VkExtent2D{size, size});
        display.compose_offscreen(target, 1);
        return recorder.readback(target);
    };
    auto blit = [&](uint32_t size, VkFilter filter) {
        auto target = std::make_shared<Image>(device, VkExtent2D{size, size});
        recorder.clear(target, {0, 0, 0, 1});
        const auto r = display.layout_for(1).tv;
        recorder.blit(front, target, {{r.x, r.y}, {uint32_t(r.w), uint32_t(r.h)}}, filter);
        return recorder.readback(target);
    };
    // Blits into the rect of the last composition.
    auto matches = [&](uint32_t size, VkFilter filter) {
        const auto picture = compose(size);
        return picture == blit(size, filter);
    };
    const auto bilinear = compose(20);
    require(bilinear == blit(20, VK_FILTER_LINEAR), "default output filter is not the bilinear blit");
    require(bilinear != blit(20, VK_FILTER_NEAREST), "bilinear and nearest references match");
    display.set_filter(Filter::Nearest);
    require(matches(20, VK_FILTER_NEAREST), "nearest output filter");
    for (auto filter : {Filter::SharpBilinear, Filter::Bicubic, Filter::Fsr}) {
        display.set_filter(filter);
        const auto scaled = compose(20);
        require(scaled != bilinear && scaled != blit(20, VK_FILTER_NEAREST), "output filter ignored");
        require(compose(8) == texels, "output filter changed a 1:1 picture");
    }
    display.set_filter(Filter::SharpBilinear);
    require(matches(16, VK_FILTER_NEAREST), "sharp bilinear at an integer scale");
    display.set_filter(Filter::Fsr);
    require(matches(5, VK_FILTER_LINEAR), "FSR downscale");
    // A thin stripe in every three columns must survive reduction, regardless of its phase.
    display.set_filter(Filter::Bilinear);
    auto stripes = std::make_shared<Image>(device, VkExtent2D{12, 12});
    std::vector<uint8_t> bands;
    for (unsigned i = 0; i < 12 * 12; ++i)
        bands.insert(bands.end(), {uint8_t(i % 3 == 0 ? 240 : 0), uint8_t(i / 12 % 3 == 1 ? 240 : 0), 0, 255});
    recorder.upload(stripes, bands, 12);
    output.copy_scan(::display::kTv, stripes, {4, 4});
    output.flip();
    for (unsigned size : {4, 2, 1}) {
        auto reduced = std::make_shared<Image>(device, VkExtent2D{size, size});
        display.compose_offscreen(reduced, 1);
        pixels(recorder, reduced, [](auto, auto) { return Pixel{80, 80, 0, 255}; }, "3x supersampling");
    }
    auto fractional = std::make_shared<Image>(device, VkExtent2D{8, 8});
    display.compose_offscreen(fractional, 1);
    pixels(recorder, fractional, [](unsigned x, unsigned) {
        return Pixel{uint8_t(x % 2 ? 0 : 160), 80, 0, 255};
    }, "3x supersampling at twice native size");
    require(compose(12) == bands, "supersampled 1:1 image changed");
    display.set_filter(Filter::Nearest);
    const auto point = compose(4);
    display.set_filter(Filter::Bilinear);
    output.copy_scan(::display::kTv, stripes);
    output.flip();
    require(compose(4) == point, "native 3:1 bilinear blit changed");
    // A flat picture stays flat through each shader filter, on both screens of one composition.
    const std::array<uint8_t, 4> flat{200, 40, 120, 255};
    recorder.clear(source, {200 / 255.f, 40 / 255.f, 120 / 255.f, 1});
    output.copy_scan(::display::kTv, source);
    output.copy_scan(::display::kDrc, source);
    output.flip();
    for (auto filter : {Filter::SharpBilinear, Filter::Bicubic, Filter::Fsr}) {
        display.set_filter(filter);
        auto both = std::make_shared<Image>(device, VkExtent2D{40, 17});
        display.compose_offscreen(both, 3);
        const auto layout = display.layout_for(3);
        require(layout.tv.w > 8 && layout.drc.w > 8, "flat picture is not upscaled");
        pixels(recorder, both, [&](unsigned x, unsigned y) {
            auto inside = [&](SDL_Rect r) { return int(x) >= r.x && int(x) < r.x + r.w && int(y) >= r.y && int(y) < r.y + r.h; };
            return inside(layout.tv) || inside(layout.drc) ? flat : black;
        }, "flat picture through an output filter");
    }
    display.set_filter(Filter::Bilinear);
}

// The CPU side of the color pass, within one step of rounding.
Pixel adjusted(Pixel p, float brightness, float contrast, float saturation) {
    float c[3];
    for (int i = 0; i < 3; ++i) c[i] = (std::pow(p[i] / 255.f, 1 / brightness) - 0.5f) * contrast + 0.5f;
    const float luma = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
    for (int i = 0; i < 3; ++i) p[i] = uint8_t(std::lround(std::clamp(luma + (c[i] - luma) * saturation, 0.f, 1.f) * 255));
    return p;
}

bool near(const std::vector<uint8_t> &picture, auto expected, uint32_t width) {
    for (size_t i = 0; i < picture.size(); ++i)
        if (std::abs(int(picture[i]) - int(expected(unsigned(i / 4 % width), unsigned(i / 4 / width))[i % 4])) > 1) return false;
    return true;
}

// After filters: each picture effect must change the picture, and with all of them back at their
// defaults the output must be the plain blit again.
void effects(Device &device, Recorder &recorder, Display &display, Process &process) {
    using ::display::Antialias;
    using ::display::Filter;
    Display::Producer output(display, recorder, process);
    display.set_owner(&process);
    auto source = std::make_shared<Image>(device, VkExtent2D{8, 8});
    // A hard diagonal edge over a gradient.
    std::vector<uint8_t> texels;
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 8; ++x)
            texels.insert(texels.end(), {uint8_t(x > y ? 220 : 30 + 10 * x), uint8_t(x > y ? 200 : 40), uint8_t(60 + 20 * y), 255});
    recorder.upload(source, texels, 8);
    output.copy_scan(::display::kTv, source);
    const auto front = output.flip().images[::display::kTv];
    auto compose = [&](uint32_t size) {
        auto target = std::make_shared<Image>(device, VkExtent2D{size, size});
        display.compose_offscreen(target, 1);
        return recorder.readback(target);
    };
    auto blit = [&](const ImagePtr &from, uint32_t size, VkFilter filter) {
        auto target = std::make_shared<Image>(device, VkExtent2D{size, size});
        recorder.clear(target, {0, 0, 0, 1});
        const auto r = display.layout_for(1).tv;
        recorder.blit(from, target, {{r.x, r.y}, {uint32_t(r.w), uint32_t(r.h)}}, filter);
        return recorder.readback(target);
    };
    const auto plain = compose(20);
    require(plain == blit(front, 20, VK_FILTER_LINEAR), "picture effects are on by default");

    // FXAA smooths the picture at its own size, before scaling.
    display.set_antialias(Antialias::Fxaa);
    const auto smoothed = compose(8);
    require(smoothed != texels, "FXAA ignored");
    auto antialiased = std::make_shared<Image>(device, VkExtent2D{8, 8});
    recorder.upload(antialiased, smoothed, 8);
    display.set_filter(Filter::Nearest);
    const auto doubled_smooth = compose(16);
    require(doubled_smooth == blit(antialiased, 16, VK_FILTER_NEAREST), "FXAA does not run before scaling");
    display.set_filter(Filter::Bilinear);
    display.set_antialias(Antialias::Off);

    // CAS sharpens after scaling, so a doubled picture no longer has uniform 2x2 blocks.
    display.set_sharpening(1);
    const auto sharpened = compose(20);
    require(sharpened != plain, "sharpening ignored");
    display.set_filter(Filter::Nearest);
    const auto doubled = compose(16);
    bool blocks = true;
    for (size_t i = 0; i < doubled.size(); ++i) {
        const size_t x = i / 4 % 16, y = i / 4 / 16, c = i % 4;
        blocks &= doubled[i] == doubled[4 * ((y & ~1) * 16 + (x & ~1)) + c];
    }
    require(!blocks, "sharpening does not run after scaling");
    display.set_filter(Filter::Bilinear);
    display.set_sharpening(0.2f);
    const auto lighter = compose(20);
    require(lighter != sharpened && lighter != plain, "sharpening strength ignored");
    display.set_sharpening(0);

    display.set_brightness(1.3f);
    require(compose(20) != plain, "brightness ignored");
    display.set_brightness(1);
    display.set_contrast(0.7f);
    require(compose(20) != plain, "contrast ignored");
    display.set_contrast(1);
    display.set_saturation(0);
    require(compose(20) != plain, "saturation ignored");
    display.set_saturation(1);
    require(compose(20) == plain, "picture effects at their defaults changed the output");

    // On a flat picture, sharpening and FXAA change nothing and color matches the CPU's, on both
    // screens of one composition at sizes that are not whole multiples.
    const Pixel flat{200, 40, 120, 255};
    recorder.clear(source, {200 / 255.f, 40 / 255.f, 120 / 255.f, 1});
    output.copy_scan(::display::kTv, source);
    output.copy_scan(::display::kDrc, source);
    output.flip();
    const struct { float brightness, contrast, saturation; } colors[] = {
        {1.5f, 1, 1}, {0.6f, 1, 1}, {1, 1.4f, 1}, {1, 0.5f, 1}, {1, 1, 0}, {1, 1, 2}, {1.2f, 1.3f, 0.5f}};
    display.set_antialias(Antialias::Fxaa);
    display.set_sharpening(1);
    for (const auto &color : colors) {
        display.set_brightness(color.brightness);
        display.set_contrast(color.contrast);
        display.set_saturation(color.saturation);
        for (auto filter : {Filter::Bilinear, Filter::Fsr}) {
            display.set_filter(filter);
            auto both = std::make_shared<Image>(device, VkExtent2D{40, 17});
            display.compose_offscreen(both, 3);
            const auto layout = display.layout_for(3);
            const Pixel expected = adjusted(flat, color.brightness, color.contrast, color.saturation);
            require(expected != flat, "color case changes nothing");
            require(near(recorder.readback(both), [&](unsigned x, unsigned y) {
                auto inside = [&](SDL_Rect r) { return int(x) >= r.x && int(x) < r.x + r.w && int(y) >= r.y && int(y) < r.y + r.h; };
                return inside(layout.tv) || inside(layout.drc) ? expected : black;
            }, 40), "flat picture through the picture effects");
        }
    }
    display.set_filter(Filter::Bilinear);
    display.set_antialias(Antialias::Off);
    display.set_sharpening(0);
    display.set_brightness(1);
    display.set_contrast(1);
    display.set_saturation(1);
}

float half_float(const uint8_t *p) {
    const uint16_t h = uint16_t(p[0] | p[1] << 8);
    const int exponent = h >> 10 & 31, mantissa = h & 1023;
    const float magnitude = exponent ? std::ldexp(float(1024 + mantissa), exponent - 25) : std::ldexp(float(mantissa), -24);
    return h & 0x8000 ? -magnitude : magnitude;
}

double pq(double nits) {
    const double y = std::pow(std::clamp(nits / 10000, 0.0, 1.0), 0.1593017578125);
    return std::pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);
}

// The SDR to HDR conversion against values worked out from the sRGB, BT.2020 and PQ (SMPTE ST 2084)
// definitions, and the Qt view's images, which stay SDR whatever the HDR setting says.
void hdr(Device &device, Recorder &recorder, Display &display, Process &process) {
    const std::vector<uint8_t> texels{0, 0, 0, 255, 128, 128, 128, 255, 255, 255, 255, 255, 255, 0, 0, 255};
    auto source = std::make_shared<Image>(device, VkExtent2D{4, 1});
    recorder.upload(source, texels, 4);
    OutputFilter filter(device);
    auto encode = [&](HdrOutput output) {
        auto target = std::make_shared<Image>(device, VkExtent2D{4, 1}, VK_FORMAT_R16G16B16A16_SFLOAT);
        filter.encode_hdr(recorder, source, target, output);
        const auto bytes = recorder.readback_plane(target, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 8);
        std::array<std::array<float, 3>, 4> rgb;
        for (size_t i = 0; i < 4; ++i)
            for (size_t c = 0; c < 3; ++c) rgb[i][c] = half_float(&bytes[8 * i + 2 * c]);
        return rgb;
    };
    auto close = [](float got, double want, double tolerance, const char *what) {
        if (std::abs(got - want) > tolerance) {
            std::fprintf(stderr, "%s: expected %.5f got %.5f\n", what, want, got);
            throw std::runtime_error("HDR conversion mismatch");
        }
    };
    const double gray = std::pow((128 / 255.0 + 0.055) / 1.055, 2.4);

    // scRGB: 1.0 is 80 nits, so SDR white sits at paper white / 80.
    const auto scrgb = encode({false, 203, 0});
    for (size_t c = 0; c < 3; ++c) {
        close(scrgb[0][c], 0, 1e-6, "scRGB black");
        close(scrgb[1][c], gray * 203 / 80, 2e-3, "scRGB mid gray");
        close(scrgb[2][c], 203 / 80.0, 2e-3, "scRGB white");
    }
    close(scrgb[3][0], 203 / 80.0, 2e-3, "scRGB red");
    close(scrgb[3][1], 0, 1e-6, "scRGB red green");
    close(encode({false, 300, 0})[2][1], 300 / 80.0, 3e-3, "scRGB white at 300 nits");

    // HDR10: PQ of nits in BT.2020. PQ(203 nits) is 58% (ITU-R BT.2408).
    auto hdr10 = encode({true, 203, 0});
    for (size_t c = 0; c < 3; ++c) {
        close(hdr10[0][c], pq(0), 1e-3, "PQ black");
        close(hdr10[1][c], pq(gray * 203), 1e-3, "PQ mid gray");
        close(hdr10[2][c], 0.5807, 1e-3, "PQ white");
    }
    close(hdr10[3][0], pq(0.627404 * 203), 1e-3, "PQ red in BT.2020");
    close(hdr10[3][1], pq(0.069097 * 203), 1e-3, "PQ red's green in BT.2020");
    close(hdr10[3][2], pq(0.016391 * 203), 1e-3, "PQ red's blue in BT.2020");

    // Highlight expansion doubles SDR white at full strength and leaves mid gray within 1%.
    const auto boosted = encode({false, 203, 1});
    close(boosted[2][0], 2 * 203 / 80.0, 4e-3, "expanded white");
    require(boosted[1][0] > scrgb[1][0] && boosted[1][0] < scrgb[1][0] * 1.01, "expansion moved mid gray");
    close(boosted[0][0], 0, 1e-6, "expanded black");

    Display::Producer output(display, recorder, process);
    display.set_owner(&process);
    output.copy_scan(::display::kTv, source);
    output.flip();
    auto compose = [&] {
        auto target = std::make_shared<Image>(device, VkExtent2D{12, 3});
        display.compose_offscreen(target, 1);
        return recorder.readback(target);
    };
    const auto sdr = compose();
    display.set_hdr(true, 300, 0.5f);
    require(compose() == sdr, "HDR setting changed the Qt view's image");
    require(!display.hdr_output(), "HDR without a swapchain");
    display.set_hdr(false);
}

double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void show(Display &display) {
    auto start = Clock::now();
    do {
        SDL_Event event{};
        for (unsigned i = 0; i < 64 && SDL_PollEvent(&event); ++i) {
            if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                throw std::runtime_error("display closed during presentation");
        }
        if (display.present()) return;
        SDL_Delay(1);
    } while (elapsed(start) < 5000);
    throw std::runtime_error("swapchain did not present in five seconds");
}

// Reuse the same device and display across play sessions, including a resize.
// The UI gets a sampled image and the recorder must never download its pixels.
void library_frames(Device &device, Recorder &main, Display &display) {
    display.set_owner(nullptr);
    for (unsigned n = 0; n < 3; ++n) {
        Process game;
        display.set_owner(&game);
        require(!display.ui_frame(3, {1426, 1000}), "new title inherited a frame");
        {
            Recorder guest(device);
            Display::Producer output(display, guest, game);
            auto source = std::make_shared<Image>(device, VkExtent2D{8, 8});
            guest.clear(source, {1, 0, 0, 1});
            output.copy_scan(display::kTv, source);
            output.flip();
            main.take_activity();
            NoReadbackScope forbid;
            auto first = display.ui_frame(3, {1426, 1000});
            require(first && first == display.ui_frame(3, {1426, 1000}), "UI frame was not reused");
            require(display.ui_frame(3, {853, 480}) != VK_NULL_HANDLE, "resized UI frame missing");
            require(!main.take_activity().readback_bytes, "UI read pixels back to the host");
        }
        display.set_owner(nullptr);
        require(!display.ui_frame(3, {853, 480}), "library kept a stopped game's frame");
    }
}

void threaded_flip(Device &device, Recorder &main, Display &display, Process &process, bool windowed) {
    display.set_owner(&process);
    std::promise<void> published, sampled;
    auto publication = published.get_future();
    auto sampling = sampled.get_future();
    auto work = std::async(std::launch::async, [&] {
        Recorder producer(device);
        Display::Producer output(display, producer, process);
        auto image = std::make_shared<Image>(device, VkExtent2D{8, 8});
        producer.clear(image, {1, 0, 0, 1});
        output.copy_scan(display::kTv, image);
        output.flip();
        published.set_value();
        require(sampling.wait_for(std::chrono::seconds(5)) == std::future_status::ready, "main thread did not sample");
        for (size_t i = 0; i < 2 * producer.frame_count(); ++i) {
            producer.clear(image, {0, 1, 0, 1});
            output.copy_scan(display::kTv, image);
            output.flip();
        }
    });
    if (publication.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        work.get();
        throw std::runtime_error("renderer thread did not publish");
    }
    require(display.snapshot().ready > 0, "missing scan submission");
    if (windowed) show(display);
    auto image = std::make_shared<Image>(device, VkExtent2D{8, 8});
    display.compose_offscreen(image);
    sampled.set_value(); // Leave this read recorded while the producer flips past its frame ring.
    work.get();
    pixels(main, image, [](auto, auto) { return red; }, "renderer-thread publication");
    display.compose_offscreen(image);
    pixels(main, image, [](auto, auto) { return Pixel{0, 255, 0, 255}; }, "later publication");
    if (windowed) show(display);
}

void format_change(Device &device, Recorder &recorder, Display &display, Process &process) {
    Display::Producer output(display, recorder, process);
    display.set_owner(&process);
    for (auto format : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_B8G8R8A8_UNORM}) {
        auto source = std::make_shared<Image>(device, VkExtent2D{4, 4}, format);
        recorder.clear(source, {1, 0, 0, 1});
        output.copy_scan(display::kTv, source);
        require(output.flip().images[0]->format == format, "scan did not preserve its format");
    }
    auto image = std::make_shared<Image>(device, VkExtent2D{4, 4});
    display.compose_offscreen(image);
    pixels(recorder, image, [](auto, auto) { return red; }, "BGRA to RGBA composition");
    for (auto invalid : {display::kTv, static_cast<display::Output>(2)}) {
        try {
            output.copy_scan(invalid, invalid == display::kTv ? nullptr : image);
            throw std::runtime_error("accepted invalid scan input");
        } catch (const std::invalid_argument &) {}
    }
}

void rollback(Device &device, Recorder &recorder) {
    auto image = std::make_shared<Image>(device, VkExtent2D{4, 4});
    recorder.clear(image, {1, 0, 0, 1});
    pixels(recorder, image, [](auto, auto) { return red; }, "committed clear");
    recorder.clear(image, {0, 1, 0, 1});
    try {
        recorder.clear({}, {0, 0, 0, 0});
        throw std::runtime_error("missing operation failure");
    } catch (const std::invalid_argument &) {}
    pixels(recorder, image, [](auto, auto) { return Pixel{0, 255, 0, 255}; }, "preserved pending clear");
#ifdef GX2_TEST_WRAP_WSI
    recorder.clear(image, {0, 0, 1, 1});
    next_submit = VK_ERROR_OUT_OF_HOST_MEMORY;
    try {
        recorder.submit();
        throw std::runtime_error("missing submit failure");
    } catch (const Error &e) { require(e.result == VK_ERROR_OUT_OF_HOST_MEMORY, "unexpected submit failure"); }
    pixels(recorder, image, [](auto, auto) { return Pixel{0, 255, 0, 255}; }, "discarded submit");
#endif
}

#ifdef GX2_TEST_WRAP_WSI
void scan_receipt(Device &device, Display &display, Process &process) {
    Recorder producer(device);
    Display::Producer output(display, producer, process);
    auto image = std::make_shared<Image>(device, VkExtent2D{4, 4});
    producer.clear(image, {1, 0, 0, 1});
    output.copy_scan(display::kTv, image);
    auto first = output.flip();
    producer.clear(image, {0, 1, 0, 1});
    output.copy_scan(display::kTv, image);
    next_submit = VK_ERROR_OUT_OF_HOST_MEMORY;
    try {
        output.flip();
        throw std::runtime_error("missing scan submission failure");
    } catch (const Error &e) { require(e.result == VK_ERROR_OUT_OF_HOST_MEMORY, "unexpected scan failure"); }
    output.copy_scan(display::kDrc, image);
    auto next = output.flip();
    require(next.images[0] == first.images[0] && next.images[1], "published an unsubmitted TV scan");

    const VkExtent2D size{3, 4};
    output.copy_scan(display::kTv, image, size, size);
    producer.finish(false);
    next_begin = VK_ERROR_OUT_OF_HOST_MEMORY;
    try {
        output.copy_scan(display::kTv, image);
        throw std::runtime_error("missing scan recording failure");
    } catch (const Error &e) { require(e.result == VK_ERROR_OUT_OF_HOST_MEMORY, "unexpected recording failure"); }
    auto saved = output.flip();
    require(saved.images[0] && saved.images[0]->extent.width == 3 && saved.native[0].width == 3,
            "lost a submitted scan on a later recording failure");
    producer.clear(image, {1, 0, 0, 1});
    output.prepare_scans();
    auto ready = producer.finish(false);
    output.copy_scan(display::kTv, image, size, size);
    auto prepared = output.flip();
    require(prepared.ready == ready && prepared.images[0]->extent.width == 3, "resubmitted a prepared scan");
    pixels(producer, prepared.images[0], [](auto, auto) { return red; }, "prepared scan");
    producer.clear(image, {0, 1, 0, 1});
    output.prepare_scans();
    producer.finish(false);
    producer.clear(image, {1, 0, 0, 1});
    output.copy_scan(display::kTv, image, size, size);
    pixels(producer, output.flip().images[0], [](auto, auto) { return red; }, "stale prepared scan");
}

void acquire_failures(Display &display) {
    trace_acquire = true;
    show(display);
    for (auto result : {VK_TIMEOUT, VK_NOT_READY, VK_ERROR_OUT_OF_DATE_KHR, VK_ERROR_SURFACE_LOST_KHR}) {
        auto previous = beginnings;
        next_acquire = result;
        require(!display.present(), "ignored acquisition failure");
        require(beginnings == previous, "failed acquire began recording");
        show(display);
    }
    next_submit = VK_ERROR_OUT_OF_HOST_MEMORY;
    try {
        display.present();
        throw std::runtime_error("missing post-acquire failure");
    } catch (const Error &e) { require(e.result == VK_ERROR_OUT_OF_HOST_MEMORY, "unexpected post-acquire failure"); }
    require(acquire_wait != 0, "abandoned acquire signal did not get a consuming submit");
    for (int i = 0; i < 6; ++i) show(display);
    trace_acquire = false;
    acquired_signal = {};
}

void acquire_stages(Display &display) {
    trace_acquire = true;
    show(display);
    require(acquire_wait == VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, "WSI semaphore did not wait at transfer");
    require(acquire_barrier == acquire_wait, "first WSI barrier did not chain from the acquire wait");
    trace_acquire = false;
    acquired_signal = {};
}
#endif

void window_cases(Device &device, Recorder &recorder, Display &display, SDL_Window *window, bool minimize, bool faults) {
#ifdef GX2_TEST_WRAP_WSI
    if (faults) {
        for (auto failure : {VK_ERROR_OUT_OF_DATE_KHR, VK_ERROR_SURFACE_LOST_KHR}) {
            next_acquire = failure;
            require(!display.present(), "ignored acquire failure");
            show(display);
            next_present = failure;
            require(!display.present(), "ignored queued present failure");
            show(display);
        }
        next_present = VK_ERROR_OUT_OF_HOST_MEMORY;
        try {
            display.present();
            throw std::runtime_error("ignored unqueued present failure");
        } catch (const Error &e) {
            require(e.result == VK_ERROR_OUT_OF_HOST_MEMORY, "unexpected present error");
        }
        show(display);
        std::puts("recovered injected acquire/present out-of-date, surface loss and unqueued allocation failure");
    }
#else
    require(!faults, "fixture needs GNU linker wrapping for injected WSI errors");
#endif
    for (int size : {192, 224, 256, 288}) {
        require(SDL_SetWindowSize(window, size, size / 2), SDL_GetError());
        require(SDL_SyncWindow(window), SDL_GetError());
        show(display);
        int w, h;
        require(SDL_GetWindowSizeInPixels(window, &w, &h), SDL_GetError());
        require(display.layout.pixel_width == w && display.layout.pixel_height == h, "stale composition extent");
    }
    auto minimize_window = [&] {
        require(SDL_MinimizeWindow(window), SDL_GetError());
        require(SDL_SyncWindow(window), SDL_GetError());
        require(SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED, "window manager did not minimize");
        require(!display.present(), "presented a minimized window");
    };
    // Wayland's xdg-shell has no client request to restore a minimized window.
    // Exercise minimized teardown there and automated restore on X11.
    bool wayland = std::string_view(SDL_GetCurrentVideoDriver()) == "wayland";
    if (minimize && !wayland) {
        minimize_window();
        require(SDL_RestoreWindow(window), SDL_GetError());
        require(SDL_SyncWindow(window), SDL_GetError());
        show(display);
    }
    // HDR follows the setting on the next present, or stays SDR on a surface without HDR formats.
    require(!display.hdr_output(), "HDR swapchain while HDR is off");
    display.set_hdr(true);
    show(display);
    const auto output = display.hdr_output();
    std::printf("HDR swapchain: %s\n", !output ? "not offered, SDR" : output->pq ? "HDR10 PQ" : "scRGB");
    display.set_hdr(true, 250, 0.5f);
    show(display);
    require(display.hdr_output() == (output ? std::optional(HdrOutput{output->pq, 250, 0.5f}) : std::nullopt),
            "HDR brightness ignored");
    display.set_hdr(false);
    show(display);
    require(!display.hdr_output(), "HDR swapchain kept after HDR was turned off");
    require(SDL_HideWindow(window), SDL_GetError());
    require(!display.present(), "presented a hidden window");
    require(SDL_ShowWindow(window), SDL_GetError());
    recorder.enable_timings();
    for (int i = 0; i < 4; ++i) show(display);
    std::vector<double> times, gpu_times;
    for (int i = 0; i < 64; ++i) {
        auto start = Clock::now();
        show(display);
        times.push_back(elapsed(start));
        if (recorder.last_timing) gpu_times.push_back(*recorder.last_timing);
    }
    check(device.idle(), "fixture idle");
    show(display);
    require(display.retired_generations() == 0, "retired swapchains were not reclaimed");
    std::ranges::sort(times);
    auto median = [](const std::vector<double> &t) { return (t[(t.size()-1)/2] + t[t.size()/2]) / 2; };
    auto p95 = [](const std::vector<double> &t) { return t[(t.size()*95 + 99)/100 - 1]; };
    std::printf("FIFO present host elapsed, 64 frames: median %.3f ms, p95 %.3f ms\n", median(times), p95(times));
    if (!gpu_times.empty()) {
        std::ranges::sort(gpu_times);
        std::printf("GPU composition, %zu batches: median %.3f ms, p95 %.3f ms\n",
                    gpu_times.size(), median(gpu_times), p95(gpu_times));
    }
    if (minimize && wayland) minimize_window();
}
} // namespace

int main(int argc, char **argv) try {
    Options options{true, false, true};
    bool wsi = false, minimize = false, faults = false, inject_warning = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--window") wsi = true;
        else if (arg == "--minimize") minimize = wsi = true;
        else if (arg == "--wsi-errors") faults = wsi = true;
        else if (arg == "--no-optional") options.disable_optional = true;
        else if (arg == "--unexpected-warning") inject_warning = true;
        else if (arg == "--timing") { options.validation = false; options.gpu_timing = true; }
        else throw std::invalid_argument("unknown fixture argument");
    }
    Diagnostics diagnostics;
    auto *diagnostic_switch = std::getenv("RECOMP_VK_VALIDATION");
    require(Options{}.validation == (diagnostic_switch && std::string_view(diagnostic_switch) == "1"),
            "unexpected default validation setting");
    {
        Window window(nullptr, SDL_DestroyWindow);
        if (wsi) {
            require(SDL_Init(SDL_INIT_VIDEO), SDL_GetError());
            window = create_window(160, 96);
        }
        auto start = Clock::now();
        Device device(window.get(), options, diagnostics);
        {
            auto progress = device.make_work_wait();
            const auto target = device.last_submitted() + 1;
            require(!progress->wait(target, 1, 0), "CP wait passed without a signal");
            progress->signal(1);
            require(progress->wait(target, 1, 0) && device.completed() < target, "lost host wake before CP parked");
            device.submit({}, {}, {});
            require(progress->wait(target, 2, 2000000000ull), "GPU completion did not wake CP");
        }
        Recorder recorder(device);
        {
            Recorder timed(device);
            timed.enable_timings();
            for (size_t i = 0; i < timed.frame_count()+3; ++i) timed.submit();
            timed.finish(true);
            auto timings = timed.take_activity();
            require(timings.gpu_batches == (device.timestamp_bits ? timed.frame_count()+3 : 0), "lost or duplicated GPU timings");
            require(timed.take_activity().gpu_batches == 0, "GPU timings carried over");
            timed.submit();
            auto guest = std::async(std::launch::async, [&] {
                timed.enter_guest_thread([] {});
                timed.finish(true);
                return timed.take_activity();
            });
            require(guest.get().gpu_batches == (device.timestamp_bits ? 1u : 0u), "lost the parked thread's GPU timing");
            timed.enter_guest_thread([] {});
            require(timed.take_activity().gpu_batches == 0, "GPU timing repeated on thread resume");
        }
        Display display(device, recorder, window.get());
        std::printf("device/recorder setup %.3f ms\n", elapsed(start));
        Process title, overlay;
        auto linker = std::async(std::launch::async, [&] { check_graphics_layout(device); });
        scans(device, recorder, display, title, overlay);
        Process filtered;
        filters(device, recorder, display, filtered);
        Process effected;
        effects(device, recorder, display, effected);
        Process converted;
        hdr(device, recorder, display, converted);
        Process root, home;
        check_scan_transfer(device, display, root, home);
        linker.get();
        check_bindless(device, recorder);
        if (wsi) {
            auto first = Clock::now();
            show(display);
            std::printf("first swapchain/present %.3f ms\n", elapsed(first));
        }
        Process other, reformatted;
        library_frames(device, recorder, display);
        threaded_flip(device, recorder, display, other, wsi);
        rollback(device, recorder);
        format_change(device, recorder, display, reformatted);
        std::puts("threaded publication, held scan, operation/submit rollback and BGRA scan passed");
#ifdef GX2_TEST_WRAP_WSI
        scan_receipt(device, display, reformatted);
        if (wsi) {
            acquire_failures(display);
            acquire_stages(display);
            std::puts("failed acquire, abandoned signal and transfer-stage acquire chain passed");
        }
#endif
        if (wsi) window_cases(device, recorder, display, window.get(), minimize, faults);
        auto pending = std::make_shared<Image>(device, VkExtent2D{32, 8});
        recorder.clear(pending, {0, 0, 1, 1});
        recorder.submit(); // Tear down with guest resources still in a frame slot.
    }
    if (wsi) SDL_Quit();
    if (inject_warning) {
        // The same text under a different validation rule must still fail this gate.
        VkDebugUtilsMessengerCallbackDataEXT warning{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT};
        warning.pMessageIdName = "Fixture-UnrelatedValidationRule";
        warning.pMessage = "there is no VkRenderingInfo::pColorAttachments[2] (imageView is VK_NULL_HANDLE) and this write is unused.";
        diagnostics.record(VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,warning);
    }
    diagnostics.print();
    require(diagnostics.clean(), "Vulkan validation diagnostics during run or teardown");
    std::printf("exact dual-scan RGBA passed; validation=%d, optional=%d, window=%d\n",
        options.validation, !options.disable_optional, wsi);
    return 0;
} catch (const std::exception &e) {
    std::fprintf(stderr, "gx2_vk_display_test: %s\n", e.what());
    return 1;
}
