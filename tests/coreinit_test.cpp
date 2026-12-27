// OSDynLoad of the host coreinit: a library must not be handed out, or unloaded, while another
// thread's entry point is still running. The guest threads are host threads; the runtime lock and
// the wait are stand-ins.
#include "kernel.h"
#include "runtime.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <csignal>
#include <functional>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <vector>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/coreinit.cpp"
#include "../runtime/memory.cpp"
#include "../runtime/hle_coreinit.cpp"
#include "../runtime/ucdb.cpp"
#include "../runtime/platform_posix.cpp"
#include "process_stubs.h"

using namespace std::chrono_literals;

__thread uint8_t *ppc_mem;
__thread Process *tls_process;

std::mutex g_runtime_lock;
void sched_enter() { g_runtime_lock.lock(); }
[[noreturn]] void request_host_exit(int) { abort(); }
void sched_leave() { g_runtime_lock.unlock(); }
uint64_t os_ticks() {
    return std::chrono::steady_clock::now().time_since_epoch().count() * kTicksPerSecond / 1000000000ull;
}
// Counts the waits, so a test knows a thread is blocked in one.
std::atomic<int> g_waits;
bool hle_wait_until(PPCContext *, uint64_t deadline) {
    if (os_ticks() >= deadline) return false;
    g_waits++;
    sched_leave();
    std::this_thread::sleep_for(200us);
    sched_enter();
    return true;
}
namespace kernel {
bool runs_coreinit() { return true; }
bool exit_process() { return false; }
} // namespace kernel
void log_line(const char *, ...) {}

// What the rest of coreinit.cpp links against; some of these stubs are on tested paths.
thread_local const char *tls_host_function;
GuestThread *current_thread() { return nullptr; }
void stop_thread_if_exiting() {}
void fatal(const char *, ...) { abort(); }
std::string guest_format(PPCContext *, uint32_t, int) { return {}; }
void ppc_log_write(const char *, size_t) {}
uint64_t title_id() { return 0; }
constexpr uint32_t kMemorySize = 4096;
uint8_t *mapped_memory(uint32_t addr, uint32_t size) {
    return uint64_t(addr) + size <= kMemorySize ? ppc_mem + addr : nullptr;
}
uint32_t Arena::alloc(uint32_t, int32_t) { return 0; }
void Arena::init(uint32_t, uint32_t) {}
bool Arena::free(uint32_t) { return false; }
uint32_t Arena::largest_free(int32_t) const { return 0; }
uint32_t Arena::total_free() const { return 0; }
uint32_t Arena::block_size(uint32_t) const { return 0; }
HleData::HleData(const char *, void (*)(uint32_t)) {}
uint32_t hle_address(const char *) { return 0; }
void mem_commit(uint32_t, uint32_t) {}
std::pair<uint32_t, uint32_t> kernel::foreground_bucket(Process &) { return {}; }
uint32_t hle_address_or_zero(const char *name) { return !strcmp(name, "AXGetRendererFreq") ? 0x5200 : 0; }
uint32_t hle_stub_address(const char *name) { return !strcmp(name, "Unimplemented") ? 0x5600 : 0; }
const char *hle_name(uint32_t address, bool &) { return address == 0xC8000000 ? "callback" : nullptr; }

constexpr uint32_t kEntryX = 0x5000;
int module_by_name(const char *name) {
    return !strcmp(name, "X") ? 1 : !strcmp(name, "Y") ? 2 : !strcmp(name, "Z") ? 3 : -1;
}
void module_load_image(uint32_t) {}
void drivers_auto_init(PPCContext *) {}
const RecompModule g_modules[] = {{"program", 0}, {"X", kEntryX}, {"Y", 0x5100}, {"Z", 0x5200}, {"snd_core", 0x5300}};
const RecompExport g_exports[] = {{4, "DRCVS_Process", 0x5400, 1}};
RecompBundle g_bundle = {.modules = g_modules, .module_count = 5, .exports = g_exports, .export_count = 1};
std::vector<int> g_entries;

// Polls until `done` holds; a condition that never comes true fails the test after ten seconds.
template <typename P> void wait_until(P done) {
    auto limit = std::chrono::steady_clock::now() + 10s;
    while (!done()) {
        assert(std::chrono::steady_clock::now() < limit);
        std::this_thread::sleep_for(100us);
    }
}

