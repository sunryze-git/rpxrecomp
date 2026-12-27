// MCP (title and system management through IOSU) of a North American console. The simulated
// system has internal storage only and no USB storage. The installed titles are those in the NAND's sys/title and usr/title
// that have a code/app.xml. Title copy, delete and install operations report errors.
#include "fs.h"
#include "runtime.h"
#include "ucdb.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

namespace {

constexpr int32_t kMcpSuccess = 0;
// Fallback for unsupported operations with no known result.
constexpr uint32_t kMcpFailed = 0xFFFFFFFF;
constexpr uint32_t kMcpInvalidArgument = 0xFFFBFFFB, kMcpBadRequest = 0xFFFBFBFB;
constexpr uint32_t kMcpNoOperation = 0xFFFBFFB6;
constexpr uint32_t kAppTypeEula = 0x10000015;
constexpr uint32_t kTitleListEntrySize = 0x61;
constexpr uint32_t kSysProdSettingsSize = 0x46, kRegionUsa = 2;

// An installed title, from its code/app.xml.
struct Title {
    uint64_t id = 0, os_version = 0;
    uint32_t app_type = 0, group_id = 0, sdk_version = 0;
    uint16_t version = 0;
    std::string path; // guest path of the title directory
};

uint64_t xml_number(const std::string &xml, const char *name, int base) {
    std::string open = std::string("<") + name;
    size_t at = xml.find(open);
    if (at == std::string::npos || (at = xml.find('>', at)) == std::string::npos) return 0;
    return strtoull(xml.c_str() + at + 1, nullptr, base);
}

// The titles of the NAND's MLC, scanned once: what MCP's title database holds on the console.
const std::vector<Title> &installed_titles() {
    static const std::vector<Title> titles = [] {
        namespace fs = std::filesystem;
        std::vector<Title> found;
        for (const char *root : {"sys", "usr"}) {
            std::string guest = std::string("/vol/storage_mlc01/") + root + "/title";
            NandPath dir = nand().resolve(NandView{}, guest, NandIntent::Read);
            std::error_code error;
            for (const fs::directory_entry &high : fs::directory_iterator(dir.host, error))
                for (const fs::directory_entry &low : fs::directory_iterator(high.path(), error)) {
                    std::ifstream file(low.path() / "code" / "app.xml");
                    if (!file) continue;
                    std::stringstream text;
                    text << file.rdbuf();
                    std::string xml = text.str();
                    Title title;
                    title.id = xml_number(xml, "title_id", 16);
                    title.os_version = xml_number(xml, "os_version", 16);
                    title.app_type = (uint32_t)xml_number(xml, "app_type", 16);
                    title.group_id = (uint32_t)xml_number(xml, "group_id", 16);
                    title.sdk_version = (uint32_t)xml_number(xml, "sdk_version", 10);
                    title.version = (uint16_t)xml_number(xml, "title_version", 16);
                    title.path = guest + "/" + high.path().filename().string() + "/" + low.path().filename().string();
                    if (title.id) found.push_back(title);
                }
        }
        std::sort(found.begin(), found.end(), [](const Title &a, const Title &b) { return a.id < b.id; });
        return found;
    }();
    return titles;
}

const Title *find_title(uint64_t id) {
    const auto &titles = installed_titles();
    auto it = std::lower_bound(titles.begin(), titles.end(), id,
                               [](const Title &title, uint64_t target) { return title.id < target; });
    return it != titles.end() && it->id == id ? &*it : nullptr;
}

// wut's MCPTitleListType (packed, 0x61 bytes).
void write_entry(uint32_t entry, const Title &title) {
    memset(host(entry), 0, kTitleListEntrySize);
    st64(entry + 0x00, title.id);
    st32(entry + 0x08, title.group_id);
    snprintf((char *)host(entry + 0x0C), 56, "%s", title.path.c_str());
    st32(entry + 0x44, title.app_type);
    st16(entry + 0x48, title.version);
    st64(entry + 0x4A, title.os_version);
    st32(entry + 0x52, title.sdk_version);
    strcpy((char *)host(entry + 0x56), "mlc");
}

// Writes the titles that match into the list (count, list, size in bytes) and returns how many.
template <typename Match> uint32_t title_list(uint32_t count_ptr, uint32_t list, uint32_t size, Match match) {
    uint32_t count = 0;
    for (const Title &title : installed_titles()) {
        if (!match(title)) continue;
        if (!list || (count + 1) * kTitleListEntrySize > size) break;
        write_entry(list + count * kTitleListEntrySize, title);
        count++;
    }
    if (count_ptr) st32(count_ptr, count);
    return count;
}

// wut MCPDevice (packed, 0x31B bytes).
constexpr uint32_t kDeviceSize = 0x31B;
constexpr uint32_t kDeviceFilesystem = 0x88;
constexpr uint32_t kDevicePath = 0x90;
constexpr uint32_t kDeviceFlags = 0x30F;
constexpr uint32_t kDeviceIndex = 0x317;
// The Wii U Menu shows "Please wait..." and its storage indicator until both internal devices
// report bits 1 and 3 (fn_02269BB4, masks 2 and 8 from fn_02269E30 and fn_02269EF0). Their
// names are not known.
constexpr uint32_t kDeviceReady = 0x2 | 0x8;

struct DeviceInfo {
    const char *type;
    const char *filesystem;
    const char *path;
};
constexpr DeviceInfo kDevices[] = {
    {"mlc", "wfs", "/vol/storage_mlc01"},
    {"slc", "fat", "/vol/storage_slc01"},
};

// Writes the devices that fit in the list and returns how many. Titles wait until both internal
// devices are listed.
uint32_t write_device_list(uint32_t list, uint32_t size) {
    uint32_t n = std::min<uint32_t>(size / kDeviceSize, std::size(kDevices));
    memset(host(list), 0, n * kDeviceSize);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t dev = list + i * kDeviceSize;
        strcpy((char *)host(dev), kDevices[i].type);
        strcpy((char *)host(dev + kDeviceFilesystem), kDevices[i].filesystem);
        strcpy((char *)host(dev + kDevicePath), kDevices[i].path);
        st32(dev + kDeviceFlags, kDeviceReady);
        st32(dev + kDeviceIndex, i);
    }
    return n;
}

