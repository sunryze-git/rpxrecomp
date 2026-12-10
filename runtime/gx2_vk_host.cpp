#include "display.h"
#include "display_controls.h"
#include "gx2_vk_display.h"
#include <condition_variable>
#include <exception>
#include <mutex>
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

// Construct and destroy all SDL window and WSI objects on the thread running display::run.
struct Session {
    Window window = open_window();
    Device device;
    Recorder presenter{device};
    Display display{device, presenter, window.get()};
    explicit Session(Diagnostics &diagnostics) : device(window.get(), options(), diagnostics) {}
    static Options options() {
        Options result;
        const char *flag = std::getenv("RECOMP_VK_DISABLE_OPTIONAL");
        result.disable_optional = flag && std::string_view(flag) == "1";
        return result;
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
    Diagnostics diagnostics;
    std::unique_ptr<Session> session;
    std::exception_ptr failure;

    void wake() {
        changed.notify_all();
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
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        wake_event = 0;
    }
};

EventLoop loop;

void handle(const SDL_Event &e, Session &session) {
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
    while (!loop.quit && !loop.closing) {
        if (loop.requested && !loop.session) {
            try {
                loop.session = std::make_unique<Session>(loop.diagnostics);
                loop.session->display.set_owner(loop.owner);
                loop.wake_event = SDL_RegisterEvents(1);
                if (!loop.wake_event) throw std::runtime_error(SDL_GetError());
            } catch (...) {
                loop.failure = std::current_exception();
                loop.status = 1;
                break;
            }
            loop.changed.notify_all();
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
    loop.changed.wait(guard, [] { return loop.returned; });
}

void quit(int status) {
    std::lock_guard guard(loop.mutex);
    if (!loop.quit) loop.status = status;
    loop.quit = true;
    loop.wake();
}

void stop() {
    std::unique_lock guard(loop.mutex);
    if (!loop.session) return;
    loop.quit = true;
    loop.wake();
    if (std::this_thread::get_id() != loop.main)
        loop.changed.wait(guard, [] { return loop.returned; });
}

const gx2::vk::Diagnostics &validation_results() { return loop.diagnostics; }

void frame_ready() {
    std::lock_guard guard(loop.mutex);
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
