/*
 * kbd.c - Tanmatsu keyboard to PC-98 keyboard translation.
 *
 * Event sources (see targets/tanmatsu/badge_bsp_input.c of the badge BSP):
 *  - SCANCODE events report the exact make/break of every physical key (break = code | 0x80, escaped
 *    keys 0xe0xx). They carry no modifier flags, so Shift, Fn and Meta are tracked from their own
 *    scancodes. They are used for all keys except the space bar and the volume buttons.
 *  - NAVIGATION events: SPACE_L/M/R report the three space bar segments separately (the SPACE scancode
 *    only reports the bar as a whole); SUPER (press + release) is sent when Meta is tapped without being
 *    used as a modifier -> menu; VOLUME_UP/DOWN -> volume actions. All other navigation events duplicate
 *    scancodes and are ignored, as are KEYBOARD (character) and ACTION events.
 *
 * Every physical key has a record of what its press produced (a PC-98 key, Shift, Fn, a joystick bit,
 * ...). Its release undoes exactly that, whatever happened to modifiers or settings in between. Releases of
 * keys whose press was not seen (e.g. still held when the menu closed) are ignored. PC-98 keys are
 * reference counted, so two physical keys producing the same PC-98 key (several space bar segments) give
 * a single make and break.
 *
 * PC-98 SHIFT is computed: it follows the Tanmatsu Shift keys, except while a key typed in the
 * "US (as printed)" layout needs a different shift state on the PC-98 (Shift+2 '@' is the unshifted PC-98
 * '@' key, '=' is PC-98 Shift+'-'). That key owns a shift override until it is released or another key is
 * pressed; SHIFT is changed before its make code and restored after its break code.
 *
 * Typematic: the np2 core does not emulate the keyboard's auto-repeat (the np2 ports use the host's key
 * repeat). The most recently pressed key is repeated here, after REPEAT_DELAY_TICKS and then every
 * REPEAT_RATE_TICKS, by sending its make code again; the core turns that into the PC-98 break+make repeat
 * sequence and suppresses it for keys that never repeat (f-keys, modifiers) or when the guest disabled
 * repeat. A periodic esp_timer (60 Hz) drives typematic and the keyboard mouse; it only runs while needed.
 *
 * Threading: kbd_handle_event() and kbd_reset() must be called from the same task (the input dispatcher).
 * The timer callback runs in the esp_timer task. The state it shares with the dispatcher (repeat key, mouse
 * motion) is guarded by s_timer_mux; repeat make codes are only sent while holding it and the dispatcher
 * stops the repeat under the same lock before sending a break code, so a repeat never follows a release.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "np2emu.h"
#include "np2kbd.h"
#include "np2port.h"

static const char* TAG = "kbd";

#define TICK_US            16667 /* timer period (60 Hz) */
#define REPEAT_DELAY_TICKS 30    /* a held key starts repeating after 500 ms ... */
#define REPEAT_RATE_TICKS  3     /* ... and then repeats every 50 ms */
#define MOUSE_ACCEL_TICKS  45    /* keyboard mouse speeds up to 4x its start speed within 0.75 s */
#define MOUSE_SPEED_DEF    4

/* Values of the "arrows" setting */
enum { ARROWS_CURSOR = 0, ARROWS_NUMPAD = 1, ARROWS_JOYSTICK = 2, ARROWS_MOUSE = 3 };

/* Physical key ids: scancodes 0x01-0x7f map to themselves, escaped scancodes 0xe0xx to 0x80 | xx, and the
 * space bar segments (navigation events) get ids of their own. */
#define SCANCODE_ID(sc) ((uint16_t)(((sc) >= 0xe000) ? (0x80 | ((sc) & 0x7f)) : (sc)))
#define ID(name)        SCANCODE_ID(BSP_INPUT_SCANCODE_##name)
#define KEY_ID_SPACE_L  0x100
#define KEY_ID_SPACE_M  0x101
#define KEY_ID_SPACE_R  0x102
#define KEY_ID_COUNT    0x103
#define KEY_ID_NONE     0xffff

/* PC-98 SHIFT state required by a key */
enum {
    SH_USER = 0, /* follow the Tanmatsu Shift keys */
    SH_OFF,      /* PC-98 SHIFT released while the key is held */
    SH_ON,       /* PC-98 SHIFT pressed while the key is held */
};

/* What a held physical key produced */
enum {
    HELD_NONE = 0,  /* not held, or its press was not seen since the last reset */
    HELD_IGNORED,   /* nothing (frontend action, unmapped key) */
    HELD_PC98,      /* PC-98 key 'code' */
    HELD_SHIFT,     /* a Tanmatsu Shift key (counts towards PC-98 SHIFT) */
    HELD_FN,        /* the Fn key */
    HELD_META,      /* the Meta key (frontend modifier) */
    HELD_JOY,       /* joystick bit 'code' */
    HELD_MOUSE_DIR, /* keyboard mouse direction 'code' (0 up, 1 down, 2 left, 3 right) */
    HELD_MOUSE_BTN, /* mouse button 'code' (0 left, 1 right) */
};

typedef struct {
    uint8_t held; /* HELD_* */
    uint8_t code;
} key_rec_t;

typedef struct {
    uint16_t id;
    uint8_t  code;
} keymap_t;

typedef struct {
    uint8_t code;
    uint8_t shift; /* SH_* */
} keyout_t;

