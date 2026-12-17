// Who else holds the radio: Barista or another helper. Reads /proc and the filesystem; changes nothing.
#pragma once
#include <algorithm>
#include <cstdlib>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unistd.h>

namespace drh_radio {

// `proc` is /proc; the tests pass a tree of their own.
inline bool process_named(std::initializer_list<std::string_view> names, bool others_only, const std::string &proc_root) {
    DIR *proc = opendir(proc_root.c_str());
    if (!proc) return false;
    bool found = false;
    while (dirent *entry = readdir(proc)) {
        pid_t pid = atoi(entry->d_name);
        if (pid <= 0 || (others_only && pid == getpid())) continue;
        std::error_code ec;
        auto exe = std::filesystem::read_symlink(proc_root + "/" + entry->d_name + "/exe", ec);
        std::string name = ec ? "" : exe.filename().string();
        if (ec) {
            std::ifstream comm(proc_root + "/" + entry->d_name + "/comm");
            std::getline(comm, name);
        }
        if (std::ranges::find(names, std::string_view(name)) != names.end()) found = true;
    }
    closedir(proc);
    return found;
}

// Barista's TSF monitor interface and socket are its other marks; the helper passes those.
inline std::optional<std::string> radio_owner(std::initializer_list<const char *> barista_paths,
                                              const std::string &proc_root = "/proc") {
    for (const char *path : barista_paths)
        if (access(path, F_OK) == 0) return "Barista already owns the radio";
    if (process_named({"barista-engine", "barista-hostapd"}, false, proc_root)) return "Barista already owns the radio";
    if (process_named({"cafe-drh-radio"}, true, proc_root)) return "another radio helper is running";
    return std::nullopt;
}

}  // namespace drh_radio