// The entry points block until the test lets them finish.
std::atomic<bool> g_entry_running, g_entry_release, g_unload_started;
std::atomic<int> g_loads_done;
std::function<void(PPCContext *)> g_in_entry;

uint32_t guest_call(PPCContext *c, uint32_t address, uint32_t handle, uint32_t reason, uint32_t, uint32_t) {
    if (g_bundle.import_count) {
        int module = handle - kModuleHandleBase;
        assert(g_modules[module].entry == address);
        g_entries.push_back(reason == kEntryLoaded ? module : -module);
        return 0;
    }
    assert(address == kEntryX);
    if (reason == kEntryUnloaded) {
        g_unload_started = true;
        return 0;
    }
    g_entry_running = true;
    if (g_in_entry) g_in_entry(c);
    wait_until([] { return g_entry_release.load(); });
    g_loads_done++;
    return 0;
}

// Runs `function` as a guest thread with its own context, holding the runtime lock as a host
// implementation does.
template <typename F> std::thread guest_thread(Process &process, F function) {
    return std::thread([&process, function] {
        ProcessScope scope(&process);
        PPCContext c{};
        sched_enter();
        function(&c);
        sched_leave();
    });
}

constexpr uint32_t kNameX = 0x100, kOut = 0x200;

void reset() {
    g_module_references->fill(0);
    g_module_acquires->fill(0);
    g_entry_running = g_entry_release = g_unload_started = false;
    g_loads_done = 0;
    g_waits = 0;
    g_in_entry = nullptr;
}

// Until the thread started after the first one either returned or is blocked in a wait.
void wait_until_blocked_or(const std::atomic<bool> &returned) {
    wait_until([&] { return returned.load() || g_waits > 0; });
}

// A second thread's OSDynLoad_Acquire waits for the first thread's entry point instead of
// returning a handle to a library that has not finished starting.
void test_second_acquire_waits(Process &process) {
    reset();
    std::atomic<bool> second_returned = false;
    std::atomic<int> loads_at_second_return = -1;
    std::thread first = guest_thread(process, [](PPCContext *c) {
        c->r[3] = kNameX;
        c->r[4] = kOut;
        impl_OSDynLoad_Acquire(c);
        assert(c->r[3] == 0);
    });
    wait_until([] { return g_entry_running.load(); });
    std::thread second = guest_thread(process, [&](PPCContext *c) {
        c->r[3] = kNameX;
        c->r[4] = kOut + 4;
        impl_OSDynLoad_Acquire(c);
        loads_at_second_return = g_loads_done.load();
        second_returned = true;
    });
    wait_until_blocked_or(second_returned);
    bool returned_early = second_returned;
    g_entry_release = true;
    first.join();
    second.join();
    assert(!returned_early);
    assert(loads_at_second_return == 1);
    assert(ld32(kOut + 4) == 0xD1000001);
    assert((*g_module_references)[1] == 2);
}

// A Release from another thread waits for the load to finish; only then may the count reach zero
// and the unload entry run.
void test_release_waits_for_load(Process &process) {
    reset();
    std::thread first = guest_thread(process, [](PPCContext *c) {
        c->r[3] = kNameX;
        c->r[4] = kOut;
        impl_OSDynLoad_Acquire(c);
    });
    wait_until([] { return g_entry_running.load(); });
    std::atomic<bool> second_returned = false;
    std::thread second = guest_thread(process, [&](PPCContext *c) {
        c->r[3] = 0xD1000001;
        impl_OSDynLoad_Release(c);
        second_returned = true;
    });
    wait_until_blocked_or(second_returned);
    bool unloaded_early = g_unload_started;
    g_entry_release = true;
    first.join();
    second.join();
    assert(!unloaded_early);
    assert(g_unload_started);
    assert((*g_module_references)[1] == 0);
}

// An entry point that acquires its own library again does not wait for itself.
void test_nested_acquire(Process &process) {
    reset();
    g_entry_release = true;
    g_in_entry = [](PPCContext *c) {
        sched_enter();
        c->r[3] = kNameX;
        c->r[4] = kOut + 8;
        impl_OSDynLoad_Acquire(c);
        sched_leave();
    };
    std::thread only = guest_thread(process, [](PPCContext *c) {
        c->r[3] = kNameX;
        c->r[4] = kOut;
        impl_OSDynLoad_Acquire(c);
    });
    only.join();
    assert(g_loads_done == 1);
    assert(ld32(kOut + 8) == 0xD1000001);
    assert((*g_module_references)[1] == 2);
}