typedef struct {
    uint16_t id;
    keyout_t plain;   /* symbol printed on the key */
    keyout_t shifted; /* symbol printed on the key, typed with Shift */
} usmap_t;

/* ------------------------------------------------------------------------------------------------
 * Mapping tables
 * --------------------------------------------------------------------------------------------- */

/* Layout "PC-98 JIS (positional)": each key acts as the PC-98 key in the same position. Also the base of
 * the US layout for all keys that are not in s_us_map. */
static const keymap_t s_base_map[] = {
    {ID(ESC), PC98_KEY_ESC},
    {ID(GRAVE), PC98_KEY_YEN},
    {ID(1), PC98_KEY_1},
    {ID(2), PC98_KEY_2},
    {ID(3), PC98_KEY_3},
    {ID(4), PC98_KEY_4},
    {ID(5), PC98_KEY_5},
    {ID(6), PC98_KEY_6},
    {ID(7), PC98_KEY_7},
    {ID(8), PC98_KEY_8},
    {ID(9), PC98_KEY_9},
    {ID(0), PC98_KEY_0},
    {ID(MINUS), PC98_KEY_MINUS},
    {ID(EQUAL), PC98_KEY_CARET},
    {ID(BACKSPACE), PC98_KEY_BS},
    {ID(TAB), PC98_KEY_TAB},
    {ID(Q), PC98_KEY_Q},
    {ID(W), PC98_KEY_W},
    {ID(E), PC98_KEY_E},
    {ID(R), PC98_KEY_R},
    {ID(T), PC98_KEY_T},
    {ID(Y), PC98_KEY_Y},
    {ID(U), PC98_KEY_U},
    {ID(I), PC98_KEY_I},
    {ID(O), PC98_KEY_O},
    {ID(P), PC98_KEY_P},
    {ID(LEFTBRACE), PC98_KEY_AT},
    {ID(RIGHTBRACE), PC98_KEY_LBRACKET},
    {ID(ENTER), PC98_KEY_RETURN},
    {ID(A), PC98_KEY_A},
    {ID(S), PC98_KEY_S},
    {ID(D), PC98_KEY_D},
    {ID(F), PC98_KEY_F},
    {ID(G), PC98_KEY_G},
    {ID(H), PC98_KEY_H},
    {ID(J), PC98_KEY_J},
    {ID(K), PC98_KEY_K},
    {ID(L), PC98_KEY_L},
    {ID(SEMICOLON), PC98_KEY_SEMICOLON},
    {ID(APOSTROPHE), PC98_KEY_COLON},
    {ID(BACKSLASH), PC98_KEY_RBRACKET},
    {ID(Z), PC98_KEY_Z},
    {ID(X), PC98_KEY_X},
    {ID(C), PC98_KEY_C},
    {ID(V), PC98_KEY_V},
    {ID(B), PC98_KEY_B},
    {ID(N), PC98_KEY_N},
    {ID(M), PC98_KEY_M},
    {ID(COMMA), PC98_KEY_COMMA},
    {ID(DOT), PC98_KEY_DOT},
    {ID(SLASH), PC98_KEY_SLASH},
    {ID(F1), PC98_KEY_F1},
    {ID(F2), PC98_KEY_F2},
    {ID(F3), PC98_KEY_F3},
    {ID(F4), PC98_KEY_F4},
    {ID(F5), PC98_KEY_F5},
    {ID(F6), PC98_KEY_F6},
    {ID(LEFTCTRL), PC98_KEY_CTRL},
    {ID(LEFTALT), PC98_KEY_GRPH},
    {ID(ESCAPED_RALT), PC98_KEY_KANA},
};

/* Layout "US (as printed)": keys whose symbols sit elsewhere on the PC-98 JIS keyboard. Unshifted PC-98
 * legends: - ^ YEN @ [ ; : ] , . / (and _ without a character); shifted: = ` | ~ { + * } < > ? _ and
 * ! " # $ % & ' ( ) on the digits. Digits, letters and , . / are not listed: they use s_base_map. */
static const usmap_t s_us_map[] = {
    {ID(GRAVE), {PC98_KEY_CARET, SH_ON}, {PC98_KEY_AT, SH_ON}},                   /* `  ~ */
    {ID(2), {PC98_KEY_2, SH_USER}, {PC98_KEY_AT, SH_OFF}},                        /* 2  @ */
    {ID(6), {PC98_KEY_6, SH_USER}, {PC98_KEY_CARET, SH_OFF}},                     /* 6  ^ */
    {ID(7), {PC98_KEY_7, SH_USER}, {PC98_KEY_6, SH_USER}},                        /* 7  & */
    {ID(8), {PC98_KEY_8, SH_USER}, {PC98_KEY_COLON, SH_USER}},                    /* 8  * */
    {ID(9), {PC98_KEY_9, SH_USER}, {PC98_KEY_8, SH_USER}},                        /* 9  ( */
    {ID(0), {PC98_KEY_0, SH_USER}, {PC98_KEY_9, SH_USER}},                        /* 0  ) */
    {ID(MINUS), {PC98_KEY_MINUS, SH_USER}, {PC98_KEY_UNDERSCORE, SH_USER}},       /* -  _ */
    {ID(EQUAL), {PC98_KEY_MINUS, SH_ON}, {PC98_KEY_SEMICOLON, SH_USER}},          /* =  + */
    {ID(LEFTBRACE), {PC98_KEY_LBRACKET, SH_USER}, {PC98_KEY_LBRACKET, SH_USER}},  /* [  { */
    {ID(RIGHTBRACE), {PC98_KEY_RBRACKET, SH_USER}, {PC98_KEY_RBRACKET, SH_USER}}, /* ]  } */
    {ID(SEMICOLON), {PC98_KEY_SEMICOLON, SH_USER}, {PC98_KEY_COLON, SH_OFF}},     /* ;  : */
    {ID(APOSTROPHE), {PC98_KEY_7, SH_ON}, {PC98_KEY_2, SH_USER}},                 /* '  " */
    {ID(BACKSLASH), {PC98_KEY_YEN, SH_USER}, {PC98_KEY_YEN, SH_USER}},            /* \  | */
};

