// Network services of a console that is offline: NIM's /dev/nim and /dev/boss, NET's /dev/ac_main,
// /dev/ndm and /dev/socket, and NSEC's /dev/nsec/nssl.
//
// The nn::ipc devices (all but the last two) take one IOS_Ioctlv 0 whose output group holds the request
// {1, interface, 0, method, parameters} followed by the vectors of input data, and whose input group
// holds the reply {nn::Result, value} followed by the vectors of output data (read from nn_act.rpl,
// journal 2026-12-03). Every method succeeds and returns zeros: no connection, no tasks, no downloads.
// BOSS also keeps the news storage the Menu registers.
//
// /dev/socket and /dev/nsec/nssl open, and every command fails: no socket reaches a network, and no TLS
// library is available.
#include "ios.h"
#include "runtime.h"
#include "ucdb.h"
#include <cstring>
#include <set>

namespace {

constexpr uint32_t kSuccess = 0;
constexpr uint32_t kParameters = 0x10;
// A socket error as FPD's SOShim decodes it (0xe313b300): category 0xA, the low half the errno.
// SO_ENETUNREACH is 30 in NET's errno names (0x12301938).
constexpr int32_t kSocketNetworkUnreachable = (int32_t)0xFFF5001E;
constexpr int32_t kNsslGeneric = -1; // NSSL_ERROR_GENERIC, wut nsysnet/nssl.h

class Offline : public ios::Device {
    const char *name;
    std::set<uint64_t> reported;

protected:
    // Answers a method the service keeps state for, into the reply and output vectors, which are zero.
    virtual bool answer(uint32_t, uint32_t, const ios::Ioctlv &) { return false; }

public:
    explicit Offline(const char *name) : name(name) {}
    int32_t ioctlv(int32_t, const ios::Ioctlv &request) override {
        if (request.cmd != 0 || request.in.empty() || request.out.empty() || request.in[0].len < 4 ||
            request.out[0].len < kParameters)
            return ios::kInvalidArgument;
        uint32_t header = request.out[0].addr, interface = ld32(header + 4), method = ld32(header + 0xC);
        for (const ios::Buffer &buffer : request.in) memset(host(buffer.addr), 0, buffer.len);
        st32(request.in[0].addr, kSuccess);
        if (answer(interface, method, request)) return ios::kOk;
        if (reported.insert((uint64_t)interface << 32 | method).second)
            log_line("%s: interface %u method 0x%x answers success with no data", name, interface, method);
        return ios::kOk;
    }
};

// BOSS's news storage: the title and directory of the BOSS storage that holds the notifications. The
// Menu registers its own when BOSS answers that none is registered (men 0x020c86e0), and the HOME Menu
// opens it to show them (hbm 0x020a09c0), halting if it cannot. BOSS keeps it in newsStorage.info
// (0xe20b450c); here it lasts while the host runs, and the Menu registers it again at its next start.
constexpr uint32_t kNewsInterface = 1, kRegisterNewsStorage = 0x133, kGetNewsStorage = 0x134, kGetDataList = 0x187;
// GetNewsStorageInfo's result when nothing is registered (0xe20b454c), and where its reply holds the
// storage (nn_boss 0x0200e4c8).
constexpr uint32_t kNewsStorageNotRegistered = 0xA021FA80, kNewsReply = 4;
// Storage::GetDataList names a storage by title ID and directory 4 bytes into the parameters (nn_boss
// 0x02014e40). Its reply holds the count and whether the storage exists (0x02014ce8), and the call
// fails when it does not. The news storage exists and holds nothing, as nothing was downloaded.
constexpr uint32_t kDataListStorage = kParameters + 4, kDataListExists = 8;
// The title ID and directory name, which name a storage.
constexpr uint32_t kStorageName = 0x10;

class Boss : public Offline {
    // The title ID, directory name and size, 8 bytes each, as RegisterNewsStorageInfo sends them
    // (nn_boss 0x0200e2f4) and GetNewsStorageInfo returns them.
    uint8_t news[kStorageName + 8] = {};
    bool news_registered = false;

protected:
    bool answer(uint32_t interface, uint32_t method, const ios::Ioctlv &request) override {
        if (interface != kNewsInterface) return false;
        const ios::Buffer &params = request.out[0], &reply = request.in[0];
        if (method == kGetDataList) {
            bool news_storage = news_registered && params.len >= kDataListStorage + kStorageName &&
                                reply.len > kDataListExists &&
                                memcmp(host(params.addr + kDataListStorage), news, kStorageName) == 0;
            if (news_storage) st8(reply.addr + kDataListExists, 1);
            return news_storage;
        }
        if (method == kRegisterNewsStorage && params.len >= kParameters + sizeof news) {
            memcpy(news, host(params.addr + kParameters), sizeof news);
            news_registered = true;
            return true;
        }
        if (method != kGetNewsStorage || reply.len < kNewsReply + sizeof news) return false;
        if (news_registered)
            memcpy(host(reply.addr + kNewsReply), news, sizeof news);
        else
            st32(reply.addr, kNewsStorageNotRegistered);
        return true;
    }

public:
    Boss() : Offline("boss") {}
};

class Unavailable : public ios::Device {
    const char *name;
    int32_t error;
    std::set<uint32_t> reported;

    int32_t fail(uint32_t command) {
        if (reported.insert(command).second) log_line("%s: command 0x%x fails, as offline", name, command);
        return error;
    }

public:
    Unavailable(const char *name, int32_t error) : name(name), error(error) {}
    int32_t ioctl(int32_t, const ios::Ioctl &request) override { return fail(request.cmd); }
    int32_t ioctlv(int32_t, const ios::Ioctlv &request) override { return fail(request.cmd); }
};

// NIM's PID, and the settings it creates as it starts when they are missing (0xe2022cf0 via
// 0xe2022b64). A system format deletes nn.xml, and the Wii U Menu stops in an assert when it cannot
// read push_delivery_enabled.
constexpr uint32_t kNimPid = 11;
struct Setting {
    const char *name;
    uint8_t value;
};
constexpr Setting kNimSettings[] = {
    {"nn.nim.auto_title_delivery.push_delivery_enabled", 0},
    {"nn.nim.auto_title_delivery.update_list_enabled", 1},
};

const ios::Registration g_nim("/dev/nim", std::make_unique<Offline>("nim"));
const ios::Registration g_boss("/dev/boss", std::make_unique<Boss>());
const ios::Registration g_ac("/dev/ac_main", std::make_unique<Offline>("ac"));
const ios::Registration g_ndm("/dev/ndm", std::make_unique<Offline>("ndm"));
const ios::Registration g_socket("/dev/socket", std::make_unique<Unavailable>("socket", kSocketNetworkUnreachable));
const ios::Registration g_nssl("/dev/nsec/nssl", std::make_unique<Unavailable>("nssl", kNsslGeneric));

} // namespace

void ios::start_offline_processes(uint32_t recompiled) {
    if (recompiled >> kNimPid & 1) return;
    for (const Setting &setting : kNimSettings)
        if (!ucdb().contains(setting.name)) ucdb().write(setting.name, UcType::UnsignedByte, 1, &setting.value);
}
