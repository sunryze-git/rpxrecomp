#pragma once
#include "recomp_abi.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>
#ifdef __linux__
#include <elf.h>
#endif

inline std::string bundle_architecture_error(const std::string &path) {
#ifdef __linux__
    // dlopen can report a foreign library as missing. Check the binary even without a manifest.
    if (FILE *library = std::fopen(path.c_str(), "rb")) {
        Elf64_Ehdr header{};
        bool read = std::fread(&header, sizeof header, 1, library) == 1;
        std::fclose(library);
#if defined(__aarch64__)
        constexpr unsigned host = EM_AARCH64;
#else
        constexpr unsigned host = EM_X86_64;
#endif
        if (read && !std::memcmp(header.e_ident, ELFMAG, SELFMAG) && header.e_ident[EI_CLASS] == ELFCLASS64 &&
            header.e_ident[EI_DATA] == ELFDATA2LSB && header.e_type == ET_DYN && header.e_machine != host) {
            const char *target = header.e_machine == EM_AARCH64  ? "ARM64"
                                 : header.e_machine == EM_X86_64 ? "x86-64"
                                                                 : "another architecture";
            return path + " was built for " + target + ", this host is " + (host == EM_AARCH64 ? "ARM64" : "x86-64") +
                   ". Rebuild this bundle.";
        }
    }
#endif
    return {};
}

// The build writer puts abi_version first. Older bundles still get the
// authoritative check against the exported record after loading.
inline std::string bundle_status(const std::string &path) {
    if (auto error = bundle_architecture_error(path); !error.empty()) return error;
    FILE *file = std::fopen((path + ".build.json").c_str(), "r");
    if (!file) return {};
    unsigned abi{};
    bool parsed = std::fscanf(file, " { \"abi_version\" : %u", &abi) == 1;
    std::fclose(file);
    if (!parsed || abi == RECOMP_ABI_VERSION) return {};
    return path + " was built for ABI " + std::to_string(abi) + ", runtime needs ABI " +
           std::to_string(RECOMP_ABI_VERSION) + ". Rebuild this bundle.";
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
