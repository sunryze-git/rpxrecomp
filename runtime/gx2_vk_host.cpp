#include "display.h"
#include "barista.h"
#include "drh_gamepad.h"
#include "gx2_frame_stats.h"
#include "display_controls.h"
#include "gx2_vk_display.h"
#include "gx2_vk_debug.h"
#include "gx2_vk_scale.h"
#include "platform.h"
#include "runtime.h"
#include "../ui/cafe_ui.h"
#include <condition_variable>
#include <exception>
#include <fstream>
#include <mutex>
#include <optional>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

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

struct Ui {
    const char *const *(*extensions)(uint32_t *);
    int (*run)(const CafeUiHost *);
    void (*quit)();
    void (*frame_ready)();
    int (*input_target)();
    void (*key)(int, bool, bool);
};

// The variables set from the user's saved engine settings, which a restart takes back out so that a
// setting turned off since does not linger in the inherited environment.
std::vector<std::string> &exported_variables() {
    static std::vector<std::string> names;
    return names;
}

[[maybe_unused]] void export_variable(const char *name, const char *value) {
    if (std::getenv(name)) return; // set by hand: that wins
    setenv(name, value, 1);
    exported_variables().push_back(name);
}

std::optional<Ui> find_ui() {
#ifdef CAFE_WITH_QT
    const char *choice = std::getenv("CAFE_UI"), *driver = std::getenv("SDL_VIDEO_DRIVER");
    if (!driver) driver = std::getenv("SDL_VIDEODRIVER");
    if ((choice && std::string_view(choice) == "sdl") || (driver && std::string_view(driver) == "offscreen"))
        return {};
    cafe_ui_environment(export_variable);
    return Ui{cafe_ui_instance_extensions, cafe_ui_run, cafe_ui_quit, cafe_ui_frame_ready,
              cafe_ui_input_target, cafe_ui_key};
#else
    return {};
#endif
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
    pad::SharedTuning tuning;
    std::vector<uint8_t> captured;
    std::unique_ptr<PhysicalPad> gamepad;
    int gamepad_mode = 0, gamepad_wanted = 0;
    bool gamepad_released = false;
    std::string adapter;
    ImagePtr last_drc, scaled_drc;
    std::shared_ptr<Recorder::Download> download;
    bool downloading = false;
    Uint64 next_capture = 0;

    Session(Diagnostics &diagnostics, const Ui *ui)
        : window(ui ? Window(nullptr, SDL_DestroyWindow) : open_window()),
          device(window.get(), options(ui), diagnostics) { connect_gamepad(0); }
    // Cafe's own radio starts over on the adapter the user chose.
    void set_gamepad_adapter(const char *name) {
#ifdef __linux__
        if (adapter == name) return;
        adapter = name;
        drh::set_preferred_interface(adapter);
        if (gamepad_mode != 2) return;
        const int mode = std::exchange(gamepad_mode, 0);
        gamepad.reset();
        connect_gamepad(mode);
#endif
    }
    // 0 none, 1 through the Barista service, 2 on Cafe's own radio. None while released.
    void connect_gamepad(int mode) {
#ifdef __linux__
        if (const char *value = getenv("RECOMP_BARISTA")) mode = std::clamp(atoi(value), 0, 2);
        gamepad_wanted = mode;
        if (gamepad_released) mode = 0;
        if (mode == gamepad_mode) return;
        gamepad.reset();
        reset_capture();
        gamepad_mode = mode;
        if (mode == 1) gamepad = std::make_unique<barista::Client>(barista::socket_path());
        if (mode == 2) gamepad = std::make_unique<drh::Gamepad>();
#endif
    }
    // A title's process owns the physical GamePad while it runs; only one process may hold the radio.
    void release_gamepad(bool released) {
        gamepad_released = released;
        connect_gamepad(gamepad_wanted);
    }
    void reset_capture() {
        last_drc.reset();
        scaled_drc.reset();
        download.reset();
        downloading = false;
    }
#ifdef __linux__
    void stream_gamepad() {
        if (!gamepad->connected()) return reset_capture();
        if (downloading) {
            auto pixels = presenter.poll_download(download);
            if (pixels.empty()) return;
            gamepad->video(std::move(pixels));
            downloading = false;
        }
        const auto now = SDL_GetTicksNS();
        if (now < next_capture) return;
        auto image = display.snapshot().images[kDrc];
        if (!image || last_drc == image) return;
        last_drc = image;
        constexpr VkExtent2D size{barista::kWidth, barista::kHeight};
        if (image->extent.width != size.width || image->extent.height != size.height) {
            if (!scaled_drc) scaled_drc = std::make_shared<gx2::vk::Image>(device, size);
            presenter.blit(image, scaled_drc, {{}, size});
            image = scaled_drc;
        }
        presenter.download(image, download);
        downloading = true;
        next_capture = now + 16'000'000;
    }
#endif
    static Options options(const Ui *ui) {
        Options result;
        const char *flag = std::getenv("RECOMP_VK_DISABLE_OPTIONAL");
        result.disable_optional = flag && std::string_view(flag) == "1";
        result.gpu_timing = ui || frame_profiling_requested();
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
        const pad::Tuning tuned = tuning.load();
        auto state = pads.state(tuned);
        std::optional<pad::Sample> physical;
#ifdef __linux__
        if (gamepad) {
            physical = gamepad->input(tuned.deadzone);
            if (physical) state = pad::merge(state, physical->pad);
            // The player holds the real GamePad, so it drives the guest whichever window has the focus.
            if (physical && target == pad::Target::None) target = pad::Target::Guest;
        }
#endif
        const bool guest = target == pad::Target::Guest;
        const bool motor = guest && g_input.rumble.on();
#ifdef __linux__
        if (gamepad) {
            gamepad->vibrate(motor);
            stream_gamepad();
        }
#endif
        state = pad::orient(router.update(state, target, SDL_GetTicks(), keys), tuned);
        auto motion = pads.motion(state, tuned.motion, guest, SDL_GetTicksNS());
        if (guest && physical && tuned.motion == pad::MotionMode::Auto) motion = physical->motion;
        g_input.controller.update({state, motion, guest && physical ? physical->touch : std::nullopt});
        pads.rumble(motor);
        for (const auto &key : keys) send(key);
    }
};

