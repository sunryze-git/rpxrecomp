// /dev/fsa, IOSU's filesystem server, over the virtual NAND (nand.h). Processes that run coreinit's
// own FS client (rpxrecomp --coreinit all) reach it; the others call the FS functions in fs.cpp.
// Each open is an FSA client with a working directory and its own open files and directories.
//
// Requests and responses have the layouts of wut's coreinit/filesystem_fsa.h: a 0x520-byte request
// whose arguments start at +4, and a 0x293-byte response whose results start at +4. Commands that
// move data come as ioctlvs, with the request as the first input vector, the response as the last
// output vector and the data between them (coreinit's read setup at 0x020436CC). The others come as
// ioctls.
#include "fs.h"
#include "ios.h"
#include "runtime.h"
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iterator>
#include <map>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace {

enum Command : uint32_t {
    kMount = 0x01,
    kUnmount = 0x02,
    kGetVolumeInfo = 0x03,
    kGetAttach = 0x04,
    kChangeDir = 0x05,
    kGetCwd = 0x06,
    kMakeDir = 0x07,
    kRemove = 0x08,
    kRename = 0x09,
    kOpenDir = 0x0A,
    kReadDir = 0x0B,
    kRewindDir = 0x0C,
    kCloseDir = 0x0D,
    kOpenFile = 0x0E,
    kReadFile = 0x0F,
    kWriteFile = 0x10,
    kGetPosFile = 0x11,
    kSetPosFile = 0x12,
    kIsEof = 0x13,
    kStatFile = 0x14,
    kCloseFile = 0x15,
    kFlushFile = 0x17,
    kGetInfoByQuery = 0x18,
    kAppendFile = 0x19,
    kFlushVolume = 0x1B,
    kMakeQuota = 0x1D,
    kFlushQuota = 0x1E,
    kRollbackQuota = 0x1F,
    kChangeMode = 0x20,
    kRegisterProcess = 0x65,
    kMountWithProcess = 0x67,
    kUnmountWithProcess = 0x68,
    kChangeOwner = 0x70,
    kSetClientPriority = 0x73,
    kMakeLink = 0x75,
};

// FSError values (wut's coreinit/filesystem.h).
enum Error : int32_t {
    kOk = 0,
    kEndOfDir = -0x30004,
    kEndOfFile = -0x30005,
    kAlreadyExists = -0x30016,
    kNotFound = -0x30017,
    kNotEmpty = -0x30018,
    kAccessError = -0x30019,
    kPermissionError = -0x3001A,
    kUnsupportedCommand = -0x30020,
    kInvalidFileHandle = -0x30026,
    kInvalidDirHandle = -0x30027,
    kNotFile = -0x30028,
    kNotDir = -0x30029,
};

constexpr uint32_t kPathSize = 0x280, kEntryName = 0x64, kEntryNameSize = 0x100;
constexpr uint32_t kVolumeInfoSize = 0x1BC;
// In a MountWithProcess request, after the two paths and the priority.
constexpr uint32_t kMountProcessTitle = 0x508;
// ReadFile and WriteFile flag: seek to the request's position first.
constexpr uint32_t kWithPosition = 1;
// GetInfoByQuery types: the free space (a uint64_t), a device's geometry and an FSStat.
constexpr uint32_t kQueryFreeSpace = 0, kQueryDeviceInfo = 4, kQueryStat = 5;
// The geometry a device reports: its sector count (u64) at +8 and sector size (u32) at +0x10 of the
// 40-byte answer.
constexpr uint32_t kDeviceSectors = 8, kDeviceSectorSize = 0x10, kDeviceInfoSize = 40;

struct Directory {
    DIR *handle;
    std::string host;
};

struct Client {
    std::string cwd = NandView{}.cwd;
    std::unordered_map<uint32_t, NandFile> files;
    std::unordered_map<uint32_t, Directory> directories;
    // How many of the attached devices GetAttach has reported.
    size_t attach_events = 0;

    Client() = default;
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;
    ~Client() {
        for (auto &[handle, file] : files) file.close();
        for (auto &[handle, directory] : directories) closedir(directory.handle);
    }
};

