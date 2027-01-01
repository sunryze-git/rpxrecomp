// coreinit filesystem client, backed by the virtual NAND (nand.h).
#include "fs.h"
#include "ios.h"
#include "iosu.h"
#include "runtime.h"
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

enum Status : int32_t {
    kOk = 0,
    kEnd = -2,
    kNotFound = -6,
    kNotFile = -7,
    kNotDir = -8,
    kAccessError = -9,
    kPermissionError = -10,
};

constexpr uint32_t kStatDirectory = 0x80000000, kStatFile = 0x01000000;

struct Stat {
    be32 flags, mode, owner, group, size, alloc_size;
    be64 quota_size;
    be32 entry_id;
    be64 created, modified;
    uint8_t attributes[0x30];
} __attribute__((packed));
static_assert(sizeof(Stat) == 0x64);

struct DirectoryEntry {
    Stat stat;
    char name[256];
};

struct AsyncData {
    be32 callback, param, queue;
};

// FSAsyncResult as wut lays it out; its ioMsg is what the message queue receives.
struct AsyncResult {
    AsyncData async_data;
    be32 msg_data, msg_unknown[2], msg_type;
    be32 client, block;
    be32 status;
};
static_assert(sizeof(AsyncResult) == 0x28);

constexpr uint32_t kFsMessageTypeCmdAsync = 8;
ProcessLocal<std::unordered_map<uint32_t, uint32_t>> g_async_results;

struct Target {
    int32_t status;
    std::string host;
};

// Maps a guest path for the calling process. A path the NAND refuses has no host path.
Target target(const std::string &guest, NandIntent intent) {
    NandPath path = nand().resolve(fs_client().view, guest, intent);
    switch (path.status) {
    case NandStatus::Ok: return {kOk, std::move(path.host)};
    case NandStatus::PermissionDenied: return {kPermissionError, {}};
    default: return {kNotFound, {}};
    }
}

NandIntent intent_for(const char *mode) { return nand_writes(mode) ? NandIntent::Write : NandIntent::Read; }

// Read for everyone (FS_MODE_READ_*), and the owner's write bit where the view may write. The
// NAND keeps no modes, so these are the only bits modelled.
constexpr uint32_t kModeRead = 0x444, kModeWriteOwner = 0x200;

void fill_stat(Stat *out, const struct stat &info, bool writable) {
    memset(out, 0, sizeof *out);
    bool directory = S_ISDIR(info.st_mode);
    out->flags = directory ? kStatDirectory : kStatFile;
    out->mode = kModeRead | (writable ? kModeWriteOwner : 0);
    out->size = directory ? 0 : (uint32_t)info.st_size;
    out->alloc_size = out->size;
}

// Per-handle synchronization so blocking fread/fwrite/fsync can release the global runtime lock
// while concurrent FSCloseFile waits cleanly for in-flight I/O to finish.
struct FileGate {
    std::mutex io_lock;
    uint32_t in_flight = 0;
    uint32_t waiters = 0;
};
ProcessLocal<std::unordered_map<uint32_t, std::shared_ptr<FileGate>>> g_file_gates;

// Registers an open file or directory under the next handle, which FS and SAVE calls share.
uint32_t add_file(FILE *file, const char *mode, const std::string &host, uint64_t failures) {
    FsClientState &client = fs_client();
    uint32_t handle = client.next_handle++;
    client.files[handle] = nand().opened(file, mode, host, failures);
    (*g_file_gates)[handle] = std::make_shared<FileGate>();
    return handle;
}

uint32_t add_directory(DIR *directory, const std::string &host) {
    FsClientState &client = fs_client();
    client.directories[client.next_handle] = directory;
    client.directory_paths[client.next_handle] = host;
    return client.next_handle++;
}

NandFile *find_file(uint32_t handle) {
    auto &files = fs_client().files;
    auto found = files.find(handle);
    return found == files.end() || found->second.closing ? nullptr : &found->second;
}

std::shared_ptr<FileGate> pin_file(uint32_t handle, FILE *&fp) {
    NandFile *file = find_file(handle);
    if (!file || !file->file) return nullptr;
    auto &gate = (*g_file_gates)[handle];
    if (!gate) gate = std::make_shared<FileGate>();
    gate->in_flight++;
    fp = file->file;
    return gate;
}

void unpin_file(const std::shared_ptr<FileGate> &gate) {
    if (--gate->in_flight == 0 && gate->waiters > 0) sched_notify(gate.get());
}

