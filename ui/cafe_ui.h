// The interface between the host program and libcafe_ui.so, which owns the window and the main
// thread's event loop. The host provides the Vulkan device and the composed guest frame; the
// library draws the application around it and routes input.
#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>

extern "C" {

struct CafeUiFrame {
    VkImage image;
    uint32_t width, height; // in SHADER_READ_ONLY_OPTIMAL layout, owned by the host
};

struct CafeUiHost {
    void *user;
    VkInstance instance;
    VkPhysicalDevice gpu;
    VkDevice device;
    uint32_t queue_family;
    const char *title;
    // The library holds the queue from the start of each of its frames to the end. The host's
    // submissions on the graphics queue wait meanwhile.
    void (*lock_queue)(void *user);
    void (*unlock_queue)(void *user);
    // Main thread, before the library draws a frame. Composes the shown scan buffers into an image
    // of this size. False while no guest frame exists.
    bool (*frame)(void *user, uint32_t width, uint32_t height, CafeUiFrame *out);
    // Qt::Key values and window coordinates relative to the guest picture. Only while the guest
    // has the window.
    void (*key)(void *user, int qt_key, bool down);
    void (*pointer)(void *user, float x, float y, float width, float height, bool pressed);
};

// Instance extensions the library needs on the host's VkInstance.
const char *const *cafe_ui_instance_extensions(uint32_t *count);
// Opens the window and runs until it closes or cafe_ui_quit is called. Main thread.
int cafe_ui_run(const CafeUiHost *host);
// Any thread. Makes cafe_ui_run return.
void cafe_ui_quit();
// Any thread. A guest frame is ready to show.
void cafe_ui_frame_ready();
}
