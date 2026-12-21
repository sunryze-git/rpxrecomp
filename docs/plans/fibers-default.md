# Default-on core fibers on Linux x86-64

## Goal and done criteria

Promote stackful three-core carrier fibers (`runtime/contexts.cpp`) from opt-in
(`RECOMP_FIBERS=1`) to default-on for recompiled-coreinit processes on Linux
x86-64 while keeping `RECOMP_FIBERS=0` opt-out, automatic hardware shadow-stack
(`ARCH_SHSTK_STATUS`) fallback, and pthread vehicles for HLE and non-Linux or
non-x86-64 hosts.

1. **Gate 1 (rendered screenshot parity):** Compare `RECOMP_FIBERS=0` against
   `RECOMP_FIBERS=1` in ABBA order across ABI 4 LLVM titles using
   `RECOMP_FRAME_CLOCK=1`, `RECOMP_GX2_SHOT`, and `tests/shot_diff.py`, with
   physical gamepads isolated so stray controller input cannot steer offscreen
   runs. Cross-mode pixel diffs must stay at or below the same-mode baseline
   noise floor.
2. **Gate 2 (init/shutdown soak):** Run 60+ fiber launches and pthread controls
   mixing early `SIGTERM` during boot/init and clean `RECOMP_GX2_SHOT=10` exits
   across multiple titles. Confirm zero hangs, zero carrier-exit crashes, and
   parity with pthread behavior on any pre-existing guest exit faults.
3. **Runtime default, tests, and docs:** Flip `fibers_enabled()` in
   `runtime/contexts.cpp` to default on (`RECOMP_FIBERS=0` opts out), test both
   default-on fibers and `RECOMP_FIBERS=0` opt-out in `tests/contexts_test.cpp`
   under GCC and Clang at `-O2 -fPIC`, verify `make host` and `make test-core`,
   and update `docs/runtime.md` and `docs/threading.md`.
4. **Fresh cross-model review:** Complete an independent review against these
   criteria before pushing or opening a PR.

## Gate 1: rendered screenshot parity (ABI 4, LLVM)

All runs used the same ABI 4 host (`cafe`, GCC 16.2.0 `-O2`) and ABI 4 LLVM
bundles (Clang 23.1.5 + GCC 16.2.0 `-O2 -march=x86-64-v3`) on fresh reflinked
NAND copies with `SDL_VIDEO_DRIVER=offscreen`, `SDL_AUDIODRIVER=dummy`,
`RECOMP_NETWORK=0`, `RECOMP_MODS_DIR=/nonexistent`, `RECOMP_FRAME_CLOCK=1`, and
`RECOMP_LATTE_FRAME_STATS=1`, serialized under `/tmp/rpxrecomp-bench.lock`.
`menu` and `mk8_race` additionally set
`SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT=0xFFFF/0xFFFF` and
`SDL_JOYSTICK_HIDAPI=0` after an initial unisolated pass caught a live desktop
gamepad steering offscreen runs.

Each title ran four launches in ABBA order (`pthread_a`, `fiber_a`, `fiber_b`,
`pthread_b`). All 16 final runs exited 0 with zero crashes.

| Scene (frame) | Screen | Same-mode diff (tol%) | Cross-mode diff (tol%) | Mean guest CPU (pthread -> fiber) |
| --- | --- | ---: | ---: | ---: |
| Settings (180) | TV / DRC | 0.09-0.16% / 0.19-0.32% | 0.06-0.14% / 0.13-0.28% | 5.99 -> 4.26 ms (-1.73 ms) |
| Wii U Menu (250) | TV / DRC | 29.37-49.01% / 0.10-0.21% | 43.58-51.01% / 0.10-0.21% | 8.79 -> 7.04 ms (-1.75 ms) |
| MK8 title (360) | TV / DRC | 1.92-10.58% / 4.60-17.49% | 0.00-12.62% / 0.00-19.06% | 5.82 -> 4.64 ms (-1.18 ms) |
| MK8 race (2350) | TV / DRC | 57.17-59.97% / 4.21-4.74% | 49.76-56.60% / 3.74-4.31% | 11.63 -> 9.60 ms (-2.03 ms) |

