// What a crash report's first line says for an exception nobody caught, and for abort() called here or
// sent by another process.
#include "kernel.h"
#include "platform.h"
#include "runtime.h"
#include <cassert>
#include <csignal>
#include <filesystem>
#include <stdexcept>
#include <string>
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
template <typename Fail> std::string crash_line(Fail fail) {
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
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 128 + SIGABRT);
    size_t start = output.find("crash [");
    assert(start != output.npos && output.find("report: ") < start);
    return output.substr(start, output.find('\n', start) - start);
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
    std::filesystem::remove_all(dir);
    puts("crash_test: ok");
}
