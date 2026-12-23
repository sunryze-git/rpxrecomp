# LLVM as the default backend

## Goal

On x86-64 Linux, `scripts/setup.sh`, `rpxrecomp` and the Cafe AppImage compile titles with the LLVM
backend unless `--backend c` is given. Other platforms and PGO keep C.

## Done criteria

1. `rpxrecomp` without `--backend` writes `.ll` files on x86-64 Linux and C elsewhere (`tests/backend_test.py`).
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
- [x] Real games with the AppImage's toolchain
- [ ] Full checks and review

## Progress

- The toolchain test passes with Clang 23.1.6, with hostile compiler settings in the environment.
- The package acceptance test passes in all three phases on Debian 13.
- The AppImage grew from 102 to 183 MB, nearly all of it LLVM's libraries.
- With only the AppImage's tools and 12 jobs, on a computer busy with other work, Mario Kart 8 compiled in
  306 s (609 s with `--backend c`) and Splatoon in 331 s. Mario Kart 8 reached its menu and Splatoon its
  title screen. No races or matches were played.
- Review by GPT 6.3 Astra: `setup.sh` could not choose C, and a program without LLVM functions skipped the
  checks for a missing Clang and PGO. Both are fixed, with `tests/backend_test.py`. The package acceptance
  test now also checks that Clang was used.

## Friction

- `toolchain/tests/test.py` fails inside `scripts/shell.sh`: Nix's `ldconfig` has no cache. Run it with
  the host's Python.
- Assembling the toolchain in `/tmp` hit its disk quota. Use a folder under `build/`.
- The acceptance test fails with "no mapped Cafe window, setup guide trace or settings file" when `/tmp` is
  nearly at its quota, because Cafe cannot save its settings. Set `TMPDIR` to a folder on disk.

## Later

- Building a kept folder again with the other backend leaves the first one's sources there. They are not used.
