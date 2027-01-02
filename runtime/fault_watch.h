// Finds writes to guest memory by protecting its pages and catching the faults, for systems where nothing
// better reports them. POSIX only: Windows has a write watch of its own.
//
// Guest pages are 4 KiB. A host page can hold several, and a fault opens all of it, so every guest page on it
// counts as written. What holds throughout: a watched page that the host lets through is marked as written.
// Watching, taking and releasing pages of one address space is for one thread at a time. Faults come from any.
#pragma once
#ifndef _WIN32
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>
#include <vector>

namespace fault_watch {

constexpr size_t kPageBytes = 4096;
constexpr size_t kPages = (uint64_t{1} << 32) / kPageBytes;

void install_handler();

// The watches on one 4 GiB guest address space. It lasts as long as the program, as a fault can still be on
// its way to the handler after the last watch ends. Its memory stays untouched where nothing is watched.
class Space {
    // A page that opens counts in `started` before its guest pages are marked and in `finished` once the
    // host lets writes through. take() compares them to notice one that overlapped it.
    struct Openings {
        uint32_t started, finished;
    };
    static constexpr size_t kWords = kPages / 64;
    uint8_t *base;
    size_t host_bytes, per_host; // Guest pages in a host page, a power of two up to 64.
    uint64_t faults;
    uint64_t claimed[kWords], watched[kWords], written[kWords];
    uint64_t known[kWords]; // By the first guest page of each host page that take() ever protected.
    Openings openings[kPages];

    template<typename T>
    static std::atomic_ref<T> shared(T &value) {
        return std::atomic_ref<T>(value);
    }
    static bool test(uint64_t *bits, size_t page) {
        return shared(bits[page / 64]).load() & (uint64_t{1} << (page % 64));
    }
    // The pages of [first, last) in first's word.
    static uint64_t word_mask(size_t first, size_t last) {
        const size_t end = std::min(last, (first / 64 + 1) * 64);
        return (~uint64_t{} << (first % 64)) & (~uint64_t{} >> (63 - (end - 1) % 64));
    }
    template<typename Apply>
    static void each_word(size_t first, size_t last, Apply &&apply) {
        for (; first < last; first = (first / 64 + 1) * 64) apply(first / 64, word_mask(first, last));
    }
    uint64_t host_mask(size_t host) const { return word_mask(host * per_host, (host + 1) * per_host); }
    size_t host_word(size_t host) const { return host * per_host / 64; }
    size_t host_end(size_t last) const { return (last + per_host - 1) / per_host; }
    bool protect(size_t begin, size_t end, int access) const {
        return mprotect(base + begin * host_bytes, (end - begin) * host_bytes, access) == 0;
    }

    // Keeps a space from being made while memory opens, which that memory's watches would not learn of.
    static std::mutex &creation() {
        static std::mutex lock;
        return lock;
    }
    static std::array<std::atomic<Space *>, 16> &spaces() {
        static constinit std::array<std::atomic<Space *>, 16> all{};
        return all;
    }

public:
    // Marks the guest pages of host pages [begin, end) as written for as long as they are being opened.
    class Opening {
        Space &space;
        size_t begin, end;

    public:
        Opening(Space &space, size_t begin, size_t end) : space(space), begin(begin), end(end) {
            for (size_t host = begin; host < end; ++host) {
                shared(space.openings[host].started).fetch_add(1);
                shared(space.written[space.host_word(host)]).fetch_or(space.host_mask(host));
            }
        }
        ~Opening() {
            for (size_t host = begin; host < end; ++host) shared(space.openings[host].finished).fetch_add(1);
        }
        Opening(const Opening &) = delete;
        Opening &operator=(const Opening &) = delete;
    };

