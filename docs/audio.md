# AX audio

[Architecture](architecture.md) / [Title transitions](system.md#launching-titles)

AX, the Wii U audio mixer, processes 3 ms of sound at a time.

| Property | Value |
|---|---|
| Audio frame at 32 kHz | 96 samples per channel |
| Audio frame at 48 kHz | 144 samples per channel |
| SDL output stream | 48 kHz stereo |

For a 32 kHz mix, the host upsamples each channel to 144 samples before playback.

![Voices mix into separate TV and GamePad buses. After effects and final mixing, both devices feed one 48 kHz stereo stream.](audio-frame.svg)

## Inside a frame

1. The program's app-frame callbacks run. The mix of the same frame uses what they start, change
   or remove, including a final-mix callback. A program that renders sound in software when a
   callback wakes it has until the next frame to finish.
2. `mix_voices` decodes, resamples and filters each active sound, or *voice*. It sends
   the voice to the TV and GamePad according to its mix settings. Each device has a
   main bus for the device mix and auxiliary buses for effects.
3. `run_effects` calls functions the title registered to process the auxiliary buses
   and adjust the final mix for each device. For a 32 kHz mix, the device's upsample setting
   determines whether the final-mix callback sees 96 or 144 samples per channel.
4. `publish_dma` makes the two device mixes available separately. If the frame has taken 3 ms
   or more by now, the exceed callback runs.
5. `fold_down` combines the foreground output into signed 16-bit stereo.
   When both devices play, it averages them, so a sound that is the same on both keeps its level.
   The mixer applies master volume and queues the samples with `SDL_PutAudioStreamData`.
   A background process queues silence instead.

## Across a title switch

A launch sound can keep playing after the title that started it exits.

1. `AXStartTransitionAudio` gives the sound its own host stream.
2. [`feed_transition`](../runtime/audio.cpp) supplies that stream independently of the voice mixer.
3. When the next title calls `AXInit`, the stream starts the requested fade.
