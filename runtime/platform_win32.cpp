// The platform layer on Windows.
#ifdef _WIN32
#include "platform.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace platform {

// Files open in binary mode, as on Linux, before any is opened. The toolchain's binmode.o is empty.
[[gnu::constructor(101)]] void open_files_binary() { _set_fmode(_O_BINARY); }

// The texture tracker asks which pages of guest memory were written (take_written_pages).
uint8_t *reserve_fixed(uint64_t at, uint64_t size) {
    return (uint8_t *)VirtualAlloc((void *)at, size, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_NOACCESS);
}

namespace {

// map_fixed and map reserve their memory and commit it a chunk at a time when first touched, as
// MAP_NORESERVE leaves it to the first touch on Linux, so a 4 GiB window counts against the commit
// limit only as far as it is used. A free slot has end 0.
struct LazyRange {
    std::atomic<uint64_t> begin{0}, end{0};
};
LazyRange g_lazy[8];
std::mutex g_lazy_lock;
constexpr uint64_t kCommitChunk = 64 << 10;

const LazyRange *lazy_range(uint64_t address) {
    for (const LazyRange &range : g_lazy)
        if (address < range.end.load(std::memory_order_acquire) &&
            address >= range.begin.load(std::memory_order_relaxed))
            return &range;
    return nullptr;
}

LONG WINAPI on_lazy_fault(EXCEPTION_POINTERS *pointers) {
    const EXCEPTION_RECORD &record = *pointers->ExceptionRecord;
    if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record.NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    uint64_t address = record.ExceptionInformation[1];
    const LazyRange *range = lazy_range(address);
    if (!range) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t chunk = address & ~(kCommitChunk - 1);
    uint64_t end = std::min(chunk + kCommitChunk, range->end.load(std::memory_order_relaxed));
    return end > chunk && VirtualAlloc((void *)chunk, end - chunk, MEM_COMMIT, PAGE_READWRITE)
               ? EXCEPTION_CONTINUE_EXECUTION
               : EXCEPTION_CONTINUE_SEARCH;
}

uint8_t *commit_all(uint8_t *base, uint64_t size) {
    if (VirtualAlloc(base, size, MEM_COMMIT, PAGE_READWRITE)) return base;
    VirtualFree(base, 0, MEM_RELEASE);
    return nullptr;
}

uint8_t *map_lazy(void *at, uint64_t size) {
    static const void *handler = AddVectoredExceptionHandler(1, on_lazy_fault);
    auto *base = (uint8_t *)VirtualAlloc(at, size, MEM_RESERVE, PAGE_NOACCESS);
    if (!base || !handler) return base ? commit_all(base, size) : nullptr;
    std::lock_guard lock(g_lazy_lock);
    for (LazyRange &range : g_lazy)
        if (!range.end.load(std::memory_order_relaxed)) {
            range.begin.store((uint64_t)base, std::memory_order_relaxed);
            range.end.store((uint64_t)base + size, std::memory_order_release);
            return base;
        }
    return commit_all(base, size);
}

} // namespace

uint8_t *map_fixed(uint64_t at, uint64_t size) { return map_lazy((void *)at, size); }

uint8_t *map(uint64_t size) { return map_lazy(nullptr, size); }

bool commit(void *at, uint64_t size) { return VirtualAlloc(at, size, MEM_COMMIT, PAGE_READWRITE) != nullptr; }

void prepare_access(void *at, uint64_t size) {
    const LazyRange *range = lazy_range((uint64_t)at);
    if (!range || !size) return;
    uint64_t start = (uint64_t)at & ~(kCommitChunk - 1);
    uint64_t end = std::min((uint64_t)at + size, range->end.load(std::memory_order_relaxed));
    VirtualAlloc((void *)start, end - start, MEM_COMMIT, PAGE_READWRITE);
}

