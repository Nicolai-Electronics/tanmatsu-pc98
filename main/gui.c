/*
 * gui.c - the emulator menu: main menu, floppy, hard disk and CD-ROM selection, save states, disk image
 * creation, help, about, CPU engine switch (application restart) and exit to the launcher.
 *
 * The emulator is paused while the menu is open, so disks, states and settings can be changed directly.
 * The widget toolkit is in gui_ui.c, the file browser in gui_browser.c, the settings in gui_settings.c.
 */
#include "gui.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "bsp/device.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_system.h"
#include "gui_browser.h"
#include "gui_settings.h"
#include "gui_ui.h"
#include "np2emu.h"
#include "np2kbd.h"

static const char* TAG = "gui";

#define AUTOSAVE_SLOT NP2_STATE_SLOTS /* one past the user slots */

#define COL_WHITE 0xFFFFFFFF
#define COL_VALUE 0xFFB4C6E4 /* file names and other values in the main menu */

/* Floppy image types of the core (diskimage/fddfile.c): D88, FDI, DCP/DCU, NFD, VFDD, and raw images
 * (fdd_xdf.c / fdd_bkdsk.c recognise them by their size, these are the usual extensions). */
static const char* const k_fdd_exts[] = {
    "d88", "88d", "d98", "98d", "fdi", "dcp", "dcu", "nfd", "fdd", "xdf", "hdm", "dup", "2hd", "tfd",
    "hd4", "hd5", "hd9", "h01", "hdb", "ddb", "dd6", "dd9", "dip", "fim", "flp", "img", "ima", NULL,
};
/* Hard disk image types the core accepts for SASI/IDE units (fdd/sxsihdd.c, SUPPORT_VPCVHD) */
static const char* const k_hdd_exts[] = {"hdi", "thd", "nhd", "slh", "vhd", NULL};
/* CD-ROM image types of the IDE CD-ROM drive (fdd/sxsicd.c); a .cue sheet needs its .bin next to it */
static const char* const k_cd_exts[] = {"iso", "cue", "ccd", "cdm", "mds", "nrg", "img", NULL};

static bool        s_hdd_changed; /* hard disk selection changed since the last reset */
static bool        s_reset_done;  /* the machine was reset during this menu session */
static emu_stats_t s_stats;       /* emulator statistics when the menu was opened */

/* ------------------------------------------------------------------------------------------------
 * Helpers
 * --------------------------------------------------------------------------------------------- */

static const char* base_name(const char* path) {
    const char* slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static bool reset_needed(void) {
    return s_hdd_changed || cfg_reset_pending();
}

/* The 386 engine (IA-32 core, PC-9821 models) is running: IDE disks and a CD-ROM drive. */
static bool engine_386(void) {
    return emu_engine_id() == 386;
}

/* File of a save state slot of an engine (same naming as emu.c: each engine has its own states) */
static void engine_state_file(bool ia32, int slot, char* out, size_t len) {
    if (ia32) {
        snprintf(out, len, NP2_STATE_DIR "/state%d-9821.np2", slot);
    } else {
        snprintf(out, len, NP2_STATE_DIR "/state%d.np2", slot);
    }
}

static void state_file(int slot, char* out, size_t len) {
    engine_state_file(engine_386(), slot, out, len);
}

/* Make sure a data folder exists (the SD card may have been prepared without it). */
static bool ensure_dir(const char* dir) {
    struct stat st;
    if (stat(dir, &st) == 0) return S_ISDIR(st.st_mode);
    mkdir(NP2_DATA_DIR, 0777);
    return mkdir(dir, 0777) == 0;
}

/* True if dir holds no files or folders, or cannot be read. */
static bool dir_is_empty(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) return true;
    bool           empty = true;
    struct dirent* e;
    while (empty && (e = readdir(d)) != NULL) {
        empty = strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0;
    }
    closedir(d);
    return empty;
}

/* Folder in which the file browser starts: the folder of `current` (if set and still present), else
 * default_dir. *select receives the file name to preselect (or NULL). */
static void browse_start(const char* current, const char* default_dir, char* dir, size_t len, const char** select) {
    *select = NULL;
    if (current && current[0]) {
        snprintf(dir, len, "%s", current);
        char* slash = strrchr(dir, '/');
        if (slash && slash != dir) {
            *slash = '\0';
            struct stat st;
            if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) {
                *select = base_name(current);
                return;
            }
        }
    }
    ensure_dir(default_dir);
    snprintf(dir, len, "%s", default_dir);
}

/* Reset the emulated machine and close the menu. */
static void do_reset(void) {
    emu_reset();
    s_hdd_changed = false;
    s_reset_done  = true;
    video_toast("Machine reset", 1500);
    gui_request_close();
}

static void offer_reset(const char* title) {
    if (gui_confirm(title, "The new hard disk configuration is used after the emulated PC-98 is reset. Reset now?",
                    "Reset now", "Later", true)) {
        do_reset();
    }
}

/* ------------------------------------------------------------------------------------------------
 * Floppy drives
 * --------------------------------------------------------------------------------------------- */

