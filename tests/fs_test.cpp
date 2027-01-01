// Host test of the coreinit FS and nn_save calls (fs.cpp, services.cpp) on a virtual NAND in a
// temporary directory, with stand-ins for the rest of the runtime.
#include "check.h"
#include "fs.h"
#include "ios.h"
#include "iosu.h"
#include "process_stubs.h"
#include "runtime.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace fsys = std::filesystem;

namespace {
std::map<std::string, ppc_func_t *> g_functions;
// Never destroyed: the FS callback thread still waits on them when main returns.
std::mutex &g_lock = *new std::mutex;
std::condition_variable_any &g_wake = *new std::condition_variable_any;
std::thread::id g_issuer;
std::unique_ptr<Nand> g_nand;
// Runs at the next use of the NAND, as another guest core would in the middle of a call.
std::function<void()> g_meanwhile;
bool g_act_loaded = false;
// The files synced to storage, and whether one was while the runtime lock was held.
std::vector<std::string> g_synced;
bool g_synced_under_lock = false;
// Set while another guest thread is in a write.
std::atomic<bool> g_writing = false, g_synced_during_write = false;
// While the first is set, a sync stops in the host and sets the second.
std::atomic<bool> g_hold_sync = false, g_sync_held = false;
// How often a thread began to wait.
std::atomic<int> g_waits = 0;
// Ends a guest thread whose process exited. The runtime leaves its frames with a longjmp.
struct Exited {};
// The errno with which the host's next calls fail, by file name, and the files it closed.
std::map<std::string, int> g_flush_errors, g_sync_errors, g_close_errors;
std::vector<std::string> g_closed;
int g_dup_error = 0;
bool g_closed_under_lock = false;
std::mutex g_log_lock;
std::vector<std::string> g_log;
// Empties the log and returns how many of its lines report a file that was not saved.
size_t unsaved_lines(int error) {
    std::lock_guard lock(g_log_lock);
    const std::string line = std::string("FS: a file may not be saved: ") + strerror(error);
    return (size_t)std::ranges::count(std::exchange(g_log, {}), line);
}

std::string descriptor_name(int fd) {
    std::error_code error;
    return fsys::read_symlink("/proc/self/fd/" + std::to_string(fd), error).filename();
}
bool lock_is_free() {
    if (!g_lock.try_lock()) return false;
    g_lock.unlock();
    return true;
}
// Takes the error a call is to fail with.
bool fails(std::map<std::string, int> &errors, const std::string &name) {
    auto found = errors.find(name);
    if (found == errors.end()) return false;
    errno = found->second;
    errors.erase(found);
    return true;
}

// Guest addresses.
constexpr uint32_t kSendMessage = 0xF000, kGetPersistentId = 0xF100, kCallback = 0xF200;
constexpr uint32_t kQueue = 0x100, kStack = 0x200, kAsyncData = 0x300, kHandle = 0x310, kStat = 0x400;
constexpr uint32_t kPath = 0x500, kMode = 0x600, kOut = 0x700, kBuffer = 0x1000, kArena = 0x8000;
uint8_t g_memory[0x40000];

// A message queue of capacity one, which the issuing thread drains.
std::mutex g_queue_lock;
std::condition_variable g_queue_changed;
std::deque<uint32_t> g_messages;
struct Callback {
    uint32_t args[4];
    bool inline_call;
};
std::vector<Callback> g_callbacks;
int g_inline_sends = 0;
} // namespace

__thread Process *tls_process;
__thread uint8_t *ppc_mem;
thread_local const char *tls_host_function;

uint32_t Arena::alloc(uint32_t size, int32_t) {
    uint32_t addr = base;
    base += (size + 15) & ~15u;
    return addr;
}
HleFunction::HleFunction(const char *name, ppc_func_t *fn) { g_functions[name] = fn; }
uint8_t *mapped_memory(uint32_t addr, uint32_t size) {
    return uint64_t(addr) + size <= sizeof g_memory ? g_memory + addr : nullptr;
}
// The runtime's log, which several threads can write.
void log_line(const char *format, ...) {
    char line[256];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    std::lock_guard lock(g_log_lock);
    g_log.emplace_back(line);
}
std::vector<Process *> g_processes;
const std::vector<Process *> &processes() { return g_processes; }
// What an IOSU process has open through /dev/fsa.
std::vector<Process *> g_device_clients;
NandFile g_device_file;
std::vector<Process *> iosu::device_clients() { return g_device_clients; }
void ios::add_open_files(FileSync &sync) {
    if (tls_process->iosu) sync.add(g_device_file);
}
HleData::HleData(const char *, void (*)(uint32_t)) {}
uint64_t os_ticks() { return 0; }
#include "../runtime/hle_coreinit.cpp"
#include "../runtime/hle_mcp.cpp"
#include "../runtime/hle_misc.cpp"
void fatal(const char *format, ...) { throw std::runtime_error(format); }
static void stop_if_exiting() {
    if (!tls_process || !tls_process->exiting) return;
    g_lock.unlock();
    throw Exited{};
}
void sched_enter() {
    g_lock.lock();
    stop_if_exiting();
}
void sched_leave() { g_lock.unlock(); }
void sched_wait(const void *) {
    g_waits++;
    g_wake.wait(g_lock);
    stop_if_exiting();
}
void sched_notify(const void *) { g_wake.notify_all(); }
void start_system_thread(const char *, void (*body)(PPCContext *), int, uint32_t) {
    std::thread([body, process = tls_process] {
        ProcessScope scope(process);
        PPCContext context{};
        body(&context);
    }).detach();
}
extern "C" int fsync(int fd) {
    if (!lock_is_free()) g_synced_under_lock = true;
    if (g_writing) g_synced_during_write = true;
    const std::string name = descriptor_name(fd);
    g_synced.push_back(name);
    if (g_hold_sync) {
        g_sync_held = true;
        g_sync_held.notify_all();
        g_hold_sync.wait(true);
    }
    return fails(g_sync_errors, name) ? -1 : 0;
}
extern "C" int fflush(FILE *file) {
    static const auto real = (int (*)(FILE *))dlsym(RTLD_NEXT, "fflush");
    return file && fails(g_flush_errors, descriptor_name(fileno(file))) ? EOF : real(file);
}
// Ends the file even when it fails, as the host does.
extern "C" int fclose(FILE *file) {
    static const auto real = (int (*)(FILE *))dlsym(RTLD_NEXT, "fclose");
    const std::string name = descriptor_name(fileno(file));
    if (!lock_is_free()) g_closed_under_lock = true;
    g_closed.push_back(name);
    const int result = real(file);
    return fails(g_close_errors, name) ? EOF : result;
}
extern "C" int dup(int fd) noexcept {
    static const auto real = (int (*)(int))dlsym(RTLD_NEXT, "dup");
    if (!g_dup_error) return real(fd);
    errno = std::exchange(g_dup_error, 0);
    return -1;
}
namespace kernel {
bool log_enabled() { return false; }
void log(const char *, ...) {}
} // namespace kernel
uint32_t hle_address(const char *name) { return strcmp(name, "OSSendMessage") == 0 ? kSendMessage : 0; }
uint32_t loaded_library_function(const char *library, const char *name) {
    bool act = g_act_loaded && !strcmp(library, "nn_act") && !strcmp(name, "GetPersistentIdEx__Q2_2nn3actFUc");
    return act ? kGetPersistentId : 0;
}
uint64_t title_id() { return 0x000500101004a100ull; }
Nand &nand() {
    if (g_meanwhile) std::exchange(g_meanwhile, nullptr)();
    return *g_nand;
}

