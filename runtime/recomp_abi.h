// Tables the recompiler generates for the runtime.
#pragma once
#include "ppc.h"

// Marks what the runtime looks up in a bundle: the shared object's or DLL's exports.
#ifdef _WIN32
#define RECOMP_EXPORT __declspec(dllexport)
#else
#define RECOMP_EXPORT __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t module;
    const char *lib;
    const char *name;
    uint32_t addr;
    uint32_t is_func;
    ppc_func_t *thunk;
} RecompImport;

typedef struct {
    uint32_t addr;
    ppc_func_t *fn;
} RecompFunc;

typedef struct {
    uint32_t addr;
    ppc_func_t *orig;
    ppc_func_t **slot;
} RecompHook;

typedef struct {
    const char *name;
    uint32_t module;
    uint32_t addr;
    uint32_t size;
    uint32_t flags;
    int32_t file_section_index;
    uint32_t data_size;
} RecompSection;

// Sparse relocation/patch bytes applied on top of the original RPX/RPL section data.
typedef struct {
    uint32_t section;
    uint32_t offset;
    uint32_t size;
    uint32_t data_offset;
} RecompFixup;

// Module 0 is the program; the others are libraries it can load with OSDynLoad.
typedef struct {
    const char *name;
    uint32_t entry;
    const char *sha256;
} RecompModule;

typedef struct {
    uint32_t module;
    const char *name;
    uint32_t addr;
    uint32_t is_func;
} RecompExport;

// A named function address in a module, for the host (rpxrecomp --coreinit).
typedef struct {
    const char *name;
    uint32_t addr;
} RecompLink;

// Changes whenever RecompBundle or the tables it points to change layout, or when older generated
// code is no longer safe to run.
#define RECOMP_ABI_VERSION 8

// Generated sources name the version they were translated for.
#if defined(PPC_BUNDLE_STATE) && RECOMP_SOURCE_ABI != RECOMP_ABI_VERSION
#error "These sources come from another version of rpxrecomp. Translate the program again."
#endif

// Everything the runtime reads from a recompiled program, exported as recomp_bundle.
typedef struct {
    uint32_t abi_version;
    const RecompModule *modules;
    uint32_t module_count;
    const RecompExport *exports;
    uint32_t export_count;
    const RecompImport *imports;
    uint32_t import_count;
    const RecompFunc *funcs;
    uint32_t func_count;
    const RecompHook *hooks;
    uint32_t hook_count;
    const RecompSection *sections;
    uint32_t section_count;
    const RecompFixup *fixups;
    uint32_t fixup_count;
    const uint8_t *fixup_bytes;
    const RecompLink *links;
    uint32_t link_count;
    uint32_t entry;
    uint32_t sda_base;
    uint32_t sda2_base;
    uint32_t stack_size;
    uint32_t sdk_version;
    uint64_t title_id;
    // The host address of the process's guest address 0, which the generated code has as a constant.
    uint64_t mem_base;
    // The generated code's view of the code table, which the runtime fills in.
    ppc_func_t ***code_table;
    uint32_t *code_base;
    uint32_t *code_size;
    // Drops the guest setjmps of the calling thread or `c`'s fiber in the host frames below
    // `below`, which the runtime popped without returning through them.
    void (*forget_jumps)(PPCContext *c, uintptr_t below);
    // The bundle and host atomics must claim the same reservation granules.
    uint32_t *reserve_versions;
} RecompBundle;

void hle_dispatch(PPCContext *c, uint32_t import);

// The bundle exports its target level so the host can reject unsupported instructions.
#if defined(__x86_64__)
#if defined(__AVX2__) && defined(__FMA__) && defined(__BMI2__)
#define RECOMP_X86_LEVEL 3
#elif defined(__SSE4_2__) && defined(__POPCNT__)
#define RECOMP_X86_LEVEL 2
#else
#define RECOMP_X86_LEVEL 1
#endif
#elif defined(__aarch64__)
#if defined(__ARM_FEATURE_ATOMICS)
#define RECOMP_ARM64_LEVEL 2
#else
#define RECOMP_ARM64_LEVEL 1
#endif
#endif

#ifdef __cplusplus
}
#endif
