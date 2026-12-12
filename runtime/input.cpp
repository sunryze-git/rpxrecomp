// vpad and padscore: the GamePad, fed by the window. No other controllers are connected. Only the
// process that holds the foreground gets samples.
#include "iosu.h"
#include "kernel.h"
#include "runtime.h"
#include <cstring>

InputState g_input;

namespace {

struct TouchData {
    be16 x, y, touched, validity;
};

// The part of the controller status this runtime fills in. The structure is 0xAC bytes.
constexpr uint32_t kStatusSize = 0xAC, kTouchOffset = 0x52;
constexpr int32_t kReadNoSamples = -1;
constexpr uint32_t kButtonHome = 0x0002;
// The buttons the program's last VPADRead reported.
ProcessLocal<uint32_t> g_previous_buttons;
// HOME as the last VPADRead of any process saw it.
bool g_home_held = false;

} // namespace

HLE(VPADRead) {
    uint32_t status = ARG(1), error = ARG(3);
    if (!kernel::in_foreground()) {
        if (error) st32(error, (uint32_t)kReadNoSamples);
        RETURN(0);
    }
    if (error) st32(error, 0);
    if (!ARG(2)) RETURN(0);
    memset(MEM(status), 0, kStatusSize);
    uint32_t buttons = g_input.buttons | g_input.pad_buttons;
    uint32_t &previous = *g_previous_buttons;
    // One press reaches one process: the HOME Menu it opens must not see it again.
    bool home = buttons & kButtonHome;
    if (home && !g_home_held) iosu::press_home_button(current_process());
    g_home_held = home;
    st32(status + 0, buttons);
    st32(status + 4, buttons & ~previous);
    st32(status + 8, ~buttons & previous);
    stf32(status + 0x0C, g_input.left_x);
    stf32(status + 0x10, g_input.left_y);
    stf32(status + 0x14, g_input.right_x);
    stf32(status + 0x18, g_input.right_y);
    previous = buttons;
    // The same sample goes into the raw and both filtered touch entries.
    TouchData touch{};
    touch.touched = g_input.touched ? 1 : 0;
    touch.x = (uint16_t)g_input.touch_x.load();
    touch.y = (uint16_t)g_input.touch_y.load();
    for (uint32_t n = 0; n < 3; n++) memcpy(MEM(status + kTouchOffset + 8 * n), &touch, sizeof touch);
    RETURN(1);
}

// Touch samples are produced already in screen space, so calibration passes them through.
HLE_UNLOCKED(VPADGetTPCalibratedPoint) { memmove(MEM(ARG(1)), MEM(ARG(2)), sizeof(TouchData)); }
HLE_UNLOCKED(VPADGetTPCalibrationParam) {
    uint32_t out = ARG(1);
    // Programs applying the record themselves invert raw Y around 4095 first.
    st16(out, 0);
    st16(out + 2, 4095);
    stf32(out + 4, 1.0f);
    stf32(out + 8, -1.0f);
}
HLE_UNLOCKED(VPADSetTPCalibrationParam) {}

HLE_UNLOCKED(KPADReadEx) {
    constexpr int32_t kNoController = -2;
    if (ARG(3)) st32(ARG(3), (uint32_t)kNoController);
    RETURN(0);
}
HLE_UNLOCKED(KPADRead) { RETURN(0); }
HLE_UNLOCKED(WPADProbe) {
    constexpr int32_t kNoController = -1;
    if (ARG(1)) st32(ARG(1), 0xFD);
    RETURN(kNoController);
}

// vpad's VPADInit (0x02000A00) only logs that no call is needed. The two setters store per
// channel parameters (0x02000DE0, 0x0200205C) that nothing here reads: no motion data or repeated
// button triggers are produced.
HLE_UNLOCKED(VPADInit) {}
HLE_UNLOCKED(VPADSetAccParam) {}
HLE_UNLOCKED(VPADSetBtnRepeat) {}
