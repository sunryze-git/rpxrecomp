"""Assembles <root>/toolchain from the packages in packages.lock: the files listed here, the libraries they
need, and the licenses and origin of every package used. Run by ../toolchain.sh."""
import fnmatch
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import zipfile

TARGET = "x86_64-conda-linux-gnu"
GCC = "15.3.0"
PYTHON = "python3.13"
# The packages have the path they were built in. No tool here needs it: each finds its files from its own
# place. Its replacement has the same length, which GCC relies on to tell its header directories apart.
BUILT_IN = re.compile(rb"/home/conda/feedstock_root/[\w./+-]*_placehold\w*")
PREFIX = b"/nonexistent/cafe-toolchain"

# fnmatch patterns, where * also matches slashes. A ! leaves files out again.
FILES = {
    "gcc_impl_linux-64": [
        f"bin/{TARGET}-gcc",
        *(f"libexec/gcc/{TARGET}/{GCC}/{name}" for name in ("cc1", "collect2", "lto-wrapper", "liblto_plugin.so")),
        # Its specs file would put the prefix in the RPATH of everything it links.
        f"lib/gcc/{TARGET}/{GCC}/include*",
    ],
    "libgcc-devel_linux-64": [f"lib/gcc/{TARGET}/{GCC}/{name}" for name in ("crt*.o", "libgcc.a", "libgcc_eh.a", "include*")],
    "libgcc": ["lib/libgcc_s.so*"],
    # It compiles LLVM IR alone, which takes no headers and no other program.
    "clang-23": ["bin/clang-23"],
    "binutils_impl_linux-64": [f"bin/{TARGET}-as", f"bin/{TARGET}-size", f"{TARGET}/bin/as"],
    "ld_impl_linux-64": [f"bin/{TARGET}-ld", f"{TARGET}/bin/ld"],
    "sysroot_linux-64": [f"{TARGET}/sysroot/{name}" for name in ("lib", "lib64*", "usr/lib", "usr/include/*", "usr/lib64/*.o", "usr/lib64/*.so*", "usr/lib64/*_nonshared.a")]
    + ["!*/gconv/*", "!*/audit/*", "!*/locale/*"],
    "kernel-headers_linux-64": [f"{TARGET}/sysroot/usr/include/*"],
    "make": ["bin/make"],
    "bash": ["bin/bash"],
    "coreutils": ["bin/*", "libexec/coreutils/*"],
    "findutils": ["bin/find", "bin/xargs"],
    "grep": ["bin/grep"],
    "sed": ["bin/sed"],
    "gawk": ["bin/gawk", "bin/awk"],
    "python": [f"bin/{PYTHON}", f"lib/{PYTHON}/*"]
    + [f"!lib/{PYTHON}/{name}" for name in ("*__pycache__/*", "test/*", "idlelib/*", "tkinter/*", "turtledemo/*", "ensurepip/*", "pydoc_data/*",
                                           "site-packages/*", "config-*", "lib-dynload/_test*", "lib-dynload/_ctypes_test*", "lib-dynload/_xxtest*", "lib-dynload/xx*",
                                           # Modules for libraries that the payload does without. hashlib and decimal work without them.
                                           *(f"lib-dynload/{module}.*" for module in ("_bz2", "_ctypes", "_curses", "_curses_panel", "_decimal", "_hashlib", "_lzma", "_sqlite3", "_ssl",
                                                                                      "_tkinter", "_uuid", "pyexpat", "readline")))],
}
LINKS = {"bin/c++": "cc", "bin/gcc": "cc", "bin/size": f"{TARGET}-size", "bin/ld": f"{TARGET}-ld", "bin/as": f"{TARGET}-as", "bin/python": "python3"}
# Built into GCC from these sources, which its packages do not have the licenses of.
STATIC = {"isl-0.24.tar.bz2": "LICENSE", "mpc-1.2.1.tar.gz": "COPYING.LESSER"}
# Part of glibc, which every supported system has.
SYSTEM = re.compile(r"(ld-linux-x86-64|lib(c|m|dl|rt|util|pthread))\.so\.\d+")


def fail(message):
    sys.exit(f"toolchain: {message}")