bool take_written_pages(const void *at, uint64_t size, std::vector<uint64_t> &pages) {
    if (!size) {
        pages.clear();
        return true;
    }
    pages.resize((size + 0xFFF) >> 12);
    ULONG_PTR count = pages.size();
    ULONG page_size;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, (void *)at, size, (void **)pages.data(), &count, &page_size) != 0) {
        pages.clear();
        return false;
    }
    pages.resize(count);
    return true;
}

void unmap(void *at, uint64_t) {
    {
        std::lock_guard lock(g_lazy_lock);
        for (LazyRange &range : g_lazy)
            if (range.begin.load(std::memory_order_relaxed) == (uint64_t)at) {
                range.end.store(0, std::memory_order_release);
                range.begin.store(0, std::memory_order_relaxed);
            }
    }
    VirtualFree(at, 0, MEM_RELEASE);
}

bool read_memory(const void *at, void *out, size_t size) {
    // Untouched pages of a lazy range read as zeros, as on Linux.
    prepare_access(const_cast<void *>(at), size);
    SIZE_T done = 0;
    return ReadProcessMemory(GetCurrentProcess(), at, out, size, &done) && done == size;
}

const char kLibrarySuffix[] = ".dll";

void *library_open(const std::string &path) {
    // The bundle's own dependencies are found beside it.
    return LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

void *library_symbol(void *library, const char *name) { return (void *)GetProcAddress((HMODULE)library, name); }

void library_close(void *library) { FreeLibrary((HMODULE)library); }

std::string library_error() {
    DWORD error = GetLastError();
    char text[512];
    DWORD length = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0, text,
                                  sizeof text, nullptr);
    while (length && (text[length - 1] == '\n' || text[length - 1] == '\r')) length--;
    return length ? std::string(text, length) : "error " + std::to_string(error);
}

// Cafe exports runtime calls for bundles. Match an export to the frame's unwind entry so a
// private function is never reported under the name of an unrelated earlier export.
static void locate_export(const void *address, Location &out) {
    auto *image = static_cast<const uint8_t *>(out.base);
    const auto *dos = (const IMAGE_DOS_HEADER *)image;
    const auto *headers = (const IMAGE_NT_HEADERS *)(image + dos->e_lfanew);
    const auto &directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!directory.VirtualAddress) return;
    const auto *exports = (const IMAGE_EXPORT_DIRECTORY *)(image + directory.VirtualAddress);
    const auto *functions = (const DWORD *)(image + exports->AddressOfFunctions);
    const auto *names = (const DWORD *)(image + exports->AddressOfNames);
    const auto *ordinals = (const WORD *)(image + exports->AddressOfNameOrdinals);
    DWORD64 base;
    const auto *entry = RtlLookupFunctionEntry((DWORD64)address, &base, nullptr);
    const auto start = entry ? entry->BeginAddress : (DWORD)((const uint8_t *)address - image);
    for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
        if (functions[ordinals[i]] != start) continue;
        out.symbol = (const char *)(image + names[i]);
        out.symbol_address = (void *)(image + start);
        return;
    }
}

bool bundle_code(const void *symbol, uintptr_t &begin, uintptr_t &end) {
    HMODULE module;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (const char *)symbol, &module) ||
        module == GetModuleHandleW(nullptr))
        return false;
    const auto base = uintptr_t(module);
    auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    auto *section = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (!(section[i].Characteristics & IMAGE_SCN_CNT_CODE)) continue;
        if (!(section[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        begin = base + section[i].VirtualAddress;
        end = begin + section[i].Misc.VirtualSize;
        return true;
    }
    return false;
}

bool locate(const void *address, Location &out) {
    HMODULE module;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (const char *)address, &module))
        return false;
    // Callers keep the name while locating other addresses, so each module keeps its own.
    struct Name {
        HMODULE module;
        char file[MAX_PATH];
    };
    static thread_local Name names[16];
    static thread_local unsigned next;
    Name *name = nullptr;
    for (Name &entry : names)
        if (entry.module == module) name = &entry;
    if (!name) {
        name = &names[next++ % 16];
        name->module = module;
        if (!GetModuleFileNameA(module, name->file, sizeof name->file)) name->file[0] = '\0';
        for (char *c = name->file; *c; c++)
            if (*c == '\\') *c = '/';
    }
    out = {name->file, (void *)module, nullptr, nullptr};
    if (module == GetModuleHandleW(nullptr)) locate_export(address, out);
    return true;
}

