// Host IOS layer: IOS_Open/Close/Ioctl/Ioctlv (and the async forms) and IPCBufPool*, with the
// signatures and vector layout of the console's coreinit (IPCDriverAPI.c, IPCDriverMethods.c).
#include "ios.h"
#include "kernel.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <string_view>

namespace ios {
namespace {

// Handle table size and encoding of the IOSU kernel's client descriptor: the low 12 bits are the
// slot, the rest a generation that makes a reused slot a different handle.
constexpr uint32_t kSlotCount = 96, kSlotMask = 0xFFF, kGenerationShift = 12, kHandleMask = 0x7FFFFFFF;
constexpr uint32_t kVectorSize = 12; // pointer, length, physical address
// Far above what any manager takes: IOSU's default limit is 8, and one that needs more raises its own.
constexpr uint32_t kMaxVectors = 0x1000;

// coreinit's IPC message: command, result and handle, then the
// command's arguments from +0x24. Before submitting it, coreinit moves each buffer's address to
// +0x40 or +0x44 and each vector's to the vector's +8, and clears the fields the kernel fills with
// physical addresses (0x02035644, 0x02035710, 0x0203578C).
constexpr uint32_t kMessageResult = 0x04, kMessageHandle = 0x08, kMessageArgs = 0x24;
constexpr uint32_t kMessageBuffer1 = 0x40, kMessageBuffer2 = 0x44, kVectorAddress = 8;
enum Command : uint32_t { kOpen = 1, kClose, kRead, kWrite, kSeek, kIoctl, kIoctlv };

const bool g_log = getenv("RECOMP_IOS_LOG") != nullptr;

// Never destroyed: an IOSU thread may still look up a device while another thread exits the process.
auto &devices() {
    static auto &registry = *new std::map<std::string, std::unique_ptr<Device>, std::less<>>;
    return registry;
}
// Devices another registration replaced, for the handles still open on them.
auto &replaced() {
    static auto &list = *new std::vector<std::unique_ptr<Device>>;
    return list;
}

struct Slot {
    Device *device = nullptr;
    int32_t fd = -1;
    uint32_t handle = 0;
    std::string path;
};

// The client handles of one process.
struct HandleTable {
    std::array<Slot, kSlotCount> slots;
    // The device each slot was last opened on.
    std::array<Device *, kSlotCount> last{};
};
ProcessLocal<HandleTable> g_handles;
// The kernel numbers handles from one counter for all processes.
uint32_t g_generation = 1;

// An invalid slot is -4 and a stale generation -6, as the kernel's lookup at 0x08125450 answers.
Slot *find_slot(int32_t handle, int32_t &error) {
    uint32_t index = handle & kSlotMask;
    if (handle < 0 || index >= kSlotCount) {
        error = kInvalid;
        return nullptr;
    }
    Slot &slot = g_handles->slots[index];
    if (!slot.device || slot.fd < 0 || slot.handle != (uint32_t)handle) {
        error = kNotFound;
        return nullptr;
    }
    return &slot;
}

// Answers a request that find_slot has no slot for.
int32_t refuse(int32_t handle, int32_t error) {
    Device *device = error == kNotFound ? g_handles->last[handle & kSlotMask] : nullptr;
    return device ? device->refuse(error) : error;
}

std::string text(const char *format, ...) __attribute__((format(printf, 1, 2)));
std::string text(const char *format, ...) {
    char buffer[256];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof buffer, format, args);
    va_end(args);
    return buffer;
}

std::string result_text(int32_t result) {
    if (result == kKeep) return "kept";
    return result < 0 ? text("%d", result) : text("0x%x", result);
}

std::string handle_text(int32_t handle) {
    int32_t error;
    Slot *slot = find_slot(handle, error);
    return text("0x%x %s", (uint32_t)handle, slot ? slot->path.c_str() : "?");
}

std::string buffer_text(const Buffer &buffer) { return text("0x%x+0x%x", buffer.addr, buffer.len); }

std::string buffers_text(const BufferList &buffers) {
    std::string list = "[";
    for (const Buffer &buffer : buffers) list += (list.size() > 1 ? " " : "") + buffer_text(buffer);
    return list + "]";
}

// Logs a call when RECOMP_IOS_LOG is set. describe builds the argument text and only runs then.
template <typename Describe> int32_t traced(const char *name, int32_t result, Describe describe) {
    if (g_log) log_line("ios: %s(%s) = %s", name, describe().c_str(), result_text(result).c_str());
    return result;
}

// A NULL pointer with a length is what coreinit stops on with "IPC Fatal: NULL ... passed in IOS
// IOCTL" (fn_02033758 at 0x02033758); it returns -29 after the panic. A buffer past the window gets
// the same, so devices may use any buffer's whole length.
int32_t check_buffers(const Ioctl &request) {
    if ((!request.in.addr && request.in.len) || (!request.out.addr && request.out.len)) return kInvalidArgument;
    if (!in_window(request.in.addr, request.in.len) || !in_window(request.out.addr, request.out.len))
        return kInvalidArgument;
    return kOk;
}

// Reads the vector array: in_count input vectors, then out_count output vectors, 12 bytes each
// with the length at +4 and the address at `address` (fn_0203578C at 0x0203578C). A NULL base with
// a length is the same fatal error as above.
int32_t read_vectors(Ioctlv &request, uint32_t in_count, uint32_t out_count, uint32_t vectors,
                     uint32_t address = 0) {
    uint64_t total = (uint64_t)in_count + out_count;
    if (total > kMaxVectors || !in_window(vectors, total * kVectorSize)) return kInvalidArgument;
    for (uint32_t i = 0; i < total; i++) {
        uint32_t entry = vectors + i * kVectorSize;
        Buffer buffer{ld32(entry + address), ld32(entry + 4)};
        if (!buffer.addr && buffer.len) {
            log_line("ios: IPC Fatal: NULL vector[%u] base passed to IOS IOCTLV", i);
            return kInvalidArgument;
        }
        if (!in_window(buffer.addr, buffer.len)) return kInvalidArgument;
        (i < in_count ? request.in : request.out).push_back(buffer);
    }
    return kOk;
}

// The request a device is running, during submit or an asynchronous ioctl.
Request g_request;

int32_t do_open(const char *path, uint32_t mode) {
    Device *device = find_device(path);
    if (!device) return kNotFound;
    auto &slots = g_handles->slots;
    Slot *slot = std::find_if(slots.begin(), slots.end(), [](const Slot &s) { return !s.device; });
    if (slot == slots.end()) return kQuota;
    uint32_t index = slot - slots.begin();
    *slot = Slot{device, -1, index | ((g_generation++ << kGenerationShift) & kHandleMask), path};
    g_handles->last[index] = device;
    const uint32_t handle = slot->handle;
    g_request.handle = (int32_t)handle;
    int32_t fd = device->open(path, mode);
    if (fd == kKeep) return kKeep;
    // answer_open can publish the descriptor while the open waits, and another thread can then close it
    // and open something else in the slot.
    if (slot->handle != handle) return fd < 0 ? fd : (int32_t)handle;
    if (fd < 0) {
        *slot = Slot{};
        return fd;
    }
    slot->fd = fd;
    return handle;
}

// The handle is gone whatever the device answers (the kernel invalidates it on the close reply).
int32_t do_close(int32_t handle) {
    int32_t error;
    Slot *slot = find_slot(handle, error);
    if (!slot) return refuse(handle, error);
    // A synchronous close may wait while exit closes the other descriptors.
    int32_t fd = std::exchange(slot->fd, -1);
    int32_t result = slot->device->close(fd);
    *slot = Slot{};
    return result;
}

int32_t do_ioctl(int32_t handle, const Ioctl &request) {
    int32_t error;
    Slot *slot = find_slot(handle, error);
    return slot ? slot->device->ioctl(slot->fd, request) : refuse(handle, error);
}

int32_t do_ioctlv(int32_t handle, const Ioctlv &request) {
    int32_t error;
    Slot *slot = find_slot(handle, error);
    return slot ? slot->device->ioctlv(slot->fd, request) : refuse(handle, error);
}

std::string describe(int32_t handle, const Ioctl &request) {
    return handle_text(handle) + text(", cmd 0x%x, in ", request.cmd) + buffer_text(request.in) + ", out " +
           buffer_text(request.out);
}

std::string describe(int32_t handle, const Ioctlv &request) {
    return handle_text(handle) + text(", cmd 0x%x, in ", request.cmd) + buffers_text(request.in) + ", out " +
           buffers_text(request.out);
}

// Asynchronous calls do their work at once and deliver the result to the callback on a thread of
// their own, as the IPC driver threads do (fn_02036AC0 at 0x02036AC0 calls callback(result, context)).
struct Completion {
    uint32_t callback;
    int32_t result;
    uint32_t context;
};
// Each process has its own callback thread, since the callbacks are its guest code.
struct Completions {
    std::deque<Completion> queue;
    bool thread_started = false;
};
ProcessLocal<Completions> g_completions;

void completion_thread(PPCContext *c) {
    sched_enter();
    for (;;) {
        auto &pending = g_completions->queue;
        while (pending.empty()) sched_wait(&pending);
        Completion done = pending.front();
        pending.pop_front();
        sched_leave();
        if (g_log)
            log_line("ios: callback 0x%x(%s, 0x%x)", done.callback, result_text(done.result).c_str(), done.context);
        guest_call(c, done.callback, (uint32_t)done.result, done.context);
        sched_enter();
    }
}

void complete_later(uint32_t callback, int32_t result, uint32_t context) {
    if (result == kKeep) return;
    Completions &completions = *g_completions;
    if (!completions.thread_started) {
        completions.thread_started = true;
        start_system_thread("IPC callbacks", completion_thread);
    }
    completions.queue.push_back({callback, result, context});
    sched_notify(&completions.queue);
}

} // namespace

