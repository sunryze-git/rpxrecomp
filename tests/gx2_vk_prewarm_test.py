import hashlib
import os
import pathlib
import subprocess
import sys
import tempfile

binary = pathlib.Path(sys.argv[1]).resolve()
runtime = pathlib.Path(__file__).resolve().parents[1] / "runtime"
sources = sorted([*runtime.glob("gx2_shader*.cpp"), *runtime.glob("gx2_shader*.h")])
source_hashes = "".join(hashlib.sha256(source.read_bytes()).hexdigest() + "\n" for source in sources)
emitter_id = hashlib.sha256(source_hashes.encode()).hexdigest()


def run(mode, env):
    result = subprocess.run([binary, mode], env=env, text=True, stderr=subprocess.PIPE)
    if result.returncode:
        print(result.stderr, file=sys.stderr)
        result.check_returncode()
    return result.stderr


log = run("prewarm-disabled", dict(os.environ, RECOMP_LATTE_CACHE_DIR="", RECOMP_VK_VALIDATION="1"))
# Lavapipe's pipeline cache is only a header. The host never saves it and cannot prepare shaders from it.
driver_cache = "Vulkan llvmpipe " not in log
if not driver_cache:
    print("driver cache and prepared shaders: SKIP (lavapipe has no driver cache)")

with tempfile.TemporaryDirectory(dir=binary.parent) as cache_dir:
    run(
        "prewarm-priority",
        dict(os.environ, RECOMP_LATTE_CACHE_DIR=cache_dir, RECOMP_VK_VALIDATION="1", RECOMP_VK_DISABLE_OPTIONAL="1"),
    )

modes = ["prewarm-capture", "archive-size"]
if driver_cache:
    modes += ["prepared-shaders", "stopgap-pipelines", "pipeline-lookups"]
for mode in modes:
    with tempfile.TemporaryDirectory(dir=binary.parent) as cache_dir:
        run(mode, dict(os.environ, RECOMP_LATTE_CACHE_DIR=cache_dir, RECOMP_VK_VALIDATION="1"))

# A driver cache over its size limit is still saved. The next start leaves it out and replaces it.
with tempfile.TemporaryDirectory(dir=binary.parent) as cache_dir:
    env = dict(os.environ, RECOMP_LATTE_CACHE_DIR=cache_dir, RECOMP_VK_TEST_SMALL_DRIVER_CACHE="1")
    full = "Vulkan driver cache is full"
    assert full not in run("prewarm-seed", env)
    if driver_cache:
        (vkcache,) = pathlib.Path(cache_dir).glob("vulkan/*.vkcache")
        assert vkcache.stat().st_size > 16
        with vkcache.open("ab") as file:
            file.write(bytes(1 << 20))
        assert full in run("prewarm-hit", env)
        assert 16 < vkcache.stat().st_size < 1 << 20

for emitter in (None, "shaderc", "direct"):
    with tempfile.TemporaryDirectory(dir=binary.parent) as cache_dir:
        env = dict(
            os.environ, RECOMP_LATTE_CACHE_DIR=cache_dir, RECOMP_VK_VALIDATION="1", RECOMP_LATTE_SHADER_TIMES="1"
        )
        env.pop("RECOMP_SHADER_EMITTER", None)
        if emitter:
            env["RECOMP_SHADER_EMITTER"] = emitter

        cold = run("prewarm-seed", env)
        assert f"Latte {emitter or 'direct'} VS " in cold, cold
        (recipe,) = pathlib.Path(cache_dir).glob("vulkan/*-0.recipes")
        assert emitter_id in recipe.name, recipe.name
        vkcaches = list(pathlib.Path(cache_dir).glob("vulkan/*.vkcache"))
        assert len(vkcaches) == driver_cache, vkcaches
        assert all(path.stat().st_size > 0 for path in vkcaches), vkcaches
        original = recipe.read_bytes()
        run("prewarm-device-failure", env)
        run("prewarm-hit", env)
        assert recipe.read_bytes() == original
        assert all(path.stat().st_size > 0 for path in vkcaches), vkcaches
        recipe.rename(recipe.with_name(recipe.name.replace("-" + emitter_id, "")))
        cold = run("prewarm-seed", env)
        assert f"Latte {emitter or 'direct'} VS " in cold, cold
        assert recipe.read_bytes() == original
        damaged = bytearray(original)
        damaged[-1] ^= 1
        recipe.write_bytes(damaged)
        run("prewarm-seed", env)
        assert recipe.read_bytes() == original
        recipe.write_bytes(original[:-1])
        run("prewarm-seed", env)
        assert recipe.read_bytes() == original