struct Clients {
    std::unordered_map<int32_t, Client> clients;
    int32_t next_client = 1;
    uint32_t next_handle = 1;
};
ProcessLocal<Clients> g_clients;

std::string guest_path(uint32_t addr) { return guest_string(addr, kPathSize); }

// The devices the FS process has attached by the time MCP starts, in the order MCP waits for them
// (0x05027c74): the SLC, the RAM disk MCP has just created, the MLC and vWii's SLC. Each is the first
// unit of its type, has its filesystem, which MCP checks before it would format the device
// (0x050160d8), and the volume the NAND tree has for the device's system directory, "sys": MCP mounts
// the device at /vol/tmp/<volume> and binds that directory at the volume (0x05015c7c).
struct Device {
    const char *path, *type, *filesystem, *system;
};
constexpr uint32_t kDeviceUnit = 1;
constexpr Device kDevices[] = {
    {"/dev/slc01", "slc", "isfs", "/vol/system_slc"},
    {"/dev/ramdisk01", "ramdisk", "wfs", "/vol/system_ram"},
    {"/dev/mlc01", "mlc", "wfs", nullptr},
    {"/dev/slccmpt01", "slccmpt", "isfs", nullptr},
};

const Device *find_device(const std::string &path) {
    for (const Device &device : kDevices)
        if (path == device.path) return &device;
    return nullptr;
}

// The devices mounted at a temporary mount point, which last until MCP has bound their system
// directories.
std::map<std::string, const Device *> &g_device_mounts = *new std::map<std::string, const Device *>;

// A path in a temporarily mounted device's system directory, as the volume the directory is.
std::string mounted_path(const std::string &path) {
    for (const auto &[point, device] : g_device_mounts) {
        std::string system = point + "/sys";
        if (path.starts_with(system) && (path.size() == system.size() || path[system.size()] == '/'))
            return device->system + path.substr(system.size());
    }
    return path;
}

NandPath resolve(const Client &client, const std::string &path, NandIntent intent) {
    return nand().resolve({title_id(), client.cwd, current_process().iosu}, mounted_path(path), intent);
}

Error error_for(NandStatus status) { return status == NandStatus::PermissionDenied ? kPermissionError : kNotFound; }

NandFile *find_file(Client &client, uint32_t handle) {
    auto found = client.files.find(handle);
    return found == client.files.end() ? nullptr : &found->second;
}

int32_t change_dir(Client &client, uint32_t request) {
    std::string path = guest_path(request + 4);
    NandPath target = resolve(client, path, NandIntent::Read);
    if (target.status != NandStatus::Ok) return error_for(target.status);
    struct stat info;
    if (stat(target.host.c_str(), &info) != 0) return kNotFound;
    if (!S_ISDIR(info.st_mode)) return kNotDir;
    client.cwd = nand_change_dir(client.cwd, path);
    return kOk;
}

// The console ends the directory with a slash (FSGetCwd in fs.cpp).
int32_t get_cwd(const Client &client, uint32_t response) {
    snprintf(host<char>(response + 4), kPathSize, "%s/", client.cwd == "/" ? "" : client.cwd.c_str());
    return kOk;
}

// The parent must exist, as on the console; the NAND's make_dirs would create it.
int32_t make_dir(Client &client, uint32_t request) {
    NandPath target = resolve(client, guest_path(request + 4), NandIntent::Write);
    if (target.status != NandStatus::Ok) return error_for(target.status);
    struct stat info;
    if (stat(target.host.c_str(), &info) == 0) return kAlreadyExists;
    if (stat(target.host.substr(0, target.host.rfind('/')).c_str(), &info) != 0) return kNotFound;
    return nand().make_dirs(target.host) ? kOk : kAccessError;
}

int32_t remove_entry(Client &client, uint32_t request) {
    NandPath target = resolve(client, guest_path(request + 4), NandIntent::Write);
    if (target.status != NandStatus::Ok) return error_for(target.status);
    if (nand().remove(target.host)) return kOk;
    if (errno == ENOENT) return kNotFound;
    if (errno == EPERM) return kPermissionError;
    return errno == ENOTEMPTY || errno == EEXIST ? kNotEmpty : kAccessError;
}

