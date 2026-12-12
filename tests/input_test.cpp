#include "runtime.h"
#include <cassert>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/input.cpp"
#include "../runtime/hle_wpad.cpp"
#include "../runtime/hle_drc.cpp"

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
void ppc_no_process(const char *) { abort(); }
UcDb &ucdb() {
    static UcDb db("");
    return db;
}

auto &types() {
    static std::vector<std::pair<void *(*)(), void (*)(void *)>> registered;
    return registered;
}
size_t process_local_register(void *(*create)(), void (*destroy)(void *)) {
    types().emplace_back(create, destroy);
    return types().size() - 1;
}
Process::Process(bool) {
    for (size_t i = 0; i < types().size(); ++i) locals[i] = types()[i].first();
}
Process::~Process() {
    for (size_t i = 0; i < types().size(); ++i) types()[i].second(locals[i]);
}

uint32_t call(ppc_func_t *fn, std::initializer_list<uint32_t> args = {}) {
    PPCContext cpu{};
    std::copy(args.begin(), args.end(), &cpu.r[3]);
    fn(&cpu);
    return cpu.r[3];
}

int main() {
    Process process;
    tls_process = &process;
    uint8_t memory[1024]{};
    ppc_mem = memory;
    assert(!call(impl_WPADGetStatus));
    call(impl_KPADInit);
    assert(call(impl_WPADGetStatus) == 1);
    assert(call(impl_KPADGetGameMaxControllers) == 4);
    st32(0x80, 0x12345678);
    st32(0x84, 0xAAAAAAAA);
    assert(call(impl_KPADRead, {1, 0x80, 1, 0x84}) == 0);
    assert(ld32(0x80) == 0x12345678 && ld32(0x84) == 0xAAAAAAAA);
    assert(call(impl_KPADReadEx, {1, 0x80, 1, 0x84}) == 0 && ld32(0x84) == uint32_t(-2));
    call(impl_KPADSetConnectCallback, {1, 0x1000});
    call(impl_KPADShutdown);
    call(impl_WPADShutdown);
    assert(call(impl_WPADGetStatus) == 1);
    assert(call(impl_KPADSetConnectCallback, {1, 0x2000}) == 0x1000);

    st32(0x80, 0xFFFFFFFF);
    assert(call(impl_CCRSysCaffeineGetNotificationReadCount, {0x80}) == 0);
    assert(ld32(0x80) == 0x0000FFFF);
    assert(call(impl_CCRSysCaffeineSetNotificationReadCount, {0x1234}) == 0);
    assert(call(impl_CCRSysCaffeineGetNotificationReadCount, {0x80}) == 0);
    assert(ld32(0x80) == 0x1234FFFF);

    call(impl_WPADSetSpeakerVolume, {140});
    assert(call(impl_WPADGetSpeakerVolume) == 127);
    call(impl_WPADSetSpeakerVolume, {60});
    assert(call(impl_WPADGetSpeakerVolume) == 60 && !call(impl_WPADIsSpeakerEnabled));
    call(impl_WPADEnableMotor, {1});
    assert(call(impl_WPADIsMotorEnabled) == 1);
    assert(call(impl_CCRSysSetLCDMode, {5}) == 0);
    assert(call(impl_CCRSysSetCurrentLCDMode, {6}) == UINT32_MAX);
    assert(call(impl_CCRSysGetCurrentLCDMode, {0x80}) == 0 && ld32(0x80) == 5);
    assert(call(impl_CCRSysSetLCDCabcMode, {1}) == 0);
    assert(call(impl_CCRSysSetLCDCabcMode, {2}) == UINT32_MAX);
    assert(call(impl_CCRSysGetLCDCabcMode, {0x80}) == 0 && ld32(0x80) == 1);
    assert(call(impl_CCRSysGetRumbleMode, {0x80}) == 0 && ld32(0x80) == 1);
    assert(call(impl_CCRSysSetRumbleMode, {0}) == 0);
    assert(call(impl_CCRSysGetRumbleMode, {0x80}) == 0 && !ld32(0x80));

    assert(call(impl_CCRSysWlGetWorkSize) == 496);
    assert(call(impl_CCRSysWlUpdateCondition, {0x80}) == uint32_t(-100));
    memset(memory + 0x100, 0xFF, 500);
    call(impl_CCRSysWlSetWorkarea, {0x100});
    assert(!ld32(0x100) && !ld32(0x100 + 492) && ld32(0x100 + 496) == UINT32_MAX);
    assert(call(impl_CCRSysWlUpdateCondition, {0x80}) == uint32_t(-102));
    st32(0x100, 1);
    assert(call(impl_CCRSysWlUpdateCondition, {0x80}) == uint32_t(-104));
    call(impl_CCRSysWlSetWorkarea, {0});
    assert(call(impl_CCRSysWlUpdateCondition, {0x80}) == uint32_t(-100));
}
