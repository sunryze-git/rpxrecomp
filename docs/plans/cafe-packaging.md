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

Added after the review of the finished package:

8. Without a usable Vulkan driver, Cafe logs the cause and shows it in a message that needs no Vulkan. This covers source builds.
9. The required glibc is measured from the packaged files. The launcher tells an old glibc from a system that cannot run the package at all. The docs say what to do when nothing opens.
10. Dumps, firmware, games and mods are chosen in the desktop's own dialog where there is one, starting in the home folder. Opening the right dump or game folder is accepted when the picker returns one of the folders in it.
11. The commit or tag shows in Settings, Logs and `--version`. A new commit neither invalidates compiled games nor recompiles anything but the version.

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

- c837bfce adds offline acceptance checks. A separate Debian 13 root filesystem launched Xvfb with no host development tools visible. The integrated image passed those checks.
- cef219ff adds `JOBS=2 make test-ui`. Clean and incremental runs passed in 149 and 34 seconds on the development machine. A full-suite dry run confirmed each UI test runs once. The integrated results follow below.

### Integrated results

- At 792b4c3c with the focused log change committed as 0e99cc54, `make -j3 test-ui` passed in 103 seconds and `make -j3 test` passed in 163 seconds. The latter logged one Preferences and one Modstore invocation. Four checks lacked a Wii U toolchain, D24 depth format, shader corpus or real UCDB files. The subsequent packaging changes affect the builder, launcher and documentation.
- At 6217873c, `make -j6 package` produced a 105925112 byte Linux x86_64 AppImage. SHA-256 was `d436c216f6dacfbbadd95ee0504909b76d6e4aa7b0c8f2a69bfcf5821352e691`. The build reused the builder and compiler cache. The host needs glibc 2.41 and fusermount3 for ordinary desktop launch.
- The offline acceptance command in packaging/linux/tests/README.md passed. Both launches used the actual image. The separate compilation probe used its extracted tools. It checked missing firmware, retry, synthetic builds and persistence across relocation. Desktop installation and removal kept an unrelated cafe.png intact.
- A private profile compiled IOSU, root and Splatoon offline from copies using the packaged toolchain before final assembly. The final AppImage launched this bundle on RADV to character selection. The Library also launched the game with Return and opened the running strip with Escape using a software-rendered Qt window. This does not establish a full retail import through the GUI, an upgrade between versions, physical controller behavior or another GPU.

### Review fixes

- Criterion 8: with no driver, and with required features hidden, a private KWin session showed the message through zenity. Under Xvfb without zenity, SDL drew it itself. A source build logged the same line and started zenity, but had no working display to show it on. On Wayland with neither zenity nor X11 there is only the log line.
- Criterion 9: the files need glibc 2.39, not the builder's 2.41. Ubuntu 24.04 and Debian 13 root filesystems both passed the acceptance command, which opens the window on lavapipe under Xvfb and compiles synthetic programs. No game ran there and no real graphics driver was tried. The launcher's two messages were checked with a raised limit and a helper that cannot start, not on NixOS or musl.
- Criterion 10: the KDE and GTK portal dialogs opened in the home folder in a private KWin session, and a folder chosen in the KDE one was saved. Without a file chooser portal, Qt's own dialogs opened there instead, and opening a dump whose first folder is slccmpt01 was accepted. A test covers the same for games. No full KDE or GNOME login session was tried. Source builds keep the picker their Qt chooses.
- Criterion 11: a changed version alone added about two seconds to an incremental build, for one small file and linking.
- An independent review of these fixes found no blocker and two small problems, both fixed: a tag with quotes broke the version line, and a folder inside a game without an app.xml was not recognized.
- `make -j3 JOBS=3 test` passed on the final code in 191 seconds. Four checks were skipped, for a Wii U toolchain, D24 depth format, shader corpus and real UCDB files.
- `make -j3 package` at b3fd0f97 produced a 106015224 byte AppImage. SHA-256 is `515e7e698f83881560e8f7664afcf96d9eadd1d1a4635f5a97e49be11741eeb9`. It passed the acceptance command on both root filesystems. An image of the same code before the two small fixes opened a real library on RADV and ran two games from it.

## Friction

The focused UI tests do not link the Vulkan host, so two mistakes there showed only in the full suite: an unresolved version symbol, and an exception type outside std::exception.

The first extraction missed the modstore build prerequisite and duplicated tests. Reusing check-modstore and running from a clean build directory caught and resolved this. The no-space messages were deliberate test fixtures.

The machine has no appimagetool or mksquashfs on PATH. Package creation must account for these build dependencies.

The first game build was interrupted and resumed separately. Editing the running test script broke its final reporting step, so the full suite was rerun after edits stopped. Virtual X input failed on the private Wayland display. Xvfb lacked DRI3, so the Library control check used software Qt rendering. A concurrent launch correctly refused locked storage. Capture helpers that waited for a closed window were stopped after the game exited.

## Later

Before publishing, arrange corresponding source distribution for the bundled toolchain. Check a physical controller, a second PC and a real upgrade.

Flatpak and native Windows packaging follow Linux acceptance.

## Final verification

The single independent review of 6217873c passed offline acceptance and found no packaged launch blocker. It identified one CLI ownership problem. The regression reproduced an unowned runtime link being overwritten. Commit 67830f18 records generated links in the existing ownership manifest and stages them until output validation passes. All six output tests passed. Existing unrecorded links require a fresh build directory.

On 67830f18, `make -j4 test` passed in 121 seconds with the same four skips. The rebuilt AppImage passed checksum and offline acceptance again. Its SHA-256 is `4fc5b24910d4dfd97b8e27ea7ab237f3287c00abf3d49449a2da7c8c047930fc`. Three private Vulkan runs launched Splatoon from the Library, opened the running strip and exited without a crash report. One forced software Qt run under Xvfb logged a heap abort in QGuiApplication teardown despite returning zero. A repeat exited cleanly. The software-only failure remains unexplained.
