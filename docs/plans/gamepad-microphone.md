# GamePad microphone

Branch `feat/gamepad-microphone`, stacked on `feat/gamepad-status` (itself on `native-gamepad`, PR #48). Issue #109.
The camera (#108) runs in parallel and shares the pad's media input path in `runtime/drh_transport.cpp`.

## Goal

A title that records from the GamePad microphone gets the physical pad's audio in the format, rate and
ring-buffer behavior of the console's `mic.rpl`. The pad's microphone is on only while the title has it open.

## Findings

### Pad to console (libdrc `sc-astrm`, Vanilla `lib/gamepad/audio.c`; confirmed on the pad 2026-12-17)

- Microphone audio arrives on the astrm port (pad 50121 to console 50021), on the socket the transport
  already polls as `Channel::Audio`. The header has 8 bytes, with the same layout as the speaker packets
  `drh_media.cpp` builds. Byte 0 holds format (3 bits), mono, vibrate, type (0 = audio) and the top two
  bits of seq. Byte 1 holds the rest of seq. Bytes 2-3 hold the payload size (BE16). Bytes 4-7 hold the
  timestamp, which the pad sends as 0.
- Vanilla, which emulates the pad, sends format 6, mono, 512 bytes of 16 kHz signed 16-bit mono every
  16 ms, and the console accepts it. Sample byte order is little endian (mic.rpl byte-swaps what IOS
  delivers).
- The pad streams while byte 4 of the UVC/UAC request (mic enable) is set. Bytes 12-13 of the request
  already carry 16000. No CDC command turns the microphone on.

### mic.rpl (disassembly; notes and listings in the planner's scratchpad, not in the repo)

- It is driven by IOS `/dev/ccr_uac`. Instances 0 and 1 are the two DRC slots, and the handle is the
  instance number. `MICInit` needs the DRC attached. `MICOpen` starts the stream. A worker thread keeps
  two 8 ms descriptors (8 packets of 1 ms, 16 samples each) in flight.
- The ring is `MICWorkMemory {u32 sampleCount; void *buffer}`, holding big-endian s16 mono, and must be
  at least 0xc10 bytes. Four bytes always stay free. On overflow the oldest data is dropped.
  `availableData = (wr - rd) mod size / 2` and `bufferPos = rd / 2`, both counted in samples.
- The output rate is **32 kHz** (`MICGetState` id 0 returns 32000). Each 16 kHz pad sample is held twice
  and then filtered by a cascade of two biquads (fourth order, cutoff 0.22 of the rate, function 0x914),
  then scaled by the software gain (id 9).
- Errors, which differ from the current stub:
  - `MICInit` returns -1 and writes `*err`: -2 for a bad instance or no work memory, -8 when the pad is
    not attached, -5 when already initialized, -85 for a ring that is too small.
  - `MICOpen` returns -5 when already open.
  - `MICClose` on a closed handle returns 0.
  - `MICSetDataConsumed` does not require the microphone to be open, and returns -81 when asked to
    consume more than is available.
  - Every function returns -7 before init and -2 for a bad handle.
- `MICStatus.state` bits: 0x1 when the ring query succeeds (always), 0x2 while open, 0x4 while the DRC is
  attached. The stub's "sampling" reading of bit 2 is wrong.
- States:
  - Id 0 is the rate.
  - Ids 1-4 are gain current, min, max and step, read through UAC requests to the pad. They need the
    stream up and return -3 otherwise.
  - Ids 7 and 8 are echo cancellation and auto mic selection. They are bits 0x04 and 0x08 of the CDC mic
    mode byte (`SysSetMicrophoneMode` 4/0x0a, already forwarded). `mic.rpl` clears them on close if it
    set them.
  - Id 9 is a local software gain: 10^(value/2560), set only.
  - Every other id returns -1.

## Design

- Keep the `MIC*` HLE in `runtime/hle_drc.cpp` and make it behave as `mic.rpl` does. Do not emulate
  `/dev/ccr_uac`, because nothing else uses it.
- Transport (kept small and separate from the camera's video-port work):
  - The `Channel::Audio` case of `receive_one` validates audio-type astrm packets and appends their
    samples to a bounded queue (about 250 ms), protected by a mutex.
  - `Link` gains `set_microphone(bool)` and `take_microphone(std::vector<int16_t> &)`. Both are no-ops
    in the default implementation, so Barista and the test fakes do not change.
  - The queue is cleared on enable, on disable and on link loss.
  - The camera thread touches only the `Channel::Video` case and its own `Link` methods. Its new methods
    go after ours, so a merge sees adjacent hunks at most.
- `drh::Backend` passes these through like `input()`.
- Guest side: `MICOpen` and `MICClose` drive `set_microphone`. The ring is filled on demand: each
  `MICGetStatus` and `MICSetDataConsumed` drains the host queue, upsamples, filters and writes big-endian
  samples into the guest ring. No host thread writes guest memory.
- Without a physical pad (virtual pad, Barista), the open microphone delivers silence at 32 kHz in real
  time, as a console with a quiet pad does. Today it delivers nothing, and some titles may poll for data
  forever.

## Done criteria

1. `MICInit`, `MICUninit`, `MICOpen`, `MICClose`, `MICGetStatus`, `MICSetDataConsumed`, `MICGetState`
   and `MICSetState` return the mic.rpl codes listed above for each condition. Proof: new cases in
   `make -C tests check-input`.
2. The ring follows mic.rpl's arithmetic: `availableData` and `bufferPos` in samples, wraparound,
   four bytes kept free, oldest data dropped on overflow, and -81 on over-consume. Samples are big-endian.
   Proof: `check-input` with a synthetic link feeding known samples.
3. 16 kHz input becomes 32 kHz output through the same hold-and-filter as mic.rpl. Coefficients come
   from the disassembly. A test checks a known input against values computed from the disassembled
   filter. Proof: `check-input`.
4. The transport turns 16 kHz astrm audio packets from the pad into samples. It drops other types,
   formats and malformed sizes, clears the queue on disable and on link loss, and caps the queue.
   `set_microphone` sets UVC/UAC byte 4. Proof: `make -C tests check-drh-transport`.
5. Ids 7 and 8 send the CDC mic mode byte (read, modify, write), and close clears the bits mic.rpl set.
   Id 9 scales the samples. Proof: `check-input` plus `check-drh-backend`.
6. Without a link, an open microphone produces silence at 32 kHz of guest time. Proof: `check-input`.
7. `make -C tests check-input check-drh-backend check-drh-transport check-barista` and `make host` pass.
   `git diff --check` is clean.
8. **Manual (user):**
   - On a physical pad, a probe run logs the astrm mic headers (format, size, cadence) and confirms
     16 kHz little-endian mono before the decoder lands.
   - A title that uses the microphone (or a homebrew recorder) hears the pad, and the pad's mic stops
     when the title closes it.

## Chunks

- [x] 1. Transport and link: the astrm mic decode and queue, `set_microphone` and `take_microphone`
  (`runtime/drh_transport.*`, `runtime/drh_link.h`, `runtime/drh_backend.*`,
  `tests/drh_transport_test.cpp`). Load `test-driven-development`. Verify with
  `check-drh-transport check-drh-backend check-barista`.
- [x] 2. MIC HLE: errors, status, ring, the upsampler and filter, states 0/7/8/9, silence without a pad
  (`runtime/hle_drc.cpp`, `tests/input_test.cpp`). Before writing the filter, extract its coefficients
  from 0x914. Verify with `check-input check-drh-backend` and `make host`.
- [x] 3. **Hardware probe (measurement worker, with the user).** Add temporary logging of the
  `Channel::Audio` headers and the first bytes of payload, then run Cafe with a title that opens the
  mic. Keep the patch outside the repo. Answers: format value, payload size, packet rate, byte order and
  seq behavior. It also answers how the pad reports its default gain.
- [x] 4. Review against these criteria, then the manual check with the user.

## Open questions

- **Gain ids 1-4.** Over USB they are UAC feature-unit requests. How the DRH carries them over the
  radio is not known; it may use the mic volume fields of the UVC/UAC request. A real-console capture
  of a homebrew calling `MICSetState(1, x)` would settle it. Until then, should ids 1-4 return values
  that the pad's UVC/UAC reply supports and refuse sets with -3, or be left for a later scope?
- **Real-console capture.** Its only remaining use is gain ids 1-4. The stream format can be checked with
  Cafe's own radio in chunk 0.
- **Silence without a pad.** This is a behavior change for every title on the virtual pad. Is it wanted,
  or should the virtual pad keep producing no data?

## Progress

- Research done: libdrc/Vanilla astrm, `mic.rpl`, `uac.rpl`, `avm.rpl`, `nsysccr.rpl`.
- Plan approved 2026-12-17, with the hardware probe moved after chunk 2. The open questions got no answer, so the
  recommendations stand: gain ids 1-4 keep the stub's stored values and move to Later, and an open microphone
  without a pad delivers silence.
- Chunk 1 `f6a05de`: astrm mic decode (format 6, mono, LE) into a 4000-sample queue, `Link::set_microphone` and
  `take_microphone` (replacing `set_microphone_enabled`), Backend pass-through. `check-drh-transport check-drh-backend
  check-barista check-input` and `make host` passed. Possible merge touch with #108: the reworded comment above
  `set_camera_enabled` in `drh_transport.h`.
- Filter extraction: a 4th-order 1 dB Chebyshev I low-pass in doubles with fused multiply-adds, designed in MICInit
  (0x0ee4, 0x0c04). Input is held twice and scaled by 65536, and output is fctiwz then >> 16. The reference model
  and vectors are in the planner's scratchpad (`re/mic_filter_ref.py`).
- Chunk 2 `66e0dc3`: MIC* errors, status bits, ring, the filter as constants, states 0/1/7/8/9, fill on demand,
  silence from guest time without a pad. Ids 7/8 use `perform_wait` (411/410) under the HLE lock, so an
  unanswered pad can stall the caller (3.5 s per command, see the review), with a cached byte as fallback. The 4 checks and
  `make host` passed.
- Review (gpt-6.3-astra) of `9496316`: request changes. The blocking findings were: attachment ignored the
  link's association and lost a late link's enable; a destroyed process left the mic on; mode bit ownership
  and failed CDC exchanges were wrong; CDC waits held the runtime lock (up to 7 s per set, 14 s on close);
  the 1 s silence clamp lost time; truncated UDP datagrams were decoded; closed gain ids returned success.
  Over-consume past `wr` was questioned and kept, because it is verified at mic.rpl 0x24e0 and 0x14f8.
- Fixes `a4050ac` (MSG_TRUNC drop on every channel) and `2d8b78b` (`Backend::link_epoch` for late and replaced
  links, attachment from association, a Microphone destructor, mode ownership and -3 on failed CDC, the lock
  released around CDC waits with revalidation, exact silence accounting with bounded writes, closed gain ids
  -3/-6, 64-bit ring math). The 4 checks, `make host` and `git diff --check` passed.

- Re-review (gpt-6-luna) of `74859e2`: items 1, 2 and 4-9 fixed, item 3 kept by design. One new blocking finding: an
  uninit during the mode write left the bit it turned on set on the pad. Fixed in `5ce41c9`: the bit is handed back when
  the microphone is gone after the write. The 4 checks, `make host` and `git diff --check` passed.
- Next: the hardware probe (chunk 3) with the user, then the manual criterion 8.

- Hardware probe 2026-12-17, System Settings on Cafe's radio. The temporary logging patch and the run logs
  are outside the repo, under the user's local probe directory. The patch was removed from the worktree
  afterwards. Results:
  - Packets started only after `MICOpen`. Every packet had header `d0` (format 6, mono, audio), 520 bytes
    (512 of payload), seq incrementing and timestamp 0, at 62.6 per second, which is 16 kHz.
  - Little-endian decoding gives a smooth waveform, with RMS 1200-1700 while talking and 32 while quiet.
    Big-endian decoding gives 8000-18000, noise.
  - System Settings called MICInit, MICOpen, then MICSetState 7=0, 8=0, 1=0, and later MICClose.
    Packets stopped after MICClose.
  - The user saw System Settings' mic meter follow their voice. Criterion 8 passes.
- Run setup: `RECOMP_DRH_INTERFACE` must name the dedicated GamePad adapter (the helper refuses one that is
  connected to a network), and `RECOMP_IOSU` must point at a built `iosu.so`, because a scope worktree builds
  no IOSU bundle.

## Friction

- The guard blocked `cp` with a shell variable in the path; a literal path worked.
- The research subagent was blocked twice by `sed -i` and had to regenerate `nsysccr.s`, which the
  brief said was present. Compressed RPL sections defeat a plain `grep` for names.
- The chunk 1 worker's first commit was blocked by the style hook because its grep pattern held a literal em dash.
- The fix worker was blocked once by `sed -i` and used the Edit tool.
- Probe setup took four runs:
  - I guessed the wrong adapter. The helper refused it, correctly.
  - The first run lacked `RECOMP_IOSU` and crashed in nn_acp.
  - A `pkill` pattern missed the earlier Cafe, which kept the NAND locked.

## Later

- Several processes share one pad mic switch and sample queue; only one foreground title is expected to use it.
- Before any title opens the mic, the UVC/UAC request follows the pad's own mic flag (pre-existing behavior).

- Gain ids 1-4 (UAC feature unit over the radio), once a real-console capture shows the wire form.

- Host microphone as the virtual pad's microphone.
- Second DRC instance (1).
- mic.rpl's drift compensation (silence insertion, sample drop and duplication) on packet slips.