/* Returns true when an image was inserted. */
static bool fdd_choose(int drive) {
    char        section[32], start[GUI_PATH_MAX], path[GUI_PATH_MAX];
    const char* select  = NULL;
    const char* current = emu_fdd_path(drive)[0] ? emu_fdd_path(drive) : emu_fdd_path(drive ^ 1);
    snprintf(section, sizeof(section), "Floppy drive %d", drive + 1);
    browse_start(current, NP2_FDD_DIR, start, sizeof(start), &select);
    /* No disk inserted and no images of the user's own yet: start with the disks that came with the app. */
    if (!current[0] && dir_is_empty(NP2_FDD_DIR) && !dir_is_empty(NP2_APP_DIR)) {
        snprintf(start, sizeof(start), "%s", NP2_APP_DIR);
    }
    if (!gui_browse_file(section, start, select, k_fdd_exts, path, sizeof(path))) return false;
    if (strcmp(path, emu_fdd_path(drive ^ 1)) == 0) {
        char msg[64];
        snprintf(msg, sizeof(msg), "This disk image is already in drive %d.", (drive ^ 1) + 1);
        gui_message(section, msg, true);
        return false;
    }
    if (emu_fdd_insert(drive, path, false) != ESP_OK) {
        gui_message(section, "The disk image cannot be opened.", true);
        return false;
    }
    gui_mark_cfg_dirty();
    gui_toast("Drive %d: %s", drive + 1, base_name(path));
    return true;
}

static void fdd_swap(void) {
    char a[GUI_PATH_MAX], b[GUI_PATH_MAX];
    snprintf(a, sizeof(a), "%s", emu_fdd_path(0));
    snprintf(b, sizeof(b), "%s", emu_fdd_path(1));
    emu_fdd_eject(0);
    emu_fdd_eject(1);
    if (b[0]) emu_fdd_insert(0, b, false);
    if (a[0]) emu_fdd_insert(1, a, false);
    gui_mark_cfg_dirty();
    gui_toast("Floppy drives swapped");
}

/* Enter on a floppy drive: browse directly when empty, otherwise offer insert/eject/swap. */
static void fdd_menu(int drive, gui_list_t* list) {
    bool first_run = gui_first_run();
    if (!emu_fdd_path(drive)[0]) {
        /* after choosing the first disk, the natural next step is to start the machine */
        if (fdd_choose(drive) && first_run) gui_list_select(list, 0);
        return;
    }
    char title[32];
    snprintf(title, sizeof(title), "Floppy drive %d", drive + 1);
    static const char* const items[] = {"Insert another disk image" GUI_SYM_ELLIPSIS, "Eject", "Swap drives 1 and 2"};
    switch (gui_popup(title, items, 3, 0, 0)) {
        case 0: fdd_choose(drive); break;
        case 1:
            emu_fdd_eject(drive);
            gui_mark_cfg_dirty();
            gui_toast("Drive %d ejected", drive + 1);
            break;
        case 2: fdd_swap(); break;
        default: break;
    }
}

/* ------------------------------------------------------------------------------------------------
 * Hard disks
 * --------------------------------------------------------------------------------------------- */

static bool hdd_attach(int unit, const char* path) {
    char title[32];
    snprintf(title, sizeof(title), "Hard disk %d", unit + 1);
    if (path[0] && strcmp(path, emu_hdd_path(unit ^ 1)) == 0) {
        char msg[80];
        snprintf(msg, sizeof(msg), "This image is already used as hard disk %d.", (unit ^ 1) + 1);
        gui_message(title, msg, true);
        return false;
    }
    if (emu_hdd_set(unit, path) != ESP_OK) {
        gui_message(title, "The hard disk image cannot be used.", true);
        return false;
    }
    s_hdd_changed = true;
    gui_mark_cfg_dirty();
    offer_reset(title);
    return true;
}

static void hdd_choose(int unit) {
    char        section[32], start[GUI_PATH_MAX], path[GUI_PATH_MAX];
    const char* select = NULL;
    snprintf(section, sizeof(section), "Hard disk %d", unit + 1);
    browse_start(emu_hdd_path(unit), NP2_HDD_DIR, start, sizeof(start), &select);
    if (!gui_browse_file(section, start, select, k_hdd_exts, path, sizeof(path))) return;
    if (strcmp(path, emu_hdd_path(unit)) == 0) return; /* unchanged */
    hdd_attach(unit, path);
}

static void hdd_menu(int unit) {
    if (!emu_hdd_path(unit)[0]) {
        hdd_choose(unit);
        return;
    }
    char title[32];
    snprintf(title, sizeof(title), "Hard disk %d", unit + 1);
    static const char* const items[] = {"Select another image" GUI_SYM_ELLIPSIS, "Remove"};
    switch (gui_popup(title, items, 2, 0, 0)) {
        case 0: hdd_choose(unit); break;
        case 1: hdd_attach(unit, ""); break;
        default: break;
    }
}

/* ------------------------------------------------------------------------------------------------
 * CD-ROM drive (386 engine)
 * --------------------------------------------------------------------------------------------- */

static void cd_choose(void) {
    char        start[GUI_PATH_MAX], path[GUI_PATH_MAX];
    const char* select = NULL;
    browse_start(emu_cd_path(), NP2_CD_DIR, start, sizeof(start), &select);
    if (!gui_browse_file("CD-ROM drive", start, select, k_cd_exts, path, sizeof(path))) return;
    if (emu_cd_insert(path) != ESP_OK) {
        gui_message("CD-ROM drive", emu_cd_path()[0] ? "The CD-ROM image cannot be opened; the previous disc stays in "
                                                    "the drive. (A .cue sheet needs its .bin file in the same folder.)"
                                                  : "The CD-ROM image cannot be opened. (A .cue sheet needs its .bin "
                                                    "file in the same folder.)",
                    true);
        return;
    }
    gui_mark_cfg_dirty();
    gui_toast("CD-ROM: %s", base_name(path));
}

