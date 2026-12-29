// Host services shared by the offscreen renderer tests.
#pragma once
#include "process_stubs.h"
#include <cstdarg>

namespace {
std::vector<Process *> procs;
}

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
InputState g_input;
const std::vector<Process *> &processes() { return procs; }
void audio_prepare_output(const char *) {}
void audio_release_output() {}
void audio_set_volume(float) {}
void audio_set_device_volume(int, float) {}
void audio_set_latency(int) {}
void audio_set_resampler(int) {}
void audio_set_routing(int) {}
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
