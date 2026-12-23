// /dev/bsp, the board support process's attribute service, for the
// PowerPC side's bsp shim and the IOSU processes. Ioctl 2 answers the hardware version; 4 copies an
// attribute's default, 5 reads, 6 writes and 7 initializes a named attribute. Their input is
// {entity name[0x20], instance, attribute name[0x20], size, payload}, and the data of 4 and 5 goes to
// the output. Only the attributes the recompiled code uses exist, with the sizes, instances and
// defaults of BSP's tables. There is no hardware behind them: a
// write is kept and read back.
#include "ios.h"
#include "iosu.h"
#include "runtime.h"
#include <cstring>
#include <ctime>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

enum Command : uint32_t { kGetHardwareVersion = 2, kDefault = 4, kRead = 5, kWrite = 6, kInitialize = 7 };
constexpr uint32_t kEntity = 0x00, kInstance = 0x20, kAttribute = 0x24, kSize = 0x44, kPayload = 0x48;
constexpr uint32_t kNameSize = 0x20;
// The EEPROM (SEEPROM) is 256 halfwords, one EE instance each; the IVS seed MCP reads and counts up
// is halfwords 0x58..0x5F and starts with the device ID.
constexpr uint32_t kEepromHalfwords = 256, kIvsSeed = 0x58;
// BSP's statuses for a name it does not know, an instance the entity does not have, a size that is
// not the attribute's, an operation the attribute has no handler for and a default it does not keep.
constexpr int32_t kNoAttribute = 2, kNoInstance = 4, kWrongSize = 0x80, kNoHandler = 0x400, kNoDefault = 0x1000;

// Sys ClockInfo as measured: the IOP bus clock and the timer's, a 128th of it.
constexpr uint32_t kBusClock = 248625000, kTimerClock = kBusClock >> 7;

enum Operation : uint8_t { kReads = 1, kWrites = 2, kInitializes = 4, kHasDefault = 8 };

struct Entity {
    const char *name;
    uint32_t instances;
};
constexpr Entity kEntities[] = {{"GPIO", 1}, {"PPC", 3}, {"RAM", 3}, {"RTC", 1}, {"SDIO", 5}, {"SMC", 1}, {"Sys", 1},
                                {"EE", kEepromHalfwords}};

// An attribute of one instance of its entity, or of every instance (kAnyInstance). `value` is the
// default and holds the last write; `read`, when set, gives the value instead, and `write` is told of
// each write.
constexpr uint32_t kAnyInstance = 0xFFFFFFFF;
struct Attribute {
    const char *entity, *name;
    uint32_t instance;
    uint8_t operations;
    std::vector<uint8_t> value;
    void (*read)(uint32_t out) = nullptr;
    void (*write)(const std::vector<uint8_t> &value) = nullptr;
};

std::vector<uint8_t> word(uint32_t value) { return {uint8_t(value >> 24), uint8_t(value >> 16), uint8_t(value >> 8), uint8_t(value)}; }
std::vector<uint8_t> doubleword(uint64_t value) {
    std::vector<uint8_t> bytes = word((uint32_t)(value >> 32)), low = word((uint32_t)value);
    bytes.insert(bytes.end(), low.begin(), low.end());
    return bytes;
}
std::vector<uint8_t> zeros(uint32_t size) { return std::vector<uint8_t>(size); }

// Espresso's processor version (WiiUBrew); BSP keeps it in persistent storage.
constexpr uint32_t kEspressoPvr = 0x70010201;
// PPC Summary (BSP 0xe6047840): three cores, all active, then Sys ClockInfo.
const std::vector<uint8_t> kPpcSummary = [] {
    std::vector<uint8_t> bytes = word(3), mask = word(7), bus = word(kBusClock), timer = word(kTimerClock);
    for (auto *part : {&mask, &bus, &timer}) bytes.insert(bytes.end(), part->begin(), part->end());
    return bytes;
}();
// PPC CoreProperties of each core (BSP 0xe6047850); the fields are not named yet. Core 1 has the
// larger L2 cache.
std::vector<uint8_t> core_properties(uint32_t core) {
    return {0x00, 0x00, uint8_t(core == 1 ? 0x08 : 0x02), 0x00, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00,
            0x20, 0x00, 0x00, 0x00, 0x20, 0x00, 0x00, 0x00, 0x04, 0x01};
}

