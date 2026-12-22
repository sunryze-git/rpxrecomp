# Private AOT Cache & Data-Free Code Generation

## Goal
Deter redistribution of recompiled native artifacts produced by `rpxrecomp` without requiring accounts, network access, hardware fingerprinting, or a TPM:
1. **Data-free code cache + dump verification:** Remove embedded guest data sections (`.incbin`) from compiled `.so`/`.dll` artifacts. Verify original RPX/RPL/`fw.img` files (structure + SHA-256) and load guest data sections from them at runtime.
2. **Private, version-locked AOT cache:** Store compiled artifacts in `cafe`'s private cache directory (`$XDG_CACHE_HOME/rpxrecomp` / `%LOCALAPPDATA%\rpxrecomp\cache`), with one entry per title. `cafe` checks the ABI version, build ID, CPU level and original file hashes when it loads one.
3. **No persistent intermediates in release builds:** Compile in a private temporary directory unless `--keep-build` or `--no-build` asks to keep the C/IR/assembly/object/Makefile files.

## Phases & Done Criteria

### Phase 1: Data-free code cache + dump verification
- PowerPC: `RECOMP_ABI_VERSION` bumped; `RecompSection` drops `data` pointer and records source section index; `RecompModule` records original filename and SHA-256. `recomp_image.S` and `sec_*.bin` removed.
- Runtime (`cafe`): verifies original RPX/RPL SHA-256 and section headers at launch, decompresses `SHF_RPL_ZLIB` sections as needed, and loads section data into guest memory. Fails cleanly on missing, truncated, or modified dumps.
- IOSU: `IOSU_ABI_VERSION` bumped; `IosuBundle` records `fw.img` SHA-256 and segment file offsets; `iosu_image.S` and `seg_*.bin` removed. `iosu::start()` verifies and loads segments from `fw.img`.

### Phase 2: Private, version-locked AOT cache
- `cafe` and `rpxrecomp` share a private cache directory layout (`$XDG_CACHE_HOME/rpxrecomp` / `%LOCALAPPDATA%\rpxrecomp\cache`).
- Compiled bundles export `recomp_build_id`; `cafe` rejects mismatched build IDs / ABIs.
- Builds without `-o` go to the cache, and `cafe` lists them. A stale or broken bundle never stops the others from loading.

### Phase 3: Ephemeral intermediates in release builds
- Builds compile in a `0700` temp directory inside the output, clean it up on success, error and interruption, and publish the bundle by renaming it.
- `--keep-build` and `--no-build` keep intermediates. The `dev-artifacts` feature is gone: it broke the documented PGO, Windows and incremental builds.

## Decisions
- The cache key does not hash the build's inputs. Every build runs in full and replaces its title's entry, so a key could only pile up old variants of the same title. Skipping an unchanged build would need one.

## Later
- Skip a build whose inputs, options and recompiler have not changed.
- Check an outdated IOSU bundle when the library opens. Today starting a title reports it.

## Friction
- The guard for shared checkouts also blocks `git switch --detach` in a linked worktree when the same command later enters the main checkout.
