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
        std::puts(uma_host_memory_enabled(device) ? "UMA import and staging passed" :
                                                   "Staging passed, host import unavailable");
    }
    assert(diagnostics.clean());
}