static void cd_menu(void) {
    if (!emu_cd_path()[0]) {
        cd_choose();
        return;
    }
    static const char* const items[] = {"Insert another image" GUI_SYM_ELLIPSIS, "Eject"};
    switch (gui_popup("CD-ROM drive", items, 2, 0, 0)) {
        case 0: cd_choose(); break;
        case 1:
            emu_cd_eject();
            gui_mark_cfg_dirty();
            gui_toast("CD-ROM ejected");
            break;
        default: break;
    }
}

/* ------------------------------------------------------------------------------------------------
 * Save states
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    bool save;
    int  rows; /* user slots, plus the auto-save slot when loading and it exists */
    bool exists[NP2_STATE_SLOTS + 1];
    char desc[NP2_STATE_SLOTS + 1][48];
} states_t;

static void states_refresh(states_t* st) {
    for (int slot = 0; slot <= NP2_STATE_SLOTS; slot++) {
        st->exists[slot] = emu_state_exists(slot, st->desc[slot], sizeof(st->desc[slot]));
    }
    st->rows = NP2_STATE_SLOTS + (!st->save && st->exists[AUTOSAVE_SLOT] ? 1 : 0);
}

static void draw_state_row(void* ctx, int row, int x, int y, int w, bool selected) {
    const states_t* st = ctx;
    char            label[32];
    if (row == AUTOSAVE_SLOT) {
        snprintf(label, sizeof(label), "Auto-save");
    } else if (row == 0) {
        snprintf(label, sizeof(label), "Slot 1 (quick save)");
    } else {
        snprintf(label, sizeof(label), "Slot %d", row + 1);
    }
    if (st->exists[row]) {
        gui_row_label_value(x, y, w, selected, label, st->desc[row], selected ? COL_WHITE : COL_VALUE);
    } else {
        gui_row_label_value(x, y, w, selected, label, "empty", GUI_COL_DIM);
    }
}

static void slot_name(int slot, char* out, size_t len) {
    if (slot == AUTOSAVE_SLOT) {
        snprintf(out, len, "the auto-save");
    } else {
        snprintf(out, len, "slot %d", slot + 1);
    }
}

/* Returns true when the screen should close (state saved or loaded). */
static bool state_activate(const states_t* st, int slot) {
    char name[24], msg[160];
    slot_name(slot, name, sizeof(name));
    if (st->save) {
        if (st->exists[slot]) {
            snprintf(msg, sizeof(msg), "Slot %d already contains a state (%s). Overwrite it?", slot + 1, st->desc[slot]);
            if (!gui_confirm("Save state", msg, "Overwrite", "Cancel", false)) return false;
        }
        gui_working("Saving the machine state" GUI_SYM_ELLIPSIS);
        if (emu_state_save(slot) != ESP_OK) {
            gui_message("Save state", "Saving the state failed. Is the SD card full or write protected?", true);
            return false;
        }
        gui_toast("State saved to %s", name);
        return true;
    }
    if (!st->exists[slot]) {
        gui_toast_error("No state in %s", name);
        return false;
    }
    snprintf(msg, sizeof(msg), "Load the state from %s (%s)? The current machine state is lost.", name, st->desc[slot]);
    if (!gui_confirm("Load state", msg, "Load", "Cancel", true)) return false;
    gui_working("Loading the machine state" GUI_SYM_ELLIPSIS);
    esp_err_t res = emu_state_load(slot);
    if (res == ESP_ERR_INVALID_VERSION) {
        gui_message("Load state", "This state was saved by an incompatible version or machine configuration.", true);
        return false;
    } else if (res != ESP_OK) {
        gui_message("Load state",
                    "Loading the state failed. Reset the machine if the emulated PC-98 does not work correctly.",
                    true);
        return false;
    }
    snprintf(msg, sizeof(msg), "State loaded from %s", name);
    video_toast(msg, 1500);
    gui_request_close();
    return true;
}

static void state_screen(bool save) {
    static states_t st; /* static: keeps the main task stack small */
    st.save = save;
    states_refresh(&st);
    static const gui_hint_t hints[] = {
        {GUI_SYM_UPDOWN, "Select"}, {"Enter", "OK"}, {"Esc", "Back"}, {NULL, NULL},
    };
    const char* section = save ? "Save state" : "Load state";
    const char* help    = save ? "Save the current machine state into the selected slot"
                               : "Restore the machine state from the selected slot";

    gui_list_t list;
    gui_list_init(&list, st.rows, 0);
    bool dirty = true;
    while (!gui_close_requested()) {
        if (dirty) {
            gui_draw_frame(&(gui_frame_t){.section = section, .help = help, .hints = hints});
            gui_list_draw(&list, draw_state_row, &st);
            gui_present();
            dirty = false;
        }
        gui_input_t in = gui_input();
        if (gui_list_key(&list, &in)) {
            dirty = true;
            continue;
        }
        switch (in.key) {
            case GUI_KEY_ENTER:
                if (state_activate(&st, list.sel)) return;
                states_refresh(&st);
                dirty = true;
                break;
            case GUI_KEY_BACK:
            case GUI_KEY_BACKSPACE: return;
            case GUI_KEY_REDRAW: dirty = true; break;
            default: break;
        }
    }
}

