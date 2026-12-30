// coreinit: logging, memory blocks, caches, time and process information.
#include "guest_fault.h"
#include "kernel.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <strings.h>
#include <vector>

namespace {

constexpr int64_t kEpochOffset = 946684800; // 2000-01-01 in Unix time
uint8_t g_clipboard[0x800];
uint32_t g_clipboard_size;

void report(std::string text) {
    if (text.empty() || text.back() != '\n') text += '\n';
    ppc_log_write(text.data(), text.size());
}

// The host's local time stands in for the console's clock. A time a program sets moves OSGetTime in
// every process, and in later runs.
uint64_t boot_time_ticks() {
    const int64_t adjustment = guest_clock::state().adjustment;
    if (guest_clock::enabled())
        return (uint64_t)(guest_clock::fixed_epoch() - kEpochOffset) * kTicksPerSecond + adjustment;
    static const uint64_t value =
        (uint64_t)(time(nullptr) + guest_clock::utc_offset() - kEpochOffset) * kTicksPerSecond - os_ticks();
    return value + adjustment;
}

struct SystemInfo {
    be32 bus_clock, core_clock;
    be64 base_time;
    be32 l2_size[3];
    be32 cpu_ratio;
};

struct CalendarTime {
    be32 second, minute, hour, day, month, year, weekday, yearday, millisecond, microsecond;
};

// The process's OSGetSystemInfo structure, allocated on first use.
ProcessLocal<uint32_t> g_system_info;

} // namespace

uint64_t os_time() { return boot_time_ticks() + os_ticks(); }
void set_os_time(uint64_t time) { guest_clock::adjust((int64_t)(time - os_time())); }

HLE(OSReport) { report(guest_format(c, ARG(0), 4)); }
HLE(OSReportVerbose) { report(guest_format(c, ARG(0), 4)); }
HLE(OSReportInfo) { report(guest_format(c, ARG(0), 4)); }
HLE(OSReportWarn) { report(guest_format(c, ARG(0), 4)); }
HLE(COSWarn) { report(guest_format(c, ARG(1), 5)); }
HLE(COSError) { report(guest_format(c, ARG(1), 5)); }
HLE(COSInfo) { report(guest_format(c, ARG(1), 5)); }
HLE(COSVerbose) { report(guest_format(c, ARG(1), 5)); }
HLE(OSLogPrintf) { report(guest_format(c, ARG(3), 7)); }
HLE(OSConsoleWrite) { report(guest_string(ARG(0), std::min(ARG(1), 0x10000u))); }
// A guest panic arrives under the scheduler lock. Finish the report and
// destroy its strings before the scheduler leaves this stack.
static void panic(const std::string &reason) {
    if (!current_process().recoverable || !kernel::crash_process) fatal("%s", reason.c_str());
    auto report = guest_fault::report_error(reason.c_str());
    kernel::crash_process(report.message.c_str(), report.path.c_str());
}
HLE(OSPanic) {
    panic("OSPanic at " + guest_string(ARG(0)) + ":" + std::to_string(ARG(1)) + ": " + guest_format(c, ARG(2), 6));
    stop_thread_if_exiting();
}
HLE(OSFatal) {
    panic("OSFatal: " + guest_string(ARG(0)));
    stop_thread_if_exiting();
}
// A title ends its process; root, or a program run alone, ends the host.
HLE(exit) {
    if (kernel::exit_process()) stop_thread_if_exiting();
    request_host_exit((int)ARG(0));
}
HLE(_Exit) {
    if (kernel::exit_process()) stop_thread_if_exiting();
    request_host_exit((int)ARG(0));
}

// coreinit's memcpy is OSBlockMove, so its ranges may overlap.
HLE_UNLOCKED(memcpy) { memmove(MEM(ARG(0)), MEM(ARG(1)), ARG(2)); }
HLE_UNLOCKED(memmove) { memmove(MEM(ARG(0)), MEM(ARG(1)), ARG(2)); }
HLE_UNLOCKED(memset) { memset(MEM(ARG(0)), (int)ARG(1), ARG(2)); }
HLE_UNLOCKED(OSBlockMove) { memmove(MEM(ARG(0)), MEM(ARG(1)), ARG(2)); }
HLE_UNLOCKED(OSBlockSet) { memset(MEM(ARG(0)), (int)ARG(1), ARG(2)); }