# Register addresses and the fragment descriptor layout independently select the recipe archive.
archives = {}
for descriptors in ("0", "1"):
    for registers in ("0", "1"):
        with tempfile.TemporaryDirectory(dir=binary.parent) as cache_dir:
            env = dict(
                os.environ,
                RECOMP_LATTE_CACHE_DIR=cache_dir,
                RECOMP_VK_VALIDATION="1",
                RECOMP_VK_PUSH_DESCRIPTORS=descriptors,
                RECOMP_VK_PUSH_REGISTERS=registers,
            )
            log = run("prewarm-seed", env)
            pushed = "push_descriptors=1" in log
            assert not pushed or descriptors == "1", log
            (recipe,) = pathlib.Path(cache_dir).glob("vulkan/*-0.recipes")
            assert archives.setdefault(recipe.name, (pushed, registers)) == (pushed, registers)
            run("prewarm-hit", env)

# The wireframe view never reaches the archive, and a cached normal pipeline never stands in for it.
with tempfile.TemporaryDirectory(dir=binary.parent) as cache_dir:

    def wireframe(**flag):
        env = dict(os.environ, RECOMP_LATTE_CACHE_DIR=cache_dir, RECOMP_VK_VALIDATION="1", **flag)
        result = subprocess.run([binary, "wireframe"], env=env, text=True, stderr=subprocess.PIPE)
        if result.returncode:
            print(result.stderr, file=sys.stderr)
            result.check_returncode()

    wireframe(RECOMP_LATTE_WIREFRAME="1")
    assert not list(pathlib.Path(cache_dir).glob("vulkan/*.recipes"))
    wireframe()
    assert list(pathlib.Path(cache_dir).glob("vulkan/*-0.recipes"))
    wireframe(RECOMP_LATTE_WIREFRAME="1")

# Fast shader math and exact multiply-add keep their own archives, so recipes from one mode never prewarm
# another.
with tempfile.TemporaryDirectory(dir=binary.parent) as cache_dir:

    def seed(**flag):
        env = dict(os.environ, RECOMP_LATTE_CACHE_DIR=cache_dir, RECOMP_VK_VALIDATION="1")
        env.pop("RECOMP_SHADER_EMITTER", None)
        env.pop("RECOMP_LATTE_FAST_MATH", None)
        env.pop("RECOMP_LATTE_EXACT_MULADD", None)
        env.update(flag)
        result = subprocess.run([binary, "prewarm-seed"], env=env, text=True, stderr=subprocess.PIPE)
        if result.returncode:
            print(result.stderr, file=sys.stderr)
            result.check_returncode()

    seed()
    (exact,) = pathlib.Path(cache_dir).glob("vulkan/*-0.recipes")
    assert "-fm-" not in exact.name, exact.name
    original = exact.read_bytes()
    seed(RECOMP_LATTE_FAST_MATH="1")
    (fast,) = set(pathlib.Path(cache_dir).glob("vulkan/*-0.recipes")) - {exact}
    assert fast.name.replace("-fm-", "-") == exact.name, fast.name
    assert exact.read_bytes() == original
    seed(RECOMP_LATTE_EXACT_MULADD="1")
    (muladd,) = set(pathlib.Path(cache_dir).glob("vulkan/*-0.recipes")) - {exact, fast}
    assert muladd.name.replace("-em-", "-") == exact.name, muladd.name
    assert exact.read_bytes() == original