void register_device(const char *prefix, std::unique_ptr<Device> device) {
    std::unique_ptr<Device> &registered = devices()[prefix];
    if (registered) replaced().push_back(std::move(registered));
    registered = std::move(device);
}

Device *find_device(const char *path, size_t *length) {
    std::string_view sv(path);
    auto &reg = devices();
    if (auto exact = reg.find(sv); exact != reg.end()) {
        if (length) *length = sv.size();
        return exact->second.get();
    }
    Device *found = nullptr;
    size_t found_length = 0;
    for (auto &[prefix, device] : reg) {
        if (prefix.size() < found_length || !sv.starts_with(prefix)) continue;
        found = device.get();
        found_length = prefix.size();
    }
    if (length) *length = found_length;
    return found;
}

int32_t open(const char *path, uint32_t mode) {
    int32_t result = do_open(path, mode);
    return traced("IOS_Open", result, [&] { return text("\"%s\", mode %u", path, mode); });
}

int32_t close(int32_t handle) {
    std::string target = g_log ? handle_text(handle) : "";
    int32_t result = do_close(handle);
    return traced("IOS_Close", result, [&] { return target; });
}

int32_t ioctl(int32_t handle, const Ioctl &request) {
    int32_t result = check_buffers(request);
    if (result == kOk) result = do_ioctl(handle, request);
    return traced("IOS_Ioctl", result, [&] { return describe(handle, request); });
}

