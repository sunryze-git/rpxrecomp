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

`gpu` sums command buffer durations in milliseconds as the recorder reuses completed slots.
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
