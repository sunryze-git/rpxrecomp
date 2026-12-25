<!-- Complete the lines marked with TODO, then publish. -->
rpxrecomp turns games from your own Wii U into programs for your PC. It is experimental, and not every game runs.

**Download `Cafe-x86_64.AppImage`**, allow it to run as a program in its file properties, and open it. You need
files from your own console, which [Getting started](https://github.com/sunryze-git/rpxrecomp/blob/main/docs/getting-started.md)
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

Close Cafe and replace the file. Games, saves and settings stay. TODO: say if games compile again.

### Files

- `Cafe-x86_64.AppImage.sha256`: check the download with `sha256sum --check Cafe-x86_64.AppImage.sha256`.
- `Cafe-x86_64-sources.tar`: the source of the programs and libraries that the package bundles. You do not need it
  to play.
- GitHub built both files from this tag. To check: `gh attestation verify Cafe-x86_64.AppImage --repo sunryze-git/rpxrecomp`.