namespace {
int32_t answered(int32_t result, int32_t handle) {
    if (result == kKeep) fatal("a synchronous request on %s was kept", handle_text(handle).c_str());
    return result;
}

// coreinit's request holds a name of up to 0x1F characters and answers -5 for a longer one
// (fn_02035554 at 0x02035554).
constexpr uint32_t kNameSize = 0x20;

// Opens the name at a guest address. The device gets a copy, which the guest cannot change once its
// length is checked.
int32_t open_guest(uint32_t address, uint32_t mode) {
    if (!address) return kInvalidArgument;
    const char *guest = (const char *)host(address);
    size_t limit = std::min<uint64_t>(kNameSize, (1ull << 32) - address);
    size_t length = strnlen(guest, limit);
    if (length == limit) return kMax;
    char name[kNameSize];
    memcpy(name, guest, length);
    name[length] = 0;
    return open(name, mode);
}
} // namespace

namespace {
int32_t ioctlv_at(int32_t handle, uint32_t cmd, uint32_t in_count, uint32_t out_count, uint32_t vectors,
                  uint32_t address) {
    Ioctlv request{cmd, {}, {}};
    int32_t result = read_vectors(request, in_count, out_count, vectors, address);
    if (result == kOk) result = do_ioctlv(handle, request);
    return traced("IOS_Ioctlv", result, [&] { return describe(handle, request); });
}
} // namespace

int32_t ioctlv(int32_t handle, uint32_t cmd, uint32_t in_count, uint32_t out_count, uint32_t vectors) {
    return ioctlv_at(handle, cmd, in_count, out_count, vectors, 0);
}

Request current_request() { return g_request; }