struct EventLoop {
    std::mutex mutex;
    std::condition_variable changed;
    std::thread::id main;
    bool requested{}, redraw{}, quit{}, user_quit{}, closing{}, returned{};
    int status{};
    Uint32 wake_event{};
    Process *owner{};
    // The owner's title, read by the interface from its own thread.
    std::atomic<uint64_t> shown_title{0};
    std::optional<Ui> ui;
    Library library;
    // The list the interface got from its last rescan.
    std::vector<Title> rescanned;
    std::vector<CafeUiTitle> rescanned_ui;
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

// Captured before main so a later rebuild replacing the binary does not leave us with " (deleted)".
const std::string g_startup_exe = platform::executable_path();

#ifndef _WIN32
bool executable_regular_file(const std::string &path) {
    if (path.empty() || path[0] != '/') return false;
    struct stat info{};
    return stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) && access(path.c_str(), X_OK) == 0;
}
#endif

// Before the host starts over. The library shows stderr in its log through a pipe that dies with this
// process, and keeps the real one in CAFE_STDERR_FD: the new process must start on the real one or its
// first message is a broken pipe.
void prepare_exec() {
    for (const auto &name : exported_variables()) unsetenv(name.c_str());
    if (const char *fd = std::getenv("CAFE_STDERR_FD")) dup2(std::atoi(fd), STDERR_FILENO);
}

