#include "display.h"
#include "gx2_frame_stats.h"
#include "display_controls.h"
#include "frontend.h"
#include "gx2_vk_display.h"
#include "gx2_vk_debug.h"
#include "gx2_vk_scale.h"
#include "kernel.h"
#include "mods.h"
#include "platform.h"
#include "runtime.h"
#include "swkbd.h"
#include "title_link.h"
#include <algorithm>
#include <condition_variable>
#include <exception>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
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

void follow_screen(SDL_Window *window) {
    const auto *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
    guest_clock::set_screen_rate(mode ? mode->refresh_rate : 0);
}

// The variables set from the user's saved engine settings, which a restart takes back out so that a
// setting turned off since does not linger in the inherited environment.
std::vector<std::string> &exported_variables() {
    static std::vector<std::string> names;
    return names;
}

void export_variable(const char *name, const char *value) {
    if (std::getenv(name)) return; // set by hand: that wins
    setenv(name, value, 1);
    exported_variables().push_back(name);
}

// Construct and destroy all SDL window and WSI objects on the thread running display::run.
struct Session {
    Window window;
    Device device;
    Recorder presenter{device};
    Display display{device, presenter, window.get()};
    // The lock refuses controllers to a headless run, and SDL would look for them again on every pass.
    pad::Gamepads pads{!title_link::title_side && !offscreen()};
    // The title that runs in a process of its own, in the window's.
    std::unique_ptr<title_link::Window> title;
    pad::Router router;
    pad::SharedTuning tuning;
    std::vector<uint8_t> captured;
    std::vector<pad::Gamepads::Info> controllers;
    std::vector<CafeUiController> controllers_ui;
    std::string setup_mapping;

