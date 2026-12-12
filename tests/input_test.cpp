#include "runtime.h"
#include <cassert>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/input.cpp"
#include "../runtime/hle_wpad.cpp"
#include "../runtime/hle_drc.cpp"

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
void ppc_no_process(const char *) { abort(); }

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
}
