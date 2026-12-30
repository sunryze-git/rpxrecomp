#include "gx2_vk_display.h"
#include "runtime.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace gx2::vk {
namespace {

const std::optional<display::Filter> &forced_filter() {
    static const auto filter = []() -> std::optional<display::Filter> {
        const char *text = std::getenv("RECOMP_OUTPUT_FILTER");
        if (!text || !*text) return {};
        auto parsed = display::parse_filter(text);
        if (!parsed)
            std::fprintf(stderr,
                         "RECOMP_OUTPUT_FILTER=%s ignored: use nearest, bilinear, sharp-bilinear, bicubic or fsr\n",
                         text);
        return parsed;
    }();
    return filter;
}

struct ForcedPicture {
    std::optional<display::Antialias> antialias;
    std::optional<float> sharpening;
    std::optional<std::array<float, 3>> color;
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
                std::fprintf(
                    stderr, "RECOMP_OUTPUT_COLOR=%s ignored: use brightness,contrast,saturation such as 1,1,1\n", text);
        }
        return result;
    }();
    return forced;
}

bool same(VkExtent2D a, VkExtent2D b) { return a.width == b.width && a.height == b.height; }

} // namespace

Display::Display(Device &device, Recorder &recorder) : device(device), recorder(recorder) {
    if (forced_filter()) filter = *forced_filter();
    const auto &forced = forced_picture();
    if (forced.antialias) antialias = *forced.antialias;
    if (forced.sharpening) sharpening = *forced.sharpening;
    if (forced.color) {
        brightness = (*forced.color)[0];
        contrast = (*forced.color)[1];
        saturation = (*forced.color)[2];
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
    for (auto it = closed_producers.begin(); it != closed_producers.end();) {
        if (*it != shown) {
            fronts.erase(*it);
            it = closed_producers.erase(it);
        } else {
            ++it;
        }
    }
}

Display::Producer::Snapshot Display::Producer::capture(Scan &scan, const ImagePtr &from, VkExtent2D size,
                                                       ImagePtr target) {
    const auto format = size.width ? VK_FORMAT_R8G8B8A8_UNORM : from->format;
    if (!size.width) size = from->extent;
    auto matches = [&](const ImagePtr &image) { return image && same(image->extent, size) && image->format == format; };
    if (!matches(target)) {
        target.reset();
        std::erase_if(scan.pool, [&](const ImagePtr &p) { return !matches(p) && p.use_count() == 1; });
        for (const auto &p : scan.pool) {
            if (p.use_count() == 1 && matches(p)) {
                target = p;
                break;
            }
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
        recorder.queue_image_access(from, range, src, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                                    VK_ACCESS_2_TRANSFER_READ_BIT);
        recorder.image_access(target, range, dst, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        if (from->format == VK_FORMAT_R8G8B8A8_UNORM || from->format == VK_FORMAT_R8G8B8A8_SRGB) {
            VkImageCopy copy{layer, {}, layer, {}, {width, height, 1}};
            vkCmdCopyImage(recorder.commands(), from->handle, src, target->handle, dst, 1, &copy);
        } else {
            VkImageBlit copy{layer, {{}, {int(width), int(height), 1}}, layer, {{}, {int(width), int(height), 1}}};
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
    if (!from || (output != display::kTv && output != display::kDrc) || extent.width > from->extent.width ||
        extent.height > from->extent.height)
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
    if (!process) {
        selection = {};
        fronts.clear();
        closed_producers.clear();
        return;
    }
    selection.set_owner(process->instance);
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
    return {tv,
            show_drc ? drc : ImagePtr{},
            both ? arrangement.load() : display::Arrangement::Auto,
            both && swap_screens,
            filter.load(),
            tv || drc,
            both ? gamepad_scale.load() : 1.0,
            {antialias, sharpening, brightness, contrast, saturation},
            {supersampled(display::kTv), supersampled(display::kDrc)}};
}

VkImage Display::ui_frame(unsigned screens, VkExtent2D extent) {
    auto source = composition(screens);
    auto &ring = ui_rings[screens & 3];
    if (!source.live || !extent.width || !extent.height) {
        ring.source = {};
        return {};
    }
    const auto &current = ring.images[ring.current];
    if (current && same(current->extent, extent) && ring.source == source) return current->handle;

    const size_t next = (ring.current + 1) % ring.images.size();
    auto &target = ring.images[next];
    if (!target || !same(target->extent, extent)) {
        // The next submission retires after Qt's earlier reads on this queue.
        if (target) recorder.retain(target);
        target = std::make_shared<Image>(device, extent);
    }
    auto layout = compose(target, source);
    recorder.sampled(target, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
    recorder.submit();
    ui_layouts[screens & 3] = layout;
    ring.source = std::move(source);
    ring.current = next;
    return target->handle;
}

display::ScreenLayout Display::compose(const ImagePtr &to, const Composition &source) {
    auto size = [](const ImagePtr &im) {
        return im ? SDL_Point{int(im->extent.width), int(im->extent.height)} : SDL_Point{};
    };
    auto layout = display::screen_layout(size(source.tv), size(source.drc), to->extent.width, to->extent.height,
                                         source.arrangement, source.swapped, source.scale);
    recorder.clear(to, {0, 0, 0, 1});
    auto draw = [&](display::Output output, const ImagePtr &im, SDL_Rect r) {
        if (im)
            output_filter.draw(recorder, im, to, {{r.x, r.y}, {uint32_t(r.w), uint32_t(r.h)}}, source.filter,
                               source.picture, source.supersampled[output]);
    };
    draw(display::kTv, source.tv, layout.tv);
    draw(display::kDrc, source.drc, layout.drc);
    return layout;
}

} // namespace gx2::vk
