// Drive the IOSU kernel calls with one running thread and an in-memory resource manager, then
// threads that run on host threads, each case in a child process.
#include "../runtime/iosu.cpp"
#include "../runtime/iosu_ipc.cpp"
#include "ios.h"
#include <atomic>
#include <csignal>
#include <optional>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>

__thread Process *tls_process;
__thread uint8_t *ppc_mem;
std::vector<Process *> g_processes;
const std::vector<Process *> &processes() { return g_processes; }
Process::Process(bool iosu) {
    if (!iosu) g_processes.push_back(this);
}
Process::~Process() { std::erase(g_processes, this); }
void ppc_no_process(const char *) { abort(); }
void fatal(const char *, ...) { abort(); }
void crash_thread_init() {}
void log_line(const char *, ...) {}
void iosu_log_write(const std::string &) {}
// What a test does in place of the host thread that would run while the runtime waits or leaves the lock.
void (*g_wait_hook)();
void (*g_enter_hook)();
void sched_enter() {
    if (auto hook = std::exchange(g_enter_hook, nullptr)) hook();
}
void sched_leave() {}
void sched_wait(const void *) {
    if (!g_wait_hook) abort();
    g_wait_hook();
}
void sched_notify(const void *) {}
void guest_on_pause(void (*)(bool), bool) {}
// The PowerPC side's devices, which the kernel registers as managers register their paths, and
// the request they run and their answers to kept requests.
std::map<std::string, std::unique_ptr<ios::Device>> g_bridges;
ios::Request g_ppc_request;
std::vector<std::pair<ios::Request, int32_t>> g_ppc_answers;
void ios::register_device(const char *path, std::unique_ptr<Device> device) { g_bridges[path] = std::move(device); }
ios::Device *ios::find_device(const char *, size_t *) { return nullptr; }
ios::Request ios::current_request() { return g_ppc_request; }
void ios::answer(const Request &request, int32_t result) { g_ppc_answers.push_back({request, result}); }
void ios::answer_open(const Request &request, int32_t fd) { g_ppc_answers.push_back({request, fd}); }

