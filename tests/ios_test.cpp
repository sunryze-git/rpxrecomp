// Host test of the IOS layer: handles, marshalling, async completion, buffer pools and /dev/fsa.
// It runs the guest-facing functions on their own, with stand-ins for the rest of the runtime.
//
// make -C tests ../build/recomp/tests/ios_test
#include "check.h"
#include "clock.h"
#include "fs.h"
#include "ios.h"
#include "process_stubs.h"
#include "runtime.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

// The parts of the runtime that ios.cpp uses.
namespace {
std::map<std::string, ppc_func_t *> g_functions;
std::timed_mutex g_lock;
thread_local bool g_locked;
std::condition_variable_any g_wake;

struct GuestCall {
    uint32_t function, args[2];
};
std::mutex g_calls_lock;
std::condition_variable g_calls_changed;
std::vector<GuestCall> g_calls;
std::unique_ptr<Nand> g_nand;
// The messages answered through coreinit's IPC driver, in order. Touched under the runtime lock.
std::vector<uint32_t> g_answered;
std::atomic<int> g_workers{0};
// How often a thread gave up the lock for the host's files, and how many threads are in sched_wait.
std::atomic<int> g_unlocks{0}, g_waits{0};
// While set, a thread that gave up the lock stops before it uses the host's files.
std::atomic<bool> g_hold_host{false};
} // namespace

__thread Process *tls_process;
__thread uint8_t *ppc_mem;
thread_local const char *tls_host_function;

HleFunction::HleFunction(const char *name, ppc_func_t *fn) { g_functions[name] = fn; }
void log_line(const char *, ...) {}
namespace kernel {
void complete_ipc(uint32_t, uint32_t message) { g_answered.push_back(message); }
} // namespace kernel
void sched_enter() {
    g_lock.lock();
    g_locked = true;
}
void sched_leave() {
    g_locked = false;
    g_lock.unlock();
}
bool sched_unlock_raw() {
    if (!g_locked) return false;
    sched_leave();
    g_unlocks++;
    g_hold_host.wait(true);
    return true;
}
void sched_relock_raw(bool was_locked) {
    if (was_locked) sched_enter();
}
void sched_wait(const void *) {
    g_waits++;
    g_wake.wait(g_lock);
    g_waits--;
}
void sched_notify(const void *) { g_wake.notify_all(); }
void fatal(const char *format, ...) { throw std::runtime_error(format); }
uint64_t title_id() { return 0x0005000010145000ull; }
Nand &nand() { return *g_nand; }
void write_fs_stat(uint32_t, const struct stat &, bool) {}
void start_system_thread(const char *, void (*body)(PPCContext *), int, uint32_t) {
    std::thread([body, process = tls_process] {
        ProcessScope scope(process);
        PPCContext context{};
        body(&context);
    }).detach();
}
bool start_host_worker(const char *, void (*body)(Process *), void (*)(Process *)) {
    g_workers++;
    std::thread([body, process = tls_process] {
        ProcessScope scope(process);
        body(process);
        g_workers--;
    }).detach();
    return true;
}
uint32_t guest_call(PPCContext *, uint32_t function, uint32_t a0, uint32_t a1, uint32_t, uint32_t) {
    std::lock_guard lock(g_calls_lock);
    g_calls.push_back({function, {a0, a1}});
    g_calls_changed.notify_all();
    return 0;
}

namespace {

// Calls a guest-facing function by name, as recompiled code does.
int32_t call(const char *name, std::initializer_list<uint32_t> args) {
    PPCContext c{};
    int reg = 3;
    for (uint32_t arg : args) c.r[reg++] = arg;
    g_functions.at(name)(&c);
    return (int32_t)c.r[3];
}

int32_t open_device(const char *path, uint32_t mode = 0) {
    constexpr uint32_t kName = 0x10000100;
    memset(host(kName), 'x', 0x40);
    memcpy(host(kName), path, strlen(path) + 1);
    return call("IOS_Open", {kName, mode});
}

// Records what a device was asked and answers with result.
class Recorder : public ios::Device {
public:
    int32_t result = 0;
    int32_t opened = 0, closed = -1;
    std::string path;
    const void *path_address = nullptr;
    uint32_t mode = 0, calls = 0;
    ios::Ioctl ioctl_request;
    ios::Ioctlv ioctlv_request;

    int32_t open(const char *open_path, uint32_t open_mode) override {
        path = open_path;
        path_address = open_path;
        mode = open_mode;
        return opened;
    }
    int32_t close(int32_t fd) override {
        closed = fd;
        return result;
    }
    int32_t ioctl(int32_t, const ios::Ioctl &request) override {
        calls++;
        ioctl_request = request;
        return result;
    }
    int32_t ioctlv(int32_t, const ios::Ioctlv &request) override {
        calls++;
        ioctlv_request = request;
        return result;
    }
};

Recorder *g_recorder, *g_special;

// Keeps every ioctl, as an IOSU manager holds a request until an event answers it.
class Keeper : public ios::Device {
public:
    std::vector<ios::Request> kept;

    int32_t open(const char *, uint32_t) override { return 0; }
    int32_t close(int32_t) override { return 0; }
    int32_t ioctl(int32_t, const ios::Ioctl &) override { return keep(); }
    int32_t ioctlv(int32_t, const ios::Ioctlv &) override { return keep(); }

private:
    int32_t keep() {
        kept.push_back(ios::current_request());
        return ios::kKeep;
    }
};

Keeper *g_keeper;

void test_open_and_handles() {
    CHECK(open_device("/dev/missing") == ios::kNotFound);
    CHECK(open_device("") == ios::kNotFound);
    CHECK(call("IOS_Open", {0, 0}) == ios::kInvalidArgument);
    // 0x20 bytes without a terminator do not fit the request.
    memset(host(0x10000200), 'a', 0x20);
    CHECK(call("IOS_Open", {0x10000200, 0}) == ios::kMax);

    g_recorder->opened = 7;
    int32_t first = open_device("/dev/test", 3);
    CHECK(first == 0x1000); // slot 0, generation 1
    CHECK(g_recorder->path == "/dev/test" && g_recorder->mode == 3);
    int32_t second = open_device("/dev/test/sub");
    CHECK(second == 0x2001); // slot 1, generation 2
    CHECK(g_recorder->path == "/dev/test/sub");

    // The longest registered prefix wins.
    g_special->opened = 0;
    int32_t special = open_device("/dev/test/special1");
    CHECK(special == 0x3002 && g_special->path == "/dev/test/special1");

    // A failed open takes no slot, but its generation is used: the kernel numbers the handle as it
    // reserves the slot.
    g_recorder->opened = ios::kInvalid;
    CHECK(open_device("/dev/test") == ios::kInvalid);
    g_recorder->opened = 9;

    // Close frees the slot; its handle is stale and the slot comes back with a new generation.
    g_recorder->result = 0;
    CHECK(call("IOS_Close", {(uint32_t)first}) == 0 && g_recorder->closed == 7);
    CHECK(call("IOS_Close", {(uint32_t)first}) == ios::kNotFound);
    CHECK(call("IOS_Ioctl", {(uint32_t)first, 1, 0, 0, 0, 0}) == ios::kNotFound);
    int32_t reused = open_device("/dev/test");
    CHECK(reused == 0x5000);
    CHECK(call("IOS_Close", {(uint32_t)reused}) == 0 && g_recorder->closed == 9);

    // Bad slot numbers and negative handles are -4.
    CHECK(call("IOS_Close", {0x1060}) == ios::kInvalid);
    CHECK(call("IOS_Close", {(uint32_t)-1}) == ios::kInvalid);

    // The service's close error is returned, but the handle is gone.
    g_recorder->result = g_special->result = -21;
    CHECK(call("IOS_Close", {(uint32_t)second}) == -21);
    CHECK(call("IOS_Close", {(uint32_t)second}) == ios::kNotFound);
    CHECK(call("IOS_Close", {(uint32_t)special}) == -21 && g_special->closed == 0);
    g_recorder->result = g_special->result = 0;
}

void test_quota() {
    std::vector<int32_t> handles;
    for (int i = 0; i < 96; i++) {
        handles.push_back(open_device("/dev/test"));
        CHECK(handles.back() >= 0);
    }
    CHECK(open_device("/dev/test") == ios::kQuota);
    CHECK(call("IOS_Close", {(uint32_t)handles[10]}) == 0);
    int32_t again = open_device("/dev/test");
    CHECK(again >= 0 && (again & 0xFFF) == 10 && again != handles[10]);
    for (int32_t handle : handles)
        if (handle != handles[10]) CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);
    CHECK(call("IOS_Close", {(uint32_t)again}) == 0);
}

