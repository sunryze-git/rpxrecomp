// Multi-core races on /dev/fsa and the IOS handle table (ios.cpp, ios_fsa.cpp): the three cores of a
// process share files, directories and handles, close them under each other's requests and exit with
// requests in flight. The files are in a temporary NAND, and a FIFO in it plays a slow disk that answers
// when the test says so. The invariants hold for every order the host runs the cores in, and for a
// device that does its I/O without the runtime lock. ios_test.cpp has the single-threaded rules.
#include "fs.h"
#include "ios.h"
#include "process_stubs.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdarg>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace fsys = std::filesystem;

__thread Process *tls_process;
__thread uint8_t *ppc_mem;
thread_local const char *tls_host_function;

namespace {
std::atomic<const char *> g_phase{"start"};
static_assert(std::atomic<const char *>::is_always_lock_free);
std::atomic<int> g_failures;
void failed(int line, const char *what) {
    if (g_failures++ < 20) fprintf(stderr, "fsa_race_test.cpp:%d: %s: failed: %s\n", line, g_phase.load(), what);
}
#define CHECK(condition)                                \
    do {                                                \
        if (!(condition)) failed(__LINE__, #condition); \
    } while (0)

// A deadlock or a lost completion ends here. The invariants that failed before it have been printed.
void watchdog(int) {
    const char *phase = g_phase.load();
    (void)!write(2, "fsa_race_test: stuck in ", 24);
    (void)!write(2, phase, strlen(phase));
    (void)!write(2, "\n", 1);
    _exit(1);
}

template<typename Condition>
void spin_until(Condition condition) {
    while (!condition()) std::this_thread::yield();
}

// For threads to get as far as they can while the disk is slow. Where they stop is up to the runtime: at its
// lock they are counted at once, and anywhere else this gives up soon.
template<typename Condition>
void settle(Condition condition) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    spin_until([&] { return condition() || std::chrono::steady_clock::now() > end; });
}

std::map<std::string, ppc_func_t *> &functions() {
    static std::map<std::string, ppc_func_t *> map;
    return map;
}
std::unique_ptr<Nand> g_nand;

// The runtime lock, and how many threads wait for it. A thread of a process that exited goes no further
// than the runtime: the real one jumps out of the guest code, these throw.
struct Exited {};
std::mutex g_lock;
std::atomic<int> g_blocked;
// By key, so that a notification for another key wakes nobody.
std::map<const void *, std::condition_variable_any> g_waiting;

void lock_runtime() {
    g_blocked++;
    g_lock.lock();
    g_blocked--;
}
// A host worker sees its process exit by itself and ends in its own time.
thread_local bool t_host_worker;
void stop_if_exiting() {
    if (t_host_worker || !tls_process->exiting) return;
    g_lock.unlock();
    throw Exited{};
}

// The files that the host synced, those it cannot sync, and whether it held the runtime lock meanwhile.
std::mutex g_sync_lock;
std::multiset<std::string> g_synced;
std::map<std::string, int> g_sync_errors;
bool g_synced_under_lock = false;
std::mutex g_log_lock;
std::vector<std::string> g_log;
// Empties the log and returns how many of its lines report a file that was not saved.
size_t unsaved_lines(int error) {
    std::lock_guard lock(g_log_lock);
    const std::string line = std::string("FS: a file may not be saved: ") + strerror(error);
    return (size_t)std::ranges::count(std::exchange(g_log, {}), line);
}

// A process with its own memory. Its threads end as it exits.
struct Guest {
    Process process;
    std::vector<std::thread> threads; // under the runtime lock

    Guest() {
        process.mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (process.mem == MAP_FAILED) fatal("no guest memory");
    }
    ~Guest() {
        if (!process.exiting) exit();
        munmap(process.mem, 1ull << 32);
    }
    // As kernel::exit_process ends one, whatever its threads are doing.
    void exit() {
        ProcessScope scope(&process);
        lock_runtime();
        process.exiting = true;
        ios::close_process();
        for (auto &[key, wake] : g_waiting) wake.notify_all();
        std::vector<std::thread> ending = std::move(threads);
        g_lock.unlock();
        for (std::thread &thread : ending) thread.join();
    }
    void start(std::function<void()> body) {
        // Held first: the thread may keep the lock until the caller answers it.
        std::lock_guard lock(g_lock);
        threads.emplace_back([this, body = std::move(body)] {
            ProcessScope scope(&process);
            try {
                body();
            } catch (const Exited &) {}
        });
    }
};
std::map<Process *, Guest *> g_guests; // under the runtime lock

// Runs body(core) on three cores at once.
constexpr uint32_t kCores = 3;
void on_cores(Guest &guest, const std::function<void(uint32_t)> &body) {
    std::barrier start(kCores);
    std::vector<std::thread> cores;
    for (uint32_t core = 0; core < kCores; core++)
        cores.emplace_back([&, core] {
            ProcessScope scope(&guest.process);
            start.arrive_and_wait();
            body(core);
        });
    for (std::thread &core : cores) core.join();
}

// What the callbacks of asynchronous requests got, in order. on_callback runs first, as guest code.
struct Delivery {
    uint32_t context;
    int32_t result;
};
std::mutex g_deliveries_lock;
std::condition_variable g_delivered;
std::vector<Delivery> g_deliveries;
void (*g_on_callback)(uint32_t context, int32_t result);
constexpr uint32_t kCallback = 0xCB000001;
} // namespace

