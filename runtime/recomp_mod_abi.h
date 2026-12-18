// Native plugins run as trusted host code. The host table is valid through shutdown.
// Plugins should check host->abi_version == RECOMP_MOD_ABI_VERSION and
// host->struct_size >= sizeof(RecompModHost) before reading fields.
#pragma once
#include <stdbool.h>
#include "ppc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define RECOMP_MOD_ABI_VERSION 2u

typedef void (*RecompModVblankCallback)(uint64_t frame, void *user);

typedef struct RecompModHost {
    uint32_t abi_version;
    uint32_t struct_size;
    uint64_t title_id;
    uint64_t mem_base;
    void *host_ctx;
    // Transfers raw guest bytes within a single mapped section.
    bool (*read_mem)(void *host_ctx, uint32_t addr, void *dst, uint32_t len);
    bool (*write_mem)(void *host_ctx, uint32_t addr, const void *src, uint32_t len);
    // Use only on a guest thread with a valid context for this title.
    bool (*call_guest)(void *host_ctx, PPCContext *c, uint32_t addr);
    uint32_t (*lookup_link)(void *host_ctx, const char *name);
    // An explicit request takes precedence over RECOMP_REFRESH_HZ until shutdown.
    // Requests made during init take effect when init succeeds; changing the
    // refresh rate mid-run can cause discontinuities in frame-clock mode.
    void (*set_refresh_hz)(void *host_ctx, uint32_t hz);
    // Each AVM vsync, GX2 wait or swap is a notification. Callbacks run outside
    // the runtime lock and may execute on different guest threads. Registrations
    // persist until shutdown.
    bool (*register_vblank_callback)(void *host_ctx, RecompModVblankCallback fn, void *user);
    void (*log)(void *host_ctx, const char *message);
    // Must be called during recomp_mod_init while guest execution is quiescent.
    // If supplied, out_orig receives the previous function for chaining. Failed
    // init rolls back its installs, and session shutdown restores the bundle originals.
    bool (*install_hook)(void *host_ctx, uint32_t addr, ppc_func_t *replacement,
                         ppc_func_t **out_orig);
} RecompModHost;

#if defined(RECOMP_MOD_HOST)
#define RECOMP_MOD_EXPORT
#elif defined(_WIN32)
#define RECOMP_MOD_EXPORT __declspec(dllexport)
#else
#define RECOMP_MOD_EXPORT __attribute__((visibility("default")))
#endif

RECOMP_MOD_EXPORT bool recomp_mod_init(const RecompModHost *host);
// Optional. Invoked on process teardown; must not call call_guest or re-enter
// guest runtime locks. On Windows use RECOMP_MOD_EXPORT on the definition when provided.
#ifndef _WIN32
RECOMP_MOD_EXPORT
#endif
void recomp_mod_shutdown(void);

#ifdef __cplusplus
}
#endif
