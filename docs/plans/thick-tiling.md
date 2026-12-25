# Thick tiling

**Goal:** 3D textures in tile modes 3 and 7 give the texels a Wii U gives, on the CPU path and in the GPU kernels, without
title or driver checks ([#277](https://github.com/sunryze-git/rpxrecomp/issues/277)).

## Finding

One model matches the console's result in all 30 `tex_tiling` cases, texel for texel. The rules are in
[Console behavior](../console-behavior.md#volume-tiling).

The odd result, 12,288 values for 16,384 texels at 128 bits in mode 7, is the split of tiles above 2 KiB. The halves of
neighboring groups of slices overlap, so 4,096 texels share their bytes with 4,096 others. We copy that, since a title's
data is read this way on the console.

The two 8-bit cases where mode 7 already differed from mode 4 have another cause: the pitch. Mode 4 pads a width of 64 to
128 elements, mode 7 does not.

Everything about a thick tile depends on the slice alone, so the loops over texels do not change for thin modes.

## Done criteria

1. `surface_test` compares a digest of the console's texels for all 30 cases with `read_level`. It fails before the fix in
   the 15 cases of modes 3 and 7 and passes after it.
2. `gx2_vk_raster_test tiling-parity` does the same for the GPU kernel on RADV and lavapipe, and compares modes 0 to 16
   with `read_level`.
3. `texel-pipe-parity` and `depth-transcode` cover modes 3 and 7 for uploads, tiling, merges and conversions.
4. A replay of `tex_tiling` equals the console in all 30 cases, on RADV and lavapipe with both emitters.
5. `level_rows` finds every row a dirty byte range touches in modes 3 and 7 (`check_dirty_rows` in `surface_test`).
6. Reading and tiling thin textures takes the same time as before, within the noise, on the CPU and the GPU.
7. The titles we have are searched for modes 3 and 7. If one uses them, its picture is compared before and after.
8. The full suite passes on the final head.

## Chunks

- [x] A layout model checked against the console result.
- [x] `slice_group` and its users on the CPU: `for_each_element`, `level_rows`, `slice_in_window`.
- [x] The kernels (`tiling_glsl`) and `TexelPipe`, which checked bounds as if each slice had its own bytes.
- [x] `merge_reconciled` in `gx2_vk_resources.cpp`, for the same reason.
- [x] Tests and docs.
- [x] GPU test runs, the replay and the CPU speed.
- [x] Title runs, review and the full suite.
- [ ] GPU speed of thin textures.

## Later

- Ask the console: 16 and 64 bits per texel, block-compressed volumes, and what drawing or `GX2CopySurface` into a mode 7
  surface at 128 bits writes where the halves overlap.
- Ask the console how it lays out tiled elements of 24, 48 and 96 bits, then fix ours ([#296](https://github.com/sunryze-git/rpxrecomp/issues/296)). On `main` too, writing a macro tiled
  slice of them loses bytes, since an element can cross a 256-byte group. In mode 7 the damage now lands mostly in a
  neighboring slice, before it was in the slice itself.
- Volumes always upload through the CPU, because `TexelLevel::of` excludes them. The kernels handle their layout now.

## Progress

- 2026-12-25: criteria 1 and 5 done. On the old code `surface_test` fails in exactly the 15 cases of modes 3 and 7. With the
  fix it passes with and without workers and under ThreadSanitizer.
- 2026-12-25: criterion 7, files: about 100,000 texture headers in the installed titles and the dumps on this PC (`Gfx2` and
  `FTEX`, also inside `Yaz0`) hold no volume and no texture in mode 3 or 7. This does not cover packed formats of a title's own,
  6 `Yaz0` blocks that did not decode, or volumes a title creates while it runs.
- 2026-12-25: criterion 6, CPU: 8 thin cases (8 to 32 bits, BC1, BC3, 16x16 to 1024x1024), old and new alternating, best of 10
  processes each, one thread. Reads change by -11.5% to +0.4%, writes by -27.8% to +1.1%. The first version took 12% more
  instructions in mode 2, so the tile's address is now worked out once per tile. The PC was not idle.
- 2026-12-25: criteria 2, 3 and 4 done at `c42eb0c4`. `tiling-parity`, `texel-pipe-parity` and `depth-transcode` pass on RADV and
  lavapipe. On RADV `texel-pipe-parity` skips D24_UNORM_S8_UINT, which that driver does not have. The old code fails
  `tiling-parity` on both. The replay of `tex_tiling` equals the console in all 30 cases, on both drivers with both emitters.
- 2026-12-25: slop check of the whole diff: nothing to remove.
- 2026-12-25: review by gpt-6.3-astra at `f05a3b68`: criteria 1 to 5 met, 6 to 8 still open at the time, no fault in the measured
  layout. It found two cases outside it. Elements of 24, 48 and 96 bits corrupt a neighboring slice in mode 7: checked
  with a probe, an older fault in modes 4 and 7 alike. Drawn layers that share bytes at 128 bits are stored in layer
  order: what a console does is not known. Both are documented and neither changed the code.
- 2026-12-25: issue #296 filed for the older fault. Rebased onto `cb6e8568`. The full suite, the three GPU tests and the replay
  pass on that tree (criteria 2 to 4 and 8), skipping homebrew (no devkitPPC), the UCDB files and D24_UNORM_S8_UINT on RADV.
- 2026-12-25: criterion 7, title runs: a host that logs each surface the renderer decodes. The Menu, Mario Kart 8 and Splatoon
  draw an 8x8x8 array in mode 3 and read it as a volume. Splatoon also reads an 8x8x4 volume of 8 bits in mode 3. Wind Waker,
  Pikmin 3 and Minecraft use none, and no title used mode 7. The runs cover the bench's short scenes only.
  Before and after, the closest pair of Menu runs has the same GamePad picture and 0.19% different TV pixels. Splatoon differs
  by 3.3 to 4.1%, and 4.0 to 4.5% between runs of one build. Mario Kart 8 looks the same by eye. Its race goes differently in
  every run, up to 85% between two runs of one build, so its pixels prove nothing.

## Friction

- `tiled_level_copies` in `latte_gpu_test.cpp` compared `read_level` with a frozen copy of the old code, thick modes included, and
  stops every mode of `gx2_vk_raster_test`. It now follows the console.
- Title runs failed because the bundles in the main checkout had an older ABI than the host next to them.
- `gh issue view --comments` prints nothing for an issue without comments. `--json title,body,comments` works.
- The first title survey could not have found anything. It read the log of the host's GX2 size queries, which stays empty when a
  bundle runs the recompiled GX2 library. Its filter also hid the frame lines, so the bench could not confirm the private NAND
  and failed the run. The survey now logs each surface the renderer decodes.