extern "C" int fsync(int fd) {
    std::error_code ec;
    const std::string name = fsys::read_symlink("/proc/self/fd/" + std::to_string(fd), ec).filename();
    std::lock_guard lock(g_sync_lock);
    // Only the test that sets errors has no other core that could hold it.
    if (!g_sync_errors.empty()) {
        if (g_lock.try_lock()) g_lock.unlock();
        else g_synced_under_lock = true;
    }
    g_synced.insert(name);
    auto found = g_sync_errors.find(name);
    if (found == g_sync_errors.end()) return 0;
    errno = found->second;
    return -1;
}
HleFunction::HleFunction(const char *name, ppc_func_t *fn) { functions()[name] = fn; }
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
void fatal(const char *format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "fsa_race_test: %s: fatal: ", g_phase.load());
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    _exit(1);
}
namespace kernel {
void complete_ipc(uint32_t, uint32_t) { fatal("no request here is a message"); }
} // namespace kernel
void sched_enter() {
    lock_runtime();
    stop_if_exiting();
}
void sched_leave() { g_lock.unlock(); }
// Only the device calls these, and it holds the lock.
bool sched_unlock_raw() {
    g_lock.unlock();
    return true;
}
void sched_relock_raw(bool) { lock_runtime(); }
void sched_wait(const void *key) {
    g_waiting[key].wait(g_lock);
    stop_if_exiting();
}
void sched_notify(const void *key) {
    if (auto found = g_waiting.find(key); found != g_waiting.end()) found->second.notify_all();
}
uint64_t title_id() { return 0x0005000010145000ull; }
Nand &nand() { return *g_nand; }
constexpr uint32_t kStatSize = 0x10; // in an FSStat
void write_fs_stat(uint32_t out, const struct stat &info, bool) { st32(out + kStatSize, (uint32_t)info.st_size); }
void start_system_thread(const char *, void (*body)(PPCContext *), int, uint32_t) {
    Guest *guest = g_guests.at(tls_process);
    guest->threads.emplace_back([body, process = tls_process] {
        ProcessScope scope(process);
        PPCContext context{};
        try {
            body(&context);
        } catch (const Exited &) {}
    });
}
bool start_host_worker(const char *, void (*body)(Process *), void (*)(Process *)) {
    g_guests.at(tls_process)->threads.emplace_back([body, process = tls_process] {
        ProcessScope scope(process);
        t_host_worker = true;
        body(process);
    });
    return true;
}
uint32_t guest_call(PPCContext *, uint32_t function, uint32_t result, uint32_t context, uint32_t, uint32_t) {
    CHECK(function == kCallback);
    if (g_on_callback) g_on_callback(context, (int32_t)result);
    std::lock_guard lock(g_deliveries_lock);
    g_deliveries.push_back({context, (int32_t)result});
    g_delivered.notify_all();
    return 0;
}

namespace {

// Commands and errors of /dev/fsa (ios_fsa.cpp).
enum Command : uint32_t {
    kChangeDir = 0x05,
    kGetCwd = 0x06,
    kMakeDir = 0x07,
    kRemove = 0x08,
    kOpenDir = 0x0A,
    kReadDir = 0x0B,
    kCloseDir = 0x0D,
    kOpenFile = 0x0E,
    kReadFile = 0x0F,
    kWriteFile = 0x10,
    kGetPos = 0x11,
    kSetPos = 0x12,
    kIsEof = 0x13,
    kStatFile = 0x14,
    kCloseFile = 0x15,
    kFlushFile = 0x17,
    kGetInfo = 0x18,
    kFlushQuota = 0x1E,
};
constexpr int32_t kEndOfDir = -0x30004, kEndOfFile = -0x30005, kAlreadyExists = -0x30016, kFsaNotFound = -0x30017;
constexpr int32_t kStorageFull = -0x3001C, kInvalidFileHandle = -0x30026, kAccessError = -0x30019;
constexpr uint32_t kPathSize = 0x280, kQueryStat = 5, kEntryName = 0x64, kWithPosition = 1;
constexpr uint32_t kSlots = 96;
constexpr uint32_t kRecord = 0x100;

int32_t call(const char *name, std::initializer_list<uint32_t> args) {
    PPCContext c{};
    int reg = 3;
    for (uint32_t arg : args) c.r[reg++] = arg;
    functions().at(name)(&c);
    return (int32_t)c.r[3];
}
int32_t close_handle(int32_t handle) { return call("IOS_Close", {(uint32_t)handle}); }

// The guest memory one request at a time uses.
struct Block {
    uint32_t base;
    uint32_t request() const { return base; }
    uint32_t response() const { return base + 0x600; }
    uint32_t vectors() const { return base + 0x900; }
    uint32_t name() const { return base + 0x940; }
    uint32_t data() const { return base + 0xA00; } // 0x600 bytes

