// What a crash report's first line says for an exception nobody caught, and for abort() called here or
// sent by another process.
#include "guest_fault.h"
#include "kernel.h"
#include "platform.h"
#include "runtime.h"
#include <cassert>
#include <csignal>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

// The runtime around crash.cpp: a host thread, with no guest.
const char *thread_label() { return "host"; }
__thread Process *tls_process;
const std::vector<Process *> &processes() {
    static const std::vector<Process *> none;
    return none;
}
GuestThread *current_thread() { return nullptr; }
namespace kernel {
PPCContext *running_context() { return nullptr; }
} // namespace kernel
void threads_for_each(void (*)(GuestThread *, const char *)) {}
const char *hle_name(uint32_t, bool &) { return nullptr; }
uint64_t title_id() { return 0; }
std::string default_output_dir() { return getenv("CRASH_TEST_DIR"); }

// The line that names the crash, from a child process that fails this way.
template<typename Fail>
std::string crash_line(Fail fail, int signal = SIGABRT) {
    int ends[2];
    assert(pipe(ends) == 0);
    pid_t child = fork();
    if (!child) {
        dup2(ends[1], STDERR_FILENO);
        crash_init();
        fail();
        _exit(0);
    }
    close(ends[1]);
    std::string output;
    char part[4096];
    for (ssize_t size; (size = read(ends[0], part, sizeof part)) > 0;) output.append(part, size);
    close(ends[0]);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 128 + signal);
    size_t start = output.find("crash [");
    assert(start != output.npos && output.find("report: ") < start);
    return output.substr(start, output.find('\n', start) - start);
}

// A leaf in another shared object stands in for translated code. The same
// inaccessible page read from this executable must remain a fatal host fault.
void test_recovery() {
    auto *memory = static_cast<uint8_t *>(mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(memory != MAP_FAILED);
    auto *symbol = dlsym(RTLD_DEFAULT, "strlen");
    assert(symbol);
    auto read = reinterpret_cast<size_t (*)(const char *)>(symbol);
    const auto attempt = [&](bool trap) {
        guest_fault::Boundary boundary;
        if (GUEST_FAULT_SETJMP(boundary)) return guest_fault::report();
        guest_fault::arm(boundary, symbol, memory);
        if (trap) guest_fault::raise("bad guest branch");
        volatile size_t length = read(reinterpret_cast<const char *>(memory));
        (void)length;
        abort();
    };
    crash_init();
    const auto first = attempt(false);
    const auto second = attempt(false);
    const auto third = attempt(true);
    assert(!first.path.empty() && first.path != second.path && second.path != third.path);
    assert(first.message.find("guest address 00000000") != std::string::npos);
    assert(third.message == "crash [host]: bad guest branch");
    const auto panic = guest_fault::report_error("OSPanic: invalid queue");
    assert(panic.message == "fatal [host]: OSPanic: invalid queue");
    for (auto &report : {first, second, third, panic}) {
        std::ifstream file(report.path);
        std::string line;
        assert(std::getline(file, line) && line == report.message);
    }
    assert(!guest_fault::active.load());
    assert(crash_line(
               [&] {
                   guest_fault::Boundary boundary;
                   if (GUEST_FAULT_SETJMP(boundary)) _exit(1);
                   guest_fault::arm(boundary, symbol, memory);
                   (void)*static_cast<volatile uint8_t *>(memory);
               },
               SIGSEGV)
               .find("host address") != std::string::npos);
    assert(crash_line(
               [&] {
                   guest_fault::eligible = [] { return false; };
                   attempt(false);
               },
               SIGSEGV)
               .find("host address") != std::string::npos);
    assert(crash_line(
               [&] {
                   guest_fault::Boundary boundary;
                   if (GUEST_FAULT_SETJMP(boundary)) _exit(1);
                   guest_fault::arm(boundary, symbol, memory + PPC_MEM_GUARD + 1);
                   volatile size_t length = read(reinterpret_cast<const char *>(memory));
                   (void)length;
               },
               SIGSEGV)
               .find("host address") != std::string::npos);
    // A displacement leads to just below the guest's memory.
    const auto below = [&] {
        guest_fault::Boundary boundary;
        if (GUEST_FAULT_SETJMP(boundary)) return guest_fault::report();
        guest_fault::arm(boundary, symbol, memory + 16);
        volatile size_t length = read(reinterpret_cast<const char *>(memory));
        (void)length;
        abort();
    }();
    assert(below.message.find("guest address FFFFFFF0") != std::string::npos);
    assert(munmap(memory, 4096) == 0);
}

int main() {
    char dir[] = "/tmp/crash-test-XXXXXX";
    assert(mkdtemp(dir) && setenv("CRASH_TEST_DIR", dir, 1) == 0);
    assert(crash_line([] {
               std::thread([] { throw std::runtime_error("allocate guest image returned VkResult -2"); }).join();
           }) == "crash [host]: allocate guest image returned VkResult -2");
    assert(crash_line([] { throw 1; }) == "crash [host]: aborted");
    assert(crash_line([] { abort(); }) == "crash [host]: aborted");
    assert(crash_line([] {
               if (!fork()) {
                   kill(getppid(), SIGABRT);
                   _exit(0);
               }
               pause();
           }).starts_with("crash [host]: ABRT sent by process "));
    test_recovery();
    std::filesystem::remove_all(dir);
    puts("crash_test: ok");
}
