// The virtual NAND: a host directory tree that stands in for the console's volumes, and the mount
// router that maps guest paths into it. Independent of the rest of the runtime.
#pragma once
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <dirent.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

enum class NandStatus {
    Ok,
    NotFound,         // not under a mount the guest can reach
    PermissionDenied, // a write to a read-only part of the tree
    InvalidPath,      // contains "..", or on Windows a name that could mean the same
};

// Write is anything that creates, changes or removes.
enum class NandIntent { Read, Write };

// What the router needs to know about the asking process.
struct NandView {
    uint64_t title_id = 0;
    // A new FS client starts at the root: the Internet Browser opens "vol/content/initial.oma".
    std::string cwd = "/";
    // An IOSU process, which also sees the system volumes.
    bool iosu = false;
};

struct NandPath {
    NandStatus status;
    // Host path; for an Ok status the last component need not exist.
    std::string host;
};

struct NandFile;

class Nand {
public:
    // Opens the tree at root: takes its lock, empties the RAM volume (system_ram) and recreates
    // that volume's directories, and adds an empty Mii database to a tree without one.
    // Nothing else is created. On failure returns null with the reason. Without
    // the Mii database the tree still opens, with the reason in error, as not every title needs it.
    static std::unique_ptr<Nand> open(const std::string &root, std::string &error);
    // /vol is one host directory (RECOMP_VOL or a bundle's vol) and every mount lies under it.
    static std::unique_ptr<Nand> vol(const std::string &dir);
    ~Nand();
    // Only with all PPC processes gone and IOSU parked. Leave the console's
    // RAM volume intact while the library has control of the storage.
    void release_storage();
    bool acquire_storage(std::string &error);

    // Maps a guest path (absolute, or relative to the view's directory) to a host path.
    // Mounts: /vol/content (the view's title with its installed update's files over it, read-only),
    // /vol/aoc<title ID> (an installed add-on title's content, read-only), /vol/storage_mlc01,
    // /vol/storage_slc01 and /vol/save/{common,<persistent id>} (the view's save directory); for an IOSU view also
    // /vol/system and /vol/system_slc (both slc), /vol/system_ram (ram), /vol/compat_slc (slccmpt)
    // and the proc directories /vol/sys/{proc,proc_slc,proc_ram}. Writes are
    // denied under /vol/content and wherever read_only holds. Names ignore case.
    NandPath resolve(const NandView &view, const std::string &guest, NandIntent intent);
    // Whether a host path from resolve lies in the installed titles, which no guest may change:
    // sys/title and usr/title of the MLC and title of the SLC, through any mount that reaches them.
    bool read_only(const std::string &host) const;
    // Whether a host path lies on the ephemeral RAM volume (system_ram), which skips fsync.
    bool is_ephemeral(const std::string &host) const;
    // Identifies the ISFS volume a host path lies on: 1 for SLC, 2 for vWii SLC (compat_slc), 0 otherwise.
    int isfs_volume(const std::string &host) const;
    // The directory, a guest path, that ACP mounts at /vol/save for a title. Without one it is the
    // title's usr/save/<high>/<low>/user on the MLC.
    void set_save_directory(uint64_t title_id, const std::string &guest);
    // Records or clears an add-on content mount (/vol/aoc<title ID>) created by MCP.
    void set_add_on_mount(const std::string &volume, const std::string &source);
    void unmount_add_on(const std::string &volume);
    // Mounts a directory at a volume the tree does not have, /vol/<name>, for the view's title. A volume
    // it has is Ok as it is.
    NandStatus bind_volume(const NandView &view, const std::string &volume, const std::string &source);
    void unbind_volume(uint64_t title_id, const std::string &volume);
    // Ends the mounts that an exiting title leaves behind.
    void unbind_volumes(uint64_t title_id);
    void set_content_overlays(uint64_t title_id, std::vector<std::string> dirs);
    void clear_content_overlays(uint64_t title_id);
    // Links an entry in an add-on's ephemeral link directory to its matching content entry.
    NandStatus make_add_on_link(const std::string &guest);

