// The write tracker that protects pages with mprotect and catches the faults.
#undef NDEBUG
#include "gx2_texture_tracker.h"
#include <cassert>
#include <csetjmp>
#include <csignal>
#include <functional>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#endif

__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { std::abort(); }

namespace {

using Writes = gx2::WriteTracker;
using Dirty = Writes::Dirty;
using Kind = Writes::WatchKind;
constexpr uint32_t kPage = gx2::kBlockBytes;
constexpr uint32_t kSize = 1 << 20;

// Memory that only its first part is committed of. The rest must fault as on any other day.
struct Memory {
    uint8_t *at;
    // An address space keeps its host page size.
    explicit Memory(uint64_t host_page = 0) : at(platform::reserve_fixed(0x700000000 + (host_page << 20), 2 * kSize)) {
        assert(at && platform::commit(at, kSize));
    }
    ~Memory() { platform::unmap(at, 2 * kSize); }
};

struct Tracked {
    gx2::GuestPageTable pages;
    Writes writes;
    explicit Tracked(Memory &memory, size_t host_page = 0) : writes(memory.at, &pages, host_page) {
        assert(writes.is_available() && writes.uses_mprotect());
    }
    Dirty check(uint32_t page) {
        bool ok;
        const Dirty dirty = writes.written({page * kPage, kPage}, nullptr, &ok);
        assert(ok);
        return dirty;
    }
};

// What the program had for SIGSEGV before any tracker.
sigjmp_buf escape;
volatile uintptr_t escaped_address;
volatile bool escaped_blocked;
volatile int passed_on;
void on_segv(int signal, siginfo_t *info, void *) {
    sigset_t blocked;
    pthread_sigmask(SIG_BLOCK, nullptr, &blocked);
    escaped_blocked = sigismember(&blocked, SIGUSR1) && sigismember(&blocked, signal);
    escaped_address = uintptr_t(info->si_addr);
    passed_on = passed_on + 1;
    siglongjmp(escape, 1);
}
bool faults(volatile uint8_t *at) {
    if (sigsetjmp(escape, 1)) return true;
    *at = 1;
    return false;
}

int exit_of(const std::function<void()> &body) {
    const pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        body();
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child);
    return status;
}

void writes_are_seen() {
    Memory memory;
    Tracked t(memory);
    volatile uint8_t *at = memory.at;
    uint64_t seen;
    memset(memory.at, 1, kSize);
    assert(t.writes.track({0, 4 * kPage}, &seen, Kind::Target));
    // Writes from before the watch are not new.
    assert(!t.writes.page_epoch(0) && !t.pages.page_dirty_epoch(0));
    assert(t.writes.pages_clean(0, 4 * kPage) && t.check(1) == Dirty::Clean);
    // Only the first write to a page faults, until it is taken.
    for (int round = 0; round < 3; ++round) {
        const uint64_t before = t.writes.sync_fault_count();
        errno = 1234;
        at[kPage + 5] = uint8_t(round);
        at[kPage + 6] = uint8_t(round);
        assert(errno == 1234 && t.writes.sync_fault_count() == before + 1);
        assert(!t.writes.pages_clean(0, 4 * kPage) && !t.writes.texture_pages_clean({kPage, kPage}, 1));
        assert(t.writes.texture_pages_clean({2 * kPage, kPage}, 1));
        assert(t.writes.written({0, 4 * kPage}, &seen) == Dirty::Image);
        assert(t.writes.page_epoch(kPage) == seen && t.writes.page_epoch(0) < seen);
        assert(t.writes.written({0, 4 * kPage}, &seen) == Dirty::Clean);
    }
    // A bulk write can skip the faults.
    const uint64_t before = t.writes.sync_fault_count();
    assert(t.writes.unprotect({0, 2 * kPage}));
    memset(memory.at, 2, 2 * kPage);
    assert(t.writes.sync_fault_count() == before && t.check(0) == Dirty::Image && t.check(1) == Dirty::Image);
    // Without a watch nothing faults, and a new one starts over.
    t.writes.untrack({0, 4 * kPage}, Kind::Target);
    at[0] = 3;
    assert(t.writes.sync_fault_count() == before);
    const uint64_t epoch = t.writes.page_epoch(0);
    assert(t.writes.track({0, kPage}, &seen, Kind::Target) && t.writes.page_epoch(0) == epoch);
    at[0] = 4;
    assert(t.check(0) == Dirty::Image);
    // Another tracker cannot take a page over.
    Tracked other(memory);
    assert(!other.writes.track({0, kPage}) && other.writes.track({kPage, kPage}));
    at[0] = 5;
    at[kPage] = 5;
    assert(t.check(0) == Dirty::Image && other.check(1) == Dirty::Image);
    other.writes.close();
    assert(t.check(0) == Dirty::Clean);
    at[0] = 6;
    assert(t.check(0) == Dirty::Image);
}

