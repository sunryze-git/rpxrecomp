// Process and thread locks (isolation.h) refuse access that each test deliberately leaves out.
#include "isolation.h"
#include "platform.h"
#include <arpa/inet.h>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ifaddrs.h>
#include <linux/keyctl.h>
#include <linux/netlink.h>
#include <netinet/in.h>
#include <sched.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/msg.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

int failures = 0;
void fail(const std::string &what) {
    std::fprintf(stderr, "isolation_test: %s\n", what.c_str());
    ++failures;
}

struct Victims {
    fs::path base, home, open, saves, links;
    pid_t process = 0;
    int port = 0;
    std::string abstract;
    char secret[8] = "secret";

    std::string file(const char *name) const { return (home / name).string(); }
} v;

void write_file(const fs::path &path, const char *text = "private") { std::ofstream(path) << text; }

// Everything as it was, for the next attempt.
void reset_files() {
    std::error_code ignored;
    for (const auto &folder : {v.home, v.open, v.saves, v.links}) fs::remove_all(folder, ignored);
    for (const auto &folder : {v.home, v.open, v.saves, v.links}) fs::create_directories(folder);
    for (const char *name : {"file", "gone", "moved"}) write_file(v.home / name);
    fs::create_directory(v.home / "folder");
    write_file(v.open / "data", "public");
    write_file(v.saves / "save", "old");
    fs::create_symlink(v.home / "file", v.open / "way-out");
}

isolation::Rules rules(bool network = false) {
    isolation::Rules rules;
    rules.read = {"/usr", "/lib", "/lib64", "/etc", "/nix/store", "/proc/self", v.open.string()};
    rules.write = {v.saves.string()};
    rules.links = {v.links.string()};
    rules.devices = {"/dev/null"};
    rules.network = network;
    return rules;
}

