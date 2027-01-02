"""Choose local checks. Print make targets on stdout and the reasons on stderr."""

import os
import subprocess
import sys


GRAPHICS = {"check-vulkan", "check-surface", "check-hash", "check-latte", "check-shader-files", "check-shader-hashes"}
# Only map tests with a known run recipe. A binary target alone would just build the test.
TESTS = {
    f"tests/{name}_test.{extension}": "check-" + name.replace("_", "-")
    for extension, names in {
        "cpp": "contexts fs h264 hash host_workers import_trace input modcatalog mods modstore ndm offline "
        "package platform ppc_interpreter rpx_source shader_files surface threads",
        "py": "bench clean_stale compile console_cli compare_vtx guard_tool host_header lint_repo setup shell "
        "shot_diff skip_host spike",
    }.items()
    for name in names.split()
}
TESTS.update(
    {
        "tests/behavior/compare_test.py": "check-behavior",
        "tests/bench_monitor_test.py": "check-bench",
        "tests/bundle_status_test.cpp": "check-compile",
        "tests/check_changed_test.py": "check-changed-select",
        "tests/display_test.cpp": "check-vulkan-hle",
        "tests/shader_hash_test.cpp": "check-shader-hashes",
        "tests/shader_hashes.txt": "check-shader-hashes",
        "tests/gx2_renderer_test.cpp": "check-surface",
        "tests/gx2_page_table_test.cpp": "check-hash",
        "tests/gx2_vk_plan_test.cpp": "check-vulkan-plan",
        "tests/gx2_vk_upload_test.cpp": "check-vulkan-upload",
        "tests/gx2_zero_alloc_test.cpp": "check-vulkan-zero-alloc",
        "tests/latte_replay_test.cpp": "check-vulkan-replay",
        "tests/object_cache_test.py": "check-compile",
        "tests/ppc_diff_test.cpp": "check-ppc-diff",
        "tests/ppc_helpers_test.cpp": "check-ppc-helpers",
        "tests/render_lock_test.cpp": "check-surface",
        "tests/windows_test.py": "check-windows",
        "tests/gx2_vk_prewarm_test.py": "check-vulkan-raster",
        "tests/gx2_vk_validation_test.py": "check-vulkan",
        "tests/fsa_race_test.cpp": "check-fsa-races",
        "tests/sched_race_test.cpp": "check-sched-races",
        "tests/switch_race_test.cpp": "check-switch-races",
    }
)
for target, names in {
    "check-ui": "buildprogress consolestore crashreport discord guestview label nandstore preferences "
    "session titles ui_logs window",
    "check-units": "audio bsp clock coreinit crash crypto gamepad geometry ios iosu isolation kernel logs nand "
    "net process title_rules ucdb",
    "check-latte": "latte latte_capture latte_tcl write_tracker",
    "check-vulkan": "gx2_shader_abi gx2_vk_bindings gx2_vk_display gx2_vk_scan latte_cache latte_gpu",
}.items():
    TESTS.update({f"tests/{name}_test.cpp": target for name in names.split()})
# Cargo runs these. The unit tests in emit_llvm/tests.rs compile the C++ ones.
TESTS.update(
    dict.fromkeys(
        ["tests/homebrew.rs", "tests/nand_install.rs", "tests/nand_saves.rs"]
        + [f"tests/ir_{name}_test.cpp" for name in ("edges", "integer", "pairs")],
        "test-core",
    )
)
TESTS.update(
    {
        f"tests/conformance/{name}_test.py": "check-conformance-tools"
        for name in "depth_use discrepancies downstream functional functional_report regression texture_use".split()
    }
)


def checks_for(path):
    if path.startswith("docs/") or path in {"README.md", "AGENTS.md", "CONTRIBUTING.md"}:
        return set()
    if path.startswith("src/") or path in {"Cargo.toml", "Cargo.lock", "clippy.toml"}:
        checks = {"test-core", "check-ppc-interpreter"}
        # The CLI also checks that the compiler and the console agree on which mods went into a game.
        if path in {
            "src/commands.rs",
            "src/compiler.rs",
            "src/emit.rs",
            "src/main.rs",
            "src/mods.rs",
            "src/platform.rs",
        }:
            checks.add("check-console-cli")
        return checks
    # The display loop and Qt frontend share the callback contract.
    if path in {"ui/cafe_ui.h", "runtime/frontend.h", "runtime/title_source.h"}:
        return {"check-ui", "check-vulkan-hle"}
    if path.startswith(("ui/", "platform/")):
        return {"check-ui"}
    # These headers also reach non-graphics tests via runtime.h, threads.cpp or kernel.cpp.
    if path in {
        "runtime/latte_pipe.h",
        "runtime/latte_render.h",
        "runtime/gx2.h",
        "runtime/gx2_shader.h",
        "runtime/gx2_shader_abi.h",
    }:
        return {"check"}
    if path.startswith(("runtime/gx2", "runtime/latte", "runtime/shader")):
        return GRAPHICS
    if path == "tests/bench/bench.h":
        return {"check-microbench", "check-microbench-gpu"}
    if path == "tests/bench/gpu_bench.cpp":
        return {"check-microbench-gpu"}
    if path.startswith("tests/bench/"):
        return {"check-microbench"}
    if path == "scripts/bench.py":
        return {"check-bench"}
    if path == "scripts/lint_repo.py":
        return {"check-lint-repo"}
    if path == "scripts/shell.sh":
        return {"check-shell"}
    return {TESTS.get(path, "check")}


def select(paths):
    targets = {target for path in paths for target in checks_for(path)}
    return {"check"} if "check" in targets else targets


def git(*args):
    return subprocess.check_output(["git", *args])


def main(base=None):
    if base is None:
        origin = "refs/remotes/origin/main"
        if git("for-each-ref", "--format=%(objectname)", origin):
            base = git("merge-base", origin, "HEAD").decode().strip()
        else:
            base = "HEAD"
    commit = git("rev-parse", "--verify", "--end-of-options", f"{base}^{{commit}}").strip()
    # Keep both sides of a rename, including code moved into docs/.
    changed = git("diff", "--name-only", "--no-renames", "-z", commit, "--")
    untracked = git("ls-files", "--others", "--exclude-standard", "-z")
    paths = [os.fsdecode(path) for path in (changed + untracked).split(b"\0") if path]
    targets = select(paths)
    print(f"Changes since {base}:", file=sys.stderr)
    for path in paths:
        checks = checks_for(path)
        reason = "full check (shared or unmapped)" if "check" in checks else " ".join(sorted(checks))
        print(f"  {path!r} -> {reason or 'docs'}", file=sys.stderr)
    if targets:
        ordered = sorted(targets, key=lambda name: (name != "test-core", name))
        print("Selected:", *ordered, file=sys.stderr)
        print(*ordered)
    else:
        print("no code checks needed (docs only)" if paths else "no changes", file=sys.stderr)


if __name__ == "__main__":
    try:
        main(*sys.argv[1:])
    except subprocess.CalledProcessError as error:
        sys.exit(error.returncode)