void hot_pages_are_left_open() {
    Memory memory;
    Tracked t(memory);
    volatile uint8_t *at = memory.at;
    assert(t.writes.track({0, kPage}, nullptr, Kind::StaticGeom));
    uint64_t frame = 1;
    for (; !t.writes.is_hot_disarmed(0); ++frame) {
        assert(frame < 10);
        t.writes.set_frame(frame);
        at[0] = uint8_t(frame);
        assert(t.check(0) == Dirty::Image);
    }
    const uint64_t before = t.writes.sync_fault_count();
    at[0] = 0;
    assert(t.writes.sync_fault_count() == before && t.check(0) == Dirty::Image && t.check(0) == Dirty::Image);
    // It still belongs to this tracker.
    assert(!Tracked(memory).writes.track({0, kPage}));
    // A target on the page needs it watched again.
    uint64_t seen;
    assert(t.writes.track({0, kPage}, &seen, Kind::Target));
    at[0] = 1;
    assert(t.writes.sync_fault_count() == before + 1);
}

void rewinds_are_not_writes() {
    Memory memory;
    Tracked t(memory);
    volatile uint8_t *at = memory.at;
    assert(t.writes.track({0, kPage}, nullptr, Kind::StaticGeom));
    for (uint64_t frame = 1; frame < 8; frame += 2) {
        t.writes.set_frame(frame);
        at[0] = uint8_t(frame);
        assert(t.check(0) == Dirty::Image);
        t.writes.set_frame(frame + 1);
        at[0] = 0;
        t.writes.finish_rewind();
        // The rewind's write is taken and the page watched again. With the one before, it does not turn it hot.
        assert(t.writes.pages_clean(0, kPage) && !t.writes.is_hot_disarmed(0));
    }
    at[0] = 0;
    assert(t.check(0) == Dirty::Image);
}

