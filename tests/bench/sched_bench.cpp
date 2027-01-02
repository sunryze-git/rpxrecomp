// The scheduler's kernel side on recompiled coreinit (contexts.cpp, threads.cpp): context switches, waking an idle
// core, timers and IPC answers. Host functions make the system calls that coreinit makes, so the times leave out
// coreinit's own code. sched_race_test checks the same paths for correctness under contention.
#include "bench.h"
#include "runtime.h"
#include <atomic>
#include <cstdarg>
#include <sys/mman.h>
#include <unistd.h>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../../runtime/contexts.cpp"
#include "../../runtime/ppc_support.cpp"
#include "../../runtime/threads.cpp"
#include "process_stubs.h"

__thread Process *tls_process;
__thread uint8_t *ppc_mem;

namespace {
std::vector<Process *> g_live; // under the runtime lock
}

void fatal(const char *format, ...) {
    va_list args;
    va_start(args, format);
    fputs("sched_bench: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    _exit(1);
}
void crash_thread_init() {}
namespace display {
void quit(int) {}
} // namespace display
const std::vector<Process *> &processes() { return g_live; }
uint64_t os_ticks() { return guest_clock::host_ticks(); }
uint64_t title_id() { return 0x0005000012345678ull; }
uint32_t read_register(uint32_t, uint32_t) { abort(); }
void write_register(uint32_t, uint32_t, uint32_t) { abort(); }
bool kernel::log_enabled() { return false; }
void log_line(const char *, ...) { abort(); }
void kernel::log(const char *, ...) { abort(); }
bool kernel::exit_process() { abort(); }
void kernel::register_drivers(PPCContext *) {}
void modules_start_static(PPCContext *) {}
uint32_t program_export(const char *) { return 0; }

namespace {

// Guest functions and memory. Each context has 0x1000 bytes.
constexpr uint32_t kMainFn = 0x1000, kPartnerFn = 0x1004, kWakerFn = 0x1008, kTimerFn = 0x100C, kAnswersFn = 0x1010;
constexpr uint32_t kNoOpFn = 0x1014, kResume = 0x2000;
constexpr uint32_t kZeroWords = 0x10000000, kBatch = 0x10001000, kContexts = 0x10010000, kStacks = 0x10100000;
constexpr uint32_t kMessages = 0x20000000;
constexpr uint32_t kMainContext = kContexts, kPartnerContext = kContexts + 0x1000,
                   kCallbackContext = kContexts + 0x2000;
constexpr uint32_t kCallbackStack = kStacks + 0x4F00;
constexpr uint32_t kCore = 1; // the core that is measured
uint32_t stack_of(uint32_t n) { return kStacks + n * 0x1000 + 0xF00; }
uint32_t message_at(uint32_t n) { return kMessages + n * 0x40; }

// What the guest functions of the current benchmark do, and its end.
ppc_func_t *g_main, *g_partner;
std::atomic<bool> g_done;
std::vector<double> g_samples;
std::string g_check;

void system_call(PPCContext *c, uint32_t number, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0,
                 uint32_t a4 = 0) {
    c->r[0] = number;
    c->r[3] = a0;
    c->r[4] = a1;
    c->r[5] = a2;
    c->r[6] = a3;
    c->r[7] = a4;
    if (!kernel::context_syscall(c, 0x100)) fatal("system call %X was not taken", number);
}

[[noreturn]] void load_context(PPCContext *c, uint32_t context) {
    system_call(c, 8, context, 1);
    abort();
}

// Ends the benchmark. The context waits until the program ends.
[[noreturn]] void finish() {
    g_done = true;
    g_done.notify_one();
    static const int key = 0;
    sched_enter();
    for (;;) sched_wait(&key);
}

// A process with a vehicle or a carrier per core. It stays, asleep, when the next one starts.
void run(bool fibers, bool other_core, ppc_func_t *main, ppc_func_t *partner = nullptr) {
    setenv("RECOMP_FIBERS", fibers ? "1" : "0", 1);
    static const RecompBundle bundle{};
    Process *process = new Process;
    process->mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (process->mem == MAP_FAILED) fatal("cannot map guest memory");
    process->bundle = &bundle;
    ProcessScope scope(process);
    g_main = main;
    g_partner = partner;
    g_done = false;
    g_samples.clear();
    g_check.clear();
    sched_enter();
    g_live = {process};
    Cores &cores = *g_cores;
    cores.runs_coreinit = 1;
#ifdef PPC_FIBERS
    start_carriers(cores);
#endif
    const auto start = [&](uint32_t number, uint32_t entry) {
        Vehicle *v = new_vehicle(cores);
        v->start = entry;
        v->next = Vehicle::Next::Start;
        v->ctx.r[1] = stack_of(number);
        // An idle core runs its scheduler's vehicle.
        v->scheduler = other_core && number == kCore;
        if (v->scheduler) cores.core[number].scheduler = v;
        give(cores.core[number], number, v);
    };
    start(kCore, kMainFn);
    if (other_core) start(0, kWakerFn);
    sched_leave();
    g_done.wait(false);
}

// --- Context switches -----------------------------------------------------------------------------

constexpr uint32_t kRoundTrips = 1000;
int g_count; // samples to take
uint32_t g_answers, g_lost_registers;

// OSSaveContext, then the kernel's load of the other context.
__attribute__((noinline)) void switch_to(PPCContext *c, uint32_t own, uint32_t other) {
    c->r[3] = own;
    c->lr = kResume;
    jmp_buf point;
    if (ppc_setjmp(c, point)) return;
    ppc_save_point(c, &point, (uintptr_t)__builtin_frame_address(0));
    write_context(*c, own, kResume, kMsrUser | kMsrEnabled);
    load_context(c, other);
}

void switch_main(PPCContext *c) {
    PPCContext partner{};
    partner.r[1] = stack_of(3);
    write_context(partner, kPartnerContext, kPartnerFn, kMsrUser | kMsrEnabled);
    system_call(c, 8, kMainContext);
    for (int n = -2; n < g_count; n++) {
        g_answers = g_lost_registers = 0;
        const uint64_t start = bench::now_ns();
        for (uint32_t i = 0; i < kRoundTrips; i++) {
            c->r[14] = i;
            c->f[14] = i + 0.5;
            switch_to(c, kMainContext, kPartnerContext);
            g_lost_registers += c->r[14] != i || c->f[14] != i + 0.5;
        }
        const uint64_t took = bench::now_ns() - start;
        if (n >= 0) g_samples.push_back(double(took) / kRoundTrips);
        const std::string check =
            "answers=" + std::to_string(g_answers) + " lost_registers=" + std::to_string(g_lost_registers);
        if (g_check.empty() || check != "answers=1000 lost_registers=0") g_check = check;
    }
    finish();
}

void switch_partner(PPCContext *c) {
    for (uint32_t i = 0;; i++) {
        g_answers++;
        c->r[14] = ~i;
        c->f[14] = -1.0 - i;
        switch_to(c, kPartnerContext, kMainContext);
        g_lost_registers += c->r[14] != ~i || c->f[14] != -1.0 - i;
    }
}

void bench_switches(bool fibers) {
    run(fibers, false, switch_main, switch_partner);
    bench::report(fibers ? "sched.context_switch_fibers" : "sched.context_switch_threads", "round trip", g_samples,
                  g_check, "answers=1000 lost_registers=0");
}

// --- Waking an idle core --------------------------------------------------------------------------

std::atomic<uint32_t> g_returns;
std::atomic<uint64_t> g_woken_at;

void idle_main(PPCContext *c) {
    st32(core_word(kCore, kWordEnabled), 1);
    for (;;) {
        c->lr = kResume;
        host_IdlePoll(c);
        g_woken_at = bench::now_ns();
        g_returns++;
    }
}

void wake_main(PPCContext *c) {
    const auto pause = [](uint64_t ns) {
        for (const uint64_t until = bench::now_ns() + ns; bench::now_ns() < until;) ppc_spin_wait();
    };
    uint32_t wrong = 0;
    for (int n = -20; n < g_count; n++) {
        for (bool asleep = false; !asleep;) {
            sched_enter();
            asleep = g_waiter_map.contains(&g_cores->core[kCore]);
            sched_leave();
            if (!asleep) sched_yield();
        }
        pause(50'000);
        const uint32_t before = g_returns;
        const uint64_t start = bench::now_ns();
        system_call(c, 0x1D00, 2, kCore);
        while (g_returns == before) ppc_spin_wait();
        if (n >= 0) g_samples.push_back(double(g_woken_at - start));
        // A second return would come from an ICI that stayed pending.
        pause(20'000);
        wrong += g_returns != before + 1;
    }
    g_check = "wrong_wakes=" + std::to_string(wrong);
    finish();
}

// --- Timers ---------------------------------------------------------------------------------------

uint64_t g_deadline, g_delay;
uint32_t g_fired, g_wrong_timers;

void on_timer(PPCContext *c) {
    const uint64_t now = os_ticks();
    g_fired++;
    g_wrong_timers += now < g_deadline || c->r[6] != uint32_t(g_deadline);
    if (now >= g_deadline) g_samples.push_back(double(now - g_deadline) * 1e9 / kTicksPerSecond);
    load_context(c, c->r[4]);
}

void timer_main_context(PPCContext *c) {
    system_call(c, 0x0B00, kTimerFn, kCallbackStack, kCallbackContext);
    const uint32_t timer = c->r[3];
    system_call(c, 8, kMainContext);
    st32(core_word(kCore, kWordEnabled), 1);
    const int warm_up = 5;
    for (int n = -warm_up; n < g_count; n++) {
        const uint32_t before = g_fired;
        g_deadline = os_ticks() + g_delay;
        c->r[9] = uint32_t(g_deadline);
        system_call(c, 0x0D00, timer, 0, uint32_t(g_deadline >> 32), uint32_t(g_deadline));
        while (g_fired == before) {
            c->lr = kResume;
            host_IdlePoll(c);
        }
        g_wrong_timers += g_fired != before + 1;
        if (n < 0) g_samples.clear();
    }
    g_check = "wrong_timers=" + std::to_string(g_wrong_timers);
    finish();
}

// --- IPC answers ----------------------------------------------------------------------------------

constexpr uint32_t kIpcRounds = 50;
uint32_t g_messages, g_direct; // of a round; those after the first g_direct are answered later
uint32_t g_delivered, g_out_of_order;
std::vector<uint32_t> g_batches;

void on_answers(PPCContext *c) {
    const uint32_t count = ld32(kBatch);
    for (uint32_t n = 0; n < count && n < kIpcSlots; n++)
        g_out_of_order += ld32(kBatch + 4 + 4 * n) != message_at(g_delivered++);
    g_batches.push_back(count);
    load_context(c, c->r[3]);
}

void ipc_main(PPCContext *c) {
    system_call(c, 0x1E00, kIpcSlots, kBatch, kAnswersFn, kCallbackStack, kCallbackContext);
    system_call(c, 8, kMainContext);
    for (int n = -2; n < g_count; n++) {
        uint64_t took = 0;
        for (uint32_t round = 0; round < kIpcRounds; round++) {
            g_delivered = g_out_of_order = 0;
            g_batches.clear();
            uint32_t rejected = 0;
            const uint64_t start = bench::now_ns();
            st32(core_word(kCore, kWordEnabled), 0);
            const auto submit = [&](uint32_t message) {
                system_call(c, 0x2000, message_at(message));
                rejected += c->r[3] != 0;
            };
            // Those a device keeps go first, or the driver would refuse them once 48 answers wait.
            for (uint32_t message = g_direct; message < g_messages; message++) submit(message);
            for (uint32_t message = 0; message < g_direct; message++) submit(message);
            if (g_direct < g_messages) {
                sched_enter();
                for (uint32_t message = g_direct; message < g_messages; message++)
                    complete_ipc(kCore, message_at(message));
                sched_leave();
            }
            // As coreinit enables interrupts, then loops until the rest came in.
            system_call(c, 0x4A00);
            while (g_delivered < g_messages && ld32(core_word(kCore, kWordPending)))
                if (ppc_attention(c)) ppc_interrupt(c, 0x200);
            took += bench::now_ns() - start;
            std::string check = "batches=";
            for (uint32_t batch : g_batches) check += std::to_string(batch) + "/";
            check += " out_of_order=" + std::to_string(g_out_of_order) + " rejected=" + std::to_string(rejected);
            // A round that differs from the first stays in the report.
            if (g_check.empty()) g_check = check;
            else if (check != g_check) g_check += ", then " + check;
            if (g_check.size() > 200) finish();
        }
        if (n >= 0) g_samples.push_back(double(took) / (kIpcRounds * g_messages));
    }
    finish();
}

} // namespace

uint32_t bundle_link(const char *name) {
    if (!strcmp(name, "MessagesReady")) return kZeroWords;
    if (!strcmp(name, "KernelNotify")) return kZeroWords + 4;
    if (!strcmp(name, "PumpThreadMessages") || !strcmp(name, "PumpKernelMessages")) return kNoOpFn;
    abort();
}
uint32_t bundle_link_or_zero(const char *) { return 0; }
uint32_t loaded_library_function(const char *, const char *) { abort(); }
uint32_t Arena::alloc(uint32_t, int32_t) { abort(); }
bool ios::submit(uint32_t message, uint32_t) { return message < message_at(g_direct); }

ppc_func_t *ppc_lookup(uint32_t address) {
    switch (address) {
    case kMainFn: return g_main;
    case kPartnerFn: return g_partner;
    case kWakerFn: return wake_main;
    case kTimerFn: return on_timer;
    case kAnswersFn: return on_answers;
    case kNoOpFn: return [](PPCContext *) {};
    }
    fatal("no guest function at %08X", address);
    abort();
}

int main(int argc, char **argv) {
    // A lost wake-up would wait forever.
    alarm(30);
    const bool quick = bench::quick(argc, argv);
    bool fibers = false;
#ifdef PPC_FIBERS
    fibers = fibers_enabled();
#endif
    g_count = quick ? 3 : 100;
    if (fibers) bench_switches(true);
    bench_switches(false);

    g_count = quick ? 20 : 1000;
    run(fibers, true, idle_main);
    bench::report("sched.idle_wake", "wake-up of an idle core", g_samples, g_check, "wrong_wakes=0");

    for (const auto &[name, us, samples] :
         {std::tuple{"sched.timer_100us", 100, 500}, {"sched.timer_1ms", 1000, 300}}) {
        g_count = quick ? 20 : samples;
        g_delay = us * kTicksPerSecond / 1'000'000;
        g_fired = g_wrong_timers = 0;
        run(fibers, false, timer_main_context);
        bench::report(name, "lateness of a timer", g_samples, g_check, "wrong_timers=0");
    }

    g_count = quick ? 3 : 100;
    g_messages = g_direct = 48;
    run(fibers, false, ipc_main);
    bench::report("sched.ipc_batch", "message, 48 at once", g_samples, g_check,
                  "batches=48/ out_of_order=0 rejected=0");
    g_messages = 110;
    g_direct = 40;
    run(fibers, false, ipc_main);
    bench::report("sched.ipc_deferred", "message, 110 at once", g_samples, g_check,
                  "batches=48/48/14/ out_of_order=0 rejected=0");
    // The kernel's timer thread and the contexts are still parked, so no static destructor may run.
    fflush(nullptr);
    _exit(bench::failed);
}
