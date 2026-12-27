// Host test of the window's main thread with SDL's offscreen video driver and a real GPU device:
// injected SDL events reach the GamePad input and a quit event (what closing the window sends)
// ends the run; scan buffers flip as a double buffer; the shown process follows the display owner
// and the system scan buffers. With the argument "stop", checks that an exit on another thread
// stops the main thread's use of SDL.
//
#include "audio_output.h"
#include "display.h"
#include "display_controls.h"
#include "gx2_vk_display.h"
#include "runtime.h"
#include "swkbd.h"
#include <chrono>
#include <cstdarg>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

InputState g_input;
Process::Process(bool) {}
Process::~Process() = default;
void audio_set_volume(float) {}
void audio_set_device_volume(int, float) {}
void audio_set_latency(int) {}
void audio_set_resampler(int) {}
void audio_set_routing(int) {}
SDL_AudioStream *audio_open_device(const char *, SDL_AudioStreamCallback, void *) { return nullptr; }
int audio_device_period_ms(SDL_AudioStream *) { return 0; }
void guest_set_paused(bool) {}
void log_line(const char *format, ...) {
    va_list args;
    va_start(args,format);
    vfprintf(stderr,format,args);
    va_end(args);
    fputc('\n',stderr);
}
void fatal(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    _exit(1);
}

