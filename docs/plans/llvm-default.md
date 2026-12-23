# LLVM as the default backend

## Goal

On x86-64 Linux, `scripts/setup.sh`, `rpxrecomp` and the Cafe AppImage compile titles with the LLVM
backend unless `--backend c` is given. Other platforms and PGO keep C.

## Done criteria

1. `rpxrecomp` without `--backend` writes `.ll` files on x86-64 Linux and C elsewhere (`cargo test`).
2. The AppImage carries Clang, and its toolchain compiles LLVM IR offline
   (`packaging/linux/toolchain/tests/test.py`).
3. The packaged app compiles a program without any tools of the host
   (`packaging/linux/tests/acceptance.py`).
4. Mario Kart 8 and Splatoon compile with the AppImage's own Clang, and both start.
5. A missing `clang`, PGO and other platforms get an error that names the fix.
6. The Rust tests and `make -C tests check` pass.

## Chunks

- [x] Source builds: default, errors, documentation, `shell.nix`
- [x] AppImage: Clang in the toolchain, tests, documentation
- [ ] Real games with the AppImage's toolchain
- [ ] Full checks and review

## Progress

- The toolchain test passes with Clang 23.1.6.

## Friction

- `toolchain/tests/test.py` fails inside `scripts/shell.sh`: Nix's `ldconfig` has no cache. Run it with
  the host's Python.
- Assembling the toolchain in `/tmp` hit its disk quota. Use a folder under `build/`.

## Later