void test_ioctl() {
    int32_t handle = open_device("/dev/test");
    g_recorder->result = 5;
    CHECK(call("IOS_Ioctl", {(uint32_t)handle, 0x40, 0x10001000, 0x14, 0x10001080, 0x20}) == 5);
    CHECK(g_recorder->ioctl_request.cmd == 0x40);
    CHECK(g_recorder->ioctl_request.in.addr == 0x10001000 && g_recorder->ioctl_request.in.len == 0x14);
    CHECK(g_recorder->ioctl_request.out.addr == 0x10001080 && g_recorder->ioctl_request.out.len == 0x20);

    // A NULL buffer with a length is -29 and does not reach the device.
    uint32_t before = g_recorder->calls;
    CHECK(call("IOS_Ioctl", {(uint32_t)handle, 1, 0, 4, 0x10001080, 0x20}) == ios::kInvalidArgument);
    CHECK(call("IOS_Ioctl", {(uint32_t)handle, 1, 0x10001000, 4, 0, 4}) == ios::kInvalidArgument);
    CHECK(g_recorder->calls == before);
    // NULL with no length is fine.
    CHECK(call("IOS_Ioctl", {(uint32_t)handle, 1, 0, 0, 0, 0}) == 5);
    g_recorder->result = 0;
    CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);
}

void put_vector(uint32_t array, int index, uint32_t addr, uint32_t len) {
    st32(array + index * 12, addr);
    st32(array + index * 12 + 4, len);
    st32(array + index * 12 + 8, 0xDEADBEEF);
}

void test_ioctlv() {
    int32_t handle = open_device("/dev/test");
    constexpr uint32_t kVectors = 0x10002000;
    put_vector(kVectors, 0, 0x10003000, 0x10);
    put_vector(kVectors, 1, 0x10003100, 0x20);
    put_vector(kVectors, 2, 0x10003200, 0x30);
    g_recorder->result = 3;
    CHECK(call("IOS_Ioctlv", {(uint32_t)handle, 0x77, 2, 1, kVectors}) == 3);
    const ios::Ioctlv &request = g_recorder->ioctlv_request;
    CHECK(request.cmd == 0x77 && request.in.size() == 2 && request.out.size() == 1);
    CHECK(request.in[0].addr == 0x10003000 && request.in[0].len == 0x10);
    CHECK(request.in[1].addr == 0x10003100 && request.in[1].len == 0x20);
    CHECK(request.out[0].addr == 0x10003200 && request.out[0].len == 0x30);
    // The guest's array is left as it was.
    CHECK(ld32(kVectors + 8) == 0xDEADBEEF);

    // Counts of zero on either side.
    CHECK(call("IOS_Ioctlv", {(uint32_t)handle, 1, 0, 3, kVectors}) == 3);
    CHECK(g_recorder->ioctlv_request.in.empty() && g_recorder->ioctlv_request.out.size() == 3);
    CHECK(g_recorder->ioctlv_request.out[2].addr == 0x10003200);
    CHECK(call("IOS_Ioctlv", {(uint32_t)handle, 1, 0, 0, 0}) == 3);

    // A NULL base with a length is -29, with none it passes.
    uint32_t before = g_recorder->calls;
    put_vector(kVectors, 1, 0, 0x20);
    CHECK(call("IOS_Ioctlv", {(uint32_t)handle, 1, 2, 1, kVectors}) == ios::kInvalidArgument);
    CHECK(g_recorder->calls == before);
    put_vector(kVectors, 1, 0, 0);
    CHECK(call("IOS_Ioctlv", {(uint32_t)handle, 1, 2, 1, kVectors}) == 3);
    // An array that does not fit the address space.
    CHECK(call("IOS_Ioctlv", {(uint32_t)handle, 1, 0x20000000, 0x20000000, kVectors}) == ios::kInvalidArgument);
    // More vectors than a list holds without allocating, in order.
    for (int i = 0; i < 12; i++) put_vector(kVectors, i, 0x10003000 + i * 0x100, i + 1);
    CHECK(call("IOS_Ioctlv", {(uint32_t)handle, 1, 10, 2, kVectors}) == 3);
    const ios::Ioctlv &many = g_recorder->ioctlv_request;
    CHECK(many.in.size() == 10 && many.out.size() == 2 && many.out[1].len == 12);
    for (int i = 0; i < 10; i++) CHECK(many.in[i].addr == 0x10003000 + i * 0x100u && many.in[i].len == i + 1u);
    g_recorder->result = 0;
    CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);
}

// Buffers must end within the 4 GiB window: the page after it belongs to another process.
void test_window() {
    constexpr uint32_t kTop = 0xFFFFF000, kVectors = 0x10002000;
    constexpr uint64_t kPast = PPC_DEFAULT_MEM_BASE + (1ull << 32);
    int32_t handle = open_device("/dev/test");
    g_recorder->result = 0;
    uint32_t before = g_recorder->calls;
    CHECK(call("IOS_Ioctl", {(uint32_t)handle, 1, kTop, 0x1001, 0, 0}) == ios::kInvalidArgument);
    CHECK(call("IOS_Ioctl", {(uint32_t)handle, 1, 0, 0, kTop, 0xFFFFFFFF}) == ios::kInvalidArgument);
    CHECK(call("IOS_IoctlAsync", {(uint32_t)handle, 2, 0, 0, kTop, 0x2000, 0xCB000001, 0}) == ios::kInvalidArgument);
    put_vector(kVectors, 0, 0x10003000, 0x10);
    put_vector(kVectors, 1, 0xFFFF0000, 0x7FFFFFFF);
    CHECK(call("IOS_Ioctlv", {(uint32_t)handle, 1, 2, 0, kVectors}) == ios::kInvalidArgument);
    CHECK(call("IOS_Ioctlv", {(uint32_t)handle, 1, 1, 1, kVectors}) == ios::kInvalidArgument);
    CHECK(call("IOS_IoctlvAsync", {(uint32_t)handle, 9, 1, 1, kVectors, 0xCB000002, 0}) == ios::kInvalidArgument);
    CHECK(g_recorder->calls == before);
    // Up to the window's end is fine.
    CHECK(call("IOS_Ioctl", {(uint32_t)handle, 1, kTop, 0x1000, 0, 0}) == 0);

    // More vectors than any manager takes.
    for (int i = 0; i < 0x1001; i++) put_vector(kVectors, i, 0x10003000, 0x10);
    CHECK(call("IOS_Ioctlv", {(uint32_t)handle, 1, 0x1000, 1, kVectors}) == ios::kInvalidArgument);
    CHECK(call("IOS_Ioctlv", {(uint32_t)handle, 1, 0x1000, 0, kVectors}) == 0);
    CHECK(g_recorder->ioctlv_request.in.size() == 0x1000);
    CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);

    constexpr uint32_t kCount = 0x10005000;
    memset((void *)kPast, 0xAA, 0x1000);
    st32(kCount, 99);
    CHECK(call("IPCBufPoolCreate", {kTop, 0x2000, 0x40, kCount, 0}) == 0 && ld32(kCount) == 0);
    CHECK(*(uint8_t *)kPast == 0xAA);
}