// (old path, new path). The new name replaces a file of that name, as the NAND's rename does;
// what the console answers then is not known.
int32_t rename_entry(Client &client, uint32_t request) {
    NandPath from = resolve(client, guest_path(request + 4), NandIntent::Write);
    if (from.status != NandStatus::Ok) return error_for(from.status);
    NandPath to = resolve(client, guest_path(request + 4 + kPathSize), NandIntent::Write);
    if (to.status != NandStatus::Ok) return error_for(to.status);
    struct stat info;
    if (stat(from.host.c_str(), &info) != 0) return kNotFound;
    if (nand().rename(from.host, to.host)) return kOk;
    return errno == EPERM ? kPermissionError : kAccessError;
}

int32_t open_dir(Clients &state, Client &client, uint32_t request, uint32_t response) {
    std::string path = guest_path(request + 4);
    NandPath target = resolve(client, path, NandIntent::Read);
    if (target.status != NandStatus::Ok) return error_for(target.status);
    DIR *handle = opendir(target.host.c_str());
    if (!handle) {
        struct stat info;
        if (stat(target.host.c_str(), &info) == 0) return kNotDir;
        log_line("fsa: OpenDir %s not found", path.c_str());
        return kNotFound;
    }
    client.directories[state.next_handle] = {handle, target.host};
    st32(response + 4, state.next_handle++);
    return kOk;
}

// The response holds an FSDirectoryEntry: the FSStat, then the name.
int32_t read_dir(Client &client, uint32_t request, uint32_t response) {
    auto found = client.directories.find(ld32(request + 4));
    if (found == client.directories.end()) return kInvalidDirHandle;
    Directory &directory = found->second;
    while (dirent *entry = readdir(directory.handle)) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        struct stat info {};
        platform::stat_entry(directory.handle, directory.host, entry->d_name, info);
        write_fs_stat(response + 4, info);
        snprintf(host<char>(response + 4 + kEntryName), kEntryNameSize, "%s", entry->d_name);
        return kOk;
    }
    return kEndOfDir;
}

int32_t open_file(Clients &state, Client &client, uint32_t request, uint32_t response) {
    std::string path = guest_path(request + 4);
    char mode[0x10];
    snprintf(mode, sizeof mode, "%s", guest_string(request + 4 + kPathSize, sizeof mode).c_str());
    NandPath target = resolve(client, path, nand_writes(mode) ? NandIntent::Write : NandIntent::Read);
    if (target.status != NandStatus::Ok) return error_for(target.status);
    struct stat info;
    bool exists = stat(target.host.c_str(), &info) == 0;
    if (exists && S_ISDIR(info.st_mode)) return kNotFile;
    FILE *file = nand().open_file(target.host, mode);
    if (!file) {
        log_line("fsa: OpenFile %s (%s) %s", path.c_str(), mode, exists ? "refused" : "not found");
        return exists ? kAccessError : kNotFound;
    }
    client.files[state.next_handle] = {file, nand_writes(mode), target.host, nand().is_ephemeral(target.host)};
    st32(response + 4, state.next_handle++);
    return kOk;
}

// ReadFile and WriteFile: (buffer, size, count, position, handle, flags). The count of elements
// moved is the result.
int32_t transfer(Client &client, uint32_t request, ios::Buffer data, bool write) {
    uint32_t size = ld32(request + 8), count = ld32(request + 0xC), position = ld32(request + 0x10);
    NandFile *file = find_file(client, ld32(request + 0x14));
    if (!file) return kInvalidFileHandle;
    if (size && (uint64_t)size * count > data.len) count = data.len / size;
    if (ld32(request + 0x18) & kWithPosition) fseek(file->file, position, SEEK_SET);
    if (write) platform::prepare_access(MEM(data.addr), (uint64_t)size * count);
    size_t moved = write ? fwrite(MEM(data.addr), size, count, file->file)
                         : platform::fread_staged(MEM(data.addr), size, count, file->file);
    if (moved == 0 && ferror(file->file)) return kAccessError;
    return (int32_t)moved;
}