    Session(Diagnostics &diagnostics, const CafeFrontend *ui, Options opts)
        : window(ui ? Window(nullptr, SDL_DestroyWindow) : open_window()),
          device(window.get(), std::move(opts), diagnostics) {
        if (window) follow_screen(window.get());
    }
    static Options options(const CafeFrontend *ui) {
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
        const auto [menu, guest] = pads.states(target, tuned);
        auto state = router.update(menu, guest, target, SDL_GetTicks(), keys);
        auto motion = pads.motion(state, tuned.motion, target == pad::Target::Guest, SDL_GetTicksNS());
        on_pad(state, motion);
        if (title) title->memory().controller.write({state, motion});
        pads.rumble(target == pad::Target::Guest && (title ? title->memory().rumble != 0 : g_input.rumble.on()));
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
    std::weak_ptr<swkbd::Input> keyboard;
    // The running title, read by the interface from its own thread.
    std::atomic<uint64_t> shown_title{0};
    // The title compile_title waits for, and the interface's answer.
    uint64_t wanted_title{};
    std::optional<kernel::Compiled> compiled;
    const CafeFrontend *ui{};
    const char *version{};
    Library library;
    // The list the interface got from its last rescan.
    std::vector<Title> rescanned;
    std::vector<CafeUiTitle> rescanned_ui;
    std::vector<Bundle> bundles;
    std::vector<CafeUiBundle> bundles_ui;
    Diagnostics diagnostics;
    std::unique_ptr<Session> session;
    std::function<void(Device &)> on_device;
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

uint64_t text_form() {
    std::lock_guard guard(loop.mutex);
    auto input = loop.keyboard.lock();
    return input ? input->id() : 0;
}

void character(uint64_t form, uint32_t key) {
    std::lock_guard guard(loop.mutex);
    if (auto input = loop.keyboard.lock()) input->post(form, key);
}

// The library's start has nobody waiting in open_vulkan() to report this. Its window needs Vulkan, and
// opened from a file manager nobody sees stderr, so SDL shows the message.
void report_start_failure() {
    std::string reason = "unknown error";
    try {
        std::rethrow_exception(loop.failure);
    } catch (const std::exception &e) {
        reason = e.what();
    } catch (...) {
    }
    fprintf(stderr, "fatal [host]: Cafe could not start Vulkan: %s\n", reason.c_str());
    // The library shows the line above for a title that it started.
    if (!loop.library.launch || std::getenv("CAFE_UI_WINDOW")) return;
    const std::string message = "Cafe needs a graphics card with Vulkan 1.2 and a driver for it. Install or update "
                                "your graphics driver, then open Cafe again.\n\nVulkan did not start: " + reason;
    if (!SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Cafe", message.c_str(), nullptr))
        fprintf(stderr, "cafe: cannot show the message: %s\n", SDL_GetError());
}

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
    else if (name == "screen.hz") guest_clock::set_screen_rate(value);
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
    else if (name == "graphics.rendererMode")
        gx2::vk::set_renderer_mode(value == 1 ? gx2::vk::RendererMode::Performance : gx2::vk::RendererMode::Accurate);
    else if (name == "stylus") g_stylus = value == 1;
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

// The controllers as the settings show them.
void list_controllers(Session &session) {
    static_assert(pad::kOutputCount == CAFE_UI_OUTPUTS && pad::kSources == CAFE_UI_SOURCES);
    session.controllers = session.pads.list(session.tuning.load());
    session.controllers_ui.clear();
    for (const auto &pad : session.controllers) {
        CafeUiController out{};
        out.id = pad.id;
        out.name = pad.name.c_str();
        out.model = pad.model.c_str();
        out.guid = pad.guid.c_str();
        out.ready = pad.ready;
        out.rumble = pad.rumble;
        out.charging = pad.charging;
        out.battery = pad.battery;
        out.held = pad.held;
        std::ranges::copy(pad.sources, out.sources);
        std::ranges::copy(pad.defaults, out.defaults);
        for (size_t i = 0; i < pad::kOutputCount; i++)
            if (pad.guest.buttons & pad::kOutputs[i].button) out.pressed |= 1u << i;
        out.left_x = pad.axes[SDL_GAMEPAD_AXIS_LEFTX];
        out.left_y = -pad.axes[SDL_GAMEPAD_AXIS_LEFTY];
        out.right_x = pad.axes[SDL_GAMEPAD_AXIS_RIGHTX];
        out.right_y = -pad.axes[SDL_GAMEPAD_AXIS_RIGHTY];
        out.left_trigger = pad.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER];
        out.right_trigger = pad.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER];
        session.controllers_ui.push_back(out);
    }
}

bool setup_controller(Session &session, CafeUiSetupAction action, uint32_t id, CafeUiSetup &out) {
    auto &pads = session.pads;
    if (action == CAFE_UI_SETUP_BEGIN && !pads.begin_setup(id)) return false;
    if (action == CAFE_UI_SETUP_END) pads.end_setup();
    pad::Setup *setup = pads.poll_setup();
    if (!setup) return false;
    if (action == CAFE_UI_SETUP_SKIP) setup->skip();
    if (action == CAFE_UI_SETUP_BACK) setup->back();
    session.setup_mapping = setup->done() ? pads.setup_mapping() : "";
    out = {uint32_t(setup->step()), uint32_t(pad::Setup::kStepCount), setup->done() ? "" : pad::Setup::kSteps[setup->step()],
           session.setup_mapping.c_str()};
    return true;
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

// Milliseconds between two looks at the controllers for a title in another process.
constexpr int kControllerPoll = 4;

int run_ui(Session &session, const CafeFrontend &ui, const Library &library) {
    std::vector<CafeUiTitle> titles;
    for (const auto &title : library.titles) titles.push_back({title.id, title.meta.c_str(), title.name.c_str()});
    CafeUiHost host{};
    host.performance = [](bool show, CafeUiPerformance *out) { frame_stats.poll(show, *out); };
    host.library.titles = titles.data();
    host.library.title_count = uint32_t(titles.size());
    if (library.rescan) host.library.rescan = [](void *, const CafeUiTitle **list, uint32_t *count) {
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
    if (library.bundles) host.library.bundles = [](void *, const CafeUiBundle **list, uint32_t *count) {
        std::function<std::vector<Bundle>()> read;
        {
            std::lock_guard guard(loop.mutex);
            read = loop.library.bundles;
        }
        auto bundles = read();
        std::lock_guard guard(loop.mutex);
        loop.bundles = std::move(bundles);
        loop.bundles_ui.clear();
        for (const auto &bundle : loop.bundles)
            loop.bundles_ui.push_back({CafeUiBundleKind(bundle.kind), bundle.id, bundle.path.c_str(), bundle.problem.c_str()});
        *list = loop.bundles_ui.data();
        *count = uint32_t(loop.bundles_ui.size());
    };
    host.version = loop.version;
    host.bundle = library.bundle.c_str();
    host.isolation_problem = library.isolation_problem.c_str();
    host.library.build_id = library.build_id;
    host.library.iosu_build_id = library.iosu_build_id;
    if (library.launch) host.launch = [](void *, uint64_t id) {
        std::lock_guard guard(loop.mutex);
        if (loop.library.launch) loop.library.launch(id);
    };
    host.setting = [](void *user, const char *key, double value) {
        apply_setting(*static_cast<Session *>(user), key, value);
        frame_ready();
    };
    host.text = [](void *user, const char *key, const char *value) {
        auto &pads = static_cast<Session *>(user)->pads;
        constexpr std::string_view profile = "pad.profile.";
        const std::string_view name = key;
        if (name.starts_with(profile)) pads.set_profile(name.substr(profile.size()), value);
        else if (name == "pad.mapping" && !pads.add_mapping(value)) log_line("Cannot use a controller's saved layout: %s", SDL_GetError());
    };
    host.controllers = [](void *user, const CafeUiController **list, uint32_t *count) {
        auto &session = *static_cast<Session *>(user);
        list_controllers(session);
        *list = session.controllers_ui.data();
        *count = uint32_t(session.controllers_ui.size());
    };
    host.open_title = [](void *user, const char *audio_device, int *file) {
        auto &title = static_cast<Session *>(user)->title;
        title.reset();
        title = title_link::Window::open(audio_device);
        *file = title ? title->file() : -1;
        return title || !title_link::kWindowOwnsDevices;
    };
    host.close_title = [](void *user) { static_cast<Session *>(user)->title.reset(); };
    host.test_rumble = [](void *user, uint32_t id) { static_cast<Session *>(user)->pads.test_rumble(id); };
    host.controller_setup = [](void *user, CafeUiSetupAction action, uint32_t id, CafeUiSetup *out) {
        return setup_controller(*static_cast<Session *>(user), action, id, *out);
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
    host.compiled = [](void *, uint64_t id, CafeUiCompiled outcome) {
        std::lock_guard guard(loop.mutex);
        // Late, or for another title.
        if (!id || id != loop.wanted_title) return;
        loop.compiled = outcome == CAFE_UI_COMPILED      ? kernel::Compiled::Yes
                        : outcome == CAFE_UI_NOT_OFFERED ? kernel::Compiled::NotOffered
                                                         : kernel::Compiled::No;
        loop.wake();
    };
    host.library.user = host.user = &session;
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
    host.text_form = [](void *) { return text_form(); };
    host.character = [](void *, uint64_t form, uint32_t key) { character(form, key); };
    host.key = [](void *, int key, int latin, uint32_t position, bool down) {
        if (down && text_form()) return; // the window may not have heard about the form yet
        const bool taken = position && mods::dispatch_input(loop.shown_title, {RECOMP_MOD_KEY, position, down, 0, 0});
        if (!taken || !down) on_qt_key(key, down, latin);
    };
    host.mouse = [](void *user, const CafeUiMouse *mouse) {
        RecompModInput input{0, mouse->button, mouse->down, mouse->x, mouse->y};
        switch (mouse->kind) {
        case CAFE_UI_MOUSE_BUTTON: input.type = RECOMP_MOD_MOUSE_BUTTON; break;
        case CAFE_UI_MOUSE_MOVE: input.type = RECOMP_MOD_MOUSE_MOVE; break;
        case CAFE_UI_MOUSE_POSITION:
            input.type = RECOMP_MOD_MOUSE_POSITION;
            if (!tv_position(static_cast<Session *>(user)->display.layout_for(mouse->screens), input.x, input.y,
                             mouse->width, mouse->height)) return;
            break;
        case CAFE_UI_MOUSE_WHEEL: input.type = RECOMP_MOD_MOUSE_WHEEL; break;
        case CAFE_UI_MOUSE_CAPTURED: input.type = RECOMP_MOD_MOUSE_CAPTURED; break;
        default: return;
        }
        mods::dispatch_input(loop.shown_title, input);
    };
    host.wants_mouse = [](void *) { return mods::wants_mouse(loop.shown_title); };
    host.aim = [](void *user, float dx, float dy) { static_cast<Session *>(user)->pads.drag(dx, dy); };
    host.pointer = [](void *user, uint32_t screens, float x, float y, float width, float height, bool pressed) {
        on_pointer(static_cast<Session *>(user)->display.layout_for(screens), x, y, width, height, pressed);
    };
    host.poll_events = [](void *user) {
        auto &session = *static_cast<Session *>(user);
        mods::show_title(loop.shown_title);
        SDL_Event event;
        for (unsigned i = 0; i < 256 && SDL_PollEvent(&event); ++i) {
            if (event.type == SDL_EVENT_QUIT) {
                request_quit(0, true);
                return 0;
            }
            session.pads.handle(event);
        }
        // The window's process hands over the controllers and asks for their rumble as often.
        if (title_link::title_side) {
            title_link::title_side->rumble = g_input.rumble.on();
            return kControllerPoll;
        }
        const auto &ui = *loop.ui;
        const auto target = pad::Target(ui.input_target());
        session.route_pads(target, [&](const pad::MenuKey &key) {
            ui.key(key.key, key.down, key.repeat);
        });
        if (session.title && target == pad::Target::Guest) return kControllerPoll;
        return session.pads.connected() || target == pad::Target::Guest ? 16 : 250;
    };
    if (title_link::title_side) {
        // For SIGTERM, which SDL turns into an event.
        if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) log_line("SDL has no events: %s", SDL_GetError());
        g_input.controller.follow([](pad::Sample &live) { title_link::title_side->controller.read(live); });
    }
    const int status = ui.run(&host);
    on_pad({});
    return status;
}

void handle(const SDL_Event &e, Session &session) {
    session.pads.handle(e);
    switch (e.type) {
    case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
    case SDL_EVENT_QUIT: request_quit(0, true); break;
    case SDL_EVENT_TEXT_INPUT:
        if (const auto form = text_form()) {
            const char *text = e.text.text;
            while (uint32_t key = SDL_StepUTF8(&text, nullptr))
                if (key >= 0x20) character(form, key);
        }
        break;
    case SDL_EVENT_KEY_DOWN:
        if (const auto form = text_form()) {
            if (e.key.key == SDLK_BACKSPACE) character(form, '\b');
            if (!e.key.repeat && (e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER)) character(form, '\r');
            if (!e.key.repeat && e.key.key == SDLK_ESCAPE) character(form, 0x1b);
        } else if (!e.key.repeat) on_key(e.key.key, true);
        break;
    case SDL_EVENT_KEY_UP: on_key(e.key.key, false); break;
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
    case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
    case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
        if (session.window) follow_screen(session.window.get());
        break;
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: frame_ready(); break;
    }
}
}

bool set_frontend(const CafeFrontend *frontend, const char *version) {
    const char *choice = std::getenv("CAFE_UI");
    if (!frontend || (choice && std::string_view(choice) == "sdl") || offscreen()) return false;
    frontend->environment(export_variable);
    loop.ui = frontend;
    loop.version = version;
    return true;
}

bool offscreen() {
    const char *driver = std::getenv("SDL_VIDEO_DRIVER");
    if (!driver) driver = std::getenv("SDL_VIDEODRIVER");
    return driver && std::string_view(driver) == "offscreen";
}

void set_library(Library library) {
    std::lock_guard guard(loop.mutex);
    loop.library = std::move(library);
}

Graphics open_vulkan(std::function<void(Device &)> on_device) {
    std::unique_lock guard(loop.mutex);
    if (loop.session) return {loop.session->device, loop.session->display};
    if (!loop.requested) loop.on_device = std::move(on_device);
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
    // A worker may already be waiting in open_vulkan() when the main loop starts.
    if (loop.ui) loop.requested = true;
    while (!loop.quit && !loop.closing) {
        if (loop.requested && !loop.session) {
            try {
                const CafeFrontend *ui = loop.ui;
                auto options = Session::options(ui);
                options.on_device = std::move(loop.on_device);
                if (!options.on_device) options.on_device = std::move(loop.library.on_device);
                loop.session = std::make_unique<Session>(loop.diagnostics, ui, std::move(options));
                loop.session->display.set_owner(loop.owner);
                if (!loop.ui) {
                    loop.wake_event = SDL_RegisterEvents(1);
                    if (!loop.wake_event) throw std::runtime_error(SDL_GetError());
                }
            } catch (...) {
                loop.failure = std::current_exception();
                loop.status = 1;
                if (loop.ui) report_start_failure();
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
            if (const bool typing = session.window && text_form();
                session.window && SDL_TextInputActive(session.window.get()) != typing) {
                if (typing) {
                    g_input.buttons = 0;
                    SDL_StartTextInput(session.window.get());
                } else SDL_StopTextInput(session.window.get());
            }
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
void leave() { request_quit(0, true); }

void missing_title(uint64_t title, bool home_pressed) {
    std::lock_guard guard(loop.mutex);
    if (loop.ui) loop.ui->missing_title(title, home_pressed);
}

kernel::Compiled compile_title(uint64_t title) {
    std::unique_lock guard(loop.mutex);
    if (loop.quit) return kernel::Compiled::Stopped;
    if (!loop.ui || !loop.ui->compile_title(title)) return kernel::Compiled::NotOffered;
    loop.compiled.reset();
    loop.wanted_title = title;
    loop.changed.wait(guard, [] { return loop.quit || loop.compiled; });
    loop.wanted_title = 0;
    return loop.quit ? kernel::Compiled::Stopped : *loop.compiled;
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

void set_owner(Process *process, uint64_t title) {
    std::lock_guard guard(loop.mutex);
    loop.owner = process;
    loop.keyboard = process ? process->keyboard : nullptr;
    loop.shown_title = title;
    if (loop.session) loop.session->display.set_owner(process);
    loop.redraw = true;
    loop.wake();
}

void reset_front(Process *process) { open_vulkan().display.reset_front(process); }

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