    int32_t open() const {
        strcpy(host<char>(name()), "/dev/fsa");
        return call("IOS_Open", {name(), 0});
    }
    int32_t send(int32_t client, uint32_t command) const {
        return call("IOS_Ioctl", {(uint32_t)client, command, request(), 0x520, response(), 0x293});
    }
    int32_t path(int32_t client, uint32_t command, const std::string &path, const char *mode = "") const {
        strcpy(host<char>(request() + 4), path.c_str());
        strcpy(host<char>(request() + 4 + kPathSize), mode);
        return send(client, command);
    }
    int32_t handle(int32_t client, uint32_t command, uint32_t file, uint32_t argument = 0) const {
        st32(request() + 4, file);
        st32(request() + 8, argument);
        return send(client, command);
    }
    // The handle that OpenFile or OpenDir answers, or 0.
    uint32_t opened(int32_t client, uint32_t command, const std::string &name, const char *mode = "") const {
        return path(client, command, name, mode) == 0 ? ld32(response() + 4) : 0;
    }
    int32_t stat(int32_t client, const std::string &path) const {
        strcpy(host<char>(request() + 4), path.c_str());
        st32(request() + 4 + kPathSize, kQueryStat);
        return send(client, kGetInfo);
    }
    // ReadFile or WriteFile of whole records at data(). Position -1 is where the file is.
    void prepare(uint32_t command, uint32_t file, uint32_t count, int32_t position) const {
        if (command == kReadFile) memset(MEM(data()), 0, count * kRecord);
        const uint32_t arguments[] = {
            data(), kRecord, count, (uint32_t)position, file, position < 0 ? 0 : kWithPosition};
        for (uint32_t i = 0; i < 6; i++) st32(request() + 4 + 4 * i, arguments[i]);
        const std::pair<uint32_t, uint32_t> buffers[] = {
            {request(), 0x520}, {data(), count * kRecord}, {response(), 0x293}};
        for (uint32_t i = 0; i < 3; i++) {
            st32(vectors() + 12 * i, buffers[i].first);
            st32(vectors() + 12 * i + 4, buffers[i].second);
        }
    }
    int32_t transfer(int32_t client, uint32_t command, uint32_t file, uint32_t count = 1, int32_t position = -1) const {
        prepare(command, file, count, position);
        const uint32_t in = command == kWriteFile ? 2 : 1;
        return call("IOS_Ioctlv", {(uint32_t)client, command, in, 3 - in, vectors()});
    }
    int32_t handle_async(int32_t client, uint32_t command, uint32_t file, uint32_t context) const {
        st32(request() + 4, file);
        return call("IOS_IoctlAsync",
                    {(uint32_t)client, command, request(), 0x520, response(), 0x293, kCallback, context});
    }
    int32_t read_async(int32_t client, uint32_t file, int32_t position, uint32_t context) const {
        prepare(kReadFile, file, 1, position);
        return call("IOS_IoctlvAsync", {(uint32_t)client, kReadFile, 1, 2, vectors(), kCallback, context});
    }
};
Block core_block(uint32_t core) { return {0x10000000 + core * 0x1000}; }
Block async_block(uint32_t context) { return {0x20000000 + context * 0x1000}; }

// A record says in every word whose it is, so a torn or mixed one shows.
void fill(void *out, uint32_t id) {
    for (uint32_t i = 0; i < kRecord / 4; i++) {
        const uint32_t word = id * 0x100 + i;
        memcpy((char *)out + 4 * i, &word, 4);
    }
}
// The record's ID, or -1 for one that is not whole.
int64_t record_id(const void *data) {
    uint32_t id;
    memcpy(&id, data, 4);
    id /= 0x100;
    char expected[kRecord];
    fill(expected, id);
    return memcmp(data, expected, kRecord) == 0 ? id : -1;
}

fsys::path g_root;
const std::string kVolume = "/vol/storage_mlc01/";
fsys::path on_host(const std::string &name) { return g_root / "mlc" / name; }
std::string slurp(const fsys::path &path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), {});
}
std::vector<int64_t> records(const fsys::path &path) {
    const std::string bytes = slurp(path);
    CHECK(bytes.size() % kRecord == 0);
    std::vector<int64_t> ids;
    for (size_t at = 0; at + kRecord <= bytes.size(); at += kRecord) ids.push_back(record_id(bytes.data() + at));
    return ids;
}
void write_records(const fsys::path &path, uint32_t count) {
    std::string bytes(count * kRecord, 0);
    for (uint32_t i = 0; i < count; i++) fill(bytes.data() + i * kRecord, i);
    std::ofstream(path, std::ios::binary) << bytes;
}

size_t open_descriptors() {
    size_t count = 0;
    for ([[maybe_unused]] const auto &entry : fsys::directory_iterator("/proc/self/fd")) count++;
    return count;
}

// A guest for one test, which must leave no host file open.
struct Session {
    const size_t descriptors = open_descriptors();
    std::unique_ptr<Guest> guest = std::make_unique<Guest>();
    std::unique_ptr<ProcessScope> scope;

    explicit Session(const char *phase) {
        g_phase = phase;
        {
            std::lock_guard lock(g_lock);
            g_guests[&guest->process] = guest.get();
        }
        std::lock_guard lock(g_deliveries_lock);
        g_deliveries.clear();
        g_on_callback = nullptr;
        scope = std::make_unique<ProcessScope>(&guest->process);
    }
    ~Session() {
        scope.reset();
        if (!guest->process.exiting) guest->exit();
        {
            std::lock_guard lock(g_lock);
            g_guests.erase(&guest->process);
        }
        // The exit closes the files. Freeing the process would too, and hide one it forgot.
        CHECK(open_descriptors() == descriptors);
        guest.reset();
    }
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;
};

// Takes the deliveries of every request sent so far. The queue is in order, so they come before that of a
// last request, and so does anything delivered twice.
std::vector<Delivery> drain() {
    constexpr uint32_t kLast = 0xFFFFFFFF;
    CHECK(call("IOS_IoctlAsync", {0, kGetCwd, 0, 0, 0, 0, kCallback, kLast}) == 0);
    std::unique_lock lock(g_deliveries_lock);
    auto last = g_deliveries.end();
    g_delivered.wait(lock, [&] {
        last = std::ranges::find(g_deliveries, kLast, &Delivery::context);
        return last != g_deliveries.end();
    });
    std::vector<Delivery> taken(g_deliveries.begin(), last);
    g_deliveries.erase(g_deliveries.begin(), last + 1);
    return taken;
}

