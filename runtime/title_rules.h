// What a title's process may reach once it is locked (isolation.h).
#pragma once
#include "isolation.h"
#include <string>
#include <vector>

struct TitleFolders {
    // Cafe's own program, IOSU's library, and a program that was named on the command line, or empty.
    std::string executable, iosu, program;
    // Where bundles are, for those too that are compiled while the title runs, and each one's library.
    std::vector<std::string> bundle_directories, bundles;
    // The storage, or without one the folder that stands in for it.
    std::string nand, vol;
    std::string mods, shader_cache;
};

// Creates the folders that a title may write to, since access can only be given to what exists. The drivers' shader
// caches move into Cafe's own, through the environment.
isolation::Rules title_rules(const TitleFolders &folders);
