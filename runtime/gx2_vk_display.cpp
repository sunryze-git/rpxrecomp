#include "frame_timeline.h"
#include "gx2_vk_display.h"
#include "runtime.h"
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_vulkan.h>
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gx2::vk {
namespace {

const std::optional<display::Filter> &forced_filter() {
    static const auto filter = []() -> std::optional<display::Filter> {
        const char *text = std::getenv("RECOMP_OUTPUT_FILTER");
        if (!text || !*text) return {};
        auto parsed = display::parse_filter(text);
        if (!parsed)
            std::fprintf(stderr, "RECOMP_OUTPUT_FILTER=%s ignored: use nearest, bilinear, sharp-bilinear, bicubic or fsr\n", text);
        return parsed;
    }();
    return filter;
}

// Each part of the picture that a valid RECOMP_OUTPUT_AA, RECOMP_OUTPUT_SHARPEN, RECOMP_OUTPUT_COLOR or
// RECOMP_OUTPUT_HDR sets. An HDR output without a value is off.
struct ForcedPicture {
    std::optional<display::Antialias> antialias;
    std::optional<float> sharpening;
    std::optional<std::array<float, 3>> color;
    std::optional<std::optional<HdrOutput>> hdr;
};

const ForcedPicture &forced_picture() {
    static const auto forced = [] {
        ForcedPicture result;
        if (const char *text = std::getenv("RECOMP_OUTPUT_AA"); text && *text) {
            result.antialias = display::parse_antialias(text);
            if (!result.antialias) std::fprintf(stderr, "RECOMP_OUTPUT_AA=%s ignored: use off or fxaa\n", text);
        }
        if (const char *text = std::getenv("RECOMP_OUTPUT_SHARPEN"); text && *text) {
            float value;
            char end;
            if (std::sscanf(text, "%f%c", &value, &end) == 1 && value >= 0 && value <= 1) result.sharpening = value;
            else std::fprintf(stderr, "RECOMP_OUTPUT_SHARPEN=%s ignored: use 0 (off) to 1\n", text);
        }
        if (const char *text = std::getenv("RECOMP_OUTPUT_COLOR"); text && *text) {
            std::array<float, 3> v;
            char end;
            if (std::sscanf(text, "%f,%f,%f%c", &v[0], &v[1], &v[2], &end) == 3 && v[0] >= 0.5f && v[0] <= 1.5f &&
                v[1] >= 0.5f && v[1] <= 1.5f && v[2] >= 0 && v[2] <= 2)
                result.color = v;
            else
                std::fprintf(stderr, "RECOMP_OUTPUT_COLOR=%s ignored: use brightness,contrast,saturation such as 1,1,1\n", text);
        }
        if (const char *text = std::getenv("RECOMP_OUTPUT_HDR"); text && *text) {
            HdrOutput hdr;
            char end;
            const bool parsed = std::sscanf(text, "%f%c", &hdr.paper_white, &end) == 1 ||
                                std::sscanf(text, "%f,%f%c", &hdr.paper_white, &hdr.highlights, &end) == 2;
            if (!std::strcmp(text, "off")) result.hdr.emplace();
            else if (!std::strcmp(text, "on")) result.hdr = HdrOutput{};
            else if (parsed && hdr.paper_white >= 80 && hdr.paper_white <= 480 && hdr.highlights >= 0 && hdr.highlights <= 1)
                result.hdr = hdr;
            else
                std::fprintf(stderr, "RECOMP_OUTPUT_HDR=%s ignored: use off, on or paper white nits (80 to 480) "
                             "with an optional highlight boost (0 to 1), such as 203 or 250,0.5\n", text);
        }
        return result;
    }();
    return forced;
}

// HDR10 first: it needs half the bandwidth of scRGB. The picture reaches the swapchain through a blit.
VkSurfaceFormatKHR hdr_format(VkPhysicalDevice gpu, VkSurfaceKHR surface) {
    auto formats = enumerate<VkSurfaceFormatKHR>([&](auto n, auto p) {
        return vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, n, p);
    }, "enumerate surface formats");
    const VkSurfaceFormatKHR preferred[] = {{VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT},
                                            {VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT},
                                            {VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT}};
    for (auto want : preferred) {
        VkFormatProperties props;
        vkGetPhysicalDeviceFormatProperties(gpu, want.format, &props);
        if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) continue;
        for (auto f : formats)
            if (f.format == want.format && f.colorSpace == want.colorSpace) return want;
    }
    return {};
}

