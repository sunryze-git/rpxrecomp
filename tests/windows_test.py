"""Windows dependency failures should be reported before CMake or the compiler runs."""
import hashlib
import io
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile

REPO = Path(__file__).resolve().parents[1]
PACKAGING = REPO / "packaging/windows"
PREFIX = "mingw-w64-ucrt-x86_64-"


def database(path, packages):
    with tarfile.open(path, "w") as archive:
        for name, depends in packages.items():
            fields = f"%NAME%\n{PREFIX}{name}\n\n%FILENAME%\n{name}.tar.zst\n\n%SHA256SUM%\n{'a' * 64}\n"
            if depends:
                fields += f"\n%DEPENDS%\n{PREFIX}{depends}\n"
            entry = tarfile.TarInfo(name + "/desc")
            entry.size = len(fields)
            archive.addfile(entry, io.BytesIO(fields.encode()))
    return subprocess.run([sys.executable, PACKAGING / "lock.py", path], text=True, capture_output=True)


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    packages = dict.fromkeys("sdl3 shaderc spirv-headers vulkan-headers zlib openssl ffmpeg qt6-base".split())
    result = database(root / "db", packages)
    assert result.returncode and not result.stdout and PREFIX + "qt6-declarative" in result.stderr, result
    packages["qt6-declarative"] = "qml-dependency>=1"
    result = database(root / "db", packages)
    assert result.returncode and not result.stdout and PREFIX + "qml-dependency" in result.stderr, result
    packages["qml-dependency"] = "qt6-base"
    result = database(root / "db", packages)
    assert not result.returncode, result
    assert result.stdout.splitlines() == ["a" * 64 + f" {name}.tar.zst" for name in sorted(packages)]

    (root / "scripts").mkdir()
    shutil.copy(REPO / "scripts/windows.sh", root / "scripts")
    lock = root / "packaging/windows/ucrt64.lock"
    lock.parent.mkdir(parents=True)
    cache = root / "build/windows/packages"
    cache.mkdir(parents=True)
    (cache / "bad.pkg.tar.zst").write_bytes(b"bad")
    for contents, error in [("", "qt6-declarative"), ("0" * 64 + " bad.pkg.tar.zst\n", "FAILED")]:
        lock.write_text(contents)
        result = subprocess.run([root / "scripts/windows.sh", "true"], text=True, capture_output=True)
        assert result.returncode and error in result.stdout + result.stderr, result
        digest = hashlib.sha256(lock.read_bytes()).hexdigest()
        assert not (root / "build/windows/sysroot" / digest / ".complete").exists()
