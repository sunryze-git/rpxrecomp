// Guest memory, import binding, diagnostics and process startup.
#include "avm.h"
#include "bundle_status.h"
#include "display.h"
#include "frontend.h"
#include "fs.h"
#include "guest_fault.h"
#include "gx2.h"
#include "gx2_vk_device.h"
#include "import_trace.h"
#include "ios.h"
#include "iosu.h"
#include "kernel.h"
#include "latte_replay.h"
#include "package.h"
#include "platform.h"
#include "rpx_source.h"
#include "runtime.h"
#include "swkbd.h"
#include "title_rules.h"
#include "ucdb.h"
#include <algorithm>
#include <cinttypes>
#include <condition_variable>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <string_view>
#include <strings.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#if defined(__aarch64__) && defined(__linux__)
#include <sys/auxv.h>
#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS (1ul << 8)
#endif
#endif

__thread uint8_t *ppc_mem;
__thread Process *tls_process;

void threads_start_main(uint32_t entry);
[[noreturn]] void threads_run_display();
const char *thread_label();

namespace {

std::vector<Process *> g_processes;
// Host functions by the guest addresses hle_address gave out. They are the same in every process.
constexpr uint32_t kHleBase = 0xC8000000;
constexpr uint32_t kMaxHleSlots = 16384;
std::atomic<ppc_func_t *> g_hle_table[kMaxHleSlots];
std::unordered_map<uint32_t, ppc_func_t *> g_hle_functions;
std::unordered_map<std::string, uint32_t> g_hle_addresses;
uint32_t g_next_hle_address = kHleBase;
// Guards the addresses given to host functions and stubs. Guest code on any thread looks them up
// (ppc_lookup_slow) without the runtime lock while others are still being given out.
std::shared_mutex g_hle_lock;

// Gives the next host function address to a name. Needs g_hle_lock exclusively.
uint32_t new_hle_address(const char *name) {
    uint32_t addr = g_next_hle_address;
    g_next_hle_address += 4;
    g_hle_addresses[name] = addr;
    return addr;
}

// RECOMP_TRACE logs every import call: from the start, or with a frame number above 1 from that
// frame of the program on the screen.
std::atomic<bool> g_trace;
uint32_t g_trace_frame;
std::atomic<uint32_t> g_display_frame;
const bool g_summary = getenv("RECOMP_SUMMARY") != nullptr;

// Holds guest time while paused so timers and frame deltas see no jump on resume.
void clock_on_pause(bool paused) {
    if (guest_clock::enabled()) {
        auto &s = guest_clock::state();
        if (paused) {
            s.paused.fetch_add(1, std::memory_order_acq_rel);
        } else if (s.paused.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            s.last_idle_ns.store(guest_clock::host_ns(), std::memory_order_release);
        }
    }
    if (paused) guest_clock::held_clock.hold();
    else guest_clock::held_clock.release();
}

const int g_clock_pause_hook = (guest_on_pause(clock_on_pause, true), 0);

auto &function_registry() {
    static std::unordered_map<std::string, ppc_func_t *> registry;
    return registry;
}

auto &data_registry() {
    static std::unordered_map<std::string, void (*)(uint32_t)> registry;
    return registry;
}

struct ProcessLocalType {
    void *(*create)();
    void (*destroy)(void *);
};

auto &process_local_types() {
    static std::vector<ProcessLocalType> types;
    return types;
}

void print_import_summary(const Process &process) {
    const RecompImport *imports = process.bundle->imports;
    std::vector<uint32_t> order;
    for (uint32_t i = 0; i < process.bundle->import_count; i++)
        if (process.imports[i].calls) order.push_back(i);
    std::sort(order.begin(), order.end(), [imports](uint32_t a, uint32_t b) {
        int libs = strcmp(imports[a].lib, imports[b].lib);
        return libs ? libs < 0 : strcmp(imports[a].name, imports[b].name) < 0;
    });
    fprintf(stderr, "\nimports called:\n");
    for (uint32_t i : order)
        fprintf(stderr, "%10llu  %s::%s%s\n", (unsigned long long)process.imports[i].calls, imports[i].lib,
                imports[i].name, process.imports[i].fn ? "" : "  [unimplemented]");
}

void print_import_summaries() {
    for (const Process *process : g_processes) print_import_summary(*process);
}

constexpr uint64_t kGuestSpace = 1ull << 32;

// The address space the generated code was built for. Address spaces can be next to each other and then share the guard
// between them, so guards stay reserved.
uint8_t *reserve_guest_memory(uint64_t at) {
    static std::unordered_set<uint64_t> guarded;
    bool reserved = true;
    for (uint64_t end : {at, at + kGuestSpace})
        if (guarded.insert(end).second) reserved &= !!platform::reserve_fixed(end - PPC_MEM_GUARD, 2 * PPC_MEM_GUARD);
    reserved &= !!platform::reserve_fixed(at + PPC_MEM_GUARD, kGuestSpace - 2 * PPC_MEM_GUARD);
    if (!reserved) fatal("cannot reserve the guest address space at %#llx", (unsigned long long)at);
    return (uint8_t *)at;
}

void release_guest_memory(uint8_t *mem) { platform::unmap(mem + PPC_MEM_GUARD, kGuestSpace - 2 * PPC_MEM_GUARD); }

void map_sections(const RecompBundle &bundle) {
    for (uint32_t i = 0; i < bundle.section_count; i++) mem_commit(bundle.sections[i].addr, bundle.sections[i].size);
    for (uint32_t module = 0; module < bundle.module_count; module++) module_load_image(module);
}

void build_code_table(Process &process) {
    const RecompBundle &bundle = *process.bundle;
    uint32_t low = UINT32_MAX, high = 0;
    for (uint32_t i = 0; i < bundle.func_count; i++) {
        low = std::min(low, bundle.funcs[i].addr);
        high = std::max(high, bundle.funcs[i].addr);
    }
    process.code_base = low;
    process.code_size = high - low + 4;
    process.code_table = (ppc_func_t **)calloc(process.code_size / 4, sizeof(ppc_func_t *));
    for (uint32_t i = 0; i < bundle.func_count; i++)
        process.code_table[(bundle.funcs[i].addr - low) / 4] = bundle.funcs[i].fn;
    *bundle.code_table = process.code_table;
    *bundle.code_base = process.code_base;
    *bundle.code_size = process.code_size;
}

// The address a recompiled module exports under this name, or 0.
uint32_t module_export(const RecompBundle &bundle, int module, const char *name, bool is_func) {
    for (uint32_t n = 0; n < bundle.export_count; n++) {
        const RecompExport &e = bundle.exports[n];
        if ((int)e.module == module && (bool)e.is_func == is_func && strcmp(e.name, name) == 0) return e.addr;
    }
    return 0;
}

// Writes the host values (HleData) of a module's data imports into its import section.
void bind_data_imports(const RecompBundle &bundle, uint32_t module) {
    for (uint32_t i = 0; i < bundle.import_count; i++) {
        const RecompImport &import = bundle.imports[i];
        if (import.is_func || import.module != module) continue;
        if (auto found = data_registry().find(import.name); found != data_registry().end()) found->second(import.addr);
    }
}

// coreinit's block copies and fills, which the host runs faster than the recompiled ones.
bool prefers_host(const char *name) {
    static constexpr std::string_view names[] = {"memcpy", "memmove", "memset", "OSBlockMove", "OSBlockSet"};
    return std::ranges::find(names, name) != std::end(names);
}

// Functions a recompiled module exports are called directly, except those the host is preferred for; the
// rest go to host functions.
void bind_imports(Process &process) {
    const RecompBundle &bundle = *process.bundle;
    const int coreinit = module_by_name("coreinit");
    // OSDynLoad_FindExport and static imports must see the same function.
    const auto wrap = [&](const char *name, ppc_func_t *(*bind)(ppc_func_t *)) {
        const uint32_t addr = module_export(bundle, coreinit, name, true);
        if (!addr || addr - process.code_base >= process.code_size) return;
        if (auto &fn = process.code_table[(addr - process.code_base) >> 2]) fn = bind(fn);
    };
    wrap("OSScreenFlipBuffersEx", avm::bind_screen_flip);
    wrap("OSWaitRendezvous", kernel::bind_rendezvous);
    swkbd::bind(process);
    process.imports.resize(bundle.import_count);
    for (uint32_t i = 0; i < bundle.import_count; i++) {
        const RecompImport &import = bundle.imports[i];
        if (import.is_func) {
            const int module = module_by_name(import.lib);
            const uint32_t addr = module_export(bundle, module, import.name, true);
            const auto found = function_registry().find(import.name);
            const bool host = found != function_registry().end() && !hle_internal_names().contains(import.name);
            if (addr && !(host && module == coreinit && prefers_host(import.name))) {
                process.imports[i].fn = ppc_lookup(addr);
            } else if (host) {
                process.imports[i].fn = found->second;
            }
            process.host_functions[import.addr] = import.thunk;
        } else if (!data_registry().count(import.name)) {
            log_line("unimplemented data import %s::%s", import.lib, import.name);
        }
    }
    for (uint32_t module = 0; module < bundle.module_count; module++) bind_data_imports(bundle, module);
}

uint32_t data_end(const RecompBundle &bundle) {
    uint32_t end = 0x10000000;
    for (uint32_t i = 0; i < bundle.section_count; i++) {
        const RecompSection &section = bundle.sections[i];
        if (section.addr >= 0x10000000 && section.addr < 0x50000000) end = std::max(end, section.addr + section.size);
    }
    return end;
}

bool is_mapped_string(uint32_t addr) {
    const RecompBundle &bundle = current_bundle();
    for (uint32_t i = 0; i < bundle.section_count; i++) {
        const RecompSection &section = bundle.sections[i];
        if (addr >= section.addr && addr - section.addr < section.size) return true;
    }
    return false;
}

} // namespace

