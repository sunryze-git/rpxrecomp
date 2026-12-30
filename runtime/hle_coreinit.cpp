// coreinit remainder: filesystem extras, FSA, input manager (auto power-down and dimming), hardware
// registers, bsp and process control. The simulated system is a retail console with no USB and no
// Wii Remotes, whose /vol is the virtual NAND, as in fs.cpp.
#include "fs.h"
#include "ios.h"
#include "kernel.h"
#include "runtime.h"
#include "ucdb.h"
#include <array>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unordered_map>

namespace {

enum FsStatus : int32_t {
    kFsOk = 0,
    kFsNotFound = -6,
    kFsPermissionError = -10,
};

enum FsaError : int32_t {
    kFsaOk = 0,
    kFsaNotFound = -0x30017,
    kFsaAccessError = -0x30019,
    kFsaPermissionError = -0x3001A, // inferred, not read from FSA code
    kFsaInvalidClientHandle = -0x30025,
    kFsaInvalidFileHandle = -0x30026,
    kFsaNotFile = -0x30028,
};

// AUXIL keeps separate stored and runtime copies of im_cfg.
enum ImParameter : uint32_t {
    kImDimEnabled = 1,
    kImApdEnabled = 3,
    kImResetEnable = 5,
    kImParameterCount = 11,
};
constexpr const char *kImItems[kImParameterCount] = {
    "inactive_seconds", "dim_enable",       "dim_seconds",  "apd_enable",    "apd_seconds",    "reset_enable",
    "reset_secnds",     "power_off_enable", "apd_occurred", "dim_tv_enable", "dim_drc_enable",
};
constexpr int32_t kIosInvalidArg = -4;
constexpr uint32_t kImHandle = 0x31;

struct ImParameters {
    std::mutex mutex;
    std::array<uint32_t, kImParameterCount> nv, ram;

    ImParameters() {
        constexpr uint32_t defaults[] = {10, 1, 300, 1, 3600, 0, 120, 1, 0, 1, 1};
        std::vector<UcDb::Setting> items;
        for (uint32_t i = 0; i < kImParameterCount; ++i) {
            uint32_t v = defaults[i];
            items.push_back({kImItems[i], UcType::UnsignedInt, {0, 0, uint8_t(v >> 8), uint8_t(v)}});
        }
        ucdb().seed("im_cfg", items);
        for (uint32_t i = 0; i < kImParameterCount; ++i) nv[i] = ucdb().get_u32(std::string("im_cfg.") + kImItems[i]);
        ram = nv;
    }
};

ImParameters &im() {
    static ImParameters params;
    return params;
}

// Hardware registers by (bank, index). Bank 6 is the GameCube controller serial interface. The
// driver polls bit 0 of register 0xd until it clears (0x0244E944), so that bit always reads idle.
// Register 0xe has a no-response bit (bit 3) per channel byte; no controller is attached, so
// every channel reports it (fn_0244E64C then marks the channel absent).
std::mutex g_registers_lock;
std::map<std::pair<uint32_t, uint32_t>, uint32_t> g_registers;
constexpr uint32_t kSerialBank = 6, kSerialControl = 0xd, kSerialBusy = 1;
constexpr uint32_t kSerialStatus = 0xe, kSerialNoResponse = 0x08080808;

// Per-handle I/O serialization and deferred close for FSA files while the runtime lock is dropped.
struct FsaFileLock {
    std::mutex io_lock;
    uint32_t active_ops = 0;
    bool closing = false;
    NandFile pending_close;
};

struct FsaIoState {
    std::unordered_map<uint32_t, std::shared_ptr<FsaFileLock>> locks;
};
ProcessLocal<FsaIoState> g_fsa_io;

std::shared_ptr<FsaFileLock> fsa_file_lock(uint32_t handle) {
    auto &slot = g_fsa_io->locks[handle];
    if (!slot) slot = std::make_shared<FsaFileLock>();
    return slot;
}

void finish_fsa_op(const std::shared_ptr<FsaFileLock> &fl) {
    if (--fl->active_ops == 0 && fl->closing) {
        NandFile to_close = std::move(fl->pending_close);
        sched_leave();
        to_close.close();
        sched_enter();
    }
}

} // namespace

