#pragma once
#include "recomp_abi.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

// The build writer puts abi_version first. Older bundles still get the
// authoritative check against the exported record after loading.
inline std::string bundle_status(const std::string &path) {
    FILE *file = std::fopen((path + ".build.json").c_str(), "r");
    if (!file) return {};
    unsigned abi{};
    bool parsed = std::fscanf(file, " { \"abi_version\" : %u", &abi) == 1;
    std::fclose(file);
    if (!parsed || abi == RECOMP_ABI_VERSION) return {};
    return path + " was built for ABI " + std::to_string(abi) +
           ", runtime needs ABI " + std::to_string(RECOMP_ABI_VERSION) + ". Rebuild this bundle.";
}

// The libraries in each directory's bundle directories, oldest first, so that a title's newest build is
// loaded last. Builds in progress (src/bundle.rs) are one level deeper.
inline std::vector<std::string> bundle_files(const std::vector<std::string> &directories, const char *suffix) {
    namespace fs = std::filesystem;
    std::vector<std::pair<fs::file_time_type, std::string>> found;
    std::error_code error;
    for (const std::string &directory : directories) {
        for (const fs::directory_entry &entry : fs::directory_iterator(directory, error)) {
            if (!entry.is_directory(error)) continue;
            for (const fs::directory_entry &file : fs::directory_iterator(entry.path(), error)) {
                if (file.path().extension() == suffix)
                    found.emplace_back(file.last_write_time(error), file.path().string());
            }
        }
    }
    std::sort(found.begin(), found.end());
    std::vector<std::string> paths;
    for (auto &[time, path] : found) paths.push_back(std::move(path));
    return paths;
}