// The picture keeps the BT.709 primaries of SDR. Its average sits near paper white.
VkHdrMetadataEXT hdr_metadata(const HdrOutput &hdr) {
    VkHdrMetadataEXT metadata{VK_STRUCTURE_TYPE_HDR_METADATA_EXT};
    metadata.displayPrimaryRed = {0.640f, 0.330f};
    metadata.displayPrimaryGreen = {0.300f, 0.600f};
    metadata.displayPrimaryBlue = {0.150f, 0.060f};
    metadata.whitePoint = {0.3127f, 0.3290f};
    metadata.maxLuminance = metadata.maxContentLightLevel = hdr.paper_white * (1 + hdr.highlights);
    metadata.maxFrameAverageLightLevel = hdr.paper_white;
    return metadata;
}

bool same(VkExtent2D a, VkExtent2D b) { return a.width == b.width && a.height == b.height; }
bool enqueued(VkResult r) {
    return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR;
}

} // namespace

Window create_window(int width, int height) {
    Window window(SDL_CreateWindow("rpxrecomp", width, height,
        SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY), SDL_DestroyWindow);
    if (!window) throw std::runtime_error(SDL_GetError());
    return window;
}

struct Display::Generation {
    struct Target {
        ImagePtr image;
        ImagePtr linear;
        VkSemaphore finished{};
        VkFence fence{};
        bool pending = false, presented = false;
    };
    Device &device;
    VkSwapchainKHR handle{};
    VkExtent2D pixels{};
    // Whether HDR was asked for, whether the swapchain codes PQ (else scRGB), and the HDR metadata it was last given.
    bool hdr_requested = false;
    std::optional<bool> pq;
    std::optional<HdrOutput> metadata;
    std::vector<Target> targets;
    uint64_t last_submit = 0, replacement_proof = 0;
    VkSemaphore abandoned{};
    bool drained_acquire = false;
    explicit Generation(Device &device) : device(device) {}
    ~Generation() {
        if (abandoned) vkDestroySemaphore(device.logical(), abandoned, nullptr);
        for (auto &target : targets) {
            if (target.fence) vkDestroyFence(device.logical(), target.fence, nullptr);
            if (target.finished) vkDestroySemaphore(device.logical(), target.finished, nullptr);
        }
        if (handle) vkDestroySwapchainKHR(device.logical(), handle, nullptr);
    }
    void drain_acquire() {
        if (abandoned && !drained_acquire) {
            // A successful acquire without a consuming submit. Keep its signal
            // owned by this generation until this wait retires on the timeline.
            last_submit = device.submit({}, abandoned);
            drained_acquire = true;
        }
    }
    bool presentations_complete(bool wait) const {
        for (auto &target : targets) {
            if (!target.pending) continue;
            VkResult r = wait ? vkWaitForFences(device.logical(), 1, &target.fence, VK_TRUE, UINT64_MAX) :
                                vkGetFenceStatus(device.logical(), target.fence);
            if (r == VK_NOT_READY) return false;
            check(r, "present fence");
        }
        return true;
    }
};

Display::Display(Device &device, Recorder &recorder, SDL_Window *window)
    : device(device), recorder(recorder), window(window) {
    if (bool(window) != bool(device.surface())) throw std::invalid_argument("window/device surface mismatch");
    if (forced_filter()) filter = *forced_filter();
    const auto &forced = forced_picture();
    if (forced.antialias) antialias = *forced.antialias;
    if (forced.sharpening) sharpening = *forced.sharpening;
    if (forced.color) {
        brightness = (*forced.color)[0];
        contrast = (*forced.color)[1];
        saturation = (*forced.color)[2];
    }
    if (forced.hdr) {
        hdr = forced.hdr->has_value();
        if (*forced.hdr) {
            paper_white = (*forced.hdr)->paper_white;
            highlights = (*forced.hdr)->highlights;
        }
    }
}