HLE(OSCopyFromClipboard) {
    uint32_t buffer = ARG(0), size = ARG(1);
    if (!size) RETURN(0);
    if (buffer) {
        uint32_t capacity = ld32(size);
        if (!capacity) RETURN(0);
        memcpy(MEM(buffer), g_clipboard, std::min(capacity, g_clipboard_size));
    }
    st32(size, g_clipboard_size);
    RETURN(1);
}

HLE(OSCopyToClipboard) {
    uint32_t buffer = ARG(0), size = ARG(1);
    if (size > sizeof g_clipboard || (!buffer && size)) RETURN(0);
    if (size) memcpy(g_clipboard, MEM(buffer), size);
    g_clipboard_size = size;
    RETURN(1);
}

// The forms without NoSync end in a sync, which callers use to publish the range to another core.
HLE_UNLOCKED(DCFlushRange) { ppc_sync(); }
HLE_UNLOCKED(DCFlushRangeNoSync) {}
HLE_UNLOCKED(DCStoreRange) { ppc_sync(); }
HLE_UNLOCKED(DCStoreRangeNoSync) {}
HLE_UNLOCKED(DCTouchRange) {}
HLE_UNLOCKED(ICInvalidateRange) {}
HLE_UNLOCKED(OSMemoryBarrier) { ppc_sync(); }
HLE_UNLOCKED(DCZeroRange) {
    uint32_t start = ARG(0) & ~31u, end = (ARG(0) + ARG(1) + 31) & ~31u;
    memset(MEM(start), 0, end - start);
}
HLE_UNLOCKED(OSIsAddressRangeDCValid) { RETURN(1); }
HLE_UNLOCKED(OSEffectiveToPhysical) { RETURN(ARG(0)); }

HLE_UNLOCKED(OSGetSystemTime) { return_u64(c, os_ticks()); }
HLE_UNLOCKED(OSGetSystemTick) { RETURN(os_ticks()); }
HLE_UNLOCKED(OSGetTime) { return_u64(c, os_time()); }
HLE_UNLOCKED(OSGetTick) { RETURN(os_time()); }
// 0x02026E3C writes the time to the clock through MCP, then sets OSSystemInfo's base time to it
// minus the system time (0x02026D58). Returns whether the clock was set.
HLE(__OSSetAbsoluteSystemTimeUserMode) {
    set_os_time(arg_u64(c, 3));
    if (uint32_t info = *g_system_info) host<SystemInfo>(info)->base_time = boot_time_ticks();
    RETURN(1);
}

HLE(OSGetSystemInfo) {
    uint32_t &addr = *g_system_info;
    if (!addr) {
        addr = system_arena().alloc(sizeof(SystemInfo), 8);
        SystemInfo *info = host<SystemInfo>(addr);
        info->bus_clock = 248625000;
        info->core_clock = 1243125000;
        info->base_time = boot_time_ticks();
        for (auto &size : info->l2_size) size = 0x80000;
        info->cpu_ratio = 5;
    }
    RETURN(addr);
}

HLE_UNLOCKED(OSTicksToCalendarTime) {
    int64_t ticks = (int64_t)arg_u64(c, 3);
    time_t seconds = ticks / (int64_t)kTicksPerSecond + kEpochOffset;
    uint64_t fraction = (uint64_t)(ticks % (int64_t)kTicksPerSecond);
    tm parts;
    gmtime_r(&seconds, &parts);
    CalendarTime *out = host<CalendarTime>(c->r[5]);
    out->second = parts.tm_sec;
    out->minute = parts.tm_min;
    out->hour = parts.tm_hour;
    out->day = parts.tm_mday;
    out->month = parts.tm_mon;
    out->year = parts.tm_year + 1900;
    out->weekday = parts.tm_wday;
    out->yearday = parts.tm_yday;
    out->millisecond = fraction * 1000 / kTicksPerSecond;
    out->microsecond = fraction * 1000000 / kTicksPerSecond % 1000;
}