uint32_t read_register(uint32_t bank, uint32_t index) {
    std::lock_guard lock(g_registers_lock);
    auto entry = g_registers.find({bank, index});
    uint32_t value = entry == g_registers.end() ? 0 : entry->second;
    if (bank == kSerialBank && index == kSerialControl) return value & ~kSerialBusy;
    if (bank == kSerialBank && index == kSerialStatus) return value | kSerialNoResponse;
    return value;
}

void write_register(uint32_t bank, uint32_t index, uint32_t value) {
    std::lock_guard lock(g_registers_lock);
    // Far more than a title writes.
    constexpr size_t kMaxRegisters = 4096;
    if (g_registers.size() < kMaxRegisters || g_registers.contains({bank, index})) g_registers[{bank, index}] = value;
}

// FSGetFreeSpaceSize(client, block, path, uint64_t *size, errorMask)
HLE(FSGetFreeSpaceSize) {
    st64(ARG(3), kInternalFreeBytes);
    RETURN(kFsOk);
}

// FSGetFreeSpaceSizeAsync(client, block, path, uint64_t *size, errorMask, FSAsyncData *)
HLE(FSGetFreeSpaceSizeAsync) {
    st64(ARG(3), kInternalFreeBytes);
    fs_complete_async(ARG(0), ARG(1), kFsOk, ARG(5));
    RETURN(kFsOk);
}

// FSGetStatAsync(client, block, path, FSStat *, errorMask, FSAsyncData *)
HLE(FSGetStatAsync) {
    uint32_t client_arg = ARG(0), block_arg = ARG(1), stat_out = ARG(3), async_data = ARG(5);
    struct stat info{};
    int32_t status = kFsNotFound;
    bool writable = false;
    {
        NandView view = fs_client().view;
        std::string guest_path = guest_string(ARG(2));
        sched_leave();
        NandPath path = nand().resolve(view, guest_path, NandIntent::Read);
        if (path.status == NandStatus::Ok && stat(path.host.c_str(), &info) == 0) {
            status = kFsOk;
            writable = !nand().read_only(path.host);
        }
    }
    sched_enter();
    if (status == kFsOk) write_fs_stat(stat_out, info, writable);
    fs_complete_async(client_arg, block_arg, status, async_data);
    RETURN(kFsOk);
}

// Bind mounts would need an alias table in the NAND's mount router, which does not have one.
// An application is not permitted to mount on the console either.
HLE(FSBindMount) { RETURN(kFsPermissionError); }
HLE(FSBindUnmount) { RETURN(kFsPermissionError); }

HLE(FSAAddClient) {
    FsClientState &client = fs_client();
    uint32_t handle = client.next_fsa_client++;
    client.fsa_clients.insert(handle);
    RETURN(handle);
}

HLE(FSADelClient) { RETURN(fs_client().fsa_clients.erase(ARG(0)) ? kFsaOk : kFsaInvalidClientHandle); }

// FSAOpenFile(client, path, mode, FSAFileHandle *)
HLE(FSAOpenFile) {
    uint32_t client_handle = ARG(0), out_handle = ARG(3);
    FsClientState &client = fs_client();
    if (!client.fsa_clients.count(client_handle)) RETURN(kFsaInvalidClientHandle);
    NandView view = client.view;
    std::string guest_path = guest_string(ARG(1));
    std::string mode = guest_string(ARG(2));
    bool writes = nand_writes(mode.c_str());
    sched_leave();
    NandPath path = nand().resolve(view, guest_path, writes ? NandIntent::Write : NandIntent::Read);
    int32_t error = kFsaOk;
    FILE *file = nullptr;
    if (path.status == NandStatus::PermissionDenied) {
        error = kFsaPermissionError;
    } else if (path.status != NandStatus::Ok) {
        error = kFsaNotFound;
    } else {
        struct stat info;
        bool exists = stat(path.host.c_str(), &info) == 0;
        if (exists && S_ISDIR(info.st_mode)) {
            error = kFsaNotFile;
        } else {
            file = nand().open_file(path.host, mode.c_str());
            if (!file) error = exists ? kFsaAccessError : kFsaNotFound;
        }
    }
    sched_enter();
    if (error != kFsaOk) RETURN(error);
    FsClientState &cur = fs_client();
    if (!cur.fsa_clients.count(client_handle)) {
        NandFile orphan{file, writes, std::move(path.host)};
        sched_leave();
        orphan.close();
        sched_enter();
        RETURN(kFsaInvalidClientHandle);
    }
    uint32_t handle = cur.next_fsa_file++;
    cur.fsa_files[handle] = {file, writes, path.host, nand().is_ephemeral(path.host)};
    g_fsa_io->locks[handle] = std::make_shared<FsaFileLock>();
    st32(out_handle, handle);
    RETURN(kFsaOk);
}