// Guest code: it may change every volatile register, as a call does.
uint32_t guest_call(PPCContext *c, uint32_t function, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    for (int reg = 3; reg <= 12; reg++) c->r[reg] = 0xDEAD0000 | reg;
    bool on_issuer = std::this_thread::get_id() == g_issuer;
    if (function == kGetPersistentId) return a0 == 1 ? 0x80000003 : 0;
    if (function == kCallback) {
        std::lock_guard lock(g_queue_lock);
        g_callbacks.push_back({{a0, a1, a2, a3}, on_issuer});
        g_queue_changed.notify_all();
        return 0;
    }
    if (function == kSendMessage) {
        std::unique_lock lock(g_queue_lock);
        // A blocking send to a full queue on the thread that drains it never returns.
        if (on_issuer && !g_messages.empty()) {
            g_inline_sends++;
            return 0;
        }
        g_queue_changed.wait(lock, [] { return g_messages.empty(); });
        g_messages.push_back(ld32(a1));
        g_queue_changed.notify_all();
        return 1;
    }
    throw std::runtime_error("unexpected guest call");
}

namespace {

// Calls a guest-facing function by name, as recompiled code does.
int32_t call(const char *name, std::initializer_list<uint32_t> args, uint32_t stack = 0) {
    PPCContext c{};
    c.r[1] = stack;
    int reg = 3;
    for (uint32_t arg : args) c.r[reg++] = arg;
    g_functions.at(name)(&c);
    return (int32_t)c.r[3];
}

// Runs a call on another thread of a process. Nothing comes back if the process exits meanwhile.
template<typename Body>
std::future<std::optional<int32_t>> start(Process *process, Body body) {
    return std::async(std::launch::async, [=]() -> std::optional<int32_t> {
        ProcessScope scope(process);
        try {
            return body();
        } catch (const Exited &) {
            return std::nullopt;
        }
    });
}

// Waits until a read has taken what the pipe holds.
void wait_until_read(int pipe_end) {
    int left = 1;
    while (ioctl(pipe_end, FIONREAD, &left) == 0 && left) std::this_thread::yield();
}

uint32_t text(uint32_t addr, const char *value) {
    strcpy((char *)MEM(addr), value);
    return addr;
}

void test_services() {
    memset(MEM(kOut), 0xAA, 0x24);
    CHECK(call("CMPTAcctGetProfile", {kOut}) == 0);
    CHECK(ld32(kOut) == 0x00570069 && ld32(kOut + 4) == 0x00690000);
    CHECK(ld16(kOut + 0x16) == 0xAAAA && ld32(kOut + 0x18) == 0 && ld32(kOut + 0x1C) == 1);
    CHECK(ld32(kOut + 0x20) == 0xAAAAAAAA);
    memset(MEM(kOut), 0xAA, 16);
    CHECK(call("CMPTAcctGetPcConf", {kOut}) == 0 && ld32(kOut) == 18);
    CHECK(ld64(kOut + 4) == 0 && ld32(kOut + 12) == 0xAAAAAAAA);
    CHECK(call("CMPTAcctGetPcConf", {0}) == -1 && call("CMPTAcctGetProfile", {0}) == -1);
    CHECK(call("CMPTGetDataSize", {kOut}) == 0 && ld32(kOut) == 0xC00000);
    CHECK(call("SYSGetStandardResult", {kOut, 0, 0}) == 1 && !ld32(kOut));
    CHECK(call("SYSGetStandardResult", {0, 0, 0}) == -100000);

    for (auto name : {"MCP_GetSystemVersion", "MCP_GetSysProdSettings", "MCP_GetTitleId", "MCP_GetOwnTitleInfo",
                      "MCP_GetEcoSettings"})
        CHECK(call(name, {1, 0}) == int32_t(0xFFFBFFFB));
    CHECK(call("MCP_GetSysProdSettings", {1, kOut + 4}) == int32_t(0xFFFBFFFB));
    for (auto name : {"MCP_DeviceList", "MCP_FullDeviceList"}) {
        CHECK(call(name, {1, kOut, 0, 0x31B}) == int32_t(0xFFFBFFFB));
        CHECK(call(name, {1, kOut, kBuffer, 0x31A}) == -29);
        CHECK(call(name, {1, kOut, kBuffer, 0x31B}) == 0 && ld32(kOut) == 1);
    }
    CHECK(call("MCP_TitleList", {1, kOut, 0, 0}) == 0 && ld32(kOut) == 1);
    CHECK(call("MCP_TitleListByAppType", {1, 0x9000000B, kOut, kBuffer, 0x61}) == 0 && !ld32(kOut));
    CHECK(call("MCP_GetTitleInfo", {1, 0, 0, 1, kOut}) == int32_t(0xFFFBFFFE));
    CHECK(call("MCP_GetTitleInfoByTitleAndDevice", {1, 0, 0, 1, 0, 0}) == int32_t(0xFFFBFBFB));
    CHECK(call("MCP_GetTitleInfoByTitleAndDevice", {1, 0, 0, 1, 0, kOut}) == int32_t(0xFFFBFFBD));
    CHECK(call("MCP_ChangeEcoSettings", {1, 0, UINT32_MAX, 0}) == int32_t(0xFFFBFBFB));
    CHECK(call("MCP_ChangeEcoSettings", {1, 0, 0, 0x15180}) == int32_t(0xFFFBFBFB));
    CHECK(call("MCP_InstallSetTargetUsb", {1, 9}) == 0);
    CHECK(call("MCP_GetSystemCrashLogDescription", {1, kBuffer, 0x200, 0}) == 0);
    CHECK(call("MCP_UpdateLaunchUpdater", {1}) == int32_t(0xFFFBFFFC));
    for (auto name : {"MCP_CopyTitleAbort", "MCP_DeleteTitleAbort"}) CHECK(call(name, {1}) == int32_t(0xFFFBFFB6));
}

uint32_t stat_mode() { return ld32(kStat + 4); }
uint32_t stat_size() { return ld32(kStat + 0x10); }

uint32_t open(const char *path, const char *mode) {
    CHECK(call("FSOpenFile", {1, 2, text(kPath, path), text(kMode, mode), kHandle}) == 0);
    return ld32(kHandle);
}

// A write is seen by the stat of the handle and of the path at once.
void test_stat_after_write() {
    uint32_t handle = open("/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/a.dat", "w");
    memset(MEM(kBuffer), 's', 100);
    CHECK(call("FSWriteFile", {1, 2, kBuffer, 1, 100, handle}) == 100);
    CHECK(call("FSGetStatFile", {1, 2, handle, kStat}) == 0);
    CHECK(stat_size() == 100);
    CHECK(call("FSGetStat", {1, 2, kPath, kStat}) == 0);
    CHECK(stat_size() == 100);
    CHECK(call("FSCloseFile", {1, 2, handle}) == 0);
}

// The owner may write a save but not the title's content.
void test_stat_mode() {
    CHECK(call("FSGetStat",
               {1, 2, text(kPath, "/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/a.dat"), kStat}) == 0);
    CHECK(stat_mode() == 0x644);
    uint32_t handle = open("/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/a.dat", "r");
    CHECK(call("FSGetStatFile", {1, 2, handle, kStat}) == 0);
    CHECK(stat_mode() == 0x644);
    CHECK(call("FSCloseFile", {1, 2, handle}) == 0);
    CHECK(call("FSGetStat", {1, 2, text(kPath, "/vol/content/data.bin"), kStat}) == 0);
    CHECK(stat_mode() == 0x444);
    handle = open("/vol/content/data.bin", "r");
    CHECK(call("FSGetStatFile", {1, 2, handle, kStat}) == 0);
    CHECK(stat_mode() == 0x444);
    CHECK(call("FSCloseFile", {1, 2, handle}) == 0);
}

bool wait_for(const std::function<bool()> &done) {
    std::unique_lock lock(g_queue_lock);
    return g_queue_changed.wait_for(lock, std::chrono::seconds(5), done);
}

// FSReadFileAsync(client, block, buffer, size, count, handle, flags, error mask), FSAsyncData on the stack.
int32_t read_async(uint32_t block, uint32_t handle, uint32_t callback, uint32_t queue) {
    st32(kAsyncData, callback);
    st32(kAsyncData + 4, 0x55);
    st32(kAsyncData + 8, queue);
    st32(kStack + 8, kAsyncData);
    return call("FSReadFileAsync", {1, block, kBuffer, 1, 4, handle, 0, 0}, kStack);
}

// The result comes after the call returns, from another thread, so a program can issue more
// commands than its queue holds before it drains it.
void test_async() {
    uint32_t handle = open("/vol/content/data.bin", "r");
    CHECK(read_async(0x20, handle, kCallback, 0) == 0);
    CHECK(wait_for([] { return !g_callbacks.empty(); }));
    if (!g_callbacks.empty()) {
        Callback done = g_callbacks[0];
        CHECK(!done.inline_call);
        CHECK(done.args[0] == 1 && done.args[1] == 0x20 && done.args[2] == 4 && done.args[3] == 0x55);
    }

    CHECK(read_async(0x40, handle, 0, kQueue) == 0);
    CHECK(read_async(0x60, handle, 0, kQueue) == 0);
    CHECK(g_inline_sends == 0);
    std::vector<uint32_t> blocks;
    for (int n = 0; n < 2; n++) {
        if (!wait_for([] { return !g_messages.empty(); })) break;
        std::lock_guard lock(g_queue_lock);
        uint32_t result = g_messages.front();
        g_messages.pop_front();
        g_queue_changed.notify_all();
        CHECK(ld32(result + 0x1C) == 1);
        CHECK(ld32(result + 0x24) == 4);
        blocks.push_back(ld32(result + 0x20));
    }
    CHECK((blocks == std::vector<uint32_t>{0x40, 0x60}));
    CHECK(call("FSCloseFile", {1, 2, handle}) == 0);
}

// FSIsEof(client, block, handle, error mask) is OK before the end of the file and FS_STATUS_END
// (-2) at it, with no error mask; FSIsEofAsync delivers the same status.
void test_is_eof() {
    CHECK(g_functions.count("FSIsEof") && g_functions.count("FSIsEofAsync"));
    if (!g_functions.count("FSIsEof") || !g_functions.count("FSIsEofAsync")) return;
    uint32_t handle = open("/vol/content/data.bin", "r");
    CHECK(call("FSIsEof", {1, 2, handle, 0}) == 0);
    CHECK(call("FSReadFile", {1, 2, kBuffer, 1, 12, handle}) == 12);
    CHECK(call("FSIsEof", {1, 2, handle, 0}) == -2);
    size_t callbacks = g_callbacks.size();
    st32(kAsyncData, kCallback);
    st32(kAsyncData + 4, 0x66);
    st32(kAsyncData + 8, 0);
    CHECK(call("FSIsEofAsync", {1, 0x80, handle, 0, kAsyncData}) == 0);
    CHECK(wait_for([&] { return g_callbacks.size() > callbacks; }));
    if (g_callbacks.size() > callbacks) {
        Callback done = g_callbacks[callbacks];
        CHECK(done.args[1] == 0x80 && (int32_t)done.args[2] == -2 && done.args[3] == 0x66);
    }
    CHECK(call("FSCloseFile", {1, 2, handle}) == 0);
}

// SAVEOpenFile(client, block, slot, path, mode, handle out, error mask): an account's saves are in
// its persistent ID's directory, which nn::act gives.
void test_save_account() {
    std::string user = g_nand->resolve({}, "/vol/storage_mlc01/usr/save/00050010/1004a100/user", NandIntent::Read).host;
    g_act_loaded = true;
    CHECK(call("SAVEOpenFile", {1, 2, 1, text(kPath, "slot.dat"), text(kMode, "w"), kHandle, 0}) == 0);
    CHECK(fsys::exists(user + "/80000003/slot.dat"));
    CHECK(!fsys::exists(user + "/80000001"));
    CHECK(call("FSCloseFile", {1, 2, ld32(kHandle)}) == 0);
    // No account in the slot, or no nn::act to ask.
    CHECK(call("SAVEOpenFile", {1, 2, 2, kPath, kMode, kHandle, 0}) == -6);
    g_act_loaded = false;
    CHECK(call("SAVEOpenFile", {1, 2, 1, kPath, kMode, kHandle, 0}) == -6);
    CHECK(!fsys::exists(user + "/80000001"));
    CHECK(call("SAVEOpenFile", {1, 2, 0xFF, kPath, kMode, kHandle, 0}) == 0);
    CHECK(fsys::exists(user + "/common/slot.dat"));
    CHECK(call("FSCloseFile", {1, 2, ld32(kHandle)}) == 0);
}

// The mode that decides whether a path may be written is the one the file is opened with.
void test_mode_changed_meanwhile() {
    g_meanwhile = [] { text(kMode, "w"); };
    CHECK(call("FSOpenFile", {1, 2, text(kPath, "/vol/content/data.bin"), text(kMode, "r"), kHandle}) == 0);
    CHECK(!strcmp((const char *)MEM(kMode), "w"));
    CHECK(call("FSGetStat", {1, 2, kPath, kStat}) == 0);
    CHECK(stat_size() == 12);
    CHECK(call("FSCloseFile", {1, 2, ld32(kHandle)}) == 0);

    const char *save = "/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/a.dat";
    g_meanwhile = [] { text(kMode, "w"); };
    CHECK(call("SAVEOpenFile", {1, 2, 0xFF, text(kPath, "a.dat"), text(kMode, "r"), kHandle, 0}) == 0);
    CHECK(call("FSGetStat", {1, 2, text(kPath, save), kStat}) == 0);
    CHECK(stat_size() == 100);
    CHECK(call("FSCloseFile", {1, 2, ld32(kHandle)}) == 0);

    // A mode that is not the console's opens nothing.
    CHECK(call("FSOpenFile", {1, 2, text(kPath, "/vol/content/data.bin"), text(kMode, "r,ccs=UTF-16"), kHandle}) == -9);
}

// SAVEGetSharedSaveDataPath(title ID, path, out, out size)
void test_shared_save_path() {
    CHECK(call("SAVEGetSharedSaveDataPath", {0x00050010, 0x1004a000, text(kPath, "db/FFL_ODB.dat"), kOut, 0x100}) == 0);
    CHECK(!strcmp((const char *)MEM(kOut), "/vol/storage_mlc01/usr/save/00050010/1004a000/user/common/db/FFL_ODB.dat"));
}

// Both flush calls sync what is open for writing, through FS and FSA. Files of the RAM volume have no
// storage to reach.
void test_flush_quota() {
    const std::string save = "/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/";
    FsClientState &client = fs_client();
    uint32_t written = open((save + "written.dat").c_str(), "w");
    uint32_t ram = open((save + "ram.dat").c_str(), "w");
    client.files.at(ram).ephemeral = true;
    uint32_t read = open((save + "a.dat").c_str(), "r");
    const std::string host = g_nand->resolve({}, save + "fsa.dat", NandIntent::Write).host;
    client.fsa_files[1] = {g_nand->open_file(host, "w"), true, host, false};
    client.fsa_files[2] = {g_nand->open_file(host + ".ram", "w"), true, host + ".ram", true};
    for (const char *flush : {"FSFlushQuota", "SAVEFlushQuota"}) {
        g_synced.clear();
        g_synced_under_lock = false;
        CHECK(call(flush, {1, 2, 0, 0}) == 0);
        std::ranges::sort(g_synced);
        CHECK((g_synced == std::vector<std::string>{"fsa.dat", "written.dat"}));
        CHECK(!g_synced_under_lock);
    }
    for (uint32_t handle : {written, ram, read}) CHECK(call("FSCloseFile", {1, 2, handle}) == 0);
    for (auto &[handle, file] : client.fsa_files) CHECK(file.close() == 0);
    client.fsa_files.clear();
}

constexpr int32_t kStorageFull = -12, kAccessError = -9;

// A file that does not reach storage fails the flush, and the other files are still synced.
void test_failed_flush() {
    const std::string save = "/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/";
    FsClientState &client = fs_client();
    std::vector<uint32_t> handles;
    for (const char *name : {"one.dat", "two.dat", "ram.dat"}) handles.push_back(open((save + name).c_str(), "w"));
    client.files.at(handles[2]).ephemeral = true;
    const std::string host = g_nand->resolve({}, save + "fsa.dat", NandIntent::Write).host;
    client.fsa_files[1] = {g_nand->open_file(host, "w"), true, host, false};
    const std::vector<std::string> all = {"fsa.dat", "one.dat", "two.dat"};
    const auto descriptors = [] {
        return std::distance(fsys::directory_iterator("/proc/self/fd"), fsys::directory_iterator());
    };
    const auto before = descriptors();
    for (const char *flush : {"FSFlushQuota", "SAVEFlushQuota"}) {
        for (const std::string &name : all)
            for (auto [error, status] :
                 {std::pair{EIO, kAccessError}, {ENOSPC, kStorageFull}, {EDQUOT, kStorageFull}}) {
                g_synced.clear();
                g_synced_under_lock = false;
                g_sync_errors = {{name, error}};
                CHECK(call(flush, {1, 2, 0, 0}) == status);
                std::ranges::sort(g_synced);
                CHECK(g_synced == all);
                CHECK(!g_synced_under_lock);
                CHECK(call(flush, {1, 2, 0, 0}) == 0);
            }
        // A file that cannot be reached for the sync is no success either.
        g_synced.clear();
        g_dup_error = EMFILE;
        CHECK(call(flush, {1, 2, 0, 0}) == kAccessError);
        CHECK(g_synced.size() == all.size() - 1);
        // An interrupted sync is done again.
        g_synced.clear();
        g_sync_errors = {{"one.dat", EINTR}};
        CHECK(call(flush, {1, 2, 0, 0}) == 0);
        CHECK(std::ranges::count(g_synced, "one.dat") == 2);
        // The RAM volume is not synced, so it cannot fail.
        g_sync_errors = {{"ram.dat", EIO}};
        CHECK(call(flush, {1, 2, 0, 0}) == 0);
        g_sync_errors.clear();
    }
    CHECK(descriptors() == before);
    for (uint32_t handle : handles) CHECK(call("FSCloseFile", {1, 2, handle}) == 0);
    CHECK(client.fsa_files.at(1).close() == 0);
    client.fsa_files.clear();
}

// Each step of a close can fail. The file is closed once all the same, and its handle has ended.
void test_failed_close() {
    const std::string path = "/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/closed.dat";
    const auto check = [&](int32_t status, const char *mode = "w") {
        const uint32_t handle = open(path.c_str(), mode);
        g_closed.clear();
        g_closed_under_lock = g_synced_under_lock = false;
        CHECK(call("FSCloseFile", {1, 2, handle}) == status);
        CHECK((g_closed == std::vector<std::string>{"closed.dat"}));
        CHECK(!g_closed_under_lock && !g_synced_under_lock);
        CHECK(call("FSCloseFile", {1, 2, handle}) == -6);
        CHECK(g_closed.size() == 1);
    };
    for (auto *errors : {&g_flush_errors, &g_sync_errors, &g_close_errors})
        for (auto [error, status] : {std::pair{EIO, kAccessError}, {ENOSPC, kStorageFull}}) {
            *errors = {{"closed.dat", error}};
            check(status);
            CHECK(errors->empty());
        }
    // The first failure is the one reported.
    g_sync_errors = {{"closed.dat", ENOSPC}};
    g_close_errors = {{"closed.dat", EIO}};
    check(kStorageFull);
    // A file that was only read has nothing to lose.
    g_sync_errors = {{"closed.dat", EIO}};
    check(0, "r");
    g_sync_errors.clear();
}

// FSACloseFile reports a failure too, also when another thread's read holds the close up.
void test_failed_fsa_close() {
    constexpr int32_t kFsaStorageFull = -0x3001C;
    text(kPath, "/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/fsa-closed.dat");
    const uint32_t owner = call("FSAAddClient", {});
    const auto open_fsa = [&] {
        CHECK(call("FSAOpenFile", {owner, kPath, text(kMode, "w+"), kHandle}) == 0);
        return ld32(kHandle);
    };
    for (auto [error, result] : {std::pair<int, int32_t>{EIO, kFsaAccessError}, {ENOSPC, kFsaStorageFull}}) {
        const uint32_t handle = open_fsa();
        g_sync_errors = {{"fsa-closed.dat", error}};
        g_closed.clear();
        CHECK(call("FSACloseFile", {owner, handle}) == result);
        CHECK(call("FSACloseFile", {owner, handle}) == kFsaInvalidFileHandle);
        CHECK((g_closed == std::vector<std::string>{"fsa-closed.dat"}));
    }

    const uint32_t handle = open_fsa();
    int ends[2];
    CHECK(pipe(ends) == 0);
    fclose(std::exchange(fs_client().fsa_files.at(handle).file, fdopen(ends[0], "r")));
    const std::string name = descriptor_name(ends[0]);
    g_sync_errors = {{name, EIO}};
    g_closed.clear();
    auto read = start(tls_process, [=] { return call("FSAReadFile", {owner, kBuffer, 1, 2, handle, 0}); });
    CHECK(write(ends[1], "a", 1) == 1);
    wait_until_read(ends[1]);
    auto close_file = start(tls_process, [=] { return call("FSACloseFile", {owner, handle}); });
    CHECK(close_file.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout);
    CHECK(g_closed.empty());
    sched_enter();
    CHECK(fs_client().fsa_files.contains(handle)); // An exit of the process would close it.
    sched_leave();
    CHECK(write(ends[1], "b", 1) == 1);
    CHECK(read.get() == 2);
    CHECK(close_file.get() == kFsaAccessError);
    CHECK((g_closed == std::vector<std::string>{name}));
    close(ends[1]);
    CHECK(call("FSADelClient", {owner}) == 0);
}

const std::string kSaves = "/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/";

// Another process that has files open through FS and FSA.
struct Saving {
    Process *process = [] {
        Process *created = new Process;
        created->mem = g_memory;
        return created;
    }();
    ProcessScope scope{process};
    Saving() {
        uint32_t file = 0;
        for (const char *name : {"exit-one.dat", "exit-two.dat", "exit-ram.dat"})
            file = open((kSaves + name).c_str(), "w");
        fs_client().files.at(file).ephemeral = true;
        const uint32_t owner = call("FSAAddClient", {});
        text(kPath, (kSaves + "exit-fsa.dat").c_str());
        CHECK(call("FSAOpenFile", {owner, kPath, text(kMode, "w"), kHandle}) == 0);
        g_synced.clear();
        g_closed.clear();
    }
};
const std::vector<std::string> kSynced = {"exit-fsa.dat", "exit-one.dat", "exit-two.dat"};

// A process ends with files open. Nobody is left to tell of a failure, so the log does.
void test_failed_process_end() {
    for (const std::string &name : kSynced)
        for (auto *errors : {&g_flush_errors, &g_sync_errors, &g_close_errors}) {
            Process *process;
            {
                Saving saving;
                process = saving.process;
            }
            *errors = {{name, ENOSPC}};
            unsaved_lines(ENOSPC);
            delete process;
            CHECK(errors->empty());
            CHECK(unsaved_lines(ENOSPC) == 1);
            std::ranges::sort(g_synced);
            CHECK(g_synced == kSynced);
            CHECK(g_closed.size() == 4);
        }
    Process *process = Saving().process;
    g_sync_errors = {{"exit-ram.dat", EIO}};
    unsaved_lines(EIO);
    delete process;
    CHECK(unsaved_lines(EIO) == 0);
    g_sync_errors.clear();
}

// The host program ends without closing the processes. What they have open is synced, and a failure is logged.
void test_sync_at_exit() {
    Saving saving;
    g_processes = {saving.process};
    Process client(true);
    client.mem = g_memory;
    g_device_clients = {&client};
    const std::string host = g_nand->resolve({}, kSaves + "exit-device.dat", NandIntent::Write).host;
    g_device_file = {g_nand->open_file(host, "w"), true, host, false};
    std::vector<std::string> all = kSynced;
    all.insert(all.begin(), "exit-device.dat");
    for (const std::string &name : all) {
        g_sync_errors = {{name, EIO}, {"exit-ram.dat", EIO}};
        g_synced.clear();
        g_synced_under_lock = false;
        unsaved_lines(EIO);
        sched_enter();
        sync_files_at_exit();
        CHECK(!std::async(std::launch::async, lock_is_free).get());
        sched_leave();
        CHECK(unsaved_lines(EIO) == 1);
        std::ranges::sort(g_synced);
        CHECK(g_synced == all);
        CHECK(!g_synced_under_lock);
    }
    g_sync_errors.clear();
    CHECK(g_closed.empty());
    CHECK(g_device_file.close() == 0);
    g_processes.clear();
    g_device_clients.clear();
    delete saving.process;
}

// What the player is told: each call of the listener, and what is left at the end of the run.
using Told = std::vector<std::pair<uint64_t, int>>;
Told g_told;
Told left_unsaved() {
    Told left;
    for (const auto &failure : unsaved_files().left()) left.push_back({failure.title, failure.error});
    return left;
}
constexpr uint64_t kSaver = 0x000500101004a100;

// The player hears once of saves that may be lost, whatever failed and however often, and at the end of the run
// only of those that were not written again.
void test_unsaved_warning() {
    unsaved_files().listen([](uint64_t title, int error) {
        CHECK(!std::async(std::launch::async, [] { return unsaved_files().left().empty(); }).get());
        g_told.push_back({title, error});
    });
    const auto reset = [] {
        unsaved_files().clear();
        g_told.clear();
    };
    const auto save = [](const std::string &name, const char *mode = "w") {
        const uint32_t handle = open((kSaves + name).c_str(), mode);
        call("FSWriteFile", {1, 2, kBuffer, 1, 4, handle});
        return call("FSCloseFile", {1, 2, handle});
    };
    reset();
    CHECK(save("slot1.dat") == 0 && g_told.empty() && left_unsaved().empty());

    for (const int error : {ENOSPC, EIO}) {
        // While the game runs, at each step of a close.
        for (auto *errors : {&g_flush_errors, &g_sync_errors, &g_close_errors}) {
            reset();
            *errors = {{"slot1.dat", error}};
            CHECK(save("slot1.dat") != 0);
            CHECK((g_told == Told{{kSaver, error}} && left_unsaved() == g_told));
        }
        // More failures, of this file and of others, say nothing new.
        for (const char *name : {"slot1.dat", "slot2.dat", "slot3.dat"}) {
            g_sync_errors = {{name, EROFS}};
            CHECK(save(name) != 0);
        }
        CHECK((g_told == Told{{kSaver, error}} && left_unsaved() == g_told));
        // Written again in full, all of them, they are safe.
        for (const char *name : {"slot1.dat", "slot2.dat"}) CHECK(save(name) == 0);
        CHECK((left_unsaved() == Told{{kSaver, EROFS}}));
        CHECK(save("slot3.dat") == 0 && left_unsaved().empty() && g_told.size() == 1);
        // The next failure is news.
        g_sync_errors = {{"slot1.dat", error}};
        CHECK(save("slot1.dat") != 0 && g_told.size() == 2);

        // As its process ends, with nobody left to tell.
        reset();
        Process *process = Saving().process;
        g_sync_errors = {{"exit-one.dat", error}, {"exit-two.dat", error}, {"exit-fsa.dat", error}};
        delete process;
        CHECK((g_told == Told{{kSaver, error}} && left_unsaved() == g_told));
        // As the host program ends.
        reset();
        Saving saving;
        g_processes = {saving.process};
        g_sync_errors = {{"exit-two.dat", error}};
        sched_enter();
        sync_files_at_exit();
        sched_leave();
        CHECK((g_told == Told{{kSaver, error}}));
        g_processes.clear();
        delete saving.process;
        // That the files were synced and closed after all does not bring back what was lost.
        CHECK(!left_unsaved().empty());
    }

    // A flush that works after one that failed, or a change to a part of the file, saves only what was written since.
    reset();
    const uint32_t handle = open((kSaves + "slot1.dat").c_str(), "w");
    g_sync_errors = {{"slot1.dat", EIO}};
    CHECK(call("FSFlushQuota", {1, 2, 0, 0}) != 0 && g_told.size() == 1);
    CHECK(call("FSFlushQuota", {1, 2, 0, 0}) == 0 && call("FSCloseFile", {1, 2, handle}) == 0);
    CHECK(left_unsaved().size() == 1);
    CHECK(save("slot1.dat", "r+") == 0 && left_unsaved().size() == 1);
    // The file keeps its name here when the game moves it into place.
    const auto at = [](const char *name) { return g_nand->resolve({}, kSaves + name, NandIntent::Write).host; };
    CHECK(g_nand->rename(at("slot1.dat"), at("moved.dat")));
    CHECK(save("slot1.dat") == 0 && left_unsaved().size() == 1);
    CHECK(save("moved.dat") == 0 && left_unsaved().empty());

    // Nor does an older file that the game moves over it, such as a backup. A new one written whole does.
    reset();
    CHECK(save("old.dat") == 0);
    for (const char *fresh : {"old.dat", "new.tmp"}) {
        g_sync_errors = {{"slot1.dat", EIO}};
        if (left_unsaved().empty()) CHECK(save("slot1.dat") != 0);
        g_sync_errors.clear();
        const bool whole = !strcmp(fresh, "new.tmp");
        if (whole) CHECK(save(fresh) == 0 && left_unsaved().size() == 1);
        CHECK(g_nand->rename(at(fresh), at("slot1.dat")) && left_unsaved().empty() == whole);
    }
    const auto fail = [&](const char *name) {
        const char *folder = strrchr(name, '/');
        g_sync_errors = {{folder ? folder + 1 : name, EIO}};
        CHECK(save(name) != 0);
        g_sync_errors.clear();
    };
    const auto move = [&](const char *from, const char *to) { CHECK(g_nand->rename(at(from), at(to))); };
    // One written before the failure does not, even when another failed file moved there since.
    fail("slot1.dat");
    CHECK(save("new.tmp") == 0);
    fail("slot2.dat");
    move("slot1.dat", "slot2.dat");
    move("new.tmp", "slot2.dat");
    CHECK(left_unsaved().size() == 1);
    // Nor does another file under the name of a whole one that is gone.
    reset();
    fail("slot1.dat");
    CHECK(save("new.tmp") == 0 && g_nand->remove(at("new.tmp")) && save("new.tmp", "a") == 0);
    move("new.tmp", "slot1.dat");
    CHECK(left_unsaved().size() == 1);
    // A folder takes its files along.
    reset();
    CHECK(g_nand->make_dirs(at("one")));
    fail("one/slot.dat");
    move("one", "two");
    CHECK(g_nand->make_dirs(at("one")) && save("one/slot.dat") == 0 && left_unsaved().size() == 1);
    CHECK(save("two/slot.dat") == 0 && left_unsaved().empty());
    fail("two/slot.dat");
    CHECK(save("one/slot.dat") == 0 && g_nand->remove(at("two/slot.dat")) && g_nand->remove(at("two")));
    move("one", "two");
    CHECK(left_unsaved().empty());
    // Names ignore case, also on a host whose files do.
    NandFile other{};
    other.save = kSaver;
    other.emptied = other.writable = true;
    other.host = at("slot1.dat");
    unsaved_files().failed(other, EIO);
    other.failures_before = unsaved_files().count();
    std::ranges::replace(other.host, 's', 'S');
    unsaved_files().saved(other);
    CHECK(left_unsaved().empty());
    // Another handle's write fails while this one is being opened.
    const uint64_t before = unsaved_files().count();
    FILE *opening = g_nand->open_file(at("slot1.dat"), "w");
    unsaved_files().failed(other, EIO);
    CHECK(g_nand->opened(opening, "w", at("slot1.dat"), before).close() == 0 && left_unsaved().size() == 1);

    // A write that the full disk refuses, though the sync after it works.
    reset();
    const uint32_t full = open((kSaves + "slot1.dat").c_str(), "w");
    FILE *refuses = fopen("/dev/full", "w");
    setvbuf(refuses, nullptr, _IONBF, 0);
    fclose(std::exchange(fs_client().files.at(full).file, refuses));
    CHECK(call("FSWriteFile", {1, 2, kBuffer, 1, 4, full}) == 0);
    CHECK((g_told == Told{{kSaver, ENOSPC}}));
    CHECK(call("FSCloseFile", {1, 2, full}) == 0 && left_unsaved() == g_told);

    // Other files are not saves, and one that was only read has nothing to lose.
    reset();
    const std::string tree = "/vol/storage_mlc01/";
    for (const char *other : {"usr/save/system/act", "usr/save/00050010/1004a100/meta", "usr/tmp"}) {
        CHECK(g_nand->make_dirs(g_nand->resolve({}, tree + other, NandIntent::Write).host));
        const uint32_t file = open((tree + other + "/other.dat").c_str(), "w");
        g_sync_errors = {{"other.dat", ENOSPC}};
        CHECK(call("FSCloseFile", {1, 2, file}) != 0);
    }
    g_sync_errors = {{"slot1.dat", EIO}};
    CHECK(save("slot1.dat", "r") == 0);
    g_sync_errors.clear();
    CHECK(g_told.empty() && left_unsaved().empty());
    unsaved_files().listen(nullptr);
}

void exit_process(Process *process) {
    sched_enter();
    process->exiting = true;
    sched_leave();
    sched_notify(nullptr);
}
void end_host_program() {
    sched_enter();
    sync_files_at_exit();
    sched_leave();
}

// The process exits while FSCloseFile waits for another thread's read. The file is still its own, so it is synced
// with the others and closed with them.
void test_exit_before_close() {
    Process *process = new Process;
    process->mem = g_memory;
    g_processes = {process};
    int ends[2];
    CHECK(pipe(ends) == 0);
    const std::string name = descriptor_name(ends[0]);
    const uint32_t handle = *start(process, [] { return open((kSaves + "closing.dat").c_str(), "w"); }).get();
    {
        ProcessScope scope(process);
        fclose(std::exchange(fs_client().files.at(handle).file, fdopen(ends[0], "r")));
    }
    g_synced.clear();
    g_closed.clear();
    auto read = start(process, [=] { return call("FSReadFile", {1, 2, kBuffer, 1, 2, handle}); });
    CHECK(write(ends[1], "a", 1) == 1);
    wait_until_read(ends[1]);
    g_waits = 0;
    auto close_file = start(process, [=] { return call("FSCloseFile", {1, 2, handle}); });
    while (!g_waits) std::this_thread::yield();
    // To everyone else the handle has ended.
    CHECK(start(process, [=] { return call("FSReadFile", {1, 2, kBuffer, 1, 1, handle}); }).get() == -6);
    CHECK(start(process, [=] { return call("FSSetPosFile", {1, 2, handle, 0}); }).get() == -6);
    CHECK(start(process, [=] { return call("FSCloseFile", {1, 2, handle}); }).get() == -6);
    exit_process(process);
    CHECK(!close_file.get());
    CHECK(write(ends[1], "b", 1) == 1);
    CHECK(!read.get());
    CHECK(g_synced.empty() && g_closed.empty());

    g_sync_errors = {{name, EIO}};
    unsaved_lines(EIO);
    end_host_program();
    CHECK((g_synced == std::vector<std::string>{name}));
    CHECK(unsaved_lines(EIO) == 1);
    g_processes.clear();
    delete process;
    CHECK((g_closed == std::vector<std::string>{name}));
    g_sync_errors.clear();
    close(ends[1]);
}

// The host program ends while FSCloseFile syncs the file. It waits for that sync, whose failure only the log can
// still tell.
void test_exit_during_close() {
    Process *process = new Process;
    process->mem = g_memory;
    g_processes = {process};
    const uint32_t handle = *start(process, [] { return open((kSaves + "closing.dat").c_str(), "w"); }).get();
    g_synced.clear();
    g_closed.clear();
    g_synced_under_lock = false;
    unsaved_lines(ENOSPC);
    g_sync_errors = {{"closing.dat", ENOSPC}};
    g_sync_held = false;
    g_hold_sync = true;
    auto close_file = start(process, [=] { return call("FSCloseFile", {1, 2, handle}); });
    g_sync_held.wait(false);
    CHECK(!g_synced_under_lock);
    exit_process(process);
    auto end = std::async(std::launch::async, end_host_program);
    CHECK(end.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout);
    g_hold_sync = false;
    g_hold_sync.notify_all();
    end.get();
    CHECK(unsaved_lines(ENOSPC) == 1);
    CHECK(!close_file.get());
    CHECK((g_synced == std::vector<std::string>(2, "closing.dat")));
    g_processes.clear();
    delete process;
    CHECK((g_closed == std::vector<std::string>{"closing.dat"}));
}

// A flush waits for a write that another thread has begun.
void test_flush_during_write() {
    constexpr uint32_t kSize = 0x30000; // More than a pipe holds.
    int ends[2];
    CHECK(pipe(ends) == 0);
    FILE *file = fdopen(ends[1], "w");
    setvbuf(file, nullptr, _IONBF, 0);
    uint32_t handle = open("/vol/storage_mlc01/usr/save/00050010/1004a100/user/common/a.dat", "r");
    NandFile &entry = fs_client().files.at(handle);
    fclose(std::exchange(entry.file, file));
    entry.writable = true;
    g_writing = true;
    auto write = start(tls_process, [=] { return call("FSWriteFile", {1, 2, kBuffer, 1, kSize, handle}); });
    std::vector<char> data(kSize);
    ssize_t got = read(ends[0], data.data(), 1); // The write is under way.
    CHECK(got == 1);
    auto flush = start(tls_process, [] { return call("SAVEFlushQuota", {1, 2, 0, 0}); });
    CHECK(flush.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout);
    CHECK(!g_synced_during_write);
    g_writing = false;
    for (size_t left = kSize - 1; left && got > 0; left -= size_t(got)) got = read(ends[0], data.data(), left);
    CHECK(write.get() == (int32_t)kSize);
    CHECK(flush.get() == 0);
    CHECK(call("FSCloseFile", {1, 2, handle}) == 0);
    close(ends[0]);
}

// Imports without an implementation fail when they return an FSStatus.
void test_fs_status_imports() {
    CHECK(returns_fs_status("coreinit", "FSRename"));
    CHECK(returns_fs_status("coreinit", "FSWriteFileAsync"));
    CHECK(returns_fs_status("coreinit", "FSMount"));
    CHECK(returns_fs_status("nn_save", "SAVERemove"));
    CHECK(returns_fs_status("nn_save", "SAVEOpenFileAsync"));
    CHECK(returns_fs_status("nn_save", "SAVEFlushQuotaAsync"));
    CHECK(!returns_fs_status("coreinit", "FSInit"));
    CHECK(!returns_fs_status("coreinit", "FSGetVolumeState"));
    CHECK(returns_fs_status("coreinit", "FSIsEofAsync"));
    CHECK(!returns_fs_status("nn_save", "SAVEInit"));
    CHECK(!returns_fs_status("nn_save", "SAVEGetSharedSaveDataPath"));
    CHECK(!returns_fs_status("nn_act", "FSRename"));
    CHECK(!returns_fs_status("coreinit", "OSSendMessage"));
}

// UC items: counts, pointers and sizes are the guest's, and one out of range is refused.
void test_sys_config_bounds() {
    constexpr uint32_t kItems = 0x20000, kData = 0x21000, kEnd = sizeof g_memory, kFailed = 0xFFFFFFFF;
    constexpr uint32_t kError = 0x48, kSize = 0x4C, kPointer = 0x50, kItemBytes = 0x54;
    auto item = [](uint32_t n, uint32_t data, uint32_t size) {
        const uint32_t at = kItems + n * kItemBytes;
        memset(MEM(at), 0, kItemBytes);
        text(at, "cafe.fs_test");
        st32(at + 0x44, 3);
        st32(at + kError, 0x12345678);
        st32(at + kSize, size);
        st32(at + kPointer, data);
    };
    auto error = [](uint32_t n) { return ld32(kItems + n * kItemBytes + kError); };
    st32(kData, 0xAAAAAAAA);
    item(0, kData, 4);
    CHECK(call("UCReadSysConfig", {1, 1, kItems}) == 0 && !error(0) && !ld32(kData));
    for (auto [data, size] : {std::pair{kEnd - 4, 16u}, std::pair{kData, 0x10001u}, std::pair{kData, 0xFFFFFFFFu}}) {
        for (const char *name : {"UCReadSysConfig", "UCWriteSysConfig"}) {
            item(0, data, size);
            CHECK(call(name, {1, 1, kItems}) == 0 && error(0) == kFailed);
        }
        item(0, data, size);
        item(1, kData, 4);
        CHECK(call("UCWriteSysConfig", {1, 2, kItems}) == 0 && error(0) == kFailed && !error(1));
    }
    for (const char *name : {"UCReadSysConfig", "UCWriteSysConfig", "UCDeleteSysConfig"}) {
        for (uint32_t count : {1025u, 0xFFFFFFFFu}) CHECK(call(name, {1, count, kItems}) == -1);
        CHECK(call(name, {1, 1, kEnd - 4}) == -1);
    }
}

// A listing gives each entry the mode that a stat of its path has, also for the directories of the RAM
// volume that hold the merged content and the add-on links.
void test_listing_modes(const fsys::path &root) {
    for (const char *directory : {"slc", "slccmpt", "mlc/sys", "mlc/usr"}) fsys::create_directories(root / directory);
    std::string error;
    auto fallback = std::exchange(g_nand, Nand::open(root.string(), error));
    CHECK(g_nand);
    if (g_nand) {
        for (const char *name : {"content-merge", "aoc-link"}) fsys::create_directories(root / "ram" / name);
        g_nand->set_add_on_mount("/vol/aoc0005000c10145000", "/vol/system_ram");
        const std::string volume = "/vol/aoc0005000c10145000";
        CHECK(call("FSOpenDir", {1, 2, text(kPath, volume.c_str()), kHandle}) == 0);
        const uint32_t handle = ld32(kHandle);
        std::map<std::string, uint32_t> modes;
        while (call("FSReadDir", {1, 2, handle, kBuffer}) == 0)
            modes[(const char *)MEM(kBuffer + 0x64)] = ld32(kBuffer + 4);
        CHECK(call("FSCloseDir", {1, 2, handle}) == 0);
        for (const auto &[name, mode] : modes) {
            CHECK(call("FSGetStat", {1, 2, text(kPath, (volume + "/" + name).c_str()), kStat}) == 0);
            CHECK(stat_mode() == mode);
        }
        CHECK(modes["content-merge"] == 0x444 && modes["aoc-link"] == 0x444 && modes["cache"] == 0x644);
    }
    g_nand = std::move(fallback);
}

} // namespace

