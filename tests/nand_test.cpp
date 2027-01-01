// Host tests for the virtual NAND (runtime/nand.cpp). Everything happens in temporary directories.
#include "check.h"
#include "files.h"
#include "nand.h"
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <strings.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <thread>
#include <tuple>
#include <unistd.h>

namespace fs = std::filesystem;

// Stands in for the C library's, to fail as a file system without locks does.
static bool g_no_locks;
extern "C" int flock(int fd, int operation) noexcept {
    if (!g_no_locks) return int(syscall(SYS_flock, fd, operation));
    errno = ENOLCK;
    return -1;
}

static void touch(const fs::path &path, const std::string &text = "x") { spit(path, text); }

// A NAND tree with a Menu-like system title and a save.
static fs::path make_tree(const fs::path &root) {
    touch(root / "mlc/sys/title/00050010/10040100/content/Layout/Common.arc", "arc");
    touch(root / "mlc/usr/title/00050000/10145000/content/Data.bin", "game");
    touch(root / "mlc/usr/save/00050010/1004a100/user/common/db/FFL_ODB.dat", "db");
    touch(root / "slc/config/system.xml", "xml");
    return root;
}

static NandPath read(Nand &nand, const NandView &view, const char *path) {
    return nand.resolve(view, path, NandIntent::Read);
}

// The reference mapping that the Nand::vol fallback must match.
static std::string old_resolve_case(const std::string &root, const std::string &path) {
    std::string resolved = root;
    size_t start = 0;
    while (start < path.size()) {
        size_t end = path.find('/', start + 1);
        std::string part = path.substr(start + 1, end == std::string::npos ? std::string::npos : end - start - 1);
        start = end == std::string::npos ? path.size() : end;
        if (part.empty()) continue;
        std::string candidate = resolved + "/" + part;
        struct stat info;
        if (stat(candidate.c_str(), &info) != 0) {
            if (DIR *directory = opendir(resolved.c_str())) {
                while (dirent *entry = readdir(directory)) {
                    if (strcasecmp(entry->d_name, part.c_str()) == 0) {
                        candidate = resolved + "/" + entry->d_name;
                        break;
                    }
                }
                closedir(directory);
            }
        }
        resolved = candidate;
    }
    return resolved;
}

static std::string old_host_path(const std::string &vol, const char *guest) {
    std::string path = guest[0] == '/' ? guest : std::string("/vol/content/") + guest;
    if (path.rfind("/vol", 0) == 0) path.erase(0, 4);
    return old_resolve_case(vol, path);
}

static void test_open(const fs::path &base) {
    fs::path root = base / "open";
    std::string error;
    CHECK(!Nand::open(root.string(), error));
    CHECK(error.find("mlc") != std::string::npos);
    CHECK(!fs::exists(root / ".lock"));

    make_tree(root);
    touch(root / "ram/config/stale.xml");
    // Held open, so that a new folder cannot get the same number.
    const int held = open((root / "ram").c_str(), O_RDONLY | O_DIRECTORY);
    struct stat before, after;
    CHECK(held >= 0 && !fstat(held, &before));
    auto first = Nand::open(root.string(), error);
    CHECK(first);
    CHECK(!fs::exists(root / "ram/config/stale.xml"));
    // The folder itself stays: a title may not change what is beside it.
    CHECK(!stat((root / "ram").c_str(), &after) && after.st_ino == before.st_ino);
    close(held);
    CHECK(fs::is_directory(root / "ram/config"));
    CHECK(fs::is_directory(root / "ram/proc/usb"));
    CHECK(!fs::exists(root / "mlc/sys/config"));

    CHECK(!Nand::open(root.string(), error));
    CHECK(error == "in use by another process");
    first->release_storage();
    g_no_locks = true;
    CHECK(!Nand::open(root.string(), error));
    CHECK(error == std::string("cannot lock .lock: ") + strerror(ENOLCK));
    g_no_locks = false;
    auto other = Nand::open(root.string(), error);
    CHECK(other && !first->acquire_storage(error));
    other.reset();
    touch(root / "ram/config/session");
    CHECK(first->acquire_storage(error) && fs::exists(root / "ram/config/session"));
    CHECK(!Nand::open(root.string(), error));
    first.reset();
    CHECK(Nand::open(root.string(), error));

    // What a link in its place leads to is not emptied.
    fs::remove_all(root / "ram");
    touch(base / "behind-ram/kept.txt");
    fs::create_directory_symlink(base / "behind-ram", root / "ram");
    CHECK(!Nand::open(root.string(), error));
    CHECK(error == "ram is not a folder" && fs::exists(base / "behind-ram/kept.txt"));
    fs::remove(root / "ram");

    // Layout 1 NANDs are refused with an upgrade hint before MCP panics on missing slccmpt/slc/title.
    touch(root / "nand.json", "{\n  \"layout\": 1\n}\n");
    error.clear();
    CHECK(!Nand::open(root.string(), error));
    CHECK(error.find("nand upgrade") != std::string::npos);
    touch(root / "nand.json", "{\n  \"layout\": 2\n}\n");
    CHECK(Nand::open(root.string(), error));
}

static std::set<std::string> listing(const fs::path &root) {
    std::set<std::string> found;
    for (const auto &entry : fs::recursive_directory_iterator(root))
        if (const std::string path = entry.path().lexically_relative(root).generic_string();
            path.rfind("ram", 0) != 0 && path != ".lock")
            found.insert(path + (entry.is_regular_file() ? "=" + slurp(entry.path().string()) : ""));
    return found;
}

// The checksum of a Mii database: CRC-16 with the polynomial 0x1021.
static unsigned crc16(const std::string &data) {
    unsigned crc = 0;
    for (unsigned char byte : data) {
        crc ^= byte << 8;
        for (int bit = 0; bit < 8; bit++) crc = (crc << 1 ^ (crc & 0x8000 ? 0x1021 : 0)) & 0xFFFF;
    }
    return crc;
}

// Takes the empty Mii database in the directory out of the listing, if it is whole.
static bool take_empty_miis(std::set<std::string> &listing, const fs::path &root, const std::string &db) {
    for (const auto &[name, mark, size] : {std::tuple("FFL_HDB.dat", "FFHA", 44032u),
                                           {"FFL_ODB.dat", "FFOC", 276544u},
                                           {"FFL_ODB_OLD.dat", "FFOC", 276544u}}) {
        const std::string data = slurp((root / db / name).string());
        // Over the data and its own checksum, the CRC is zero.
        if (data.size() != size || data.compare(0, 4, mark) != 0 || crc16(data) != 0 ||
            listing.erase(db + "/" + name + "=" + data) != 1)
            return false;
    }
    return true;
}

