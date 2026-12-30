#include "package.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <unistd.h>

int main() {
    namespace fs = std::filesystem;
    const auto is = [](const char *name, const std::string &value) {
        const char *text = getenv(name);
        return text && value == text;
    };
    const auto forget = [] {
        for (const char *name :
             {"CAFE_PACKAGE_ROOT", "CAFE_BUILD_ROOT", "RECOMP_ROOT", "RECOMP_IOSU", "RECOMP_BUNDLES"})
            unsetenv(name);
        setenv("PATH", "/usr/bin", 1);
    };
    const fs::path base = fs::temp_directory_path() / ("cafe package test " + std::to_string(getpid())),
                   root = base / "lib/cafe";
    const std::string cafe = root / "bin/cafe", cache = base / "a cache";
    forget();
    for (const char *file : {"bin/rpxrecomp", "scripts/setup.sh"}) {
        assert(package::root(cafe).empty());
        fs::create_directories((root / file).parent_path());
        std::ofstream(root / file) << "x";
    }
    assert(package::root(cafe) == root && package::root(root / "host/cafe").empty());

    // Started by itself, it finds its files and builds in the cache.
    package::export_environment(cafe, cache);
    const std::string build = cache + "/rpxrecomp/recomp";
    assert(is("CAFE_PACKAGE_ROOT", root) && is("CAFE_BUILD_ROOT", build) && is("RECOMP_ROOT", build + "/root"));
    assert(is("RECOMP_IOSU", build + "/iosu") && is("RECOMP_BUNDLES", build + "/bundles") &&
           package::default_bundles());
    assert(is("PATH", root.string() + "/toolchain/bin:/usr/bin"));
    // A restart leaves that as it is.
    package::export_environment(cafe, cache);
    assert(is("PATH", root.string() + "/toolchain/bin:/usr/bin"));

    // What the launcher or the user has set wins.
    forget();
    setenv("CAFE_PACKAGE_ROOT", "/package", 1);
    setenv("CAFE_BUILD_ROOT", "/build", 1);
    setenv("RECOMP_BUNDLES", "/mine", 1);
    package::export_environment(cafe, cache);
    assert(is("CAFE_PACKAGE_ROOT", "/package") && is("RECOMP_ROOT", "/build/root") && is("RECOMP_BUNDLES", "/mine") &&
           !package::default_bundles());

    // A source tree is no package.
    forget();
    std::ofstream(root / "Cargo.toml") << "x";
    package::export_environment(cafe, cache);
    assert(!getenv("CAFE_PACKAGE_ROOT") && !getenv("RECOMP_BUNDLES") && is("PATH", "/usr/bin"));
    fs::remove_all(base);
    puts("package_test: ok");
}