// A library's name without its directory and .rpl.
static std::string library_name(std::string name) {
    if (size_t slash = name.find_last_of("/\\"); slash != std::string::npos) name.erase(0, slash + 1);
    if (name.size() > 4 && strcasecmp(name.c_str() + name.size() - 4, ".rpl") == 0) name.resize(name.size() - 4);
    return name;
}

int module_by_name(const char *text) {
    const std::string name = library_name(text);
    const RecompBundle &bundle = current_bundle();
    for (uint32_t n = 0; n < bundle.module_count; n++)
        if (strcasecmp(bundle.modules[n].name, name.c_str()) == 0) return (int)n;
    return -1;
}

// The image includes the module's import sections, so its data imports are bound again.
void module_load_image(uint32_t module) {
    const RecompBundle &bundle = current_bundle();
    const std::vector<VerifiedRpx> &sources = current_process().sources;
    for (uint32_t i = 0; i < bundle.section_count; i++) {
        const RecompSection &section = bundle.sections[i];
        if (section.module != module) continue;
        memset(MEM(section.addr), 0, section.size);
        if (section.file_section_index >= 0 && module < sources.size()) {
            const auto &secs = sources[module].sections;
            size_t idx = (size_t)section.file_section_index;
            if (idx < secs.size() && !secs[idx].empty()) {
                size_t copy_len = std::min((size_t)section.data_size, secs[idx].size());
                memcpy(MEM(section.addr), secs[idx].data(), copy_len);
            }
        }
    }
    for (uint32_t i = 0; i < bundle.fixup_count; i++) {
        const RecompFixup &fixup = bundle.fixups[i];
        if (fixup.section >= bundle.section_count) continue;
        const RecompSection &section = bundle.sections[fixup.section];
        if (section.module != module) continue;
        memcpy(MEM(section.addr + fixup.offset), bundle.fixup_bytes + fixup.data_offset, fixup.size);
    }
    bind_data_imports(bundle, module);
    if (!module && current_process().mods) current_process().mods->reapply_patches();
}

void memory_init(uint32_t mem2_base);

Process::Process(bool iosu) : iosu(iosu) {
    const auto &types = process_local_types();
    for (size_t i = 0; i < types.size(); i++) locals[i] = types[i].create();
    if (!iosu) g_processes.push_back(this);
}

static void shutdown_mods(Process &process) {
    if (!process.mods || !process.exiting.on_exit) return;
    process.exiting.on_exit = nullptr;
    ProcessScope scope(&process);
    process.mods->shutdown();
    nand().clear_content_overlays(process.bundle->title_id);
}

Process::~Process() {
    shutdown_mods(*this);
    std::erase(g_processes, this);
    const auto &types = process_local_types();
    for (size_t i = 0; i < types.size(); i++) types[i].destroy(locals[i]);
    if (code_table && *bundle->code_table == code_table) {
        *bundle->code_table = nullptr;
        *bundle->code_size = 0;
    }
    free(code_table);
}

const std::vector<Process *> &processes() { return g_processes; }

size_t process_local_register(void *(*create)(), void (*destroy)(void *)) {
    auto &types = process_local_types();
    if (!g_processes.empty() || types.size() == Process::kMaxLocals) fatal("cannot add process state");
    types.push_back({create, destroy});
    return types.size() - 1;
}

void ppc_no_process(const char *caller) { fatal("%s runs on a host thread that has no guest process", caller); }

uint32_t bundle_link_or_zero(const char *name) {
    const RecompBundle &bundle = current_bundle();
    for (uint32_t i = 0; i < bundle.link_count; i++)
        if (strcmp(bundle.links[i].name, name) == 0) return bundle.links[i].addr;
    return 0;
}

uint32_t bundle_link(const char *name) {
    uint32_t addr = bundle_link_or_zero(name);
    if (!addr) fatal("the program was recompiled without the coreinit function %s", name);
    return addr;
}

static std::string bundle_file(const RecompBundle *bundle) {
    platform::Location info;
    return bundle && platform::locate(bundle, info) && info.file ? info.file : "";
}

// RECOMP_NAND, else the user's NAND when it exists. Empty with RECOMP_VOL, or for the vol beside the program.
std::string nand_root() {
    if (const char *text = getenv("RECOMP_NAND")) return text;
    if (getenv("RECOMP_VOL")) return {};
    struct stat info;
    const std::string user = nand_default_root();
    return !user.empty() && stat(user.c_str(), &info) == 0 && S_ISDIR(info.st_mode) ? user : std::string();
}

// The line is all that a program started from a terminal gives.
static void report_unsaved(uint64_t title, int error) {
    char name[32] = "The program";
    if (title) snprintf(name, sizeof name, "Title %016llX", (unsigned long long)title);
    log_line("%s may not have saved: %s", name, error == ENOSPC ? "the disk is full" : strerror(error));
    display::save_failed(title, error, false);
}

// Desktop sessions acquire storage before letting IOSU run. Command-line
// boots open it lazily and hold it until exit.
static auto &storage = *new std::unique_ptr<Nand>;
static std::string acquire_console_storage(const std::string &program) {
    unsaved_files().clear();
    unsaved_files().listen(report_unsaved);
    std::string error;
    if (storage && !storage->root_directory().empty()) {
        if (!storage->acquire_storage(error)) return "Cannot open console storage: " + error;
    } else if (auto root = nand_root(); !root.empty()) {
        auto opened = Nand::open(root, error);
        if (!opened) return "Cannot open console storage " + root + ": " + error;
        if (!error.empty()) log_line("NAND: %s", error.c_str());
        guest_clock::keep_adjustment(root + "/clock");
        storage = std::move(opened);
    } else {
        // Standalone programs have independent content and saves. Only
        // change the active volume before boot or while IOSU is parked.
        storage = Nand::vol(standalone_volume(program));
    }
    return {};
}

Nand &nand() {
    static std::once_flag initialized;
    std::call_once(initialized, [] {
        if (storage) return;
        auto error = acquire_console_storage(tls_process ? bundle_file(tls_process->bundle) : "");
        if (!error.empty()) fatal("%s", error.c_str());
    });
    return *storage;
}

uint32_t ios::device_id() {
    static const uint32_t id = nand().ticket_device_id();
    return id ? id : 0x40000001;
}

uint64_t title_id() {
    static const auto override_id = []() -> std::pair<bool, uint64_t> {
        if (const char *text = getenv("RECOMP_TITLE_ID")) return {true, strtoull(text, nullptr, 16)};
        return {false, 0};
    }();
    return override_id.first ? override_id.second : current_bundle().title_id;
}

void log_line(const char *format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "[%s] ", thread_label());
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
}

void fatal(const char *format, ...) {
    char message[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof message, format, args);
    va_end(args);
    crash_report(message);
    // Fatal errors can occur inside the renderer, where normal teardown cannot run.
    std::_Exit(1);
}

namespace {
struct RangeList {
    using Range = std::pair<uint64_t, uint64_t>;
    Range largest;
    std::vector<Range> sorted;
};
struct Mappings {
    std::mutex lock;
    std::map<uint64_t, uint64_t> ranges;
    // Lock-free sorted snapshot published on every mem_commit; retired snapshots are freed with Mappings.
    std::atomic<const RangeList *> snapshot{nullptr};
    std::vector<std::unique_ptr<const RangeList>> retired;
};
ProcessLocal<Mappings> g_mappings;
}

uint8_t *mapped_memory(uint32_t addr, uint32_t size) {
    const RangeList *snap = g_mappings->snapshot.load(std::memory_order_acquire);
    if (!snap) return nullptr;
    // Most draw data lives in the largest contiguous mapping.
    const uint64_t end = uint64_t(addr) + size;
    if (addr >= snap->largest.first && end <= snap->largest.second) return MEM(addr);
    const auto &ranges = snap->sorted;
    auto after = std::upper_bound(ranges.begin(), ranges.end(), addr,
                                  [](uint64_t a, const RangeList::Range &r) { return a < r.first; });
    if (after == ranges.begin() || end > std::prev(after)->second) return nullptr;
    return MEM(addr);
}

MappedRange mapped_largest_range() {
    const RangeList *snap = g_mappings->snapshot.load(std::memory_order_acquire);
    return snap ? MappedRange{snap->largest.first, snap->largest.second} : MappedRange{0, 0};
}

std::vector<MappedRange> mapped_ranges() {
    std::vector<MappedRange> ranges;
    if (const RangeList *snap = g_mappings->snapshot.load(std::memory_order_acquire))
        for (auto [begin, end] : snap->sorted) ranges.push_back({begin, end});
    return ranges;
}

void mem_commit(uint32_t addr, uint32_t size) {
    uint64_t start = addr & ~0xFFFull;
    uint64_t end = ((uint64_t)addr + size + 0xFFF) & ~0xFFFull;
    if (!platform::commit(MEM(0) + start, end - start)) fatal("cannot commit guest memory at %08X", addr);
    Mappings &memory = *g_mappings;
    std::lock_guard lock(memory.lock);
    auto it = memory.ranges.lower_bound(start);
    if (it != memory.ranges.begin() && std::prev(it)->second >= start) --it;
    while (it != memory.ranges.end() && it->first <= end) {
        start = std::min(start, it->first);
        end = std::max(end, it->second);
        it = memory.ranges.erase(it);
    }
    memory.ranges.emplace(start, end);
    auto next = std::make_unique<RangeList>();
    next->sorted.assign(memory.ranges.begin(), memory.ranges.end());
    next->largest = std::ranges::max(next->sorted, {}, [](const auto &r) { return r.second - r.first; });
    const RangeList *raw = next.get();
    memory.retired.push_back(std::move(next));
    memory.snapshot.store(raw, std::memory_order_release);
}

