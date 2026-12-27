/*
 * gui_ui.h - small widget toolkit for the emulator menu (internal to the GUI module).
 *
 * Everything draws into the 800x480 landscape pax buffer obtained from video_gui_begin(). Screens are
 * written as simple loops: draw a complete frame when something changed, gui_present(), then block in
 * gui_input() for the next key. Modal dialogs draw on top of the last frame and return when closed; the
 * caller redraws its screen afterwards.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "pax_fonts.h"
#include "pax_gfx.h"

/* ------------------------------------------------------------------------------------------------
 * Geometry, theme and fonts
 * --------------------------------------------------------------------------------------------- */

#define GUI_W 800
#define GUI_H 480

#define GUI_HEADER_H 64  /* title bar (title, section name, subtitle line) */
#define GUI_FOOTER_Y 416 /* footer (help/toast line and key hints) */
#define GUI_LIST_X   16
#define GUI_LIST_Y   72
#define GUI_LIST_W   768
#define GUI_LIST_H   340
#define GUI_ROW_H    26 /* 13 rows fit in the list area */

#define GUI_PATH_MAX 256 /* maximum path length including the terminator (np2 MAX_PATH) */

#define GUI_COL_BG       0xFF14161C
#define GUI_COL_PANEL    0xFF1E222B
#define GUI_COL_LINE     0xFF323846
#define GUI_COL_SEL      0xFF24426A /* selection bar */
#define GUI_COL_KEYCAP   0xFF2C323F
#define GUI_COL_TEXT     0xFFE6E9EF
#define GUI_COL_DIM      0xFF8B93A5
#define GUI_COL_ACCENT   0xFF4FA3FF
#define GUI_COL_WARN     0xFFFFC85A
#define GUI_COL_ERROR    0xFFFF6B6B
#define GUI_COL_OK       0xFF6BD68A
#define GUI_COL_FOLDER   0xFFE8B84F
#define GUI_COL_SHADE    0xA0000000 /* translucent overlay behind dialogs */

/* Saira Regular is an anti-aliased bitmap font with a native height of 18 px (crisp at 18). */
#define GUI_FONT        pax_font_saira_regular
#define GUI_FONT_SIZE   18
/* Saira Condensed, native height 45 px: used for the title only. */
#define GUI_FONT_TITLE  pax_font_saira_condensed
#define GUI_TITLE_SIZE  45
/* Sky Mono is a 7x9 pixel font: 18 px = exactly 2x (14 px per character). */
#define GUI_FONT_MONO   pax_font_sky_mono
#define GUI_MONO_SIZE   18

/* UTF-8 symbols available in Saira Regular */
#define GUI_SYM_UPDOWN    "\xE2\x86\x91\xE2\x86\x93" /* arrows up/down */
#define GUI_SYM_LEFTRIGHT "\xE2\x86\x90\xE2\x86\x92" /* arrows left/right */
#define GUI_SYM_ELLIPSIS  "\xE2\x80\xA6"
#define GUI_SYM_LAQUO     "\xE2\x80\xB9" /* single left-pointing angle quotation mark */
#define GUI_SYM_RAQUO     "\xE2\x80\xBA" /* single right-pointing angle quotation mark */
#define GUI_SYM_DASH      "\xE2\x80\x93" /* en dash */

/* ------------------------------------------------------------------------------------------------
 * Session and input
 * --------------------------------------------------------------------------------------------- */

typedef enum {
    GUI_KEY_NONE = 0,
    GUI_KEY_UP,
    GUI_KEY_DOWN,
    GUI_KEY_LEFT,
    GUI_KEY_RIGHT,
    GUI_KEY_PGUP, /* Fn + Up */
    GUI_KEY_PGDN, /* Fn + Down */
    GUI_KEY_HOME, /* Fn + Left */
    GUI_KEY_END,  /* Fn + Right */
    GUI_KEY_ENTER,
    GUI_KEY_BACK, /* Esc, or Super (which also requests closing the whole menu) */
    GUI_KEY_BACKSPACE,
    GUI_KEY_TAB,
    GUI_KEY_CHAR,   /* printable ASCII character in gui_input_t.ch */
    GUI_KEY_REDRAW, /* nothing pressed, but the footer changed (toast expired, volume changed) */
} gui_key_t;

typedef struct {
    gui_key_t key;
    char      ch;     /* GUI_KEY_CHAR only */
    bool      repeat; /* synthesized by the auto-repeat of a held key */
} gui_input_t;

/** Take over the screen (video_gui_begin) and the input queue. */
void gui_ui_begin(QueueHandle_t input_queue);
/** Hand the screen back to the emulator (video_gui_end). */
void gui_ui_end(void);
/** The GUI pax buffer (valid between gui_ui_begin and gui_ui_end). */
pax_buf_t* gui_pb(void);
/** Show the frame drawn so far. */
void gui_present(void);