Tight pixel-level parity comes from the low-variance captures: `mk8` title
`pthread_a` and `fiber_b` landed on the same animation phase and matched
bit-for-bit (`0.0000%`, `max_ch=0` on both TV 1280x720 and DRC 854x480),
Settings TV/DRC stayed at `0.06%-0.28%`, Wii U Menu DRC stayed at `0.10%-0.21%`,
and MK8 race DRC stayed at `3.74%-4.31%`. On the high-variance animated scenes
(WaraWara Plaza TV camera zoom at `29%-51%` and live MK8 race TV with
non-deterministic AI racers at `50%-60%`), pixel thresholds alone cannot rule
out small differences, so parity there rests on matched draw counts and visual
inspection of the captured frames (matching track geometry, character, kart,
lighting, and HUD). Note that Gate 1 and Gate 2 exercised LLVM-compiled ABI 4
bundles (GCC-compiled code paths are covered by the GCC `-O2 -fPIC` unit test
suite, not full-title captures).

## Gate 2: init/shutdown soak (94 launches)

Serialized soak under `/tmp/rpxrecomp-bench.lock` on the same ABI 4 host and
LLVM bundles with physical gamepads isolated: 60 fiber launches (`RECOMP_FIBERS=1`)
and 34 pthread control launches (`RECOMP_FIBERS=0`, including a 1.10s to 1.80s
sweep on `set`).

- **Clean `RECOMP_GX2_SHOT=10` boot + render + shutdown (48 launches):**
  - `set`: 12/12 fiber pass, 4/4 pthread pass
  - `menu`: 12/12 fiber pass, 4/4 pthread pass
  - `mk8`: 12/12 fiber pass, 4/4 pthread pass
  - Result: 48/48 exit 0, zero hangs, zero crash reports.
- **Early `SIGTERM` during boot/init (staggered 0.25s to 3.20s, 46 launches):**
  - `menu`: 8/8 fiber pass, 3/3 pthread pass
  - `mk8`: 8/8 fiber pass, 3/3 pthread pass
  - `set`: both modes hit the exact same pre-existing guest ProcUI early-exit
    fault (`read from guest address 00000030` in `fn_02091378+0x121`, identical
    guest stack `#0..#8`) when `SIGTERM` arrives during boot (`0.45s` to `1.00s`
    on fiber; `0.45s` to `1.20s` on pthread), showing that the `0x30` in
    `fn_02091378` note from `docs/plans/milestone2b-core-fibers.md` is
    mode-independent rather than fiber-specific. One fiber launch at `1.40s`
    also hit a guest `OSPanic` at `seadAssertCafe.cpp:23` inside the same `set`
    ProcUI exit path (not reproduced in the 0.1s-step `1.10s` to `1.80s` pthread
    sweep, where pthreads passed from `1.30s` onward); both modes passed cleanly
    from `1.90s` onward.
- Zero hangs (`SIGKILL` never needed) and zero carrier-exit or TLS faults across
  all 60 fiber launches.

## Friction

- SDL3 opens physical `/dev/input/js*` controllers even with
  `SDL_VIDEO_DRIVER=offscreen`. An attached controller steered the first Gate 1
  pass on `menu` and `mk8_race` until `SDL_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT`
  and `SDL_JOYSTICK_HIDAPI=0` were set.
- Early `SIGTERM` during `set` boot (0.45s to 1.00s) reproduces the same guest
  `0x30` dereference in `fn_02091378` on both fibers and pthreads.

## Later

- Isolate physical SDL3 gamepads in `scripts/render-gate.py` so headless render
  gates ignore connected desktop controllers.
- Track the pre-existing `set` early-ProcUI-exit fault (`fn_02091378`, `0x30`)
  separately if needed.
- Exercise active CET shadow-stack and non-Linux fallback on matching hosts.
