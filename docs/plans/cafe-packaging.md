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

7. Developers can run `make test-ui` on its own. Confirm a clean run and an incremental run. Keep the same coverage in the full suite. Give the built artifact one repeatable acceptance command that fails if it needs the developer environment.

## Development workflow

Run independent work in parallel against the same base and explicit package layout. Each author tests the behavior they change. Integrate finished commits as they arrive. Run the packaged acceptance checks against the same file whose checksum is recorded for delivery. Save commands, timings, logs and failures by commit. Run the combined suite before the single independent review. Fix blockers, defer minor findings, and repeat review only for material implementation changes.

## Contract

The AppDir contains usr/lib/cafe with bin/cafe, bin/rpxrecomp, runtime/, scripts/setup.sh, scripts/system-titles.txt and toolchain/bin/. AppRun exports CAFE_PACKAGE_ROOT pointing at this absolute read-only root and CAFE_BUILD_ROOT pointing at the absolute XDG cache directory rpxrecomp/recomp. Export RECOMP_ROOT, RECOMP_IOSU and RECOMP_BUNDLES as its root, iosu and bundles children. Preserve existing XDG data, settings and saves. Prepend toolchain/bin to PATH and use its cc, c++, make, python3 and bash. Packaged builds skip host and Cargo. Developer builds retain existing behavior.

## Chunks

- [ ] Installed paths and prebuilt setup. UI, runtime, Rust, scripts/setup.sh and related tests. Run setup and Qt tests.
- [ ] Relocatable offline compiler payload. packaging/linux/toolchain.sh ROOT and supporting files. Compile and link without developer tools.
- [ ] AppImage assembly and desktop integration. packaging/linux/build.sh and AppRun. Exercise the artifact and desktop metadata.
- [x] Clean environment acceptance harness. packaging/linux/tests/ and isolated fixtures. Run packaged checks against final image.
- [x] Extract reusable headless UI tests into make test-ui and document when to run them.
- [ ] Integrate, validate real launches, document use and limitations, then independent review.

## Progress

Based on d94746b5. User approved packaging and parallel implementation.

- c837bfce adds offline acceptance checks. A separate Debian 13 root filesystem launched Xvfb with no host development tools visible. End-to-end testing awaits the integrated image.
- cef219ff adds `JOBS=2 make test-ui`. Clean and incremental runs passed in 149 and 34 seconds on the development machine. A full-suite dry run confirmed each UI test runs once. The full integrated run remains pending.

## Friction

The first extraction missed the modstore build prerequisite and duplicated tests. Reusing check-modstore and running from a clean build directory caught and resolved this. The no-space messages were deliberate test fixtures.

The machine has no appimagetool or mksquashfs on PATH. Package creation must account for these build dependencies.

## Later

Flatpak and native Windows packaging follow Linux acceptance.