void answer(const Request &request, int32_t result) {
    if (request.callback) return complete_later(request.callback, result, request.context);
    st32(request.message + kMessageResult, (uint32_t)result);
    kernel::complete_ipc(request.core, request.message);
}

void answer_open(const Request &request, int32_t fd) {
    Slot &slot = g_handles->slots[request.handle & kSlotMask];
    // Publish even a synchronous descriptor before waking the caller. Exit may run first.
    if (fd < 0) slot = Slot{};
    else slot.fd = fd;
    if (request.message || request.callback) answer(request, fd < 0 ? fd : request.handle);
}

void close_process() {
    for (Slot &slot : g_handles->slots) {
        if (slot.device && slot.fd >= 0) slot.device->close(slot.fd);
        slot = Slot{};
    }
}

bool submit(uint32_t message, uint32_t core) {
    auto arg = [&](uint32_t n) { return ld32(message + kMessageArgs + 4 * n); };
    uint32_t command = ld32(message), buffer1 = ld32(message + kMessageBuffer1);
    int32_t handle = (int32_t)ld32(message + kMessageHandle), result;
    g_request = {message, core, handle, tls_process};
    switch (command) {
    case kOpen:
        result = open_guest(buffer1, arg(2));
        break;
    case kClose:
        result = close(handle);
        break;
    case kIoctl:
        result = ioctl(handle, {arg(0), {buffer1, arg(2)}, {ld32(message + kMessageBuffer2), arg(4)}});
        break;
    case kIoctlv:
        result = ioctlv_at(handle, arg(0), arg(1), arg(2), buffer1, kVectorAddress);
        break;
    default:
        // No host device reads, writes or seeks.
        log_line("ios: IPC command %u on %s is not implemented", command, handle_text(handle).c_str());
        result = kInvalid;
    }
    g_request = {};
    if (result == kKeep) return false;
    st32(message + kMessageResult, (uint32_t)result);
    return true;
}

namespace {
// Runs an asynchronous request as the current request, so that a device can keep it and answer it
// later with its callback.
template <typename Body> void run_async(int32_t handle, uint32_t callback, uint32_t context, Body body) {
    Request previous = g_request;
    g_request = {0, 0, handle, tls_process, callback, context};
    int32_t result = body();
    g_request = previous;
    complete_later(callback, result, context);
}
} // namespace

int32_t ioctl_async(int32_t handle, const Ioctl &request, uint32_t callback, uint32_t context) {
    int32_t result = callback ? check_buffers(request) : kInvalidArgument;
    if (result == kOk) run_async(handle, callback, context, [&] { return do_ioctl(handle, request); });
    return traced("IOS_IoctlAsync", result, [&] {
        return describe(handle, request) + text(", callback 0x%x, context 0x%x", callback, context);
    });
}

int32_t ioctlv_async(int32_t handle, uint32_t cmd, uint32_t in_count, uint32_t out_count, uint32_t vectors,
                     uint32_t callback, uint32_t context) {
    Ioctlv request{cmd, {}, {}};
    int32_t result = callback ? read_vectors(request, in_count, out_count, vectors) : kInvalidArgument;
    if (result == kOk) run_async(handle, callback, context, [&] { return do_ioctlv(handle, request); });
    return traced("IOS_IoctlvAsync", result, [&] {
        return describe(handle, request) + text(", callback 0x%x, context 0x%x", callback, context);
    });
}

} // namespace ios

// (name, mode): the handle or a negative error.
HLE(IOS_Open) { RETURN(ios::open_guest(ARG(0), ARG(1))); }

HLE(IOS_Close) { RETURN(ios::close(ARG(0))); }

// (handle, cmd, in, in length, out, out length)
HLE(IOS_Ioctl) { RETURN(ios::answered(ios::ioctl(ARG(0), {ARG(1), {ARG(2), ARG(3)}, {ARG(4), ARG(5)}}), ARG(0))); }

// (handle, cmd, input vector count, output vector count, vectors)
HLE(IOS_Ioctlv) { RETURN(ios::answered(ios::ioctlv(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4)), ARG(0))); }

// As IOS_Ioctl and IOS_Ioctlv, with (callback, context) after the arguments. The callback
// receives the result as (result, context).
HLE(IOS_IoctlAsync) {
    RETURN(ios::ioctl_async(ARG(0), {ARG(1), {ARG(2), ARG(3)}, {ARG(4), ARG(5)}}, ARG(6), ARG(7)));
}

