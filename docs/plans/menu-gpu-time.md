# Less GPU time per Wii U Menu frame

**Goal:** cut the GPU time of a Wii U Menu frame with bit for bit the same image, by a change that helps every title.
No approximations, title checks or vendor checks.

## Done criteria
1. The GPU work of one Menu frame is measured by draw, copy, compute, barrier and idle gap, and ranked.
2. Each kept change saves GPU time per frame in 3 or more alternating runs.
3. A kept change has a test that compares its texels with the CPU reference and fails when the change is broken.
4. A desktop GPU shows no slowdown.
5. `make -C tests check-vulkan` and `make test-core` pass on the final code.

## Chunks
- [x] Frame breakdown.
- [x] Copy depth into a color texture without tiling it, when both use the same layout (`gx2_vk_texel.cpp`).
- [x] Try cheaper zero checks around shader multiplies.

## Progress
- Draws take most of the frame. After them come copies, depth read as a color texture, and gaps where the GPU waits.
- Reading a depth target as a texture of the same texel size and tiling went through guest tiling in three compute
  passes. It is now an image to buffer to image copy. Other formats, layouts and partly drawn arrays still
  use the compute path.
- `gx2_vk_raster_test depth-array-views` covers the copy for 16-bit and 32-bit depth, cropped, with one and two layers.
  It fails if the copy leaves out the last row.
- Dropped, no gain:
  - Comparing against 0 so the driver could join compare and select: it did not, and shaders grew slightly.
  - One test per dot product with a branch to the exact form: slightly slower in one pair of runs.

## Friction
- Game bundles built before an ABI change do not load, so measuring started with rebuilding them.

## Later
- Draws that sample their own target copy the whole target first, because their scissor covers all of it. Exact
  bounds need the positions of skinned meshes, so the guest's vertex shader would have to run on the CPU.
- Multiply checks with a known operand could be dropped. Few operands are literals, so the expected gain is small.
