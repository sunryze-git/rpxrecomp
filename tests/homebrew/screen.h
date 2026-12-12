#include <coreinit/debug.h>
#include <coreinit/screen.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <malloc.h>
#include <vpad/input.h>

static void show_result(const char *name, bool passed) {
    OSReport("%s: %s\n", name, passed ? "PASS" : "FAIL");
    OSScreenInit();
    const OSScreenID screens[] = {SCREEN_TV, SCREEN_DRC};
    for (int i = 0; i < 2; ++i) {
        OSScreenID id = screens[i];
        OSScreenSetBufferEx(id, memalign(256, OSScreenGetBufferSizeEx(id)));
        OSScreenEnableEx(id, true);
    }
    VPADInit();
    bool pressed = false;
    bool touched = false;
    for (;;) {
        VPADStatus pad;
        if (VPADRead(VPAD_CHAN_0, &pad, 1, NULL) > 0) {
            if (pad.trigger & VPAD_BUTTON_A) pressed = true;
            VPADTouchData point;
            VPADGetTPCalibratedPointEx(VPAD_CHAN_0, VPAD_TP_854X480, &point, &pad.tpNormal);
            if (point.touched && point.x >= 400 && point.x < 454 && point.y >= 215 && point.y < 265)
                touched = true;
        }
        for (int i = 0; i < 2; ++i) {
            OSScreenID id = screens[i];
            OSScreenClearBufferEx(id, !passed ? 0x92162000 : pressed ? 0x00674c00 : 0x16396400);
            OSScreenPutFontEx(id, 4, 4, name);
            OSScreenPutFontEx(id, 4, 6, passed ? "PASS" : "FAIL");
            OSScreenPutFontEx(id, 4, 8, pressed ? "A pressed" : "Press A");
            OSScreenPutFontEx(id, 4, 10, touched ? "Center touched" : "Touch the center");
            OSScreenFlipBuffersEx(id);
        }
        OSSleepTicks(OSMillisecondsToTicks(16));
    }
}
