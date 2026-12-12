# Graphics

The host renders with Vulkan. A Qt-enabled build opens the Qt interface by default. Set `CAFE_UI=sdl`
for the SDL3 window, which is also used by builds without Qt. `SDL_VIDEO_DRIVER=offscreen` skips both
windows.

Shader stages with a source snapshot emit SPIR-V directly by default. Set `RECOMP_SHADER_EMITTER=shaderc`
to compile GLSL with shaderc for comparison. Stages without a snapshot use shaderc in either mode.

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
dual-source blending, logic ops, wide lines, anisotropy, cube arrays, custom border colors,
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

Settings > Graphics > Internal resolution draws guest render targets at 0.5x to 4x their size, in
steps of 0.5. A valid `RECOMP_LATTE_RENDER_SCALE` sets the same scale and overrides the setting. Each
target gets a scaled copy, and draws go to the copy. Sizes, copies, readbacks and sampling still see
the native target. Before anything other than a draw uses the target, the copy is blitted back into it,
with linear filtering for color formats that support it. Shaders that read `gl_FragCoord` see guest
pixel positions, and occlusion queries count guest pixels.

- Below 1x, fragment work drops with the pixel count, so this helps weak GPUs. The image is softer.
- Above 1x, each target is supersampled down to native size, which smooths edges in the passes that
  draw geometry. Post-processing that samples an earlier target reads it at native size, and the
  display shows native size.
- Only integer scales above 1x carry a pixel through the copy and back unchanged. At other scales, a
  target that is drawn over across frames, such as a history buffer, is filtered again on each trip.
- These stay at native size: multisampled and 3D targets, draws that sample their own depth buffer,
  formats that cannot be blitted, targets whose scaled size the device does not allow, and below 1x,
  targets under 128 pixels on a side, which are often the last steps of a reduction chain.
- RADV cannot blit into `D32_SFLOAT_S8_UINT`, the depth format guest depth buffers get, so on RADV a
  pass with a depth buffer stays at native size. That covers most 3D scenes; until depth and stencil
  get a resampling path of their own, the scale mostly reaches post-processing and 2D passes there.

A change takes effect with the next draw. Each target's copy at the old scale is blitted back and
freed the next time the target is drawn.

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

The renderer precompiles cached pipeline recipes during GX2 initialization. The cache is keyed by title,
Vulkan device and emitter version, and lives in `$XDG_CACHE_HOME/rpxrecomp/latte` (or
`~/.cache/rpxrecomp/latte`). `RECOMP_LATTE_CACHE_DIR` changes the directory. Setting it to an empty
value turns the disk cache off.

## Diagnostics

| Variable | Effect |
|---|---|
| `RECOMP_LATTE_FRAME_STATS=1` | Per flip: interval, drawing-thread CPU time, elapsed draw time, draw count, deferred draw count and `gpu`, the GPU time of command buffers read back since the last flip (from timestamps, so it lags the frame it is printed with) |
| `RECOMP_LATTE_STATS=<file>` | Save the counts of unsupported features to a report |

The other graphics variables are in the [environment table](runtime.md#environment-variables).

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