/* ------------------------------------------------------------------------------------------------
 * Disk image creation
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    const char*   label;
    const char*   detail;
    emu_newdisk_t type;
    unsigned      size_mb;
    const char*   ext;
} newdisk_t;

/* 286 engine: SASI hard disks (the BIOS of the PC-9801 models) */
static const newdisk_t k_newdisks_286[] = {
    {"2HD floppy disk", "1.25 MB, D88", EMU_NEWDISK_FDD_2HD, 0, "d88"},
    {"2DD floppy disk", "640 KB, D88", EMU_NEWDISK_FDD_2DD, 0, "d88"},
    {"Hard disk 20 MB", "SASI, HDI", EMU_NEWDISK_HDD_HDI, 20, "hdi"},
    {"Hard disk 40 MB", "SASI, HDI", EMU_NEWDISK_HDD_HDI, 40, "hdi"},
    {"Hard disk 80 MB", "NHD", EMU_NEWDISK_HDD_NHD, 80, "nhd"},
    {"Hard disk 128 MB", "NHD", EMU_NEWDISK_HDD_NHD, 128, "nhd"},
    {"Hard disk 256 MB", "NHD", EMU_NEWDISK_HDD_NHD, 256, "nhd"},
};
/* 386 engine: IDE hard disks with 512-byte sectors; a VHD is sparse, so it is created at once and only
 * takes the space that is used */
static const newdisk_t k_newdisks_386[] = {
    {"2HD floppy disk", "1.25 MB, D88", EMU_NEWDISK_FDD_2HD, 0, "d88"},
    {"2DD floppy disk", "640 KB, D88", EMU_NEWDISK_FDD_2DD, 0, "d88"},
    {"Hard disk 128 MB", "IDE, NHD", EMU_NEWDISK_HDD_NHD, 128, "nhd"},
    {"Hard disk 256 MB", "IDE, VHD (grows when used)", EMU_NEWDISK_HDD_VHD, 256, "vhd"},
    {"Hard disk 512 MB", "IDE, VHD (grows when used)", EMU_NEWDISK_HDD_VHD, 512, "vhd"},
    {"Hard disk 1 GB", "IDE, VHD (grows when used)", EMU_NEWDISK_HDD_VHD, 1024, "vhd"},
    {"Hard disk 2 GB", "IDE, VHD (grows when used)", EMU_NEWDISK_HDD_VHD, 2000, "vhd"},
};

static const newdisk_t* newdisk_list(int* count) {
    if (engine_386()) {
        *count = (int)(sizeof(k_newdisks_386) / sizeof(k_newdisks_386[0]));
        return k_newdisks_386;
    }
    *count = (int)(sizeof(k_newdisks_286) / sizeof(k_newdisks_286[0]));
    return k_newdisks_286;
}

static bool newdisk_is_hdd(const newdisk_t* nd) {
    return nd->type == EMU_NEWDISK_HDD_HDI || nd->type == EMU_NEWDISK_HDD_NHD || nd->type == EMU_NEWDISK_HDD_VHD;
}

/* Characters that FAT accepts in file names (input is printable ASCII already). */
static bool filename_char(char c) {
    return strchr("\\/:*?\"<>|", c) == NULL;
}

/* First name "<prefix>NNN.<ext>" that does not exist yet in dir. */
static void default_name(const char* dir, const char* prefix, const char* ext, char* out, size_t len) {
    for (unsigned i = 1; i < 1000; i++) {
        char        path[GUI_PATH_MAX];
        struct stat st;
        snprintf(out, len, "%s%03u.%s", prefix, i, ext);
        if (snprintf(path, sizeof(path), "%s/%s", dir, out) >= (int)sizeof(path) || stat(path, &st) != 0) return;
    }
}

/* Trim the name and make sure it ends in ".ext". Returns false when it is empty, hidden (starts with a
 * dot, the browser does not show those) or too long. */
static bool finish_name(char* name, size_t len, const char* ext) {
    size_t start = 0, end = strlen(name);
    while (name[start] == ' ') start++;
    while (end > start && name[end - 1] == ' ') end--;
    memmove(name, name + start, end - start);
    name[end - start] = '\0';
    if (!name[0] || name[0] == '.') return false;
    const char* dot = strrchr(name, '.');
    if (!dot || strcasecmp(dot + 1, ext) != 0) {
        size_t n = strlen(name);
        if (n + 1 + strlen(ext) + 1 > len) return false;
        name[n] = '.';
        memcpy(name + n + 1, ext, strlen(ext) + 1);
    }
    return true;
}

/* Use a freshly created image: insert the floppy / attach the hard disk if the user wants to. */
static void newdisk_use(const newdisk_t* nd, const char* path) {
    if (!newdisk_is_hdd(nd)) {
        static const char* const items[] = {"Insert into floppy drive 1", "Insert into floppy drive 2", "Do not insert"};
        int drive = gui_popup("Disk image created", items, 3, 0, 0);
        if (drive == 0 || drive == 1) {
            if (emu_fdd_insert(drive, path, false) == ESP_OK) {
                gui_mark_cfg_dirty();
                gui_toast("Drive %d: %s (format it with the DOS FORMAT command)", drive + 1, base_name(path));
                return;
            }
            gui_toast_error("Inserting the disk image failed");
            return;
        }
    } else {
        static const char* const items[] = {"Use as hard disk 1", "Use as hard disk 2", "Do not use it now"};
        int unit = gui_popup("Disk image created", items, 3, 0, 0);
        if (unit == 0 || unit == 1) {
            hdd_attach(unit, path);
            return;
        }
    }
    gui_toast("Created %s", base_name(path));
}

