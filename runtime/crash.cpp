// Crash reports: what failed, where in guest and host code, and what each guest thread was doing.
// A summary goes to stderr and the full report to a file. SIGQUIT (Ctrl+\, Ctrl+Break on Windows)
// writes a report of a running program, for hangs, and lets it continue.
#include "guest_fault.h"
#include "kernel.h"
#include "platform.h"
#include "runtime.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <fcntl.h>
#include <unistd.h>

const char *thread_label();

namespace {

constexpr int kStderr = 1, kFile = 2, kBoth = kStderr | kFile;

// The thread writing a report, or 0. A second thread that crashes meanwhile waits for the first
// to finish and exit.
std::atomic<uint64_t> g_reporter{0};
thread_local int g_file = -1;
thread_local char g_line[4096];
thread_local char g_path[512];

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
    if (!platform::read_memory(process.mem + addr, &value, 4)) return false;
    value = __builtin_bswap32(value);
    return true;
}

// "02010084 (set fn_02010000+0x84)" for an address in recompiled code.
const char *guest_location(const Process &process, uint32_t addr) {
    static thread_local char text[128];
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

// Walks a guest stack's back chain. Each frame's caller saved its return address at 4(frame).
void back_chain(int targets, const Process &process, uint32_t frame, uint32_t previous, int limit, const char *indent) {
    for (int depth = 0; depth < limit; depth++) {
        uint32_t next, lr;
        if (!read32(process, frame, next) || next <= frame || next - frame > 0x100000) break;
        if (!read32(process, next + 4, lr) || !lr) break;
        if (lr != previous) emit(targets, "%s#%-2d %s\n", indent, depth, guest_location(process, lr));
        previous = lr;
        frame = next;
    }
}

// Registers are as of the thread's last call into the runtime, since translated code keeps some
// in host registers in between.
void guest_stack(int targets, const Process &process, const PPCContext &ctx, const char *indent) {
    emit(targets, "%slr  %s\n", indent, guest_location(process, ctx.lr));
    back_chain(targets, process, ctx.r[1], ctx.lr, 64, indent);
}

// The recompiled function that holds pc, when pc is in a program's shared object, whose function
// symbols are hidden: the one that starts closest below it.
const RecompFunc *guest_function_at(void *pc, const platform::Location &info) {
    for (const Process *process : processes()) {
        platform::Location program;
        if (!platform::locate(process->bundle, program) || program.base != info.base) continue;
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
    static thread_local char text[192];
    platform::Location info;
    if (!platform::locate(pc, info)) snprintf(text, sizeof text, "%p", pc);
    else if (info.symbol)
        snprintf(text, sizeof text, "%p (%s+0x%lX)", pc, info.symbol,
                 (unsigned long)((char *)pc - (char *)info.symbol_address));
    else if (const RecompFunc *function = guest_function_at(pc, info))
        snprintf(text, sizeof text, "%p (%s fn_%08X+0x%lX)", pc, info.file, function->addr,
                 (unsigned long)((char *)pc - (char *)function->fn));
    else snprintf(text, sizeof text, "%p (%s+0x%lX)", pc, info.file, (unsigned long)((char *)pc - (char *)info.base));
    return text;
}

// The host stack from the frame at pc, when it is on the stack, which skips the signal handler.
void host_stack(int targets, const platform::Fault *fault) {
    if (fault && fault->frame_count) {
        for (int i = 0; i < fault->frame_count; i++) emit(targets, "  %s\n", host_location(fault->frames[i]));
        return;
    }
    void *frames[64], *pc = fault ? fault->pc : nullptr;
    int count = platform::backtrace(frames, 64), first = 0;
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
        if (!platform::read_memory(process.mem + addr + done, out + done, chunk)) break;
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
    back_chain(kFile, process, sp, resume, 32, "    ");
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

void open_file(const char *kind, const char *stamp, bool recovered) {
    // Two titles can fail within the same second in one long-lived Cafe.
    static std::atomic<unsigned> sequence{};
    if (recovered)
        snprintf(g_path, sizeof g_path, "%s/recomp-%s-%s-%d-%u.txt", g_crash_dir, kind, stamp, platform::process_id(),
                 ++sequence);
    else snprintf(g_path, sizeof g_path, "%s/recomp-%s-%s-%d.txt", g_crash_dir, kind, stamp, platform::process_id());
    g_file = open(g_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (g_file < 0) {
        emit(kStderr, "cannot write the report to %s: %s\n", g_path, strerror(errno));
        g_path[0] = 0;
    } else emit(kStderr, "report: %s\n", g_path);
}

bool begin_report() {
    uint64_t self = platform::thread_id(), none = 0;
    if (g_reporter.compare_exchange_strong(none, self)) return true;
    if (none == self) {
        emit(kStderr, "\nfault while writing the crash report\n");
        platform::exit_now(70);
    }
    platform::park();
}

// The report for this thread. Faults also pass the host state at the fault.
void write_report(const char *kind, const char *reason, const platform::Fault *fault, bool recovered = false) {
    time_t now = time(nullptr);
    tm local;
    localtime_r(&now, &local);
    char stamp[32];
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &local);
    emit(kStderr, "\n");
    open_file(strcmp(kind, "dump") == 0 ? "dump" : "crash", stamp, recovered);
    emit(kBoth, "%s [%s]: %s\n", kind, thread_label(), reason);
    if (tls_process) emit(kFile, "title %016llX, ", (unsigned long long)title_id());
    emit(kFile, "pid %d, %s\n", platform::process_id(), stamp);

    if (fault && fault->register_names) {
        const char *const *names = fault->register_names;
        const uint64_t *values = fault->registers;
        emit(kBoth, "host pc %s\n", host_location(fault->pc));
        emit(kFile, "host registers:\n");
        for (int i = 0; i < 16; i += 4)
            emit(kFile, "  %-3s %016llX  %-3s %016llX  %-3s %016llX  %-3s %016llX\n", names[i],
                 (unsigned long long)values[i], names[i + 1], (unsigned long long)values[i + 1], names[i + 2],
                 (unsigned long long)values[i + 2], names[i + 3], (unsigned long long)values[i + 3]);
    }

    GuestThread *thread = current_thread();
    const PPCContext *ctx = thread ? &thread->ctx : kernel::running_context();
    const Process *process = thread ? thread->process : tls_process;
    if (process && ctx) {
        emit(kBoth, "guest call stack:\n");
        guest_stack(kBoth, *process, *ctx, "  ");
    }
    // A recovery jump already discarded the faulting stack. Only use frames the OS saved.
    if (!recovered || (fault && fault->frame_count)) {
        emit(kBoth, "host call stack:\n");
        host_stack(kBoth, fault);
    }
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

// Whether an address is in a guest address space, or just outside of it, where a displacement can lead
// (PPC_MEM_GUARD).
bool in_guest_memory(uint64_t address, uint64_t memory) {
    return address + PPC_MEM_GUARD - memory < (1ull << 32) + 2 * PPC_MEM_GUARD;
}

// The fault's description, with the guest address it touched when it is in a guest address space.
const char *fault_reason(const platform::Fault &fault) {
    if (fault.reason[0]) return fault.reason;
    static thread_local char text[160];
    snprintf(text, sizeof text, "%s host address %p", fault.access, (void *)fault.address);
    for (const Process *process : processes())
        if (process->mem && in_guest_memory(fault.address, (uint64_t)process->mem))
            snprintf(text, sizeof text, "%s guest address %08X, which is not mapped", fault.access,
                     uint32_t(fault.address - (uint64_t)process->mem));
    return text;
}

// Keep the fault outside the setjmp frame. Automatic variables changed between
// setjmp and longjmp would be indeterminate when the scheduler resumes.
thread_local platform::Fault pending;
thread_local uint32_t guest_address;

void on_fault(const platform::Fault &fault) {
    auto *boundary = guest_fault::active.load(std::memory_order_acquire);
    if (boundary && !fault.reason[0] && uintptr_t(fault.pc) >= boundary->begin && uintptr_t(fault.pc) < boundary->end &&
        in_guest_memory(fault.address, boundary->memory) && (!guest_fault::eligible || guest_fault::eligible())) {
        pending = fault;
        guest_address = uint32_t(fault.address - boundary->memory);
        guest_fault::recover(*boundary);
    }
    begin_report();
    // A report that hangs (in malloc, say, if the fault was inside it) still ends.
    platform::exit_after(10);
    write_report("crash", fault_reason(fault), &fault);
    platform::exit_now(fault.status);
}

// abort() alone would leave only its signal of an exception that nothing caught.
[[noreturn]] void on_terminate() {
    try {
        if (std::current_exception()) throw;
    } catch (const std::exception &error) {
        begin_report();
        platform::exit_after(10);
        write_report("crash", error.what(), nullptr);
        platform::exit_now(128 + SIGABRT);
    } catch (...) {}
    std::abort();
}

void on_dump() {
    begin_report();
    write_report("dump", "requested with SIGQUIT", nullptr);
    emit(kStderr, "continuing\n");
    g_reporter = 0;
}

} // namespace

void crash_thread_init() { platform::crash_thread_init(); }

void crash_init() {
    std::string dir = default_output_dir();
    if (!dir.empty() && dir.size() < sizeof g_crash_dir) memcpy(g_crash_dir, dir.c_str(), dir.size() + 1);
    guest_fault::prepare = [](guest_fault::Boundary &boundary, const void *bundle, const uint8_t *memory) {
        boundary.memory = uintptr_t(memory);
        boundary.begin = boundary.end = 0;
        if (memory) platform::bundle_code(bundle, boundary.begin, boundary.end);
    };
    guest_fault::trap = [](const char *reason) {
        pending = {};
        snprintf(pending.reason, sizeof pending.reason, "%s", reason);
        guest_fault::recover(*guest_fault::active.load());
    };
    guest_fault::write_error = [](const char *reason) {
        write_report("fatal", reason, nullptr, true);
        return guest_fault::Report{std::string("fatal [") + thread_label() + "]: " + reason, g_path};
    };
    guest_fault::write_report = [] {
        if (pending.pc)
            snprintf(pending.reason, sizeof pending.reason, "%s guest address %08X, which is not mapped",
                     pending.access, guest_address);
        const char *reason = pending.reason;
        write_report("crash", reason, pending.pc ? &pending : nullptr, true);
        return guest_fault::Report{std::string("crash [") + thread_label() + "]: " + reason, g_path};
    };
    platform::install_crash_handlers(on_fault, on_dump);
    std::set_terminate(on_terminate);
}

void crash_report(const char *reason) {
    begin_report();
    write_report("fatal", reason, nullptr);
}
