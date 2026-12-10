// PAD's /dev/ccr_cdc, the command channel to the GamePad radio and the GamePads,
// for the commands ACP sends.
// One GamePad is associated. ACP checks for it before a launch that needs a
// GamePad (CheckDRCConnection, 0xe00307e8), whose failure the Menu reports as no GamePad, and sets its
// message LED (SendPatternToCcrCdc, 0xe002b38c). The PowerPC side's nsysccr is the host's.
#include "ios.h"
#include "runtime.h"
#include <cstring>
#include <set>

namespace {

// Ioctlv 802: the associated GamePads, with no input and one 0x37-byte output, a count and two entries
// of 27 bytes. PAD copies its saved list (0x11f49cc4, list at 0x1212bb30). ACP reads only the count
// (0xe0030850, 0xe002b3e0), so the entry stays zero.
constexpr uint32_t kGetAssociatedList = 802, kAssociatedListSize = 0x37;
// Ioctlv 502: a message LED pattern for a GamePad, in one input vector (ACP 0xe00b6598, PAD 0x11f4b190).
constexpr uint32_t kSetMessageLed = 502;
// PAD's errors for a vector count and a vector size that are not the command's (0x11f4f340).
constexpr int32_t kWrongCount = (int32_t)0xFFEE0066, kWrongSize = (int32_t)0xFFEE0069;

class CcrCdc : public ios::Device {
    std::set<uint32_t> reported;

public:
    int32_t ioctlv(int32_t, const ios::Ioctlv &request) override {
        switch (request.cmd) {
        case kGetAssociatedList:
            if (!request.in.empty() || request.out.size() != 1) return kWrongCount;
            if (request.out[0].len != kAssociatedListSize) return kWrongSize;
            memset(host(request.out[0].addr), 0, kAssociatedListSize);
            st8(request.out[0].addr, 1);
            return ios::kOk;
        case kSetMessageLed:
            return request.in.size() == 1 && request.out.empty() ? ios::kOk : kWrongCount;
        }
        if (reported.insert(request.cmd).second) log_line("ccr_cdc: command %u has no stand-in", request.cmd);
        return ios::kInvalid;
    }
};

const ios::Registration g_ccr_cdc("/dev/ccr_cdc", std::make_unique<CcrCdc>());

} // namespace