NandFile *wait_idle_file(uint32_t handle) {
    for (;;) {
        NandFile *file = find_file(handle);
        if (!file) return nullptr;
        auto &gates = *g_file_gates;
        auto git = gates.find(handle);
        if (git == gates.end() || git->second->in_flight == 0) return file;
        auto gate = git->second;
        gate->waiters++;
        sched_wait(gate.get());
        gate->waiters--;
    }
}

int32_t stat_path(const std::string &path, uint32_t out) {
    struct stat info;
    if (stat(path.c_str(), &info) != 0) return kNotFound;
    fill_stat(host<Stat>(out), info, !nand().read_only(path));
    return kOk;
}

// On the console the FS callback thread delivers results after the call returns, so a program
// can issue more commands than its queue holds before it drains the queue.
struct Completion {
    uint32_t client, block;
    int32_t status;
    AsyncData data;
};
struct Completions {
    std::deque<Completion> queue;
    bool thread_started = false;
};
ProcessLocal<Completions> g_completions;

// A command block carries one command at a time, so its result is reused.
uint32_t async_result(const Completion &done) {
    uint32_t &addr = (*g_async_results)[done.block];
    if (!addr) addr = system_arena().alloc(sizeof(AsyncResult), 8);
    AsyncResult *result = host<AsyncResult>(addr);
    result->async_data = done.data;
    result->msg_data = addr;
    result->msg_type = kFsMessageTypeCmdAsync;
    result->client = done.client;
    result->block = done.block;
    result->status = (uint32_t)done.status;
    return addr;
}

// The send blocks while the queue is full, which only holds up this thread.
void completion_thread(PPCContext *c) {
    sched_enter();
    for (;;) {
        auto &pending = g_completions->queue;
        while (pending.empty()) sched_wait(&pending);
        Completion done = pending.front();
        pending.pop_front();
        if (done.data.callback) {
            sched_leave();
            guest_call(c, done.data.callback, done.client, done.block, (uint32_t)done.status, done.data.param);
        } else {
            uint32_t addr = async_result(done);
            sched_leave();
            guest_call(c, hle_address("OSSendMessage"), done.data.queue, addr + offsetof(AsyncResult, msg_data), 1);
        }
        sched_enter();
    }
}

// The FSStatus calls in wut's coreinit/filesystem.h and nn/save/save.h, without their prefix. Each
// Async form returns one as well.
const std::unordered_set<std::string_view> kFsStatusCalls = {
    "AddClient",
    "BindMount",
    "BindUnmount",
    "ChangeDir",
    "ChangeMode",
    "CloseDir",
    "CloseFile",
    "DelClient",
    "FlushFile",
    "GetCwd",
    "GetFreeSpaceSize",
    "GetMountSource",
    "GetPosFile",
    "GetStat",
    "GetStatFile",
    "GetVolumeInfo",
    "IsEof",
    "MakeDir",
    "Mount",
    "OpenDir",
    "OpenFile",
    "OpenFileEx",
    "ReadDir",
    "ReadFile",
    "ReadFileWithPos",
    "Remove",
    "Rename",
    "RewindDir",
    "SetCmdPriority",
    "SetPosFile",
    "TruncateFile",
    "Unmount",
    "WriteFile",
    "WriteFileWithPos",
};
const std::unordered_set<std::string_view> kSaveStatusCalls = {
    "ChangeDir",
    "ChangeGroupAndOthersMode",
    "ChangeGroupMode",
    "FlushQuota",
    "GetFreeSpaceSize",
    "GetStat",
    "GetStatOtherApplication",
    "GetStatOtherDemoApplication",
    "GetStatOtherDemoApplicationVariation",
    "GetStatOtherNormalApplication",
    "GetStatOtherNormalApplicationVariation",
    "MakeDir",
    "OpenDir",
    "OpenDirOtherApplication",
    "OpenDirOtherDemoApplication",
    "OpenDirOtherDemoApplicationVariation",
    "OpenDirOtherNormalApplication",
    "OpenDirOtherNormalApplicationVariation",
    "OpenFile",
    "OpenFileOtherApplication",
    "OpenFileOtherDemoApplication",
    "OpenFileOtherDemoApplicationVariation",
    "OpenFileOtherNormalApplication",
    "OpenFileOtherNormalApplicationVariation",
    "Remove",
    "Rename",
    "RollbackQuota",
};

} // namespace

