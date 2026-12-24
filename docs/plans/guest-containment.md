# Keep a compromised guest inside its window

## Goal

A title that an attacker controls, through its own netcode or a crafted file, must not reach host memory,
host files or the build. This scope fixes the escapes the 2026-12-23 audit reproduced. A sandbox for the
title's process is a separate scope.

This branch stays local until the maintainer picks a time to publish it.

## Done criteria

Each fix has a regression test that fails on `c152df36` and passes here.

1. The Latte command processor reads each packet field it checks once, so a guest write between check and
   use changes nothing: `latte_test`.
2. Surface copies work on a host copy of the guest's descriptor and refuse sizes past the hardware's:
   `check-surface`.
3. The unit heap, the host driver callbacks and the system thread entry refuse guest values out of range,
   and `OSDynLoad_FindExport` finds no runtime-internal function: `kernel_test`, `coreinit_test`.
4. A guest `longjmp` or context load never resumes a host frame that has returned: `contexts_test`, `cargo test`.
5. No name in an RPX or a title directory can add C, assembly, Make or shell text to a build: `cargo test`.
6. A guest cannot rename or remove a directory above a protected one, write through a merged directory, or
   leave the storage with a backslash: `nand_test`, `ios_test`.
7. IOS refuses buffers that pass the end of the 4 GiB window and absurd vector counts: `ios_test`.
8. Titles cannot connect or send to the host itself unless allowed, and offline titles receive nothing: `net_test`.
9. Cafe's window survives any message from a title's process, shows names as plain text, and builds a title a
   running game asked for without a question only if its files are as installed: `make test-ui`.
10. `make test-core` and `make test` pass.
11. Command processor speed is unchanged within noise on the same synthetic stream.
12. **Manual (user):** rebuild and play a title, online and offline.

## Chunks

- [ ] gpu: `latte_cp`, `gx2_surface`, `gx2`, HLE copies in `gx2_vk_renderer`
- [ ] hle: `memory`, `kernel`, `coreinit`, `threads`, `avm`
- [ ] jumps: `ppc.h`, setjmp and save points in `emit` and `emit_llvm`, `contexts`
- [ ] build: names in `emit`, `iosu`, `recomp.mk`, links in `title`
- [ ] storage: `nand`, `ios_fsa`, `fs`
- [ ] network: `ios`, `ios_socket`
- [ ] ui: `remote`, `performance.h`, compile requests, text formats
- [ ] second audit round: linear store-back and depth reload (`gx2_vk_resources`, `gx2_surface`), `FSOpenFile`
      and `SAVEOpenFile` modes, handle reuse in `do_open`

## Progress

## Friction

## Later

- Run each title in a `bwrap` sandbox.
- One checked helper for guest pointers and lengths, with guard pages around the windows.
- Vulkan robustness features, with a frame time measurement.
- Bounds on the sampler cache, shader translation output and the pipeline recipe cache.
- Fuzz the packet, shader, H.264 and IOS parsers.