// A tree without a Mii database gets an empty one, and nothing else changes.
static void test_mii_database(const fs::path &base) {
    const std::string guest = "/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/db/FFL_HDB.dat",
                      db = "mlc/usr/save/00050010/1004a100/user/common/db";
    const auto legacy = [&](const char *name) {
        const fs::path root = make_tree(base / name);
        fs::remove_all(root / "mlc/usr/save");
        touch(root / "mlc/usr/save/00050000/10145000/user/80000001/save.dat", "progress");
        touch(root / "nand.json", "{\n  \"layout\": 2\n}\n");
        return root;
    };
    const auto writes = [&](Nand &nand) {
        const NandPath path = nand.resolve(NandView{}, guest, NandIntent::Write);
        FILE *file = path.status == NandStatus::Ok ? nand.open_file(path.host, "wb") : nullptr;
        return file && fclose(file) == 0;
    };
    fs::path root = legacy("legacy");
    auto before = listing(root);
    std::string error;
    {
        auto nand = Nand::open(root.string(), error);
        CHECK(nand && error.empty() && fs::is_directory(root / db));
        auto now = listing(root);
        CHECK(take_empty_miis(now, root, db));
        for (fs::path path = db; path != "mlc/usr/save"; path = path.parent_path())
            CHECK(now.erase(path.generic_string()) == 1);
        CHECK(now == before);
        CHECK(writes(*nand));
        // A tree in use is left alone.
        fs::remove_all(root / "mlc/usr/save/00050010");
        std::string other;
        CHECK(!Nand::open(root.string(), other) && listing(root) == before);
    }
    // The folder alone, as `nand init` makes it, gets the files too.
    fs::create_directories(root / db);
    CHECK(Nand::open(root.string(), error) && error.empty() && fs::file_size(root / db / "FFL_ODB.dat") == 276544);
    fs::remove_all(root / db);
    // A database that is there stays, and so do its files and times.
    touch(root / db / "FFL_ODB.dat", "miis");
    before = listing(root);
    const auto time = fs::last_write_time(root / db);
    CHECK(Nand::open(root.string(), error) && error.empty() && listing(root) == before &&
          fs::last_write_time(root / db) == time);

    // Names in another letter case are the same directories, and only what they lack is added.
    root = legacy("case");
    touch(root / "mlc/usr/save/00050010/1004A100/user/Common/mine.dat", "mine");
    before = listing(root);
    {
        auto nand = Nand::open(root.string(), error);
        auto now = listing(root);
        const std::string other = "mlc/usr/save/00050010/1004A100/user/Common/db";
        CHECK(nand && error.empty() && take_empty_miis(now, root, other) && now.erase(other) == 1 && now == before);
        CHECK(nand && writes(*nand));
    }
    // So are the files'.
    root = legacy("filecase");
    touch(root / db / "ffl_odb_old.DAT", "miis");
    before = listing(root);
    CHECK(Nand::open(root.string(), error) && error.empty() && listing(root) == before);
    // A directory that cannot be listed may hold a database.
    if (geteuid() != 0) {
        fs::permissions(root / db, fs::perms::owner_write | fs::perms::owner_exec);
        error.clear();
        CHECK(Nand::open(root.string(), error) && error.find("Miis") != std::string::npos);
        fs::permissions(root / db, fs::perms::owner_all);
        CHECK(listing(root) == before);
        error.clear();
    }
    // A link to a directory is one. The saves can be on another disk.
    root = legacy("linked");
    fs::rename(root / "mlc/usr/save", base / "elsewhere");
    fs::create_directory_symlink(base / "elsewhere", root / "mlc/usr/save");
    CHECK(Nand::open(root.string(), error) && error.empty() && fs::is_directory(root / db) &&
          fs::is_symlink(root / "mlc/usr/save"));

    // What is in the way stays, and the tree opens for the titles that need no Miis.
    for (const char *way : {"file", "nowhere", "sealed", "sealed db"}) {
        const bool sealed = !strncmp(way, "sealed", 6);
        if (sealed && geteuid() == 0) continue; // nothing is sealed for root
        root = legacy(way);
        const fs::path parent = way == std::string("sealed db") ? root / db : root / "mlc/usr/save/00050010/1004a100";
        if (way == std::string("file")) touch(parent, "mine");
        else if (way == std::string("nowhere"))
            fs::create_directories(parent.parent_path()), fs::create_symlink("nowhere", parent);
        else fs::create_directories(parent), fs::permissions(parent, fs::perms::owner_read | fs::perms::owner_exec);
        before = listing(root);
        error.clear();
        auto nand = Nand::open(root.string(), error);
        CHECK(nand && error.find("1004a100") != std::string::npos && error.find("Miis") != std::string::npos);
        CHECK(listing(root) == before);
        CHECK(nand &&
              read(*nand, NandView{}, "/vol/storage_mlc01/usr/save/00050000/10145000/user/80000001/save.dat").status ==
                  NandStatus::Ok);
        if (sealed) fs::permissions(parent, fs::perms::owner_all);
    }
}

static void test_update_content(const fs::path &base) {
    fs::path root = make_tree(base / "update");
    touch(root / "mlc/usr/title/00050000/10145000/content/Dir/b.bin", "game");
    touch(root / "mlc/usr/title/00050000/10145000/content/Dir/keep.bin", "game");
    touch(root / "mlc/usr/title/0005000e/10145000/content/data.BIN", "update");
    touch(root / "mlc/usr/title/0005000e/10145000/content/dir/B.bin", "update");
    touch(root / "mlc/usr/title/0005000e/10145000/content/dir/new.bin", "update");
    touch(root / "mlc/usr/title/0005000e/10145000/content/only.bin", "update");
    std::string error;
    auto nand = Nand::open(root.string(), error);
    CHECK(nand);
    NandView game;
    game.title_id = 0x0005000010145000ull;
    auto text = [&](const char *path) {
        NandPath found = read(*nand, game, path);
        std::ifstream file(found.host);
        std::string content((std::istreambuf_iterator<char>(file)), {});
        return found.status == NandStatus::Ok ? content : std::string("<missing>");
    };
    CHECK(text("/vol/content/data.bin") == "update");
    CHECK(text("/vol/content/only.bin") == "update");
    CHECK(text("/vol/content/Dir/b.bin") == "update");
    CHECK(text("/vol/content/Dir/keep.bin") == "game");
    CHECK(text("/vol/content/Dir/new.bin") == "update");

    // A listing has the files of both, once.
    std::set<std::string> names;
    for (const char *directory : {"/vol/content", "/vol/content/Dir"}) {
        NandPath listed = read(*nand, game, directory);
        CHECK(listed.status == NandStatus::Ok);
        for (const auto &item : fs::directory_iterator(listed.host)) names.insert(item.path().filename().string());
    }
    CHECK((names == std::set<std::string>{"data.BIN", "dir", "only.bin", "B.bin", "keep.bin", "new.bin"}));
    NandPath listed = read(*nand, game, "/vol/content");
    size_t count = 0;
    for (const auto &item : fs::directory_iterator(listed.host)) (void)item, count++;
    CHECK(count == 3);
    CHECK(nand->read_only(listed.host));
    CHECK(nand->read_only(listed.host + "/dir"));
    CHECK(nand->resolve(game, "/vol/content/data.bin", NandIntent::Write).status == NandStatus::PermissionDenied);

    // The merge paths are reused. New listings must include base files and
    // changes made between sessions, without links left from the first one.
    nand->release_storage();
    touch(root / "mlc/usr/title/0005000e/10145000/content/added.bin", "after");
    CHECK(nand->acquire_storage(error));
    listed = read(*nand, game, "/vol/content/Dir");
    CHECK(fs::exists(fs::path(listed.host) / "keep.bin"));
    listed = read(*nand, game, "/vol/content");
    CHECK(fs::exists(fs::path(listed.host) / "added.bin"));

    // A title without an update is unchanged.
    NandView other;
    other.title_id = 0x0005001010040100ull;
    CHECK(read(*nand, other, "/vol/content/Layout/Common.arc").status == NandStatus::Ok);
}

