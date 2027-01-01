// Host stand-in for the PowerPC kernel's process and foreground management (kernel.h).
#include "kernel.h"
#include "avm.h"
#include "fs.h"
#include "ios.h"
#include "iosu.h"
#include "latte_render.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace kernel {
namespace {

constexpr int32_t kSwitchAccepted = 0, kSwitchNotFound = 2, kError = -1;
// The resident titles root starts at boot: the HOME Menu (hbm.rpx) and the error display
// (error.rpx). The HOME Menu runs when its bundle is there; otherwise, and for the error display,
// a stand-in takes the foreground and hands it straight back.
// These IDs and those below are America's. regional() makes them those of the console's region.
constexpr uint64_t kHomeMenuTitle = 0x000500301001010Aull;
constexpr uint64_t kErrorDisplayTitle = 0x000500301001110Aull;
// The applets the HOME Menu switches to, which the kernel starts the first time they are asked for
// (a stand-in returns the foreground for one without a program):
// title 00050030-1001N10A by the UPID sysapp gives it (SYSGetUPIDFromTitleID, table of UPIDs by N at
// sysapp.rpl 0x1000052B). Among them are the Internet Browser (8), Miiverse (9), Nintendo eShop
// (10), Friend List (11) and Download Management (12). name is what _SYSSwitchTo calls it in its
// request to the HOME Menu (requested_app).
constexpr struct {
    uint32_t upid;
    uint64_t title;
    std::string_view name;
} kApplets[] = {{3, 0x000500301001310Aull, "Vino"},         {4, 0x000500301001710Aull, "EManual"},
                {7, 0x000500301001910Aull, "MiniMiiverse"}, {8, 0x000500301001210Aull, "Browser"},
                {9, 0x000500301001610Aull, "Miiverse"},     {10, 0x000500301001410Aull, "EShop"},
                {11, 0x000500301001510Aull, "FriendList"},  {12, 0x000500301001810Aull, "DownloadMgr"}};
constexpr uint64_t kNotificationsTitle = 0x000500101004D100ull;
// __KernelGetInfo(2): the boot information root reads (0x40C bytes, root 0x02002F14) and coreinit
// keeps as __OSPlatformInfo (0x100607B0). Bit 0x20000000 of the word at +8 marks a cold boot (root
// 0x0200206C); +0xC is the console type (OSGetConsoleType, 0x02003088).
constexpr uint32_t kInfoBoot = 2, kBootInfoSize = 0x40C, kBootFlags = 8, kColdBoot = 0x20000000;
constexpr uint32_t kBootConsoleType = 0xC;
constexpr uint32_t kInfoShutdown = 0x11;
// Root's message that the prepared title can replace the master (root 0x020002A8).
constexpr uint32_t kRecycle = 0xAAFECAAA;
// OSLaunchTitlel(-1, -3): the configured default title, also used by HOME's Close Software.
constexpr uint64_t kDefaultTitleRequest = 0xFFFFFFFFFFFFFFFDull;
// How long a stand-in keeps the foreground of a game or the Menu. On its release, coreinit's memory
// driver starts a thread (0x0202CC40) that starts a periodic alarm, and its acquire cancels the alarm
// only once that thread has run (0x0202CB7C). Acquired sooner, the alarm stays queued, the next release
// creates it again in the queue, and the alarm interrupt then loops forever. No program is that fast.
constexpr uint64_t kStandInTicks = kTicksPerSecond / 10;

const bool g_log = getenv("RECOMP_KERNEL_LOG") != nullptr;
const bool g_cold_boot = [] {
    const char *text = getenv("RECOMP_COLD_BOOT");
    return text && strcmp(text, "0") != 0;
}();

struct KProcess {
    Process *process;
    uint32_t upid;
    uint64_t title_id;
    std::deque<uint32_t> mailbox;
    // Guest address of the word whose low 16 bits count the waiting messages (system call 0x2700).
    uint32_t notify = 0;
    // The title that acquired the foreground for this process's last switch request.
    uint64_t switch_result = 0;
    // Guest copies of the host drivers' names, by driver.
    std::vector<uint32_t> driver_names;
    // Built with the recompiled coreinit, which reports an acquire back (system call 0x6A00).
    bool kernel_aware = false;
    // The main thread runs; a delayed-start title's starts with its first acquire.
    bool started = false;
    // EXIT was posted to evict this background applet from the shared overlay slot.
    bool exit_posted = false;
    // What the process that last switched to this one passed (system call 0x2F00).
    uint32_t caller_upid = 0;
    std::vector<uint8_t> call_args;
    std::string launch_args;
    uint32_t argc = 0, argv = 0;
    uint32_t codegen_addr = 0;
    iosu::TitleMemory memory;
    uint32_t codegen_mode = 0;
    bool overlay_enabled = false;
    uint32_t system_waiters = 0;
};

// A switch request between its acceptance and the target's acquire. A null `to` is the stand-in
// for a resident title, which returns the foreground to `from`.
struct Switch {
    KProcess *from = nullptr, *to = nullptr;
    int32_t target = 0;
    uint64_t title = 0;
    uint32_t released_cores = 0;
    KProcess *acquirer() const { return to ? to : from; }
};

struct Launch {
    uint64_t title = 0;
    std::string args;
};

struct State {
    std::vector<std::unique_ptr<KProcess>> processes;
    KProcess *foreground = nullptr;
    bool power_off = false;
    bool switching = false;
    Switch pending;
    std::vector<uint8_t> error_args;
    // The whole system: root starts the titles through loader.
    bool system = false;
    TitleLoader loader{};
    // The title the next master runs, between a launch and root's recycle.
    Launch prepared;
    uint32_t recycle_cores = 0, recycles = 0;
    // A launch waits for its title's program (TitleLoader::compile).
    bool compiling = false;
    // A launch found no program. The run ends when root asks for the next title.
    bool ending = false;
    // Root asked for the prepared title and waits for RECYCLE until the master is gone.
    bool root_awaits_recycle = false;
    std::vector<uint8_t> bucket;
    // Settings by their __KernelGetInfo type (kSettings).
    std::map<uint32_t, std::vector<uint8_t>> settings;
    uint32_t timestamp_level = 0;
    // Driver save areas by driver name (sc_copy_save_area).
    std::map<std::string, std::array<uint8_t, 0x1000>> save_areas;
};
State g_state;

std::vector<HostDriver> &host_drivers() {
    static std::vector<HostDriver> drivers;
    return drivers;
}

KProcess &find(Process &process) {
    for (auto &p : g_state.processes)
        if (p->process == &process) return *p;
    fatal("the kernel has no process for this program");
}

template<typename Match>
KProcess *find_upid(Match match) {
    for (auto &p : g_state.processes)
        if (match(p->upid)) return p.get();
    return nullptr;
}

// The low half counts the messages. The idle loop pumps them on a core whose bit (0x10000 << core)
// is set (0x0201DB24); which cores the kernel marks is not known, so all three are.
void write_notify(KProcess &p) {
    if (!p.notify) return;
    uint32_t count = std::min<size_t>(p.mailbox.size(), 0xFFFF);
    be32 *word = (be32 *)(p.process->mem + p.notify);
    *word = count ? count | 0x70000 : 0;
}

// A process built with the recompiled coreinit pulls the message from its mailbox; one on the host
// coreinit gets it in its system message queue at once.
void post(KProcess &p, uint32_t code) {
    if (g_log) log("post %08X to process %u", code, p.upid);
    if (!p.kernel_aware) {
        ProcessScope scope(p.process);
        deliver_message(code);
        return;
    }
    p.mailbox.push_back(code);
    write_notify(p);
    sched_notify(&p);
    if (p.system_waiters) sched_notify();
    wake_cores(*p.process);
}

KProcess *find_by_upid(uint32_t wanted) {
    return find_upid([&](uint32_t upid) { return upid == wanted; });
}
KProcess *find_master() {
    return find_upid([](uint32_t upid) { return upid == kUpidMenu || upid == kUpidGame; });
}
KProcess *find_root() { return find_by_upid(kUpidRoot); }
KProcess *find_home_menu() { return find_by_upid(kUpidHomeMenu); }
bool is_applet(uint32_t upid) {
    return std::any_of(std::begin(kApplets), std::end(kApplets),
                       [upid](const auto &applet) { return applet.upid == upid; });
}
KProcess *find_applet() { return find_upid(is_applet); }

// The Wii U Menu runs as UPID 2; games and the other system titles, such as System Settings, as 15
// (sysapp's SYSGetUPIDFromTitleID, 0x02002748).
uint32_t upid_for(uint64_t title) {
    return (title >> 32) == 0x00050010 && (title >> 12 & 0xFFFF) == 0x40 ? kUpidMenu : kUpidGame;
}

// A system title of the console's region, which is that of the Wii U Menu it starts, from America's.
uint64_t regional(uint64_t title) {
    const uint64_t menu = g_state.loader.default_title ? g_state.loader.default_title() : 0;
    return upid_for(menu) == kUpidMenu ? (title & ~kRegionDigit) | (menu & kRegionDigit) : title;
}

// A resident title's process, waiting for the foreground; null when the title has no program.
KProcess *create_resident(uint64_t title, uint32_t upid) {
    Process *process = g_state.loader.load(title);
    if (!process) return nullptr;
    if (!create_process(process, upid, title, true)) return nullptr;
    return g_state.processes.back().get();
}

// The prepared title (or the coldboot one) becomes the master, waiting for the foreground.
KProcess *create_master() {
    uint64_t title = g_state.prepared.title ? g_state.prepared.title : g_state.loader.coldboot_title();
    KProcess *master = create_resident(title, upid_for(title));
    if (master) {
        master->launch_args = std::move(g_state.prepared.args);
        g_state.prepared = {};
    } else log("cannot load master title %016llX", (unsigned long long)title);
    return master;
}

// The process an OSSendAppSwitchRequest target names, or for a resident title without a program
// its stand-in (a null process with the title). In the whole system the kernel creates the master,
// the HOME Menu and the applets the first time they are asked for. False when the target does not
// exist.
struct Target {
    KProcess *process = nullptr;
    uint64_t title = 0;
    bool refused = false;
};
Target resolve(int32_t target) {
    Target found;
    KProcess *&to = found.process;
    switch (target) {
    case kTargetMaster:
        to = find_master();
        if (!to && g_state.system) to = create_master();
        break;
    case kTargetRoot: to = find_root(); break;
    case kTargetMenu: to = find_by_upid(kUpidMenu); break;
    case kUpidGame: to = find_by_upid(kUpidGame); break;
    case kTargetHomeMenu:
        to = find_home_menu();
        if (!to && g_state.system) to = create_resident(home_menu_title(), kUpidHomeMenu);
        if (!to) found.title = home_menu_title();
        break;
    case kTargetErrorDisplay: found.title = regional(kErrorDisplayTitle); break;
    default:
        for (const auto &applet : kApplets) {
            if ((int32_t)applet.upid != target) continue;
            to = find_by_upid(applet.upid);
            if (to || !g_state.system) break;
            // coreinit would ask for a missing process again until its launch timeout.
            const uint64_t title = regional(applet.title);
            if (g_state.loader.has_title && !g_state.loader.has_title(title)) {
                found.title = title;
                break;
            }
            // Overlay applets share one guest address space (Slot::Overlay). Evict a resident
            // background applet with EXIT and let OSSendAppSwitchRequest retry until it is gone.
            if (KProcess *other = find_applet()) {
                if (other == g_state.foreground) {
                    found.refused = true;
                } else if (!other->exit_posted) {
                    other->exit_posted = true;
                    if (g_log) log("evicting applet %u for %u", other->upid, applet.upid);
                    post(*other, kExit);
                }
                break;
            }
            to = create_resident(title, applet.upid);
            break;
        }
        break;
    }
    if (to) found.title = to->title_id;
    return found;
}

void finish_switch(KProcess &acquirer) {
    Switch &request = g_state.pending;
    if (g_state.switching && request.released_cores == kAllCores && request.acquirer() == &acquirer) {
        request.from->switch_result = request.title;
        request = {};
        g_state.switching = false;
    }
}

// Both coreinits keep copy data in region 7. On the console the bucket is one memory,
// mapped into whichever process holds the foreground.
void take_copy_data(KProcess &p) {
    ProcessScope scope(p.process);
    latte::release_bucket();
    g_state.bucket.assign(MEM(kBucketBase), MEM(kBucketBase) + kBucketSize);
}

void give_copy_data(KProcess &p) {
    ProcessScope scope(p.process);
    if (!g_state.bucket.empty()) {
        memcpy(MEM(kBucketBase), g_state.bucket.data(), kBucketSize);
        latte::acquire_bucket();
    }
}

void give_foreground(KProcess &p) {
    g_state.foreground = &p;
    give_copy_data(p);
    if (g_state.system) g_state.loader.show(p.process);
    // In the whole system the kernel starts the titles it creates when they first get the
    // foreground, and that start stands for their first acquire (sc_is_delayed_start).
    bool starting = !p.started && g_state.system;
    if (starting) {
        p.started = true;
        g_state.loader.start(p.process);
    } else {
        post(p, kAcquire);
    }
    // A program on the host coreinit, or one just started, has no acquire handler to report the
    // switch done.
    if (!p.kernel_aware || starting) finish_switch(p);
}

// Root waits for RECYCLE once it has asked for the prepared title and the master is gone.
void recycle_if_ready() {
    KProcess *root = find_root();
    if (!root || !g_state.root_awaits_recycle || find_master()) return;
    g_state.root_awaits_recycle = false;
    post(*root, kRecycle);
}

bool has_program(uint64_t title) { return title && (!g_state.loader.has_title || g_state.loader.has_title(title)); }

// Waits for a launched title's program. The other threads run meanwhile unless compile holds the guest.
Compiled compile(uint64_t title) {
    if (!title || !g_state.loader.compile) return Compiled::NotOffered;
    g_state.compiling = true;
    sched_leave();
    const Compiled outcome = g_state.loader.compile(title);
    sched_enter();
    g_state.compiling = false;
    return g_state.power_off ? Compiled::Stopped : outcome;
}

// A launch: the title waits for root's recycle, and the master is told to exit. Root's own request
// (the default-title sentinel after the master exits) keeps a title another process prepared.
int32_t prepare(KProcess &caller, uint64_t title, std::string args) {
    if (!g_state.system || g_state.power_off || g_state.compiling) return kError;
    const TitleLoader &loader = g_state.loader;
    if (g_state.ending) {
        if (caller.upid != kUpidRoot) return 0;
        if (loader.leave) loader.leave();
        return kError;
    }
    const bool use_default = title == kDefaultTitleRequest || !title;
    const bool keep = use_default && g_state.prepared.title;
    if (use_default) {
        title = g_state.prepared.title;
        if (!title && loader.default_title) title = loader.default_title();
        else if (!title && loader.coldboot_title) title = loader.coldboot_title();
    }
    if (!has_program(title)) {
        const Compiled outcome = compile(title);
        if (outcome == Compiled::Stopped) return kError;
        const uint64_t menu = loader.default_title ? loader.default_title() : 0;
        // The Menu cannot recover from a refused launch. Restart it for a missing system app too.
        const bool system_app = caller.upid == kUpidMenu && caller.title_id == menu && (title >> 32) == 0x00050010;
        if (has_program(title)) {
            // The launch goes on.
        } else if ((outcome != Compiled::NotOffered || system_app) && menu != title && has_program(menu)) {
            log("%016llX was not compiled: starting %016llX", (unsigned long long)title, (unsigned long long)menu);
            // The window already reported a failed or canceled compile.
            if (outcome != Compiled::No && loader.missing) loader.missing(title, 0);
            title = menu;
            args.clear();
        } else {
            if (outcome == Compiled::NotOffered) {
                log("cannot launch %016llX: no recompiled program", (unsigned long long)title);
                if (loader.uncompiled) loader.uncompiled(title);
            } else
                log("%016llX was not compiled, and neither is a Wii U Menu to go back to", (unsigned long long)title);
            // Neither the Menu nor the HOME Menu goes on after an error. The master exits as for any
            // launch, so that it can save.
            KProcess *master = find_master();
            if (caller.upid == kUpidRoot || !master) {
                if (loader.leave) loader.leave();
                return kError;
            }
            g_state.ending = true;
            post(*master, kExit);
            return 0;
        }
    }
    if (!keep) g_state.prepared = {title, std::move(args)};
    if (g_log) log("process %u prepared %016llX", caller.upid, (unsigned long long)title);
    if (caller.upid == kUpidRoot) {
        g_state.root_awaits_recycle = true;
        recycle_if_ready();
    } else if (KProcess *master = find_master()) {
        post(*master, kExit);
    }
    return 0;
}

// Gives a stand-in's foreground back to the calling process.
void return_foreground(Process *process) {
    static const char key = 0;
    sched_enter();
    // In host time, since no frame moves a frame clock meanwhile. Any wakeup can end one wait early, and
    // time in which the guest was paused does not count.
    for (uint64_t left = kStandInTicks; left && !process->exiting;) {
        const uint64_t pause = guest_pause_generation(), from = guest_clock::host_ticks();
        const bool paused = guest_is_paused();
        sched_wait_host_ticks(left, &key);
        if (!paused && guest_pause_generation() == pause) left -= std::min(left, guest_clock::host_ticks() - from);
    }
    Switch &request = g_state.pending;
    if (!process->exiting && g_state.switching && request.released_cores == kAllCores &&
        request.acquirer() == g_state.foreground && g_state.foreground->process == process)
        give_foreground(*g_state.foreground);
    sched_leave();
}

// The cores of the foreground process have all released it.
void complete_release() {
    Switch &request = g_state.pending;
    if (g_state.power_off) {
        // The title still has its deferred EXIT to process. Root must not start another title.
        g_state.foreground = nullptr;
        g_state.switching = false;
        request = {};
        return;
    }
    take_copy_data(*g_state.foreground);
    if (!request.to && g_log)
        log("stand-in for %016llX (target %d, %zu bytes of error display arguments) returns the foreground",
            (unsigned long long)request.title, request.target, g_state.error_args.size());
    const uint32_t upid = g_state.foreground->upid;
    if (request.acquirer() == g_state.foreground && (upid == kUpidGame || upid == kUpidMenu)) {
        start_host_worker("Stand-in", return_foreground, [](Process *) {});
        return;
    }
    give_foreground(*request.acquirer());
}

// System calls. Each reads its arguments from r3 on and returns in r3 (and r4).
using Handler = void (*)(PPCContext *c, KProcess &p);

// 0x0000 (text, size): a piece of a log line, at most 0x10E bytes, for the kernel's log. coreinit
// (0x02010D70) sends it again while the call returns 0; here it goes to the host's output at once.
void sc_log_write(PPCContext *c, KProcess &) {
    ppc_log_write((const char *)MEM(ARG(0)), ARG(1));
    RETURN(1);
}

// Kernel settings that coreinit sets with __KernelSetInfo and reads back with __KernelGetInfo,
// from its paired exports (__OSSetCosReportMasks and __OSGetCosReportMasks and so on). The kernel
// acts on them when a process crashes or logs; the host only keeps them.
struct Setting {
    uint32_t set_type, get_type, size;
};
constexpr Setting kSettings[] = {
    {0x9, 0xD, 0x14}, // COS report masks
    {0x8, 0xC, 0x14}, // app crash control
    {0xB, 0xE, 4},    // crash recovery
    {0xD, 0xF, 4},    // crash detail level
};

const Setting *setting(uint32_t type, bool set) {
    for (const Setting &s : kSettings)
        if ((set ? s.set_type : s.get_type) == type) return &s;
    return nullptr;
}

// The timestamp level word: __OSSetTimestampLevel (0x020149C0) sets it with type 0x10 and a value
// and bit pair, __OSGetTimestampLevel (0x0201498C) reads it with type 0x14. The kernel
// (0xFFEE1708) sets or clears the bit by the value, or with bit 2 replaces the whole word.
constexpr uint32_t kSetTimestampLevel = 0x10, kGetTimestampLevel = 0x14;

void set_timestamp_level(uint32_t value, uint32_t bit) {
    uint32_t &level = g_state.timestamp_level;
    if (bit == 2) level = value;
    else level = (level & ~(1u << bit)) | (uint32_t)(value != 0) << bit;
}

// 0x1B00 (type, buffer, size), __KernelSetInfo. Besides the settings above, type 0xC is synchronous
// printing and 6 the crash dump type (0x0202B058, 0x0202B0C0, logged as
// OSSetting_SynchronousPrinting and OSSetting_CrashDumpType), which change nothing on the host.
void sc_set_info(PPCContext *c, KProcess &) {
    uint32_t type = ARG(0), buffer = ARG(1), size = ARG(2);
    if (const Setting *s = setting(type, true)) {
        const uint8_t *data = (const uint8_t *)MEM(buffer);
        g_state.settings[s->get_type].assign(data, data + std::min(size, s->size));
    } else if (type == kSetTimestampLevel && size == 8) {
        set_timestamp_level(ld32(buffer), ld32(buffer + 4));
    } else if (type != 0xC && type != 6) {
        fatal("__KernelSetInfo(%u) is not implemented", type);
    }
    RETURN(0);
}

// 0x0500 (mode, address, size), __OSValidateAddressSpaceRange: nonzero when the range is mapped.
// OSDynLoad's allocator setters (0x0200B4F4) check function pointers with mode 1 and size 4 and
// drop those it rejects; mode 1 is taken to mean code, here the program's loaded sections.
void sc_validate_range(PPCContext *c, KProcess &) {
    uint32_t mode = ARG(0), addr = ARG(1), size = ARG(2);
    if (mode != 1) fatal("__OSValidateAddressSpaceRange mode %u is not implemented", mode);
    const RecompBundle &bundle = current_bundle();
    for (uint32_t i = 0; i < bundle.section_count; i++) {
        const RecompSection &section = bundle.sections[i];
        if (addr >= section.addr && addr - section.addr <= section.size && size <= section.size - (addr - section.addr))
            RETURN(1);
    }
    RETURN(0);
}

// 0x5900 (key): a shared area's address and size, (0, 0) for an unknown key. OSGetSharedData
// (0x02029E84) asks for the system fonts with keys 0xFFCAFE01 to 0xFFCAFE04.
void sc_get_shared_area(PPCContext *c, KProcess &) {
    constexpr uint32_t kFontKey = 0xFFCAFE01;
    auto [addr, size] = shared_font(ARG(0) - kFontKey);
    c->r[3] = addr;
    c->r[4] = size;
}

// 0x4E00, OSGetCodegenVirtAddrRange: guest storage for the title's code generator.
void sc_get_codegen_range(PPCContext *c, KProcess &p) {
    c->r[3] = p.codegen_addr;
    c->r[4] = p.codegen_addr ? p.memory.codegen_size : 0;
}

void sc_set_codegen_mode(PPCContext *c, KProcess &p) {
    if (!p.codegen_addr || ARG(0) > 1) RETURN(kError);
    p.codegen_mode = ARG(0);
    RETURN(0);
}

void sc_get_codegen_core(PPCContext *c, KProcess &p) { RETURN(p.codegen_addr ? p.memory.codegen_core : 0); }
void sc_get_codegen_mode(PPCContext *c, KProcess &p) { RETURN(p.codegen_mode); }

void sc_codegen_copy(PPCContext *c, KProcess &p) {
    uint32_t dst = ARG(0), src = ARG(1), size = ARG(2);
    uint32_t offset = dst - p.codegen_addr;
    if (!p.codegen_addr || offset > p.memory.codegen_size || size > p.memory.codegen_size - offset) RETURN(kError);
    if (size) {
        uint8_t *source = mapped_memory(src, size);
        if (!source) RETURN(kError);
        memmove(MEM(dst), source, size);
    }
    RETURN(0);
}

// 0x2200, ENVGetEnvironmentVariable (0x03A65B84): key, length including NUL, output, size.
// No variables are defined, so report a missing key and leave the output untouched.
void sc_get_environment_variable(PPCContext *c, KProcess &) { RETURN(1); }

// 0x7F00, OSGetSystemMode (0x0202B254): 0 as the host's export returns.
void sc_get_system_mode(PPCContext *c, KProcess &) { RETURN(0); }

// 0x3000: the clock in timer ticks since 2000-01-01. coreinit's OS init (0x020030FC) subtracts the
// time base from it to get OSGetTime's base (0x02026D58).
void sc_get_time(PPCContext *c, KProcess &) { return_u64(c, os_time()); }

// 0x6400: __OSSetAbsoluteSystemTimeUserMode (0x02026E3C) moves the kernel's clock to (r3:r4) after
// MCP has set the real-time clock, then moves its own OSGetTime base if the result is not 0.
void sc_set_time(PPCContext *c, KProcess &) {
    set_os_time(arg_u64(c, 3));
    RETURN(1);
}

// Address translation: 0x0200 effective to physical, which coreinit applies to the foreground bucket
// on an acquire (0x0201DCE0), and 0x0300 and 0x0400 physical to effective, cached and uncached,
// which __OSDeviceInit applies to the register blocks. All three return the input address.
void sc_translate_address(PPCContext *c, KProcess &) { avm::translate_display_address(ARG(0)); }

void sc_get_info(PPCContext *c, KProcess &p) {
    uint32_t id = ARG(0), buffer = ARG(1), size = ARG(2);
    if (!buffer || !mapped_memory(buffer, size)) RETURN(0);
    // This runtime never sets boot flag 0x08000000, so process checks are disabled.
    if (id == 7 || id == 8 || id == 9) {
        memset(MEM(buffer), 0, size);
        RETURN(1);
    }
    if (id == 3 && !p.launch_args.empty()) {
        if (!size) RETURN(0);
        memset(MEM(buffer), 0, size);
        memcpy(MEM(buffer), p.launch_args.data(), std::min<size_t>(size - 1, p.launch_args.size()));
        RETURN(1);
    }
    if (setting(id, false)) {
        const std::vector<uint8_t> &value = g_state.settings[id];
        memset(MEM(buffer), 0, size);
        memcpy(MEM(buffer), value.data(), std::min<size_t>(size, value.size()));
        RETURN(1);
    }
    if (id == kGetTimestampLevel && size == 4) {
        st32(buffer, g_state.timestamp_level);
        RETURN(1);
    }
    // coreinit reads these on 0xFACEBACD (0x0201CD3C). The kernel reports reason 1 and no
    // automatic power-down flag for a normal power-off (0xFFF157D0).
    if (id == kInfoShutdown) {
        memset(MEM(buffer), 0, std::min(size, 8u));
        if (g_state.power_off && size >= 4) st32(buffer, 1);
        RETURN(1);
    }
    if (id != kInfoBoot && runs_coreinit() && kernel_info(id, buffer, size)) RETURN(1);
    if (id != kInfoBoot) fatal("__KernelGetInfo(%u) is not implemented", id);
    size = std::min(size, kBootInfoSize);
    memset(MEM(buffer), 0, size);
    if (g_cold_boot && size >= kBootFlags + 4) st32(buffer + kBootFlags, kColdBoot);
    if (size >= kBootConsoleType + 4) st32(buffer + kBootConsoleType, kConsoleType);
    RETURN(1);
}

// The word coreinit's message pump reads (0x0201D150). coreinit panics when it is 0 (0x0201CA24).
void sc_get_notify_target(PPCContext *c, KProcess &p) {
    if (!p.notify) {
        p.notify = system_arena().alloc(4, 4);
        if (!p.notify) fatal("no memory for the kernel notification word");
        write_notify(p);
    }
    RETURN(p.notify);
}

int32_t release_core(KProcess &p, uint32_t core) {
    Switch &request = g_state.pending;
    if (g_state.foreground != &p || !g_state.switching || request.released_cores == kAllCores) {
        if (g_log) log("process %u released the foreground without owning it or a switch pending", p.upid);
        return kError;
    }
    request.released_cores |= 1u << core;
    if (request.released_cores == kAllCores) complete_release();
    return 0;
}

// OSReleaseForeground makes it on each of the three cores (0x0201D754).
void sc_release_foreground(PPCContext *c, KProcess &p) { RETURN(release_core(p, c->core)); }

void sc_get_foreground_bucket(PPCContext *c, KProcess &p) {
    auto [base, size] = foreground_bucket(*p.process);
    c->r[3] = base;
    c->r[4] = size;
}

// Takes the last argument off sysapp's copy data: its bytes, then "<name size=N>". False when there is none.
bool take_argument(std::string_view &data, std::string_view &name, std::string_view &value) {
    constexpr std::string_view kSize = " size=";
    const size_t open = data.rfind('<');
    if (!data.ends_with('>') || open == data.npos) return false;
    const std::string_view tag = data.substr(open + 1, data.size() - open - 2);
    const size_t space = tag.find(kSize);
    if (space == tag.npos) return false;
    size_t size = 0;
    const char *end = tag.data() + tag.size();
    const auto [rest, error] = std::from_chars(tag.data() + space + kSize.size(), end, size);
    if (error != std::errc() || rest != end || size > open) return false;
    name = tag.substr(0, space);
    value = data.substr(open - size, size);
    data.remove_suffix(data.size() - (open - size));
    return true;
}

// The app that a title asks the HOME Menu to open, or 0. sysapp (SDK 21211) ends the copy data with the request:
// an applet's name as switch_app or a title's ID as sys:launch_title, then a mode. Mode 11 alone opens
// Notifications. Before it come the caller's own arguments.
uint64_t requested_app(KProcess &p) {
    if (&p != g_state.foreground) return 0;
    ProcessScope scope(p.process);
    constexpr uint32_t kCopyData = kBucketBase + kBucketFreeAreaSize, kCapacity = 0x400000 - 4;
    const uint32_t used = ld32(kCopyData);
    if (used > kCapacity) return 0;
    std::string_view data((const char *)MEM(kCopyData + 4), used), name, value;
    if (!take_argument(data, name, value) || name != "mode" || value.size() != 4) return 0;
    if (value == std::string_view("\0\0\0\x0b", 4)) return regional(kNotificationsTitle);
    if (!take_argument(data, name, value)) return 0;
    if (name == "switch_app") {
        for (const auto &applet : kApplets)
            if (applet.name == value) return regional(applet.title);
    } else if (name == "sys:launch_title" && value.size() == 8) {
        uint64_t title = 0;
        for (const char byte : value) title = title << 8 | uint8_t(byte);
        return title;
    }
    return 0;
}

constexpr uint32_t kMaxCallArgs = 0x100;

// The target gets the arguments as its call arguments. args is null when they are not all mapped.
int32_t request_switch(KProcess &p, int32_t target, const uint8_t *args, uint32_t size, bool shutdown = false) {
    if (size > kMaxCallArgs || (size && !args)) return kError;
    // coreinit defers EXIT by switching to root. On power-off accept that request even when
    // running a standalone bundle without root.
    if (g_state.power_off && (&p != g_state.foreground || target != kTargetRoot)) return kError;
    auto [to, title, refused] = resolve(target);
    if (refused) return kError;
    if (!to && !title && !g_state.power_off) return kSwitchNotFound;
    if (g_state.switching || to == g_state.foreground) return kError;
    g_state.switching = true;
    g_state.pending = {&p, to, target, title};
    p.switch_result = 0;
    if (to) {
        to->caller_upid = p.upid;
        to->call_args.clear();
        if (size) to->call_args.assign(args, args + size);
        if (size == kMaxCallArgs) to->call_args.back() = 0;
    }
    // Root itself starts the HOME Menu at boot, which nobody asked to see.
    if (!to && title && title != regional(kErrorDisplayTitle) && p.upid != kUpidRoot && g_state.loader.missing) {
        log("cannot open %016llX: no recompiled program", (unsigned long long)title);
        g_state.loader.missing(title, target == kTargetHomeMenu ? requested_app(p) : 0);
    }
    post(*g_state.foreground, shutdown || g_state.power_off ? kReleaseShutdown : kRelease);
    return kSwitchAccepted;
}

// (target, args, size): 0 accepted, 2 no such process yet (coreinit retries every 100 ms until
// its launch timeout), negative refused.
void sc_send_switch_request(PPCContext *c, KProcess &p) {
    uint32_t args = ARG(1), size = args ? ARG(2) : 0;
    RETURN(request_switch(p, (int32_t)ARG(0), mapped_memory(args, size), size));
}

// Blocks for a moment or until a kernel message arrives. coreinit calls it in loops that also
// wait for its other cores (0x0201E100), which make no system call when they arrive.
void sc_wait(PPCContext *c, KProcess &p) {
    if (p.mailbox.empty()) sched_wait_until(os_ticks() + kTicksPerSecond / 100, &p);
    RETURN(0);
}

// The message pump takes one message per call (0x0201D15C).
void sc_get_message(PPCContext *c, KProcess &p) {
    if (p.mailbox.empty()) RETURN(kNoMessage);
    uint32_t code = p.mailbox.front();
    p.mailbox.pop_front();
    write_notify(p);
    RETURN(code);
}

bool copy_call_args(const KProcess &p, uint32_t buffer, uint32_t size) {
    if (!buffer || !size) return true;
    size = p.call_args.empty() ? 1 : std::min(size, kLaunchArgsSize);
    uint8_t *out = mapped_memory(buffer, size);
    if (!out) return false;
    size_t length = std::min<size_t>(size - 1, p.call_args.size());
    if (length) memcpy(out, p.call_args.data(), length);
    memset(out + length, 0, size - length);
    return true;
}

// r3 holds the caller even when the copy fails.
void sc_get_call_args(PPCContext *c, KProcess &p) {
    bool copied = copy_call_args(p, ARG(0), ARG(1));
    c->r[3] = p.caller_upid;
    c->r[4] = copied ? 0 : kError;
}

void sc_return_zero(PPCContext *c, KProcess &) { RETURN(0); }

// The code comes back to the caller as a kernel message (ProcUI's Net IO and HOME denied
// messages, an EXIT).
void sc_policy_request(PPCContext *c, KProcess &p) {
    // The notification word counts the waiting messages in 16 bits.
    if (p.mailbox.size() >= 0xFFFF) RETURN(kError);
    post(p, ARG(0));
    RETURN(0);
}

// Polled by OSSendAppSwitchRequest (0x0201DA64) until nonzero; for target 0 it becomes the
// caller's title ID word.
void sc_get_switch_result(PPCContext *c, KProcess &p) { return_u64(c, p.switch_result); }

// Asked by the driver acquire thread (0x0201E044), which then waits for the first acquire.
// Here a title starts when it first gets the foreground (give_foreground), as a process that is not
// delayed. With a delayed start, the acquire thread would create the foreground heaps (0x0201E064)
// that the loader init's CoreInitDefaultHeap already created, and the HOME Menu's next release
// never finished walking the heap list.
void sc_is_delayed_start(PPCContext *c, KProcess &) { RETURN(0); }

// r3 the requesting process, r4 the target; r3 -1 when no switch is pending.
void sc_get_switch_target(PPCContext *c, KProcess &) {
    if (!g_state.switching) RETURN(-1);
    c->r[3] = g_state.pending.from->upid;
    c->r[4] = (uint32_t)g_state.pending.target;
}

// coreinit has run its acquire handler (0x0201DD24): the switch is complete.
void sc_acquire_done(PPCContext *c, KProcess &p) {
    finish_switch(p);
    RETURN(0);
}

// (title high, title low, arguments, size) from OSLaunchTitlel (0x02119784): 0 prepared, positive
// pending (then polled with 0x6300), negative failed.
template<bool ByPath>
void sc_prepare_title(PPCContext *c, KProcess &) {
    // coreinit (0x02019650) frees its NUL-separated string list as soon as this call returns.
    uint32_t size = ARG(3);
    std::string_view args;
    if (size) {
        auto *data = (const char *)mapped_memory(ARG(2), size);
        if (!data || size > kLaunchArgsSize || size < 2 || data[size - 1] || data[size - 2]) RETURN(kError);
        args = {data, size};
    }
    if (ByPath) RETURN(launch_title_by_path(ARG(0), ARG(1), args));
    RETURN(launch_title(arg_u64(c, 3), args));
}

// (path, path length, arguments, size) from OSLaunchTitleByPathl (0x02019768). The Wii U Menu's
// tiles pass the title's directory, "/vol/storage_mlc01/sys/title/00050010/10047100"; the
// title it names is prepared. Other paths are refused.
uint64_t title_from_path(uint32_t address, uint32_t length) {
    auto *data = (const char *)mapped_memory(address, length);
    if (!data || !length || length > 0x1000) return 0;
    std::string path = guest_text(data, length);
    unsigned high = 0, low = 0;
    int end = 0;
    if (sscanf(path.c_str(), "/vol/storage_%*[a-z0-9]/%*[a-z]/title/%8x/%8x%n", &high, &low, &end) != 2 ||
        (path.c_str()[end] && strcmp(path.c_str() + end, "/") != 0)) {
        if (g_log) log("launch by path %s refused", path.c_str());
        return 0;
    }
    return (uint64_t)high << 32 | low;
}

// __OSRecycle on each of root's cores (0x0211E2A0): once all three are in, the prepared title gets
// its process, which waits for root to hand it the foreground. No core returns before then: core 1
// resets the release event (root 0x0200043C) just before its call, and cores 0 and 2 wait on that
// event after theirs (root 0x02003444). Returning early let them pass it and mark the acquire
// rendezvous before core 1 cleared it, so root's next acquire waited forever (inferred ordering).
void sc_recycle(PPCContext *c, KProcess &) {
    g_state.recycle_cores |= 1u << c->core;
    if (g_state.recycle_cores == kAllCores) {
        g_state.recycle_cores = 0;
        if (!find_master()) create_master();
        g_state.recycles++;
        sched_notify(&g_state.recycles);
    } else {
        for (uint32_t recycles = g_state.recycles; g_state.recycles == recycles;) sched_wait(&g_state.recycles);
    }
    RETURN(find_master() ? 0 : kError);
}

// (args, size): what root passes for the error display (0xD4 bytes from Root_Start_Master).
void sc_set_error_args(PPCContext *c, KProcess &) {
    uint32_t args = ARG(0), size = args ? ARG(1) : 0;
    const uint8_t *data = mapped_memory(args, size);
    if (size > 0x1000 || (size && !data)) RETURN(kError);
    g_state.error_args.assign(data, data + size);
    RETURN(0);
}

// (name, size, out, out) from OSDriver_Register (0x0200A318): the kernel's record of the driver.
// The two words are only passed back to the kernel when the driver is deregistered.
void sc_register_driver(PPCContext *c, KProcess &) {
    if (g_log) log("driver %s registered", guest_string(ARG(0)).c_str());
    st32(ARG(2), 0);
    st32(ARG(3), 0);
    RETURN(0);
}

// (name, name size, data, size): copies between the data and the driver's save area, a page the
// kernel keeps across process switches, zeroed on first use (OSDriver_CopyFromSaveArea 0x0200B100,
// OSDriver_CopyToSaveArea 0x0200B250). The kernel (0xFFF1134C, 0xFFF1144C) copies at most the page
// and rejects data outside 0x10000000-0xC0000000. It also fails for a driver it has no record of;
// the host keeps none, so any name gets an area, up to far more drivers than a system has.
void copy_save_area(PPCContext *c, bool to_area) {
    constexpr uint32_t kDataLow = 0x10000000, kDataHigh = 0xC0000000;
    constexpr size_t kMaxAreas = 256, kMaxName = 0x100;
    const std::string name = guest_string(ARG(0), kMaxName);
    if (name.size() == kMaxName || (g_state.save_areas.size() >= kMaxAreas && !g_state.save_areas.contains(name)))
        RETURN(kError);
    auto &area = g_state.save_areas[name];
    uint32_t data = ARG(2), size = std::min<uint32_t>(ARG(3), area.size());
    if (size && (data < kDataLow || data >= kDataHigh)) RETURN(kError);
    if (to_area) memcpy(area.data(), MEM(data), size);
    else memcpy(MEM(data), area.data(), size);
    RETURN(0);
}

void sc_copy_from_save_area(PPCContext *c, KProcess &) { copy_save_area(c, false); }
void sc_copy_to_save_area(PPCContext *c, KProcess &) { copy_save_area(c, true); }

// OSForceFullRelaunch: the kernel marks the next relaunch as a full one (0xFFF139D0). Every title
// here starts in a new process anyway. System Settings calls it as it quits.
void sc_force_full_relaunch(PPCContext *, KProcess &) {}

// The shared fonts are read from storage by the host, so there is no shared area to reload.
void sc_root_load_shared(PPCContext *c, KProcess &) { RETURN(0); }

// The overlay arena belongs to the master partition (0xFFEE1D70, 0xFFEE05E0).
void sc_enable_overlay(PPCContext *c, KProcess &p) {
    if (p.overlay_enabled || (p.upid != kUpidGame && p.upid != kUpidMenu)) return return_u64(c, UINT32_MAX);
    if (!p.memory.overlay_arena) return return_u64(c, uint32_t(-2));
    if (mapped_memory(kOverlayBase, kOverlaySize)) memset(MEM(kOverlayBase), 0, kOverlaySize);
    else mem_commit(kOverlayBase, kOverlaySize);
    p.overlay_enabled = true;
    c->r[3] = kOverlayBase;
    c->r[4] = kOverlaySize;
}

void sc_disable_overlay(PPCContext *c, KProcess &p) {
    if (!p.overlay_enabled) RETURN(kError);
    p.overlay_enabled = false;
    RETURN(0);
}

// (RAM partition): no other process has memory to clear.
void sc_zero_process_memory(PPCContext *c, KProcess &) { RETURN(0); }

// __OSGetProcessSDKVersion. The kernel reads a word of its process block (0xFFF13954); coreinit
// compares it with SDK versions (0x50DF at 0x02005924, 0x51A4 at 0x02003330), so it is taken to be
// the RPX file info's, as the host's export returns.
void sc_process_sdk_version(PPCContext *c, KProcess &) { RETURN(current_bundle().sdk_version); }

// (entry, stack, context buffer): the callback through which the kernel hands the process a COS
// debugging shell command (coreinit 0x0202B7E4, "System mode command in progress"). The kernel
// keeps it per process (0xFFF09A2C) and delivers it as an interrupt. The host has no shell, so the
// callback never runs.
void sc_set_shell_callback(PPCContext *c, KProcess &) { RETURN(0); }

// Before coreinit formats a log line (0x02012E2C), the kernel writes a time stamp into its per-core
// log buffer when kernel logging is on (0xFFEE1604). coreinit ignores the result; the host log
// needs no stamp.
void sc_log_stamp(PPCContext *, KProcess &) {}

struct SystemCall {
    uint32_t number;
    const char *name;
    Handler handler;
};

// Numbers and callers from coreinit's system call stubs.
constexpr SystemCall kSystemCalls[] = {
    {0x00, "LogWrite", sc_log_write},
    {0x02, "EffectiveToPhysical", sc_translate_address},
    {0x03, "PhysicalToEffectiveCached", sc_translate_address},
    {0x04, "PhysicalToEffectiveUncached", sc_translate_address},
    {0x05, "ValidateAddressSpaceRange", sc_validate_range},
    {0x1A, "__KernelGetInfo", sc_get_info},
    {0x1B, "__KernelSetInfo", sc_set_info},
    {0x22, "GetEnvironmentVariable", sc_get_environment_variable},
    {0x27, "GetNotifyTarget", sc_get_notify_target},
    {0x28, "ReleaseForeground", sc_release_foreground},
    {0x29, "GetForegroundBucket", sc_get_foreground_bucket},
    {0x2A, "SendAppSwitchRequest", sc_send_switch_request},
    {0x2B, "PrepareTitle", sc_prepare_title<false>},
    {0x2C, "WaitKernel", sc_wait},
    {0x2E, "GetKernelMessage", sc_get_message},
    {0x2F, "GetCallArgs", sc_get_call_args},
    {0x30, "GetTime", sc_get_time},
    {0x32, "RegisterDriver", sc_register_driver},
    {0x33, "DeregisterDriver", sc_return_zero},
    {0x47, "CopyFromSaveArea", sc_copy_from_save_area},
    {0x48, "CopyToSaveArea", sc_copy_to_save_area},
    {0x49, "SavesDone", sc_return_zero},
    {0x4E, "GetCodegenVirtAddrRange", sc_get_codegen_range},
    {0x59, "GetSharedArea", sc_get_shared_area},
    {0x5A, "SendPolicyRequest", sc_policy_request},
    {0x61, "GetSwitchResult", sc_get_switch_result},
    {0x62, "PrepareTitleByPath", sc_prepare_title<true>},
    {0x63, "PrepareStatus", sc_return_zero},
    {0x64, "SetTime", sc_set_time},
    {0x68, "IsDelayedStart", sc_is_delayed_start},
    {0x69, "GetSwitchTarget", sc_get_switch_target},
    {0x6A, "AcquireDone", sc_acquire_done},
    {0x6B, "GetProcessSDKVersion", sc_process_sdk_version},
    {0x6C, "SetErrorDisplayArgs", sc_set_error_args},
    {0x6E, "SwitchSecCodeGenMode", sc_set_codegen_mode},
    {0x72, "ForceFullRelaunch", sc_force_full_relaunch},
    {0x73, "Recycle", sc_recycle},
    {0x76, "GetCodegenCoreAndMode", sc_get_codegen_core},
    {0x77, "GetSecCodeGenMode", sc_get_codegen_mode},
    {0x78, "CodegenCopy", sc_codegen_copy},
    {0x79, "RootLoadShared", sc_root_load_shared},
    // OSSetExceptionCallbackEx stores the callbacks in coreinit. The kernel marks the exception
    // in a process mask (0xFFF13AB4), but the host does not deliver these exceptions.
    {0x7A, "SetExceptionCallback", sc_return_zero},
    {0x7D, "EnableOverlayArena", sc_enable_overlay},
    {0x7E, "DisableOverlayArena", sc_disable_overlay},
    {0x7F, "GetSystemMode", sc_get_system_mode},
    {0x80, "SetShellCallback", sc_set_shell_callback},
    {0x81, "ZeroProcessMemory", sc_zero_process_memory},
    {0x83, "LogStamp", sc_log_stamp},
};

constexpr std::array<const SystemCall *, 256> make_syscall_table() {
    std::array<const SystemCall *, 256> table{};
    for (const SystemCall &entry : kSystemCalls) table[entry.number] = &entry;
    return table;
}
constexpr auto kSyscallTable = make_syscall_table();

// A driver's Name function takes no context: OSDriver_Register calls every registered driver's
// with the new driver's context to compare names (0x0200A2B8). So each host driver has its own.
constexpr size_t kMaxHostDrivers = 4;
template<size_t Index>
void driver_name(PPCContext *c) {
    sched_enter();
    c->r[3] = find(current_process()).driver_names.at(Index);
    sched_leave();
}
HleFunction register_driver_name(size_t index, ppc_func_t *fn) {
    const std::string name = "__KernelHostDriverName" + std::to_string(index);
    HleInternal{name.c_str()};
    return HleFunction(name.c_str(), fn);
}
template<size_t... Index>
auto make_driver_names(std::index_sequence<Index...>) {
    return std::array<HleFunction, sizeof...(Index)>{register_driver_name(Index, driver_name<Index>)...};
}
const auto g_driver_names = make_driver_names(std::make_index_sequence<kMaxHostDrivers>());

// Registers the host drivers with the calling process's coreinit, which then runs their callbacks
// on this core. The callback context is the driver's index.
void register_host_drivers(PPCContext *c, KProcess &p) {
    constexpr uint32_t kFunctions = 5;
    const std::vector<HostDriver> &drivers = host_drivers();
    p.driver_names.resize(drivers.size());
    for (uint32_t index = 0; index < drivers.size(); index++) {
        const char *name = drivers[index].name;
        uint32_t text = system_arena().alloc(strlen(name) + 1, 4);
        uint32_t functions = system_arena().alloc(kFunctions * 4, 4);
        if (!text || !functions) fatal("no memory for the host drivers");
        strcpy((char *)MEM(text), name);
        p.driver_names[index] = text;
        // Name, AutoInit, OnAcquiredForeground, OnReleaseForeground, AutoDone (0x0200A12C..0x0200A24C).
        std::string name_function = "__KernelHostDriverName" + std::to_string(index);
        uint32_t entries[kFunctions] = {hle_address(name_function.c_str()), 0,
                                        hle_address("__KernelHostDriverAcquired"),
                                        hle_address("__KernelHostDriverReleased"), 0};
        for (uint32_t n = 0; n < kFunctions; n++) st32(functions + 4 * n, entries[n]);
        c->r[7] = c->r[8] = c->r[9] = 0;
        sched_leave();
        uint32_t result = guest_call(c, bundle_link("DriverRegister"), 0, index, functions, index);
        sched_enter();
        if (result) fatal("OSDriver_Register of host driver %s failed: %08X", name, result);
    }
}

} // namespace

