#pragma once
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

// Where a packaged Cafe finds its files. The package is a read-only directory with bin/, runtime/, scripts/
// and toolchain/, which can be mounted somewhere else on each start. What Cafe builds goes to the user's cache.
namespace package {

// CAFE_PACKAGE_ROOT, or the directory above the one of `executable` when that holds a package. Empty for a
// build from source. src/package.rs and scripts/setup.sh recognize a package by its files too.
inline std::string root(const std::string &executable) {
    namespace fs = std::filesystem;
    if (const char *named = std::getenv("CAFE_PACKAGE_ROOT"); named && *named) return named;
    const fs::path directory = fs::path(executable).parent_path(), above = directory.parent_path();
    std::error_code error;
    if (directory.filename() != "bin" || !fs::is_regular_file(directory / "rpxrecomp", error) ||
        !fs::is_regular_file(above / "scripts/setup.sh", error) || fs::exists(above / "Cargo.toml", error))
        return {};
    return above.string();
}

// Sets what the package's launcher does, where it is not set yet, for this process and the builds it starts.
inline void export_environment(const std::string &executable, const std::string &cache) {
#ifndef _WIN32
    const std::string package = root(executable);
    if (package.empty()) return;
    setenv("CAFE_PACKAGE_ROOT", package.c_str(), 1);
    const char *named = std::getenv("CAFE_BUILD_ROOT");
    const std::string build = named && *named ? named : cache.empty() ? std::string() : cache + "/rpxrecomp/recomp";
    if (!build.empty()) {
        setenv("CAFE_BUILD_ROOT", build.c_str(), 1);
        setenv("RECOMP_ROOT", (build + "/root").c_str(), 0);
        setenv("RECOMP_IOSU", (build + "/iosu").c_str(), 0);
        setenv("RECOMP_BUNDLES", (build + "/bundles").c_str(), 0);
    }
    const std::string tools = package + "/toolchain/bin";
    const char *path = std::getenv("PATH");
    const std::string old = path ? path : "/usr/bin:/bin";
    if (!(old + ":").starts_with(tools + ":")) setenv("PATH", (tools + ":" + old).c_str(), 1);
#endif
}

// Whether RECOMP_BUNDLES only names the package's usual place, and so does not stand for the user's choice.
inline bool default_bundles() {
    const char *build = std::getenv("CAFE_BUILD_ROOT"), *bundles = std::getenv("RECOMP_BUNDLES");
    return !bundles ||
           (build && *build && std::getenv("CAFE_PACKAGE_ROOT") && std::string(build) + "/bundles" == bundles);
}

} // namespace package
