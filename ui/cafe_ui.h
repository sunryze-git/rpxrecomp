#pragma once
#include "../runtime/frontend.h"

extern "C" {
// Before anything else: calls set for each environment variable the user's saved engine settings stand
// for. The host keeps the variables already in its environment.
void cafe_ui_environment(void (*set)(const char *name, const char *value));
// Instance extensions the library needs on the host's VkInstance.
const char *const *cafe_ui_instance_extensions(uint32_t *count);
// Opens the window and runs until it closes or cafe_ui_quit is called. Main thread.
int cafe_ui_run(const CafeUiHost *host);
// Any thread. Makes cafe_ui_run return.
void cafe_ui_quit();
// Any thread. A guest frame is ready to show.
void cafe_ui_frame_ready();
// Any thread. A title that has no recompiled program was to open. home_pressed: the player pressed HOME for
// it, which opens the menu. Otherwise the running title asked for it. An id of 0 names none.
// wanted: the app that the title asked the HOME Menu to open, or 0.
void cafe_ui_missing_title(uint64_t id, bool home_pressed, uint64_t wanted);
// Any thread. Asks the window to compile a title that the running one starts, which CafeUiHost::compiled
// answers. False if the window has closed.
bool cafe_ui_compile_title(uint64_t id);

// Any thread. The guest when it has the keyboard focus, else the menu while a window of Cafe is active,
// else nobody. The host sends the controller's buttons to the guest itself.
int cafe_ui_input_target();
// Any thread. A controller key for the menu as a Qt::Key value, delivered like a keyboard key.
void cafe_ui_key(int qt_key, bool down, bool repeat);
}