std::string user_directory(UserDirectory) {
    const char *local = getenv("LOCALAPPDATA");
    if (!local || !std::filesystem::path(local).is_absolute()) return {};
    std::string path = local;
    for (char &c : path)
        if (c == '\\') c = '/';
    return path;
}

std::string executable_path() {
    std::string path(MAX_PATH, '\0');
    for (;;) {
        DWORD n = GetModuleFileNameA(nullptr, path.data(), (DWORD)path.size());
        if (!n) return {};
        if (n < path.size()) {
            path.resize(n);
            for (char &c : path)
                if (c == '\\') c = '/';
            return path;
        }
        path.resize(path.size() * 2);
    }
}

namespace {
constexpr char kReplacedProcess[] = "RECOMP_REPLACED_PROCESS";

// An argument as the C runtime splits a command line.
std::string quote_argument(const char *argument) {
    if (*argument && !strpbrk(argument, " \t\n\v\"")) return argument;
    std::string quoted = "\"";
    size_t slashes = 0;
    for (const char *c = argument;; ++c) {
        if (*c == '\\') {
            ++slashes;
            continue;
        }
        if (!*c) {
            quoted.append(slashes * 2, '\\');
            return quoted + '"';
        }
        quoted.append(*c == '"' ? slashes * 2 + 1 : slashes, '\\');
        quoted += *c;
        slashes = 0;
    }
}

// Set in a process exec started, whose predecessor's file locks may outlast it briefly.
bool g_replaced;

// A process exec started waits for the one it replaces.
[[gnu::constructor]] void wait_for_replaced_process() {
    const char *value = getenv(kReplacedProcess);
    if (!value) return;
    g_replaced = true;
    const HANDLE process = (HANDLE)(uintptr_t)strtoull(value, nullptr, 10);
    unsetenv(kReplacedProcess);
    WaitForSingleObject(process, INFINITE);
    CloseHandle(process);
}
} // namespace

void exec(const std::string &path, char *const *arguments) {
    std::string command;
    for (char *const *argument = arguments; *argument; ++argument)
        command += (command.empty() ? "" : " ") + quote_argument(*argument);
    HANDLE self;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &self, SYNCHRONIZE, TRUE, 0))
        return;
    // The new process inherits only its standard handles and the handle to wait on.
    STARTUPINFOEXA startup{};
    startup.StartupInfo.cb = sizeof startup;
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.StartupInfo.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    startup.StartupInfo.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    std::vector<HANDLE> inherited{self};
    for (HANDLE handle : {startup.StartupInfo.hStdInput, startup.StartupInfo.hStdOutput, startup.StartupInfo.hStdError})
        if (handle && handle != INVALID_HANDLE_VALUE &&
            std::find(inherited.begin(), inherited.end(), handle) == inherited.end() &&
            SetHandleInformation(handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
            inherited.push_back(handle);
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> attributes(size);
    startup.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attributes.data();
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) {
        CloseHandle(self);
        return;
    }
    setenv(kReplacedProcess, std::to_string((uintptr_t)self).c_str(), 1);
    PROCESS_INFORMATION started;
    const bool ok = UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                              inherited.data(), inherited.size() * sizeof(HANDLE), nullptr, nullptr) &&
                    CreateProcessA(path.c_str(), command.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT,
                                   nullptr, nullptr, &startup.StartupInfo, &started);
    unsetenv(kReplacedProcess);
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    CloseHandle(self);
    if (!ok) return;
    CloseHandle(started.hProcess);
    CloseHandle(started.hThread);
    exit_now(0);
}

