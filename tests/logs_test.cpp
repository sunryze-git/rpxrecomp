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

    // 1. RECOMP_CRASH_DIR takes precedence.
    fs::path explicit_dir = tmp / "explicit";
    setenv("RECOMP_CRASH_DIR", explicit_dir.c_str(), 1);
    assert(default_output_dir() == explicit_dir.string());
    assert(fs::is_directory(explicit_dir));
    unsetenv("RECOMP_CRASH_DIR");

    // 2. Inside a checkout (build/ exists in CWD), defaults to build/run-output.
    fs::current_path(tmp / "repo");
    assert(default_output_dir() == "build/run-output");
    assert(fs::is_directory(tmp / "repo" / "build" / "run-output"));

    // 3. Outside a checkout, uses XDG_STATE_HOME/rpxrecomp/logs.
    fs::current_path(tmp / "plain");
    fs::path state_dir = tmp / "xdg-state";
    setenv("XDG_STATE_HOME", state_dir.c_str(), 1);
    assert(default_output_dir() == (state_dir / "rpxrecomp" / "logs").string());
    assert(fs::is_directory(state_dir / "rpxrecomp" / "logs"));

    fs::current_path(old_cwd);
    fs::remove_all(tmp);
    puts("logs_test: ok");
}
