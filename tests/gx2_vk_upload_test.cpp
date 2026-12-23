#include "gx2_vk_recorder.h"
#include "ppc.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>

using namespace gx2::vk;

__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { std::abort(); }

static void check_bulk_wc_upload(Device &device) {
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
        check_bulk_wc_upload(device);
        std::puts("upload staging passed");
    }
    assert(diagnostics.clean());
}
