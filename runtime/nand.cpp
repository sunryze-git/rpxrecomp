#include "nand.h"
#include "inline_vector.h"
#include "platform.h"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

bool same_name(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        unsigned char ca = (unsigned char)a[i], cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return false;
    }
    return true;
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (char &letter : out)
        if (letter >= 'A' && letter <= 'Z') letter += 'a' - 'A';
    return out;
}

bool is_hex8(std::string_view text) {
    if (text.size() != 8) return false;
    for (char digit : text)
        if (!isxdigit((unsigned char)digit)) return false;
    return true;
}

// "common" or a persistent id.
bool is_save_user(std::string_view name) { return same_name(name, "common") || is_hex8(name); }

// Normalizes "/vol/aoc0005000c<low>" (with optional trailing slash) to lowercase "aoc0005000c<low>".
std::string parse_add_on_mount(std::string_view volume) {
    while (!volume.empty() && volume.back() == '/') volume.remove_suffix(1);
    if (volume.size() != 24 || !same_name(volume.substr(0, 16), "/vol/aoc0005000c")) return {};
    if (!is_hex8(volume.substr(16))) return {};
    return lower(volume.substr(5));
}

using PartList = InlineVector<std::string_view, 24>;

// Whether a part names something in the directory it is appended to on this host.
bool stays_inside(std::string_view part) {
#ifdef _WIN32
    if (part != "." && !nand_windows_name(part)) return false;
#endif
    return part != "..";
}

// Appends the names of a path's parts as string_views; false for a path that could leave a directory.
bool split_path_views(std::string_view path, PartList &parts) {
    for (size_t start = 0; start <= path.size();) {
        size_t end = path.find('/', start);
        if (end == std::string_view::npos) end = path.size();
        std::string_view part = path.substr(start, end - start);
        if (!stays_inside(part)) return false;
        if (!part.empty() && part != ".") parts.push_back(part);
        start = end + 1;
    }
    return true;
}

// The names of a path's parts; false as above.
bool split_path(const std::string &path, std::vector<std::string> &parts) {
    PartList views;
    if (!split_path_views(path, views)) return false;
    parts.assign(views.begin(), views.end());
    return true;
}

// Whether a host path is the directory or lies below it, ignoring case: where the file system does,
// a path keeps the guest's case.
bool in_tree(const std::string &host, const std::string &directory) {
    return strncasecmp(host.c_str(), directory.c_str(), directory.size()) == 0 &&
           (host.size() == directory.size() || host[directory.size()] == '/');
}

// The same by exact bytes.
bool in_tree_exact(const std::string &host, const std::string &directory) {
    return host.starts_with(directory) && (host.size() == directory.size() || host[directory.size()] == '/');
}

bool is_directory(const std::string &path) {
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

std::string parent(const std::string &path) { return path.substr(0, path.find_last_of('/')); }

// Writes the entries of a path's directory to storage.
void sync_parent(const std::string &path) { platform::sync_directory(parent(path)); }

// Matches /vol/storage_mlc01/usr/title/0005000c/<low>/link[/...].
bool match_add_on_link(const PartList &parts, std::string &low, size_t &first) {
    if (parts.size() < 7) return false;
    if (!same_name(parts[0], "vol") || !same_name(parts[1], "storage_mlc01") || !same_name(parts[2], "usr") ||
        !same_name(parts[3], "title") || !same_name(parts[4], "0005000c") || !is_hex8(parts[5]) ||
        !same_name(parts[6], "link"))
        return false;
    low = lower(parts[5]);
    first = 7;
    return true;
}

// The directories the console creates on its RAM volume when it starts.
constexpr const char *kRamDirectories[] = {"cache",      "es",       "config",     "proc",
                                           "proc/cache", "proc/fpd", "proc/prefs", "proc/usb"};

// Where titles create the Mii database, as MII_DATABASE in src/nand.rs. Titles that use Miis stop without it.
constexpr const char *kMiiDirectories[] = {"mlc", "usr", "save", "00050010", "1004a100", "user", "common", "db"};

// An empty Mii database, as a library in the titles writes it: a mark, filled entries, zeros and a CRC-16. The
// console has one before any title runs, and Minecraft: Wii U Edition crashes on the start that creates it.
struct MiiFile {
    const char *name, *mark;
    size_t size, filled;
    uint16_t checksum;
};
constexpr MiiFile kMiiFiles[] = {{"FFL_HDB.dat", "FFHA", 0xAC00, 2004, 0xA77A},
                                 {"FFL_ODB.dat", "FFOC", 0x43840, 0, 0x856D},
                                 {"FFL_ODB_OLD.dat", "FFOC", 0x43840, 0, 0x856D}};

// The mode for the host's fopen: a console mode is r, w or a with '+' and 'b'. Anything else is
// refused, as glibc takes more, such as ",ccs=" which loads a character set converter.
bool host_mode(const char *mode, char (&out)[4]) {
    if (mode[0] != 'r' && mode[0] != 'w' && mode[0] != 'a') return false;
    bool update = false, binary = false;
    for (const char *letter = mode + 1; *letter; letter++) {
        if (*letter == '+' && !update) update = true;
        else if (*letter == 'b' && !binary) binary = true;
        else return false;
    }
    size_t length = 0;
    out[length++] = mode[0];
    if (update) out[length++] = '+';
    if (binary) out[length++] = 'b';
    out[length] = '\0';
    return true;
}

} // namespace