HLE_UNLOCKED(OSCalendarTimeToTicks) {
    CalendarTime *in = host<CalendarTime>(ARG(0));
    tm parts{};
    parts.tm_sec = in->second;
    parts.tm_min = in->minute;
    parts.tm_hour = in->hour;
    parts.tm_mday = in->day;
    parts.tm_mon = in->month;
    parts.tm_year = (int)in->year - 1900;
    int64_t seconds = timegm(&parts) - kEpochOffset;
    return_u64(c,
               (uint64_t)(seconds * (int64_t)kTicksPerSecond + (int64_t)(in->millisecond * (kTicksPerSecond / 1000))));
}

HLE_UNLOCKED(OSGetTitleID) { return_u64(c, title_id()); }

HLE_UNLOCKED(OSIsDebuggerPresent) { RETURN(0); }
HLE_UNLOCKED(OSIsDebuggerInitialized) { RETURN(0); }

// The GHS C library locks through these. The host does not implement the locks.
HLE_UNLOCKED(__ghsLock) {}
HLE_UNLOCKED(__ghsUnlock) {}
HLE_UNLOCKED(__ghs_flock_file) {}
HLE_UNLOCKED(__ghs_funlock_file) {}
HLE_UNLOCKED(__ghs_mtx_init) {}
HLE_UNLOCKED(__ghs_mtx_dst) {}
HLE_UNLOCKED(__ghs_mtx_lock) {}
HLE_UNLOCKED(__ghs_mtx_unlock) {}
HLE_UNLOCKED(__gh_set_errno) { current_thread()->error_number = ARG(0); }
HLE_UNLOCKED(__gh_get_errno) { RETURN(current_thread()->error_number); }

