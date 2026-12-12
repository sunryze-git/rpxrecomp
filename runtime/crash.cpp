// Crash reports: what failed, where in guest and host code, and what each guest thread was doing.
// A summary goes to stderr and the full report to a file. SIGQUIT (Ctrl+\) writes a report of a
// running program, for hangs, and lets it continue.
#include "runtime.h"
#include "kernel.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

const char *thread_label();

namespace {

constexpr size_t kSignalStackSize = 256 << 10;
constexpr int kStderr = 1, kFile = 2, kBoth = kStderr | kFile;

// The thread writing a report, or 0. A second thread that crashes meanwhile waits for the first
// to finish and exit.
std::atomic<pid_t> g_reporter{0};
int g_file = -1;
char g_line[4096];

void emit(int targets, const char *format, ...) __attribute__((format(printf, 2, 3)));
void emit(int targets, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int length = vsnprintf(g_line, sizeof g_line, format, args);
    va_end(args);
    size_t size = std::min((size_t)std::max(length, 0), sizeof g_line - 1);
    if (targets & kStderr) (void)!write(STDERR_FILENO, g_line, size);
    if ((targets & kFile) && g_file >= 0) (void)!write(g_file, g_line, size);
}

// Reads guest memory without faulting when it is not mapped.
bool read32(const Process &process, uint32_t addr, uint32_t &value) {
    iovec local{&value, 4}, remote{process.mem + addr, 4};
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != 4) return false;
    value = __builtin_bswap32(value);
    return true;
}

// "02010084 (set fn_02010000+0x84)" for an address in recompiled code.
const char *guest_location(const Process &process, uint32_t addr) {
    static char text[128];
    const RecompBundle &bundle = *process.bundle;
    const char *module = nullptr;
    for (uint32_t i = 0; i < bundle.section_count; i++) {
        const RecompSection &section = bundle.sections[i];
        if (addr >= section.addr && addr - section.addr < section.size) module = bundle.modules[section.module].name;
    }
    bool stub;
    if (const char *name = hle_name(addr, stub)) {
        snprintf(text, sizeof text, "%08X (%s %s)", addr, stub ? "unimplemented" : "host", name);
        return text;
    }
    uint32_t start = 0;
    if (addr - process.code_base < process.code_size)
        for (uint32_t index = (addr - process.code_base) / 4 + 1; index-- > 0;)
            if (process.code_table[index]) {
                start = process.code_base + index * 4;
                break;
            }
    if (start) snprintf(text, sizeof text, "%08X (%s fn_%08X+0x%X)", addr, module, start, addr - start);
    else if (module) snprintf(text, sizeof text, "%08X (%s)", addr, module);
    else snprintf(text, sizeof text, "%08X", addr);
    return text;
}

// Walks the guest stack's back chain. Each frame's caller saved its return address at 4(frame).
// Registers are as of the thread's last call into the runtime, since translated code keeps some
// in host registers in between.
void guest_stack(int targets, const Process &process, const PPCContext &ctx, const char *indent) {
    emit(targets, "%slr  %s\n", indent, guest_location(process, ctx.lr));
    uint32_t frame = ctx.r[1], previous = ctx.lr;
    for (int depth = 0; depth < 64; depth++) {
        uint32_t next, lr;
        if (!read32(process, frame, next) || next <= frame || next - frame > 0x100000) break;
        if (!read32(process, next + 4, lr) || !lr) break;
        if (lr != previous) emit(targets, "%s#%-2d %s\n", indent, depth, guest_location(process, lr));
        previous = lr;
        frame = next;
    }
}

// The recompiled function that holds pc, when pc is in a program's shared object, whose function
// symbols are hidden: the one that starts closest below it.
const RecompFunc *guest_function_at(void *pc, const Dl_info &info) {
    for (const Process *process : processes()) {
        Dl_info program{};
        if (!dladdr(process->bundle, &program) || program.dli_fbase != info.dli_fbase) continue;
        const RecompFunc *best = nullptr;
        for (uint32_t i = 0; i < process->bundle->func_count; i++) {
            const RecompFunc &function = process->bundle->funcs[i];
            if ((void *)function.fn <= pc && (!best || function.fn > best->fn)) best = &function;
        }
        return best;
    }
    return nullptr;
}

