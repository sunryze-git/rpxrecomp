#include "title_rules.h"
#include "rpx_source.h"
#include "runtime.h"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string_view>
#include <strings.h>

namespace fs = std::filesystem;

namespace {

using Paths = std::vector<std::string>;

void add_variable(Paths &paths, const char *name) {
    if (const char *path = getenv(name); path && *path) paths.push_back(path);
}

// Each absolute path of a list such as PATH.
void add_list(Paths &paths, const char *name, const char *below = "") {
    const char *value = getenv(name);
    const std::string list = value ? value : "";
    for (size_t start = 0; start < list.size();) {
        const size_t end = std::min(list.find(':', start), list.size());
        if (list[start] == '/') paths.push_back(list.substr(start, end - start) + below);
        start = end + 1;
    }
}

std::string folder_of(const std::string &file) {
    const std::string folder = fs::path(file).parent_path().string();
    return folder.empty() ? "." : folder;
}

// Whether the file is a Wii U program or library, as parse_rpx checks.
bool is_program(const std::string &path) {
    // Opening a pipe would wait, and opening a device can do something.
    std::error_code error;
    if (!fs::is_regular_file(path, error)) return false;
    char head[20] = {};
    std::ifstream(path, std::ios::binary).read(head, sizeof head);
    return std::string_view(head, 6) == std::string_view("\x7f"
                                                         "ELF\x01\x02",
                                                         6) &&
           head[18] == 0 && head[19] == 20;
}

// The list of a bundle's files came with it, so it could name any file of the user's.
void add_recorded(Paths &paths, const std::string &bundle) {
    for (const std::string &file : recorded_files(bundle))
        if (is_program(file)) paths.push_back(file);
}

// The entry with this name in any letter case, as Nand finds it, or the one to create.
std::string find(const std::string &folder, const char *name) {
    std::error_code error;
    if (!fs::exists(folder + "/" + name, error))
        for (fs::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error))
            if (const std::string found = entry->path().filename().string(); !strcasecmp(found.c_str(), name))
                return folder + "/" + found;
    return folder + "/" + name;
}

void add_children(Paths &paths, const std::string &folder, std::initializer_list<const char *> except) {
    std::error_code error;
    for (fs::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error)) {
        const std::string name = entry->path().filename().string();
        if (std::none_of(except.begin(), except.end(),
                         [&](const char *other) { return !strcasecmp(name.c_str(), other); }))
            paths.push_back(entry->path().string());
    }
}

// Games can be on another drive, with links in the storage. A title cannot make one there.
void add_linked(Paths &paths, const std::string &folder, int depth) {
    std::error_code error;
    for (fs::directory_iterator entry(folder, error), end; !error && entry != end; entry.increment(error)) {
        std::error_code ignored;
        if (entry->is_symlink(ignored)) paths.push_back(entry->path().string());
        if (depth > 1 && entry->is_directory(ignored)) add_linked(paths, entry->path().string(), depth - 1);
    }
}

// What the system's libraries and drivers read.
void add_system(isolation::Rules &rules) {
    for (const char *path : {"/usr",
                             "/lib",
                             "/lib64",
                             "/etc",
                             "/app",
                             "/nix/store",
                             "/run/opengl-driver",
                             "/run/current-system",
                             "/opt/amdgpu",
                             "/opt/amdgpu-pro",
                             "/sys/devices",
                             "/sys/dev",
                             "/sys/class",
                             "/sys/bus",
                             "/sys/module",
                             "/proc/self",
                             "/proc/sys",
                             "/proc/driver",
                             "/proc/cpuinfo",
                             "/proc/meminfo",
                             "/proc/stat",
                             "/proc/version",
                             "/proc/filesystems",
                             "/proc/devices",
                             "/proc/modules"})
        rules.read.push_back(path);
    add_list(rules.read, "LD_LIBRARY_PATH");
    add_list(rules.read, "XDG_DATA_DIRS", "/vulkan");
    for (const char *name : {"VK_DRIVER_FILES", "VK_ICD_FILENAMES", "VK_ADD_DRIVER_FILES", "VK_LAYER_PATH"})
        add_list(rules.read, name);
    // Not /dev/shm, which holds other programs' memory.
    for (const char *path : {"/dev/null", "/dev/zero", "/dev/full", "/dev/random", "/dev/urandom", "/dev/dri",
                             "/dev/kgsl-3d0", "/dev/nvidia-caps"})
        rules.devices.push_back(path);
    std::error_code error;
    for (fs::directory_iterator entry("/dev", error), end; !error && entry != end; entry.increment(error))
        if (const std::string name = entry->path().filename().string();
            name.starts_with("nvidia") && name != "nvidia-caps")
            rules.devices.push_back(entry->path().string());
}

