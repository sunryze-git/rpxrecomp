// The platform layer on Linux.
#ifndef _WIN32
#include "fault_watch.h"
#include "platform.h"
#include <csignal>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <link.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

namespace platform {

uint8_t *reserve_fixed(uint64_t at, uint64_t size) {
    void *base =
        mmap((void *)at, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (base == MAP_FAILED) return nullptr;
    if (base != (void *)at) {
        munmap(base, size);
        return nullptr;
    }
    return (uint8_t *)base;
}

uint8_t *map_fixed(uint64_t at, uint64_t size) {
    void *base = mmap((void *)at, size, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (base == MAP_FAILED) return nullptr;
    if (base != (void *)at) {
        munmap(base, size);
        return nullptr;
    }
    return (uint8_t *)base;
}

uint8_t *map(uint64_t size) {
    void *base = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return base == MAP_FAILED ? nullptr : (uint8_t *)base;
}

bool commit(void *at, uint64_t size) {
    static const uint64_t page_size = sysconf(_SC_PAGESIZE);
    const PageRange pages = covering_pages((uint64_t)at, size, page_size);
    return fault_watch::Space::opening(pages.begin, pages.end, [&] {
        return mprotect((void *)pages.begin, pages.end - pages.begin, PROT_READ | PROT_WRITE) == 0;
    });
}

void unmap(void *at, uint64_t size) {
    fault_watch::forget((uint64_t)at, (uint64_t)at + size);
    munmap(at, size);
}

bool read_memory(const void *at, void *out, size_t size) {
    iovec local{out, size}, remote{const_cast<void *>(at), size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
}

void prepare_access(void *, uint64_t) {}

const char kLibrarySuffix[] = ".so";

void *library_open(const std::string &path) { return dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL); }

void *library_symbol(void *library, const char *name) { return dlsym(library, name); }

void library_close(void *library) { dlclose(library); }

std::string library_error() {
    const char *text = dlerror();
    return text ? text : "";
}

bool bundle_code(const void *symbol, uintptr_t &begin, uintptr_t &end) {
    struct Search {
        uintptr_t symbol, begin, end;
    } search{uintptr_t(symbol), 0, 0};
    dl_iterate_phdr(
        [](dl_phdr_info *image, size_t, void *data) {
            if (!image->dlpi_name || !*image->dlpi_name) return 0; // Cafe itself
            auto &query = *static_cast<Search *>(data);
            uintptr_t first = 0, last = 0;
            bool found = false;
            for (unsigned i = 0; i < image->dlpi_phnum; ++i) {
                const auto &header = image->dlpi_phdr[i];
                if (header.p_type != PT_LOAD) continue;
                const auto base = image->dlpi_addr + header.p_vaddr;
                if (query.symbol - base < header.p_memsz) found = true;
                if (header.p_flags & PF_X) {
                    if (first) return 0; // refuse ambiguous layouts
                    first = base;
                    last = base + header.p_memsz;
                }
            }
            if (!found || !first) return 0;
            query.begin = first;
            query.end = last;
            return 1;
        },
        &search);
    begin = search.begin;
    end = search.end;
    return begin != 0;
}

bool locate(const void *address, Location &out) {
    Dl_info info{};
    if (!dladdr(address, &info)) return false;
    out = {info.dli_fname, info.dli_fbase, info.dli_sname, info.dli_saddr};
    return true;
}

std::string user_directory(UserDirectory kind) {
    static const struct {
        const char *variable, *under_home;
    } kinds[] = {
        {"XDG_DATA_HOME", "/.local/share"}, {"XDG_STATE_HOME", "/.local/state"}, {"XDG_CACHE_HOME", "/.cache"}};
    const auto &[variable, under_home] = kinds[(int)kind];
    if (const char *path = getenv(variable); path && path[0] == '/') return path;
    if (const char *home = getenv("HOME"); home && home[0] == '/') return std::string(home) + under_home;
    return {};
}

std::string executable_path() {
    std::string path(4096, '\0');
    for (;;) {
        const ssize_t n = readlink("/proc/self/exe", path.data(), path.size());
        if (n <= 0) return {};
        if (size_t(n) < path.size()) {
            path.resize(size_t(n));
            return path;
        }
        path.resize(path.size() * 2);
    }
}

int process_id() { return (int)getpid(); }

uint64_t thread_id() { return (uint64_t)syscall(SYS_gettid); }

int64_t modified_ns(const struct stat &info) {
    return (int64_t)info.st_mtim.tv_sec * 1000000000 + info.st_mtim.tv_nsec;
}

int stat_entry(DIR *dir, const std::string &, const char *name, struct stat &info) {
    return fstatat(dirfd(dir), name, &info, 0);
}

bool replace_file(const char *from, const char *to) { return ::rename(from, to) == 0; }

bool remove_path(const char *path) { return ::remove(path) == 0; }

std::error_code lock_file(int fd) {
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) return {};
    return {errno, std::generic_category()};
}

void sync_directory(const std::string &path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    fsync(fd);
    close(fd);
}

void cond_init_monotonic(pthread_cond_t *cond) {
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(cond, &attr);
    pthread_condattr_destroy(&attr);
}

int cond_wait_until(pthread_cond_t *cond, pthread_mutex_t *mutex, const timespec &deadline) {
    return pthread_cond_timedwait(cond, mutex, &deadline);
}

// In nanoseconds. 0 would restore the default.
void set_precise_timers() { prctl(PR_SET_TIMERSLACK, 1, 0, 0, 0); }

namespace {

constexpr size_t kSignalStackSize = 256 << 10;
void (*g_on_fault)(const Fault &);
void (*g_on_dump)();

void describe(Fault &fault, int signal, const siginfo_t *info, const ucontext_t *context) {
    fault.status = 128 + signal;
    fault.address = (uint64_t)info->si_addr;
#if defined(__x86_64__)
    const greg_t *gregs = context->uc_mcontext.gregs;
    static const char *const names[] = {"r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15",
                                        "rdi", "rsi", "rbp", "rbx", "rdx", "rax", "rcx", "rsp"};
    fault.pc = (void *)gregs[REG_RIP];
    fault.register_names = names;
    for (int i = 0; i < 16; i++) fault.registers[i] = (uint64_t)gregs[i];
#elif defined(__aarch64__)
    const mcontext_t &machine = context->uc_mcontext;
    static const char *const names[] = {"x0", "x1", "x2",  "x3",  "x4",  "x5",  "x6",  "x7",
                                        "x8", "x9", "x10", "x11", "x12", "x29", "x30", "sp"};
    fault.pc = (void *)machine.pc;
    fault.register_names = names;
    for (int i = 0; i < 13; i++) fault.registers[i] = machine.regs[i];
    fault.registers[13] = machine.regs[29];
    fault.registers[14] = machine.regs[30];
    fault.registers[15] = machine.sp;
#endif
    char *text = fault.reason;
    size_t size = sizeof fault.reason;
    if (signal == SIGABRT && info->si_pid == getpid()) snprintf(text, size, "aborted");
    else if (info->si_code <= 0) snprintf(text, size, "%s sent by process %d", sigabbrev_np(signal), (int)info->si_pid);
    else if (signal == SIGILL) snprintf(text, size, "illegal instruction at host address %p", info->si_addr);
    else if (signal == SIGFPE) snprintf(text, size, "arithmetic exception at host address %p", info->si_addr);
    else {
#if defined(__x86_64__)
        uint64_t error = gregs[REG_ERR];
        fault.access = error & 16 ? "jump to" : error & 2 ? "write to" : "read from";
        uint64_t sp = gregs[REG_RSP];
        if (fault.address - sp + 0x10000 < 0x20000)
            snprintf(text, size, "host stack overflow (%s %p)", fault.access, info->si_addr);
#elif defined(__aarch64__)
        if (fault.address - context->uc_mcontext.sp + 0x10000 < 0x20000)
            snprintf(text, size, "host stack overflow (%s %p)", fault.access, info->si_addr);
#endif
    }
}

void on_signal(int signal, siginfo_t *info, void *context) {
    Fault fault;
    describe(fault, signal, info, (const ucontext_t *)context);
    g_on_fault(fault);
}

void on_quit(int) { g_on_dump(); }

} // namespace

void install_crash_handlers(void (*on_fault)(const Fault &), void (*on_dump)()) {
    g_on_fault = on_fault;
    g_on_dump = on_dump;
    // backtrace loads libgcc on its first call, which must not happen in a signal handler.
    void *frame;
    ::backtrace(&frame, 1);
    crash_thread_init();
    struct sigaction action{};
    action.sa_sigaction = on_signal;
    // Without SA_NODEFER a fault while writing the report would kill the process silently.
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    for (int signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) sigaction(signal, &action, nullptr);
    struct sigaction quit{};
    quit.sa_handler = on_quit;
    quit.sa_flags = SA_ONSTACK | SA_RESTART;
    sigaction(SIGQUIT, &quit, nullptr);
}

void crash_thread_init() {
    static thread_local struct SignalStack {
        void *base = nullptr;
        ~SignalStack() {
            if (!base) return;
            stack_t disable{};
            disable.ss_flags = SS_DISABLE;
            sigaltstack(&disable, nullptr);
            munmap(base, kSignalStackSize);
        }
    } stack;
    if (stack.base) return;
    void *base = mmap(nullptr, kSignalStackSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) return;
    stack.base = base;
    stack_t alternate{};
    alternate.ss_sp = base;
    alternate.ss_size = kSignalStackSize;
    sigaltstack(&alternate, nullptr);
}

int backtrace(void **frames, int count) { return ::backtrace(frames, count); }

void exit_after(unsigned seconds) { alarm(seconds); }

void park() {
    for (;;) pause();
}

void exit_now(int status) { _exit(status); }

} // namespace platform
#endif