HLE(FSACloseFile) {
    FsClientState &client = fs_client();
    if (!client.fsa_clients.count(ARG(0))) RETURN(kFsaInvalidClientHandle);
    uint32_t handle = ARG(1);
    auto found = client.fsa_files.find(handle);
    if (found == client.fsa_files.end()) RETURN(kFsaInvalidFileHandle);
    NandFile closing = std::move(found->second);
    client.fsa_files.erase(found);
    std::shared_ptr<FsaFileLock> fl;
    if (auto it = g_fsa_io->locks.find(handle); it != g_fsa_io->locks.end()) {
        fl = std::move(it->second);
        g_fsa_io->locks.erase(it);
    }
    if (fl && fl->active_ops > 0) {
        fl->closing = true;
        fl->pending_close = std::move(closing);
        RETURN(kFsaOk);
    }
    sched_leave();
    closing.close();
    sched_enter();
    RETURN(kFsaOk);
}

// FSAReadFile(client, buffer, size, count, handle, flags): returns the number of elements read.
HLE(FSAReadFile) {
    FsClientState &client = fs_client();
    if (!client.fsa_clients.count(ARG(0))) RETURN(kFsaInvalidClientHandle);
    uint32_t handle = ARG(4);
    auto found = client.fsa_files.find(handle);
    if (found == client.fsa_files.end()) RETURN(kFsaInvalidFileHandle);
    FILE *fp = found->second.file;
    uint8_t *dst = MEM(ARG(1));
    uint32_t size = ARG(2), num = ARG(3);
    auto fl = fsa_file_lock(handle);
    fl->active_ops++;
    sched_leave();
    size_t count = 0;
    bool err = false;
    {
        std::lock_guard io(fl->io_lock);
        count = platform::fread_staged(dst, size, num, fp);
        err = count == 0 && ferror(fp);
    }
    sched_enter();
    finish_fsa_op(fl);
    if (err) RETURN(kFsaAccessError);
    RETURN(count);
}

// FSAGetStatFile(client, handle, FSAStat *)
HLE(FSAGetStatFile) {
    FsClientState &client = fs_client();
    if (!client.fsa_clients.count(ARG(0))) RETURN(kFsaInvalidClientHandle);
    uint32_t handle = ARG(1), out = ARG(2);
    auto found = client.fsa_files.find(handle);
    if (found == client.fsa_files.end()) RETURN(kFsaInvalidFileHandle);
    int fd = fileno(found->second.file);
    std::string host_path = found->second.host;
    auto fl = fsa_file_lock(handle);
    fl->active_ops++;
    sched_leave();
    struct stat info{};
    int rc = fstat(fd, &info);
    bool writable = rc == 0 && !nand().read_only(host_path);
    sched_enter();
    finish_fsa_op(fl);
    if (rc != 0) RETURN(kFsaAccessError);
    write_fs_stat(out, info, writable);
    RETURN(kFsaOk);
}

// The first word is inactive_seconds (id 0), not reset_enable (id 5).
HLE_UNLOCKED(IM_GetParameters) {
    auto &params = im();
    std::lock_guard lock(params.mutex);
    for (uint32_t i = 0; i < 5; ++i) st32(ARG(0) + 4 * i, params.ram[i]);
    RETURN(0);
}

