# Forced MSAA

This page studies whether the renderer could force 2x, 4x or 8x MSAA on guest render targets as an
enhancement, without changing what the guest reads back.

> [!NOTE]
> Nothing here is implemented. The picture setting for anti-aliasing is FXAA
> ([picture effects](../graphics.md#picture-effects)).

| Section | Covers |
|---|---|
| [Summary](#summary) | The conclusion |
| [Targets](#targets) | How guest targets get their sample count today |
| [The scaled-copy mechanism](#the-scaled-copy-mechanism) | The internal resolution copy that forced MSAA would sit under |
| [Read-back paths](#read-back-paths) | Each way the guest reads a target, and what forced MSAA needs |
| [Recommended design](#recommended-design) | The eight-step design |
| [Cost](#cost) | Memory and bandwidth |
| [Post-process AA](#post-process-aa) | FXAA compared with forced MSAA |
| [Size of the work](#size-of-the-work) | Estimate |
| [Risks](#risks) | What could go wrong |

## Summary

Forced MSAA can be added without changing what the guest sees, as a multisampled layer under the
internal resolution copy (`ScaledCopy`).

- Every native access already settles that copy first, so a resolve that runs in the same place
  keeps all guest read-back paths on single-sample images.
- It only smooths triangle edges in passes that draw geometry into color and depth.
- It does nothing for alpha-tested cutouts, shader aliasing, or lighting done in a later fullscreen
  pass.
- The setting should be experimental and off by default.
- It is worth building only if a title shows a clear gain over FXAA and internal resolution.

> [!IMPORTANT]
> Do not force samples on the native target images. The native image's sample count drives guest
> semantics in many places (listed under [Targets](#targets)), and changing it would put every
> target on the guest-MSAA code paths.

## Targets

- Color and depth targets are cached per guest address in `Resources::colors` and `depths`. The
  sample count comes from the guest surface's `aa` field (`runtime/gx2_vk_resources.cpp:42`), and a
  target is reallocated when it changes (`gx2_vk_resources.cpp:447`).
- A draw picks its sample count from `PA_SC_AA_CONFIG` (`regs->sample_log2`) and drops to single
  sample when a format or the depth format lacks that count (`runtime/gx2_vk_raster.cpp:3158-3173`).
  The pipeline takes the attachment's count (`gx2_vk_raster.cpp:3219`, `3270`;
  `runtime/gx2_vk_pipeline.cpp:239-241`).
- Guest MSAA targets are real Vulkan multisampled images with special rules:
  - Saving a target to guest memory keeps the multisampled backing alongside, because guest memory
    cannot hold samples (`gx2_vk_resources.cpp:1421-1430`).
  - A CPU write never reloads a multisampled target (`gx2_vk_resources.cpp:1792`, `814`, `949`).
  - A stream-out alias of a multisampled target is unsupported (`gx2_vk_resources.cpp:1604`).
  - Copies resolve or expand between sample counts (`copy_color`, `gx2_vk_resources.cpp:967-1000`;
    `expand_color`, `541-590`).
  - Depth read-back resolves with an empty dynamic rendering pass and `VK_RESOLVE_MODE_SAMPLE_ZERO_BIT`
    (`gx2_vk_resources.cpp:1077-1103`). Tests: `srgb_msaa`, `depth_readback(true)` and
    `foreground_msaa` in `tests/latte_gpu_test.cpp:573`, `1552`, `3695`.

Forcing samples on the native image would send every target through these rules:

- Every CPU-written target would stop reloading.
- Stream-out on any target would fail.

## The scaled-copy mechanism

`runtime/gx2_vk_scale.cpp` keeps a second image per eligible target:

- `scaled_target` (`gx2_vk_scale.cpp:296-343`) creates the copy and brings it up to date from the
  native image. It uses per-subresource write counters (`synced`, `newer`), a blit, a compute
  resample for depth, or a clear when the native image holds only its initial clear.
- Draws and guest clears go to the copy (`gx2_vk_raster.cpp:1994-2002`, `runtime/gx2_vk_renderer.cpp:145-153`),
  and `scaled_drawn` marks it newer (`gx2_vk_scale.cpp:359-365`).
- `settle_scaled` blits newer subresources back to native (`gx2_vk_scale.cpp:374-386`). The recorder
  calls it before any other access to the native image: `Recorder::use`, `transfer_pair`,
  `queue_image_access` and `image_access` (`runtime/gx2_vk_recorder.cpp:567`, `577-578`, `914`,
  `958`). This is the containment property forced MSAA needs.
- `scaled_source` hands the copy to readers that can use it directly: normalized texture sampling
  (`gx2_vk_raster.cpp:2286-2287`, `2349-2351`), queued crops (`gx2_vk_resources.cpp:2303`) and
  TV/GamePad scans (`gx2_vk_renderer.cpp:303-308`).
- Eligibility is all or nothing per rendering scope (`scales_attachments`, `gx2_vk_raster.cpp:1285-1290`):
  - Single-sample 2D targets only (`scales`, `gx2_vk_scale.cpp:285-294`).
  - Never a draw that samples its own depth.
- Recorder discards roll the bookkeeping back (`preserve_scaled`, `gx2_vk_recorder.cpp:406-421`).

## Read-back paths

For each path: what it touches today, and what forced MSAA needs if the multisampled image lives
under the scaled copy.

| Path | Today | Forced MSAA needs |
|---|---|---|
| Normalized sampling of an earlier target | `scaled_source` copy, or native after settle (`gx2_vk_raster.cpp:2286`, `2349`) | A single-sample image. Resolve the samples into the copy first. Shaders declare `sampler2D`, so a multisampled view cannot be bound. |
| Texel loads, gathers, size queries (`use.native_texels`) | Native, settled by the recorder | Nothing new: the settle resolves. |
| Sampling a target that is also bound as color in the draw | `snapshot` settles, then copies (`gx2_vk_resources.cpp:2760`) | Nothing new. |
| Depth as texture, including shadow compares | `scaled_source` for normalized reads, native otherwise | A depth/stencil resolve. Vulkan 1.2 is required (`runtime/gx2_vk_device.cpp:243`), so `SAMPLE_ZERO` depth and stencil resolve is always available. `MIN`/`MAX` are optional and give no consistent gain. Sample 0 does not always match averaged color at edges, which can leave thin halos in depth-based fog, DOF or SSAO. |
| Draw that samples its own depth (feedback loop) | Excluded from scaling (`gx2_vk_raster.cpp:1286`) | Stays excluded. It draws at native, so the next forced scope must expand native back into the samples (see risks). |
| TV/GamePad scan | `scaled_source` or native (`gx2_vk_renderer.cpp:303-317`); prepared captures skip images with a copy (`runtime/gx2_vk_display.cpp:269`, `282`) | A resolve before `scaled_source` returns. The existing guest-MSAA resolve at `gx2_vk_renderer.cpp:310-316` would no longer be hit for forced targets. |
| CPU readback, `store_target`, `copy_depth` | `readback_plane` refuses multisampled images (`gx2_vk_recorder.cpp:683`) and goes through `image_access`, which settles | Nothing new beyond the settle resolve. |
| Guest copies and resolves (`copy_surface`, `resolve_color`) | `copy_color` through the recorder, which settles both sides | Nothing new. A copy into a target bumps native writes, so the next forced draw must expand. |
| CPU uploads and reloads into a target | `upload_plane` refuses multisampled images (`gx2_vk_recorder.cpp:709`); native is written | The next forced draw expands native into the samples. |
| Guest clears | `clear_target` clears the copy (`gx2_vk_renderer.cpp:145-153`) | Clear the multisampled image. `vkCmdClear*Image` accepts multisampled images. |
| Occlusion queries | One query per scope. Counts are divided by `scale²` (`gx2_vk_raster.cpp:2057`, `1233`) | Divide by `scale² × samples`. With `VK_QUERY_CONTROL_PRECISE_BIT`, a query counts samples. |
| `gl_FragCoord` | Rescaled to guest pixels (`runtime/gx2_shader.cpp:2585`) | Unchanged. Without sample shading it is still the pixel center. |

## Recommended design

Add an optional multisampled image to `ScaledCopy` and keep `copy.image` single-sample. Everything
that reads `copy.image` today keeps working.

1. **Key.**
   - The copy is keyed by `(scale, samples)`.
   - Allow a copy at scale 1 when samples > 1.
   - `scale_size` and `scales` change accordingly, and `retire_scaled` also retires on a samples change.
2. **Eligibility.**
   - Force samples only on scopes with both a depth attachment and a color attachment, where the
     device supports the count for every attachment format (`supported_samples`).
   - Skip depth-only scopes: shadow maps gain nothing, and doing so avoids the costliest depth resolves.
   - Skip color-only scopes unless the target already has a multisampled layer, so fullscreen
     post-processing passes do not ping-pong.
   - Never force samples on guest-MSAA targets, 3D targets or depth-feedback draws.
3. **Draw.**
   - Bind the multisampled image as the attachment.
   - Set `state.samples` to the forced count before the pipeline is requested.
   - Today the scale decision (`gx2_vk_raster.cpp:3339-3343`) comes after `request_pipeline` (`3301`)
     and after `texture_records` sets `depth_feedback`, so this decision has to move ahead of the
     pipeline request.
4. **Lazy resolve.**
   - Track `msaa_newer` per subresource. `scaled_drawn` sets it.
   - Resolve when a reader needs single samples: in `settle_scaled`, and in a new recorder-taking
     variant of `scaled_source`.
   - Color uses `vkCmdResolveImage`, like `Recorder::resolve_color`. Depth and stencil use the
     empty-pass `SAMPLE_ZERO` resolve from `copy_depth`.
   - At scale 1 the resolve can go straight into the native image. Above or below 1x it goes into
     `copy.image`, then the existing blit runs.
   - The raster fast path that skips a flush when the copy is current (`gx2_vk_raster.cpp:2287`) has
     to treat unresolved samples as pending: flush, then resolve.
   - Resolving at the end of every scope through `pResolveAttachments` is simpler but costs a full
     resolve per scope, and a target can be revisited many times per frame.
5. **Expand.**
   - When native has writes the samples lack, color uses `expand_color` (`gx2_vk_resources.cpp:541`).
   - Depth needs a new fullscreen pass that writes `gl_FragDepth` and, for stencil,
     `VK_EXT_shader_stencil_export`, which the device setup does not enable today.
   - Without it, or for any target that keeps needing re-expansion, drop the multisampled layer and
     mark the target ineligible.
   - Edge samples lost to an expand come back on the next draw.
6. **Queries.** Multiply `OcclusionScope::area` by the sample count.
7. **Setting.**
   - Add `graphics.msaa` (off, 2, 4, 8) and `RECOMP_LATTE_MSAA` like internal resolution, applied
     from the next draw.
   - Cap the count by `framebufferColorSampleCounts` and `framebufferDepthSampleCounts`.
   - At internal resolutions above 2x, cap at 2x or turn it off.
8. **Tests.** Mirror `scaled_recording` and `scaled_depth` (`tests/latte_gpu_test.cpp:2556`, `1509`)
   at 4x: round-trip native, CPU depth readback, occlusion counts, scan output, and a discarded
   recording that restores the layer.

### Alpha-tested foliage

- Alpha test runs as a shader `discard` keyed off push constants (`gx2_vk_raster.cpp:3276-3277`;
  `uses_alpha_test` in `gx2_shader.cpp:2599`). Coverage-only MSAA shades once per pixel, so cutout
  edges stay aliased.
- Per-sample shading on alpha-tested draws (`sampleShadingEnable`, `minSampleShading = 1`) would
  smooth them at N times the fragment cost of those draws. The pipeline already supports it
  (`gx2_vk_pipeline.cpp:240-241`), and a device without `sampleRateShading` refuses it
  (`gx2_vk_pipeline.cpp:171`). Make it a sub-option.
- Alpha-to-coverage is not a safe default. It changes how cutouts look and interacts with blending.
- The guest's own alpha-to-mask is ignored today: `GX2SetAlphaToMask` is a no-op
  (`runtime/gx2.cpp:455`), and nothing reads `DB_ALPHA_TO_MASK`. Wiring the guest's alpha-to-mask
  to `alphaToCoverageEnable` is a separate fix worth tracking.
- Interpolators without the guest centroid flag (`gx2_shader.cpp:2553-2563`) are sampled at the
  pixel center. On edge pixels that center can lie outside the triangle, so texture atlases can
  bleed at polygon edges. Forcing centroid would change derivatives and mip selection, so leave it.

## Cost

Bytes per pixel:

- RGBA8 is 4.
- Depth `D32_SFLOAT_S8_UINT` is about 5 (4 + 1), and it is what `depth_format()` prefers
  (`gx2_vk_resources.cpp:603-607`).

The figures are for one color and depth pair at the 1280x720 TV size, before driver compression.

| Setting | Samples stored | Memory | One full resolve (read + write) |
|---|---|---|---|
| 1x, no MSAA | 0.92 M | 8.3 MB | none |
| 1x, 4x MSAA | 3.7 M | 33 MB, + 8.3 MB native | ~33 MB + 8 MB |
| 1x, 8x MSAA | 7.4 M | 66 MB | ~66 MB + 8 MB |
| 2x scale, 4x MSAA | 14.7 M | 133 MB, + 33 MB copy | ~133 MB + 33 MB |
| 4x scale, 4x MSAA | 59 M | 531 MB | ~531 MB + 133 MB |

- Fragment shading stays at one invocation per pixel without sample shading. Rasterization, depth
  test and blending traffic grow with the sample count, partly offset by AMD and NVIDIA MSAA
  compression.
- With lazy resolves, the extra traffic is one resolve per read of each forced target per frame,
  usually the scan plus one or two texture reads.
- Changing the setting compiles a new pipeline for every draw, because pipelines and cache recipes
  are keyed by sample count (`runtime/gx2_vk_prewarm.cpp:16`, `87`). Expect stutter on the first run
  after a change. The disk cache then holds recipes for both counts.
- For comparison, 2x internal resolution shades 4 times the pixels and stores 4 times the memory,
  but smooths everything, including alpha test, shader aliasing and deferred lighting.

## Post-process AA

FXAA on the composed output (the filter path in `runtime/gx2_vk_filter.cpp`) is what ships today.

Strengths compared with forced MSAA:

- It works in every title, whatever the rendering technique, including lighting done in a later
  fullscreen pass, alpha test and shader aliasing.
- It touches no guest-visible state, costs one pass at output size, and needs no pipeline
  recompiles.

Drawbacks:

- It softens the HUD and text because it runs after composition.
- It cannot recover sub-pixel geometry.
- It does not fix temporal shimmer.

Forced MSAA:

- Can recover sub-pixel geometry and leaves the HUD sharp, but only for forward-shaded geometry.
- Many renderers of this console's era shade in a later fullscreen pass or apply their own FXAA.
- No title was measured for this report, so which titles benefit is still open.
- MSAA under a resolved G-buffer averages normals and material IDs at edges and can make lighting
  artifacts worse.

## Size of the work

- Internal resolution took about 320 lines and eight follow-up fixes.
- Forced MSAA touches the same places plus a depth expand shader, the pipeline decision reorder, and
  lazy resolves in the raster fast path.
- Estimate: 600 to 900 lines across `gx2_vk_scale`, `gx2_vk_raster`, `gx2_vk_renderer`,
  `gx2_vk_resources`, the settings UI and `latte_gpu_test`, plus a title validation pass.
- It is medium sized, and most of the risk sits in the raster scope logic.

## Risks

- **Depth expand.** Native writes to a forced depth target (feedback draws, guest copies, CPU
  reloads) need a shader expand with stencil export, or the layer is dropped. Titles that alternate
  between feedback and normal depth passes would pay a full expand on every switch.
- **Scope splits.** All attachments in a scope must share a sample count. A target forced in one
  pass and paired with an ineligible attachment in another settles and re-expands each time, which
  costs bandwidth and loses edge samples.
- **Raster ordering.** Moving the sample decision ahead of the pipeline request, and treating
  unresolved samples as pending in `sample_texture`, changes hot code in `gx2_vk_raster.cpp`. That
  is where the internal resolution follow-up fixes landed.
- **Visual.** Depth resolved as sample 0 does not match averaged color, which can leave edge halos
  in depth-based effects. Atlases can bleed without centroid. Alpha-tested cutouts stay aliased
  unless sample shading is on.
- **Memory.** Combined with high internal resolutions, the memory use is large (531 MB per pair at
  4x scale and 4x MSAA). The setting must be capped.
- **Value.** The gain is unproven in the titles under test. Validate on one forward-rendered title
  before building beyond a spike.
