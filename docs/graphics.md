# Graphics

Wii U titles draw through GX2, the graphics API for the console's Latte GPU.
The [GX2 mode](#gx2-modes) determines how those calls reach the [Vulkan renderer](#renderer).
A scan buffer holds the image to display on the TV or GamePad (DRC).

The host renders with Vulkan. A Qt-enabled build opens the Qt interface by default. Set `CAFE_UI=sdl`
for the SDL3 window, which is also used by builds without Qt. `SDL_VIDEO_DRIVER=offscreen` skips both
windows.

Shader stages with a source snapshot emit SPIR-V directly by default. Set `RECOMP_SHADER_EMITTER=shaderc`
to compile GLSL with shaderc for comparison. Stages without a snapshot use shaderc in either mode.

For eligible fragment shaders with up to eight textures, the direct emitter packs bindless slot
indices into push constants on RADV and Turnip. Other drivers use push descriptors when available.
Set `RECOMP_VK_PUSH_DESCRIPTORS=0` to use packed slots or `1` to request push descriptors. The
extension and descriptor limits still have to support them.

Direct shaders normally read register addresses from push constants, even without push descriptors.
Packed slots occupy those addresses, so both stages then read them from stage data instead.
Set `RECOMP_VK_PUSH_REGISTERS=0` to force stage data or `1` for the default behavior.

Guest texture uploads use GPU detiling for supported full slices on discrete GPUs with separate
memory. The CPU detiles partial rows and handles uploads on shared-memory devices. The renderer checks changed
pages per mip and keeps unaffected slices resident. The BC decoder needs a whole slice when
the device cannot sample compressed blocks directly. Set `RECOMP_VK_GPU_DETILE=1` to force the
compute path wherever supported or `0` for the CPU reference path. Only `0` also disables GPU
conversions between render targets and textures.

## Requirements

The renderer needs a Vulkan 1.2 device. On a 1.2 driver, the 1.3 features come from their extensions.

| Needed | Why |
|---|---|
| `bufferDeviceAddress` | Shader stage data, constants and vertex fetch are read through device addresses |
| Descriptor indexing with update-after-bind, partially bound and variable count sampled images; 64 image and sampler slots | One bindless set holds every texture |
| `timelineSemaphore` | Submission tracking |
| Dynamic rendering (`VK_KHR_dynamic_rendering`) and `synchronization2` (`VK_KHR_synchronization2`) | All draws and barriers use them |
| Extended dynamic state 1 and 2 (`VK_EXT_extended_dynamic_state`, `_2`) | Depth, stencil, cull and topology state are dynamic |
| `independentBlend`, 8 color attachments, 64 bytes of push constants, RGBA8 linear blit | Guest render target and blend state |

Everything else is optional and has a fallback: BC texture decoding, depth clamp and bias clamp,
dual-source blending, logic ops, non-solid fill, wide lines, anisotropy, cube arrays, custom border colors,
mirror-clamp-to-edge, demote to helper, `VK_EXT_extended_dynamic_state3`, graphics pipeline libraries,
host image copy, depth clip control, provoking vertex, depth bias control, attachment feedback loops and
`VK_EXT_4444_formats`. Occlusion queries need `occlusionQueryPrecise`: without it, a title that uses
them stops with "precise occlusion unavailable".

These are the drivers we have tested:

| Device | Driver | Used as |
|---|---|---|
| AMD Radeon RX 9070 XT (RADV) | Mesa 26.3.1 | Vulkan 1.3, and 1.2 through `RECOMP_VK_HIDE=Vulkan1.3` |
| Intel UHD 630, Coffee Lake (ANV) | Mesa 26.1.8 | Vulkan 1.3 |
| CPU (lavapipe) | Mesa 26.3.2, LLVM 21 | Vulkan 1.3 |

From the feature list, we also expect these to work, though nobody has tried them: AMD GCN and newer on
RADV, NVIDIA Maxwell (GTX 750, 900 series) and newer on a 2022 or later proprietary driver, and Intel
Gen9 (Skylake) and newer on ANV. Intel's Gen7 and Gen8 parts (Ivy Bridge to Broadwell, `intel_hasvk`)
and NVIDIA Kepler are untested. On any device, the startup log lists the missing features:
`Vulkan rejecting <device>: <features>`.

### Running without a GPU

Mesa's lavapipe renders on the CPU. It is slow but complete, which makes it a fallback when there is
no usable GPU. Point the loader at its manifest:

```sh
VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.x86_64.json build/recomp/host/cafe
```

### Testing the fallbacks

`RECOMP_VK_HIDE` takes a comma- or space-separated list of extension names, feature names and
`Vulkan1.3`. The feature names are the `VkPhysicalDeviceFeatures` and 1.2 and 1.3 fields that
`hide_features` in `runtime/gx2_vk_device.cpp` lists; others are ignored. Device selection treats them
as absent, so a capable driver runs the fallback paths. `Vulkan1.3` also creates the
instance at 1.2. For example, this runs the tests the way a minimal Vulkan 1.2 driver would:

```sh
RECOMP_VK_HIDE="Vulkan1.3 VK_EXT_extended_dynamic_state3 VK_EXT_graphics_pipeline_library \
VK_EXT_host_image_copy" make -C tests check-vulkan
```

## Internal resolution

Settings → Graphics → Internal resolution draws guest render targets at 0.5x to 4x their size, in
steps of 0.5. A valid `RECOMP_LATTE_RENDER_SCALE` sets the same scale and overrides the setting. Each
target gets a scaled copy. Draws and clears go to the copy. Normalized texture reads, including
shadow comparisons, and the TV and GamePad outputs can use it directly. Cropping a padded 2D color
target for a normalized read keeps the scaled pixels across draw submissions. Guest transfers, size
queries, gathers and texel loads still see the native target. Shaders that read `gl_FragCoord` see guest
pixel positions, and occlusion queries count guest pixels.

Above 1x, the renderer recognizes the Wii U Menu's edge filter and adjusts its two color sample
distances to the scaled pixel size. This keeps the filter from sampling across thin edges on Miis.
The luma gather still reads the native image.

- Below 1x, fragment work drops with the pixel count, so this helps weak GPUs. The image is softer.
- Above 1x, post-processing and display can keep the extra detail from geometry passes.
- Only integer scales above 1x carry a pixel through the copy and back unchanged. At other scales, a
  target that is drawn over across frames, such as a history buffer, is filtered again on each trip.
- Multisampled and 3D targets, draws that sample their own depth buffer, color formats that cannot
  be blitted and targets too large for the device stay at native size. So do targets under 32
  pixels on a side, or under 128 below 1x, which are often the last steps of a reduction chain.
- When a driver cannot blit depth and stencil, a compute shader resamples both planes with nearest
  filtering. Full clears and freshly cleared allocations skip the transfer from the native target.

A change takes effect with the next draw. Each target's copy at the old scale is blitted back and
freed the next time the target is drawn.

## Anisotropic filtering

Settings → Graphics → Anisotropic filtering takes up to 2, 4, 8 or 16 samples along a texture's
slope, so floors and walls seen at an angle stay sharp. A valid `RECOMP_LATTE_ANISOTROPY` (1, 2, 4, 8
or 16) sets the same level and overrides the setting. It applies to samplers with linear
minification and mipmaps, and not to depth comparisons, so point-sampled text and sprites keep their
look. The device's limit caps the level, and devices without `samplerAnisotropy` ignore it. Off
leaves the samplers as before; it ignores the anisotropy ratio a title asks for. A change applies to
samplers resolved from the next draw on.

## Output scaling

Settings → Display → Scaling picks the filter that scales the TV and GamePad pictures to their place
in the window. A valid `RECOMP_OUTPUT_FILTER` sets the same filter and overrides the setting.

- Nearest and Bilinear (the default) normally blit straight into the window. When shrinking a picture
  rendered above native resolution, Bilinear averages the source pixels by how much of the output
  pixel they cover. An exact 2:1 reduction gets that average from the blit itself. Other reductions
  use a compute shader, in stages for reductions larger than 4:1.
- Sharp bilinear scales by the largest whole multiple that fits as Nearest would, then blends only
  across pixel boundaries, so pixels stay crisp and even at any size. Bicubic uses Catmull-Rom weights.
- FSR runs AMD FidelityFX Super Resolution 1: EASU upscales and RCAS sharpens. It only helps when the
  picture grows; a picture shown at its size, or smaller on either axis, uses Bilinear.
- These three run as a compute shader into a scratch image, which is then copied into the window's
  image. Swapchain images and the interface's images need no storage support.

The filter applies to the composed output only. Internal resolution changes what the guest draws.

### Picture effects

The rest of the Picture group on Settings → Display works on each picture as it is shown. All are off
or neutral by default, and then the output is the same as with the scaling filter alone.

- Anti-aliasing: Off or FXAA, based on NVIDIA FXAA 3.11 quality with the preset 39 search steps. It runs at the picture's own size,
  before scaling, so the filter scales the smoothed edges. `RECOMP_OUTPUT_AA` (`off` or `fxaa`) overrides it.
- Sharpening: AMD FidelityFX CAS on the scaled picture, from Off up to 100%. `RECOMP_OUTPUT_SHARPEN`
  (0 to 1, 0 is off) overrides it.
- Brightness (a gamma: 150% lifts the midtones, black and white stay), contrast (around middle gray) and
  saturation (against Rec. 709 luma), applied in that order after sharpening. `RECOMP_OUTPUT_COLOR` takes
  all three as `brightness,contrast,saturation`, such as `1.1,1,1.2`, and overrides them.

Each effect is a compute pass into a scratch image. Sharpening and color share one pass. With none on,
no pass runs; with only anti-aliasing and a blit filter, the smoothed picture is blitted into place.
SMAA is not offered: it needs precomputed area and search lookup textures and three passes, a large
addition for little gain over FXAA on a picture that is already final.

### HDR output

The guest draws SDR: its scan buffers hold sRGB-coded 8-bit color. HDR output is off by default.
`RECOMP_OUTPUT_HDR=on` (or a paper white such as `RECOMP_OUTPUT_HDR=250`) asks the `CAFE_UI=sdl`
window for an HDR swapchain. The composed picture, after scaling and the picture effects, is then
converted in one more compute pass:

- Each pixel is decoded from sRGB to linear light, and SDR white is placed at the paper white, 203
  nits unless set (the ITU-R BT.2408 reference white). Black stays black, and mid gray (128) lands at
  21.6% of paper white, 44 nits at 203.
- An optional highlight boost (`250,0.5` is paper white 250 with a boost of 0.5) multiplies each pixel
  by `1 + boost * luma^4`, so SDR white reaches up to twice paper white while mid gray moves by under 1%.
  It is off by default.
- HDR10 (PQ, BT.2020 primaries, 10 bits) is preferred. scRGB (16-bit float, 1.0 is 80 nits) is the
  other choice. A surface that offers neither keeps the SDR swapchain without a message. If creating
  the HDR swapchain fails anyway, the window logs it and stays SDR until the next start. With
  VK_EXT_hdr_metadata the swapchain also gets BT.709 mastering primaries, peak luminance of paper
  white times one plus the boost and an average light level of paper white.

HDR needs VK_EXT_swapchain_colorspace, so safe mode (`RECOMP_VK_DISABLE_OPTIONAL=1`) stays SDR.

Cafe's own window does not do HDR, and Settings has no HDR option. Qt Quick 6.12 can request an HDR
swapchain (`QSG_RHI_HDR` or the window's `_qt_sg_hdr_format` property), but it does not convert its
SDR content for it. The library, the menus and the GamePad window would each need a full-window
conversion pass of their own.

## Fast shader math

Latte's MUL, MULADD and DOT4 give 0 for 0 times anything, infinity and NaN included. Shaders check
both operands of each of these multiplies to match. Settings > Graphics > Hacks > Fast shader math,
or `RECOMP_LATTE_FAST_MATH=1`, drops the check, so the multiplies follow IEEE rules and the driver can
fuse them with the following add. It applies at the next start and is off by default, because a title
that multiplies an infinity or NaN by 0 then gets NaN where the console gets 0.

- It covers the shaders emitted directly as SPIR-V, the default, and those compiled through shaderc
  (`RECOMP_SHADER_EMITTER=shaderc`).
- Exact and fast shaders have different stage keys and separate pipeline cache files, so neither
  prewarms the other.
- On an RX 9070 XT at 4x internal resolution it took 2% to 3% off the GPU time of the Mario Kart 8
  menu and Splatoon's character setup. Their frame rates did not change, because neither was limited
  by the GPU.

## Multiply-add rounding

Latte does not round MULADD and DOT4 like an IEEE fused or unfused multiply-add. By default shaders use
the driver's multiply-add and dot product with the zero rule of [fast shader math](#fast-shader-math),
so results can differ from the console in the last bit and the driver may fuse the multiply-add.
Settings > Graphics > Accuracy > Exact multiply-add, or `RECOMP_LATTE_EXACT_MULADD=1`, rebuilds the
console's datapath from integer operations instead, so the results no longer depend on how the driver
rounds or fuses float math. It applies at the next start and is off by default.

- MULADD truncates the exact product toward zero to 26 bits, adds C exactly, then truncates the sum
  toward zero on a grid 25 bits below the largest exponent of the product, C and the sum. The final
  round is to nearest, with ties away from zero when either step dropped bits and to even otherwise.
  Results below the smallest normal flush to a signed zero after rounding. A finite product plus an
  infinite C gives C.
- DOT4 truncates each product to 26 bits and adds them in the order w, z, y, x. Each add is exact and
  then truncated toward zero on a grid 25 bits below the largest exponent seen so far, and the final
  round follows the MULADD rule for the last add. DOT4 and DOT4_IEEE round the same way.
- Zero, denormal, infinite and NaN operands, and DOT4s whose products are all zero, keep the native
  result.

It matches the console bit for bit on every DOT4 of two nonzero products and on nearly all MULADDs. In
console probes, MULADD near cancellation (C larger than the product, opposite signs, result one
exponent below the product) can differ between two factorizations of the same product, so the console
does not round from the exact product there and this model misses about 1 in 8 such inputs. DOT4 with
three or four nonzero products that cancel misses up to about 1 in 10. NaN payloads are not modeled.

The cost is ALU work: about 170 instructions per MULADD and 460 per DOT4 instead of 2 to 10 and about
40 in the direct SPIR-V emitter, all branch free. On an RX 9070 XT it took 3 to 4 times the GPU time:
Splatoon from 3.0 to 9.3 ms, the Mario Kart 8 menu from 0.48 to 1.85 ms and the Menu plaza from 1.7 to
6.4 ms. That is why it is not the default.

- It covers both shader emitters.
- Exact and native shaders have different stage keys and separate pipeline cache files, so neither
  prewarms the other.
- With exact multiply-add on, Fast shader math only changes the zero and special operand cases that
  keep the native result.

Every lane of a DOT4 gets the output modifier and clamp of its first slot, as on the console, with or
without the setting. The other slots' modifiers are ignored.

## Debug views

Settings → Advanced → Debug holds two views for finding which draw makes an effect. Both are off at
first, take effect with the next draw and are kept for the next start. Restore puts them back off.

- Wireframe draws guest triangles as lines. A valid `RECOMP_LATTE_WIREFRAME` (`1` or `0`) sets it and
  overrides the setting. Devices without `fillModeNonSolid` ignore it. The polygon mode is part of
  the pipeline key, so wireframe draws build their own pipelines and the others keep theirs. Those
  pipelines are never written to the pipeline cache archive, so the next start does not begin with
  them.
- Draw without color runs the draws numbered from the first to the last, inclusive, with their color
  writes off. `RECOMP_LATTE_MASK_DRAWS=<first>[-<last>]` does the same and overrides the setting. Draws
  are numbered from 0 at each flip and count every draw the title issues, so the highest number is one
  less than `draws` in `RECOMP_LATTE_FRAME_STATS`. A masked draw is not skipped: it still writes depth
  and stencil, so later passes that depend on them behave as before. Only its color is missing, and an
  offscreen target keeps what it held before the draw.

## Hacks

Settings > Graphics > Hacks holds options that trade accuracy for speed. They are off by default, take
effect the next time a texture is rebuilt (Fast shader math at the next start) and can break games.
Restore in Graphics turns them off again. [Fast shader math](#fast-shader-math) is the other hack.

- Fast cube maps. Splatoon and Mario Kart 8 draw their reflection cube maps one face at a time and
  sample the cube between faces. The first sample writes the drawn faces back to guest memory, and from
  then on the renderer no longer treats the target as the only copy of those faces. Each later sample
  reads the target back and uploads the whole cube with all its mips again. With the hack, a cube map
  level whose six faces a target drew is copied from the target on the GPU, as if no face had been
  written back. A face that changed in guest memory without the renderer noticing then shows the
  target's older pixels. `RECOMP_LATTE_FAST_CUBE_MAPS` (`1` or `0`) sets it and overrides the setting.

Measured on RADV with `RECOMP_FRAME_CLOCK=1`, three runs each, the hack off and on:

| Loading frames | Hack | Readbacks | Readback wait | Uploads | Submits | Frame interval |
|---|---|---|---|---|---|---|
| Splatoon boot, two frames | Off | 220, 39 MB | 31-36 ms | 452 MB | 224-225 | 181-200 ms each |
| Splatoon boot, two frames | On | 16, 29 MB | 3.7-5.5 ms | 8 MB | 20-21 | 45-48 ms, then 80-155 ms |
| Mario Kart 8 title, one frame | Off | 98, 3.3 MB | 10.8-14.3 ms | 50 MB | 100 | 68-72 ms |
| Mario Kart 8 title, one frame | On | 8, 2.0 MB | 0.8-1.0 ms | 1 MB | 11 | 39-52 ms |

The captures at Splatoon frame 1500 and Mario Kart 8 frame 400 matched with the hack on and off, pixel
for pixel, in the runs that reached the same screen.

## GX2 modes

`--gx2 real` is the default for title directories whose OS title has `gx2.rpl` and `tcl.rpl`. GX2 and
TCL's AddrLib run as recompiled PowerPC, and TCL's hardware calls go to the host's Latte command
processor and Vulkan renderer. `--gx2 hle` uses the HLE GX2 layer instead.

Rendering is on by default. `RECOMP_LATTE_RENDER=0` records the command processor packets without
drawing them.

## Renderer

![In real mode, the Latte command processor decodes draw state. Shader stages, vertex buffers and texture views feed a Vulkan draw. A scan copy supplies the TV or GamePad image.](graphics-pipeline.svg)

In [real GX2 mode](#gx2-modes), the [Latte command processor](../runtime/latte_cp.cpp)
decodes the packets that GX2 writes. To draw a textured surface, the renderer
needs a Vulkan pipeline for the active shaders and an image for the texture. [Surface layout](../runtime/gx2_surface.cpp)
determines the size and alignment of each mip level. [Resource tracking](../runtime/gx2_vk_resources.cpp)
connects the guest memory ranges to images and views. The renderer pulls vertex data from
GPU buffers and binds sampled images by index. A render target can feed another draw
as a texture before anything reaches the [display](#output-scaling).

### When compilation blocks a draw

![A worker builds a missing pipeline while the renderer retains draw inputs. A dependent scan copy waits for the draw. Reusing a ready pipeline skips the compile.](graphics-draw.svg)

When a draw needs a new pipeline, the renderer keeps its inputs while a worker compiles
the shaders and builds the pipeline. In this example the renderer needs to copy the
result to a display buffer before the pipeline is ready. That copy has to wait for the
draw to finish. A later draw that samples the same pixels would also have to wait.
The bars show the order of events. Their lengths are illustrative.

- `RECOMP_LATTE_SYNC_SHADERS=1` waits for the compile at each draw instead.
- With or without that flag, stage and program caches in memory are bounded.
- On devices with fast graphics pipeline linking, workers can build the vertex and fragment libraries
  in parallel. The first draw uses the fast link while an optimized link runs in the background.
  A cold draw can still stall when its result is needed before the libraries are ready.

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
| `RECOMP_LATTE_STATS_VERBOSE=1` | List individual known-benign hardware setup registers in the unsupported feature report instead of a one-line summary |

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