// OSDynLoad: recompiled libraries load as on the console; any other library "loads" and
// resolves its functions to host implementations, or to stubs that log.
namespace {

constexpr uint32_t kHostLibraryHandle = 0xD0000000, kModuleHandleBase = 0xD1000000;
constexpr uint32_t kCurrentModuleHandle = UINT32_MAX;
constexpr uint32_t kEntryLoaded = 1, kEntryUnloaded = 2;
constexpr int32_t kModuleNotFound = (int32_t)0xBAD10017;
constexpr int kMaxModules = 64;
ProcessLocal<std::array<uint32_t, kMaxModules>> g_module_references;
// Only explicit acquisitions can be released. Imports retain their own references.
ProcessLocal<std::array<uint32_t, kMaxModules>> g_module_acquires;
ProcessLocal<std::array<std::vector<int>, kMaxModules>> g_module_orders;
// The context of the thread running a module's entry point, which other threads wait for.
ProcessLocal<std::array<const PPCContext *, kMaxModules>> g_module_busy;

int find_module(const char *text) {
    int module = module_by_name(text);
    return module < kMaxModules ? module : -1;
}

int module_of(uint32_t handle) {
    if (handle == kCurrentModuleHandle) return 0;
    uint32_t index = handle - kModuleHandleBase;
    return index < kMaxModules && index < current_bundle().module_count ? (int)index : -1;
}

uint32_t module_export(int module, bool is_data, const char *name) {
    const RecompBundle &bundle = current_bundle();
    for (uint32_t n = 0; n < bundle.export_count; n++) {
        const RecompExport &e = bundle.exports[n];
        if (e.module == (uint32_t)module && (bool)e.is_func == !is_data && strcmp(e.name, name) == 0) return e.addr;
    }
    return 0;
}

// Runs a library's entry point. Called with the runtime lock held; guest code runs without it.
void run_entry(PPCContext *c, int module, uint32_t reason) {
    uint32_t saved[4] = {c->r[3], c->r[4], c->r[5], c->r[6]};
    const PPCContext *&busy = (*g_module_busy)[module];
    const PPCContext *outer = busy;
    busy = c;
    sched_leave();
    guest_call(c, current_bundle().modules[module].entry, kModuleHandleBase + module, reason);
    sched_enter();
    busy = outer;
    memcpy(&c->r[3], saved, sizeof saved);
}

// Waits until no other thread is running the module's entry point. An entry point that acquires
// its own library again does not wait for itself. The recompiled coreinit forbids blocking the
// core in host code, so the wait sleeps in short steps. Clobbers the argument registers.
void wait_for_entry(PPCContext *c, int module) {
    const PPCContext *&busy = (*g_module_busy)[module];
    while (busy && busy != c) hle_wait_until(c, os_ticks() + kTicksPerSecond / 1000);
}

// Adds the libraries `module` imports, then `module` itself, to `order`.
void collect_modules(int module, std::vector<int> &order, std::array<bool, kMaxModules> &visited) {
    visited[module] = true;
    const RecompBundle &bundle = current_bundle();
    for (uint32_t i = 0; i < bundle.import_count; i++) {
        if ((int)bundle.imports[i].module != module) continue;
        int dependency = find_module(bundle.imports[i].lib);
        if (dependency > 0 && !visited[dependency]) collect_modules(dependency, order, visited);
    }
    order.push_back(module);
}

// Each acquisition owns one reference per reachable module, even with duplicate imports or cycles.
const std::vector<int> &module_order(int root) {
    auto &order = (*g_module_orders)[root];
    if (order.empty()) {
        std::array<bool, kMaxModules> visited{};
        collect_modules(root, order, visited);
    }
    return order;
}

void acquire_modules(PPCContext *c, int root) {
    // A recompiled coreinit that runs whole started the process itself.
    int coreinit = kernel::runs_coreinit() ? find_module("coreinit") : -1;
    for (int module : module_order(root)) {
        if (!module) continue;
        wait_for_entry(c, module);
        if (module == root) (*g_module_acquires)[module]++;
        if ((*g_module_references)[module]++ || module == coreinit) continue;
        module_load_image(module);
        run_entry(c, module, kEntryLoaded);
    }
}

} // namespace

void modules_start_static(PPCContext *c) {
    acquire_modules(c, 0);
    if (!kernel::runs_coreinit()) drivers_auto_init(c);
}

uint32_t program_export(const char *name) { return module_export(0, false, name); }

uint32_t loaded_library_function(const char *library, const char *name) {
    int module = find_module(library);
    return module > 0 && (*g_module_references)[module] ? module_export(module, false, name) : 0;
}

HLE(OSDynLoad_Acquire) {
    int module = find_module(guest_string(ARG(0)).c_str());
    if (module < 0) {
        st32(ARG(1), kHostLibraryHandle);
        RETURN(0);
    }
    uint32_t out = ARG(1);
    // The program itself is already running; a library starts on its first reference, and is not
    // handed out before its entry point has returned.
    if (module > 0) acquire_modules(c, module);
    st32(out, kModuleHandleBase + module);
    RETURN(0);
}

// (address, section type, out handle). Only a loaded module can own a live pointer.
HLE(OSDynLoad_AcquireContainingModule) {
    constexpr uint32_t kAny = 0, kCode = 1, kData = 2, kExecutable = 4;
    constexpr uint32_t kInvalidOutput = 0xBAD10011, kInvalidAddress = 0xBAD10027, kNoOwner = 0xBAD10028;
    uint32_t address = ARG(0), type = ARG(1), out = ARG(2);
    if (!out) RETURN(kInvalidOutput);
    if (!address) RETURN(kInvalidAddress);
    const RecompBundle &bundle = current_bundle();
    for (uint32_t i = 0; i < bundle.section_count; ++i) {
        const RecompSection &section = bundle.sections[i];
        if (address < section.addr || address - section.addr >= section.size) continue;
        if (type != kAny && type != ((section.flags & kExecutable) ? kCode : kData)) continue;
        uint32_t module = section.module;
        if (module >= bundle.module_count || module >= kMaxModules) continue;
        if (module) {
            wait_for_entry(c, module);
            if (!(*g_module_references)[module]) RETURN(kNoOwner);
            acquire_modules(c, module);
        }
        st32(out, module ? kModuleHandleBase + module : kCurrentModuleHandle);
        RETURN(0);
    }
    // Host OSDriver callbacks have executable addresses outside the bundle.
    bool stub;
    if ((type == kAny || type == kCode) && hle_name(address, stub)) {
        st32(out, kHostLibraryHandle);
        RETURN(0);
    }
    RETURN(kNoOwner);
}