// The titles of an app type. The Wii U Menu requires the EULA data title (0x10000015) and reads
// its version at +0x48, but the dumps hold that title's content without its code/app.xml.
uint32_t titles_of_type(uint32_t app_type, uint32_t list, uint32_t size) {
    uint32_t count = title_list(0, list, size, [&](const Title &title) { return title.app_type == app_type; });
    if (count || app_type != kAppTypeEula || !list || size < kTitleListEntrySize) return count;
    memset(host(list), 0, kTitleListEntrySize);
    st64(list + 0x00, 0x0005001B10051000ULL);
    strcpy((char *)host(list + 0x0C), "/vol/storage_mlc01/sys/title/0005001b/10051000");
    st32(list + 0x44, kAppTypeEula);
    st16(list + 0x48, 0);
    return 1;
}

// The running title as a title list entry. wut's MCPTitleListType puts the SDK version at 0x52
// and the device at 0x56, which sysapp reads (020005A0 in sysapp.rpl).
void write_own_title_info(uint32_t info) {
    char path[56];
    const uint64_t id = title_id();
    snprintf(path, sizeof path, "/vol/storage_mlc01/sys/title/%08x/%08x", (uint32_t)(id >> 32), (uint32_t)id);
    write_entry(info, {.id = id, .sdk_version = current_bundle().sdk_version, .path = path});
}