static void test_content_overlays(const fs::path &base) {
    fs::path root = base / "overlays";
    const uint64_t title = 0x0005000012345678ULL;
    touch(root / "mlc/usr/title/00050000/12345678/content/shared/base.txt", "base");
    touch(root / "mlc/usr/title/00050000/12345678/content/shared/same.txt", "base");
    touch(root / "mlc/usr/title/00050000/12345678/content/base-only.txt", "base-only");
    touch(root / "mlc/usr/title/0005000e/12345678/content/shared/same.txt", "update");
    touch(root / "mlc/usr/title/0005000e/12345678/content/shared/update.txt", "update-base");
    touch(root / "mlc/usr/title/0005000e/12345678/content/shared/update-only.txt", "update-only");
    touch(root / "mod-one/shared/same.txt", "one");
    touch(root / "mod-one/shared/update.txt", "mod-update");
    touch(root / "mod-one/shared/mod-one.txt", "one-only");
    touch(base / "mod-two/shared/same.txt", "two");
    std::string error;
    auto nand = Nand::open(root.string(), error);
    CHECK(nand && nand->root_directory() == root.string());
    if (!nand) return;
    nand->set_content_overlays(title, {(root / "mod-one").string(), (base / "mod-two").string()});
    NandView view{title};
    CHECK(slurp(read(*nand, view, "/vol/content/shared/SAME.txt").host) == "two");
    CHECK(slurp(read(*nand, view, "/vol/content/shared/update.txt").host) == "mod-update");
    CHECK(slurp(read(*nand, view, "/vol/content/shared/update-only.txt").host) == "update-only");
    CHECK(slurp(read(*nand, view, "/vol/content/shared/base.txt").host) == "base");
    CHECK(nand->resolve(view, "/vol/content/shared/same.txt", NandIntent::Write).status ==
          NandStatus::PermissionDenied);
    // A mod's folder is outside the tree, and read-only all the same.
    CHECK(nand->read_only((root / "mod-one").string()) && nand->read_only((base / "mod-two/shared/same.txt").string()));
    CHECK(!nand->read_only((base / "mod-two-2").string()));
    auto listing = read(*nand, view, "/vol/content/shared");
    CHECK(fs::exists(fs::path(listing.host) / "base.txt"));
    CHECK(fs::exists(fs::path(listing.host) / "update.txt"));
    CHECK(fs::exists(fs::path(listing.host) / "mod-one.txt"));
    nand->clear_content_overlays(title);
}

static void test_add_on_mount(const fs::path &base) {
    fs::path root = make_tree(base / "add-on");
    touch(root / "mlc/usr/title/0005000c/10145000/content/0010/Pack.bin", "dlc");
    touch(root / "mlc/usr/title/0005000c/10145000/content/0011/Other.bin", "unowned");
    std::string error;
    auto nand = Nand::open(root.string(), error);
    CHECK(nand);
    NandView game;
    game.title_id = 0x0005000010145000ull;
    NandView iosu;
    iosu.iosu = true;
    // Before MCP mounts it, /vol/aoc<title ID> falls back to content, read-only.
    NandPath pack = read(*nand, game, "/vol/AOC0005000C10145000/0010/pack.bin");
    CHECK(pack.status == NandStatus::Ok);
    CHECK(pack.host == (root / "mlc/usr/title/0005000c/10145000/content/0010/Pack.bin").string());
    CHECK(nand->resolve(game, "/vol/aoc0005000c10145000/0010/pack.bin", NandIntent::Write).status ==
          NandStatus::PermissionDenied);
    CHECK(read(*nand, game, "/vol/aoc0005000c10145001/0010/pack.bin").status == NandStatus::NotFound);
    CHECK(read(*nand, game, "/vol/aoc0005000c1014500/0010/pack.bin").status == NandStatus::NotFound);

    // MCP links only owned indices into the ephemeral link directory and mounts it at /vol/aoc<ID>.
    CHECK(nand->make_add_on_link("/vol/storage_mlc01/usr/title/0005000c/10145000/link/0010") == NandStatus::Ok);
    CHECK(nand->make_add_on_link("/vol/storage_mlc01/usr/title/0005000c/10145000/link/0010") == NandStatus::Ok);
    CHECK(nand->make_add_on_link("/vol/storage_mlc01/usr/title/0005000c/10145000/link/9999") == NandStatus::NotFound);
    NandPath unowned_link =
        nand->resolve(iosu, "/vol/storage_mlc01/usr/title/0005000c/10145000/link/0011", NandIntent::Write);
    CHECK(unowned_link.status == NandStatus::Ok);
    CHECK(!nand->remove(unowned_link.host) && errno == ENOENT);
    CHECK(nand->resolve(game, "/vol/storage_mlc01/usr/title/0005000c/10145000/link/0010", NandIntent::Write).status ==
          NandStatus::PermissionDenied);

    nand->set_add_on_mount("/vol/aoc0005000c10145000", "/vol/storage_mlc01/usr/title/0005000c/10145000/link");
    NandPath mounted = read(*nand, game, "/vol/aoc0005000c10145000/0010/pack.bin");
    CHECK(mounted.status == NandStatus::Ok);
    std::ifstream file(mounted.host);
    CHECK(std::string((std::istreambuf_iterator<char>(file)), {}) == "dlc");
    CHECK(nand->read_only(mounted.host));
    CHECK(nand->resolve(game, "/vol/aoc0005000c10145000/0010/pack.bin", NandIntent::Write).status ==
          NandStatus::PermissionDenied);
    struct stat info;
    NandPath unowned = read(*nand, game, "/vol/aoc0005000c10145000/0011/other.bin");
    CHECK(unowned.status == NandStatus::Ok && stat(unowned.host.c_str(), &info) != 0);
    // Ephemeral links never write into mlc/usr/title.
    CHECK(!fs::exists(root / "mlc/usr/title/0005000c/10145000/link"));

    // Unmounting clears the /vol/aoc<ID> mount until opened again.
    nand->unmount_add_on("/vol/aoc0005000c10145000");
    CHECK(read(*nand, game, "/vol/aoc0005000c10145000/0010/pack.bin").status == NandStatus::NotFound);
}

static void test_bound_volume(const fs::path &base) {
    fs::path root = make_tree(base / "bound");
    touch(root / "mlc/usr/title/00050000/10145000/meta/Manual.bfma", "manual");
    const std::string meta = "/vol/storage_mlc01/usr/title/00050000/10145000/meta";
    std::string error;
    auto nand = Nand::open(root.string(), error);
    CHECK(nand);
    const NandView viewer{0x000500301001710Aull}, other{0x0005000010145000ull};
    CHECK(read(*nand, viewer, "/vol/meta_priv/Manual.bfma").status == NandStatus::NotFound);

    // The title that mounts it sees the directory, which stays read-only.
    CHECK(nand->bind_volume(viewer, "/vol/meta_priv", meta) == NandStatus::Ok);
    const std::string host = (root / "mlc/usr/title/00050000/10145000/meta/Manual.bfma").string();
    CHECK(read(*nand, viewer, "/vol/META_priv/manual.bfma").host == host);
    CHECK(nand->resolve(viewer, "/vol/meta_priv/Manual.bfma", NandIntent::Write).status ==
          NandStatus::PermissionDenied);
    CHECK(read(*nand, other, "/vol/meta_priv/Manual.bfma").status == NandStatus::NotFound);

    // A source that is missing or a file mounts nothing, and leaves no earlier mount.
    CHECK(nand->bind_volume(viewer, "/vol/meta_priv", meta + "/none") == NandStatus::NotFound);
    CHECK(read(*nand, viewer, "/vol/meta_priv/Manual.bfma").status == NandStatus::NotFound);
    CHECK(nand->bind_volume(viewer, "/vol/meta_priv", meta + "/Manual.bfma") == NandStatus::NotFound);
    CHECK(nand->bind_volume(viewer, "/vol/meta_priv", "/dev/slc01") == NandStatus::NotFound);

    // A volume of the tree keeps its place.
    CHECK(nand->bind_volume(other, "/vol/content", meta) == NandStatus::Ok);
    CHECK(read(*nand, other, "/vol/content/data.bin").host ==
          (root / "mlc/usr/title/00050000/10145000/content/Data.bin").string());

    CHECK(nand->bind_volume(viewer, "/vol/meta_priv", meta) == NandStatus::Ok);
    nand->unbind_volume(viewer.title_id, "/vol/meta_priv");
    CHECK(read(*nand, viewer, "/vol/meta_priv/Manual.bfma").status == NandStatus::NotFound);

    // A title that exits loses its mounts, and the others keep theirs.
    CHECK(nand->bind_volume(viewer, "/vol/meta_priv", meta) == NandStatus::Ok);
    CHECK(nand->bind_volume(other, "/vol/meta_priv", meta) == NandStatus::Ok);
    nand->unbind_volumes(viewer.title_id);
    CHECK(read(*nand, viewer, "/vol/meta_priv/Manual.bfma").status == NandStatus::NotFound);
    CHECK(read(*nand, other, "/vol/meta_priv/Manual.bfma").host == host);
}