HLE(IOS_IoctlvAsync) { RETURN(ios::ioctlv_async(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6))); }

namespace {

// IPCBufPool: a pool of fixed-size buffers for IPC requests, carved out of a guest memory range
// the way coreinit does (fn_02032084 at 0x02032084): the header and the free queue come first,
// then the buffers, 0x40-aligned and in multiples of 0x40 bytes. The pool is the 4-aligned start of
// the range. Free buffers are handed out in the order they were freed.
struct Pool {
    uint32_t buffers = 0, buffer_size = 0, count = 0;
    std::vector<uint32_t> ring;
    std::vector<uint8_t> is_free;
    uint32_t head = 0, tail = 0, free_count = 0;
};
ProcessLocal<std::map<uint32_t, Pool>> g_pools;

constexpr uint32_t kPoolHeaderSize = 0x6b;

uint32_t align_up(uint32_t value, uint32_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

Pool *find_pool(uint32_t handle) {
    auto found = g_pools->find(handle);
    return found == g_pools->end() ? nullptr : &found->second;
}

} // namespace

// (range, range size, buffer size, count out, flags): the pool, or 0. The flags word is stored by
// coreinit but nothing reads it.
HLE(IPCBufPoolCreate) {
    uint32_t range = ARG(0), size = ARG(1), buffer_size = ARG(2), count_out = ARG(3);
    if (count_out) st32(count_out, 0);
    if (!range || !size || !ios::in_window(range, size) || !buffer_size || buffer_size > 0xFFFFFFC0) RETURN(0);
    memset(host(range), 0, size);
    uint32_t pool = align_up(range, 4);
    uint32_t queue = (pool + kPoolHeaderSize) & ~3u;
    if (size <= queue - range) RETURN(0);
    uint32_t aligned_size = align_up(buffer_size, 0x40);
    uint32_t slots = (size - (queue - range)) / aligned_size;
    if (slots < 2) RETURN(0);
    // The queue of free buffers takes 4 bytes per slot out of the same range.
    uint32_t queue_size = slots * 4;
    uint32_t count = queue_size < aligned_size ? slots - 1 : slots - queue_size / aligned_size - 1;
    Pool &created = (*g_pools)[pool];
    created.buffers = align_up(queue + queue_size, 0x40);
    created.buffer_size = aligned_size;
    created.count = count;
    created.ring.resize(count);
    created.is_free.assign(count, 1);
    for (uint32_t i = 0; i < count; i++) created.ring[i] = i;
    created.head = 0;
    created.tail = 0;
    created.free_count = count;
    if (count_out) st32(count_out, count);
    RETURN(pool);
}

// (pool, size): a buffer, or 0 when the size is larger than the pool's buffers or none is free.
HLE(IPCBufPoolAllocate) {
    Pool *pool = find_pool(ARG(0));
    if (!pool || ARG(1) > pool->buffer_size || pool->free_count == 0) RETURN(0);
    uint32_t index = pool->ring[pool->head];
    if (++pool->head == pool->count) pool->head = 0;
    pool->free_count--;
    pool->is_free[index] = 0;
    RETURN(pool->buffers + index * pool->buffer_size);
}

// (pool, buffer): 0, or -4 for an address that is not one of the pool's buffers. Any address
// inside a buffer frees it.
HLE(IPCBufPoolFree) {
    Pool *pool = find_pool(ARG(0));
    if (!pool || ARG(1) < pool->buffers) RETURN(ios::kInvalid);
    uint32_t index = (ARG(1) - pool->buffers) / pool->buffer_size;
    if (index >= pool->count || pool->is_free[index]) RETURN(ios::kInvalid);
    pool->is_free[index] = 1;
    pool->ring[pool->tail] = index;
    if (++pool->tail == pool->count) pool->tail = 0;
    pool->free_count++;
    RETURN(0);
}

// (pool, out): the buffer size, the number of buffers and how many are free.
HLE(IPCBufPoolGetAttributes) {
    Pool *pool = find_pool(ARG(0));
    if (!pool) RETURN(ios::kInvalid);
    st32(ARG(1), pool->buffer_size);
    st32(ARG(1) + 4, pool->count);
    st32(ARG(1) + 8, pool->free_count);
    RETURN(0);
}
