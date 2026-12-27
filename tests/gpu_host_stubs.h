// Host services shared by the offscreen renderer tests.
#pragma once
#include "audio_output.h"
#include "process_stubs.h"
#include <cstdarg>

namespace {
std::vector<Process *> procs;
}

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
InputState g_input;
const std::vector<Process *> &processes() { return procs; }
void audio_set_volume(float) {}
void audio_set_device_volume(int, float) {}
void audio_set_latency(int) {}
void audio_set_resampler(int) {}
void audio_set_routing(int) {}
SDL_AudioStream *audio_open_device(const char *, SDL_AudioStreamCallback, void *) { return nullptr; }
int audio_device_period_ms(SDL_AudioStream *) { return 0; }
void guest_set_paused(bool) {}
uint64_t guest_pause_generation() { return 0; }

void fatal(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::abort();
}
void log_line(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::fputc('\n', stderr);
}
