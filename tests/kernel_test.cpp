// Host test of the kernel layer: root's boot sequence up to the master switch (B-root 11.1 steps
// 1 to 7) with a fake root and master process, issued as the system calls coreinit makes, then a
// launch from the master through root's recycle (11.2). Also the host coreinit's OSDriver AutoInit.
//
// c++ -std=c++20 -Wall -Iruntime tests/kernel_test.cpp runtime/kernel.cpp -o kernel_test
//     -lpthread && ./kernel_test
#define PPC_GATHER_PIPE 1
#include "ios.h"
#include "iosu.h"
#include "kernel.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

// The program's link table, as a program built with the recompiled coreinit has it.
uint32_t bundle_link_or_zero(const char *name) {
    static const std::map<std::string, uint32_t> links = {
        {"Upid", 0x10013C20},       {"TitleId", 0x10013C10},        {"ForegroundBucketInit", 0x02015C60},
        {"DriverInit", 0x02009C70}, {"DriverRegister", 0x02009F9C},
    };
    auto found = links.find(name);
    return found == links.end() ? 0 : found->second;
}
uint32_t bundle_link(const char *name) {
    uint32_t addr = bundle_link_or_zero(name);
    if (!addr) throw std::runtime_error(std::string("no link ") + name);
    return addr;
}

// The parts of the runtime that kernel.cpp uses.
namespace latte {
void release_bucket() {}
void acquire_bucket() {}
}
namespace avm {
void translate_display_address(uint32_t) {}
}
namespace {
std::recursive_mutex g_lock;
std::condition_variable_any g_wake;
struct GuestCall {
    uint32_t function, args[4];
};
std::vector<GuestCall> g_guest_calls;
std::map<uint32_t, int> g_queue_messages;
std::map<Process *, std::array<uint8_t, 16>> g_last_system_messages;
std::map<std::string, ppc_func_t *> g_functions;
std::map<std::string, uint32_t> g_addresses;
iosu::TitleMemory g_prepared_memory;
int32_t g_launch_result;
constexpr uint32_t kTestCodegenBase = 0x101D0000;
} // namespace

// The generated code's gather pipe (gather_ir.ll).
extern "C" {
GatherPipe *ppc_gather_pipes;
void generated_gather_store(PPCContext *c, uint32_t ea, uint64_t value, uint32_t width);
uint32_t generated_gather_status(PPCContext *c);
}

__thread Process *tls_process;
__thread uint8_t *ppc_mem;
thread_local const char *tls_host_function;

void fatal(const char *format, ...) { throw std::runtime_error(format); }
void log_line(const char *, ...) {}
uint8_t *mapped_memory(uint32_t addr, uint32_t size) {
    if (addr < 0x10000000 || uint64_t(addr) + size > 0x10200000) return nullptr;
    return MEM(addr);
}
void ppc_log_write(const char *, size_t) {}
void sched_enter() { g_lock.lock(); }
[[noreturn]] void request_host_exit(int) { abort(); }
void sched_leave() { g_lock.unlock(); }
void sched_notify(const void *) { g_wake.notify_all(); }
void wake_threads_for_exit() { sched_notify(); }
void sched_wait(const void *) { g_wake.wait(g_lock); }
bool sched_wait_until(uint64_t deadline, const void *) {
    uint64_t now = os_ticks();
    if (now >= deadline) return false;
    g_wake.wait_for(g_lock, std::chrono::microseconds((deadline - now) * 1000000 / kTicksPerSecond));
    return true;
}
uint64_t os_ticks() {
    auto since = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::microseconds>(since).count() * kTicksPerSecond / 1000000;
}
uint32_t guest_call(PPCContext *, uint32_t addr, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    g_guest_calls.push_back({addr, {a0, a1, a2, a3}});
    return 0;
}
HleFunction::HleFunction(const char *name, ppc_func_t *fn) { g_functions[name] = fn; }
uint32_t hle_address(const char *name) {
    return g_addresses.emplace(name, 0xC8000000 + 4 * g_addresses.size()).first->second;
}
bool message_queue_empty(uint32_t queue) { return g_queue_messages[queue] == 0; }
bool sched_wait_host_ticks(uint64_t ticks, const void *key) { return sched_wait_until(os_ticks() + ticks, key); }
std::atomic<bool> g_paused;
std::atomic<uint64_t> g_pauses;
bool guest_is_paused() { return g_paused; }
uint64_t guest_pause_generation() { return g_pauses; }
std::vector<std::thread> g_workers;
bool start_host_worker(const char *, void (*body)(Process *), void (*)(Process *)) {
    g_workers.emplace_back([body, process = tls_process] {
        ProcessScope scope(process);
        body(process);
    });
    return true;
}
void message_queue_wait(uint32_t) { g_wake.wait(g_lock); }
uint32_t Arena::alloc(uint32_t bytes, int32_t) {
    uint32_t addr = base + size;
    size += (bytes + 3) & ~3u;
    return addr;
}

// The host coreinit's side (coreinit_proc.cpp). The fake processes run the recompiled coreinit, so
// no message goes to a host system queue.
void kernel::deliver_message(uint32_t) { throw std::runtime_error("message for a program on the host coreinit"); }

// Test the host coreinit's exports alongside the kernel mailbox.
namespace kernel {
void proc_deliver_message(uint32_t);
} // namespace kernel
void message_queue_create(uint32_t, uint32_t) {}
void message_queue_post(uint32_t queue, const std::array<uint8_t, 16> &message) {
    g_queue_messages[queue]++;
    g_last_system_messages[tls_process] = message;
}
#define deliver_message proc_deliver_message
#include "../runtime/coreinit_proc.cpp"
#include "check.h"
#include "process_stubs.h"
#undef deliver_message

// The side for programs on all of coreinit (contexts.cpp). The fake processes run only coreinit's
// exports, over the host scheduler.
bool kernel::runs_coreinit() { return false; }
bool kernel::kernel_info(uint32_t, uint32_t, uint32_t) { return false; }
bool kernel::context_syscall(PPCContext *, uint32_t) { return false; }
void kernel::wake_cores(Process &) {}
void kernel::end_contexts(Process &) {}
void audio_close_stream() {
    if (!current_process().exiting) throw std::runtime_error("closed a running title's stream");
}
void ios::close_process() {}
std::vector<Process *> g_ended_mounts;
void ios::end_mounts() { g_ended_mounts.push_back(tls_process); }
int32_t iosu::launch_title(uint32_t, uint64_t, TitleMemory &area) {
    area = g_prepared_memory;
    return g_launch_result;
}
uint32_t map_codegen_area(uint32_t size) {
    if (size != 4096) throw std::runtime_error("unexpected codegen size");
    return kTestCodegenBase;
}
void mem_commit(uint32_t addr, uint32_t size) {
    if (addr != 0xA0000000 || size != 0x1C000000) throw std::runtime_error("unexpected overlay range");
}
void iosu::close_title(uint32_t) {}
uint64_t os_time() { return os_ticks(); }
uint64_t title_id() { return current_bundle().title_id; }
void set_os_time(uint64_t) {}
std::pair<uint32_t, uint32_t> shared_font(uint32_t) { throw std::runtime_error("no shared fonts"); }