int process_id() { return (int)GetCurrentProcessId(); }

uint64_t thread_id() { return GetCurrentThreadId(); }

int64_t modified_ns(const struct stat &info) { return (int64_t)info.st_mtime * 1000000000; }

int stat_entry(DIR *, const std::string &dir_path, const char *name, struct stat &info) {
    return stat((dir_path + "/" + name).c_str(), &info);
}

bool replace_file(const char *from, const char *to) { return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING); }

// The C runtime's remove takes only files.
bool remove_path(const char *path) {
    if (::remove(path) == 0) return true;
    const int error = errno;
    struct stat info;
    if (error == EACCES && stat(path, &info) == 0 && S_ISDIR(info.st_mode)) return rmdir(path) == 0;
    errno = error;
    return false;
}

// Windows releases an ended process's locks "depending on available system resources", so a process
// exec started tries a while for the lock its predecessor held.
std::error_code lock_file(int fd) {
    for (int tries = 1;; ++tries) {
        OVERLAPPED at{};
        if (LockFileEx((HANDLE)_get_osfhandle(fd), LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &at))
            return {};
        const DWORD error = GetLastError();
        if (error != ERROR_LOCK_VIOLATION) return {int(error), std::system_category()};
        if (!g_replaced || tries == 40) return std::make_error_code(std::errc::operation_would_block);
        Sleep(50);
    }
}

// NTFS journals directory entries; there is nothing to flush.
void sync_directory(const std::string &) {}

void cond_init_monotonic(pthread_cond_t *cond) { pthread_cond_init(cond, nullptr); }

// winpthreads times absolute waits on the wall clock, so wait for the time left instead.
int cond_wait_until(pthread_cond_t *cond, pthread_mutex_t *mutex, const timespec &deadline) {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t left = (int64_t)(deadline.tv_sec - now.tv_sec) * 1000000000 + (deadline.tv_nsec - now.tv_nsec);
    if (left <= 0) return ETIMEDOUT;
    timespec wait{(time_t)(left / 1000000000), (long)(left % 1000000000)};
    return pthread_cond_timedwait_relative_np(cond, mutex, &wait);
}

void set_precise_timers() {}

namespace {

void (*g_on_fault)(const Fault &);
void (*g_on_dump)();
HANDLE g_report_started;
unsigned g_report_seconds;

// The return addresses from the context's frame outwards, by the unwind tables.
int unwind(CONTEXT context, void **frames, int count) {
    int n = 0;
    while (n < count && context.Rip) {
        frames[n++] = (void *)context.Rip;
        DWORD64 base;
        RUNTIME_FUNCTION *function = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
        if (!function) {
            // A leaf function: the return address is on top of the stack.
            context.Rip = *(DWORD64 *)context.Rsp;
            context.Rsp += 8;
            continue;
        }
        void *handler_data;
        DWORD64 establisher;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handler_data, &establisher,
                         nullptr);
    }
    return n;
}

