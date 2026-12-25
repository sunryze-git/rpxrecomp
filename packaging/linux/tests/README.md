# Offline Cafe acceptance

Run as a regular user on x86-64 Linux with Python 3, Bubblewrap, unprivileged
user namespaces and enough scratch space for the extracted image and build.
Use a trusted package and a separate minimal root filesystem: Debian 13, or with
`-f packaging/linux/tests/Containerfile.<name>` Ubuntu 24.04, Fedora 43 or Arch Linux. The
following preparation uses rootless Podman and needs network access once.
Keep the root filesystem outside the checkout. Use a fresh output directory.
The test unpacks the image in the temporary directory, about 700 MB. Set `TMPDIR`
if `/tmp` has less.

```sh
rootfs=$(mktemp -d)
podman build -t cafe-acceptance packaging/linux/tests
podman export "$(podman create cafe-acceptance true)" | tar x -C "$rootfs" --exclude='dev/*'
python3 -B packaging/linux/tests/acceptance.py "$rootfs" build/appimage/Cafe-x86_64.AppImage
```

The same command accepts an extracted AppDir containing AppRun in place of the
image. The test itself needs no network, FUSE, display, GPU or console files.
The root filesystem provides Xvfb, xwininfo, Mesa lavapipe and ordinary desktop
runtime libraries. It must have no development tools, Python, Nix or checkout.
Bubblewrap mounts it read-only, creates private network and PID namespaces,
and exposes only the test scripts, generated inputs, package and disposable
profile. Each phase has a five-minute timeout. Run with two build jobs.

The first phase starts Cafe without a Vulkan driver and expects a window with the
reason. The two GUI launches after it use the real executable, with the desktop shortcut
prompt disabled. For an image they exercise its extract-and-run mode from
two read-only directories. The test checks the mapped Cafe window, Vulkan
and setup guide traces, then verifies a preference migration, NAND manifest,
synthetic save and compiled files after relocation. This checks persistence
across a move of the same release. It does not time cache reuse or exercise
an incompatible upgrade.

For the compilation phase only, a read-only bind mount substitutes a shell
probe for bin/cafe in the extracted package. AppRun supplies its environment.
The probe checks tool resolution, retries setup after a missing firmware file,
and builds a NAND and one synthetic ARM process through setup.sh. It builds
the root RPX and a game folder directly with the packaged recompiler.
The tiny PowerPC programs return immediately and have no imports. They skip
the retail coreinit and graphics libraries whose export layouts the full
console setup requires. No compiler or recompiler is mocked. The test does
not click the guide, verify its pixels, exercise cancellation or play a game.