void apply_setting(Session &session, std::string_view name, double value) {
    auto &display = session.display;
    pad::Tuning tuned = session.tuning.load();
    if (name == "volume") audio_set_volume(float(value));
    else if (name == "volume.tv") audio_set_device_volume(0, float(value));
    else if (name == "volume.gamepad") audio_set_device_volume(1, float(value));
    else if (name == "audio.latency") audio_set_latency(int(value));
    else if (name == "audio.resampler") audio_set_resampler(int(value));
    else if (name == "audio.routing") audio_set_routing(int(value));
    else if (name == "paused") guest_set_paused(value == 1);
    else if (name == "gamepad") display.show_gamepad(value == 1);
    else if (name == "arrangement") display.set_arrangement(Arrangement(int(value)));
    else if (name == "swapScreens") display.swap_screen_order(value == 1);
    else if (name == "gamepadSize") display.set_gamepad_scale(value);
    else if (name == "scaling") display.set_filter(Filter(std::clamp(int(value), 0, 4)));
    else if (name == "antialiasing") display.set_antialias(Antialias(std::clamp(int(value), 0, 1)));
    else if (name == "sharpening") display.set_sharpening(std::clamp(float(value), 0.f, 1.f));
    else if (name == "brightness") display.set_brightness(std::clamp(float(value), 0.5f, 1.5f));
    else if (name == "contrast") display.set_contrast(std::clamp(float(value), 0.5f, 1.5f));
    else if (name == "saturation") display.set_saturation(std::clamp(float(value), 0.f, 2.f));
    else if (name == "graphics.scale") gx2::vk::set_render_scale(value);
    else if (name == "graphics.anisotropy") gx2::vk::set_anisotropy(value);
    else if (name == "graphics.wireframe") gx2::vk::set_wireframe(value);
    else if (name == "graphics.maskDraws") gx2::vk::set_mask_draws(value);
    else if (name == "graphics.maskFirst") gx2::vk::set_mask_first(value);
    else if (name == "graphics.maskLast") gx2::vk::set_mask_last(value);
    else if (name == "graphics.fastCubeMaps") gx2::vk::set_fast_cube_maps(value);
    else if (name == "stylus") g_stylus = value == 1;
    else if (name == "barista") session.connect_gamepad(int(value));
    else if (name == "gamepad.release") session.release_gamepad(value == 1);
    else if (name.starts_with("bind.")) {
        // A key held while it changes meaning would never be released.
        if (g_keys.set(name.substr(5), int(value)) == KeyBindings::Result::Changed) g_input.buttons = 0;
    } else {
        if (name == "pad.deadzone") tuned.deadzone = float(value);
        else if (name == "pad.trigger") tuned.trigger = int16_t(std::lround(value * 32767));
        else if (name == "pad.faces") tuned.face_by_position = value == 1;
        else if (name == "pad.swapSticks") tuned.swap_sticks = value == 1;
        else if (name == "pad.invertLeftY") tuned.invert_left_y = value == 1;
        else if (name == "pad.invertRightY") tuned.invert_right_y = value == 1;
        else if (name == "pad.motion") tuned.motion = pad::MotionMode(int(value));
        else return;
        session.tuning.store(tuned);
    }
}

void request_quit(int status, bool user_quit) {
    std::lock_guard guard(loop.mutex);
    if (!loop.quit) {
        loop.status = status;
        loop.user_quit = user_quit;
    }
    loop.quit = true;
    loop.wake();
    if (loop.ui) loop.ui->quit();
}