/* Fn layer: keys the Tanmatsu does not have. The numeric keypad keeps the PC-98 keypad arrangement on
 * U I O P / J K L ; / M , . / (7 8 9 * / 4 5 6 + / 1 2 3 =). Keys not listed act as without Fn. */
static const keymap_t s_fn_map[] = {
    {ID(ESC), PC98_KEY_STOP},
    {ID(F1), PC98_KEY_VF1},
    {ID(F2), PC98_KEY_VF2},
    {ID(F3), PC98_KEY_VF3},
    {ID(F4), PC98_KEY_VF4},
    {ID(F5), PC98_KEY_VF5},
    {ID(F6), PC98_KEY_COPY},
    {ID(1), PC98_KEY_F1},
    {ID(2), PC98_KEY_F2},
    {ID(3), PC98_KEY_F3},
    {ID(4), PC98_KEY_F4},
    {ID(5), PC98_KEY_F5},
    {ID(6), PC98_KEY_F6},
    {ID(7), PC98_KEY_F7},
    {ID(8), PC98_KEY_F8},
    {ID(9), PC98_KEY_F9},
    {ID(0), PC98_KEY_F10},
    {ID(MINUS), PC98_KEY_UNDERSCORE},
    {ID(EQUAL), PC98_KEY_INS},
    {ID(BACKSPACE), PC98_KEY_DEL},
    {ID(TAB), PC98_KEY_CAPS},
    {ID(U), PC98_KEY_KP_7},
    {ID(I), PC98_KEY_KP_8},
    {ID(O), PC98_KEY_KP_9},
    {ID(P), PC98_KEY_KP_MULTIPLY},
    {ID(LEFTBRACE), PC98_KEY_KP_MINUS},
    {ID(RIGHTBRACE), PC98_KEY_KP_DIVIDE},
    {ID(J), PC98_KEY_KP_4},
    {ID(K), PC98_KEY_KP_5},
    {ID(L), PC98_KEY_KP_6},
    {ID(SEMICOLON), PC98_KEY_KP_PLUS},
    {ID(APOSTROPHE), PC98_KEY_KP_COMMA},
    {ID(BACKSLASH), PC98_KEY_KP_DOT},
    {ID(N), PC98_KEY_KP_0},
    {ID(M), PC98_KEY_KP_1},
    {ID(COMMA), PC98_KEY_KP_2},
    {ID(DOT), PC98_KEY_KP_3},
    {ID(SLASH), PC98_KEY_KP_EQUAL},
    /* ROLL UP scrolls the text up, i.e. it is the PC-98 "page down" (np2 maps PgDn to it as well) */
    {ID(ESCAPED_GREY_UP), PC98_KEY_ROLLDOWN},
    {ID(ESCAPED_GREY_DOWN), PC98_KEY_ROLLUP},
    {ID(ESCAPED_GREY_LEFT), PC98_KEY_HOMECLR},
    {ID(ESCAPED_GREY_RIGHT), PC98_KEY_HELP},
    {KEY_ID_SPACE_L, PC98_KEY_NFER},
    {KEY_ID_SPACE_M, PC98_KEY_SPACE},
    {KEY_ID_SPACE_R, PC98_KEY_XFER},
};

/* Arrow keys in the order up, down, left, right (= joystick bits 0-3) */
static const uint16_t s_arrow_ids[4]    = {ID(ESCAPED_GREY_UP), ID(ESCAPED_GREY_DOWN), ID(ESCAPED_GREY_LEFT),
                                           ID(ESCAPED_GREY_RIGHT)};
static const uint8_t  s_cursor_keys[4]  = {PC98_KEY_UP, PC98_KEY_DOWN, PC98_KEY_LEFT, PC98_KEY_RIGHT};
static const uint8_t  s_numpad_keys[4]  = {PC98_KEY_KP_8, PC98_KEY_KP_2, PC98_KEY_KP_4, PC98_KEY_KP_6};
static const int8_t   s_mouse_step_x[4] = {0, 0, -1, 1};
static const int8_t   s_mouse_step_y[4] = {-1, 1, 0, 0};

/* ------------------------------------------------------------------------------------------------
 * State
 * --------------------------------------------------------------------------------------------- */

