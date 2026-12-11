#include "display.h"
#include "display_controls.h"
#include "gx2_vk_display.h"
#include "../ui/cafe_ui.h"
#include <atomic>
#include <condition_variable>
#include <dlfcn.h>
#include <exception>
#include <filesystem>
#include <mutex>
#include <optional>
#include <thread>
#include <unistd.h>
#include <utility>

namespace display {
namespace {
using namespace gx2::vk;

Window open_window() {
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) throw std::runtime_error(SDL_GetError());
    if (std::string_view(SDL_GetCurrentVideoDriver()) == "offscreen") return Window(nullptr, SDL_DestroyWindow);
    SDL_Point size{2 * 854 + kScreenGap, 480};
    SDL_Rect area;
    if (SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &area)) {
        const double scale = std::min({1.0, area.w * 0.9 / size.x, area.h * 0.9 / size.y});
        size = {std::max(1, int(std::lround(size.x * scale))), std::max(1, int(std::lround(size.y * scale)))};
    }
    return create_window(size.x, size.y);
}

// The application window, drawn by libcafe_ui.so next to the program. Without the library, or with
// CAFE_UI=sdl or an offscreen video driver, the host opens a bare SDL window instead.
struct Ui {
    const char *const *(*extensions)(uint32_t *);
    int (*run)(const CafeUiHost *);
    void (*quit)();
    void (*frame_ready)();
    int (*input_target)();
    void (*key)(int, bool, bool);
};

std::optional<Ui> find_ui() {
    const char *choice = std::getenv("CAFE_UI"), *driver = std::getenv("SDL_VIDEODRIVER");
    if ((choice && std::string_view(choice) == "sdl") || (driver && std::string_view(driver) == "offscreen"))
        return {};
    std::error_code error;
    const auto path = std::filesystem::read_symlink("/proc/self/exe", error).parent_path() / "libcafe_ui.so";
    void *library = error ? nullptr : dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        if (!error && std::filesystem::exists(path)) log_line("Cannot load %s: %s", path.c_str(), dlerror());
        return {};
    }
    Ui ui{reinterpret_cast<decltype(Ui::extensions)>(dlsym(library, "cafe_ui_instance_extensions")),
          reinterpret_cast<decltype(Ui::run)>(dlsym(library, "cafe_ui_run")),
          reinterpret_cast<decltype(Ui::quit)>(dlsym(library, "cafe_ui_quit")),
          reinterpret_cast<decltype(Ui::frame_ready)>(dlsym(library, "cafe_ui_frame_ready")),
          reinterpret_cast<decltype(Ui::input_target)>(dlsym(library, "cafe_ui_input_target")),
          reinterpret_cast<decltype(Ui::key)>(dlsym(library, "cafe_ui_key"))};
    if (!ui.extensions || !ui.run || !ui.quit || !ui.frame_ready || !ui.input_target || !ui.key) return {};
    return ui;
}

const std::optional<Ui> &window_ui() {
    static const std::optional<Ui> ui = find_ui();
    return ui;
}

// Construct and destroy all SDL window and WSI objects on the thread running display::run.
struct Session {
    Window window;
    Device device;
    Recorder presenter{device};
    Display display{device, presenter, window.get()};
    pad::Gamepads pads;
    pad::Router router;
    // Each view of the interface shows one of the images of its ring at a time, and Qt may still read the
    // previous ones. The rings are indexed by the screens they show.
    std::array<std::array<ImagePtr, 4>, 4> rings;
    std::array<size_t, 4> ring_next{};