void test_dependencies() {
    const RecompSection sections[] = {{".text", 0, 0x4000, 0x100, 4}, {".text", 1, kEntryX, 0x100, 4},
                                      {".data", 1, 0x6000, 0x100, 3}};
    g_bundle.sections = sections;
    g_bundle.section_count = 3;
    const RecompImport imports[] = {{1, "Y"}, {1, "Y"}, {2, "X"}, {3, "Y"}, {0, "Y"}};
    g_bundle.imports = imports;
    g_bundle.import_count = 4;
    constexpr uint32_t kNameZ = kNameX + 8;
    memcpy(MEM(kNameZ), "Z", 2);
    PPCContext c{};
    auto acquire = [&](uint32_t name) {
        c.r[3] = name;
        c.r[4] = kOut;
        impl_OSDynLoad_Acquire(&c);
        assert(c.r[3] == 0);
        return ld32(kOut);
    };
    auto release = [&](uint32_t handle) {
        c.r[3] = handle;
        impl_OSDynLoad_Release(&c);
    };
    auto containing = [&](uint32_t address, uint32_t type, uint32_t out = kOut) {
        c.r[3] = address;
        c.r[4] = type;
        c.r[5] = out;
        impl_OSDynLoad_AcquireContainingModule(&c);
        return c.r[3];
    };
    sched_enter();
    assert(containing(kEntryX, 0) == 0xBAD10028);
    assert(containing(0, 0) == 0xBAD10027);
    assert(containing(0x4000, 0, 0) == 0xBAD10011);
    assert(!containing(0x4000, 1) && module_of(ld32(kOut)) == 0);
    assert(!containing(0xC8000000, 1) && ld32(kOut) == kHostLibraryHandle);
    uint32_t x = acquire(kNameX);
    assert((g_entries == std::vector<int>{2, 1}));
    assert(containing(kEntryX, 2) == 0xBAD10028 && containing(kEntryX + 0x100, 0) == 0xBAD10028);
    assert(!containing(kEntryX + 4, 1) && ld32(kOut) == x);
    assert(!containing(0x60FF, 2) && ld32(kOut) == x);
    release(x);
    release(x);
    release(kModuleHandleBase + 2);
    assert((*g_module_references)[2] == 1);
    assert(acquire(kNameX) == x);
    uint32_t z = acquire(kNameZ);
    release(x);
    release(x);
    assert((g_entries == std::vector<int>{2, 1, 3}));
    release(z);
    assert((g_entries == std::vector<int>{2, 1, 3, -3, -2, -1}));
    g_entries.clear();
    g_bundle.import_count = 5;
    modules_start_static(&c);
    release(acquire(kNameZ));
    assert((g_entries == std::vector<int>{1, 2, 3, -3}));
    sched_leave();
    g_bundle.imports = nullptr;
    g_bundle.import_count = 0;
    g_bundle.sections = nullptr;
    g_bundle.section_count = 0;
}

// OSGetTime is the host's local time until a program sets the clock.
static void test_local_time() {
    setenv("TZ", "TEST+6", 1);
    const auto seconds = [] { return (int64_t)(os_time() / kTicksPerSecond) + kEpochOffset; };
    const int64_t local = time(nullptr) - 6 * 3600;
    assert(seconds() >= local - 1 && seconds() <= local + 1);
    set_os_time(os_time() + 3600ull * kTicksPerSecond);
    assert(seconds() >= local + 3599 && seconds() <= local + 3601);
}

// Copies may overlap either way, as in coreinit, where memcpy and memmove share OSBlockMove.
void test_block_copies(uint8_t *memory) {
    constexpr uint32_t base = 0x800, size = 600;
    for (ppc_func_t *copy : {impl_memcpy, impl_memmove, impl_OSBlockMove})
        for (uint32_t length : {0u, 1u, 31u, 500u})
            for (uint32_t to : {0u, 7u, 64u}) {
                const uint32_t from = 64 - to;
                std::vector<uint8_t> expected(size);
                for (uint32_t n = 0; n < size; n++) memory[base + n] = expected[n] = (uint8_t)(n * 7 + n / 256);
                const std::vector<uint8_t> source(expected.begin() + from, expected.begin() + from + length);
                std::copy(source.begin(), source.end(), expected.begin() + to);
                PPCContext cpu{};
                cpu.r[3] = base + to;
                cpu.r[4] = base + from;
                cpu.r[5] = length;
                copy(&cpu);
                assert(cpu.r[3] == base + to && !memcmp(memory + base, expected.data(), size));
            }
    for (ppc_func_t *fill : {impl_memset, impl_OSBlockSet}) {
        memset(memory + base, 0, size);
        PPCContext cpu{};
        cpu.r[3] = base + 1;
        cpu.r[4] = 0x1234;
        cpu.r[5] = 100;
        fill(&cpu);
        assert(cpu.r[3] == base + 1 && !memory[base] && !memory[base + 101]);
        for (uint32_t n = 1; n <= 100; n++) assert(memory[base + n] == 0x34);
    }
}