void Display::set_filter(display::Filter value) {
    if (!forced_filter()) filter = value;
}

void Display::set_antialias(display::Antialias value) {
    if (!forced_picture().antialias) antialias = value;
}

void Display::set_sharpening(float value) {
    if (!forced_picture().sharpening) sharpening = value;
}

void Display::set_brightness(float value) {
    if (!forced_picture().color) brightness = value;
}

void Display::set_contrast(float value) {
    if (!forced_picture().color) contrast = value;
}

void Display::set_saturation(float value) {
    if (!forced_picture().color) saturation = value;
}

void Display::set_hdr(bool on, float paper, float boost) {
    if (forced_picture().hdr) return;
    paper_white = paper;
    highlights = boost;
    hdr = on;
}

std::optional<HdrOutput> Display::hdr_output() const {
    if (!current || !current->pq) return {};
    return HdrOutput{*current->pq, paper_white, highlights};
}

void Display::drain() {
    if (current) retired.push_back(std::move(current));
    if (retired.empty()) return;
    for (auto &generation : retired) generation->drain_acquire();
    if (device.present_fences) {
        for (auto &generation : retired) {
            device.wait(generation->last_submit);
            generation->presentations_complete(true);
        }
    } else {
        // At shutdown or surface loss core WSI cannot prove final presentation
        // completion by reacquiring on a successor. Qualify idle per ICD.
        check(device.idle(), "drain swapchains");
    }
    retired.clear();
}

Display::~Display() {
    try { drain(); } catch (...) { device.idle(); }
}

void Display::collect() {
    if (retired.empty()) return;
    for (auto &generation : retired) generation->drain_acquire();
    auto completed = device.completed();
    std::erase_if(retired, [&](const auto &generation) {
        if (generation->last_submit > completed) return false;
        if (device.present_fences) return generation->presentations_complete(false);
        return generation->replacement_proof && generation->replacement_proof <= completed;
    });
}

