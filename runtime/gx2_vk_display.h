#pragma once

#include "display_selection.h"
#include "display_geometry.h"
#include "gx2_vk_filter.h"
#include "gx2_vk_recorder.h"
#include <SDL3/SDL.h>
#include <deque>
#include <unordered_map>
#include <unordered_set>

namespace gx2::vk {

using Window = std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)>;
// Call on the SDL main thread with SDL video initialized. Use nullptr for a surface-free device.
Window create_window(int width, int height);

class Display {
public:
    struct Frame {
        std::array<ImagePtr, 2> images{};
        std::array<VkExtent2D, 2> native{};
        uint64_t ready = 0;
    };

    // One producer per guest renderer. Process and recorder are required and
    // outlive the producer. Published images stay read-only for all consumers.
    class Producer {
        struct Snapshot {
            ImagePtr image;
            std::shared_ptr<const uint64_t> receipt;
        };
        struct Source {
            std::weak_ptr<Image> image;
            VkExtent2D extent;
            uint64_t writes;
            Snapshot prepared;
        };
        struct Scan {
            std::vector<ImagePtr> pool;
            std::vector<Source> recent;
            Snapshot pending;
            VkExtent2D native{};
        };
        Display &display;
        Recorder &recorder;
        uint64_t instance;
        std::array<Scan, 2> scans;
        Snapshot capture(Scan &, const ImagePtr &, VkExtent2D, ImagePtr reuse = {});
    public:
        Producer(Display &display, Recorder &recorder, Process &process);
        ~Producer();
        Producer(const Producer &) = delete;
        Producer &operator=(const Producer &) = delete;
        void prepare_scans();
        void copy_scan(display::Output output, const ImagePtr &from, VkExtent2D native = {}, VkExtent2D extent = {});
        Frame flip();
    };
private:
    struct Generation;
    Device &device;
    Recorder &recorder;
    SDL_Window *window;
    std::unique_ptr<Generation> current;
    std::deque<std::unique_ptr<Generation>> retired;
    bool recreate = true;
    bool hdr_refused = false;
    mutable std::mutex scan_lock;
    display::Selection selection;
    std::atomic<display::Arrangement> arrangement{display::Arrangement::Auto};
    std::atomic<bool> gamepad{true}, swap_screens{false};
    std::atomic<display::Filter> filter{display::Filter::Bilinear};
    std::atomic<display::Antialias> antialias{display::Antialias::Off};
    std::atomic<float> sharpening{0}, brightness{1}, contrast{1}, saturation{1};
    std::atomic<bool> hdr{false};
    std::atomic<float> paper_white{203}, highlights{0};
    OutputFilter output_filter{device};
    std::atomic<double> gamepad_scale{1};
    std::unordered_map<uint64_t, Frame> fronts;
    std::unordered_set<uint64_t> closed_producers;
    std::array<std::array<ImagePtr,2>,2> saved;
    void prune_fronts();
    void collect();
    void drain();
    void replace(VkExtent2D pixels, bool wants_hdr);
    void restore_surface();
    // Holding a published scan image prevents its producer from reusing it for a later frame.
    struct Composition {
        ImagePtr tv, drc;
        display::Arrangement arrangement;
        bool swapped;
        display::Filter filter;
        bool live;
        double scale;
        display::Picture picture;
        std::array<bool, 2> supersampled;
        bool operator==(const Composition &) const = default;
    };
    struct UiRing {
        std::array<ImagePtr, 4> images;
        size_t current = 0;
        Composition source{};
    };
    std::array<UiRing, 4> ui_rings;
    std::array<display::ScreenLayout, 4> ui_layouts{};
    Composition composition(unsigned screens) const;
    display::ScreenLayout compose(const ImagePtr &to, float density, const Composition &source);

public:
    // The main thread reserves this recorder for presentation and display composition.
    // Give each guest renderer its own recorder for uploads, draws and scan copies.
    Display(Device &device, Recorder &recorder, SDL_Window *window);
    ~Display();
    Display(const Display &) = delete;
    Display &operator=(const Display &) = delete;

    void set_owner(Process *process);
    // Any thread; takes effect on the next composition.
    void set_arrangement(display::Arrangement value) { arrangement = value; }
    // Whether the GamePad shares the window with the TV rather than being hidden or in a window of its own.
    void show_gamepad(bool shown) { gamepad = shown; }
    // Any thread; each takes effect on the next composition. The GamePad first, its size against the TV's
    // (0.1 to 1), and the filter that scales both, unless RECOMP_OUTPUT_FILTER names one.
    void swap_screen_order(bool swapped) { swap_screens = swapped; }
    void set_gamepad_scale(double scale) { gamepad_scale = scale; }
    void set_filter(display::Filter value);
    // Any thread. The effects of display::Picture, each unless its RECOMP_OUTPUT_* variable is set.
    void set_antialias(display::Antialias value);
    void set_sharpening(float value);
    void set_brightness(float value);
    void set_contrast(float value);
    void set_saturation(float value);
    // Any thread; takes effect on the next present, unless RECOMP_OUTPUT_HDR is set. On asks for an HDR swapchain,
    // which the window keeps in SDR when its surface offers none. Images for the Qt view stay SDR.
    void set_hdr(bool on, float paper_white = 203, float highlights = 0);
    // The current swapchain's HDR conversion, empty while it is SDR.
    std::optional<HdrOutput> hdr_output() const;
    Frame snapshot() const;
    Frame front(Process *process) const;
    void reset_front(Process *process);
    bool save_frame(Process *, display::Output, unsigned set, uint32_t max_width, uint32_t max_height);
    void reset_saved_frame(display::Output, unsigned set);
    ImagePtr saved_frame(display::Output, unsigned set) const;
    // screens holds the bits 1 << display::kTv and 1 << display::kDrc. Both, the main window's, draw
    // the GamePad only while it is in the window (show_gamepad); the GamePad alone always draws it.
    void compose_offscreen(const ImagePtr &target, unsigned screens = 3) {
        ui_layouts[screens & 3] = compose(target, 1, composition(screens));
    }
    // The Qt view samples this image on the same queue. Empty until the first flip.
    VkImage ui_frame(unsigned screens, VkExtent2D extent);
    // The same picture as RGBA8 rows, for a window in another process. Empty until the first flip.
    std::vector<uint8_t> ui_pixels(unsigned screens, VkExtent2D extent);
    // Where the last composition put the screens of that set.
    const display::ScreenLayout &layout_for(unsigned screens) const { return ui_layouts[screens & 3]; }
    // Returns false while hidden/minimized, on acquire timeout, or during surface recovery.
    bool present();
    display::ScreenLayout layout{};
    size_t retired_generations() const { return retired.size(); }
};

} // namespace gx2::vk
