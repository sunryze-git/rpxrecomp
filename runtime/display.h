// The window and its presentation thread. The host process's main thread owns the SDL window: it
// pumps the window's events and shows the scan buffers of one guest process, which that process's
// renderer fills and flips from its own thread.
#pragma once
#include "display_selection.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct CafeFrontend;
namespace kernel { enum class Compiled; }
namespace gx2::vk { class Device; class Display; class Image; struct Diagnostics; }

namespace display {

// A title the application window can offer. meta is the NAND directory with its meta.xml and iconTex.tga,
// or empty.
struct Title {
    uint64_t id;
    std::string meta;
    std::string name;
};
// A recompiled program on disk. id is its title, or 0 when it has none or cannot be used, and problem
// says why it cannot.
struct Bundle {
    enum class Kind { Title, Root, Iosu } kind;
    uint64_t id;
    std::string path, problem;
};
// What the application window shows before a title runs.
struct Library {
    std::vector<Title> titles;
    std::function<void(uint64_t)> launch;
    // Without launch: what the window runs at once instead of showing a library, or empty for the system.
    std::string bundle;
    // Loads the titles built since the library opened and returns the whole list.
    std::function<std::vector<Title>()> rescan;
    // What a title's and IOSU's build ID must be for this host to load them.
    const char *build_id = "", *iosu_build_id = "";
    // Why titles cannot be isolated on this system, or empty.
    std::string isolation_problem;
    // The bundles the last scan found, usable or not.
    std::function<std::vector<Bundle>()> bundles;
    // Runs on the new device, which the window needs before a title asks for it.
    std::function<void(gx2::vk::Device &)> on_device;
};
// Selects the frontend before starting any guest threads. False selects SDL.
bool set_frontend(const CafeFrontend *frontend, const char *version);
// Before run: what the window offers or runs.
void set_library(Library library);

// Runs on the main thread until quit is called, then returns the exit status. It opens the window
// when a renderer asks for it and presents each frame the shown process flips.
// Reports window and user quits separately from guest exits and completed captures.
int run(bool *user_quit = nullptr);
// Makes run return this status. Any thread.
void quit(int status);

// Initializes SDL video and creates the GPU device and, unless the video driver is offscreen, the
// window, all on the main thread. Returns the device.
struct Graphics {
    gx2::vk::Device &device;
    gx2::vk::Display &display;
};
// Only the first request can schedule work alongside driver cache creation.
Graphics open_vulkan(std::function<void(gx2::vk::Device &)> on_device = {});
void frame_ready();
const gx2::vk::Diagnostics &validation_results();
// For exit handlers on another thread than the main one: stops presenting and waits until the
// main thread no longer uses SDL.
void stop();
// Releases the scan buffers, the window and the device.
void close();

// Canonical path of the host executable captured at startup, or empty if unavailable.
const std::string &startup_executable_path();
// Whether SDL shows no window.
bool offscreen();
// Re-executes the executable at original_path when it still names an executable regular file on
// disk (picking up a rebuild), falling back to /proc/self/exe if the path is gone or fails to exec.
void reexec_self(const std::string &original_path, char *const *arguments);

struct Image {
    std::shared_ptr<gx2::vk::Image> texture;
    uint32_t width = 0, height = 0;
};
struct Frame {
    Image images[2]; // by Output
};

// GX2SwapScanBuffers: the back buffers copied since the last flip become the front ones. Returns
// the front buffers. Submit the commands that fill the back buffers first.
Frame flip(Process *process);
// Forgets the process's front buffers, as if it had shown nothing yet.
void reset_front(Process *process);

// For the kernel layer: the foreground process owns the display. title is what the interface shows as
// running, the game's own while a HOME Menu or applet is over it.
void set_owner(Process *process, uint64_t title);

// Tells the interface that a title without a recompiled program was to open. home_pressed says that the
// player pressed HOME for it, which opens the interface's own menu, and not that the running title asked.
// Title 0 names none. Any thread.
void missing_title(uint64_t title, bool home_pressed);
// Asks the interface to compile a title that the running one starts, and waits for how that ended or for the
// end of the run. Any thread, without the runtime lock.
kernel::Compiled compile_title(uint64_t title);
// Ends the run as the interface's stop does, so that a title still running can save first. Any thread.
void leave();

// The saved frames, which GX2 keeps for the next process to draw (GX2GetLastFrame): two sets, as
// coreinit keeps them in the foreground bucket (__OSGetSavedFrameA and B, 0x02015BC4), each with a
// frame per output. The textures belong to the display.
enum SavedSet { kSavedA, kSavedB };
// Copies the process's front scan buffer of the output into the saved frame, scaled down to at most
// max_width x max_height. False when the process has not shown a frame on the output.
bool save_frame(Process *process, Output output, SavedSet set, uint32_t max_width, uint32_t max_height);
void reset_saved_frame(Output output, SavedSet set);
// The saved frame, or an empty image.
Image saved_frame(Output output, SavedSet set);

} // namespace display
