// What a restricted guest thread or headless process may reach (isolation.h).
#pragma once
#include "isolation.h"
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

struct TitleFolders {
    // Cafe's own program, IOSU's library, and a program that was named on the command line, or empty.
    std::string executable, iosu, program;
    // Where bundles are, for those too that are compiled while the title runs, and each one's library.
    std::vector<std::string> bundle_directories, bundles;
    std::string nand;
    std::string mods, shader_cache;
};

// Host I/O and the worker's restrictions must agree on the selected volume.
inline std::string standalone_volume(const std::string &program) {
    if (const char *vol = std::getenv("RECOMP_VOL")) return vol;
    return (std::filesystem::path(program).parent_path() / "vol").string();
}

// Direct driver writes to Cafe's cache before Vulkan or any guest threads start.
void configure_driver_cache(const std::string &cache);

// Create writable folders first. Landlock can only grant access to existing paths.
isolation::Rules title_rules(const TitleFolders &folders);
