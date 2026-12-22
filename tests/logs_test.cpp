#include "runtime.h"
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <unistd.h>

void log_line(const char *, ...) {}

int main() {
    namespace fs = std::filesystem;
    fs::path tmp = fs::temp_directory_path() / ("recomp-logs-test-" + std::to_string(getpid()));
    fs::remove_all(tmp);
    fs::create_directories(tmp / "repo" / "build");
    fs::create_directories(tmp / "plain");
    fs::path old_cwd = fs::current_path();

    // 1. RECOMP_CRASH_DIR takes precedence for output and default shot dirs.
    unsetenv("RECOMP_SHOT_DIR");
    fs::path explicit_dir = tmp / "explicit";
    setenv("RECOMP_CRASH_DIR", explicit_dir.c_str(), 1);
    assert(default_output_dir() == explicit_dir.string());
    assert(default_shot_dir() == explicit_dir.string());
    assert(shot_output_path("shot_tv.png") == (explicit_dir / "shot_tv.png").string());
    assert(fs::is_directory(explicit_dir));

    // 2. RECOMP_SHOT_DIR overrides screenshots without affecting default_output_dir.
    fs::path shot_dir = tmp / "shots";
    setenv("RECOMP_SHOT_DIR", shot_dir.c_str(), 1);
    assert(default_output_dir() == explicit_dir.string());
    assert(default_shot_dir() == shot_dir.string());
    assert(shot_output_path("shot_drc.png") == (shot_dir / "shot_drc.png").string());
    assert(fs::is_directory(shot_dir));
    unsetenv("RECOMP_SHOT_DIR");
    unsetenv("RECOMP_CRASH_DIR");

    // 3. Inside a checkout (build/ exists in CWD), defaults to build/run-output.
    fs::current_path(tmp / "repo");
    assert(default_output_dir() == "build/run-output");
    assert(default_shot_dir() == "build/run-output");
    assert(shot_output_path("shot_tv.png") == "build/run-output/shot_tv.png");
    assert(fs::is_directory(tmp / "repo" / "build" / "run-output"));

    // A packaged Cafe leaves nothing in the current directory.
    setenv("CAFE_PACKAGE_ROOT", "/package", 1);
    setenv("XDG_STATE_HOME", (tmp / "a state").c_str(), 1);
    assert(default_output_dir() == (tmp / "a state/rpxrecomp/logs").string());
    unsetenv("CAFE_PACKAGE_ROOT");

    // 4. Outside a checkout, uses XDG_STATE_HOME/rpxrecomp/logs.
    fs::current_path(tmp / "plain");
    fs::path state_dir = tmp / "xdg-state";
    setenv("XDG_STATE_HOME", state_dir.c_str(), 1);
    assert(default_output_dir() == (state_dir / "rpxrecomp" / "logs").string());
    assert(default_shot_dir() == (state_dir / "rpxrecomp" / "logs").string());
    assert(fs::is_directory(state_dir / "rpxrecomp" / "logs"));

    fs::current_path(old_cwd);
    fs::remove_all(tmp);
    puts("logs_test: ok");
}