namespace {

constexpr uint64_t kMenuTitle = 0x0005001010040200ull, kSettingsTitle = 0x0005001010047100ull;
// The console is a European one. Without its settings, the kernel takes America's titles.
constexpr uint64_t kHomeMenuTitle = 0x000500301001020Aull;
constexpr uint64_t kDownloadManagementTitle = 0x000500301001820Aull;
constexpr uint64_t kBrowserTitle = 0x000500301001220Aull, kMiiverseTitle = 0x000500301001620Aull;
constexpr uint64_t kGameTitle = 0x00050000101ABC00ull;
constexpr uint32_t kBrowserUpid = 8, kMiiverseUpid = 9, kDownloadManagementUpid = 12;

Process g_root, g_master, g_settings, g_home_menu, g_applet, g_browser, g_dlmgr2, g_returned_menu;
int g_dlmgr_loads = 0;

bool g_driver_in_foreground = true;
kernel::HostDriverRegistration g_driver({
    "TestDriver",
    [] { g_driver_in_foreground = true; },
    [] { g_driver_in_foreground = false; },
});

// Calls a host function the kernel gave the guest, as coreinit's driver loops do.
uint32_t call(const char *name, uint32_t arg) {
    PPCContext c{};
    c.r[3] = arg;
    ProcessScope scope(&g_root);
    g_functions.at(name)(&c);
    return c.r[3];
}
constexpr uint32_t kError = 0xFFFFFFFF;

// A system call by a process on a core, as coreinit's stubs make it: the number in r0 << 8.
PPCContext sc(Process &process, uint32_t number, std::initializer_list<uint32_t> args = {}, uint32_t core = 1) {
    ProcessScope scope(&process);
    PPCContext c{};
    c.r[0] = number << 8;
    c.core = core;
    int reg = 3;
    for (uint32_t arg : args) c.r[reg++] = arg;
    kernel::syscall(&c, 0x0201E000);
    return c;
}
uint32_t result(Process &process, uint32_t number, std::initializer_list<uint32_t> args = {}, uint32_t core = 1) {
    return sc(process, number, args, core).r[3];
}
uint64_t result64(Process &process, uint32_t number) {
    PPCContext c = sc(process, number);
    return (uint64_t)c.r[3] << 32 | c.r[4];
}

uint32_t message(Process &process) { return result(process, 0x2E); }

void release_on_three_cores(Process &process) {
    for (uint32_t core : {0u, 2u, 1u}) CHECK(result(process, 0x28, {}, core) == 0);
}

// What the kernel keeps for a process is sized and counted by the process.
void test_kept_sizes() {
    constexpr uint32_t kData = 0x10000000, kPastEnd = 0x101FFFF0, kName = 0x10100600, kWords = 0x10100700;
    {
        ProcessScope scope(&g_root);
        st32(kData, 0xFFFFFFFF);
        PPCContext c{};
        c.r[3] = kWords;
        c.r[4] = kData;
        c.r[5] = 4;
        g_functions.at("OSGetCallArgs")(&c);
        CHECK(c.r[3] == 1 && ld32(kWords) == 0 && ld32(kData) == 0x00FFFFFF);
        st32(kData, 0xFFFFFFFF);
        CHECK(sc(g_root, 0x2F, {kData, 4}).r[4] == 0 && ld32(kData) == 0x00FFFFFF);
        CHECK(sc(g_root, 0x2F, {0, 4}).r[4] == 0);
        CHECK(sc(g_root, 0x2F, {0xFFFFFFFF, 4}).r[4] == kError);
        CHECK(result(g_root, 0x1A, {2, kPastEnd, 0x40C}) == 0);
        for (uint32_t type : {7u, 8u, 9u}) {
            st32(kData, 0xFFFFFFFF);
            CHECK(result(g_root, 0x1A, {type, kData, type == 7 ? 4u : type == 8 ? 0x24u : 0x40u}) == 1);
            CHECK(ld32(kData) == 0);
        }
    }
    // Arguments of a switch request: at most 256 bytes, all mapped.
    CHECK(result(g_root, 0x2A, {kernel::kTargetErrorDisplay, kData, 0x101}) == kError);
    CHECK(result(g_root, 0x2A, {kernel::kTargetErrorDisplay, kPastEnd, 0x100}) == kError);
    CHECK(result(g_root, 0x6C, {kData, 0x1001}) == kError);
    CHECK(result(g_root, 0x6C, {kPastEnd, 0xD4}) == kError);
    // Save areas, one per driver name.
    auto save = [&](const std::string &name) {
        {
            ProcessScope scope(&g_root);
            strcpy((char *)MEM(kName), name.c_str());
        }
        return result(g_root, 0x48, {kName, (uint32_t)name.size() + 1, kWords, 4});
    };
    CHECK(save(std::string(0x100, 'n')) == kError);
    for (int n = 0; n < 256; n++) CHECK(save("driver" + std::to_string(n)) == 0);
    CHECK(save("one more") == kError);
    CHECK(save("driver0") == 0);
    // Waiting kernel messages: the notification word counts them in 16 bits.
    for (int n = 0; n < 0xFFFF; n++) sc(g_root, 0x5A, {0x1234});
    CHECK(result(g_root, 0x5A, {0x1234}) == kError);
    uint32_t waiting = 0;
    while (message(g_root) == 0x1234) waiting++;
    CHECK(waiting == 0xFFFF);
}

// Power-off and a guest fault both leave kernel state behind until the
// session has stopped its cores. A later game must own a fresh foreground.
void test_session_reset() {
    {
        Process refused;
        ProcessScope scope(&refused);
        sched_enter();
        static std::string reason;
        kernel::crash_process = [](const char *message, const char *) { reason = message; };
        g_launch_result = -262152;
        CHECK(!kernel::create_process(&refused, kernel::kUpidGame, kGameTitle, false));
        CHECK(reason == "MCP refuses to launch 00050000101ABC00: -262152" && !kernel::master_title());
        kernel::crash_process = nullptr;
        g_launch_result = 0;
        sched_leave();
    }
    for (unsigned n = 0; n < 4; ++n) {
        Process title;
        title.mem = (uint8_t *)(PPC_DEFAULT_MEM_BASE * 2);
        ProcessScope scope(&title);
        sched_enter();
        kernel::create_process(&title, kernel::kUpidGame, kGameTitle + n, false);
        CHECK(kernel::master_title() == kGameTitle + n);
        CHECK(kernel::in_foreground());
        if (n % 2) CHECK(kernel::request_power_off() == &title);
        title.exiting = true;
        g_ended_mounts.clear();
        kernel::reset_session();
        CHECK(g_ended_mounts == std::vector<Process *>{&title});
        CHECK(!kernel::master_title() && !kernel::request_power_off());
        sched_leave();
    }
    g_ended_mounts.clear();
}

void test_boot() {
    // Step 1: root is the first process, so it owns the foreground.
    sched_enter();
    kernel::create_process(&g_root, kernel::kUpidRoot, 0, false);
    {
        ProcessScope scope(&g_root);
        PPCContext c{};
        kernel::start_process(&c);
    }
    sched_leave();
    CHECK(g_root.upid == 1);
    // A standalone program has no loader to resolve the default-title sentinel.
    CHECK(result(g_root, 0x2B, {0xFFFFFFFF, 0xFFFFFFFD}) == kError);
    CHECK(result(g_root, 0x2B, {0, 0}) == kError);
    // coreinit's bucket and driver setup run, then the host driver registers with the real
    // OSDriver_Register: (module, order, functions, context).
    CHECK(g_guest_calls.size() == 3);
    CHECK(g_guest_calls[0].function == 0x02015C60 && g_guest_calls[1].function == 0x02009C70);
    const GuestCall &registration = g_guest_calls[2];
    CHECK(registration.function == 0x02009F9C && registration.args[0] == 0 && registration.args[3] == 0);
    {
        ProcessScope scope(&g_root);
        CHECK(ld32(0x10013C20) == 1);
        uint32_t functions = registration.args[2];
        CHECK(ld32(functions + 4) == 0 && ld32(functions + 0x10) == 0);
        CHECK(ld32(functions) == hle_address("__KernelHostDriverName0"));
        CHECK(ld32(functions + 8) == hle_address("__KernelHostDriverAcquired"));
        CHECK(ld32(functions + 0xC) == hle_address("__KernelHostDriverReleased"));
        // No library exports them.
        for (const char *name : {"__KernelHostDriverName0", "__KernelHostDriverName3", "__KernelHostDriverAcquired",
                                 "__KernelHostDriverReleased"})
            CHECK(hle_internal_names().contains(name));
        // The name does not depend on the context passed.
        CHECK(guest_string(call("__KernelHostDriverName0", 7)) == "TestDriver");
    }
    call("__KernelHostDriverReleased", 0);
    CHECK(!g_driver_in_foreground);
    call("__KernelHostDriverAcquired", 0);
    CHECK(g_driver_in_foreground);
    // The context is the guest's: one past the registered drivers is refused.
    for (uint32_t index : {1u, 0x1000u, 0xFFFFFFFFu}) {
        CHECK(call("__KernelHostDriverAcquired", index) == kError);
        CHECK(call("__KernelHostDriverReleased", index) == kError);
    }
    CHECK(g_driver_in_foreground);

    // Step 2: boot information for a warm boot, and the notification word.
    constexpr uint32_t kInfo = 0x10100000;
    {
        ProcessScope scope(&g_root);
        memset(MEM(kInfo), 0xFF, 0x500);
    }
    CHECK(result(g_root, 0x1A, {2, kInfo, 0x40C, 0}) == 1);
    {
        ProcessScope scope(&g_root);
        CHECK(ld32(kInfo + 8) == 0 && ld32(kInfo + 0x408) == 0 && ld32(kInfo + 0x40C) == 0xFFFFFFFF);
    }
    uint32_t notify = result(g_root, 0x27);
    CHECK(notify != 0);
    CHECK(result(g_root, 0x27) == notify);
    PPCContext bucket = sc(g_root, 0x29);
    CHECK(bucket.r[3] == 0xE0000000 && bucket.r[4] == 0x04000000);
    CHECK(result(g_root, 0x68) == 0);
    test_kept_sizes();

    {
        ProcessScope scope(&g_root);
        constexpr char key[] = "REDPRO2_ROOT";
        constexpr uint32_t output = kInfo + 0x100;
        memcpy(MEM(kInfo), key, sizeof(key));
        st32(output, 0x12345678);
        CHECK(result(g_root, 0x22, {kInfo, sizeof(key), output, 4}) == 1);
        CHECK(ld32(output) == 0x12345678);
    }

    // Step 3: the error display has no process; its stand-in takes the release and hands the
    // foreground back. The error arguments are kept for it.
    {
        ProcessScope scope(&g_root);
        memset(MEM(kInfo), 0x55, 0xD4);
    }
    CHECK(result(g_root, 0x6C, {kInfo, 0xD4}) == 0);
    CHECK(result(g_root, 0x2A, {kernel::kTargetErrorDisplay, 0, 0}) == 0);
    {
        ProcessScope scope(&g_root);
        CHECK(ld32(notify) == (1 | 0x70000));
    }
    CHECK(result(g_root, 0x2A, {kernel::kTargetErrorDisplay, 0, 0}) == kError);
    PPCContext target = sc(g_root, 0x69);
    CHECK(target.r[3] == 1 && target.r[4] == 6);
    CHECK(message(g_root) == kernel::kRelease);
    CHECK(message(g_root) == kernel::kNoMessage);
    {
        ProcessScope scope(&g_root);
        CHECK(ld32(notify) == 0);
    }
    CHECK(result(g_root, 0x49) == 0);
    CHECK(result(g_root, 0x28, {}, 0) == 0);
    CHECK(result(g_root, 0x28, {}, 2) == 0);
    CHECK(message(g_root) == kernel::kNoMessage);
    CHECK(result(g_root, 0x28, {}, 1) == 0);
    CHECK(message(g_root) == kernel::kAcquire);
    CHECK(result64(g_root, 0x61) == 0);
    CHECK(result(g_root, 0x6A) == 0);
    CHECK(result64(g_root, 0x61) == 0x000500301001110Aull);
    CHECK(result(g_root, 0x69) == kError);
    CHECK(sc(g_root, 0x29).r[3] == 0xE0000000);

    // The same for the HOME Menu, which root starts next on a retail console (Root_Start_HBM).
    CHECK(result(g_root, 0x2A, {kernel::kTargetHomeMenu, 0, 0}) == 0);
    CHECK(message(g_root) == kernel::kRelease);
    release_on_three_cores(g_root);
    CHECK(message(g_root) == kernel::kAcquire);
    CHECK(result(g_root, 0x6A) == 0);
    CHECK(result64(g_root, 0x61) == 0x000500301001010Aull);

    // Step 4: no master yet. coreinit retries ("Process 0 not found (yet)").
    CHECK(result(g_root, 0x2A, {kernel::kTargetMaster, 0, 0}) == 2);
    CHECK(message(g_root) == kernel::kNoMessage);
    // Releasing without a switch pending changes nothing.
    CHECK(result(g_root, 0x28) == kError);
}

void test_master_switch() {
    // Step 5: the master exists, not started yet. The kernel tells coreinit that no title starts
    // delayed.
    sched_enter();
    kernel::create_process(&g_master, kernel::kUpidMenu, kMenuTitle, true);
    sched_leave();
    CHECK(result(g_master, 0x68) == 0);
    CHECK(result(g_master, 0x7A, {2, 0}) == 0);
    CHECK(result64(g_master, 0x7D) == uint32_t(-2));
    CHECK(result64(g_root, 0x7D) == kError);
    CHECK(sc(g_master, 0x29).r[3] == 0 && sc(g_master, 0x29).r[4] == 0);
    constexpr uint32_t kArgs = 0x10100000, kBuffer = 0x10100100;
    {
        ProcessScope scope(&g_root);
        memcpy(MEM(kArgs), "ARGS", 4);
        PPCContext c{};
        c.r[3] = kArgs;
        c.r[4] = 4;
        g_functions.at("__OSAppendCopyData")(&c);
        CHECK(c.r[3] == 1);
        CHECK(call("__OSGetCopyDataSize", 0) == 4);
        CHECK(call("__OSResizeCopyData", 5) == 0);
        CHECK(call("__OSResizeCopyData", 4) == 0);
        CHECK(call("__OSResizeCopyData", 3) == 1);
        CHECK(call("__OSGetCopyDataPtr", 0) == 0xE2800004);
        c.r[3] = kArgs;
        c.r[4] = 0x400000 - 6;
        g_functions.at("__OSAppendCopyData")(&c);
        CHECK(c.r[3] == 0);
    }
    CHECK(result(g_root, 0x2A, {kernel::kTargetMaster, kArgs, 4}) == 0);
    CHECK(message(g_root) == kernel::kRelease);
    CHECK(message(g_master) == kernel::kNoMessage);

    // Step 6 and 7: root releases on its three cores; the master gets the foreground, root's
    // arguments and the copy data.
    release_on_three_cores(g_root);
    CHECK(sc(g_root, 0x29).r[3] == 0);
    CHECK(sc(g_master, 0x29).r[3] == 0xE0000000);
    CHECK(message(g_root) == kernel::kNoMessage);
    CHECK(result64(g_root, 0x61) == 0);
    CHECK(message(g_master) == kernel::kAcquire);
    CHECK(result(g_master, 0x6A) == 0);
    CHECK(result64(g_root, 0x61) == kMenuTitle);
    CHECK(call("__OSGetCopyDataPtr", 0) == 0);
    CHECK(call("__OSGetCopyDataSize", 0) == 0);
    {
        ProcessScope scope(&g_master);
        memset(MEM(kBuffer), 0xFF, 9);
    }
    PPCContext args = sc(g_master, 0x2F, {kBuffer, 8});
    CHECK(args.r[3] == kernel::kUpidRoot && args.r[4] == 0);
    {
        ProcessScope scope(&g_master);
        CHECK(memcmp(MEM(kBuffer), "ARGS", 4) == 0 && !ld32(kBuffer + 4) && ld8(kBuffer + 8) == 0xFF);
        CHECK(ld32(0xE2800000) == 3 && memcmp(MEM(0xE2800004), "ARG", 3) == 0);
        PPCContext c{};
        g_functions.at("__OSClearCopyData")(&c);
        CHECK(ld32(0xE2800000) == 0);
    }
    // Only the owner of the foreground can release it.
    CHECK(result(g_root, 0x28) == kError);
}

void test_waits() {
    // A blocked receive on the system queue wakes for a kernel message.
    constexpr uint32_t kQueue = 0x10098D28;
    std::atomic<bool> woke = false;
    std::thread waiter([&] {
        ProcessScope scope(&g_master);
        kernel::wait_system_message(kQueue);
        woke = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!woke);
    CHECK(result(g_master, 0x2A, {kernel::kTargetRoot, 0, 0}) == 0);
    waiter.join();
    CHECK(woke);
    CHECK(message(g_master) == kernel::kRelease);

    // A policy request comes back to the caller.
    CHECK(result(g_master, 0x5A, {0xCCC0FFEE}) == 0);
    CHECK(message(g_master) == 0xCCC0FFEE);

    // The kernel wait returns after a moment even with nothing to report.
    auto start = std::chrono::steady_clock::now();
    CHECK(result(g_root, 0x2C) == 0);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));

