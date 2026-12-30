#include "gx2_vk_display.h"
#include "runtime.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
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

#ifdef GX2_TEST_WRAP_SUBMIT
namespace {
thread_local VkResult next_submit = VK_SUCCESS, next_begin = VK_SUCCESS;
}
extern "C" VkResult __real_vkBeginCommandBuffer(VkCommandBuffer, const VkCommandBufferBeginInfo *);
extern "C" VkResult __wrap_vkBeginCommandBuffer(VkCommandBuffer cmd, const VkCommandBufferBeginInfo *info) {
    if (next_begin != VK_SUCCESS) return std::exchange(next_begin, VK_SUCCESS);
    return __real_vkBeginCommandBuffer(cmd, info);
}
extern "C" VkResult __real_vkQueueSubmit2(VkQueue, uint32_t, const VkSubmitInfo2 *, VkFence);
extern "C" VkResult __wrap_vkQueueSubmit2(VkQueue q, uint32_t count, const VkSubmitInfo2 *submits, VkFence fence) {
    if (next_submit != VK_SUCCESS) return std::exchange(next_submit, VK_SUCCESS);
    return __real_vkQueueSubmit2(q, count, submits, fence);
}
namespace {
// A Vulkan 1.2 device (RECOMP_VK_HIDE=Vulkan1.3) loads the extension commands instead of the linked ones.
PFN_vkQueueSubmit2 submit2_khr;
VkResult traced_submit2_khr(VkQueue q, uint32_t count, const VkSubmitInfo2 *submits, VkFence fence) {
    if (next_submit != VK_SUCCESS) return std::exchange(next_submit, VK_SUCCESS);
    return submit2_khr(q, count, submits, fence);
}
}
extern "C" PFN_vkVoidFunction __real_vkGetDeviceProcAddr(VkDevice, const char *);
extern "C" PFN_vkVoidFunction __wrap_vkGetDeviceProcAddr(VkDevice device, const char *name) {
    auto function = __real_vkGetDeviceProcAddr(device, name);
    if (function && !std::strcmp(name, "vkQueueSubmit2KHR")) {
        submit2_khr = reinterpret_cast<PFN_vkQueueSubmit2>(function);
        return reinterpret_cast<PFN_vkVoidFunction>(traced_submit2_khr);
    }
    return function;
}
#endif

