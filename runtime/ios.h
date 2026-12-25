// Host side of the IPC boundary between the PowerPC and IOSU. coreinit's IOS_* calls and the
// IPCBufPool* helpers are implemented here, so the system libraries above them (nn_*, nsys*) can
// run as recompiled code against devices implemented on the host.
//
// Devices register under a path prefix. IOS_Open picks the longest registered prefix of the path,
// as the IOSU kernel's sorted lookup does. Every open
// gets a client handle that encodes a slot and a generation.
//
// RECOMP_IOS_LOG logs each call with its arguments and result.
#pragma once
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <utility>
#include <vector>

struct Process;

namespace ios {

// Results are IOSU error codes.
constexpr int32_t kOk = 0;
constexpr int32_t kInvalid = -4;
constexpr int32_t kMax = -5;
constexpr int32_t kNotFound = -6;
constexpr int32_t kInvalidArgument = -29;
constexpr int32_t kQuota = -40;

// The same console ID goes to CRYPTO and the EEPROM's IVS seed.
uint32_t device_id();
// A device's answer that keeps the request open, as IOSU keeps a request until an event answers
// it. Only requests from coreinit's own IPC driver and the asynchronous ioctls can be kept; the
// device answers them later.
constexpr int32_t kKeep = INT32_MIN;

// A range of guest memory.
struct Buffer {
    uint32_t addr = 0, len = 0;
};

// Whether a range ends within the 4 GiB window of guest memory. What follows is another process's.
inline bool in_window(uint32_t addr, uint64_t len) { return len <= (1ull << 32) - addr; }

struct Ioctl {
    uint32_t cmd = 0;
    Buffer in, out;
};

// Small-buffer vector for ioctlv buffers: inline up to 8 entries with heap overflow.
class BufferList {
    static constexpr size_t kInline = 8;
    size_t count_ = 0;
    Buffer inline_[kInline]{};
    std::vector<Buffer> overflow_;

public:
    BufferList() = default;
    BufferList(std::initializer_list<Buffer> init) {
        for (const Buffer &b : init) push_back(b);
    }
    BufferList(const BufferList &) = default;
    BufferList &operator=(const BufferList &) = default;
    BufferList(BufferList &&other) noexcept : count_(other.count_), overflow_(std::move(other.overflow_)) {
        if (overflow_.empty())
            for (size_t i = 0; i < count_; i++) inline_[i] = other.inline_[i];
        other.count_ = 0;
    }
    BufferList &operator=(BufferList &&other) noexcept {
        if (this != &other) {
            count_ = other.count_;
            overflow_ = std::move(other.overflow_);
            if (overflow_.empty())
                for (size_t i = 0; i < count_; i++) inline_[i] = other.inline_[i];
            other.count_ = 0;
        }
        return *this;
    }
    void push_back(const Buffer &b) {
        if (!overflow_.empty()) {
            overflow_.push_back(b);
            count_ = overflow_.size();
        } else if (count_ < kInline) {
            inline_[count_++] = b;
        } else {
            overflow_.reserve(kInline * 2);
            overflow_.assign(inline_, inline_ + count_);
            overflow_.push_back(b);
            count_ = overflow_.size();
        }
    }
    size_t size() const { return count_; }
    bool empty() const { return count_ == 0; }
    const Buffer *data() const { return overflow_.empty() ? inline_ : overflow_.data(); }
    Buffer *data() { return overflow_.empty() ? inline_ : overflow_.data(); }
    const Buffer &operator[](size_t i) const { return data()[i]; }
    Buffer &operator[](size_t i) { return data()[i]; }
    const Buffer &back() const { return data()[count_ - 1]; }
    Buffer &back() { return data()[count_ - 1]; }
    const Buffer *begin() const { return data(); }
    const Buffer *end() const { return data() + count_; }
    Buffer *begin() { return data(); }
    Buffer *end() { return data() + count_; }
};

// The guest's vector array holds the input vectors followed by the output vectors.
struct Ioctlv {
    uint32_t cmd = 0;
    BufferList in, out;
};

// An IOSU resource manager. fd is the service-local descriptor open returned. The guest's
// handle is not passed on.
class Device {
public:
    virtual ~Device() = default;
    // Returns the service-local descriptor, or a negative error to fail the open.
    virtual int32_t open(const char *path, uint32_t mode) { return 0; }
    virtual int32_t close(int32_t fd) { return kOk; }
    virtual int32_t ioctl(int32_t fd, const Ioctl &request) { return kInvalid; }
    virtual int32_t ioctlv(int32_t fd, const Ioctlv &request) { return kInvalid; }
    // Answers a request on a handle that was closed. A device that keeps requests can answer it in their order.
    virtual int32_t refuse(int32_t error) { return error; }
};

// Registers a device for every path that starts with the prefix. Static initializers may call it.
// A device registered again under the same prefix replaces the old one for new opens; handles open
// on the old one keep using it.
void register_device(const char *prefix, std::unique_ptr<Device> device);

// The device with the longest registered prefix of the path, or null; `length` gets the prefix's.
Device *find_device(const char *path, size_t *length = nullptr);

// Registers a device at namespace scope.
struct Registration {
    Registration(const char *prefix, std::unique_ptr<Device> device) { register_device(prefix, std::move(device)); }
};

// Initialize settings for the IOSU processes absent from the bundle (one bit per PID).
void start_offline_processes(uint32_t recompiled);

// The calls behind IOS_Open, IOS_Close, IOS_Ioctl and IOS_Ioctlv. A handle is what open returns.
int32_t open(const char *path, uint32_t mode);
int32_t close(int32_t handle);
int32_t ioctl(int32_t handle, const Ioctl &request);
int32_t ioctlv(int32_t handle, uint32_t cmd, uint32_t in_count, uint32_t out_count, uint32_t vectors);

// A message coreinit's own IPC driver on a core passes to the kernel with system call 0x2000
// (rpxrecomp --coreinit all): the request runs at once and its result goes into the message.
// Returns false when the device keeps the request.
bool submit(uint32_t message, uint32_t core);

// A request a device kept: the message, its handle, the process it came from and that process's
// core, or for IOS_IoctlAsync and IOS_IoctlvAsync the callback and its context. A kept open already
// has the handle it gets if the device accepts it.
struct Request {
    uint32_t message = 0, core = 0;
    int32_t handle = 0;
    Process *process = nullptr;
    uint32_t callback = 0, context = 0;
};
// The request a device is running, during submit or an asynchronous ioctl.
Request current_request();
// Answers a kept request. Needs the runtime lock, as the request's process.
void answer(const Request &request, int32_t result);
// Answers a kept open with the device's descriptor, or with a negative error. Needs the runtime
// lock, as the request's process.
void answer_open(const Request &request, int32_t fd);

// Closes the calling process's handles as it ends, as the IOSU kernel does. Needs the runtime lock.
void close_process();
// Ends the volumes the exiting process mounted through /dev/fsa.
void end_mounts();

// The asynchronous forms return whether the request was accepted. The device's answer, at once or
// when it answers a kept request, reaches callback(result, context) on a thread of its own.
int32_t ioctl_async(int32_t handle, const Ioctl &request, uint32_t callback, uint32_t context);
int32_t ioctlv_async(int32_t handle, uint32_t cmd, uint32_t in_count, uint32_t out_count, uint32_t vectors,
                     uint32_t callback, uint32_t context);

} // namespace ios