void add_programs(isolation::Rules &rules, const TitleFolders &folders) {
    rules.read.push_back(folders.executable);
    add_variable(rules.read, "CAFE_PACKAGE_ROOT");
    for (const std::string &path : folders.bundle_directories) rules.read.push_back(path);
    for (const std::string &path : folders.bundles) {
        rules.read.push_back(folder_of(path));
        add_recorded(rules.read, path);
    }
    if (!folders.program.empty()) {
        // Not whole folders: these can be the user's downloads and the code they work on.
        const std::string folder = folder_of(folders.program), name = fs::path(folders.program).stem().string();
        Paths beside;
        add_children(beside, folder, {});
        for (const std::string &path : beside)
            if (fs::path(path).filename().string().starts_with(name + ".") || is_program(path))
                rules.read.push_back(path);
        for (const char *place : {"/code", "/vol/code", "/../code", "/../vol/code"}) {
            Paths inside;
            add_children(inside, folder + place, {});
            std::copy_if(inside.begin(), inside.end(), std::back_inserter(rules.read), is_program);
        }
        add_recorded(rules.read, folders.program);
    }
    // Cafe builds IOSU itself, so its list is the user's.
    rules.read.push_back(folder_of(folders.iosu));
    for (const std::string &file : recorded_files(folders.iosu)) rules.read.push_back(file);
    for (const char *name : {"RECOMP_FW_IMG", "RECOMP_DUMP_DIR", "RECOMP_SYSTEM_LIBS", "RECOMP_INPUT_REPLAY"})
        add_variable(rules.read, name);
}

// Titles are read only, and so are mods and nand.json, which are not in the lists.
void add_storage(isolation::Rules &rules, const std::string &nand) {
    std::error_code error;
    rules.read.push_back(nand);
    if (!fs::is_directory(nand + "/mlc", error)) return; // Nand::open says what is wrong with it
    const std::string slc = find(nand, "slc"), mlc = nand + "/mlc", usr = find(mlc, "usr"), sys = find(mlc, "sys"),
                      slccmpt = find(nand, "slccmpt"), ram = find(nand, "ram");
    const auto make = [&](const std::string &folder, std::initializer_list<const char *> names) {
        for (const char *name : names) fs::create_directories(find(folder, name), error);
    };
    make(usr, {"save", "import", "boss", "packages", "nsec"});
    make(sys, {"import", "update", "config"});
    make(slc, {"logs", "rights", "import", "security", "proc", "tmp", "config"});
    for (const std::string &folder : {slccmpt, ram}) fs::create_directory(folder, error);
    for (const char *file : {"/.lock", "/clock"}) {
        std::ofstream(nand + file, std::ios::app);
        rules.write.push_back(nand + file);
    }
    rules.write.push_back(slccmpt);
    // Add-on content is joined there with links.
    rules.links.push_back(ram);
    for (const std::string &folder : {slc, usr, sys}) {
        add_children(rules.write, folder, {"title"});
        add_linked(rules.read, find(folder, "title"), 2);
    }
    // The volumes and their title folders can be links themselves.
    for (const std::string &folder : {slc, mlc, usr, sys, find(slc, "title"), find(usr, "title"), find(sys, "title")})
        rules.read.push_back(folder);
}

// The folder of a program that runs without a storage: content, code and meta are the title's.
void add_vol(isolation::Rules &rules, const std::string &vol) {
    std::error_code error;
    rules.read.push_back(vol);
    if (!fs::is_directory(vol, error)) return;
    // /vol/save is an alias below the MLC, even for a standalone program.
    fs::create_directory(find(vol, "storage_mlc01"), error);
    add_children(rules.write, vol, {"content", "code", "meta"});
}

void add_output(isolation::Rules &rules, const std::string &cache) {
    std::error_code error;
    // "." is what is left when no folder can be made. It can be the user's home folder.
    for (const std::string &folder : {default_output_dir(), default_shot_dir()})
        if (folder != ".") rules.write.push_back(folder);
    for (const char *name : {"RECOMP_AUDIO_DUMP", "RECOMP_PPC_LOG", "RECOMP_IOSU_LOG", "RECOMP_LATTE_STATS"}) {
        const char *path = getenv(name);
        // These two are no files.
        if (!path || !*path || std::string_view(path) == "-" || std::string_view(path) == "1") continue;
        std::ofstream(path, std::ios::app);
        rules.write.push_back(path);
    }
    // What these name must not exist yet, so the folder is granted, unless the user's home is in it.
    for (const char *name : {"RECOMP_TRACE_DIR", "RECOMP_INPUT_RECORD"}) {
        const char *path = getenv(name), *home = getenv("HOME");
        if (!path || !*path) continue;
        const std::string folder = (fs::weakly_canonical(folder_of(path), error) / "").string();
        if (home && (fs::weakly_canonical(home, error) / "").string().starts_with(folder))
            log_line("%s needs a folder of its own, not %s", name, folder.c_str());
        else rules.write.push_back(folder);
    }
    // Beside this folder the cache holds programs that Cafe runs.
    if (!cache.empty()) rules.write.push_back(cache);
}

} // namespace

void configure_driver_cache(const std::string &cache) {
    if (cache.empty()) return;
    std::error_code error;
    const std::string driver = cache + "/vulkan/driver";
    fs::create_directories(driver, error);
    setenv("MESA_SHADER_CACHE_DIR", driver.c_str(), 1);
    setenv("__GL_SHADER_DISK_CACHE_PATH", driver.c_str(), 1);
}

isolation::Rules title_rules(const TitleFolders &folders) {
    isolation::Rules rules;
    add_system(rules);
    add_programs(rules, folders);
    if (folders.nand.empty()) add_vol(rules, standalone_volume(folders.program));
    else add_storage(rules, folders.nand);
    if (!folders.mods.empty()) rules.read.push_back(folders.mods);
    add_output(rules, folders.shader_cache);
    const char *network = getenv("RECOMP_NETWORK");
    rules.network = network && std::string(network) == "1";
    return rules;
}