namespace {

constexpr uint32_t kMemory = 0x08144000; // Includes the kernel's first IPC request at +0xC.
constexpr uint32_t kPath = kMemory + 0x200, kMessage = kMemory + 0x300, kReceived = kMemory + 0x400;
int failures = 0;
#define CHECK(test)                                       \
    do {                                                  \
        if (!(test)) {                                    \
            fprintf(stderr, "%d: %s\n", __LINE__, #test); \
            failures++;                                   \
        }                                                 \
    } while (0)

int32_t call(uint32_t number, std::initializer_list<uint32_t> args) {
    ARMContext &c = iosu::current()->c;
    unsigned n = 0;
    for (uint32_t arg : args) {
        if (n < 4) c.r[n] = arg;
        else ist32(c.r[13] + 4 * (n - 4), arg);
        n++;
    }
    ios_syscall(&c, number);
    return (int32_t)c.r[0];
}

void test_timers(uint32_t queue) {
    uint32_t timer = call(0x13, {0, 0, queue, 42});
    CHECK((int32_t)timer >= 0);
    CHECK(call(0x15, {timer}) == -36);
    CHECK(call(0x14, {timer, 0, 1000000}) == 0);
    CHECK(call(0x15, {timer}) == 0);
    CHECK(call(0x14, {timer, 1000000, 0}) == 0);
    CHECK(call(0x14, {timer, 0, 0}) == 0);
    CHECK(call(0x15, {timer}) == -36);
    CHECK(call(0x16, {timer}) == 0);
}

void test_vector_limit(uint32_t queue) {
    strcpy((char *)IMEM(kPath), "/dev/test");
    CHECK(call(0x30, {1}) == 0); // Reset PID 1's client policy.
    CHECK(call(0x2C, {kPath, queue}) == 0);
    CHECK(call(0x3A, {kPath, 0, queue, kMessage}) == 0); // OpenAsync.
    CHECK(call(0x10, {queue, kReceived, 1}) == 0);
    CHECK(call(0x49, {ild32(kReceived), 0}) == 0); // The manager replies to the open.
    CHECK(call(0x10, {queue, kReceived, 1}) == 0 && ild32(kReceived) == kMessage);
    uint32_t handle = ild32(kMessage + 4);
    CHECK(call(0x39, {handle, 0, 8, 1, 0}) == iosu::kInvalidArgument);
    CHECK(iosu::current()->state == iosu::State::Running && iosu::g_ready.empty());
    CHECK(call(0x40, {handle, 0, 8, 1, 0, queue, kMessage}) == 0);
    CHECK(call(0x10, {queue, kReceived, 1}) == 0 && ild32(kReceived) == kMessage);
    CHECK((int32_t)ild32(kMessage + 4) == iosu::kInvalidArgument);
}

// The calendar calls count local time from 1970, and the date agrees with them.
void test_calendar() {
    setenv("TZ", "TEST+6", 1);
    constexpr int64_t kOffset = -6 * 3600;
    constexpr uint32_t kTime = kMemory + 0x700;
    time_t before = time(nullptr);
    CHECK(call(0x1D, {kTime}) == 0);
    int64_t seconds = (int64_t)(((uint64_t)ild32(kTime) << 32 | ild32(kTime + 4)) / 1000000);
    CHECK(call(0x1E, {kTime}) == 0);
    int64_t whole_seconds = ild32(kTime + 4);
    time_t after = time(nullptr);
    CHECK(seconds >= before + kOffset && seconds <= after + kOffset);
    CHECK(whole_seconds >= before + kOffset && whole_seconds <= after + kOffset);
    CHECK(call(0x1C, {kTime}) == 0);
    tm date;
    after += kOffset;
    gmtime_r(&after, &date);
    CHECK(ild32(kTime) == (uint32_t)date.tm_year + 1900 && ild32(kTime + 8) == (uint32_t)date.tm_mday);
}

// A range must lie in one of the PowerPC's memory windows. An empty one always passes.
void test_ppc_range() {
    CHECK(call(0x5E, {0x28000000, 0xA8000000}) == 0);
    CHECK(call(0x5E, {0x28000000, 0xA8000001}) == iosu::kAccess);
    CHECK(call(0x5E, {0x27FFFFFF, 2}) == iosu::kAccess);
    CHECK(call(0x5E, {0x01FFFFFF, 1}) == 0);
    CHECK(call(0x5E, {0x02000000, 1}) == iosu::kAccess);
    CHECK(call(0x5E, {0x30000000, 0xFFFFFFFF}) == iosu::kAccess);
    CHECK(call(0x5E, {0x02000000, 0}) == 0);
}

// An alignment that rounds up past 32 bits finds no block and leaves the heap as it was.
void test_heap_alignment() {
    constexpr uint32_t kHeap = kMemory + 0x18000;
    int32_t heap = call(0x23, {kHeap, 0x1000});
    CHECK(heap > 0);
    uint32_t first = call(0x27, {(uint32_t)heap, 0x40});
    CHECK(first == kHeap + 0x20);
    CHECK(call(0x29, {(uint32_t)heap, first}) == 0);
    CHECK(call(0x28, {(uint32_t)heap, 0x40, 0xFFFFFFF0}) == 0);
    CHECK(call(0x27, {(uint32_t)heap, 0x40}) == (int32_t)first);
}

// Threads A and B of the host-thread cases: A runs first, then B whenever A yields.
constexpr uint32_t kQueueArray = 0x08158000, kHostPath = 0x08159000, kHostMessage = 0x08159100,
                   kHostReceived = 0x08159200, kStackA = 0x0815B000, kStackB = 0x0815C000;
constexpr uint32_t kEntryA = 0x1000, kEntryB = 0x2000, kDetached = 1;
std::atomic<int> g_outcome{-1};
uint32_t g_queue, g_thread_b;
int32_t g_open_result = -1;
void (*g_case_a)(), (*g_case_b)();

iosu::Thread &thread_b() { return iosu::g_threads[g_thread_b]; }

// Whether thread A runs alone again: the current thread, with no other ready.
bool a_runs_alone() {
    iosu::Lock lock(iosu::g_kernel);
    iosu::Thread *a = iosu::current();
    return a && a->state == iosu::State::Running && iosu::g_ready.empty();
}

void register_test_device() {
    g_queue = call(0x0C, {kQueueArray, 4});
    strcpy((char *)IMEM(kHostPath), "/dev/test");
    call(0x30, {1});
    call(0x2C, {kHostPath, g_queue});
}

// Cancelling a thread blocked on a queue leaves the canceller running.
void cancel_receiver_a() {
    g_queue = call(0x0C, {kQueueArray, 4});
    call(0x09, {});
    call(0x02, {g_thread_b, 42});
    usleep(50000);
    g_outcome = a_runs_alone() && thread_b().state == iosu::State::Free ? 0 : 1;
}
void cancel_receiver_b() { call(0x10, {g_queue, kHostReceived, 0}); }

// A reply to a cancelled thread's synchronous open does not make it ready.
void reply_to_cancelled_a() {
    register_test_device();
    call(0x09, {});
    call(0x10, {g_queue, kHostReceived, 1});
    call(0x02, {g_thread_b, 0});
    usleep(50000);
    call(0x49, {ild32(kHostReceived), 0});
    g_outcome = a_runs_alone() && thread_b().state == iosu::State::Free ? 0 : 1;
}
void open_b() {
    g_open_result = call(0x33, {kHostPath, 0});
    call(0x02, {0, 0});
}

// A suspended thread's reply waits for StartThread.
void reply_to_suspended_a() {
    register_test_device();
    call(0x09, {});
    call(0x10, {g_queue, kHostReceived, 1});
    call(0x08, {g_thread_b});
    call(0x49, {ild32(kHostReceived), 0});
    bool held = a_runs_alone() && thread_b().state == iosu::State::Suspended;
    call(0x07, {g_thread_b});
    call(0x09, {});
    g_outcome = held && g_open_result >= 0 ? 0 : 1;
}

// Unregistering a manager ends its pending requests with -41, and a late reply to one fails.
void unregister_pending_a() {
    register_test_device();
    call(0x3A, {kHostPath, 0, g_queue, kHostMessage});
    call(0x10, {g_queue, kHostReceived, 1});
    int32_t unregistered = call(0x83, {kHostPath});
    int32_t reply = call(0x49, {ild32(kHostReceived), 0});
    call(0x10, {g_queue, kHostReceived, 1});
    int32_t opened = (int32_t)ild32(ild32(kHostReceived) + 4);
    if (unregistered != 1 || reply >= 0 || opened != -41)
        fprintf(stderr, "unregister: %d, then reply %d and open %d\n", unregistered, reply, opened);
    g_outcome = unregistered == 1 && reply < 0 && opened == -41 ? 0 : 1;
}

void entry_a(ARMContext *) {
    g_case_a();
    call(0x02, {0, 0});
}
void entry_b(ARMContext *) {
    g_case_b();
    call(0x02, {0, 0});
}

// Forks. The parent gets the child's exit status, or 128 plus the signal that ended it; the child gets nothing.
std::optional<int> fork_child() {
    fflush(stderr);
    pid_t pid = fork();
    if (!pid) return std::nullopt;
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

// Runs A (and B, when given) on host threads in a child process: 0 when the case passes.
int run_threads(void (*a)(), void (*b)()) {
    if (auto status = fork_child()) return *status;
    g_case_a = a;
    g_case_b = b;
    const IosuFunc functions[] = {{kEntryA, entry_a}, {kEntryB, entry_b}};
    iosu::set_functions(functions);
    {
        iosu::Lock lock(iosu::g_kernel);
        int32_t id_a = iosu::create_thread(1, 120, kEntryA, 0, kStackA, 0x1000, 100, kDetached);
        if (b) g_thread_b = iosu::create_thread(1, 120, kEntryB, 0, kStackB, 0x1000, 100, kDetached);
        iosu::make_ready(&iosu::g_threads[id_a]);
        if (b) iosu::make_ready(&thread_b());
    }
    for (int tries = 0; tries < 200 && g_outcome < 0; tries++) usleep(10000);
    _exit(g_outcome < 0 ? 2 : g_outcome.load());
}

// No thread gets ID 0, which thread calls read as the caller: neither the first nor one after the
// IDs wrap.
int run_thread_ids() {
    if (auto status = fork_child()) return *status;
    iosu::Lock lock(iosu::g_kernel);
    int32_t first = iosu::create_thread(1, 120, kEntryA, 0, kStackA, 0x1000, 100, kDetached);
    iosu::g_thread_hint = 0;
    int32_t wrapped = iosu::create_thread(1, 120, kEntryA, 0, kStackB, 0x1000, 100, kDetached);
    if (first <= 0 || wrapped <= 0) fprintf(stderr, "thread IDs: first %d, after the wrap %d\n", first, wrapped);
    _exit(first > 0 && wrapped > 0 ? 0 : 1);
}

// A PowerPC process with no IOSU client is a fatal error, not an index past the client tables.
bool unknown_client_is_fatal() {
    if (auto status = fork_child()) return *status == 128 + SIGABRT;
    RecompBundle bundle{};
    Process *process = new Process;
    process->upid = 13;
    process->bundle = &bundle;
    iosu::press_home_button(*process);
    _exit(0);
}

void test_host_threads() {
    struct Case {
        const char *name;
        void (*a)(), (*b)();
    };
    const Case cases[] = {{"cancel a receiver", cancel_receiver_a, cancel_receiver_b},
                          {"reply to a cancelled thread", reply_to_cancelled_a, open_b},
                          {"reply to a suspended thread", reply_to_suspended_a, open_b},
                          {"unregister with a request pending", unregister_pending_a, nullptr}};
    for (const Case &test : cases)
        if (int result = run_threads(test.a, test.b)) {
            fprintf(stderr, "%s: %d\n", test.name, result);
            failures++;
        }
    CHECK(run_thread_ids() == 0);
    CHECK(unknown_client_is_fatal());
}

// An asynchronous ioctlv from the PowerPC side to a manager that holds it is kept, not waited for.
// The manager's reply copies the output back and answers it with the callback and context. Runs
// in a child process: 0 when it passes.
int run_bridge_async(uint32_t queue) {
    if (auto status = fork_child()) return *status;
    constexpr uint32_t kBridgeHeap = 0x30000000, kIn = kMemory + 0x10000, kOut = kMemory + 0x10100;
    constexpr uint32_t kPpcClient = iosu::kProcessCount + 7, kOpenMessage = 0x10000000, kCallback = 0x0310B37C;
    if (mmap(IMEM(kBridgeHeap), 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) == MAP_FAILED)
        _exit(2);
    ios::Device *bridge = g_bridges.at("/dev/test").get();
    static const RecompBundle bundle{};
    Process *process = new Process;
    process->upid = 2;
    process->bundle = &bundle;
    process->mem = IMEM(0);
    ProcessScope scope(process);
    call(0x30, {kPpcClient});

    // coreinit's IPC driver opens the device; the manager accepts.
    g_ppc_request = {kOpenMessage, 0, 0, process};
    CHECK(bridge->open("/dev/test", 0) == ios::kKeep);
    CHECK(call(0x10, {queue, kReceived, 1}) == 0);
    CHECK(call(0x49, {ild32(kReceived), 0}) == 0);
    CHECK(g_ppc_answers.size() == 1 && g_ppc_answers[0].first.message == kOpenMessage);
    int32_t fd = g_ppc_answers[0].second;
    CHECK(fd >= 0);

    g_ppc_request = {0, 0, 0, process, kCallback, 0x1234};
    ist32(kIn, 0x11223344);
    ist32(kOut, 0);
    CHECK(bridge->ioctlv(fd, {0x15ff6, {{kIn, 4}}, {{kOut, 4}}}) == ios::kKeep);
    CHECK(g_ppc_answers.size() == 1);
    CHECK(call(0x10, {queue, kReceived, 1}) == 0);
    uint32_t request = ild32(kReceived);
    CHECK(ild32(request) == 7 && ild32(request + 0x24) == 0x15ff6);
    uint32_t vectors = ild32(request + 0x24 + 12);
    CHECK(ild32(ild32(vectors)) == 0x11223344);
    ist32(ild32(vectors + 12), 0xCAFEF00D);
    CHECK(call(0x49, {request, 5}) == 0);
    CHECK(g_ppc_answers.size() == 2);
    if (g_ppc_answers.size() == 2) {
        const auto &[answered, result] = g_ppc_answers[1];
        CHECK(answered.callback == kCallback && answered.context == 0x1234 && !answered.message && result == 5);
    }
    CHECK(ild32(kOut) == 0xCAFEF00D);

    // A new title can occupy both the partition and the old Process address before a reply.
    std::optional<Process> title;
    auto relaunch = [&] {
        title.emplace();
        title->upid = 15;
        title->bundle = &bundle;
        title->mem = IMEM(0);
        iosu::g_client_titles[kPpcClient]++;
    };
    relaunch();
    for (int32_t result : {-6, 37, 38, 39}) {
        uint64_t original_title = iosu::g_client_titles[kPpcClient];
        {
            ProcessScope guest(&*title);
            g_ppc_request = {kOpenMessage, 0, 0, &*title};
            CHECK(bridge->open("/dev/test", 0) == ios::kKeep);
        }
        CHECK(call(0x10, {queue, kReceived, 1}) == 0);
        uint32_t opened = ild32(kReceived);
        title->exiting = true;
        relaunch();
        if (result == 38) {
            for (uint32_t i = 0; i < 4; ++i) CHECK(call(0x0E, {queue, 100 + i, 1}) == 0);
        } else if (result == 39) {
            // Other clients can take every free request while finish() drops the IOSU lock.
            g_queue = call(0x0C, {kQueueArray, iosu::kRequestCount});
            g_enter_hook = [] {
                static const iosu::Manager manager{1, g_queue};
                for (uint32_t i = 0; i < iosu::kRequestCount; ++i)
                    CHECK(iosu::send_request(1, nullptr, manager, iosu::kServiceMessage, {}, {}) == 0);
            };
        }
        CHECK(call(0x49, {opened, (uint32_t)result}) == 0);
        CHECK(g_ppc_answers.size() == 2 && iosu::g_bridge_heap.used.empty());
        if (result == 38) {
            CHECK(iosu::g_pending_closes.size() == 1);
            for (uint32_t i = 0; i < 4; ++i)
                CHECK(call(0x10, {queue, kReceived, 1}) == 0 && ild32(kReceived) == 100 + i);
        } else if (result == 39) {
            CHECK(iosu::g_pending_closes.size() == 1);
            CHECK(call(0x10, {g_queue, kReceived, 1}) == 0);
            CHECK(call(0x49, {ild32(kReceived), 0}) == 0);
        }
        CHECK(iosu::g_pending_closes.empty());
        if (result >= 0) {
            int32_t received = call(0x10, {queue, kReceived, 1});
            CHECK(received == 0);
            if (received != 0) _exit(1);
            uint32_t close = ild32(kReceived);
            CHECK(ild32(close) == iosu::kClose && ild32(close + iosu::kFd) == (uint32_t)result);
            CHECK(ild32(close + iosu::kClientPid) == kPpcClient);
            CHECK(ild32(close + iosu::kTitleId + 4) == (uint32_t)original_title);
            CHECK(call(0x49, {close, 0}) == 0);
        }
        CHECK(call(0x10, {queue, kReceived, 1}) == iosu::kEmpty);
        CHECK(iosu::g_handles[kPpcClient][1].state == iosu::Handle::State::Free);
        CHECK(iosu::g_handles[kPpcClient][0].value == (uint32_t)fd);
    }
    _exit(failures ? 1 : 0);
}

// A manager that unregisters with the HOME button's ioctlv pending ends it with -41; the kernel's
// close of the cleared handle neither crashes nor leaves the bridge block allocated. Runs in a child
// process: 0 when it passes.
int run_home_button_unregister(uint32_t queue) {
    if (auto status = fork_child()) return *status;
    constexpr uint32_t kBridgeHeap = 0x30000000, kPpcClient = iosu::kProcessCount + 7;
    if (mmap(IMEM(kBridgeHeap), 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) == MAP_FAILED)
        _exit(2);
    static const RecompBundle bundle{};
    Process *process = new Process;
    process->upid = 2;
    process->bundle = &bundle;
    call(0x30, {kPpcClient});
    strcpy((char *)IMEM(kPath), "/dev/im");
    CHECK(call(0x2C, {kPath, queue}) == 0);

    iosu::press_home_button(*process);
    CHECK(call(0x10, {queue, kReceived, 1}) == 0);
    CHECK(call(0x49, {ild32(kReceived), 0}) == 0); // The manager accepts the open.
    CHECK(call(0x10, {queue, kReceived, 1}) == 0); // The ioctlv is now pending.
    CHECK(call(0x83, {kPath}) == 1);
    CHECK(iosu::g_bridge_heap.used.empty());
    _exit(failures ? 1 : 0);
}

uint32_t g_hook_queue;
void reply_to_next_request() {
    CHECK(call(0x10, {g_hook_queue, kReceived, 1}) == 0);
    uint32_t request = ild32(kReceived);
    if (ild32(request) == iosu::kIoctl && ild32(request + 0x24) == 0x52) {
        uint32_t info = ild32(request + 0x30) + 0x68;
        ist32(info + 0x1124, 0x1000);
        ist32(info + 0x1128, 2);
        ist32(info + 0x1130, 1);
    }
    CHECK(call(0x49, {request, 0}) == 0);
}
int g_refusals, g_prepares, g_launches;
int32_t g_refusal;
bool g_launched_unprepared;
// MCP refuses the next prepare requests, as it does before its title scan has reached the title.
void refuse_prepare() {
    CHECK(call(0x10, {g_hook_queue, kReceived, 1}) == 0);
    uint32_t request = ild32(kReceived);
    const bool ioctl = ild32(request) == iosu::kIoctl;
    const bool prepare = ioctl && ild32(request + 0x24) == 0x52;
    int32_t result = 0;
    if (prepare) {
        g_prepares++;
        if (g_refusals > 0) g_refusals--, result = g_refusal;
    }
    static bool prepared;
    if (prepare) prepared = result == 0;
    if (ioctl && ild32(request + 0x24) == 0x51) g_launches++, g_launched_unprepared |= !prepared;
    CHECK(call(0x49, {request, (uint32_t)result}) == 0);
}

// A launch before MCP's title scan has reached the title asks again, up to its limit of tries, and
// any other refusal of the prepare fails it at once. Only a prepared title is launched. Runs in a
// child process: 0 when it passes.
int run_mcp_title_not_scanned(uint32_t queue) {
    if (auto status = fork_child()) return *status;
    constexpr uint32_t kBridgeHeap = 0x30000000, kMcpClient = 1;
    if (mmap(IMEM(kBridgeHeap), 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) == MAP_FAILED)
        _exit(2);
    iosu::ipc_init(1u << kMcpClient);
    g_hook_queue = queue;
    strcpy((char *)IMEM(kPath), "/dev/mcp");
    CHECK(call(0x2C, {kPath, queue}) == 0);
    iosu::TitleMemory memory;
    g_wait_hook = refuse_prepare;
    g_refusal = iosu::kNotFound;
    iosu::g_mcp_scan_tries = 5;
    g_refusals = 4;
    CHECK(iosu::launch_title(2, 0x0005001010040100, memory) == 0);
    CHECK(g_prepares == 5 && g_launches == 1);

    g_refusals = 100;
    g_prepares = g_launches = 0;
    CHECK(iosu::launch_title(2, 0x0005001010040100, memory) == iosu::kNotFound);
    CHECK(g_prepares == 5 && g_launches == 0);

    g_refusal = iosu::kAccess;
    g_refusals = 1;
    g_prepares = g_launches = 0;
    CHECK(iosu::launch_title(2, 0x0005001010040100, memory) == iosu::kAccess);
    CHECK(g_prepares == 1 && g_launches == 0);
    CHECK(!g_launched_unprepared);
    _exit(failures ? 1 : 0);
}

void reply_then_unregister() {
    reply_to_next_request();
    CHECK(call(0x83, {kPath}) == 1);
}

// MCP unregisters /dev/mcp just as the kernel's open of it is answered: that launch fails, and the next
// one opens the manager again instead of using the cleared handle. Runs in a child process: 0 when it
// passes.
int run_mcp_unregistered_during_open(uint32_t queue) {
    if (auto status = fork_child()) return *status;
    constexpr uint32_t kBridgeHeap = 0x30000000, kMcpClient = 1;
    if (mmap(IMEM(kBridgeHeap), 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) == MAP_FAILED)
        _exit(2);
    iosu::ipc_init(1u << kMcpClient);
    g_hook_queue = queue;
    strcpy((char *)IMEM(kPath), "/dev/mcp");
    CHECK(call(0x2C, {kPath, queue}) == 0);
    iosu::TitleMemory memory;
    g_wait_hook = reply_then_unregister;
    CHECK(iosu::launch_title(2, 0x0005001010040100, memory) < 0);

    CHECK(call(0x2C, {kPath, queue}) == 0);
    g_wait_hook = reply_to_next_request;
    CHECK(iosu::launch_title(2, 0x0005001010040100, memory) == 0);
    CHECK(memory.codegen_size == 0x1000 && memory.codegen_core == 2 && memory.overlay_arena);
    _exit(failures ? 1 : 0);
}

constexpr uint32_t kOtherPath = kPath + 0x80;
int g_waits;
void count_wait() {
    g_waits++;
    reply_to_next_request();
}

// MCP unregisters between the kernel taking its handle and the request: another kernel open then
// reuses the slot, and the title request must not go out on that handle. Runs in a child process: 0
// when it passes.
int run_mcp_handle_reused(uint32_t queue) {
    if (auto status = fork_child()) return *status;
    constexpr uint32_t kBridgeHeap = 0x30000000, kMcpClient = 1;
    if (mmap(IMEM(kBridgeHeap), 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) == MAP_FAILED)
        _exit(2);
    iosu::ipc_init(1u << kMcpClient);
    g_hook_queue = queue;
    strcpy((char *)IMEM(kPath), "/dev/mcp");
    strcpy((char *)IMEM(kOtherPath), "/dev/other");
    CHECK(call(0x2C, {kPath, queue}) == 0);
    CHECK(call(0x2C, {kOtherPath, queue}) == 0);
    iosu::Handle *mcp = iosu::kernel_open_handle(iosu::kPpcKernel, "/dev/mcp");
    uint32_t mcp_value = mcp->value;
    g_wait_hook = reply_to_next_request;
    CHECK(iosu::ppc_kernel_wait(mcp, mcp_value, iosu::kOpen, iosu::kernel_open_args(*mcp, 0)) == (int32_t)mcp_value);
    CHECK(call(0x83, {kPath}) == 1);
    iosu::Handle *other = iosu::kernel_open_handle(iosu::kPpcKernel, "/dev/other");
    CHECK(other == mcp);
    g_wait_hook = reply_to_next_request;
    CHECK(iosu::ppc_kernel_wait(other, other->value, iosu::kOpen, iosu::kernel_open_args(*other, 0)) ==
          (int32_t)other->value);
    g_waits = 0;
    g_wait_hook = count_wait;
    CHECK(iosu::ppc_kernel_wait(mcp, mcp_value, iosu::kIoctl, {iosu::kMcpLaunchTitle, 0, 0, 0, 0}) ==
          iosu::kUnregistered);
    CHECK(g_waits == 0);
    _exit(failures ? 1 : 0);
}

// A kernel request chained after another, on a handle that unregistering the manager cleared in
// between, ends with -41 instead of using the manager. Runs in a child process: 0 when it passes.
int run_kernel_request_cleared_handle(uint32_t queue) {
    if (auto status = fork_child()) return *status;
    constexpr uint32_t kBridgeHeap = 0x30000000, kMcpClient = 1;
    if (mmap(IMEM(kBridgeHeap), 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) == MAP_FAILED)
        _exit(2);
    iosu::ipc_init(1u << kMcpClient);
    g_hook_queue = queue;
    strcpy((char *)IMEM(kPath), "/dev/mcp");
    CHECK(call(0x2C, {kPath, queue}) == 0);
    iosu::Handle *handle = iosu::kernel_open_handle(iosu::kPpcKernel, "/dev/mcp");
    g_wait_hook = reply_to_next_request;
    CHECK(iosu::ppc_kernel_wait(handle, handle->value, iosu::kOpen, iosu::kernel_open_args(*handle, 0)) >= 0);
    CHECK(call(0x83, {kPath}) == 1);
    int32_t chained = 0;
    iosu::kernel_request(iosu::kPpcKernel, handle, iosu::kIoctl, {iosu::kMcpLaunchTitle, 0, 0, 0, 0},
                         [&](int32_t result) { chained = result; });
    CHECK(chained == iosu::kUnregistered);
    _exit(failures ? 1 : 0);
}

void open_other_twice() {
    for (int i = 0; i < 2; i++) {
        g_ppc_request = {0x10000000, 0, 0, tls_process};
        CHECK(g_bridges.at("/dev/other")->open("/dev/other", 0) == ios::kKeep);
    }
}

// While a manager's unregistering completes its pending requests, the lock is released at a PowerPC
// request's completion and another open takes the cleared slots. The kernel's -41 callback must not
// then close the new handle. Runs in a child process: 0 when it passes.
int run_home_button_slot_reuse(uint32_t queue) {
    if (auto status = fork_child()) return *status;
    constexpr uint32_t kBridgeHeap = 0x30000000, kPpcClient = iosu::kProcessCount + 7, kIn = kMemory + 0x10000,
                       kOut = kMemory + 0x10100;
    if (mmap(IMEM(kBridgeHeap), 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) == MAP_FAILED)
        _exit(2);
    static const RecompBundle bundle{};
    Process *process = new Process;
    process->upid = 2;
    process->bundle = &bundle;
    process->mem = IMEM(0);
    ProcessScope scope(process);
    call(0x30, {kPpcClient});
    strcpy((char *)IMEM(kPath), "/dev/im");
    strcpy((char *)IMEM(kOtherPath), "/dev/other");
    CHECK(call(0x2C, {kPath, queue}) == 0);
    CHECK(call(0x2C, {kOtherPath, queue}) == 0);

    // A bridged open and an ioctlv of the PowerPC side, then the HOME button's open and ioctlv: all
    // four accepted or pending on /dev/im.
    g_ppc_request = {0x10000000, 0, 0, process};
    CHECK(g_bridges.at("/dev/im")->open("/dev/im", 0) == ios::kKeep);
    CHECK(call(0x10, {queue, kReceived, 1}) == 0);
    CHECK(call(0x49, {ild32(kReceived), 0}) == 0);
    g_ppc_request = {0, 0, 0, process, 0x0310B37C, 0x1234};
    CHECK(g_bridges.at("/dev/im")->ioctlv(g_ppc_answers[0].second, {0x15ff6, {{kIn, 4}}, {{kOut, 4}}}) == ios::kKeep);
    iosu::press_home_button(*process);
    CHECK(call(0x10, {queue, kReceived, 1}) == 0); // The bridged ioctlv, left pending.
    CHECK(call(0x10, {queue, kReceived, 1}) == 0); // The HOME button's open.
    CHECK(call(0x49, {ild32(kReceived), 0}) == 0);
    CHECK(call(0x10, {queue, kReceived, 1}) == 0); // The HOME button's ioctlv, left pending.

    g_enter_hook = open_other_twice;
    tls_process = process;
    CHECK(call(0x83, {kPath}) == 2);
    // The two opens of /dev/other are all that /dev/other was sent.
    int received = 0;
    while (call(0x10, {queue, kReceived, 1}) == 0 && received < 4) received++;
    CHECK(received == 2);
    _exit(failures ? 1 : 0);
}

// A manager that answers the HOME button's ioctlv with -41 itself, without unregistering, still gets
// the close, so the handle and the manager's descriptor are released. Runs in a child process: 0 when
// it passes.
int run_home_button_manager_refuses(uint32_t queue) {
    if (auto status = fork_child()) return *status;
    constexpr uint32_t kBridgeHeap = 0x30000000, kPpcClient = iosu::kProcessCount + 7, kClose = 2;
    if (mmap(IMEM(kBridgeHeap), 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) == MAP_FAILED)
        _exit(2);
    static const RecompBundle bundle{};
    Process *process = new Process;
    process->upid = 2;
    process->bundle = &bundle;
    call(0x30, {kPpcClient});
    strcpy((char *)IMEM(kPath), "/dev/im");
    CHECK(call(0x2C, {kPath, queue}) == 0);

    iosu::press_home_button(*process);
    CHECK(call(0x10, {queue, kReceived, 1}) == 0);
    CHECK(call(0x49, {ild32(kReceived), 0}) == 0); // The open.
    CHECK(call(0x10, {queue, kReceived, 1}) == 0);
    CHECK(call(0x49, {ild32(kReceived), (uint32_t)-41}) == 0); // The ioctlv.
    CHECK(call(0x10, {queue, kReceived, 1}) == 0 && ild32(ild32(kReceived)) == kClose);
    CHECK(call(0x49, {ild32(kReceived), 0}) == 0);
    CHECK(iosu::g_bridge_heap.used.empty());
    _exit(failures ? 1 : 0);
}

// The timer thread waits without the slack that Linux adds. Only the thread itself can read it, so a signal
// asks it. Runs in a child process, since the thread never ends: 0 when it passes.
int run_precise_timers(uint32_t queue) {
    if (auto status = fork_child()) return *status;
    alarm(15);
    sigset_t unblocked;
    sigemptyset(&unblocked);
    sigaddset(&unblocked, SIGUSR1);
    pthread_sigmask(SIG_UNBLOCK, &unblocked, nullptr);
    static std::atomic<bool> answered{false};
    static std::atomic<long> slack{-1};
    signal(SIGUSR1, [](int) {
        slack.store(prctl(PR_GET_TIMERSLACK, 0, 0, 0, 0), std::memory_order_relaxed);
        answered.store(true, std::memory_order_release);
    });
    prctl(PR_SET_TIMERSLACK, 50000, 0, 0, 0); // The timer thread starts with this thread's.
    std::thread timers(iosu::timer_thread);
    CHECK((int32_t)call(0x13, {1, 0, queue, 42}) >= 0);
    CHECK(call(0x10, {queue, kReceived, 0}) == 0 && ild32(kReceived) == 42); // It got past its start.
    CHECK(pthread_kill(timers.native_handle(), SIGUSR1) == 0);
    while (!answered.load(std::memory_order_acquire)) std::this_thread::yield();
    CHECK(slack.load(std::memory_order_relaxed) == 1);
    _exit(failures ? 1 : 0);
}

void test_clock_stops_and_never_goes_back() {
    using namespace std::chrono_literals;
    iosu::iosu_on_pause(true);
    const uint64_t paused = iosu::uptime_us();
    std::this_thread::sleep_for(2ms);
    CHECK(iosu::uptime_us() == paused);
    iosu::iosu_on_pause(false);
    std::this_thread::sleep_for(2ms);
    CHECK(iosu::uptime_us() > paused);

    std::atomic<bool> running{true};
    std::thread pauses([&] {
        for (int n = 0; n < 200000; n++) {
            iosu::iosu_on_pause(true);
            iosu::iosu_on_pause(false);
        }
        running = false;
    });
    uint64_t last = 0, steps_back = 0;
    while (running) {
        const uint64_t now = iosu::uptime_us();
        steps_back += now < last;
        last = now;
    }
    pauses.join();
    CHECK(steps_back == 0);
}

} // namespace

int main() {
    if (mmap(IMEM(kMemory), 0x20000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
             0) == MAP_FAILED) {
        perror("mmap");
        return 2;
    }
    test_host_threads();
    // Late completions can queue work while the library owns storage. It
    // must not dispatch until the console has reacquired the tree.
    CHECK(iosu::park());
    iosu::Thread queued{};
    queued.priority = 2;
    {
        iosu::Lock lock(iosu::g_kernel);
        iosu::make_ready(&queued);
        CHECK(!iosu::current() && queued.in_ready);
    }
    iosu::resume();
    CHECK(iosu::current() == &queued && !queued.in_ready);
    iosu::Thread thread;
    iosu::g_current = &thread;
    thread.pid = 1;
    thread.state = iosu::State::Running;
    thread.c.thread = &thread;
    thread.c.r[13] = kMemory + 0x800;
    uint32_t queue = call(0x0C, {kMemory + 0x600, 4});
    CHECK((int32_t)queue >= 0);
    test_timers(queue);
    test_vector_limit(queue);
    test_heap_alignment();
    test_calendar();
    test_clock_stops_and_never_goes_back();
    test_ppc_range();
    if (int result = run_precise_timers(queue)) {
        fprintf(stderr, "precise timers: %d\n", result);
        failures++;
    }
    if (int result = run_bridge_async(queue)) {
        fprintf(stderr, "bridge async ioctlv: %d\n", result);
        failures++;
    }
    if (int result = run_home_button_unregister(queue)) {
        fprintf(stderr, "HOME button with the manager unregistered: %d\n", result);
        failures++;
    }
    if (int result = run_mcp_unregistered_during_open(queue)) {
        fprintf(stderr, "MCP unregistered while the kernel opens it: %d\n", result);
        failures++;
    }
    if (int result = run_mcp_handle_reused(queue)) {
        fprintf(stderr, "MCP title request after its handle slot was reused: %d\n", result);
        failures++;
    }
    if (int result = run_kernel_request_cleared_handle(queue)) {
        fprintf(stderr, "Kernel request on a handle its manager unregistered: %d\n", result);
        failures++;
    }
    if (int result = run_home_button_slot_reuse(queue)) {
        fprintf(stderr, "HOME button callback after the slot was reused: %d\n", result);
        failures++;
    }
    if (int result = run_home_button_manager_refuses(queue)) {
        fprintf(stderr, "HOME button refused by its manager: %d\n", result);
        failures++;
    }
    if (int result = run_mcp_title_not_scanned(queue)) {
        fprintf(stderr, "MCP title not scanned yet: %d\n", result);
        failures++;
    }
    if (failures) return 1;
    puts("iosu_test: ok");
}