def extract(package, to):
    """A .conda file is a zip of two tar.zst archives: the files and the metadata."""
    to.mkdir()
    with zipfile.ZipFile(package) as archive:
        for name in archive.namelist():
            if name.endswith(".tar.zst"):
                data = subprocess.run(["zstd", "-dc"], input=archive.read(name), stdout=subprocess.PIPE, check=True).stdout
                with tarfile.open(fileobj=io.BytesIO(data)) as tar:
                    tar.extractall(to, filter="tar")


def wanted(path, patterns):
    keep = False
    for pattern in patterns:
        if fnmatch.fnmatchcase(path, pattern.removeprefix("!")):
            keep = not pattern.startswith("!")
    return keep


def copy(source, path, out):
    target = out / path
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.is_symlink() or target.exists():
        fail(f"two packages have {path}")
    shutil.copy2(source / path, target, follow_symlinks=False)
    if target.is_symlink():
        return
    data = target.read_bytes()
    if BUILT_IN.search(data):
        target.write_bytes(BUILT_IN.sub(lambda match: PREFIX.ljust(len(match[0]), b"_"), data))


def is_elf(path):
    if path.is_symlink() or not path.is_file():
        return False
    with path.open("rb") as file:
        return file.read(4) == b"\x7fELF"


def add_libraries(out, sources, use):
    """Copies the libraries that the payload's programs need, and those that they need in turn."""
    done = set()
    while True:
        # The sysroot is for linking, not for running.
        programs = [path for path in out.rglob("*") if path not in done and "sysroot" not in path.parts and is_elf(path) and path.suffix != ".o"]
        if not programs:
            return
        for program in programs:
            done.add(program)
            dynamic = subprocess.run(["readelf", "-dW", program], check=True, text=True, stdout=subprocess.PIPE).stdout
            for name in re.findall(r"\(NEEDED\).*\[(.*)\]", dynamic):
                if SYSTEM.fullmatch(name) or (out / "lib" / name).exists():
                    continue
                for package, source in sources.items():
                    if (source / "lib" / name).exists():
                        break
                else:
                    fail(f"no package has {name}, which {program.relative_to(out)} needs")
                while True:
                    use(package, f"lib/{name}")
                    if not (source / "lib" / name).is_symlink():
                        break
                    name = os.readlink(source / "lib" / name)


def pinned(upstream, lock):
    """Where sources.lock has these files. Recipes name several mirrors of one file, and not all of them last."""
    places = {url.rsplit("/", 1)[1]: url for url in lock}
    names = {url.rsplit("/", 1)[-1] for url in upstream}
    if missing := names - set(places):
        fail(f"sources.lock does not have {', '.join(sorted(missing))}")
    return sorted(places[name] for name in names)


