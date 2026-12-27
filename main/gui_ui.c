/*
 * gui_ui.c - widget toolkit of the emulator menu: input with auto-repeat, screen frame, text fitting,
 * scrolling lists, modal dialogs and a text viewer.
 */
#include "gui_ui.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bsp/input.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "np2emu.h"
#include "pax_text.h"

#define REPEAT_DELAY_US 400000 /* hold time before a key starts repeating */
#define REPEAT_RATE_US  60000  /* interval between repeats */
#define TOAST_US        2500000

#define ELLIPSIS     GUI_SYM_ELLIPSIS
#define ELLIPSIS_LEN 3

#define COL_WHITE    0xFFFFFFFF
#define COL_DISABLED 0xFF596072

#define DLG_W      560 /* default dialog width */
#define DLG_LINE_H 24
#define DLG_LINES  10 /* maximum message lines in a dialog */

#define VIEW_LINE_H 22 /* text viewer line height */
#define MONO_CHAR_W 14 /* Sky Mono at 18 px */

static QueueHandle_t s_queue;
static pax_buf_t*    s_pb;
static bool          s_close;
static bool          s_cfg_dirty;
static bool          s_shaded;   /* the dialog overlay has been drawn over the current frame */
static uint16_t*     s_backdrop; /* copy of the shaded frame, restored when dialogs follow each other */

static bsp_input_navigation_key_t s_rep_key = BSP_INPUT_NAVIGATION_KEY_NONE;
static uint32_t                   s_rep_mods;
static int64_t                    s_rep_due;

static char    s_toast[96];
static bool    s_toast_err;
static int64_t s_toast_until;

/* ------------------------------------------------------------------------------------------------
 * Session
 * --------------------------------------------------------------------------------------------- */

