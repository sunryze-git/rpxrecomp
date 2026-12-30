// IOSU's resource managers and IPC: the paths recompiled processes register, the handles their clients open,
// and requests passed to a manager's queue as the kernel's 0xB4-byte request objects. A path no
// recompiled process registers goes to the host's devices (ios.h), which then read and write IOSU
// memory, and the host stands in for the processes the bundle lacks as MCP starts their services.
// What processes write to MCP's /dev/syslog also goes to the IOSU log.
//
// The PowerPC side reaches the managers through a host device registered under each path
// (Bridge): its requests come from the PowerPC process's client identity, with their buffers
// copied into IOSU memory and back.
#include "ios.h"
#include "iosu.h"
#include "iosu_kernel.h"
#include "recomp_abi.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <thread>

namespace iosu {
namespace {

constexpr uint32_t kRequestBase = 0x0814400C, kRequestSize = 0xB4, kRequestCount = 256;
constexpr uint32_t kHandleSlots = 96, kClientCount = 22;
constexpr uint32_t kEmbeddedVectors = 8, kVectorSize = 12, kMaxVectors = 0x1000;
// Request fields: the public 0x38 bytes a manager reads, then the embedded vector copies.
constexpr uint32_t kCommand = 0x00, kResult = 0x04, kFd = 0x08, kCpu = 0x10, kClientPid = 0x14, kTitleId = 0x18,
                   kGroupId = 0x20, kArgs = 0x24;
constexpr uint32_t kVectors = 0x54;
enum Command : uint32_t {
    kOpen = 1,
    kClose,
    kRead,
    kWrite,
    kSeek,
    kIoctl,
    kIoctlv,
    kReply,
    kSuspend = 12,
    kResume,
    kServiceMessage
};
// The result of a request whose manager unregisters.
constexpr int32_t kUnregistered = -41;

struct Manager {
    // The key of the client policies that admit an open (SetResourceManagerMetadata).
    uint32_t pid = 0, queue = 0, vector_limit = kEmbeddedVectors, key = 0;
};
// Never destroyed, as the rest of the kernel's state (iosu.cpp).
std::map<std::string, Manager> &g_managers = *new std::map<std::string, Manager>;

// A manager the kernel implements itself, called on the client's thread with the kernel lock held.
class Node {
public:
    virtual ~Node() = default;
    virtual int32_t ioctl(uint32_t pid, uint32_t cmd, uint32_t in, uint32_t in_size, uint32_t out, uint32_t out_size) {
        return kInvalid;
    }
};
std::map<std::string, std::unique_ptr<Node>> &g_nodes = *new std::map<std::string, std::unique_ptr<Node>>;

struct Handle {
    enum class State { Free, Opening, Open } state = State::Free;
    uint32_t value = 0;
    std::string path;
    // Exactly one of these serves the handle.
    const Manager *manager = nullptr;
    Node *node = nullptr;
    ios::Device *device = nullptr;
    int32_t fd = -1;
    uint64_t title = 0;
    uint32_t group = 0;
};
// The handles of each client: IOSU processes 0 to 13, then the PowerPC processes.
std::array<std::array<Handle, kHandleSlots>, kClientCount> &g_handles =
    *new std::array<std::array<Handle, kHandleSlots>, kClientCount>;
uint32_t g_handle_generation = 1;
// The title and group of each client, which its requests carry. MCP sets them (system call 0x4A) as
// it launches a title.
std::array<uint64_t, kClientCount> &g_client_titles = *new std::array<uint64_t, kClientCount>;
std::array<uint32_t, kClientCount> &g_client_groups = *new std::array<uint32_t, kClientCount>;

// Each client's policies: an open needs the first record whose
// key is the manager's or the wildcard, and passes its two words to the manager.
struct Policy {
    uint32_t key = kUnusedKey, high = 0, low = 0;
    static constexpr uint32_t kUnusedKey = 0xFFFFFFFF, kWildcard = 0x7FFFFFFF;
};
constexpr uint32_t kPolicyCount = 20;
std::array<std::array<Policy, kPolicyCount>, kClientCount> &g_policies =
    *new std::array<std::array<Policy, kPolicyCount>, kClientCount>;

Policy *find_policy(uint32_t client, uint32_t key) {
    for (Policy &policy : g_policies[client])
        if (policy.key == key || policy.key == Policy::kWildcard) return &policy;
    return nullptr;
}

// 0x081260a8: a payload updates the record that matches or takes the first unused one; a zero
// payload removes the record that matches.
int32_t set_policy(uint32_t client, uint32_t key, uint32_t high, uint32_t low) {
    if (client >= kClientCount || (int32_t)key < 0) return kInvalidArgument;
    Policy *policy = find_policy(client, key);
    if (!high && !low) {
        if (policy) *policy = Policy{};
        return kOk;
    }
    if (policy) {
        policy->high = high;
        policy->low = low;
        return kOk;
    }
    for (Policy &free : g_policies[client])
        if (free.key == Policy::kUnusedKey) {
            free = Policy{key, high, low};
            return kOk;
        }
    return kNoRequest;
}

// 0x08126228: only key 0, with every bit.
void reset_policies(uint32_t client) {
    g_policies[client].fill(Policy{});
    set_policy(client, 0, 0xFFFFFFFF, 0xFFFFFFFF);
}

Handle *reserve_handle(uint32_t client) {
    auto &slots = g_handles[client];
    auto free =
        std::find_if(slots.begin(), slots.end(), [](const Handle &h) { return h.state == Handle::State::Free; });
    if (free == slots.end()) return nullptr;
    *free =
        Handle{Handle::State::Opening, (uint32_t)(free - slots.begin()) | ((g_handle_generation++ << 12) & 0x7FFFFFFF)};
    free->title = g_client_titles[client];
    free->group = g_client_groups[client];
    return &*free;
}

Handle *find_handle(uint32_t client, int32_t value, int32_t &error) {
    uint32_t slot = value & 0xFFF;
    if (value < 0 || slot >= kHandleSlots) {
        error = kInvalid;
        return nullptr;
    }
    Handle &handle = g_handles[client][slot];
    if (handle.state != Handle::State::Open || handle.value != (uint32_t)value) {
        error = kNotFound;
        return nullptr;
    }
    return &handle;
}

// Where a reply goes: a waiting thread, a queue of the client, or the kernel itself.
struct Completion {
    Thread *waiter = nullptr;
    uint32_t queue = 0, message = 0;
    std::function<void(Lock &, int32_t)> done;
};

struct Request {
    bool used = false;
    uint32_t command = 0, client = 0;
    const Manager *manager = nullptr;
    Handle *handle = nullptr;
    Completion completion;
};
std::array<Request, kRequestCount> &g_requests = *new std::array<Request, kRequestCount>;
// 1 = free, 0 = in use (4 * 64 = 256 bits).
uint64_t g_request_free[4] = {~0ull, ~0ull, ~0ull, ~0ull};

inline void mark_request_free(uint32_t index) { g_request_free[index >> 6] |= 1ull << (index & 63); }
inline void mark_request_used(uint32_t index) { g_request_free[index >> 6] &= ~(1ull << (index & 63)); }

uint32_t request_address(uint32_t index) { return kRequestBase + index * kRequestSize; }

void complete(Lock &lock, Completion &completion, int32_t result) {
    if (completion.waiter) {
        wake(completion.waiter, result);
    } else if (completion.queue) {
        ist32(completion.message + kCommand, kReply);
        ist32(completion.message + kResult, (uint32_t)result);
        send_message(completion.queue, completion.message);
    } else if (completion.done) {
        completion.done(lock, result);
    }
}

// Copies an ioctlv's vector array into the request when it is short, as the kernel does
// (0x081275f4); a longer one stays the client's. Zero-length vectors lose their address.
void copy_vectors(uint32_t request, uint32_t vectors, uint32_t count) {
    uint32_t array = vectors;
    if (count <= kEmbeddedVectors) {
        array = request + kVectors;
        memcpy(IMEM(array), IMEM(vectors), count * kVectorSize);
    }
    for (uint32_t i = 0; i < count; i++)
        if (!ild32(array + i * kVectorSize + 4)) ist32(array + i * kVectorSize, 0);
    ist32(request + kArgs + 12, array);
}

// Passes a request to a manager's queue; the reply reaches the completion.
int32_t send_request(uint32_t client, Handle *handle, const Manager &manager, uint32_t command,
                     const std::array<uint32_t, 5> &args, Completion completion) {
    uint32_t index = kRequestCount;
    for (uint32_t w = 0; w < 4; w++) {
        if (g_request_free[w]) {
            index = w * 64 + (uint32_t)std::countr_zero(g_request_free[w]);
            break;
        }
    }
    if (index == kRequestCount) return kNoRequest;
    Request *free = &g_requests[index];
    uint32_t address = request_address(index);
    memset(IMEM(address), 0, kRequestSize);
    ist32(address + kCommand, command);
    ist32(address + kFd, handle && command != kOpen ? handle->fd : 0);
    ist32(address + kCpu, client < kProcessCount ? 0 : 1);
    ist32(address + kClientPid, client);
    // A late close can belong to the previous title in this partition.
    const bool closing = handle && command == kClose && client >= kProcessCount;
    uint64_t title = closing ? handle->title : g_client_titles[client];
    ist32(address + kTitleId, (uint32_t)(title >> 32));
    ist32(address + kTitleId + 4, (uint32_t)title);
    ist32(address + kGroupId, closing ? handle->group : g_client_groups[client]);
    for (uint32_t i = 0; i < 5; i++) ist32(address + kArgs + 4 * i, args[i]);
    if (command == kIoctlv) copy_vectors(address, args[3], args[1] + args[2]);
    // The kernel's own opens have no name in IOSU memory: it goes where an ioctlv's vectors would.
    if (command == kOpen && !args[0]) {
        strncpy((char *)IMEM(address + kVectors), handle->path.c_str(), kEmbeddedVectors * kVectorSize - 1);
        ist32(address + kArgs, address + kVectors);
    }
    // MCP's syslog service keeps the lines processes write in its rings; the IOSU log gets them too.
    if (command == kWrite && handle && handle->path == "/dev/syslog" && args[0])
        log_line_for(client, std::string((const char *)IMEM(args[0]),
                                         strnlen((const char *)IMEM(args[0]),
                                                 std::min<uint64_t>(args[1], (1ull << 32) - args[0]))));
    *free = Request{true, command, client, &manager, handle, std::move(completion)};
    mark_request_used(index);
    int32_t result = send_message(manager.queue, address);
    if (result < 0) {
        *free = Request{};
        mark_request_free(index);
    }
    return result;
}

// Whether a manager may take an ioctlv of this many vectors.
bool vectors_fit(const Manager &manager, uint32_t in_count, uint32_t out_count) {
    uint64_t total = (uint64_t)in_count + out_count;
    return total <= manager.vector_limit;
}

// The process each IOSU process is to the host's devices: its memory is IOSU's address space.
const RecompBundle g_host_bundle{};
Process *host_process(uint32_t pid) {
    static std::array<Process *, kProcessCount> processes;
    if (!processes[pid]) {
        processes[pid] = new Process(true);
        processes[pid]->mem = IMEM(0);
        processes[pid]->bundle = &g_host_bundle;
    }
    return processes[pid];
}

// A host device's answer for a request: open, close, ioctl or ioctlv. Runs under the runtime
// lock as the client's IOSU process.
int32_t call_device(Handle &handle, uint32_t pid, uint32_t command, const std::array<uint32_t, 5> &args) {
    ProcessScope scope(host_process(pid));
    ios::Device &device = *handle.device;
    switch (command) {
    case kOpen: return device.open(handle.path.c_str(), args[2]);
    case kClose: return device.close(handle.fd);
    // MCP starts and stops each service; a host device is always ready.
    case kSuspend:
    case kResume:
    case kServiceMessage: return kOk;
    // Devices may use any buffer's whole length, so each must end within IOSU's memory.
    case kIoctl:
        if (!ios::in_window(args[1], args[2]) || !ios::in_window(args[3], args[4])) return kInvalidArgument;
        return device.ioctl(handle.fd, {args[0], {args[1], args[2]}, {args[3], args[4]}});
    case kIoctlv: {
        ios::Ioctlv request{args[0], {}, {}};
        const uint64_t total = (uint64_t)args[1] + args[2];
        if (total > kMaxVectors || !ios::in_window(args[3], total * kVectorSize)) return kInvalidArgument;
        for (uint32_t i = 0; i < total; i++) {
            uint32_t entry = args[3] + i * kVectorSize;
            const ios::Buffer buffer{ild32(entry), ild32(entry + 4)};
            if (!ios::in_window(buffer.addr, buffer.len)) return kInvalidArgument;
            (i < args[1] ? request.in : request.out).push_back(buffer);
        }
        return device.ioctlv(handle.fd, request);
    }
    }
    return kInvalid;
}

int32_t call_node(Handle &handle, uint32_t pid, uint32_t command, const std::array<uint32_t, 5> &args) {
    switch (command) {
    case kOpen:
    case kClose:
    case kSuspend:
    case kResume:
    case kServiceMessage: return kOk;
    case kIoctl: return handle.node->ioctl(pid, args[0], args[1], args[2], args[3], args[4]);
    }
    return kInvalid;
}

// The open and close bookkeeping of a finished request, and the result its client sees.
int32_t settle(uint32_t command, Handle *handle, int32_t result) {
    if (!handle) return result;
    if (command == kOpen) {
        if (result < 0) {
            *handle = Handle{};
            return result;
        }
        handle->fd = result;
        handle->state = Handle::State::Open;
        return (int32_t)handle->value;
    }
    if (command == kClose) *handle = Handle{};
    return result;
}

// An exited client cannot retry. Keep its descriptor until the manager accepts a close or
// unregisters. The generation also protects a slot reused while the runtime lock was held.
struct PendingClose {
    uint32_t client;
    int32_t value;
};
auto &g_pending_closes = *new std::vector<PendingClose>;

bool try_close(PendingClose close) {
    int32_t error;
    Handle *handle = find_handle(close.client, close.value, error);
    if (!handle || !handle->manager) return true;
    int32_t result = send_request(close.client, handle, *handle->manager, kClose, {}, {});
    if (result == kFull || result == kNoRequest) return false;
    if (result < 0) settle(kClose, handle, result);
    return true;
}

void close_on_exit(uint32_t client, int32_t value) {
    PendingClose close{client, value};
    if (!try_close(close)) g_pending_closes.push_back(close);
}

// The longest prefix of the path that a manager or the kernel serves.
template<typename Map>
typename Map::mapped_type *longest_prefix(Map &map, const std::string &path, size_t &length) {
    typename Map::mapped_type *found = nullptr;
    for (auto &[prefix, value] : map) {
        if (prefix.size() < length || path.compare(0, prefix.size(), prefix) != 0) continue;
        found = &value;
        length = prefix.size();
    }
    return found;
}

// A request from an IOSU process or the kernel: to a recompiled manager, the kernel's own, or a
// host device. Synchronous calls wait for the reply on the calling thread.
int32_t request(Lock &lock, uint32_t client, Handle *handle, uint32_t command, const std::array<uint32_t, 5> &args,
                Completion completion) {
    if (handle->manager) {
        if (command == kIoctlv && !vectors_fit(*handle->manager, args[1], args[2])) {
            if (completion.waiter) return kInvalidArgument;
            complete(lock, completion, kInvalidArgument);
            return kOk;
        }
        Thread *waiter = completion.waiter;
        int32_t result = send_request(client, handle, *handle->manager, command, args, std::move(completion));
        if (result < 0) {
            settle(command, handle, result);
            return result;
        }
        return waiter ? wait(lock, &waiter->reply) : kOk;
    }
    int32_t result;
    if (handle->node) result = call_node(*handle, client, command, args);
    else result = outside(lock, [&] { return call_device(*handle, client, command, args); });
    // A request a host device keeps (an FSA attach event) is never answered here.
    if (result == ios::kKeep) return completion.waiter ? wait(lock, &completion.waiter->reply) : kOk;
    result = settle(command, handle, result);
    if (completion.waiter) return result;
    complete(lock, completion, result);
    return kOk;
}

int32_t open(Lock &lock, uint32_t client, const std::string &path, uint32_t path_address, uint32_t mode,
             Completion completion) {
    Handle *handle = reserve_handle(client);
    if (!handle) return kMax;
    handle->path = path;
    size_t length = 0;
    handle->manager = longest_prefix(g_managers, path, length);
    if (!handle->manager) {
        // The kernel's node or the host's device, whichever has the longer prefix.
        size_t node_length = 0, device_length = 0;
        auto *node = longest_prefix(g_nodes, path, node_length);
        handle->device = ios::find_device(path.c_str(), &device_length);
        if (node && (!handle->device || node_length >= device_length)) {
            handle->node = node->get();
            handle->device = nullptr;
        }
    }
    if (!handle->manager && !handle->node && !handle->device) {
        *handle = Handle{};
        static std::set<std::string> &reported = *new std::set<std::string>;
        if (reported.insert(path).second) log_line("iosu: nothing serves %s", path.c_str());
        return kNotFound;
    }
    // (name, name length, mode, the client's policy for the manager)
    std::array<uint32_t, 5> args{path_address, (uint32_t)path.size() + 1, mode, 0xFFFFFFFF, 0xFFFFFFFF};
    if (handle->manager) {
        const Policy *policy = find_policy(client, handle->manager->key);
        if (!policy) {
            *handle = Handle{};
            return kAccess;
        }
        args[3] = policy->high;
        args[4] = policy->low;
    }
    return request(lock, client, handle, kOpen, args, std::move(completion));
}

// A request the kernel sends itself to a manager, for a client; `next` gets the result.
void kernel_request(uint32_t client, Handle *handle, uint32_t command, const std::array<uint32_t, 5> &args,
                    std::function<void(int32_t)> next) {
    // A chained request may find the handle cleared by unregistering its manager, or reused.
    if (command != kOpen && (!handle->manager || handle->state != Handle::State::Open)) return next(kUnregistered);
    Completion completion;
    completion.done = [next](Lock &, int32_t result) { next(result); };
    int32_t result = send_request(client, handle, *handle->manager, command, args, std::move(completion));
    if (result < 0) next(settle(command, handle, result));
}

// A handle for the kernel's own requests to a manager; null when none is registered or free.
Handle *kernel_open_handle(uint32_t client, const std::string &path) {
    auto found = g_managers.find(path);
    if (found == g_managers.end()) return nullptr;
    Handle *handle = reserve_handle(client);
    if (!handle) return nullptr;
    handle->path = path;
    handle->manager = &found->second;
    return handle;
}

std::array<uint32_t, 5> kernel_open_args(const Handle &handle, uint32_t mode) {
    return {0, (uint32_t)handle.path.size() + 1, mode, 0xFFFFFFFF, 0xFFFFFFFF};
}

// Ends the kernel's use of a handle, then frees its block. Unregistering the manager clears the handle,
// and another open may have taken its slot: `value` is the handle's value from when it was opened.
void close_kernel_handle(uint32_t client, Handle *handle, uint32_t value, uint32_t block) {
    if (handle->state != Handle::State::Open || handle->value != value) return bridge_free(block);
    kernel_request(client, handle, kClose, {}, [block](int32_t) { bridge_free(block); });
}

// The services of the IOSU processes the host stands in for, which MCP starts with the others.
// Each registers with MCP's
// /dev/pm as its process would (AUXIL 0xe500a48c): it names the service (0xE0), then reports it
// registered with the index it got (0xE1). A host device under the path, or an idle node, takes
// MCP's open and resume.
struct HostService {
    uint32_t pid;
    const char *path;
};
constexpr HostService kHostServices[] = {
    {3, "/dev/crypto"},      {5, "/dev/ahcimgr"},
    {4, "/dev/usbproc1"},    {4, "/dev/usb_cdc"},
    {13, "/dev/testproc1"},  {5, "/dev/mmc"},
    {5, "/dev/odm"},         {5, "/dev/shdd"},
    {5, "/dev/fla"},         {5, "/dev/dk"},
    {5, "/dev/ramdisk_svc"}, {5, "/dev/df"},
    {5, "/dev/atfs"},        {5, "/dev/isfs"},
    {5, "/dev/wfs"},         {5, "/dev/fat"},
    {5, "/dev/rbfs"},        {5, "/dev/scfm"},
    {5, "/dev/md"},          {5, "/dev/pcfs"},
    {4, "/dev/usbproc2"},    {4, "/dev/usb_hid"},
    {4, "/dev/usb_uac"},     {4, "/dev/usb_midi"},
    {6, "/dev/ccr_io"},      {6, "/dev/usb/early_btrm"},
    {13, "/dev/testproc2"},  {4, "/dev/ums"},
    {6, "/dev/wifi24"},      {7, "/dev/network"},
    {7, "/dev/nsec"},        {6, "/dev/usb/btrm"},
    {6, "/dev/ifuds"},       {6, "/dev/udscntrl"},
    {7, "/dev/dlp"},         {7, "/dev/ac_main"},
    {5, "/dev/tcp_pcfs"},    {11, "/dev/boss"},
    {11, "/dev/nim"},        {7, "/dev/ndm"},
};
constexpr uint32_t kPmName = 0xE0, kPmRegistered = 0xE1, kPmNameSize = 0x21;
// The processes the bundle recompiles, by PID bit.
uint32_t g_recompiled;

// A service with nothing behind it: it takes part in MCP's start and stop, and refuses requests.
class IdleService : public Node {
    std::string path;
    std::set<uint32_t> reported;

public:
    explicit IdleService(std::string path) : path(std::move(path)) {}
    int32_t ioctl(uint32_t pid, uint32_t cmd, uint32_t, uint32_t, uint32_t, uint32_t) override {
        if (reported.insert(cmd).second)
            log_line("iosu: %s sends %s ioctl 0x%x, which has no stand-in", process_name(pid), path.c_str(), cmd);
        return kInvalid;
    }
};

void register_host_service(const HostService &service) {
    uint32_t block = bridge_alloc(kPmNameSize + 4);
    Handle *handle = block ? kernel_open_handle(service.pid, "/dev/pm") : nullptr;
    if (!handle) {
        if (block) bridge_free(block);
        log_line("iosu: %s cannot register %s with MCP", process_name(service.pid), service.path);
        return;
    }
    memset(IMEM(block), 0, kPmNameSize + 4);
    strncpy((char *)IMEM(block), service.path, kPmNameSize - 1);
    uint32_t pid = service.pid, value = handle->value;
    std::string path = service.path;
    auto fail = [pid, path, handle, value, block](const char *step, int32_t result) {
        log_line("iosu: %s's %s for %s fails: %d", process_name(pid), step, path.c_str(), result);
        close_kernel_handle(pid, handle, value, block);
    };
    kernel_request(pid, handle, kOpen, kernel_open_args(*handle, 0), [=](int32_t result) {
        if (result < 0) {
            log_line("iosu: %s cannot open /dev/pm: %d", process_name(pid), result);
            bridge_free(block);
            return;
        }
        kernel_request(pid, handle, kIoctl, {kPmName, block, kPmNameSize, 0, 0}, [=](int32_t index) {
            if (index < 0) return fail("naming", index);
            ist32(block + kPmNameSize, (uint32_t)index);
            kernel_request(pid, handle, kIoctl, {kPmRegistered, block + kPmNameSize, 4, 0, 0}, [=](int32_t result) {
                if (result < 0) return fail("registration", result);
                kernel_request(pid, handle, kClose, {}, [block](int32_t) { bridge_free(block); });
            });
        });
    });
}

// Once MCP's /dev/pm is there, as the processes start after MCP.
void register_host_services() {
    for (const HostService &service : kHostServices) {
        if (g_recompiled >> service.pid & 1) continue;
        size_t length = 0;
        ios::find_device(service.path, &length);
        if (length < strlen(service.path)) g_nodes[service.path] = std::make_unique<IdleService>(service.path);
        register_host_service(service);
    }
}

std::string read_path(uint32_t address) {
    if (!address) return {};
    return std::string((const char *)IMEM(address), strnlen((const char *)IMEM(address), 0x40));
}

int32_t reply(Lock &lock, uint32_t pid, uint32_t address, int32_t result) {
    uint32_t index = (address - kRequestBase) / kRequestSize;
    if (address < kRequestBase || index >= kRequestCount || request_address(index) != address) return kInvalid;
    Request &request = g_requests[index];
    if (!request.used || request.manager->pid != pid) return kInvalid;
    Request done = std::move(request);
    request = Request{};
    mark_request_free(index);
    ipc_retry_closes();
    complete(lock, done.completion, settle(done.command, done.handle, result));
    return kOk;
}

// A PowerPC process's RAM partition (RAMPID): the foreground application's, 7, for the Menu and games
// (UPIDs 2 and 15), the overlay's, 4, for the applets the HOME Menu opens (UPIDs 3, 4 and 7 to 12),
// and otherwise its UPID. ACP finds
// the foreground application's title by that partition's client. Its client identity is 14 plus the
// partition.
uint32_t ppc_partition(uint32_t upid) {
    if (upid == 2 || upid == 15) return 7;
    if (upid == 3 || upid == 4 || (upid >= 7 && upid <= 12)) return 4;
    return upid;
}

// The client a PowerPC process's requests come from. Root, which MCP does not launch, has its
// program's title.
uint32_t bridge_client(const Process &process) {
    uint32_t client = kProcessCount + ppc_partition(process.upid);
    if (client >= kClientCount) fatal("the PowerPC process with UPID %u has no IOSU client", process.upid);
    if (!g_client_titles[client]) g_client_titles[client] = process.bundle->title_id;
    return client;
}

// A PowerPC request on its way through a manager: where its answer goes and the single coalesced
// IOSU block that holds its buffers, each copied back when the manager replies.
struct Call {
    ios::Request request;
    uint64_t instance = 0;
    uint32_t command = 0;
    struct Block {
        uint32_t iosu, ppc, size;
    };
    uint32_t block_base = 0;
    std::vector<Block> blocks;
    // For the host's IOS_* functions, which wait for the answer.
    bool done = false;
    int32_t result = 0;