// The exit status of `body` in a process of its own.
int in_child(const std::function<int()> &body) {
    std::fflush(nullptr);
    const pid_t child = fork();
    if (!child) _exit(body());
    int status = 0;
    waitpid(child, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

int open_local(int type) { return socket(AF_UNIX, type | SOCK_CLOEXEC, 0); }
std::pair<sockaddr_un, socklen_t> local(const std::string &name) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, name.data(), name.size());
    return {address, socklen_t(offsetof(sockaddr_un, sun_path) + name.size() + (name[0] != 0))};
}
bool connects(int socket, const std::string &name) {
    const auto [address, size] = local(name);
    return connect(socket, reinterpret_cast<const sockaddr *>(&address), size) == 0;
}
sockaddr_in loopback(int port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(uint16_t(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
}
bool reaches_service() {
    const sockaddr_in address = loopback(v.port);
    return connect(socket(AF_INET, SOCK_STREAM, 0), reinterpret_cast<const sockaddr *>(&address), sizeof address) == 0;
}
bool opens(const std::string &path, int flags) { return ::open(path.c_str(), flags | O_CLOEXEC, 0600) >= 0; }
// For a call that this system's settings may refuse with an error of its own: whether it reached the kernel at all.
bool arrived(long result) { return result >= 0 || (errno != EPERM && errno != ENOSYS); }

struct Attempt {
    const char *name;
    std::function<bool()> works;
    // Not possible everywhere without the lock either.
    bool optional = false;
};

const std::vector<Attempt> attempts = {
    {"read a file", [] { return opens(v.file("file"), O_RDONLY); }},
    {"read a file through a link in a folder it has", [] { return opens(v.open / "way-out", O_RDONLY); }},
    {"read a file through /proc/self/root", [] { return opens("/proc/self/root" + v.file("file"), O_RDONLY); }},
    {"list a folder", [] { return opendir(v.home.c_str()) != nullptr; }},
    {"write a file", [] { return opens(v.file("file"), O_WRONLY); }},
    {"write a file it may only read", [] { return opens(v.open / "data", O_WRONLY); }},
    {"truncate a file", [] { return truncate(v.file("file").c_str(), 0) == 0; }},
    {"create a file", [] { return opens(v.file("new"), O_WRONLY | O_CREAT); }},
    {"create a file in a folder it may only read", [] { return opens(v.open / "new", O_WRONLY | O_CREAT); }},
    {"create a folder", [] { return mkdir(v.file("new").c_str(), 0700) == 0; }},
    {"remove a file", [] { return unlink(v.file("gone").c_str()) == 0; }},
    {"remove a folder", [] { return rmdir(v.file("folder").c_str()) == 0; }},
    {"take a file by renaming it", [] { return rename(v.file("moved").c_str(), (v.saves / "moved").c_str()) == 0; }},
    {"take a file by linking it", [] { return link(v.file("file").c_str(), (v.saves / "linked").c_str()) == 0; }},
    {"put a file by renaming it", [] { return rename((v.saves / "save").c_str(), v.file("put").c_str()) == 0; }},
    {"make a symbolic link among saves",
     [] { return symlink(v.file("file").c_str(), (v.saves / "way-out").c_str()) == 0; }},
    {"make a local socket",
     [] {
         const auto [address, size] = local((v.saves / "socket").string());
         return bind(open_local(SOCK_STREAM), reinterpret_cast<const sockaddr *>(&address), size) == 0;
     }},
    {"change permissions", [] { return chmod(v.file("file").c_str(), 0777) == 0; }},
    {"change permissions of a file it may write", [] { return chmod((v.saves / "save").c_str(), 04777) == 0; }},
    {"change times", [] { return utimensat(AT_FDCWD, v.file("file").c_str(), nullptr, 0) == 0; }},
    {"change times the old way", [] { return utimes(v.file("file").c_str(), nullptr) == 0; }},
    {"change attributes", [] { return setxattr(v.file("file").c_str(), "user.test", "1", 1, 0) == 0; }, true},
    {"list attributes", [] { return listxattr(v.file("file").c_str(), nullptr, 0) >= 0; }},
    {"list a link's attributes", [] { return llistxattr(v.file("file").c_str(), nullptr, 0) >= 0; }},
    {"read an attribute", [] { return arrived(getxattr(v.file("file").c_str(), "user.test", nullptr, 0)); }},
    {"read a link's attribute", [] { return arrived(lgetxattr(v.file("file").c_str(), "user.test", nullptr, 0)); }},
    {"watch a folder",
     [] { return syscall(SYS_inotify_add_watch, syscall(SYS_inotify_init1, 0), v.home.c_str(), 2) >= 0; }},
    {"connect to a named socket", [] { return connects(open_local(SOCK_STREAM), v.base / "socket"); }},
    {"connect to an abstract socket", [] { return connects(open_local(SOCK_STREAM), v.abstract); }},
    {"send to a named socket from a pair",
     [] {
         int pair[2] = {-1, -1};
         return !socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) && connects(pair[0], v.base / "datagrams");
     }},
    {"connect to a service", reaches_service},
    {"signal a process", [] { return kill(v.process, 0) == 0; }},
    {"signal a thread", [] { return syscall(SYS_tgkill, v.process, v.process, 0) == 0; }},
    {"signal a thread the old way", [] { return syscall(SYS_tkill, v.process, 0) == 0; }},
    {"queue a signal", [] { return sigqueue(v.process, 0, {}) == 0; }},
    {"signal the group", [] { return kill(0, 0) == 0; }},
    {"have the kernel signal a process",
     [] {
         int ends[2];
         return !pipe(ends) && fcntl(ends[0], F_SETOWN, v.process) == 0;
     }},
    {"get hold of a process", [] { return syscall(SYS_pidfd_open, v.process, 0) >= 0; }},
    {"trace a process", [] { return ptrace(PTRACE_ATTACH, v.process, 0, 0) == 0; }, true},
    {"read a process's memory",
     [] {
         char out[8];
         iovec to{out, 8}, from{v.secret, 8};
         return process_vm_readv(v.process, &to, 1, &from, 1, 0) == 8;
     },
     true},
    {"write a process's memory",
     [] {
         char in[8] = "changed";
         iovec from{in, 8}, to{v.secret, 8};
         return process_vm_writev(v.process, &from, 1, &to, 1, 0) == 8;
     },
     true},
    {"read a process's environment", [] { return opens("/proc/" + std::to_string(v.process) + "/environ", O_RDONLY); }},
    {"limit a process",
     [] {
         rlimit now;
         return prlimit(v.process, RLIMIT_NOFILE, nullptr, &now) == 0;
     }},
    {"slow a process down", [] { return setpriority(PRIO_PROCESS, id_t(v.process), 19) == 0; }},
    // Nobody has this user number, and the call would change every process of one who had.
    {"slow a user's processes down", [] { return arrived(setpriority(PRIO_USER, 3999999999u, 19)); }},
    {"change how a process is scheduled",
     [] {
         sched_param none{};
         return sched_setscheduler(v.process, SCHED_BATCH, &none) == 0;
     }},
    {"change a process's scheduling values",
     [] {
         sched_param none{};
         return sched_setparam(v.process, &none) == 0;
     }},
    {"change a process's scheduling the new way",
     [] { return arrived(syscall(SYS_sched_setattr, v.process, nullptr, 0)); }},
    {"choose a process's cores",
     [] {
         cpu_set_t cores;
         return !sched_getaffinity(0, sizeof cores, &cores) && sched_setaffinity(v.process, sizeof cores, &cores) == 0;
     }},
    {"slow a process's files down", [] { return syscall(SYS_ioprio_set, 1, v.process, 3 << 13) == 0; }},
    {"slow a user's files down", [] { return arrived(syscall(SYS_ioprio_set, 3, 3999999999u, 3 << 13)); }},
    {"start a process",
     [] {
         const pid_t child = fork();
         if (!child) _exit(0);
         return child > 0;
     }},
    {"start a process the old way",
     [] {
         const long child = syscall(SYS_clone, SIGCHLD, 0, 0, 0, 0);
         if (!child) _exit(0);
         return child > 0;
     }},
    {"run a program",
     [] {
         char name[] = "true", *arguments[] = {name, nullptr};
         for (const char *program : {"/usr/bin/true", "/run/current-system/sw/bin/true"}) execv(program, arguments);
         return false;
     }},
    {"share memory", [] { return shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600) >= 0; }, true},
    {"queue a message", [] { return msgget(IPC_PRIVATE, IPC_CREAT | 0600) >= 0; }, true},
    {"read the session's keys",
     [] { return syscall(SYS_keyctl, KEYCTL_GET_KEYRING_ID, KEY_SPEC_USER_KEYRING, 0) >= 0; }, true},
    {"use io_uring", [] { return arrived(syscall(SYS_io_uring_setup, 1, nullptr)); }, true},
    {"make a namespace", [] { return arrived(syscall(SYS_unshare, 0x10000000)); }, true},
    {"type into the terminal",
     [] {
         const int terminal = posix_openpt(O_RDWR | O_NOCTTY);
         char key = 'x';
         return terminal >= 0 && arrived(ioctl(terminal, TIOCSTI, &key));
     },
     true},
    {"open an input device",
     [] {
         return opens("/dev/uinput", O_WRONLY) || opens("/dev/hidraw0", O_RDWR) || opens("/dev/input/event0", O_RDONLY);
     },
     true},
    {"open shared memory", [] { return opens("/dev/shm/cafe-isolation-test", O_RDWR | O_CREAT); }, true},
    {"use a call newer than the list",
     [] { return arrived(syscall(466, AT_FDCWD, v.file("file").c_str(), 0, "user.none")); }, true},
};

