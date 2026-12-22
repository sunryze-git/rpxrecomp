# Cafe application packaging

## Goal

Ship one launchable Linux x86_64 AppImage. A user opens Cafe, supplies their own console and game files, and plays without a checkout, terminal, Nix, development tools or a network connection.

## Done criteria

1. Build the actual AppImage with packaging/linux/build.sh. Verify desktop metadata, icon, file size, checksum, included license information and a user-level way to launch it from the desktop. No console data, secrets, local paths or games in the payload.
2. Open it from an unrelated directory and a filename with spaces on a clean Linux environment. Verify Qt, Vulkan and the setup guide with a private profile. No writes beside the executable. Record minimum platform requirements.
3. From the packaged environment compile synthetic IOSU, root and game programs without system compilers, Cargo, Nix or network. Exercise first-run setup, progress, errors, cancellation and retry where feasible. Check source builds still pass.
4. Replace or move the application and launch again. Verify preferences, storage and saves survive. Reuse compatible compiled games and rebuild stale ones. Check paths containing spaces.
5. Verify real gameplay using isolated copies of locally provided data when available. Keep that evidence private. Physical controller and another Linux PC are manual (user).
6. Run JOBS=4 make -j4 test and package acceptance checks after integration. Resolve blockers then one independent review of the complete scope.

## Contract

The AppDir contains usr/lib/cafe with bin/cafe, bin/rpxrecomp, runtime/, scripts/setup.sh, scripts/system-titles.txt and toolchain/bin/. AppRun exports CAFE_PACKAGE_ROOT pointing at this absolute read-only root and CAFE_BUILD_ROOT pointing at the absolute XDG cache directory rpxrecomp/recomp. Export RECOMP_ROOT, RECOMP_IOSU and RECOMP_BUNDLES as its root, iosu and bundles children. Preserve existing XDG data, settings and saves. Prepend toolchain/bin to PATH and use its cc, c++, make, python3 and bash. Packaged builds skip host and Cargo. Developer builds retain existing behavior.

## Chunks

- [ ] Installed paths and prebuilt setup. UI, runtime, Rust, scripts/setup.sh and related tests. Run setup and Qt tests.
- [ ] Relocatable offline compiler payload. packaging/linux/toolchain.sh ROOT and supporting files. Compile and link without developer tools.
- [ ] AppImage assembly and desktop integration. packaging/linux/build.sh and AppRun. Exercise the artifact and desktop metadata.
- [ ] Clean environment acceptance. packaging/linux/tests/ and isolated fixtures. Run packaged checks against final image.
- [ ] Integrate, validate real launches, document use and limitations, then independent review.

## Progress

Based on d94746b5. User approved packaging and parallel implementation.

## Friction

None yet.

## Later

Flatpak and native Windows packaging follow Linux acceptance.
