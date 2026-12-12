# Graphics

The host renders with Vulkan. A Qt-enabled build opens the Qt interface by default. Set `CAFE_UI=sdl`
for the SDL3 window, which is also used by builds without Qt. `SDL_VIDEO_DRIVER=offscreen` skips both
windows.

Shader stages with a source snapshot emit SPIR-V directly by default. Set `RECOMP_SHADER_EMITTER=shaderc`
to compile GLSL with shaderc for comparison. Stages without a snapshot use shaderc in either mode.

## GX2 modes

`--gx2 real` is the default for title directories whose OS title has `gx2.rpl` and `tcl.rpl`. GX2 and
TCL's AddrLib run as recompiled PowerPC, and TCL's hardware calls go to the host's Latte command
processor and Vulkan renderer. `--gx2 hle` uses the HLE GX2 layer instead.

Rendering is on by default. `RECOMP_LATTE_RENDER=0` records the command processor packets without
drawing them.

## Renderer

- Vertex data is pulled from GPU buffers, and sampled images are bound by index.
- Shaders and pipelines compile on a worker. A draw keeps its inputs while its compile is pending. A
  scan copy, or a draw that samples those pixels, waits for the earlier draw.
- `RECOMP_LATTE_SYNC_SHADERS=1` waits for the compile at each draw instead.
- With or without that flag, stage and program caches in memory are bounded.
- On devices with fast graphics pipeline linking, the worker builds the first pipeline from libraries
  and links an optimized one in the background.

### Pipeline cache

The renderer starts precompiling cached pipeline recipes during GX2 initialization. For larger
archives it queues more recipes as the title requests pipelines, so early results stay available.
The cache is keyed by title, Vulkan device and emitter version, and lives in `$XDG_CACHE_HOME/rpxrecomp/latte` (or
`~/.cache/rpxrecomp/latte`). `RECOMP_LATTE_CACHE_DIR` changes the directory. Setting it to an empty
value turns the disk cache off.

## Diagnostics

| Variable | Effect |
|---|---|
| `RECOMP_LATTE_FRAME_STATS=1` | Per flip: interval, drawing-thread CPU time, elapsed draw time, GPU timings, waits, transfers and shader counters |
| `RECOMP_LATTE_STATS=<file>` | Save the counts of unsupported features to a report |