// Place the guest's codegen pages between the loader area and MMIO, around the
// bundle's existing mappings. The process has no running threads at this point.
uint32_t map_codegen_area(uint32_t size) {
    constexpr uint32_t limit = 0x0C000000;
    uint64_t addr = 0x01800000;
    if (!size || (size & 0xFFF)) return 0;
    for (auto [start, end] : g_mappings->ranges) {
        if (addr + size <= start) break;
        addr = std::max(addr, end);
    }
    if (addr + size > limit) return 0;
    mem_commit(uint32_t(addr), size);
    Process &process = current_process();
    process.codegen_base = uint32_t(addr);
    process.codegen_size = size;
    return uint32_t(addr);
}

HleFunction::HleFunction(const char *name, ppc_func_t *fn) { function_registry()[name] = fn; }
HleData::HleData(const char *name, void (*init)(uint32_t)) { data_registry()[name] = init; }

namespace {

// The address of the host function registered under a name, or 0.
uint32_t registered_address(const char *name) {
    std::unique_lock lock(g_hle_lock);
    auto existing = g_hle_addresses.find(name);
    if (existing != g_hle_addresses.end()) return existing->second;
    auto found = function_registry().find(name);
    if (found == function_registry().end()) return 0;
    uint32_t addr = new_hle_address(name);
    uint32_t slot = (addr - kHleBase) >> 2;
    if (slot < kMaxHleSlots) g_hle_table[slot].store(found->second, std::memory_order_release);
    else g_hle_functions[addr] = found->second;
    return addr;
}

} // namespace

uint32_t hle_address(const char *name) {
    uint32_t addr = registered_address(name);
    if (!addr) fatal("no host implementation of %s", name);
    return addr;
}

uint32_t hle_address_or_zero(const char *name) {
    return hle_internal_names().contains(name) ? 0 : registered_address(name);
}

namespace {

struct Stub {
    std::string name;
    std::atomic<bool> reported{false};
    explicit Stub(std::string name) : name(std::move(name)) {}
};
std::atomic<Stub *> g_stub_table[kMaxHleSlots];
std::unordered_map<uint32_t, Stub> g_stubs;
thread_local Stub *tls_stub;

void call_stub(PPCContext *c) {
    if (!tls_stub->reported.exchange(true, std::memory_order_relaxed))
        log_line("unimplemented dynamic export %s", tls_stub->name.c_str());
    if (fail_on_unimplemented())
        fatal("unimplemented dynamic export %s (RECOMP_FAIL_ON_UNIMPLEMENTED=1)", tls_stub->name.c_str());
    c->r[3] = 0;
}

thread_local uint32_t tls_generated;

void call_generated(PPCContext *c) {
    const Process &process = current_process();
    ppc_interpret(c, tls_generated, process.codegen_base, process.codegen_size);
}

} // namespace

uint32_t hle_stub_address(const char *name) {
    // A guest names the stubs: bound each name, and their number by the address table. Mangled
    // C++ export names stay well under this.
    constexpr size_t kMaxName = 0x400;
    if (strnlen(name, kMaxName + 1) > kMaxName || hle_internal_names().contains(name)) return 0;
    std::unique_lock lock(g_hle_lock);
    auto existing = g_hle_addresses.find(name);
    if (existing != g_hle_addresses.end()) return existing->second;
    if (g_next_hle_address - kHleBase >= 4 * kMaxHleSlots) return 0;
    uint32_t addr = new_hle_address(name);
    auto [it, _] = g_stubs.try_emplace(addr, name);
    g_stub_table[(addr - kHleBase) >> 2].store(&it->second, std::memory_order_release);
    return addr;
}

const char *hle_name(uint32_t addr, bool &stub) {
    // Crash reports call this; one from a thread that holds the lock reads without it.
    std::shared_lock lock(g_hle_lock, std::try_to_lock);
    stub = g_stubs.count(addr) != 0;
    for (auto &[name, hle] : g_hle_addresses)
        if (hle == addr) return name.c_str();
    return nullptr;
}

[[noreturn]] static void guest_trap(const char *format, ...) __attribute__((format(printf, 1, 2)));

ppc_func_t *ppc_lookup_slow(uint32_t addr) {
    uint32_t hle_off = addr - kHleBase;
    if ((hle_off & 3) == 0 && (hle_off >> 2) < kMaxHleSlots) {
        uint32_t slot = hle_off >> 2;
        if (ppc_func_t *fn = g_hle_table[slot].load(std::memory_order_acquire)) return fn;
        if (Stub *stub = g_stub_table[slot].load(std::memory_order_acquire)) {
            tls_stub = stub;
            return call_stub;
        }
    }
    const Process &process = current_process();
    if (addr - process.codegen_base < process.codegen_size) {
        tls_generated = addr & ~3u;
        return call_generated;
    }
    if (auto found = process.host_functions.find(addr); found != process.host_functions.end()) return found->second;
    {
        std::shared_lock lock(g_hle_lock);
        if (auto found = g_hle_functions.find(addr); found != g_hle_functions.end()) return found->second;
    }
    guest_trap("call to %08X, which is not a known function", addr);
}

ppc_func_t *ppc_lookup(uint32_t addr) {
    const Process &process = current_process();
    uint32_t offset = addr - process.code_base;
    if (offset < process.code_size)
        if (ppc_func_t *fn = process.code_table[offset >> 2]) return fn;
    return ppc_lookup_slow(addr);
}

void hle_dispatch(PPCContext *c, uint32_t index) {
    Process &process = current_process();
    ImportState &state = process.imports[index];
    if (GuestThread *thread = current_thread()) {
        GuestThread::ImportCall &call = thread->recent_imports[thread->import_calls++ % GuestThread::kRecentImports];
        call = {index, c->lr, {c->r[3], c->r[4], c->r[5], c->r[6]}};
    }
    if (__builtin_expect(!state.fn, 0)) {
        const RecompImport &import = process.bundle->imports[index];
        uint64_t prev = __atomic_fetch_add(&state.calls, 1, __ATOMIC_RELAXED);
        const bool tracing = g_trace.load(std::memory_order_relaxed);
        if (tracing && g_import_trace)
            g_import_trace->record(import, *c, g_display_frame.load(std::memory_order_relaxed), false, true);
        if ((tracing && !g_import_trace) || prev == 0)
            log_line("unimplemented %s::%s(%08X, %08X, %08X, %08X) lr=%08X", import.lib, import.name, c->r[3], c->r[4],
                     c->r[5], c->r[6], c->lr);
        if (fail_on_unimplemented())
            fatal("unimplemented import %s::%s (RECOMP_FAIL_ON_UNIMPLEMENTED=1)", import.lib, import.name);
        // An FS call that reported success would leave its outputs unset and post no completion.
        c->r[3] = returns_fs_status(import.lib, import.name) ? (uint32_t)kFsStatusUnsupportedCommand : 0;
        return;
    }
    if (__builtin_expect(g_summary, 0)) __atomic_fetch_add(&state.calls, 1, __ATOMIC_RELAXED);
    if (__builtin_expect(g_trace.load(std::memory_order_relaxed), 0)) {
        const RecompImport &import = process.bundle->imports[index];
        if (g_import_trace) {
            uint32_t frame = g_display_frame.load(std::memory_order_relaxed);
            if (process.upid == kernel::kUpidRoot && g_import_trace->root_poll(import, c, frame, state.fn)) return;
            g_import_trace->record(import, *c, frame, false);
        } else
            log_line("%s::%s(%08X, %08X, %08X, %08X) lr=%08X", import.lib, import.name, c->r[3], c->r[4], c->r[5],
                     c->r[6], c->lr);
    }
    state.fn(c);
    if (__builtin_expect(g_trace.load(std::memory_order_relaxed), 0)) {
        const RecompImport &import = process.bundle->imports[index];
        if (g_import_trace) g_import_trace->record(import, *c, g_display_frame.load(std::memory_order_relaxed), true);
        else log_line("  %s -> %08X", import.name, c->r[3]);
    }
}

uint64_t os_ticks() {
    if (guest_clock::enabled()) return guest_clock::ticks();
    const int64_t guest_ns = guest_clock::held_clock.now();
    return (uint64_t)(guest_ns / 1000000000ll * (int64_t)kTicksPerSecond +
                      (guest_ns % 1000000000ll) * (int64_t)kTicksPerSecond / 1000000000ll);
}

uint64_t ppc_timebase(void) { return os_ticks(); }

void frame_reached(uint32_t frame) {
    if (guest_clock::enabled()) {
        guest_clock::on_frame(frame);
        const bool lock = !sched_holds_lock();
        if (lock) sched_enter();
        kernel::wake_timers();
        wake_alarms();
        if (lock) sched_leave();
    }
    if (g_import_trace) g_display_frame.store(frame, std::memory_order_relaxed);
    if (g_trace_frame > 1 && frame == g_trace_frame) g_trace = true;
    // RECOMP_LAUNCH=<title>,<frame>: the program on the screen launches the title at that frame, as
    // OSLaunchTitlel would.
    static const auto launch = [] {
        std::pair<uint64_t, uint32_t> request{};
        if (const char *text = getenv("RECOMP_LAUNCH"))
            if (sscanf(text, "%" SCNx64 ",%u", &request.first, &request.second) != 2) request = {};
        return request;
    }();
    if (launch.first && frame == launch.second && kernel::system_mode()) {
        const bool lock = !sched_holds_lock();
        if (lock) sched_enter();
        log_line("RECOMP_LAUNCH: %016llx", (unsigned long long)launch.first);
        kernel::launch_title(launch.first);
        if (lock) sched_leave();
    }
}