// coreinit's IPC message for an open: the name in buffer 1 and the mode as the third argument.
int32_t submit_open(uint32_t name) {
    constexpr uint32_t kMessage = 0x10004000;
    memset(host(kMessage), 0, 0x80);
    st32(kMessage, 1);
    st32(kMessage + 0x40, name);
    CHECK(ios::submit(kMessage, 1));
    return (int32_t)ld32(kMessage + 4);
}

// Both ways to open take a name of up to 0x1F characters, and the device gets a copy of it, which
// the guest cannot change after the length check.
void test_open_names() {
    constexpr uint32_t kName = 0x10000100, kLong = 0x10004100;
    auto guest_memory = [](const void *pointer) {
        return (uintptr_t)pointer >= PPC_DEFAULT_MEM_BASE && (uintptr_t)pointer < PPC_DEFAULT_MEM_BASE + (1ull << 32);
    };
    g_recorder->opened = 0;
    int32_t handle = open_device("/dev/test");
    CHECK(handle >= 0 && !guest_memory(g_recorder->path_address));
    CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);
    strcpy((char *)host(kName), "/dev/test");
    handle = submit_open(kName);
    CHECK(handle >= 0 && g_recorder->path == "/dev/test" && !guest_memory(g_recorder->path_address));
    CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);

    memset(host(kLong), 'a', 0x1000);
    memcpy(host(kLong), "/dev/test/", 10);
    *(char *)host(kLong + 0xFFF) = 0;
    CHECK(submit_open(kLong) == ios::kMax);
    *(char *)host(kLong + 0x20) = 0;
    CHECK(submit_open(kLong) == ios::kMax);
    *(char *)host(kLong + 0x1F) = 0;
    handle = submit_open(kLong);
    CHECK(handle >= 0 && g_recorder->path.size() == 0x1F);
    CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);
    CHECK(submit_open(0) == ios::kInvalidArgument);

    // A name that is not terminated within the window.
    constexpr uint32_t kEnd = 0xFFFFFFF7;
    memcpy(host(kEnd), "/dev/test", 9);
    *(char *)(PPC_DEFAULT_MEM_BASE + (1ull << 32)) = 0;
    CHECK(call("IOS_Open", {kEnd, 0}) == ios::kMax);
    CHECK(submit_open(kEnd) == ios::kMax);
}

bool wait_for_calls(size_t count) {
    std::unique_lock lock(g_calls_lock);
    return g_calls_changed.wait_for(lock, std::chrono::seconds(5), [&] { return g_calls.size() >= count; });
}

void test_async() {
    int32_t handle = open_device("/dev/test");
    g_recorder->result = 11;
    uint32_t before = g_recorder->calls;
    CHECK(call("IOS_IoctlAsync", {(uint32_t)handle, 2, 0x10001000, 4, 0x10001080, 4, 0xCB000001, 0x1111}) == 0);
    CHECK(wait_for_calls(1));
    CHECK(g_calls[0].function == 0xCB000001 && g_calls[0].args[0] == 11 && g_calls[0].args[1] == 0x1111);
    CHECK(g_recorder->calls == before + 1 && g_recorder->ioctl_request.cmd == 2);

    constexpr uint32_t kVectors = 0x10002000;
    put_vector(kVectors, 0, 0x10003000, 0x10);
    g_recorder->result = ios::kInvalid;
    CHECK(call("IOS_IoctlvAsync", {(uint32_t)handle, 9, 1, 0, kVectors, 0xCB000002, 0x2222}) == 0);
    CHECK(wait_for_calls(2));
    CHECK(g_calls[1].function == 0xCB000002 && (int32_t)g_calls[1].args[0] == ios::kInvalid &&
          g_calls[1].args[1] == 0x2222);
    CHECK(g_recorder->ioctlv_request.cmd == 9 && g_recorder->ioctlv_request.in.size() == 1);

    // A stale handle is delivered to the callback, not returned.
    CHECK(call("IOS_IoctlAsync", {0x7005, 2, 0, 0, 0, 0, 0xCB000003, 0x3333}) == 0);
    CHECK(wait_for_calls(3));
    CHECK((int32_t)g_calls[2].args[0] == ios::kNotFound);

    // Arguments that are wrong are returned and nothing is delivered.
    before = g_recorder->calls;
    CHECK(call("IOS_IoctlAsync", {(uint32_t)handle, 2, 0, 4, 0, 0, 0xCB000004, 0}) == ios::kInvalidArgument);
    CHECK(call("IOS_IoctlAsync", {(uint32_t)handle, 2, 0, 0, 0, 0, 0, 0}) == ios::kInvalidArgument);
    CHECK(call("IOS_IoctlvAsync", {(uint32_t)handle, 9, 1, 0, kVectors, 0, 0}) == ios::kInvalidArgument);
    CHECK(g_recorder->calls == before);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(g_calls.size() == 3);
    g_recorder->result = 0;
    CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);
}

