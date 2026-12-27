/*
 * gui_browser.c - file browser of the emulator menu.
 *
 * Lists the folders (first) and matching files of one directory, sorted case-insensitively. The entry
 * list and the names live in PSRAM and grow as needed; file sizes are read lazily (stat) only for the
 * rows that become visible, so large folders open quickly.
 */
#include "gui_browser.h"
#include <ctype.h>
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "esp_heap_caps.h"
#include "gui_ui.h"
#include "np2emu.h"

#define MAX_ENTRIES  4096
#define SIZE_UNKNOWN UINT32_MAX       /* not stat'ed yet */
#define SIZE_NONE    (UINT32_MAX - 1) /* stat failed */

typedef struct {
    uint32_t name; /* offset of the name in the name pool */
    uint32_t size; /* file size in bytes, SIZE_UNKNOWN until needed */
    bool     is_dir;
} entry_t;

typedef struct {
    char               dir[GUI_PATH_MAX]; /* current folder, no trailing slash */
    entry_t*           entries;
    int                count, cap;
    char*              pool;
    size_t             pool_len, pool_cap;
    bool               show_all;  /* show all files, not only the wanted extensions */
    bool               error;     /* the folder could not be opened */
    bool               truncated; /* more entries than MAX_ENTRIES (or out of memory) */
    const char* const* exts;
    gui_list_t         list;
} browser_t;

static browser_t s_br; /* the browser is not re-entrant */

bool gui_has_extension(const char* name, const char* const* exts) {
    const char* dot = strrchr(name, '.');
    if (!dot || dot == name || !exts) return false;
    for (; *exts; exts++) {
        if (strcasecmp(dot + 1, *exts) == 0) return true;
    }
    return false;
}

static bool at_root(void) {
    return strcmp(s_br.dir, NP2_SD_ROOT) == 0;
}

static const char* entry_name(int index) {
    return s_br.pool + s_br.entries[index].name;
}

static bool is_parent(int index) {
    return index == 0 && !at_root();
}

static bool join_path(char* out, size_t out_len, const char* dir, const char* name) {
    int n = snprintf(out, out_len, "%s/%s", dir, name);
    return n > 0 && (size_t)n < out_len;
}

static void free_entries(void) {
    free(s_br.entries);
    free(s_br.pool);
    s_br.entries  = NULL;
    s_br.pool     = NULL;
    s_br.count    = 0;
    s_br.cap      = 0;
    s_br.pool_len  = 0;
    s_br.pool_cap  = 0;
    s_br.error     = false;
    s_br.truncated = false;
}

static bool add_entry(const char* name, bool is_dir) {
    size_t len = strlen(name) + 1;
    if (s_br.count == s_br.cap) {
        int      cap = s_br.cap ? s_br.cap * 2 : 128;
        entry_t* e   = heap_caps_realloc(s_br.entries, cap * sizeof(entry_t), MALLOC_CAP_SPIRAM);
        if (!e) return false;
        s_br.entries = e;
        s_br.cap     = cap;
    }
    if (s_br.pool_len + len > s_br.pool_cap) {
        size_t cap = s_br.pool_cap ? s_br.pool_cap * 2 : 8192;
        while (cap < s_br.pool_len + len) cap *= 2;
        char* p = heap_caps_realloc(s_br.pool, cap, MALLOC_CAP_SPIRAM);
        if (!p) return false;
        s_br.pool     = p;
        s_br.pool_cap = cap;
    }
    memcpy(s_br.pool + s_br.pool_len, name, len);
    s_br.entries[s_br.count++] = (entry_t){.name = (uint32_t)s_br.pool_len, .size = SIZE_UNKNOWN, .is_dir = is_dir};
    s_br.pool_len += len;
    return true;
}

/* Folders first, then files; case-insensitive (ties broken case-sensitively for a stable order). */
static int entry_cmp(const void* a, const void* b) {
    const entry_t* x = a;
    const entry_t* y = b;
    if (x->is_dir != y->is_dir) return x->is_dir ? -1 : 1;
    int c = strcasecmp(s_br.pool + x->name, s_br.pool + y->name);
    return c ? c : strcmp(s_br.pool + x->name, s_br.pool + y->name);
}