bool nand_windows_name(std::string_view part) {
    return part.find_first_of("\\:") == std::string_view::npos &&
           (part.empty() || (part.back() != '.' && part.back() != ' '));
}

bool nand_writes(const char *mode) { return strpbrk(mode, "wa+") != nullptr; }

std::string nand_change_dir(const std::string &cwd, const std::string &path) {
    std::string result = path[0] == '/' ? path : cwd + "/" + path;
    while (result.size() > 1 && result.back() == '/') result.pop_back();
    // A relative path can always make it longer. The console's paths stay below this.
    constexpr size_t kMaxPath = 0x280;
    return result.size() < kMaxPath ? result : cwd;
}

std::string nand_default_root() {
    std::string data = platform::user_directory(platform::UserDirectory::Data);
    return data.empty() ? data : data + "/rpxrecomp/nand";
}

std::unique_ptr<Nand> Nand::open(const std::string &root, std::string &error) {
    if (!is_directory(root + "/mlc")) {
        error = "not a NAND tree (no mlc directory)";
        return nullptr;
    }
    if (FILE *manifest = fopen((root + "/nand.json").c_str(), "r")) {
        char head[256] = {};
        size_t n = fread(head, 1, sizeof head - 1, manifest);
        fclose(manifest);
        head[n] = '\0';
        if (const char *p = strstr(head, "\"layout\"")) {
            p += 8;
            while (*p == ' ' || *p == '\t' || *p == ':' || *p == '\n' || *p == '\r') p++;
            unsigned long layout = strtoul(p, nullptr, 10);
            if (layout > 0 && layout < 2) {
                error =
                    "layout " + std::to_string(layout) + " is out of date; run `rpxrecomp nand upgrade " + root + "`";
                return nullptr;
            }
        }
    }
    std::unique_ptr<Nand> nand(new Nand);
    nand->root_ = root;
    if (!nand->acquire_storage(error)) return nullptr;
    // The folder itself stays, since a locked process may only change what is in it.
    std::error_code failed;
    const auto ram = std::filesystem::symlink_status(root + "/ram", failed);
    if (std::filesystem::exists(ram)) {
        if (!std::filesystem::is_directory(ram)) {
            error = "ram is not a folder";
            return nullptr;
        }
        std::vector<std::filesystem::path> stale;
        for (std::filesystem::directory_iterator entry(root + "/ram", failed), end; !failed && entry != end;
             entry.increment(failed))
            stale.push_back(entry->path());
        for (const auto &path : stale)
            if (!failed) std::filesystem::remove_all(path, failed);
        if (failed) {
            error = "cannot empty ram: " + failed.message();
            return nullptr;
        }
    }
    for (const char *directory : kRamDirectories) {
        if (!nand->make_dirs(root + "/ram/" + directory)) {
            error = std::string("cannot create ram/") + directory;
            return nullptr;
        }
    }
    nand->make_mii_database(error);
    return nand;
}

// Only adds: what is there stays, also under names in another letter case, which guests find too.
void Nand::make_mii_database(std::string &error) {
    std::string path = root_;
    for (const char *name : kMiiDirectories) {
        path += "/" + find_name(path, name);
        if (is_directory(path)) continue;
        if (mkdir(path.c_str(), 0755) != 0) {
            const int reason = errno;
            error = "cannot create " + path + ", which games that use Miis need: " +
                    (reason == EEXIST ? "something else has its name" : strerror(reason));
            return;
        }
        changed(path);
        sync_parent(path);
    }
    // Part of a database is the titles' to mend, and a folder that cannot be listed may hold one.
    std::error_code failed;
    for (std::filesystem::directory_iterator entry(path, failed), end; !failed && entry != end;
         entry.increment(failed)) {
        const std::u8string name = entry->path().filename().u8string();
        for (const MiiFile &file : kMiiFiles)
            if (lower({reinterpret_cast<const char *>(name.data()), name.size()}) == lower(file.name)) return;
    }
    if (failed) {
        error = "cannot list " + path + ", which games that use Miis need: " + failed.message();
        return;
    }
    for (const MiiFile &file : kMiiFiles) {
        std::string data(file.size, '\0');
        data.replace(0, 4, file.mark);
        data.replace(4, file.filled, file.filled, '\xFF');
        data[file.size - 2] = char(file.checksum >> 8);
        data[file.size - 1] = char(file.checksum & 0xFF);
        const std::string target = path + "/" + file.name;
        FILE *out = fopen(target.c_str(), "wbx");
        bool written = out && fwrite(data.data(), 1, data.size(), out) == data.size() && fflush(out) == 0;
        const int reason = errno;
        if (out && fclose(out) != 0) written = false;
        if (!written) {
            error = "cannot create " + target + ", which games that use Miis need: " + strerror(reason);
            if (out) remove(target.c_str());
            return;
        }
        changed(target);
        sync_parent(target);
    }
}

std::unique_ptr<Nand> Nand::vol(const std::string &dir) {
    std::unique_ptr<Nand> nand(new Nand);
    nand->vol_ = dir;
    return nand;
}