    // The space at base, or null when it cannot be watched. Host pages larger than the system's are for tests.
    static Space *at(uint8_t *base, size_t host_bytes = 0) {
        const size_t system_bytes = sysconf(_SC_PAGESIZE);
        if (!host_bytes) host_bytes = system_bytes;
        if (!base || host_bytes < std::max(system_bytes, kPageBytes) || host_bytes > 64 * kPageBytes ||
            !std::has_single_bit(host_bytes) || uintptr_t(base) % host_bytes)
            return nullptr;
        std::lock_guard<std::mutex> guard(creation());
        for (auto &slot : spaces()) {
            if (Space *space = slot.load()) {
                if (space->base == base) return space->host_bytes == host_bytes ? space : nullptr;
                continue;
            }
            void *memory =
                mmap(nullptr, sizeof(Space), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
            if (memory == MAP_FAILED) return nullptr;
            auto *space = static_cast<Space *>(memory);
            space->base = base;
            space->host_bytes = host_bytes;
            space->per_host = host_bytes / kPageBytes;
            install_handler();
            slot.store(space);
            return space;
        }
        return nullptr;
    }

    // Calls apply(space, first host page, end) for each space with pages in [begin, end).
    template<typename Apply>
    static void each_overlap(uintptr_t begin, uintptr_t end, Apply &&apply) {
        for (auto &slot : spaces()) {
            Space *space = slot.load();
            if (!space) return;
            const uintptr_t start = uintptr_t(space->base);
            const uintptr_t from = std::max(begin, start), to = std::min(end, start + kPages * kPageBytes);
            if (from < to)
                apply(*space, (from - start) / space->host_bytes,
                      (to - start + space->host_bytes - 1) / space->host_bytes);
        }
    }

    // For code that makes guest memory writable itself: watches on [begin, end) see it as written.
    template<typename Open>
    static bool opening(uintptr_t begin, uintptr_t end, Open &&open) {
        std::lock_guard<std::mutex> guard(creation());
        std::vector<std::unique_ptr<Opening>> marks;
        each_overlap(begin, end, [&](Space &space, size_t first, size_t last) {
            marks.push_back(std::make_unique<Opening>(space, first, last));
        });
        return open();
    }

    // Opens the page of a fault. False when no watch can have caused it. Runs in the signal handler.
    static bool resolve(uintptr_t address) {
        bool opened = false;
        each_overlap(address, address + 1, [&](Space &space, size_t host, size_t) {
            if (!test(space.known, host * space.per_host)) return;
            shared(space.faults).fetch_add(1);
            Opening opening(space, host, host + 1);
            opened |= space.protect(host, host + 1, PROT_READ | PROT_WRITE);
        });
        return opened;
    }

    // Drops all that is known of host pages that go away.
    void forget(size_t begin, size_t end) {
        each_word(begin * per_host, end * per_host, [&](size_t word, uint64_t mask) {
            for (uint64_t *bits : {claimed, watched, written, known}) shared(bits[word]).fetch_and(~mask);
        });
    }

    // A tracker claims its pages, watched or not, so that no other can take their writes.
    bool is_claimed(size_t page) { return test(claimed, page); }
    void claim(size_t first, size_t last) {
        each_word(first, last, [&](size_t word, uint64_t mask) { shared(claimed[word]).fetch_or(mask); });
    }
    void unclaim(size_t first, size_t last) {
        each_word(first, last, [&](size_t word, uint64_t mask) { shared(claimed[word]).fetch_and(~mask); });
    }
    bool is_watched(size_t page) { return test(watched, page); }
    uint64_t fault_count() { return shared(faults).load(); }

    // Watches guest pages [first, last). They count as written until take() protects them.
    void watch(size_t first, size_t last) {
        each_word(first, last, [&](size_t word, uint64_t mask) {
            shared(written[word]).fetch_or(mask);
            shared(watched[word]).fetch_or(mask);
        });
    }

    // Ends the watches on [first, last) and opens each host page that holds no other.
    void release(size_t first, size_t last) {
        each_word(first, last, [&](size_t word, uint64_t mask) { shared(watched[word]).fetch_and(~mask); });
        const auto free = [&](size_t host) {
            return test(known, host * per_host) && !(shared(watched[host_word(host)]).load() & host_mask(host));
        };
        for (size_t host = first / per_host, end = host_end(last); host < end;) {
            const size_t begin = host++;
            if (!free(begin)) continue;
            while (host < end && free(host)) ++host;
            protect(begin, host, PROT_READ | PROT_WRITE);
        }
    }

    // Opens the host pages of [first, last) ahead of writes to them, which the next take() reports.
    bool open(size_t first, size_t last) {
        Opening opening(*this, first / per_host, host_end(last));
        return protect(first / per_host, host_end(last), PROT_READ | PROT_WRITE);
    }

    // True when all of [first, last) is watched and none of it was written.
    bool clean(size_t first, size_t last) {
        bool clean = true;
        each_word(first, last, [&](size_t word, uint64_t mask) {
            clean &= (shared(watched[word]).load() & ~shared(written[word]).load() & mask) == mask;
        });
        return clean;
    }

    // Sets pages to the addresses of the watched pages in [first, last) written since the last call, and
    // protects them again. On false, some could not be and still count as written.
    bool take(size_t first, size_t last, std::vector<uint64_t> &pages) {
        pages.clear();
        struct Taken {
            uint64_t bits;
            uint32_t finished;
        };
        static thread_local std::vector<Taken> run;
        run.clear();
        bool ok = true;
        const auto flush = [&](size_t end) {
            if (run.empty()) return;
            const size_t begin = end - run.size();
            // Marks go before the protection: a write in between is in the bytes the caller reads next.
            for (size_t host = begin; host < end; ++host) {
                auto &taken = run[host - begin];
                shared(known[host_word(host)]).fetch_or(uint64_t{1} << (host * per_host % 64));
                taken.finished = shared(openings[host].finished).load();
                shared(written[host_word(host)]).fetch_and(~taken.bits);
            }
            const bool armed = protect(begin, end, PROT_READ);
            ok &= armed;
            for (size_t host = begin; host < end; ++host) {
                const auto &taken = run[host - begin];
                if (!armed || shared(openings[host].started).load() != taken.finished)
                    shared(written[host_word(host)]).fetch_or(taken.bits);
                for (uint64_t bits = taken.bits; bits; bits &= bits - 1)
                    pages.push_back(uint64_t(base) + (host_word(host) * 64 + std::countr_zero(bits)) * kPageBytes);
            }
            run.clear();
        };
        for (size_t page = first; page < last;) {
            const size_t word = page / 64, host = page / per_host;
            const uint64_t bits = shared(written[word]).load() & shared(watched[word]).load() & word_mask(page, last);
            if (!bits) {
                flush(host);
                page = (word + 1) * 64;
                continue;
            }
            if (const uint64_t here = bits & host_mask(host)) run.push_back({here, 0});
            else flush(host);
            page = (host + 1) * per_host;
        }
        flush(host_end(last));
        return ok;
    }
};

// For code that unmaps guest memory, which no thread may still be using.
inline void forget(uintptr_t begin, uintptr_t end) {
    Space::each_overlap(begin, end, [](Space &space, size_t first, size_t last) { space.forget(first, last); });
}

// macOS reports a write to a protected page as SIGBUS or SIGSEGV.
#ifdef __APPLE__
constexpr int kSignals[] = {SIGSEGV, SIGBUS};
#else
constexpr int kSignals[] = {SIGSEGV};
#endif
inline struct sigaction previous_actions[std::size(kSignals)];

// Hands a signal to whoever had it before.
inline void pass_on(int signal, siginfo_t *info, void *context) {
    const auto index = std::find(std::begin(kSignals), std::end(kSignals), signal) - std::begin(kSignals);
    const struct sigaction &previous = previous_actions[index];
    const bool sent = info->si_code <= 0;
    if (previous.sa_handler == SIG_IGN && sent) return;
    if (previous.sa_handler == SIG_DFL || previous.sa_handler == SIG_IGN) {
        // Returning repeats the access, which then ends the program as it would have without a handler.
        struct sigaction action{};
        action.sa_handler = SIG_DFL;
        sigaction(signal, &action, nullptr);
        if (sent) raise(signal);
        return;
    }
    sigset_t blocked = previous.sa_mask;
    if (!(previous.sa_flags & SA_NODEFER)) sigaddset(&blocked, signal);
    pthread_sigmask(SIG_BLOCK, &blocked, nullptr); // Returning from the signal undoes it.
    if (previous.sa_flags & SA_SIGINFO) previous.sa_sigaction(signal, info, context);
    else previous.sa_handler(signal);
}

// A jump into guest memory faults on a page that no watch can open for it.
inline bool is_jump([[maybe_unused]] const siginfo_t *info, [[maybe_unused]] const void *context) {
    [[maybe_unused]] const auto &machine = static_cast<const ucontext_t *>(context)->uc_mcontext;
#if defined(__APPLE__) && defined(__aarch64__)
    return uintptr_t(info->si_addr) == machine->__ss.__pc;
#elif defined(__linux__) && defined(__x86_64__)
    return uintptr_t(info->si_addr) == uintptr_t(machine.gregs[REG_RIP]);
#elif defined(__linux__) && defined(__aarch64__)
    return uintptr_t(info->si_addr) == machine.pc;
#else
    return false;
#endif
}

inline void on_signal(int signal, siginfo_t *info, void *context) {
    const int error = errno;
    const bool resolved = info->si_code > 0 && !is_jump(info, context) && Space::resolve(uintptr_t(info->si_addr));
    errno = error;
    if (!resolved) pass_on(signal, info, context);
}

// Once, over the crash handler, which has to be there first.
inline void install_handler() {
    static std::once_flag once;
    std::call_once(once, [] {
        struct sigaction action{};
        action.sa_sigaction = on_signal;
        // The previous handler may need a second signal to come through, as the crash report does.
        action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
        for (size_t i = 0; i < std::size(kSignals); ++i) {
            sigaction(kSignals[i], nullptr, &previous_actions[i]);
            sigaction(kSignals[i], &action, nullptr);
        }
    });
}

} // namespace fault_watch
#endif