The other graphics variables are in the [environment table](runtime.md#environment-variables).

`gpu` sums command buffer durations in milliseconds as the recorder collects completed timestamps.
These samples lag submission. Average over a steady interval and check that `gpu_batches` tracks
`submits`. Both GPU counters stay zero when timestamps are unavailable. `cached_pipelines` counts
pipeline requests found in the recipe cache and `shader_wait` measures time blocked on compilation
in milliseconds.

## Tests

Run these in the dev shell.

```sh
make -C tests check-vulkan
```

Checks shader ABI reflection, raster readbacks, descriptor lifetimes and both scan images, offscreen.
The fixture covers raster draws, multisampled textures, depth and stencil tests, geometry shaders,
stream out, OSScreen, foreground surface transfers and sampling BC textures produced by a draw. The
title cases cover the Menu plaza and grid, the root splash and the HOME applets. Set `VK_DRIVER_FILES`
to one ICD manifest to test a particular driver.

```sh
make -C tests check-vulkan-wsi
```

On a Wayland desktop, this exercises FIFO presentation, resize, minimize, error recovery and teardown on
native Wayland and on X11, through a private Weston/Xwayland instance. Set the make variable `VK_ICDS`
to a space-separated list of manifest paths to repeat it on each driver.

### Renderer regression gate

`scripts/render-gate.py` boots the HOME Menu and Mario Kart 8 sequentially for fixed frame counts
with the frame-locked clock (`RECOMP_FRAME_CLOCK=1`) and `RECOMP_LATTE_FRAME_STATS=1`, on reflinked
copies of the virtual NAND. It captures TV and GamePad PNGs at fixed frames, compares them against a
baseline directory with `tests/shot_diff.py`, and prints per-frame CPU/GPU timings plus a one-line
verdict (`RENDER GATE: PASS`, `FAIL`, or `SKIP`). When the host binary, bundles, IOSU, root or
virtual NAND are absent, it prints `RENDER GATE: SKIP (...)` and exits 0.

```sh
# 1. Record a baseline on a known-good build
scripts/shell.sh python3 scripts/render-gate.py --record build/scratch/render-gate-base

# 2. Check a new build against that baseline
scripts/shell.sh python3 scripts/render-gate.py --baseline build/scratch/render-gate-base
```

Pass `--titles menu` or `--titles mk8` to check a single title, `--out <dir>` to pick the scratch
directory, or `--nand <dir>` to override the source virtual NAND (copied with `cp -a --reflink=always`,
never modified).

#### Recorded tolerances

Tolerances in `scripts/render-gate.py` and `tests/latte_menu_test.py` are based on repeated
`RECOMP_FRAME_CLOCK=1` runs on RADV under varying host load. Byte-exact comparison (`channel_tol=0`,
`max_diff_percent=0`) is kept only for deterministic cases (such as `gx2_vk_raster_test` and the
frame-locked HOME Menu clock bar, which matched `0/409920` px across async and sync). Full Menu and
MK8 captures allow a bounded per-pixel and per-image margin for 1-2 frame phase jitter on animated
overlays driven by background asset loading:

| Case | Screen | Measured run-to-run spread (5 runs) | Accepted tolerance |
|---|---|---|---|
| Menu (frame 250) | GamePad (`854x480`) | `0.00%-4.62%` px at `tol=4`, `mean_abs 0.00-0.52`, `shift 0.00-0.04` | `channel_tol=4`, `<=8.0%`, `mean_abs<=1.5`, `shift<=1.0` |
| Menu (frame 250) | TV (`1280x720`) | `0.12%-83.35%` px at `tol=8`, `mean_abs 0.05-16.15`, `shift 0.00-8.77` (plaza zoom preset) | `channel_tol=8`, `<=90.0%`, `mean_abs<=25.0`, `shift<=15.0` |
| MK8 (frame 360) | TV (`1280x720`) | `6.60%-18.85%` px at `tol=8`, `mean_abs 1.13-4.10`, `shift 0.69-3.82` | `channel_tol=8`, `<=30.0%`, `mean_abs<=8.0`, `shift<=8.0` |
| MK8 (frame 360) | GamePad (`854x480`) | `12.67%-24.96%` px at `tol=8`, `mean_abs 1.78-6.26`, `shift 1.54-7.95` | `channel_tol=8`, `<=35.0%`, `mean_abs<=10.0`, `shift<=12.0` |
| Menu cold-cache (`latte_menu_test.py`, frame 3400, async vs sync) | TV / GamePad / tiles | TV `mean_abs~15-24`; DRC `mean_abs<0.1` | TV `tol=8, <=70%`; DRC `tol=4, <=5%`; tiles `tol=4, <=1%` |

### PPC differential semantics harness

```sh
make -C tests check-ppc-diff
```

Generates recompiled C functions from raw 32-bit PowerPC machine code through the real translator
(`src/bin/ppc_diff_gen.rs`), compiles them with `runtime/recomp.mk` flags, and compares full register,
flag, FPSCR and memory state against an independent PowerPC 750CL reference interpreter
(`tests/ppc_diff_test.c`). Covered families: FPSCR control and rounding-mode barriers, single-precision
and paired-single/quantized conversions, `lwarx`/`stwcx.` reservations (including multi-context ABA and
32-byte granule interference), guest `setjmp`/`longjmp`, integer, rotate/mask/shift, carry/overflow,
compare/CR, and load/store. Included in `scripts/check.sh`.