const char *host_location(void *pc) {
    static char text[192];
    Dl_info info{};
    if (!dladdr(pc, &info)) snprintf(text, sizeof text, "%p", pc);
    else if (info.dli_sname)
        snprintf(text, sizeof text, "%p (%s+0x%lX)", pc, info.dli_sname, (unsigned long)((char *)pc - (char *)info.dli_saddr));
    else if (const RecompFunc *function = guest_function_at(pc, info))
        snprintf(text, sizeof text, "%p (%s fn_%08X+0x%lX)", pc, info.dli_fname, function->addr,
                 (unsigned long)((char *)pc - (char *)function->fn));
    else
        snprintf(text, sizeof text, "%p (%s+0x%lX)", pc, info.dli_fname, (unsigned long)((char *)pc - (char *)info.dli_fbase));
    return text;
}

// The host stack from the frame at pc, when it is on the stack, which skips the signal handler.
void host_stack(int targets, void *pc) {
    void *frames[64];
    int count = backtrace(frames, 64), first = 0;
    for (int i = 0; i < count; i++)
        if (frames[i] == pc) first = i;
    for (int i = first; i < count; i++) emit(targets, "  %s\n", host_location(frames[i]));
}

void guest_registers(const Process &process, const PPCContext &ctx) {
    for (int i = 0; i < 32; i += 4)
        emit(kFile, "  r%-2d %08X  r%-2d %08X  r%-2d %08X  r%-2d %08X\n", i, ctx.r[i], i + 1, ctx.r[i + 1], i + 2,
             ctx.r[i + 2], i + 3, ctx.r[i + 3]);
    emit(kFile, "  cr  %X%X%X%X%X%X%X%X  xer so=%u ov=%u ca=%u\n", ctx.cr[0], ctx.cr[1], ctx.cr[2], ctx.cr[3],
         ctx.cr[4], ctx.cr[5], ctx.cr[6], ctx.cr[7], ctx.so, ctx.ov, ctx.ca);
    emit(kFile, "  lr  %s\n", guest_location(process, ctx.lr));
    emit(kFile, "  ctr %s\n", guest_location(process, ctx.ctr));
    for (int i = 0; i < 32; i += 2)
        emit(kFile, "  f%-2d %-14g %-14g  f%-2d %-14g %-14g\n", i, ctx.f[i], ctx.p1[i], i + 1, ctx.f[i + 1],
             ctx.p1[i + 1]);
    emit(kFile, "  fpscr %08X  core %u\n", ctx.fpscr, ctx.core);
}

// Reads up to size bytes of guest memory, stopping at the first unmapped page.
size_t read_bytes(const Process &process, uint32_t addr, uint8_t *out, size_t size) {
    size_t done = 0;
    while (done < size) {
        size_t chunk = std::min<size_t>(size - done, 0x1000 - (addr + done) % 0x1000);
        iovec local{out + done, chunk}, remote{process.mem + addr + done, chunk};
        if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)chunk) break;
        done += chunk;
    }
    return done;
}

