/*
 * console.h - remote control / debug console on the USB-Serial-JTAG port (host tool: tools/pc98ctl.py).
 */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Install the USB-Serial-JTAG driver and start the console task (reads commands from the USB serial port).
 *  Can be called early: file, input injection and status commands work right away. */
void console_start(void);

/** Tell the console whether the emulator is initialised (call with true after emu_init() succeeded).
 *  Until then commands that need the emulator (keys, disks, states, settings, ...) answer with an error. */
void console_set_ready(bool ready);

#ifdef __cplusplus
}
#endif