/** Block until a key is pressed (or the footer needs a redraw). Arrow keys and Backspace auto-repeat. */
gui_input_t gui_input(void);

/** Ask all screens to close (the menu returns to the emulator). Set by Super and by e.g. "load state". */
void gui_request_close(void);
bool gui_close_requested(void);

/** Remember that the configuration changed (it is saved when the menu closes). */
void gui_mark_cfg_dirty(void);
bool gui_cfg_dirty(void);

/** Show a short message in the footer instead of the help line. */
void gui_toast(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void gui_toast_error(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

/* ------------------------------------------------------------------------------------------------
 * Text
 * --------------------------------------------------------------------------------------------- */

/** Width of text in the default font. */
float gui_text_width(const char* text);
/** Draw text in the default font; returns its width. */
float gui_text(pax_col_t color, float x, float y, const char* text);
/** Draw text clipped to max_w with a trailing ellipsis; returns the drawn width. */
float gui_text_fit(pax_col_t color, float x, float y, float max_w, const char* text);
/** Same, right-aligned to x_right. */
float gui_text_fit_right(pax_col_t color, float x_right, float y, float max_w, const char* text);
/** Draw text clipped with a leading ellipsis (keeps the end visible, e.g. for paths). */
void gui_text_fit_tail(pax_col_t color, float x, float y, float max_w, const char* text);

/* ------------------------------------------------------------------------------------------------
 * Screen frame
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    const char* key;   /* key cap text, e.g. "Esc" */
    const char* label; /* action, e.g. "Back" */
} gui_hint_t;

typedef struct {
    const char*       section;      /* shown right-aligned in the title bar */
    const char*       subtitle;     /* second header line; NULL = machine description */
    pax_col_t         subtitle_col; /* 0 = default (dim) */
    bool              subtitle_path; /* subtitle is a path: shorten it at the start */
    const char*       help;         /* footer help line (replaced by an active toast) */
    bool              help_path;    /* help is a path: shorten it at the start */
    const gui_hint_t* hints;        /* key hints, terminated by an entry with key == NULL */
} gui_frame_t;

/** Clear the screen and draw header and footer. Content goes into the list area afterwards. */
void gui_draw_frame(const gui_frame_t* frame);

/* ------------------------------------------------------------------------------------------------
 * Scrolling list
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    int count; /* number of rows */
    int sel;   /* selected row */
    int top;   /* first visible row */
    int y;     /* top of the list area */
    int rows;  /* visible rows */
} gui_list_t;

/** Row callback: draw row `index` with its text baseline box at (x, y), w wide (selection already drawn). */
typedef void (*gui_row_fn_t)(void* ctx, int index, int x, int y, int w, bool selected);

/** Initialise a list covering the standard list area. */
void gui_list_init(gui_list_t* list, int count, int sel);
/** Handle Up/Down/PgUp/PgDn/Home/End. Returns true when the key was consumed. */
bool gui_list_key(gui_list_t* list, const gui_input_t* in);
/** Move the selection by one page (dir = -1 / +1). */
void gui_list_page(gui_list_t* list, int dir);
/** Select a row and scroll it into view. */
void gui_list_select(gui_list_t* list, int index);
/** Draw the visible rows, the selection bar and the scroll indicator. */
void gui_list_draw(const gui_list_t* list, gui_row_fn_t row_fn, void* ctx);
/** Common row layout: label on the left, value (dim unless selected) right-aligned. */
void gui_row_label_value(int x, int y, int w, bool selected, const char* label, const char* value,
                         pax_col_t value_col);
/** Draw a centred one-line message in the list area (e.g. "No files"). */
void gui_list_message(int y, pax_col_t color, const char* text);

/* ------------------------------------------------------------------------------------------------
 * Dialogs (modal, drawn over the current screen)
 * --------------------------------------------------------------------------------------------- */

/** Yes/No question. Returns true for yes. */
bool gui_confirm(const char* title, const char* message, const char* yes, const char* no, bool default_yes);
/** Information or error message; waits for Enter/Esc. */
void gui_message(const char* title, const char* message, bool error);
/** "Please wait" box, presented immediately (does not wait for input). */
void gui_working(const char* message);
/** Small menu. Items with bit i set in disabled_mask cannot be selected. Returns the index or -1. */
int gui_popup(const char* title, const char* const* items, int count, int sel, uint32_t disabled_mask);
/** Single-line text entry. accept(c) filters typed characters (NULL = any printable ASCII).
 *  buf holds the initial text and receives the result. Returns false when cancelled. */
bool gui_text_input(const char* title, const char* prompt, char* buf, size_t len, bool (*accept)(char c));

/** Full-screen scrollable text. Lines starting with "# " are headings. mono = fixed-width font. */
void gui_text_view(const char* section, const char* text, bool mono);
