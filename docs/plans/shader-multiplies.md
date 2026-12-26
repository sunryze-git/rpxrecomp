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
- [x] Final measurements. Each pair alternates the old and new build.
  - UHD 630 (NAS), Menu plaza: GPU 24.17 to 22.93, 24.16 to 22.79, 24.14 to 22.84 ms (1.2 to 1.4 ms less), GPU busy
    87% both, about 1 core of CPU both. Three earlier pairs gained 0.8, 0.7 and 1.0 ms.
  - RX 9070 XT: GPU 1.37 to 1.30 ms, CPU unchanged, GPU busy 20%.
  - Adreno 750 (Steam Frame), 3 pairs: GPU 6.75 to 6.54 ms, about 59 FPS both, GPU busy 40%, CPU time unchanged.
- [x] Constant operands: only the other operand is tested, and a zero or subnormal constant makes the product 0. That
      is 2 SPIR-V instructions less per multiply, 3 in the integer form. `gx2_shader_abi_test` runs all pairs of the 14
      edge values with one as a literal, which `hardware-measurements` does not. GPU time is not measured yet.
- [ ] Manual: a look at games on a real display.
- [ ] ANV: `hardware-measurements` stops at a border color check for format 008, also without this change. The
      multiply cases run first and pass.

## Friction
- The first exactness check ran test cases that never reached these multiplies. The fast math control, which must
  fail, showed it.
- Whole-pass GPU timing names a pass after its first operation, which first looked like slow clears.
- A test variable (`RECOMP_VK_READBACK_STRICT=1`) left in the shell aborted a series of game runs.
- Desktop builds disturb measurements that another session runs on the same machine.

- With a constant +0.0 product, RADV takes +0.0 + x for x and returns -0.0 for x = -0.0. Only running the shaders
  showed it. That addition now keeps the sign of zero.
- A demo reel is not a repeatable scene: its cuts and loads land on different frames in every run.
- A CMake build folder cannot be copied to a new path.