    // The host directory of the SLC volume; empty for the fallback layout, which has none.
    std::string slc_directory() const { return root_.empty() ? std::string() : root_ + "/slc"; }
    std::string root_directory() const { return root_; }
    // Zero if the installed tickets identify no single console.
    uint32_t ticket_device_id() const;

    // Changes to the tree go through these, so the directory caches stay right.
    // A writable file is unbuffered: each write reaches the host file before the call returns, so
    // stats and other readers see it, as on the console. The mode must be one of the console's
    // (errno EINVAL).
    FILE *open_file(const std::string &host, const char *mode);
    // What a process keeps of a file that open_file opened. failures: unsaved_files().count() from before that, as
    // another handle's write can fail meanwhile.
    NandFile opened(FILE *file, const char *mode, const std::string &host, uint64_t failures) const;
    // The title whose save data a host path lies in, which is a user's folder or the common one below
    // usr/save/<title ID>/user of the MLC.
    std::optional<uint64_t> save_title(const std::string &host) const;
    bool make_dirs(const std::string &host);
    // Atomic: a reader sees the old or the new target, never neither. Both directories are synced
    // to storage afterwards. Neither this nor remove moves a directory with a read-only one below
    // it (errno EPERM).
    bool rename(const std::string &from, const std::string &to);
    // A file or an empty directory; errno says why not.
    bool remove(const std::string &host);

private:
    struct DirectoryCache {
        int64_t modified = 0;
        // Lower case name to the name on disk.
        std::unordered_map<std::string, std::string> names;
    };

    Nand() = default;
    void make_mii_database(std::string &error);
    bool above_read_only(const std::string &host) const;
    std::string content_directory(uint64_t title_id) const;
    // The content of the add-on title that a mount named aoc<title ID> stands for.
    std::string add_on_directory(std::string_view mount) const;
    std::string bound_directory(uint64_t title_id, std::string_view mount) const;
    // The content of the game's installed update, which replaces the same files of the game's.
    std::string update_content_directory(uint64_t title_id) const;
    // A directory listing the entries of both directories, the second's winning, made of links.
    std::string merged_directory(const std::string &base, const std::string &update);
    std::string merge_root() const;
    bool in_merge_root(const std::string &host) const;
    std::string aoc_link_root() const;
    bool in_aoc_link_root(const std::string &host) const;
    std::vector<std::string> save_directory(uint64_t title_id);
    std::string system_directory(const std::string_view *parts, size_t count, size_t &first) const;
    std::string find_name(const std::string &directory, std::string_view name);
    void changed(const std::string &host);

    std::string root_; // empty: the fallback layout
    std::string vol_;
    int lock_fd_ = -1;
    std::mutex cache_lock_;
    std::unordered_map<std::string, DirectoryCache> cache_;
    mutable std::mutex content_lock_;
    mutable std::unordered_map<uint64_t, std::string> content_directories_;
    mutable std::unordered_map<uint64_t, std::string> update_directories_;
    mutable std::unordered_map<uint64_t, std::vector<std::string>> content_overlays_;
    mutable std::unordered_map<std::string, std::string> add_on_mounts_;
    // Lower case volume name to host directory, by title.
    std::unordered_map<uint64_t, std::unordered_map<std::string, std::string>> bound_volumes_;
    std::mutex merge_lock_;
    std::unordered_map<std::string, std::string> merged_;
    std::mutex save_lock_;
    std::unordered_map<uint64_t, std::vector<std::string>> save_directories_;
};

// Where `rpxrecomp nand init` puts the user's NAND: ${XDG_DATA_HOME:-$HOME/.local/share}/rpxrecomp/nand,
// or %LOCALAPPDATA%/rpxrecomp/nand on Windows. Empty when no variable gives an absolute path.
std::string nand_default_root();

// The working directory after a change to path (absolute, or relative to cwd), without a trailing slash.
std::string nand_change_dir(const std::string &cwd, const std::string &path);

// Whether Windows takes a path part as the name of an entry of its directory. There '\' separates
// parts, ':' names a drive or a stream, and trailing dots and spaces are dropped, so ".. " is "..".
bool nand_windows_name(std::string_view part);