std::vector<Attribute> &attributes() {
    static std::vector<Attribute> table = [] {
        std::vector<Attribute> list = {
            {"GPIO", "RTCSysInt", 0, kReads | kInitializes, zeros(4)},
            {"GPIO", "BlueToothMode", 0, kReads | kWrites | kInitializes, zeros(4)},
            {"GPIO", "SDC0S0Power", 0, kReads | kWrites | kInitializes, zeros(4)},
            // Exe 2 holds the PowerPC in reset and 1 starts it.
            {"PPC", "Exe", 0, kWrites, zeros(1), nullptr,
             [](const std::vector<uint8_t> &value) { iosu::set_ppc_execute(value[0]); }},
            {"PPC", "Summary", kAnyInstance, kHasDefault, kPpcSummary},
            {"PPC", "PVR", 0, kReads | kWrites, word(kEspressoPvr)},
            // MEM0, MEM1 and MEM2 (BSP 0xe6043abc, 0xe6043b98, 0xe6043ca0).
            {"RAM", "BaseAddress", 0, kHasDefault, word(0x08000000)},
            {"RAM", "Size", 0, kHasDefault, doubleword(0x2E0000)},
            {"RAM", "PPCBaseAddress", 0, kHasDefault, word(0x08000000)},
            {"RAM", "PPCSize", 0, kHasDefault, doubleword(0x120000)},
            {"RAM", "BaseAddress", 1, kHasDefault, word(0)},
            {"RAM", "Size", 1, kHasDefault, doubleword(0x2000000)},
            {"RAM", "PPCBaseAddress", 1, kHasDefault, word(0)},
            {"RAM", "PPCSize", 1, kHasDefault, doubleword(0x2000000)},
            {"RAM", "BaseAddress", 2, kHasDefault, word(0x10000000)},
            {"RAM", "Size", 2, kHasDefault, doubleword(0x80000000)},
            {"RAM", "PPCBaseAddress", 2, kHasDefault, word(0x28000000)},
            {"RAM", "PPCSize", 2, kHasDefault, doubleword(0x68000000)},
            {"RAM", "disable_2ndrank", 2, kWrites, {}},
            // Seconds since 2000-01-01 in UTC. The kernel's calendar (iosu.cpp) is local time since 1970.
            {"RTC", "RTC_COUNTER", 0, kReads, zeros(4), [](uint32_t out) {
                uint32_t secs = guest_clock::enabled()
                    ? (uint32_t)(guest_clock::fixed_os_time() / guest_clock::kTicksPerSecond)
                    : (uint32_t)(time(nullptr) - 946684800);
                st32(out, secs);
            }},
            // The RTC's alive marker in its SRAM, which ACP checks and sets. It starts cleared, as after a
            // loss of power.
            {"RTC", "CANARY", 0, kReads | kWrites | kInitializes, zeros(4)},
            // The off timer MCP uses as its hardware watchdog.
            {"RTC", "OFFTMR_EN", 0, kReads | kWrites | kInitializes, zeros(4)},
            {"RTC", "OFFTMR_SET", 0, kReads | kWrites | kInitializes, zeros(4)},
            {"RTC", "RTC_CONTROL0", 0, kReads | kWrites, zeros(4)},
            {"RTC", "RTC_CONTROL1", 0, kReads | kWrites, zeros(4)},
            {"RTC", "RTC_SRAM", 0, kReads | kWrites, zeros(64)},
            {"SDIO", "IOPower", kAnyInstance, kReads | kWrites | kInitializes, {1}},
            {"SMC", "BTRSTPulse", 0, kWrites | kInitializes, zeros(4)},
            {"SMC", "WIFIRSTPulse", 0, kWrites | kInitializes, zeros(4)},
            {"SMC", "DWIFIRSTPulse", 0, kWrites | kInitializes, zeros(4)},
            {"SMC", "WIFIResetPin", 0, kReads | kWrites | kInitializes, word(1)},
            {"SMC", "TimerCounter", 0, kReads | kWrites, zeros(3)},
            {"SMC", "SystemEventFlag", 0, kReads | kWrites, zeros(1)},
            {"SMC", "PowerFailureState", 0, kReads | kWrites, zeros(1)},
            {"Sys", "ClockInfo", 0, kReads, zeros(8),
             [](uint32_t out) {
                 st32(out, kBusClock);
                 st32(out + 4, kTimerClock);
             }},
        };
        // The write mode MCP sets (1 or 2) before it writes the halfwords; BSP initializes it to 1.
        list.push_back({"EE", "control", kAnyInstance, kReads | kWrites | kInitializes, word(1)});
        std::vector<uint8_t> device_id = word(ios::device_id());
        for (uint32_t halfword = 0; halfword < kEepromHalfwords; halfword++) {
            std::vector<uint8_t> value = zeros(2);
            if (halfword == kIvsSeed) value.assign(device_id.begin(), device_id.begin() + 2);
            if (halfword == kIvsSeed + 1) value.assign(device_id.begin() + 2, device_id.end());
            list.push_back({"EE", "access", halfword, kReads | kWrites, value});
        }
        for (uint32_t core = 0; core < 3; core++)
            list.push_back({"PPC", "CoreProperties", core, kHasDefault, core_properties(core)});
        return list;
    }();
    return table;
}