// A translated trap can return to the scheduler. Direct boots and unsafe native
// callbacks still terminate the host with its usual report.
[[noreturn]] static void guest_trap(const char *format, ...) {
    char message[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof message, format, args);
    va_end(args);
    guest_fault::raise(message);
    fatal("%s", message);
}

void ppc_trap(PPCContext *c, uint32_t addr) {
    char message[1024];
    snprintf(message, sizeof message, "trap at %08X (r3=%08X r4=\"%s\" r5=\"%s\")", addr, c->r[3],
             is_mapped_string(c->r[4]) ? guest_string(c->r[4]).c_str() : "?",
             is_mapped_string(c->r[5]) ? guest_string(c->r[5]).c_str() : "?");
    guest_trap("%s", message);
}

void ppc_syscall(PPCContext *c, uint32_t addr) { kernel::syscall(c, addr); }

void ppc_unsupported(PPCContext *, uint32_t addr, uint32_t word) {
    guest_trap("unsupported instruction %08X at %08X", word, addr);
}

void ppc_bad_branch(PPCContext *, uint32_t addr, uint32_t target) {
    guest_trap("branch at %08X to %08X, which is outside the recompiled code", addr, target);
}

namespace {

struct ArgReader {
    PPCContext *c;
    int gpr, fpr = 1;
    uint32_t stack;

    uint32_t word() {
        if (gpr <= 10) return c->r[gpr++];
        uint32_t value = ld32(stack);
        stack += 4;
        return value;
    }
    uint64_t dword() {
        if (gpr % 2 == 0) gpr++;
        if (gpr <= 9) {
            uint64_t value = ((uint64_t)c->r[gpr] << 32) | c->r[gpr + 1];
            gpr += 2;
            return value;
        }
        gpr = 11;
        stack = (stack + 7) & ~7u;
        uint64_t value = ld64(stack);
        stack += 8;
        return value;
    }
    double real() {
        if (fpr <= 8) return c->f[fpr++];
        stack = (stack + 7) & ~7u;
        double value = ldf64(stack);
        stack += 8;
        return value;
    }
};

} // namespace