bool returns_fs_status(const char *library, const char *name) {
    std::string_view call = name;
    if (call.ends_with("Async")) call.remove_suffix(strlen("Async"));
    if (!strcmp(library, "coreinit") && call.starts_with("FS")) return kFsStatusCalls.count(call.substr(2));
    if (!strcmp(library, "nn_save") && call.starts_with("SAVE")) return kSaveStatusCalls.count(call.substr(4));
    return false;
}

void fs_complete_async(uint32_t client, uint32_t block, int32_t status, uint32_t async_data) {
    if (!async_data) return;
    Completion done{client, block, status, *host<AsyncData>(async_data)};
    if (!done.data.callback && !done.data.queue) return;
    Completions &completions = *g_completions;
    if (!completions.thread_started) {
        completions.thread_started = true;
        start_system_thread("FS callbacks", completion_thread);
    }
    // A callback that never returns keeps the rest waiting. A title has far fewer calls under way.
    constexpr size_t kMaxWaiting = 0x10000;
    if (completions.queue.size() >= kMaxWaiting) {
        log_line("FS: too many calls wait for their callbacks; one is dropped");
        return;
    }
    completions.queue.push_back(done);
    sched_notify(&completions.queue);
}

namespace {
// No request is left to answer when a process ends with files open, so a failure is only logged.
struct ProcessFiles : FsClientState {
    ~ProcessFiles() { fsa_sync_result(close_all()); }
};
} // namespace
ProcessLocal<ProcessFiles> g_fs_client;

FsClientState &fs_client() {
    FsClientState &client = *g_fs_client;
    if (!client.view.title_id) client.view.title_id = title_id();
    return client;
}

void write_fs_stat(uint32_t out, const struct stat &info, bool writable) { fill_stat(host<Stat>(out), info, writable); }

HLE(FSInit) {}
HLE(FSShutdown) {}
HLE(FSAddClient) { RETURN(kOk); }
HLE(FSAddClientEx) { RETURN(kOk); }
HLE(FSDelClient) { RETURN(kOk); }
HLE(FSInitCmdBlock) {}
HLE(FSSetStateChangeNotification) {}
HLE(FSGetVolumeState) { RETURN(1); }
HLE(FSGetLastError) { RETURN(0); }
HLE(FSGetLastErrorCodeForViewer) { RETURN(0); }

HLE(FSChangeDir) {
    const std::string path = guest_string(ARG(2));
    std::string &cwd = fs_client().view.cwd;
    cwd = nand_change_dir(cwd, path);
    RETURN(kOk);
}

HLE(FSGetCwd) {
    // The console ends the directory with a slash, and titles append names to it unseparated.
    std::string cwd = fs_client().view.cwd;
    if (cwd.back() != '/') cwd += '/';
    snprintf(host<char>(ARG(2)), ARG(3), "%s", cwd.c_str());
    RETURN(kOk);
}

HLE(FSOpenFile) {
    // Copied once: the file must be opened with the mode that the path was resolved for.
    const std::string mode = guest_string(ARG(3));
    const std::string name = guest_string(ARG(2));
    Target path = target(name, intent_for(mode.c_str()));
    if (path.status != kOk) {
        log_line("FSOpenFile: %s (%s) refused", name.c_str(), mode.c_str());
        RETURN(path.status);
    }
    struct stat info;
    bool exists = stat(path.host.c_str(), &info) == 0;
    if (exists && S_ISDIR(info.st_mode)) RETURN(kNotFile);
    const uint64_t failures = unsaved_files().count();
    FILE *file = nand().open_file(path.host, mode.c_str());
    if (!file) {
        log_line("FSOpenFile: %s (%s) not found", name.c_str(), mode.c_str());
        RETURN(exists ? kAccessError : kNotFound);
    }
    st32(ARG(4), add_file(file, mode.c_str(), path.host, failures));
    RETURN(kOk);
}

