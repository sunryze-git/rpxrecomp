"""Windows dependency failures should be reported before CMake or the compiler runs."""

import io
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
from unittest.mock import patch

REPO = Path(__file__).resolve().parents[1]
PACKAGING = REPO / "packaging/windows"
PREFIX = "mingw-w64-ucrt-x86_64-"
sys.path.insert(0, str(PACKAGING))
import package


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
        assert not list((root / "build/windows").rglob(".complete"))

# Both the ZIP and the installer use this tree. A missing catalog silently hides system apps.
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    for name in ("bin/qt.conf", "share/qt6/plugins/platforms/qwindows.dll"):
        path = root / name
        path.parent.mkdir(parents=True)
        path.write_bytes(b"fixture")
    try:
        package.check_data(root)
    except SystemExit as error:
        assert "scripts/system-titles.txt" in str(error), error
    else:
        raise AssertionError("accepted a package without the system-title catalog")
    (root / "scripts").mkdir()
    shutil.copyfile(REPO / "scripts/system-titles.txt", root / "scripts/system-titles.txt")
    package.check_data(root)

# A plugin may import a DLL that the executable never loads directly.
imports = {
    "plugin.dll": b"DLL Name: Qt6Core.dll\nDLL Name: KERNEL32.dll\n",
    "Qt6Core.dll": b"DLL Name: helper.DLL\n",
    "helper.dll": b"DLL Name: QT6CORE.DLL\nDLL Name: api-ms-win-crt-runtime-l1-1-0.dll\n",
}
libraries = {"qt6core.dll": Path("Qt6Core.dll"), "helper.dll": Path("helper.dll")}
with patch.object(subprocess, "check_output", side_effect=lambda command: imports[command[-1].name]):
    assert set(package.dependencies([Path("plugin.dll")], libraries)) == set(libraries.values())
    del libraries["helper.dll"]
    try:
        package.dependencies([Path("plugin.dll")], libraries)
    except SystemExit as error:
        assert "Qt6Core.dll needs missing DLL helper.dll" in str(error), error
    else:
        raise AssertionError("accepted a plugin whose dependency is missing")