static void test_device_id(const fs::path &base) {
    fs::path root = make_tree(base / "tickets");
    std::string error;
    auto nand = Nand::open(root.string(), error);
    CHECK(nand->ticket_device_id() == 0);
    auto ticket = [](uint32_t id, uint32_t extension = 0x14) {
        std::string bytes(0x2A4 + extension, 0);
        auto word = [&](size_t offset, uint32_t value) {
            for (int i = 0; i < 4; i++) bytes[offset + i] = char(value >> (24 - 8 * i));
        };
        word(0, 0x10004);
        bytes[0x1BC] = 1;
        word(0x1D8, id);
        word(0x2A8, extension);
        return bytes;
    };
    fs::path apps = root / "slc/rights/ticket/apps";
    touch(apps / "0000/00000001.tik", ticket(0, 0xAC) + ticket(0x41234567));
    CHECK(nand->ticket_device_id() == 0x41234567);
    touch(apps / "0001/00000002.tik", ticket(0x41234567));
    touch(apps / "0001/00000003.tik", ticket(0x43210000, 0xAC).substr(0, 0x2B8));
    touch(apps / "0002/00000004.tik", ticket(0x12345678));
    CHECK(nand->ticket_device_id() == 0x41234567);
    touch(apps / "0001/00000002.tik", ticket(0x43210000));
    CHECK(nand->ticket_device_id() == 0);
}

static void test_mounts(const fs::path &base) {
    fs::path root = make_tree(base / "mounts");
    std::string error;
    auto nand = Nand::open(root.string(), error);
    NandView view{0x0005001000000000ull | 0x10040100, "/vol/content"};

    NandPath content = read(*nand, view, "/vol/content/layout/COMMON.ARC");
    CHECK(content.status == NandStatus::Ok);
    CHECK(content.host == (root / "mlc/sys/title/00050010/10040100/content/Layout/Common.arc").string());
    // Relative paths start in the working directory.
    CHECK(read(*nand, view, "Layout/common.arc").host == content.host);
    view.cwd = "/vol/content/layout";
    CHECK(read(*nand, view, "common.arc").host == content.host);
    CHECK(read(*nand, NandView{view.title_id}, "vol/content/layout/common.arc").host == content.host);

    // A save directory ACP mounted replaces the title's own.
    NandView applet{0x000500301001210Aull};
    CHECK(read(*nand, applet, "/vol/save/common/a").host ==
          (root / "mlc/usr/save/00050030/1001210a/user/common/a").string());
    nand->set_save_directory(applet.title_id, "/vol/storage_mlc01/usr/save/00050030/10012100/user/");
    CHECK(read(*nand, applet, "/vol/save/common/a").host ==
          (root / "mlc/usr/save/00050030/10012100/user/common/a").string());
    // Empty names and dots add nothing, and a path that could leave a directory changes nothing.
    nand->set_save_directory(applet.title_id, "/vol//storage_mlc01/./usr/save/00050030/1001210A/user");
    CHECK(read(*nand, applet, "/vol/save/common/a").host ==
          (root / "mlc/usr/save/00050030/1001210A/user/common/a").string());
    nand->set_save_directory(applet.title_id, "/vol/storage_mlc01/usr/save/../title/00050000");
    CHECK(read(*nand, applet, "/vol/save/common/a").host ==
          (root / "mlc/usr/save/00050030/1001210A/user/common/a").string());
    // A save directory is "common" or eight hex digits.
    for (const char *name : {"/vol/save/8000000/a", "/vol/save/800000001/a", "/vol/save/8000000g/a"})
        CHECK(read(*nand, applet, name).status == NandStatus::NotFound);

    NandView game{0x0005000000000000ull | 0x10145000, "/vol/content"};
    CHECK(read(*nand, game, "/vol/content/data.bin").host ==
          (root / "mlc/usr/title/00050000/10145000/content/Data.bin").string());
    NandView missing{0x0005001000000000ull | 0x1, "/vol/content"};
    CHECK(read(*nand, missing, "/vol/content/a").status == NandStatus::NotFound);

    CHECK(read(*nand, view, "/vol/storage_MLC01/USR/save/00050010/1004A100/user/common/DB/ffl_odb.dat").host ==
          (root / "mlc/usr/save/00050010/1004a100/user/common/db/FFL_ODB.dat").string());
    CHECK(read(*nand, view, "/vol/storage_slc01/config/SYSTEM.XML").host == (root / "slc/config/system.xml").string());

    // The save mount is the view's own save directory.
    NandView menu{0x0005001000000000ull | 0x1004a100, "/vol/content"};
    CHECK(read(*nand, menu, "/vol/save/common/db/ffl_odb.dat").host ==
          (root / "mlc/usr/save/00050010/1004a100/user/common/db/FFL_ODB.dat").string());
    NandPath user = nand->resolve(menu, "/vol/save/80000001/x.sav", NandIntent::Write);
    CHECK(user.status == NandStatus::Ok);
    CHECK(user.host == (root / "mlc/usr/save/00050010/1004a100/user/80000001/x.sav").string());
    CHECK(read(*nand, menu, "/vol/save/nobody/x").status == NandStatus::NotFound);
    CHECK(read(*nand, menu, "/vol/save").status == NandStatus::NotFound);

    // Nothing else is reachable.
    CHECK(read(*nand, view, "/vol/external01/a").status == NandStatus::NotFound);
    CHECK(read(*nand, view, "/vol/system_ram/config").status == NandStatus::NotFound);
    CHECK(read(*nand, view, "/vol/shared_fonts/CafeStd.ttf").status == NandStatus::NotFound);
    CHECK(read(*nand, view, "/vol").status == NandStatus::NotFound);
    CHECK(read(*nand, view, "/tmp/x").status == NandStatus::NotFound);
    CHECK(read(*nand, view, "/volume/content/a").status == NandStatus::NotFound);
    CHECK(read(*nand, view, "/vol/sys/proc_slc/prefs/cafe.xml").status == NandStatus::NotFound);

    // An IOSU process also sees the system volumes and MCP's binds of their proc directories.
    NandView iosu{0, "/vol", true};
    CHECK(read(*nand, iosu, "/vol/system_ram/config").host == (root / "ram/config").string());
    CHECK(read(*nand, iosu, "/vol/system_slc/config/system.xml").host == (root / "slc/config/system.xml").string());
    CHECK(read(*nand, iosu, "/vol/system/config/system.xml").host == (root / "slc/config/system.xml").string());
    CHECK(read(*nand, iosu, "/vol/sys/proc_slc/prefs/cafe.xml").host == (root / "slc/proc/prefs/cafe.xml").string());
    CHECK(read(*nand, iosu, "/vol/sys/proc_ram/usb").host == (root / "ram/proc/usb").string());
    CHECK(read(*nand, iosu, "/vol/sys/proc/prefs/compat.bin").host == (root / "slc/proc/prefs/compat.bin").string());
    CHECK(read(*nand, iosu, "/vol/sys/other").status == NandStatus::NotFound);
    CHECK(read(*nand, iosu, "/vol/sys").status == NandStatus::NotFound);
}