HLE(FSCloseFile) {
    const uint32_t handle = ARG(2);
    NandFile *file = find_file(handle);
    if (!file) RETURN(kNotFound);
    // The process keeps the file until it is synced: an exit meanwhile leaves this function at once, and the file
    // is then synced and closed with the others.
    file->closing = true;
    FileGate &gate = *g_file_gates->at(handle);
    gate.waiters++;
    while (gate.in_flight > 0) sched_wait(&gate);
    gate.waiters--;
    sched_leave();
    int32_t result;
    {
        // The sync at the host program's exit waits for this one, so its failure is logged by then.
        std::lock_guard io(gate.io_lock);
        result = fs_sync_result(file->sync());
    }
    sched_enter();
    NandFile synced = std::move(*file);
    fs_client().files.erase(handle);
    g_file_gates->erase(handle);
    sched_leave();
    const int error = synced.close_synced();
    if (!result) result = fs_sync_result(error);
    sched_enter();
    RETURN(result);
}

HLE(FSReadFile) {
    FILE *fp = nullptr;
    auto gate = pin_file(c->r[8], fp);
    if (!gate) RETURN(kNotFound);
    void *buf = MEM(ARG(2));
    uint32_t size = ARG(3), count = ARG(4);
    sched_leave();
    size_t result;
    {
        std::lock_guard io(gate->io_lock);
        result = platform::fread_staged(buf, size, count, fp);
    }
    sched_enter();
    unpin_file(gate);
    RETURN(result);
}

// FSReadFileAsync(client, block, buffer, size, count, handle, flags, errorMask, FSAsyncData *)
HLE(FSReadFileAsync) {
    uint32_t client_arg = ARG(0), block_arg = ARG(1), async_data = ld32(c->r[1] + 8);
    FILE *fp = nullptr;
    auto gate = pin_file(c->r[8], fp);
    int32_t status = kNotFound;
    if (gate) {
        void *buf = MEM(ARG(2));
        uint32_t size = ARG(3), count = ARG(4);
        sched_leave();
        {
            std::lock_guard io(gate->io_lock);
            status = (int32_t)platform::fread_staged(buf, size, count, fp);
        }
        sched_enter();
        unpin_file(gate);
    }
    fs_complete_async(client_arg, block_arg, status, async_data);
    RETURN(kOk);
}

HLE(FSWriteFile) {
    FILE *fp = nullptr;
    auto gate = pin_file(c->r[8], fp);
    if (!gate) RETURN(kNotFound);
    const NandFile file = *find_file(c->r[8]);
    const void *buf = MEM(ARG(2));
    uint32_t size = ARG(3), count = ARG(4);
    sched_leave();
    size_t result;
    {
        std::lock_guard io(gate->io_lock);
        result = fwrite(buf, size, count, fp);
        if (size && result < count) file.write_failed(errno);
    }
    sched_enter();
    unpin_file(gate);
    RETURN(result);
}

HLE(FSSetPosFile) {
    NandFile *file = wait_idle_file(ARG(2));
    if (!file) RETURN(kNotFound);
    fseek(file->file, ARG(3), SEEK_SET);
    RETURN(kOk);
}

HLE(FSGetPosFile) {
    NandFile *file = wait_idle_file(ARG(2));
    if (!file) RETURN(kNotFound);
    st32(ARG(3), (uint32_t)ftell(file->file));
    RETURN(kOk);
}

namespace {
// FS_STATUS_END at the end of the file, which coreinit reports whatever the error mask
// (0x0204BB24), else OK.
int32_t is_eof(uint32_t handle) {
    NandFile *file = wait_idle_file(handle);
    if (!file) return kNotFound;
    struct stat info;
    if (fstat(fileno(file->file), &info) != 0) return kAccessError;
    return ftell(file->file) >= info.st_size ? kEnd : kOk;
}
} // namespace

// (client, block, handle, error mask)
HLE(FSIsEof) { RETURN(is_eof(ARG(2))); }
// (client, block, handle, error mask, FSAsyncData *)
HLE(FSIsEofAsync) {
    fs_complete_async(ARG(0), ARG(1), is_eof(ARG(2)), ARG(4));
    RETURN(kOk);
}

HLE(FSGetStatFile) {
    NandFile *file = wait_idle_file(ARG(2));
    if (!file) RETURN(kNotFound);
    struct stat info;
    if (fstat(fileno(file->file), &info) != 0) RETURN(kAccessError);
    fill_stat(host<Stat>(ARG(3)), info, !nand().read_only(file->host));
    RETURN(kOk);
}

HLE(FSGetStat) {
    Target path = target(guest_string(ARG(2)), NandIntent::Read);
    int32_t status = path.status == kOk ? stat_path(path.host, ARG(3)) : path.status;
    if (status != kOk) log_line("FSGetStat: %s not found", guest_string(ARG(2)).c_str());
    RETURN(status);
}

