/*
 * gui_settings.c - settings screens of the emulator menu.
 *
 * The page list and the items of each page come from cfg_items() (grouped by item->page, in table
 * order). Values change immediately through cfg_set() while the emulator is paused; settings that only
 * take effect at the next reset are marked "(reset)" once changed, and leaving the settings offers to
 * reset the machine. The CPU engine is chosen when the application starts: a changed engine is marked
 * "(restart)" and the caller offers to restart the application.
 */
#include "gui_settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gui_ui.h"
#include "np2emu.h"

#define MAX_PAGES      8
#define MAX_PAGE_ITEMS 48

#define COL_WHITE 0xFFFFFFFF
#define COL_VALUE 0xFFB4C6E4 /* value of an unselected item */

static int*   s_snapshot; /* values when the menu opened, indexed like cfg_items() */
static size_t s_snapshot_count;

void gui_settings_session_begin(void) {
    size_t            count;
    const cfg_item_t* items = cfg_items(&count);
    free(s_snapshot);
    s_snapshot       = count ? malloc(count * sizeof(int)) : NULL;
    s_snapshot_count = s_snapshot ? count : 0;
    for (size_t i = 0; i < s_snapshot_count; i++) {
        s_snapshot[i] = cfg_get(items[i].key);
    }
}

void gui_settings_session_end(void) {
    free(s_snapshot);
    s_snapshot       = NULL;
    s_snapshot_count = 0;
}

/* True for an "apply at reset" item whose value differs from the value when the menu opened. */
static bool reset_item_changed(const cfg_item_t* items, size_t i) {
    return items[i].apply == CFG_APPLY_RESET && i < s_snapshot_count && cfg_get(items[i].key) != s_snapshot[i];
}

/* Marker after a changed item that is not live: "(restart)", "(reset)" or NULL. */
static const char* item_marker(const cfg_item_t* items, size_t i) {
    if (items[i].apply == CFG_APPLY_RESTART && cfg_restart_pending()) return "(restart)";
    return reset_item_changed(items, i) ? "(reset)" : NULL;
}

static const char* item_page(const cfg_item_t* item) {
    return item->page ? item->page : "Other";
}

/* ------------------------------------------------------------------------------------------------
 * Values
 * --------------------------------------------------------------------------------------------- */

static int enum_value(const cfg_item_t* item, int index) {
    return item->values ? item->values[index] : index;
}

static int enum_index(const cfg_item_t* item, int value) {
    for (int i = 0; i < item->count; i++) {
        if (enum_value(item, i) == value) return i;
    }
    return -1;
}

/* Next value in direction dir (-1/+1). wrap: cycle around (Enter) instead of stopping at the ends. */
static int next_value(const cfg_item_t* item, int value, int dir, bool wrap) {
    switch (item->type) {
        case CFG_TYPE_BOOL: return !value;
        case CFG_TYPE_INT: {
            int v = value + dir * (item->step > 0 ? item->step : 1);
            if (wrap && value >= item->max) v = item->min;
            if (v < item->min) v = item->min;
            if (v > item->max) v = item->max;
            return v;
        }
        case CFG_TYPE_ENUM:
        default: {
            if (item->count <= 0) return value;
            int index = enum_index(item, value);
            if (index < 0) index = 0;
            index += dir;
            if (wrap) {
                index = (index + item->count) % item->count;
            } else if (index < 0) {
                index = 0;
            } else if (index >= item->count) {
                index = item->count - 1;
            }
            return enum_value(item, index);
        }
    }
}

static void change_item(const cfg_item_t* item, int dir, bool wrap) {
    int old = cfg_get(item->key);
    int v   = next_value(item, old, dir, wrap);
    if (v == old) return;
    cfg_set(item->key, v);
    gui_mark_cfg_dirty();
}

/* ------------------------------------------------------------------------------------------------
 * Page screen
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    const cfg_item_t* items;
    int               index[MAX_PAGE_ITEMS]; /* table indices of the items on this page */
    int               count;
} page_t;

