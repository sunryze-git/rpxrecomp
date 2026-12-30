"""Drive the real platform services through the public CLI, without a display or console dump."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile

repo = Path(__file__).resolve().parents[1]
sys.path.append(str(repo / "packaging/linux/tests"))
from fixtures import rpx

helper = Path(sys.argv[1]).resolve()
cargo = subprocess.run(
    [
        "cargo",
        "build",
        "--quiet",
        "--locked",
        "--bin",
        "rpxrecomp",
        "--message-format=json",
        "--manifest-path",
        repo / "Cargo.toml",
    ],
    check=True,
    text=True,
    stdout=subprocess.PIPE,
)
tool = next(filter(None, (json.loads(line).get("executable") for line in cargo.stdout.splitlines())))

with tempfile.TemporaryDirectory() as scratch:
    home = Path(scratch)
    nand, build = home / "test nand", home / "build tree"
    (build / "host").mkdir(parents=True)
    (build / "host/rpx-services").symlink_to(helper)
    env = {
        key: value
        for key, value in os.environ.items()
        if key
        not in (
            "DISPLAY",
            "WAYLAND_DISPLAY",
            "RECOMP_MODS_DIR",
            "RECOMP_LATTE_CACHE_DIR",
            "CAFE_PACKAGE_ROOT",
            "FW_BODY",
            "MAKEFLAGS",
            "MFLAGS",
            "MAKELEVEL",
            "HOST",
            "CAFE",
        )
    }
    env.update(
        HOME=str(home),
        XDG_CONFIG_HOME=str(home / "config"),
        XDG_CACHE_HOME=str(home / "cache"),
        LOCALAPPDATA=str(home / "cache"),
        CAFE_REPO=str(repo),
        CAFE_DUMPS=str(home / "dump"),
        RECOMP_NAND=str(nand),
        CAFE_BUILD_ROOT=str(build),
    )

    def console(*args, fail=False, **changes):
        result = subprocess.run([tool, "console", *args], text=True, env=env | changes, capture_output=True, timeout=20)
        assert (result.returncode != 0) == fail, (args, result.stdout, result.stderr)
        return result.stderr if fail else json.loads(result.stdout)

    assert not console("status")["initialized"] and not nand.exists()
    assert "Create the console storage" in console("settings", "language", "2", fail=True)
    prefs = nand / "slc/proc/prefs"
    prefs.mkdir(parents=True)
    (nand / "nand.json").write_text("{}")
    language = prefs / "cafe.xml"
    original = '<cafe type="complex"><language type="unsignedInt" length="4">1</language></cafe>'
    language.write_text(original)
    assert console("status")["initialized"] and not console("status")["complete"]
    system = nand / "mlc/sys/title/00050030/1001010a/code"
    system.mkdir(parents=True)
    (system / "hbm.rpx").write_bytes(rpx())
    assert console("status")["systemTitles"] == [
        {"id": "000500301001010a", "name": "hbm", "label": "HOME Menu", "installed": True, "buildable": True}
    ]
    assert console("settings")["language"] == 1
    assert console("settings", "language", "2")["language"] == 2
    assert console("settings")["language"] == 2
    assert next((home / "backups/console").glob("cafe *.xml")).read_text() == original
    assert "not one" in console("settings", "language", "99", fail=True)
    assert console("settings")["language"] == 2

    # Windows installs Cafe in bin without a launcher to set CAFE_PACKAGE_ROOT.
    package = home / "portable Cafe"
    (package / "bin").mkdir(parents=True)
    (package / "scripts").mkdir()
    shutil.copy2(helper, package / "bin/rpx-services")
    shutil.copyfile(repo / "scripts/system-titles.txt", package / "scripts/system-titles.txt")
    code = nand / "mlc/sys/title/00050010/10047100/code"
    code.mkdir(parents=True)
    (code / "set.rpx").touch()
    portable = env.copy()
    del portable["CAFE_REPO"]
    status = subprocess.check_output([package / "bin/rpx-services", "status"], cwd=home, env=portable, timeout=10)
    assert json.loads(status)["systemTitles"] == [
        {"id": "0005001010047100", "name": "set", "label": "System Settings", "installed": True, "buildable": True},
        {"id": "000500301001010a", "name": "hbm", "label": "HOME Menu", "installed": True, "buildable": True},
    ]

    game = "0005000012345678"

    def titles(*args):
        return subprocess.check_output([tool, "title", "list", *args], text=True, env=env, timeout=10)

    assert titles() == ""
    games = nand / "mlc/usr/title"
    for name in (
        "00050000/12345678/code",
        "00050000/12345678/meta",
        "0005000e/12345678/code",
        "0005000c/12345678/content",
        "00050000/deadbeef/code",
        "00050000/invalid!/code",
    ):
        (games / name).mkdir(parents=True)
    for low in ("12345678", "invalid!"):
        (games / f"00050000/{low}/code/test.rpx").write_bytes(b"fake")
    (games / "00050000/12345678/meta/meta.xml").write_text(
        "<menu><longname_en>Test Game</longname_en><product_code>TEST</product_code></menu>"
    )
    (games / "0005000e/12345678/code/app.xml").write_text("<app><title_version>0010</title_version></app>")
    assert titles() == game + "\n" and titles("--nand", home / "other") == ""
    assert json.loads(titles("--json"))["games"] == [
        {"id": game, "name": "Test Game", "code": "TEST", "update": True, "version": 16, "dlc": True}
    ]
    folder = nand / "mlc/usr/save/00050000/12345678/user"
    folder.mkdir(parents=True)
    (folder / "saved").write_text("saved data")
    assert "usage:" in console("backup", "../outside", fail=True)
    result = console("backup", game, "Test Game")
    assert result["title"] == game
    with tarfile.open(next(Path(result["directory"]).glob("Test Game *.tar.gz"))) as archive:
        assert archive.extractfile("usr/save/00050000/12345678/user/saved").read() == b"saved data"

    mod = home / "example"
    mod.mkdir()
    (mod / "mod.toml").write_text(f'[mod]\nname="Example"\ntitle_ids="{game}"\nplugin="test.so"\n')
    (mod / "test.so").write_bytes(b"never loaded")
    assert console("mods", "import", mod)["id"] == "example"
    (entry,) = console("mods", "list", game)["mods"]
    assert not entry["enabled"] and entry["hasPlugin"]
    assert "not agreed" in console("mods", "enable", "example", fail=True)
    console("mods", "enable", "example", "--agree-plugin", entry["pluginHash"])
    assert console("mods", "list")["mods"][0]["enabled"]
    console("mods", "disable", "example")
    assert not console("mods", "list")["mods"][0]["enabled"]
    console("mods", "remove", "example")
    assert not console("mods", "list")["mods"]

    # A separate compiler process can rebuild the game without a Cafe window to acknowledge it.
    code = home / "Game Folder/code"
    code.mkdir(parents=True)
    (code / "app.xml").write_text(f"<app><title_id>{game}</title_id></app>")
    (code / "test.rpx").write_bytes(rpx())
    bundle = build / "bundles" / game
    # Capture Cafe's argument list without opening a window or running a guest.
    cafe = build / "host/cafe"
    cafe.write_text('#!/bin/sh\nprintf "%s\\n" "$@"\n')
    cafe.chmod(0o755)
    for args in ([], [str(bundle)], ["--prepare-shaders", str(bundle), "2"], ["--version"]):
        output = subprocess.check_output([tool, "run", *args], env=env, text=True, timeout=10)
        assert output.splitlines() == (args or ["--boot"]), output
    compile_game = [tool, code.parent, "--nand", "--no-host", "--mods-dir", nand / "mods", "-o", bundle]
    (mod / "mod.toml").write_text(
        f'[mod]\ntitle_ids="{game}"\ncode_hooks=["02000000"]\npatches=["patch.txt"]\n[presets]\n$fps=60\n'
    )
    (mod / "patch.txt").write_text("[test]\nmoduleMatches=0\n0x02000000=.uint 1\n")
    console("mods", "import", mod)
    assert console("mods", "list")["rebuild"] == [game]
    subprocess.run(compile_game, check=True, env=env, stdout=subprocess.PIPE, timeout=60)
    assert str(build / "host/cafe") in (bundle / "test").read_text()
    assert console("mods", "list")["rebuild"] == []
    # Editing a patch outside either frontend is visible even with no per-user rebuild history.
    patch = nand / "mods/example/patch.txt"
    patch.write_text(patch.read_text().replace(".uint 1", ".uint 2"))
    assert console("mods", "list", XDG_CONFIG_HOME=str(home / "fresh"))["rebuild"] == [game]
    patch.write_bytes((mod / "patch.txt").read_bytes())
    assert console("mods", "list")["rebuild"] == []
    console("mods", "disable", "example")
    assert console("mods", "list")["rebuild"] == [game]
    (code / "test.rpx").write_bytes(b"broken")
    assert subprocess.run(compile_game, env=env, capture_output=True, timeout=15).returncode
    assert console("mods", "list")["rebuild"] == [game]
    (code / "test.rpx").write_bytes(rpx())
    subprocess.run(compile_game, check=True, env=env, stdout=subprocess.PIPE, timeout=60)
    assert console("mods", "list")["rebuild"] == []
    console("mods", "enable", "example")
    assert console("mods", "list")["rebuild"] == [game]

    cache = home / "cache/rpxrecomp/latte/vulkan"
    cache.mkdir(parents=True)
    (cache / "shaders").write_bytes(b"12345")
    assert console("cache") == {"custom": False, "defaultBytes": 5}
    fallback = home / ".cache/rpxrecomp/latte/vulkan"
    fallback.mkdir(parents=True)
    (fallback / "shaders").write_bytes(b"abc")
    assert console("cache", XDG_CACHE_HOME="relative")["defaultBytes"] == 3
    assert "left alone" in console("cache", "clear", fail=True, RECOMP_LATTE_CACHE_DIR=str(home / "custom"))
    assert cache.exists()
    assert console("cache", "clear")["defaultBytes"] == 0 and not cache.exists()
    assert console("cache", "clear")["defaultBytes"] == 0
    cache.write_bytes(b"not a directory")
    assert "Could not clear the cache" in console("cache", "clear", fail=True)
    assert cache.read_bytes() == b"not a directory"
    cache.unlink()
    cache.symlink_to(fallback, target_is_directory=True)
    assert "Could not clear the cache" in console("cache", "clear", fail=True)
    assert cache.is_symlink() and (fallback / "shaders").read_bytes() == b"abc"
print("console CLI: ok")
