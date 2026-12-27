// The runtime's inventory of loadable titles and unusable bundles. No graphics device is required to read it.
#pragma once
#include <cstdint>

extern "C" {

struct CafeUiTitle {
    uint64_t id;
    const char *meta; // directory holding meta.xml and iconTex.tga, or empty
    const char *name; // standalone RPX name, or empty
};

enum CafeUiBundleKind { CAFE_UI_BUNDLE_TITLE, CAFE_UI_BUNDLE_ROOT, CAFE_UI_BUNDLE_IOSU };

struct CafeUiBundle {
    CafeUiBundleKind kind;
    uint64_t id; // the title, 0 for one without a title ID or that cannot be used
    const char *path;
    const char *problem; // why it cannot be used, or empty
};

struct CafeTitleSource {
    void *user;
    // The titles to offer while none runs. With none, the window shows only the running guest.
    const CafeUiTitle *titles;
    uint32_t title_count;
    // Reads the bundles on disk again and returns the whole list of titles, which stays valid until the
    // next call. Null when booting directly.
    void (*rescan)(void *user, const CafeUiTitle **titles, uint32_t *count);
    // What a title's and IOSU's build ID must be for this host to load them: the hash of the sha256sum lines
    // of recomp_abi.h and ppc.h, and of iosu_abi.h and arm.h (recomp.mk, iosu.mk). Empty when it takes any.
    const char *build_id, *iosu_build_id;
    // The bundles found by the last rescan, with root and IOSU where they exist. Valid until the next call.
    // Null when booting directly. Main thread.
    void (*bundles)(void *user, const CafeUiBundle **list, uint32_t *count);
};

} // extern "C"
