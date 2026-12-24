# Keep a compromised guest inside its window

## Goal

A title that an attacker controls, through its own netcode or a crafted file, must not reach host memory,
host files or the build. This scope fixes the escapes the 2026-12-23 audit reproduced. A sandbox for the
title's process is a separate scope.

## Done criteria

Each fix has a regression test that fails without it, except those listed under Progress.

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

- [x] gpu: `latte_cp`, `gx2_surface`, `gx2`, HLE copies in `gx2_vk_renderer`
- [x] hle: `memory`, `kernel`, `coreinit`, `threads`, `avm`
- [x] jumps: `ppc.h`, setjmp and save points in `emit` and `emit_llvm`, `contexts`
- [x] build: names in `emit`, `iosu`, `recomp.mk`, links in `title`
- [x] storage: `nand`, `ios_fsa`, `fs`
- [x] network: `ios`, `ios_socket`
- [x] ui: `remote`, `performance.h`, compile requests, text formats
- [x] second audit round: linear store-back and depth reload (`gx2_vk_resources`, `gx2_surface`), `FSOpenFile`
      and `SAVEOpenFile` modes, handle reuse in `do_open`
- [x] counterexample round: broadcast and multicast, voice sample addresses, gather pipe and save area races,
      3-byte tiled surfaces, host.mk quoting, bounds on queues, microphone states and registers
- [x] text and address round: one copy of each guest string, refusing other hosts while the host's own addresses
      are unknown, DLL link quoting, a bound on GX2 context states
- [x] guest memory sweep of every raw access in `runtime/`: registers of a running context, FSA close, OpenSSL
      input, IOSU buffers, format widths, render target planes, a bound on kernel messages

## Progress

- All chunks are on the branch. `5006e5d7` passes `cargo test`, `check-vulkan`, `check-ui` and the rest of
  `check`, run as four parts with a build directory each. Optional checks that need console files were skipped.
  `host.mk` also builds the real host there.
- Titles can broadcast only to a port that they hold alone, and on Windows not at all without
  `RECOMP_NETWORK_HOST=1`. LAN play was not tested with a title.
- No regression test: the depth reload, the descriptor copies in `gx2_vk_renderer` and `GX2GetLastFrame`, the
  gather pipe and save area name races, the H.264 SEI race, the FSA close race, the certificate copies, the IOSU
  buffer checks, the context check in `host_SwitchStack`, the DLL link quoting, and the bounds on microphone states, registers, GX2
  context states, FS callbacks and kernel messages. Reproducers outside the repo cover the depth reload and the
  gather pipe and save area races.
- The sweep gave about 390 verdicts on raw guest memory accesses and found nothing above medium severity. It read
  the code; it does not prove that no such access is left. Two reviewers then found no hole or regression in the
  fixes, only the cube array and 3D depth cases that `5006e5d7` covers.
- The audit's reproducers, rebuilt against this branch, no longer get through: packet race, unit heap, driver
  callbacks, stale setjmp and context, surface copy, linear store-back, depth reload, renames and mounts, host
  connections, buffers past the window, names in the build, and backslash paths under Wine.
- **Criterion 11 is missed.** Decoding is 4.5% slower on a mixed synthetic stream and 7.4% on small packets
  (medians of 30 alternating runs), about 1 ns a packet. A copy on the stack that skips SET packets was slower.
  No title was measured.
- Bundles need one rebuild: the setjmp change raises the bundle ABI to 6.
- The maintainer play-tested the branch and asked to publish it (criterion 12).

## Friction

- The shared `sccache` server kept a worker's temporary directory after that shell ended, and every other
  build failed. `shell.nix` sets the wrapper, so it must be cleared inside the shell.
- A long `TMPDIR` breaks `discord_test` through the socket path limit.
- A guard hook takes `git checkout --detach` in a linked worktree for a branch switch in the main checkout.
- A deletion check blocked a Python edit script in a heredoc that deleted nothing.
- A commit that broke `fs.cpp` passed its targeted tests, which do not build that file. The full suite caught it.
- Two confirmed audit findings were assigned to no chunk, and nothing compared the audit's list with the plan.

## Later

- Run each title in a `bwrap` sandbox.
- One checked helper for guest pointers and lengths, with guard pages around the windows.
- Vulkan robustness features, with a frame time measurement.
- Bounds on the sampler cache, shader translation output and the pipeline recipe cache.
- Fuzz the packet, shader, H.264 and IOS parsers.
- Confirmed by the audit, low severity and not fixed:
  - Imported mods with a native plugin are enabled without a question that names it as native code.
  - HLE shader translation has no bounds checks for relative register access or push depth.
  - The HLE texture watch hashes guest pages without checking that they are mapped.
  - The direct SPIR-V emitter emits an invalid module for control flow op 0x14 in a straight-line shader.
  - No hardening flags or stack probes, and one 4 KiB guard page under guest stacks.
  - Guest memory is at a fixed host address.
  - A title can grow the host's driver, H.264 decoder, FSA client, sync object and settings tables without a
    limit. That uses up host memory and reaches nothing else.