// The free list is in guest memory: a head that is not one of the heap's blocks is refused.
static void test_unit_heap() {
    constexpr uint32_t kBase = 0x800, kSize = 0x100, kBlock = 4;
    PPCContext c{};
    c.r[3] = kBase;
    c.r[4] = kSize;
    c.r[5] = kBlock;
    c.r[6] = 4;
    c.r[7] = 0;
    impl_MEMCreateUnitHeapEx(&c);
    const uint32_t heap = c.r[3], start = ld32(heap + 0x18), end = ld32(heap + 0x1C);
    assert(heap == kBase && start < end);
    auto alloc = [&] {
        c.r[3] = heap;
        impl_MEMAllocFromUnitHeap(&c);
        return c.r[3];
    };
    for (uint32_t head : {start + 0x400, start - kBlock, end, start + 2}) {
        st32(heap + 0x40, head);
        assert(!alloc() && ld32(heap + 0x40) == head);
    }
    st32(heap + 0x40, start);
    assert(alloc() == start && alloc() == start + kBlock);
    c.r[3] = heap;
    impl_MEMDestroyUnitHeap(&c);
}

// The default heap's functions are reached through the variables that hold their addresses.
static void test_internal_names() {
    for (const char *name : {"default_heap_alloc", "default_heap_alloc_aligned", "default_heap_free"})
        assert(hle_internal_names().contains(name));
    assert(!hle_internal_names().contains("MEMAllocFromUnitHeap"));
}

// The host keeps a frame heap's recorded states, so their number is bounded.
static void test_frame_heap_states() {
    PPCContext c{};
    c.r[3] = 0x900;
    c.r[4] = 0x200;
    c.r[5] = 0;
    impl_MEMCreateFrmHeapEx(&c);
    const uint32_t heap = c.r[3];
    auto run = [&](ppc_func_t *function, uint32_t tag) {
        c.r[3] = heap;
        c.r[4] = tag;
        function(&c);
        return c.r[3];
    };
    for (uint32_t tag = 1; tag <= 0x10000; tag++) assert(run(impl_MEMRecordStateForFrmHeap, tag) == 1);
    assert(run(impl_MEMRecordStateForFrmHeap, 0) == 0);
    assert(run(impl_MEMFreeByStateToFrmHeap, 0) == 1 && run(impl_MEMRecordStateForFrmHeap, 0) == 1);
    c.r[3] = heap;
    impl_MEMDestroyFrmHeap(&c);
}

// Locked cache DMA with a range that is not all mapped copies nothing.
static void test_locked_cache_dma() {
    constexpr uint32_t kFrom = 0x400, kTo = 0x800, kEnd = kMemorySize;
    memset(MEM(kFrom), 0x5A, 64);
    memset(MEM(kTo), 0, 64);
    auto copy = [](uint32_t to, uint32_t from, uint32_t blocks) {
        PPCContext c{};
        c.r[3] = to;
        c.r[4] = from;
        c.r[5] = blocks;
        impl_LCLoadDMABlocks(&c);
    };
    copy(kTo, kEnd - 32, 2);
    copy(kEnd - 32, kFrom, 2);
    copy(kTo, kFrom, 0x08000001);
    assert(!*MEM(kTo) && !*MEM(kEnd - 32));
    copy(kTo, kFrom, 2);
    assert(!memcmp(MEM(kTo), MEM(kFrom), 64) && !*MEM(kTo + 64));
}

UcDb &ucdb() {
    static UcDb db("");
    return db;
}

