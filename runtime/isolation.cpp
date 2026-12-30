#include "isolation.h"
#ifndef __linux__
namespace isolation {
std::string problem() { return "this system has no isolation for games that Cafe can use"; }
std::string lock(const Rules &, int) { return problem(); }
std::string lock_thread(const Rules &) { return problem(); }
} // namespace isolation
#else
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <netinet/in.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace isolation {
namespace {

// linux/landlock.h, whose older versions lack what a newer kernel offers.
constexpr long kCreateRuleset = 444, kAddRule = 445, kRestrictSelf = 446;
constexpr unsigned kAskVersion = 1, kRuleFolder = 1;
struct Ruleset {
    uint64_t files, network, scoped;
};
struct __attribute__((packed)) FolderRule {
    uint64_t allowed;
    int32_t folder;
};
enum Right : uint64_t {
    kWriteFile = 1 << 1,
    kReadFile = 1 << 2,
    kReadFolder = 1 << 3,
    kRemoveFolder = 1 << 4,
    kRemoveFile = 1 << 5,
    kMakeFolder = 1 << 7,
    kMakeFile = 1 << 8,
    kMakeLink = 1 << 12,
    kRename = 1 << 13,
    kTruncate = 1 << 14,
    kControlDevice = 1 << 15,
};
constexpr uint64_t kRead = kReadFile | kReadFolder;
constexpr uint64_t kWrite =
    kRead | kWriteFile | kTruncate | kMakeFile | kMakeFolder | kRemoveFile | kRemoveFolder | kRename;
constexpr uint64_t kDevice = kRead | kWriteFile | kControlDevice;
constexpr uint64_t kOfFiles = kReadFile | kWriteFile | kTruncate | kControlDevice;
// Abstract local sockets and signals.
constexpr uint64_t kScopes = 1 | 2;

// The first version that covers truncation, in Linux 6.2.
constexpr int kOldest = 3;

// Every right this version knows. What no rule grants is refused.
uint64_t rights(int version) {
    const int count = version >= 9 ? 17 : version >= 5 ? 16 : 15;
    return (uint64_t(1) << count) - 1;
}

int landlock_version() { return int(syscall(kCreateRuleset, nullptr, 0, kAskVersion)); }

std::string failure(const std::string &what) { return what + ": " + strerror(errno); }

std::string allow(int ruleset, const std::vector<std::string> &paths, uint64_t allowed) {
    for (const std::string &path : paths) {
        const int file = open(path.c_str(), O_PATH | O_CLOEXEC);
        if (file < 0) {
            if (errno == ENOENT || errno == ENOTDIR || errno == EACCES) continue;
            return failure("cannot open " + path);
        }
        struct stat info;
        FolderRule rule{allowed, file};
        long status = fstat(file, &info);
        if (!status) {
            if (!S_ISDIR(info.st_mode)) rule.allowed &= kOfFiles;
            status = syscall(kAddRule, ruleset, kRuleFolder, &rule, 0);
        }
        const std::string error = status ? failure("cannot grant " + path) : std::string();
        close(file);
        if (status) return error;
    }
    return {};
}

// A system call filter, one check after another. Each check starts and ends with the call's number loaded.
class Filter {
    std::vector<sock_filter> code;
    static constexpr uint32_t kRefuse = SECCOMP_RET_ERRNO | EPERM;

    void add(uint16_t op, uint32_t value, uint8_t yes = 0, uint8_t no = 0) { code.push_back({op, yes, no, value}); }
    void load(size_t offset) { add(BPF_LD | BPF_W | BPF_ABS, uint32_t(offset)); }
    // The low half, which is all the kernel reads of the arguments checked here.
    void load_argument(int n) { load(offsetof(seccomp_data, args) + n * sizeof(uint64_t)); }
    void give(uint32_t result) { add(BPF_RET | BPF_K, result); }
    void load_number() { load(offsetof(seccomp_data, nr)); }

public:
    Filter() {
#if defined(__x86_64__)
        constexpr uint32_t kMachine = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
        constexpr uint32_t kMachine = AUDIT_ARCH_AARCH64;
#endif
        // Another architecture's calls have other numbers.
        load(offsetof(seccomp_data, arch));
        add(BPF_JMP | BPF_JEQ | BPF_K, kMachine, 1, 0);
        give(SECCOMP_RET_KILL_PROCESS);
        load_number();
    }
    // Answers as a kernel that does not have the call. x32's numbers are above every other one.
    void unknown_from(uint32_t number) {
        add(BPF_JMP | BPF_JGE | BPF_K, number, 0, 1);
        give(SECCOMP_RET_ERRNO | ENOSYS);
    }
    void refuse(uint32_t call, uint32_t result = kRefuse) {
        add(BPF_JMP | BPF_JEQ | BPF_K, call, 0, 1);
        give(result);
    }
    // Refuses the call unless the argument is one of the values.
    void only(uint32_t call, int argument, const std::vector<uint32_t> &values) {
        const auto count = uint8_t(values.size());
        add(BPF_JMP | BPF_JEQ | BPF_K, call, 0, uint8_t(count + 3));
        load_argument(argument);
        for (uint8_t i = 0; i < count; i++) add(BPF_JMP | BPF_JEQ | BPF_K, values[i], uint8_t(count - i), 0);
        give(kRefuse);
        load_number();
    }
    // Refuses the call if the argument is one of the values.
    void except(uint32_t call, int argument, const std::vector<uint32_t> &values) {
        const auto count = uint8_t(values.size());
        add(BPF_JMP | BPF_JEQ | BPF_K, call, 0, uint8_t(count + 3));
        load_argument(argument);
        for (uint8_t i = 0; i < count; i++)
            add(BPF_JMP | BPF_JEQ | BPF_K, values[i], uint8_t(count - 1 - i), i + 1 == count ? 1 : 0);
        give(kRefuse);
        load_number();
    }
    // Refuses the call unless the argument has the bit.
    void needs(uint32_t call, int argument, uint32_t bit) {
        add(BPF_JMP | BPF_JEQ | BPF_K, call, 0, 4);
        load_argument(argument);
        add(BPF_JMP | BPF_JSET | BPF_K, bit, 1, 0);
        give(kRefuse);
        load_number();
    }
    bool install() {
        give(SECCOMP_RET_ALLOW);
        sock_fprog program{uint16_t(code.size()), code.data()};
        return syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &program) == 0;
    }
};

constexpr uint32_t kRefused[] = {
    // New programs and processes. Threads come from clone, below.
    SYS_execve,
    SYS_execveat,
#ifdef SYS_fork
    SYS_fork,
    SYS_vfork,
#endif
    // Other processes.
    SYS_ptrace,
    SYS_process_vm_writev,
    SYS_process_madvise,
    SYS_pidfd_open,
    SYS_pidfd_getfd,
    SYS_pidfd_send_signal,
    SYS_tkill,
    SYS_perf_event_open,
    SYS_migrate_pages,
    SYS_move_pages,
    // Memory, messages and keys that the user's programs share.
    SYS_shmget,
    SYS_shmat,
    SYS_shmctl,
    SYS_semget,
    SYS_semctl,
    SYS_semop,
    SYS_semtimedop,
    SYS_msgget,
    SYS_msgctl,
    SYS_msgsnd,
    SYS_msgrcv,
    SYS_mq_open,
    SYS_mq_unlink,
    SYS_add_key,
    SYS_request_key,
    SYS_keyctl,
    // A local datagram socket from here could still send to any other.
    SYS_socketpair,
    // What Landlock leaves out: permissions, owners, times, attributes (which can hold a download's address), and
    // hearing of changes.
    SYS_fchmod,
    SYS_fchmodat,
    452 /* fchmodat2 */,
    SYS_fchown,
    SYS_fchownat,
    SYS_utimensat,
    SYS_setxattr,
    SYS_lsetxattr,
    SYS_fsetxattr,
    SYS_removexattr,
    SYS_lremovexattr,
    SYS_fremovexattr,
    SYS_getxattr,
    SYS_lgetxattr,
    SYS_listxattr,
    SYS_llistxattr,
    SYS_inotify_add_watch,
    SYS_fanotify_init,
#ifdef SYS_chmod
    SYS_chmod,
    SYS_chown,
    SYS_lchown,
    SYS_utime,
    SYS_utimes,
    SYS_futimesat,
#endif
    // Parts of the kernel that no title needs, where its flaws tend to be.
    SYS_unshare,
    SYS_setns,
    SYS_mount,
    SYS_umount2,
    SYS_pivot_root,
    SYS_chroot,
    SYS_open_tree,
    SYS_move_mount,
    SYS_fsopen,
    SYS_fsconfig,
    SYS_fsmount,
    SYS_fspick,
    442 /* mount_setattr */,
    SYS_quotactl,
    443 /* quotactl_fd */,
    SYS_name_to_handle_at,
    SYS_open_by_handle_at,
    SYS_bpf,
    SYS_io_uring_setup,
    SYS_io_uring_enter,
    SYS_io_uring_register,
    SYS_personality,
    SYS_acct,
    SYS_syslog,
    447 /* memfd_secret */,
#ifdef SYS_modify_ldt
    SYS_modify_ldt,
    SYS_uselib,
#endif
};
// The first call after those that were looked at for this list, mseal being the last.
constexpr uint32_t kUnknown = 463;

bool filter_calls(bool network) {
    const auto self = uint32_t(getpid());
    Filter filter;
    filter.unknown_from(kUnknown);
    for (const uint32_t call : kRefused) filter.refuse(call);
    // glibc then uses clone, whose flags are not behind a pointer.
    filter.refuse(SYS_clone3, SECCOMP_RET_ERRNO | ENOSYS);
    filter.needs(SYS_clone, 0, CLONE_THREAD);
    for (const uint32_t call : {SYS_kill, SYS_tgkill, SYS_rt_sigqueueinfo, SYS_rt_tgsigqueueinfo, SYS_process_vm_readv})
        filter.only(call, 0, {self});
    filter.only(SYS_prlimit64, 0, {0, self});
    // 0 is the calling thread. How the user's other processes share the processor and the drives is not a title's to
    // change.
    for (const uint32_t call : {SYS_sched_setscheduler, SYS_sched_setparam, SYS_sched_setattr, SYS_sched_setaffinity})
        filter.only(call, 0, {0});
    filter.only(SYS_setpriority, 0, {PRIO_PROCESS});
    filter.only(SYS_setpriority, 1, {0});
    filter.only(SYS_ioprio_set, 0, {1 /* IOPRIO_WHO_PROCESS */});
    filter.only(SYS_ioprio_set, 1, {0});
    filter.only(SYS_kcmp, 0, {self});
    filter.only(SYS_kcmp, 1, {self});
    if (network) {
        // Netlink lists the network's interfaces, with protocol 0. Others of its protocols tell of devices and other
        // programs' sockets.
        filter.only(SYS_socket, 0, {AF_INET, AF_INET6, AF_NETLINK});
        filter.only(SYS_socket, 2, {0, IPPROTO_TCP, IPPROTO_UDP});
    } else {
        filter.refuse(SYS_socket);
    }
    // Signals to another process when a file is ready, and typing into the terminal Cafe was started from.
    filter.except(SYS_fcntl, 1, {F_SETOWN, 15 /* F_SETOWN_EX */});
    filter.except(SYS_ioctl, 1, {0x8901 /* FIOSETOWN */, 0x8902 /* SIOCSPGRP */, TIOCSTI, TIOCLINUX});
    return filter.install();
}

int threads() {
    int count = 0;
    if (DIR *tasks = opendir("/proc/self/task")) {
        while (const dirent *task = readdir(tasks)) count += task->d_name[0] != '.';
        closedir(tasks);
    }
    return count;
}

} // namespace