std::string_view name_at(uint32_t address) {
    const char *text = (const char *)MEM(address);
    return std::string_view(text, strnlen(text, kNameSize));
}

// The attribute a request names, or BSP's status for why there is none.
Attribute *find_attribute(uint32_t request, int32_t &status) {
    std::string_view entity = name_at(request + kEntity), name = name_at(request + kAttribute);
    uint32_t instance = ld32(request + kInstance);
    const Entity *found = nullptr;
    for (const Entity &e : kEntities)
        if (entity == e.name) found = &e;
    if (found && instance >= found->instances) {
        status = kNoInstance;
        return nullptr;
    }
    for (Attribute &attribute : attributes())
        if (entity == attribute.entity && name == attribute.name &&
            (attribute.instance == kAnyInstance || attribute.instance == instance))
            return &attribute;
    static std::set<std::string> reported;
    std::string key;
    key.reserve(entity.size() + 1 + name.size());
    key.append(entity);
    key.push_back('.');
    key.append(name);
    if (reported.insert(key).second) log_line("bsp: %s is not implemented", key.c_str());
    status = kNoAttribute;
    return nullptr;
}

int32_t access_attribute(uint32_t cmd, const ios::Ioctl &request) {
    // An initialization without a name sets up every attribute of the entity; nothing needs it here.
    if (cmd == kInitialize && !ld8(request.in.addr + kAttribute)) return ios::kOk;
    int32_t status = kNoAttribute;
    Attribute *attribute = find_attribute(request.in.addr, status);
    if (!attribute) return status;
    uint8_t needed = cmd == kDefault ? kHasDefault : cmd == kRead ? kReads : cmd == kWrite ? kWrites : kInitializes;
    if (!(attribute->operations & needed)) return cmd == kDefault ? kNoDefault : kNoHandler;
    if (cmd == kInitialize) return ios::kOk;
    uint32_t size = attribute->value.size();
    if (ld32(request.in.addr + kSize) != size) return kWrongSize;
    if (cmd == kWrite) {
        if (request.in.len - kPayload < size) return ios::kInvalid;
        memcpy(attribute->value.data(), MEM(request.in.addr + kPayload), size);
        if (attribute->write) attribute->write(attribute->value);
        return ios::kOk;
    }
    if (request.out.len < size) return ios::kInvalid;
    if (attribute->read) attribute->read(request.out.addr);
    else memcpy(MEM(request.out.addr), attribute->value.data(), size);
    return ios::kOk;
}

// Each kind of failed request is logged once.
int32_t access(uint32_t cmd, const ios::Ioctl &request) {
    int32_t status = access_attribute(cmd, request);
    if (status == ios::kOk) return status;
    static std::set<std::string> reported;
    std::string entity(name_at(request.in.addr + kEntity)), name(name_at(request.in.addr + kAttribute));
    if (reported.insert(entity + '.' + name + '/' + std::to_string(cmd) + '/' + std::to_string(status)).second)
        log_line("bsp: command %u on %s.%s instance %u size %#x failed with %d", cmd, entity.c_str(), name.c_str(),
                 ld32(request.in.addr + kInstance), ld32(request.in.addr + kSize), status);
    return status;
}

class Bsp : public ios::Device {
public:
    int32_t ioctl(int32_t, const ios::Ioctl &request) override {
        switch (request.cmd) {
        case kGetHardwareVersion:
            if (request.out.len < 4) return ios::kInvalid;
            st32(request.out.addr, kHardwareVersion);
            return ios::kOk;
        case kDefault:
        case kRead:
        case kWrite:
        case kInitialize:
            if (request.in.len < kPayload) return ios::kInvalid;
            return access(request.cmd, request);
        }
        log_line("bsp: command %u is not implemented", request.cmd);
        return ios::kInvalid;
    }
};

const ios::Registration g_bsp("/dev/bsp", std::make_unique<Bsp>());

} // namespace
