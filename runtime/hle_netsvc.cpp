// netsvc: nn_ac connects to the host's network (net.h), and fails to connect when it is off. Connection
// profiles start empty and are kept in memory for the run. The HLE curl and NSSL, for titles that do not
// recompile nlibcurl and nsysnet, have no network: curl transfers fail with a could-not-connect error,
// and NSS initializes.
#include <array>
#include <cstring>

#include "net.h"
#include "runtime.h"
#include "ucdb.h"

namespace {

constexpr uint32_t kSuccess = 0;
// Placeholder failure nn::Result (not the real system code); callers only test the top bit.
constexpr uint32_t kResultNoConfig = 0xA0D1FA00;
constexpr uint32_t kAcNotInitialized = 0xC0D0CC00, kAcInvalidPointer = 0xC0D0C980;
ProcessLocal<uint32_t> g_ac_initialize_count;
// Whether the process asked nn_ac to connect, and it did.
ProcessLocal<bool> g_ac_connected;

uint32_t ac_connect() {
    if (!net::online() || !net::host_interface().address) return kResultNoConfig;
    *g_ac_connected = true;
    return kSuccess;
}

// (uint32_t *): one of the host's IPv4 settings, in host byte order.
uint32_t ac_assigned(uint32_t out, uint32_t value) {
    if (!*g_ac_initialize_count) return kAcNotInitialized;
    if (!out) return kAcInvalidPointer;
    if (!*g_ac_connected || !net::host_interface().address) return kResultNoConfig;
    st32(out, value);
    return kSuccess;
}

constexpr uint32_t kCurlCouldntConnect = 7;
constexpr uint32_t kCurlHandleSize = 16;

constexpr uint32_t kNetconfProfileSize = 0x280;
// nn::ac::MacAddress is 6 bytes. Locally administered, so it matches no real device.
constexpr uint8_t kMacAddress[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};

// Type bits of a CURLINFO value.
constexpr uint32_t kCurlInfoTypeMask = 0xF00000;
constexpr uint32_t kCurlInfoDouble = 0x300000;

// The console's numbered connection profiles, 1 to 6. The saved ones on the NAND are not read: their
// format is not known here. The startup and compatibility IDs are the NAND's (NETCmn.xml), read when
// first asked for.
constexpr uint32_t kConfigCount = 6;
struct Profiles {
    std::array<std::array<uint8_t, kNetconfProfileSize>, kConfigCount + 1> data{};
    std::array<bool, kConfigCount + 1> exists{};
    uint32_t startup_id = 0, compat_id = 0;
};
Profiles g_profiles;

bool valid_id(uint32_t id) { return id >= 1 && id <= kConfigCount; }

// A kept profile ID, read on first use from the system configuration, else the first profile.
uint32_t configured_id(uint32_t &id, const char *item) {
    if (!id) {
        id = ucdb().get_u32(item);
        if (!valid_id(id)) id = 1;
    }
    return id;
}

} // namespace

