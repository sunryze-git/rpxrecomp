// Loads the programs that inside.sh built from test.py's fixtures, as Cafe does, and runs a function of each.
#include "iosu_abi.h"
#include "recomp_abi.h"
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

// The generated code has a call to the runtime for a return that goes elsewhere, which the fixture's does not.
void arm_call(ARMContext *c, uint32_t target) {
    (void)c;
    fprintf(stderr, "arm_call to %#x\n", target);
    exit(1);
}

static void *symbol(const char *path, const char *name) {
    void *library = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    void *found = library ? dlsym(library, name) : NULL;
    if (!found) {
        fprintf(stderr, "%s\n", dlerror());
        exit(1);
    }
    return found;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const RecompBundle *program = symbol(argv[1], "recomp_bundle");
    PPCContext ppc = {.r[3] = 3, .r[4] = 4};
    for (uint32_t i = 0; i < program->func_count; i++)
        if (program->funcs[i].addr == program->entry) program->funcs[i].fn(&ppc);
    const IosuBundle *iosu = symbol(argv[2], "iosu_bundle");
    ARMContext arm = {.r[0] = 5, .r[1] = 6, .r[14] = 0xFFFF0000u};
    for (uint32_t i = 0; i < iosu->func_count; i++)
        if (iosu->funcs[i].addr == iosu->processes[0].entry) iosu->funcs[i].fn(&arm);
    printf("PowerPC %u, ARM %u\n", ppc.r[3], arm.r[0]);
    return ppc.r[3] != 49 || arm.r[0] != 11;
}
