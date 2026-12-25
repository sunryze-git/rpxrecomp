// The host's sound devices (audio.cpp).
#pragma once
#include <SDL3/SDL_audio.h>

// A stream of 16-bit stereo at 48 kHz on the playback device whose name contains `wanted`, or the default one
// for an empty name, paused. `feed` fills it when given. Null without audio.
SDL_AudioStream *audio_open_device(const char *wanted, SDL_AudioStreamCallback feed = nullptr, void *user = nullptr);
// How much the stream's device reads at once, rounded up, or 0 if unknown.
int audio_device_period_ms(SDL_AudioStream *stream);