/* Ask for a file name, create the image and offer to use it. Returns true when an image was created. */
static bool newdisk_create(const newdisk_t* nd) {
    bool        hdd = newdisk_is_hdd(nd);
    const char* dir = hdd ? NP2_HDD_DIR : NP2_FDD_DIR;
    if (!ensure_dir(dir)) {
        gui_message("Create disk image", "The folder " NP2_DATA_DIR " cannot be created on the SD card.", true);
        return false;
    }
    char name[72], prompt[96], path[GUI_PATH_MAX];
    default_name(dir, hdd ? "hdd" : "disk", nd->ext, name, sizeof(name));
    snprintf(prompt, sizeof(prompt), "File name of the new %s (saved in %s):", nd->label, dir);
    for (;;) {
        /* leave room for an extension that finish_name() may append */
        if (!gui_text_input("Create disk image", prompt, name, sizeof(name) - 5, filename_char)) return false;
        struct stat st;
        if (!finish_name(name, sizeof(name), nd->ext)) {
            gui_message("Create disk image", "Please enter a file name.", true);
        } else if (snprintf(path, sizeof(path), "%s/%s", dir, name) >= (int)sizeof(path)) {
            gui_message("Create disk image", "The file name is too long.", true);
        } else if (stat(path, &st) == 0) {
            gui_message("Create disk image", "A file with this name already exists. Please choose another name.",
                        true);
        } else {
            break;
        }
    }

    char msg[128];
    bool slow = nd->type != EMU_NEWDISK_HDD_VHD && nd->size_mb >= 80; /* written in full */
    snprintf(msg, sizeof(msg), "Creating %s%s", name, slow ? ". Large hard disk images can take a minute." : GUI_SYM_ELLIPSIS);
    gui_working(msg);
    esp_err_t res = emu_create_disk(path, nd->type, nd->size_mb);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "creating %s failed: %s", path, esp_err_to_name(res));
        gui_message("Create disk image", "Creating the disk image failed. Is the SD card full or write protected?",
                    true);
        return false;
    }
    newdisk_use(nd, path);
    return true;
}

static void draw_newdisk_row(void* ctx, int row, int x, int y, int w, bool selected) {
    const newdisk_t* list = ctx;
    gui_row_label_value(x, y, w, selected, list[row].label, list[row].detail, 0);
}

static void newdisk_screen(void) {
    static const gui_hint_t hints[] = {
        {GUI_SYM_UPDOWN, "Select"}, {"Enter", "Create"}, {"Esc", "Back"}, {NULL, NULL},
    };
    int              count;
    const newdisk_t* disks = newdisk_list(&count);
    gui_list_t       list;
    gui_list_init(&list, count, 0);
    bool dirty = true;
    while (!gui_close_requested()) {
        if (dirty) {
            const char* help = newdisk_is_hdd(&disks[list.sel])
                                   ? "Blank hard disk in " NP2_HDD_DIR ": set it up with FDISK and FORMAT from DOS"
                                   : "Blank, unformatted floppy disk in " NP2_FDD_DIR ": format it with DOS FORMAT";
            gui_draw_frame(&(gui_frame_t){.section = "Create disk image", .help = help, .hints = hints});
            gui_list_draw(&list, draw_newdisk_row, (void*)disks);
            gui_present();
            dirty = false;
        }
        gui_input_t in = gui_input();
        if (gui_list_key(&list, &in)) {
            dirty = true;
            continue;
        }
        switch (in.key) {
            case GUI_KEY_ENTER:
                if (newdisk_create(&disks[list.sel])) return;
                dirty = true;
                break;
            case GUI_KEY_BACK:
            case GUI_KEY_BACKSPACE: return;
            case GUI_KEY_REDRAW: dirty = true; break;
            default: break;
        }
    }
}

/* ------------------------------------------------------------------------------------------------
 * Help and about
 * --------------------------------------------------------------------------------------------- */

static void help_screen(void) {
    static const char general[] =
        "# Emulator menu\n"
        "Meta (tap)      Open or close this menu\n"
        "Esc             Back, or close the menu\n"
        "Up / Down       Select an item\n"
        "Left / Right    Change a setting, page in lists\n"
        "Fn + Up / Down  Page up / page down\n"
        "Enter           Open or confirm\n"
        "Volume keys     Change the volume\n"
        "Letters         Jump to a file (file browser)\n"
        "Tab             Show all files (file browser)\n"
        "Backspace       Parent folder (file browser)\n"
        "\n"
        "# Files on the SD card\n"
        NP2_APP_DIR "\n"
        "                      Installed with the app: FONT.BMP, PC98TEST disk\n"
        NP2_DATA_DIR "              np2.cfg, BIOS/FONT ROMs (used before the app's own)\n"
        NP2_FDD_DIR "          Floppy disk images\n"
        NP2_HDD_DIR "          Hard disk images\n"
        NP2_CD_DIR "           CD-ROM images (386 engine)\n"
        NP2_STATE_DIR "       Save states\n"
        NP2_SHOT_DIR "  Screenshots\n"
        "\n"
        "# Keyboard mapping\n";
    const char* keys = kbd_help_text();
    size_t      len  = strlen(general) + strlen(keys) + 1;
    char*       text = malloc(len);
    if (!text) {
        gui_message("Help", "Not enough memory to show the help text.", true);
        return;
    }
    snprintf(text, len, "%s%s", general, keys);
    gui_text_view("Help", text, true);
    free(text);
}