/* Dispatcher task only */
static key_rec_t s_keys[KEY_ID_COUNT];
static uint8_t   s_pc98_count[0x80];          /* physical keys holding each PC-98 key */
static uint8_t   s_shift_keys;                /* Tanmatsu Shift keys held */
static bool      s_shift_sent;                /* PC-98 SHIFT state sent to the emulator */
static uint8_t   s_shift_override = SH_USER;  /* SHIFT state required by s_override_owner */
static uint16_t  s_override_owner = KEY_ID_NONE;
static bool      s_fn_held, s_meta_held;
static uint8_t   s_joy;       /* joystick bits, active high (bit0 up .. bit3 right, bit4/5 triggers) */
static uint8_t   s_mouse_btn; /* bit0 left, bit1 right */

static esp_timer_handle_t s_timer;
static bool               s_timer_running;

/* Shared with the timer callback, guarded by s_timer_mux (written only by the dispatcher) */
static portMUX_TYPE s_timer_mux = portMUX_INITIALIZER_UNLOCKED;
static uint16_t     s_rep_id    = KEY_ID_NONE; /* key that auto-repeats */
static uint8_t      s_rep_code;                /* PC-98 key it repeats */
static int          s_rep_ticks;               /* ticks until the next repeat */
static uint8_t      s_mouse_dirs;              /* held mouse directions, bit n = direction n */
static int          s_mouse_speed;             /* "mouse_speed" setting 1..10 */
static int          s_mouse_ticks;             /* ticks since the mouse started moving */
static int          s_mouse_fx, s_mouse_fy;    /* sub-count motion remainder, 1/16 counts */

/* ------------------------------------------------------------------------------------------------
 * Helpers
 * --------------------------------------------------------------------------------------------- */

static uint8_t map_lookup(const keymap_t* map, size_t count, uint16_t id) {
    for (size_t i = 0; i < count; i++) {
        if (map[i].id == id) return map[i].code;
    }
    return PC98_KEY_NONE;
}

static const usmap_t* us_lookup(uint16_t id) {
    for (size_t i = 0; i < sizeof(s_us_map) / sizeof(s_us_map[0]); i++) {
        if (s_us_map[i].id == id) return &s_us_map[i];
    }
    return NULL;
}

static int arrow_dir(uint16_t id) {
    for (int dir = 0; dir < 4; dir++) {
        if (s_arrow_ids[dir] == id) return dir;
    }
    return -1;
}

static int mouse_speed_setting(void) {
    int speed = cfg_get("mouse_speed");
    return (speed < 1 || speed > 10) ? MOUSE_SPEED_DEF : speed;
}

/* KANA lock state of the emulated keyboard (a byte written by the emulator task; a stale read only
 * affects the translation of one key). */
static bool kana_locked(void) {
    return emu_kana_locked();
}

static void pc98_press(uint8_t code) {
    if (s_pc98_count[code]++ == 0) emu_key(code, true);
}

static void pc98_release(uint8_t code) {
    if (s_pc98_count[code] > 0 && --s_pc98_count[code] == 0) emu_key(code, false);
}

/* Bring PC-98 SHIFT in line with the Tanmatsu Shift keys and the current override */
static void shift_update(void) {
    bool want = s_shift_override == SH_ON || (s_shift_override == SH_USER && s_shift_keys > 0);
    if (want != s_shift_sent) {
        s_shift_sent = want;
        emu_key(PC98_KEY_SHIFT, want);
    }
}

/* ------------------------------------------------------------------------------------------------
 * Timer: typematic and keyboard mouse
 * --------------------------------------------------------------------------------------------- */

static void timer_cb(void* arg) {
    int dx = 0, dy = 0;
    taskENTER_CRITICAL(&s_timer_mux);
    if (s_rep_id != KEY_ID_NONE && --s_rep_ticks <= 0) {
        s_rep_ticks = REPEAT_RATE_TICKS;
        emu_key(s_rep_code, true);
    }
    if (s_mouse_dirs) {
        /* speed in 1/16 counts per tick: speed/2 counts at first, 4x that after MOUSE_ACCEL_TICKS */
        int accel = MOUSE_ACCEL_TICKS / 3;
        int v     = s_mouse_speed * 8 * (accel + s_mouse_ticks) / accel;
        if (s_mouse_ticks < MOUSE_ACCEL_TICKS) s_mouse_ticks++;
        for (int dir = 0; dir < 4; dir++) {
            if (s_mouse_dirs & (1 << dir)) {
                s_mouse_fx += s_mouse_step_x[dir] * v;
                s_mouse_fy += s_mouse_step_y[dir] * v;
            }
        }
        dx = s_mouse_fx / 16;
        dy = s_mouse_fy / 16;
        s_mouse_fx -= dx * 16;
        s_mouse_fy -= dy * 16;
    }
    taskEXIT_CRITICAL(&s_timer_mux);
    if (dx || dy) np2port_mouse_move(dx, dy);
}

/* Run the timer exactly while a key may repeat or the keyboard mouse moves */
static void timer_update(void) {
    bool need = s_rep_id != KEY_ID_NONE || s_mouse_dirs != 0;
    if (need == s_timer_running) return;
    if (need) {
        if (s_timer == NULL) {
            const esp_timer_create_args_t args = {.callback = timer_cb, .name = "kbd"};
            if (esp_timer_create(&args, &s_timer) != ESP_OK) {
                ESP_LOGE(TAG, "cannot create the typematic/mouse timer");
                s_timer = NULL;
                return;
            }
        }
        s_timer_running = esp_timer_start_periodic(s_timer, TICK_US) == ESP_OK;
    } else {
        esp_timer_stop(s_timer);
        s_timer_running = false;
    }
}