HLE_UNLOCKED(IM_Open) { RETURN(kImHandle); }

namespace {
// IMHomeButtonParams of a plain launch: type IM_PAD_TYPE_WIIU_GAMEPAD with pad index 0.
void write_home_button_params(uint32_t out) {
    st32(out + 0x0, 4);
    st32(out + 0x4, 0);
}

int32_t set_im_parameter(uint32_t parameter, uint32_t value, bool store) {
    if (parameter >= kImParameterCount) return kIosInvalidArg;
    auto &params = im();
    std::lock_guard lock(params.mutex);
    if (store && params.nv[parameter] != value) {
        ucdb().set_u32(std::string("im_cfg.") + kImItems[parameter], value);
        params.nv[parameter] = value;
    }
    params.ram[parameter] = value;
    return 0;
}

int32_t get_im_parameter(uint32_t parameter, uint32_t out, bool stored) {
    if (parameter >= kImParameterCount) return kIosInvalidArg;
    auto &params = im();
    std::lock_guard lock(params.mutex);
    st32(out, stored ? params.nv[parameter] : params.ram[parameter]);
    return 0;
}

void enable_im(std::initializer_list<ImParameter> ids, bool enabled) {
    auto &params = im();
    std::lock_guard lock(params.mutex);
    for (auto id : ids)
        if (!enabled || params.nv[id] == 1) params.ram[id] = enabled;
}

} // namespace

// IM_GetHomeButtonParams(handle, request, IMHomeButtonParams *, callback, context). The callback is
// unused by the synchronous call.
HLE_UNLOCKED(IM_GetHomeButtonParams) {
    write_home_button_params(ARG(2));
    RETURN(0);
}
HLE_UNLOCKED(IM_SetDeviceStateEx) { RETURN(0); }

HLE_UNLOCKED(IM_SetRuntimeParameter) { RETURN(set_im_parameter(ARG(0), ARG(1), false)); }
HLE_UNLOCKED(IM_SetNvParameterWithoutHandleAndItb) { RETURN(set_im_parameter(ARG(0), ARG(1), true)); }

HLE_UNLOCKED(IM_GetRuntimeParameter) { RETURN(get_im_parameter(ARG(0), ARG(1), false)); }
HLE_UNLOCKED(IM_GetNvParameterWithoutHandleAndItb) { RETURN(get_im_parameter(ARG(0), ARG(1), true)); }
HLE_UNLOCKED(IM_SetParameter) { RETURN(set_im_parameter(ARG(2), ARG(3), false)); }
HLE_UNLOCKED(IM_SetNvParameter) { RETURN(set_im_parameter(ARG(2), ARG(3), true)); }
HLE_UNLOCKED(IM_GetParameter) { RETURN(get_im_parameter(ARG(2), ARG(3), false)); }
HLE_UNLOCKED(IM_GetNvParameter) { RETURN(get_im_parameter(ARG(2), ARG(3), true)); }

HLE_UNLOCKED(IMEnableAPD) {
    enable_im({kImApdEnabled}, true);
    RETURN(0);
}
HLE_UNLOCKED(IMDisableAPD) {
    enable_im({kImApdEnabled}, false);
    RETURN(0);
}
HLE_UNLOCKED(IMEnableDim) {
    enable_im({kImDimEnabled, kImResetEnable}, true);
    RETURN(0);
}
HLE_UNLOCKED(IMDisableDim) {
    enable_im({kImDimEnabled, kImResetEnable}, false);
    RETURN(0);
}
HLE_UNLOCKED(IMIsAPDEnabled) { RETURN(get_im_parameter(kImApdEnabled, ARG(0), false)); }
HLE_UNLOCKED(IMIsAPDEnabledBySysSettings) { RETURN(get_im_parameter(kImApdEnabled, ARG(0), true)); }