    Session(Diagnostics &diagnostics, const Ui *ui)
        : window(ui ? Window(nullptr, SDL_DestroyWindow) : open_window()),
          device(window.get(), options(ui), diagnostics) {}
    static Options options(const Ui *ui) {
        Options result;
        const char *flag = std::getenv("RECOMP_VK_DISABLE_OPTIONAL");
        result.disable_optional = flag && std::string_view(flag) == "1";
        if (ui) {
            uint32_t count;
            const auto *names = ui->extensions(&count);
            result.host_instance_extensions.assign(names, names + count);
            result.host_swapchain = true;
        }
        return result;
    }
    // Hands the controller to its target: the guest's input, or keys for the menu through send.
    template<class Send> void route_pads(pad::Target target, Send send) {
        std::vector<pad::MenuKey> keys;
        on_pad(router.update(pads.state(), target, SDL_GetTicks(), keys));
        for (const auto &key : keys) send(key);
    }
    // Composes the given screens (CafeUiScreens) of the shown scan buffers into an image of the given
    // size. False before the first flip.
    bool compose_for_ui(unsigned screens, uint32_t width, uint32_t height, CafeUiFrame &out) {
        const auto front = display.snapshot();
        if (!(screens & 3) || !((screens & (1u << kTv) && front.images[kTv]) || (screens & (1u << kDrc) && front.images[kDrc])))
            return false;
        auto &ring = rings[screens & 3];
        if (!ring[0] || ring[0]->extent.width != width || ring[0]->extent.height != height) {
            device.idle();
            for (auto &image : ring) image = std::make_shared<gx2::vk::Image>(device, VkExtent2D{width, height});
        }
        const auto &target = ring[ring_next[screens & 3]++ % ring.size()];
        display.compose_offscreen(target, screens);
        presenter.sampled(target, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
        presenter.submit();
        out = {target->handle, width, height};
        return true;
    }
};

struct EventLoop {
    std::mutex mutex;
    std::condition_variable changed;
    std::thread::id main;
    bool requested{}, redraw{}, quit{}, closing{}, returned{};
    int status{};
    Uint32 wake_event{};
    Process *owner{};
    std::optional<Ui> ui;
    Library library;
    Diagnostics diagnostics;
    std::unique_ptr<Session> session;
    std::exception_ptr failure;

