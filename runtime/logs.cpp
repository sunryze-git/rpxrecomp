// The PowerPC and IOSU system logs (runtime.h), kept apart from the runtime's own messages.
#include "runtime.h"
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <unistd.h>

std::string default_output_dir() {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto ensure = [&](const fs::path &dir) -> std::string {
        fs::create_directories(dir, ec);
        return ec ? std::string() : dir.string();
    };
    if (const char *dir = getenv("RECOMP_CRASH_DIR"); dir && *dir) {
        if (std::string ok = ensure(dir); !ok.empty()) return ok;
        return dir;
    }
    if (fs::is_directory("build", ec)) {
        if (std::string ok = ensure(fs::path("build") / "run-output"); !ok.empty()) return ok;
    }
    if (const char *xdg = getenv("XDG_STATE_HOME"); xdg && xdg[0] == '/') {
        if (std::string ok = ensure(fs::path(xdg) / "rpxrecomp" / "logs"); !ok.empty()) return ok;
    }
    if (const char *home = getenv("HOME"); home && home[0] == '/') {
        if (std::string ok = ensure(fs::path(home) / ".local" / "state" / "rpxrecomp" / "logs"); !ok.empty()) return ok;
    }
    return ".";
}

std::string default_shot_dir() {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (const char *dir = getenv("RECOMP_SHOT_DIR"); dir && *dir) {
        fs::create_directories(dir, ec);
        return dir;
    }
    return default_output_dir();
}

std::string shot_output_path(const std::string &filename) {
    return (std::filesystem::path(default_shot_dir()) / filename).string();
}

namespace {

// RECOMP_<name>_LOG as a file, "-" as the terminal, or the fallback when unset.
FILE *open_log(const char *variable, FILE *fallback, const char *default_name) {
    const char *path = getenv(variable);
    if (path && path[0] == '-' && !path[1]) return stderr;
    std::string name;
    if (path) {
        name = path;
    } else if (default_name) {
        name = default_output_dir() + "/" + default_name + "-" + std::to_string(getpid()) + ".log";
    } else {
        return fallback;
    }
    FILE *file = fopen(name.c_str(), "w");
    if (!file) {
        log_line("cannot write the log %s; it goes to stderr", name.c_str());
        return stderr;
    }
    return file;
}

std::mutex g_write;

void write(FILE *file, const char *text, size_t size) {
    std::lock_guard lock(g_write);
    fwrite(text, 1, size, file);
    fflush(file);
}

} // namespace

void ppc_log_write(const char *text, size_t size) {
    static FILE *file = open_log("RECOMP_PPC_LOG", stdout, nullptr);
    write(file, text, size);
}

void iosu_log_write(const std::string &text) {
    static FILE *file = open_log("RECOMP_IOSU_LOG", stderr, "iosu");
    write(file, text.data(), text.size());
}