static void test_dot_dot(const fs::path &base) {
    fs::path root = make_tree(base / "dots");
    std::string error;
    auto nand = Nand::open(root.string(), error);
    NandView view{0x0005001000000000ull | 0x10040100, "/vol/content"};
    for (NandIntent intent : {NandIntent::Read, NandIntent::Write}) {
        CHECK(nand->resolve(view, "/vol/content/../storage_mlc01", intent).status == NandStatus::InvalidPath);
        CHECK(nand->resolve(view, "../x", intent).status == NandStatus::InvalidPath);
        CHECK(nand->resolve(view, "/vol/storage_mlc01/usr/..", intent).status == NandStatus::InvalidPath);
        CHECK(nand->resolve(view, "/vol/storage_mlc01/usr/save/..", intent).status == NandStatus::InvalidPath);
    }
    // A dot or empty component is harmless.
    CHECK(read(*nand, view, "/vol/content/./layout//common.arc").status == NandStatus::Ok);
    CHECK(read(*nand, view, "/vol/content/./layout//common.arc").host ==
          (root / "mlc/sys/title/00050010/10040100/content/Layout/Common.arc").string());
}

static void test_read_only(const fs::path &base) {
    fs::path root = make_tree(base / "readonly");
    std::string error;
    auto nand = Nand::open(root.string(), error);
    NandView view{0x0005001000000000ull | 0x10040100, "/vol/content"};
    auto write = [&](const char *path) { return nand->resolve(view, path, NandIntent::Write).status; };

    CHECK(write("/vol/content/layout/Common.arc") == NandStatus::PermissionDenied);
    CHECK(write("/vol/content/new.bin") == NandStatus::PermissionDenied);
    CHECK(write("layout/common.arc") == NandStatus::PermissionDenied);
    CHECK(write("/VOL/CONTENT") == NandStatus::PermissionDenied);
    CHECK(write("/vol/storage_mlc01/sys/title/00050010/10040100/code/app.xml") == NandStatus::PermissionDenied);
    CHECK(write("/vol/storage_mlc01/SYS/Title") == NandStatus::PermissionDenied);
    CHECK(write("/vol/storage_mlc01/usr/title/00050000/10145000/content/Data.bin") == NandStatus::PermissionDenied);
    CHECK(write("/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/new.dat") == NandStatus::Ok);
    CHECK(write("/vol/storage_mlc01/sys/config/cafe.xml") == NandStatus::Ok);
    CHECK(write("/vol/storage_mlc01/usr/titles") == NandStatus::Ok);
    CHECK(write("/vol/storage_slc01/config/x.xml") == NandStatus::Ok);
    CHECK(write("/vol/save/common/x") == NandStatus::Ok);
    // Reading the same places is fine.
    CHECK(read(*nand, view, "/vol/storage_mlc01/sys/title/00050010/10040100/content/Layout/Common.arc").status ==
          NandStatus::Ok);
    CHECK(read(*nand, view, "/vol/storage_mlc01/usr/title").status == NandStatus::Ok);

    // The OS title on the SLC, through the ordinary mount and IOSU's.
    const char *coreinit = "title/00050010/1000400a/code/coreinit.rpl";
    CHECK(write((std::string("/vol/storage_slc01/") + coreinit).c_str()) == NandStatus::PermissionDenied);
    CHECK(write("/vol/storage_slc01/TITLE") == NandStatus::PermissionDenied);
    CHECK(write("/vol/storage_slc01/title/00050010/1000400a/code/new.rpl") == NandStatus::PermissionDenied);
    CHECK(write("/vol/storage_slc01/titles") == NandStatus::Ok);
    NandView iosu{0, "/vol", true};
    for (const char *mount : {"/vol/system/", "/vol/system_slc/", "/vol/storage_slc01/"}) {
        CHECK(nand->resolve(iosu, std::string(mount) + coreinit, NandIntent::Write).status ==
              NandStatus::PermissionDenied);
        CHECK(nand->resolve(iosu, std::string(mount) + "config/x.xml", NandIntent::Write).status == NandStatus::Ok);
        CHECK(nand->resolve(iosu, std::string(mount) + coreinit, NandIntent::Read).status == NandStatus::Ok);
    }
    CHECK(nand->resolve(iosu, "/vol/sys/proc_slc/prefs/cafe.xml", NandIntent::Write).status == NandStatus::Ok);
}

// A protected directory stays protected only while every directory above it keeps its name.
static void test_protected_ancestors(const fs::path &base) {
    fs::path root = make_tree(base / "ancestors");
    touch(root / "slc/title/00050010/1000400a/code/coreinit.rpl", "os");
    touch(root / "mod/mods/m/content/a", "mod");
    std::string error;
    auto nand = Nand::open(root.string(), error);
    CHECK(nand);
    if (!nand) return;
    const NandView game{0x0005000010145000ull}, iosu{0, "/vol", true};
    auto refused = [&](const NandView &view, const std::string &guest) {
        NandPath from = nand->resolve(view, guest, NandIntent::Write);
        CHECK(from.status == NandStatus::Ok);
        if (from.status != NandStatus::Ok) return;
        const std::string aside = (root / "slc/aside").string();
        errno = 0;
        bool renamed = nand->rename(from.host, aside);
        CHECK(!renamed && errno == EPERM);
        if (renamed) fs::rename(aside, from.host);
        errno = 0;
        CHECK(!nand->remove(from.host) && errno == EPERM);
        CHECK(fs::exists(from.host));
    };
    for (const char *path :
         {"/vol/storage_mlc01", "/vol/storage_mlc01/usr", "/vol/storage_MLC01/SYS", "/vol/storage_slc01"})
        refused(game, path);
    for (const char *path : {"/vol/system", "/vol/system_slc", "/vol/system_ram"}) refused(iosu, path);
    // The same directories through volumes mounted on them.
    CHECK(nand->bind_volume(game, "/vol/bound", "/vol/storage_mlc01/usr") == NandStatus::Ok);
    refused(game, "/vol/bound");
    nand->set_add_on_mount("/vol/aoc0005000c10145000", "/vol/system_ram");
    refused(game, "/vol/aoc0005000c10145000");
    nand->unmount_add_on("/vol/aoc0005000c10145000");
    // A mod's directory is read-only wherever it is.
    nand->set_content_overlays(game.title_id, {(root / "mod/mods/m/content").string()});
    errno = 0;
    CHECK(!nand->rename((root / "mod").string(), (root / "slc/aside").string()) && errno == EPERM);
    // The host would take the path to end at the zero, so to be the protected directory.
    for (std::string name : {"/vol/storage_mlc01/usr/title", "/vol/storage_mlc01/usr/title/.."})
        CHECK(nand->resolve({}, name + '\0', NandIntent::Write).status == NandStatus::InvalidPath);
    nand->clear_content_overlays(game.title_id);

    // Nothing takes the place of a missing one either.
    fs::remove_all(root / "mlc/sys");
    CHECK(nand->make_dirs((root / "mlc/planted/title").string()));
    errno = 0;
    CHECK(!nand->rename((root / "mlc/planted").string(), (root / "mlc/sys").string()) && errno == EPERM);
    // Names in another letter case on disk.
    fs::rename(root / "mlc/usr", root / "mlc/USR");
    refused(game, "/vol/storage_mlc01/usr");

    // Everything else moves as before.
    const std::string save = (root / "mlc/USR/save/00050010/1004a100/user/common").string();
    CHECK(nand->rename(save + "/db", save + "/moved"));
    CHECK(nand->rename(save, save + "-2"));
    CHECK(nand->make_dirs((root / "mlc/usr-tmp").string()) && nand->remove((root / "mlc/usr-tmp").string()));
    CHECK(nand->rename((root / "slc/config").string(), (root / "slc/config2").string()));

    // Where the file system ignores case, the merged content and the add-on links have other names.
    for (const char *name : {"ram/content-merge/1", "ram/CONTENT-MERGE/1", "ram/Aoc-Link"})
        CHECK(nand->read_only((root / name).string()) && nand->read_only((root / name / "a").string()));

    fs::path vol = base / "ancestors-vol";
    auto fallback = Nand::vol(vol.string());
    for (const char *directory :
         {"storage_mlc01", "storage_mlc01/sys", "storage_mlc01/USR", "storage_slc01", "system", "system_slc"}) {
        const std::string host = (vol / directory).string();
        fs::create_directories(host);
        errno = 0;
        CHECK(!fallback->remove(host) && errno == EPERM);
        fs::create_directories(host);
    }
    CHECK(fallback->make_dirs((vol / "storage_mlc01/usr/save").string()));
    CHECK(fallback->remove((vol / "storage_mlc01/usr/save").string()));
}

