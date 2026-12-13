# Vendored Barista sources

Adapted from Barista (https://github.com/BetaZay/Barista), GPLv2, tag `build-0.2.103`
(commit `af9b8c3f356e5d3640b33fcad36aca3b7e34acbf`). Cafe uses them to be the console endpoint of a
physical Wii U GamePad: `drh_transport` speaks the DRC protocol and `drh_media` encodes and paces
the video and audio.

Upstream path in `core/drh/` (`core/api/` for `gamepad_motion.h`) and what changed:

| Here | Upstream | Change |
| --- | --- | --- |
| `encoder/encoder.h`, `encoder/format_slot_scheduler.h`, `encoder/serial_video_sender.h`, `encoder/video_packet_schedule.h` | same | Provenance line only |
| `encoder/x264/*` (MiniH264 based H.264 encoder, `MINIH264_*` carry its license and upstream notes) | same | Provenance line only |
| `monitor_tsf_clock.h`, `monitor_tsf_sample.h` | same | Provenance line only |
| `motion_calibration.h` | same | Include path |
| `gamepad_motion.h` | `api/gamepad_motion.h` | Provenance line only |

The files keep their `barista::drh` namespace and `drh/...` include paths (resolved from the
`runtime` include directory) so that later upstream syncs stay a plain copy.

Not taken from Barista: the home menu overlay, the AppHook server and wire protocol, the NFC reader,
the camera and microphone decoder (`gamepad_media`), the RTL8852BE register TSF clock, the
experimental monitor clock estimator, the file and replay test sources, and the service and pairing
code. The runtime transport and the media streamer are rewritten in `runtime/drh_transport.*` and
`runtime/drh_media.*` rather than vendored, because they create their own sockets and read AppHook.
The video format, packet and audio layouts and the frame pacing follow `media_streamer.cpp`.

Linux only: `host.mk` leaves these sources out of the Windows build.