static void about_screen(void) {
    const esp_app_desc_t* app = esp_app_get_description();
    char                  machine[128], last_run[128];
    emu_describe(machine, sizeof(machine));
    if (s_stats.frames > 0) {
        snprintf(last_run, sizeof(last_run),
                 "Before this menu: %d.%d frames/s emulated, %d%% speed, CPU core load %d%%, %lu audio underruns",
                 (int)(s_stats.fps_emulated * 10) / 10, (int)(s_stats.fps_emulated * 10) % 10,
                 (int)(s_stats.speed_percent + 0.5f), (int)(s_stats.core_load * 100 + 0.5f),
                 (unsigned long)s_stats.audio_underruns);
    } else {
        snprintf(last_run, sizeof(last_run), "The emulated machine has not been started yet.");
    }
    const size_t len  = 3072;
    char*        text = malloc(len);
    if (!text) {
        gui_message("About", "Not enough memory to show this page.", true);
        return;
    }
    snprintf(text, len,
             "# Tanmatsu PC-98\n"
             "Version %s, built %s with ESP-IDF %s\n"
             "A PC-9801/PC-9821 series emulator for the Tanmatsu, based on Neko Project 21/W (BSD 3-Clause "
             "License).\n"
             "\n"
             "# Emulated machine\n"
             "%s\n"
             "%s\n"
             "\n"
             "# Components and licenses\n"
             "Neko Project II / Neko Project 21/W emulator core " GUI_SYM_DASH
             " BSD 3-Clause License (NP2 developer team, Neko Project 21/W authors)\n"
             "IA-32 CPU core (i386c) " GUI_SYM_DASH " BSD License (NONAKA Kimihiro, SimK and others)\n"
             "Berkeley SoftFloat 3 (FPU) " GUI_SYM_DASH " BSD 3-Clause License (The Regents of the University of "
             "California, John R. Hauser)\n"
             "ymfm FM sound synthesis (mamebsd) " GUI_SYM_DASH " BSD 3-Clause License (Aaron Giles)\n"
             "zlib " GUI_SYM_DASH " zlib License (Jean-loup Gailly, Mark Adler)\n"
             "Saira fonts (menu) " GUI_SYM_DASH " SIL Open Font License 1.1 (The Saira Project Authors)\n"
             "LIO circle drawing (gcircle.c, parts) " GUI_SYM_DASH " MIT License (msonrm)\n"
             "Cirrus VGA declarations (QEMU, one header) " GUI_SYM_DASH " MIT License (Fabrice Bellard and others)\n"
             "ESP-IDF " GUI_SYM_DASH " Apache License 2.0 (Espressif Systems)\n"
             "badge-bsp and Tanmatsu drivers " GUI_SYM_DASH " MIT License (Nicolai Electronics, Orange-Murker)\n"
             "BMI270 sensor API " GUI_SYM_DASH " BSD 3-Clause License (Bosch Sensortec)\n"
             "FreeRTOS kernel " GUI_SYM_DASH " MIT License (Amazon.com); picolibc " GUI_SYM_DASH " BSD licenses\n"
             "pax-gfx graphics library " GUI_SYM_DASH " MIT License (Julian Scheffers)\n"
             "This application " GUI_SYM_DASH " see README.md and LICENSE\n"
             "\n"
             "The full license texts are distributed with the source code.\n",
             app->version, app->date, app->idf_ver, machine, last_run);
    gui_text_view("About", text, false);
    free(text);
}

/* ------------------------------------------------------------------------------------------------
 * Exit to the launcher
 * --------------------------------------------------------------------------------------------- */

/* Write back what the core still buffers for the disk images before the restart: cached floppy tracks
 * are written when a disk is ejected, hard disk image files are flushed by emu_flush_disks(). Called
 * after cfg_save(), so the drives are restored at the next start. */
static void flush_disks(void) {
    for (int drive = 0; drive < NP2_FDD_DRIVES; drive++) emu_fdd_eject(drive);
    emu_flush_disks();
}

/* The CPU engine is chosen when the application starts: save the settings and restart it. */
static void offer_restart(void) {
    char msg[200];
    snprintf(msg, sizeof(msg),
             "The application restarts to switch to the %s CPU engine. The emulated PC-98 is switched off; unsaved "
             "work inside it is lost.",
             cfg_get("cpu") == 386 ? "386 (PC-9821)" : "286 (PC-9801)");
    if (!gui_confirm("Switch CPU engine", msg, "Restart now", "Later", false)) return;
    gui_working("Restarting" GUI_SYM_ELLIPSIS);
    if (cfg_save() != ESP_OK) {
        gui_message("Switch CPU engine", "Saving the settings failed. Is the SD card write protected?", true);
        return;
    }
    flush_disks();
    esp_restart(); /* the launcher's boot selection is kept, so the emulator starts again */
}

static void exit_to_launcher(void) {
    /* a state cannot be resumed by the other engine: no auto-save when the next start switches engines */
    bool        switching = cfg_restart_pending();
    bool        autosave  = cfg_get("autosave") != 0 && !switching;
    const char* msg       = autosave ? "The machine state is saved now and restored at the next start."
                            : switching
                                ? "The emulated PC-98 is switched off; unsaved work inside it is lost. The next start "
                                  "uses the newly selected CPU engine."
                                : "The emulated PC-98 is switched off; unsaved work inside it is lost. (Enable "
                                  "auto-save in Settings to keep the machine state.)";
    if (!gui_confirm("Exit to launcher", msg, "Exit", "Cancel", autosave)) {
        return;
    }
    if (autosave) {
        gui_working("Saving the machine state" GUI_SYM_ELLIPSIS);
        if (emu_state_save(AUTOSAVE_SLOT) != ESP_OK &&
            !gui_confirm("Auto-save failed", "The machine state could not be saved. Exit anyway?", "Exit", "Cancel",
                         false)) {
            return;
        }
    }
    gui_working("Returning to the launcher" GUI_SYM_ELLIPSIS);
    if (cfg_save() != ESP_OK) ESP_LOGE(TAG, "saving the configuration failed");
    flush_disks();
    bsp_device_restart_to_launcher();
}