int main() {
    const char *temp = getenv("TMPDIR");
    std::string pattern = std::string(temp ? temp : "/tmp") + "/fs-test-XXXXXX";
    if (!mkdtemp(pattern.data())) {
        perror("mkdtemp");
        return 2;
    }
    fsys::path vol = pattern;
    fsys::create_directories(vol / "content");
    FILE *data = fopen((vol / "content/data.bin").c_str(), "wb");
    fputs("datadatadata", data);
    fclose(data);
    fsys::create_directories(vol / "storage_mlc01/usr/save/00050010/1004a100/user/common");
    auto code = vol / "storage_mlc01/sys/title/00050010/1004a100/code";
    fsys::create_directories(code);
    std::ofstream(code / "app.xml") << "<title_id>000500101004a100</title_id>";
    g_nand = Nand::vol(vol.string());

    // Never destroyed: the FS callback thread keeps running.
    Process *process = new Process;
    process->mem = g_memory;
    process->system_arena.base = kArena;
    ProcessScope scope(process);
    g_issuer = std::this_thread::get_id();

    test_services();
    test_stat_after_write();
    test_stat_mode();
    test_async();
    test_is_eof();
    test_save_account();
    test_mode_changed_meanwhile();
    test_shared_save_path();
    test_flush_quota();
    test_failed_flush();
    test_failed_close();
    test_failed_fsa_close();
    test_failed_process_end();
    test_sync_at_exit();
    test_unsaved_warning();
    test_exit_before_close();
    test_exit_during_close();
    test_flush_during_write();
    test_fs_status_imports();
    test_sys_config_bounds();
    test_listing_modes(vol / "tree");
    fsys::remove_all(vol);
    if (g_failures) {
        fprintf(stderr, "%d checks failed\n", g_failures);
        return 1;
    }
    puts("fs_test: all checks passed");
    return 0;
}