static HleInternal internal_driver_acquired("__KernelHostDriverAcquired");
static HleInternal internal_driver_released("__KernelHostDriverReleased");
HLE(__KernelHostDriverAcquired) {
    if (ARG(0) >= host_drivers().size()) RETURN(kError);
    if (g_log) log("%s acquired the foreground", host_drivers()[ARG(0)].name);
    host_drivers()[ARG(0)].acquired_foreground();
    RETURN(0);
}
HLE(__KernelHostDriverReleased) {
    if (ARG(0) >= host_drivers().size()) RETURN(kError);
    if (g_log) log("%s released the foreground", host_drivers()[ARG(0)].name);
    host_drivers()[ARG(0)].released_foreground();
    RETURN(0);
}

HostDriverRegistration::HostDriverRegistration(const HostDriver &driver) {
    if (host_drivers().size() == kMaxHostDrivers) fatal("too many host drivers");
    host_drivers().push_back(driver);
}

bool log_enabled() { return g_log; }

void log(const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    log_line("kernel: %s", text);
}

bool create_process(Process *process, uint32_t upid, uint64_t title_id, bool delayed_start) {
    auto p = std::make_unique<KProcess>(KProcess{process, upid, title_id});
    // Standalone RPX files have no installed title for MCP to prepare.
    if (upid != kUpidRoot && (title_id || g_state.system)) {
        int32_t result = iosu::launch_title(upid, title_id, p->memory);
        if (result < 0) {
            char error[128];
            snprintf(error, sizeof error, "MCP refuses to launch %016llX: %d", (unsigned long long)title_id, result);
            if (!crash_process) fatal("%s", error);
            crash_process(error, "");
            return false;
        }
    }
    process->upid = upid;
    {
        ProcessScope scope(process);
        if (p->memory.codegen_size) {
            p->codegen_addr = map_codegen_area(p->memory.codegen_size);
            if (!p->codegen_addr)
                log("cannot map %u bytes of codegen storage for process %u", p->memory.codegen_size, upid);
        }
        p->kernel_aware = bundle_link_or_zero("Upid") != 0 || runs_coreinit();
    }
    p->started = !delayed_start;
    if (g_log) log("process %u for %016llX", upid, (unsigned long long)title_id);
    g_state.processes.push_back(std::move(p));
    if (!g_state.foreground) g_state.foreground = g_state.processes.back().get();
    return true;
}