// Files of each core's own, a file all write at places of their own, and one they share the handle and so
// the position of.
void test_files() {
    Session session("files");
    constexpr uint32_t kRounds = 16, kRecords = 4, kFixed = 6;
    const std::string directory = kVolume + "files/";
    fsys::create_directories(on_host("files/scan"));
    for (uint32_t i = 0; i < kFixed; i++) write_records(on_host("files/scan/fixed" + std::to_string(i)), i + 1);
    for (uint32_t core = 0; core < kCores; core++) write_records(on_host("files/own" + std::to_string(core)), 1);
    const Block main = core_block(kCores);
    const int32_t shared = main.open();
    const uint32_t log = main.opened(shared, kOpenFile, directory + "log", "w");
    const uint32_t places = main.opened(shared, kOpenFile, directory + "places", "w");
    CHECK(shared > 0 && log && places);

    on_cores(*session.guest, [&](uint32_t core) {
        const Block b = core_block(core);
        const int32_t client = b.open();
        const std::string own = directory + "own" + std::to_string(core);
        for (uint32_t round = 0; round < kRounds; round++) {
            const uint32_t first = (core * kRounds + round) * kRecords;
            const uint32_t file = b.opened(client, kOpenFile, own, "w+");
            CHECK(file);
            for (uint32_t i = 0; i < kRecords; i++) {
                fill(MEM(b.data()), first + i);
                CHECK(b.transfer(client, kWriteFile, file) == 1);
                CHECK(b.transfer(shared, kWriteFile, log) == 1);
                CHECK(b.transfer(shared, kWriteFile, places, 1, (first + i) * kRecord) == 1);
            }
            CHECK(b.handle(client, kGetPos, file) == 0 && ld32(b.response() + 4) == kRecords * kRecord);
            CHECK(b.handle(client, kIsEof, file) == kEndOfFile);
            CHECK(b.handle(client, kStatFile, file) == 0 && ld32(b.response() + 4 + kStatSize) == kRecords * kRecord);
            CHECK(b.handle(client, kSetPos, file, kRecord) == 0);
            for (uint32_t i = 1; i < kRecords; i++) {
                CHECK(b.transfer(client, kReadFile, file) == 1 && record_id(MEM(b.data())) == first + i);
            }
            CHECK(b.handle(client, kFlushFile, file) == 0);
            CHECK(b.send(client, kFlushQuota) == 0);
            CHECK(b.handle(client, kCloseFile, file) == 0);

            // Another core may be anywhere in its file, but not within a record.
            CHECK(b.stat(client, directory + "own" + std::to_string((core + 1) % kCores)) == 0);
            const uint32_t size = ld32(b.response() + 4 + kStatSize);
            CHECK(size % kRecord == 0 && size <= kRecords * kRecord);

            // Entries that stay are listed once each while others come and go.
            const std::string passing = directory + "scan/passing" + std::to_string(core);
            CHECK(b.path(client, kMakeDir, passing) == 0);
            const uint32_t scan = b.opened(client, kOpenDir, directory + "scan");
            CHECK(scan);
            std::multiset<std::string> fixed;
            int32_t result;
            while ((result = b.handle(client, kReadDir, scan)) == 0) {
                const std::string name = host<char>(b.response() + 4 + kEntryName);
                if (!name.starts_with("fixed")) continue;
                fixed.insert(name);
                CHECK(ld32(b.response() + 4 + kStatSize) == (name.back() - '0' + 1) * kRecord);
            }
            CHECK(result == kEndOfDir);
            CHECK(fixed.size() == kFixed && std::set(fixed.begin(), fixed.end()).size() == kFixed);
            CHECK(b.handle(client, kCloseDir, scan) == 0);
            CHECK(b.path(client, kRemove, passing) == 0);
        }
        CHECK(close_handle(client) == 0);
    });
    CHECK(close_handle(shared) == 0);

    constexpr uint32_t kTotal = kCores * kRounds * kRecords;
    const std::vector<int64_t> placed = records(on_host("files/places"));
    CHECK(placed.size() == kTotal);
    for (size_t i = 0; i < placed.size(); i++) CHECK(placed[i] == (int64_t)i);
    const std::vector<int64_t> logged = records(on_host("files/log"));
    CHECK(logged.size() == kTotal);
    CHECK(std::set(logged.begin(), logged.end()) == std::set(placed.begin(), placed.end()));
    // Each core's own records keep their order in the shared file.
    std::array<int64_t, kCores> last;
    last.fill(-1);
    for (int64_t id : logged) {
        if (id < 0 || id >= kTotal) continue;
        int64_t &before = last[id / (kRounds * kRecords)];
        CHECK(id > before);
        before = id;
    }
}

// One directory handle read by all cores gives each entry to one of them, and of the cores that make or
// remove the same directory one succeeds.
void test_one_winner() {
    Session session("one winner");
    constexpr uint32_t kEntries = 60, kRounds = 100;
    const std::string directory = kVolume + "winner/";
    fsys::create_directories(on_host("winner/list"));
    for (uint32_t i = 0; i < kEntries; i++) std::ofstream(on_host("winner/list/" + std::to_string(i)));
    const Block main = core_block(kCores);
    const int32_t client = main.open();
    const uint32_t list = main.opened(client, kOpenDir, directory + "list");
    CHECK(list);
    std::array<std::vector<std::string>, kCores> seen;
    std::array<std::array<int32_t, kCores>, kRounds> made, removed;
    std::barrier step(kCores);
    on_cores(*session.guest, [&](uint32_t core) {
        const Block b = core_block(core);
        while (b.handle(client, kReadDir, list) == 0) seen[core].push_back(host<char>(b.response() + 4 + kEntryName));
        for (uint32_t round = 0; round < kRounds; round++) {
            step.arrive_and_wait();
            made[round][core] = b.path(client, kMakeDir, directory + "same");
            step.arrive_and_wait();
            removed[round][core] = b.path(client, kRemove, directory + "same");
        }
    });
    std::multiset<std::string> all;
    for (const auto &names : seen) all.insert(names.begin(), names.end());
    CHECK(all.size() == kEntries && std::set(all.begin(), all.end()).size() == kEntries);
    for (uint32_t round = 0; round < kRounds; round++) {
        CHECK(std::ranges::count(made[round], 0) == 1);
        CHECK(std::ranges::count(made[round], kAlreadyExists) == kCores - 1);
        CHECK(std::ranges::count(removed[round], 0) == 1);
        CHECK(std::ranges::count(removed[round], kFsaNotFound) == kCores - 1);
    }
    CHECK(close_handle(client) == 0);
}