// __OSReadRegister32Ex(bank, index) and __OSWriteRegister32Ex(bank, index, value)
HLE_UNLOCKED(__OSReadRegister32Ex) { RETURN(read_register(ARG(0), ARG(1))); }
HLE_UNLOCKED(__OSWriteRegister32Ex) { write_register(ARG(0), ARG(1), ARG(2)); }
HLE_UNLOCKED(OSReadRegister16) { RETURN(read_register(ARG(0), ARG(1)) & 0xFFFF); }
HLE_UNLOCKED(OSWriteRegister16) { write_register(ARG(0), ARG(1), ARG(2) & 0xFFFF); }

HLE_UNLOCKED(OSEnforceInorderIO) { ppc_eieio(); }
HLE_UNLOCKED(OSCoherencyBarrier) { ppc_sync(); }

HLE_UNLOCKED(bspGetHardwareVersion) {
    st32(ARG(0), kHardwareVersion);
    RETURN(0);
}

// Only the recompiled coreinit uses the kernel's overlay arena.
HLE_UNLOCKED(OSEnableOverlayArena) { RETURN(0); }
HLE_UNLOCKED(OSDisableOverlayArena) { RETURN(0); }

// Every title starts in a fresh process here, so a full relaunch changes nothing.
HLE_UNLOCKED(OSForceFullRelaunch) {}
// Threads other than the exiting one stop running when the host process exits.
HLE_UNLOCKED(OSBlockThreadsOnExit) {}

// The kernel's UPID for the process: 1 root, 2 Menu-class titles, 5 the HOME Menu, 15 games.
// sysapp tells the Menu apart by it (02000F58 in sysapp.rpl).
HLE_UNLOCKED(OSGetUPID) { RETURN(current_process().upid); }
HLE_UNLOCKED(__OSGetProcessSDKVersion) { RETURN(current_bundle().sdk_version); }

// Only root recycles (coreinit 0x0201E2A0), and root runs the recompiled coreinit.
HLE_UNLOCKED(__OSRecycle) { RETURN(0); }

// The id of the process that runs the title, as a 64-bit value.
HLE_UNLOCKED(OSGetOSID) { return_u64(c, 0); }

HLE_UNLOCKED(FSAInit) { RETURN(0); }

// No environment variables are set. Not found is 0 whether the function returns a pointer, a
// length or a status.
HLE_UNLOCKED(ENVGetEnvironmentVariable) {
    if (ARG(1) && ARG(2)) st8(ARG(1), 0);
    RETURN(0);
}

HLE_UNLOCKED(OSInitThreadQueue) {
    st32(ARG(0) + 0x0, 0);
    st32(ARG(0) + 0x4, 0);
    st32(ARG(0) + 0x8, 0);
}

HLE_UNLOCKED(OSInitRendezvous) { memset(MEM(ARG(0)), 0, 0x10); }

// Each core marks its arrival and waits until every core in the mask has arrived. A core that has
// passed may initialize the rendezvous again for its next use before a waiting core looks again,
// which clears the waiting core's own mark too: that also means everyone arrived. (Root's recycle
// reuses 0x1019F05C this way.)
HLE(OSWaitRendezvous) {
    uint32_t addr = ARG(0), mask = ARG(1);
    const void *key = MEM(addr);
    st32(addr + 4 * c->core, 1);
    if (kernel::log_enabled()) kernel::log("rendezvous %08X: core %u arrived, waits for mask %X", addr, c->core, mask);
    sched_notify(key);
    for (;;) {
        bool all_arrived = true;
        for (uint32_t core = 0; core < 3; core++)
            if ((mask >> core & 1) && !ld32(addr + 4 * core)) all_arrived = false;
        if (all_arrived || !ld32(addr + 4 * c->core)) RETURN(1);
        sched_wait(key);
    }
}

// GHS runtime data. The pointers are filled in by the program's own C++ runtime when it uses them.
static HleData data_atexit_cleanup("__atexit_cleanup", [](uint32_t addr) { st32(addr, 0); });
static HleData data_cpp_exception_cleanup("__cpp_exception_cleanup_ptr", [](uint32_t addr) { st32(addr, 0); });
static HleData data_cpp_exception_init("__cpp_exception_init_ptr", [](uint32_t addr) { st32(addr, 0); });
