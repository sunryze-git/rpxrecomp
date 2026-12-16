# Vendored Barista sources

Adapted from Barista (https://github.com/BetaZay/Barista), GPLv2, tag `build-0.2.103`
(commit `af9b8c3f356e5d3640b33fcad36aca3b7e34acbf`). Cafe uses them to be the console endpoint of a
physical Wii U GamePad: `drh_transport` speaks the DRC protocol and `drh_media` encodes and paces
the video and audio.

Upstream path in `core/drh/` (`core/api/` for `gamepad_motion.h`) and what changed:

| Here | Upstream | Change |
| --- | --- | --- |
| `encoder/encoder.h`, `encoder/format_slot_scheduler.h`, `encoder/serial_video_sender.h`, `encoder/video_packet_schedule.h` | same | Provenance line only |
| `encoder/x264/*` (MiniH264 based H.264 encoder, `MINIH264_*` carry its license and upstream notes) | same | The quality preset below; hardware-safe MV range clamp; chunks end where every bin of their rows decodes; Intra4x4 mode prediction next to inter macroblocks under constrained intra |
| `encoder/x264/rate_control.h` | none | Cafe's rate control for the quality preset |
| `monitor_tsf_clock.h` | same | Residual-based outlier rejection with three-sample re-lock |
| `monitor_tsf_sample.h` | same | Provenance line only |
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

## Video encoder presets

The GamePad decodes one CABAC slice per frame under a fixed SPS, PPS and slice header that are never
sent (High profile, 54x30 macroblocks cropped to 854x480, one reference, CABAC, slice QP 32,
deblocking on, constrained intra prediction, no 8x8 transform). libdrc and Vanilla carry the same
constants. Barista's hardware trials ended at the default preset: zero motion, no P-skip, no planar
prediction, QP 32 (`DRCD_GAMEPAD_QP` 28 or 30 signals a lower one through `mb_qp_delta`).

The quality preset is the default (`RECOMP_DRH_ENCODER=native` falls back to Barista's zero-motion
preset above):

- Quarter-pel 16x16 motion search, and Intra4x4 in P frames. Motion vectors stay within
  `[-64, +63] x [-48, +48]` pixels (inside the `[-70, +64.75] x [-55, +50.75]` pixel range observed
  from a real Wii U console) and keep every visible predicted pixel inside the 854x480 reference, so
  the pad never extends picture edges or reads the padding columns. P-skip and planar prediction stay
  off.
- Frame-level rate control towards `RECOMP_DRH_KBPS` (default 8000, about 16.7 KB a frame) with
  QP 14 to 46 (real console captures use QP 1 to 51). A frame that outruns its budget raises the
  quantizer for its remaining rows. Every change is an `mb_qp_delta` from the implicit QP 32.
- `RECOMP_DRH_MOTION=integer` or `zero` narrows the motion search, to isolate a hardware fault.

`make -C tests bench-drh-encoder` encodes synthetic sequences with each preset, decodes them with
FFmpeg under the pad's headers and prints quality, size and encode time.