HLE(FSOpenDir) {
    Target path = target(guest_string(ARG(2)), NandIntent::Read);
    DIR *directory = path.status == kOk ? opendir(path.host.c_str()) : nullptr;
    if (!directory) {
        log_line("FSOpenDir: %s not found", guest_string(ARG(2)).c_str());
        RETURN(path.status == kOk ? kNotFound : path.status);
    }
    st32(ARG(3), add_directory(directory, path.host));
    RETURN(kOk);
}

HLE(FSReadDir) {
    FsClientState &client = fs_client();
    auto found = client.directories.find(ARG(2));
    if (found == client.directories.end()) RETURN(kNotDir);
    const std::string &dir_path = client.directory_paths[ARG(2)];
    for (;;) {
        dirent *entry = readdir(found->second);
        if (!entry) RETURN(kEnd);
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        DirectoryEntry *out = host<DirectoryEntry>(ARG(3));
        struct stat info{};
        platform::stat_entry(found->second, dir_path, entry->d_name, info);
        fill_stat(&out->stat, info, !nand().read_only(dir_path + "/" + entry->d_name));
        snprintf(out->name, sizeof out->name, "%s", entry->d_name);
        RETURN(kOk);
    }
}

HLE(FSCloseDir) {
    FsClientState &client = fs_client();
    auto found = client.directories.find(ARG(2));
    if (found == client.directories.end()) RETURN(kNotDir);
    closedir(found->second);
    client.directory_paths.erase(found->first);
    client.directories.erase(found);
    RETURN(kOk);
}

namespace {
// Each process's copy of the system fonts, in its own memory.
struct SharedFonts {
    uint32_t addresses[4] = {}, sizes[4] = {};
};
ProcessLocal<SharedFonts> g_shared_fonts;
} // namespace

std::pair<uint32_t, uint32_t> shared_font(uint32_t type) {
    static const char *const names[] = {"CafeCn.ttf", "CafeKr.ttf", "CafeStd.ttf", "CafeTw.ttf"};
    uint32_t *addresses = g_shared_fonts->addresses, *sizes = g_shared_fonts->sizes;
    if (type >= 4) return {0, 0};
    if (!addresses[type]) {
        std::string guest = std::string("/vol/storage_mlc01/sys/title/0005001b/10042400/content/") + names[type];
        Target path = target(guest.c_str(), NandIntent::Read);
        FILE *file = path.status == kOk ? fopen(path.host.c_str(), "rb") : nullptr;
        if (!file) {
            log_line("OSGetSharedData: %s not found", guest.c_str());
            return {0, 0};
        }
        fseek(file, 0, SEEK_END);
        sizes[type] = (uint32_t)ftell(file);
        rewind(file);
        addresses[type] = system_arena().alloc(sizes[type], 0x40);
        if (!addresses[type] || platform::fread_staged(MEM(addresses[type]), 1, sizes[type], file) != sizes[type])
            fatal("cannot load %s", path.host.c_str());
        fclose(file);
    }
    return {addresses[type], sizes[type]};
}

HLE(OSGetSharedData) {
    auto [addr, size] = shared_font(ARG(0));
    if (!addr) RETURN(0);
    st32(ARG(2), addr);
    st32(ARG(3), size);
    RETURN(1);
}