std::string problem() {
    const int version = landlock_version();
    if (version < 0)
        return errno == EOPNOTSUPP ? "Landlock is turned off in this system's kernel"
                                   : "this system's kernel has no Landlock, which needs Linux 6.2";
    if (version < kOldest) return "this system's kernel is too old: isolating games needs Linux 6.2";
    uint32_t action = SECCOMP_RET_KILL_PROCESS;
    if (syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0, &action))
        return "this system's kernel cannot filter system calls";
    return {};
}

static std::string restrict_thread(const Rules &rules, int version) {
    const uint64_t known = rights(version);
    const Ruleset handled{known, 0, version >= 6 ? kScopes : 0};
    const int ruleset = int(syscall(kCreateRuleset, &handled, version >= 6 ? sizeof handled : sizeof handled.files, 0));
    if (ruleset < 0) return failure("Landlock");
    std::string error = allow(ruleset, rules.read, kRead);
    if (error.empty()) error = allow(ruleset, rules.write, kWrite);
    if (error.empty()) error = allow(ruleset, rules.links, kWrite | kMakeLink);
    if (error.empty()) error = allow(ruleset, rules.devices, kDevice & known);
    if (error.empty() && prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) error = failure("no_new_privs");
    if (error.empty() && syscall(kRestrictSelf, ruleset, 0)) error = failure("Landlock");
    close(ruleset);
    if (error.empty() && !filter_calls(rules.network)) error = failure("system call filter");
    return error;
}

std::string lock(const Rules &rules, int newest) {
    if (std::string reason = problem(); !reason.empty()) return reason;
    if (threads() != 1) return "the process already has several threads";
    return restrict_thread(rules, std::min(landlock_version(), newest));
}

std::string lock_thread(const Rules &rules) {
    if (std::string reason = problem(); !reason.empty()) return reason;
    return restrict_thread(rules, landlock_version());
}

} // namespace isolation
#endif