    static uint64_t align64(uint64_t n) { return (n + 63ull) & ~63ull; }

    void copy_back() const {
        for (const Block &block : blocks)
            if (block.size) memcpy(MEM(block.ppc), IMEM(block.iosu), block.size);
    }
    void release() {
        if (block_base) {
            bridge_free(block_base);
            block_base = 0;
        }
        blocks.clear();
    }
};

// The manager's reply: the buffers go back, as the console's PowerPC sees what IOSU wrote, and the
// request is answered. The process may have ended meanwhile; its memory may then be another's.
void finish(Lock &lock, Call &call, uint32_t client, int32_t result) {
    bool delivered = outside(lock, [&] {
        Process *process = process_by_instance(call.instance);
        if (!process || process->exiting) return false;
        ProcessScope scope(process);
        call.copy_back();
        if (!call.request.message && !call.request.callback) {
            if (call.command == kOpen && result >= 0) ios::answer_open(call.request, result);
            call.done = true;
            call.result = result;
            sched_notify(&call);
        } else if (call.command == kOpen) {
            ios::answer_open(call.request, result);
        } else {
            ios::answer(call.request, result);
        }
        return true;
    });
    call.release();
    if (!delivered && call.command == kOpen && result >= 0) close_on_exit(client, result);
}

// Sends a PowerPC request. One that came through coreinit's IPC driver or an asynchronous ioctl is
// kept and answered on the reply; one from the host's synchronous IOS_* functions waits for it. A
// process that ends only closes.
int32_t forward(Lock &lock, std::shared_ptr<Call> call, uint32_t client, Handle *handle,
                const std::array<uint32_t, 5> &args) {
    Completion completion;
    completion.done = [call, client](Lock &lock, int32_t result) { finish(lock, *call, client, result); };
    int32_t result = send_request(client, handle, *handle->manager, call->command, args, std::move(completion));
    if (result < 0) {
        settle(call->command, handle, result);
        call->release();
        return result;
    }
    if (current_process().exiting) return kOk;
    if (call->request.message || call->request.callback) return ios::kKeep;
    lock.unlock();
    while (!call->done) sched_wait(call.get());
    lock.lock();
    return call->result;
}

std::shared_ptr<Call> make_call(uint32_t command) {
    auto call = std::make_shared<Call>();
    call->request = ios::current_request();
    call->instance = current_process().instance;
    call->command = command;
    return call;
}

class Bridge : public ios::Device {
public:
    int32_t open(const char *path, uint32_t mode) override {
        Lock lock(g_kernel);
        std::string name = path;
        size_t length = 0;
        const Manager *manager = longest_prefix(g_managers, name, length);
        if (!manager) return kNotFound;
        auto call = make_call(kOpen);
        uint32_t client = bridge_client(current_process());
        const Policy *policy = find_policy(client, manager->key);
        if (!policy) return kAccess;
        Handle *handle = reserve_handle(client);
        if (!handle) return kMax;
        handle->path = name;
        handle->manager = manager;
        uint32_t name_address = bridge_alloc((uint32_t)name.size() + 1);
        if (!name_address) {
            *handle = Handle{};
            return kMax;
        }
        call->block_base = name_address;
        memcpy(IMEM(name_address), name.c_str(), name.size() + 1);
        return forward(lock, call, client, handle,
                       {name_address, (uint32_t)name.size() + 1, mode, policy->high, policy->low});
    }
    int32_t close(int32_t fd) override {
        Lock lock(g_kernel);
        uint32_t client = bridge_client(current_process());
        if (current_process().exiting) {
            close_on_exit(client, fd);
            return kOk;
        }
        auto call = make_call(kClose);
        int32_t error;
        Handle *handle = find_handle(client, fd, error);
        return handle ? forward(lock, call, client, handle, {}) : error;
    }
    int32_t ioctl(int32_t fd, const ios::Ioctl &request) override {
        Lock lock(g_kernel);
        auto call = make_call(kIoctl);
        uint32_t client = bridge_client(current_process());
        int32_t error;
        Handle *handle = find_handle(client, fd, error);
        if (!handle) return error;
        const bool has_in = request.in.addr && request.in.len;
        const bool has_out = request.out.addr && request.out.len;
        uint64_t total = 0;
        uint32_t out_off = 0;
        if (has_in) total += Call::align64(request.in.len);
        if (has_out) {
            out_off = (uint32_t)total;
            total += Call::align64(request.out.len);
        }
        uint32_t in = 0, out = 0;
        if (total) {
            if (total > 0xFFFFFFE0ull) return kMax;
            call->block_base = bridge_alloc((uint32_t)total);
            if (!call->block_base) return kMax;
            if (has_in) {
                in = call->block_base;
                memcpy(IMEM(in), MEM(request.in.addr), request.in.len);
                call->blocks.push_back({in, request.in.addr, request.in.len});
            }
            if (has_out) {
                out = call->block_base + out_off;
                memcpy(IMEM(out), MEM(request.out.addr), request.out.len);
                call->blocks.push_back({out, request.out.addr, request.out.len});
            }
        }
        return forward(lock, call, client, handle, {request.cmd, in, request.in.len, out, request.out.len});
    }
    int32_t ioctlv(int32_t fd, const ios::Ioctlv &request) override {
        Lock lock(g_kernel);
        auto call = make_call(kIoctlv);
        uint32_t client = bridge_client(current_process());
        int32_t error;
        Handle *handle = find_handle(client, fd, error);
        if (!handle) return error;
        if (!vectors_fit(*handle->manager, request.in.size(), request.out.size())) return kInvalidArgument;
        uint32_t count = (uint32_t)(request.in.size() + request.out.size());
        uint64_t vec_bytes = Call::align64(uint64_t(std::max(count, 1u)) * kVectorSize);
        uint64_t total = vec_bytes;
        for (const auto *list : {&request.in, &request.out})
            for (const ios::Buffer &buffer : *list)
                if (buffer.addr && buffer.len) total += Call::align64(buffer.len);
        if (total > 0xFFFFFFE0ull) return kMax;
        call->block_base = bridge_alloc((uint32_t)total);
        if (!call->block_base) return kMax;
        uint32_t vectors = call->block_base;
        uint32_t cursor = call->block_base + (uint32_t)vec_bytes;
        uint32_t i = 0;
        for (const auto *list : {&request.in, &request.out}) {
            for (const ios::Buffer &buffer : *list) {
                uint32_t address = 0;
                if (buffer.addr && buffer.len) {
                    address = cursor;
                    cursor += (uint32_t)Call::align64(buffer.len);
                    memcpy(IMEM(address), MEM(buffer.addr), buffer.len);
                    call->blocks.push_back({address, buffer.addr, buffer.len});
                }
                ist32(vectors + i * kVectorSize, address);
                ist32(vectors + i * kVectorSize + 4, buffer.len);
                ist32(vectors + i * kVectorSize + 8, address);
                i++;
            }
        }
        return forward(lock, call, client, handle,
                       {request.cmd, (uint32_t)request.in.size(), (uint32_t)request.out.size(), vectors, 0});
    }
};

// The paths a Bridge serves on the PowerPC side.
std::set<std::string> &g_bridged = *new std::set<std::string>;

// The PowerPC kernel's client, and its /dev/ppc_app command that waits for MCP's start.
constexpr uint32_t kPpcKernel = kProcessCount, kPpcAppStartup = 0xB0;
// The PowerPC kernel's requests to MCP for a process (0xfff18370, 0xfff18820, 0xfff186f4): ioctls
// to /dev/mcp with a 0x12D8-byte block, the title at +0 and the RAM partition at +0x18. MCP writes
// the prepared title's cos.xml values back into the block.
// Before the kernel picks a partition's next title (0xfff15dfc) it asks MCP for each partition's
// title (0xfff182cc), a request with no input that MCP answers in the block. Answering it, MCP takes
// the master title's record from its title list again (0x0501e084): it has only the title and its
// device from boot, and preparing the master title needs the record's path.
constexpr uint32_t kMcpCloseTitle = 0x50, kMcpLaunchTitle = 0x51, kMcpPrepareTitle = 0x52;
constexpr uint32_t kMcpPartitionTitles = 0x5A;
constexpr uint32_t kMcpBlockSize = 0x12D8, kMcpBlockTitle = 0, kMcpBlockPartition = 0x18;
// The prepare reply embeds MCPPPrepareTitleInfo at +0x68.
constexpr uint32_t kMcpCodegenSize = 0x68 + 0x1124, kMcpCodegenCore = 0x68 + 0x1128;
constexpr uint32_t kMcpOverlayArena = 0x68 + 0x1130;
// MCP starts the PowerPC side before its title scan of the MLC has finished, and until the scan
// has reached a title, it answers the request to prepare it with kNotFound, as it does for a
// title that is not there. Tries are counted, not time, which also passes while the guest is
// paused. The longest wait measured for a scan under slow storage was 92 tries.
int g_mcp_scan_tries = 1000;
constexpr std::chrono::milliseconds kMcpScanPoll{10};
Handle *g_ppc_mcp;

// A request of the PowerPC kernel's client, made with the runtime lock held, which waits there for
// the answer as forward() does. `value` is the handle's value from when the caller took it.
int32_t ppc_kernel_wait(Handle *handle, uint32_t value, uint32_t command, const std::array<uint32_t, 5> &args) {
    struct Answer {
        bool done = false;
        int32_t result = 0;
    };
    auto answer = std::make_shared<Answer>();
    Completion completion;
    completion.done = [answer](Lock &lock, int32_t result) {
        outside(lock, [&] {
            answer->done = true;
            answer->result = result;
            sched_notify(answer.get());
        });
    };
    {
        Lock lock(g_kernel);
        // Unregistering clears the handle, and another kernel open may have taken its slot.
        if (!handle || !handle->manager || handle->value != value ||
            (command != kOpen && handle->state != Handle::State::Open))
            return kUnregistered;
        int32_t result = send_request(kPpcKernel, handle, *handle->manager, command, args, std::move(completion));
        if (result < 0) return settle(command, handle, result);
    }
    while (!answer->done) sched_wait(answer.get());
    return answer->result;
}

// A block for a request to /dev/mcp; 0 when IOSU memory is full. Needs the IOSU lock.
uint32_t mcp_block(uint64_t title, uint32_t partition) {
    uint32_t block = bridge_alloc(kMcpBlockSize);
    if (!block) return 0;
    memset(IMEM(block), 0, kMcpBlockSize);
    ist32(block + kMcpBlockTitle, (uint32_t)(title >> 32));
    ist32(block + kMcpBlockTitle + 4, (uint32_t)title);
    ist32(block + kMcpBlockPartition, partition);
    return block;
}

// The kernel's request to prepare a title or launch it, which waits for MCP. The kernel opens
// /dev/mcp on first use.
int32_t mcp_title_request(uint32_t command, uint64_t title, uint32_t partition, TitleMemory *memory = nullptr) {
    Handle *mcp;
    uint32_t mcp_value = 0;
    {
        Lock lock(g_kernel);
        mcp = g_ppc_mcp;
        if (mcp) mcp_value = mcp->value;
    }
    if (!mcp) {
        Handle *handle;
        {
            Lock lock(g_kernel);
            handle = kernel_open_handle(kPpcKernel, "/dev/mcp");
            if (handle) mcp_value = handle->value;
        }
        if (!handle) return kNotFound;
        int32_t result = ppc_kernel_wait(handle, mcp_value, kOpen, kernel_open_args(*handle, 0));
        if (result < 0) return result;
        Lock lock(g_kernel);
        // The open's result is the handle's value; MCP may have unregistered since it answered.
        if (handle->state != Handle::State::Open || handle->value != (uint32_t)result) return kUnregistered;
        g_ppc_mcp = mcp = handle;
    }
    uint32_t block;
    {
        Lock lock(g_kernel);
        // The kernel's prepare request names no partition (0xfff18370).
        block = mcp_block(title, command == kMcpPrepareTitle ? 0 : partition);
        if (!block) return kMax;
    }
    uint32_t in = command == kMcpPartitionTitles ? 0 : block;
    uint32_t out = command == kMcpPrepareTitle || command == kMcpPartitionTitles ? block : 0;
    int32_t result =
        ppc_kernel_wait(mcp, mcp_value, kIoctl, {command, in, in ? kMcpBlockSize : 0, out, out ? kMcpBlockSize : 0});
    Lock lock(g_kernel);
    if (result >= 0 && memory)
        *memory = {ild32(block + kMcpCodegenSize), ild32(block + kMcpCodegenCore),
                   ild32(block + kMcpOverlayArena) != 0};
    bridge_free(block);
    return result;
}

// IM_SetDeviceStateEx's request (coreinit 0x02066214): ioctlv 4 with the 12-byte state as its one
// input vector. State 3 is a HOME button press, with the pad type and channel after it (AUXIL
// 0xe500109c); type 4 is IM_PAD_TYPE_WIIU_DRC in AUXIL's table of names at 0xe50401d0.
constexpr uint32_t kImSetDeviceState = 4, kImStateSize = 12, kImHomeButton = 3, kImPadDrc = 4;

} // namespace

void press_home_button(const Process &process) {
    Lock lock(g_kernel);
    uint32_t client = bridge_client(process);
    uint32_t block = bridge_alloc(kImStateSize + kVectorSize);
    Handle *handle = block ? kernel_open_handle(client, "/dev/im") : nullptr;
    if (!handle) {
        if (block) bridge_free(block);
        return;
    }
    const uint32_t words[] = {kImHomeButton, kImPadDrc, 0, block, kImStateSize, block};
    for (uint32_t i = 0; i < 6; i++) ist32(block + 4 * i, words[i]);
    uint32_t value = handle->value;
    kernel_request(client, handle, kOpen, kernel_open_args(*handle, 0), [client, handle, value, block](int32_t result) {
        if (result < 0) {
            log_line("iosu: opening /dev/im for the HOME button fails: %d", result);
            bridge_free(block);
            return;
        }
        std::array<uint32_t, 5> args{kImSetDeviceState, 1, 0, block + kImStateSize, 0};
        kernel_request(client, handle, kIoctlv, args, [client, handle, value, block](int32_t result) {
            if (result < 0) log_line("iosu: /dev/im refuses the HOME button: %d", result);
            close_kernel_handle(client, handle, value, block);
        });
    });
}

int32_t launch_title(uint32_t upid, uint64_t title_id, TitleMemory &memory) {
    memory = {};
    if (!(g_recompiled >> kMcpPid & 1)) return kOk;
    uint32_t partition = ppc_partition(upid);
    int32_t result = mcp_title_request(kMcpPartitionTitles, title_id, partition);
    if (result >= 0) {
        int tries = 1;
        auto prepare = [&] { return mcp_title_request(kMcpPrepareTitle, title_id, partition, &memory); };
        while ((result = prepare()) == kNotFound && tries++ < g_mcp_scan_tries) {
            sched_leave();
            std::this_thread::sleep_for(kMcpScanPoll);
            sched_enter();
        }
    }
    return result < 0 ? result : mcp_title_request(kMcpLaunchTitle, title_id, partition);
}

// As the kernel's asynchronous close (0xfff18738), nothing waits for the answer. MCP answers its
// requests in order, so the close is done before the partition's next launch.
void close_title(uint32_t upid) {
    Lock lock(g_kernel);
    uint32_t block = g_ppc_mcp && g_ppc_mcp->manager ? mcp_block(0, ppc_partition(upid)) : 0;
    if (!block) return;
    Completion completion;
    completion.done = [block](Lock &, int32_t result) {
        if (result < 0) log_line("iosu: MCP refuses to close a title: %d", result);
        bridge_free(block);
    };
    if (send_request(kPpcKernel, g_ppc_mcp, *g_ppc_mcp->manager, kIoctl, {kMcpCloseTitle, block, kMcpBlockSize, 0, 0},
                     std::move(completion)) < 0)
        bridge_free(block);
}

void request_ppc_startup(std::function<void(int32_t)> done) {
    Handle *handle = kernel_open_handle(kPpcKernel, "/dev/ppc_app");
    if (!handle) return done(kNotFound);
    kernel_request(kPpcKernel, handle, kOpen, kernel_open_args(*handle, 0), [handle, done](int32_t result) {
        if (result < 0) return done(result);
        kernel_request(kPpcKernel, handle, kIoctl, {kPpcAppStartup, 0, 0, 0, 0}, done);
    });
}

void ipc_retry_closes() {
    if (!g_pending_closes.empty()) std::erase_if(g_pending_closes, try_close);
}

void ipc_init(uint32_t recompiled) {
    g_recompiled = recompiled;
    // Every client has key 0, as in a running console's kernel. The kernel's startup (0x0812a944)
    // lets the kernel, MCP and BSP open any manager, and the other IOSU processes those of key 1
    // as well; MCP sets the rest.
    for (uint32_t client = 0; client < kClientCount; client++) reset_policies(client);
    for (uint32_t client : {0, 2, 1}) set_policy(client, Policy::kWildcard, 0xFFFFFFFF, 0xFFFFFFFF);
    for (uint32_t client = 3; client < kProcessCount; client++) set_policy(client, 1, 0, 0xF);
}

// The reply still does the open and close bookkeeping.
void ipc_forget_waiter(Thread *thread) {
    for (uint32_t w = 0; w < 4; w++) {
        uint64_t used = ~g_request_free[w];
        while (used) {
            uint32_t index = w * 64 + (uint32_t)std::countr_zero(used);
            used &= used - 1;
            Request &request = g_requests[index];
            if (request.completion.waiter == thread) request.completion.waiter = nullptr;
        }
    }
}

void log_line_for(uint32_t pid, const std::string &text) {
    std::string line = std::string("[") + process_name(pid) + "] " + text;
    if (line.empty() || line.back() != '\n') line += '\n';
    iosu_log_write(line);
}

bool ipc_syscall(Lock &lock, ARMContext *c, uint32_t number, int32_t &result) {
    Thread *self = current();
    uint32_t pid = self->pid;
    auto a = [c](uint32_t n) { return arg(c, n); };
    int32_t error = kOk;
    // The synchronous calls wait on the calling thread; the asynchronous ones take a queue and a
    // message after their arguments.
    auto completion = [&](bool async, uint32_t first) {
        Completion completion;
        if (async) {
            completion.queue = a(first);
            completion.message = a(first + 1);
        } else {
            completion.waiter = self;
        }
        return completion;
    };
    auto on_handle = [&](uint32_t command, std::array<uint32_t, 5> args, bool async, uint32_t first) {
        Handle *handle = find_handle(pid, (int32_t)a(0), error);
        if (!handle) return error;
        return request(lock, pid, handle, command, args, completion(async, first));
    };
    switch (number) {
    case 0x2C: { // RegisterResourceManager(path, queue)
        std::string path = read_path(a(0));
        if (path.empty()) {
            result = kInvalid;
            return true;
        }
        g_managers[path] = Manager{pid, a(1)};
        log_line("iosu: %s registers %s", process_name(pid), path.c_str());
        if (g_bridged.insert(path).second)
            outside(lock, [&] { ios::register_device(path.c_str(), std::make_unique<Bridge>()); });
        if (pid == 1 && path == "/dev/pm") register_host_services();
        result = kOk;
        return true;
    }
    case 0x2D: { // SetResourceManagerMetadata(path, policy key), the owner's only (0x08127f28)
        auto found = g_managers.find(read_path(a(0)));
        if (found == g_managers.end()) {
            result = kNotFound;
        } else if (found->second.pid != pid) {
            result = kAccess;
        } else {
            found->second.key = a(1);
            result = kOk;
        }
        return true;
    }
    case 0x2F: // SetClientPolicy(client, key, two words), MCP's only (0x081261ac)
        result = pid == 1 ? set_policy(a(0), a(1), ild32(a(2)), ild32(a(2) + 4)) : kAccess;
        return true;
    case 0x30: // ResetClientPolicies(client), MCP's only (0x08126278)
        if (pid != 1) {
            result = kAccess;
        } else if (a(0) >= kClientCount) {
            result = kInvalidArgument;
        } else {
            reset_policies(a(0));
            result = kOk;
        }
        return true;
    case 0x31: { // GetClientPolicy(client, key, two words out) (0x0812583c)
        // An invalid client or key succeeds without writing, as the kernel's does.
        if (a(0) >= kClientCount || (int32_t)a(1) < 0) {
            result = kOk;
            return true;
        }
        const Policy *policy = find_policy(a(0), a(1));
        if (!policy) {
            result = kNotFound;
        } else {
            ist32(a(2), policy->high);
            ist32(a(2) + 4, policy->low);
            result = kOk;
        }
        return true;
    }
    case 0x2E: { // SetVectorLimit(path, limit)
        auto found = g_managers.find(read_path(a(0)));
        if (found == g_managers.end()) {
            result = kNotFound;
        } else {
            found->second.vector_limit = a(1);
            result = kOk;
        }
        return true;
    }
    case 0x83: { // UnregisterResourceManager(path): the handles to it stop working.
        auto found = g_managers.find(read_path(a(0)));
        if (found == g_managers.end() || found->second.pid != pid) {
            result = kNotFound;
            return true;
        }
        result = 0;
        for (auto &slots : g_handles)
            for (Handle &handle : slots)
                if (handle.manager == &found->second) {
                    if (&handle == g_ppc_mcp) g_ppc_mcp = nullptr;
                    handle = Handle{};
                    result++;
                }
        // Its pending requests end with -41 (0x08128304). A completion may leave the kernel lock, so
        // they are taken out before any completes.
        std::vector<Request> pending;
        for (uint32_t w = 0; w < 4; w++) {
            uint64_t used = ~g_request_free[w];
            while (used) {
                uint32_t index = w * 64 + (uint32_t)std::countr_zero(used);
                used &= used - 1;
                Request &request = g_requests[index];
                if (request.manager != &found->second) continue;
                pending.push_back(std::move(request));
                request = Request{};
                mark_request_free(index);
            }
        }
        g_managers.erase(found);
        ipc_retry_closes();
        for (Request &request : pending) complete(lock, request.completion, kUnregistered);
        return true;
    }
    case 0x33:
    case 0x3A: // Open(path, mode)
        result = open(lock, pid, read_path(a(0)), a(0), a(1), completion(number == 0x3A, 2));
        return true;
    case 0x34:
    case 0x3B: // Close(handle)
        result = on_handle(kClose, {}, number == 0x3B, 1);
        return true;
    case 0x35:
    case 0x3C: // Read(handle, buffer, size)
    case 0x36:
    case 0x3D: { // Write(handle, buffer, size)
        bool read = number == 0x35 || number == 0x3C;
        result = on_handle(read ? kRead : kWrite, {a(1), a(2)}, number >= 0x3A, 3);
        return true;
    }
    case 0x37:
    case 0x3E: // Seek(handle, offset, origin)
        result = on_handle(kSeek, {a(1), a(2)}, number == 0x3E, 3);
        return true;
    case 0x38:
    case 0x3F: // Ioctl(handle, command, in, in size, out, out size)
        result = on_handle(kIoctl, {a(1), a(2), a(3), a(4), a(5)}, number == 0x3F, 6);
        return true;
    case 0x39:
    case 0x40: // Ioctlv(handle, command, in count, out count, vectors)
        result = on_handle(kIoctlv, {a(1), a(2), a(3), a(4)}, number == 0x40, 5);
        return true;
    case 0x43:
    case 0x46: // Resume(handle, system mode, boot flags), MCP's and ACP's only (0x08128ed4, 0x08128794)
    case 0x44:
    case 0x47: // Suspend(handle, system mode, boot flags)
        if (pid != 1 && pid != 8) {
            result = kAccess;
        } else {
            bool resume = number == 0x43 || number == 0x46;
            result = on_handle(resume ? kResume : kSuspend, {a(1), a(2)}, number >= 0x46, 3);
        }
        return true;
    case 0x45:
    case 0x48: // ServiceMessage(handle, four words), MCP's only (0x08128e20, 0x081286f4)
        result = pid == 1 ? on_handle(kServiceMessage, {a(1), a(2), a(3), a(4)}, number == 0x48, 5) : kAccess;
        return true;
    case 0x49: // ResourceReply(request, result)
        result = reply(lock, pid, a(0), (int32_t)a(1));
        return true;
    case 0x4A: // SetClientTitle(client, title high, title low, group), MCP's only (0x08125758)
    case 0x4B: // GetClientTitle(client, title out, group out), MCP's only (0x081257a8)
        if (pid != 1) {
            result = kAccess;
        } else if (a(0) >= kClientCount) {
            result = kInvalidArgument;
        } else if (number == 0x4A) {
            g_client_titles[a(0)] = (uint64_t)a(1) << 32 | a(2);
            g_client_groups[a(0)] = a(3);
            result = kOk;
        } else {
            ist32(a(1), (uint32_t)(g_client_titles[a(0)] >> 32));
            ist32(a(1) + 4, (uint32_t)g_client_titles[a(0)]);
            ist32(a(2), g_client_groups[a(0)]);
            result = kOk;
        }
        return true;
    }
    return false;
}

} // namespace iosu
