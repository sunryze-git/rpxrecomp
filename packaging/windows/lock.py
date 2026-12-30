"""Print the complete UCRT64 package list for scripts/windows.sh from a local MSYS2 database."""

import re
import sys
import tarfile

REQUIRED = (
    "sdl3",
    "shaderc",
    "spirv-headers",
    "vulkan-headers",
    "zlib",
    "openssl",
    "ffmpeg",
    "qt6-base",
    "qt6-declarative",
)


def name(dependency):
    return re.split("[<>=]", dependency, maxsplit=1)[0]


def resolve(database):
    packages, provides = {}, {}
    with tarfile.open(database) as archive:
        for entry in archive:
            if not entry.name.endswith("/desc"):
                continue
            fields = {}
            for block in archive.extractfile(entry).read().decode().strip().split("\n\n"):
                key, *values = block.splitlines()
                fields[key.strip("%")] = values
            package = fields["NAME"][0]
            packages[package] = fields
            for alias in fields.get("PROVIDES", []):
                provides.setdefault(name(alias), package)

    wanted = ["mingw-w64-ucrt-x86_64-" + package for package in REQUIRED]
    seen = set()
    while wanted:
        dependency = name(wanted.pop())
        package = dependency if dependency in packages else provides.get(dependency)
        if not package:
            sys.exit(f"Missing MSYS2 package: {dependency}")
        if package not in seen:
            seen.add(package)
            wanted.extend(packages[package].get("DEPENDS", []))
    for package in sorted(seen):
        fields = packages[package]
        print(fields["SHA256SUM"][0], fields["FILENAME"][0])


if __name__ == "__main__":
    resolve(sys.argv[1])
