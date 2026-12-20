#pragma once
#include "recomp_abi.h"
#include <cstdio>
#include <string>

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