namespace {
void require(bool ok, const char *message) {
    if (!ok) throw std::runtime_error(message);
}

using Pixel = std::array<uint8_t, 4>;
constexpr Pixel red{255, 0, 0, 255}, black{0, 0, 0, 255};
Pixel pattern(unsigned x, unsigned y) {
    return {uint8_t(11 * x), uint8_t(23 * y), uint8_t(31 + x + y), uint8_t(255 - y)};
}

template<class Expected>
void pixels(Recorder &recorder, const ImagePtr &image, Expected expected, const char *name) {
    auto rgba = recorder.readback(image);
    for (unsigned y = 0; y < image->extent.height; ++y) {
        for (unsigned x = 0; x < image->extent.width; ++x) {
            auto pos = rgba.begin() + 4 * (size_t(image->extent.width) * y + x);
            auto p = expected(x, y);
            if (!std::equal(p.begin(), p.end(), pos)) {
                std::fprintf(stderr, "%s pixel (%u,%u) expected %u,%u,%u,%u got %u,%u,%u,%u\n", name, x, y, p[0], p[1],
                             p[2], p[3], pos[0], pos[1], pos[2], pos[3]);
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
    std::vector<uint8_t> padded(4 * (7 * pitch + 8), 0xcd);
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 8; ++x) std::ranges::copy(pattern(x, y), padded.begin() + 4 * (y * pitch + x));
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
    auto both = [](unsigned x, unsigned y) { return x < 8 ? red : x == 8 ? black : pattern(x - 9, y); };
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
    pixels(
        recorder, composite, [](unsigned x, unsigned y) { return x >= 4 && x < 12 ? pattern(x - 4, y) : black; },
        "single GamePad");
    display.set_owner(&title);
    title_output.copy_scan(display::kDrc, drc);
    frame = title_output.flip().images;
    pixels(recorder, frame[0], [](auto, auto) { return red; }, "unmodified TV");
    auto stacked = std::make_shared<Image>(device, VkExtent2D{8, 17});
    display.compose_offscreen(stacked);
    pixels(
        recorder, stacked, [](unsigned x, unsigned y) { return y < 8    ? red
                                                               : y == 8 ? black
                                                                        : pattern(x, y - 9); },
        "stacked composition");
    // A window of its own shows each screen alone; with the GamePad out of the main window that
    // window keeps the TV, and a view of the GamePad alone still shows it.
    auto middle = [](auto picture) {
        return [picture](unsigned x, unsigned y) { return x >= 4 && x < 12 ? picture(x - 4, y) : black; };
    };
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
    pixels(
        recorder, fractional, [](unsigned x, unsigned) { return Pixel{uint8_t(x % 2 ? 0 : 160), 80, 0, 255}; },
        "3x supersampling at twice native size");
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
        pixels(
            recorder, both,
            [&](unsigned x, unsigned y) {
                auto inside = [&](SDL_Rect r) {
                    return int(x) >= r.x && int(x) < r.x + r.w && int(y) >= r.y && int(y) < r.y + r.h;
                };
                return inside(layout.tv) || inside(layout.drc) ? flat : black;
            },
            "flat picture through an output filter");
    }
    display.set_filter(Filter::Bilinear);
}

// The CPU side of the color pass, within one step of rounding.
Pixel adjusted(Pixel p, float brightness, float contrast, float saturation) {
    float c[3];
    for (int i = 0; i < 3; ++i) c[i] = (std::pow(p[i] / 255.f, 1 / brightness) - 0.5f) * contrast + 0.5f;
    const float luma = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
    for (int i = 0; i < 3; ++i)
        p[i] = uint8_t(std::lround(std::clamp(luma + (c[i] - luma) * saturation, 0.f, 1.f) * 255));
    return p;
}

bool near(const std::vector<uint8_t> &picture, auto expected, uint32_t width) {
    for (size_t i = 0; i < picture.size(); ++i)
        if (std::abs(int(picture[i]) - int(expected(unsigned(i / 4 % width), unsigned(i / 4 / width))[i % 4])) > 1)
            return false;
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
            texels.insert(texels.end(),
                          {uint8_t(x > y ? 220 : 30 + 10 * x), uint8_t(x > y ? 200 : 40), uint8_t(60 + 20 * y), 255});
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
    const struct {
        float brightness, contrast, saturation;
    } colors[] = {{1.5f, 1, 1}, {0.6f, 1, 1}, {1, 1.4f, 1}, {1, 0.5f, 1}, {1, 1, 0}, {1, 1, 2}, {1.2f, 1.3f, 0.5f}};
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
            require(near(
                        recorder.readback(both),
                        [&](unsigned x, unsigned y) {
                            auto inside = [&](SDL_Rect r) {
                                return int(x) >= r.x && int(x) < r.x + r.w && int(y) >= r.y && int(y) < r.y + r.h;
                            };
                            return inside(layout.tv) || inside(layout.drc) ? expected : black;
                        },
                        40),
                    "flat picture through the picture effects");
        }
    }
    display.set_filter(Filter::Bilinear);
    display.set_antialias(Antialias::Off);
    display.set_sharpening(0);
    display.set_brightness(1);
    display.set_contrast(1);
    display.set_saturation(1);
}

double elapsed(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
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

void threaded_flip(Device &device, Recorder &main, Display &display, Process &process) {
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
    auto image = std::make_shared<Image>(device, VkExtent2D{8, 8});
    display.compose_offscreen(image);
    sampled.set_value(); // Leave this read recorded while the producer flips past its frame ring.
    work.get();
    pixels(main, image, [](auto, auto) { return red; }, "renderer-thread publication");
    display.compose_offscreen(image);
    pixels(main, image, [](auto, auto) { return Pixel{0, 255, 0, 255}; }, "later publication");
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
#ifdef GX2_TEST_WRAP_SUBMIT
    recorder.clear(image, {0, 0, 1, 1});
    next_submit = VK_ERROR_OUT_OF_HOST_MEMORY;
    try {
        recorder.submit();
        throw std::runtime_error("missing submit failure");
    } catch (const Error &e) {
        require(e.result == VK_ERROR_OUT_OF_HOST_MEMORY, "unexpected submit failure");
    }
    pixels(recorder, image, [](auto, auto) { return Pixel{0, 255, 0, 255}; }, "discarded submit");
#endif
}

#ifdef GX2_TEST_WRAP_SUBMIT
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
    } catch (const Error &e) {
        require(e.result == VK_ERROR_OUT_OF_HOST_MEMORY, "unexpected scan failure");
    }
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
    } catch (const Error &e) {
        require(e.result == VK_ERROR_OUT_OF_HOST_MEMORY, "unexpected recording failure");
    }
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
#endif
} // namespace