int run_ui(Session &session, const Ui &ui, const Library &library) {
    std::vector<CafeUiTitle> titles;
    for (const auto &title : library.titles) titles.push_back({title.id, title.meta.c_str(), title.name.c_str()});
    CafeUiHost host{};
    host.gamepad_status = [](void *user) {
#ifdef __linux__
        if (auto &pad = static_cast<Session *>(user)->gamepad) return pad->status();
#endif
        return 0;
    };
    host.gamepad_adapter = [](void *user, const char *name) { static_cast<Session *>(user)->set_gamepad_adapter(name); };
    host.gamepad_pair = [](void *user, int seconds) {
#ifdef __linux__
        if (auto *pad = dynamic_cast<drh::Gamepad *>(static_cast<Session *>(user)->gamepad.get())) {
            if (seconds > 0) return int(pad->pair(seconds));
            pad->stop_pairing();
            return 1;
        }
#endif
        return 0;
    };
    host.gamepad_pairing = [](void *user, CafeUiPairing *out) {
        *out = {};
#ifdef __linux__
        auto *pad = dynamic_cast<drh::Gamepad *>(static_cast<Session *>(user)->gamepad.get());
        if (!pad) return;
        const auto status = pad->pairing();
        using drh::PairingState;
        out->paired = pad->paired();
        out->state = int(status.state);
        if (status.state == PairingState::Active) {
            snprintf(out->code, sizeof out->code, "%s", status.code.c_str());
            const auto left = status.deadline - std::chrono::steady_clock::now();
            out->seconds_left = std::max(0, int(std::chrono::ceil<std::chrono::seconds>(left).count()));
        }
        if (status.state == PairingState::Failed) snprintf(out->message, sizeof out->message, "%s", status.message.c_str());
#endif
    };
    host.performance = [](bool show, CafeUiPerformance *out) { frame_stats.poll(show, *out); };
    host.titles = titles.data();
    host.title_count = uint32_t(titles.size());
    if (library.rescan) host.rescan = [](void *, const CafeUiTitle **list, uint32_t *count) {
        std::function<std::vector<Title>()> rescan;
        {
            std::lock_guard guard(loop.mutex);
            rescan = loop.library.rescan;
        }
        // Loading a bundle takes long, so it runs without the lock the guest's threads use.
        auto titles = rescan();
        std::lock_guard guard(loop.mutex);
        loop.rescanned = std::move(titles);
        loop.rescanned_ui.clear();
        for (const auto &title : loop.rescanned)
            loop.rescanned_ui.push_back({title.id, title.meta.c_str(), title.name.c_str()});
        *list = loop.rescanned_ui.data();
        *count = uint32_t(loop.rescanned_ui.size());
    };
    if (library.launch) host.launch = [](void *, uint64_t id) {
        std::lock_guard guard(loop.mutex);
        if (loop.library.launch) loop.library.launch(id);
    };
    host.setting = [](void *user, const char *key, double value) {
        apply_setting(*static_cast<Session *>(user), key, value);
        frame_ready();
    };
    host.restart = [](void *) {
        std::vector<std::string> words;
#ifdef _WIN32
        words.assign(__argv, __argv + __argc);
#else
        std::ifstream command("/proc/self/cmdline", std::ios::binary);
        for (std::string word; std::getline(command, word, '\0');) words.push_back(word);
#endif
        if (words.empty()) words.push_back(g_startup_exe.empty() ? "/proc/self/exe" : g_startup_exe);
        std::vector<char *> arguments;
        for (auto &word : words) arguments.push_back(word.data());
        arguments.push_back(nullptr);
        prepare_exec();
        reexec_self(g_startup_exe, arguments.data());
        quit(1);
    };
    host.stop = [](void *) { request_quit(0, true); };
    host.user = &session;
    host.instance = session.device.vulkan_instance();
    host.gpu = session.device.gpu();
    host.device = session.device.logical();
    host.queue_family = session.device.family;
    host.title_id = [](void *) { return loop.shown_title.load(std::memory_order_relaxed); };
    host.lock_queue = [](void *user) { static_cast<Session *>(user)->device.lock_queue(); };
    host.unlock_queue = [](void *user) { static_cast<Session *>(user)->device.unlock_queue(); };
    host.frame = [](void *user, uint32_t screens, uint32_t width, uint32_t height, CafeUiFrame *out) {
        try {
            auto image = static_cast<Session *>(user)->display.ui_frame(screens, {width, height});
            *out = {image, width, height};
            return image != VK_NULL_HANDLE;
        } catch (const std::exception &e) {
            log_line("Frame composition failed: %s", e.what());
            return false;
        }
    };
    host.capture = [](void *user, uint32_t screens, uint32_t width, uint32_t height, const uint8_t **pixels) {
        try {
            auto &session = *static_cast<Session *>(user);
            session.captured = session.display.ui_pixels(screens, {width, height});
            *pixels = session.captured.data();
            return !session.captured.empty();
        } catch (const std::exception &e) {
            log_line("Frame capture failed: %s", e.what());
            return false;
        }
    };
    host.key = [](void *, int key, bool down) { on_qt_key(key, down); };
    host.aim = [](void *user, float dx, float dy) { static_cast<Session *>(user)->pads.drag(dx, dy); };
    host.pointer = [](void *user, uint32_t screens, float x, float y, float width, float height, bool pressed) {
        on_pointer(static_cast<Session *>(user)->display.layout_for(screens), x, y, width, height, pressed);
    };
    host.poll_events = [](void *user) {
        auto &session = *static_cast<Session *>(user);
        SDL_Event event;
        for (unsigned i = 0; i < 256 && SDL_PollEvent(&event); ++i) {
            if (event.type == SDL_EVENT_QUIT) {
                request_quit(0, true);
                return 0;
            }
            session.pads.handle(event);
        }
        const auto &ui = *loop.ui;
        const auto target = pad::Target(ui.input_target());
        session.route_pads(target, [&](const pad::MenuKey &key) {
            ui.key(key.key, key.down, key.repeat);
        });
        if (session.gamepad && session.gamepad->connected()) return 4;
        return session.pads.connected() || target == pad::Target::Guest ? 16 : 250;
    };
    const int status = ui.run(&host);
    on_pad({});
    return status;
}