namespace {

constexpr uint32_t kCommonSlot = 0xFF;

// The persistent ID of the account in a slot, which nn_save takes from nn::act
// (GetPersistentIdEx for each slot at 0x02D0199C), or 0 without nn::act or an account there.
// Overwrites the caller's argument registers.
uint32_t persistent_id(PPCContext *c, uint32_t slot) {
    uint32_t function = loaded_library_function("nn_act", "GetPersistentIdEx__Q2_2nn3actFUc");
    if (!function) return 0;
    sched_leave();
    uint32_t id = guest_call(c, function, slot);
    sched_enter();
    return id;
}

// The save path of a slot for the calling title, mapped for intent.
Target save_target(PPCContext *c, uint32_t slot, const std::string &rel, NandIntent intent) {
    uint64_t tid = title_id();
    char prefix[128];
    slot &= 0xFF;
    if (slot == kCommonSlot) {
        snprintf(prefix, sizeof prefix, "/vol/storage_mlc01/usr/save/%08x/%08x/user/common", (uint32_t)(tid >> 32),
                 (uint32_t)tid);
    } else {
        uint32_t id = persistent_id(c, slot);
        if (!id) {
            log_line("SAVE: no account in slot %u", slot);
            return {kNotFound, {}};
        }
        snprintf(prefix, sizeof prefix, "/vol/storage_mlc01/usr/save/%08x/%08x/user/%08x", (uint32_t)(tid >> 32),
                 (uint32_t)tid, id);
    }
    std::string path = prefix;
    if (!rel.empty()) {
        if (rel[0] != '/') path += '/';
        path += rel;
    }
    return target(path, intent);
}

void add_open_files(FileSync &sync) {
    const FsClientState &client = *g_fs_client;
    for (const auto &[handle, file] : client.files) {
        const std::shared_ptr<FileGate> &gate = g_file_gates->at(handle);
        sync.add(file, {gate, &gate->io_lock});
    }
    // Files opened through FSA have no gate.
    for (const auto &[handle, file] : client.fsa_files) sync.add(file);
}

// Writes what the process has open to storage. Writable files are unbuffered (Nand::open_file), so
// only the host's own cache is left. Returns 0 or the first errno.
int sync_open_files() {
    FileSync sync;
    add_open_files(sync);
    sched_leave();
    const int error = sync.run();
    sched_enter();
    return error;
}

} // namespace

HLE(SAVEInitSaveDir) {
    Target path = save_target(c, ARG(0), "", NandIntent::Write);
    if (path.status == kOk) nand().make_dirs(path.host);
    RETURN(path.status);
}

void sync_files_at_exit() {
    FileSync sync;
    const auto add = [&](const std::vector<Process *> &running) {
        for (Process *process : running) {
            ProcessScope scope(process);
            add_open_files(sync);
            ios::add_open_files(sync);
        }
    };
    add(processes());
    add(iosu::device_clients()); // such as ACP, which keeps files of its own
    sched_leave();
    fsa_sync_result(sync.run());
    sched_enter();
}

HLE(FSFlushQuota) { RETURN(fs_sync_result(sync_open_files())); }
HLE(SAVEFlushQuota) { RETURN(fs_sync_result(sync_open_files())); }

// (client, block, slot, free_space_out, error_mask)
HLE(SAVEGetFreeSpaceSize) {
    if (ARG(3)) st64(ARG(3), 256ULL << 20);
    RETURN(kOk);
}

HLE(SAVEChangeGroupMode) { RETURN(kOk); }

// (client, block, slot, path, stat_out, error_mask)
HLE(SAVEGetStat) {
    uint32_t slot = ARG(2), rel = ARG(3), out = ARG(4);
    Target path = save_target(c, slot, guest_string(rel), NandIntent::Read);
    RETURN(path.status == kOk ? stat_path(path.host, out) : path.status);
}

// (client, block, slot, path, mode, handle_out, error_mask)
HLE(SAVEOpenFile) {
    uint32_t slot = ARG(2), rel = ARG(3), handle_out = ARG(5);
    // Copied once, as in FSOpenFile.
    const std::string mode = guest_string(ARG(4));
    Target path = save_target(c, slot, guest_string(rel), intent_for(mode.c_str()));
    if (path.status != kOk) RETURN(path.status);
    if (nand_writes(mode.c_str())) {
        size_t slash = path.host.rfind('/');
        if (slash != std::string::npos) nand().make_dirs(path.host.substr(0, slash));
    }
    struct stat info;
    bool exists = stat(path.host.c_str(), &info) == 0;
    if (exists && S_ISDIR(info.st_mode)) RETURN(kNotFile);
    const uint64_t failures = unsaved_files().count();
    FILE *file = nand().open_file(path.host, mode.c_str());
    if (!file) RETURN(exists ? kAccessError : kNotFound);
    st32(handle_out, add_file(file, mode.c_str(), path.host, failures));
    RETURN(kOk);
}

// (client, block, slot, path, handle_out, error_mask)
HLE(SAVEOpenDir) {
    uint32_t slot = ARG(2), rel = ARG(3), handle_out = ARG(4);
    Target path = save_target(c, slot, guest_string(rel), NandIntent::Read);
    DIR *directory = path.status == kOk ? opendir(path.host.c_str()) : nullptr;
    if (!directory) RETURN(path.status == kOk ? kNotFound : path.status);
    st32(handle_out, add_directory(directory, path.host));
    RETURN(kOk);
}