// Guest pages 0 to 3 share the first host page.
void large_host_pages() {
    Memory memory(16384);
    Tracked t(memory, 16384);
    volatile uint8_t *at = memory.at;
    uint64_t seen;
    at[2 * kPage] = 1;
    assert(t.writes.track({kPage, kPage}, &seen, Kind::Target));
    assert(t.writes.track({5 * kPage, kPage}, &seen, Kind::Target));
    // A fault opens the host page, so a write anywhere on it counts for the watched page, and no further.
    at[3 * kPage] = 1;
    assert(t.check(1) == Dirty::Image && t.check(5) == Dirty::Clean);
    // A second watch on the host page drops the old writes of its own page only.
    at[kPage] = 2;
    assert(t.writes.track({2 * kPage, kPage}, &seen, Kind::Target));
    assert(!t.writes.page_epoch(2 * kPage));
    assert(t.check(2) == Dirty::Clean && t.check(1) == Dirty::Image);
    // Taking one page protects the host page again and keeps the other's write.
    at[2 * kPage] = 3;
    assert(t.check(1) == Dirty::Image && t.check(2) == Dirty::Image);
    assert(t.check(1) == Dirty::Clean && t.check(2) == Dirty::Clean);
    at[2 * kPage] = 4;
    assert(t.check(2) == Dirty::Image);
    // Opening one page for a bulk write opens the other.
    assert(t.check(1) == Dirty::Image && t.writes.unprotect({kPage, kPage}));
    at[2 * kPage] = 5;
    assert(t.check(2) == Dirty::Image && t.check(1) == Dirty::Image);
    // The host page stays protected until its last watch ends.
    t.writes.untrack({kPage, kPage}, Kind::Target);
    at[2 * kPage] = 6;
    assert(t.check(2) == Dirty::Image);
    t.writes.untrack({2 * kPage, kPage}, Kind::Target);
    const uint64_t before = t.writes.sync_fault_count();
    for (uint32_t page = 0; page < 4; ++page) at[page * kPage] = 7;
    assert(t.writes.sync_fault_count() == before);
    at[7 * kPage] = 7;
    assert(t.writes.sync_fault_count() == before + 1 && t.check(5) == Dirty::Image);
    // Every guest page of a range that ends inside a host page.
    assert(t.writes.track({9 * kPage, 9 * kPage}, &seen, Kind::Target));
    at[17 * kPage] = 8;
    at[9 * kPage] = 8;
    for (uint32_t page = 9; page < 18; ++page)
        assert(t.check(page) == (page < 12 || page > 15 ? Dirty::Image : Dirty::Clean));
    // The system page size, and a base on a host page, are the least it can work with.
    assert(!Writes(memory.at + kSize, nullptr, 2048).track({0, kPage}));
    assert(!Writes(memory.at + kSize, nullptr, 3 * kPage).track({0, kPage}));
    assert(!Writes(memory.at + kPage, nullptr, 16384).track({0, kPage}));
}

// The runtime makes memory writable without a fault when it commits it.
void committed_again() {
    Memory memory;
    Tracked t(memory);
    volatile uint8_t *at = memory.at;
    assert(t.writes.track({0, kPage}, nullptr, Kind::Target));
    assert(platform::commit(memory.at, kPage));
    at[0] = 1;
    assert(t.check(0) == Dirty::Image && t.check(0) == Dirty::Clean);
    at[0] = 2;
    assert(t.check(0) == Dirty::Image);
}

// A commit that began before the memory's first watch does not open the watched page unnoticed.
void first_watch_during_commit() {
    Memory memory(65536);
    std::unique_ptr<Tracked> t;
    std::thread watcher;
    std::atomic<bool> started{};
    fault_watch::Space::opening(uintptr_t(memory.at), uintptr_t(memory.at) + kPage, [&] {
        watcher = std::thread([&] {
            t = std::make_unique<Tracked>(memory);
            started = true;
            assert(t->writes.track({0, kPage}));
        });
        while (!started) std::this_thread::yield();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return mprotect(memory.at, kPage, PROT_READ | PROT_WRITE) == 0;
    });
    watcher.join();
    memory.at[0] = 1;
    assert(t->check(0) == Dirty::Image);
}