// A device that keeps an asynchronous request answers it later, through the callback.
void test_async_kept() {
    int32_t handle = open_device("/dev/keep");
    size_t delivered = g_calls.size();
    CHECK(call("IOS_IoctlAsync", {(uint32_t)handle, 2, 0, 0, 0x10001080, 4, 0xCB000005, 0x5555}) == 0);
    constexpr uint32_t kVectors = 0x10002000;
    put_vector(kVectors, 0, 0x10003000, 0x10);
    CHECK(call("IOS_IoctlvAsync", {(uint32_t)handle, 0x15ff6, 0, 1, kVectors, 0xCB000006, 0x6666}) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(g_calls.size() == delivered && g_keeper->kept.size() == 2);
    if (g_keeper->kept.size() != 2) return;
    CHECK(g_keeper->kept[0].callback == 0xCB000005 && g_keeper->kept[0].context == 0x5555);
    CHECK(g_keeper->kept[0].handle == handle && g_keeper->kept[0].process == tls_process);
    // The request after an asynchronous one is not taken for it.
    CHECK(ios::current_request().callback == 0);

    sched_enter();
    ios::answer(g_keeper->kept[1], 7);
    ios::answer(g_keeper->kept[0], ios::kInvalid);
    sched_leave();
    CHECK(wait_for_calls(delivered + 2));
    CHECK(g_calls[delivered].function == 0xCB000006 && g_calls[delivered].args[0] == 7 &&
          g_calls[delivered].args[1] == 0x6666);
    CHECK(g_calls[delivered + 1].function == 0xCB000005 && (int32_t)g_calls[delivered + 1].args[0] == ios::kInvalid &&
          g_calls[delivered + 1].args[1] == 0x5555);
    CHECK(call("IOS_Close", {(uint32_t)handle}) == 0);
}

void test_pools() {
    constexpr uint32_t kCount = 0x10005000, kAttributes = 0x10005010;
    // The Menu's pool for core 1 as the log of a run shows it: 0x67E bytes of 0x100-byte buffers
    // at an address that is not a multiple of 4.
    int32_t pool = call("IPCBufPoolCreate", {0x101666BE, 0x67E, 0x100, kCount, 1});
    CHECK((uint32_t)pool == 0x101666C0 && ld32(kCount) == 5);
    uint32_t buffers[5];
    for (int i = 0; i < 5; i++) {
        buffers[i] = call("IPCBufPoolAllocate", {(uint32_t)pool, 0x100});
        CHECK(buffers[i] == 0x10166740u + i * 0x100);
    }
    CHECK(call("IPCBufPoolAllocate", {(uint32_t)pool, 0x100}) == 0);
    CHECK(call("IPCBufPoolGetAttributes", {(uint32_t)pool, kAttributes}) == 0);
    CHECK(ld32(kAttributes) == 0x100 && ld32(kAttributes + 4) == 5 && ld32(kAttributes + 8) == 0);
    // Free buffers come back in the order they were freed; an address inside one frees it.
    CHECK(call("IPCBufPoolFree", {(uint32_t)pool, buffers[3] + 0x10}) == 0);
    CHECK(call("IPCBufPoolFree", {(uint32_t)pool, buffers[1]}) == 0);
    CHECK(call("IPCBufPoolFree", {(uint32_t)pool, buffers[0]}) == 0);
    CHECK(call("IPCBufPoolAllocate", {(uint32_t)pool, 0x80}) == (int32_t)buffers[3]);
    CHECK(call("IPCBufPoolAllocate", {(uint32_t)pool, 0x101}) == 0);
    CHECK(call("IPCBufPoolAllocate", {(uint32_t)pool, 0x100}) == (int32_t)buffers[1]);
    // Addresses outside the buffers and unknown pools are -4, and so is freeing into a full pool.
    CHECK(call("IPCBufPoolFree", {(uint32_t)pool, 0x10166740 - 4}) == ios::kInvalid);
    CHECK(call("IPCBufPoolFree", {(uint32_t)pool, 0x10166740 + 5 * 0x100}) == ios::kInvalid);
    CHECK(call("IPCBufPoolFree", {0x12345678, buffers[0]}) == ios::kInvalid);
    CHECK(call("IPCBufPoolGetAttributes", {0x12345678, kAttributes}) == ios::kInvalid);
    CHECK(call("IPCBufPoolAllocate", {0x12345678, 4}) == 0);
    for (int i : {3, 1, 2, 4}) CHECK(call("IPCBufPoolFree", {(uint32_t)pool, buffers[i]}) == 0);
    CHECK(call("IPCBufPoolFree", {(uint32_t)pool, buffers[0]}) == ios::kInvalid);

    // A buffer size that rounds up to 0x100000000 is refused, with the range left alone.
    memset(host(0x10172000), 0xAA, 0x1000);
    st32(kCount, 0x77);
    CHECK(call("IPCBufPoolCreate", {0x10172000, 0x1000, 0xFFFFFFE0, kCount, 0}) == 0);
    CHECK(ld32(kCount) == 0 && ld8(0x10172000) == 0xAA);

    // Many small buffers: the free queue takes space from the same range, and the buffers end
    // where the range does.
    memset(host(0x10170000), 0xAA, 0x10000);
    pool = call("IPCBufPoolCreate", {0x10170000, 0x10000, 0x40, kCount, 0});
    CHECK((uint32_t)pool == 0x10170000 && ld32(kCount) == 958);
    CHECK(call("IPCBufPoolAllocate", {(uint32_t)pool, 0x40}) == 0x10171080);
    CHECK(ld8(0x10170000) == 0 && ld8(0x1017FFFF) == 0);

    // A range that starts on a multiple of 0x40.
    pool = call("IPCBufPoolCreate", {0x10166040, 0x67E, 0x100, kCount, 0});
    CHECK((uint32_t)pool == 0x10166040 && ld32(kCount) == 5);
    CHECK(call("IPCBufPoolAllocate", {(uint32_t)pool, 0x100}) == 0x101660C0);

    // Ranges that cannot hold two buffers and missing arguments.
    st32(kCount, 99);
    CHECK(call("IPCBufPoolCreate", {0x10190000, 0x80, 0x100, kCount, 0}) == 0 && ld32(kCount) == 0);
    CHECK(call("IPCBufPoolCreate", {0x10190000, 0x100, 0x100, kCount, 0}) == 0);
    CHECK(call("IPCBufPoolCreate", {0, 0x2000, 0x100, kCount, 0}) == 0);
    CHECK(call("IPCBufPoolCreate", {0x10190000, 0, 0x100, kCount, 0}) == 0);
    CHECK(call("IPCBufPoolCreate", {0x10190000, 0x2000, 0, kCount, 0}) == 0);
}

void test_no_devices() {
    int32_t odm = open_device("/dev/odm");
    CHECK(odm >= 0);
    constexpr uint32_t kBuffer = 0x10006000;
    for (uint32_t cmd : {4u, 5u, 7u, 0xBu}) {
        memset(host(kBuffer), 0xFF, 0xA0);
        st32(kBuffer, 1);
        int32_t expected = cmd == 4 || cmd == 5 ? 0 : int32_t(0xFFF1EFFF);
        CHECK(call("IOS_Ioctl", {(uint32_t)odm, cmd, kBuffer, 0x14, kBuffer + 0x80, 0x20}) == expected);
        CHECK(ld32(kBuffer + 0x80) == (cmd == 4 ? 10u : UINT32_MAX));
        for (uint32_t i = 0x84; i < 0xA0; i += 4) CHECK(ld32(kBuffer + i) == UINT32_MAX);
    }
    CHECK(call("IOS_Ioctl", {(uint32_t)odm, 6, kBuffer, 0x14, kBuffer + 0x80, 0x20}) == ios::kInvalid);
    CHECK(call("IOS_Close", {(uint32_t)odm}) == 0);

    CHECK(open_device("/dev/uhs") == ios::kNotFound);
    constexpr uint32_t client = kBuffer, params = client + 24;
    st32(client, 0);
    st32(params + 4, 0x10190000);
    st32(params + 8, 4990);
    CHECK(call("UhsClientOpen", {client, params}) == -0x210003 && !ld32(client));
    st32(params + 8, 4991);
    st32(client, 2);
    CHECK(call("UhsClientOpen", {client, params}) == -0x210004 && ld32(client) == 2);
    st32(client, 0);
    CHECK(call("UhsClientOpen", {client, params}) == ios::kNotFound);
    CHECK(ld32(client) == 5 && ld32(client + 12) == uint32_t(ios::kNotFound) && ld32(client + 16) == params);
    CHECK(!ld32(client + 4) && ld32(client + 8) == UINT32_MAX && !ld32(client + 20));
    CHECK(call("UhsQueryInterfaces", {client, 0, 0, 1}) == -0x210004);
    CHECK(call("UhsClientClose", {client}) == -0x210004);
    CHECK(open_device("/dev/usb_hid") == ios::kNotFound);
    CHECK(open_device("/dev/usb/btrm") == ios::kNotFound);
    CHECK(open_device("/dev/ccr_uvc") == ios::kNotFound);
}

void test_exit_before_open_returns() {
    sched_enter();
    g_recorder->opened = ios::kKeep;
    g_recorder->closed = -1;
    CHECK(ios::open("/dev/test", 0) == ios::kKeep);
    ios::answer_open(ios::current_request(), 81);
    ios::close_process();
    CHECK(g_recorder->closed == 81);
    sched_leave();
}

// Another thread closes a handle whose open still waits, and its next open takes the slot.
void test_slot_reused_during_open() {
    struct Slow : ios::Device {
        int32_t other = 0;
        int32_t open(const char *, uint32_t) override {
            const ios::Request request = ios::current_request();
            ios::answer_open(request, 5);
            CHECK(ios::close(request.handle) == 0);
            other = ios::open("/dev/test", 0);
            return 5;
        }
    };
    auto device = std::make_unique<Slow>();
    auto *slow = device.get();
    ios::register_device("/dev/slow", std::move(device));
    sched_enter();
    g_recorder->opened = 9;
    g_recorder->result = 0;
    const int32_t closed = ios::open("/dev/slow", 0);
    CHECK((closed & 0xFFF) == (slow->other & 0xFFF) && closed != slow->other);
    CHECK(ios::close(closed) == ios::kNotFound);
    CHECK(ios::close(slow->other) == 0 && g_recorder->closed == 9);
    sched_leave();
}

void test_exit_during_close() {
    struct Closing : ios::Device {
        int calls = 0;
        int32_t close(int32_t) override {
            if (++calls == 1) ios::close_process();
            return 0;
        }
    };
    auto device = std::make_unique<Closing>();
    auto *closing = device.get();
    ios::register_device("/dev/closing", std::move(device));
    sched_enter();
    CHECK(ios::close(ios::open("/dev/closing", 0)) == 0);
    CHECK(closing->calls == 1);
    sched_leave();
}

void test_camera_unavailable() {
    constexpr uint32_t kBuffer = 0x10007000;
    memset(host(kBuffer), 0, 0x100);
    st32(kBuffer + 4, 640);
    st32(kBuffer + 8, 480);
    CHECK(call("CAMGetMemReq", {0}) == -1);
    CHECK(call("CAMCheckMemSegmentation", {0, 1}) == -1);
    CHECK(call("CAMCheckMemSegmentation", {kBuffer, 0x1000}) == 0);
    CHECK(call("CAMCheckMemSegmentation", {0xFFFFFFF0, 32}) == -15);
    CHECK(call("CAMGetMemReq", {kBuffer}) == 640 * 480 * 10 + 0x285400);
    constexpr uint32_t error = kBuffer + 0x80;
    CHECK(call("CAMInit", {0, kBuffer, error}) == -1 && ld32(error) == UINT32_MAX);
    st32(kBuffer + 16, 0x10008000);
    CHECK(call("CAMInit", {0, kBuffer, error}) == -1 && ld32(error) == uint32_t(-5));
    st32(kBuffer + 12, call("CAMGetMemReq", {kBuffer}));
    CHECK(call("CAMInit", {0, kBuffer, error}) == -1 && ld32(error) == uint32_t(-10));
    CHECK(call("CAMOpen", {0}) == -8 && call("CAMOpen", {1}) == -2);
    CHECK(call("CAMClose", {0}) == -8 && call("CAMClose", {UINT32_MAX}) == -2);
    call("CAMExit", {UINT32_MAX});
    CHECK(call("CAMSubmitTargetSurface", {0, kBuffer}) == -1);
    st32(kBuffer, 0x100);
    CHECK(call("CAMSubmitTargetSurface", {0, kBuffer}) == -8);
    CHECK(call("HIDAddPassiveClient", {kBuffer, 0x2800060}) == 0);
    CHECK(!ld32(kBuffer) && ld32(kBuffer + 4) == 0x2800060);
}

// Requests to /dev/fsa, in the layouts of wut's coreinit/filesystem_fsa.h.
constexpr uint32_t kFsaRequest = 0x10200000, kFsaResponse = 0x10201000;
constexpr uint32_t kFsaRemove = 0x08, kFsaRename = 0x09, kFsaOpenDir = 0x0A, kFsaOpenFile = 0x0E,
                   kFsaMountWithProcess = 0x67, kFsaUnmountWithProcess = 0x68;
constexpr int32_t kFsaDenied = -0x3001A;

int32_t fsa(int32_t fd, uint32_t command, const char *first, const char *second = "") {
    memset(host(kFsaRequest), 0, 0x520);
    strcpy((char *)host(kFsaRequest + 4), first);
    strcpy((char *)host(kFsaRequest + 4 + 0x280), second);
    return call("IOS_Ioctl", {(uint32_t)fd, command, kFsaRequest, 0x520, kFsaResponse, 0x293});
}

// A compromised title with a content mod: the mod's files are outside every volume, and stay as
// they are.
void test_fsa_containment() {
    namespace fsys = std::filesystem;
    const char *temp = getenv("TMPDIR");
    std::string pattern = std::string(temp ? temp : "/tmp") + "/ios-test-XXXXXX";
    CHECK(mkdtemp(pattern.data()));
    const fsys::path root = pattern;
    auto touch = [&](const char *path, const char *text) {
        fsys::create_directories((root / path).parent_path());
        std::ofstream(root / path) << text;
    };
    auto slurp = [&](const char *path) {
        std::ifstream file(root / path);
        return std::string(std::istreambuf_iterator<char>(file), {});
    };
    touch("mlc/usr/title/00050000/10145000/content/dir/a", "game");
    touch("mods/m/content/dir/b", "mod");
    fsys::create_directories(root / "slc/config");
    std::string error;
    g_nand = Nand::open(root.string(), error);
    CHECK(g_nand);
    if (!g_nand) return;
    g_nand->set_content_overlays(title_id(), {(root / "mods/m/content").string()});

    int32_t title = open_device("/dev/fsa");
    CHECK(title >= 0);
    touch("mlc/usr/save/a", "source");
    touch("mlc/usr/save/b", "target");
    const char *a = "/vol/storage_mlc01/usr/save/a", *b = "/vol/storage_mlc01/usr/save/b";
    CHECK(fsa(title, kFsaRename, a, b) == -0x30016);
    CHECK(slurp("mlc/usr/save/a") == "source" && slurp("mlc/usr/save/b") == "target");
    CHECK(fsa(title, kFsaRename, a, a) == 0);
    CHECK(fsa(title, kFsaRename, "/vol/storage_mlc01/usr/save/missing", b) == -0x30017);
    touch("slc/config/a", "source");
    touch("slc/config/b", "target");
    // Cross-volume SLC source onto an existing MLC target must still fail without overwriting MLC.
    CHECK(fsa(title, kFsaRename, "/vol/storage_slc01/config/a", b) == -0x30016);
    CHECK(slurp("slc/config/a") == "source" && slurp("mlc/usr/save/b") == "target");
    CHECK(fsa(title, kFsaRename, "/vol/storage_slc01/config/a", "/vol/storage_slc01/config/b") == 0);
    CHECK(!fsys::exists(root / "slc/config/a") && slurp("slc/config/b") == "source");
    // Listing the directory that both have builds the merged one.
    CHECK(fsa(title, kFsaOpenDir, "/vol/content/dir") == 0);
    CHECK(fsys::is_symlink(root / "ram/content-merge/1/b"));

    // ACP and MCP, which are IOSU processes, mount for other processes; a title may not.
    const char *volume = "/vol/aoc0005000c10145000";
    CHECK(fsa(title, kFsaMountWithProcess, "/vol/system_ram", volume) == kFsaDenied);
    CHECK(fsa(title, kFsaOpenDir, volume) != 0);
    tls_process->iosu = true;
    int32_t server = open_device("/dev/fsa");
    touch("slccmpt/title/a", "vwii-src");
    touch("slccmpt/title/b", "vwii-dst");
    CHECK(fsa(server, kFsaRename, "/vol/compat_slc/title/a", "/vol/compat_slc/title/b") == 0);
    CHECK(!fsys::exists(root / "slccmpt/title/a") && slurp("slccmpt/title/b") == "vwii-src");
    CHECK(fsa(server, kFsaMountWithProcess, "/vol/system_ram", volume) == 0);
    tls_process->iosu = false;
    CHECK(fsa(title, kFsaUnmountWithProcess, volume) == kFsaDenied);
    CHECK(fsa(title, kFsaOpenDir, volume) == 0);

    // Even with the RAM volume mounted, the links neither move nor take a write.
    CHECK(fsa(title, kFsaRename, volume, "/vol/storage_mlc01/r") == kFsaDenied);
    CHECK(fsa(title, kFsaRemove, volume) == kFsaDenied);
    CHECK(fsa(title, kFsaOpenFile, "/vol/aoc0005000c10145000/content-merge/1/b", "w") == kFsaDenied);
    CHECK(fsa(title, kFsaOpenFile, "/vol/aoc0005000c10145000/content-merge/1/new", "w") == kFsaDenied);
    CHECK(slurp("mods/m/content/dir/b") == "mod");
    CHECK(!fsys::exists(root / "ram/content-merge/1/new"));

    // Nor do the installed titles, from under a renamed directory.
    CHECK(fsa(title, kFsaRename, "/vol/storage_mlc01/usr", "/vol/storage_mlc01/u2") == kFsaDenied);
    CHECK(fsa(title, kFsaRename, "/vol/storage_slc01", "/vol/storage_mlc01/slc") == kFsaDenied);
    CHECK(fsys::exists(root / "mlc/usr/title/00050000/10145000/content/dir/a"));

    tls_process->iosu = true;
    CHECK(fsa(server, kFsaUnmountWithProcess, volume) == 0);
    CHECK(call("IOS_Close", {(uint32_t)server}) == 0);
    tls_process->iosu = false;
    CHECK(call("IOS_Close", {(uint32_t)title}) == 0);
    g_nand.reset();
    fsys::remove_all(root);
}

// Requests to /dev/fsa as coreinit's IPC driver passes them on. A FIFO stands in for a slow disk.
namespace fsys = std::filesystem;
constexpr uint32_t kFsaReadFile = 0x0F, kFsaWriteFile = 0x10, kFsaGetPosFile = 0x11, kFsaCloseFile = 0x15;
constexpr int32_t kFsaAccessError = -0x30019, kFsaInvalidFile = -0x30026;
constexpr uint32_t kUnanswered = 0x7E7E7E7E;

// Message n with a request, response, vectors and data of its own.
struct FsaMessage {
    uint32_t message, request, response, vectors, data;
    explicit FsaMessage(uint32_t n)
        : message(0x10210000 + n * 0x4000), request(message + 0x100), response(message + 0x800),
          vectors(message + 0xC00), data(message + 0x1000) {}

    // Submits the command under the runtime lock, as the system call does. Returns whether it was answered at once.
    bool submit(uint32_t command, int32_t handle, std::initializer_list<uint32_t> args, uint32_t buffer1 = 0,
                uint32_t buffer2 = 0) const {
        memset(host(message), 0, 0x80);
        st32(message, command);
        st32(message + 4, kUnanswered);
        st32(message + 8, handle);
        uint32_t at = message + 0x24;
        for (uint32_t arg : args) st32(at, arg), at += 4;
        st32(message + 0x40, buffer1);
        st32(message + 0x44, buffer2);
        sched_enter();
        const bool answered = ios::submit(message, 1);
        if (answered) g_answered.push_back(message);
        sched_leave();
        return answered;
    }
    bool ioctl(int32_t fd, uint32_t command) const {
        return submit(6, fd, {command, 0, 0x520, 0, 0x293}, request, response);
    }
    bool open(int32_t fd, const char *path, const char *mode) const {
        memset(host(request), 0, 0x520);
        strcpy((char *)host(request + 4), path);
        strcpy((char *)host(request + 4 + 0x280), mode);
        return ioctl(fd, kFsaOpenFile);
    }
    bool on_file(int32_t fd, uint32_t command, uint32_t file) const {
        memset(host(request), 0, 0x520);
        st32(request + 4, file);
        return ioctl(fd, command);
    }
    bool transfer(int32_t fd, uint32_t command, uint32_t file, uint32_t count) const {
        memset(host(request), 0, 0x520);
        st32(request + 8, 1);
        st32(request + 0xC, count);
        st32(request + 0x14, file);
        const bool write = command == kFsaWriteFile;
        put_vector(vectors, 0, request, 0x520);
        put_vector(vectors, 1, data, count);
        put_vector(vectors, 2, response, 0x293);
        for (int n = 0; n < 3; n++) st32(vectors + n * 12 + 8, ld32(vectors + n * 12));
        return submit(7, fd, {command, write ? 2u : 1u, write ? 1u : 2u}, vectors);
    }
    std::string text(size_t size) const { return std::string((char *)host(data), size); }
    // The answer, or kUnanswered after two seconds.
    int32_t wait() const {
        for (int i = 0; i < 2000; i++) {
            sched_enter();
            const bool done = std::find(g_answered.begin(), g_answered.end(), message) != g_answered.end();
            sched_leave();
            if (done) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return (int32_t)ld32(message + 4);
    }
};

// Time for a thread to do what it should not.
void linger() { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }

template<typename Condition>
bool eventually(Condition condition) {
    for (int i = 0; i < 2000 && !condition(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return condition();
}

// A process with a NAND of its own, whose /vol/content/slow answers a read when the test sends bytes.
struct SlowDisk {
    fsys::path root, content;
    int feed = -1;
    struct TestProcess : Process {
        TestProcess() { mem = (uint8_t *)PPC_DEFAULT_MEM_BASE; }
    } process;
    ProcessScope scope{&process};

    SlowDisk() {
        const char *temp = getenv("TMPDIR");
        std::string pattern = std::string(temp ? temp : "/tmp") + "/ios-test-XXXXXX";
        CHECK(mkdtemp(pattern.data()));
        root = pattern;
        content = root / "mlc/usr/title/00050000/10145000/content";
        fsys::create_directories(content);
        fsys::create_directories(root / "slc/config");
        std::ofstream(content / "plain") << "0123456789";
        for (const char *name : {"slow", "late"}) CHECK(mkfifo((content / name).c_str(), 0644) == 0);
        std::string error;
        g_nand = Nand::open(root.string(), error);
        CHECK(g_nand);
        // Open at both ends, so that neither an open nor the test's writes wait.
        feed = ::open((content / "slow").c_str(), O_RDWR);
        CHECK(feed >= 0);
        sched_enter();
        g_answered.clear();
        sched_leave();
    }
    ~SlowDisk() {
        end();
        CHECK(eventually([] { return g_workers == 0; }));
        ::close(feed);
        g_nand.reset();
        fsys::remove_all(root);
    }
    void send(const std::string &text) { CHECK(::write(feed, text.data(), text.size()) == (ssize_t)text.size()); }
    uint32_t open(int32_t fd, const char *path, const char *mode = "r") {
        const FsaMessage message(15);
        message.open(fd, path, mode);
        CHECK(message.wait() == 0);
        sched_enter();
        std::erase(g_answered, message.message);
        sched_leave();
        return ld32(message.response + 4);
    }
    // As kernel::exit_process does.
    void exit() {
        sched_enter();
        process.exiting = true;
        ios::close_process();
        ios::end_mounts();
        g_wake.notify_all();
        sched_leave();
    }
    void end() {
        if (!process.exiting) exit();
    }
    // Runs the exit on a thread of its own, and returns once it has begun.
    std::thread start_exit(std::atomic<bool> &exited) {
        std::thread thread([&] {
            ProcessScope scope(&process);
            exit();
            exited = true;
        });
        CHECK(eventually([&] { return process.exiting.load(); }));
        return thread;
    }
    std::string file(const char *path) {
        std::ifstream in(root / path);
        return std::string(std::istreambuf_iterator<char>(in), {});
    }
};

// The call returns while the disk works, other threads get the lock, and the answers come in the order of the
// requests, whichever client they are from, whether they need the disk or not and even if the client has closed.
void test_fsa_answers_later() {
    SlowDisk disk;
    const FsaMessage a(0), b(1), c(2), d(3), e(4), f(5), g(6);
    const int32_t fd = open_device("/dev/fsa"), other = open_device("/dev/fsa");
    const uint32_t slow = disk.open(fd, "/vol/content/slow"), plain = disk.open(other, "/vol/content/plain");
    // A read that waited inside the call would never get here, so the bytes come in the end regardless.
    std::atomic<bool> submitted{false};
    std::thread sender([&] {
        CHECK(eventually([&] { return submitted.load(); }));
        disk.send("1111");
    });
    CHECK(!a.transfer(fd, kFsaReadFile, slow, 4));
    CHECK(!b.transfer(other, kFsaReadFile, plain, 4));
    CHECK(!c.transfer(fd, kFsaReadFile, 0x999, 4));
    CHECK(!d.on_file(fd, kFsaCloseFile, slow));
    CHECK(!e.on_file(fd, kFsaGetPosFile, slow));
    CHECK(!f.submit(2, other, {}));
    CHECK(!g.transfer(other, kFsaReadFile, plain, 4));
    linger();
    const bool lock_is_free = g_lock.try_lock_for(std::chrono::seconds(1));
    CHECK(lock_is_free);
    if (lock_is_free) {
        CHECK(g_answered.empty() && ld32(a.message + 4) == kUnanswered);
        g_lock.unlock();
    }
    submitted = true;
    sender.join();
    CHECK(g.wait() == ios::kNotFound && f.wait() == 0);
    CHECK(a.wait() == 4 && a.text(4) == "1111" && b.wait() == 4 && b.text(4) == "0123");
    CHECK(c.wait() == kFsaInvalidFile && d.wait() == 0 && e.wait() == kFsaInvalidFile);
    sched_enter();
    CHECK((g_answered == std::vector{a.message, b.message, c.message, d.message, e.message, f.message, g.message}));
    sched_leave();
}

void test_fsa_file_position() {
    SlowDisk disk;
    const FsaMessage read(0), position(1);
    const int32_t fd = open_device("/dev/fsa");
    const uint32_t file = disk.open(fd, "/vol/content/plain");
    CHECK(!read.transfer(fd, kFsaReadFile, file, 4) && read.wait() == 4);
    const int before = g_unlocks;
    CHECK(!position.on_file(fd, kFsaGetPosFile, file) && position.wait() == 0);
    CHECK(g_unlocks > before);
    CHECK(ld32(position.response + 4) == 4);
}

void test_fsa_read_error() {
    SlowDisk disk;
    const FsaMessage a(0), b(1);
    const int32_t fd = open_device("/dev/fsa");
    const uint32_t file = disk.open(fd, "/vol/storage_mlc01/new", "w");
    CHECK(!a.transfer(fd, kFsaReadFile, file, 4) && a.wait() == kFsaAccessError);
    memcpy(host(b.data), "text", 4);
    CHECK(!b.transfer(fd, kFsaWriteFile, file, 4) && b.wait() == 4);
    CHECK(disk.file("mlc/new") == "text");
}

// Submits a request and returns once the worker is at the host's files for it.
template<typename Submit>
void submit_and_reach_host(Submit submit) {
    const int before = g_unlocks;
    CHECK(!submit());
    CHECK(eventually([&] { return g_unlocks > before; }));
}

// A request that cannot be kept runs in its turn: after the read before it, and before the close behind it.
void test_fsa_synchronous_request() {
    SlowDisk disk;
    const FsaMessage a(0), b(1);
    const int32_t fd = open_device("/dev/fsa");
    const uint32_t slow = disk.open(fd, "/vol/content/slow");
    submit_and_reach_host([&] { return a.transfer(fd, kFsaReadFile, slow, 4); });
    const int waits = g_waits;
    std::atomic<bool> done{false};
    std::thread caller([&, process = tls_process] {
        ProcessScope scope(process);
        CHECK(fsa(fd, kFsaOpenFile, "/vol/content/plain", "r") == 0);
        done = true;
    });
    CHECK(eventually([&] { return g_waits > waits; }));
    CHECK(!done);
    CHECK(!b.submit(2, fd, {}));
    disk.send("abcd");
    caller.join();
    CHECK(a.wait() == 4 && a.text(4) == "abcd" && b.wait() == 0);
}

// The process exits during a read. The write and the close behind it still reach the disk before the exit goes on,
// as the next process may read the file. Nothing is answered or written to the guest's memory afterwards.
void test_fsa_exit_during_read(bool client_closing) {
    SlowDisk disk;
    const FsaMessage a(0), b(1), c(2);
    const int32_t fd = open_device("/dev/fsa");
    const uint32_t slow = disk.open(fd, "/vol/content/slow"), saved = disk.open(fd, "/vol/storage_mlc01/save", "w");
    submit_and_reach_host([&] { return a.transfer(fd, kFsaReadFile, slow, 4); });
    memcpy(host(b.data), "progress", 8);
    CHECK(!b.transfer(fd, kFsaWriteFile, saved, 8));
    // With its only client closing, the process has no open handle left.
    if (client_closing) CHECK(!c.submit(2, fd, {}));
    std::atomic<bool> exited{false};
    std::thread exiter = disk.start_exit(exited);
    linger();
    CHECK(!exited);
    disk.send("last");
    exiter.join();
    CHECK(disk.file("mlc/save") == "progress");
    // The memory may be another process's now.
    memset(host(a.message), 0xEE, 0xC000);
    CHECK(eventually([] { return g_workers == 0; }));
    linger();
    const uint8_t *memory = (uint8_t *)host(a.message);
    CHECK(std::all_of(memory, memory + 0xC000, [](uint8_t byte) { return byte == 0xEE; }));
    CHECK(g_answered.empty());
}

// The process exits while an open waits for the disk: the file it gets is closed again.
void test_fsa_exit_during_open() {
    SlowDisk disk;
    const FsaMessage a(0);
    const int32_t fd = open_device("/dev/fsa");
    submit_and_reach_host([&] { return a.open(fd, "/vol/content/late", "r"); });
    std::atomic<bool> exited{false};
    std::thread exiter = disk.start_exit(exited);
    linger();
    CHECK(!exited);
    const int writer = ::open((disk.content / "late").c_str(), O_WRONLY);
    exiter.join();
    CHECK(eventually([] { return g_workers == 0; }));
    CHECK(::write(writer, "x", 1) == -1 && errno == EPIPE);
    ::close(writer);
}

// The process exits while a file closes, with another request for the file behind it.
void test_fsa_exit_during_close() {
    SlowDisk disk;
    const FsaMessage a(0), b(1);
    const int32_t fd = open_device("/dev/fsa");
    const uint32_t plain = disk.open(fd, "/vol/content/plain");
    g_hold_host = true;
    submit_and_reach_host([&] { return a.on_file(fd, kFsaCloseFile, plain); });
    CHECK(!b.on_file(fd, kFsaGetPosFile, plain));
    std::atomic<bool> exited{false};
    std::thread exiter = disk.start_exit(exited);
    g_hold_host = false;
    g_hold_host.notify_all();
    exiter.join();
    CHECK(g_answered.empty());
}

int open_descriptors() {
    int count = 0;
    for (int fd = 0; fd < 1024; fd++) count += fcntl(fd, F_GETFD) != -1;
    return count;
}

// The process exits while one of its clients closes. Nothing the client had open may stay open.
void test_fsa_exit_during_client_close() {
    SlowDisk disk;
    const FsaMessage a(0);
    const int before = open_descriptors();
    const int32_t fd = open_device("/dev/fsa");
    disk.open(fd, "/vol/content/plain");
    CHECK(fsa(fd, kFsaOpenDir, "/vol/content") == 0);
    CHECK(open_descriptors() == before + 2);
    g_hold_host = true;
    submit_and_reach_host([&] { return a.submit(2, fd, {}); });
    std::atomic<bool> exited{false};
    std::thread exiter = disk.start_exit(exited);
    g_hold_host = false;
    g_hold_host.notify_all();
    exiter.join();
    CHECK(open_descriptors() == before);
}

// The host shuts down, or the console powers off: no handle is closed, but the worker finishes what was asked.
void test_fsa_shutdown() {
    SlowDisk disk;
    const FsaMessage a(0), b(1);
    const int32_t fd = open_device("/dev/fsa");
    const uint32_t slow = disk.open(fd, "/vol/content/slow"), saved = disk.open(fd, "/vol/storage_mlc01/save", "w");
    submit_and_reach_host([&] { return a.transfer(fd, kFsaReadFile, slow, 4); });
    memcpy(host(b.data), "progress", 8);
    CHECK(!b.transfer(fd, kFsaWriteFile, saved, 8));
    sched_enter();
    disk.process.exiting = true;
    g_wake.notify_all();
    sched_leave();
    linger();
    CHECK(g_workers == 1);
    disk.send("last");
    CHECK(eventually([] { return g_workers == 0; }));
    CHECK(disk.file("mlc/save") == "progress");
    CHECK(g_answered.empty());
    disk.exit();
}

// The frame-locked clock must not take the wait for a file for idle time.
void test_fsa_frame_clock() {
    SlowDisk disk;
    const FsaMessage a(0);
    const int32_t fd = open_device("/dev/fsa");
    const uint32_t slow = disk.open(fd, "/vol/content/slow");
    guest_clock::state().enabled = true;
    CHECK(!a.transfer(fd, kFsaReadFile, slow, 4));
    CHECK(guest_clock::is_paused());
    disk.send("abcd");
    CHECK(a.wait() == 4);
    CHECK(eventually([] { return !guest_clock::is_paused(); }));
    guest_clock::state().enabled = false;
}

// Registrations at namespace scope run before ios.cpp's own initializers (this file links first); the
// second replaces the first.
ios::Device *g_early_second;
std::unique_ptr<ios::Device> early_device(bool second) {
    auto device = std::make_unique<ios::Device>();
    if (second) g_early_second = device.get();
    return device;
}
const ios::Registration g_early_first("/dev/early", early_device(false));
const ios::Registration g_early_replacement("/dev/early", early_device(true));

} // namespace

int main() {
    if (ios::find_device("/dev/early") != g_early_second) {
        fprintf(stderr, "a registration at namespace scope was lost\n");
        return 1;
    }
    void *memory = mmap((void *)(PPC_DEFAULT_MEM_BASE + 0x10000000), 0x300000, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (memory == MAP_FAILED) {
        perror("mmap");
        return 2;
    }
    // The window's last page and the first one past it.
    if (mmap((void *)(PPC_DEFAULT_MEM_BASE + 0xFFFFF000), 0x2000, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED) {
        perror("mmap");
        return 2;
    }
    Process process;
    process.mem = (uint8_t *)PPC_DEFAULT_MEM_BASE;
    ProcessScope scope(&process);
    auto recorder = std::make_unique<Recorder>();
    auto special = std::make_unique<Recorder>();
    g_recorder = recorder.get();
    g_special = special.get();
    auto keeper = std::make_unique<Keeper>();
    g_keeper = keeper.get();
    ios::register_device("/dev/keep", std::move(keeper));
    ios::register_device("/dev/test", std::move(recorder));
    ios::register_device("/dev/test/special", std::move(special));

    test_open_and_handles();
    test_quota();
    test_ioctl();
    test_ioctlv();
    test_window();
    test_open_names();
    test_async();
    test_async_kept();
    test_pools();
    test_no_devices();
    test_camera_unavailable();
    test_fsa_containment();
    signal(SIGPIPE, SIG_IGN);
    test_fsa_answers_later();
    test_fsa_file_position();
    test_fsa_read_error();
    test_fsa_synchronous_request();
    test_fsa_exit_during_read(false);
    test_fsa_exit_during_read(true);
    test_fsa_exit_during_open();
    test_fsa_exit_during_close();
    test_fsa_exit_during_client_close();
    test_fsa_shutdown();
    test_fsa_frame_clock();
    test_exit_before_open_returns();
    test_slot_reused_during_open();
    test_exit_during_close();
    if (g_failures) fprintf(stderr, "%d checks failed\n", g_failures);
    else puts("ios_test: ok");
    // The callback thread is still waiting on the stand-in lock.
    fflush(nullptr);
    _Exit(g_failures ? 1 : 0);
}