void boot_system(const TitleLoader &loader) {
    g_state.system = true;
    g_state.loader = loader;
}

bool system_mode() { return g_state.system; }

uint64_t home_menu_title() { return regional(kHomeMenuTitle); }

bool has_home_menu() {
    return g_state.system && (!g_state.loader.has_title || g_state.loader.has_title(home_menu_title()));
}

Process *request_power_off() {
    KProcess *p = g_state.foreground;
    if (!p || p->upid == kUpidRoot || !p->started || p->process->exiting || g_state.switching || g_state.power_off)
        return nullptr;
    g_state.power_off = true;
    post(*p, kExit);
    return p->process;
}

void reset_session() {
    for (const auto &p : g_state.processes) {
        ProcessScope scope(p->process);
        audio_close_stream();
        ios::close_process();
        ios::end_mounts();
        if (p->upid != kUpidRoot && (p->title_id || g_state.system)) iosu::close_title(p->upid);
    }
    g_state = {};
}

bool exit_process() {
    if (!g_state.system && !g_state.power_off) return false;
    KProcess &p = find(current_process());
    if (p.upid == kUpidRoot) return false;
    if (g_log) log("process %u exits", p.upid);
    p.process->exiting = true;
    end_contexts(*p.process);
    if (g_state.power_off) {
        wake_threads_for_exit();
        return true;
    }
    audio_close_stream();
    ios::close_process();
    ios::end_mounts();
    iosu::close_title(p.upid);
    bool owned = g_state.foreground == &p;
    if (owned) take_copy_data(p);
    // A process that exits while it gives the foreground away, as Download Management does when it
    // closes, leaves it to the process it switched to.
    KProcess *next = nullptr;
    Switch &request = g_state.pending;
    if (g_state.switching && (owned || request.from == &p || request.to == &p)) {
        if (!owned && request.released_cores != kAllCores) {
            // Finish the outstanding three-core release and send its owner the matching acquire.
            if (request.from == &p) request.from = g_state.foreground;
            request.to = g_state.foreground;
        } else {
            if (owned && request.acquirer() != &p) next = request.acquirer();
            request = {};
            g_state.switching = false;
        }
    }
    // An overlay can quit without sending a return request. Resume the resident caller.
    if (owned && !next && is_applet(p.upid)) {
        next = find_by_upid(p.caller_upid);
        if (!next || next == &p) next = find_master();
    }
    const bool was_master = p.upid == kUpidMenu || p.upid == kUpidGame;
    std::erase_if(g_state.processes, [&](const std::unique_ptr<KProcess> &entry) { return entry.get() == &p; });
    KProcess *root = find_root();
    if (next) {
        give_foreground(*next);
    } else if (owned && root) {
        give_foreground(*root);
    } else if (was_master && root && !g_state.switching && g_state.foreground != root) {
        // Root starts the prepared title or, if the background master quit on its own, the default.
        // ProcUIInShutdown distinguishes this release from a temporary app switch. The HOME
        // Menu has already deleted its audio controller when it closes the master.
        request_switch(*g_state.foreground, kTargetRoot, nullptr, 0, true);
    }
    recycle_if_ready();
    // Wakes the process's waiting threads, which then stop for good.
    wake_threads_for_exit();
    return true;
}