/* ------------------------------------------------------------------------------------------------
 * Main menu
 * --------------------------------------------------------------------------------------------- */

enum {
    MI_RESUME,
    MI_FDD1,
    MI_FDD2,
    MI_HDD1,
    MI_HDD2,
    MI_CD,
    MI_SAVE,
    MI_LOAD,
    MI_SETTINGS,
    MI_RESET,
    MI_NEWDISK,
    MI_HELP,
    MI_ABOUT,
    MI_EXIT,
    MI_COUNT,
};

/* Rows of the main menu: all items, without the CD-ROM drive on the 286 engine */
static int s_rows[MI_COUNT];
static int s_row_count;

static void main_rows_init(void) {
    s_row_count = 0;
    for (int item = 0; item < MI_COUNT; item++) {
        if (item == MI_CD && !engine_386()) continue;
        s_rows[s_row_count++] = item;
    }
}

static int main_row_of(int item) {
    for (int row = 0; row < s_row_count; row++) {
        if (s_rows[row] == item) return row;
    }
    return 0;
}

static void draw_main_row(void* ctx, int row, int x, int y, int w, bool selected) {
    char        label[32];
    const char* value     = NULL;
    pax_col_t   value_col = selected ? COL_WHITE : COL_VALUE;
    int         item      = s_rows[row];
    switch (item) {
        case MI_RESUME: snprintf(label, sizeof(label), "Resume"); break;
        case MI_FDD1:
        case MI_FDD2: {
            int drive = item - MI_FDD1;
            snprintf(label, sizeof(label), "Floppy drive %d", drive + 1);
            value = emu_fdd_path(drive)[0] ? base_name(emu_fdd_path(drive)) : NULL;
            if (!value) {
                value     = "empty";
                value_col = GUI_COL_DIM;
            }
            break;
        }
        case MI_HDD1:
        case MI_HDD2: {
            int unit = item - MI_HDD1;
            snprintf(label, sizeof(label), "Hard disk %d", unit + 1);
            value = emu_hdd_path(unit)[0] ? base_name(emu_hdd_path(unit)) : NULL;
            if (!value) {
                value     = "none";
                value_col = GUI_COL_DIM;
            }
            break;
        }
        case MI_CD:
            snprintf(label, sizeof(label), "CD-ROM drive");
            value = emu_cd_path()[0] ? base_name(emu_cd_path()) : NULL;
            if (!value) {
                value     = "empty";
                value_col = GUI_COL_DIM;
            }
            break;
        case MI_SAVE: snprintf(label, sizeof(label), "Save state"); break;
        case MI_LOAD: snprintf(label, sizeof(label), "Load state"); break;
        case MI_SETTINGS: snprintf(label, sizeof(label), "Settings"); break;
        case MI_RESET:
            snprintf(label, sizeof(label), "Reset machine");
            if (cfg_restart_pending()) {
                value     = "restart pending";
                value_col = GUI_COL_WARN;
            } else if (reset_needed()) {
                value     = "changes pending";
                value_col = GUI_COL_WARN;
            }
            break;
        case MI_NEWDISK: snprintf(label, sizeof(label), "Create disk image"); break;
        case MI_HELP: snprintf(label, sizeof(label), "Help / key mapping"); break;
        case MI_ABOUT: snprintf(label, sizeof(label), "About & licenses"); break;
        default:
            snprintf(label, sizeof(label), "Exit to launcher");
            if (cfg_get("autosave") && !cfg_restart_pending()) {
                value     = "auto-save on";
                value_col = GUI_COL_DIM;
            }
            break;
    }
    gui_row_label_value(x, y, w, selected, label, value, value_col);
}

/* Footer help line of a main menu item; *is_path is set when it shows a file path. */
static const char* main_help(int item, char* buf, size_t len, bool* is_path) {
    *is_path = false;
    switch (item) {
        case MI_RESUME: return "Close the menu and continue the emulation";
        case MI_FDD1:
        case MI_FDD2:
            if (emu_fdd_path(item - MI_FDD1)[0]) {
                *is_path = true;
                return emu_fdd_path(item - MI_FDD1);
            }
            return "No disk inserted: press Enter to choose a floppy disk image";
        case MI_HDD1:
        case MI_HDD2:
            if (emu_hdd_path(item - MI_HDD1)[0]) {
                *is_path = true;
                snprintf(buf, len, "%s%s", emu_hdd_path(item - MI_HDD1), s_hdd_changed ? "  (after reset)" : "");
                return buf;
            }
            return engine_386() ? "No hard disk: press Enter to choose an IDE disk image (used after a reset)"
                                : "No hard disk: press Enter to choose an image (used after a reset)";
        case MI_CD:
            if (emu_cd_path()[0]) {
                *is_path = true;
                return emu_cd_path();
            }
            return "No CD-ROM: press Enter to choose an image (.iso, .cue, .ccd, .mds, .nrg)";
        case MI_SAVE: return "Save the machine state into one of the slots";
        case MI_LOAD: return "Restore a saved machine state";
        case MI_SETTINGS: return "Machine, sound, display, input and system settings";
        case MI_RESET:
            if (cfg_restart_pending()) return "Restart the application to switch the CPU engine";
            return reset_needed() ? "Restart the emulated PC-98 to apply the pending changes"
                                  : "Restart the emulated PC-98 (like pressing its reset button)";
        case MI_NEWDISK: return "Create a blank floppy disk or hard disk image";
        case MI_HELP: return "Key mapping and usage notes";
        case MI_ABOUT: return "Version, credits and licenses";
        default:
            return cfg_get("autosave") && !cfg_restart_pending()
                       ? "Save the machine state and return to the Tanmatsu launcher"
                       : "Leave the emulator and return to the Tanmatsu launcher";
    }
}