static void draw_item_row(void* ctx, int row, int x, int y, int w, bool selected) {
    const page_t*     page  = ctx;
    size_t            i     = (size_t)page->index[row];
    const cfg_item_t* item  = &page->items[i];
    int               value = cfg_get(item->key);
    char              buf[48];
    const char*       text = cfg_value_label(item, value, buf, sizeof(buf));

    float label_w = gui_text_fit(selected ? COL_WHITE : GUI_COL_TEXT, x, y, w * 0.48f, item->label);
    const char* marker = item_marker(page->items, i);
    if (marker) gui_text(GUI_COL_WARN, x + label_w + 10, y, marker);

    /* value area: [bar] value, with change arrows on the selected row */
    float arrow_w = gui_text_width(GUI_SYM_RAQUO);
    float right   = x + w - arrow_w - 8;
    float value_w = gui_text_fit_right(selected ? COL_WHITE : COL_VALUE, right, y, w * 0.36f, text);
    float left    = right - value_w;
    if (item->type == CFG_TYPE_INT && item->max > item->min) {
        const float bar_w = 120;
        float       bar_x = right - 56 - bar_w;
        if (bar_x > left - 16 - bar_w) bar_x = left - 16 - bar_w;
        float frac = (float)(value - item->min) / (float)(item->max - item->min);
        if (frac < 0) frac = 0;
        if (frac > 1) frac = 1;
        pax_draw_round_rect(gui_pb(), GUI_COL_KEYCAP, bar_x, y + 4, bar_w, 8, 4);
        if (frac > 0) {
            pax_draw_round_rect(gui_pb(), selected ? GUI_COL_ACCENT : GUI_COL_DIM, bar_x, y + 4, bar_w * frac, 8, 4);
        }
        left = bar_x;
    }
    if (selected) {
        gui_text(GUI_COL_ACCENT, x + w - arrow_w, y, GUI_SYM_RAQUO);
        gui_text(GUI_COL_ACCENT, left - 8 - gui_text_width(GUI_SYM_LAQUO), y, GUI_SYM_LAQUO);
    }
}

static void page_screen(const cfg_item_t* items, size_t count, const char* name) {
    static page_t page; /* static: keeps the main task stack small */
    page.items = items;
    page.count = 0;
    for (size_t i = 0; i < count && page.count < MAX_PAGE_ITEMS; i++) {
        if (strcmp(item_page(&items[i]), name) == 0) page.index[page.count++] = (int)i;
    }
    char section[48];
    snprintf(section, sizeof(section), "Settings " GUI_SYM_RAQUO " %s", name);
    static const gui_hint_t hints[] = {
        {GUI_SYM_UPDOWN, "Select"}, {GUI_SYM_LEFTRIGHT, "Change"}, {"Enter", "Next value"}, {"Esc", "Back"},
        {NULL, NULL},
    };

    gui_list_t list;
    gui_list_init(&list, page.count, 0);
    bool dirty = true;
    while (!gui_close_requested()) {
        if (dirty) {
            const char* help = page.count ? items[page.index[list.sel]].help : NULL;
            gui_draw_frame(&(gui_frame_t){.section = section, .help = help, .hints = hints});
            gui_list_draw(&list, draw_item_row, &page);
            if (page.count == 0) gui_list_message(GUI_LIST_Y + 40, GUI_COL_DIM, "No settings on this page");
            gui_present();
            dirty = false;
        }
        gui_input_t in = gui_input();
        if (gui_list_key(&list, &in)) {
            dirty = true;
            continue;
        }
        const cfg_item_t* item = page.count ? &items[page.index[list.sel]] : NULL;
        switch (in.key) {
            case GUI_KEY_LEFT:
            case GUI_KEY_RIGHT:
            case GUI_KEY_ENTER:
                if (item) {
                    change_item(item, in.key == GUI_KEY_LEFT ? -1 : 1, in.key == GUI_KEY_ENTER);
                    dirty = true;
                }
                break;
            case GUI_KEY_CHAR:
                if (item && in.ch == ' ') {
                    change_item(item, 1, true);
                    dirty = true;
                }
                break;
            case GUI_KEY_BACK:
            case GUI_KEY_BACKSPACE: return;
            case GUI_KEY_REDRAW: dirty = true; break;
            default: break;
        }
    }
}

/* ------------------------------------------------------------------------------------------------
 * Page list
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    const cfg_item_t* items;
    size_t            item_count;
    const char*       pages[MAX_PAGES];
    int               page_count;
} settings_t;

/* Marker of a page: "(restart)" or "(reset)" when one of its items has that marker, else NULL. */
static const char* page_marker(const settings_t* s, const char* page) {
    const char* marker = NULL;
    for (size_t i = 0; i < s->item_count; i++) {
        if (strcmp(item_page(&s->items[i]), page) != 0) continue;
        const char* m = item_marker(s->items, i);
        if (m && (!marker || s->items[i].apply == CFG_APPLY_RESTART)) marker = m;
    }
    return marker;
}