void describe(Fault &fault, const EXCEPTION_RECORD &record, const CONTEXT &context) {
    static const char *const names[] = {"r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15",
                                        "rdi", "rsi", "rbp", "rbx", "rdx", "rax", "rcx", "rsp"};
    const DWORD64 values[] = {context.R8,  context.R9,  context.R10, context.R11, context.R12, context.R13,
                              context.R14, context.R15, context.Rdi, context.Rsi, context.Rbp, context.Rbx,
                              context.Rdx, context.Rax, context.Rcx, context.Rsp};
    fault.status = (int)record.ExceptionCode;
    fault.pc = record.ExceptionAddress;
    fault.register_names = names;
    for (int i = 0; i < 16; i++) fault.registers[i] = values[i];
    fault.frame_count = unwind(context, fault.frames, 64);
    char *text = fault.reason;
    size_t size = sizeof fault.reason;
    switch (record.ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR: {
        ULONG_PTR kind = record.ExceptionInformation[0];
        fault.access = kind == 8 ? "jump to" : kind == 1 ? "write to" : "read from";
        fault.address = record.ExceptionInformation[1];
        if (fault.address - context.Rsp + 0x10000 < 0x20000)
            snprintf(text, size, "host stack overflow (%s %p)", fault.access, (void *)fault.address);
        break;
    }
    case EXCEPTION_STACK_OVERFLOW: snprintf(text, size, "host stack overflow"); break;
    case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION:
        snprintf(text, size, "illegal instruction at host address %p", record.ExceptionAddress);
        break;
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_INT_OVERFLOW:
    case EXCEPTION_FLT_DIVIDE_BY_ZERO:
    case EXCEPTION_FLT_INVALID_OPERATION:
    case EXCEPTION_FLT_OVERFLOW:
    case EXCEPTION_FLT_UNDERFLOW:
    case EXCEPTION_FLT_INEXACT_RESULT:
        snprintf(text, size, "arithmetic exception at host address %p", record.ExceptionAddress);
        break;
    default: snprintf(text, size, "exception %08lX at host address %p", record.ExceptionCode, record.ExceptionAddress);
    }
}

// Only exceptions nothing else handles: drivers and C++ use structured exceptions of their own.
LONG WINAPI on_exception(EXCEPTION_POINTERS *pointers) {
    Fault fault;
    describe(fault, *pointers->ExceptionRecord, *pointers->ContextRecord);
    g_on_fault(fault);
    return EXCEPTION_EXECUTE_HANDLER;
}

void on_abort(int) {
    Fault fault;
    fault.status = 128 + SIGABRT;
    snprintf(fault.reason, sizeof fault.reason, "aborted");
    g_on_fault(fault);
}

// Ctrl+Break stands in for SIGQUIT. The handler runs on a thread of its own.
BOOL WINAPI on_console(DWORD event) {
    if (event != CTRL_BREAK_EVENT) return FALSE;
    g_on_dump();
    return TRUE;
}

} // namespace

void install_crash_handlers(void (*on_fault)(const Fault &), void (*on_dump)()) {
    g_on_fault = on_fault;
    g_on_dump = on_dump;
    crash_thread_init();
    // The watchdog for exit_after starts now: a fault may come while another thread holds the loader
    // lock, which starting a thread waits for.
    g_report_started = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    CreateThread(
        nullptr, 0,
        [](void *) -> DWORD {
            WaitForSingleObject(g_report_started, INFINITE);
            Sleep(g_report_seconds * 1000);
            TerminateProcess(GetCurrentProcess(), 128 + 14); // as SIGALRM ends it on Linux
            return 0;
        },
        nullptr, 0, nullptr);
    SetUnhandledExceptionFilter(on_exception);
    signal(SIGABRT, on_abort);
    SetConsoleCtrlHandler(on_console, TRUE);
}

// Room on the stack to report its own overflow.
void crash_thread_init() {
    ULONG guarantee = 64 << 10;
    SetThreadStackGuarantee(&guarantee);
}

int backtrace(void **frames, int count) { return RtlCaptureStackBackTrace(0, (DWORD)count, frames, nullptr); }

void exit_after(unsigned seconds) {
    g_report_seconds = seconds;
    SetEvent(g_report_started);
}

void park() {
    for (;;) Sleep(INFINITE);
}

// Other threads may hold the loader lock or the heap's, which ExitProcess would wait for.
void exit_now(int status) {
    TerminateProcess(GetCurrentProcess(), (UINT)status);
    for (;;) Sleep(INFINITE);
}

} // namespace platform

int setenv(const char *name, const char *value, int overwrite) {
    if (!overwrite && getenv(name)) return 0;
    return _putenv_s(name, value) ? -1 : 0;
}

int unsetenv(const char *name) { return _putenv_s(name, "") ? -1 : 0; }

int pause() {
    Sleep(INFINITE);
    return -1;
}
#endif