static void repeat_start(uint16_t id, uint8_t code) {
    taskENTER_CRITICAL(&s_timer_mux);
    s_rep_id    = id;
    s_rep_code  = code;
    s_rep_ticks = REPEAT_DELAY_TICKS;
    taskEXIT_CRITICAL(&s_timer_mux);
}

static void repeat_stop(uint16_t id) {
    taskENTER_CRITICAL(&s_timer_mux);
    if (s_rep_id == id) s_rep_id = KEY_ID_NONE;
    taskEXIT_CRITICAL(&s_timer_mux);
}

static void mouse_dir_press(uint8_t dir) {
    int speed = mouse_speed_setting();
    taskENTER_CRITICAL(&s_timer_mux);
    if (s_mouse_dirs == 0) {
        s_mouse_ticks = 0;
        s_mouse_fx    = 0;
        s_mouse_fy    = 0;
    }
    s_mouse_dirs  |= 1 << dir;
    s_mouse_speed  = speed;
    taskEXIT_CRITICAL(&s_timer_mux);
    /* move one count right away, so that short taps position the pointer precisely */
    np2port_mouse_move(s_mouse_step_x[dir], s_mouse_step_y[dir]);
}

static void mouse_dir_release(uint8_t dir) {
    taskENTER_CRITICAL(&s_timer_mux);
    s_mouse_dirs &= ~(1 << dir);
    taskEXIT_CRITICAL(&s_timer_mux);
}

/* ------------------------------------------------------------------------------------------------
 * Key press / release
 * --------------------------------------------------------------------------------------------- */

/* Press PC-98 key 'code' for physical key 'id', with the given PC-98 SHIFT requirement */
static void press_pc98_key(uint16_t id, uint8_t code, uint8_t shift) {
    s_keys[id].held = HELD_PC98;
    s_keys[id].code = code;
    if (code < PC98_KEY_SHIFT) {
        /* a character/function key: it decides the SHIFT state and becomes the repeating key */
        s_shift_override = shift;
        s_override_owner = (shift == SH_USER) ? KEY_ID_NONE : id;
        shift_update();
        pc98_press(code);
        repeat_start(id, code);
    } else {
        /* CTRL, GRPH, CAPS, KANA (CAPS and KANA toggle their lock on the make code) */
        pc98_press(code);
    }
}

static kbd_action_t meta_combo(uint16_t id) {
    switch (id) {
        case ID(S):
            return KBD_ACTION_SCREENSHOT;
        case ID(B):
            return KBD_ACTION_TOGGLE_STATUS;
        case ID(F1):
            return KBD_ACTION_QUICK_SAVE;
        case ID(F2):
            return KBD_ACTION_QUICK_LOAD;
        default:
            return KBD_ACTION_NONE;
    }
}

static kbd_action_t key_press(uint16_t id) {
    key_rec_t* k = &s_keys[id];
    if (k->held != HELD_NONE) return KBD_ACTION_NONE; /* already held: ignore a repeated make */

    if (id == ID(FN)) {
        k->held   = HELD_FN;
        s_fn_held = true;
        return KBD_ACTION_NONE;
    }
    if (id == ID(ESCAPED_LEFTMETA)) {
        k->held     = HELD_META;
        s_meta_held = true;
        return KBD_ACTION_NONE;
    }
    if (s_meta_held) {
        /* Meta is a frontend modifier: keys pressed with it never reach the PC-98 */
        k->held = HELD_IGNORED;
        return meta_combo(id);
    }
    if (id == ID(LEFTSHIFT) || id == ID(RIGHTSHIFT)) {
        k->held = HELD_SHIFT;
        s_shift_keys++;
        shift_update();
        return KBD_ACTION_NONE;
    }

    int arrows = cfg_get("arrows");
    if (s_fn_held) {
        uint8_t code = map_lookup(s_fn_map, sizeof(s_fn_map) / sizeof(s_fn_map[0]), id);
        if (code != PC98_KEY_NONE) {
            press_pc98_key(id, code, SH_USER);
            return KBD_ACTION_NONE;
        }
    } else if ((arrows == ARROWS_JOYSTICK || arrows == ARROWS_MOUSE) && (id == ID(Z) || id == ID(X))) {
        /* Z / X: joystick triggers or mouse buttons (Fn+Z / Fn+X still type the letters) */
        uint8_t button = (id == ID(Z)) ? 0 : 1;
        if (arrows == ARROWS_JOYSTICK) {
            k->held  = HELD_JOY;
            k->code  = 4 + button;
            s_joy   |= 1 << k->code;
            np2port_joy_set((uint8_t)~s_joy);
        } else {
            k->held      = HELD_MOUSE_BTN;
            k->code      = button;
            s_mouse_btn |= 1 << button;
            np2port_mouse_buttons(s_mouse_btn & 1, s_mouse_btn & 2);
        }
        return KBD_ACTION_NONE;
    }

    int dir = arrow_dir(id);
    if (dir >= 0) {
        switch (arrows) {
            case ARROWS_NUMPAD:
                press_pc98_key(id, s_numpad_keys[dir], SH_USER);
                break;
            case ARROWS_JOYSTICK:
                k->held  = HELD_JOY;
                k->code  = (uint8_t)dir;
                s_joy   |= 1 << dir;
                np2port_joy_set((uint8_t)~s_joy);
                break;
            case ARROWS_MOUSE:
                k->held = HELD_MOUSE_DIR;
                k->code = (uint8_t)dir;
                mouse_dir_press((uint8_t)dir);
                break;
            default:
                press_pc98_key(id, s_cursor_keys[dir], SH_USER);
                break;
        }
        return KBD_ACTION_NONE;
    }

    if (id >= KEY_ID_SPACE_L) {
        uint8_t code = PC98_KEY_SPACE;
        if (cfg_get("space_keys") == 1) {
            code = (id == KEY_ID_SPACE_L) ? PC98_KEY_NFER : (id == KEY_ID_SPACE_R) ? PC98_KEY_XFER : PC98_KEY_SPACE;
        }
        press_pc98_key(id, code, SH_USER);
        return KBD_ACTION_NONE;
    }

    /* US layout, except while KANA is locked or GRPH held: those characters are positional on the PC-98 */
    if (cfg_get("kbd_layout") == 0 && s_pc98_count[PC98_KEY_GRPH] == 0 && !kana_locked()) {
        const usmap_t* us = us_lookup(id);
        if (us != NULL) {
            const keyout_t* out = s_shift_keys ? &us->shifted : &us->plain;
            press_pc98_key(id, out->code, out->shift);
            return KBD_ACTION_NONE;
        }
    }

    uint8_t code = map_lookup(s_base_map, sizeof(s_base_map) / sizeof(s_base_map[0]), id);
    if (code == PC98_KEY_NONE) {
        k->held = HELD_IGNORED;
    } else {
        press_pc98_key(id, code, SH_USER);
    }
    return KBD_ACTION_NONE;
}