HLE(Initialize__Q2_2nn2acFv) {
    ++*g_ac_initialize_count;
    RETURN(kSuccess);
}
HLE(Finalize__Q2_2nn2acFv) {
    if (*g_ac_initialize_count) --*g_ac_initialize_count;
}
HLE(CloseAll__Q2_2nn2acFv) {
    *g_ac_connected = false;
    RETURN(kSuccess);
}
HLE(Connect__Q2_2nn2acFv) { RETURN(ac_connect()); }
HLE(Connect__Q2_2nn2acFQ3_2nn2ac11ConfigIdNum) { RETURN(ac_connect()); }
HLE(ConnectWithRetry__Q2_2nn2acFv) { RETURN(ac_connect()); }
HLE(ACInitialize) { impl_Initialize__Q2_2nn2acFv(c); }
HLE(ACFinalize) { impl_Finalize__Q2_2nn2acFv(c); }
HLE(Close__Q2_2nn2acFv) {
    if (!*g_ac_initialize_count) RETURN(kAcNotInitialized);
    *g_ac_connected = false;
    RETURN(kSuccess);
}
HLE(ACClose) { impl_Close__Q2_2nn2acFv(c); }
HLE(IsApplicationConnected__Q2_2nn2acFPb) {
    if (!*g_ac_initialize_count) RETURN(kAcNotInitialized);
    if (!ARG(0)) RETURN(kAcInvalidPointer);
    st8(ARG(0), *g_ac_connected);
    RETURN(kSuccess);
}
HLE(GetStatus__Q2_2nn2acFPQ3_2nn2ac6Status) {
    if (!*g_ac_initialize_count) RETURN(kAcNotInitialized);
    if (!ARG(0)) RETURN(kAcInvalidPointer);
    st32(ARG(0), 0);
    RETURN(kSuccess);
}
HLE(GetConnectStatus__Q2_2nn2acFPQ3_2nn2ac6Status) { impl_GetStatus__Q2_2nn2acFPQ3_2nn2ac6Status(c); }
// (Result *): the result of the last ConnectAsync.
HLE(GetConnectResult__Q2_2nn2acFPQ2_2nn6Result) {
    if (!*g_ac_initialize_count) RETURN(kAcNotInitialized);
    if (!ARG(0)) RETURN(kAcInvalidPointer);
    st32(ARG(0), *g_ac_connected ? kSuccess : kResultNoConfig);
    RETURN(kSuccess);
}
HLE(GetAssignedAddress__Q2_2nn2acFPUl) { RETURN(ac_assigned(ARG(0), net::host_interface().address)); }
HLE(ACGetAssignedAddress) { impl_GetAssignedAddress__Q2_2nn2acFPUl(c); }
HLE(GetAssignedSubnet__Q2_2nn2acFPUl) { RETURN(ac_assigned(ARG(0), net::host_interface().netmask)); }
HLE(GetAssignedGateway__Q2_2nn2acFPUl) { RETURN(ac_assigned(ARG(0), net::host_interface().gateway)); }
HLE(GetAssignedPreferedDns__Q2_2nn2acFPUl) { RETURN(ac_assigned(ARG(0), net::host_interface().dns[0])); }
HLE(GetAssignedAlternativeDns__Q2_2nn2acFPUl) { RETURN(ac_assigned(ARG(0), net::host_interface().dns[1])); }
HLE(ACConnectAsync) { RETURN(ac_connect()); }
HLE(ConnectAsync__Q2_2nn2acFv) { RETURN(ac_connect()); }
HLE(ConnectAsync__Q2_2nn2acFQ3_2nn2ac11ConfigIdNum) { RETURN(ac_connect()); }
HLE(IsSystemConnected__Q2_2nn2acFPbPQ3_2nn2ac6ApType) {
    if (!ARG(0)) RETURN(kAcInvalidPointer);
    st8(ARG(0), net::online() && net::host_interface().address);
    if (ARG(1)) st32(ARG(1), 0);
    RETURN(kSuccess);
}

// Mii Maker calls the UDS static initializer. Only the absent RPL's private state is initialized.
HLE_UNLOCKED(__sti___11_uds_Api_cpp_f5d9abb2) {}

// (InfraCheck *): 0 reports no infrastructure connection; the caller maps it to status 2 (unverified).
HLE(CheckInfraConnectionEnabled__Q2_2nn2acFPQ3_2nn2ac10InfraCheck) {
    if (ARG(0)) st32(ARG(0), 0);
    RETURN(kSuccess);
}

// (NicType, MacAddress *)
HLE(GetMacAddress__Q2_2nn2acFQ3_2nn2ac7NicTypePQ3_2nn2ac10MacAddress) {
    memcpy(MEM(ARG(1)), kMacAddress, sizeof kMacAddress);
    RETURN(kSuccess);
}

// (ConfigIdNum, bool *)
HLE(IsConfigExisting__Q2_2nn2acFQ3_2nn2ac11ConfigIdNumPb) {
    if (ARG(1)) st8(ARG(1), valid_id(ARG(0)) && g_profiles.exists[ARG(0)]);
    RETURN(kSuccess);
}