    bool refused = false;
    try {
        sc(g_root, 0x99);
    } catch (const std::runtime_error &) {
        refused = true;
    }
    CHECK(refused);
}

// The whole system's loader, for the titles that have a program in these tests.
bool g_menu_available = true, g_game_available = false, g_home_menu_available = true;
bool has_title(uint64_t title) {
    if (title == kGameTitle) return g_game_available;
    if (title == kMenuTitle) return g_menu_available;
    if (title == kHomeMenuTitle) return g_home_menu_available;
    return title == kSettingsTitle || title == kDownloadManagementTitle || title == kBrowserTitle;
}
Process *load(uint64_t title) {
    if (title == kMenuTitle) return &g_returned_menu;
    if (title == kSettingsTitle || title == kGameTitle) return &g_settings;
    if (title == kHomeMenuTitle) return g_home_menu_available ? &g_home_menu : nullptr;
    if (title == kBrowserTitle) return &g_browser;
    if (title == kDownloadManagementTitle) return g_dlmgr_loads++ == 0 ? &g_applet : &g_dlmgr2;
    return nullptr;
}
std::vector<Process *> g_started;
void start(Process *process) { g_started.push_back(process); }
bool started(Process &process) { return std::find(g_started.begin(), g_started.end(), &process) != g_started.end(); }