// Handles opened, used and closed as fast as the cores can: no two live ones share a slot or a client, and
// a closed one stays dead when its slot is used again.
void test_handle_reuse() {
    Session session("handle reuse");
    constexpr uint32_t kRounds = 1500;
    for (uint32_t core = 0; core < kCores; core++) fsys::create_directories(on_host("cwd/" + std::to_string(core)));
    std::array<std::atomic<int32_t>, kSlots> live{};
    std::array<std::atomic<int32_t>, kCores> closed{};
    on_cores(*session.guest, [&](uint32_t core) {
        const Block b = core_block(core);
        const std::string cwd = kVolume + "cwd/" + std::to_string(core);
        for (uint32_t round = 0; round < kRounds; round++) {
            const int32_t handle = b.open();
            const uint32_t slot = handle & 0xFFF;
            CHECK(handle > 0 && slot < kSlots);
            if (handle <= 0 || slot >= kSlots) return;
            CHECK(live[slot].exchange(handle) == 0);
            CHECK(b.path(handle, kChangeDir, cwd) == 0);
            if (const int32_t stale = closed[(core + 1) % kCores]) {
                CHECK(b.send(stale, kGetCwd) == ios::kNotFound);
                CHECK(close_handle(stale) == ios::kNotFound);
            }
            CHECK(b.send(handle, kGetCwd) == 0 && cwd + "/" == host<char>(b.response() + 4));
            CHECK(live[slot].exchange(0) == handle);
            CHECK(close_handle(handle) == 0);
            closed[core] = handle;
        }
    });
}

// Of the cores that close one handle, one does. Cores that open until none is left get every slot once.
void test_close_and_quota() {
    Session session("close and quota");
    constexpr uint32_t kRounds = 300;
    std::array<int32_t, kRounds> handles{};
    std::array<std::array<int32_t, kCores>, kRounds> results;
    std::array<std::vector<int32_t>, kCores> held;
    std::barrier step(kCores);
    on_cores(*session.guest, [&](uint32_t core) {
        const Block b = core_block(core);
        for (uint32_t round = 0; round < kRounds; round++) {
            if (core == 0) handles[round] = b.open();
            step.arrive_and_wait();
            results[round][core] = close_handle(handles[round]);
            step.arrive_and_wait();
        }
        for (uint32_t pass = 0; pass < 2; pass++) {
            int32_t handle;
            while ((handle = b.open()) > 0) held[core].push_back(handle);
            CHECK(handle == ios::kQuota);
            step.arrive_and_wait();
            if (core == 0) {
                std::set<int32_t> slots;
                size_t count = 0;
                for (const auto &list : held) {
                    count += list.size();
                    for (int32_t open : list) slots.insert(open & 0xFFF);
                }
                CHECK(count == kSlots && slots.size() == kSlots);
            }
            step.arrive_and_wait();
            for (int32_t open : held[core]) CHECK(close_handle(open) == 0);
            held[core].clear();
            step.arrive_and_wait();
        }
    });
    for (const auto &round : results)
        CHECK(std::ranges::count(round, 0) == 1 && std::ranges::count(round, ios::kNotFound) == kCores - 1);
}

// Asynchronous reads from two cores while the third closes the client. Every request is answered once,
// in its core's order: with its record while the client is open and with "not found" from then on.
constexpr uint32_t kReads = 12, kChained = 0x800;
std::atomic<int32_t> g_async_client;
std::atomic<uint32_t> g_async_file;
void test_async_close() {
    Session session("async close");
    constexpr uint32_t kRounds = 60, kPerRound = 2 * kReads;
    write_records(on_host("async"), kPerRound);
    g_on_callback = [](uint32_t context, int32_t result) {
        if (context == 0xFFFFFFFF) return;
        if (result == 1) CHECK(record_id(MEM(async_block(context).data())) == (context & 0xFF));
        else CHECK(result == ios::kNotFound);
        // A callback may send the next request itself.
        if (context < kChained && context % 4 == 0) {
            const uint32_t next = context | kChained;
            CHECK(async_block(next).read_async(g_async_client, g_async_file, (next & 0xFF) * kRecord, next) == 0);
        }
    };
    for (uint32_t round = 0; round < kRounds; round++) {
        const Block main = core_block(kCores);
        const int32_t client = main.open();
        g_async_client = client;
        g_async_file = main.opened(client, kOpenFile, kVolume + "async", "r");
        CHECK(g_async_file);
        const uint32_t threshold = std::max(2u, round % (kPerRound - 2));
        std::atomic<uint32_t> sent = 0;
        std::barrier closed(kCores);
        on_cores(*session.guest, [&](uint32_t core) {
            if (core == 2) {
                // The close comes a little later in each round.
                spin_until([&] { return sent >= threshold; });
                CHECK(close_handle(client) == 0);
                closed.arrive_and_wait();
                return;
            }
            const auto send = [&](uint32_t i) {
                const uint32_t context = core * kReads + i;
                CHECK(async_block(context).read_async(client, g_async_file, context * kRecord, context) == 0);
                sent++;
            };
            for (uint32_t i = 0; i < kReads - 1; i++) send(i);
            closed.arrive_and_wait();
            send(kReads - 1);
        });
        // The first drain can come before the callbacks' own requests, which the second follows.
        std::vector<Delivery> got = drain();
        for (const Delivery &delivery : drain()) got.push_back(delivery);
        std::map<uint32_t, uint32_t> times;
        std::array<uint32_t, 2> next{};
        std::array<bool, 2> dead{};
        uint32_t succeeded = 0;
        for (const auto &[context, result] : got) {
            times[context]++;
            if (context >= kPerRound) continue;
            if (result == 1) succeeded++;
            const uint32_t core = context / kReads;
            CHECK(context % kReads == next[core]++);
            if (dead[core]) CHECK(result == ios::kNotFound);
            dead[core] = result < 0;
        }
        CHECK(succeeded >= threshold);
        CHECK(dead[0] && dead[1]);
        CHECK(times.size() == kPerRound + kPerRound / 4);
        for (uint32_t i = 0; i < kPerRound; i++) {
            CHECK(times[i] == 1);
            if (i % 4 == 0) CHECK(times[i | kChained] == 1);
        }
    }
}