// (ConfigIdNum, netconf_profile *): the caller passes a 0x280 byte profile. A profile never saved reads
// as empty: the console keeps a file for each of the six, saved or not (NETCfg0.xml to NETCfg5.xml), and
// the Internet Browser stops when its startup profile does not read (inferred).
HLE(ReadConfig__Q2_2nn2acFQ3_2nn2ac11ConfigIdNumP16netconf_profile_) {
    if (!valid_id(ARG(0))) RETURN(kResultNoConfig);
    memcpy(MEM(ARG(1)), g_profiles.data[ARG(0)].data(), kNetconfProfileSize);
    RETURN(kSuccess);
}
// (ConfigIdNum, const netconf_profile *)
HLE(WriteConfig__Q2_2nn2acFQ3_2nn2ac11ConfigIdNumPC16netconf_profile_) {
    if (!valid_id(ARG(0))) RETURN(kResultNoConfig);
    memcpy(g_profiles.data[ARG(0)].data(), MEM(ARG(1)), kNetconfProfileSize);
    g_profiles.exists[ARG(0)] = true;
    RETURN(kSuccess);
}
HLE(DeleteConfig__Q2_2nn2acFQ3_2nn2ac11ConfigIdNum) {
    if (!valid_id(ARG(0))) RETURN(kResultNoConfig);
    g_profiles.data[ARG(0)].fill(0);
    g_profiles.exists[ARG(0)] = false;
    RETURN(kSuccess);
}
HLE(SetValidFlag__Q2_2nn2acFQ3_2nn2ac11ConfigIdNumb) {
    RETURN(valid_id(ARG(0)) && g_profiles.exists[ARG(0)] ? kSuccess : kResultNoConfig);
}
// The AOSS (automatic setup) settings are accepted and not kept: nothing reads them back.
HLE(WriteAossConfig__Q2_2nn2acFQ3_2nn2ac11ConfigIdNumPC12aoss_config_) {
    RETURN(valid_id(ARG(0)) ? kSuccess : kResultNoConfig);
}

HLE(GetStartupId__Q2_2nn2acFPQ3_2nn2ac11ConfigIdNum) {
    uint32_t id = configured_id(g_profiles.startup_id, "NETCmn.default_netconf");
    if (ARG(0)) st32(ARG(0), id);
    RETURN(kSuccess);
}
HLE(SetStartupId__Q2_2nn2acFQ3_2nn2ac11ConfigIdNum) {
    if (!valid_id(ARG(0))) RETURN(kResultNoConfig);
    g_profiles.startup_id = ARG(0);
    RETURN(kSuccess);
}
HLE(GetCompatId__Q2_2nn2acFPQ3_2nn2ac11ConfigIdNum) {
    uint32_t id = configured_id(g_profiles.compat_id, "NETCmn.compat_default_id");
    if (ARG(0)) st32(ARG(0), id);
    RETURN(kSuccess);
}
HLE(SetCompatId__Q2_2nn2acFQ3_2nn2ac11ConfigIdNum) {
    if (!valid_id(ARG(0))) RETURN(kResultNoConfig);
    g_profiles.compat_id = ARG(0);
    RETURN(kSuccess);
}
HLE(GetLastErrorCode__Q2_2nn2acFPUi) {
    if (ARG(0)) st32(ARG(0), 0);
    RETURN(kSuccess);
}

HLE(curl_global_init) { RETURN(0); }
HLE(curl_global_init_mem) { RETURN(0); }
HLE(curl_global_cleanup) {}

HLE(curl_easy_init) {
    uint32_t handle = system_arena().alloc(kCurlHandleSize, 4);
    if (handle) memset(MEM(handle), 0, kCurlHandleSize);
    RETURN(handle);
}
HLE(curl_easy_cleanup) {
    if (ARG(0)) system_arena().free(ARG(0));
}
HLE(curl_easy_setopt) { RETURN(0); }
HLE(curl_easy_perform) { RETURN(kCurlCouldntConnect); }