// What the loader heard: the title the interface shows as running, the titles without a program that were
// opened, and how often the run was asked to end.
uint64_t g_shown_title;
std::vector<uint64_t> g_missing;
uint64_t g_wanted; // the app that a missing HOME Menu was to open
int g_leaves = 0;
uint64_t g_uncompiled;
// How the loader answers a launch that needs a compile, which it is asked without the runtime lock.
std::function<kernel::Compiled()> g_compile = [] { return kernel::Compiled::NotOffered; };
std::vector<uint64_t> g_compiles;
kernel::Compiled compile(uint64_t title) {
    std::thread([] {
        CHECK(g_lock.try_lock());
        g_lock.unlock();
    }).join();
    g_compiles.push_back(title);
    return g_compile();
}

// Runs a test that ends in a state the next ones cannot go on from.
void apart(void (*test)()) {
    fflush(stderr);
    const pid_t child = fork();
    if (!child) {
        g_failures = 0;
        test();
        _exit(g_failures ? 1 : 0);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
}

void exit_title(Process &process) {
    g_ended_mounts.clear();
    sched_enter();
    {
        ProcessScope scope(&process);
        CHECK(kernel::exit_process());
    }
    sched_leave();
    CHECK(g_ended_mounts == std::vector<Process *>{&process});
}

// The Menu starts a game that has no program.
constexpr uint32_t kGameArgs = 0x10100700;
uint32_t launch_game(Process &caller = g_master) {
    ProcessScope scope(&caller);
    memcpy(MEM(kGameArgs), "arg\0", 5);
    return result(caller, 0x2B, {uint32_t(kGameTitle >> 32), uint32_t(kGameTitle), kGameArgs, 5});
}
// What root starts once the master is gone.
uint64_t next_title() {
    static uint64_t loaded;
    exit_title(g_master);
    CHECK(result(g_root, 0x2B, {0xFFFFFFFF, 0xFFFFFFFD}) == 0);
    std::vector<std::thread> cores;
    for (uint32_t core : {0u, 2u}) cores.emplace_back([core] { result(g_root, 0x73, {}, core); });
    result(g_root, 0x73, {}, 1);
    for (std::thread &core : cores) core.join();
    sched_enter();
    loaded = kernel::master_title();
    sched_leave();
    return loaded;
}

void test_compile_done() {
    g_compile = [] {
        // Another thread's launch and root's messages change nothing meanwhile.
        CHECK(launch_game() == kError);
        CHECK(message(g_master) == kernel::kNoMessage);
        g_game_available = true;
        return kernel::Compiled::Yes;
    };
    CHECK(launch_game() == 0);
    CHECK(g_compiles == std::vector<uint64_t>{kGameTitle});
    CHECK(message(g_master) == kernel::kExit && message(g_master) == kernel::kNoMessage);
    CHECK(next_title() == kGameTitle && !g_leaves);
    ProcessScope scope(&g_settings);
    PPCContext c{};
    sched_enter();
    kernel::start_process(&c);
    sched_leave();
    CHECK(c.r[3] == 1 && guest_string(ld32(c.r[4])) == "arg");
}

void check_menu_restart() {
    CHECK(message(g_master) == kernel::kExit && message(g_master) == kernel::kNoMessage);
    const uint64_t title = next_title();
    CHECK(title == kMenuTitle && !g_leaves);
    if (title != kMenuTitle) return;
    PPCContext c{};
    ProcessScope scope(&g_returned_menu);
    sched_enter();
    kernel::start_process(&c);
    sched_leave();
    CHECK(c.r[3] == 0);
}

// Canceled or failed, or built and still refused by the loader: the Menu starts in place of the game.
template<kernel::Compiled Outcome>
void test_compile_failed() {
    g_compile = [] { return Outcome; };
    CHECK(launch_game() == 0);
    check_menu_restart();
    // Only a program that was built and does not load is news to the window.
    CHECK(g_missing.size() == (Outcome == kernel::Compiled::Yes));
}

// A system app cannot be compiled on demand. Name the missing app and restart the Menu without its arguments.
void test_missing_system_app() {
    constexpr char path[] = "/vol/storage_mlc01/sys/title/00050010/10047200";
    constexpr uint32_t kPath = 0x10100300;
    {
        ProcessScope scope(&g_master);
        memcpy(MEM(kPath), path, sizeof path);
        memcpy(MEM(kGameArgs), "arg\0", 5);
    }
    CHECK(result(g_master, 0x62, {kPath, sizeof path, kGameArgs, 5}) == 0);
    CHECK(g_missing == std::vector<uint64_t>{0x0005001010047200ull});
    check_menu_restart();
}

// Without a Menu, or for a game that nobody can compile, the run ends once the master has exited.
template<kernel::Compiled Outcome, bool Menu>
void test_compile_ends() {
    g_menu_available = Menu;
    g_compile = [] { return Outcome; };
    CHECK(launch_game() == 0);
    CHECK(g_uncompiled == (Outcome == kernel::Compiled::NotOffered ? kGameTitle : 0));
    CHECK(message(g_master) == kernel::kExit && !g_leaves);
    CHECK(launch_game() == 0 && message(g_master) == kernel::kNoMessage && !g_leaves);
    exit_title(g_master);
    CHECK(message(g_root) != 0xAAFECAAA && !g_leaves);
    CHECK(result(g_root, 0x2B, {0xFFFFFFFF, 0xFFFFFFFD}) == kError && g_leaves == 1);
}

// The user stops the run during the compile. The title that asked gets its EXIT from the power-off alone.
void test_compile_stopped() {
    static std::atomic<bool> waiting, stopped;
    g_compile = [] {
        waiting = true;
        while (!stopped) std::this_thread::yield();
        return kernel::Compiled::Stopped;
    };
    std::thread launch([] { CHECK(launch_game() == kError); });
    while (!waiting) std::this_thread::yield();
    stopped = true;
    launch.join();
    CHECK(message(g_master) == kernel::kNoMessage && !g_leaves);
}

// The window's answer and the end of the run cross.
void test_compile_crossed() {
    g_compile = [] {
        sched_enter();
        CHECK(kernel::request_power_off() == &g_settings);
        sched_leave();
        g_game_available = true;
        return kernel::Compiled::Yes;
    };
    CHECK(launch_game(g_settings) == kError);
    CHECK(message(g_settings) == kernel::kExit && message(g_settings) == kernel::kNoMessage);
}

void test_launch() {
    CHECK(!kernel::has_home_menu());
    sched_enter();
    kernel::boot_system({load, start, [] { return kSettingsTitle; },
                         [](Process *) { g_shown_title = kernel::master_title(); }, has_title,
                         [] { return kMenuTitle; },
                         [](uint64_t title, uint64_t wanted) {
                             g_missing.push_back(title);
                             g_wanted = wanted;
                         },
                         [] { g_leaves++; }, compile, [](uint64_t id) { g_uncompiled = id; }});
    CHECK(kernel::has_home_menu());
    sched_leave();
    // test_waits left the master's switch to root pending.
    apart(test_compile_stopped);
    release_on_three_cores(g_master);
    CHECK(message(g_root) == kernel::kAcquire);
    CHECK(result(g_root, 0x6A) == 0);

    apart(test_compile_done);
    apart(test_compile_failed<kernel::Compiled::No>);
    apart(test_compile_failed<kernel::Compiled::Yes>);
    apart(test_missing_system_app);
    apart(test_compile_ends<kernel::Compiled::No, false>);
    apart(test_compile_ends<kernel::Compiled::NotOffered, true>);

    // The master launches a title: the kernel prepares it and tells the master to exit.
    constexpr uint32_t kPath = 0x10100300, kArgs = 0x10100400;
    constexpr char path[] = "/vol/storage_mlc01/sys/title/00050010/10047100";
    constexpr char args[] = "set.rpx\0mode\0";
    {
        ProcessScope scope(&g_master);
        memcpy(MEM(kPath), path, sizeof path);
        memcpy(MEM(kArgs), args, sizeof args);
        static constexpr RecompBundle menu{.title_id = kMenuTitle};
        g_master.bundle = &menu;
        constexpr uint32_t kVector = kArgs + 32;
        st32(kVector, kArgs);
        st32(kVector + 4, kArgs + 8);
        PPCContext restart{};
        restart.r[3] = 2;
        restart.r[4] = kVector;
        g_functions.at("OSRestartGame")(&restart);
        CHECK(restart.r[3] == 0 && message(g_master) == kernel::kExit);
        for (bool list : {false, true}) {
            PPCContext launch{};
            launch.r[3] = kPath;
            launch.r[4] = sizeof path;
            launch.r[5] = 2;
            launch.r[6] = list ? kArgs : kVector;
            launch.r[7] = kArgs + 8;
            g_functions.at(list ? "OSLaunchTitleByPathl" : "OSLaunchTitleByPathv")(&launch);
            CHECK(launch.r[3] == 0 && message(g_master) == kernel::kExit);
        }
    }
    CHECK(result(g_master, 0x62, {kPath, sizeof path, kArgs, sizeof args}) == 0);
    CHECK(message(g_master) == kernel::kExit);
    // The caller frees its buffer. Failed requests must preserve both the title and its arguments.
    {
        ProcessScope scope(&g_master);
        memset(MEM(kArgs), 0xAA, sizeof args);
    }
    CHECK(result(g_master, 0x2B, {0x00050010, 0x10040100, kArgs, sizeof args}) == kError);
    CHECK(result(g_master, 0x2B, {0x00050010, 0x10040100, kArgs, 4097}) == kError);
    CHECK(message(g_master) == kernel::kNoMessage);
    // Root's own request (OSLaunchTitlel(-1, -3)) keeps that title; RECYCLE waits for the master.
    CHECK(result(g_root, 0x2B, {0xFFFFFFFF, 0xFFFFFFFD, 0, 0}) == 0);
    CHECK(message(g_root) == kernel::kNoMessage);
    exit_title(g_master);
    CHECK(message(g_root) == 0xAAFECAAA);
    // Root's recycle on its three cores creates the prepared title's process. Cores 0 and 2 wait
    // in it until core 1 is in too.
    std::atomic<int> recycled = 0;
    g_prepared_memory.overlay_arena = true;
    std::vector<std::thread> cores;
    for (uint32_t core : {0u, 2u})
        cores.emplace_back([&, core] {
            CHECK(result(g_root, 0x73, {}, core) == 0);
            recycled++;
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(recycled == 0);
    CHECK(result(g_root, 0x73, {}, 1) == 0);
    for (std::thread &core : cores) core.join();
    CHECK(recycled == 2);
    CHECK(g_settings.upid == kernel::kUpidGame);
    g_prepared_memory = {};
    CHECK(result64(g_settings, 0x7D) == 0xA00000001C000000ull);
    CHECK(result64(g_settings, 0x7D) == kError);
    CHECK(result(g_settings, 0x7E) == 0);
    CHECK(result(g_settings, 0x7E) == kError);
    CHECK(result64(g_settings, 0x7D) == 0xA00000001C000000ull);
    CHECK(result(g_settings, 0x1A, {3, kArgs, 4}) == 1);
    {
        ProcessScope scope(&g_settings);
        CHECK(!memcmp(MEM(kArgs), args, 3) && !ld8(kArgs + 3));
    }
    CHECK(result(g_settings, 0x1A, {3, kArgs, 4096}) == 1);
    {
        ProcessScope scope(&g_settings);
        CHECK(memcmp(MEM(kArgs), args, sizeof args) == 0);
        PPCContext c{};
        sched_enter();
        kernel::start_process(&c);
        sched_leave();
        CHECK(c.r[3] == 2);
        CHECK(guest_string(ld32(c.r[4])) == "set.rpx");
        CHECK(guest_string(ld32(c.r[4] + 4)) == "mode");
        CHECK(ld32(c.r[4] + 8) == 0);
        uint32_t argv = c.r[4];
        c.r[3] = kArgs;
        c.r[4] = kArgs + 4;
        g_functions.at("OSGetArgcArgv")(&c);
        CHECK(ld32(kArgs) == 2 && ld32(kArgs + 4) == argv);
    }
}

// The running title asks for a HOME Menu that has no program, with this copy data. The interface hears of it
// and of the app it was to open, and the title goes on.
void check_home_menu_missing(std::string_view request, uint64_t wanted) {
    {
        ProcessScope scope(&g_settings);
        constexpr uint32_t kCopyData = kernel::kBucketBase + kernel::kBucketFreeAreaSize;
        st32(kCopyData, request.size());
        memcpy(MEM(kCopyData + 4), request.data(), request.size());
    }
    g_missing.clear();
    g_wanted = ~0ull;
    CHECK(result(g_settings, 0x2A, {kernel::kTargetHomeMenu, 0, 0}) == 0);
    CHECK(g_missing == std::vector<uint64_t>{kHomeMenuTitle} && g_wanted == wanted);
    CHECK(message(g_settings) == kernel::kRelease);
    release_on_three_cores(g_settings);
    g_workers.back().join();
    CHECK(message(g_settings) == kernel::kAcquire && message(g_settings) == kernel::kNoMessage);
    CHECK(result(g_settings, 0x6A) == 0);
    CHECK(!g_settings.exiting && !g_leaves);
}

void test_home_menu_missing() {
    using namespace std::string_literals;
    g_home_menu_available = false;
    CHECK(!kernel::has_home_menu() && g_missing.empty());
    // What sysapp sends: the caller's own arguments, then the request.
    const std::string caller = "\0\x05\0\x10\x10\x04\x01\0<sys:caller_id size=8><sys:pack size=29>"s;
    const std::string overlay = "\0\0\0\2<mode size=4>"s;
    check_home_menu_missing(caller + "Browser<switch_app size=7>" + overlay, kBrowserTitle);
    check_home_menu_missing(caller + "DownloadMgr<switch_app size=11>" + overlay, kDownloadManagementTitle);
    check_home_menu_missing(caller + "\0\x05\0\x10\x10\x04\x71\0<sys:launch_title size=8>\0\0\0\7<mode size=4>"s,
                            kSettingsTitle);
    check_home_menu_missing(caller + "\0\0\0\x0b<mode size=4>"s, 0x000500101004D200);
    // Requests that open no app, or name none that is known.
    check_home_menu_missing("", 0);
    check_home_menu_missing(caller + "\0\0\0\4<mode size=4>"s, 0);
    check_home_menu_missing(caller + "Other<switch_app size=5>" + overlay, 0);
    // An earlier request among the caller's arguments is not this one.
    check_home_menu_missing("Browser<switch_app size=7>" + overlay + caller + "\0\0\0\4<mode size=4>"s, 0);
    // A title can write anything there.
    for (const std::string &bad :
         {"Browser<switch_app size=7>"s, "<mode size=4>"s, "Browser<switch_app size=7><mode size=0>"s,
          "Browser<switch_app size=99>" + overlay, "Browser<switch_app size=-7>" + overlay,
          "Browser<switch_app size=7x>" + overlay, "Browser<switch_app>" + overlay,
          "\x05<sys:launch_title size=1>" + overlay, "mode size=4>"s, ">"s})
        check_home_menu_missing(bad, 0);
    {
        ProcessScope scope(&g_settings);
        st32(kernel::kBucketBase + kernel::kBucketFreeAreaSize, 0xFFFFFFFF);
    }
    g_wanted = ~0ull;
    CHECK(result(g_settings, 0x2A, {kernel::kTargetHomeMenu, 0, 0}) == 0 && g_wanted == 0);
}

// A sysapp launch from the master (B-root 11.3): the master switches to the HOME Menu, which the
// kernel creates as UPID 5 and which relaunches the default title. The master exits in the
// background; the foreground then goes from the HOME Menu to root, which recycles. A title the
// kernel created starts when it first gets the foreground, in place of an acquire.
void test_home_menu() {
    CHECK(result(g_root, 0x2A, {kernel::kTargetMaster, 0, 0}) == 0);
    CHECK(message(g_root) == kernel::kRelease);
    CHECK(!started(g_settings));
    release_on_three_cores(g_root);
    CHECK(started(g_settings));
    CHECK(message(g_settings) == kernel::kNoMessage);
    apart(test_compile_crossed);
    apart(test_home_menu_missing);

    constexpr uint32_t kArgs = 0x10100200, kBuffer = 0x10100300;
    {
        ProcessScope scope(&g_settings);
        memset(MEM(kArgs), 'X', 0x100);
        memcpy(MEM(kArgs), "TAG4", 4);
    }
    CHECK(result(g_settings, 0x2A, {kernel::kTargetHomeMenu, kArgs, 0x100}) == 0);
    CHECK(g_home_menu.upid == kernel::kUpidHomeMenu);
    CHECK(message(g_settings) == kernel::kRelease);
    release_on_three_cores(g_settings);
    CHECK(started(g_home_menu));
    // The game is still what runs while the HOME Menu is over it.
    CHECK(g_shown_title == kSettingsTitle);
    CHECK(message(g_home_menu) == kernel::kNoMessage);
    {
        ProcessScope scope(&g_home_menu);
        memset(MEM(kBuffer), 0xFF, 0x101);
    }
    PPCContext args = sc(g_home_menu, 0x2F, {kBuffer, 0x100});
    CHECK(args.r[3] == kernel::kUpidGame);
    {
        ProcessScope scope(&g_home_menu);
        CHECK(memcmp(MEM(kBuffer), "TAG4", 4) == 0 && ld8(kBuffer + 0xFE) == 'X' && ld8(kBuffer + 0xFF) == 0 &&
              ld8(kBuffer + 0x100) == 0xFF);
    }

    // Resume targets the caller's UPID directly. Open HOME again to close the title.
    CHECK(result(g_home_menu, 0x2A, {args.r[3], 0, 0}) == 0);
    CHECK(message(g_home_menu) == kernel::kRelease);
    release_on_three_cores(g_home_menu);
    CHECK(message(g_settings) == kernel::kAcquire);
    CHECK(result(g_settings, 0x6A) == 0);
    CHECK(result(g_settings, 0x2A, {kernel::kTargetHomeMenu, 0, 0}) == 0);
    CHECK(message(g_settings) == kernel::kRelease);
    release_on_three_cores(g_settings);
    CHECK(message(g_home_menu) == kernel::kAcquire);
    CHECK(result(g_home_menu, 0x6A) == 0);

    // Close Software needs the configured Menu even when boot chose another title. Without it the run ends,
    // after the game's own exit and the HOME Menu's release.
    apart([] {
        g_menu_available = false;
        ProcessScope scope(&g_home_menu);
        strcpy((char *)MEM(kBuffer), "/vol/storage_mlc01/sys/title/00050010/10040100");
        PPCContext c{};
        g_functions.at("OSLaunchTitlel")(&c);
        CHECK(c.r[3] == 0);
        CHECK(result(g_home_menu, 0x2B, {0xFFFFFFFF, 0xFFFFFFFD}) == 0);
        CHECK(result(g_home_menu, 0x62, {kBuffer, 48}) == 0);
        CHECK(message(g_settings) == kernel::kExit && message(g_settings) == kernel::kNoMessage);
        CHECK(message(g_home_menu) == kernel::kNoMessage);
        exit_title(g_settings);
        CHECK(message(g_home_menu) == kernel::kReleaseShutdown);
        release_on_three_cores(g_home_menu);
        CHECK(message(g_root) == kernel::kAcquire && !g_leaves);
        CHECK(result(g_root, 0x6A) == 0);
        CHECK(result(g_root, 0x2B, {0xFFFFFFFF, 0xFFFFFFFD}) == kError && g_leaves == 1);
    });
    {
        ProcessScope scope(&g_home_menu);
        PPCContext c{};
        c.r[3] = 0xFFFFFFFF;
        c.r[4] = 0xFFFFFFFD;
        c.r[5] = 6;
        c.r[6] = 0xFFFFFFFC;
        g_functions.at("OSLaunchTitlev")(&c);
        CHECK(c.r[3] == kError);
        strcpy((char *)MEM(kArgs), "a");
        strcpy((char *)MEM(kArgs + 4), "last");
        for (int i = 6; i <= 10; i++) c.r[i] = kArgs;
        c.r[1] = kBuffer;
        st32(kBuffer + 8, kArgs + 4);
        g_functions.at("OSLaunchTitlel")(&c);
        CHECK(c.r[3] == 0);
    }
    CHECK(message(g_settings) == kernel::kExit);
    CHECK(message(g_home_menu) == kernel::kNoMessage);
    exit_title(g_settings);
    CHECK(message(g_home_menu) == kernel::kReleaseShutdown);
    {
        ProcessScope scope(&g_home_menu);
        memset(MEM(kBuffer), 0xFF, 12);
    }
    CHECK(result(g_home_menu, 0x1A, {0x11, kBuffer, 12}) == 1);
    {
        ProcessScope scope(&g_home_menu);
        CHECK(ld64(kBuffer) == 0 && ld32(kBuffer + 8) == 0xFFFFFFFF);
    }
    release_on_three_cores(g_home_menu);
    CHECK(message(g_root) == kernel::kAcquire);
    CHECK(result(g_root, 0x6A) == 0);
    CHECK(sc(g_root, 0x2F, {kBuffer, 0}).r[3] == kernel::kUpidHomeMenu);
    CHECK(result(g_root, 0x2B, {0xFFFFFFFF, 0xFFFFFFFD, 0, 0}) == 0);
    CHECK(message(g_root) == 0xAAFECAAA);
    std::vector<std::thread> cores;
    for (uint32_t core : {0u, 2u}) cores.emplace_back([&, core] { CHECK(result(g_root, 0x73, {}, core) == 0); });
    CHECK(result(g_root, 0x73, {}, 1) == 0);
    for (std::thread &core : cores) core.join();
    CHECK(g_returned_menu.upid == kernel::kUpidMenu);
    CHECK(result(g_returned_menu, 0x1A, {3, kBuffer, 32}) == 1);
    {
        ProcessScope scope(&g_returned_menu);
        constexpr char args[] = "a\0a\0a\0a\0a\0last\0";
        CHECK(memcmp(MEM(kBuffer), args, sizeof args) == 0);
    }
    {
        ProcessScope scope(&g_root);
        CHECK(kernel::master_title() == kMenuTitle);
    }
    CHECK(result(g_root, 0x2A, {kernel::kUpidGame, 0, 0}) == 2);
}

// An applet the HOME Menu switches to starts as its UPID. Closed, Download Management switches back
// and exits before it releases the foreground, which then goes to the HOME Menu.
void test_applet() {
    CHECK(result(g_root, 0x2A, {kernel::kTargetHomeMenu, 0, 0}) == 0);
    CHECK(message(g_root) == kernel::kRelease);
    release_on_three_cores(g_root);
    CHECK(message(g_home_menu) == kernel::kAcquire);
    CHECK(result(g_home_menu, 0x6A) == 0);

    g_prepared_memory = {4096, 0x80000001};
    CHECK(result(g_home_menu, 0x2A, {kDownloadManagementUpid, 0, 0}) == 0);
    g_prepared_memory = {};
    CHECK(message(g_home_menu) == kernel::kRelease);
    release_on_three_cores(g_home_menu);
    CHECK(started(g_applet));
    CHECK(g_applet.upid == kDownloadManagementUpid);
    CHECK(result64(g_applet, 0x4E) == ((uint64_t(kTestCodegenBase) << 32) | 4096));
    CHECK(result(g_applet, 0x76) == 0x80000001);
    CHECK(result(g_applet, 0x6E, {1}) == 0 && result(g_applet, 0x77) == 1);
    CHECK(result64(g_home_menu, 0x4E) == 0 && result(g_home_menu, 0x77) == 0);
    {
        ProcessScope scope(&g_applet);
        st32(kTestCodegenBase, 0xCAFEBABE);
        CHECK(result(g_applet, 0x78, {kTestCodegenBase + 4092, kTestCodegenBase, 4}) == 0);
        CHECK(ld32(kTestCodegenBase + 4092) == 0xCAFEBABE);
        CHECK(result(g_applet, 0x78, {kTestCodegenBase + 4093, kTestCodegenBase, 4}) == kError);
        CHECK(result(g_applet, 0x78, {kTestCodegenBase, 0xFFFFFFFC, 8}) == kError);
    }

    CHECK(result(g_applet, 0x2A, {kernel::kTargetHomeMenu, 0, 0}) == 0);
    CHECK(message(g_applet) == kernel::kRelease);
    exit_title(g_applet);
    CHECK(message(g_home_menu) == kernel::kAcquire);
    CHECK(message(g_root) == kernel::kNoMessage);
}

// Overlay applets share one address space. When the HOME Menu opens a second applet while an
// earlier one (such as the Internet Browser) stayed resident in the background, the kernel posts
// EXIT to the background applet and returns "not found yet" until it exits, then loads the new one.
void test_applet_eviction() {
    CHECK(result(g_home_menu, 0x6A) == 0);
    // Open the Browser (UPID 8) and switch back to HOME without exiting.
    CHECK(result(g_home_menu, 0x2A, {kBrowserUpid, 0, 0}) == 0);
    CHECK(message(g_home_menu) == kernel::kRelease);
    release_on_three_cores(g_home_menu);
    CHECK(started(g_browser));
    CHECK(g_browser.upid == kBrowserUpid);
    CHECK(result(g_browser, 0x2A, {kernel::kTargetHomeMenu, 0, 0}) == 0);
    CHECK(message(g_browser) == kernel::kRelease);
    release_on_three_cores(g_browser);
    CHECK(message(g_home_menu) == kernel::kAcquire);
    CHECK(result(g_home_menu, 0x6A) == 0);

    // Requesting an applet with no bundle must not evict the resident Browser.
    // Its stand-in returns the foreground, and the interface can say what is missing.
    CHECK(g_missing.empty());
    CHECK(result(g_home_menu, 0x2A, {kMiiverseUpid, 0, 0}) == 0);
    CHECK((g_missing == std::vector<uint64_t>{kMiiverseTitle}));
    CHECK(message(g_browser) == kernel::kNoMessage);
    CHECK(message(g_home_menu) == kernel::kRelease);
    release_on_three_cores(g_home_menu);
    CHECK(message(g_home_menu) == kernel::kAcquire);
    CHECK(result(g_home_menu, 0x6A) == 0);
    CHECK(result64(g_home_menu, 0x61) == kMiiverseTitle);

    // Requesting Download Management while Browser is parked posts EXIT once and waits.
    const int loads_before = g_dlmgr_loads;
    CHECK(result(g_home_menu, 0x2A, {kDownloadManagementUpid, 0, 0}) == 2);
    CHECK(g_dlmgr_loads == loads_before);
    CHECK(message(g_browser) == kernel::kExit);
    // A retry before Browser exits must not queue a duplicate EXIT or load early.
    CHECK(result(g_home_menu, 0x2A, {kDownloadManagementUpid, 0, 0}) == 2);
    CHECK(g_dlmgr_loads == loads_before);
    CHECK(message(g_browser) == kernel::kNoMessage);

    // Browser exits in the background; HOME keeps the foreground.
    exit_title(g_browser);
    CHECK(message(g_home_menu) == kernel::kNoMessage);
    CHECK(message(g_root) == kernel::kNoMessage);

    // The next retry now loads and switches to Download Management.
    CHECK(result(g_home_menu, 0x2A, {kDownloadManagementUpid, 0, 0}) == 0);
    CHECK(g_dlmgr_loads == loads_before + 1);
    CHECK(message(g_home_menu) == kernel::kRelease);
    release_on_three_cores(g_home_menu);
    CHECK(started(g_dlmgr2));
    CHECK(g_dlmgr2.upid == kDownloadManagementUpid);

    // An applet can also return from main without first requesting a switch.
    exit_title(g_dlmgr2);
    CHECK(message(g_home_menu) == kernel::kAcquire);
    CHECK(result(g_home_menu, 0x6A) == 0);
}

void test_switch_target_exit() {
    // A background master that quits without preparing a title still needs root to recycle.
    exit_title(g_returned_menu);
    CHECK(message(g_home_menu) == kernel::kReleaseShutdown);
    release_on_three_cores(g_home_menu);
    CHECK(message(g_root) == kernel::kAcquire);
    CHECK(result(g_root, 0x6A) == 0);

    CHECK(result(g_root, 0x2A, {kernel::kTargetHomeMenu, 0, 0}) == 0);
    CHECK(message(g_root) == kernel::kRelease);
    CHECK(result(g_root, 0x28, {}, 0) == 0);
    exit_title(g_home_menu);
    CHECK(result(g_root, 0x28, {}, 1) == 0);
    CHECK(message(g_root) == kernel::kNoMessage);
    CHECK(result(g_root, 0x28, {}, 2) == 0);
    CHECK(message(g_root) == kernel::kAcquire);
    CHECK(result(g_root, 0x6A) == 0);
    CHECK(result64(g_root, 0x61) == kHomeMenuTitle);

    CHECK(result(g_root, 0x2A, {kernel::kTargetErrorDisplay, 0, 0}) == 0);
    CHECK(message(g_root) == kernel::kRelease);
    CHECK(result(g_root, 0x28, {}, 1) == 0);
    CHECK(result(g_root, 0x28, {}, 2) == 0);
    CHECK(message(g_root) == kernel::kNoMessage);
    CHECK(result(g_root, 0x28, {}, 0) == 0);
    CHECK(message(g_root) == kernel::kAcquire);
    CHECK(result(g_root, 0x6A) == 0);
}

// A stand-in keeps the foreground of a game or the Menu for a moment, as any program does.
void test_stand_in_delay() {
    Process game;
    game.mem = (uint8_t *)(PPC_DEFAULT_MEM_BASE * 2);
    sched_enter();
    kernel::create_process(&game, kernel::kUpidGame, kSettingsTitle, true);
    sched_leave();
    CHECK(result(g_root, 0x2A, {kernel::kTargetMaster, 0, 0}) == 0);
    CHECK(message(g_root) == kernel::kRelease);
    release_on_three_cores(g_root);
    CHECK(started(game));
    auto release = [&] {
        CHECK(result(game, 0x2A, {kernel::kTargetErrorDisplay, 0, 0}) == 0);
        CHECK(message(game) == kernel::kRelease);
        release_on_three_cores(game);
        CHECK(message(game) == kernel::kNoMessage);
    };
    const auto start = std::chrono::steady_clock::now();
    release();
    // It holds the switch meanwhile.
    CHECK(result(game, 0x2A, {kernel::kTargetRoot, 0, 0}) == kError);
    g_workers.back().join();
    CHECK(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(90));
    CHECK(message(game) == kernel::kAcquire && message(game) == kernel::kNoMessage);
    CHECK(result(game, 0x6A) == 0);
    CHECK(result64(game, 0x61) == 0x000500301001120Aull);

    // Neither other wakeups nor time in which the guest is paused shorten that moment.
    using namespace std::chrono_literals;
    release();
    for (int i = 0; i < 5; i++) {
        std::this_thread::sleep_for(5ms);
        sched_notify();
    }
    g_pauses++;
    g_paused = true;
    std::this_thread::sleep_for(150ms);
    CHECK(message(game) == kernel::kNoMessage);
    g_paused = false;
    const auto resumed = std::chrono::steady_clock::now();
    g_workers.back().join();
    CHECK(std::chrono::steady_clock::now() - resumed >= 50ms);
    CHECK(message(game) == kernel::kAcquire && message(game) == kernel::kNoMessage);
    CHECK(result(game, 0x6A) == 0);

    // A game that exits meanwhile leaves the foreground to root.
    release();
    exit_title(game);
    g_workers.back().join();
    CHECK(message(g_root) == kernel::kAcquire);
    CHECK(result(g_root, 0x6A) == 0);
}

void test_shutdown_release_message() {
    ProcessScope scope(&g_root);
    kernel::proc_deliver_message(kernel::kReleaseShutdown);
    const std::array<uint8_t, 16> shutdown = {0, 0, 0, 0, 0xFA, 0xCE, 0xBA, 0xCC, 0, 0, 0, 1};
    CHECK(g_last_system_messages[&g_root] == shutdown);
    kernel::proc_deliver_message(kernel::kRelease);
    const std::array<uint8_t, 16> temporary = {0, 0, 0, 0, 0xFA, 0xCE, 0xBA, 0xCC};
    CHECK(g_last_system_messages[&g_root] == temporary);
}

void test_power_off() {
    Process title;
    title.mem = (uint8_t *)(PPC_DEFAULT_MEM_BASE * 2);
    sched_enter();
    CHECK(!kernel::request_power_off());
    kernel::create_process(&title, kernel::kUpidGame, kSettingsTitle, true);
    sched_leave();
    CHECK(result(g_root, 0x2A, {kernel::kTargetMaster, 0, 0}) == 0);
    CHECK(message(g_root) == kernel::kRelease);
    release_on_three_cores(g_root);
    sched_enter();
    CHECK(kernel::request_power_off() == &title);
    CHECK(!kernel::request_power_off());
    sched_leave();
    CHECK(message(title) == kernel::kExit);
    CHECK(message(title) == kernel::kNoMessage);
    // coreinit holds EXIT while it switches to root.
    CHECK(result(title, 0x2A, {kernel::kTargetRoot, 0, 0}) == 0);
    CHECK(message(title) == kernel::kReleaseShutdown);
    constexpr uint32_t kBuffer = 0x10100100;
    CHECK(result(title, 0x1A, {0x11, kBuffer, 8}) == 1);
    ProcessScope scope(&title);
    CHECK(ld32(kBuffer) == 1 && ld32(kBuffer + 4) == 0);
    release_on_three_cores(title);
    CHECK(!title.exiting && !kernel::in_foreground());
    CHECK(message(g_root) == kernel::kNoMessage);
    sched_enter();
    CHECK(kernel::exit_process());
    sched_leave();
    CHECK(title.exiting && message(g_root) == kernel::kNoMessage);
}

// Drivers the static modules register run AutoInit once after their entries and are told the
// drivers are not yet initialized; a driver registered later (a dynamic load) is told they are,
// so it runs its own AutoInit, as nn_acp does. The flag is the process's own.
void test_driver_auto_init() {
    constexpr uint32_t kFunctions = 0x101E8000, kOut = 0x101E8100, kAutoInitFunction = 0x02001000;
    Process process, other;
    process.mem = other.mem = (uint8_t *)PPC_DEFAULT_MEM_BASE;
    process.system_arena.base = 0x101F0000;
    other.system_arena.base = 0x101F8000;
    auto register_driver = [&](Process &owner, uint32_t context) {
        ProcessScope scope(&owner);
        const uint32_t functions[5] = {0x02000F00, kAutoInitFunction, 0x02001100, 0x02001200, 0};
        for (uint32_t n = 0; n < 5; n++) st32(kFunctions + 4 * n, functions[n]);
        for (uint32_t n = 0; n < 3; n++) st32(kOut + 4 * n, 0xFFFFFFFF);
        PPCContext c{};
        c.r[3] = 0x02000000;
        c.r[5] = kFunctions;
        c.r[6] = context;
        c.r[7] = kOut;
        c.r[8] = kOut + 4;
        c.r[9] = kOut + 8;
        g_functions.at("OSDriver_Register")(&c);
        CHECK(c.r[3] == 0 && ld32(kOut) == 0 && ld32(kOut + 4) == 0);
        return ld32(kOut + 8);
    };

    g_guest_calls.clear();
    CHECK(register_driver(process, 0x1234) == 0);
    CHECK(g_guest_calls.empty());
    {
        ProcessScope scope(&process);
        PPCContext c{};
        c.r[3] = 1;
        c.r[4] = 0x10001000;
        sched_enter();
        drivers_auto_init(&c);
        sched_leave();
        CHECK(c.r[3] == 1 && c.r[4] == 0x10001000);
    }
    CHECK(g_guest_calls.size() == 1 && g_guest_calls[0].function == kAutoInitFunction &&
          g_guest_calls[0].args[0] == 0x1234);

    g_guest_calls.clear();
    CHECK(register_driver(process, 0x5678) == 1);
    CHECK(register_driver(other, 0x9ABC) == 0);
    CHECK(g_guest_calls.empty());
}

// Every append and every rejected store leaves the pipe and memory as ppc_gather_store does.
void test_generated_gather() {
    constexpr uint32_t base = 0x10000200, end = base + 32;
    ProcessScope scope(&g_root);
    ppc_gather_pipes = g_root.gather;
    PPCContext c{};
    struct Result {
        std::array<uint8_t, 64> memory;
        uint32_t next;
        bool overflow;
        bool operator==(const Result &) const = default;
    };
    for (uint32_t index = 0; index < 3; index++) {
        GatherPipe &pipe = g_root.gather[index];
        const uint32_t ea = 0xFC2A0000u + 0x20000 * index + 0x40;
        for (uint32_t width : {8, 16, 32, 64})
            for (bool enabled : {true, false}) {
                const uint32_t size = width / 8;
                for (uint32_t next : {base - 1, base, base + 1, end - size, end - size + 1, end, end + 1}) {
                    auto run = [&](auto &&store) {
                        memset(MEM(base - 16), 0x55, 64);
                        pipe.base = base, pipe.end = end, pipe.next = next;
                        pipe.memory = MEM(0), pipe.enabled = enabled, pipe.overflow = false;
                        store();
                        Result result{{}, pipe.next, pipe.overflow};
                        memcpy(result.memory.data(), MEM(base - 16), 64);
                        return result;
                    };
                    const uint64_t value = 0x0123456789ABCDEFull;
                    const Result host = run([&] { ppc_gather_store(ea, value, size); });
                    CHECK(run([&] { generated_gather_store(&c, ea, value, width); }) == host);
                    CHECK(host.overflow == (!enabled || next < base || next > end - size));
                }
            }
        for (bool overflow : {false, true}) {
            pipe.overflow = overflow;
            c.core = index;
            CHECK(generated_gather_status(&c) == ppc_read_pipe_status(index));
        }
        pipe.overflow = false;
    }
    // The rest is fatal: the host's fatal() cannot unwind through generated code, so the child aborts.
    auto aborts = [](auto &&body) {
        const pid_t child = fork();
        if (!child) {
            const rlimit no_core{};
            setrlimit(RLIMIT_CORE, &no_core);
            if (freopen("/dev/null", "w", stderr)) body();
            _exit(0);
        }
        int status = 0;
        return waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
    };
    GatherPipe &pipe = g_root.gather[0];
    pipe.base = base, pipe.end = end, pipe.next = base, pipe.memory = nullptr, pipe.enabled = true;
    CHECK(aborts([&] { generated_gather_store(&c, 0xFC2A0000u, 1, 32); }));
    c.core = 3;
    CHECK(aborts([&] { generated_gather_status(&c); }));
    pipe.enabled = false;
}

} // namespace

int main() {
    for (uint64_t base : {PPC_DEFAULT_MEM_BASE, PPC_DEFAULT_MEM_BASE * 2}) {
        auto map = [base](uint32_t addr, uint32_t size) {
            return mmap((void *)(base + addr), size, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != MAP_FAILED;
        };
        if (!map(0x10000000, 0x200000) || !map(kernel::kBucketBase, kernel::kBucketSize)) {
            perror("mmap");
            return 2;
        }
    }
    for (Process *process :
         {&g_root, &g_master, &g_settings, &g_home_menu, &g_applet, &g_browser, &g_dlmgr2, &g_returned_menu})
        process->mem = (uint8_t *)PPC_DEFAULT_MEM_BASE;
    g_master.mem = (uint8_t *)(PPC_DEFAULT_MEM_BASE * 2);
    g_root.system_arena.base = 0x10180000;
    g_master.system_arena.base = 0x10190000;
    g_settings.system_arena.base = 0x101A0000;
    g_home_menu.system_arena.base = 0x101B0000;
    g_applet.system_arena.base = 0x101C0000;
    g_browser.system_arena.base = 0x101C4000;
    g_dlmgr2.system_arena.base = 0x101C8000;
    g_returned_menu.system_arena.base = 0x101CC000;

    // The generated store helper dispatches by window even when the offset is nonzero.
    {
        ProcessScope scope(&g_root);
        PPCContext c{};
        auto fast = [&](uint32_t id, uint32_t a = 0, uint32_t b = 0) {
            c.r[0] = id;
            c.r[3] = a;
            c.r[4] = b;
            kernel::syscall(&c, 0);
            return c.r[3];
        };
        constexpr uint32_t data = 0x10000100;
        for (c.core = 0; c.core < 2; c.core++) {
            fast(0x13);
            fast(0x14, data + 16 * c.core, data + 16 * (1 + c.core));
            fast(0x15, data + 16 * c.core);
        }
        st32(0xFC2A0000, 0x12345678);
        st64(0xFC2C0004, 0x0102030405060708ull);
        CHECK(ld8(data) == 0x12 && ld8(data + 3) == 0x78 && ld64(data + 16) == 0x0102030405060708ull);
        c.core = 1;
        CHECK(fast(0x17) == data + 24);
        c.core = 0;
        CHECK(fast(0x17) == data + 4);
        fast(0x15, data + 15);
        st16(0xFC2A0000, 0xFFFF);
        CHECK(ppc_gather_status(0) == 2 && !ppc_gather_status(1));
        CHECK(fast(0x17) == data + 15);
        st8(0xFC2A0000, 0xAB);
        CHECK(ld8(data + 15) == 0xAB && fast(0x17) == data + 16);
        fast(0x14, data, data + 16);
        CHECK(!ppc_gather_status(0));
        c.core = 0;
        ProcessScope other(&g_master);
        CHECK(fast(0x17) == 0);
    }
    test_generated_gather();
    test_session_reset();
    test_boot();
    test_master_switch();
    test_waits();
    test_launch();
    test_home_menu();
    test_applet();
    test_applet_eviction();
    test_switch_target_exit();
    test_stand_in_delay();
    test_shutdown_release_message();
    test_driver_auto_init();
    test_power_off();
    if (g_failures) fprintf(stderr, "%d checks failed\n", g_failures);
    else puts("kernel_test: ok");
    return g_failures ? 1 : 0;
}