void test_im() {
    auto call = [](ppc_func_t *fn, std::initializer_list<uint32_t> args = {}) {
        PPCContext cpu{};
        std::copy(args.begin(), args.end(), cpu.r + 3);
        fn(&cpu);
        return cpu.r[3];
    };
    constexpr uint32_t out = 768;
    assert(!call(impl_IM_GetParameters, {out}));
    assert(ld32(out) == 10 && ld32(out + 4) == 1 && ld32(out + 8) == 300);
    assert(ld32(out + 12) == 1 && ld32(out + 16) == 3600);
    assert(!call(impl_IMDisableAPD));
    assert(!call(impl_IMIsAPDEnabled, {out}) && !ld32(out));
    assert(!call(impl_IMIsAPDEnabledBySysSettings, {out}) && ld32(out) == 1);
    assert(!call(impl_IMEnableAPD));
    assert(!call(impl_IM_GetRuntimeParameter, {3, out}) && ld32(out) == 1);
    assert(!call(impl_IM_SetNvParameterWithoutHandleAndItb, {3, 0}));
    assert(!call(impl_IMEnableAPD));
    assert(!call(impl_IMIsAPDEnabled, {out}) && !ld32(out));
    assert(!ucdb().get_u32("im_cfg.apd_enable"));
    assert(!call(impl_IM_SetNvParameter, {kImHandle, 0, 5, 1}));
    assert(!call(impl_IM_SetParameter, {kImHandle, 0, 5, 0}));
    assert(!call(impl_IM_GetParameter, {kImHandle, 0, 5, out}) && !ld32(out));
    assert(!call(impl_IM_GetNvParameter, {kImHandle, 0, 5, out}) && ld32(out) == 1);
    assert(!call(impl_IM_SetNvParameterWithoutHandleAndItb, {1, 0}));
    assert(!call(impl_IMEnableDim));
    assert(!call(impl_IM_GetRuntimeParameter, {1, out}) && !ld32(out));
    assert(!call(impl_IM_GetRuntimeParameter, {5, out}) && ld32(out) == 1);
    assert(!call(impl_IMDisableDim));
    assert(!call(impl_IM_GetRuntimeParameter, {5, out}) && !ld32(out));
    assert(!call(impl_IM_SetRuntimeParameter, {0, 42}));
    assert(!call(impl_IM_GetParameters, {out}) && ld32(out) == 42);
    assert(!call(impl_IM_GetNvParameterWithoutHandleAndItb, {0, out}) && ld32(out) == 10);
    assert(call(impl_IM_GetRuntimeParameter, {11, out}) == uint32_t(-4) && ld32(out) == 10);
    assert(call(impl_IM_SetNvParameterWithoutHandleAndItb, {11, 1}) == uint32_t(-4));
}

int main() {
    alarm(30);
    test_internal_names();
    test_local_time();
    static uint8_t memory[kMemorySize];
    memcpy(memory + kNameX, "X", 2);
    Process process;
    process.mem = memory;
    process.bundle = &g_bundle;
    ProcessScope scope(&process);
    test_im();
    {
        Process libraries;
        libraries.mem = memory;
        libraries.bundle = &g_bundle;
        ProcessScope library_scope(&libraries);
        test_dependencies();
    }
    PPCContext cpu{};
    auto lookup = [&](const char *name) {
        strcpy((char *)memory + 512, name);
        cpu.r[3] = kModuleHandleBase + 4;
        cpu.r[4] = 0;
        cpu.r[5] = 512;
        cpu.r[6] = 544;
        impl_OSDynLoad_FindExport(&cpu);
        assert(cpu.r[3] == 0);
        return ld32(544);
    };
    assert(lookup("AXGetRendererFreq") == 0x5200);
    assert(lookup("DRCVS_Process") == 0x5400);
    // A library without recompiled code: a stub stands in for what is missing, and a name the
    // lookups refuse is not found.
    auto host_lookup = [&](const char *name) {
        strcpy((char *)memory + 512, name);
        cpu.r[3] = kHostLibraryHandle;
        cpu.r[4] = 0;
        cpu.r[5] = 512;
        cpu.r[6] = 544;
        st32(544, 1);
        impl_OSDynLoad_FindExport(&cpu);
        return std::pair{(int32_t)cpu.r[3], ld32(544)};
    };
    assert((host_lookup("Unimplemented") == std::pair{0, 0x5600u}));
    assert((host_lookup("default_heap_free") == std::pair{kModuleNotFound, 0u}));
    test_block_copies(memory);
    test_unit_heap();
    test_locked_cache_dma();
    test_frame_heap_states();
    test_second_acquire_waits(process);
    test_release_waits_for_load(process);
    test_nested_acquire(process);
    puts("coreinit_test: ok");
}
