// The process-local registry of runtime.h, for a test that links without the runtime's process code.
#pragma once
#include "runtime.h"
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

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
Process::Process(bool iosu) : iosu(iosu) {
    for (size_t i = 0; i < local_types().size(); i++) locals[i] = local_types()[i].first();
}
Process::~Process() {
    for (size_t i = 0; i < local_types().size(); i++) local_types()[i].second(locals[i]);
}
void ppc_no_process(const char *caller) {
    fprintf(stderr, "%s has no guest process\n", caller);
    abort();
}