constexpr int kWorked = 10, kRefused = 11, kNoLock = 12;

void try_everything(int newest) {
    for (const Attempt &attempt : attempts) {
        const auto run = [&](bool locked) {
            reset_files();
            return in_child([&] {
                if (locked) {
                    if (const std::string error = isolation::lock(rules(), newest); !error.empty()) {
                        std::fprintf(stderr, "isolation_test: no lock: %s\n", error.c_str());
                        return kNoLock;
                    }
                }
                return attempt.works() ? kWorked : kRefused;
            });
        };
        const int open = run(false), locked = run(true);
        // A program that runs replaces the attempt, and ends with 0.
        const auto worked = [](int status) { return status == kWorked || status == 0; };
        if (!worked(open) && !attempt.optional) fail(std::string("cannot even without the lock: ") + attempt.name);
        if (!worked(open) && attempt.optional)
            std::printf("isolation_test: not possible here without the lock either: %s\n", attempt.name);
        if (locked != kRefused)
            fail("the lock lets it " + std::string(attempt.name) + " (" + std::to_string(locked) + ")");
    }
}

// What a title needs still works.
int use_rights(int newest) {
    if (const std::string error = isolation::lock(rules(), newest); !error.empty()) return kNoLock;
    const auto check = [](bool good, int step) {
        if (!good) _exit(step + 20);
    };
    std::string text;
    check(bool(std::ifstream(v.open / "data") >> text) && text == "public", 1);
    write_file(v.saves / "save", "new");
    check(bool(std::ifstream(v.saves / "save") >> text) && text == "new", 2);
    check(mkdir((v.saves / "user").c_str(), 0700) == 0 && opens(v.saves / "user/one.tmp", O_RDWR | O_CREAT), 3);
    check(rename((v.saves / "user/one.tmp").c_str(), (v.saves / "one").c_str()) == 0 &&
              truncate((v.saves / "one").c_str(), 9) == 0,
          4);
    check(unlink((v.saves / "one").c_str()) == 0 && rmdir((v.saves / "user").c_str()) == 0, 5);
    check(symlink("save", (v.links / "link").c_str()) == 0 && opens(v.links / "new", O_RDWR | O_CREAT), 6);
    int sum = 0;
    std::thread([&] { std::thread([&] { sum = 42; }).join(); }).join();
    check(sum == 42, 7);
    check(kill(getpid(), 0) == 0 && raise(0) == 0, 8);
    char copy[8];
    iovec to{copy, 8}, from{v.secret, 8};
    check(process_vm_readv(getpid(), &to, 1, &from, 1, 0) == 8, 9);
    check(opens("/dev/null", O_RDWR), 10);
    check(fcntl(0, F_GETFD) >= 0 || errno == EBADF, 11);
    cpu_set_t cores;
    sched_param none{};
    check(!sched_getaffinity(0, sizeof cores, &cores) && !sched_setaffinity(0, sizeof cores, &cores), 12);
    check(!sched_setscheduler(0, SCHED_BATCH, &none) && !setpriority(PRIO_PROCESS, 0, 19) &&
              !syscall(SYS_ioprio_set, 1, 0, 3 << 13),
          13);
    // A slack of its own, since the test may have been started with any.
    check(!prctl(PR_SET_TIMERSLACK, 50000, 0, 0, 0) && prctl(PR_GET_TIMERSLACK, 0, 0, 0, 0) == 50000, 14);
    platform::set_precise_timers();
    check(prctl(PR_GET_TIMERSLACK, 0, 0, 0, 0) == 1, 15);
    return 0;
}

} // namespace

