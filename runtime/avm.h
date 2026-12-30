// The scan buffers a program flipped to the TV and the GamePad, for the renderer to show.
#pragma once
#include "ppc.h"
#include <cstdint>

namespace avm {

struct ScanBuffer {
    uint32_t addr = 0; // guest address of the first row
    uint32_t width = 0, height = 0;
    uint32_t pitch = 0;        // bytes per row
    uint32_t format_class = 0; // AVM render-attribute format class
    uint64_t flips = 0;        // flips so far; changes whenever a new buffer is shown
};

// Snapshot both pipes after the vsync callbacks finish flipping the current swap record.
bool scan_buffers(ScanBuffer (&out)[2]);
// Registers a host callback invoked when a scan buffer flips or vblank finishes.
void set_flip_wake(void (*wake)());

constexpr uint32_t kDisplayPage = 0x0C206000;
void translate_display_address(uint32_t address);
ppc_func_t *bind_screen_flip(ppc_func_t *flip);

} // namespace avm
