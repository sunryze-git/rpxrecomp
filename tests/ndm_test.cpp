// nn::ndm in hle_netsvc.cpp: Initialize and Finalize count per process, and one process's
// Finalize leaves the daemons another suspended as they are. nn::ac connects only when the host's
// network is on, and keeps the error code of a connection that failed.
#include "runtime.h"
#include <cassert>
#include <stdexcept>
#include <vector>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/hle_netsvc.cpp"

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
void ppc_no_process(const char *) { abort(); }
void fatal(const char *format, ...) { throw std::runtime_error(format); }

namespace net {
bool g_online = false;
bool online() { return g_online; }
bool connected() { return g_online; }
const Interface &host_interface() {
    static const Interface found{0x0A000002, 0xFFFFFF00, 0x0A000001, {0x0A000001, 0}};
    return found;
}
} // namespace net

namespace {
std::vector<std::pair<void *(*)(), void (*)(void *)>> &local_types() {
    static std::vector<std::pair<void *(*)(), void (*)(void *)>> types;
    return types;
}
} // namespace

size_t process_local_register(void *(*create)(), void (*destroy)(void *)) {
    local_types().emplace_back(create, destroy);
    return local_types().size() - 1;
}
Process::Process(bool) {
    for (size_t i = 0; i < local_types().size(); i++) locals[i] = local_types()[i].first();
}
Process::~Process() {
    for (size_t i = 0; i < local_types().size(); i++) local_types()[i].second(locals[i]);
}

uint32_t call(void (*function)(PPCContext *), std::initializer_list<uint32_t> args = {}) {
    PPCContext c{};
    int reg = 3;
    for (uint32_t arg : args) c.r[reg++] = arg;
    function(&c);
    return c.r[3];
}

constexpr uint32_t kStatus = 0x100, kDaemon = 2;

uint32_t daemon_status() {
    call(impl_GetDaemonStatus__Q2_2nn3ndmFPQ4_2nn3ndm7IDaemon6StatusQ4_2nn3ndm4Cafe10DaemonName, {kStatus, kDaemon});
    return ld32(kStatus);
}