// What the registers point at, with the stack: an assert's file, message and arguments are
// strings or structures the registers address.
void guest_memory(const Process &process, const PPCContext &ctx) {
    constexpr size_t kBytes = 64, kStack = 256;
    uint8_t bytes[kStack];
    auto dump = [&](const char *name, uint32_t addr, size_t size) {
        size_t count = read_bytes(process, addr, bytes, size);
        if (!count) return;
        emit(kFile, "  %s -> %08X\n", name, addr);
        for (size_t row = 0; row < count; row += 16) {
            emit(kFile, "    %08X ", addr + (uint32_t)row);
            char text[17] = "";
            for (size_t i = 0; i < 16; i++) {
                if (row + i < count) {
                    emit(kFile, " %02X", bytes[row + i]);
                    text[i] = bytes[row + i] >= 0x20 && bytes[row + i] < 0x7F ? (char)bytes[row + i] : '.';
                } else emit(kFile, "   ");
            }
            emit(kFile, "  %s\n", text);
        }
    };
    emit(kFile, "\nguest memory at registers:\n");
    dump("stack r1", ctx.r[1], kStack);
    for (int i = 0; i < 32; i++) {
        if (i == 1 || ctx.r[i] < 0x10000) continue;
        bool seen = false;
        for (int j = 0; j < i; j++) seen |= ctx.r[j] == ctx.r[i];
        char name[8];
        snprintf(name, sizeof name, "r%d", i);
        if (!seen) dump(name, ctx.r[i], kBytes);
    }
}

void recent_imports(const GuestThread &thread, uint32_t count, const char *indent) {
    count = std::min({count, thread.import_calls, GuestThread::kRecentImports});
    for (uint32_t n = thread.import_calls - count; n != thread.import_calls; n++) {
        const GuestThread::ImportCall &call = thread.recent_imports[n % GuestThread::kRecentImports];
        const RecompImport &import = thread.process->bundle->imports[call.index];
        emit(kFile, "%s%s::%s(%08X, %08X, %08X, %08X) from %s\n", indent, import.lib, import.name, call.args[0],
             call.args[1], call.args[2], call.args[3], guest_location(*thread.process, call.lr));
    }
}

// One of coreinit's OSThreads: its name (+0x5C0), state (+0x324), attributes (+0x325), priority
// (+0x330), and the stack of the context it was switched out with (+0), which is stale for a
// running thread.
void coreinit_thread(const Process &process, uint32_t thread) {
    uint32_t name = 0, state = 0, priority = 0, sp = 0, resume = 0;
    read32(process, thread + 0x5C0, name);
    read32(process, thread + 0x324, state);
    read32(process, thread + 0x330, priority);
    read32(process, thread + 0x0C, sp);
    read32(process, thread + 0x98, resume);
    char text[64] = "";
    for (uint32_t i = 0, word = 0; name && i < sizeof text - 1; i++) {
        if (i % 4 == 0 && !read32(process, name + i, word)) break;
        text[i] = (char)(word >> (24 - i % 4 * 8));
        if (!text[i]) break;
    }
    emit(kFile, "\n  %s  OSThread %08X  state %u  priority %d  attributes %02X\n", text[0] ? text : "(unnamed)", thread,
         state >> 24, (int32_t)priority, state >> 16 & 0xFF);
    emit(kFile, "    pc  %s\n", guest_location(process, resume));
    uint32_t frame = sp, previous = resume;
    for (int depth = 0; depth < 32; depth++) {
        uint32_t next, lr;
        if (!read32(process, frame, next) || next <= frame || next - frame > 0x100000) break;
        if (!read32(process, next + 4, lr) || !lr) break;
        if (lr != previous) emit(kFile, "    #%-2d %s\n", depth, guest_location(process, lr));
        previous = lr;
        frame = next;
    }
}

