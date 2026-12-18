#include "gx2_vk_recorder.h"
#include "ppc.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>

using namespace gx2::vk;

__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { std::abort(); }

static void check_upload(Device &device, bool enable, bool owned) {
    setenv("RECOMP_LATTE_UMA_HOST_MEMORY", enable ? "1" : "0", 1);
    const bool supported = device.hardware.has_external_memory_host &&
        device.hardware.min_imported_host_pointer_alignment && device.get_memory_host_pointer_properties;
    assert(uma_host_memory_enabled(device) == (enable && supported));
    Recorder recorder(device);
    auto image = std::make_shared<Image>(device, VkExtent2D{32, 32});
    constexpr size_t size = 32 * 32 * 4;
    const auto alignment = std::max<size_t>(4096, device.hardware.min_imported_host_pointer_alignment);
    bool freed = false;
    std::shared_ptr<void> owner(std::aligned_alloc(alignment, alignment), [&](void *ptr) {
        std::free(ptr);
        freed = true;
    });
    assert(owner);
    std::span pixels(static_cast<uint8_t *>(owner.get()), size);
    for (size_t i = 0; i < size; ++i) pixels[i] = uint8_t(i * 37 + i / 128);
    const std::vector<uint8_t> expected(pixels.begin(), pixels.end());
    const auto bytes = std::as_bytes(pixels);
    constexpr auto usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    assert(!recorder.try_import_host_bytes(bytes, usage, {}));
    auto probe = recorder.try_import_host_bytes(bytes, usage, owner);
    assert(bool(probe) == (enable && supported));
    if (probe) {
        auto sub = recorder.try_import_host_bytes(bytes.subspan(16), usage, owner);
        assert(sub && sub->buffer == probe->buffer && sub->offset == 16);
        recorder.finish(true);
    }

    recorder.upload_plane(image, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, pixels, owned ? owner : nullptr);
    owner.reset();
    assert(freed == !(enable && supported && owned));
    recorder.finish(true);
    assert(freed);
    assert(recorder.readback(image) == expected);
}

static void check_bulk_wc_upload(Device &device) {
    setenv("RECOMP_LATTE_UMA_HOST_MEMORY", "0", 1);
    Recorder recorder(device);
    // Bulk upload (>= 64 KiB) via upload_plane and RGBA8 upload must bypass the RAM WC bounce buffer.
    auto bulk_img = std::make_shared<Image>(device, VkExtent2D{256, 128});
    std::vector<uint8_t> bulk_pixels(256 * 128 * 4);
    for (size_t i = 0; i < bulk_pixels.size(); ++i) bulk_pixels[i] = uint8_t((i * 131 + (i >> 8)) & 0xff);
    recorder.take_activity();
    recorder.upload_plane(bulk_img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, bulk_pixels);
    recorder.finish(true);
    auto act = recorder.take_activity();
    assert(act.upload_bytes >= bulk_pixels.size());
    assert(act.wc_bounce_bytes == 0);
    assert(recorder.readback(bulk_img) == bulk_pixels);

    // Direct Recorder::upload (RGBA8) >= 64 KiB and multi-chunk (> 1 MiB) reuse across submissions.
    auto large_img = std::make_shared<Image>(device, VkExtent2D{512, 512});
    std::vector<uint8_t> large_pixels(512 * 512 * 4);
    for (size_t i = 0; i < large_pixels.size(); ++i) large_pixels[i] = uint8_t((i * 17 + (i >> 10)) & 0xff);
    recorder.take_activity();
    recorder.upload(large_img, large_pixels, 512);
    recorder.finish(true);
    act = recorder.take_activity();
    assert(act.upload_bytes >= large_pixels.size());
    assert(act.wc_bounce_bytes == 0);
    assert(recorder.readback(large_img) == large_pixels);

    // Second submission reuses the completed bulk chunk cleanly with fresh data.
    for (auto &b : bulk_pixels) b ^= 0x5au;
    recorder.take_activity();
    recorder.upload_plane(bulk_img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, bulk_pixels);
    recorder.finish(true);
    act = recorder.take_activity();
    assert(act.upload_bytes >= bulk_pixels.size());
    assert(act.wc_bounce_bytes == 0);
    assert(recorder.readback(bulk_img) == bulk_pixels);

    // Small uploads (< 64 KiB) keep exact bytes and still use the batched path on discrete WC GPUs.
    auto small_img = std::make_shared<Image>(device, VkExtent2D{32, 32});
    std::vector<uint8_t> small_pixels(32 * 32 * 4);
    for (size_t i = 0; i < small_pixels.size(); ++i) small_pixels[i] = uint8_t((i * 29 + 7) & 0xff);
    recorder.take_activity();
    recorder.upload_plane(small_img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, small_pixels);
    recorder.finish(true);
    act = recorder.take_activity();
    assert(act.upload_bytes >= small_pixels.size());
    const uint64_t small_bounce = act.wc_bounce_bytes;
    assert(recorder.readback(small_img) == small_pixels);

    // Mixed bulk + small in the same submission: small upload bounces identically, bulk adds 0 bounce bytes.
    recorder.take_activity();
    recorder.upload_plane(bulk_img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, bulk_pixels);
    recorder.upload_plane(small_img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, small_pixels);
    recorder.finish(true);
    act = recorder.take_activity();
    assert(act.upload_bytes >= bulk_pixels.size() + small_pixels.size());
    assert(act.wc_bounce_bytes == small_bounce);
    assert(recorder.readback(bulk_img) == bulk_pixels);
    assert(recorder.readback(small_img) == small_pixels);

    // Discarding an in-progress recording after a bulk upload resets bulk chunks cleanly for the next submission.
    recorder.upload_plane(bulk_img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, bulk_pixels);
    (void)recorder.abandon_acquire();
    for (auto &b : bulk_pixels) b ^= 0xa5u;
    recorder.take_activity();
    recorder.upload_plane(bulk_img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, bulk_pixels);
    recorder.finish(true);
    act = recorder.take_activity();
    assert(act.upload_bytes >= bulk_pixels.size());
    assert(act.wc_bounce_bytes == 0);
    assert(recorder.readback(bulk_img) == bulk_pixels);
}

int main() {
    Diagnostics diagnostics;
    {
        Device device(nullptr, {}, diagnostics);
        unsetenv("RECOMP_LATTE_UMA_HOST_MEMORY");
        assert(uma_host_memory_enabled(device) ==
               (device.hardware.has_external_memory_host && device.hardware.min_imported_host_pointer_alignment &&
                device.get_memory_host_pointer_properties &&
                device.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU));
        check_upload(device, false, true);
        check_upload(device, true, false);
        check_upload(device, true, true);
        check_bulk_wc_upload(device);
        std::puts(uma_host_memory_enabled(device) ? "UMA import and staging passed" :
                                                   "Staging passed, host import unavailable");
    }
    assert(diagnostics.clean());
}
