"""Assemble the portable Windows build and a per-user NSIS installer on Linux."""

import hashlib
import json
import os
from pathlib import Path, PureWindowsPath
import re
import shutil
import subprocess
import tempfile
import zipfile

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
OUT = REPO / "build/windows"

# Only DLLs provided by Windows may be absent from the package.
SYSTEM = set(
    """
advapi32 authz avicap32 avrt bcrypt bcryptprimitives cfgmgr32 comdlg32 crypt32 d2d1 d3d11 d3d12 d3d9
dbghelp dnsapi dwmapi dwrite dxgi gdi32 gdiplus imm32 iphlpapi kernel32 mpr mscms msimg32 ncrypt
netapi32 ntdll ole32 oleaut32 rpcrt4 secur32 setupapi shcore shell32 shlwapi user32 userenv usp10
uxtheme version winhttp winmm ws2_32 wsock32 wtsapi32
""".split()
)


def dependencies(programs, libraries):
    pending = list(programs)
    needed = {}
    while pending:
        binary = pending.pop()
        info = subprocess.check_output(["x86_64-w64-mingw32-objdump", "-p", binary])
        for raw in re.findall(rb"DLL Name: (\S+)", info):
            name = raw.decode().lower()
            if name.startswith("api-ms-win-") or name == "winspool.drv" or name.removesuffix(".dll") in SYSTEM:
                continue
            if name not in libraries:
                raise SystemExit(f"{binary.name} needs missing DLL {name}")
            if name not in needed:
                needed[name] = libraries[name]
                pending.append(libraries[name])
    return needed.values()


def copy_qml(source, destination):
    scanner = Path(os.environ["QT_HOST_PATH"]) / "libexec/qmlimportscanner"
    imports = json.loads(subprocess.check_output([scanner, "-rootPath", REPO / "ui", "-importPath", source]))
    for item in imports:
        if item["type"] != "module" or item["name"] == "Cafe.Ui":
            continue
        if "path" not in item:
            raise SystemExit(f"Missing QML module {item['name']}")
        module = Path(item["path"])
        if not (module / "qmldir").is_file():
            raise SystemExit(f"Missing qmldir for {item['name']}")
        if item.get("plugin") and not (module / (item["plugin"] + ".dll")).is_file():
            raise SystemExit(f"Missing plugin for {item['name']}")
        # Each nested module has its own entry and optional dependencies.
        for directory, children, files in os.walk(module):
            directory = Path(directory)
            children[:] = [child for child in children if not (directory / child / "qmldir").exists()]
            target = destination / directory.relative_to(source)
            target.mkdir(parents=True, exist_ok=True)
            for file in files:
                if not file.endswith(".qmltypes"):
                    shutil.copyfile(directory / file, target / file)


def stage(root, prefix):
    bindir = root / "bin"
    bindir.mkdir(parents=True)
    subprocess.run(
        ["x86_64-w64-mingw32-strip", "--strip-debug", "-o", bindir / "cafe.exe", OUT / "host/cafe.exe"], check=True
    )
    qt = Path("share/qt6")
    for plugin in (
        "platforms/qwindows.dll",
        "imageformats/qjpeg.dll",
        "imageformats/qico.dll",
        "networkinformation/qnetworklistmanager.dll",
        "tls/qschannelbackend.dll",
    ):
        relative = qt / "plugins" / plugin
        (root / relative).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(prefix / relative, root / relative)
    copy_qml(prefix / qt / "qml", root / qt / "qml")
    (bindir / "qt.conf").write_text("[Paths]\nPrefix=..\nPlugins=share/qt6/plugins\nQmlImports=share/qt6/qml\n")

    libraries = {
        p.name.lower(): p
        for directory in (prefix / "bin", Path(os.environ["MCF_BIN"]))
        for p in directory.glob("*.dll")
    }
    programs = [bindir / "cafe.exe", OUT / "tests/platform_test.exe", *root.rglob("*.dll")]
    for library in dependencies(programs, libraries):
        shutil.copyfile(library, bindir / library.name)
    shutil.copytree(prefix / "share/licenses", root / "licenses")
    (root / "scripts").mkdir()
    shutil.copyfile(REPO / "scripts/system-titles.txt", root / "scripts/system-titles.txt")
    shutil.copyfile(REPO / "THIRD_PARTY_NOTICES.md", root / "licenses/THIRD_PARTY_NOTICES.md")
    shutil.copyfile(REPO / "LICENSE", root / "LICENSE.txt")
    shutil.copyfile(REPO / "ui/fonts/OFL.txt", root / "licenses/Inter.txt")
    shutil.copyfile(HERE / "ucrt64.lock", root / "ucrt64.lock")


def check_data(root):
    for name in ("scripts/system-titles.txt", "bin/qt.conf", "share/qt6/plugins/platforms/qwindows.dll"):
        path = root / name
        if not path.is_file() or not path.stat().st_size:
            raise SystemExit(f"Missing or empty Windows package file: {name}")


def package():
    archive = OUT / "Cafe-x86_64.zip"
    installer = OUT / "Cafe-x86_64-setup.exe"
    with tempfile.TemporaryDirectory(dir=OUT) as work:
        root = Path(work) / "Cafe"
        stage(root, Path(os.environ["PKG_CONFIG_SYSROOT_DIR"]) / "ucrt64")
        check_data(root)
        # Delete only shipped files on uninstall. Bundles may have been added beside bin.
        manifest = Path(work) / "uninstall.nsh"
        with manifest.open("w") as output:
            for path in sorted(root.rglob("*"), reverse=True):
                command = "RMDir" if path.is_dir() else "Delete"
                relative = str(PureWindowsPath(path.relative_to(root))).replace("$", "$$")
                print(f'{command} "$INSTDIR\\{relative}"', file=output)
        subprocess.run(
            [
                "makensis",
                "-V2",
                f"-DOUTPUT={installer}",
                f"-DSTAGE={root}",
                f"-DMANIFEST={manifest}",
                HERE / "installer.nsi",
            ],
            check=True,
        )
        with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as output:
            for path in sorted(root.rglob("*")):
                if path.is_file():
                    output.write(path, path.relative_to(work))
            output.write(OUT / "tests/platform_test.exe", "Cafe/bin/platform_test.exe")
    for path in (archive, installer):
        with path.open("rb") as stream:
            digest = hashlib.file_digest(stream, "sha256").hexdigest()
        path.with_suffix(path.suffix + ".sha256").write_text(f"{digest}  {path.name}\n")
        print(path)


if __name__ == "__main__":
    package()