int32_t launch_title(uint64_t title_id, std::string_view args) {
    return prepare(find(current_process()), title_id, std::string(args));
}

int32_t launch_title_by_path(uint32_t path, uint32_t length, std::string_view args) {
    uint64_t title = title_from_path(path, length);
    return title ? launch_title(title, args) : kError;
}

int32_t send_switch_request(int32_t target, const uint8_t *args, uint32_t size) {
    return request_switch(find(current_process()), target, args, size);
}

void release_foreground(uint32_t core) { release_core(find(current_process()), core); }

bool get_call_args(uint32_t buffer, uint32_t size, uint32_t &caller) {
    const KProcess &p = find(current_process());
    caller = p.caller_upid;
    return copy_call_args(p, buffer, size);
}

bool in_foreground() { return g_state.foreground == &find(current_process()); }

uint64_t master_title() {
    KProcess *master = find_master();
    return master ? master->title_id : 0;
}

void run_host_drivers(bool acquired) {
    for (const HostDriver &driver : host_drivers())
        (acquired ? driver.acquired_foreground : driver.released_foreground)();
}

HLE(OSGetArgcArgv) {
    KProcess &p = find(current_process());
    if (ARG(0)) st32(ARG(0), p.argc);
    if (ARG(1)) st32(ARG(1), p.argv);
}

