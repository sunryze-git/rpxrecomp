# Graphics

Wii U titles draw through GX2, the graphics API for the console's Latte GPU.
[Recompiled GX2](#gx2) passes those calls to the [Vulkan renderer](#renderer).
A scan buffer holds the image to display on the TV or GamePad (DRC).

| Section | Covers |
|---|---|
| [Host setup](#host-setup) | Windows, shader emitter, descriptor binding and texture uploads |
| [Requirements](#requirements) | Vulkan features, tested drivers, running without a GPU, testing the fallbacks |
| [Internal resolution](#internal-resolution) | Drawing guest render targets at a multiple of their size |
| [Anisotropic filtering](#anisotropic-filtering) | Extra samples along a texture's slope |
| [Output scaling](#output-scaling) | The filter that scales the TV and GamePad pictures, picture effects and HDR |
| [Fast shader math](#fast-shader-math) | Dropping the zero rule of Latte's multiplies |
| [Multiply-add rounding](#multiply-add-rounding) | Rebuilding the console's MULADD and DOT4 rounding |
| [Debug views](#debug-views) | Wireframe and drawing without color |
| [Hacks](#hacks) | An option that trades accuracy for speed |
| [Cube map reuse](#cube-map-reuse) | Copying drawn cube faces on the GPU while guest memory still matches |
| [GX2](#gx2) | How GX2 calls reach the renderer |
| [Renderer](#renderer) | Pipeline flow, compile stalls and the pipeline cache |
| [Diagnostics](#diagnostics) | Frame statistics and the unsupported feature report |
| [Tests](#tests) | Vulkan tests, the renderer regression gate and the PowerPC differential harness |

## Host setup

The host renders with Vulkan.

| Variable | Value | Effect |
|---|---|---|
| `CAFE_UI` | `sdl` | Opens the SDL3 window instead of the Qt interface. A Qt-enabled build opens the Qt interface by default. Builds without Qt use the SDL3 window |
| `SDL_VIDEO_DRIVER` | `offscreen` | Skips both windows |
| `RECOMP_SHADER_EMITTER` | `shaderc` | Compiles GLSL with shaderc for comparison. Shader stages with a source snapshot emit SPIR-V directly by default. Stages without a snapshot use shaderc in either mode |
| `RECOMP_VK_PUSH_DESCRIPTORS` | `0`, `1` | `0` uses packed slots, `1` requests push descriptors. The extension and descriptor limits still have to support them |
| `RECOMP_VK_PUSH_REGISTERS` | `0`, `1` | `0` forces stage data, `1` is the default behavior |
| `RECOMP_VK_GPU_DETILE` | `0`, `1` | `1` forces the compute path wherever supported, `0` the CPU reference path. Only `0` also disables GPU conversions between render targets and textures |

### Descriptor binding

- For eligible fragment shaders with up to eight textures, the direct emitter packs bindless slot
  indices into push constants on RADV and Turnip.
- Other drivers use push descriptors when available.
- Direct shaders normally read register addresses from push constants, even without push
  descriptors.
- Packed slots occupy those addresses, so both stages then read them from stage data instead.
- A draw that differs from the last one only in its register constants repeats that draw's packet. Anything else
  that changes takes the whole path.

### Texture uploads

| Case | Path |
|---|---|
| Supported full slices on discrete GPUs with separate memory | GPU detiling |
| Partial rows | CPU detiling |
| Shared-memory devices | CPU |

- The renderer checks changed pages per mip and keeps unaffected slices resident.
- The BC decoder needs a whole slice when the device cannot sample compressed blocks directly.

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

Everything else is optional and has a fallback:

- BC texture decoding
- Depth clamp and bias clamp
- Dual-source blending
- Logic ops
- Non-solid fill
- Wide lines
- Anisotropy
- Cube arrays
- Custom border colors
- Mirror-clamp-to-edge
- Demote to helper
- NaN rules for single shader instructions (`VK_KHR_shader_float_controls2`)
- `VK_EXT_extended_dynamic_state3`
- Graphics pipeline libraries
- Host image copy
- Depth clip control
- Provoking vertex
- Depth bias control
- `VK_EXT_4444_formats`

> [!NOTE]
> Occlusion queries need `occlusionQueryPrecise`. Without it, a title that uses them stops with
> "precise occlusion unavailable".

### Tested drivers

| Device | Driver | Used as |
|---|---|---|
| AMD Radeon RX 9070 XT (RADV) | Mesa 26.3.1 | Vulkan 1.3, and 1.2 through `RECOMP_VK_HIDE=Vulkan1.3` |
| Intel UHD 630, Coffee Lake (ANV) | Mesa 26.1.8 | Vulkan 1.3 |
| CPU (lavapipe) | Mesa 26.3.2, LLVM 21 | Vulkan 1.3 |
| NVIDIA GeForce RTX 3050 (proprietary) | Linux proprietary driver | Tested with open raster and resource test failures ([#84](https://github.com/sunryze-git/rpxrecomp/issues/84)) |

From the feature list, we also expect AMD GCN+ on RADV and Intel Gen9+ (Skylake and newer) on ANV to work,
though older generations have not been tried. NVIDIA proprietary drivers currently have unresolved test
failures tracked in [#84](https://github.com/sunryze-git/rpxrecomp/issues/84).

NVIDIA Kepler is untested. Intel's Gen7 and Gen8 parts (Ivy Bridge to Broadwell, `intel_hasvk`) are not
supported: the driver lacks the descriptor indexing the renderer requires, so they are rejected.

On any device, the startup log lists the missing features: `Vulkan rejecting <device>: <features>`.

### Running without a GPU

Mesa's lavapipe renders on the CPU. It is slow but complete, which makes it a fallback when there is
no usable GPU. Point the loader at its manifest:

```sh
VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.x86_64.json build/recomp/host/cafe
```

### Testing the fallbacks

`RECOMP_VK_HIDE` takes a comma- or space-separated list of extension names, feature names and
`Vulkan1.3`.

- The feature names are the `VkPhysicalDeviceFeatures` and 1.2 and 1.3 fields that
  `hide_features` in `runtime/gx2_vk_device.cpp` lists. Others are ignored.
- Device selection treats the listed names as absent, so a capable driver runs the fallback paths.
- `Vulkan1.3` also creates the instance at 1.2.

For example, this runs the tests the way a minimal Vulkan 1.2 driver would:

```sh
RECOMP_VK_HIDE="Vulkan1.3 VK_EXT_extended_dynamic_state3 VK_EXT_graphics_pipeline_library \
VK_EXT_host_image_copy" make -C tests check-vulkan
```

## Internal resolution

Settings → Graphics → Internal resolution draws guest render targets at 0.5x, 1x, 1.5x, 2x, 3x or 4x
their size. A valid `RECOMP_LATTE_RENDER_SCALE` (0.5 to 4, in steps of 0.5) overrides the setting.

How the scaled copy is used:

- Each target gets a scaled copy.
- Draws and clears go to the copy.
- Normalized texture reads, including shadow comparisons, and the TV and GamePad outputs can use it
  directly.
- Cropping a padded 2D color target for a normalized read keeps the scaled pixels across draw
  submissions.
- Guest transfers, size queries, gathers and texel loads still see the native target.
- Shaders that read `gl_FragCoord` see guest pixel positions.
- Occlusion queries count guest pixels.

Above 1x, the renderer recognizes the Wii U Menu's edge filter and adjusts its two color sample
distances to the scaled pixel size. This keeps the filter from sampling across thin edges on Miis.
The luma gather still reads the native image.

### Effects of the scale

- **Below 1x:** fragment work drops with the pixel count, so this helps weak GPUs. The image is softer.
- **Above 1x:** post-processing and display can keep the extra detail from geometry passes.
- **Non-integer scales:** only integer scales above 1x carry a pixel through the copy and back
  unchanged. At other scales, a target that is drawn over across frames, such as a history buffer,
  is filtered again on each trip.

### Targets that stay at native size

- Multisampled and 3D targets
- Draws that sample their own depth buffer
- Color formats that cannot be blitted
- Targets too large for the device
- Targets under 32 pixels on a side, or under 128 below 1x, which are often the last steps of a
  reduction chain

### Depth and stencil, and changing the scale

- When a driver cannot blit depth and stencil, a compute shader resamples both planes with nearest
  filtering.
- Full clears and freshly cleared allocations skip the transfer from the native target.
- A change takes effect with the next draw. Each target's copy at the old scale is blitted back and
  freed the next time the target is drawn.

## Anisotropic filtering

Settings → Graphics → Anisotropic filtering takes up to 2, 4, 8 or 16 samples along a texture's
slope, so floors and walls seen at an angle stay sharp. A valid `RECOMP_LATTE_ANISOTROPY` (1, 2, 4, 8
or 16) sets the same level and overrides the setting.

- It applies to samplers with linear minification and a non-empty LOD range on mipmapped 2D, 3D and
  cube textures, and not to depth comparisons, 1D textures or single-level views, so point-sampled
  text, sprites and single-mip render targets keep their look.
- The device's limit caps the level, and devices without `samplerAnisotropy` ignore it.
- Off turns anisotropic filtering off.
- At every level, the setting ignores the anisotropy ratio a title asks for.
- A change applies to samplers resolved from the next draw on.

## Output scaling

Settings → Display → Scaling picks the filter that scales the TV and GamePad pictures to their place
in the window. A valid `RECOMP_OUTPUT_FILTER` sets the same filter and overrides the setting.

| Filter | Behavior |
|---|---|
| Nearest | Normally blits straight into the window |
| Bilinear (default) | Normally blits straight into the window. When shrinking a picture rendered above native resolution, it averages the source pixels by how much of the output pixel they cover. An exact 2:1 reduction gets that average from the blit itself. Other reductions use a compute shader, in stages for reductions larger than 4:1 |
| Sharp bilinear | Scales by the largest whole multiple that fits as Nearest would, then blends only across pixel boundaries, so pixels stay crisp and even at any size |
| Bicubic | Uses Catmull-Rom weights |
| FSR | Runs AMD FidelityFX Super Resolution 1: EASU upscales and RCAS sharpens. It only helps when the picture grows. A picture shown at its size, or smaller on either axis, uses Bilinear |

- Sharp bilinear, Bicubic and FSR run as a compute shader into a scratch image, which is then copied
  into the window's image. Swapchain images and the interface's images need no storage support.
- The filter applies to the composed output only. Internal resolution changes what the guest draws.

### Picture effects

The rest of the Picture group on Settings → Display works on each picture as it is shown. All are off
or neutral by default, and then the output is the same as with the scaling filter alone.

| Effect | Setting | Override |
|---|---|---|
| Anti-aliasing | Off or FXAA, based on NVIDIA FXAA 3.11 quality with the preset 39 search steps. It runs at the picture's own size, before scaling, so the filter scales the smoothed edges | `RECOMP_OUTPUT_AA` (`off` or `fxaa`) |
| Sharpening | AMD FidelityFX CAS on the scaled picture, from Off up to 100% | `RECOMP_OUTPUT_SHARPEN` (0 to 1, 0 is off) |
| Brightness, contrast, saturation | Brightness is a gamma: 150% lifts the midtones, black and white stay. Contrast is around middle gray. Saturation is against Rec. 709 luma. They apply in that order after sharpening | `RECOMP_OUTPUT_COLOR` takes all three as `brightness,contrast,saturation`, such as `1.1,1,1.2` |

Each override replaces the matching setting.

- Each effect is a compute pass into a scratch image. Sharpening and color share one pass.
- With none on, no pass runs. With only anti-aliasing and a blit filter, the smoothed picture is
  blitted into place.
- SMAA is not offered: it needs precomputed area and search lookup textures and three passes, a large
  addition for little gain over FXAA on a picture that is already final.

### HDR output

The guest draws SDR: its scan buffers hold sRGB-coded 8-bit color. HDR output is off by default.
`RECOMP_OUTPUT_HDR=on` (or a paper white such as `RECOMP_OUTPUT_HDR=250`) asks the `CAFE_UI=sdl`
window for an HDR swapchain. The composed picture, after scaling and the picture effects, is then
converted in one more compute pass:

- **Decoding.** Each pixel is decoded from sRGB to linear light, and SDR white is placed at the paper
  white, 203 nits unless set (the ITU-R BT.2408 reference white). Black stays black, and mid gray
  (128) lands at 21.6% of paper white, 44 nits at 203.
- **Highlight boost.** An optional boost (`250,0.5` is paper white 250 with a boost of 0.5) multiplies
  each pixel by `1 + boost * luma^4`, so SDR white reaches up to twice paper white while mid gray
  moves by under 1%. It is off by default.
- **Swapchain format.** HDR10 (PQ, BT.2020 primaries, 10 bits) is preferred. scRGB (16-bit float, 1.0
  is 80 nits) is the other choice.
  - A surface that offers neither keeps the SDR swapchain without a message.
  - If creating the HDR swapchain fails anyway, the window logs it and stays SDR until the next
    start.
  - With VK_EXT_hdr_metadata the swapchain also gets BT.709 mastering primaries, peak luminance of
    paper white times one plus the boost and an average light level of paper white.

HDR needs VK_EXT_swapchain_colorspace, so safe mode (`RECOMP_VK_DISABLE_OPTIONAL=1`) stays SDR.

> [!NOTE]
> Cafe's Qt windows stay SDR. Settings has no HDR option ([#14](https://github.com/sunryze-git/rpxrecomp/issues/14)).
> `QSG_RHI_HDR` requests an HDR swapchain. It leaves the library, menus and GamePad picture
> encoded as SDR, so their colors and brightness can be wrong.
>
> Qt Quick 6.12.1 [keeps SDR when a format is missing](https://github.com/qt/qtdeclarative/blob/v6.12.1/src/quick/scenegraph/qsgrhisupport.cpp#L1583-L1593).
> If Vulkan advertises HDR but rejects the swapchain, Qt's
> [basic render loop](https://github.com/qt/qtdeclarative/blob/v6.12.1/src/quick/scenegraph/qsgrenderloop.cpp#L644-L676)
> logs the failure and starts a frame anyway. Cafe gets no error signal to retry in SDR before
> [Vulkan tries to acquire an image](https://github.com/qt/qtbase/blob/v6.12.1/src/gui/rhi/qrhivulkan.cpp#L2769-L2775).
> The main and GamePad windows each need that fallback before Cafe can offer HDR.

## Fast shader math

Latte's MUL, MULADD and DOT4 give 0 for 0 times anything, infinity and NaN included. Shaders check
both operands of each of these multiplies to match.

| | |
|---|---|
| Setting | Settings → Graphics → Hacks → Fast shader math |
| Variable | `RECOMP_LATTE_FAST_MATH=1` |
| Effect | Drops the check, so the multiplies follow IEEE rules and the driver can fuse them with the following add |
| Applies | At the next start |
| Default | Off |

It is off by default because a title that multiplies an infinity or NaN by 0 then gets NaN where the
console gets 0.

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

| | |
|---|---|
| Setting | Settings → Graphics → Accuracy → Exact multiply-add |
| Variable | `RECOMP_LATTE_EXACT_MULADD=1` |
| Effect | Rebuilds the console's datapath from integer operations, so the results no longer depend on how the driver rounds or fuses float math |
| Applies | At the next start |
| Default | Off |

### Rounding model

- **MULADD:**
  1. Truncate the exact product toward zero to 26 bits.
  2. Add C exactly.
  3. Truncate the sum toward zero on a grid 25 bits below the largest exponent of the product, C and
     the sum.
  4. Round to nearest, with ties away from zero when either step dropped bits and to even otherwise.
  5. Results below the smallest normal flush to a signed zero after rounding.
  - A finite product plus an infinite C gives C.
- **DOT4:**
  1. Truncate each product to 26 bits.
  2. Add them in the order w, z, y, x. Each add is exact and then truncated toward zero on a grid 25
     bits below the largest exponent seen so far.
  3. The final round follows the MULADD rule for the last add.
  - DOT4 and DOT4_IEEE round the same way.
- **Native result kept:** zero, denormal, infinite and NaN operands, and DOT4s whose products are all
  zero.

### Accuracy

- It matches the console bit for bit on every DOT4 of two nonzero products and on nearly all MULADDs.
- MULADD near cancellation (C larger than the product, opposite signs, result one exponent below the
  product) can differ between two factorizations of the same product in console probes. The console
  does not round from the exact product there, and this model misses about 1 in 8 such inputs.
- DOT4 with three or four nonzero products that cancel misses up to about 1 in 10.
- NaN payloads are not modeled.

### Cost

The cost is ALU work, all branch free:

| Operation | Exact | Native, direct SPIR-V emitter |
|---|---|---|
| MULADD | about 170 instructions | 2 to 10 |
| DOT4 | about 460 instructions | about 40 |

On an RX 9070 XT it took 3 to 4 times the GPU time. That is why it is not the default.

| Case | GPU time, native | GPU time, exact |
|---|---|---|
| Splatoon | 3.0 ms | 9.3 ms |
| Mario Kart 8 menu | 0.48 ms | 1.85 ms |
| Menu plaza | 1.7 ms | 6.4 ms |

### Other notes

- It covers both shader emitters.
- Exact and native shaders have different stage keys and separate pipeline cache files, so neither
  prewarms the other.
- With exact multiply-add on, Fast shader math only changes the zero and special operand cases that
  keep the native result.
- Every lane of a DOT4 gets the output modifier and clamp of its first slot, as on the console, with or
  without the setting. The other slots' modifiers are ignored.

## Debug views

Settings → Advanced → Debug holds two views for finding which draw makes an effect. Both are off at
first, take effect with the next draw and are kept for the next start. Restore puts them back off.

| View | Override | Effect |
|---|---|---|
| Wireframe | `RECOMP_LATTE_WIREFRAME` (`1` or `0`) | Draws guest triangles as lines |
| Draw without color | `RECOMP_LATTE_MASK_DRAWS=<first>[-<last>]` | Runs the draws numbered from the first to the last, inclusive, with their color writes off |

A valid override sets the view and overrides the setting.

### Wireframe

- Devices without `fillModeNonSolid` ignore it.
- The polygon mode is part of the pipeline key, so wireframe draws build their own pipelines and the
  others keep theirs.
- Those pipelines are never written to the pipeline cache archive, so the next start does not begin
  with them.

### Draw without color

- Draws are numbered from 0 at each flip and count every draw the title issues, so the highest number
  is one less than `draws` in `RECOMP_LATTE_FRAME_STATS`.
- A masked draw is not skipped: it still writes depth and stencil, so later passes that depend on
  them behave as they would without the mask.
- Only its color is missing, and an offscreen target keeps what it held before the draw.

## Hacks

**Fast shader math**, under Hacks on Settings → Graphics, trades accuracy for speed and can break
games. It is off by default and applies the next time a game starts. See
[Fast shader math](#fast-shader-math).

**Restore graphics defaults** sets Renderer mode to Performance and turns Fast shader math off.

## Cube map reuse

Splatoon and Mario Kart 8 draw their reflection cube maps one face at a time and sample the cube
between faces. The first samples write the drawn faces back to guest memory or copy them into the
sampled cube on the GPU. Once a native-size face target has been copied into the sampled cube, later
frames draw straight into that face and mip of the cube image with no extra copies or readbacks. A
CPU write, non-1x render scale, or incompatible use moves the target back to its own image for a
cooldown window before it can re-enter the cube.

A face that was written back is reused only while guest memory still holds the bytes the renderer
stored:

1. The store keeps a hash of the face's bytes. Drawing the face or reloading it from guest memory
   discards the hash.
2. Before reuse, write tracking reports whether any page of the face was written since the last check.
   If one was, the bytes are hashed again and compared.
3. If a face changed, or write tracking is unavailable, the target is read back and the cube is
   uploaded from guest memory.

A face that was drawn and not written back yet is checked as well, and guest memory wins if the CPU
wrote it after the draw. The first draw of each submission to a face replaces earlier CPU writes to it.

Small faces share 4 KiB pages. A CPU write to one face keeps the pixels drawn to its neighbors, which
the renderer tells apart by their unchanged bytes. A neighbor that the
CPU rewrote with its old bytes can therefore keep its drawn pixels, unless one `GX2Invalidate` covers the
whole page or no face on the page changed.

These checks need a draw to the cube or a `GX2Invalidate` after the CPU write. Until then, repeated
samples can keep using the copy already made. The renderer treats every tiled texture this way: a CPU
write that the title does not announce does not replace a sampled copy on its own.

Measured on RADV with `RECOMP_FRAME_CLOCK=1`, three runs each. The Before columns come from the
version whose Performance mode reused faces without a check:

| Sequence | Mode | Readbacks before | Readbacks after | Uploads before | Uploads after |
|---|---|---|---|---|---|
| Mario Kart 8 title, 401 frames | Accurate | 106 | 16 | 88 MB | 37-38 MB |
| Mario Kart 8 title, 401 frames | Performance | 16 | 16 | 37-38 MB | 37-38 MB |
| Splatoon title, 1501 frames | Accurate | 689 | 283 | 3895-3987 MB | 2993-3050 MB |
| Splatoon title, 1501 frames | Performance | 283-285 | 283-285 | 3047-3082 MB | 2975-3087 MB |

## GX2

GX2 and TCL's AddrLib run as recompiled PowerPC from the OS title's `gx2.rpl` and `tcl.rpl`. TCL's
hardware calls go to the host's Latte command processor and Vulkan renderer. A program that uses GX2
does not build without both files.

Rendering is on by default. `RECOMP_LATTE_RENDER=0` records the command processor packets without
drawing them.

## Renderer

![The Latte command processor decodes draw state. Shader stages, vertex buffers and texture views feed a Vulkan draw. A scan copy supplies the TV or GamePad image.](graphics-pipeline.svg)

The [Latte command processor](../runtime/latte_cp.cpp)
decodes the packets that GX2 writes. To draw a textured surface, the renderer needs a Vulkan pipeline
for the active shaders and an image for the texture.

| Part | Role |
|---|---|
| [Surface layout](../runtime/gx2_surface.cpp) | Determines the size and alignment of each mip level |
| [Resource tracking](../runtime/gx2_vk_resources.cpp) | Connects the guest memory ranges to images and views |

The renderer pulls vertex data from GPU buffers and binds sampled images by index. A render target can
feed another draw as a texture before anything reaches the [display](#output-scaling).

### When compilation blocks a draw

![A worker builds a missing pipeline while the renderer retains draw inputs. A dependent scan copy waits for the draw. Reusing a ready pipeline skips the compile.](graphics-draw.svg)

When a draw needs a new pipeline, the renderer keeps its inputs while a worker compiles
the shaders and builds the pipeline. In this example the renderer needs to copy the
result to a display buffer before the pipeline is ready. That copy has to wait for the
draw to finish. A later draw that samples the same pixels would also have to wait.
The bars show the order of events. Their lengths are illustrative.

- `RECOMP_LATTE_SYNC_SHADERS=1` waits for the compile at each draw instead.
- Guest time stands still while the command processor waits for a compile. The console has no such
  wait, and a guest thread that sleeps instead of waiting for the GPU could otherwise reuse memory
  that late GPU writes still target. A driver can also compile inside a clear or copy. Guest time
  advances at most one refresh during each uninterrupted burst of command recording, up to submission.
  Running guest threads and sound continue while the clock stands still.
- With or without that flag, stage and program caches in memory are bounded.
- On devices with fast graphics pipeline linking, workers can build the vertex and fragment libraries
  in parallel. The first draw uses the fast link while an optimized link runs in the background.
  A cold draw can still stall when its result is needed before the libraries are ready.
- Native Linux builds compile the five fixed texture upload and readback shaders to SPIR-V
  and include them in the host. The driver creates each compute pipeline on first use.
  Cross-builds compile the same shaders at runtime.

### Pipeline cache

- When a title first opens Vulkan, a worker loads its recipe archive while the main thread
  creates the driver pipeline cache. If the device is already open or the archive key changes,
  the renderer loads the matching archive during GX2 initialization. When Cafe's window starts a
  title, the archive starts loading as the window's device is created.
- The renderer starts precompiling cached pipeline recipes during GX2 initialization.
- Workers take shaders and pipelines requested by draws before starting another cached recipe.
  If a draw needs a queued recipe, the worker builds it once and the draw uses that result.
  Work already running in the driver can still delay the draw.
- For larger archives it queues more recipes as the title requests pipelines, so early results stay
  available.
- The archive holds up to 4,096 pipeline recipes and 256 stream-out kernels, and at most 512 MiB.
  Stream-out kernels are compute pipelines. Workers build the archived ones at startup, and a new
  one compiles on the renderer thread during its first draw.
- Every save rewrites the whole archive, so the next one waits at least 20 times as long as the last
  one took. A failed save is tried again after at least 10 seconds and at exit. The first failure is
  logged.
- A driver pipeline cache over 128 MiB is left out at the next start, and the first save with new
  pipelines replaces it. The recipes rebuild the pipelines that the title uses.
- The cache is keyed by title, Vulkan device and emitter version.
- It lives in `$XDG_CACHE_HOME/rpxrecomp/latte` (or `~/.cache/rpxrecomp/latte`).
- `RECOMP_LATTE_CACHE_DIR` changes the directory. Setting it to an empty value turns the disk cache
  off.

## Diagnostics

| Variable | Effect |
|---|---|
| `RECOMP_LATTE_FRAME_STATS=1` | Per flip: interval, drawing-thread CPU time, elapsed draw time, GPU timings, waits, transfers and shader counters |
| `RECOMP_LATTE_STATS=<file>` | Save the counts of unsupported features to a report |
| `RECOMP_LATTE_STATS_VERBOSE=1` | List individual known-benign hardware setup registers in the unsupported feature report instead of a one-line summary |

The other graphics variables are in the [environment table](environment.md).

Frame statistics fields:

| Field | Meaning |
|---|---|
| `gpu` | Sum of command buffer durations in milliseconds as the recorder collects completed timestamps |
| `gpu_batches` | Should track `submits` |
| `cached_pipelines` | Pipeline requests found in the recipe cache |
| `shader_wait` | Time blocked on compilation, including stream-out kernels, in milliseconds |
| `guest` | Guest execution thread CPU time (including HLE) on Linux, in milliseconds |
| `present` | Swapchain acquire and present call time, in milliseconds |
| `vsync` | Time spent sleeping in the vsync thread, in milliseconds |
| `wakes` | Number of vsync thread wakes since the previous flip |
| `handovers` | Context handovers across recompiled-coreinit vehicles since the previous flip |
| `process` | Total host process CPU time across all threads on Linux, in milliseconds |

- The `gpu` samples lag submission. Average over a steady interval and check that `gpu_batches`
  tracks `submits`.
- Both GPU counters stay zero when timestamps are unavailable.

### Capture and replay

A capture records a window of a title's GPU command work. Replaying it runs the same commands through
the command processor and renderer without the title, so two builds can be timed on identical work.

In the development shell, record 60 frames of the Menu using the [bench](bench.md).
A relative filename puts the capture in the job's private output directory, where the title
can write it with isolation enabled. Use the job ID printed by submit in the wait command.

```sh
umask 077
scripts/bench.py submit shots menu --cold --frames 1300 \
  --env RECOMP_LATTE_CAPTURE=menu.latte --env RECOMP_LATTE_CAPTURE_START=1200 \
  --env RECOMP_LATTE_CAPTURE_FRAMES=60 --env RECOMP_LATTE_SYNC_SHADERS=1
scripts/bench.py wait JOB_ID --timeout 360
```

Use the directory reported as `images` for `OUTPUT` below. Keep a private copy outside the
bench for long-term use. The bench eventually expires old jobs.

```sh
scripts/bench.py run --timed -- build/recomp/host/cafe --latte-replay "$OUTPUT/menu.latte" --passes 5
```

- Recording scans guest memory repeatedly and can be slow. Allow extra frames for capture to
  start at an idle boundary. A recording of 300 frames can take about a gigabyte.
- The file appears under its name once the last frame is recorded. Until then it ends in `.partial`.
- **Captures contain title data. Keep them out of the repository and do not share them.**
- A build reads only its own capture format version.

Replay runs offscreen. It does three passes to warm up and then the measured ones, 3 by default. It
prints each frame and pass, then the mean and the spread (highest pass minus lowest).

| Field | Meaning |
|---|---|
| `cp` | CPU time of the command processor and renderer thread, in milliseconds |
| `minstr` | Instructions that thread ran in user mode for the same work, in millions, or 0 without access to a hardware counter |
| `gpu` | GPU time that completed since the previous frame. It depends on the GPU's clock speed |
| `draws` | Draws the command processor ran |
| `flushes`, `submits` | Renderer batches and queue submissions |

- Replay stops with an error when a frame's draws or retired submissions differ from the recording.
- `--hash` adds a hash of each shown image. Compare hashes between builds to check that a change draws
  the same. Leave it off when timing, because it reads every image back.
- The settings of the running build apply, so set `RECOMP_LATTE_RENDERER_MODE` and similar variables
  the same way for both builds.
- Other programs slow `cp` down, mostly in bursts, but hardly change `minstr`. Compare small changes by
  `minstr`, and check `cp` on an idle machine as well: `minstr` does not show cache misses or time in the
  kernel.
- Replay has no guest threads competing for the CPU, and it submits work without the live batching and
  deferral. Confirm a kept change in the title itself.
- Matching hashes do not show that the image is right, only that both builds draw the same one. Compare
  a new capture with screenshots of the title once.
- Every pass starts from the render targets that existed when the capture started, loaded from guest
  memory. A multisampled target keeps one sample per pixel, and multisampled depth is only kept when it
  is uniform. Targets that share memory start with the same bytes.
- The HOME overlay taking the GPU during a capture is not supported. An occlusion query that is open
  when the capture starts may not replay.

## Tests

Run these in the dev shell.

### Vulkan tests

```sh
make -C tests check-vulkan
```

The raster cases run four at a time. Set `VULKAN_JOBS=1` to run them one by one.

Checks shader ABI reflection, raster readbacks, descriptor lifetimes and both scan images, offscreen.

- The fixture covers raster draws, multisampled textures, depth and stencil tests, geometry shaders,
  stream out, OSScreen, foreground surface transfers and sampling BC textures produced by a draw.
- The title cases cover the Menu plaza and grid, the root splash and the HOME applets.
- Set `VK_DRIVER_FILES` to one ICD manifest to test a particular driver.
- CI runs this suite on lavapipe. In a container, allow `userfaultfd`: a default seccomp profile blocks it,
  and the cases that need write tracking then fail.

```sh
make -C tests check-vulkan-wsi
```

On a Wayland desktop, this exercises FIFO presentation, resize, minimize, error recovery and teardown on
native Wayland and on X11, through a private Weston/Xwayland instance. Set the make variable `VK_ICDS`
to a space-separated list of manifest paths to repeat it on each driver.

### Renderer regression gate

`scripts/render-gate.py` does this:

1. Boots the HOME Menu and Mario Kart 8 sequentially for fixed frame counts with the frame-locked
   clock (`RECOMP_FRAME_CLOCK=1`) and `RECOMP_LATTE_FRAME_STATS=1`, on reflinked copies of the virtual
   NAND.
2. Captures TV and GamePad PNGs at fixed frames.
3. Compares them against a baseline directory with `tests/shot_diff.py`.
4. Prints per-frame CPU/GPU timings plus a one-line verdict.

The verdict is `RENDER GATE: PASS`, `FAIL`, or `SKIP`. When the host binary, bundles, IOSU, root or
virtual NAND are absent, it prints `RENDER GATE: SKIP (...)` and exits 0.

```sh
# 1. Record a baseline on a known-good build
scripts/shell.sh python3 scripts/render-gate.py --record build/scratch/render-gate-base

# 2. Check a new build against that baseline
scripts/shell.sh python3 scripts/render-gate.py --baseline build/scratch/render-gate-base
```

| Option | Effect |
|---|---|
| `--titles menu` or `--titles mk8` | Check a single title |
| `--out <dir>` | Pick the scratch directory |
| `--nand <dir>` | Override the source virtual NAND (copied with `cp -a --reflink=always`, never modified) |

#### Recorded tolerances

Tolerances in `scripts/render-gate.py` and `tests/latte_menu_test.py` are based on repeated
`RECOMP_FRAME_CLOCK=1` runs on RADV under varying host load.

- Byte-exact comparison (`channel_tol=0`, `max_diff_percent=0`) is kept only for deterministic cases
  (such as `gx2_vk_raster_test` and the frame-locked HOME Menu clock bar, which matched `0/409920` px
  across async and sync).
- Full Menu and MK8 captures allow a bounded per-pixel and per-image margin for 1-2 frame phase jitter
  on animated overlays driven by background asset loading:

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

Included in `scripts/check.sh`. It does this:

1. Generates recompiled C functions from raw 32-bit PowerPC machine code through the real translator
   (`src/bin/ppc_diff_gen.rs`).
2. Compiles them with `runtime/recomp.mk` flags.
3. Compares full register, flag, FPSCR and memory state against an independent PowerPC 750CL
   reference interpreter (`tests/ppc_reference.h`).

Covered families:

- FPSCR control and rounding-mode barriers
- Single-precision and paired-single/quantized conversions
- `lwarx`/`stwcx.` reservations (including multi-context ABA and 32-byte granule interference)
- Guest `setjmp`/`longjmp`
- Integer, rotate/mask/shift, carry/overflow, compare/CR, and load/store