/* Help line of a page: the labels of its items. */
static void page_summary(const settings_t* s, const char* page, char* out, size_t len) {
    size_t pos = 0;
    out[0]     = '\0';
    for (size_t i = 0; i < s->item_count && pos + 1 < len; i++) {
        if (strcmp(item_page(&s->items[i]), page) != 0) continue;
        int n = snprintf(out + pos, len - pos, "%s%s", pos ? ", " : "", s->items[i].label);
        if (n < 0) break;
        pos += (size_t)n;
    }
}

static void draw_page_row(void* ctx, int row, int x, int y, int w, bool selected) {
    const settings_t* s     = ctx;
    pax_col_t         col   = selected ? COL_WHITE : GUI_COL_TEXT;
    float             chev  = gui_text_width(GUI_SYM_RAQUO);
    if (row < s->page_count) {
        float label_w = gui_text_fit(col, x, y, w - 120, s->pages[row]);
        const char* marker = page_marker(s, s->pages[row]);
        if (marker) gui_text(GUI_COL_WARN, x + label_w + 10, y, marker);
        gui_text(selected ? GUI_COL_ACCENT : GUI_COL_DIM, x + w - chev, y, GUI_SYM_RAQUO);
    } else {
        gui_text_fit(col, x, y, w, "Restore defaults" GUI_SYM_ELLIPSIS);
    }
}

static void restore_defaults(void) {
    if (!gui_confirm("Restore defaults",
                     "Set all settings back to their default values? The CPU engine and the disk selections are "
                     "kept.",
                     "Restore", "Cancel", false)) {
        return;
    }
    int cpu = cfg_get("cpu"); /* switching the engine needs a restart: never do it implicitly */
    cfg_defaults();
    cfg_set("cpu", cpu);
    audio_set_volume(cfg_get("volume")); /* make the restored volume audible right away */
    gui_mark_cfg_dirty();
    gui_toast("Default settings restored");
}

gui_settings_result_t gui_settings_run(void) {
    static settings_t s; /* static: keeps the main task stack small */
    s.items      = cfg_items(&s.item_count);
    s.page_count = 0;
    for (size_t i = 0; i < s.item_count; i++) {
        const char* page  = item_page(&s.items[i]);
        bool        known = false;
        for (int p = 0; p < s.page_count; p++) known |= strcmp(s.pages[p], page) == 0;
        if (!known && s.page_count < MAX_PAGES) s.pages[s.page_count++] = page;
    }
    static const gui_hint_t hints[] = {
        {GUI_SYM_UPDOWN, "Select"}, {"Enter", "Open"}, {"Esc", "Back"}, {NULL, NULL},
    };

    gui_list_t list;
    gui_list_init(&list, s.page_count + 1, 0);
    bool dirty = true;
    while (!gui_close_requested()) {
        if (dirty) {
            char help[160];
            if (list.sel < s.page_count) {
                page_summary(&s, s.pages[list.sel], help, sizeof(help));
            } else {
                snprintf(help, sizeof(help), "Set all settings back to their default values");
            }
            gui_draw_frame(&(gui_frame_t){.section = "Settings", .help = help, .hints = hints});
            gui_list_draw(&list, draw_page_row, &s);
            gui_present();
            dirty = false;
        }
        gui_input_t in = gui_input();
        if (gui_list_key(&list, &in)) {
            dirty = true;
            continue;
        }
        bool leave = false;
        switch (in.key) {
            case GUI_KEY_ENTER:
            case GUI_KEY_RIGHT:
                if (list.sel < s.page_count) {
                    page_screen(s.items, s.item_count, s.pages[list.sel]);
                } else if (in.key == GUI_KEY_ENTER) {
                    restore_defaults();
                }
                dirty = true;
                break;
            case GUI_KEY_BACK:
            case GUI_KEY_BACKSPACE: leave = true; break;
            case GUI_KEY_REDRAW: dirty = true; break;
            default: break;
        }
        if (leave) break;
    }

    /* settings that apply at reset changed: offer to reset now */
    /* a different CPU engine needs an application restart, which also applies everything else */
    if (cfg_restart_pending()) return GUI_SETTINGS_RESTART;
    bool any_reset_change = false;
    for (size_t i = 0; i < s.item_count; i++) any_reset_change |= reset_item_changed(s.items, i);
    if (any_reset_change && cfg_reset_pending() &&
        gui_confirm("Reset required",
                    "Some of the changed settings (marked \"reset\") take effect when the emulated PC-98 is "
                    "reset. Reset the machine now?",
                    "Reset now", "Later", false)) {
        return GUI_SETTINGS_RESET;
    }
    return GUI_SETTINGS_DONE;
}