void start_process(PPCContext *c) {
    KProcess &p = find(current_process());
    if (!p.launch_args.empty()) {
        // The host coreinit starts at the RPX entry instead of parsing GetInfo(3) at 0x020035C0.
        p.argv = system_arena().alloc((kMaxLaunchArgs + 1) * 4 + p.launch_args.size(), 4);
        if (!p.argv) fatal("no memory for launch arguments");
        uint32_t data = p.argv + (kMaxLaunchArgs + 1) * 4;
        memcpy(MEM(data), p.launch_args.data(), p.launch_args.size());
        while (p.argc < kMaxLaunchArgs && ld8(data)) {
            st32(p.argv + 4 * p.argc++, data);
            data += guest_string(data).size() + 1;
        }
        st32(p.argv + 4 * p.argc, 0);
        c->r[3] = p.argc;
        c->r[4] = p.argv;
    }
    // A program built without the recompiled coreinit has none of its addresses.
    uint32_t upid = bundle_link_or_zero("Upid");
    if (!upid) return;
    st32(upid, p.upid);
    st64(bundle_link("TitleId"), p.title_id);
    uint32_t saved[7] = {c->r[3], c->r[4], c->r[5], c->r[6], c->r[7], c->r[8], c->r[9]};
    sched_leave();
    guest_call(c, bundle_link("ForegroundBucketInit"));
    guest_call(c, bundle_link("DriverInit"));
    sched_enter();
    register_host_drivers(c, p);
    memcpy(&c->r[3], saved, sizeof saved);
}

