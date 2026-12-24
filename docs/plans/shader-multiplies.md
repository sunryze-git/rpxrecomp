# Cheaper exact shader multiplies

**Goal:** cut GPU time per draw. Latte's MUL, MULADD and DOT4 give 0 when either operand is zero or subnormal, even
times infinity or NaN. Checking both operands of every multiply was the largest avoidable shader cost found on a
GPU-bound device. The check gets cheaper and stays exact. No title or vendor checks.

The scope started as reading guest constants through uniform buffers. That missed criterion 2 (see Progress), and the
same measurements pointed at the multiplies.

## Done criteria
1. `make -C tests check-vulkan` commands and `make test-core` pass on RADV with validation on.
2. A GPU-bound device gains at least 1 ms of GPU time per frame, in at least 3 alternating runs.
3. A fast desktop GPU and a tile-based GPU show no slowdown outside run-to-run noise, CPU and GPU time per frame.
4. `gx2_vk_raster_test hardware-measurements` passes on every driver at hand. It multiplies all pairs of 14 edge values
   with MUL, MULADD and DOT4, and fails with `RECOMP_LATTE_FAST_MATH=1`.
5. Every speed result also reports CPU and GPU use.
6. **manual (user):** games look right on a real display.

## Design
- `min(|x|, |y|) < FLT_MIN ? 0 : x * y`, with NMin so a NaN operand never hides a zero.
- Drivers may assume there is no NaN, and SignedZeroInfNanPreserve does not cover NMin. So the check's own
  instructions carry VK_KHR_shader_float_controls2 decorations, and other instructions keep their defaults. Without
  the extension, and in safe mode, the magnitudes are compared as integers: exact, but no faster than before.
- The result does not depend on whether the driver flushes subnormals: a flushed one is 0, a kept one is below FLT_MIN.
- This replaces the exponent masks and the reuse of masks for repeated constants (#62), which is not needed any more.
- The shaderc emitter keeps its own check. It is not the default.

## Progress
- [x] Uniform buffers for guest constants: measured and dropped. 0.7 ms less GPU time per frame on the GPU-bound
      device, 0.4 ms more CPU time, no change on a tile-based GPU.
- [x] Final multiply code and the all-pairs test.
- [x] First review: the float form needs declared NaN rules. Added, with the integer form as fallback.
- [x] Second review: the module-wide mode does not cover NMin. Replaced by per-instruction rules.
- [x] Vulkan commands on RADV with validation, both forms included; `make test-core`.
- [ ] Final measurements.

## Friction
- The first exactness check ran test cases that never reached these multiplies. The fast math control, which must
  fail, showed it.
- Whole-pass GPU timing names a pass after its first operation, which first looked like slow clears.
- A test variable (`RECOMP_VK_READBACK_STRICT=1`) left in the shell aborted a series of game runs.
- Desktop builds disturb measurements that another session runs on the same machine.

- A demo reel is not a repeatable scene: its cuts and loads land on different frames in every run.
- A CMake build folder cannot be copied to a new path.

## Later
- Test only the other operand when one is a normal literal: 15 to 26% of the multiplies in the heaviest shaders.
