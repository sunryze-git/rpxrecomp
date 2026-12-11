// The interface between the host program and libcafe_ui.so, which owns the window and the main
// thread's event loop. The host provides the Vulkan device and the composed guest frame; the
// library draws the application around it and routes input.
#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>

extern "C" {

enum CafeUiScreens { CAFE_UI_SCREEN_TV = 1, CAFE_UI_SCREEN_GAMEPAD = 2 };

struct CafeUiFrame {
    VkImage image;
    uint32_t width, height; // in SHADER_READ_ONLY_OPTIMAL layout, owned by the host
};

struct CafeUiTitle {
    uint64_t id;
    const char *meta; // directory holding meta.xml and iconTex.tga, or empty
};

struct CafeUiHost {
    void *user;
    VkInstance instance;
    VkPhysicalDevice gpu;
    VkDevice device;
    uint32_t queue_family;
    const char *title;
    // The titles to offer while none runs. With none, the window shows only the running guest.
    const CafeUiTitle *titles;
    uint32_t title_count;
    // Starts the system on a title. Returns at once; frames follow.
    void (*launch)(void *user, uint64_t id);
    // Applies a preference. Keys: "volume" 0 to 1, "gamepad" 0 hidden, 1 in the window with the TV and 2
    // in a window of its own (a view of the GamePad alone shows it whatever this says), "arrangement"
    // 0 automatic, 1 side by side, 2 stacked (only for the GamePad in the window).
    void (*setting)(void *user, const char *key, double value);
    // Ends the running title: the host restarts itself at the library.
    void (*stop)(void *user);
    // The library holds the queue from the start of each of its frames to the end. The host's
    // submissions on the graphics queue wait meanwhile.
    void (*lock_queue)(void *user);
    void (*unlock_queue)(void *user);
    // Main thread, before the library draws a frame. Composes the shown scan buffers into an image
    // of this size. False while no guest frame exists. screens says what the view shows: the TV and
    // the GamePad together (CAFE_UI_SCREEN_TV | CAFE_UI_SCREEN_GAMEPAD, which leaves the GamePad out
    // while it is hidden or in a window of its own) or the GamePad alone.
    bool (*frame)(void *user, uint32_t screens, uint32_t width, uint32_t height, CafeUiFrame *out);
    // Qt::Key values and window coordinates relative to the guest picture. Only while the guest
    // has the window.
    void (*key)(void *user, int qt_key, bool down);
    // The same screens as the last frame of this view.
    void (*pointer)(void *user, uint32_t screens, float x, float y, float width, float height, bool pressed);
};

// Instance extensions the library needs on the host's VkInstance.
const char *const *cafe_ui_instance_extensions(uint32_t *count);
// Opens the window and runs until it closes or cafe_ui_quit is called. Main thread.
int cafe_ui_run(const CafeUiHost *host);
// Any thread. Makes cafe_ui_run return.
void cafe_ui_quit();
// Any thread. A guest frame is ready to show.
void cafe_ui_frame_ready();

// Where controller input goes, as cafe_ui_input_target reports it.
enum CafeUiInput { CAFE_UI_INPUT_NONE, CAFE_UI_INPUT_MENU, CAFE_UI_INPUT_GUEST };
// Any thread. The guest when it has the keyboard focus, else the menu while the window is active,
// else nobody. The host sends the controller's buttons to the guest itself.
int cafe_ui_input_target();
// Any thread. A controller key for the menu as a Qt::Key value, delivered like a keyboard key.
void cafe_ui_key(int qt_key, bool down, bool repeat);
}