// What a host path, the tree's directory with the text appended, is to guests.
struct Protection {
    const char *path;
    bool read_only; // may not be written
    bool held;      // may not be renamed or removed
    int isfs;
};

static void check_protection(Nand &nand, const std::string &tree, std::initializer_list<Protection> table) {
    for (const Protection &row : table) {
        const std::string host = tree + row.path;
        const bool read_only = nand.read_only(host);
        const int isfs = nand.isfs_volume(host);
        // None of these changes anything that a row leaves free to change: renaming a path to itself does
        // nothing, and nothing has the other name to move here.
        errno = 0;
        const bool stays = !nand.rename(host, host) && errno == EPERM;
        errno = 0;
        const bool unreplaced = !nand.rename(tree + "-missing", host) && errno == EPERM;
        errno = 0;
        const bool kept = !nand.remove(host) && errno == EPERM;
        if (read_only != row.read_only || stays != row.held || unreplaced != row.held || kept != row.held ||
            isfs != row.isfs) {
            fprintf(stderr, "%s: read_only %d, held %d%d%d, isfs %d\n", host.c_str(), read_only, stays, unreplaced,
                    kept, isfs);
            g_failures++;
        }
    }
}

static void test_protected_paths(const fs::path &base) {
    const fs::path root = make_tree(base / "protected");
    std::string error;
    auto nand = Nand::open(root.string(), error);
    CHECK(nand);
    if (!nand) return;
    check_protection(*nand, root.string(),
                     {{"", false, true, 0},
                      {"/", false, true, 0},
                      {"/.", false, true, 0},
                      {"/mlc", false, true, 0},
                      {"//./MLC/", false, true, 0},
                      {"/mlc/sys", false, true, 0},
                      {"/mlc/./USR", false, true, 0},
                      {"/mlc/sys/title", true, false, 0},
                      {"/mlc/usr/Title/00050000", true, false, 0},
                      {"//mlc/./sys//title/", true, false, 0},
                      {"/mlc/config", false, false, 0},
                      {"/mlc/title", false, false, 0},
                      {"/mlc/sys/config", false, false, 0},
                      {"/mlc/sys/titl", false, false, 0},
                      {"/mlc/sys/titles", false, false, 0},
                      {"/mlc/system/title", false, false, 0},
                      {"/mlc/usr/save/title", false, false, 0},
                      {"/mlcx", false, false, 0},
                      {"/mlcx/sys/title", false, false, 0},
                      {"/slc", false, true, 1},
                      {"/Slc/", false, true, 1},
                      {"/slc/title", true, false, 1},
                      {"/slc/.//TITLE/00050010", true, false, 1},
                      {"/slc/config", false, false, 1},
                      {"/slc/titles", false, false, 1},
                      {"/slc/sys/title", false, false, 1},
                      {"/slc2/title", false, false, 0},
                      {"/slccmpt", false, false, 2},
                      {"/SLCCMPT/title", false, false, 2},
                      {"/ram", false, true, 0},
                      {"/RAM", false, true, 0},
                      {"/ram/title", false, false, 0},
                      {"/ram/content-merge", true, false, 0},
                      {"/ram/Content-Merge/1", true, false, 0},
                      {"/ram/content-merge2", false, false, 0},
                      {"/ram/aoc-link/10145000", true, false, 0},
                      {"/ram/aoc-linked", false, false, 0},
                      // Names that only the fallback layout has.
                      {"/content", false, false, 0},
                      {"/storage_mlc01/sys/title", false, false, 0},
                      {"/storage_slc01/title", false, false, 0},
                      {"/system/title", false, false, 0},
                      // Beside the tree.
                      {"2/mlc/sys/title", false, false, 0},
                      {"mlc/sys/title", false, false, 0}});
    // A name in another letter case is another directory.
    check_protection(*nand, (base / "PROTECTED").string(),
                     {{"/mlc", false, false, 0}, {"/slc/title", false, false, 0}});

    // A mod's directory, in the tree or beside it, is matched by its exact name.
    nand->set_content_overlays(1, {root.string() + "/mod/m/content", root.string() + "-mods/m"});
    check_protection(*nand, root.string(),
                     {{"/mod", false, true, 0},
                      {"/mod/m", false, true, 0},
                      {"/mod/m/content", true, false, 0},
                      {"/mod/m/content/a", true, false, 0},
                      {"/mod/m/content2", false, false, 0},
                      {"/mod/m/cont", false, false, 0},
                      {"/mod/m/CONTENT", false, false, 0},
                      {"/mo", false, false, 0},
                      {"-mods", false, true, 0},
                      {"-mods/m/a", true, false, 0},
                      {"-mods/m2", false, false, 0}});
    nand->clear_content_overlays(1);

    // The same names as a guest spells them.
    const NandView game{0x0005000010145000ull};
    for (const char *path : {"/vol/STORAGE_MLC01//./sys/./Title", "/vol//storage_mlc01/usr/title/",
                             "/vol/storage_slc01/./TITLE//x", "/VOL/Content/./data.bin"})
        CHECK(nand->resolve(game, path, NandIntent::Write).status == NandStatus::PermissionDenied);
    for (const char *path : {"/vol/storage_mlc01/usr/save/../title", "/vol/storage_mlc01/../storage_mlc01/sys/title"})
        CHECK(nand->resolve(game, path, NandIntent::Write).status == NandStatus::InvalidPath);
    // More names than a path holds without allocating, in order.
    std::string deep;
    for (int i = 0; i < 40; i++) deep += "/" + std::to_string(i);
    const NandPath found = nand->resolve(game, "/vol/storage_mlc01" + deep, NandIntent::Write);
    CHECK(found.status == NandStatus::Ok && found.host == root.string() + "/mlc" + deep);

    const std::string vol = (base / "protected-vol").string();
    auto fallback = Nand::vol(vol);
    check_protection(*fallback, vol,
                     {{"", false, true, 0},
                      {"/content", true, false, 0},
                      {"//./Content/a", true, false, 0},
                      {"/contents", false, false, 0},
                      {"/storage_mlc01", false, true, 0},
                      {"/STORAGE_MLC01/sys", false, true, 0},
                      {"/storage_mlc01/usr/", false, true, 0},
                      {"/storage_mlc01/sys/title", true, false, 0},
                      {"/storage_mlc01//usr/./TITLE/x", true, false, 0},
                      {"/storage_mlc01/sys/titles", false, false, 0},
                      {"/storage_mlc01/save/title", false, false, 0},
                      {"/storage_mlc012/sys/title", false, false, 0},
                      {"/storage_slc01", false, true, 1},
                      {"/storage_slc01/title", true, false, 1},
                      {"/system", false, true, 1},
                      {"/system/title/00050010", true, false, 1},
                      {"/system_slc", false, true, 1},
                      {"/SYSTEM_SLC/Title", true, false, 1},
                      {"/system_slc/config", false, false, 1},
                      {"/systemx/title", false, false, 0},
                      {"/system_ram", false, false, 0},
                      {"/compat_slc", false, false, 2},
                      {"/compat_slc/title", false, false, 2},
                      // Names that only the tree has.
                      {"/mlc/sys/title", false, false, 0},
                      {"/slc/title", false, false, 0},
                      {"/slccmpt", false, false, 0},
                      {"/ram", false, false, 0},
                      // Beside the directory.
                      {"2/content", false, false, 0},
                      {"content", false, false, 0}});
    // A directory given with a slash is the same one.
    check_protection(*Nand::vol(vol + "/"), vol + "/",
                     {{"/content", true, false, 0}, {"/storage_slc01/title", true, false, 1}});
    CHECK(Nand::vol("")->isfs_volume("/storage_slc01/title") == 0);
}