// A process ends while its cores write, read and hold files, as another one works on. What the writes
// answered for is in the files, nothing stays open and the other process notices nothing.
void test_exit() {
    constexpr uint32_t kRounds = 10;
    for (uint32_t round = 0; round < kRounds; round++) {
        Session survivor("exit");
        const Block main = core_block(kCores);
        const int32_t kept = main.open();
        write_records(on_host("kept"), 4);
        const uint32_t kept_file = main.opened(kept, kOpenFile, kVolume + "kept", "r");
        CHECK(kept_file);
        std::array<std::atomic<uint32_t>, kCores> written{};
        std::array<int32_t, kCores> clients{};
        std::atomic<bool> done = false;
        std::thread other([&] {
            ProcessScope scope(&survivor.guest->process);
            const Block b = core_block(0);
            for (uint32_t i = 0; !done; i++) {
                CHECK(b.transfer(kept, kReadFile, kept_file, 1, i % 4 * kRecord) == 1);
                CHECK(record_id(MEM(b.data())) == i % 4);
            }
        });
        {
            Session dying("exit");
            Guest &guest = *dying.guest;
            for (uint32_t core = 0; core < kCores; core++) {
                guest.start([&, core] {
                    const Block b = core_block(core);
                    const std::string path = kVolume + "exit" + std::to_string(core);
                    const int32_t client = clients[core] = b.open();
                    const uint32_t file = b.opened(client, kOpenFile, path, "w+");
                    CHECK(file && b.opened(client, kOpenDir, kVolume + "cwd"));
                    // The end is for a host lock that lets these pass the exit again and again.
                    for (uint32_t i = 0; i < 1000; i++) {
                        fill(MEM(b.data()), i);
                        CHECK(b.transfer(client, kWriteFile, file) == 1);
                        written[core]++;
                        const Block read = async_block(core * 64 + i % 64);
                        CHECK(read.read_async(client, file, i * kRecord, i) == 0);
                    }
                });
            }
            for (const auto &count : written) spin_until([&] { return count > round * 4; });
            guest.exit();
            for (uint32_t core = 0; core < kCores; core++) {
                const std::vector<int64_t> stored = records(on_host("exit" + std::to_string(core)));
                // The exit may come between a write and its answer.
                CHECK(stored.size() == written[core] || stored.size() == written[core] + 1);
                for (size_t i = 0; i < stored.size(); i++) CHECK(stored[i] == (int64_t)i);
            }
        }
        done = true;
        other.join();
        // The next process does not get to the old one's handles, though its own use the same slots.
        Session next("after exit");
        const int32_t reopened[] = {main.open(), main.open(), main.open()};
        for (int32_t stale : clients) {
            CHECK((stale & 0xFFF) < kCores);
            CHECK(main.send(stale, kGetCwd) == ios::kNotFound);
        }
        for (int32_t handle : reopened) CHECK(main.send(handle, kGetCwd) == 0);
    }
}

using Names = std::multiset<std::string>;
Names take_synced() {
    std::lock_guard lock(g_sync_lock);
    return std::exchange(g_synced, {});
}
void fail_syncs(std::map<std::string, int> errors) {
    std::lock_guard lock(g_sync_lock);
    g_synced.clear();
    g_synced_under_lock = false;
    g_sync_errors = std::move(errors);
}

// The host cannot sync a file. Its flush, the quota's and its close say so, whether the worker does them or the
// caller. The other files are still synced, and the handle has ended.
void test_failed_sync() {
    for (const bool async : {false, true})
        for (auto [error, result] : {std::pair{EIO, kAccessError}, {ENOSPC, kStorageFull}}) {
            Session session("failed sync");
            session.guest->process.iosu = !async;
            const Block b = core_block(0);
            const int32_t client = b.open();
            std::map<std::string, uint32_t> files;
            for (const char *name : {"good1", "bad", "good2"})
                CHECK(files[name] = b.opened(client, kOpenFile, kVolume + name, "w"));
            // Only IOSU, whose requests are answered at once, sees the RAM volume.
            if (!async) CHECK(files["ram"] = b.opened(client, kOpenFile, "/vol/system_ram/ram", "w"));
            const auto run = [&](uint32_t command, uint32_t file) {
                if (!async) return b.handle(client, command, file);
                CHECK(b.handle_async(client, command, file, 1) == 0);
                const std::vector<Delivery> got = drain();
                CHECK(got.size() == 1);
                return got.empty() ? 0 : got[0].result;
            };
            fail_syncs({{"bad", error}, {"ram", error}});
            CHECK(run(kFlushFile, files["bad"]) == result);
            CHECK(run(kFlushFile, files["good1"]) == 0);
            CHECK((take_synced() == Names{"bad", "good1"}));
            CHECK(run(kFlushQuota, 0) == result);
            CHECK((take_synced() == Names{"bad", "good1", "good2"}));
            const size_t descriptors = open_descriptors();
            CHECK(run(kCloseFile, files["bad"]) == result);
            CHECK(open_descriptors() == descriptors - 1);
            CHECK(run(kCloseFile, files["bad"]) == kInvalidFileHandle);
            CHECK((take_synced() == Names{"bad"}));
            CHECK(run(kFlushQuota, 0) == 0);
            files.erase("bad");
            for (const auto &[name, file] : files) CHECK(run(kCloseFile, file) == 0);
            CHECK(close_handle(client) == 0);
            std::lock_guard lock(g_sync_lock);
            CHECK(!async || !g_synced_under_lock);
            g_sync_errors.clear();
        }
}