    void wake() {
        changed.notify_all();
        if (ui) return;
        if (wake_event) {
            SDL_Event event{};
            event.type = wake_event;
            SDL_PushEvent(&event);
        }
    }
    void release() {
        if (!session) return;
        session.reset();
        if (Options::diagnostic_validation()) diagnostics.print();
        if (!diagnostics.clean()) status = 1;
        if (!ui) SDL_QuitSubSystem(SDL_INIT_VIDEO);
        wake_event = 0;
    }
};

EventLoop loop;

// Qt does not see the controllers. This thread reads them: the guest gets their input directly and
// the menu gets key events through the library.
class PadThread {
    std::atomic<bool> running{true};
    std::thread thread;

public:
    PadThread(Session &session, const Ui &ui) : thread([this, &session, &ui] {
        const auto send = [&](const pad::MenuKey &key) { ui.key(key.key, key.down, key.repeat); };
        while (running) {
            SDL_Event event;
            if (SDL_WaitEventTimeout(&event, session.pads.connected() ? 16 : 250)) {
                session.pads.handle(event);
                while (SDL_PollEvent(&event)) session.pads.handle(event);
            }
            session.route_pads(pad::Target(ui.input_target()), send);
        }
        on_pad({});
    }) {}
    ~PadThread() {
        running = false;
        thread.join();
    }
};

int run_ui(Session &session, const Ui &ui, const Library &library) {
    std::vector<CafeUiTitle> titles;
    for (const auto &title : library.titles) titles.push_back({title.id, title.meta.c_str()});
    CafeUiHost host{};
    host.titles = titles.data();
    host.title_count = uint32_t(titles.size());
    host.launch = [](void *, uint64_t id) {
        std::lock_guard guard(loop.mutex);
        if (loop.library.launch) loop.library.launch(id);
    };
    host.setting = [](void *user, const char *key, double value) {
        auto &display = static_cast<Session *>(user)->display;
        const std::string_view name = key;
        if (name == "volume") audio_set_volume(float(value));
        else if (name == "gamepad") display.show_gamepad(value == 1);
        else if (name == "arrangement") display.set_arrangement(Arrangement(int(value)));
        frame_ready();
    };
    host.stop = [](void *) {
        if (loop.library.titles.empty()) return quit(0);
        // The guest cannot be unloaded: start over at the library.
        char program[] = "/proc/self/exe", *arguments[] = {program, nullptr};
        execv(program, arguments);
        quit(1);
    };
    host.user = &session;
    host.instance = session.device.vulkan_instance();
    host.gpu = session.device.gpu();
    host.device = session.device.logical();
    host.queue_family = session.device.family;
    host.title = "Running";
    host.lock_queue = [](void *user) { static_cast<Session *>(user)->device.lock_queue(); };
    host.unlock_queue = [](void *user) { static_cast<Session *>(user)->device.unlock_queue(); };
    host.frame = [](void *user, uint32_t screens, uint32_t width, uint32_t height, CafeUiFrame *out) {
        try {
            return static_cast<Session *>(user)->compose_for_ui(screens, width, height, *out);
        } catch (const std::exception &e) {
            log_line("Frame composition failed: %s", e.what());
            return false;
        }
    };
    host.key = [](void *, int key, bool down) { on_qt_key(key, down); };
    host.pointer = [](void *user, uint32_t screens, float x, float y, float width, float height, bool pressed) {
        on_pointer(static_cast<Session *>(user)->display.layout_for(screens), x, y, width, height, pressed);
    };
    PadThread pads(session, ui);
    return ui.run(&host);
}

void handle(const SDL_Event &e, Session &session) {
    session.pads.handle(e);
    switch (e.type) {
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
    case SDL_EVENT_QUIT: quit(0); break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: on_key(e.key.key, e.key.down); break;
    case SDL_EVENT_MOUSE_MOTION:
        if (session.window)
            on_mouse(session.window.get(),session.display.layout,e.motion.x,e.motion.y,e.motion.state & SDL_BUTTON_LMASK);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (session.window && e.button.button == SDL_BUTTON_LEFT)
            on_mouse(session.window.get(), session.display.layout, e.button.x, e.button.y, e.button.down);
        break;
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: frame_ready(); break;
    }
}
}

bool has_window() { return window_ui().has_value(); }

void set_library(Library library) {
    std::lock_guard guard(loop.mutex);
    loop.library = std::move(library);
}

Graphics open_vulkan() {
    std::unique_lock guard(loop.mutex);
    if (loop.session) return {loop.session->device, loop.session->display};
    loop.requested = true;
    loop.wake();
    loop.changed.wait(guard, [] { return loop.session || loop.failure || loop.returned; });
    if (loop.failure) std::rethrow_exception(loop.failure);
    if (!loop.session) throw std::runtime_error("display closed during graphics initialization");
    return {loop.session->device, loop.session->display};
}

