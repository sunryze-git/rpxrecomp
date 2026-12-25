<!-- Complete the lines marked with TODO, then publish. -->
rpxrecomp turns games from your own Wii U into programs for your PC. It is experimental, and not every game runs.

**Download `Cafe-x86_64.AppImage`**, allow it to run as a program in its file properties, and open it. If nothing
opens, install your distribution's `fuse3` package. You need the decrypted firmware, system files and a game
from your own console, which [Getting started](https://github.com/sunryze-git/rpxrecomp/blob/main/docs/getting-started.md)
lists. Nothing from a console is in the download.

### What was tested

- The package starts, sets up a console storage and compiles a small program on Debian 13, Ubuntu 24.04, Fedora 43
  and Arch Linux, with a software graphics driver and synthetic files.
- TODO: the games that were played with this build, with the PC and graphics driver.
- [Title compatibility](https://github.com/sunryze-git/rpxrecomp/blob/main/docs/titles.md) lists earlier results.

### Known limits

- Linux x86_64 only, with glibc 2.39 or newer and a Vulkan driver.
- Tested only with the firmware of system version 5.5.6, and only with files from an American console.
- TODO: anything new.

### Updating

This is the first release. If you used an earlier build of Cafe, replace the file and open the new one. Your games,
saves and settings stay. When you press Play, Cafe compiles its system files and that game once more, which takes
several minutes for each game. It does not need your console dump for that. The HOME Menu and the other system
apps do need it. An earlier build cannot run a game that this one has compiled.

### Files

- `Cafe-x86_64.AppImage.sha256`: check the download with `sha256sum --check Cafe-x86_64.AppImage.sha256`.
- `Cafe-x86_64-sources.tar`: the source of the programs and libraries that the package bundles. Cafe's own is in the
  source code files that GitHub adds below. You need neither to play.
- GitHub built both files from this tag. To check: `gh attestation verify Cafe-x86_64.AppImage --repo sunryze-git/rpxrecomp`.