HLE(OSDynLoad_Release) {
    int module = module_of(ARG(0));
    if (module <= 0) return;
    wait_for_entry(c, module);
    if (!(*g_module_acquires)[module]) return;
    (*g_module_acquires)[module]--;
    int coreinit = kernel::runs_coreinit() ? find_module("coreinit") : -1;
    const auto &order = module_order(module);
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
        wait_for_entry(c, *it);
        if (--(*g_module_references)[*it] == 0 && *it != coreinit) run_entry(c, *it, kEntryUnloaded);
    }
}

// System libraries implemented on the host count as always loaded.
HLE(OSDynLoad_IsModuleLoaded) {
    int module = find_module(guest_string(ARG(0)).c_str());
    if (module < 0) {
        if (ARG(1)) st32(ARG(1), kHostLibraryHandle);
        RETURN(0);
    }
    bool loaded = module == 0 || (*g_module_references)[module];
    if (ARG(1)) st32(ARG(1), loaded ? kModuleHandleBase + module : 0);
    RETURN(loaded ? 0 : kModuleNotFound);
}

HLE(OSDynLoad_FindExport) {
    uint32_t handle = ARG(0), is_data = ARG(1), out = ARG(3);
    const std::string export_name = guest_string(ARG(2));
    const char *name = export_name.c_str();
    if (int module = module_of(handle); module >= 0) {
        if (uint32_t addr = module_export(module, is_data, name)) {
            st32(out, addr);
            RETURN(0);
        }
        if (!is_data && !strcasecmp(current_bundle().modules[module].name, "snd_core") &&
            (!strncmp(name, "AX", 2) || !strncmp(name, "AI", 2))) {
            if (uint32_t addr = hle_address_or_zero(name)) {
                st32(out, addr);
                RETURN(0);
            }
        }
        log_line("OSDynLoad_FindExport: %s has no export %s", current_bundle().modules[module].name, name);
        st32(out, 0);
        RETURN(kModuleNotFound);
    }
    if (is_data) {
        log_line("OSDynLoad_FindExport: no data export %s", name);
        st32(out, 0);
        RETURN(kModuleNotFound);
    }
    uint32_t addr = hle_address_or_zero(name);
    if (!addr) addr = hle_stub_address(name);
    st32(out, addr);
    RETURN(addr ? 0 : kModuleNotFound);
}
HLE(OSDynLoad_SetAllocator) { RETURN(0); }

// Runs a function on another stack and returns its result.
HLE_UNLOCKED(OSSwitchFiberEx) {
    uint32_t saved_stack = c->r[1], function = c->r[7], stack = c->r[8];
    c->r[1] = (stack & ~15u) - 16;
    st32(c->r[1], 0);
    uint32_t result = guest_call(c, function, ARG(0), ARG(1), ARG(2), ARG(3));
    c->r[1] = saved_stack;
    RETURN(result);
}
HLE_UNLOCKED(OSSwitchFiber) {
    uint32_t saved_stack = c->r[1], function = ARG(0), stack = ARG(1);
    c->r[1] = (stack & ~15u) - 16;
    st32(c->r[1], 0);
    uint32_t result = guest_call(c, function);
    c->r[1] = saved_stack;
    RETURN(result);
}
