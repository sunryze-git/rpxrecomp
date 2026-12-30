// System services (Wii mode, amiibo, launch arguments, settings). There is no console behind them, so
// they report no amiibo settings applet and default settings.
#include "fs.h"
#include "runtime.h"
#include "ucdb.h"
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace {

// An nn::Result failure; the module sits in bits 20 and up. The description is made up.
constexpr uint32_t kResultNfpNoApplet = 0xC0000000 | (27 << 20) | 1;

constexpr uint32_t kCmptProfileSize = 0x20;
// Big-endian rating, organization and restrictions.
constexpr uint32_t kPcConfSize = 12;
uint8_t g_pc_conf[kPcConfSize] = {0, 0, 0, 18};

} // namespace

// nn_cmpt: Wii mode.
HLE(CMPTAcctGetPcConf) {
    if (!ARG(0)) RETURN(-1);
    memcpy(MEM(ARG(0)), g_pc_conf, kPcConfSize);
    RETURN(0);
}
HLE(CMPTAcctSetPcConf) {
    if (!ARG(0)) RETURN(-1);
    memcpy(g_pc_conf, MEM(ARG(0)), kPcConfSize);
    RETURN(0);
}
HLE_UNLOCKED(CMPTAcctGetProfile) {
    if (!ARG(0)) RETURN(-1);
    // The eleven UTF-16 nickname units are followed by two untouched padding bytes.
    uint32_t profile = ARG(0);
    memset(MEM(profile), 0, 0x16);
    st16(profile, 'W');
    st16(profile + 2, 'i');
    st16(profile + 4, 'i');
    st32(profile + 0x18, 0);
    st32(profile + kCmptProfileSize - 4, 1);
    RETURN(0);
}
HLE_UNLOCKED(CMPTAcctSetProfile) { RETURN(ARG(0) ? 0 : -1); }
// The caller ignores the output word.
HLE_UNLOCKED(CMPTIsClean) { RETURN(0); }
HLE_UNLOCKED(CMPTAcctSetScreenType) { RETURN(0); }
HLE_UNLOCKED(CMPTInitSystem) { RETURN(0); }
// There is no vWii to launch.
HLE_UNLOCKED(CMPTLaunchDataManager) { RETURN(-1); }
// Work buffer size for launching Wii mode.
HLE(CMPTGetDataSize) {
    st32(ARG(0), 0x00C00000);
    RETURN(0);
}

// nn_nfp: no amiibo settings applet to switch to.
HLE_UNLOCKED(InitializeAmiiboSettingsArgsIn__Q2_2nn3nfpFPQ3_2nn3nfp20AmiiboSettingsArgsIn) {
    memset(MEM(ARG(0)), 0, 0x164);
    RETURN(0);
}
HLE_UNLOCKED(SwitchToAmiiboSettings__Q2_2nn3nfpFRCQ3_2nn3nfp20AmiiboSettingsArgsIn) { RETURN(kResultNfpNoApplet); }

// Launch arguments for System Settings: no caller data and no page to jump to.
HLE(_SYSGetSettingsArgs) {
    memset(MEM(ARG(0)), 0, 0x1C);
    RETURN(0);
}

// Launch arguments of Account Settings and Parental Controls: no caller data. Their callers
// read 0x18 bytes (acs fn_020AD56C).
HLE(_SYSGetAccountArgs) {
    memset(MEM(ARG(0)), 0, 0x18);
    RETURN(0);
}
HLE(_SYSGetParentalArgs) {
    memset(MEM(ARG(0)), 0, 0x18);
    RETURN(0);
}
// Launch arguments of the Wii U Menu (men fn_020D3904 reads 0x28 bytes).
HLE(_SYSGetLauncherArgs) {
    memset(MEM(ARG(0)), 0, 0x28);
    RETURN(0);
}

// UC: the system configuration, read and written as named items (ucdb.h). Items the SLC files
// and the defaults do not have read as zero.
namespace {

struct SysConfigItem {
    char name[64];
    be32 access, type;
    be32 error, size, data;
};
static_assert(sizeof(SysConfigItem) == 0x54);

// RECOMP_SYSCONFIG_LOG: log each item the program reads or writes.
const bool g_log_sys_config = getenv("RECOMP_SYSCONFIG_LOG") != nullptr;
constexpr uint32_t kUcFailed = 0xFFFFFFFF;

std::string item_name(const SysConfigItem &item) { return guest_text(item.name, sizeof item.name); }

// The host allocates by the guest's counts and sizes. Both are far above what a title asks for
// in one call or stores in one item.
constexpr uint32_t kMaxUcItems = 1024, kMaxUcItemSize = 0x10000;

// Whether a call's item count and array are in range.
bool valid_items(uint32_t count, uint32_t items) {
    return !count || (count <= kMaxUcItems && mapped_memory(items, count * sizeof(SysConfigItem)));
}

// An item's data, or null when it is too large or not all mapped.
uint8_t *item_data(uint32_t data, uint32_t size) {
    return size <= kMaxUcItemSize ? mapped_memory(data, size) : nullptr;
}

} // namespace

// RECOMP_SYSCONFIG=name=b0,b1,...[;name=...] replaces items, given as bytes in stored order.
UcDb &ucdb() {
    static UcDb *db = [] {
        UcDb *created = new UcDb(nand().slc_directory());
        if (const char *text = getenv("RECOMP_SYSCONFIG")) created->apply_overrides(text);
        return created;
    }();
    return *db;
}

HLE(UCOpen) { RETURN(1); }
HLE(UCClose) { RETURN(0); }

