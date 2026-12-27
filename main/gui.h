/*
 * gui.h - emulator menu (pause menu, disk selection, settings, save states).
 */
#pragma once

#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Pause the emulator, show the menu and handle input until the user closes it (then resume).
 *  input_queue is the BSP input event queue (events are consumed from it while the menu is open). */
void gui_menu_run(QueueHandle_t input_queue);

/** True if no disk is configured (first run): the menu is opened at start-up instead of booting. */
bool gui_first_run(void);

/** Save state slot of the automatic save made when exiting to the launcher (setting "autosave").
 *  It is one past the user slots (NP2_STATE_SLOTS), i.e. NP2_STATE_DIR/state4.np2 (286 engine) or
 *  NP2_STATE_DIR/state4-9821.np2 (386 engine). */
int gui_autosave_slot(void);

/** At start-up (emulator initialised and still paused): when "autosave" is enabled and an automatic
 *  save exists, restore it and delete it (so a stale state is never resumed twice). Returns true when
 *  a state was restored. */
bool gui_autosave_resume(void);

#ifdef __cplusplus
}
#endif