static void key_release(uint16_t id) {
    key_rec_t* k = &s_keys[id];
    switch (k->held) {
        case HELD_PC98:
            repeat_stop(id); /* before the break code, so that no repeat can follow it */
            pc98_release(k->code);
            if (s_override_owner == id) {
                s_override_owner = KEY_ID_NONE;
                s_shift_override = SH_USER;
                shift_update();
            }
            break;
        case HELD_SHIFT:
            if (s_shift_keys > 0) s_shift_keys--;
            shift_update();
            break;
        case HELD_FN:
            s_fn_held = false;
            break;
        case HELD_META:
            s_meta_held = false;
            break;
        case HELD_JOY:
            s_joy &= ~(1 << k->code);
            np2port_joy_set((uint8_t)~s_joy);
            break;
        case HELD_MOUSE_DIR:
            mouse_dir_release(k->code);
            break;
        case HELD_MOUSE_BTN:
            s_mouse_btn &= ~(1 << k->code);
            np2port_mouse_buttons(s_mouse_btn & 1, s_mouse_btn & 2);
            break;
        default: /* HELD_NONE (press not seen) or HELD_IGNORED */
            break;
    }
    k->held = HELD_NONE;
}

/* ------------------------------------------------------------------------------------------------
 * Public API
 * --------------------------------------------------------------------------------------------- */

kbd_action_t kbd_handle_event(const bsp_input_event_t* event) {
    kbd_action_t action = KBD_ACTION_NONE;
    uint16_t     id     = KEY_ID_NONE;
    bool         pressed = false;

    if (event->type == INPUT_EVENT_TYPE_SCANCODE) {
        uint32_t raw = (uint32_t)event->args_scancode.scancode;
        uint32_t sc  = raw & ~(uint32_t)BSP_INPUT_SCANCODE_RELEASE_MODIFIER;
        pressed      = !(raw & BSP_INPUT_SCANCODE_RELEASE_MODIFIER);
        if ((sc >= 0x01 && sc <= 0x7f) || (sc >= 0xe000 && sc <= 0xe07f)) {
            id = SCANCODE_ID(sc);
        }
        /* reported as navigation events instead (per space bar segment / as frontend actions) */
        if (id == ID(SPACE) || id == ID(ESCAPED_VOLUME_UP) || id == ID(ESCAPED_VOLUME_DOWN)) {
            id = KEY_ID_NONE;
        }
    } else if (event->type == INPUT_EVENT_TYPE_NAVIGATION) {
        pressed = event->args_navigation.state;
        switch (event->args_navigation.key) {
            case BSP_INPUT_NAVIGATION_KEY_SUPER:
                /* Meta tapped alone (sent on its release, never after a Meta+key combination) */
                if (!pressed) return KBD_ACTION_NONE;
                kbd_reset();
                return KBD_ACTION_MENU;
            case BSP_INPUT_NAVIGATION_KEY_VOLUME_UP:
                return pressed ? KBD_ACTION_VOLUME_UP : KBD_ACTION_NONE;
            case BSP_INPUT_NAVIGATION_KEY_VOLUME_DOWN:
                return pressed ? KBD_ACTION_VOLUME_DOWN : KBD_ACTION_NONE;
            case BSP_INPUT_NAVIGATION_KEY_SPACE_L:
                id = KEY_ID_SPACE_L;
                break;
            case BSP_INPUT_NAVIGATION_KEY_SPACE_M:
                id = KEY_ID_SPACE_M;
                break;
            case BSP_INPUT_NAVIGATION_KEY_SPACE_R:
                id = KEY_ID_SPACE_R;
                break;
            default:
                break;
        }
    } else {
        return KBD_ACTION_NONE;
    }
    if (id == KEY_ID_NONE) return KBD_ACTION_NONE;

    if (pressed) {
        action = key_press(id);
    } else {
        key_release(id);
    }
    timer_update();
    return action;
}

