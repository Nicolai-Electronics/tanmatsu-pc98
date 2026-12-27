/*
 * gui_settings.h - settings screens of the emulator menu (internal to the GUI module).
 * The pages and items are generated from the settings table (cfg_items()).
 */
#pragma once

#include <stdbool.h>

/** Remember the current values (changed "apply at reset" items get a marker); call when the menu opens. */
void gui_settings_session_begin(void);
/** Release the remembered values; call when the menu closes. */
void gui_settings_session_end(void);
typedef enum {
    GUI_SETTINGS_DONE = 0, /* nothing more to do */
    GUI_SETTINGS_RESET,    /* the user asked to reset the emulated machine now */
    GUI_SETTINGS_RESTART,  /* the CPU engine changed: offer to restart the application */
} gui_settings_result_t;

/** Run the settings screen. */
gui_settings_result_t gui_settings_run(void);