// System version 5.5.6U.
void write_system_version(uint32_t out) {
    st32(out + 0, 5);
    st32(out + 4, 5);
    st32(out + 8, 6);
    st8(out + 12, 'U');
}

// Factory settings: product and game region.
void write_sys_prod_settings(uint32_t out) {
    memset(MEM(out), 0, kSysProdSettingsSize);
    st32(out + 0, kRegionUsa);
    st32(out + 8, kRegionUsa);
}

// Eco mode settings, the items of eco.xml: enable, max on time and default off time. Eco mode is
// off until the program changes it.
constexpr const char *kEcoSettings[] = {"eco.enable", "eco.max_on_time", "eco.default_off_time"};

void change_eco_settings(uint32_t enable, uint32_t max_on_time, uint32_t default_off_time) {
    ucdb().set_u32(kEcoSettings[0], enable);
    ucdb().set_u32(kEcoSettings[1], max_on_time);
    ucdb().set_u32(kEcoSettings[2], default_off_time & 0xFFFF);
}

} // namespace

HLE(MCP_Open) { RETURN(1); }
HLE(MCP_Close) { RETURN(0); }

HLE(MCP_GetSystemVersion) {
    if (!ARG(1)) RETURN(kMcpInvalidArgument);
    write_system_version(ARG(1));
    RETURN(0);
}

HLE(MCP_GetSysProdSettings) {
    if (!ARG(1) || (ARG(1) & 63)) RETURN(kMcpInvalidArgument);
    write_sys_prod_settings(ARG(1));
    RETURN(0);
}

// (handle, count out, list, size). The Wii U Menu sets the count to 0 before the call
// (022697B4), so it is not a capacity.
HLE(MCP_DeviceList) {
    if (!ARG(1) || !ARG(2)) RETURN(kMcpInvalidArgument);
    if (ARG(3) < kDeviceSize) RETURN(-0x1D);
    st32(ARG(1), write_device_list(ARG(2), ARG(3)));
    RETURN(kMcpSuccess);
}

HLE(MCP_FullDeviceList) { impl_MCP_DeviceList(c); }

// (handle, enable out, max on time out, default off time out)
HLE(MCP_GetEcoSettings) {
    if (!ARG(1) || !ARG(2) || !ARG(3)) RETURN(kMcpInvalidArgument);
    for (int i = 0; i < 3; i++) st32(ARG(i + 1), ucdb().get_u32(kEcoSettings[i]));
    RETURN(kMcpSuccess);
}

HLE(MCP_ChangeEcoSettings) {
    if (ARG(2) == UINT32_MAX || ARG(3) > 0x1517F) RETURN(kMcpBadRequest);
    change_eco_settings(ARG(1), ARG(2), ARG(3));
    RETURN(kMcpSuccess);
}

// (handle, count out, list, size)
HLE(MCP_TitleList) {
    if (!ARG(2) || !ARG(3)) {
        if (ARG(1)) st32(ARG(1), installed_titles().size());
        RETURN(kMcpSuccess);
    }
    title_list(ARG(1), ARG(2), ARG(3), [](const Title &) { return true; });
    RETURN(kMcpSuccess);
}

// (handle, app type, count out, list, size)
HLE(MCP_TitleListByAppType) {
    uint32_t app_type = ARG(1), count_ptr = ARG(2);
    uint32_t count = titles_of_type(app_type, ARG(3), ARG(4));
    if (count_ptr) st32(count_ptr, count);
    RETURN(kMcpSuccess);
}

// (handle, device name, count out, list, size). Every title is on the internal storage.
HLE(MCP_TitleListByDevice) {
    bool mlc = guest_string(ARG(1)) == "mlc";
    title_list(ARG(2), ARG(3), ARG(4), [&](const Title &) { return mlc; });
    RETURN(kMcpSuccess);
}