// (handle, CURLINFO, out *): no transfer happened, so every value is zero.
HLE(curl_easy_getinfo) {
    if (ARG(2)) {
        st32(ARG(2), 0);
        if ((ARG(1) & kCurlInfoTypeMask) == kCurlInfoDouble) st32(ARG(2) + 4, 0);
    }
    RETURN(0);
}

HLE(NSSInit) { RETURN(0); }
HLE(NSSFinish) { RETURN(0); }
HLE(NSSSecureStoreDeleteTitleObjStore) { RETURN(0); }

namespace {
ProcessLocal<bool> g_nssl_open;
// nsysnet checks for an open descriptor before submitting the ioctl. Offline, every
// /dev/nsec/nssl ioctl returns NSSL_ERROR_GENERIC.
int32_t nssl_result() { return *g_nssl_open ? -1 : -0x280011; }
} // namespace

HLE(NSSLInit) {
    *g_nssl_open = true;
    RETURN(0);
}
HLE(NSSLFinish) {
    if (!*g_nssl_open) RETURN(-1);
    *g_nssl_open = false;
    RETURN(0);
}
HLE(NSSLCreateContext) { RETURN(nssl_result()); }
HLE(NSSLDestroyContext) { RETURN(nssl_result()); }
HLE(NSSLAddServerPKI) { RETURN(nssl_result()); }

namespace {

// nn_ndm counts Initialize calls in its own data, so per process: the first opens /dev/ndm and the
// last Finalize closes it (Initialize 0x0200037C, Finalize 0x020005D8).
ProcessLocal<uint32_t> g_ndm_initialize_count;
// Daemon suspension is kept by IOSU's NDM, for every process; the library only forwards the mask.
uint32_t g_ndm_suspended_mask = 0;
bool g_ndm_all_suspended = false;

constexpr uint32_t kNdmStatusIdle = 1;
constexpr uint32_t kNdmStatusSuspended = 3;
constexpr uint32_t kNdmNotInitialized = 0xC0B03200;

} // namespace

HLE(Initialize__Q2_2nn3ndmFv) {
    ++*g_ndm_initialize_count;
    RETURN(kSuccess);
}
HLE(Finalize__Q2_2nn3ndmFv) {
    uint32_t &count = *g_ndm_initialize_count;
    if (!count) fatal("nn::ndm::Finalize without Initialize");
    --count;
    RETURN(kSuccess);
}
HLE(IsInitialized__Q2_2nn3ndmFv) { RETURN(*g_ndm_initialize_count ? 1 : 0); }
HLE(SuspendDaemons__Q2_2nn3ndmFUi) {
    if (!*g_ndm_initialize_count) RETURN(kNdmNotInitialized);
    g_ndm_suspended_mask |= ARG(0);
    RETURN(kSuccess);
}
HLE(ResumeDaemons__Q2_2nn3ndmFUi) {
    if (!*g_ndm_initialize_count) RETURN(kNdmNotInitialized);
    g_ndm_suspended_mask &= ~ARG(0);
    RETURN(kSuccess);
}
HLE(EnableResumeDaemons__Q2_2nn3ndmFv) { RETURN(kSuccess); }
HLE(SuspendDaemonsAndDisconnectIfWireless__Q2_2nn3ndmFv) {
    if (!*g_ndm_initialize_count) RETURN(kNdmNotInitialized);
    g_ndm_all_suspended = true;
    RETURN(kSuccess);
}
HLE(ResumeDaemonsAndConnect__Q2_2nn3ndmFv) {
    if (!*g_ndm_initialize_count) RETURN(kNdmNotInitialized);
    g_ndm_all_suspended = false;
    RETURN(kSuccess);
}
HLE(GetDaemonStatus__Q2_2nn3ndmFPQ4_2nn3ndm7IDaemon6StatusQ4_2nn3ndm4Cafe10DaemonName) {
    if (ARG(0)) {
        uint32_t daemon = ARG(1);
        uint32_t status = (daemon < 32 && (g_ndm_all_suspended || (g_ndm_suspended_mask & (1u << daemon))))
            ? kNdmStatusSuspended
            : kNdmStatusIdle;
        st32(ARG(0), status);
    }
    RETURN(kSuccess);
}