// Grows the file by size * count zero bytes and answers the count. ACP, the one caller seen, passes size
// 1 and checks only for a negative result.
int32_t append(Client &client, uint32_t request) {
    uint32_t size = ld32(request + 4), count = ld32(request + 8);
    NandFile *file = find_file(client, ld32(request + 0xC));
    if (!file) return kInvalidFileHandle;
    struct stat info;
    if (!file->writable || fflush(file->file) != 0 || fstat(fileno(file->file), &info) != 0 ||
        ftruncate(fileno(file->file), info.st_size + (off_t)size * count) != 0)
        return kAccessError;
    return (int32_t)count;
}

int32_t is_eof(NandFile &file) {
    struct stat info;
    if (fstat(fileno(file.file), &info) != 0) return kAccessError;
    return ftell(file.file) >= info.st_size ? kEndOfFile : kOk;
}

int32_t get_info(Client &client, uint32_t request, uint32_t response) {
    std::string path = guest_path(request + 4);
    uint32_t type = ld32(request + 4 + kPathSize);
    if (type == kQueryFreeSpace) {
        st64(response + 4, kInternalFreeBytes);
        return kOk;
    }
    if (type == kQueryDeviceInfo && path == "/dev/mlc01") {
        memset(MEM(response + 4), 0, kDeviceInfoSize);
        st64(response + 4 + kDeviceSectors, kInternalBytes / kSectorSize);
        st32(response + 4 + kDeviceSectorSize, kSectorSize);
        return kOk;
    }
    if (type != kQueryStat) {
        log_line("fsa: GetInfoByQuery type %u on %s is not implemented", type, path.c_str());
        return kUnsupportedCommand;
    }
    NandPath target = resolve(client, path, NandIntent::Read);
    if (target.status != NandStatus::Ok) return error_for(target.status);
    struct stat info;
    if (stat(target.host.c_str(), &info) != 0) return kNotFound;
    write_fs_stat(response + 4, info);
    return kOk;
}

// An FSVolumeInfo with a device's unit, type, filesystem and path, the fields MCP tells devices apart
// by, as FS fills them (0x1070f724), and every other field zero: the medium is ready and a volume's
// filesystem has no name. nn_save compares the filesystem with "pcfs", a devkit's host filesystem.
constexpr uint32_t kVolumeUnit = 8, kVolumeType = 0x1C, kVolumeFilesystem = 0x24, kVolumeDevice = 0x12C;
constexpr uint32_t kNameSize = 8, kDevicePathSize = 0x10;
void write_volume_info(uint32_t info, const Device *device) {
    memset(MEM(info), 0, kVolumeInfoSize);
    if (!device) return;
    st32(info + kVolumeUnit, kDeviceUnit);
    strncpy(host<char>(info + kVolumeType), device->type, kNameSize);
    strncpy(host<char>(info + kVolumeFilesystem), device->filesystem, kNameSize);
    strncpy(host<char>(info + kVolumeDevice), device->path, kDevicePathSize);
}

int32_t get_volume_info(Client &client, uint32_t request, uint32_t response) {
    std::string path = guest_path(request + 4);
    const Device *device = find_device(path);
    if (!device) {
        NandPath target = resolve(client, path, NandIntent::Read);
        if (target.status != NandStatus::Ok) return error_for(target.status);
    }
    write_volume_info(response + 4, device);
    return kOk;
}

// GetAttach answers one attached device per request with its event (1, attached) and volume (MCP
// 0x05016cd8). The PowerPC side's clients are not told, as nothing is attached or detached later.
constexpr uint32_t kAttachEvent = 4, kAttachVolume = 8, kAttached = 1;
int32_t get_attach(Client &client, uint32_t response) {
    if (!current_process().iosu || client.attach_events == std::size(kDevices)) return ios::kKeep;
    st32(response, kOk);
    st32(response + kAttachEvent, kAttached);
    write_volume_info(response + kAttachVolume, &kDevices[client.attach_events++]);
    return kOk;
}