// Names that Windows would read as a way out of their directory are refused there. Elsewhere they
// are ordinary names.
static void test_windows_names(const fs::path &base) {
    for (const char *name : {"a", "Common.arc", ".hidden", "a b", " a", "a..b", "~1"}) CHECK(nand_windows_name(name));
    for (const char *name : {"a\\..\\..", "..\\x", "\\", "c:", "a:stream", "x.", "x ", "...", ".. ", ". ."})
        CHECK(!nand_windows_name(name));

    fs::path root = make_tree(base / "names");
    std::string error;
    auto nand = Nand::open(root.string(), error);
    CHECK(nand);
    if (!nand) return;
    for (const char *name : {"a\\b", "c:", "x.", "x ", "..."}) {
        NandPath found = nand->resolve({}, std::string("/vol/storage_mlc01/") + name, NandIntent::Write);
        CHECK(found.status == NandStatus::Ok && found.host == (root / "mlc" / name).string());
    }
}

static void set_modified(const fs::path &path, int seconds_from_now) {
    time_t when = time(nullptr) + seconds_from_now;
    struct timespec times[2] = {{when, 0}, {when, 0}};
    utimensat(AT_FDCWD, path.c_str(), times, 0);
}

static void test_case_cache(const fs::path &base) {
    fs::path root = make_tree(base / "cache");
    std::string error;
    auto nand = Nand::open(root.string(), error);
    NandView view{0x0005001000000000ull | 0x1004a100, "/vol/content"};
    fs::path dir = root / "mlc/usr/save/00050010/1004a100/user/common";
    std::string guest = "/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/";

    CHECK(read(*nand, view, (guest + "NEW.dat").c_str()).host == (dir / "NEW.dat").string());
    // Created through the NAND: seen at once, even under another case. The directory's time is put
    // back, as if the change fell into the same clock tick.
    struct stat before;
    stat(dir.c_str(), &before);
    FILE *file = nand->open_file((dir / "New.dat").string(), "wb");
    CHECK(file);
    fclose(file);
    struct timespec same[2] = {before.st_atim, before.st_mtim};
    utimensat(AT_FDCWD, dir.c_str(), same, 0);
    CHECK(read(*nand, view, (guest + "NEW.DAT").c_str()).host == (dir / "New.dat").string());
    CHECK(read(*nand, view, (guest + "sub").c_str()).host == (dir / "sub").string());
    CHECK(nand->make_dirs((dir / "Sub/Deeper").string()));
    utimensat(AT_FDCWD, dir.c_str(), same, 0);
    CHECK(read(*nand, view, (guest + "sub/deeper").c_str()).host == (dir / "Sub/Deeper").string());

    // Changed behind its back: seen once the directory's modification time changes.
    CHECK(read(*nand, view, (guest + "OTHER.dat").c_str()).host == (dir / "OTHER.dat").string());
    touch(dir / "Other.dat");
    set_modified(dir, 100);
    CHECK(read(*nand, view, (guest + "OTHER.dat").c_str()).host == (dir / "Other.dat").string());
    fs::remove(dir / "Other.dat");
    set_modified(dir, 200);
    CHECK(read(*nand, view, (guest + "other.dat").c_str()).host == (dir / "other.dat").string());
}

static void test_vol_fallback(const fs::path &base) {
    fs::path vol = base / "vol";
    touch(vol / "content/Layout/Common.arc");
    touch(vol / "shared_fonts/CafeStd.ttf");
    touch(vol / "storage_mlc01/sys/title/0005001b/10042400/content/CafeStd.ttf");
    touch(vol / "storage_mlc01/usr/save/00050010/1004a100/user/common/db/FFL_ODB.dat");
    auto nand = Nand::vol(vol.string());
    NandView view{0x0005001000000000ull | 0x1004a100, "/vol/content"};

    const char *paths[] = {
        "/vol/content/layout/common.arc",
        "/vol/CONTENT/LAYOUT/COMMON.ARC",
        "/vol/content/layout/missing.arc",
        "/vol/content/missing/deeper/file",
        "/vol/content/",
        "/vol/content//layout///common.arc",
        "/vol/shared_fonts/cafestd.ttf",
        "/vol/storage_mlc01/SYS/title/0005001B/10042400/CONTENT/cafestd.ttf",
        "/vol/storage_mlc01/usr/save/00050010/1004A100/user/COMMON/db/ffl_odb.dat",
        "/vol/storage_mlc01/usr/save/00050010/1004A100/user/common/db/new.dat",
        "layout/common.arc",
        "Layout/Missing",
    };
    for (const char *path : paths) {
        NandPath now = read(*nand, view, path);
        CHECK(now.status == NandStatus::Ok);
        if (now.host != old_host_path(vol.string(), path)) {
            fprintf(stderr, "differs: %s: %s (was %s)\n", path, now.host.c_str(),
                    old_host_path(vol.string(), path).c_str());
            g_failures++;
        }
    }
    CHECK(read(*nand, view, "/vol/save/common/db/ffl_odb.dat").host ==
          (vol / "storage_mlc01/usr/save/00050010/1004a100/user/common/db/FFL_ODB.dat").string());

    // The same write policy as the tree.
    CHECK(nand->resolve(view, "/vol/content/layout/common.arc", NandIntent::Write).status ==
          NandStatus::PermissionDenied);
    CHECK(nand->resolve(view, "/vol/storage_mlc01/sys/title/0005001b/10042400/content/CafeStd.ttf", NandIntent::Write)
              .status == NandStatus::PermissionDenied);
    CHECK(
        nand->resolve(view, "/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/a", NandIntent::Write).status ==
        NandStatus::Ok);
    CHECK(
        nand->resolve(view, "/vol/storage_slc01/title/00050010/1000400a/code/coreinit.rpl", NandIntent::Write).status ==
        NandStatus::PermissionDenied);
    CHECK(nand->resolve(view, "/vol/storage_slc01/config/x.xml", NandIntent::Write).status == NandStatus::Ok);
    CHECK(nand->resolve(view, "/vol/content/../x", NandIntent::Read).status == NandStatus::InvalidPath);
}

