// IOSU devices of hardware this runtime does not have: the disc drive without a disc, and the
// USB and camera services without devices.
#include "ios.h"
#include "runtime.h"
#include <cstring>

namespace {

constexpr int32_t kUhsInvalidArguments = -0x210003, kUhsInvalidState = -0x210004;
constexpr uint32_t kUhsOpen = 2, kUhsFailed = 5;

// A device whose hardware is absent: the PowerPC side's opens fail as for an unknown name, so the
// library above reports no devices. MCP still opens the service to start and stop it.
class Absent : public ios::Device {
public:
    int32_t open(const char *, uint32_t) override { return current_process().iosu ? ios::kOk : ios::kNotFound; }
};

// The Menu's disc drive shim (men.rpx, fn_026341E8 and its callers) sends commands 4
// (checkDriveState, fn_02634004), 5, 7 and 0xB with 0x14 input bytes and 0x20 output bytes at
// +0x80 of the same buffer. Every command succeeds with zero output. Drive state 0 is one of the
// raw values the Menu maps to 0 (the table at 0x100D72FD). What the console's drive reports with no
// disc is not known.
class Odm : public ios::Device {
public:
    int32_t ioctl(int32_t, const ios::Ioctl &request) override {
        switch (request.cmd) {
        case 4:
        case 5:
        case 7:
        case 0xB:
            if (request.out.addr) memset(host(request.out.addr), 0, request.out.len);
            return ios::kOk;
        default: return ios::kInvalid;
        }
    }
};

// nsysuhs, nsyshid, padscore and uvc.
const ios::Registration g_uhs("/dev/uhs", std::make_unique<Absent>());
const ios::Registration g_usb_hid("/dev/usb_hid", std::make_unique<Absent>());
const ios::Registration g_usb("/dev/usb/", std::make_unique<Absent>());
const ios::Registration g_uvc("/dev/ccr_uvc", std::make_unique<Absent>());
const ios::Registration g_odm("/dev/odm", std::make_unique<Odm>());

} // namespace

// nsysuhs 0x02000154 checks the work area and client state before opening /dev/uhs.
HLE_UNLOCKED(UhsClientOpen) {
    uint32_t client = ARG(0), params = ARG(1);
    if (!client || !params || !ld32(params + 4) || ld32(params + 8) <= 4990) RETURN(kUhsInvalidArguments);
    uint32_t state = ld32(client);
    if (state >= 1 && state <= 3) RETURN(kUhsInvalidState);
    // No IPC buffer pool is needed for a client without a device.
    memset(MEM(client), 0, 6 * sizeof(uint32_t));
    st32(client, kUhsFailed);
    st32(client + 8, UINT32_MAX);
    st32(client + 12, ios::kNotFound);
    st32(client + 16, params);
    RETURN(ios::kNotFound);
}
HLE_UNLOCKED(UhsClientClose) {
    if (!ARG(0)) RETURN(kUhsInvalidArguments);
    if (ld32(ARG(0)) != kUhsOpen) RETURN(kUhsInvalidState);
    st32(ARG(0), kUhsFailed);
    RETURN(ios::kNotFound);
}
HLE_UNLOCKED(UhsQueryInterfaces) {
    if (!ARG(0) || ARG(3) > 1000) RETURN(kUhsInvalidArguments);
    if (ld32(ARG(0)) != kUhsOpen) RETURN(kUhsInvalidState);
    RETURN(ios::kNotFound);
}

// camera.rpl 0x020000C8 sizes its work area independently of device availability.
static int32_t camera_work_size(uint32_t config) {
    return ld32(config + 4) * ld32(config + 8) * 10 + 20 * 0x20000 + 0x5400;
}
HLE_UNLOCKED(CAMCheckMemSegmentation) {
    if (!ARG(0) || !ARG(1)) RETURN(-1);
    RETURN(uint64_t(ARG(0)) + ARG(1) > (1ull << 32) ? -15 : 0);
}
HLE_UNLOCKED(CAMGetMemReq) { RETURN(ARG(0) ? camera_work_size(ARG(0)) : -1); }
HLE_UNLOCKED(CAMInit) {
    uint32_t config = ARG(1);
    bool valid = !ARG(0) && config && !ld32(config) && ld32(config + 16) &&
                 ld32(config + 24) <= 1 && ld32(config + 28) <= 1;
    // No /dev/ccr_uvc. Return an invalid handle and the initialization error separately.
    int error = -1;
    if (valid) error = int32_t(ld32(config + 12)) < camera_work_size(config) ? -5 : -10;
    if (ARG(2)) st32(ARG(2), error);
    RETURN(-1);
}
HLE_UNLOCKED(CAMOpen) { RETURN(ARG(0) ? -2 : -8); }
HLE_UNLOCKED(CAMClose) { RETURN(ARG(0) ? -2 : -8); }
HLE_UNLOCKED(CAMExit) {} // No camera thread was started.
HLE_UNLOCKED(CAMSubmitTargetSurface) {
    if (ARG(0)) RETURN(-2);
    if (!ARG(1) || !ld32(ARG(1) + 4) || int32_t(ld32(ARG(1))) <= 0) RETURN(-1);
    RETURN(-8);
}

// A passive HID client has no attached devices to enumerate.
HLE_UNLOCKED(HIDAddPassiveClient) {
    if (!ARG(0)) RETURN(-1);
    st32(ARG(0), 0);
    st32(ARG(0) + 4, ARG(1));
    RETURN(0);
}
