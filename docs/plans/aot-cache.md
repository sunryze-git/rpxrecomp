# Private AOT Cache & Data-Free Code Generation

## Goal
Deter redistribution of recompiled native artifacts produced by `rpxrecomp` without requiring accounts, network access, hardware fingerprinting, or a TPM:
1. **Data-free code cache + dump verification:** Remove embedded guest data sections (`.incbin`) from compiled `.so`/`.dll` artifacts. Verify original RPX/RPL/`fw.img` files (structure + SHA-256) and load guest data sections from them at runtime.
2. **Private, version-locked AOT cache:** Store compiled artifacts in `cafe`'s private cache directory (`$XDG_CACHE_HOME/rpxrecomp` / `%LOCALAPPDATA%\rpxrecomp\cache`), keyed by dump hash, ABI version, build ID, and target CPU level.
3. **No persistent intermediates in release builds:** Gate `--no-build` and keeping intermediate C/IR/assembly/object/Makefile files behind a dev feature, and compile release builds in an ephemeral private temporary directory.

## Phases & Done Criteria

### Phase 1: Data-free code cache + dump verification
- PowerPC: `RECOMP_ABI_VERSION` bumped; `RecompSection` drops `data` pointer and records source section index; `RecompModule` records original filename and SHA-256. `recomp_image.S` and `sec_*.bin` removed.
- Runtime (`cafe`): verifies original RPX/RPL SHA-256 and section headers at launch, decompresses `SHF_RPL_ZLIB` sections as needed, and loads section data into guest memory. Fails cleanly on missing, truncated, or modified dumps.
- IOSU: `IOSU_ABI_VERSION` bumped; `IosuBundle` records `fw.img` SHA-256 and segment file offsets; `iosu_image.S` and `seg_*.bin` removed. `iosu::start()` verifies and loads segments from `fw.img`.

### Phase 2: Private, version-locked AOT cache
- `cafe` and `rpxrecomp` share a private cache directory layout (`$XDG_CACHE_HOME/rpxrecomp` / `%LOCALAPPDATA%\rpxrecomp\cache`).
- Compiled bundles export `recomp_build_id`; `cafe` rejects mismatched build IDs / ABIs.
- `cafe` can resolve a title/dump path directly to its cached `.so`/`.dll`.

### Phase 3: Ephemeral intermediates in release builds
- `--no-build` and persistent intermediates gated behind `dev-artifacts` Cargo feature (or `cfg(debug_assertions)`).
- Release builds compile in a `0700` temp directory and clean it up on exit/error.

## Friction
(None yet)