Nand::~Nand() { release_storage(); }

void Nand::release_storage() {
    if (lock_fd_ < 0) return;
    if (!merged_.empty()) {
        // The next session can install a different update. Discard our
        // generated links while we still own the storage.
        std::error_code error;
        std::filesystem::remove_all(merge_root(), error);
        merged_.clear();
    }
    close(lock_fd_);
    lock_fd_ = -1;
}

bool Nand::acquire_storage(std::string &error) {
    if (lock_fd_ >= 0 || root_.empty()) return true;
    lock_fd_ = ::open((root_ + "/.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock_fd_ < 0) {
        error = std::string("cannot create .lock: ") + strerror(errno);
        return false;
    }
    if (const auto failed = platform::lock_file(lock_fd_)) {
        error = failed == std::errc::operation_would_block ? "in use by another process"
                                                           : "cannot lock .lock: " + failed.message();
        release_storage();
        return false;
    }
    // Games, updates and saves may have changed in the library.
    cache_.clear();
    content_directories_.clear();
    update_directories_.clear();
    save_directories_.clear();
    return true;
}

// IOSU's system volumes and the binds MCP makes of them: /vol/system_slc and /vol/system_ram, and
// /vol/system, which is the SLC on a console without SLC emulation (0x05015e40), and the vWii's
// SLC, /vol/compat_slc (0x0500ff8a). Their proc directories are /vol/sys/proc, proc_slc and
// proc_ram (0x05015dd0). Moves first past the mount's own components.
std::string Nand::system_directory(const std::string_view *parts, size_t count, size_t &first) const {
    std::string_view mount = parts[1];
    if (same_name(mount, "system") || same_name(mount, "system_slc")) return root_ + "/slc";
    if (same_name(mount, "system_ram")) return root_ + "/ram";
    if (same_name(mount, "compat_slc")) return root_ + "/slccmpt";
    if (!same_name(mount, "sys") || count < 3) return {};
    first = 3;
    if (same_name(parts[2], "proc") || same_name(parts[2], "proc_slc")) return root_ + "/slc/proc";
    if (same_name(parts[2], "proc_ram")) return root_ + "/ram/proc";
    return {};
}

// An application ticket shard can contain several V1 records. The device ID is at
// +0x1D8 and the extension size at +0x2A8 (MCP 0x0504AF80). ES still verifies each ticket.
uint32_t Nand::ticket_device_id() const {
    if (root_.empty()) return 0;
    namespace fs = std::filesystem;
    uint32_t id = 0;
    std::error_code error;
    fs::recursive_directory_iterator it(slc_directory() + "/rights/ticket/apps", error), end;
    for (; !error && it != end; it.increment(error)) {
        if (it.depth() == 1) it.disable_recursion_pending();
        if (!same_name(it->path().extension().string(), ".tik")) continue;
        auto status = it->symlink_status(error);
        if (error) return 0;
        if (!fs::is_regular_file(status)) continue;
        std::ifstream file(it->path(), std::ios::binary | std::ios::ate);
        std::streamoff left = file.tellg();
        if (left < 0) return 0;
        file.seekg(0);
        unsigned char header[0x2B8];
        auto word = [&](size_t i) {
            return uint32_t(header[i]) << 24 | header[i + 1] << 16 | header[i + 2] << 8 | header[i + 3];
        };
        while (left >= std::streamoff(sizeof header)) {
            if (!file.read(reinterpret_cast<char *>(header), sizeof header)) return 0;
            if (word(0) != 0x10004 || header[0x1BC] != 1) break;
            uint32_t extension = word(0x2A8);
            if (extension < 0x14 || extension > left - 0x2A4) break;
            uint32_t device = word(0x1D8);
            if ((device & 0xE0000000) == 0x40000000) {
                if (id && id != device) return 0;
                id = device;
            }
            file.seekg(extension - 0x14, std::ios::cur);
            left -= 0x2A4 + std::streamoff(extension);
        }
    }
    return error ? 0 : id;
}

void Nand::set_save_directory(uint64_t title_id, const std::string &guest) {
    std::vector<std::string> parts;
    if (!split_path(guest, parts) || parts.size() < 2 || !same_name(parts[0], "vol")) return;
    std::lock_guard lock(save_lock_);
    save_directories_[title_id] = std::move(parts);
}

std::vector<std::string> Nand::save_directory(uint64_t title_id) {
    {
        std::lock_guard lock(save_lock_);
        auto found = save_directories_.find(title_id);
        if (found != save_directories_.end()) return found->second;
    }
    char high[16], low[16];
    snprintf(high, sizeof high, "%08x", (uint32_t)(title_id >> 32));
    snprintf(low, sizeof low, "%08x", (uint32_t)title_id);
    return {"vol", "storage_mlc01", "usr", "save", high, low, "user"};
}

std::string Nand::content_directory(uint64_t title_id) const {
    {
        std::lock_guard lock(content_lock_);
        if (auto found = content_directories_.find(title_id); found != content_directories_.end()) return found->second;
    }
    char leaf[64];
    snprintf(leaf, sizeof leaf, "%08x/%08x/content", (uint32_t)(title_id >> 32), (uint32_t)title_id);
    std::string found;
    for (const char *kind : {"sys", "usr"}) {
        std::string directory = root_ + "/mlc/" + kind + "/title/" + leaf;
        if (is_directory(directory)) {
            found = std::move(directory);
            break;
        }
    }
    if (!found.empty()) {
        std::lock_guard lock(content_lock_);
        content_directories_.emplace(title_id, found);
    }
    return found;
}

// /vol/aoc<title ID> is the add-on directory MCP mounted for AOC_OpenTitle (normally the title's
// ephemeral link directory with only entitled packs), or its content directory if never mounted.
std::string Nand::add_on_directory(std::string_view mount) const {
    if (mount.size() != 19 || !same_name(mount.substr(0, 11), "aoc0005000c")) return {};
    if (!is_hex8(mount.substr(11))) return {};
    std::string key = lower(mount);
    {
        std::lock_guard lock(content_lock_);
        if (auto found = add_on_mounts_.find(key); found != add_on_mounts_.end())
            return !found->second.empty() && is_directory(found->second) ? found->second : std::string();
    }
    std::string directory = root_ + "/mlc/usr/title/0005000c/" + key.substr(11) + "/content";
    return is_directory(directory) ? directory : std::string();
}

void Nand::set_add_on_mount(const std::string &volume, const std::string &source) {
    if (root_.empty()) return;
    std::string key = parse_add_on_mount(volume);
    if (key.empty()) return;
    NandPath target = resolve({0, "/", true}, source, NandIntent::Read);
    if (target.status != NandStatus::Ok) return;
    if (in_aoc_link_root(target.host)) make_dirs(target.host);
    std::lock_guard lock(content_lock_);
    add_on_mounts_[std::move(key)] = std::move(target.host);
}

void Nand::unmount_add_on(const std::string &volume) {
    if (root_.empty()) return;
    std::string key = parse_add_on_mount(volume);
    if (key.empty()) return;
    std::lock_guard lock(content_lock_);
    add_on_mounts_[std::move(key)].clear();
}

NandStatus Nand::bind_volume(const NandView &view, const std::string &volume, const std::string &source) {
    unbind_volume(view.title_id, volume);
    if (NandPath own = resolve(view, volume, NandIntent::Read); own.status != NandStatus::NotFound) return own.status;
    std::vector<std::string> parts;
    if (root_.empty() || !split_path(volume, parts) || parts.size() != 2 || !same_name(parts[0], "vol") ||
        same_name(parts[1], "save"))
        return NandStatus::NotFound;
    NandPath target = resolve(view, source, NandIntent::Read);
    if (target.status != NandStatus::Ok) return target.status;
    if (!is_directory(target.host)) return NandStatus::NotFound;
    std::lock_guard lock(content_lock_);
    bound_volumes_[view.title_id][lower(parts[1])] = std::move(target.host);
    return NandStatus::Ok;
}

void Nand::unbind_volume(uint64_t title_id, const std::string &volume) {
    std::vector<std::string> parts;
    if (!split_path(volume, parts) || parts.size() != 2 || !same_name(parts[0], "vol")) return;
    std::lock_guard lock(content_lock_);
    if (auto found = bound_volumes_.find(title_id); found != bound_volumes_.end()) found->second.erase(lower(parts[1]));
}

void Nand::unbind_volumes(uint64_t title_id) {
    std::lock_guard lock(content_lock_);
    bound_volumes_.erase(title_id);
}

std::string Nand::bound_directory(uint64_t title_id, std::string_view mount) const {
    std::lock_guard lock(content_lock_);
    const auto title = bound_volumes_.find(title_id);
    if (title == bound_volumes_.end()) return {};
    const auto found = title->second.find(lower(mount));
    return found == title->second.end() ? std::string() : found->second;
}

void Nand::set_content_overlays(uint64_t title_id, std::vector<std::string> dirs) {
    std::lock_guard lock(content_lock_);
    content_overlays_[title_id] = std::move(dirs);
}

void Nand::clear_content_overlays(uint64_t title_id) {
    std::lock_guard lock(content_lock_);
    content_overlays_.erase(title_id);
}

NandStatus Nand::make_add_on_link(const std::string &guest) {
    if (root_.empty()) return NandStatus::NotFound;
    PartList parts;
    if (!split_path_views(guest, parts)) return NandStatus::InvalidPath;
    std::string low;
    size_t first = 0;
    if (!match_add_on_link(parts, low, first) || first >= parts.size()) return NandStatus::NotFound;

    std::string target = root_ + "/mlc/usr/title/0005000c/" + low + "/content";
    std::string link = aoc_link_root() + "/" + low;
    for (size_t i = first; i < parts.size(); i++) {
        std::string found = find_name(target, parts[i]);
        target.push_back('/');
        target.append(found);
        link.push_back('/');
        link.append(parts[i]);
    }
    struct stat info;
    if (stat(target.c_str(), &info) != 0) return NandStatus::NotFound;
    if (!make_dirs(parent(link))) return NandStatus::PermissionDenied;

    namespace stdfs = std::filesystem;
    std::error_code ignore;
    stdfs::remove(link, ignore);
    std::error_code error;
    stdfs::path abs = stdfs::absolute(target, error);
    if (!error) stdfs::create_symlink(abs, link, error);
    if (error) return NandStatus::PermissionDenied;
    changed(link);
    return NandStatus::Ok;
}

std::string Nand::update_content_directory(uint64_t title_id) const {
    if ((title_id >> 32) != 0x00050000) return {};
    std::lock_guard lock(content_lock_);
    auto [entry, created] = update_directories_.try_emplace(title_id);
    if (created) {
        char leaf[64];
        snprintf(leaf, sizeof leaf, "%08x/content", (uint32_t)title_id);
        std::string directory = root_ + "/mlc/usr/title/0005000e/" + leaf;
        if (is_directory(directory)) entry->second = std::move(directory);
    }
    return entry->second;
}

// Under the RAM volume, which Nand::open empties, so nothing outlives a run.
std::string Nand::merge_root() const { return root_ + "/ram/content-merge"; }

bool Nand::in_merge_root(const std::string &host) const { return !root_.empty() && in_tree(host, merge_root()); }

std::string Nand::aoc_link_root() const { return root_ + "/ram/aoc-link"; }

bool Nand::in_aoc_link_root(const std::string &host) const { return !root_.empty() && in_tree(host, aoc_link_root()); }

std::string Nand::merged_directory(const std::string &base, const std::string &update) {
    namespace stdfs = std::filesystem;
    std::lock_guard lock(merge_lock_);
    auto [entry, created] = merged_.try_emplace(base + '\n' + update);
    if (!created) return entry->second;
    std::error_code error;
    stdfs::path directory = stdfs::path(merge_root()) / std::to_string(merged_.size());
    stdfs::create_directories(directory, error);
    if (error) return entry->second = update;
    std::unordered_map<std::string, stdfs::path> names;
    for (const std::string *source : {&base, &update}) {
        stdfs::directory_iterator it(*source, error);
        if (error) return entry->second = update;
        for (const auto &item : it) {
            stdfs::path target = stdfs::absolute(item.path(), error);
            if (error) return entry->second = update;
            names[lower(item.path().filename().string())] = std::move(target);
        }
    }
    for (const auto &[name, target] : names) {
        stdfs::create_symlink(target, directory / target.filename(), error);
        if (error) return entry->second = update;
    }
    entry->second = directory.string();
    return entry->second;
}

NandPath Nand::resolve(const NandView &view, const std::string &guest, NandIntent intent) {
    // The host would end the path at a zero, which none of the checks below do.
    if (guest.find('\0') != std::string::npos) return {NandStatus::InvalidPath, {}};
    PartList parts;
    if (guest.empty() || guest[0] != '/') {
        if (!split_path_views(view.cwd, parts)) return {NandStatus::InvalidPath, {}};
    }
    if (!split_path_views(guest, parts)) return {NandStatus::InvalidPath, {}};
    if (parts.size() < 2 || !same_name(parts[0], "vol")) return {NandStatus::NotFound, {}};

    // /vol/save/<user> is the view's save directory on the MLC.
    std::vector<std::string> save_storage;
    if (same_name(parts[1], "save")) {
        if (parts.size() < 3 || !is_save_user(parts[2])) return {NandStatus::NotFound, {}};
        save_storage = save_directory(view.title_id);
        PartList mapped;
        for (const std::string &s : save_storage) mapped.push_back(s);
        for (size_t i = 2; i < parts.size(); i++) mapped.push_back(parts[i]);
        parts = std::move(mapped);
    }

    std::string_view mount = parts[1];
    if (same_name(mount, "content") && intent == NandIntent::Write) return {NandStatus::PermissionDenied, {}};

    std::string host;
    size_t first = 2;
    bool aoc_link = false;
    std::string aoc_low;
    if (root_.empty()) {
        host = vol_;
        first = 1;
    } else if (match_add_on_link(parts, aoc_low, first)) {
        host = aoc_link_root() + "/" + aoc_low;
        aoc_link = true;
    } else if (same_name(mount, "content")) {
        host = content_directory(view.title_id);
        if (host.empty()) host = update_content_directory(view.title_id);
    } else if (std::string add_on = add_on_directory(mount); !add_on.empty()) {
        host = std::move(add_on);
    } else if (same_name(mount, "storage_mlc01")) {
        host = root_ + "/mlc";
    } else if (same_name(mount, "storage_slc01")) {
        host = root_ + "/slc";
    } else if (std::string bound = bound_directory(view.title_id, mount); !bound.empty()) {
        host = std::move(bound);
    } else if (view.iosu) {
        host = system_directory(parts.data(), parts.size(), first);
    }
    const bool content_mount = same_name(mount, "content") && !root_.empty();
    if (host.empty() && !content_mount) return {NandStatus::NotFound, {}};

    // Follows the parts below `host`, matching names ignoring case.
    auto descend = [&](std::string host) {
        if (first >= parts.size()) return host;
        // Fast path: stat the full path directly; if it exists, every component matched exact case.
        size_t extra = 0;
        for (size_t i = first; i < parts.size(); i++) extra += 1 + parts[i].size();
        std::string candidate;
        candidate.reserve(host.size() + extra);
        candidate.assign(host);
        size_t last_slash = 0;
        for (size_t i = first; i < parts.size(); i++) {
            last_slash = candidate.size();
            candidate.push_back('/');
            candidate.append(parts[i]);
        }
        struct stat info;
        if (stat(candidate.c_str(), &info) == 0) {
            host = std::move(candidate);
        } else if (parts.size() - first >= 2 &&
                   (candidate[last_slash] = '\0', stat(candidate.c_str(), &info) == 0 && S_ISDIR(info.st_mode))) {
            // Parent exists with exact case; resolve only the final component.
            candidate.resize(last_slash);
            std::string leaf = find_name(candidate, parts[parts.size() - 1]);
            candidate.push_back('/');
            candidate.append(leaf);
            host = std::move(candidate);
        } else {
            for (size_t i = first; i < parts.size(); i++) {
                std::string next;
                next.reserve(host.size() + 1 + parts[i].size());
                next.assign(host);
                next.push_back('/');
                next.append(parts[i]);
                if (stat(next.c_str(), &info) != 0) {
                    next.assign(host);
                    next.push_back('/');
                    next.append(find_name(host, parts[i]));
                }
                host = std::move(next);
            }
        }
        return host;
    };
    if (!host.empty()) host = descend(std::move(host));
    if (content_mount) {
        // What a directory has at the path replaces the host path so far, and two directories are listed as one.
        auto layer = [&](std::string directory) {
            std::string over = descend(std::move(directory));
            struct stat over_info, base_info;
            if (over == host || stat(over.c_str(), &over_info) != 0) return;
            const bool both =
                S_ISDIR(over_info.st_mode) && stat(host.c_str(), &base_info) == 0 && S_ISDIR(base_info.st_mode);
            host = both ? merged_directory(host, over) : std::move(over);
        };
        if (std::string update = update_content_directory(view.title_id); !update.empty()) layer(std::move(update));
        std::vector<std::string> overlays;
        {
            std::lock_guard lock(content_lock_);
            if (auto found = content_overlays_.find(view.title_id); found != content_overlays_.end())
                overlays = found->second;
        }
        for (std::string &directory : overlays) layer(std::move(directory));
    }
    if (host.empty()) return {NandStatus::NotFound, {}};
    if (intent == NandIntent::Write && !(view.iosu && aoc_link) && read_only(host))
        return {NandStatus::PermissionDenied, {}};
    return {NandStatus::Ok, std::move(host)};
}

namespace {
// Where a host path lies in either layout: its volume and the first two names below that.
struct Place {
    enum Volume { None, Tree, Mlc, Slc, SlcCompat, Ram, Content } volume = None;
    std::string_view names[2];
};

// The volumes by their names in the tree, and in the fallback layout, where every mount has its own.
constexpr struct {
    bool fallback;
    std::string_view name;
    Place::Volume volume;
} kVolumes[] = {
    {false, "mlc", Place::Mlc},           {false, "slc", Place::Slc},
    {false, "slccmpt", Place::SlcCompat}, {false, "ram", Place::Ram},
    {true, "content", Place::Content},    {true, "storage_mlc01", Place::Mlc},
    {true, "storage_slc01", Place::Slc},  {true, "system", Place::Slc},
    {true, "system_slc", Place::Slc},     {true, "compat_slc", Place::SlcCompat},
};

// Takes the next name off a path, passing over empty and "." parts; empty at the end.
std::string_view next_name(std::string_view &path) {
    while (!path.empty()) {
        const std::string_view name = path.substr(0, path.find('/'));
        path.remove_prefix(std::min(name.size() + 1, path.size()));
        if (!name.empty() && name != ".") return name;
    }
    return {};
}

Place place(const std::string &root, const std::string &vol, const std::string &host) {
    const bool fallback = root.empty();
    const std::string &tree = fallback ? vol : root;
    if (!in_tree_exact(host, tree)) return {};
    std::string_view below = std::string_view(host).substr(tree.size());
    const std::string_view top = next_name(below);
    if (top.empty()) return {Place::Tree, {}};
    for (const auto &entry : kVolumes)
        if (entry.fallback == fallback && same_name(top, entry.name))
            return {entry.volume, {next_name(below), next_name(below)}};
    return {};
}

// The MLC's directories that hold installed titles.
bool sys_or_usr(std::string_view name) { return same_name(name, "sys") || same_name(name, "usr"); }
} // namespace

// Checked on the host path, since several mounts reach the SLC.
bool Nand::read_only(const std::string &host) const {
    if (in_merge_root(host) || in_aoc_link_root(host)) return true;
    {
        std::lock_guard lock(content_lock_);
        for (const auto &[title, dirs] : content_overlays_)
            for (const auto &dir : dirs)
                if (in_tree_exact(host, dir)) return true;
    }
    const auto [volume, names] = place(root_, vol_, host);
    return volume == Place::Content || (volume == Place::Mlc && sys_or_usr(names[0]) && same_name(names[1], "title")) ||
           (volume == Place::Slc && same_name(names[0], "title"));
}

// Renaming or removing such a directory would take the protection from what is below it. The RAM volume
// holds the merged content and the add-on links.
bool Nand::above_read_only(const std::string &host) const {
    {
        std::lock_guard lock(content_lock_);
        for (const auto &[title, dirs] : content_overlays_)
            for (const auto &dir : dirs)
                if (dir.size() > host.size() && in_tree_exact(dir, host)) return true;
    }
    const auto [volume, names] = place(root_, vol_, host);
    return volume == Place::Tree ||
           (names[0].empty() && (volume == Place::Mlc || volume == Place::Slc || volume == Place::Ram)) ||
           (volume == Place::Mlc && sys_or_usr(names[0]) && names[1].empty());
}

bool Nand::is_ephemeral(const std::string &host) const {
    if (root_.empty()) return false;
    size_t n = root_.size();
    return host.size() >= n + 4 && host.compare(0, n, root_) == 0 && host.compare(n, 4, "/ram") == 0 &&
           (host.size() == n + 4 || host[n + 4] == '/');
}

int Nand::isfs_volume(const std::string &host) const {
    if (root_.empty() && vol_.empty()) return 0;
    const Place::Volume volume = place(root_, vol_, host).volume;
    return volume == Place::Slc ? 1 : volume == Place::SlcCompat ? 2 : 0;
}

// The name in the directory that matches ignoring case, or the name as given. The listing is kept
// until the directory's modification time changes or this class changes the directory.
std::string Nand::find_name(const std::string &directory, std::string_view name) {
    struct stat info;
    if (stat(directory.c_str(), &info) != 0) return std::string(name);
    std::lock_guard lock(cache_lock_);
    auto [entry, created] = cache_.try_emplace(directory);
    DirectoryCache &cache = entry->second;
    if (created || cache.modified != platform::modified_ns(info)) {
        cache.modified = platform::modified_ns(info);
        cache.names.clear();
        if (DIR *handle = opendir(directory.c_str())) {
            while (dirent *item = readdir(handle))
                if (strcmp(item->d_name, ".") != 0 && strcmp(item->d_name, "..") != 0)
                    cache.names.emplace(lower(item->d_name), item->d_name);
            closedir(handle);
        }
    }
    auto found = cache.names.find(lower(name));
    return found == cache.names.end() ? std::string(name) : found->second;
}

void Nand::changed(const std::string &host) {
    std::lock_guard lock(cache_lock_);
    cache_.erase(parent(host));
}

FILE *Nand::open_file(const std::string &host, const char *mode) {
    char parsed[4];
    if (!host_mode(mode, parsed)) {
        errno = EINVAL;
        return nullptr;
    }
    FILE *file = fopen(host.c_str(), parsed);
    if (!file || !nand_writes(parsed)) return file;
    changed(host);
    if (setvbuf(file, nullptr, _IONBF, 0) != 0) {
        fclose(file);
        errno = EIO;
        return nullptr;
    }
    return file;
}

NandFile Nand::opened(FILE *file, const char *mode, const std::string &host, uint64_t failures) const {
    NandFile result{file, nand_writes(mode), host, is_ephemeral(host)};
    if (!result.writable) return result;
    result.save = save_title(host);
    result.emptied = mode[0] == 'w';
    result.failures_before = failures;
    return result;
}

std::optional<uint64_t> Nand::save_title(const std::string &host) const {
    const std::string tree = root_.empty() ? vol_ + "/storage_mlc01" : root_ + "/mlc";
    if (!in_tree(host, tree)) return {};
    PartList parts;
    if (!split_path_views(std::string_view(host).substr(tree.size()), parts) || parts.size() < 7) return {};
    if (!same_name(parts[0], "usr") || !same_name(parts[1], "save") || !is_hex8(parts[2]) || !is_hex8(parts[3]) ||
        !same_name(parts[4], "user") || !is_save_user(parts[5]))
        return {};
    return strtoull((std::string(parts[2]) + std::string(parts[3])).c_str(), nullptr, 16);
}

bool Nand::make_dirs(const std::string &host) {
    for (size_t pos = 1; pos <= host.size(); pos++) {
        if (pos != host.size() && host[pos] != '/') continue;
        std::string prefix = host.substr(0, pos);
        if (mkdir(prefix.c_str(), 0755) == 0) changed(prefix);
    }
    return is_directory(host);
}

bool Nand::rename(const std::string &from, const std::string &to) {
    if (above_read_only(from) || above_read_only(to)) {
        errno = EPERM;
        return false;
    }
    if (!platform::replace_file(from.c_str(), to.c_str())) return false;
    unsaved_files().renamed(from, to);
    changed(from);
    changed(to);
    if (!is_ephemeral(from)) sync_parent(from);
    if (parent(to) != parent(from) && !is_ephemeral(to)) sync_parent(to);
    return true;
}

bool Nand::remove(const std::string &host) {
    if (above_read_only(host)) {
        errno = EPERM;
        return false;
    }
    if (!platform::remove_path(host.c_str())) return false;
    unsaved_files().removed(host);
    changed(host);
    return true;
}

int sync_descriptor(int descriptor) {
    while (fsync(descriptor) != 0)
        if (errno != EINTR) return errno;
    return 0;
}

UnsavedFiles &unsaved_files() {
    static UnsavedFiles &files = *new UnsavedFiles; // Files are still closed as the host program exits.
    return files;
}

void UnsavedFiles::listen(Listener listener) {
    std::lock_guard lock(lock_);
    listener_ = listener;
}

void UnsavedFiles::failed(const NandFile &file, int error) {
    if (!file.save) return;
    const uint64_t title = *file.save;
    Listener listener = nullptr;
    {
        std::lock_guard lock(lock_);
        if (std::ranges::none_of(files_, [&](const auto &entry) { return entry.second.failure.title == title; }))
            listener = listener_;
        const std::string name = lower(file.host);
        files_.try_emplace(name, Entry{{title, error}, 0}).first->second.last = ++count_;
        whole_.erase(name);
    }
    if (listener) listener(title, error);
}

void UnsavedFiles::saved(const NandFile &file) {
    if (!file.save || !file.emptied) return;
    std::lock_guard lock(lock_);
    const std::string name = lower(file.host);
    const auto found = files_.find(name);
    if (found != files_.end()) {
        if (found->second.last > file.failures_before) return;
        files_.erase(found);
    }
    if (files_.empty()) whole_.clear();
    else whole_[name] = file.failures_before;
}

void UnsavedFiles::renamed(const std::string &from, const std::string &to) {
    std::lock_guard lock(lock_);
    if (files_.empty()) return;
    const std::string source = lower(from), target = lower(to);
    if (source == target) return;
    // The file itself, or what lies in the folder.
    const auto take = [&](auto &entries) {
        std::vector<typename std::remove_reference_t<decltype(entries)>::node_type> moved;
        for (auto entry = entries.begin(); entry != entries.end();) {
            const auto next = std::next(entry);
            if (entry->first == source || entry->first.starts_with(source + "/")) {
                moved.push_back(entries.extract(entry));
                moved.back().key().replace(0, source.size(), target);
            }
            entry = next;
        }
        return moved;
    };
    auto failures = take(files_);
    auto wholes = take(whole_);
    whole_.erase(target);
    for (auto &failure : failures) {
        // Both are lost until a file that is newer than either takes the place.
        if (const auto replaced = files_.extract(failure.key()))
            failure.mapped().last = std::max(failure.mapped().last, replaced.mapped().last);
        files_.insert(std::move(failure));
    }
    for (auto &whole : wholes) {
        const auto lost = files_.find(whole.key());
        if (lost != files_.end() && lost->second.last <= whole.mapped()) files_.erase(lost);
        whole_.insert(std::move(whole));
    }
}

void UnsavedFiles::removed(const std::string &host) {
    std::lock_guard lock(lock_);
    whole_.erase(lower(host));
}

uint64_t UnsavedFiles::count() const {
    std::lock_guard lock(lock_);
    return count_;
}

std::vector<UnsavedFiles::Failure> UnsavedFiles::left() const {
    std::lock_guard lock(lock_);
    std::vector<Entry> first;
    for (const auto &[host, entry] : files_) first.push_back(entry);
    std::ranges::sort(first, {}, &Entry::last);
    std::vector<Failure> result;
    for (const Entry &entry : first)
        if (std::ranges::find(result, entry.failure.title, &Failure::title) == result.end())
            result.push_back(entry.failure);
    return result;
}

void UnsavedFiles::clear() {
    std::lock_guard lock(lock_);
    files_.clear();
    whole_.clear();
}

void NandFile::write_failed(int error) const {
    // A guest's bad address is not the disk's failure.
    if (writable && !ephemeral && error != EFAULT) unsaved_files().failed(*this, error);
}

int NandFile::sync() {
    if (!file || !writable) return 0;
    int error = fflush(file) == 0 ? 0 : errno;
    if (ephemeral) return error;
    const int synced = sync_descriptor(fileno(file));
    if (!error) error = synced;
    if (error) unsaved_files().failed(*this, error);
    return error;
}

int NandFile::close() {
    const int error = sync();
    const int closed = close_synced();
    return error ? error : closed;
}

int NandFile::close_synced() {
    // fclose ends the file even when it fails. An interrupted one has nothing left to save after the sync, and
    // neither has a file that was only read.
    if (!file) return 0;
    if (fclose(std::exchange(file, nullptr)) != 0 && writable && errno != EINTR) {
        const int error = errno;
        if (!ephemeral) unsaved_files().failed(*this, error);
        return error;
    }
    unsaved_files().saved(*this);
    return 0;
}

void FileSync::add(const NandFile &file, std::shared_ptr<std::mutex> io) {
    if (!file.file || !file.writable || file.ephemeral) return;
    const int copy = dup(fileno(file.file));
    if (copy >= 0) {
        copies_.push_back({copy, file, std::move(io)});
        return;
    }
    const int error = errno;
    unsaved_files().failed(file, error);
    if (!error_) error_ = error;
}

int FileSync::run() {
    for (const Copy &copy : copies_) {
        std::unique_lock<std::mutex> io;
        if (copy.io) io = std::unique_lock(*copy.io);
        const int failed = sync_descriptor(copy.descriptor);
        if (failed) unsaved_files().failed(copy.file, failed);
        if (!error_) error_ = failed;
        ::close(copy.descriptor);
    }
    copies_.clear();
    return std::exchange(error_, 0);
}

int FsClientState::close_all() {
    int error = 0;
    for (auto *open : {&files, &fsa_files})
        for (auto &[handle, file] : *open) {
            const int failed = file.close();
            if (!error) error = failed;
        }
    for (auto &[handle, directory] : directories) closedir(directory);
    files.clear();
    fsa_files.clear();
    directories.clear();
    directory_paths.clear();
    fsa_clients.clear();
    return error;
}
