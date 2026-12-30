"""sources.py <AppDir> <cache> <out>

Collects the source of what a package holds beside Cafe itself into one archive, to publish next to it. The two
SOURCES.txt files of the AppDir name it: files that sources.lock pins, and Debian's source packages. Fails when
one is missing or another file than it was. build.sh --sources runs it in the build container."""

from collections import Counter
import hashlib
import http.client
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.parse
import urllib.request

DEBIAN = re.compile(r"https://snapshot\.debian\.org/package/([^/\s]+)/([^/\s]+)/")
README = """The source of the programs and libraries that this Cafe package contains, beside Cafe itself, whose source is
at https://github.com/sunryze-git/rpxrecomp under the version in cafe-SOURCES.txt.

upstream/     the source files that sources.lock names, each checked by its SHA-256
debian/       Debian's source packages, for the libraries that come from Debian
toolchain/    the licenses of the compiler and build tools, with the recipe, patches and scripts of each build
packaging/    how Cafe's own package and its other libraries are built

Which package needs which file is in cafe-SOURCES.txt and toolchain/SOURCES.txt.
"""


def fail(message):
    sys.exit(f"sources: {message}")


def digest(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def archive_name(url, counts):
    base = url.rsplit("/", 1)[1]
    if counts[base] == 1:
        return base
    parts = [p for p in urllib.parse.urlparse(url).path.split("/") if p]
    prefix = parts[1] if len(parts) >= 2 else parts[0]
    return f"{prefix}-{base}"


def fetch(url, sha256, cache, filename):
    file = cache / filename
    if file.exists() and digest(file) == sha256:
        return file
    print(f"== {file.name}", flush=True)
    part = file.with_name(file.name + ".part")
    for wait in (5, 30, 120, None):
        try:
            with urllib.request.urlopen(url, timeout=60) as response, part.open("wb") as out:
                shutil.copyfileobj(response, out)
            break
        except (OSError, http.client.HTTPException) as error:
            if wait is None:
                fail(f"{url}: {error}")
            time.sleep(wait)
    if digest(part) != sha256:
        fail(f"{url} is not the file that sources.lock names")
    part.rename(file)
    return file


def debian_source(name, version, directory):
    """The files of a source package. apt checks them against Debian's signed index, also those it had before."""
    directory.mkdir(parents=True, exist_ok=True)
    print(f"== {name} {version}", flush=True)
    subprocess.run(
        ["apt-get", "source", "--quiet=2", "--download-only", "--only-source", f"{name}={version}"],
        cwd=directory,
        check=True,
    )
    epochless = version.split(":", 1)[-1]
    description = directory / f"{name}_{epochless}.dsc"
    if not description.exists():
        fail(f"Debian has no source of {name} {version}")
    listed = re.search(r"^Checksums-Sha256:\n((?: .*\n)+)", description.read_text(), re.MULTILINE)
    if not listed:
        fail(f"{description.name} lists no files")
    files = [description]
    for line in listed[1].splitlines():
        sha256, _, file = line.split()
        if not (directory / file).is_file() or digest(directory / file) != sha256:
            fail(f"{file} is not the file that {description.name} names")
        files.append(directory / file)
    return files


def main():
    here = Path(__file__).resolve().parent
    app, cache, out = map(Path, sys.argv[1:])
    listings = {
        "cafe-SOURCES.txt": app / "usr/share/licenses/cafe/SOURCES.txt",
        "toolchain/SOURCES.txt": app / "usr/lib/cafe/toolchain/share/licenses/SOURCES.txt",
    }
    text = "\n".join(path.read_text() for path in listings.values())
    lock = dict(
        reversed(line.split())
        for line in (here / "sources.lock").read_text().splitlines()
        if line and not line.startswith("#")
    )
    debian = sorted(set(DEBIAN.findall(text)))
    # Recipes, builds and crates have links of their own, which are no source files.
    named = set(re.findall(r"https?://\S+\.(?:tar\.\w+|tgz|rpm)(?=\s|$)", text))
    if named != set(lock):
        fail(f"SOURCES.txt and sources.lock differ: {', '.join(sorted(named ^ set(lock)))}")
    if not debian:
        fail("no Debian package is named")

    counts = Counter(url.rsplit("/", 1)[1] for url in lock)
    files = {f"upstream/{archive_name(url, counts)}": url for url in lock}
    if len(files) != len(lock):
        fail("two files in sources.lock resolve to one archive name")
    cache.mkdir(parents=True, exist_ok=True)
    files = {name: fetch(url, lock[url], cache, name.removeprefix("upstream/")) for name, url in files.items()}
    for name, version in debian:
        for file in debian_source(name, version, cache / "debian" / name):
            files[f"debian/{file.name}"] = file
    files["cafe-SOURCES.txt"] = listings["cafe-SOURCES.txt"]
    for directory, source in (("toolchain", listings["toolchain/SOURCES.txt"].parent), ("packaging", here)):
        for file in source.rglob("*"):
            if file.is_file() and "__pycache__" not in file.parts:
                files[f"{directory}/{file.relative_to(source)}"] = file

    readme = cache / "README.txt"
    readme.write_text(README)
    files["README.txt"] = readme
    top = out.name.removesuffix(".tar")
    part = out.with_name(out.name + ".part")
    with tarfile.open(part, "w") as tar:
        for name in sorted(files):
            info = tar.gettarinfo(files[name], f"{top}/{name}")
            info.uid = info.gid = info.mtime = 0
            info.uname = info.gname = ""
            info.mode = 0o755 if info.mode & 0o100 else 0o644
            with files[name].open("rb") as file:
                tar.addfile(info, file)
    part.rename(out)
    print(
        f"Wrote {out.name}: {len(lock)} upstream files, {len(debian)} Debian packages, {out.stat().st_size / 1e6:.0f} MB"
    )


if __name__ == "__main__":
    main()