void register_drivers(PPCContext *c) { register_host_drivers(c, find(current_process())); }

void syscall(PPCContext *c, uint32_t addr) {
    uint32_t fast = c->r[0] & 0x1F;
    if (fast == 0x13 || fast == 0x14 || fast == 0x15 || fast == 0x17) {
        if (c->core >= 3) fatal("invalid gather core %u", c->core);
        GatherPipe &pipe = current_process().gather[c->core];
        switch (fast) {
        case 0x13: pipe.enabled = true; break;
        case 0x14:
            pipe.base = c->r[3];
            pipe.end = c->r[4];
            pipe.overflow.store(false, std::memory_order_relaxed);
            pipe.memory = pipe.end > pipe.base && mapped_memory(pipe.base, pipe.end - pipe.base) ? MEM(0) : nullptr;
            break;
        case 0x15: pipe.next = c->r[3]; break;
        case 0x17: RETURN(pipe.next);
        }
        RETURN(0);
    }
    if (context_syscall(c, addr)) return;
    uint32_t number = (c->r[0] >> 8) & 0xFF;
    if (!g_log) {
        switch (number) {
        case 0x30: return_u64(c, os_time()); return;
        case 0x6B: RETURN(current_bundle().sdk_version);
        case 0x7F: RETURN(0);
        case 0x83: return;
        }
    }
    const SystemCall *call = kSyscallTable[number];
    if (!call) fatal("system call 0x%02X00 at %08X is not implemented", number, addr);
    uint32_t args[4] = {c->r[3], c->r[4], c->r[5], c->r[6]};
    sched_enter();
    KProcess &p = find(current_process());
    call->handler(c, p);
    if (g_log)
        log("p%u c%u %s(%08X, %08X, %08X, %08X) -> %08X %08X at %08X", p.upid, c->core, call->name, args[0], args[1],
            args[2], args[3], c->r[3], c->r[4], addr);
    sched_leave();
}