// Mount(source, volume): a device's temporary mount, a mount at a volume the NAND tree already has, or
// a directory at a volume of its own, as the electronic manual mounts a title's meta directory
// (coreinit's FSBindMount).
int32_t mount(Client &client, uint32_t request) {
    std::string source = guest_path(request + 4), volume = guest_path(request + 4 + kPathSize);
    const Device *device = find_device(source);
    if (device && device->system && volume.starts_with("/vol/tmp/")) {
        g_device_mounts[volume] = device;
        return kOk;
    }
    const NandView view{title_id(), client.cwd, current_process().iosu};
    if (nand().bind_volume(view, volume, mounted_path(source)) == NandStatus::Ok) return kOk;
    log_line("fsa: mounting %s at %s is not implemented", source.c_str(), volume.c_str());
    return kNotFound;
}

// MountWithProcess: the source and the volume as for Mount, then the process's title. The NAND tree
// gives each process the volumes of its title, except the save directory, which ACP chooses (e.g.
// the Internet Browser's 000500301001210A is usr/save/00050030/10012100), and add-on mounts
// (/vol/aoc<title ID>), which MCP binds to the add-on's link directory after checking rights. Only
// those two IOSU processes send this and the unmount.
int32_t mount_with_process(uint32_t request) {
    if (!current_process().iosu) return kPermissionError;
    std::string source = guest_path(request + 4), volume = guest_path(request + 4 + kPathSize);
    uint64_t title = (uint64_t)ld32(request + kMountProcessTitle) << 32 | ld32(request + kMountProcessTitle + 4);
    if (volume == "/vol/save" || volume == "/vol/save/") nand().set_save_directory(title, source);
    else nand().set_add_on_mount(volume, source);
    return kOk;
}

// A title keeps the save directory ACP last mounted for it; add-on mounts close with AOC_CloseTitle.
int32_t unmount_with_process(uint32_t request) {
    if (!current_process().iosu) return kPermissionError;
    nand().unmount_add_on(guest_path(request + 4));
    return kOk;
}

// MCP creates entries under an add-on title's link directory for each content index its ticket owns.
int32_t make_link(uint32_t request) {
    if (!current_process().iosu) return kPermissionError;
    NandStatus status = nand().make_add_on_link(mounted_path(guest_path(request + 4)));
    return status == NandStatus::Ok ? kOk : error_for(status);
}

// The NAND keeps no permissions or owners, so neither the mode nor the owner is stored.
int32_t change_mode(Client &client, uint32_t request) {
    NandPath target = resolve(client, guest_path(request + 4), NandIntent::Write);
    if (target.status != NandStatus::Ok) return error_for(target.status);
    struct stat info;
    return stat(target.host.c_str(), &info) == 0 ? kOk : kNotFound;
}

