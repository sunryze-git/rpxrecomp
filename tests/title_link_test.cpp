// The memory a title's process shares with the window's: whole controller samples, and sound that the window
// mixes whatever the title writes.
#include "audio_output.h"
#include "title_link.h"
#include <SDL3/SDL.h>
#include <cassert>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace title_link;

void log_line(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
}
void fatal(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    _exit(3);
}
SDL_AudioStream *audio_open_device(const char *, SDL_AudioStreamCallback feed, void *user) {
    const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, 48000};
    return SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, feed, user);
}
int audio_device_period_ms(SDL_AudioStream *) { return 20; }

namespace {

std::unique_ptr<Shared> memory() {
    std::unique_ptr<Shared> shared(new Shared());
    shared->period_ms = 20;
    return shared;
}

void test_controller() {
    auto shared = memory();
    std::atomic<bool> done{false};
    std::thread writer([&] {
        for (uint32_t i = 1; i <= 200000; i++) {
            display::pad::Sample sample;
            sample.pad.buttons = i;
            sample.motion.dir.z.z = float(i);
            shared->controller.write(sample);
        }
        done = true;
    });
    display::pad::Sample got;
    while (!done) {
        shared->controller.read(got);
        assert(!got.pad.buttons || float(got.pad.buttons) == got.motion.dir.z.z);
    }
    writer.join();
    assert(shared->controller.read(got) && got.pad.buttons == 200000);

    // What the guest reads follows the window at once.
    static Shared *source;
    source = shared.get();
    display::pad::Controller controller;
    controller.follow([](display::pad::Sample &live) { source->controller.read(live); });
    assert(controller.read().pad.buttons == 200000);
    got.pad.buttons = 7;
    shared->controller.write(got);
    assert(controller.read().pad.buttons == 7);
}

void test_sound() {
    auto shared = memory();
    Mixer mixer(*shared);
    int16_t out[Mixer::kMost * 2];
    const std::vector<int16_t> loud(200, 30000), quiet(100, -5);
    auto a = Sound::open(*shared), b = Sound::open(*shared);
    assert(a && b);
    a->put(loud.data(), 100);
    b->put(quiet.data(), 50);
    assert(a->queued() == 100 && mixer.mix(out, 1000) == 0 && a->queued() == 100); // paused
    a->play(true);
    b->play(true);
    assert(mixer.mix(out, 20) == 20 && out[0] == 29995 && out[39] == 29995 && a->queued() == 80 && b->queued() == 30);
    // The shorter one ends first.
    assert(mixer.mix(out, 1000) == 80 && out[59] == 29995 && out[60] == 30000 && !a->queued() && !b->queued());
    a->put(loud.data(), 100);
    b->put(loud.data(), 100);
    assert(mixer.mix(out, 10) == 10 && out[0] == 32767);
    b->clear();
    assert(!b->queued());
    b->put(quiet.data(), 5);
    assert(b->queued() == 5 && mixer.mix(out, 10) == 10 && out[9] == 29995 && out[10] == 30000);

    // Around the end of the ring, and more than it holds.
    a->clear();
    for (int16_t round = 0; round < 500; round++) {
        const std::vector<int16_t> block(600, round);
        a->put(block.data(), 300);
        assert(mixer.mix(out, 1000) == 300 && out[0] == round && out[599] == round);
    }
    const std::vector<int16_t> much(2 * (kRingFrames + 100), 1);
    a->put(much.data(), kRingFrames + 100);
    assert(a->queued() == kRingFrames);

    // A closed stream's sound does not reach the next one.
    a->close();
    auto next = Sound::open(*shared);
    assert(next && !next->queued());
    next->play(true);
    assert(mixer.mix(out, 10) == 0);
    std::vector<Sound> rest;
    while (auto sound = Sound::open(*shared)) rest.push_back(*sound);
    assert(rest.size() == kStreams - 2);
    shared = memory();
    shared->period_ms = 0;
    assert(!Sound::open(*shared));
}

// Any numbers at all in the shared memory keep the window within its bounds.
void test_hostile() {
    auto shared = memory();
    Mixer mixer(*shared);
    std::mt19937_64 random(1);
    int16_t out[Mixer::kMost * 2];
    const auto number = [&]() -> uint64_t {
        constexpr uint64_t edges[] = {0, 1, kRingFrames, kRingFrames + 1, UINT32_MAX, UINT64_MAX, UINT64_MAX - kRingFrames, 1ull << 63};
        return random() % 2 ? edges[random() % std::size(edges)] : random();
    };
    for (int i = 0; i < 200000; i++) {
        Stream &stream = shared->streams[random() % kStreams];
        stream.state = random() % 4 ? kPlaying : uint32_t(random());
        stream.written = number();
        stream.dropped = number();
        stream.read = number();
        assert(mixer.mix(out, uint32_t(number())) <= Mixer::kMost);
    }
}

void test_processes() {
    assert(SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy") && SDL_InitSubSystem(SDL_INIT_AUDIO));
    auto window = Window::open("");
    assert(window && window->memory().period_ms == 20);
    // The title cannot take the memory away from under the window.
    assert(ftruncate(window->file(), 0) == -1 && errno == EPERM);
    display::pad::Sample sample;
    assert(window->memory().controller.read(sample) && sample.motion.dir.y.y == display::pad::Motion{}.dir.y.y);
    // Without the memory there is no window side, rather than a title that opens the devices itself.
    signal(SIGXFSZ, SIG_IGN);
    rlimit limit;
    getrlimit(RLIMIT_FSIZE, &limit);
    const rlimit small{1024, limit.rlim_max};
    setrlimit(RLIMIT_FSIZE, &small);
    assert(!Window::open(""));
    setrlimit(RLIMIT_FSIZE, &limit);
    sample.pad.buttons = 42;
    window->memory().controller.write(sample);
    const pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        setenv(kVariable, std::to_string(dup(window->file())).c_str(), 1);
        attach();
        display::pad::Sample got;
        if (!title_side || getenv(kVariable) || !title_side->controller.read(got) || got.pad.buttons != 42) _exit(1);
        title_side->rumble = 1;
        auto sound = Sound::open(*title_side);
        if (!sound) _exit(1);
        const std::vector<int16_t> tone(9600, 100);
        sound->put(tone.data(), 4800);
        sound->play(true);
        for (int i = 0; i < 200 && sound->queued(); i++) usleep(10000);
        _exit(sound->queued() ? 2 : 0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(window->memory().rumble == 1);
    window.reset();
    SDL_Quit();
}

} // namespace

int main() {
    test_controller();
    test_sound();
    test_hostile();
    test_processes();
    puts("title_link_test: ok");
}
