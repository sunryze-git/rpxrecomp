# Offline toolchain

Cafe compiles the LLVM IR and C that `rpxrecomp` generates on the user's machine.
`packaging/linux/toolchain.sh <root>` puts what that takes in `<root>/toolchain`: Clang for LLVM IR, GCC for C,
its linker, glibc's headers and link libraries, GNU Make, Python, Bash, coreutils, findutils, grep, sed and gawk.

```sh
packaging/linux/toolchain.sh AppDir/usr/lib/cafe
python3 packaging/linux/toolchain/tests/test.py AppDir/usr/lib/cafe [<root directory of another system>]
```

The packages come from conda-forge, whose programs find their files from their own place. `packages.lock` pins
each by its hash, and they are kept in `$CAFE_TOOLCHAIN_CACHE` (default `~/.cache/rpxrecomp/toolchain`), so only
the first run needs the network. It needs Bash, Python 3.12, curl, zstd and readelf, and replaces only
`<root>/toolchain`.

## Contract

- Put `<root>/toolchain/bin` first on `PATH`. No other variable is needed. The directory can be read-only, move
  between runs and have spaces in its path.
- It runs on x86-64 Linux with glibc 2.28 or later at `/lib64/ld-linux-x86-64.so.2`, and `/bin/sh`. What it
  compiles needs glibc 2.28 too.
- The programs find their libraries by an RPATH from their own place, which `LD_LIBRARY_PATH` does not override.
  `cc`, `clang` and `python3` are scripts that drop the user's settings for compilers and Python.
- `clang` compiles only LLVM IR. It has no headers of its own.
- `c++` only names its target, for `scripts/setup.sh`. There is no C++ compiler, so it cannot build the host.
  There is no link-time optimization, so `PGO` does not work either.
- Python has its standard library without the modules for OpenSSL, SQLite, Tk, curses, readline, ctypes, expat,
  bzip2 and LZMA.
- A temporary directory without permission to run programs makes `recomp.mk` build for plain x86-64, as it
  cannot test the CPU.
- GNU Make splits paths at spaces, so the `runtime` directory itself needs a path without them. Output
  directories can have them.

## Licenses

`toolchain/share/licenses` has the license, recipe and patches of each package, and `SOURCES.txt` names the
packages and their upstream sources. Keep it in what is distributed. The GPL holds whoever distributes the
programs to the availability of that source. `packaging/linux/build.sh --sources` collects it, checked against
`../sources.lock`, into the archive that goes with a release.

## Updating

Solve for new versions with micromamba, for the oldest glibc that is supported:

```sh
CONDA_OVERRIDE_GLIBC=2.28 micromamba create --no-rc --override-channels -c conda-forge --platform linux-64 \
    -p /tmp/unused --dry-run --json gcc_impl_linux-64=15 sysroot_linux-64=2.28 python=3.13 \
    make bash coreutils findutils grep sed gawk clang-23 'libxml2-16=*=hbdfff7e*'
```

Copy the `sha256` and `url` of the packages in `packages.lock`. The versions of GCC and Python are also in
`assemble.py`, along with the sources that GCC's `contrib/download_prerequisites` builds in. `recomp.mk` needs
GCC 15 or later for `musttail`. Keep Clang at the version of `shell.nix`, which the tests use. This build of
libxml2 does without ICU, which would add 14 MB. The assembly fails when a file or a library is missing, or when
`../sources.lock` lacks a source that a recipe names. Add its address and SHA-256 there.