static bool entry_is_dir(const struct dirent* de) {
    if (de->d_type == DT_DIR) return true;
    if (de->d_type == DT_REG) return false;
    char        path[GUI_PATH_MAX];
    struct stat st;
    return join_path(path, sizeof(path), s_br.dir, de->d_name) && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Read the current folder and select `select` (a name) or the first entry. */
static void read_dir(const char* select) {
    s_br.count     = 0;
    s_br.pool_len  = 0;
    s_br.error     = false;
    s_br.truncated = false;
    if (!at_root()) add_entry("..", true);
    int  first = s_br.count;
    DIR* d     = opendir(s_br.dir);
    if (d) {
        struct dirent* de;
        while ((de = readdir(d)) != NULL) {
            const char* name = de->d_name;
            if (name[0] == '.') continue; /* ".", "..", hidden files, macOS "._" resource files */
            bool is_dir = entry_is_dir(de);
            if (is_dir && strcasecmp(name, "System Volume Information") == 0) continue;
            if (!is_dir && !s_br.show_all && !gui_has_extension(name, s_br.exts)) continue;
            if (s_br.count >= MAX_ENTRIES || !add_entry(name, is_dir)) {
                s_br.truncated = true;
                break;
            }
        }
        closedir(d);
    } else {
        s_br.error = true;
    }
    if (s_br.count > first) qsort(s_br.entries + first, s_br.count - first, sizeof(entry_t), entry_cmp);

    int sel = s_br.count > first ? first : 0;
    if (select) {
        for (int i = first; i < s_br.count; i++) {
            if (strcmp(entry_name(i), select) == 0) {
                sel = i;
                break;
            }
        }
    }
    gui_list_init(&s_br.list, s_br.count, sel);
}

/* ------------------------------------------------------------------------------------------------
 * Drawing
 * --------------------------------------------------------------------------------------------- */

static void format_size(uint32_t size, char* out, size_t len) {
    if (size == SIZE_NONE || size == SIZE_UNKNOWN) {
        snprintf(out, len, "?");
    } else if (size < 1024) {
        snprintf(out, len, "%u B", (unsigned)size);
    } else if (size < 1024u * 1024u) {
        snprintf(out, len, "%u KB", (unsigned)((size + 512) / 1024));
    } else if (size < 1024u * 1024u * 1024u) {
        unsigned tenths = (unsigned)(((uint64_t)size * 10 + 512 * 1024) / (1024 * 1024));
        snprintf(out, len, "%u.%u MB", tenths / 10, tenths % 10);
    } else {
        unsigned tenths = (unsigned)(((uint64_t)size * 10) / (1024ull * 1024 * 1024));
        snprintf(out, len, "%u.%u GB", tenths / 10, tenths % 10);
    }
}

static uint32_t entry_size(int index) {
    entry_t* e = &s_br.entries[index];
    if (e->size == SIZE_UNKNOWN) {
        char        path[GUI_PATH_MAX];
        struct stat st;
        bool        ok = join_path(path, sizeof(path), s_br.dir, entry_name(index)) && stat(path, &st) == 0;
        e->size        = ok ? (uint32_t)st.st_size : SIZE_NONE;
    }
    return e->size;
}

static void draw_folder_icon(pax_buf_t* pb, int x, int y, pax_col_t col) {
    pax_draw_round_rect(pb, col, x, y, 8, 5, 1);
    pax_draw_round_rect(pb, col, x, y + 2, 18, 12, 2);
}

/* A small 3.5" floppy: body, metal shutter and label. */
static void draw_file_icon(pax_buf_t* pb, int x, int y, bool wanted) {
    pax_draw_round_rect(pb, wanted ? 0xFF5B86C0 : 0xFF5A6070, x + 2, y, 14, 14, 2);
    pax_simple_rect(pb, 0xFFB8C0CC, x + 5, y, 8, 5);
    pax_simple_rect(pb, GUI_COL_BG, x + 5, y + 8, 8, 6);
}

static void draw_row(void* ctx, int index, int x, int y, int w, bool selected) {
    pax_buf_t*  pb   = gui_pb();
    pax_col_t   col  = selected ? 0xFFFFFFFF : GUI_COL_TEXT;
    const char* name = entry_name(index);
    int         tx   = x + 28;
    if (is_parent(index)) {
        draw_folder_icon(pb, x, y + 1, GUI_COL_DIM);
        gui_text(col, tx, y, "..");
        gui_text_fit_right(GUI_COL_DIM, x + w, y, w / 2, "Parent folder");
    } else if (s_br.entries[index].is_dir) {
        draw_folder_icon(pb, x, y + 1, GUI_COL_FOLDER);
        float slash_w = gui_text_width("/");
        float name_w  = gui_text_fit(col, tx, y, w - 28 - slash_w, name);
        gui_text(col, tx + name_w, y, "/");
    } else {
        char size[16];
        format_size(entry_size(index), size, sizeof(size));
        float size_w = gui_text_width(size);
        draw_file_icon(pb, x, y + 1, gui_has_extension(name, s_br.exts));
        gui_text(selected ? GUI_COL_TEXT : GUI_COL_DIM, x + w - size_w, y, size);
        gui_text_fit(col, tx, y, w - 28 - size_w - 20, name);
    }
}

static void draw(const char* section, const char* message) {
    const gui_hint_t hints[] = {
        {GUI_SYM_UPDOWN, "Select"},
        {GUI_SYM_LEFTRIGHT, "Page"},
        {"Enter", "Open"},
        {"Bksp", "Up"},
        {"Tab", s_br.show_all ? "Disk images" : "All files"},
        {"Esc", "Cancel"},
        {NULL, NULL},
    };
    const char* help = NULL;
    char        info[GUI_PATH_MAX + 32];
    if (!message && s_br.count > 0) {
        int sel = s_br.list.sel;
        if (is_parent(sel)) {
            help = "Go to the parent folder";
        } else {
            snprintf(info, sizeof(info), "%d/%d  %s%s", sel + (at_root() ? 1 : 0), s_br.count - (at_root() ? 0 : 1),
                     entry_name(sel), s_br.entries[sel].is_dir ? "/" : "");
            help = info;
        }
    }
    if (s_br.truncated) help = "Too many entries: only the first part of this folder is shown";
    gui_draw_frame(&(gui_frame_t){
        .section       = section,
        .subtitle      = s_br.dir,
        .subtitle_col  = GUI_COL_TEXT,
        .subtitle_path = true,
        .help          = help,
        .hints         = hints,
    });
    if (message) {
        gui_list_message(GUI_LIST_Y + GUI_LIST_H / 2 - 20, GUI_COL_DIM, message);
    } else {
        gui_list_draw(&s_br.list, draw_row, NULL);
        int real  = s_br.count - (at_root() ? 0 : 1);
        int msg_y = GUI_LIST_Y + s_br.count * GUI_ROW_H + 40;
        if (s_br.error) {
            gui_list_message(msg_y, GUI_COL_ERROR, "This folder cannot be opened");
        } else if (real == 0) {
            gui_list_message(msg_y, GUI_COL_DIM,
                             s_br.show_all ? "This folder is empty" : "No disk images here (Tab shows all files)");
        }
    }
    gui_present();
}

/* Show a "reading" frame (large folders take a moment), then read the folder. */
static void load(const char* section, const char* select) {
    draw(section, "Reading folder" GUI_SYM_ELLIPSIS);
    read_dir(select);
}

/* ------------------------------------------------------------------------------------------------
 * Navigation
 * --------------------------------------------------------------------------------------------- */

static void go_parent(const char* section) {
    if (at_root()) return;
    char  child[GUI_PATH_MAX];
    char* slash = strrchr(s_br.dir, '/');
    if (!slash) return;
    snprintf(child, sizeof(child), "%s", slash + 1);
    *slash = '\0';
    if (strlen(s_br.dir) < strlen(NP2_SD_ROOT)) snprintf(s_br.dir, sizeof(s_br.dir), "%s", NP2_SD_ROOT);
    load(section, child);
}

/* Jump to the next entry whose name starts with c (case-insensitive). */
static void jump_to(char c) {
    c = (char)tolower((unsigned char)c);
    for (int i = 1; i <= s_br.count; i++) {
        int idx = (s_br.list.sel + i) % s_br.count;
        if (is_parent(idx)) continue;
        if (tolower((unsigned char)entry_name(idx)[0]) == c) {
            gui_list_select(&s_br.list, idx);
            return;
        }
    }
}

/* True when path is NP2_SD_ROOT or below it. */
static bool below_root(const char* path) {
    size_t n = strlen(NP2_SD_ROOT);
    return strncmp(path, NP2_SD_ROOT, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

bool gui_browse_file(const char* section, const char* start_dir, const char* select_name,
                     const char* const* exts, char* out, size_t out_len) {
    s_br.exts     = exts;
    s_br.show_all = false;
    snprintf(s_br.dir, sizeof(s_br.dir), "%s", start_dir && below_root(start_dir) ? start_dir : NP2_SD_ROOT);
    size_t len = strlen(s_br.dir);
    while (len > strlen(NP2_SD_ROOT) && s_br.dir[len - 1] == '/') s_br.dir[--len] = '\0';
    if (select_name && !gui_has_extension(select_name, exts)) s_br.show_all = true;

    load(section, select_name);
    if (s_br.error && !at_root()) {
        snprintf(s_br.dir, sizeof(s_br.dir), "%s", NP2_SD_ROOT);
        load(section, NULL);
    }

    bool chosen = false;
    bool dirty  = true;
    while (!gui_close_requested()) {
        if (dirty) {
            draw(section, NULL);
            dirty = false;
        }
        gui_input_t in = gui_input();
        if (gui_list_key(&s_br.list, &in)) {
            dirty = true;
            continue;
        }
        bool done = false;
        switch (in.key) {
            case GUI_KEY_LEFT:
                gui_list_page(&s_br.list, -1);
                dirty = true;
                break;
            case GUI_KEY_RIGHT:
                gui_list_page(&s_br.list, 1);
                dirty = true;
                break;
            case GUI_KEY_ENTER: {
                if (s_br.count == 0) break;
                int sel = s_br.list.sel;
                if (is_parent(sel)) {
                    go_parent(section);
                } else {
                    char path[GUI_PATH_MAX];
                    if (!join_path(path, sizeof(path), s_br.dir, entry_name(sel)) || strlen(path) >= out_len) {
                        gui_toast_error("Path too long");
                    } else if (s_br.entries[sel].is_dir) {
                        memcpy(s_br.dir, path, sizeof(s_br.dir));
                        load(section, NULL);
                    } else {
                        memcpy(out, path, strlen(path) + 1);
                        chosen = true;
                        done   = true;
                    }
                }
                dirty = true;
                break;
            }
            case GUI_KEY_BACKSPACE:
                go_parent(section);
                dirty = true;
                break;
            case GUI_KEY_TAB: {
                char keep[GUI_PATH_MAX] = "";
                if (s_br.count > 0 && !is_parent(s_br.list.sel)) {
                    snprintf(keep, sizeof(keep), "%s", entry_name(s_br.list.sel));
                }
                s_br.show_all = !s_br.show_all;
                load(section, keep[0] ? keep : NULL);
                dirty = true;
                break;
            }
            case GUI_KEY_CHAR:
                if (in.ch != ' ' && s_br.count > 0) {
                    jump_to(in.ch);
                    dirty = true;
                }
                break;
            case GUI_KEY_BACK: done = true; break;
            case GUI_KEY_REDRAW: dirty = true; break;
            default: break;
        }
        if (done) break;
    }
    free_entries();
    return chosen;
}
