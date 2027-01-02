// What the runtime needs from the host operating system: fixed guest address spaces, loading
// recompiled bundles, file and process details, timed waits and crash handling.
// platform_posix.cpp implements it for Linux and platform_win32.cpp for Windows.
#pragma once
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <system_error>
#include <vector>

namespace platform {

// Reserves size bytes at exactly `at`, inaccessible until committed, or returns null if any of it
// is taken.
uint8_t *reserve_fixed(uint64_t at, uint64_t size);
// Maps size bytes readable and writable at exactly `at`, or returns null if any of it is taken. Pages
// take memory when first touched.
uint8_t *map_fixed(uint64_t at, uint64_t size);
// Maps size bytes readable and writable anywhere, or returns null. Pages take memory when first touched.
uint8_t *map(uint64_t size);
// The pages that hold any of [at, at + size).
struct PageRange {
    uint64_t begin, end;
};
constexpr PageRange covering_pages(uint64_t at, uint64_t size, uint64_t page_size) {
    const uint64_t begin = at & ~(page_size - 1);
    return {begin, size ? (at + size + page_size - 1) & ~(page_size - 1) : begin};
}
// Makes every host page that holds any of the reserved range readable and writable. Host pages can be
// larger than the guest's 4 KiB ones, so this can reach past the range on both sides.
bool commit(void *at, uint64_t size);
// Releases what reserve_fixed, map_fixed or map returned.
void unmap(void *at, uint64_t size);
// Copies size bytes that may not be mapped, without faulting.
bool read_memory(const void *at, void *out, size_t size);
// Readies untouched pages of map_fixed's or map's memory for a system call to read or write: on
// Windows a touch commits them, but a system call does not.
void prepare_access(void *at, uint64_t size);

inline std::atomic<uint64_t> g_staged_read_efaults{0};

inline uint64_t staged_read_efaults() { return g_staged_read_efaults.load(std::memory_order_relaxed); }
inline void note_staged_read_efault() { g_staged_read_efaults.fetch_add(1, std::memory_order_relaxed); }

inline uint8_t *staged_read_buffer(size_t bytes) {
    static thread_local std::vector<uint8_t> buf;
    if (buf.size() < bytes) buf.resize(bytes);
    return buf.data();
}

// Reads from fp into host memory and copies only the received bytes into dst via userspace memcpy,
// so write-protected guest pages take user-mode WP faults instead of kernel EFAULT and pages past
// EOF stay untouched.
inline size_t fread_staged(void *dst, size_t size, size_t count, FILE *fp) {
    if (!size || !count || !dst || !fp) return 0;
    if (count > SIZE_MAX / size) {
        errno = EOVERFLOW;
        return 0;
    }
    const size_t want_bytes = size * count;
    constexpr size_t kChunkBytes = 256u << 10;
    uint8_t *stage = staged_read_buffer(std::min(want_bytes, kChunkBytes));
    auto *out = static_cast<uint8_t *>(dst);
    size_t total_bytes = 0;
    while (total_bytes < want_bytes) {
        const size_t take = std::min(want_bytes - total_bytes, kChunkBytes);
        errno = 0;
        const size_t got = std::fread(stage, 1, take, fp);
        const int read_errno = errno;
        if (got) {
            std::memcpy(out, stage, got);
            out += got;
            total_bytes += got;
        }
        if (got < take) {
            if (std::ferror(fp)) {
                if (read_errno == EFAULT) note_staged_read_efault();
                errno = read_errno;
            }
            break;
        }
    }
    return total_bytes / size;
}
#ifdef _WIN32
// The addresses of the pages of reserve_fixed's memory in [at, at + size) written since the last call,
// which Windows watches. False for other memory.
bool take_written_pages(const void *at, uint64_t size, std::vector<uint64_t> &pages);
#endif

// Recompiled bundles: a shared object on Linux, a DLL on Windows.
extern const char kLibrarySuffix[];
// The library loaded with all its symbols bound, or null with library_error() saying why.
void *library_open(const std::string &path);
void *library_symbol(void *library, const char *name);
void library_close(void *library);
std::string library_error();
// The loaded library that holds an address: its file and base, and the nearest exported symbol
// below the address when one is known.
struct Location {
    const char *file = nullptr;
    void *base = nullptr;
    const char *symbol = nullptr;
    void *symbol_address = nullptr;
};
bool locate(const void *address, Location &out);

// The running program's file, or empty.
std::string executable_path();
#ifdef _WIN32
// Starts the program at path with arguments in place of this process, which ends. The new process
// waits until this one is gone, and with it the locks it holds. Returns only when it cannot start.
void exec(const std::string &path, char *const *arguments);
#endif
// The user's directory for each kind of file, under which rpxrecomp's go: $XDG_DATA_HOME,
// $XDG_STATE_HOME or $XDG_CACHE_HOME when absolute, else ~/.local/share, ~/.local/state or ~/.cache;
// %LOCALAPPDATA% for all three on Windows. Empty when there is none.
enum class UserDirectory { Data, State, Cache };
std::string user_directory(UserDirectory kind);
int process_id();
uint64_t thread_id();
// A file's modification time in nanoseconds.
int64_t modified_ns(const struct stat &info);
// Stats an entry of an open directory, whose path is dir_path.
int stat_entry(DIR *dir, const std::string &dir_path, const char *name, struct stat &info);
// Renames a file over an existing one.
bool replace_file(const char *from, const char *to);
// Removes a file or an empty directory, setting errno on failure as POSIX remove does.
bool remove_path(const char *path);
// Takes an exclusive lock on an open file without waiting. The error is operation_would_block only when
// something else holds the lock.
std::error_code lock_file(int fd);
// Writes a directory's entries to storage.
void sync_directory(const std::string &path);

// A condition variable whose timed waits take CLOCK_MONOTONIC deadlines.
void cond_init_monotonic(pthread_cond_t *cond);
int cond_wait_until(pthread_cond_t *cond, pthread_mutex_t *mutex, const timespec &deadline);
// Ends the calling thread's timed waits as close to their deadlines as the system can. Linux otherwise
// lets them run 50 us over to group wake-ups. Threads it starts later inherit this. Does nothing on Windows.
void set_precise_timers();

// Executable segment of a loaded bundle containing the given data symbol.
// Resolves loader metadata before the thread executes guest instructions.
bool bundle_code(const void *symbol, uintptr_t &begin, uintptr_t &end);

// Crash handling. A fault calls the handler on the faulting thread, which must not return.
struct Fault {
    // The exit status for it.
    int status = 0;
    // What happened, or empty for a memory access, which access and address describe.
    char reason[160] = "";
    const char *access = "access to";
    uint64_t address = 0;
    // The host state at the fault, if known. The registers are in register_names' order.
    void *pc = nullptr;
    const char *const *register_names = nullptr;
    uint64_t registers[16] = {};
    // The host call stack from pc, when the platform walks it from the fault's context.
    void *frames[64];
    int frame_count = 0;
};
void install_crash_handlers(void (*on_fault)(const Fault &), void (*on_dump)());
// Gives the calling thread what it needs to report its own stack overflow.
void crash_thread_init();
// The return addresses on the calling thread's stack, innermost first.
int backtrace(void **frames, int count);
// Ends the process at once if it is still running after the given time.
void exit_after(unsigned seconds);
// Blocks the calling thread for good.
[[noreturn]] void park();
[[noreturn]] void exit_now(int status);

} // namespace platform

#ifdef _WIN32
// The POSIX calls the runtime makes that the Windows C runtime names differently or lacks.
#include <fcntl.h>
#include <io.h>
#define O_CLOEXEC O_NOINHERIT
inline int fsync(int fd) { return _commit(fd); }
inline int mkdir(const char *path, int) { return mkdir(path); }
inline time_t timegm(struct tm *time) { return _mkgmtime(time); }
int setenv(const char *name, const char *value, int overwrite);
int unsetenv(const char *name);
int pause();
#endif