// Whether a fopen mode can change the file.
bool nand_writes(const char *mode);

// The saves that may not have reached the host's disk since the last clear(). Thread-safe, and needs no other lock.
class UnsavedFiles {
public:
    struct Failure {
        uint64_t title;
        int error;
    };
    // Called with the first failure of a title, and again only after all its files were saved. Any thread, perhaps
    // under the runtime lock.
    using Listener = void (*)(uint64_t title, int error);
    void listen(Listener listener);
    void failed(const NandFile &file, int error);
    // A file reached the disk and was closed. Only one that was emptied when it was opened, after the failure, is
    // known to be whole: the host reports a lost write once, and a later sync succeeds without it.
    void saved(const NandFile &file);
    // A file or folder moved, maybe over a file. A whole one written since saves what that file lost.
    void renamed(const std::string &from, const std::string &to);
    // A file is gone, so its name says nothing of the next one. What it lost stays lost.
    void removed(const std::string &host);
    // How many failures there were so far.
    uint64_t count() const;
    // One failure of each title that has any left.
    std::vector<Failure> left() const;
    void clear();

private:
    struct Entry {
        Failure failure;
        uint64_t last; // the count with its last failure
    };
    mutable std::mutex lock_;
    // By host path in lower case, as the guest's names ignore case.
    std::unordered_map<std::string, Entry> files_;
    // The files written whole while others had failed, with the count when they were opened.
    std::unordered_map<std::string, uint64_t> whole_;
    uint64_t count_ = 0;
    Listener listener_ = nullptr;
};
UnsavedFiles &unsaved_files();

// An open host file. Writable ones are flushed to storage when closed (unless ephemeral).
struct NandFile {
    FILE *file = nullptr;
    bool writable = false;
    // The host path, for the stat of the handle.
    std::string host;
    bool ephemeral = false;
    // A close is under way, and nothing else may begin to use the file.
    bool closing = false;
    // The title whose save it is, if it is one that can be written.
    std::optional<uint64_t> save = {};
    // Whether opening it emptied it, and unsaved_files().count() just before.
    bool emptied = false;
    uint64_t failures_before = 0;

    // A write or a change of size failed with this errno.
    void write_failed(int error) const;
    // All return 0, or the errno of the first step that failed.
    [[nodiscard]] int sync();
    [[nodiscard]] int close();
    // The rest of a close, after a sync.
    [[nodiscard]] int close_synced();
};

// Writes what the host still caches of a file to storage. Returns 0 or the errno.
[[nodiscard]] int sync_descriptor(int descriptor);

// Copies of the descriptors of written files, so that they can be synced without the runtime lock and whatever the
// guest does with the files meanwhile.
class FileSync {
public:
    // A sync holds `io`, if given, so that a write that has begun finishes first.
    void add(const NandFile &file, std::shared_ptr<std::mutex> io = nullptr);
    // A failure does not keep the other files from storage. Returns 0 or the first errno, also that of add.
    [[nodiscard]] int run();

private:
    struct Copy {
        int descriptor;
        NandFile file; // what it is, not to be used
        std::shared_ptr<std::mutex> io;
    };
    std::vector<Copy> copies_;
    int error_ = 0;
};

// What one guest process holds open and where it is. The runtime lock guards it.
struct FsClientState {
    NandView view;
    // Handles of FS and SAVE calls share one numbering.
    std::unordered_map<uint32_t, NandFile> files;
    std::unordered_map<uint32_t, DIR *> directories;
    std::unordered_map<uint32_t, std::string> directory_paths;
    uint32_t next_handle = 1;
    // FSA clients and open files.
    std::unordered_set<uint32_t> fsa_clients;
    std::unordered_map<uint32_t, NandFile> fsa_files;
    uint32_t next_fsa_client = 0x100, next_fsa_file = 0x200;

    FsClientState() = default;
    FsClientState(const FsClientState &) = delete;
    FsClientState &operator=(const FsClientState &) = delete;
    ~FsClientState() { (void)close_all(); }

    // A failure does not keep the other files open. Returns 0 or the first errno.
    int close_all();
};