// A process on the recompiled coreinit keeps its threads in coreinit's active list: head and tail
// at 0x100567F8, next and previous links at +0x38C. coreinit's data moves into the program as one
// block, so the KernelNotify link (0x10098CC8 in coreinit) gives the list's address. When the walk
// from the head breaks off, the rest comes from the tail.
void coreinit_threads(const Process &process) {
    const RecompBundle &bundle = *process.bundle;
    uint32_t notify = 0;
    for (uint32_t i = 0; i < bundle.link_count; i++)
        if (strcmp(bundle.links[i].name, "KernelNotify") == 0) notify = bundle.links[i].addr;
    if (!notify) return;
    emit(kFile, "\ncoreinit threads of UPID %u:\n", process.upid);
    uint32_t list = 0x100567F8 + (notify - 0x10098CC8), head = 0, tail = 0;
    if (!read32(process, list, head) || !read32(process, list + 4, tail)) return;
    constexpr int kMaxThreads = 256;
    uint32_t seen[kMaxThreads], count = 0, last = 0;
    for (uint32_t thread = head; thread && count < kMaxThreads;) {
        coreinit_thread(process, thread);
        seen[count++] = last = thread;
        if (!read32(process, thread + 0x38C, thread)) break;
    }
    if (last == tail) return;
    emit(kFile, "\n  the list breaks off after %08X; from the tail:\n", last);
    for (uint32_t thread = tail; thread && count < kMaxThreads;) {
        if (std::find(seen, seen + count, thread) != seen + count) break;
        coreinit_thread(process, thread);
        seen[count++] = thread;
        if (!read32(process, thread + 0x390, thread)) break;
    }
}

void thread_entry(GuestThread *thread, const char *state) {
    emit(kFile, "\n  %s  OSThread %08X  entry %08X  %s\n", thread->name.empty() ? "(unnamed)" : thread->name.c_str(),
         thread->addr, thread->entry, state);
    if (!thread->started || thread->finished) return;
    guest_stack(kFile, *thread->process, thread->ctx, "    ");
    if (thread->import_calls) {
        emit(kFile, "    last imports:\n");
        recent_imports(*thread, 3, "      ");
    }
}

// Opens recomp-<kind>-<time>-<pid>.txt in the cached output directory (signal-safe).
char g_crash_dir[384] = ".";

void open_file(const char *kind, const char *stamp) {
    char name[512];
    snprintf(name, sizeof name, "%s/recomp-%s-%s-%d.txt", g_crash_dir, kind, stamp, (int)getpid());
    g_file = open(name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (g_file < 0) emit(kStderr, "cannot write the report to %s: %s\n", name, strerror(errno));
    else emit(kStderr, "report: %s\n", name);
}

bool begin_report() {
    pid_t self = (pid_t)syscall(SYS_gettid), none = 0;
    if (g_reporter.compare_exchange_strong(none, self)) return true;
    if (none == self) {
        emit(kStderr, "\nfault while writing the crash report\n");
        _exit(70);
    }
    for (;;) pause();
}

// The report for this thread. Faults also pass the host state at the fault.
void write_report(const char *kind, const char *reason, const ucontext_t *context) {
    time_t now = time(nullptr);
    tm local;
    localtime_r(&now, &local);
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &local);
    emit(kStderr, "\n");
    open_file(strcmp(kind, "dump") == 0 ? "dump" : "crash", stamp);
    emit(kBoth, "%s [%s]: %s\n", kind, thread_label(), reason);
    if (tls_process) emit(kFile, "title %016llX, ", (unsigned long long)title_id());
    emit(kFile, "pid %d, %s\n", (int)getpid(), stamp);

    void *pc = nullptr;
    if (context) {
#if defined(__x86_64__)
        const greg_t *gregs = context->uc_mcontext.gregs;
        pc = (void *)gregs[REG_RIP];
        emit(kBoth, "host pc %s\n", host_location(pc));
        static const char *const names[] = {"r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15",
                                            "rdi", "rsi", "rbp", "rbx", "rdx", "rax", "rcx", "rsp"};
        emit(kFile, "host registers:\n");
        for (int i = 0; i < 16; i += 4)
            emit(kFile, "  %-3s %016llX  %-3s %016llX  %-3s %016llX  %-3s %016llX\n", names[i],
                 (unsigned long long)gregs[i], names[i + 1], (unsigned long long)gregs[i + 1], names[i + 2],
                 (unsigned long long)gregs[i + 2], names[i + 3], (unsigned long long)gregs[i + 3]);
#endif
    }

    GuestThread *thread = current_thread();
    const PPCContext *ctx = thread ? &thread->ctx : kernel::running_context();
    const Process *process = thread ? thread->process : tls_process;
    if (process && ctx) {
        emit(kBoth, "guest call stack:\n");
        guest_stack(kBoth, *process, *ctx, "  ");
    }
    emit(kBoth, "host call stack:\n");
    host_stack(kBoth, pc);
    if (process && ctx) {
        emit(kFile, "\nguest registers (as of the last call into the runtime):\n");
        guest_registers(*process, *ctx);
        guest_memory(*process, *ctx);
    }
    if (thread) {
        emit(kFile, "\nlast imports called, oldest first:\n");
        recent_imports(*thread, GuestThread::kRecentImports, "  ");
    }
    emit(kFile, "\nthreads:\n");
    threads_for_each(thread_entry);
    for (const Process *process : processes())
        if (process->mem) coreinit_threads(*process);
    if (g_file >= 0) {
        close(g_file);
        g_file = -1;
    }
}