HLE(UCReadSysConfig) {
    if (!valid_items(ARG(1), ARG(2))) RETURN(kUcFailed);
    SysConfigItem *items = host<SysConfigItem>(ARG(2));
    for (uint32_t n = 0; n < ARG(1); n++) {
        SysConfigItem &item = items[n];
        std::string name = item_name(item);
        uint32_t size = item.size, data = item.data;
        if (data && size) {
            uint8_t *out = item_data(data, size);
            if (!out) {
                item.error = kUcFailed;
                continue;
            }
            std::vector<uint8_t> bytes = ucdb().read(name, size);
            memcpy(out, bytes.data(), size);
        }
        item.error = 0;
        if (g_log_sys_config)
            log_line("UCReadSysConfig %s (type %u, %u bytes)", name.c_str(), (uint32_t)item.type, size);
    }
    RETURN(0);
}

HLE(UCWriteSysConfig) {
    uint32_t count = ARG(1);
    if (!valid_items(count, ARG(2))) RETURN(kUcFailed);
    SysConfigItem *items = host<SysConfigItem>(ARG(2));
    if (count == 1) {
        SysConfigItem &item = items[0];
        std::string name = item_name(item);
        uint32_t size = item.size, data = item.data;
        const uint8_t *in = data && size ? item_data(data, size) : nullptr;
        bool stored = !data || !size || (in && ucdb().write(name, (UcType)(uint32_t)item.type, size, in));
        item.error = stored ? 0 : kUcFailed;
        if (g_log_sys_config)
            log_line("UCWriteSysConfig %s (type %u, access %#x, %u bytes)%s", name.c_str(), (uint32_t)item.type,
                     (uint32_t)item.access, size, stored ? "" : " refused");
        RETURN(0);
    }
    std::vector<UcDb::WriteOp> ops;
    std::vector<uint32_t> op_indices;
    ops.reserve(count);
    op_indices.reserve(count);
    for (uint32_t n = 0; n < count; n++) {
        SysConfigItem &item = items[n];
        uint32_t size = item.size, data = item.data;
        if (!data || !size) {
            item.error = 0;
            if (g_log_sys_config)
                log_line("UCWriteSysConfig %s (type %u, access %#x, %u bytes)", item_name(item).c_str(),
                         (uint32_t)item.type, (uint32_t)item.access, size);
            continue;
        }
        const uint8_t *in = item_data(data, size);
        if (!in) {
            item.error = kUcFailed;
            continue;
        }
        ops.push_back({item_name(item), (UcType)(uint32_t)item.type, size, in});
        op_indices.push_back(n);
    }
    if (!ops.empty()) {
        auto ok = std::make_unique<bool[]>(ops.size());
        ucdb().write_batch(ops.data(), ops.size(), ok.get());
        for (size_t i = 0; i < ops.size(); i++) {
            SysConfigItem &item = items[op_indices[i]];
            item.error = ok[i] ? 0 : kUcFailed;
            if (g_log_sys_config)
                log_line("UCWriteSysConfig %s (type %u, access %#x, %u bytes)%s", ops[i].name.c_str(),
                         (uint32_t)item.type, (uint32_t)item.access, ops[i].size, ok[i] ? "" : " refused");
        }
    }
    RETURN(0);
}

HLE(UCDeleteSysConfig) {
    uint32_t count = ARG(1);
    if (!valid_items(count, ARG(2))) RETURN(kUcFailed);
    SysConfigItem *items = host<SysConfigItem>(ARG(2));
    if (count == 1) {
        ucdb().remove(item_name(items[0]));
        RETURN(0);
    }
    if (count > 1) {
        std::vector<std::string> names;
        names.reserve(count);
        for (uint32_t n = 0; n < count; n++) names.push_back(item_name(items[n]));
        ucdb().remove_batch(names.data(), names.size());
    }
    RETURN(0);
}

// nn::save paths. Shared save data (such as Mii Maker's Mii database) is the common save of the
// title that shares it; shared data titles (such as the Mii resources) are system titles on
// internal storage.
namespace {
constexpr uint32_t kSaveOk = 0;
ProcessLocal<bool> g_save_initialized;

// nn_save keeps nn::act initialized from SAVEInit (0x02001970) to SAVEShutdown (0x02001A24).
void call_act(PPCContext *c, const char *name) {
    uint32_t function = loaded_library_function("nn_act", name);
    if (!function) return;
    sched_leave();
    guest_call(c, function);
    sched_enter();
}

void write_path(uint32_t out, uint32_t size, const std::string &path) {
    if (!out || !size) return;
    snprintf(host<char>(out), size, "%s", path.c_str());
}
} // namespace

HLE(SAVEInit) {
    if (!*g_save_initialized) {
        *g_save_initialized = true;
        call_act(c, "Initialize__Q2_2nn3actFv");
    }
    RETURN(kSaveOk);
}
HLE(SAVEShutdown) {
    if (!*g_save_initialized) return;
    *g_save_initialized = false;
    call_act(c, "Finalize__Q2_2nn3actFv");
}
// (title ID, path, out, out size)
HLE_UNLOCKED(SAVEGetSharedSaveDataPath) {
    char path[96];
    snprintf(path, sizeof path, "/vol/storage_mlc01/usr/save/%08x/%08x/user/common/", c->r[3], c->r[4]);
    write_path(c->r[6], c->r[7], path + guest_string(c->r[5]));
    RETURN(kSaveOk);
}
HLE_UNLOCKED(SAVEGetSharedDataTitlePath) {
    char path[96];
    snprintf(path, sizeof path, "/vol/storage_mlc01/sys/title/%08x/%08x/content/", c->r[3], c->r[4]);
    write_path(c->r[6], c->r[7], path + guest_string(c->r[5]));
    RETURN(kSaveOk);
}