static void main_activate(gui_list_t* list) {
    int item = s_rows[list->sel];
    switch (item) {
        case MI_RESUME: gui_request_close(); break;
        case MI_FDD1:
        case MI_FDD2: fdd_menu(item - MI_FDD1, list); break;
        case MI_HDD1:
        case MI_HDD2: hdd_menu(item - MI_HDD1); break;
        case MI_CD: cd_menu(); break;
        case MI_SAVE: state_screen(true); break;
        case MI_LOAD: state_screen(false); break;
        case MI_SETTINGS:
            switch (gui_settings_run()) {
                case GUI_SETTINGS_RESET: do_reset(); break;
                case GUI_SETTINGS_RESTART: offer_restart(); break;
                default: break;
            }
            break;
        case MI_RESET:
            if (cfg_restart_pending()) {
                offer_restart();
            } else if (gui_confirm("Reset machine", "Restart the emulated PC-98? Unsaved work inside the emulator is lost.",
                            "Reset", "Cancel", false)) {
                do_reset();
            }
            break;
        case MI_NEWDISK: newdisk_screen(); break;
        case MI_HELP: help_screen(); break;
        case MI_ABOUT: about_screen(); break;
        case MI_EXIT: exit_to_launcher(); break;
        default: break;
    }
}

static void main_menu(void) {
    static const gui_hint_t hints[] = {
        {GUI_SYM_UPDOWN, "Select"}, {"Enter", "OK"}, {"Esc", "Resume"}, {NULL, NULL},
    };
    main_rows_init();
    gui_list_t list;
    gui_list_init(&list, s_row_count, main_row_of(gui_first_run() ? MI_FDD1 : MI_RESUME));
    bool dirty = true;
    while (!gui_close_requested()) {
        if (dirty) {
            char        buf[GUI_PATH_MAX + 32];
            bool        help_path;
            const char* help   = main_help(s_rows[list.sel], buf, sizeof(buf), &help_path);
            const char* banner = NULL;
            if (cfg_restart_pending()) {
                banner = "Restart the application to switch the CPU engine";
            } else if (gui_first_run()) {
                banner = "No disk selected: choose a floppy or hard disk image";
            } else if (reset_needed()) {
                banner = "Reset the machine to apply the pending changes";
            }
            gui_draw_frame(&(gui_frame_t){
                .section      = "Main menu",
                .subtitle     = banner,
                .subtitle_col = GUI_COL_WARN,
                .help         = help,
                .help_path    = help_path,
                .hints        = hints,
            });
            gui_list_draw(&list, draw_main_row, NULL);
            gui_present();
            dirty = false;
        }
        gui_input_t in = gui_input();
        if (gui_list_key(&list, &in)) {
            dirty = true;
            continue;
        }
        switch (in.key) {
            case GUI_KEY_ENTER:
                main_activate(&list);
                dirty = true;
                break;
            case GUI_KEY_BACK: return;
            case GUI_KEY_REDRAW: dirty = true; break;
            default: break;
        }
    }
}

/* ------------------------------------------------------------------------------------------------
 * Public interface
 * --------------------------------------------------------------------------------------------- */

void gui_menu_run(QueueHandle_t input_queue) {
    bool first_run = gui_first_run();
    s_reset_done   = false;
    emu_get_stats(&s_stats); /* while still running */
    kbd_reset();
    emu_pause();
    emu_flush_disks(); /* the user may switch the device off while the menu is open */
    gui_ui_begin(input_queue);
    gui_settings_session_begin();

    main_menu();

    /* first start: boot from the disk that has just been chosen */
    if (first_run && !gui_first_run() && !s_reset_done) emu_reset();
    gui_settings_session_end();
    if (gui_cfg_dirty() && cfg_save() != ESP_OK) video_toast("Saving the settings failed", 2500);
    kbd_reset();
    gui_ui_end();
    emu_resume();
}

bool gui_first_run(void) {
    for (int drive = 0; drive < NP2_FDD_DRIVES; drive++) {
        if (emu_fdd_path(drive)[0]) return false;
    }
    for (int unit = 0; unit < NP2_HDD_UNITS; unit++) {
        if (emu_hdd_path(unit)[0]) return false;
    }
    return true;
}

int gui_autosave_slot(void) {
    return AUTOSAVE_SLOT;
}

bool gui_autosave_resume(void) {
    /* an auto-save of the other engine is stale once this engine has started (the disks may change) */
    char other[64];
    engine_state_file(!engine_386(), AUTOSAVE_SLOT, other, sizeof(other));
    unlink(other);
    if (!cfg_get("autosave") || !emu_state_exists(AUTOSAVE_SLOT, NULL, 0)) return false;
    esp_err_t res = emu_state_load(AUTOSAVE_SLOT);
    /* the auto-save is consumed: disk images change while the machine runs, so it must not be resumed
     * again after a power cycle without a fresh save */
    char path[64];
    state_file(AUTOSAVE_SLOT, path, sizeof(path));
    unlink(path);
    if (res != ESP_OK) {
        ESP_LOGW(TAG, "restoring the auto-save failed: %s", esp_err_to_name(res));
        video_toast("The auto-saved state could not be restored", 2500);
        return false;
    }
    video_toast("Resumed from auto-save", 2000);
    return true;
}