int32_t run(Clients &state, Client &client, uint32_t command, uint32_t request, uint32_t response,
            ios::Buffer data) {
    switch (command) {
    case kGetVolumeInfo: return get_volume_info(client, request, response);
    case kChangeMode:
    case kChangeOwner: return change_mode(client, request);
    case kMount: return mount(client, request);
    case kMountWithProcess: return mount_with_process(request);
    case kUnmountWithProcess: return unmount_with_process(request);
    case kUnmount:
        g_device_mounts.erase(guest_path(request + 4));
        nand().unbind_volume(title_id(), guest_path(request + 4));
        return kOk;
    case kGetAttach: return get_attach(client, response);
    case kChangeDir: return change_dir(client, request);
    case kGetCwd: return get_cwd(client, response);
    case kMakeDir: return make_dir(client, request);
    // ACP makes save directories as quotas; a host directory has no size limit to set.
    case kMakeQuota: return make_dir(client, request);
    case kRemove: return remove_entry(client, request);
    case kRename: return rename_entry(client, request);
    case kOpenDir: return open_dir(state, client, request, response);
    case kReadDir: return read_dir(client, request, response);
    case kRewindDir:
    case kCloseDir: {
        auto found = client.directories.find(ld32(request + 4));
        if (found == client.directories.end()) return kInvalidDirHandle;
        if (command == kRewindDir) {
            rewinddir(found->second.handle);
        } else {
            closedir(found->second.handle);
            client.directories.erase(found);
        }
        return kOk;
    }
    case kOpenFile: return open_file(state, client, request, response);
    case kReadFile: return transfer(client, request, data, false);
    case kWriteFile: return transfer(client, request, data, true);
    case kAppendFile: return append(client, request);
    case kGetInfoByQuery: return get_info(client, request, response);
    case kFlushQuota:
        for (auto &[handle, file] : client.files) file.sync();
        return kOk;
    // Host directories have no transactional quotas to roll back; MCP calls this in AOC_CloseTitle.
    case kRollbackQuota: return kOk;
    // Each write reaches the host's files as it is made.
    case kFlushVolume: return kOk;
    // Host file access has no priorities.
    case kSetClientPriority: return kOk;
    case kMakeLink: return make_link(request);
    // MCP registers each process it launches, {title ID, PID, group ID} at +4 (FS's fsa_core_process.c
    // logs them as PID/TID/GID). Requests carry their client's title already, and the NAND keeps no
    // owners, so nothing is kept.
    case kRegisterProcess: return kOk;
    case kGetPosFile:
    case kSetPosFile:
    case kIsEof:
    case kStatFile:
    case kCloseFile:
    case kFlushFile: break;
    default: log_line("fsa: command 0x%x is not implemented", command); return kUnsupportedCommand;
    }
    // Commands on an open file, whose handle comes first.
    const uint32_t handle = ld32(request + 4);
    NandFile *file = find_file(client, handle);
    if (!file) return kInvalidFileHandle;
    struct stat info;
    switch (command) {
    case kGetPosFile: st32(response + 4, (uint32_t)ftell(file->file)); return kOk;
    case kSetPosFile: return fseek(file->file, ld32(request + 8), SEEK_SET) == 0 ? kOk : kAccessError;
    case kIsEof: return is_eof(*file);
    case kStatFile:
        if (fstat(fileno(file->file), &info) != 0) return kAccessError;
        write_fs_stat(response + 4, info);
        return kOk;
    case kFlushFile: file->sync(); return kOk;
    }
    // CloseFile.
    file->close();
    client.files.erase(handle);
    return kOk;
}

class Fsa : public ios::Device {
public:
    int32_t open(const char *, uint32_t) override {
        Clients &state = *g_clients;
        int32_t fd = state.next_client++;
        state.clients.try_emplace(fd);
        return fd;
    }
    int32_t close(int32_t fd) override {
        g_clients->clients.erase(fd);
        return ios::kOk;
    }
    int32_t ioctl(int32_t fd, const ios::Ioctl &request) override {
        Clients &state = *g_clients;
        return run(state, state.clients.at(fd), request.cmd, request.in.addr, request.out.addr, {});
    }
    int32_t ioctlv(int32_t fd, const ios::Ioctlv &request) override {
        if (request.in.empty() || request.out.empty()) return ios::kInvalidArgument;
        ios::Buffer data = request.in.size() > 1 ? request.in[1] : request.out.size() > 1 ? request.out[0] : ios::Buffer{};
        Clients &state = *g_clients;
        return run(state, state.clients.at(fd), request.cmd, request.in[0].addr, request.out.back().addr, data);
    }
};

// The FS process's RAM disk service. As MCP starts (0x050234e0) it passes the RAM disk's record
// from mcp_ramdisk_region in ioctl 0x80000000's output; the host's RAM volume is always there.
class RamdiskService : public ios::Device {
public:
    int32_t ioctl(int32_t, const ios::Ioctl &request) override { return request.cmd == 0x80000000 ? ios::kOk : ios::kInvalid; }
};

const ios::Registration g_fsa("/dev/fsa", std::make_unique<Fsa>());
const ios::Registration g_ramdisk("/dev/ramdisk_svc", std::make_unique<RamdiskService>());

} // namespace

void ios::end_mounts() { nand().unbind_volumes(title_id()); }
