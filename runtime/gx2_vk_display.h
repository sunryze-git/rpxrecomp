#pragma once

#include "display_selection.h"
#include "display_geometry.h"
#include "gx2_vk_recorder.h"
#include <deque>
#include <unordered_map>
#include <unordered_set>

namespace gx2::vk {

using Window = std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)>;
// Call on the SDL main thread with SDL video initialized. Use nullptr for a surface-free device.
Window create_window(int width, int height);

class Display {
public:
    struct Frame { std::array<ImagePtr, 2> images{}; uint64_t ready = 0; };

    // One producer per guest renderer. Process and recorder are required and
    // outlive the producer. Published images stay read-only for all consumers.
    class Producer {
        struct Scan {
            std::vector<ImagePtr> pool;
            ImagePtr pending;
            std::shared_ptr<const uint64_t> receipt;
        };
        Display &display;
        Recorder &recorder;
        Process &process;
        std::array<Scan, 2> scans;
    public:
        Producer(Display &display, Recorder &recorder, Process &process);
        ~Producer();
        Producer(const Producer &) = delete;
        Producer &operator=(const Producer &) = delete;
        void copy_scan(display::Output output, const ImagePtr &from);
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
    mutable std::mutex scan_lock;
    display::Selection selection;
    std::atomic<display::Arrangement> arrangement{display::Arrangement::Auto};
    std::atomic<bool> gamepad{true};
    std::unordered_map<Process *, Frame> fronts;
    std::unordered_set<Process *> closed_producers;
    std::array<std::array<ImagePtr,2>,2> saved;
    void prune_fronts();
    void collect();
    void drain();
    void replace(VkExtent2D pixels);
    void restore_surface();
    void compose(const ImagePtr &to, float density);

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
    void show_gamepad(bool shown) { gamepad = shown; }
    Frame snapshot() const;
    Frame front(Process *process) const;
    bool save_frame(Process *, display::Output, unsigned set, uint32_t max_width, uint32_t max_height);
    void reset_saved_frame(display::Output, unsigned set);
    ImagePtr saved_frame(display::Output, unsigned set) const;
    void compose_offscreen(const ImagePtr &target) { compose(target, 1); }
    // Returns false while hidden/minimized, on acquire timeout, or during surface recovery.
    bool present();
    display::ScreenLayout layout{};
    size_t retired_generations() const { return retired.size(); }
};

} // namespace gx2::vk