std::string guest_format(PPCContext *c, uint32_t format, int first_reg) {
    // The guest's widths and strings size host allocations; no log line needs more than these.
    constexpr int kMaxWidth = 4096;
    constexpr size_t kMaxOutput = 0x100000;
    ArgReader args{c, first_reg, 1, c->r[1] + 8};
    std::string out;
    const std::string text = guest_string(format, kMaxOutput);
    for (const char *p = text.c_str(); *p && out.size() < kMaxOutput; p++) {
        if (*p != '%') {
            out += *p;
            continue;
        }
        std::string spec = "%";
        p++;
        while (*p && strchr("-+ #0", *p)) spec += *p++;
        // Widths and precisions given as '*' are read from the arguments.
        const auto number = [&] {
            if (*p == '*') {
                p++;
                return std::clamp((int32_t)args.word(), -kMaxWidth, kMaxWidth);
            }
            int value = 0;
            for (; *p >= '0' && *p <= '9'; p++) value = std::min(value * 10 + (*p - '0'), kMaxWidth);
            return value;
        };
        if (const int width = number()) spec += std::to_string(width);
        if (*p == '.') {
            p++;
            // A negative precision counts as none.
            if (const int precision = number(); precision >= 0) spec += '.' + std::to_string(precision);
        }
        bool wide = false;
        while (*p && strchr("hlLzjt", *p)) {
            if (p[0] == 'l' && p[1] == 'l') wide = true;
            if (*p == 'L' || *p == 'j') wide = true;
            p++;
        }
        if (!*p) break;
        char buffer[512] = "";
        switch (*p) {
        case '%': out += '%'; continue;
        case 'd':
        case 'i':
            spec += "lld";
            snprintf(buffer, sizeof buffer, spec.c_str(),
                     wide ? (long long)args.dword() : (long long)(int32_t)args.word());
            break;
        case 'u':
        case 'x':
        case 'X':
        case 'o':
            spec += "ll";
            spec += *p;
            snprintf(buffer, sizeof buffer, spec.c_str(),
                     wide ? (unsigned long long)args.dword() : (unsigned long long)args.word());
            break;
        case 'c':
            spec += 'c';
            snprintf(buffer, sizeof buffer, spec.c_str(), (int)args.word());
            break;
        case 'p': snprintf(buffer, sizeof buffer, "%08X", args.word()); break;
        case 's': {
            // Text with a precision need not end in a zero.
            const size_t point = spec.find('.');
            const int precision = point == std::string::npos ? -1 : atoi(spec.c_str() + point + 1);
            spec += 's';
            const std::string argument =
                guest_string(args.word(), precision < 0 ? kMaxOutput : std::min<size_t>(precision, kMaxOutput));
            int length = snprintf(buffer, sizeof buffer, spec.c_str(), argument.c_str());
            if (length >= (int)sizeof buffer) {
                std::string large(std::min<size_t>(length, kMaxOutput) + 1, '\0');
                snprintf(large.data(), large.size(), spec.c_str(), argument.c_str());
                large.pop_back();
                out += large;
                continue;
            }
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G':
            spec += *p;
            snprintf(buffer, sizeof buffer, spec.c_str(), args.real());
            break;
        default: snprintf(buffer, sizeof buffer, "%%%c", *p); break;
        }
        out += buffer;
    }
    return out;
}

void Arena::init(uint32_t new_base, uint32_t new_size) {
    base = new_base;
    size = new_size;
    free_blocks.clear();
    used_blocks.clear();
    free_blocks[base] = size;
}

uint32_t Arena::alloc(uint32_t bytes, int32_t align) {
    bool from_top = align < 0;
    uint32_t alignment = std::max<uint32_t>(from_top ? -align : align, 4);
    bytes = std::max<uint32_t>((bytes + 3) & ~3u, 4);
    auto place = [&](uint32_t start, uint32_t length) -> uint64_t {
        uint64_t end = (uint64_t)start + length;
        uint64_t at = from_top ? ((end - bytes) & ~(uint64_t)(alignment - 1))
                               : (((uint64_t)start + alignment - 1) & ~(uint64_t)(alignment - 1));
        return bytes <= length && at >= start && at + bytes <= end ? at : UINT64_MAX;
    };
    auto take = [&](std::map<uint32_t, uint32_t>::iterator block, uint32_t at) {
        uint32_t start = block->first, end = start + block->second;
        free_blocks.erase(block);
        if (at > start) free_blocks[start] = at - start;
        if (at + bytes < end) free_blocks[at + bytes] = end - (at + bytes);
        used_blocks[at] = bytes;
        return at;
    };
    if (from_top) {
        for (auto block = free_blocks.end(); block != free_blocks.begin();) {
            --block;
            uint64_t at = place(block->first, block->second);
            if (at != UINT64_MAX) return take(block, (uint32_t)at);
        }
    } else {
        for (auto block = free_blocks.begin(); block != free_blocks.end(); ++block) {
            uint64_t at = place(block->first, block->second);
            if (at != UINT64_MAX) return take(block, (uint32_t)at);
        }
    }
    return 0;
}

bool Arena::free(uint32_t addr) {
    auto used = used_blocks.find(addr);
    if (used == used_blocks.end()) return false;
    uint32_t start = addr, length = used->second;
    used_blocks.erase(used);
    auto next = free_blocks.lower_bound(start);
    if (next != free_blocks.end() && next->first == start + length) {
        length += next->second;
        next = free_blocks.erase(next);
    }
    if (next != free_blocks.begin()) {
        auto previous = std::prev(next);
        if (previous->first + previous->second == start) {
            previous->second += length;
            return true;
        }
    }
    free_blocks[start] = length;
    return true;
}

uint32_t Arena::block_size(uint32_t addr) const {
    auto used = used_blocks.find(addr);
    return used == used_blocks.end() ? 0 : used->second;
}

uint32_t Arena::largest_free(int32_t align) const {
    uint32_t alignment = std::max<uint32_t>(align < 0 ? -align : align, 4);
    uint32_t best = 0;
    for (auto [start, length] : free_blocks) {
        uint32_t aligned = (start + alignment - 1) & ~(alignment - 1);
        if (aligned - start < length) best = std::max(best, length - (aligned - start));
    }
    return best;
}

uint32_t Arena::total_free() const {
    uint32_t total = 0;
    for (auto [start, length] : free_blocks) total += length;
    return total;
}

namespace {

// The bundle's shared object: the path itself, or the one .so (.dll on Windows) in a bundle directory.
std::string program_path(const std::string &path) {
    namespace fs = std::filesystem;
    std::error_code error;
    if (!fs::is_directory(path, error)) return path;
    std::string found;
    for (const fs::directory_entry &entry : fs::directory_iterator(path, error)) {
        if (entry.path().extension() != platform::kLibrarySuffix) continue;
        if (!found.empty())
            fatal("%s holds more than one %s; name the program", path.c_str(), platform::kLibrarySuffix);
        found = entry.path().string();
    }
    if (found.empty()) fatal("%s holds no recompiled program (%s)", path.c_str(), platform::kLibrarySuffix);
    return found;
}

#if defined(__x86_64__)
bool cpu_runs_x86_level(unsigned level) {
    __builtin_cpu_init();
    switch (level) {
    case 1: return true;
    case 2: return __builtin_cpu_supports("x86-64-v2");
    case 3: return __builtin_cpu_supports("x86-64-v3");
    default: return false;
    }
}
#elif defined(__aarch64__)
bool cpu_runs_arm64_level(unsigned level) {
    switch (level) {
    case 1: return true;
#ifdef __linux__
    case 2: return (getauxval(AT_HWCAP) & HWCAP_ATOMICS) != 0;
#endif
    default: return false;
    }
}
#endif

// The program in a loaded library, or null with the reason this host cannot run it in `error`.
const RecompBundle *check_program(void *handle, const std::string &path, std::string &error) {
    char text[1024];
    auto bundle = (const RecompBundle *)platform::library_symbol(handle, "recomp_bundle");
    if (!bundle) {
        snprintf(text, sizeof text, "%s is not a recompiled program: %s", path.c_str(),
                 platform::library_error().c_str());
        return error = text, nullptr;
    }
    if (bundle->abi_version != RECOMP_ABI_VERSION) {
        snprintf(text, sizeof text,
                 "%s was recompiled for runtime ABI %u, this runtime is ABI %u. Rebuild this bundle.", path.c_str(),
                 bundle->abi_version, RECOMP_ABI_VERSION);
        return error = text, nullptr;
    }
#ifdef RECOMP_BUILD_ID
    if (auto build_id = (const char *)platform::library_symbol(handle, "recomp_build_id");
        !build_id || strcmp(build_id, RECOMP_BUILD_ID) != 0) {
        snprintf(text, sizeof text, "%s was compiled for a different cafe build (%s vs %s); rebuild this bundle",
                 path.c_str(), build_id ? build_id : "missing", RECOMP_BUILD_ID);
        return error = text, nullptr;
    }
#endif
#if defined(__x86_64__)
    // Programs built before the level was recorded have none.
    if (auto level = (const unsigned *)platform::library_symbol(handle, "recomp_x86_level");
        level && !cpu_runs_x86_level(*level)) {
        snprintf(text, sizeof text,
                 "%s was compiled for x86-64-v%u, which this CPU lacks. Rebuild it on this machine, or with "
                 "MARCH=-march=x86-64 to run anywhere",
                 path.c_str(), *level);
        return error = text, nullptr;
    }
#elif defined(__aarch64__)
    if (auto level = (const unsigned *)platform::library_symbol(handle, "recomp_arm64_level");
        level && !cpu_runs_arm64_level(*level)) {
        snprintf(text, sizeof text,
                 "%s was compiled for ARM64 level %u%s, which this host does not support. "
                 "Rebuild it with MARCH=-march=armv8-a",
                 path.c_str(), *level, *level == 2 ? " (armv8-a+lse)" : "");
        return error = text, nullptr;
    }
#endif
    // Older bundles could leave coreinit or gx2 to the runtime.
    const auto is_gx2 = [](const char *name) { return !strcasecmp(library_name(name).c_str(), "gx2"); };
    bool coreinit = false, uses_gx2 = false, has_gx2 = false;
    for (uint32_t i = 0; i < bundle->link_count; i++) coreinit |= !strcmp(bundle->links[i].name, "CoreinitEntry");
    for (uint32_t i = 0; i < bundle->import_count; i++) uses_gx2 |= is_gx2(bundle->imports[i].lib);
    for (uint32_t i = 1; i < bundle->module_count; i++) has_gx2 |= is_gx2(bundle->modules[i].name);
    if (const char *missing = !coreinit ? "coreinit" : uses_gx2 && !has_gx2 ? "gx2" : nullptr) {
        snprintf(text, sizeof text, "%s was compiled without the console's %s.rpl. Rebuild this bundle.", path.c_str(),
                 missing);
        return error = text, nullptr;
    }
    return bundle;
}

// Loads a recompiled program, or returns null with the reason in `error`. It stays loaded until the
// host exits or closes `library`. One that cannot run is closed at once: the loader finds libraries by
// path, so it would hand out the old file again after a rebuild.
const RecompBundle *open_program(const std::string &path, std::string &error, void **library = nullptr) {
    error = bundle_status(path);
    if (!error.empty()) return nullptr;
    void *handle = platform::library_open(path);
    if (!handle) return error = platform::library_error() + ". Rebuild this bundle.", nullptr;
    const RecompBundle *bundle = check_program(handle, path, error);
    if (!bundle) platform::library_close(handle);
    else if (library) *library = handle;
    return bundle;
}

const RecompBundle *load_program(const std::string &path) {
    std::string error;
    const RecompBundle *bundle = open_program(path, error);
    if (!bundle) fatal("%s", error.c_str());
    return bundle;
}

// Loads the original file of each of the program's modules, for the data the bundle leaves out.
std::vector<VerifiedRpx> load_sources(const RecompBundle &bundle) {
    std::vector<VerifiedRpx> sources(bundle.module_count);
    const char *nand = getenv("RECOMP_NAND");
    const std::string root = nand ? nand : nand_default_root();
    std::string path;
    for (uint32_t i = 0; i < bundle.module_count; i++) {
        const RecompModule &module = bundle.modules[i];
        if (!module.sha256 || !*module.sha256) continue;
        platform::Location info;
        if (path.empty() && platform::locate(&bundle, info) && info.file) path = info.file;
        std::string error;
        if (!load_module_source(path, module.name, module.sha256, root, bundle.title_id, sources[i], error))
            fatal("%s", error.c_str());
    }
    return sources;
}

// Loads the mods of a new process's title. Returns why they cannot be read, or nothing.
std::string load_mods(Process &process) {
    const RecompBundle &bundle = *process.bundle;
    if (!bundle.title_id) return {};
    const auto root = mods::default_mods_dir(nand().root_directory());
    if (root.empty()) return {};
    const char *program = bundle.module_count ? bundle.modules[0].sha256 : nullptr;
    std::string problem;
    auto enabled = mods::discover_mods(root, bundle.title_id, program ? program : "", problem);
    if (!problem.empty()) return problem + ".";
    if (enabled.empty()) return {};
    std::vector<std::string> overlays;
    for (const auto &mod : enabled)
        if (!mod.content_dir.empty()) overlays.push_back(mod.content_dir);
    if (!overlays.empty()) nand().set_content_overlays(bundle.title_id, std::move(overlays));
    process.mods = std::make_shared<mods::Session>();
    process.exiting.on_exit = shutdown_mods;
    process.mods->activate_for_bundle(bundle, process.mem, process.code_table, process.code_base, process.code_size,
                                      std::move(enabled));
    static const int cleanup = std::atexit([] {
        for (auto *p : processes()) shutdown_mods(*p);
    });
    (void)cleanup;
    return {};
}

// Opens the storage for a run from the library, if the mods in it can be read. Returns what went wrong, or
// nothing. A game that another one starts is checked in create_program.
std::string open_session_storage(const RecompBundle *program) {
    if (auto error = acquire_console_storage(bundle_file(program)); !error.empty()) return error;
    if (program && !program->title_id) return {};
    std::string problem;
    std::vector<std::string> ignored; // load_mods prints them
    mods::discover_all_mods(mods::default_mods_dir(nand().root_directory()), problem, &ignored);
    if (problem.empty()) return {};
    storage->release_storage();
    return problem + ".";
}

// A process for a recompiled program, mapped and bound but not started. Needs the runtime lock
// once other processes run. Null while an ended process in its slot still stops, or when its mods cannot be
// read, which ends the run.
Process *create_program(const RecompBundle *bundle) {
    // A new process takes the address space of an ended one in its slot. Wait until its threads
    // and contexts have stopped and release its renderer state before unmapping.
    for (Process *old : processes()) {
        if (old->mem != (uint8_t *)bundle->mem_base) continue;
        // A waiter can exit without returning from sched_wait. Claim only for the renderer
        // release, which may temporarily drop the runtime lock without running exit checks.
        if (!old->exiting || !wait_threads_stopped(*old) || !kernel::wait_contexts_stopped(*old) || old->reclaiming)
            return nullptr;
        old->reclaiming = true;
        shutdown_mods(*old);
        gx2::release_process(*old);
        if (g_summary) print_import_summary(*old);
        release_guest_memory(old->mem);
        delete old;
        break;
    }
    std::vector<VerifiedRpx> sources = load_sources(*bundle);
    Process *process = new Process;
    process->bundle = bundle;
    process->recoverable = kernel::crash_process != nullptr;
    process->sources = std::move(sources);
    process->mem = reserve_guest_memory(bundle->mem_base);
    std::string problem;
    {
        ProcessScope scope(process);
        map_sections(*bundle);
        build_code_table(*process);
        *bundle->gather_pipes = process->gather;
        constexpr uint32_t system_base = kernel::kOverlayBase + kernel::kOverlaySize;
        mem_commit(system_base, 0x04000000);
        mem_commit(PPC_CORE_AREA, 0x400);
        process->system_arena.init(system_base, 0x04000000);
        uint32_t data_start = (data_end(*bundle) + 0xFFFF) & ~0xFFFFu;
        if (kernel::runs_coreinit()) kernel::map_coreinit_memory(data_start);
        else memory_init(data_start);
        bind_imports(*process);
        problem = load_mods(*process);
    }
    if (problem.empty()) return process;
    release_guest_memory(process->mem);
    delete process;
    // crash_process ends the running process, of which a run that only starts has none.
    if (!tls_process || !kernel::crash_process) fatal("%s", problem.c_str());
    kernel::crash_process(problem.c_str(), "");
    return nullptr;
}

// The whole system: root, the OS title's supervisor, and the recompiled titles it starts.
constexpr uint64_t kOsTitle = 0x000500101000400Aull;
// The recompiled titles by ID. A rescan adds titles while guest threads look them up.
std::mutex g_titles_mutex;
std::unordered_map<uint64_t, const RecompBundle *> g_titles;
std::vector<const RecompBundle *> g_standalone;
// Which file a path held, so that a rebuilt one is noticed.
struct FileIdentity {
    uint64_t inode = 0, size = 0;
    int64_t time = 0;
    bool operator==(const FileIdentity &) const = default;
};
FileIdentity identify(const std::string &path) {
    struct stat info;
    if (stat(path.c_str(), &info) != 0) return {};
    return {(uint64_t)info.st_ino, (uint64_t)info.st_size, (int64_t)info.st_mtime};
}

// A bundle of the last scan: loaded, or with the reason it cannot be used.
struct ScannedBundle {
    FileIdentity file;
    void *library = nullptr;
    const RecompBundle *bundle = nullptr;
    std::string problem;
};
// One scan at a time. Loading a bundle takes long, so the titles' lock is held only to list them.
std::mutex g_scan_mutex;
std::map<std::string, ScannedBundle> g_scanned;

// Per-component paths override the build root. By default they are beside the host directory.
std::string system_directory(const char *variable, const char *name) {
    if (const char *text = getenv(variable)) return text;
    if (const char *build = getenv("CAFE_BUILD_ROOT"); build && *build) return std::string(build) + "/" + name;
    std::string path = platform::executable_path();
    if (path.empty()) fatal("cannot find the host program's directory");
    path.erase(path.find_last_of('/'));
    return path.substr(0, path.find_last_of('/') + 1) + name;
}

// RECOMP_IOSU names the library or its directory.
std::string iosu_library() {
    const std::string name = std::string("iosu") + platform::kLibrarySuffix,
                      path = system_directory("RECOMP_IOSU", ("iosu/" + name).c_str());
    return path.ends_with(platform::kLibrarySuffix) ? path : path + "/" + name;
}

// Why a game's bundle does not fit the files in the NAND, or empty.
std::string installed_problem(const std::string &path, const RecompBundle &bundle) {
    std::set<std::string> hashes;
    for (uint32_t i = 0; i < bundle.module_count; i++)
        if (const char *hash = bundle.modules[i].sha256; hash && *hash) hashes.insert(hash);
    const char *nand = getenv("RECOMP_NAND");
    if (!installed_program_changed(path, hashes, nand ? nand : nand_default_root(), bundle.title_id)) return {};
    return path + " was compiled before the game or its update changed. Rebuild this bundle.";
}

// The host's bundles directory and the cache that rpxrecomp builds into without -o (src/cache.rs), or
// only RECOMP_BUNDLES.
std::vector<std::string> bundle_directories() {
    std::vector<std::string> directories{system_directory("RECOMP_BUNDLES", "bundles")};
    if (const std::string cache = platform::user_directory(platform::UserDirectory::Cache);
        package::default_bundles() && !cache.empty())
        directories.push_back(cache + "/rpxrecomp/programs");
    return directories;
}

// Loads the bundles that are not loaded yet. A title in both directories runs the newer build. A broken or
// unfinished bundle must not prevent other titles from loading. Titles whose file is gone or replaced are
// closed, so only a host that runs no title may scan again.
void scan_titles() {
    std::lock_guard scan(g_scan_mutex);
    std::map<std::string, ScannedBundle> previous = std::move(g_scanned);
    g_scanned.clear();
    std::unordered_map<uint64_t, const RecompBundle *> titles;
    std::vector<const RecompBundle *> standalone;
    for (const std::string &path : bundle_files(bundle_directories(), platform::kLibrarySuffix)) {
        ScannedBundle &now = g_scanned[path];
        now.file = identify(path);
        const auto old = previous.find(path);
        // The library offers programs without a title ID by their address, so they stay.
        if (old != previous.end() && old->second.bundle &&
            (old->second.file == now.file || !old->second.bundle->title_id)) {
            now = old->second;
            previous.erase(old);
        } else {
            if (old != previous.end() && old->second.bundle) {
                std::lock_guard guard(g_titles_mutex);
                g_titles.erase(old->second.bundle->title_id);
                platform::library_close(old->second.library);
                old->second.bundle = nullptr;
            }
            now.bundle = open_program(path, now.problem, &now.library);
            if (!now.bundle) {
                log_line("skipping %s", now.problem.c_str());
                continue;
            }
        }
        now.problem = installed_problem(path, *now.bundle);
        if (!now.problem.empty()) {
            log_line("skipping %s", now.problem.c_str());
            {
                std::lock_guard guard(g_titles_mutex);
                g_titles.erase(now.bundle->title_id);
            }
            platform::library_close(now.library);
            now.bundle = nullptr;
            now.library = nullptr;
            continue;
        }
        if (now.bundle->title_id) titles[now.bundle->title_id] = now.bundle;
        else standalone.push_back(now.bundle);
    }
    std::lock_guard guard(g_titles_mutex);
    g_titles = std::move(titles);
    g_standalone = std::move(standalone);
    for (const auto &[path, gone] : previous)
        if (gone.bundle && gone.bundle->title_id) platform::library_close(gone.library);
}

// Why root cannot be used, or empty. Root is not in the library but starts every title.
std::string root_problem(const std::string &path) {
    std::string problem;
    void *library = nullptr;
    if (open_program(path, problem, &library)) platform::library_close(library);
    return problem;
}

// Every bundle the last scan found, with root and IOSU where they exist, for the interface.
std::vector<display::Bundle> bundle_states() {
    using Kind = display::Bundle::Kind;
    std::lock_guard scan(g_scan_mutex);
    std::vector<display::Bundle> list;
    for (const auto &[path, found] : g_scanned)
        list.push_back({Kind::Title, found.bundle ? found.bundle->title_id : 0, path, found.problem});
    // Checking these loads them, so an unchanged file keeps its answer.
    static std::map<std::string, std::pair<FileIdentity, std::string>> checked;
    const auto add = [&](Kind kind, const std::string &path, auto &&check) {
        const FileIdentity file = identify(path);
        if (file == FileIdentity{}) return;
        const auto known = checked.find(path);
        if (known == checked.end() || !(known->second.first == file)) checked[path] = {file, check(path)};
        list.push_back({kind, 0, path, checked[path].second});
    };
    add(Kind::Root, system_directory("RECOMP_ROOT", "root") + "/app" + platform::kLibrarySuffix, root_problem);
    add(Kind::Iosu, iosu_library(), iosu::problem);
    return list;
}

// Why the first unusable bundle of the last scan cannot be used, or empty.
std::string skipped_bundle() {
    std::lock_guard scan(g_scan_mutex);
    for (const auto &[path, found] : g_scanned)
        if (!found.problem.empty()) return found.problem;
    return {};
}

void find_titles(bool required) {
    {
        std::lock_guard guard(g_titles_mutex);
        if (!g_titles.empty()) return;
    }
    scan_titles();
    std::lock_guard guard(g_titles_mutex);
    if (required && g_titles.empty()) {
        const std::string dir = system_directory("RECOMP_BUNDLES", "bundles");
        if (const std::string reason = skipped_bundle(); !reason.empty())
            fatal("no usable recompiled titles in %s: %s", dir.c_str(), reason.c_str());
        fatal("no recompiled titles in %s", dir.c_str());
    }
}

// Loads the bundles that were built since the last scan, while a title runs: nothing that is loaded
// closes, and a title that has a program keeps it. The newest build of a new title counts, as in a scan.
void add_titles() {
    std::lock_guard scan(g_scan_mutex);
    std::unordered_map<uint64_t, const RecompBundle *> added;
    for (const std::string &path : bundle_files(bundle_directories(), platform::kLibrarySuffix)) {
        ScannedBundle &now = g_scanned[path];
        const FileIdentity file = identify(path);
        if (now.bundle || now.file == file) continue;
        now.file = file;
        now.bundle = open_program(path, now.problem, &now.library);
        if (!now.bundle) {
            log_line("skipping %s", now.problem.c_str());
            continue;
        }
        now.problem = installed_problem(path, *now.bundle);
        if (!now.problem.empty()) {
            log_line("skipping %s", now.problem.c_str());
            platform::library_close(now.library);
            now.bundle = nullptr;
            now.library = nullptr;
            continue;
        }
        if (now.bundle->title_id) added[now.bundle->title_id] = now.bundle;
    }
    std::lock_guard guard(g_titles_mutex);
    for (const auto &[title, bundle] : added) g_titles.try_emplace(title, bundle);
}

bool has_title(uint64_t title_id) {
    std::lock_guard guard(g_titles_mutex);
    return g_titles.contains(title_id);
}

Process *load_title(uint64_t title_id) {
    const RecompBundle *bundle;
    {
        std::lock_guard guard(g_titles_mutex);
        auto found = g_titles.find(title_id);
        if (found == g_titles.end()) return nullptr;
        bundle = found->second;
    }
    return create_program(bundle);
}

// MCP starts system.xml's default_title_id; the title chosen in the library or RECOMP_COLDBOOT_TITLE
// replaces it for a run.
std::atomic<uint64_t> g_coldboot_choice{0};

uint64_t default_title() {
    uint64_t title = 0;
    for (uint8_t byte : ucdb().read("system.default_title_id", 8)) title = title << 8 | byte;
    return title;
}

uint64_t coldboot_title() {
    if (uint64_t title = g_coldboot_choice) return title;
    if (const char *text = getenv("RECOMP_COLDBOOT_TITLE")) return strtoull(text, nullptr, 16);
    return default_title();
}

void start_import_trace() {
    const char *dir = getenv("RECOMP_TRACE_DIR");
    const char *async = getenv("RECOMP_TRACE_ASYNC");
    std::string generated;
    if (!dir && async && !strcmp(async, "1")) {
        generated = default_output_dir() + "/trace-" + std::to_string(time(nullptr)) + "-" +
                    std::to_string(platform::process_id());
        dir = generated.c_str();
    }
    if (dir) {
        std::error_code error;
        if (std::filesystem::create_directories(dir, error)) {
            // Other host threads can still reach dispatch during exit.
            g_import_trace = new ImportTrace(dir);
            atexit([] { g_import_trace->stop(); });
            fprintf(stderr, "Import trace: %s\n", dir);
        } else {
            fprintf(stderr, "Cannot create trace directory %s: %s\n", dir,
                    error ? error.message().c_str() : "already exists");
            if (generated.empty()) exit(1);
            return;
        }
    }
    const char *text = getenv("RECOMP_TRACE");
    if (text || g_import_trace) {
        if (text) g_trace_frame = (uint32_t)strtoul(text, nullptr, 10);
        if (g_trace_frame <= 1) g_trace = true;
    }
}

// The foreground process gets the display. The interface keeps showing the game under an overlay.
void show_process(Process *process) {
    const uint64_t master = kernel::master_title();
    display::set_owner(process, master ? master : process->bundle->title_id);
}

// Gets a program for a game that the running title starts. The guest is held until it is loaded, so for the
// guest no time passes.
kernel::Compiled compile_title(uint64_t title_id) {
    guest_set_held(true);
    const kernel::Compiled outcome = display::compile_title(title_id);
    if (outcome == kernel::Compiled::Yes) add_titles();
    guest_set_held(false);
    return outcome;
}

void uncompiled_title(uint64_t id);

// Starts IOSU unless it runs. A later launch tries again, as the library can build IOSU in between. A
// program that the library runs alone goes without one that this host cannot use.
void start_iosu(bool optional) {
    static bool running = false;
    if (running) return;
    const std::string path = iosu_library();
    if (optional && !(identify(path) == FileIdentity{})) {
        if (const std::string problem = iosu::problem(path); !problem.empty())
            return log_line("iosu: running without it: %s", problem.c_str());
    }
    running = iosu::start(path, ios::start_offline_processes);
}

// Start root with the whole system, or a single bundle.
void start_console(const RecompBundle *bundle, bool from_library = false) {
    static std::once_flag trace_started;
    std::call_once(trace_started, start_import_trace);
    start_iosu(bundle && from_library);
    bool system = bundle == nullptr;
    if (system) {
        static const auto *root_program = load_program(program_path(system_directory("RECOMP_ROOT", "root")));
        bundle = root_program;
        find_titles(true);
        // Named, so that it gets a section of its own on ARM64 too and process_test can drop it with this function.
        static constexpr kernel::TitleLoader callbacks{
            load_title,
            start_program,
            coldboot_title,
            show_process,
            has_title,
            default_title,
            [](uint64_t title_id, uint64_t wanted) { display::missing_title(title_id, false, wanted); },
            display::leave,
            compile_title,
            uncompiled_title};
        kernel::boot_system(callbacks);
    }
    // IOSU and the timer can already be running on subsequent launches.
    sched_enter();
    Process *process = create_program(bundle);
    sched_leave();
    // A program run alone is the foreground process.
    if (!system) display::set_owner(process, bundle->title_id);
    ProcessScope scope(process);
    if (system) {
        uint64_t menu = default_title();
        if (!has_title(menu))
            log_line("HOME cannot return to default title %016llX: no recompiled program", (unsigned long long)menu);
    }
    // root.rpx runs as root; any other program as the foreground application.
    bool root = strcmp(bundle->modules[0].name, "root") == 0;
    if (system && !root) fatal("%s is not root.rpx", bundle->modules[0].name);
    sched_enter();
    const bool created = kernel::create_process(process, root ? kernel::kUpidRoot : kernel::kUpidGame,
                                                root ? kOsTitle : title_id(), false);
    if (created && process->recoverable) start_program(process);
    sched_leave();
    if (!process->recoverable) {
        if (g_summary) atexit(print_import_summaries);
        threads_start_main(bundle->entry);
    }
}

// The directory of a title's meta.xml and iconTex.tga in the NAND, or empty.
std::string title_meta_directory(uint64_t title_id) {
    const char *override_root = getenv("RECOMP_NAND");
    std::string root = override_root ? override_root : nand_default_root();
    for (const char *titles : {"sys", "usr"}) {
        char path[512];
        snprintf(path, sizeof path, "%s/mlc/%s/title/%08x/%08x/meta", root.c_str(), titles, (uint32_t)(title_id >> 32),
                 (uint32_t)title_id);
        struct stat info;
        if (stat(path, &info) == 0 && S_ISDIR(info.st_mode)) return path;
    }
    return {};
}

// Where a title's program, content, update and add-ons are installed. Missing ones are skipped later.
std::vector<std::filesystem::path> title_directories(uint64_t title_id) {
    const char *override_root = getenv("RECOMP_NAND");
    const std::string root = override_root ? override_root : nand_default_root();
    std::vector<std::filesystem::path> directories;
    const auto add = [&](const char *kind, uint32_t high) {
        char path[64];
        snprintf(path, sizeof path, "/mlc/%s/title/%08x/%08x", kind, high, (uint32_t)title_id);
        directories.push_back(root + path);
    };
    add("sys", (uint32_t)(title_id >> 32));
    add("usr", (uint32_t)(title_id >> 32));
    if (title_id >> 32 == 0x00050000) {
        add("usr", 0x0005000e);
        add("usr", 0x0005000c);
    }
    return directories;
}

// The library's entries for the recompiled titles. HOME Menu is not launched as a title.
std::vector<display::Title> installed_titles() {
    std::lock_guard guard(g_titles_mutex);
    std::vector<display::Title> titles;
    for (const auto &[id, bundle] : g_titles) {
        if (!kernel::is_home_menu(id)) titles.push_back({id, title_meta_directory(id), {}});
    }
    return titles;
}

std::string isolate_title(const std::string &program, bool worker = false);

// The scheduler lock is held. Keep all guest memory mapped until every
// guest worker and the renderer have finished using it.
void reset_guest_session() {
    for (Process *process : processes()) {
        process->exiting = true;
        kernel::end_contexts(*process);
    }
    wake_threads_for_exit();
    for (Process *process : processes()) {
        if (!wait_threads_stopped(*process) || !kernel::wait_contexts_stopped(*process))
            fatal("the session changed while stopping its threads");
    }
    kernel::reset_session();
    gx2::reset_renderer();
    display::set_owner(nullptr, 0);
    while (!g_processes.empty()) {
        Process *process = g_processes.back();
        if (g_summary) print_import_summary(*process);
        release_guest_memory(process->mem);
        delete process;
    }
    g_coldboot_choice = 0;
}

// Qt owns the window for the life of Cafe. One worker owns each run from
// launch through reclamation. Its descendants inherit the same restrictions.
struct PlaySession {
    std::thread worker;
    std::mutex mutex;
    std::condition_variable changed;
    bool stopping = false;
    std::atomic<bool> active{false};
    bool parked = true;
    std::string error, report;

    void request_stop(const char *message = "", const char *path = "") {
        std::lock_guard guard(mutex);
        if (error.empty() && *message) {
            error = message;
            report = path;
        }
        stopping = true;
        changed.notify_one();
    }

    void join() {
        if (worker.joinable()) worker.join();
    }

    void launch(const RecompBundle *program, uint64_t id) {
        join();
        active = true;
        stopping = false;
        error.clear();
        report.clear();
        g_coldboot_choice = program ? 0 : id;
        worker = std::thread([this, program] {
            auto problem = isolate_title(bundle_file(program), true);
            if (problem.empty() && !parked && !iosu::park()) problem = "The console is still busy. Try again.";
            if (problem.empty()) problem = open_session_storage(program);
            if (!problem.empty()) {
                g_coldboot_choice = 0;
                active = false;
                display::returned(problem.c_str(), "");
                return;
            }
            iosu::resume();
            if (!program) gx2::prefetch_shaders(display::open_vulkan().device, g_coldboot_choice);
            start_console(program, true);
            {
                std::unique_lock guard(mutex);
                changed.wait(guard, [this] { return stopping; });
            }
            guest_set_paused(false);
            guest_set_held(false);
            sched_enter();
            // On Stop give the foreground title time to save. A fault has
            // already stopped the affected process and must not re-enter it.
            if (Process *title = kernel::request_power_off()) {
                const auto deadline = guest_clock::host_ticks() + 2 * kTicksPerSecond;
                while (!title->exiting) {
                    const auto now = guest_clock::host_ticks();
                    if (now >= deadline || sched_wait_host_ticks(deadline - now, title)) break;
                }
            }
            reset_guest_session();
            sched_leave();
            parked = iosu::park();
            if (parked) {
                storage->release_storage();
            } else log_line("IOSU is still busy, keeping the console storage locked");
            active = false;
            for (const auto &failure : unsaved_files().left()) display::save_failed(failure.title, failure.error, true);
            display::returned(error.c_str(), report.c_str());
        });
    }
};
PlaySession play;

void uncompiled_title(uint64_t id) {
    // Root may still need to let the current game save before leaving.
    char message[96];
    snprintf(message, sizeof message, "kernel: cannot launch %016llX: no recompiled program", (unsigned long long)id);
    std::lock_guard guard(play.mutex);
    if (play.error.empty()) play.error = message;
}

void guest_exited(const char *message, const char *path) {
    // The caller owns the scheduler lock. Close this process immediately,
    // then let the worker wait for every core, including the caller.
    Process &process = current_process();
    process.exiting = true;
    kernel::end_contexts(process);
    wake_threads_for_exit();
    play.request_stop(message, path);
    display::leave();
}

// Standalone programs have no NAND title ID. Their keys are local to the library.
display::Library make_library() {
    display::Library library;
    library.titles = installed_titles();
    std::vector<display::Title> standalone;
    std::unordered_map<uint64_t, const RecompBundle *> direct;
    uint64_t key = UINT64_MAX;
    for (const auto *bundle : g_standalone) {
        while (g_titles.contains(key)) --key;
        standalone.push_back({key, {}, bundle->modules[0].name});
        direct.emplace(key--, bundle);
    }
    library.titles.insert(library.titles.end(), standalone.begin(), standalone.end());
    // Titles built while the library is open join it. Programs built meanwhile are not offered.
    library.rescan = [standalone = std::move(standalone)] {
        // A running title can still be executing code in a replaced library.
        if (play.active) add_titles();
        else scan_titles();
        auto titles = installed_titles();
        titles.insert(titles.end(), standalone.begin(), standalone.end());
        return titles;
    };
#ifdef RECOMP_BUILD_ID
    library.build_id = RECOMP_BUILD_ID;
#endif
    library.iosu_build_id = iosu::build_id();
    library.bundles = bundle_states;
    library.launch = [direct = std::move(direct)](uint64_t title) {
        const auto found = direct.find(title);
        const auto *program = found == direct.end() ? nullptr : found->second;
        if (getenv("CAFE_BENCH_ONLY") && !getenv("CAFE_BENCH_JOB"))
            return display::returned("CAFE_BENCH_ONLY is set. Start titles through scripts/bench.py.", "");
        play.launch(program, title);
    };
    library.stop = [] { play.request_stop(); };
    library.join = [] { play.join(); };
    return library;
}

// Restrict the library's launch worker and its descendants, or the entire
// headless process. An explicitly unrestricted launch must run offline.
std::string isolate_title(const std::string &program, bool worker) {
    const char *choice = getenv("RECOMP_ISOLATION");
    if (choice && !strcmp(choice, "0")) {
        if (!worker) setenv("RECOMP_NETWORK", "0", 1);
        log_line("Title isolation is turned off. Titles have no network.");
        return {};
    }
    TitleFolders folders;
    folders.executable = display::startup_executable_path();
    folders.iosu = iosu_library();
    folders.nand = nand_root();
    folders.program = program;
    if (program.empty()) folders.bundle_directories = bundle_directories();
    // Cafe's cache, where a game goes that is compiled while the title runs. Access needs a folder that exists.
    std::error_code ignored;
    if (folders.bundle_directories.size() > 1)
        std::filesystem::create_directories(folders.bundle_directories.back(), ignored);
    folders.bundles = bundle_files(folders.bundle_directories, platform::kLibrarySuffix);
    if (program.empty()) folders.bundles.push_back(program_path(system_directory("RECOMP_ROOT", "root")));
    folders.mods = mods::default_mods_dir(folders.nand);
    folders.shader_cache = gx2::vk::latte_cache_directory().string();
    if (!worker) configure_driver_cache(folders.shader_cache);
    const auto rules = title_rules(folders);
    const std::string error = worker ? isolation::lock_thread(rules) : isolation::lock(rules);
    if (worker && !error.empty())
        return "Cannot restrict guest threads: " + error + ". Turn on Run games without isolation to play offline.";
    if (!error.empty())
        fatal(
            "cannot isolate titles from this computer: %s. Turn on \"Run games without isolation\" in Cafe's advanced settings, or set "
            "RECOMP_ISOLATION=0, to run them anyway, without the network.",
            error.c_str());
    return {};
}

// Replays a capture in a process that has the title's memory and ID, but none of its code.
int replay_capture(const char *path, const latte::ReplayOptions &options) {
    // Creates the device with GPU timing. The per-frame log line reads the variable before main.
    setenv("RECOMP_LATTE_FRAME_STATS", "1", 0);
    // Skipped draws would make a pass depend on how fast shaders compile.
    setenv("RECOMP_LATTE_SYNC_SHADERS", "1", 0);
    latte::CaptureFile file;
    try {
        file = latte::read_capture(path);
    } catch (const std::exception &error) {
        fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    static RecompBundle bundle{};
    bundle.title_id = file.title_id;
    bundle.mem_base = PPC_DEFAULT_MEM_BASE;
#ifdef _WIN32
    bundle.mem_base += 0x10000000000; // As GUEST_BASE in recomp.mk. Programs load at the lower addresses.
#endif
    Process *process = new Process;
    process->bundle = &bundle;
    process->mem = reserve_guest_memory(bundle.mem_base);
    display::set_owner(process, bundle.title_id);
    std::atomic<bool> stop{false};
    std::thread player([&] {
        ProcessScope scope(process);
        int status = 0;
        try {
            latte::replay_and_print(file, options, stop);
        } catch (const std::exception &error) {
            log_line("%s", error.what());
            status = 1;
        }
        display::quit(status);
    });
    const int status = display::run();
    stop = true;
    player.join();
    return !gx2::finish_renderer() && !status ? 1 : status;
}

// --latte-replay <capture> [--passes <count>] [--settle <frames>,...] [--hash]
bool parse_replay(int argc, char **argv, latte::ReplayOptions &options) {
    if (argc < 3) return false;
    for (int i = 3; i < argc; ++i) {
        if (!strcmp(argv[i], "--hash")) options.hash = true;
        else if (!strcmp(argv[i], "--passes") && i + 1 < argc) {
            char *end;
            const unsigned long passes = strtoul(argv[++i], &end, 10);
            if (*end || !passes || passes > 1000000) return false;
            options.passes = uint32_t(passes);
        } else if (!strcmp(argv[i], "--settle") && i + 1 < argc) {
            for (const char *at = argv[++i];;) {
                char *end;
                const unsigned long frames = strtoul(at, &end, 10);
                if (end == at || !frames || frames > 1000000 || (*end && *end != ',')) return false;
                options.settle.push_back(uint32_t(frames));
                if (!*end) break;
                at = end + 1;
            }
        } else return false;
    }
    return true;
}

} // namespace

int runtime_main(int argc, char **argv, const CafeFrontend &frontend) {
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        printf("Cafe %s\n", cafe_version);
        return 0;
    }
    bool help = argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"));
    const bool boot = argc == 2 && !strcmp(argv[1], "--boot");
    const bool replay = argc > 1 && !strcmp(argv[1], "--latte-replay");
    latte::ReplayOptions replay_options;
    const bool prepare = (argc == 3 || argc == 4) && !strcmp(argv[1], "--prepare-shaders");
    const unsigned long workers =
        argc == 4 ? strtoul(argv[3], nullptr, 10) : std::max(1u, std::thread::hardware_concurrency() / 2);
    if (help || (replay ? !parse_replay(argc, argv, replay_options) : argc > 2 && !prepare) ||
        (prepare && (workers < 1 || workers > 64))) {
        fprintf(help ? stdout : stderr,
                "usage: %s [--version | --boot | bundle directory or program .so]\n"
                "       %s --prepare-shaders <bundle directory or program .so> [workers]\n"
                "       %s --latte-replay <capture> [--passes <count>] [--settle <frames>,...] [--hash]\n"
                "Open the library, boot the system with --boot, or run a bundle directly.\n"
                "SDL_VIDEO_DRIVER=offscreen runs without a window and skips the library.\n",
                argv[0], argv[0], argv[0]);
        return help ? 0 : 2;
    }
    clock_gettime(CLOCK_MONOTONIC, &guest_clock::state().boot_mono);

    package::export_environment(platform::executable_path(), platform::user_directory(platform::UserDirectory::Cache));
    if (prepare) {
        const std::string program = program_path(argv[2]);
        isolate_title(program);
        const uint64_t title = load_program(program)->title_id;
        return gx2::prepare_shaders(title, title_directories(title), unsigned(workers));
    }
    crash_init();
    if (replay) return replay_capture(argv[2], replay_options);
    // Apply saved engine settings before starting the guest.
    const bool window = display::set_frontend(frontend, cafe_version);
    // With the application window and nothing chosen on the command line, the library comes first.
    const bool library_first = argc == 1 && window && !getenv("RECOMP_COLDBOOT_TITLE");
    // For coding agents, whose own runners would disturb the test bench (docs/bench.md).
    if (getenv("CAFE_BENCH_ONLY") && !getenv("CAFE_BENCH_JOB") && !library_first) {
        fputs("cafe: CAFE_BENCH_ONLY is set, so titles start only through scripts/bench.py. "
              "Use its submit command, or debug --reason for a live process.\n",
              stderr);
        return 2;
    }
    // Found before the lock, which does not let a title list the folder.
    const std::string bundle = argc == 1 || boot ? "" : program_path(argv[1]);
    if (!window) isolate_title(bundle);
    else if (const auto *choice = getenv("RECOMP_ISOLATION"); choice && !strcmp(choice, "0"))
        setenv("RECOMP_NETWORK", "0", 1);
    else configure_driver_cache(gx2::vk::latte_cache_directory().string());
    if (library_first) {
        find_titles(false);
        kernel::crash_process = guest_exited;
        auto library = make_library();
        library.isolation_problem = isolation::problem();
        display::set_library(std::move(library));
        threads_run_display();
    }
    const auto program = [bundle] { return bundle.empty() ? nullptr : load_program(bundle); };
    if (window) {
        display::Library library;
        library.isolation_problem = isolation::problem();
        library.boot = [program, bundle] {
            std::thread([program, bundle] {
                if (const auto error = isolate_title(bundle, true); !error.empty()) fatal("%s", error.c_str());
                start_console(program());
            }).detach();
        };
        display::set_library(std::move(library));
        threads_run_display();
    }
    start_console(program());
    threads_run_display();
}