static void test_rename(const fs::path &base) {
    fs::path dir = base / "rename";
    fs::create_directories(dir);
    std::string error;
    auto nand = Nand::vol(dir.string());
    std::string target = (dir / "target.xml").string();

    CHECK(!nand->rename((dir / "missing").string(), target));
    touch(target, std::string(4096, 'o'));
    CHECK(!nand->rename((dir / "missing").string(), target));
    CHECK(slurp(target) == std::string(4096, 'o'));

    // A reader never finds the target missing or half written while it is replaced again and again.
    std::atomic<bool> done{false};
    std::atomic<int> torn{0}, absent{0};
    std::thread reader([&] {
        while (!done) {
            std::string text = slurp(target);
            if (text.empty()) absent++;
            else if (text.find_first_not_of(text[0]) != std::string::npos || text.size() != 4096) torn++;
        }
    });
    for (int round = 0; round < 2000; round++) {
        std::string next = (dir / "target.tmp").string();
        touch(next, std::string(4096, 'a' + round % 26));
        CHECK(nand->rename(next, target));
    }
    done = true;
    reader.join();
    CHECK(absent == 0);
    CHECK(torn == 0);

    // The directory listing follows a rename that changes the case of a name.
    NandView view{0, "/vol"};
    CHECK(read(*nand, view, "/vol/TARGET.xml").host == target);
    CHECK(nand->rename(target, (dir / "Moved.xml").string()));
    CHECK(read(*nand, view, "/vol/MOVED.xml").host == (dir / "Moved.xml").string());
    CHECK(!fs::exists(target));
}

static void test_client_state(const fs::path &base) {
    fs::path dir = base / "client";
    fs::create_directories(dir);
    auto nand = Nand::vol(dir.string());
    std::string kept = (dir / "kept.bin").string(), synced = (dir / "synced.bin").string(),
                fsa = (dir / "fsa.bin").string();
    {
        FsClientState client;
        client.files[1] = {nand->open_file(kept, "wb"), true};
        client.files[2] = {nand->open_file(synced, "wb"), true};
        client.fsa_files[3] = {nand->open_file(fsa, "wb"), true};
        client.directories[4] = opendir(dir.c_str());
        fwrite("kept", 1, 4, client.files[1].file);
        fwrite("synced", 1, 6, client.files[2].file);
        fwrite("fsa", 1, 3, client.fsa_files[3].file);
        fwrite("+more", 1, 5, client.files[1].file);
    }
    // Destroying the state closes what the process left open, writing it out.
    CHECK(slurp(kept) == "kept+more");
    CHECK(slurp(synced) == "synced");
    CHECK(slurp(fsa) == "fsa");

    FsClientState client;
    client.files[1] = {nand->open_file(kept, "rb"), false};
    client.close_all();
    CHECK(client.files.empty());
    NandFile closed;
    CHECK(closed.close() == 0);
    CHECK(closed.sync() == 0);
}

// A write reaches the host file before it returns, so a stat or another reader sees it.
static void test_unbuffered_writes(const fs::path &base) {
    fs::path dir = base / "unbuffered";
    fs::create_directories(dir);
    auto nand = Nand::vol(dir.string());
    std::string path = (dir / "save.dat").string();
    for (const char *mode : {"wb", "ab", "w+b"}) {
        FILE *file = nand->open_file(path, mode);
        CHECK(file);
        if (!file) continue;
        CHECK(fwrite(std::string(100, 's').data(), 1, 100, file) == 100);
        struct stat info;
        CHECK(fstat(fileno(file), &info) == 0 && info.st_size == (strcmp(mode, "ab") ? 100 : 200));
        CHECK(slurp(path).size() == (size_t)info.st_size);
        fclose(file);
    }
}

// The host's fopen takes more than the console's modes, such as ",ccs=" which loads a converter.
static void test_modes(const fs::path &base) {
    fs::path dir = base / "modes";
    fs::create_directories(dir);
    auto nand = Nand::vol(dir.string());
    const std::string path = (dir / "file").string();
    for (const char *mode :
         {"r", "rb", "r+", "rb+", "r+b", "w", "wb", "w+", "wb+", "w+b", "a", "ab", "a+", "ab+", "a+b"}) {
        touch(path, "old");
        FILE *file = nand->open_file(path, mode);
        CHECK(file);
        if (!file) continue;
        CHECK((fwide(file, 0) <= 0));
        const bool writes = fputc('n', file) != EOF && fflush(file) == 0;
        CHECK(writes == nand_writes(mode));
        fclose(file);
    }
    for (const char *mode :
         {"", "b", "+", "x", "rt", "rm", "rc", "re", "wx", "r++", "rbb", "r ", "r,ccs=UTF-16", "w+,ccs=UTF-8"}) {
        touch(path, "old");
        errno = 0;
        FILE *file = nand->open_file(path, mode);
        CHECK(!file && errno == EINVAL);
        if (file) fclose(file);
        CHECK(slurp(path) == "old");
    }
}

static void test_default_root() {
    setenv("XDG_DATA_HOME", "/data", 1);
    setenv("HOME", "/home/user", 1);
    CHECK(nand_default_root() == "/data/rpxrecomp/nand");
    setenv("XDG_DATA_HOME", "", 1);
    CHECK(nand_default_root() == "/home/user/.local/share/rpxrecomp/nand");
    setenv("XDG_DATA_HOME", "relative", 1);
    CHECK(nand_default_root() == "/home/user/.local/share/rpxrecomp/nand");
    unsetenv("XDG_DATA_HOME");
    setenv("HOME", "", 1);
    CHECK(nand_default_root().empty());
}

int main() {
    const char *temp = getenv("TMPDIR");
    std::string pattern = std::string(temp ? temp : "/tmp") + "/nand-test-XXXXXX";
    if (!mkdtemp(pattern.data())) {
        perror("mkdtemp");
        return 2;
    }
    fs::path base = pattern;
    test_open(base);
    test_mii_database(base);
    test_device_id(base);
    test_update_content(base);
    test_content_overlays(base);
    test_add_on_mount(base);
    test_bound_volume(base);
    test_mounts(base);
    test_dot_dot(base);
    test_windows_names(base);
    test_read_only(base);
    test_protected_ancestors(base);
    test_protected_paths(base);
    test_case_cache(base);
    test_vol_fallback(base);
    test_rename(base);
    test_client_state(base);
    test_unbuffered_writes(base);
    test_modes(base);
    test_default_root();
    fs::remove_all(base);
    if (g_failures) {
        fprintf(stderr, "%d checks failed\n", g_failures);
        return 1;
    }
    puts("nand_test: all checks passed");
    return 0;
}