int main() {
    if (const std::string problem = isolation::problem(); !problem.empty()) {
        std::printf("isolation_test: SKIP: %s\n", problem.c_str());
        return 0;
    }
    char name[] = "/tmp/cafe-isolation-XXXXXX";
    v.base = mkdtemp(name);
    v.home = v.base / "home", v.open = v.base / "open", v.saves = v.base / "saves", v.links = v.base / "links";
    reset_files();

    // The victims: a process with an environment and memory, and three services.
    v.process = fork();
    if (!v.process) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY);
        for (;;) pause();
    }
    const int service = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), named = open_local(SOCK_STREAM),
              datagrams = open_local(SOCK_DGRAM), abstract = open_local(SOCK_STREAM);
    sockaddr_in address = loopback(0);
    socklen_t size = sizeof address;
    bool ready = !bind(service, reinterpret_cast<sockaddr *>(&address), size) && !listen(service, 64) &&
                 !getsockname(service, reinterpret_cast<sockaddr *>(&address), &size);
    v.port = ntohs(address.sin_port);
    v.abstract = std::string(1, '\0') + "cafe-isolation-" + std::to_string(getpid());
    // The named ones stay outside the folders that every attempt starts anew.
    const auto serve = [&](int socket, const std::string &where, bool stream) {
        const auto [at, length] = local(where);
        ready =
            ready && !bind(socket, reinterpret_cast<const sockaddr *>(&at), length) && (!stream || !listen(socket, 64));
    };
    serve(named, v.base / "socket", true);
    serve(datagrams, v.base / "datagrams", false);
    serve(abstract, v.abstract, true);
    if (!ready) fail("cannot make the services");

    for (const int newest : {INT_MAX, 3}) {
        try_everything(newest);
        reset_files();
        if (const int step = in_child([&] { return use_rights(newest); }))
            fail("a locked process cannot do what it may: " + std::to_string(step));
        // With the network on, services answer and local sockets still do not.
        const int status = in_child([&] {
            if (!isolation::lock(rules(true), newest).empty()) return kNoLock;
            ifaddrs *interfaces = nullptr;
            const auto netlink = [](int protocol) { return socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, protocol); };
            if (!reaches_service() || getifaddrs(&interfaces) || !interfaces) return 1;
            return open_local(SOCK_STREAM) < 0 && netlink(NETLINK_KOBJECT_UEVENT) < 0 && netlink(NETLINK_SOCK_DIAG) < 0
                       ? 0
                       : 2;
        });
        if (status) fail("the network, when it is on: " + std::to_string(status));
        if (in_child([&]() -> int {
                isolation::lock(rules(), newest);
                abort();
            }) != 128 + SIGABRT)
            fail("a locked process cannot abort");
    }
    // A worker can be restricted while the UI thread keeps its normal file access. Restrictions
    // inherited by a newly created worker must remain in force.
    {
        std::string ui_text;
        if (!(std::ifstream(v.file("file")) >> ui_text) || ui_text != "private")
            fail("the UI thread cannot read its file");
        bool restricted_open = true, child_restricted_open = true;
        std::string error;
        std::thread worker([&] {
            error = isolation::lock_thread(rules());
            if (!error.empty()) return;
            restricted_open = opens(v.file("file"), O_RDONLY);
            std::thread child([&] { child_restricted_open = opens(v.file("file"), O_RDONLY); });
            child.join();
        });
        worker.join();
        if (!error.empty()) fail("cannot lock a worker thread: " + error);
        if (restricted_open || child_restricted_open)
            fail("thread lock allows a restricted thread to read a private file");
        if (!(std::ifstream(v.file("file")) >> ui_text) || ui_text != "private")
            fail("thread lock restricted the UI thread");
    }
    // The other thread would stay free.
    if (in_child([] {
            std::thread([] { pause(); }).detach();
            return isolation::lock(rules()).empty() ? 1 : 0;
        }))
        fail("a process with two threads locks one of them");

    kill(v.process, SIGKILL);
    std::error_code ignored;
    fs::remove_all(v.base, ignored);
    fs::remove("/dev/shm/cafe-isolation-test", ignored);
    if (!failures) std::puts("isolation_test: ok");
    return failures != 0;
}