void other_faults_pass_on() {
    passed_on = 0;
    {
        Memory memory;
        Tracked t(memory);
        assert(t.writes.track({0, 2 * kPage}));
        memory.at[0] = 1;
        assert(!passed_on);
        // In the same address space but not committed, outside it, and sent by a process.
        assert(faults(memory.at + kSize) && passed_on == 1 && escaped_address == uintptr_t(memory.at + kSize));
        assert(escaped_blocked);
        uint8_t *outside = static_cast<uint8_t *>(mmap(nullptr, kPage, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0));
        assert(outside != MAP_FAILED && faults(outside) && escaped_address == uintptr_t(outside));
        if (!sigsetjmp(escape, 1)) raise(SIGSEGV);
        assert(passed_on == 3 && munmap(outside, kPage) == 0);
        // A jump into a watched page, and into one whose watch has ended.
        const auto jump = [&](uint32_t page) {
            if (!sigsetjmp(escape, 1)) reinterpret_cast<void (*)()>(memory.at + page * kPage)();
            assert(escaped_address == uintptr_t(memory.at + page * kPage));
        };
        jump(1);
        t.writes.untrack({0, kPage});
        jump(0);
        assert(passed_on == 5);
        memory.at[kPage] = 1;
        assert(passed_on == 5 && t.check(1) == Dirty::Image);
    }
    // What was watched is forgotten with the memory.
    uint8_t *again = platform::reserve_fixed(0x700000000, kSize);
    assert(again && faults(again) && passed_on == 6);
    platform::unmap(again, kSize);
}

// Threads race to fault on the same pages while they are taken. No write may be missed.
void no_write_is_missed(size_t host_page) {
    constexpr uint32_t kShared = 4, kWriters = 4, kRounds = 20000;
    Memory memory(host_page);
    Tracked t(memory, host_page);
    assert(t.writes.track({0, kShared * kPage}, nullptr, Kind::Target));
    std::atomic<bool> stop{};
    std::vector<std::thread> writers;
    const auto word = [&](uint32_t page, uint32_t writer) {
        return std::atomic_ref<uint32_t>(reinterpret_cast<uint32_t *>(memory.at + page * kPage)[writer * 16]);
    };
    for (uint32_t w = 0; w < kWriters; ++w)
        writers.emplace_back([&, w] {
            for (uint32_t i = 1; !stop; ++i) word(i % kShared, w).store(i);
        });
    uint32_t last[kShared][kWriters]{};
    for (uint32_t round = 0; round < kRounds; ++round) {
        const uint32_t page = round % kShared;
        bool changed = false;
        for (uint32_t w = 0; w < kWriters; ++w) changed |= word(page, w).load() != last[page][w];
        const Dirty dirty = t.check(page);
        assert(!changed || dirty == Dirty::Image);
        for (uint32_t w = 0; w < kWriters; ++w) last[page][w] = word(page, w).load();
    }
    stop = true;
    for (auto &writer : writers) writer.join();
}

// A program without a handler dies of a real fault as if nothing had been installed.
void default_action() {
    const int status = exit_of([] {
        Memory memory;
        Tracked t(memory);
        assert(t.writes.track({0, kPage}));
        memory.at[0] = 1;
        assert(t.check(0) == Dirty::Image);
        *static_cast<volatile uint8_t *>(memory.at + kSize) = 1;
    });
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
}

void falls_back_without_userfaultfd() {
#ifdef __linux__
    assert(exit_of([] {
               unsetenv("RECOMP_WRITE_TRACKER");
               sock_filter code[] = {BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
                                     BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_userfaultfd, 0, 1),
                                     BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
                                     BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)};
               const sock_fprog program{std::size(code), code};
               assert(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
               assert(prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0);
               Memory memory;
               Tracked t(memory);
               assert(t.writes.track({0, kPage}));
               memory.at[0] = 1;
               assert(t.check(0) == Dirty::Image);
           }) == 0);
#endif
}

} // namespace

int main() {
    setenv("RECOMP_WRITE_TRACKER", "mprotect", 1);
    default_action();
    falls_back_without_userfaultfd();
    struct sigaction action{};
    action.sa_sigaction = on_segv;
    action.sa_flags = SA_SIGINFO;
    sigaddset(&action.sa_mask, SIGUSR1);
    assert(sigaction(SIGSEGV, &action, nullptr) == 0);
    writes_are_seen();
    hot_pages_are_left_open();
    rewinds_are_not_writes();
    large_host_pages();
    committed_again();
    first_watch_during_commit();
    other_faults_pass_on();
    no_write_is_missed(0);
    no_write_is_missed(16384);
    std::puts("write_tracker_test: ok");
}