int main(int argc, char **argv) try {
    Options options{true, false, true};
    bool inject_warning = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--no-optional") options.disable_optional = true;
        else if (arg == "--unexpected-warning") inject_warning = true;
        else throw std::invalid_argument("unknown fixture argument");
    }
    Diagnostics diagnostics;
    auto *diagnostic_switch = std::getenv("RECOMP_VK_VALIDATION");
    require(Options{}.validation == (diagnostic_switch && std::string_view(diagnostic_switch) == "1"),
            "unexpected default validation setting");
    {
        auto start = Clock::now();
        Device device(options, diagnostics);
        {
            auto progress = device.make_work_wait();
            const auto target = device.last_submitted() + 1;
            require(!progress->wait(target, 1, 0), "CP wait passed without a signal");
            progress->signal(1);
            require(progress->wait(target, 1, 0) && device.completed() < target, "lost host wake before CP parked");
            device.submit({});
            require(progress->wait(target, 2, 2000000000ull), "GPU completion did not wake CP");
        }
        Recorder recorder(device);
        {
            Recorder timed(device);
            timed.enable_timings();
            for (size_t i = 0; i < timed.frame_count() + 3; ++i) timed.submit();
            timed.finish(true);
            auto timings = timed.take_activity();
            require(timings.gpu_batches == (device.timestamp_bits ? timed.frame_count() + 3 : 0),
                    "lost or duplicated GPU timings");
            require(timed.take_activity().gpu_batches == 0, "GPU timings carried over");
            timed.submit();
            auto guest = std::async(std::launch::async, [&] {
                timed.enter_guest_thread([] {});
                timed.finish(true);
                return timed.take_activity();
            });
            require(guest.get().gpu_batches == (device.timestamp_bits ? 1u : 0u),
                    "lost the parked thread's GPU timing");
            timed.enter_guest_thread([] {});
            require(timed.take_activity().gpu_batches == 0, "GPU timing repeated on thread resume");
        }
        Display display(device, recorder);
        std::printf("device/recorder setup %.3f ms\n", elapsed(start));
        Process title, overlay;
        auto linker = std::async(std::launch::async, [&] { check_graphics_layout(device); });
        scans(device, recorder, display, title, overlay);
        Process filtered;
        filters(device, recorder, display, filtered);
        Process effected;
        effects(device, recorder, display, effected);
        Process root, home;
        check_scan_transfer(device, display, root, home);
        linker.get();
        check_bindless(device, recorder);
        Process other, reformatted;
        library_frames(device, recorder, display);
        threaded_flip(device, recorder, display, other);
        rollback(device, recorder);
        format_change(device, recorder, display, reformatted);
        std::puts("threaded publication, held scan, operation/submit rollback and BGRA scan passed");
#ifdef GX2_TEST_WRAP_SUBMIT
        scan_receipt(device, display, reformatted);
#endif
        auto pending = std::make_shared<Image>(device, VkExtent2D{32, 8});
        recorder.clear(pending, {0, 0, 1, 1});
        recorder.submit(); // Tear down with guest resources still in a frame slot.
    }
    if (inject_warning) {
        // The same text under a different validation rule must still fail this gate.
        VkDebugUtilsMessengerCallbackDataEXT warning{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT};
        warning.pMessageIdName = "Fixture-UnrelatedValidationRule";
        warning.pMessage =
            "there is no VkRenderingInfo::pColorAttachments[2] (imageView is VK_NULL_HANDLE) and this write is unused.";
        diagnostics.record(VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT, warning);
    }
    diagnostics.print();
    require(diagnostics.clean(), "Vulkan validation diagnostics during run or teardown");
    std::printf("exact dual-scan RGBA passed; validation=%d, optional=%d\n", options.validation,
                !options.disable_optional);
    return 0;
} catch (const std::exception &e) {
    std::fprintf(stderr, "gx2_vk_display_test: %s\n", e.what());
    return 1;
}
