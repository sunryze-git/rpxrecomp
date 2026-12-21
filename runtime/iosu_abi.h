// Tables rpxrecomp iosu generates for the runtime: the recompiled IOSU processes.
#pragma once
#include "arm.h"

// Marks what the runtime looks up in a bundle: the shared object's or DLL's exports.
#ifdef _WIN32
#define IOSU_EXPORT __declspec(dllexport)
#else
#define IOSU_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

// A function's address has bit 0 set for Thumb code.
typedef struct {
    uint32_t addr;
    arm_func_t *fn;
} IosuFunc;

// A segment of a process, from the image's program headers; memory past `filesz` is zero.
typedef struct {
    uint32_t vaddr, memsz, flags, filesz;
    uint32_t file_offset;
} IosuSegment;

// A process's launch record from the image.
typedef struct {
    uint32_t pid;
    const char *name;
    uint32_t entry, priority, stack_size, stack_bottom;
} IosuProcess;

#define IOSU_ABI_VERSION 2

// Everything the runtime reads from the recompiled processes, exported as iosu_bundle.
typedef struct {
    uint32_t abi_version;
    const char *fw_sha256;
    const IosuProcess *processes;
    uint32_t process_count;
    const IosuSegment *segments;
    uint32_t segment_count;
    const IosuFunc *funcs;
    uint32_t func_count;
} IosuBundle;

#ifdef __cplusplus
}
#endif