const char *fault_reason(int signal, const siginfo_t *info, const ucontext_t *context) {
    static char text[160];
    uint64_t address = (uint64_t)info->si_addr;
    if (info->si_code <= 0)
        snprintf(text, sizeof text, "%s sent by process %d", sigabbrev_np(signal), (int)info->si_pid);
    else if (signal == SIGILL) snprintf(text, sizeof text, "illegal instruction at host address %p", info->si_addr);
    else if (signal == SIGFPE) snprintf(text, sizeof text, "arithmetic exception at host address %p", info->si_addr);
    else if (signal == SIGABRT) snprintf(text, sizeof text, "aborted");
    else {
        const char *access = "access to";
#if defined(__x86_64__)
        uint64_t error = context->uc_mcontext.gregs[REG_ERR];
        access = error & 16 ? "jump to" : error & 2 ? "write to" : "read from";
        uint64_t sp = context->uc_mcontext.gregs[REG_RSP];
        if (address - sp + 0x10000 < 0x20000) {
            snprintf(text, sizeof text, "host stack overflow (%s %p)", access, info->si_addr);
            return text;
        }
#endif
        snprintf(text, sizeof text, "%s host address %p", access, info->si_addr);
        for (const Process *process : processes())
            if (process->mem && address - (uint64_t)process->mem < (1ull << 32))
                snprintf(text, sizeof text, "%s guest address %08llX, which is not mapped", access,
                         (unsigned long long)(address - (uint64_t)process->mem));
    }
    return text;
}

void on_fault(int signal, siginfo_t *info, void *context) {
    begin_report();
    // A report that hangs (in malloc, say, if the fault was inside it) still ends.
    alarm(10);
    const ucontext_t *ucontext = (const ucontext_t *)context;
    write_report("crash", fault_reason(signal, info, ucontext), ucontext);
    _exit(128 + signal);
}

void on_quit(int) {
    begin_report();
    write_report("dump", "requested with SIGQUIT", nullptr);
    emit(kStderr, "continuing\n");
    g_reporter = 0;
}

} // namespace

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

void crash_init() {
    std::string dir = default_output_dir();
    if (!dir.empty() && dir.size() < sizeof g_crash_dir) memcpy(g_crash_dir, dir.c_str(), dir.size() + 1);
    // backtrace loads libgcc on its first call, which must not happen in a signal handler.
    void *frame;
    backtrace(&frame, 1);
    crash_thread_init();
    struct sigaction action {};
    action.sa_sigaction = on_fault;
    // Without SA_NODEFER a fault while writing the report would kill the process silently.
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    for (int signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) sigaction(signal, &action, nullptr);
    struct sigaction quit {};
    quit.sa_handler = on_quit;
    quit.sa_flags = SA_ONSTACK | SA_RESTART;
    sigaction(SIGQUIT, &quit, nullptr);
}

void crash_report(const char *reason) {
    begin_report();
    write_report("fatal", reason, nullptr);
}