def notices(out, cache, sources, urls, used, lock):
    licenses = out / "share/licenses"
    lines = ["The programs in this directory are unmodified conda-forge builds, apart from the install prefix in them.",
             "For each package: its license, the build, the recipe with its patches and build scripts, and the",
             "upstream source. The license texts are in the directory of the package's name.", ""]
    for package in sorted(used):
        info = sources[package] / "info"
        about, index = (json.loads((info / f"{name}.json").read_text()) for name in ("about", "index"))
        texts = [path for path in (info / "licenses").rglob("*") if path.is_file()] if (info / "licenses").is_dir() else []
        texts += [path for path in (sources[package] / "share/licenses").rglob("*") if path.is_file()]
        if index["license"].startswith("GPL-3.0") and not any("COPYING" in path.name for path in texts):
            # GCC's packages have only the exception to the GPL in them.
            texts.append(sources["binutils_impl_linux-64"] / "info/licenses/COPYING3")
        if not texts:
            fail(f"{package} has no license text")
        (licenses / package).mkdir(parents=True)
        for text in texts:
            if (licenses / package / text.name).exists():
                fail(f"{package} has two license texts named {text.name}")
            shutil.copyfile(text, licenses / package / text.name)
        recipe = next(path for name in ("meta.yaml", "rendered_recipe.yaml") if (path := info / "recipe" / name).exists())
        upstream = sorted(set(re.findall(r"(?:https?|ftp)://[^\s'\"]+\.(?:tar\.\w+|tgz|t[bx]z2?|rpm|zip)\b", recipe.read_text())))
        upstream = [url for url in upstream if "conda.anaconda.org" not in url]
        # The recipes of the sysroot take AlmaLinux's packages.
        if any(url.endswith(".rpm") for url in upstream):
            upstream = [f"https://vault.almalinux.org/8.9/BaseOS/Source/Packages/{name}.src.rpm" for name in ("glibc-2.28-236.el8_9.13", "kernel-4.18.0-513.24.1.el8_9")]
        if not upstream:
            fail(f"{package} does not name its source")
        extra = about.get("extra", {})
        lines += [f"{package} {index['version']} ({index['license']})", f"  build:  {urls[package]}"]
        lines += [f"  recipe: {extra['remote_url']}/tree/{extra['sha']}"] if "remote_url" in extra and "sha" in extra else []
        lines += [f"  source: {url}" for url in pinned(upstream, lock)]
        # GPLv3 counts the build scripts as source, so they go along.
        shutil.copytree(info / "recipe", licenses / package / "recipe", ignore=shutil.ignore_patterns("conda_build_config.yaml", "variant_config.yaml"))
    lines.append("Built into GCC, besides the GMP and MPFR of the versions below")
    lines += [f"  source: {url}" for url in pinned(["gmp-6.2.1.tar.bz2", "mpfr-4.1.0.tar.bz2", *STATIC], lock)]
    for name, text in STATIC.items():
        directory = name.split(".tar")[0]
        (licenses / directory).mkdir()
        with tarfile.open(cache / name) as tar:
            (licenses / directory / text).write_bytes(tar.extractfile(f"{directory}/{text}").read())
    (licenses / "SOURCES.txt").write_text("\n".join(lines) + "\n")


def compile_python(out):
    """With hashes for times, as packing the payload may change the times, and names that hold no path."""
    library = out / "lib" / PYTHON
    subprocess.run([out / "bin/python3", "-c", "import compileall, sys; sys.exit(not compileall.compile_dir(sys.argv[1], quiet=1, stripdir=sys.argv[2],"
                    " invalidation_mode=__import__('py_compile').PycInvalidationMode.UNCHECKED_HASH))", library, out], check=True)


def main():
    here, cache, root = (Path(path).resolve() for path in sys.argv[1:])
    urls = {}
    for line in (here / "packages.lock").read_text().splitlines():
        if line and not line.startswith("#"):
            url = line.split()[1]
            if not url.endswith(".conda"):
                continue
            urls[url.rsplit("/", 1)[1].rsplit("-", 2)[0]] = url
    lock = [line.split()[1] for line in (here.parent / "sources.lock").read_text().splitlines() if line and not line.startswith("#")]
    with tempfile.TemporaryDirectory(dir=root, prefix=".toolchain-") as scratch:
        scratch = Path(scratch)
        out = scratch / "toolchain"
        sources, used = {}, set()
        for package, url in urls.items():
            sources[package] = scratch / package
            extract(cache / url.rsplit("/", 1)[1], sources[package])

        def use(package, path):
            used.add(package)
            copy(sources[package], path, out)

        for package, patterns in FILES.items():
            found = [path for path in (str(path.relative_to(sources[package])) for path in sources[package].rglob("*") if path.is_symlink() or path.is_file())
                     if wanted(path, patterns)]
            for pattern in patterns:
                if not pattern.startswith("!") and not fnmatch.filter(found, pattern):
                    fail(f"{package} has no {pattern}")
            for path in found:
                use(package, path)
        add_libraries(out, sources, use)
        for path, target in LINKS.items():
            (out / path).symlink_to(target)
        for wrapper in (here / "bin").iterdir():
            shutil.copy(wrapper, out / "bin" / wrapper.name)
        compile_python(out)
        notices(out, cache, sources, urls, used, lock)
        for path in [out, *out.rglob("*")]:
            if path.is_symlink():
                if not path.exists() or not path.resolve().is_relative_to(out):
                    fail(f"{path.relative_to(out)} links to {os.readlink(path)}")
            else:
                path.chmod(0o755 if path.is_dir() or path.stat().st_mode & 0o100 else 0o644)
        final = root / "toolchain"
        if final.exists():
            shutil.rmtree(final)
        out.rename(final)
    print(f"Installed {final}")


if __name__ == "__main__":
    main()
