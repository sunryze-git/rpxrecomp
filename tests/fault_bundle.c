// The faulting PC and the bundle descriptor must live in the same shared object.
#include "recomp_abi.h"

RecompBundle *fault_test_bundle(void) {
    static RecompBundle bundle;
    return &bundle;
}

void fault_test_read(const uint8_t *memory) {
    (void)*(volatile const uint8_t *)memory;
}