void kbd_reset(void) {
    taskENTER_CRITICAL(&s_timer_mux);
    s_rep_id     = KEY_ID_NONE;
    s_mouse_dirs = 0;
    taskEXIT_CRITICAL(&s_timer_mux);
    timer_update();

    /* Release what this module pressed (its make codes may still be queued while the emulator is paused,
     * so emu_release_all_keys() alone could miss them), then anything else that is held. */
    for (int code = 0; code < 0x80; code++) {
        if (s_pc98_count[code]) emu_key((uint8_t)code, false);
    }
    if (s_shift_sent) emu_key(PC98_KEY_SHIFT, false);
    emu_release_all_keys();

    memset(s_keys, 0, sizeof(s_keys));
    memset(s_pc98_count, 0, sizeof(s_pc98_count));
    s_shift_keys     = 0;
    s_shift_sent     = false;
    s_shift_override = SH_USER;
    s_override_owner = KEY_ID_NONE;
    s_fn_held        = false;
    s_meta_held      = false;
    s_joy            = 0;
    np2port_joy_set(0xff);
    s_mouse_btn = 0;
    np2port_mouse_buttons(false, false);
}

static void help_add(char* buf, size_t size, size_t* len, const char* fmt, ...) {
    if (*len >= size) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *len, size - *len, fmt, ap);
    va_end(ap);
    if (n > 0) *len += (size_t)n;
}

const char* kbd_help_text(void) {
    static char buf[2048];
    size_t      len    = 0;
    int         layout = cfg_get("kbd_layout");
    int         arrows = cfg_get("arrows");

    /* At most 52 characters per line: the help page shows 52 columns of the fixed-width font */
    help_add(buf, sizeof(buf), &len,
             "KEYBOARD\n"
             "Letters, digits, Esc, Tab, Return, Shift and Ctrl\n"
             "map directly. Backspace = BS, F1-F6 = PC-98 F1-F6.\n"
             "Alt L = GRPH, Alt R = KANA (lock).\n");
    if (layout == 0) {
        help_add(buf, sizeof(buf), &len,
                 "Layout US: symbols type what is printed on the\n"
                 "key; \\ is the PC-98 Yen key (DOS path separator).\n"
                 "With KANA on or GRPH held, keys act as the PC-98\n"
                 "key in the same position.\n");
    } else {
        help_add(buf, sizeof(buf), &len,
                 "Layout PC-98 JIS: keys act as the PC-98 key in the\n"
                 "same place: = is ^  [ is @  ] is [  ' is :\n"
                 "\\ is ]  ` is Yen\n");
    }
    if (cfg_get("space_keys") == 1) {
        help_add(buf, sizeof(buf), &len, "Space bar: left NFER, middle Space, right XFER.\n");
    } else {
        help_add(buf, sizeof(buf), &len, "Space bar: Space (Fn+left NFER, Fn+right XFER).\n");
    }
    switch (arrows) {
        case ARROWS_NUMPAD:
            help_add(buf, sizeof(buf), &len, "Arrows: numpad 8 2 4 6.\n");
            break;
        case ARROWS_JOYSTICK:
            help_add(buf, sizeof(buf), &len,
                     "Arrows: joystick, Z = trigger 1, X = trigger 2\n"
                     "(Fn+Z / Fn+X type the letters).\n");
            break;
        case ARROWS_MOUSE:
            help_add(buf, sizeof(buf), &len,
                     "Arrows: mouse (speed %d), Z/X = left/right button\n"
                     "(Fn+Z / Fn+X type the letters).\n",
                     mouse_speed_setting());
            break;
        default:
            help_add(buf, sizeof(buf), &len, "Arrows: cursor keys.\n");
            break;
    }
    help_add(buf, sizeof(buf), &len,
             "Held keys repeat. CAPS and KANA are locks.\n"
             "\n"
             "FN LAYER (hold Fn)\n"
             "Fn+1..0    F1-F10      Fn+F1..F5  VF1-VF5\n"
             "Fn+F6      COPY        Fn+Esc     STOP\n"
             "Fn+Tab     CAPS        Fn+-       _\n"
             "Fn+=       INS         Fn+Bksp    DEL\n"
             "Fn+Up      ROLL DOWN (page up)\n"
             "Fn+Down    ROLL UP (page down)\n"
             "Fn+Left    HOME/CLR    Fn+Right   HELP\n"
             "Fn+Space   left NFER, middle Space, right XFER\n"
             "Numpad     Fn+U I O P = 7 8 9 *\n"
             "           Fn+J K L ; = 4 5 6 +\n"
             "           Fn+M , . / = 1 2 3 =\n"
             "           Fn+N = 0   Fn+[ ] = - /   Fn+' \\ = , .\n"
             "\n"
             "EMULATOR (Meta key)\n"
             "Meta tap   menu        Meta+S     screenshot\n"
             "Meta+B     status bar  Meta+F1    quick save\n"
             "Meta+F2    quick load  Volume     output volume");
    return buf;
}