std::pair<uint32_t, uint32_t> foreground_bucket(Process &process) {
    if (g_state.foreground != &find(process)) return {0, 0};
    return {kBucketBase, kBucketSize};
}

void wait_system_message(uint32_t queue) {
    sched_enter();
    KProcess &p = find(current_process());
    p.system_waiters++;
    while (p.mailbox.empty() && message_queue_empty(queue)) message_queue_wait(queue);
    p.system_waiters--;
    sched_leave();
}

} // namespace kernel

extern "C" uint32_t ppc_read_pipe_status(uint32_t core) {
    if (core >= 3) fatal("invalid gather core %u", core);
    return current_process().gather[core].overflow.load(std::memory_order_relaxed) ? 2 : 0;
}

extern "C" void ppc_gather_store(uint32_t ea, uint64_t value, unsigned size) {
    unsigned index = (ea - 0xFC2A0000u) >> 17;
    if (__builtin_expect(index >= 3, 0)) fatal("invalid gather pipe %08X", ea);
    GatherPipe &pipe = current_process().gather[index];
    uint32_t next = pipe.next;
    if (__builtin_expect(!pipe.enabled || next < pipe.base || next > pipe.end || size > pipe.end - next, 0)) {
        if (size != 1 && size != 2 && size != 4 && size != 8) fatal("invalid gather width %u", size);
        pipe.overflow.store(true, std::memory_order_relaxed);
        return;
    }
    uint8_t *memory = pipe.memory;
    if (__builtin_expect(!memory, 0)) fatal("gather pipe %u destination %08X is unmapped", index, next);
    // From the start of guest memory: the pipe's core can set another range during this store.
    uint8_t *dst = memory + next;
    if (__builtin_expect(size == 4, 1)) {
        uint32_t be = __builtin_bswap32((uint32_t)value);
        memcpy(dst, &be, 4);
    } else if (size == 8) {
        uint64_t be = __builtin_bswap64(value);
        memcpy(dst, &be, 8);
    } else if (size == 2) {
        uint16_t be = __builtin_bswap16((uint16_t)value);
        memcpy(dst, &be, 2);
    } else if (size == 1) {
        *dst = (uint8_t)value;
    } else {
        fatal("invalid gather width %u", size);
    }
    pipe.next = next + size;
}