// (handle, title, info): the title's list entry. The title ID takes r5 and r6, so info is r7.
HLE(MCP_GetTitleInfo) {
    const Title *title = find_title(arg_u64(c, 5));
    if (!title || !ARG(4)) RETURN(0xFFFBFFFE);
    write_entry(ARG(4), *title);
    RETURN(kMcpSuccess);
}

// (handle, title, device name, info)
HLE(MCP_GetTitleInfoByTitleAndDevice) {
    const Title *title = find_title(arg_u64(c, 5));
    if (!ARG(5)) RETURN(kMcpBadRequest);
    if (!title || guest_string(ARG(4)) != "mlc") RETURN(0xFFFBFFBD);
    write_entry(ARG(5), *title);
    RETURN(kMcpSuccess);
}

// (handle, title ID out): the running title.
HLE(MCP_GetTitleId) {
    if (!ARG(1)) RETURN(kMcpInvalidArgument);
    st64(ARG(1), title_id());
    RETURN(kMcpSuccess);
}

// (handle, info)
HLE(MCP_GetOwnTitleInfo) {
    if (!ARG(1)) RETURN(kMcpInvalidArgument);
    write_own_title_info(ARG(1));
    RETURN(kMcpSuccess);
}

// (handle, title, device type, info). Every title is on the internal storage.
HLE(MCP_GetTitleInfoByTitleAndDeviceType) {
    const Title *title = find_title(arg_u64(c, 5));
    if (!title || !ARG(5)) RETURN(kMcpFailed);
    write_entry(ARG(5), *title);
    RETURN(kMcpSuccess);
}
HLE(MCP_GetTitleSize) { RETURN(kMcpFailed); }
HLE(MCP_InstallUtilGetTitleEnability) { RETURN(kMcpFailed); }

// Nothing is copied, deleted or updated, and no operation is in progress to abort or finish.
HLE(MCP_CopyTitleWithoutFlushAsync) { RETURN(kMcpFailed); }
HLE(MCP_CopyTitleDoneAsync) { RETURN(kMcpFailed); }
HLE(MCP_CopyTitleAbort) { RETURN(kMcpNoOperation); }
HLE(MCP_DeleteTitleWithoutFlushAsync) { RETURN(kMcpFailed); }
HLE(MCP_DeleteTitleDoneAsync) { RETURN(kMcpFailed); }
HLE(MCP_DeleteTitleAbort) { RETURN(kMcpNoOperation); }
HLE(MCP_DeleteUserDataWithException) { RETURN(kMcpFailed); }
HLE(MCP_UpdateLaunchUpdater) { RETURN(0xFFFBFFFC); }
HLE(MCP_UpdateCheckContext) {
    if (ARG(1)) st32(ARG(1), 0);
    RETURN(kMcpSuccess);
}

// Selecting a target does not probe for a USB device.
HLE(MCP_InstallSetTargetUsb) { RETURN(kMcpSuccess); }

// (handle, buffer, 0x200, index): the caller continues only on 0x200, so zero ends the enumeration.
HLE(MCP_GetSystemCrashLogDescription) { RETURN(0); }
// No log is stored; collection is reported as done.
HLE(MCP_TriggerCrashLogCollectionEx) { RETURN(kMcpSuccess); }

// Quota locking and ivs setup need no state here.
HLE(MCPFlush_Initialize) { RETURN(kMcpSuccess); }
HLE(MCPFlush_Finalize) { RETURN(kMcpSuccess); }
HLE(MCPFlush_LockRootQuota) { RETURN(kMcpSuccess); }
HLE(MCPFlush_UnlockRootQuota) { RETURN(kMcpSuccess); }
HLE(MCPFlush_FlushLockedRootQuota) { RETURN(kMcpSuccess); }
HLE(MCPFlush_RollbackLockedRootQuota) { RETURN(kMcpSuccess); }
HLE(MCP_InitializeIvs) { RETURN(kMcpSuccess); }
HLE(MCP_PreloadTitleFolder) { RETURN(kMcpSuccess); }