// The write end of a FIFO that the guest reads.
struct SlowFile {
    int fd = -1;
    explicit SlowFile(const std::string &name) : path(on_host(name)) {
        fsys::remove(path);
        if (mkfifo(path.c_str(), 0600) != 0) fatal("no FIFO");
    }
    // Lets the guest's open return.
    void connect() {
        fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
        if (fd < 0) fatal("open FIFO");
    }
    void send(uint32_t id) const {
        char record[kRecord];
        fill(record, id);
        CHECK(write(fd, record, kRecord) == (ssize_t)kRecord);
    }
    // Waits until the reader has taken what was sent, and so waits for the rest.
    void wait_read() const {
        int left = 1;
        spin_until([&] {
            if (ioctl(fd, FIONREAD, &left) != 0) fatal("ioctl FIONREAD");
            return left == 0;
        });
    }
    ~SlowFile() {
        if (fd >= 0) close(fd);
        fsys::remove(path);
    }
    const fsys::path path;
};

// A client closes, or its process exits, with files open that the host cannot sync. The log says so, and the close
// answers success, as coreinit would stop the title. The other files are still synced and all are closed.
void test_failed_client_close() {
    enum Way { kCaller, kWorker, kExit };
    for (const Way way : {kCaller, kWorker, kExit})
        for (const int error : {EIO, ENOSPC}) {
            Session session("failed client close");
            session.guest->process.iosu = way == kCaller;
            const Block b = core_block(0);
            const size_t descriptors = open_descriptors();
            const int32_t client = b.open();
            for (const char *name : {"good1", "bad", "good2"}) CHECK(b.opened(client, kOpenFile, kVolume + name, "w"));
            // Only IOSU, whose requests are answered at once, sees the RAM volume.
            if (way == kCaller) CHECK(b.opened(client, kOpenFile, "/vol/system_ram/ram", "w"));
            CHECK(b.opened(client, kOpenDir, kVolume + "cwd"));
            fail_syncs({{"bad", error}, {"ram", error}});
            unsaved_lines(error);
            if (way == kExit) {
                session.guest->exit();
            } else {
                // A close behind another request is the worker's, here one that waits for the disk meanwhile.
                std::optional<SlowFile> slow;
                std::thread disk;
                if (way == kWorker) {
                    slow.emplace("slow");
                    slow->fd = open(slow->path.c_str(), O_RDWR | O_CLOEXEC);
                    const uint32_t file = b.opened(client, kOpenFile, kVolume + "slow", "r");
                    CHECK(file && async_block(0).read_async(client, file, 0, 0) == 0);
                    disk = std::thread([&] {
                        settle([] { return false; });
                        slow->send(1);
                    });
                }
                CHECK(close_handle(client) == 0);
                if (way == kWorker) disk.join();
                slow.reset();
                CHECK(open_descriptors() == descriptors);
                CHECK(close_handle(client) == ios::kNotFound);
            }
            CHECK((take_synced() == Names{"bad", "good1", "good2"}));
            CHECK(unsaved_lines(error) == 1);
            fail_syncs({});
            if (way == kWorker) drain();
        }
}

// The same with a save, and with a disk that refuses a write or more room: what is left to warn of names the title.
void test_unsaved() {
    const std::string saves = "usr/save/00050000/10101000/user/80000001/";
    fsys::create_directories(on_host(saves));
    fsys::create_symlink("/dev/full", on_host(saves + "full"));
    const auto left = [](int error) {
        const auto failures = unsaved_files().left();
        unsaved_files().clear();
        return failures.size() == 1 && failures[0].title == 0x0005000010101000 && failures[0].error == error;
    };
    for (const bool exits : {false, true}) {
        Session session("unsaved");
        session.guest->process.iosu = !exits;
        const Block b = core_block(0);
        unsaved_files().clear();
        const int32_t client = b.open();
        const uint32_t full = b.opened(client, kOpenFile, kVolume + saves + "full", "w");
        CHECK(full && b.transfer(client, kWriteFile, full, 1) < 0);
        CHECK(left(ENOSPC));
        st32(b.request() + 4, 1);
        st32(b.request() + 8, 16);
        st32(b.request() + 0xC, full);
        CHECK(b.send(client, 0x19) < 0 && left(EINVAL)); // AppendFile, which a device refuses
        for (const int error : {ENOSPC, EIO}) {
            const int32_t closing = exits && error == EIO ? client : b.open();
            CHECK(b.opened(closing, kOpenFile, kVolume + saves + "save", "w"));
            fail_syncs({{"save", error}});
            if (closing == client) session.guest->exit();
            else CHECK(close_handle(closing) == 0);
            CHECK(left(error));
        }
        fail_syncs({});
        take_synced();
        unsaved_lines(ENOSPC);
    }
}

