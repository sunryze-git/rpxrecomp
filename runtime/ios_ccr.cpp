// PAD's /dev/ccr_cdc, the command channel to the GamePad radio and the GamePads. The virtual DRH
// (drh_backend.cpp) answers; this device only carries the vectors between the guest's memory and it.
// One GamePad is associated. ACP checks for it before a launch that needs a GamePad
// (CheckDRCConnection, 0xe00307e8), whose failure the Menu reports as no GamePad, and sets its message
// LED (SendPatternToCcrCdc, 0xe002b38c). The PowerPC side's nsysccr is the host's.
//
// A command that waits for a physical GamePad keeps its request, as IOS-PAD does, and answers from a
// thread of its own when the GamePad has, so the guest's core is free meanwhile. A request that cannot
// be kept (an IOSU process's, or a synchronous call) waits on the calling thread without the runtime lock.
#include "drh_backend.h"
#include "ios.h"
#include "runtime.h"
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace {

class CcrCdc : public ios::Device {
    // The requests kept for each open handle, under the runtime lock.
    std::map<int32_t, std::map<uint64_t, ios::Request>> kept_;
    int32_t next_fd_ = 0;
    uint64_t next_id_ = 0;

    static std::vector<drh::Span> spans(const ios::BufferList &buffers) {
        std::vector<drh::Span> result;
        for (const ios::Buffer &b : buffers) result.push_back({host(b.addr), b.addr, b.len});
        return result;
    }

public:
    int32_t open(const char *, uint32_t) override {
        kept_[next_fd_];
        return next_fd_++;
    }

    int32_t close(int32_t fd) override {
        auto found = kept_.find(fd);
        if (found == kept_.end()) return ios::kOk;
        std::map<uint64_t, ios::Request> pending = std::move(found->second);
        kept_.erase(found);
        // A process that ends drops its requests; it waits on none of them.
        if (!current_process().exiting)
            for (const auto &[id, request] : pending) ios::answer(request, drh::kCdcCancelled);
        return ios::kOk;
    }

    int32_t ioctlv(int32_t fd, const ios::Ioctlv &request) override {
        auto session = kept_.find(fd);
        if (session == kept_.end()) return ios::kInvalid;
        std::vector<drh::Span> in = spans(request.in), out = spans(request.out);
        ios::Request current = ios::current_request();
        bool keep = (current.message || current.callback) && !current_process().iosu;
        drh::Backend &backend = drh::Backend::get();
        drh::Completion now;

        if (keep) {
            uint64_t id = next_id_++;
            session->second[id] = current;
            bool answered = backend.ioctlv(request.cmd, in, out, now, [this, fd, id, current](drh::Completion c) {
                std::thread([this, fd, id, current, c = std::move(c)] {
                    sched_enter();
                    // Gone once the handle closed: answered then, or dropped with the process.
                    auto session = kept_.find(fd);
                    if (session != kept_.end() && session->second.erase(id)) {
                        ProcessScope scope(current.process);
                        c.apply();
                        ios::answer(current, c.result);
                    }
                    sched_leave();
                }).detach();
            });
            if (!answered) return ios::kKeep;
            session->second.erase(id);
        } else {
            struct Wait {
                std::mutex mutex;
                std::condition_variable changed;
                std::optional<drh::Completion> completion;
            };
            auto wait = std::make_shared<Wait>();
            if (!backend.ioctlv(request.cmd, in, out, now, [wait](drh::Completion c) {
                    std::lock_guard lock(wait->mutex);
                    wait->completion = std::move(c);
                    wait->changed.notify_all();
                })) {
                bool locked = sched_unlock_raw();
                std::unique_lock lock(wait->mutex);
                wait->changed.wait(lock, [&] { return wait->completion.has_value(); });
                lock.unlock();
                sched_relock_raw(locked);
                now = std::move(*wait->completion);
            }
        }
        now.apply();
        return now.result;
    }
};

const ios::Registration g_ccr_cdc("/dev/ccr_cdc", std::make_unique<CcrCdc>());

} // namespace
