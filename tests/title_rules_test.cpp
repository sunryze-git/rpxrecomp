// What the rules of title_rules.h let a locked title do in a made-up storage, and what they do not.
#include "runtime.h"
#include "title_rules.h"
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

void log_line(const char *, ...) {}

namespace {
int failures = 0;
void expect(bool good, const std::string &what) {
    if (good) return;
    std::fprintf(stderr, "title_rules_test: %s\n", what.c_str());
    ++failures;
}
void write_file(const fs::path &path, const std::string &text = "text") {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}
bool reads(const fs::path &path) { return open(path.c_str(), O_RDONLY) >= 0; }
bool writes(const fs::path &path) { return open(path.c_str(), O_WRONLY | O_CREAT, 0600) >= 0; }
} // namespace

int main() {
    if (const std::string problem = isolation::problem(); !problem.empty()) {
        std::printf("title_rules_test: SKIP: %s\n", problem.c_str());
        return 0;
    }
    for (const char *name : {"RECOMP_CRASH_DIR", "RECOMP_SHOT_DIR", "RECOMP_DUMP_DIR", "RECOMP_SYSTEM_LIBS",
                             "RECOMP_FW_IMG", "XDG_STATE_HOME", "CAFE_PACKAGE_ROOT", "RECOMP_NETWORK"})
        unsetenv(name);
    char name[] = "/tmp/cafe-rules-XXXXXX";
    const fs::path base = mkdtemp(name), nand = base / "nand", build = base / "cache/rpxrecomp",
                   programs = build / "programs";
    fs::current_path(base); // in a checkout, logs go to its build folder
    setenv("HOME", base.c_str(), 1);
    setenv("RECOMP_PPC_LOG", (base / "ppc.log").c_str(), 1);
    const std::string game("\x7f"
                           "ELF\x01\x02\x01\0\0\0\0\0\0\0\0\0\0\x02\0\x14",
                           20);
    write_file(base / "private");
    write_file(base / "games/game.rpx", game);
    write_file(base / "drive/00001234/content/level");
    write_file(base / "firmware");
    write_file(base / "downloads/letter");
    write_file(base / "downloads/homebrew.so");
    // Opening the pipe would wait for a writer.
    mkfifo((base / "pipe").c_str(), 0600);
    write_file(base / "downloads/homebrew.sources", std::string(64, '0') + "  " + (base / "private").string() + "\n" +
                                                        std::string(64, '0') + "  " + (base / "pipe").string() + "\n");
    // Beside the downloads, where a bundle's own code folder can be.
    write_file(base / "code/library.rpl", game);
    write_file(base / "code/project/key");
    write_file(base / "vol/letter");
    fs::create_directory(base / "traces");
    setenv("RECOMP_TRACE_DIR", (base / "traces/one").c_str(), 1);
    setenv("RECOMP_INPUT_RECORD", "recording", 1); // would grant the home folder
    write_file(base / "downloads/homebrew.rpx", game);
    write_file(build / "latte/pipelines");
    write_file(build / "iosu/iosu.so");
    write_file(build / "iosu/iosu.sources", std::string(64, '0') + "  " + (base / "firmware").string() + "\n");
    write_file(programs / "one/one.so");
    write_file(programs / "one/one.sources", std::string(64, '0') + "  " + (base / "games/game.rpx").string() + "\n" +
                                                 std::string(64, '0') + "  " + (base / "private").string() + "\n");
    write_file(nand / "nand.json");
    write_file(nand / "mods/one/mod.so");
    write_file(nand / "mlc/usr/title/00050000/00005678/code/two.rpx");
    write_file(nand / "mlc/usr/Save/00050000/old");
    write_file(nand / "slc/title/00050010/1000400a/code/coreinit.rpl");
    fs::create_directory_symlink(base / "drive/00001234", nand / "mlc/usr/title/00050000/00001234");

    TitleFolders folders;
    folders.executable = "/proc/self/exe";
    folders.iosu = build / "iosu/iosu.so";
    folders.program = base / "downloads/homebrew.so";
    folders.bundle_directories = {programs};
    folders.bundles = {programs / "one/one.so"};
    folders.nand = nand;
    folders.mods = nand / "mods";
    folders.shader_cache = build / "latte";

    std::fflush(nullptr);
    if (const pid_t child = fork(); !child) {
        configure_driver_cache(folders.shader_cache);
        if (const std::string error = isolation::lock(title_rules(folders)); !error.empty())
            expect(false, "no lock: " + error);
        for (const fs::path &path :
             {nand / "nand.json", nand / "mods/one/mod.so", nand / "mlc/usr/title/00050000/00005678/code/two.rpx",
              nand / "mlc/usr/title/00050000/00001234/content/level",
              nand / "slc/title/00050010/1000400a/code/coreinit.rpl", programs / "one/one.so", base / "games/game.rpx",
              base / "firmware", base / "downloads/homebrew.so", base / "downloads/homebrew.sources",
              base / "downloads/homebrew.rpx", base / "code/library.rpl"}) {
            expect(reads(path), "cannot read " + path.string());
            expect(!writes(path), "can write " + path.string());
        }
        for (const fs::path &path :
             {nand / "mlc/usr/Save/00050000/new", nand / "mlc/usr/boss/new", nand / "mlc/sys/config/new",
              nand / "slc/proc/new", nand / "slccmpt/new", nand / "ram/new", nand / "clock", nand / ".lock",
              build / "latte/new", build / "latte/vulkan/driver/new", base / "ppc.log", base / "traces/new",
              base / ".local/state/rpxrecomp/logs/new"})
            expect(writes(path), "cannot write " + path.string());
        for (const fs::path &path :
             {base / "private", base / "downloads/letter", base / "code/project/key", base / "vol/letter"})
            expect(!reads(path), "can read " + path.string());
        for (const fs::path &path : {base / "new", base / "downloads/new", nand / "new", nand / "mods/new",
                                     nand / "mlc/new", nand / "mlc/usr/new", nand / "mlc/usr/title/new",
                                     nand / "slc/title/new", build / "new", programs / "new", programs / "one/new"})
            expect(!writes(path), "can create " + path.string());
        expect(!symlink((base / "private").c_str(), (nand / "ram/way-out").c_str()) && !reads(nand / "ram/way-out"),
               "a link in ram leads out");
        expect(rename((nand / "ram/way-out").c_str(), (nand / "mlc/usr/Save/way-out").c_str()) != 0,
               "can move a link among saves");
        expect(!fs::exists(nand / "mlc/usr/save"), "made a second save folder");
        expect(std::string(getenv("MESA_SHADER_CACHE_DIR")).starts_with(build.string()),
               "the driver keeps its own cache");
        _exit(failures != 0);
    } else {
        int status = 0;
        waitpid(child, &status, 0);
        failures += status != 0;
    }
    // Restrict each launch to its own standalone volume. The parent is
    // still the desktop side and can open either game's files.
    unsetenv("RECOMP_VOL");
    const fs::path slot = "vol/storage_mlc01/usr/save/00000000/00000000/user/common/slot";
    for (const char *game : {"one", "two"}) {
        write_file(base / game / "vol/content/item");
        write_file(base / game / slot);
    }
    for (const char *game : {"one", "two"}) {
        const auto dir = base / game;
        const auto other = base / (std::string(game) == "one" ? "two" : "one");
        if (const pid_t child = fork(); !child) {
            folders.program = dir / "game.so";
            folders.nand.clear();
            expect(isolation::lock_thread(title_rules(folders)).empty(), "cannot restrict standalone worker");
            expect(reads(dir / "vol/content/item") && !writes(dir / "vol/content/item"), "wrong content access");
            expect(writes(dir / slot), "game cannot save");
            expect(!writes(other / slot), "game can change the other game's save");
            _exit(failures != 0);
        } else {
            int status = 0;
            waitpid(child, &status, 0);
            failures += status != 0;
        }
    }
    std::error_code ignored;
    fs::remove_all(base, ignored);
    if (!failures) std::puts("title_rules_test: ok");
    return failures != 0;
}