// The files of a process that is not closed can be synced without the runtime lock. They stay open.
void test_sync_open_files() {
    Session session("sync open files");
    session.guest->process.iosu = true;
    const Block b = core_block(0);
    const int32_t client = b.open(), other = b.open();
    write_records(on_host("read"), 1);
    const uint32_t bad = b.opened(client, kOpenFile, kVolume + "bad", "w");
    CHECK(bad && b.opened(other, kOpenFile, kVolume + "good", "w"));
    CHECK(b.opened(client, kOpenFile, kVolume + "read", "r"));
    CHECK(b.opened(client, kOpenFile, "/vol/system_ram/ram", "w"));
    fail_syncs({{"bad", EIO}, {"ram", EIO}, {"read", EIO}});
    const size_t descriptors = open_descriptors();
    FileSync sync;
    sched_enter();
    ios::add_open_files(sync);
    sched_leave();
    CHECK(sync.run() == EIO);
    CHECK((take_synced() == Names{"bad", "good"}));
    CHECK(open_descriptors() == descriptors);
    fail_syncs({});
    CHECK(b.handle(client, kCloseFile, bad) == 0);
    CHECK(close_handle(client) == 0 && close_handle(other) == 0);
}

// A core waits for a slow disk, first in an open and then in the middle of a read. Meanwhile the others
// send requests, and one closes the client that reads.
void test_slow_disk() {
    Session session("slow disk");
    write_records(on_host("fast"), 8);
    const Block main = core_block(kCores);
    const int32_t client = main.open(), other = main.open();
    const uint32_t fast = main.opened(other, kOpenFile, kVolume + "fast", "r");
    CHECK(fast);
    SlowFile slow("slow");
    std::atomic<int> finished = 0;
    // Until each of the others waits for the runtime lock or is done.
    const auto others_wait = [&] { settle([&] { return finished + g_blocked >= 2; }); };
    std::barrier opened(kCores + 1), reading(kCores);
    std::thread cores([&] {
        on_cores(*session.guest, [&](uint32_t core) {
            const Block b = core_block(core);
            if (core == 0) {
                const uint32_t file = b.opened(client, kOpenFile, kVolume + "slow", "r");
                CHECK(file);
                opened.arrive_and_wait();
                CHECK(b.transfer(client, kReadFile, file, 2) == 2);
                CHECK(record_id(MEM(b.data())) == 70 && record_id(MEM(b.data() + kRecord)) == 71);
                return;
            }
            CHECK(b.stat(other, kVolume + "fast") == 0 && ld32(b.response() + 4 + kStatSize) == 8 * kRecord);
            finished++;
            opened.arrive_and_wait();
            reading.arrive_and_wait();
            if (core == 1) {
                CHECK(close_handle(client) == 0);
                CHECK(b.send(client, kGetCwd) == ios::kNotFound);
            } else {
                for (uint32_t i = 0; i < 8; i++) CHECK(async_block(i).read_async(other, fast, i * kRecord, i) == 0);
            }
            finished++;
        });
    });
    others_wait();
    slow.connect();
    opened.arrive_and_wait();
    slow.send(70);
    slow.wait_read();
    finished = 0;
    reading.arrive_and_wait();
    others_wait();
    slow.send(71);
    cores.join();
    const std::vector<Delivery> got = drain();
    CHECK(got.size() == 8);
    for (uint32_t i = 0; i < got.size(); i++) {
        CHECK(got[i].context == i && got[i].result == 1);
        CHECK(record_id(MEM(async_block(i).data())) == i);
    }
}

// The process exits while a read waits for the slow disk.
void test_exit_on_slow_disk() {
    Session session("exit on slow disk");
    SlowFile slow("slow");
    std::atomic<int32_t> moved = 0;
    session.guest->start([&] {
        const Block b = core_block(0);
        const int32_t client = b.open();
        const uint32_t file = b.opened(client, kOpenFile, kVolume + "slow", "r");
        moved = b.transfer(client, kReadFile, file, 2);
        CHECK(record_id(MEM(b.data())) == 80 && record_id(MEM(b.data() + kRecord)) == 81);
    });
    slow.connect();
    slow.send(80);
    slow.wait_read();
    std::atomic<bool> exited = false;
    std::thread exit([&] {
        session.guest->exit();
        exited = true;
    });
    settle([&] { return g_blocked > 0 || exited; });
    slow.send(81);
    exit.join();
    CHECK(moved == 2);
}

} // namespace

int main() {
    const char *temp = getenv("TMPDIR");
    std::string pattern = std::string(temp ? temp : "/tmp") + "/fsa-race-test-XXXXXX";
    if (!mkdtemp(pattern.data())) fatal("no temporary directory");
    g_root = pattern;

    fflush(stdout);
    fflush(stderr);
    const pid_t child = fork();
    if (child < 0) {
        std::error_code ec;
        fsys::remove_all(g_root, ec);
        fatal("fork failed");
    }
    if (child > 0) {
        int status = 0;
        pid_t waited;
        do {
            waited = waitpid(child, &status, 0);
        } while (waited < 0 && errno == EINTR);
        std::error_code ec;
        fsys::remove_all(g_root, ec);
        if (waited != child) return 1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    }

    signal(SIGALRM, watchdog);
    signal(SIGPIPE, SIG_IGN);
    alarm(30);
    fsys::create_directories(g_root / "mlc");
    fsys::create_directories(g_root / "slc/config");
    std::string error;
    g_nand = Nand::open(g_root.string(), error);
    if (!g_nand) fatal("%s", error.c_str());

    test_files();
    test_one_winner();
    test_handle_reuse();
    test_close_and_quota();
    test_async_close();
    test_exit();
    test_failed_sync();
    test_failed_client_close();
    test_unsaved();
    test_sync_open_files();
    test_slow_disk();
    test_exit_on_slow_disk();

    g_nand.reset();
    if (g_failures) fprintf(stderr, "fsa_race_test: %d checks failed\n", g_failures.load());
    else puts("fsa_race_test: ok");
    return g_failures ? 1 : 0;
}
