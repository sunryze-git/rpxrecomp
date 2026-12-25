#include "title_link.h"
#include "audio_output.h"
#include "runtime.h"
#include <SDL3/SDL.h>
#include <cstdlib>
#include <cstring>
#ifdef __linux__
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace title_link {

#ifdef __linux__
namespace {
void SDLCALL feed(void *user, SDL_AudioStream *stream, int additional, int) {
    auto &mixer = *static_cast<Mixer *>(user);
    constexpr int kFrameBytes = 2 * sizeof(int16_t);
    int16_t samples[Mixer::kMost * 2];
    for (int wanted = (additional + kFrameBytes - 1) / kFrameBytes; wanted > 0;) {
        const int count = int(mixer.mix(samples, uint32_t(wanted)));
        if (!count) return;
        SDL_PutAudioStreamData(stream, samples, count * kFrameBytes);
        wanted -= count;
    }
}
} // namespace

void attach() {
    if (const char *name = getenv("CAFE_UI_WINDOW")) {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const int connection = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (strlen(name) < sizeof address.sun_path && connection >= 0) {
            strcpy(address.sun_path, name);
            if (!connect(connection, reinterpret_cast<const sockaddr *>(&address), sizeof address)) window = connection;
        }
        if (window < 0) close(connection);
    }
    const char *text = getenv(kVariable);
    if (!text) return;
    const int file = atoi(text);
    unsetenv(kVariable);
    struct stat info;
    if (fstat(file, &info) || info.st_size != off_t(sizeof(Shared))) fatal("the window shares no memory with this process");
    void *memory = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    if (memory == MAP_FAILED) fatal("cannot map the memory the window shares: %s", strerror(errno));
    close(file);
    title_side = static_cast<Shared *>(memory);
}

std::unique_ptr<Window> Window::open(const char *device) {
    std::unique_ptr<Window> window(new Window);
    window->descriptor = memfd_create("cafe-title", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    // Sealed, since a title that shrinks the memory would crash the window.
    if (window->descriptor < 0 || ftruncate(window->descriptor, sizeof(Shared)) ||
        fcntl(window->descriptor, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL)) {
        log_line("cannot share memory with a title: %s", strerror(errno));
        return nullptr;
    }
    void *memory = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED, window->descriptor, 0);
    if (memory == MAP_FAILED) {
        log_line("cannot share memory with a title: %s", strerror(errno));
        return nullptr;
    }
    window->shared = static_cast<Shared *>(memory);
    window->shared->controller.write({});
    window->mixer = std::make_unique<Mixer>(*window->shared);
    window->stream = audio_open_device(device, feed, window->mixer.get());
    if (window->stream) {
        window->shared->period_ms = uint32_t(std::max(1, audio_device_period_ms(window->stream)));
        if (!SDL_ResumeAudioStreamDevice(window->stream)) log_line("cannot start audio playback: %s", SDL_GetError());
    }
    return window;
}

Window::~Window() {
    // Waits for the callback.
    if (stream) SDL_DestroyAudioStream(stream);
    if (shared) munmap(shared, sizeof(Shared));
    if (descriptor >= 0) close(descriptor);
}
#else
void attach() {}
std::unique_ptr<Window> Window::open(const char *) { return nullptr; }
Window::~Window() = default;
#endif

} // namespace title_link