const char* kbd_pc98_key_name(uint8_t code) {
    static const char* const names[0x80] = {
        [PC98_KEY_ESC] = "ESC",
        [PC98_KEY_1] = "1",
        [PC98_KEY_2] = "2",
        [PC98_KEY_3] = "3",
        [PC98_KEY_4] = "4",
        [PC98_KEY_5] = "5",
        [PC98_KEY_6] = "6",
        [PC98_KEY_7] = "7",
        [PC98_KEY_8] = "8",
        [PC98_KEY_9] = "9",
        [PC98_KEY_0] = "0",
        [PC98_KEY_MINUS] = "-",
        [PC98_KEY_CARET] = "^",
        [PC98_KEY_YEN] = "YEN",
        [PC98_KEY_BS] = "BS",
        [PC98_KEY_TAB] = "TAB",
        [PC98_KEY_Q] = "Q",
        [PC98_KEY_W] = "W",
        [PC98_KEY_E] = "E",
        [PC98_KEY_R] = "R",
        [PC98_KEY_T] = "T",
        [PC98_KEY_Y] = "Y",
        [PC98_KEY_U] = "U",
        [PC98_KEY_I] = "I",
        [PC98_KEY_O] = "O",
        [PC98_KEY_P] = "P",
        [PC98_KEY_AT] = "@",
        [PC98_KEY_LBRACKET] = "[",
        [PC98_KEY_RETURN] = "RETURN",
        [PC98_KEY_A] = "A",
        [PC98_KEY_S] = "S",
        [PC98_KEY_D] = "D",
        [PC98_KEY_F] = "F",
        [PC98_KEY_G] = "G",
        [PC98_KEY_H] = "H",
        [PC98_KEY_J] = "J",
        [PC98_KEY_K] = "K",
        [PC98_KEY_L] = "L",
        [PC98_KEY_SEMICOLON] = ";",
        [PC98_KEY_COLON] = ":",
        [PC98_KEY_RBRACKET] = "]",
        [PC98_KEY_Z] = "Z",
        [PC98_KEY_X] = "X",
        [PC98_KEY_C] = "C",
        [PC98_KEY_V] = "V",
        [PC98_KEY_B] = "B",
        [PC98_KEY_N] = "N",
        [PC98_KEY_M] = "M",
        [PC98_KEY_COMMA] = ",",
        [PC98_KEY_DOT] = ".",
        [PC98_KEY_SLASH] = "/",
        [PC98_KEY_UNDERSCORE] = "_",
        [PC98_KEY_SPACE] = "SPACE",
        [PC98_KEY_XFER] = "XFER",
        [PC98_KEY_ROLLUP] = "ROLL UP",
        [PC98_KEY_ROLLDOWN] = "ROLL DOWN",
        [PC98_KEY_INS] = "INS",
        [PC98_KEY_DEL] = "DEL",
        [PC98_KEY_UP] = "UP",
        [PC98_KEY_LEFT] = "LEFT",
        [PC98_KEY_RIGHT] = "RIGHT",
        [PC98_KEY_DOWN] = "DOWN",
        [PC98_KEY_HOMECLR] = "HOME/CLR",
        [PC98_KEY_HELP] = "HELP",
        [PC98_KEY_KP_MINUS] = "Numpad -",
        [PC98_KEY_KP_DIVIDE] = "Numpad /",
        [PC98_KEY_KP_7] = "Numpad 7",
        [PC98_KEY_KP_8] = "Numpad 8",
        [PC98_KEY_KP_9] = "Numpad 9",
        [PC98_KEY_KP_MULTIPLY] = "Numpad *",
        [PC98_KEY_KP_4] = "Numpad 4",
        [PC98_KEY_KP_5] = "Numpad 5",
        [PC98_KEY_KP_6] = "Numpad 6",
        [PC98_KEY_KP_PLUS] = "Numpad +",
        [PC98_KEY_KP_1] = "Numpad 1",
        [PC98_KEY_KP_2] = "Numpad 2",
        [PC98_KEY_KP_3] = "Numpad 3",
        [PC98_KEY_KP_EQUAL] = "Numpad =",
        [PC98_KEY_KP_0] = "Numpad 0",
        [PC98_KEY_KP_COMMA] = "Numpad ,",
        [PC98_KEY_KP_DOT] = "Numpad .",
        [PC98_KEY_NFER] = "NFER",
        [PC98_KEY_VF1] = "VF1",
        [PC98_KEY_VF2] = "VF2",
        [PC98_KEY_VF3] = "VF3",
        [PC98_KEY_VF4] = "VF4",
        [PC98_KEY_VF5] = "VF5",
        [PC98_KEY_STOP] = "STOP",
        [PC98_KEY_COPY] = "COPY",
        [PC98_KEY_F1] = "F1",
        [PC98_KEY_F2] = "F2",
        [PC98_KEY_F3] = "F3",
        [PC98_KEY_F4] = "F4",
        [PC98_KEY_F5] = "F5",
        [PC98_KEY_F6] = "F6",
        [PC98_KEY_F7] = "F7",
        [PC98_KEY_F8] = "F8",
        [PC98_KEY_F9] = "F9",
        [PC98_KEY_F10] = "F10",
        [PC98_KEY_SHIFT] = "SHIFT",
        [PC98_KEY_CAPS] = "CAPS",
        [PC98_KEY_KANA] = "KANA",
        [PC98_KEY_GRPH] = "GRPH",
        [PC98_KEY_CTRL] = "CTRL",
    };
    if (code >= 0x80 || names[code] == NULL) return "?";
    return names[code];
}