void gui_ui_begin(QueueHandle_t input_queue) {
    s_queue     = input_queue;
    s_pb        = video_gui_begin(false);
    s_backdrop  = heap_caps_malloc(GUI_W * GUI_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    s_close     = false;
    s_cfg_dirty = false;
    s_shaded    = false;
    s_rep_key   = BSP_INPUT_NAVIGATION_KEY_NONE;
    s_toast[0]  = '\0';
}

void gui_ui_end(void) {
    video_gui_end();
    s_pb = NULL;
    free(s_backdrop);
    s_backdrop = NULL;
}

pax_buf_t* gui_pb(void) {
    return s_pb;
}

void gui_present(void) {
    video_gui_present();
}

void gui_request_close(void) {
    s_close = true;
}

bool gui_close_requested(void) {
    return s_close;
}

void gui_mark_cfg_dirty(void) {
    s_cfg_dirty = true;
}

bool gui_cfg_dirty(void) {
    return s_cfg_dirty;
}

static void toast_v(bool error, const char* fmt, va_list ap) {
    vsnprintf(s_toast, sizeof(s_toast), fmt, ap);
    s_toast_err   = error;
    s_toast_until = esp_timer_get_time() + TOAST_US;
}

void gui_toast(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    toast_v(false, fmt, ap);
    va_end(ap);
}

void gui_toast_error(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    toast_v(true, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------------------------------------
 * Input
 * --------------------------------------------------------------------------------------------- */

static bool key_repeats(bsp_input_navigation_key_t key) {
    return key == BSP_INPUT_NAVIGATION_KEY_UP || key == BSP_INPUT_NAVIGATION_KEY_DOWN ||
           key == BSP_INPUT_NAVIGATION_KEY_LEFT || key == BSP_INPUT_NAVIGATION_KEY_RIGHT ||
           key == BSP_INPUT_NAVIGATION_KEY_BACKSPACE;
}

/* The volume buttons keep working while the menu is open. */
static void change_volume(int delta) {
    audio_set_volume(audio_get_volume() + delta);
    cfg_set("volume", audio_get_volume());
    gui_mark_cfg_dirty();
    gui_toast("Volume %d%%", audio_get_volume());
}

static gui_key_t translate_nav(bsp_input_navigation_key_t key, uint32_t mods) {
    bool fn = (mods & BSP_INPUT_MODIFIER_FUNCTION) != 0;
    switch (key) {
        case BSP_INPUT_NAVIGATION_KEY_UP: return fn ? GUI_KEY_PGUP : GUI_KEY_UP;
        case BSP_INPUT_NAVIGATION_KEY_DOWN: return fn ? GUI_KEY_PGDN : GUI_KEY_DOWN;
        case BSP_INPUT_NAVIGATION_KEY_LEFT: return fn ? GUI_KEY_HOME : GUI_KEY_LEFT;
        case BSP_INPUT_NAVIGATION_KEY_RIGHT: return fn ? GUI_KEY_END : GUI_KEY_RIGHT;
        case BSP_INPUT_NAVIGATION_KEY_PGUP: return GUI_KEY_PGUP;
        case BSP_INPUT_NAVIGATION_KEY_PGDN: return GUI_KEY_PGDN;
        case BSP_INPUT_NAVIGATION_KEY_HOME: return GUI_KEY_HOME;
        case BSP_INPUT_NAVIGATION_KEY_END: return GUI_KEY_END;
        case BSP_INPUT_NAVIGATION_KEY_RETURN: return GUI_KEY_ENTER;
        case BSP_INPUT_NAVIGATION_KEY_ESC: return GUI_KEY_BACK;
        case BSP_INPUT_NAVIGATION_KEY_SUPER:
            /* the menu key closes the whole menu from any screen */
            s_close = true;
            return GUI_KEY_BACK;
        case BSP_INPUT_NAVIGATION_KEY_BACKSPACE: return GUI_KEY_BACKSPACE;
        case BSP_INPUT_NAVIGATION_KEY_TAB: return GUI_KEY_TAB;
        case BSP_INPUT_NAVIGATION_KEY_VOLUME_UP: change_volume(5); return GUI_KEY_REDRAW;
        case BSP_INPUT_NAVIGATION_KEY_VOLUME_DOWN: change_volume(-5); return GUI_KEY_REDRAW;
        default: return GUI_KEY_NONE;
    }
}

/* Convert one BSP event; GUI_KEY_NONE for events the menu ignores (releases, scancodes, ...). */
static gui_input_t translate_event(const bsp_input_event_t* ev) {
    gui_input_t in = {0};
    if (ev->type == INPUT_EVENT_TYPE_NAVIGATION) {
        bsp_input_navigation_key_t key = ev->args_navigation.key;
        if (!ev->args_navigation.state) {
            if (key == s_rep_key) s_rep_key = BSP_INPUT_NAVIGATION_KEY_NONE;
            return in;
        }
        in.key = translate_nav(key, ev->args_navigation.modifiers);
        if (key_repeats(key)) {
            s_rep_key  = key;
            s_rep_mods = ev->args_navigation.modifiers;
            s_rep_due  = esp_timer_get_time() + REPEAT_DELAY_US;
        } else if (in.key != GUI_KEY_NONE) {
            s_rep_key = BSP_INPUT_NAVIGATION_KEY_NONE;
        }
    } else if (ev->type == INPUT_EVENT_TYPE_KEYBOARD) {
        /* Backspace, Tab and Enter arrive as navigation events as well: only take printable characters */
        char     c    = ev->args_keyboard.ascii;
        uint32_t mods = ev->args_keyboard.modifiers;
        if (c >= 0x20 && c < 0x7f &&
            !(mods & (BSP_INPUT_MODIFIER_CTRL | BSP_INPUT_MODIFIER_SUPER | BSP_INPUT_MODIFIER_FUNCTION))) {
            in.key    = GUI_KEY_CHAR;
            in.ch     = c;
            s_rep_key = BSP_INPUT_NAVIGATION_KEY_NONE;
        }
    }
    return in;
}

gui_input_t gui_input(void) {
    for (;;) {
        int64_t now = esp_timer_get_time();
        if (s_toast[0] && now >= s_toast_until) {
            s_toast[0] = '\0';
            return (gui_input_t){.key = GUI_KEY_REDRAW};
        }
        int64_t wait_us = s_toast[0] ? s_toast_until - now : INT64_MAX;
        if (s_rep_key != BSP_INPUT_NAVIGATION_KEY_NONE) {
            if (now >= s_rep_due) {
                /* a release event can get lost when the queue is full: check the live key state */
                bool down = true;
                if (bsp_input_read_navigation_key(s_rep_key, &down) == ESP_OK && !down) {
                    s_rep_key = BSP_INPUT_NAVIGATION_KEY_NONE;
                    continue;
                }
                s_rep_due = now + REPEAT_RATE_US;
                return (gui_input_t){.key = translate_nav(s_rep_key, s_rep_mods), .repeat = true};
            }
            if (s_rep_due - now < wait_us) wait_us = s_rep_due - now;
        }
        TickType_t ticks = portMAX_DELAY;
        if (wait_us != INT64_MAX) {
            ticks = pdMS_TO_TICKS((wait_us + 999) / 1000);
            if (ticks == 0) ticks = 1;
        }
        bsp_input_event_t ev;
        if (xQueueReceive(s_queue, &ev, ticks) != pdTRUE) continue;
        gui_input_t in = translate_event(&ev);
        if (in.key != GUI_KEY_NONE) return in;
    }
}

/* ------------------------------------------------------------------------------------------------
 * Text measuring and fitting
 * --------------------------------------------------------------------------------------------- */

static float width_n(const pax_font_t* font, float size, const char* s, size_t n) {
    return pax_text_size_adv(font, size, s, n, PAX_ALIGN_BEGIN, PAX_ALIGN_BEGIN, -1).x0;
}

static void draw_n(pax_col_t color, const pax_font_t* font, float size, float x, float y, const char* s, size_t n) {
    pax_draw_text_adv(s_pb, color, font, size, x, y, s, n, PAX_ALIGN_BEGIN, PAX_ALIGN_BEGIN, -1);
}

static bool utf8_cont(char c) {
    return ((unsigned char)c & 0xC0) == 0x80;
}

/* Move a byte index back / forward to the start of a UTF-8 character. */
static size_t utf8_floor(const char* s, size_t i) {
    while (i > 0 && utf8_cont(s[i])) i--;
    return i;
}

static size_t utf8_ceil(const char* s, size_t i, size_t len) {
    while (i < len && utf8_cont(s[i])) i++;
    return i;
}

/* Longest prefix of s[0..len) (on a character boundary) that is at most max_w wide. */
static size_t fit_prefix(const pax_font_t* font, float size, const char* s, size_t len, float max_w) {
    size_t lo = 0, hi = len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo + 1) / 2;
        if (width_n(font, size, s, utf8_floor(s, mid)) <= max_w) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return utf8_floor(s, lo);
}

/* Earliest start offset (on a character boundary) so that s[start..len) is at most max_w wide. */
static size_t fit_suffix(const char* s, size_t len, float max_w) {
    size_t lo = 0, hi = len;
    while (lo < hi) {
        size_t mid   = lo + (hi - lo) / 2;
        size_t start = utf8_ceil(s, mid, len);
        if (width_n(GUI_FONT, GUI_FONT_SIZE, s + start, len - start) <= max_w) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return utf8_ceil(s, lo, len);
}

/* Copy text into out (GUI_PATH_MAX + 4 bytes), shortened with an ellipsis to fit max_w. Returns the width. */
static float fit_text(const char* text, float max_w, char* out) {
    size_t full = strlen(text);
    size_t len  = full > GUI_PATH_MAX - 1 ? utf8_floor(text, GUI_PATH_MAX - 1) : full;
    float  w    = width_n(GUI_FONT, GUI_FONT_SIZE, text, len);
    if (len == full && w <= max_w) {
        memcpy(out, text, len + 1);
        return w;
    }
    float ell_w = width_n(GUI_FONT, GUI_FONT_SIZE, ELLIPSIS, ELLIPSIS_LEN);
    if (max_w < ell_w) {
        out[0] = '\0';
        return 0;
    }
    size_t n = fit_prefix(GUI_FONT, GUI_FONT_SIZE, text, len, max_w - ell_w);
    while (n > 0 && text[n - 1] == ' ') n--;
    memcpy(out, text, n);
    memcpy(out + n, ELLIPSIS, ELLIPSIS_LEN + 1);
    return width_n(GUI_FONT, GUI_FONT_SIZE, out, n + ELLIPSIS_LEN);
}

float gui_text_width(const char* text) {
    return text ? width_n(GUI_FONT, GUI_FONT_SIZE, text, strlen(text)) : 0;
}

float gui_text(pax_col_t color, float x, float y, const char* text) {
    return pax_draw_text(s_pb, color, GUI_FONT, GUI_FONT_SIZE, x, y, text).x;
}

float gui_text_fit(pax_col_t color, float x, float y, float max_w, const char* text) {
    if (!text || !text[0] || max_w <= 0) return 0;
    char  buf[GUI_PATH_MAX + 4];
    float w = fit_text(text, max_w, buf);
    gui_text(color, x, y, buf);
    return w;
}

float gui_text_fit_right(pax_col_t color, float x_right, float y, float max_w, const char* text) {
    if (!text || !text[0] || max_w <= 0) return 0;
    char  buf[GUI_PATH_MAX + 4];
    float w = fit_text(text, max_w, buf);
    gui_text(color, x_right - w, y, buf);
    return w;
}

void gui_text_fit_tail(pax_col_t color, float x, float y, float max_w, const char* text) {
    if (!text || !text[0] || max_w <= 0) return;
    size_t len = strlen(text);
    if (width_n(GUI_FONT, GUI_FONT_SIZE, text, len) <= max_w) {
        gui_text(color, x, y, text);
        return;
    }
    float ell_w = width_n(GUI_FONT, GUI_FONT_SIZE, ELLIPSIS, ELLIPSIS_LEN);
    if (max_w < ell_w) return;
    size_t start = fit_suffix(text, len, max_w - ell_w);
    gui_text(color, x, y, ELLIPSIS);
    draw_n(color, GUI_FONT, GUI_FONT_SIZE, x + ell_w, y, text + start, len - start);
}

/* ------------------------------------------------------------------------------------------------
 * Word wrapping (dialogs and the text viewer)
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    uint32_t off;     /* offset of the line in the text */
    uint16_t len;     /* length in bytes */
    uint8_t  indent;  /* hanging indent in characters (fixed-width text only) */
    uint8_t  heading; /* "# " heading line */
} wrap_line_t;

/* First line of the paragraph s[0..len) that fits max_w, broken at a space where possible.
 * Returns the line length and stores the offset of the remainder in *next. */
static size_t wrap_next(const pax_font_t* font, float size, const char* s, size_t len, float max_w, size_t* next) {
    if (width_n(font, size, s, len) <= max_w) {
        *next = len;
        return len;
    }
    size_t n = fit_prefix(font, size, s, len, max_w);
    if (n == 0) n = utf8_ceil(s, 1, len); /* always make progress */
    size_t line_len = n, rest = n;
    if (s[n] == ' ') {
        rest = n + 1;
    } else {
        size_t p = n;
        while (p > 0 && s[p - 1] != ' ') p--;
        if (p > 0) {
            line_len = p - 1;
            rest     = p;
        }
    }
    while (line_len > 0 && s[line_len - 1] == ' ') line_len--;
    while (rest < len && s[rest] == ' ') rest++;
    *next = rest;
    return line_len;
}

/* Column where the description starts in "key    description" lines (fixed-width text). */
static size_t hanging_indent(const char* s, size_t len) {
    size_t i = 0;
    while (i < len && s[i] == ' ') i++;
    size_t lead = i;
    for (; i + 2 < len; i++) {
        if (s[i] == ' ' && s[i + 1] == ' ') {
            size_t j = i;
            while (j < len && s[j] == ' ') j++;
            return j < len ? j : lead;
        }
    }
    return lead;
}

/* Wrap text into lines. lines may be NULL to only count them; at most max_lines are stored. */
static size_t wrap_text(const pax_font_t* font, float size, const char* text, float max_w, bool markup,
                        wrap_line_t* lines, size_t max_lines) {
    bool        mono  = font == GUI_FONT_MONO;
    size_t      count = 0;
    const char* p     = text;
    for (;;) {
        const char* nl      = strchr(p, '\n');
        size_t      plen    = nl ? (size_t)(nl - p) : strlen(p);
        bool        heading = markup && plen >= 2 && p[0] == '#' && p[1] == ' ';
        size_t      pos     = heading ? 2 : 0;
        size_t      indent  = 0;
        if (mono && !heading) {
            indent = hanging_indent(p, plen);
            if (indent * MONO_CHAR_W > max_w / 2) indent = 0;
        }
        do {
            float  avail = max_w - (pos > 0 && !heading ? indent * MONO_CHAR_W : 0);
            size_t next  = 0;
            size_t len   = plen > pos ? wrap_next(font, size, p + pos, plen - pos, avail, &next) : 0;
            if (lines && count < max_lines) {
                lines[count] = (wrap_line_t){
                    .off     = (uint32_t)(p + pos - text),
                    .len     = (uint16_t)len,
                    .indent  = (uint8_t)(pos > 0 && !heading ? indent : 0),
                    .heading = heading,
                };
            }
            count++;
            pos += next;
        } while (pos < plen);
        if (!nl) break;
        p = nl + 1;
    }
    return count;
}

/* ------------------------------------------------------------------------------------------------
 * Frame
 * --------------------------------------------------------------------------------------------- */

static void draw_hints(const gui_hint_t* hints, float x, float y) {
    if (!hints) return;
    for (; hints->key; hints++) {
        float key_w = gui_text_width(hints->key) + 14;
        float lab_w = gui_text_width(hints->label);
        if (x + key_w + 6 + lab_w > GUI_W - 22) break;
        pax_draw_round_rect(s_pb, GUI_COL_KEYCAP, x, y, key_w, 22, 4);
        gui_text(GUI_COL_TEXT, x + 7, y + 4, hints->key);
        gui_text(GUI_COL_DIM, x + key_w + 6, y + 4, hints->label);
        x += key_w + 6 + lab_w + 20;
    }
}

void gui_draw_frame(const gui_frame_t* frame) {
    pax_buf_t* pb = s_pb;
    s_shaded      = false;
    pax_background(pb, GUI_COL_BG);

    /* header: title, section name (baseline aligned with the title), subtitle line */
    pax_simple_rect(pb, GUI_COL_PANEL, 0, 0, GUI_W, GUI_HEADER_H);
    pax_simple_rect(pb, GUI_COL_ACCENT, 0, GUI_HEADER_H - 2, GUI_W, 2);
    float title_w = pax_draw_text(pb, GUI_COL_TEXT, GUI_FONT_TITLE, GUI_TITLE_SIZE, 22, 1, "PC-98 Emulator").x;
    if (frame->section) {
        gui_text_fit_right(GUI_COL_ACCENT, GUI_W - 22, 20, GUI_W - 44 - title_w - 32, frame->section);
    }
    if (frame->subtitle) {
        pax_col_t col = frame->subtitle_col ? frame->subtitle_col : GUI_COL_DIM;
        if (frame->subtitle_path) {
            gui_text_fit_tail(col, 22, 40, GUI_W - 44, frame->subtitle);
        } else {
            gui_text_fit(col, 22, 40, GUI_W - 44, frame->subtitle);
        }
    } else {
        char desc[128];
        emu_describe(desc, sizeof(desc));
        gui_text_fit(GUI_COL_DIM, 22, 40, GUI_W - 44, desc);
    }

    /* footer: toast or help line, key hints */
    pax_simple_rect(pb, GUI_COL_PANEL, 0, GUI_FOOTER_Y, GUI_W, GUI_H - GUI_FOOTER_Y);
    pax_simple_rect(pb, GUI_COL_LINE, 0, GUI_FOOTER_Y, GUI_W, 1);
    if (s_toast[0]) {
        gui_text_fit(s_toast_err ? GUI_COL_ERROR : GUI_COL_OK, 22, GUI_FOOTER_Y + 8, GUI_W - 44, s_toast);
    } else if (frame->help && frame->help_path) {
        gui_text_fit_tail(GUI_COL_TEXT, 22, GUI_FOOTER_Y + 8, GUI_W - 44, frame->help);
    } else if (frame->help) {
        gui_text_fit(GUI_COL_TEXT, 22, GUI_FOOTER_Y + 8, GUI_W - 44, frame->help);
    }
    draw_hints(frame->hints, 22, GUI_FOOTER_Y + 34);
}

/* ------------------------------------------------------------------------------------------------
 * List
 * --------------------------------------------------------------------------------------------- */

void gui_list_init(gui_list_t* list, int count, int sel) {
    list->count = count;
    list->top   = 0;
    list->y     = GUI_LIST_Y;
    list->rows  = GUI_LIST_H / GUI_ROW_H;
    gui_list_select(list, sel);
}

void gui_list_select(gui_list_t* list, int index) {
    if (list->count <= 0) {
        list->sel = 0;
        list->top = 0;
        return;
    }
    if (index < 0) index = 0;
    if (index >= list->count) index = list->count - 1;
    list->sel = index;
    if (list->sel < list->top) list->top = list->sel;
    if (list->sel >= list->top + list->rows) list->top = list->sel - list->rows + 1;
    int max_top = list->count > list->rows ? list->count - list->rows : 0;
    if (list->top > max_top) list->top = max_top;
    if (list->top < 0) list->top = 0;
}

void gui_list_page(gui_list_t* list, int dir) {
    int step = list->rows > 1 ? list->rows - 1 : 1;
    list->top += dir * step;
    int max_top = list->count > list->rows ? list->count - list->rows : 0;
    if (list->top > max_top) list->top = max_top;
    if (list->top < 0) list->top = 0;
    gui_list_select(list, list->sel + dir * step);
}

bool gui_list_key(gui_list_t* list, const gui_input_t* in) {
    if (list->count <= 0) return false;
    switch (in->key) {
        case GUI_KEY_UP:
            /* wrap around on a fresh key press only, so holding the key stops at the end */
            if (list->sel > 0) {
                gui_list_select(list, list->sel - 1);
            } else if (!in->repeat) {
                gui_list_select(list, list->count - 1);
            }
            return true;
        case GUI_KEY_DOWN:
            if (list->sel < list->count - 1) {
                gui_list_select(list, list->sel + 1);
            } else if (!in->repeat) {
                gui_list_select(list, 0);
            }
            return true;
        case GUI_KEY_PGUP: gui_list_page(list, -1); return true;
        case GUI_KEY_PGDN: gui_list_page(list, 1); return true;
        case GUI_KEY_HOME: gui_list_select(list, 0); return true;
        case GUI_KEY_END: gui_list_select(list, list->count - 1); return true;
        default: return false;
    }
}

static void draw_scrollbar(int y, int h, int first, int visible, int total) {
    if (total <= visible) return;
    float x       = GUI_LIST_X + GUI_LIST_W - 5;
    float thumb_h = (float)h * visible / total;
    if (thumb_h < 24) thumb_h = 24;
    float thumb_y = y + (h - thumb_h) * first / (total - visible);
    pax_draw_round_rect(s_pb, GUI_COL_PANEL, x, y, 5, h, 2);
    pax_draw_round_rect(s_pb, GUI_COL_DIM, x, thumb_y, 5, thumb_h, 2);
}

void gui_list_draw(const gui_list_t* list, gui_row_fn_t row_fn, void* ctx) {
    bool scroll = list->count > list->rows;
    int  w      = GUI_LIST_W - (scroll ? 14 : 0);
    for (int i = 0; i < list->rows && list->top + i < list->count; i++) {
        int  index = list->top + i;
        int  y     = list->y + i * GUI_ROW_H;
        bool sel   = index == list->sel;
        if (sel) {
            pax_draw_round_rect(s_pb, GUI_COL_SEL, GUI_LIST_X, y, w, GUI_ROW_H, 5);
            pax_simple_rect(s_pb, GUI_COL_ACCENT, GUI_LIST_X, y + 5, 3, GUI_ROW_H - 10);
        }
        row_fn(ctx, index, GUI_LIST_X + 14, y + 5, w - 28, sel);
    }
    draw_scrollbar(list->y, list->rows * GUI_ROW_H, list->top, list->rows, list->count);
}

void gui_row_label_value(int x, int y, int w, bool selected, const char* label, const char* value,
                         pax_col_t value_col) {
    pax_col_t label_col = selected ? COL_WHITE : GUI_COL_TEXT;
    if (!value || !value[0]) {
        gui_text_fit(label_col, x, y, w, label);
        return;
    }
    /* the label keeps at least ~half of the row when both texts are long */
    float label_max = gui_text_width(label);
    if (label_max > w * 0.55f) label_max = w * 0.55f;
    float label_w = gui_text_fit(label_col, x, y, label_max, label);
    if (!value_col) value_col = selected ? GUI_COL_TEXT : GUI_COL_DIM;
    gui_text_fit_right(value_col, x + w, y, w - label_w - 24, value);
}

void gui_list_message(int y, pax_col_t color, const char* text) {
    char  buf[GUI_PATH_MAX + 4];
    float w = fit_text(text, GUI_LIST_W - 40, buf);
    gui_text(color, (GUI_W - w) / 2, y, buf);
}

/* ------------------------------------------------------------------------------------------------
 * Dialogs
 * --------------------------------------------------------------------------------------------- */

/* Darken the screen behind a dialog. A dialog that follows another one (without a screen redraw in
 * between) gets the same darkened background instead of a second overlay on top of the first dialog. */
static void shade(void) {
    uint16_t* pixels = pax_buf_get_pixels_rw(s_pb);
    if (!s_shaded) {
        pax_draw_rect(s_pb, GUI_COL_SHADE, 0, 0, GUI_W, GUI_H);
        s_shaded = true;
        if (s_backdrop) memcpy(s_backdrop, pixels, GUI_W * GUI_H * sizeof(uint16_t));
    } else if (s_backdrop) {
        memcpy(pixels, s_backdrop, GUI_W * GUI_H * sizeof(uint16_t));
    }
}

static void dialog_panel(float x, float y, float w, float h, const char* title, pax_col_t title_col) {
    pax_draw_round_rect(s_pb, GUI_COL_PANEL, x, y, w, h, 8);
    pax_outline_round_rect(s_pb, GUI_COL_LINE, x, y, w, h, 8);
    gui_text_fit(title_col, x + 24, y + 14, w - 48, title);
    pax_simple_rect(s_pb, GUI_COL_LINE, x + 24, y + 42, w - 48, 1);
}

/* Draw wrapped message lines starting at y. */
static void draw_lines(const char* text, const wrap_line_t* lines, size_t count, float x, float y) {
    for (size_t i = 0; i < count; i++) {
        draw_n(GUI_COL_TEXT, GUI_FONT, GUI_FONT_SIZE, x, y + i * DLG_LINE_H, text + lines[i].off, lines[i].len);
    }
}

static float button_width(const char* label) {
    return gui_text_width(label) + 40;
}

static void draw_button(float x, float y, const char* label, bool selected) {
    float w = button_width(label);
    pax_draw_round_rect(s_pb, selected ? GUI_COL_SEL : GUI_COL_KEYCAP, x, y, w, 32, 6);
    if (selected) pax_outline_round_rect(s_pb, GUI_COL_ACCENT, x, y, w, 32, 6);
    gui_text(selected ? COL_WHITE : GUI_COL_TEXT, x + 20, y + 7, label);
}

/* Shared by gui_confirm (two buttons) and gui_message (no = NULL). */
static bool button_dialog(const char* title, pax_col_t title_col, const char* message, const char* yes,
                          const char* no, bool default_yes) {
    if (!message) message = "";
    wrap_line_t lines[DLG_LINES];
    size_t      count = wrap_text(GUI_FONT, GUI_FONT_SIZE, message, DLG_W - 48, false, lines, DLG_LINES);
    if (count > DLG_LINES) count = DLG_LINES;
    float h = 56 + count * DLG_LINE_H + 20 + 32 + 20;
    float x = (GUI_W - DLG_W) / 2, y = (GUI_H - h) / 2;
    bool  choice = default_yes || !no;
    bool  dirty  = true;
    shade();
    for (;;) {
        if (dirty) {
            dialog_panel(x, y, DLG_W, h, title, title_col);
            draw_lines(message, lines, count, x + 24, y + 56);
            float by = y + h - 20 - 32;
            float bx = x + DLG_W - 24;
            if (no) {
                bx -= button_width(no);
                draw_button(bx, by, no, !choice);
                bx -= 12;
            }
            bx -= button_width(yes);
            draw_button(bx, by, yes, choice);
            gui_present();
            dirty = false;
        }
        gui_input_t in = gui_input();
        switch (in.key) {
            case GUI_KEY_ENTER: return choice;
            case GUI_KEY_BACK: return no ? false : true;
            case GUI_KEY_LEFT:
            case GUI_KEY_RIGHT:
            case GUI_KEY_TAB:
                if (no) {
                    choice = !choice;
                    dirty  = true;
                }
                break;
            case GUI_KEY_CHAR:
                if (no && (in.ch == 'y' || in.ch == 'Y')) return true;
                if (no && (in.ch == 'n' || in.ch == 'N')) return false;
                break;
            default: break;
        }
    }
}

bool gui_confirm(const char* title, const char* message, const char* yes, const char* no, bool default_yes) {
    return button_dialog(title, GUI_COL_ACCENT, message, yes, no, default_yes);
}

void gui_message(const char* title, const char* message, bool error) {
    button_dialog(title, error ? GUI_COL_ERROR : GUI_COL_ACCENT, message, "OK", NULL, true);
}

void gui_working(const char* message) {
    wrap_line_t lines[DLG_LINES];
    size_t      count = wrap_text(GUI_FONT, GUI_FONT_SIZE, message, DLG_W - 48, false, lines, DLG_LINES);
    if (count > DLG_LINES) count = DLG_LINES;
    float h = 56 + count * DLG_LINE_H + 16;
    float x = (GUI_W - DLG_W) / 2, y = (GUI_H - h) / 2;
    shade();
    dialog_panel(x, y, DLG_W, h, "Please wait" ELLIPSIS, GUI_COL_ACCENT);
    draw_lines(message, lines, count, x + 24, y + 56);
    gui_present();
}

int gui_popup(const char* title, const char* const* items, int count, int sel, uint32_t disabled_mask) {
    if (count <= 0) return -1;
    const int row_h = 30;
    float     w     = gui_text_width(title) + 48;
    for (int i = 0; i < count; i++) {
        float iw = gui_text_width(items[i]) + 64;
        if (iw > w) w = iw;
    }
    if (w < 360) w = 360;
    if (w > GUI_W - 80) w = GUI_W - 80;
    float h = 56 + count * row_h + 16;
    float x = (GUI_W - w) / 2, y = (GUI_H - h) / 2;

    uint32_t enabled = ~disabled_mask;
    if (count < 32) enabled &= (1u << count) - 1;
    if (!enabled) return -1;
    if (sel < 0 || sel >= count) sel = 0;
    while (!(enabled & (1u << sel))) sel = (sel + 1) % count;

    bool dirty = true;
    shade();
    for (;;) {
        if (dirty) {
            dialog_panel(x, y, w, h, title, GUI_COL_ACCENT);
            for (int i = 0; i < count; i++) {
                float ry = y + 52 + i * row_h;
                bool  on = (enabled >> i) & 1;
                if (i == sel) {
                    pax_draw_round_rect(s_pb, GUI_COL_SEL, x + 12, ry, w - 24, row_h - 2, 5);
                    pax_simple_rect(s_pb, GUI_COL_ACCENT, x + 12, ry + 6, 3, row_h - 14);
                }
                pax_col_t col = !on ? COL_DISABLED : (i == sel ? COL_WHITE : GUI_COL_TEXT);
                gui_text_fit(col, x + 28, ry + 6, w - 56, items[i]);
            }
            gui_present();
            dirty = false;
        }
        gui_input_t in = gui_input();
        int         step = 0;
        switch (in.key) {
            case GUI_KEY_UP: step = -1; break;
            case GUI_KEY_DOWN: step = 1; break;
            case GUI_KEY_ENTER: return sel;
            case GUI_KEY_BACK: return -1;
            default: break;
        }
        if (step) {
            do {
                sel = (sel + step + count) % count;
            } while (!(enabled & (1u << sel)));
            dirty = true;
        }
    }
}

bool gui_text_input(const char* title, const char* prompt, char* buf, size_t len, bool (*accept)(char c)) {
    const float w = 600;
    wrap_line_t lines[3];
    size_t      count = wrap_text(GUI_FONT, GUI_FONT_SIZE, prompt, w - 48, false, lines, 3);
    if (count > 3) count = 3;
    float h = 56 + count * DLG_LINE_H + 12 + 36 + 16 + 22 + 16;
    float x = (GUI_W - w) / 2, y = (GUI_H - h) / 2;
    float field_y = y + 56 + count * DLG_LINE_H + 12;
    bool  dirty   = true;
    shade();
    for (;;) {
        if (dirty) {
            dialog_panel(x, y, w, h, title, GUI_COL_ACCENT);
            draw_lines(prompt, lines, count, x + 24, y + 56);
            pax_draw_round_rect(s_pb, GUI_COL_BG, x + 24, field_y, w - 48, 36, 5);
            pax_outline_round_rect(s_pb, GUI_COL_ACCENT, x + 24, field_y, w - 48, 36, 5);
            float max_w = w - 48 - 24 - 6;
            float tw    = gui_text_width(buf);
            if (tw > max_w) tw = max_w;
            gui_text_fit_tail(COL_WHITE, x + 36, field_y + 9, max_w, buf);
            pax_simple_rect(s_pb, GUI_COL_ACCENT, x + 37 + tw, field_y + 8, 2, 20); /* cursor */
            static const gui_hint_t hints[] = {{"Enter", "OK"}, {"Esc", "Cancel"}, {NULL, NULL}};
            float hx = x + 24;
            for (const gui_hint_t* hint = hints; hint->key; hint++) {
                float kw = gui_text_width(hint->key) + 14;
                pax_draw_round_rect(s_pb, GUI_COL_KEYCAP, hx, y + h - 38, kw, 22, 4);
                gui_text(GUI_COL_TEXT, hx + 7, y + h - 34, hint->key);
                hx += kw + 6 + gui_text(GUI_COL_DIM, hx + kw + 6, y + h - 34, hint->label) + 20;
            }
            gui_present();
            dirty = false;
        }
        gui_input_t in  = gui_input();
        size_t      cur = strlen(buf);
        switch (in.key) {
            case GUI_KEY_ENTER: return true;
            case GUI_KEY_BACK: return false;
            case GUI_KEY_BACKSPACE:
                if (cur > 0) {
                    buf[utf8_floor(buf, cur - 1)] = '\0';
                    dirty                         = true;
                }
                break;
            case GUI_KEY_CHAR:
                if (cur + 1 < len && (!accept || accept(in.ch))) {
                    buf[cur]     = in.ch;
                    buf[cur + 1] = '\0';
                    dirty        = true;
                }
                break;
            default: break;
        }
    }
}

/* ------------------------------------------------------------------------------------------------
 * Text viewer
 * --------------------------------------------------------------------------------------------- */

void gui_text_view(const char* section, const char* text, bool mono) {
    const pax_font_t* font  = mono ? GUI_FONT_MONO : GUI_FONT;
    float             size  = mono ? GUI_MONO_SIZE : GUI_FONT_SIZE;
    float             max_w = GUI_LIST_W - 40;
    size_t            count = wrap_text(font, size, text, max_w, true, NULL, 0);
    wrap_line_t*      lines = malloc(count * sizeof(wrap_line_t));
    if (!lines) {
        gui_message(section, "Not enough memory to show this text.", true);
        return;
    }
    wrap_text(font, size, text, max_w, true, lines, count);

    static const gui_hint_t hints[] = {
        {GUI_SYM_UPDOWN, "Scroll"}, {GUI_SYM_LEFTRIGHT, "Page"}, {"Esc", "Back"}, {NULL, NULL}};
    const int rows    = GUI_LIST_H / VIEW_LINE_H;
    const int max_top = (int)count > rows ? (int)count - rows : 0;
    int       top     = 0;
    bool      dirty   = true;
    while (!gui_close_requested()) {
        if (dirty) {
            char help[48];
            snprintf(help, sizeof(help), "Lines %d-%d of %d", top + 1,
                     top + rows < (int)count ? top + rows : (int)count, (int)count);
            gui_draw_frame(&(gui_frame_t){.section = section, .help = help, .hints = hints});
            for (int i = 0; i < rows && top + i < (int)count; i++) {
                const wrap_line_t* line = &lines[top + i];
                float              x    = GUI_LIST_X + 12 + line->indent * MONO_CHAR_W;
                float              y    = GUI_LIST_Y + 2 + i * VIEW_LINE_H;
                if (line->heading) {
                    /* headings always use the proportional font, in the accent colour */
                    draw_n(GUI_COL_ACCENT, GUI_FONT, GUI_FONT_SIZE, GUI_LIST_X + 12, y, text + line->off, line->len);
                } else {
                    draw_n(GUI_COL_TEXT, font, size, x, y, text + line->off, line->len);
                }
            }
            draw_scrollbar(GUI_LIST_Y, rows * VIEW_LINE_H, top, rows, (int)count);
            gui_present();
            dirty = false;
        }
        gui_input_t in      = gui_input();
        int         new_top = top;
        switch (in.key) {
            case GUI_KEY_UP: new_top--; break;
            case GUI_KEY_DOWN: new_top++; break;
            case GUI_KEY_LEFT:
            case GUI_KEY_PGUP: new_top -= rows - 1; break;
            case GUI_KEY_RIGHT:
            case GUI_KEY_PGDN: new_top += rows - 1; break;
            case GUI_KEY_CHAR:
                if (in.ch == ' ') new_top += rows - 1;
                break;
            case GUI_KEY_HOME: new_top = 0; break;
            case GUI_KEY_END: new_top = max_top; break;
            case GUI_KEY_BACK:
            case GUI_KEY_BACKSPACE: free(lines); return;
            case GUI_KEY_REDRAW: dirty = true; break;
            default: break;
        }
        if (new_top < 0) new_top = 0;
        if (new_top > max_top) new_top = max_top;
        if (new_top != top) {
            top   = new_top;
            dirty = true;
        }
    }
    free(lines);
}
