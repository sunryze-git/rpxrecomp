# Read guest constants through uniform buffers

**Goal:** cut GPU time per draw. Guest shaders read their constants through buffer addresses, which most drivers
compile to one memory load per read. Reads at fixed positions move to dynamic uniform buffers, which drivers can load
into registers ahead of the shader. No title or vendor checks.

## Done criteria
1. Raster test commands and `make test-core` pass on RADV with validation on, with uniform constants on and off.
2. A GPU-bound device gains at least 1 ms of GPU time per frame, in at least 3 alternating runs. Otherwise the change
   is dropped and only the result is recorded.
3. A fast desktop GPU and a tile-based GPU show no slowdown outside run-to-run noise, CPU and GPU time per frame.
4. Relative register reads, indexed blocks and reads past a short block return the same values as before.
5. Every speed result also reports CPU and GPU use.
6. **manual (user):** games look right on a real display.

## Chunks
- [ ] Prototype behind `RECOMP_VK_UNIFORM_CONSTANTS`, so both sides of a comparison use one binary.
- [ ] Measure. Decide on criterion 2.
- [ ] Tests, documentation and the default.
- [ ] One independent review.

## Design
- Each stage upload chunk owns a descriptor set with one dynamic uniform buffer over the whole chunk.
- Four set indices follow the texture sets: registers and stage data, for the vertex and the fragment stage. Separate
  sets are needed because the four uploads can sit in different chunks.
- Registers and stage data start at `minUniformBufferOffsetAlignment`. Chunks have spare room after the last byte, so
  the fixed range never passes the end of the buffer.
- Other reads stay as they are: relative registers, indexed blocks, texture records and loops.

## Progress

## Friction

## Later
- The viewport, alpha reference and clip planes in the stage data are still read through the address.