int run() {
    std::unique_lock guard(loop.mutex);
    loop.main = std::this_thread::get_id();
    loop.ui = window_ui();
    loop.requested = loop.ui.has_value();
    while (!loop.quit && !loop.closing) {
        if (loop.requested && !loop.session) {
            try {
                loop.session = std::make_unique<Session>(loop.diagnostics, loop.ui ? &*loop.ui : nullptr);
                loop.session->display.set_owner(loop.owner);
                if (!loop.ui) {
                    loop.wake_event = SDL_RegisterEvents(1);
                    if (!loop.wake_event) throw std::runtime_error(SDL_GetError());
                }
            } catch (...) {
                loop.failure = std::current_exception();
                loop.status = 1;
                break;
            }
            loop.changed.notify_all();
        }
        if (loop.ui && loop.session) {
            guard.unlock();
            int status = 1;
            try {
                status = run_ui(*loop.session, *loop.ui, loop.library);
            } catch (const std::exception &e) {
                log_line("Application window failed: %s", e.what());
            }
            guard.lock();
            if (!loop.quit) loop.status = status;
            loop.quit = true;
            break;
        }
        if (!loop.session) {
            loop.changed.wait(guard);
            continue;
        }
        auto &session = *loop.session;
        bool redraw = std::exchange(loop.redraw, false);
        guard.unlock();
        try {
            if (redraw && session.window && !session.display.present() && !(SDL_GetWindowFlags(session.window.get()) &
                                                        (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)))
                frame_ready();
            SDL_Event e;
            if (SDL_WaitEventTimeout(&e, 100)) {
                handle(e, session);
                for (unsigned i = 0; i < 64 && SDL_PollEvent(&e); ++i) handle(e, session);
            }
            // Like the keyboard, the controller drives the guest only while the window has the focus.
            const bool focused = !session.window || (SDL_GetWindowFlags(session.window.get()) & SDL_WINDOW_INPUT_FOCUS);
            session.route_pads(focused ? pad::Target::Guest : pad::Target::None, [](const pad::MenuKey &) {});
        } catch (const std::exception &e) {
            log_line("Vulkan presentation failed: %s", e.what());
            quit(1);
        }
        guard.lock();
    }
    // A normal quit returns control to the scheduler while the renderer still
    // owns device resources. Its close releases the session after guest teardown.
    if (loop.closing || loop.failure) loop.release();
    loop.returned = true;
    loop.changed.notify_all();
    return loop.status;
}

void close() {
    std::unique_lock guard(loop.mutex);
    if (!loop.session) return;
    if (std::this_thread::get_id() == loop.main) {
        loop.release();
        return;
    }
    loop.closing = true;
    loop.wake();
    if (loop.ui) loop.ui->quit();
    loop.changed.wait(guard, [] { return loop.returned; });
}

void quit(int status) {
    std::lock_guard guard(loop.mutex);
    if (!loop.quit) loop.status = status;
    loop.quit = true;
    loop.wake();
    if (loop.ui) loop.ui->quit();
}

void stop() {
    std::unique_lock guard(loop.mutex);
    if (!loop.session) return;
    loop.quit = true;
    loop.wake();
    if (loop.ui) loop.ui->quit();
    if (std::this_thread::get_id() != loop.main)
        loop.changed.wait(guard, [] { return loop.returned; });
}

const gx2::vk::Diagnostics &validation_results() { return loop.diagnostics; }

void frame_ready() {
    std::lock_guard guard(loop.mutex);
    if (loop.ui) return loop.ui->frame_ready();
    if (loop.redraw) return;
    loop.redraw = true;
    loop.wake();
}

void set_owner(Process *process) {
    std::lock_guard guard(loop.mutex);
    loop.owner = process;
    if (loop.session) loop.session->display.set_owner(process);
    loop.redraw = true;
    loop.wake();
}

Frame flip(Process *process) {
    auto frame = open_vulkan().display.front(process);
    Frame result{};
    for (auto output : {kTv, kDrc}) {
        const auto &image = frame.images[output];
        if (image) result.images[output] = {image, image->extent.width, image->extent.height};
    }
    return result;
}

bool save_frame(Process *process, Output output, SavedSet set, uint32_t max_width, uint32_t max_height) {
    std::lock_guard guard(loop.mutex);
    return loop.session && loop.session->display.save_frame(process,output,set,max_width,max_height);
}

void reset_saved_frame(Output output, SavedSet set) {
    std::lock_guard guard(loop.mutex);
    if (loop.session) loop.session->display.reset_saved_frame(output,set);
}

Image saved_frame(Output output, SavedSet set) {
    std::lock_guard guard(loop.mutex);
    if (!loop.session) return {};
    auto image = loop.session->display.saved_frame(output,set);
    return image ? Image{image,image->extent.width,image->extent.height} : Image{};
}

} // namespace display