void handle(const SDL_Event &e, Session &session) {
    session.pads.handle(e);
    switch (e.type) {
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
    case SDL_EVENT_QUIT: request_quit(0, true); break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: on_key(e.key.key, e.key.down); break;
    case SDL_EVENT_MOUSE_MOTION:
        if (e.motion.state & SDL_BUTTON_RMASK) session.pads.drag(e.motion.xrel, e.motion.yrel);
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

int run(bool *user_quit) {
    std::unique_lock guard(loop.mutex);
    loop.main = std::this_thread::get_id();
    loop.ui = window_ui();
    // A worker may already be waiting in open_vulkan() when the main loop starts.
    if (loop.ui) loop.requested = true;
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
            if (!loop.quit) {
                loop.status = status;
                loop.user_quit = true;
            }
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
            if (SDL_WaitEventTimeout(&e, session.gamepad && session.gamepad->connected() ? 4 : 100)) {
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
    if (user_quit) *user_quit = loop.user_quit && !loop.status && !loop.closing;
    return loop.status;
}

const std::string &startup_executable_path() { return g_startup_exe; }

void reexec_self(const std::string &original_path, char *const *arguments) {
#ifdef _WIN32
    // A running program's file cannot be replaced on Windows.
    platform::exec(original_path, arguments);
#else
    if (executable_regular_file(original_path)) execv(original_path.c_str(), arguments);
    execv("/proc/self/exe", arguments);
#endif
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

void quit(int status) { request_quit(status, false); }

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
    if (process && process->bundle) loop.shown_title = process->bundle->title_id;
    if (loop.session) loop.session->display.set_owner(process);
    loop.redraw = true;
    loop.wake();
}

Frame flip(Process *process) {
    auto frame = open_vulkan().display.front(process);
    Frame result{};
    for (auto output : {kTv, kDrc}) {
        const auto &image = frame.images[output];
        if (image) result.images[output] = {image, frame.native[output].width, frame.native[output].height};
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