namespace {

int g_failures = 0;
#define CHECK(condition)                                                    \
    do {                                                                    \
        if (!(condition)) {                                                 \
            fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #condition); \
            g_failures++;                                                   \
        }                                                                   \
    } while (0)

Process menu_process, app_process;
Process *const menu = &menu_process, *const app = &app_process;

void test_selection() {
    constexpr uint64_t root = 1, menu = 2, app = 3;
    display::Selection selection;
    CHECK(!selection.shown());
    CHECK(selection.flipped(root, true)); // the first process that flips owns the display
    CHECK(!selection.flipped(menu, true));
    selection.set_owner(menu);
    CHECK(selection.shown() == root); // the last frame stays until the new owner's first flip
    CHECK(selection.flipped(root, true));
    // A flip that copied nothing to a scan buffer shows no new frame.
    CHECK(!selection.flipped(menu, false) && selection.shown() == root);
    CHECK(selection.flipped(menu, true) && selection.shown() == menu);
    CHECK(!selection.flipped(root, true));
    // Root takes the foreground without drawing, then gives it to the app: the menu's frame stays.
    selection.set_owner(root);
    selection.set_owner(app);
    CHECK(selection.shown() == menu);
    CHECK(!selection.flipped(root, true) && selection.shown() == menu);
    CHECK(selection.flipped(app, true) && selection.shown() == app);
    CHECK(!selection.flipped(menu, true));
}

// The old scan stays visible until a replacement at the same address supplies its own frame.
void test_reused_process(gx2::vk::Device &device) {
    using namespace gx2::vk;
    Recorder presenter(device), guest(device);
    Display display(device, presenter, nullptr);
    std::optional<Process> title(std::in_place);
    auto source = std::make_shared<Image>(device, VkExtent2D{32, 32});
    guest.clear(source, {1, 0, 0, 1});
    ImagePtr old;
    {
        Display::Producer scans(display, guest, *title);
        scans.copy_scan(display::kTv, source);
        old = scans.flip().images[display::kTv];
    }
    title.emplace();
    display.set_owner(&*title);
    Display::Producer next(display, guest, *title);
    CHECK(!next.flip().images[display::kTv]);
    CHECK(old && display.snapshot().images[display::kTv] == old);
    next.copy_scan(display::kTv, source);
    CHECK(next.flip().images[display::kTv] != old);
    CHECK(display.snapshot().images[display::kTv] != old);
}

void test_scan_buffers(display::Graphics graphics) {
    using namespace gx2::vk;
    Recorder recorder(graphics.device);
    Display::Producer scans(graphics.display,recorder,*app);
    display::Frame frame = display::flip(app);
    CHECK(!frame.images[display::kTv].texture && !frame.images[display::kDrc].texture);
    auto first_source = std::make_shared<Image>(graphics.device,VkExtent2D{64,32});
    recorder.clear(first_source,{1,0,0,1});
    scans.copy_scan(display::kTv,first_source);
    scans.copy_scan(display::kTv,first_source);
    auto first = scans.flip().images[display::kTv];
    frame = display::flip(app);
    CHECK(frame.images[display::kTv].texture == first && frame.images[display::kTv].width == 64 &&
          frame.images[display::kTv].height == 32);
    CHECK(!frame.images[display::kDrc].texture);
    recorder.clear(first_source,{0,1,0,1});
    scans.copy_scan(display::kTv,first_source);
    auto second = scans.flip().images[display::kTv];
    CHECK(second && second != first);
    CHECK(display::flip(app).images[display::kTv].texture == second);
    CHECK(recorder.readback(first)[0] == 255 && recorder.readback(second)[1] == 255);
    // A frame without a copy keeps showing the last one.
    CHECK(scans.flip().images[display::kTv] == second);
    auto smaller = std::make_shared<Image>(graphics.device,VkExtent2D{32,32});
    recorder.clear(smaller,{0,0,1,1});
    scans.copy_scan(display::kTv,smaller);
    CHECK(display::flip(app).images[display::kTv].width == 64);
    CHECK(scans.flip().images[display::kTv]->extent.width == 32);
}

void test_ui_frames(gx2::vk::Device &device) {
    using namespace gx2::vk;
    Recorder presenter(device), guest(device);
    Display display(device, presenter, nullptr);
    Display::Producer scans(display, guest, *app);
    constexpr VkExtent2D extent{120, 60};
    CHECK(!display.ui_frame(3, extent));
    auto source = std::make_shared<Image>(device, VkExtent2D{32, 32});
    guest.clear(source, {1, 0, 0, 1});
    scans.copy_scan(display::kTv, source);
    scans.copy_scan(display::kDrc, source);
    scans.flip();
    auto first = display.ui_frame(3, extent);
    CHECK(first && presenter.take_activity().submissions == 1);
    // Scene updates while the guest is paused, then a flip with no new scan copy.
    for (int i = 0; i < 120; ++i) CHECK(display.ui_frame(3, extent) == first);
    scans.flip();
    CHECK(display.ui_frame(3, extent) == first && presenter.take_activity().submissions == 0);
    auto pad = display.ui_frame(2, extent);
    CHECK(pad && pad != first);
    scans.copy_scan(display::kTv, source);
    scans.flip();
    CHECK(display.ui_frame(2, extent) == pad);
    CHECK(display.ui_frame(3, extent) != first && presenter.take_activity().submissions == 2);
    display.set_filter(display::Filter::Nearest);
    pad = display.ui_frame(2, extent);
    display.ui_frame(3, extent);
    display.set_arrangement(display::Arrangement::Stacked);
    display.ui_frame(3, extent);
    display.swap_screen_order(true);
    display.ui_frame(3, extent);
    display.set_gamepad_scale(0.5);
    display.ui_frame(3, extent);
    CHECK(display.ui_frame(2, extent) == pad);
    CHECK(presenter.take_activity().submissions == 5);
    display.show_gamepad(false);
    display.ui_frame(3, extent);
    CHECK(!display.layout_for(3).drc.w);
    scans.copy_scan(display::kDrc, source);
    scans.flip();
    display.ui_frame(3, extent);
    CHECK(presenter.take_activity().submissions == 1);
    for (uint32_t i = 1; i <= 8; ++i) {
        const VkExtent2D resized{extent.width + i, extent.height};
        auto image = display.ui_frame(3, resized);
        CHECK(image && display.ui_frame(3, resized) == image);
    }
    CHECK(presenter.take_activity().submissions == 8);
}

// After test_scan_buffers: the app shows a 32x32 TV frame and no GamePad frame.
void test_saved_frames() {
    CHECK(!display::saved_frame(display::kTv, display::kSavedA).texture);
    CHECK(!display::save_frame(menu, display::kTv, display::kSavedA, 1280, 720));
    CHECK(!display::save_frame(app, display::kDrc, display::kSavedA, 1280, 720));
    // Scaled down to fit, keeping its shape.
    CHECK(display::save_frame(app, display::kTv, display::kSavedA, 16, 720));
    display::Image saved = display::saved_frame(display::kTv, display::kSavedA);
    CHECK(saved.texture && saved.width == 16 && saved.height == 16);
    CHECK(!display::saved_frame(display::kTv, display::kSavedB).texture);
    display::reset_saved_frame(display::kTv, display::kSavedA);
    CHECK(!display::saved_frame(display::kTv, display::kSavedA).texture);
}

void push(const SDL_Event &event) {
    SDL_Event copy = event;
    CHECK(SDL_PushEvent(&copy));
}

void push_key(SDL_Keycode key, bool down) {
    SDL_Event event{};
    event.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    event.key.key = key;
    event.key.down = down;
    push(event);
}

bool buttons_become(uint32_t buttons) {
    for (int n = 0; n < 200; n++) {
        if (g_input.buttons == buttons) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// The stylus in a window that shows the GamePad alone, and in one that shows only the TV.
void test_pointer() {
    const auto gamepad = display::screen_layout({0, 0}, {854, 480}, 1000, 500, 1.0f);
    display::on_pointer(gamepad, 500, 250, 1000, 500, true);
    CHECK(g_input.touched && std::abs(g_input.touch_x - 640) <= 2 && std::abs(g_input.touch_y - 360) <= 2);
    display::on_pointer(gamepad, 10, 10, 1000, 500, true); // in the bars beside the picture
    CHECK(!g_input.touched);
    const auto tv = display::screen_layout({1280, 720}, {0, 0}, 1000, 500, 1.0f);
    display::on_pointer(tv, 500, 250, 1000, 500, true);
    CHECK(!g_input.touched);
}

// The mouse as mods get it: a place in the TV picture, from 0 to 1, and nothing beside it.
void test_tv_position() {
    const auto both = display::screen_layout({1280, 720}, {854, 480}, 1000, 500, 1.0f);
    const auto &tv = both.tv;
    float x = (tv.x + tv.w / 2.0f) / 2, y = (tv.y + tv.h / 4.0f) / 2; // a window with two pixels to a unit
    CHECK(display::tv_position(both, x, y, 500, 250) && std::abs(x - 0.5f) < 0.01f && std::abs(y - 0.25f) < 0.01f);
    x = both.drc.x + both.drc.w / 2.0f, y = both.drc.y + both.drc.h / 2.0f;
    CHECK(!display::tv_position(both, x, y, 1000, 500));
    const auto gamepad = display::screen_layout({0, 0}, {854, 480}, 1000, 500, 1.0f);
    x = 500, y = 250;
    CHECK(!display::tv_position(gamepad, x, y, 1000, 500));
    CHECK(!display::tv_position(both, x, y, 0, 0));
}

// The Qt keys of the application window: the defaults, a rebinding, and the stylus switched off.
void test_bindings() {
    g_input.buttons = 0;
    display::on_qt_key(0x5a, true); // Z
    display::on_qt_key(0x01000005, true); // the keypad's Enter is Return
    CHECK(g_input.buttons == (0x8000 | 0x0008));
    display::on_qt_key(0x5a, false);
    display::on_qt_key(0x01000005, false);
    CHECK(g_input.buttons == 0);

    CHECK(display::g_keys.set("a", 0x4d) == display::KeyBindings::Result::Changed); // M
    CHECK(display::g_keys.set("a", 0x4d) == display::KeyBindings::Result::Same);
    display::on_qt_key(0x5a, true);
    CHECK(g_input.buttons == 0); // Z no longer presses anything
    display::on_qt_key(0x4d, true);
    CHECK(g_input.buttons == 0x8000);
    display::on_qt_key(0x4d, false);
    display::on_qt_key(0x45, true);
    CHECK(g_input.buttons == 0x0080);
    display::on_qt_key(0x45, false);
    // A key that is bound as it is wins over its Latin meaning, here the Russian letter on E.
    display::on_qt_key(0x423, true, 0x45);
    CHECK(g_input.buttons == 0x0080);
    display::on_qt_key(0x423, false, 0x45);
    display::g_keys.set("b", 0x423);
    display::on_qt_key(0x423, true, 0x45);
    CHECK(g_input.buttons == 0x4000);
    display::on_qt_key(0x423, false, 0x45);
    CHECK(g_input.buttons == 0);
    CHECK(display::g_keys.set("nothing", 1) == display::KeyBindings::Result::Unknown);
    CHECK(display::g_keys.set("zl", 0) == display::KeyBindings::Result::Changed); // unbinding leaves key 0 pressing nothing
    display::on_qt_key(0, true);
    CHECK(g_input.buttons == 0);
    display::g_keys.reset();
    display::on_qt_key(0x5a, true);
    CHECK(g_input.buttons == 0x8000);
    display::on_qt_key(0x5a, false);

    display::g_stylus = false;
    const auto gamepad = display::screen_layout({0, 0}, {854, 480}, 1000, 500, 1.0f);
    display::on_pointer(gamepad, 500, 250, 1000, 500, true);
    CHECK(!g_input.touched);
    display::g_stylus = true;
    display::on_pointer(gamepad, 500, 250, 1000, 500, true);
    CHECK(g_input.touched);
    display::on_pointer(gamepad, 0, 0, 0, 0, false);
    CHECK(!g_input.touched);
}

void test_events() {
    push_key(SDLK_Z, true);
    CHECK(buttons_become(0x8000));
    push_key(SDLK_RETURN, true);
    CHECK(buttons_become(0x8008));
    push_key(SDLK_Z, false);
    push_key(SDLK_RETURN, false);
    CHECK(buttons_become(0));
    app->keyboard = std::make_shared<swkbd::Input>();
    app->keyboard->open();
    display::set_owner(app, 1);
    push_key(SDLK_Z, true);
    SDL_Event text{};
    text.type = SDL_EVENT_TEXT_INPUT;
    text.text.text = "я😀";
    push(text);
    push_key(SDLK_BACKSPACE, true);
    push_key(SDLK_RETURN, true);
    push_key(SDLK_ESCAPE, true);
    SDL_Event quit{};
    quit.type = SDL_EVENT_QUIT;
    push(quit);
}

void test_reexec() {
    namespace fs = std::filesystem;
    const std::string self = display::startup_executable_path();
    CHECK(!self.empty() && self[0] == '/');
    const fs::path dir = fs::temp_directory_path() / ("cafe-reexec-test-" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    auto run_case = [&](const char *mode) {
        const fs::path copy = dir / "app";
        fs::remove(copy);
        fs::copy_file(self, copy);
        chmod(copy.c_str(), 0755);
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (pid == 0) {
            std::string prog = copy.string(), arg = mode;
            char *argv[] = {prog.data(), arg.data(), nullptr};
            execv(prog.c_str(), argv);
            _exit(99);
        }
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
        CHECK(WIFEXITED(status));
        return WEXITSTATUS(status);
    };
    CHECK(run_case("reexec-replaced") == 42);
    CHECK(run_case("reexec-deleted") == 43);
    fs::remove_all(dir);
}

} // namespace

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "reexec-fallback")) return 43;
    if (argc == 2 && (!strcmp(argv[1], "reexec-replaced") || !strcmp(argv[1], "reexec-deleted"))) {
        const std::string path = display::startup_executable_path();
        if (!strcmp(argv[1], "reexec-replaced")) {
            const std::string next = path + ".new";
            {
                std::ofstream out(next);
                out << "#!/bin/sh\nexit 42\n";
            }
            chmod(next.c_str(), 0755);
            if (rename(next.c_str(), path.c_str()) != 0) return 91;
            char *args[] = {argv[0], nullptr};
            display::reexec_self(path, args);
            return 92;
        }
        if (unlink(path.c_str()) != 0) return 93;
        char fallback[] = "reexec-fallback";
        char *args[] = {argv[0], fallback, nullptr};
        display::reexec_self(path, args);
        return 94;
    }
    setenv("SDL_VIDEO_DRIVER", "offscreen", 1);
    bool stop = argc > 1 && !strcmp(argv[1], "stop");
    test_selection();
    test_pointer();
    test_tv_position();
    test_bindings();
    if (!stop) test_reexec();
    std::thread worker([stop] {
        auto graphics = display::open_vulkan();
        if (stop) {
            auto begin = std::chrono::steady_clock::now();
            display::stop();
            CHECK(std::chrono::steady_clock::now() - begin < std::chrono::milliseconds(500));
            return;
        }
        test_scan_buffers(graphics);
        test_saved_frames();
        test_reused_process(graphics.device);
        test_ui_frames(graphics.device);
        test_events();
    });
    bool user_quit = false;
    int status = display::run(&user_quit);
    worker.join();
    CHECK(status == 0);
    CHECK(user_quit == !stop);
    if (!stop) {
        CHECK(!g_input.buttons);
        CHECK(app->keyboard->take() == U"я😀\b\r\x1b");
    }
    display::close();
    CHECK(display::validation_results().clean());
    fprintf(stderr, "display_test: %s\n", g_failures ? "FAILED" : "ok");
    return g_failures ? 1 : 0;
}
