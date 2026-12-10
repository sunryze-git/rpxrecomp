// Host test of the vehicles that run a process on the recompiled coreinit: an exiting thread's last
// OSSaveContext leaves its vehicle free for another context, and the vehicles of an exited process
// end their host threads.
#include "runtime.h"
#include <dirent.h>
#include <sys/mman.h>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/threads.cpp"
#include "../runtime/contexts.cpp"

namespace {
std::vector<std::pair<void *(*)(), void (*)(void *)>> &local_types() {
    static std::vector<std::pair<void *(*)(), void (*)(void *)>> types;
    return types;
}
} // namespace
size_t process_local_register(void *(*create)(), void (*destroy)(void *)) {
    local_types().push_back({create, destroy});
    return local_types().size() - 1;
}
Process::Process(bool) {
    for (size_t i = 0; i < local_types().size(); i++) locals[i] = local_types()[i].first();
}
Process::~Process() {
    for (size_t i = 0; i < local_types().size(); i++) local_types()[i].second(locals[i]);
}
__thread Process *tls_process;
__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { abort(); }
void fatal(const char *, ...) { abort(); }
void crash_thread_init() {}
uint64_t os_ticks() { return 0; }
uint32_t bundle_link_or_zero(const char *) { return 0; }
ppc_func_t *ppc_lookup(uint32_t) { abort(); }

namespace {

constexpr uint32_t kThread = 0x10000000, kOtherContext = 0x10001000, kTagThread = 0x74487244;

int task_count() {
    int count = 0;
    DIR *tasks = opendir("/proc/self/task");
    while (dirent *entry = readdir(tasks)) count += entry->d_name[0] != '.';
    closedir(tasks);
    return count;
}

// OSSaveContext from the vehicle that runs core 1's current thread, whose state byte is `state`.
void save_current_thread(Vehicle *v, uint8_t state) {
    st32(kernel::core_word(1, kernel::kWordThread), kThread);
    st32(kThread + 0x320, kTagThread);
    st8(kThread + 0x324, state);
    PPCContext c{};
    c.core = 1;
    c.r[3] = kThread;
    c.lr = 0x02020EFC;
    jmp_buf point;
    tls_vehicle = v;
    ppc_save_point(&c, &point);
    tls_vehicle = nullptr;
}

// A moribund thread's (state 8) last save leaves its vehicle free; a running one's (2) keeps it.
bool test_exiting_thread_vehicle(Process &process) {
    Cores &cores = g_cores.of(process);
    sched_enter();
    Vehicle *v = new_vehicle(cores);
    sched_leave();
    save_current_thread(v, 8);
    sched_enter();
    bool reused = vehicle_for(cores, kOtherContext) == v;
    sched_leave();
    save_current_thread(v, 2);
    sched_enter();
    bool kept = vehicle_for(cores, kOtherContext) != v;
    sched_leave();
    if (!reused || !kept) fprintf(stderr, "exiting thread: vehicle reused %d, live thread's kept %d\n", reused, kept);
    return reused && kept;
}

// The vehicles of an exited process end their host threads and are freed.
bool test_exited_process_vehicles(Process &process, int before) {
    Cores &cores = g_cores.of(process);
    sched_enter();
    size_t vehicles = cores.vehicles.size();
    process.exiting = true;
    end_contexts(process);
    wake_threads_for_exit();
    sched_leave();
    int after = task_count();
    for (int tries = 0; tries < 100 && after > before; tries++) {
        usleep(10000);
        after = task_count();
    }
    sched_enter();
    size_t left = cores.vehicles.size();
    sched_leave();
    if (after != before || left)
        fprintf(stderr, "exited process: %zu vehicles, host threads %d then %d, vehicles left %zu\n", vehicles, before,
                after, left);
    return after == before && !left;
}

} // namespace

int main() {
    Process process;
    process.mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                                  -1, 0);
    ProcessScope scope(&process);
    int before = task_count();
    bool reused = test_exiting_thread_vehicle(process);
    bool ended = test_exited_process_vehicles(process, before);
    if (!reused || !ended) return 1;
    puts("contexts_test: ok");
}