int main() {
    uint8_t memory[0x1000] = {};
    ppc_mem = memory;
    Process menu, title;
    menu.mem = title.mem = memory;
    st32(0x80, UINT32_MAX);
    st32(0x84, UINT32_MAX);
    assert(call(impl_IsSystemConnected__Q2_2nn2acFPbPQ3_2nn2ac6ApType, {0x80, 0x84}) == 0);
    assert(ld32(0x80) == 0x00FFFFFF && !ld32(0x84));
    assert(call(impl_IsSystemConnected__Q2_2nn2acFPbPQ3_2nn2ac6ApType, {0, 0}) == 0xC0D0C980);
    assert(call(impl_curl_global_init, {3}) == 0);
    {
        ProcessScope scope(&menu);
        st32(0x88, UINT32_MAX);
        assert(!call(impl_GetLastErrorCode__Q2_2nn2acFPUi, {0x88}) && !ld32(0x88));
        assert(call(impl_ConnectAsync__Q2_2nn2acFv) == kResultConnectFailed);
        assert(!call(impl_GetLastErrorCode__Q2_2nn2acFPUi, {0x88}) && ld32(0x88) == 1034100);
        assert(call(impl_Connect__Q2_2nn2acFv) == kResultConnectFailed);
        assert(call(impl_ACClose) == kAcNotInitialized);
        assert(!call(impl_ACInitialize) && !call(impl_Initialize__Q2_2nn2acFv));
        call(impl_ACFinalize);
        assert(!call(impl_ACClose));
        assert(call(impl_ACGetAssignedAddress, {0}) == kAcInvalidPointer);
        assert(call(impl_ACGetAssignedAddress, {0x80}) == kResultNoConfig);
        assert(!call(impl_GetStatus__Q2_2nn2acFPQ3_2nn2ac6Status, {0x80}) && ld32(0x80) == 0);
        assert(!call(impl_GetConnectResult__Q2_2nn2acFPQ2_2nn6Result, {0x88}) && ld32(0x88) == kResultConnectFailed);
        call(impl_Finalize__Q2_2nn2acFv);
        assert(call(impl_ACClose) == kAcNotInitialized);
        assert(call(impl_NSSLInit) == 0);
        assert(call(impl_NSSLCreateContext, {1}) == UINT32_MAX);
        assert(call(impl_NSSLAddServerPKI, {0, 0x69}) == UINT32_MAX);
        assert(call(impl_NSSLDestroyContext, {0}) == UINT32_MAX);
        assert(call(impl_SuspendDaemons__Q2_2nn3ndmFUi, {1u << kDaemon}) == kNdmNotInitialized);
        assert(call(impl_Initialize__Q2_2nn3ndmFv) == 0);
        assert(call(impl_Initialize__Q2_2nn3ndmFv) == 0);
        assert(call(impl_SuspendDaemons__Q2_2nn3ndmFUi, {1u << kDaemon}) == 0);
        assert(!call(impl_SuspendDaemonsAndDisconnectIfWireless__Q2_2nn3ndmFv));
        assert(!call(impl_ResumeDaemonsAndConnect__Q2_2nn3ndmFv));
        assert(daemon_status() == kNdmStatusSuspended);
    }
    {
        ProcessScope scope(&title);
        assert(call(impl_NSSLCreateContext, {1}) == uint32_t(-0x280011));
        assert(call(impl_NSSLFinish) == UINT32_MAX);
        assert(call(impl_IsInitialized__Q2_2nn3ndmFv) == 0);
        assert(call(impl_Initialize__Q2_2nn3ndmFv) == 0);
        assert(call(impl_Finalize__Q2_2nn3ndmFv) == 0);
        assert(call(impl_IsInitialized__Q2_2nn3ndmFv) == 0);
    }
    {
        ProcessScope scope(&menu);
        assert(call(impl_NSSLFinish) == 0);
        assert(call(impl_NSSLCreateContext, {1}) == uint32_t(-0x280011));
        assert(daemon_status() == kNdmStatusSuspended);
        assert(call(impl_Finalize__Q2_2nn3ndmFv) == 0);
        assert(call(impl_IsInitialized__Q2_2nn3ndmFv) == 1);
        assert(call(impl_Finalize__Q2_2nn3ndmFv) == 0);
        assert(call(impl_IsInitialized__Q2_2nn3ndmFv) == 0);
        bool panicked = false;
        try {
            call(impl_Finalize__Q2_2nn3ndmFv);
        } catch (const std::runtime_error &) {
            panicked = true;
        }
        assert(panicked);
        assert(call(impl_Initialize__Q2_2nn3ndmFv) == 0);
        assert(call(impl_ResumeDaemons__Q2_2nn3ndmFUi, {1u << kDaemon}) == 0);
        assert(daemon_status() == kNdmStatusIdle);
    }
    {
        Process online;
        online.mem = memory;
        ProcessScope scope(&online);
        assert(call(impl_Connect__Q2_2nn2acFv) == kResultConnectFailed);
        net::g_online = true;
        assert(!call(impl_Initialize__Q2_2nn2acFv));
        assert(call(impl_GetAssignedAddress__Q2_2nn2acFPUl, {0x80}) == kResultNoConfig);
        st8(0x84, 1);
        assert(!call(impl_IsApplicationConnected__Q2_2nn2acFPb, {0x84}) && !ld8(0x84));
        assert(!call(impl_ConnectAsync__Q2_2nn2acFv));
        st32(0x88, UINT32_MAX);
        assert(!call(impl_GetLastErrorCode__Q2_2nn2acFPUi, {0x88}) && !ld32(0x88));
        assert(!call(impl_GetConnectResult__Q2_2nn2acFPQ2_2nn6Result, {0x88}) && !ld32(0x88));
        assert(!call(impl_IsApplicationConnected__Q2_2nn2acFPb, {0x84}) && ld8(0x84) == 1);
        assert(!call(impl_GetAssignedAddress__Q2_2nn2acFPUl, {0x80}) && ld32(0x80) == 0x0A000002);
        assert(!call(impl_GetAssignedSubnet__Q2_2nn2acFPUl, {0x80}) && ld32(0x80) == 0xFFFFFF00);
        assert(!call(impl_GetAssignedGateway__Q2_2nn2acFPUl, {0x80}) && ld32(0x80) == 0x0A000001);
        assert(!call(impl_IsSystemConnected__Q2_2nn2acFPbPQ3_2nn2ac6ApType, {0x84, 0}) && ld8(0x84) == 1);
        assert(!call(impl_Close__Q2_2nn2acFv));
        assert(!call(impl_IsApplicationConnected__Q2_2nn2acFPb, {0x84}) && !ld8(0x84));
    }
    puts("ndm_test: ok");
}