void Display::replace(VkExtent2D pixels, bool wants_hdr) {
    VkSurfaceCapabilitiesKHR caps;
    VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(device.gpu(), device.surface(), &caps);
    if (r == VK_ERROR_SURFACE_LOST_KHR) { restore_surface(); return; }
    check(r, "surface capabilities");
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        throw std::runtime_error("surface does not support transfer destination");
    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent.width = std::clamp(pixels.width, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(pixels.height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (!extent.width || !extent.height) { recreate = true; return; }
    VkSurfaceFormatKHR format{};
    if (wants_hdr && device.swapchain_colorspace && !hdr_refused) format = hdr_format(device.gpu(), device.surface());
    const bool hdr_swapchain = format.format;
    if (!hdr_swapchain) format = display_format(device.gpu(), device.surface());
    if (!format.format) throw std::runtime_error("no blit-capable SDR swapchain format");
    auto next = std::make_unique<Generation>(device);
    next->pixels = pixels;
    next->hdr_requested = wants_hdr;
    if (hdr_swapchain) next->pq = format.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT;
    VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    info.surface = device.surface();
    info.minImageCount = caps.minImageCount + 1;
    if (caps.maxImageCount) info.minImageCount = std::min(info.minImageCount, caps.maxImageCount);
    info.imageFormat = format.format;
    info.imageColorSpace = format.colorSpace;
    info.imageExtent = extent;
    info.imageArrayLayers = 1;
    info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    std::array families{device.family, device.present_family};
    if (families[0] != families[1]) {
        info.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
        info.queueFamilyIndexCount = families.size();
        info.pQueueFamilyIndices = families.data();
    }
    info.preTransform = caps.currentTransform;
    info.compositeAlpha = static_cast<VkCompositeAlphaFlagBitsKHR>(1u << std::countr_zero(caps.supportedCompositeAlpha));
    info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    info.clipped = VK_TRUE;
    if (current) {
        info.oldSwapchain = current->handle;
        retired.push_back(std::move(current));
    }
    r = vkCreateSwapchainKHR(device.logical(), &info, nullptr, &next->handle);
    if (r == VK_ERROR_SURFACE_LOST_KHR) { restore_surface(); return; }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { recreate = true; return; }
    if (r != VK_SUCCESS && hdr_swapchain) {
        std::fprintf(stderr, "HDR swapchain creation returned VkResult %d, using SDR\n", r);
        hdr_refused = true;
        replace(pixels, wants_hdr);
        return;
    }
    check(r, "create swapchain");
    auto images = enumerate<VkImage>([&](auto n, auto p) {
        return vkGetSwapchainImagesKHR(device.logical(), next->handle, n, p);
    }, "get swapchain images");
    next->targets.resize(images.size());
    for (size_t i = 0; i < images.size(); ++i) {
        auto &t = next->targets[i];
        t.image = std::make_shared<Image>(device, extent, format.format, images[i]);
        // Guest scan bytes are display encoded. A blit directly to an sRGB
        // destination would encode them again. Copy the composed bytes instead.
        // An HDR swapchain gets them through the HDR conversion.
        if (hdr_swapchain) t.linear = std::make_shared<Image>(device, extent);
        else if (format.format == VK_FORMAT_B8G8R8A8_SRGB || format.format == VK_FORMAT_R8G8B8A8_SRGB)
            t.linear = std::make_shared<Image>(device, extent,
                format.format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM);
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        check(vkCreateSemaphore(device.logical(), &si, nullptr, &t.finished), "create per-image present semaphore");
        if (device.present_fences) {
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            check(vkCreateFence(device.logical(), &fi, nullptr, &t.fence), "create present fence");
        }
    }
    current = std::move(next);
    recreate = false;
}

void Display::restore_surface() {
    drain();
    device.replace_surface();
    VkBool32 supported;
    check(vkGetPhysicalDeviceSurfaceSupportKHR(device.gpu(), device.present_family, device.surface(), &supported),
          "replacement surface support");
    if (!supported) throw std::runtime_error("present queue cannot present to replacement surface");
    recreate = true;
}

Display::Producer::Producer(Display &display, Recorder &recorder, Process &process)
    : display(display), recorder(recorder), instance(process.instance) {
    std::lock_guard guard(display.scan_lock);
    display.closed_producers.erase(instance);
    display.fronts.try_emplace(instance);
    for (auto &scan : scans) scan.recent.reserve(3);
}

Display::Producer::~Producer() {
    std::lock_guard guard(display.scan_lock);
    display.closed_producers.insert(instance);
    display.prune_fronts();
}

void Display::prune_fronts() {
    uint64_t shown = selection.shown();
    for (auto it = closed_producers.begin(); it != closed_producers.end(); ) {
        if (*it != shown) {
            fronts.erase(*it);
            it = closed_producers.erase(it);
        } else {
            ++it;
        }
    }
}

Display::Producer::Snapshot Display::Producer::capture(Scan &scan, const ImagePtr &from, VkExtent2D size, ImagePtr target) {
    const auto format = size.width ? VK_FORMAT_R8G8B8A8_UNORM : from->format;
    if (!size.width) size = from->extent;
    auto matches = [&](const ImagePtr &image) {
        return image && same(image->extent, size) && image->format == format;
    };
    if (!matches(target)) {
        target.reset();
        std::erase_if(scan.pool, [&](const ImagePtr &p) { return !matches(p) && p.use_count() == 1; });
        for (const auto &p : scan.pool) {
            if (p.use_count() == 1 && matches(p)) { target = p; break; }
        }
        if (!target) {
            target = std::make_shared<Image>(display.device, size, format);
            scan.pool.push_back(target);
        }
    }
    if (matches(from)) recorder.copy(from, target);
    else {
        const auto [width, height] = size;
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        const auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        recorder.queue_image_access(from, range, src, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        recorder.image_access(target, range, dst, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        if (from->format == VK_FORMAT_R8G8B8A8_UNORM || from->format == VK_FORMAT_R8G8B8A8_SRGB) {
            VkImageCopy copy{layer, {}, layer, {}, {width,height,1}};
            vkCmdCopyImage(recorder.commands(), from->handle, src, target->handle, dst, 1, &copy);
        } else {
            VkImageBlit copy{layer, {{},{int(width),int(height),1}}, layer, {{},{int(width),int(height),1}}};
            vkCmdBlitImage(recorder.commands(), from->handle, src, target->handle, dst, 1, &copy, VK_FILTER_NEAREST);
        }
    }
    recorder.scan_source(target);
    return {std::move(target), recorder.submission_receipt()};
}

void Display::Producer::prepare_scans() {
    // Double or triple buffered scan targets are usually written just before an EOP. Include
    // the copy in that submission, but only a matching scan request may publish it.
    for (auto &scan : scans) {
        for (auto &source : scan.recent) {
            auto image = source.image.lock();
            if (!image || image->scaled || image->writes[0] == source.writes) continue;
            source.prepared = capture(scan, image, source.extent, source.prepared.image);
            source.writes = image->writes[0];
        }
    }
}

void Display::Producer::copy_scan(display::Output output, const ImagePtr &from, VkExtent2D native, VkExtent2D extent) {
    if (!from || (output != display::kTv && output != display::kDrc) ||
        extent.width > from->extent.width || extent.height > from->extent.height)
        throw std::invalid_argument("invalid scan source or output");
    auto &scan = scans[output];
    if (!native.width) native = from->extent;
    if (extent.width && !from->scaled) {
        auto it = std::ranges::find_if(scan.recent, [&](auto &s) { return s.image.lock() == from; });
        if (it == scan.recent.end()) {
            if (scan.recent.size() == 3) scan.recent.erase(scan.recent.begin());
            scan.recent.push_back({from, extent, from->writes[0], {}});
        } else {
            auto prepared = std::move(it->prepared);
            const bool match = it->writes == from->writes[0] && same(it->extent, extent);
            it->extent = extent;
            it->writes = from->writes[0];
            if (match && prepared.receipt && *prepared.receipt) {
                scan.pending = std::move(prepared);
                scan.native = native;
                return;
            }
        }
    }
    scan.pending = capture(scan, from, extent, scan.pending.image);
    scan.native = native;
}

Display::Frame Display::Producer::flip() {
    uint64_t ready = recorder.finish(false);
    std::lock_guard guard(display.scan_lock);
    auto &frame = display.fronts.at(instance);
    bool copied = false;
    for (size_t i = 0; i < scans.size(); ++i) {
        auto &scan = scans[i];
        if (scan.pending.receipt && *scan.pending.receipt) {
            frame.images[i] = std::move(scan.pending.image);
            frame.native[i] = scan.native;
            copied = true;
        }
        scan.pending = {};
    }
    frame.ready = ready;
    display.selection.flipped(instance, copied);
    display.prune_fronts();
    return frame;
}

void Display::set_owner(Process *process) {
    std::lock_guard guard(scan_lock);
    selection.set_owner(process ? process->instance : 0);
    prune_fronts();
}

Display::Frame Display::snapshot() const {
    std::lock_guard guard(scan_lock);
    auto it = fronts.find(selection.shown());
    return it == fronts.end() ? Frame{} : it->second;
}

Display::Frame Display::front(Process *process) const {
    std::lock_guard guard(scan_lock);
    auto it = fronts.find(process ? process->instance : 0);
    return it == fronts.end() ? Frame{} : it->second;
}

void Display::reset_front(Process *process) {
    std::lock_guard guard(scan_lock);
    auto it = fronts.find(process ? process->instance : 0);
    if (it != fronts.end()) it->second = {};
}

bool Display::save_frame(Process *process, display::Output output, unsigned set, uint32_t max_width, uint32_t max_height) {
    auto frame = front(process);
    auto image = frame.images.at(output);
    if (!image || !max_width || !max_height) return false;
    auto extent = frame.native[output];
    if (extent.width > max_width || extent.height > max_height) {
        const double scale = std::min(double(max_width)/extent.width,double(max_height)/extent.height);
        extent = {uint32_t(std::max(1l,std::lround(extent.width*scale))),
                  uint32_t(std::max(1l,std::lround(extent.height*scale)))};
    }
    if (!same(extent, image->extent)) {
        auto scaled = std::make_shared<Image>(device,extent);
        Recorder copy(device);
        copy.blit(image,scaled,{{},extent});
        copy.submit();
        image = std::move(scaled);
    }
    std::lock_guard guard(scan_lock);
    saved.at(set).at(output) = std::move(image);
    return true;
}

void Display::reset_saved_frame(display::Output output, unsigned set) {
    std::lock_guard guard(scan_lock);
    saved.at(set).at(output).reset();
}

ImagePtr Display::saved_frame(display::Output output, unsigned set) const {
    std::lock_guard guard(scan_lock);
    return saved.at(set).at(output);
}

Display::Composition Display::composition(unsigned screens) const {
    // Fronts were submitted to this graphics queue before publication. Taking
    // references under the lock keeps the producer from reusing them as backs.
    auto frame = snapshot();
    const ImagePtr tv = screens & (1u << display::kTv) ? frame.images[display::kTv] : ImagePtr{};
    const ImagePtr drc = screens & (1u << display::kDrc) ? frame.images[display::kDrc] : ImagePtr{};
    const bool show_drc = screens == 1u << display::kDrc || gamepad;
    const bool both = tv && drc && show_drc;
    auto supersampled = [&](display::Output output) {
        const auto &image = frame.images[output];
        return image && image->extent.width > frame.native[output].width;
    };
    return {tv, show_drc ? drc : ImagePtr{}, both ? arrangement.load() : display::Arrangement::Auto,
            both && swap_screens, filter.load(), tv || drc, both ? gamepad_scale.load() : 1.0,
            {antialias, sharpening, brightness, contrast, saturation},
            {supersampled(display::kTv), supersampled(display::kDrc)}};
}

VkImage Display::ui_frame(unsigned screens, VkExtent2D extent) {
    auto source = composition(screens);
    if (!source.live || !extent.width || !extent.height) return {};
    auto &ring = ui_rings[screens & 3];
    const auto &current = ring.images[ring.current];
    if (current && same(current->extent, extent) && ring.source == source) return current->handle;

    const size_t next = (ring.current + 1) % ring.images.size();
    auto &target = ring.images[next];
    if (!target || !same(target->extent, extent)) {
        // The next submission retires after Qt's earlier reads on this queue.
        if (target) recorder.retain(target);
        target = std::make_shared<Image>(device, extent);
    }
    auto layout = compose(target, 1, source);
    recorder.sampled(target, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
    recorder.submit();
    ui_layouts[screens & 3] = layout;
    ring.source = std::move(source);
    ring.current = next;
    return target->handle;
}

std::vector<uint8_t> Display::ui_pixels(unsigned screens, VkExtent2D extent) {
    if (!ui_frame(screens, extent)) return {};
    const auto &ring = ui_rings[screens & 3];
    return recorder.readback(ring.images[ring.current], ReadbackReason::UiPixels);
}

display::ScreenLayout Display::compose(const ImagePtr &to, float density, const Composition &source) {
    auto size = [](const ImagePtr &im) {
        return im ? SDL_Point{int(im->extent.width), int(im->extent.height)} : SDL_Point{};
    };
    auto layout = display::screen_layout(size(source.tv), size(source.drc), to->extent.width, to->extent.height, density,
                                         source.arrangement, source.swapped, source.scale);
    recorder.clear(to, {0, 0, 0, 1});
    auto draw = [&](display::Output output, const ImagePtr &im, SDL_Rect r) {
        if (im) output_filter.draw(recorder, im, to, {{r.x, r.y}, {uint32_t(r.w), uint32_t(r.h)}},
                                   source.filter, source.picture, source.supersampled[output]);
    };
    draw(display::kTv, source.tv, layout.tv);
    draw(display::kDrc, source.drc, layout.drc);
    return layout;
}

bool Display::present() {
    if (!window) throw std::logic_error("present on a surface-free display");
    collect();
    int width, height;
    if (!SDL_GetWindowSizeInPixels(window, &width, &height)) throw std::runtime_error(SDL_GetError());
    if (width <= 0 || height <= 0 || (SDL_GetWindowFlags(window) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN))) {
        recreate = true;
        return false;
    }
    VkExtent2D pixels{uint32_t(width), uint32_t(height)};
    const bool wants_hdr = hdr;
    if (recreate || !current || !same(current->pixels, pixels) || current->hdr_requested != wants_hdr) {
        try { replace(pixels, wants_hdr); }
        catch (const Error &e) {
            if (e.result != VK_ERROR_SURFACE_LOST_KHR) throw;
            restore_surface();
        }
    }
    if (recreate || !current) return false;
    auto acquired = recorder.acquire_semaphore();
    uint32_t index;
    const auto acquire_start = frame_timeline::enabled ? SDL_GetTicksNS() : 0;
    VkResult r = vkAcquireNextImageKHR(device.logical(), current->handle, 100'000'000, acquired, {}, &index);
    if (frame_timeline::enabled) frame_timeline::present_ns.fetch_add(SDL_GetTicksNS() - acquire_start, std::memory_order_relaxed);
    if (r == VK_TIMEOUT || r == VK_NOT_READY) return false;
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { recreate = true; return false; }
    if (r == VK_ERROR_SURFACE_LOST_KHR) { restore_surface(); return false; }
    if (r == VK_SUBOPTIMAL_KHR) recreate = true;
    else check(r, "acquire swapchain image");
    auto &t = current->targets[index];
    constexpr auto wait_stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    try {
        recorder.acquired_image(t.image, wait_stage);
        if (t.pending) {
            check(vkWaitForFences(device.logical(), 1, &t.fence, VK_TRUE, UINT64_MAX), "wait for previous present");
            check(vkResetFences(device.logical(), 1, &t.fence), "reset present fence");
            t.pending = false;
        }
        layout = compose(t.linear ? t.linear : t.image, SDL_GetWindowPixelDensity(window), composition(3));
        const auto output = hdr_output();
        if (output) output_filter.encode_hdr(recorder, t.linear, t.image, *output);
        else if (t.linear) recorder.copy(t.linear, t.image);
        recorder.to_present(t.image);
        current->last_submit = recorder.submit(acquired, t.finished, 0, wait_stage);
    } catch (...) {
        recreate = true;
        current->abandoned = recorder.abandon_acquire();
        current->drain_acquire();
        throw;
    }
    if (!device.present_fences && t.presented) {
        // This submit consumes the reacquire. Its timeline value proves the
        // completion of a present on the replacement, even across repeated resizes.
        for (auto &old : retired)
            if (!old->replacement_proof) old->replacement_proof = current->last_submit;
    }
    if (auto output = hdr_output(); output && device.set_hdr_metadata && current->metadata != output) {
        const auto metadata = hdr_metadata(*output);
        device.set_hdr_metadata(device.logical(), 1, &current->handle, &metadata);
        current->metadata = output;
    }
    VkSwapchainPresentFenceInfoKHR fence{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR};
    fence.swapchainCount = 1;
    fence.pFences = &t.fence;
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    if (t.fence) pi.pNext = &fence;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &t.finished;
    pi.swapchainCount = 1;
    pi.pSwapchains = &current->handle;
    pi.pImageIndices = &index;
    const auto present_start = frame_timeline::enabled ? SDL_GetTicksNS() : 0;
    r = device.present(pi);
    if (frame_timeline::enabled) frame_timeline::present_ns.fetch_add(SDL_GetTicksNS() - present_start, std::memory_order_relaxed);
    t.pending = t.fence && enqueued(r);
    if (r == VK_ERROR_SURFACE_LOST_KHR) { restore_surface(); return false; }
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { recreate = true; return false; }
    if (r == VK_SUBOPTIMAL_KHR) recreate = true;
    else if (r != VK_SUCCESS) {
        // An allocation failure leaves the acquired image and signal with this generation.
        recreate = true;
        check(r, "present swapchain image");
    }
    t.presented = true;
    return true;
}

} // namespace gx2::vk
