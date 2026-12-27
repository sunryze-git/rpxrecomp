// Qt owns the window and main event loop. The runtime supplies the Vulkan device and guest frame.
#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>
#include "../runtime/performance.h"

extern "C" {

enum CafeUiScreens { CAFE_UI_SCREEN_TV = 1, CAFE_UI_SCREEN_GAMEPAD = 2 };

struct CafeUiFrame {
    VkImage image;
    uint32_t width, height; // in SHADER_READ_ONLY_OPTIMAL layout, owned by the host
};

struct CafeUiTitle {
    uint64_t id;
    const char *meta; // directory holding meta.xml and iconTex.tga, or empty
    const char *name; // standalone RPX name, or empty
};

enum CafeUiBundleKind { CAFE_UI_BUNDLE_TITLE, CAFE_UI_BUNDLE_ROOT, CAFE_UI_BUNDLE_IOSU };

struct CafeUiBundle {
    CafeUiBundleKind kind;
    uint64_t id; // the title, 0 for one without a title ID or that cannot be used
    const char *path;
    const char *problem; // why it cannot be used, or empty
};

// How the window answers cafe_ui_compile_title: it compiled the title, that was canceled or failed, or it
// cannot compile that title.
enum CafeUiCompiled { CAFE_UI_COMPILED, CAFE_UI_NOT_COMPILED, CAFE_UI_NOT_OFFERED };

// The mouse over a view of the guest, for mods.
enum CafeUiMouseKind {
    CAFE_UI_MOUSE_BUTTON,   // button 1 left, 2 right, 3 middle, 4 back, 5 forward
    CAFE_UI_MOUSE_MOVE,     // captured: x and y are how far it moved
    CAFE_UI_MOUSE_POSITION, // not captured: x and y within a view of width by height
    CAFE_UI_MOUSE_WHEEL,    // x and y in notches
    CAFE_UI_MOUSE_CAPTURED, // down says whether it is
};
struct CafeUiMouse {
    uint32_t kind, screens, button;
    bool down;
    float x, y, width, height;
};

// A connected controller, or another device that reports a joystick.
constexpr int CAFE_UI_OUTPUTS = 17, CAFE_UI_SOURCES = 28;
struct CafeUiController {
    uint32_t id;
    // model names its settings, and guid its layout.
    const char *name, *model, *guid;
    bool ready; // its layout is known; without one it does nothing and only the fields above are set
    bool rumble, charging;
    int battery; // percent, -1 if unknown
    // The controller's own buttons (kSources in pad_profile.h): one bit each while held, and their names, null for one
    // that it lacks or that cannot be bound.
    uint32_t held;
    const char *sources[CAFE_UI_SOURCES];
    // For each of the GamePad's buttons (kOutputs in pad_profile.h), the controller's button that presses it by default,
    // or -1, and one bit while it is pressed in games.
    int defaults[CAFE_UI_OUTPUTS];
    uint32_t pressed;
    float left_x, left_y, right_x, right_y, left_trigger, right_trigger; // as read, up and right positive
};

enum CafeUiSetupAction { CAFE_UI_SETUP_BEGIN, CAFE_UI_SETUP_POLL, CAFE_UI_SETUP_SKIP, CAFE_UI_SETUP_BACK, CAFE_UI_SETUP_END };
struct CafeUiSetup {
    uint32_t step, count;
    const char *input; // SDL's name for what to press now
    const char *mapping; // the finished layout once step is count, empty if everything was skipped
};

struct CafeUiHost {
    void (*performance)(bool show, CafeUiPerformance *out);
    void *user;
    VkInstance instance;
    VkPhysicalDevice gpu;
    VkDevice device;
    uint32_t queue_family;
    // The title whose frames the window shows, 0 before the first. Any thread.
    uint64_t (*title_id)(void *user);
    // The titles to offer while none runs. With none, the window shows only the running guest.
    const CafeUiTitle *titles;
    uint32_t title_count;
    // Reads the bundles on disk again and returns the whole list of titles, which stays valid until the
    // next call. Null when booting directly.
    void (*rescan)(void *user, const CafeUiTitle **titles, uint32_t *count);
    // What a title's and IOSU's build ID must be for this host to load them: the hash of the sha256sum lines
    // of recomp_abi.h and ppc.h, and of iosu_abi.h and arm.h (recomp.mk, iosu.mk). Empty when it takes any.
    const char *build_id, *iosu_build_id;
    // The commit or tag Cafe was built from.
    const char *version;
    // Why titles cannot be isolated on this system, or empty (isolation.h).
    const char *isolation_problem;
    // The bundles found by the last rescan, with root and IOSU where they exist. Valid until the next call.
    // Null when booting directly. Main thread.
    void (*bundles)(void *user, const CafeUiBundle **list, uint32_t *count);
    // Starts the system on a title. Null when booting directly, where the window runs this bundle in a process of
    // its own at once, or the whole system if it is empty, and closes with it.
    void (*launch)(void *user, uint64_t id);
    const char *bundle;
    // Applies a preference. Keys:
    //   "volume", "volume.tv", "volume.gamepad": 0 to 1, the whole output and each device's mix.
    //   "audio.latency": 0 low, 1 normal, 2 high, how much audio waits in the output queue. RECOMP_AUDIO_LATENCY
    //     overrides it.
    //   "audio.resampler": 0 console (four-tap bank 0), 1 linear, 2 cubic, for untyped voices. RECOMP_AUDIO_RESAMPLER overrides it.
    //   "audio.routing": 0 the TV and the GamePad together, 1 the TV alone, 2 the GamePad alone.
    //     RECOMP_AUDIO_DEVICE overrides it.
    //   "paused": 1 pauses the guest threads, clock and audio, 0 resumes them.
    //   "gamepad": 0 hidden, 1 in the window with the TV and 2 in a window of its own (a view of the
    //     GamePad alone shows it whatever this says).
    //   "arrangement": 0 automatic, 1 side by side, 2 stacked (only for the GamePad in the window).
    //   "swapScreens": 1 puts the GamePad first, left or top. "gamepadSize": 0.1 to 1 against the TV.
    //   "scaling": the filter that scales the pictures to the window: 0 nearest, 1 bilinear, 2 sharp
    //     bilinear, 3 bicubic, 4 AMD FSR 1 (bilinear when shrinking). RECOMP_OUTPUT_FILTER overrides it.
    //   "antialiasing": 0 off, 1 FXAA. "sharpening": 0 off, up to 1, AMD CAS after scaling.
    //   "brightness" and "contrast" 0.5 to 1.5, "saturation" 0 to 2: 1 leaves each picture as it is.
    //     RECOMP_OUTPUT_AA, RECOMP_OUTPUT_SHARPEN and RECOMP_OUTPUT_COLOR override them.
    //   "graphics.rendererMode": 0 Accurate, 1 Performance (the default), which turns on faster paths that may
    //     differ from the console. RECOMP_LATTE_RENDERER_MODE overrides it.
    //   "graphics.scale": 0.5 to 4, the internal resolution against the console's.
    //   "graphics.anisotropy": 1 (off), 2, 4, 8 or 16, the anisotropic filtering of mipmapped textures.
    //   "graphics.wireframe": 1 draws triangles as lines. "graphics.maskDraws": 1 draws the frame's draws from
    //     "graphics.maskFirst" to "graphics.maskLast" (0 up, inclusive) without color. RECOMP_LATTE_WIREFRAME and
    //     RECOMP_LATTE_MASK_DRAWS override them.
    //   "pad.deadzone" 0 to 0.5 of a stick's travel, "pad.trigger" 0 to 1 of a trigger's pull, "pad.faces"
    //     0 by letter and 1 by position, "pad.swapSticks", "pad.invertLeftY", "pad.invertRightY": 0 or 1.
    //   "pad.motion": 0 automatic, 1 mouse, 2 right stick, 3 off.
    //   "stylus": 1 lets the mouse touch the GamePad's screen.
    //   "bind.<button>": the Qt::Key that presses a button (a, b, x, y, up, down, left, right, l, r, zl, zr,
    //     plus, minus, home); 0 unbinds it.
    void (*setting)(void *user, const char *key, double value);
    // Applies a text setting. Keys:
    //   "pad.mapping": a controller's layout as an SDL mapping.
    //   "pad.profile.<model>": what the user set for a model of controller (Profile::parse in pad_profile.h). What it
    //     leaves out follows the "pad." settings above.
    void (*text)(void *user, const char *key, const char *value);
    // Main thread. The list stays valid until the next call.
    void (*controllers)(void *user, const CafeUiController **list, uint32_t *count);
    // For a title about to start in a process of its own: makes the memory through which it gets the controllers and
    // plays sound, on the device whose name contains audio_device. That process inherits its file (title_link.h),
    // which is negative where the title opens its devices itself. False if it fails. Main thread.
    bool (*open_title)(void *user, const char *audio_device, int *file);
    void (*close_title)(void *user);
    // Vibrates a controller for a moment.
    void (*test_rumble)(void *user, uint32_t id);
    // Asks for a controller's layout one button at a time. Main thread. False when no setup runs, as after the
    // controller left.
    bool (*controller_setup)(void *user, CafeUiSetupAction action, uint32_t id, CafeUiSetup *out);
    // Ends the runtime process for the running title.
    void (*stop)(void *user);
    // Answers cafe_ui_compile_title. An answer nobody waits for does nothing.
    void (*compiled)(void *user, uint64_t id, CafeUiCompiled outcome);
    // Starts the host over with the arguments it began with, to take up settings read at start.
    void (*restart)(void *user);
    // The library holds the queue while Qt uses it: resizing or releasing a swapchain, submitting and
    // presenting a frame, and closing its windows. The host's submissions on the graphics queue wait
    // meanwhile.
    void (*lock_queue)(void *user);
    void (*unlock_queue)(void *user);
    // Main thread, before the library draws a frame. Composes the shown scan buffers into an image
    // of this size. False while no guest frame exists. screens says what the view shows: the TV and
    // the GamePad together (CAFE_UI_SCREEN_TV | CAFE_UI_SCREEN_GAMEPAD, which leaves the GamePad out
    // while it is hidden or in a window of its own) or the GamePad alone.
    bool (*frame)(void *user, uint32_t screens, uint32_t width, uint32_t height, CafeUiFrame *out);
    // Main thread. Like frame, but reads the picture back as width * height RGBA8 pixels, which stay valid
    // until the next call. For a window in another process.
    bool (*capture)(void *user, uint32_t screens, uint32_t width, uint32_t height, const uint8_t **pixels);
    // Qt::Key values and window coordinates relative to the guest picture. Only while the guest
    // has the window. latin is the Latin letter on the key of another alphabet's, else the key again.
    // position is the key's Linux input event code, 0 if unknown.
    void (*key)(void *user, int qt_key, int latin, uint32_t position, bool down);
    void (*aim)(void *user, float dx, float dy);
    // The same screens as the last frame of this view.
    void (*pointer)(void *user, uint32_t screens, float x, float y, float width, float height, bool pressed);
    // Main thread. What the mouse does, besides aim and pointer.
    void (*mouse)(void *user, const CafeUiMouse *mouse);
    // Main thread. Whether the shown title wants the mouse captured.
    bool (*wants_mouse)(void *user);
    // Pump SDL on the main thread. Returns milliseconds until the next poll, or zero on quit.
    int (*poll_events)(void *user);
};

// Before anything else: calls set for each environment variable the user's saved engine settings stand
// for. The host keeps the variables already in its environment.
void cafe_ui_environment(void (*set)(const char *name, const char *value));
// Instance extensions the library needs on the host's VkInstance.
const char *const *cafe_ui_instance_extensions(uint32_t *count);
// Opens the window and runs until it closes or cafe_ui_quit is called. Main thread.
int cafe_ui_run(const CafeUiHost *host);
// Any thread. Makes cafe_ui_run return.
void cafe_ui_quit();
// Any thread. A guest frame is ready to show.
void cafe_ui_frame_ready();
// Any thread. A title that has no recompiled program was to open. home_pressed: the player pressed HOME for
// it, which opens the menu. Otherwise the running title asked for it. An id of 0 names none.
void cafe_ui_missing_title(uint64_t id, bool home_pressed);
// Any thread. Asks the window to compile a title that the running one starts, which CafeUiHost::compiled
// answers. False when no window can: the title runs in the window's own process.
bool cafe_ui_compile_title(uint64_t id);

// Where controller input goes, as cafe_ui_input_target reports it.
enum CafeUiInput { CAFE_UI_INPUT_NONE, CAFE_UI_INPUT_MENU, CAFE_UI_INPUT_GUEST };
// Any thread. The guest when it has the keyboard focus, else the menu while a window of Cafe is active,
// else nobody. The host sends the controller's buttons to the guest itself.
int cafe_ui_input_target();
// Any thread. A controller key for the menu as a Qt::Key value, delivered like a keyboard key.
void cafe_ui_key(int qt_key, bool down, bool repeat);
}
