/*
 * np2kbd.h - Tanmatsu keyboard to PC-98 keyboard translation.
 *
 * kbd_handle_event() is fed every BSP input event while the emulator owns the keyboard. It maps the
 * Tanmatsu scancodes (plus an Fn layer for keys the Tanmatsu does not have) onto PC-98 key codes and
 * sends them to the emulator with emu_key(). Some key combinations are reserved for frontend actions
 * (open the menu, volume, ...) which are returned to the caller.
 *
 * The mapping follows the "kbd_layout", "arrows", "space_keys" and "mouse_speed" settings, read at event
 * time (kbd_help_text() describes it for the current settings). Held keys auto-repeat (the np2 core has no
 * keyboard typematic of its own). kbd_handle_event() and kbd_reset() must be called from the same task.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "bsp/input.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PC-98 keyboard codes (make codes; the break code is code | 0x80) */
enum {
    PC98_KEY_ESC = 0x00, PC98_KEY_1 = 0x01, PC98_KEY_2 = 0x02, PC98_KEY_3 = 0x03, PC98_KEY_4 = 0x04,
    PC98_KEY_5 = 0x05, PC98_KEY_6 = 0x06, PC98_KEY_7 = 0x07, PC98_KEY_8 = 0x08, PC98_KEY_9 = 0x09,
    PC98_KEY_0 = 0x0a, PC98_KEY_MINUS = 0x0b, PC98_KEY_CARET = 0x0c, PC98_KEY_YEN = 0x0d,
    PC98_KEY_BS = 0x0e, PC98_KEY_TAB = 0x0f,
    PC98_KEY_Q = 0x10, PC98_KEY_W = 0x11, PC98_KEY_E = 0x12, PC98_KEY_R = 0x13, PC98_KEY_T = 0x14,
    PC98_KEY_Y = 0x15, PC98_KEY_U = 0x16, PC98_KEY_I = 0x17, PC98_KEY_O = 0x18, PC98_KEY_P = 0x19,
    PC98_KEY_AT = 0x1a, PC98_KEY_LBRACKET = 0x1b, PC98_KEY_RETURN = 0x1c,
    PC98_KEY_A = 0x1d, PC98_KEY_S = 0x1e, PC98_KEY_D = 0x1f, PC98_KEY_F = 0x20, PC98_KEY_G = 0x21,
    PC98_KEY_H = 0x22, PC98_KEY_J = 0x23, PC98_KEY_K = 0x24, PC98_KEY_L = 0x25,
    PC98_KEY_SEMICOLON = 0x26, PC98_KEY_COLON = 0x27, PC98_KEY_RBRACKET = 0x28,
    PC98_KEY_Z = 0x29, PC98_KEY_X = 0x2a, PC98_KEY_C = 0x2b, PC98_KEY_V = 0x2c, PC98_KEY_B = 0x2d,
    PC98_KEY_N = 0x2e, PC98_KEY_M = 0x2f, PC98_KEY_COMMA = 0x30, PC98_KEY_DOT = 0x31,
    PC98_KEY_SLASH = 0x32, PC98_KEY_UNDERSCORE = 0x33, PC98_KEY_SPACE = 0x34, PC98_KEY_XFER = 0x35,
    PC98_KEY_ROLLUP = 0x36, PC98_KEY_ROLLDOWN = 0x37, PC98_KEY_INS = 0x38, PC98_KEY_DEL = 0x39,
    PC98_KEY_UP = 0x3a, PC98_KEY_LEFT = 0x3b, PC98_KEY_RIGHT = 0x3c, PC98_KEY_DOWN = 0x3d,
    PC98_KEY_HOMECLR = 0x3e, PC98_KEY_HELP = 0x3f,
    PC98_KEY_KP_MINUS = 0x40, PC98_KEY_KP_DIVIDE = 0x41, PC98_KEY_KP_7 = 0x42, PC98_KEY_KP_8 = 0x43,
    PC98_KEY_KP_9 = 0x44, PC98_KEY_KP_MULTIPLY = 0x45, PC98_KEY_KP_4 = 0x46, PC98_KEY_KP_5 = 0x47,
    PC98_KEY_KP_6 = 0x48, PC98_KEY_KP_PLUS = 0x49, PC98_KEY_KP_1 = 0x4a, PC98_KEY_KP_2 = 0x4b,
    PC98_KEY_KP_3 = 0x4c, PC98_KEY_KP_EQUAL = 0x4d, PC98_KEY_KP_0 = 0x4e, PC98_KEY_KP_COMMA = 0x4f,
    PC98_KEY_KP_DOT = 0x50, PC98_KEY_NFER = 0x51,
    PC98_KEY_VF1 = 0x52, PC98_KEY_VF2 = 0x53, PC98_KEY_VF3 = 0x54, PC98_KEY_VF4 = 0x55, PC98_KEY_VF5 = 0x56,
    PC98_KEY_STOP = 0x60, PC98_KEY_COPY = 0x61,
    PC98_KEY_F1 = 0x62, PC98_KEY_F2 = 0x63, PC98_KEY_F3 = 0x64, PC98_KEY_F4 = 0x65, PC98_KEY_F5 = 0x66,
    PC98_KEY_F6 = 0x67, PC98_KEY_F7 = 0x68, PC98_KEY_F8 = 0x69, PC98_KEY_F9 = 0x6a, PC98_KEY_F10 = 0x6b,
    PC98_KEY_SHIFT = 0x70, PC98_KEY_CAPS = 0x71, PC98_KEY_KANA = 0x72, PC98_KEY_GRPH = 0x73,
    PC98_KEY_CTRL = 0x74,
    PC98_KEY_NONE = 0xff,
};

typedef enum {
    KBD_ACTION_NONE = 0,
    KBD_ACTION_MENU,         /* open the emulator menu */
    KBD_ACTION_VOLUME_UP,
    KBD_ACTION_VOLUME_DOWN,
    KBD_ACTION_SCREENSHOT,
    KBD_ACTION_QUICK_SAVE,
    KBD_ACTION_QUICK_LOAD,
    KBD_ACTION_TOGGLE_STATUS, /* show/hide the status bar */
} kbd_action_t;

/** Translate one BSP input event. Sends key codes to the emulator; returns a frontend action, if any. */
kbd_action_t kbd_handle_event(const bsp_input_event_t* event);

/** Forget all held keys/modifiers (called when the menu opens and closes) and release them in the emulator,
 *  together with the keyboard joystick and mouse buttons. Releases of keys whose press came before the reset
 *  are ignored afterwards. Also done by kbd_handle_event() itself before it returns KBD_ACTION_MENU. */
void kbd_reset(void);

/** Human readable description of the key mapping for the current settings (ASCII, lines of at most 52
 *  characters separated by '\n'; static buffer, valid until the next call). */
const char* kbd_help_text(void);

/** Name of a PC-98 key code, e.g. "XFER", "F1", "Numpad 7" (for the GUI); "?" for unknown codes. */
const char* kbd_pc98_key_name(uint8_t code);

#ifdef __cplusplus
}
#endif
