/*
 * np2emu.h - public interface of the Neko Project 21/W based PC-9801 emulator for Tanmatsu.
 *
 * The emulator runs in its own FreeRTOS task pinned to CPU core 1. Everything in this header is
 * meant to be called from other tasks (GUI, console, input dispatcher) on core 0.
 *
 * Thread-safety rules
 *  - emu_pause() blocks until the emulator task has stopped at a frame boundary. While paused, the
 *    caller may read/modify the configuration (cfg_*), change disks and save/load states.
 *  - emu_key() and emu_get_stats() may be called at any time.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "pax_gfx.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------------------------------
 * File system layout (SD card mounted at /sd)
 * --------------------------------------------------------------------------------------------- */
#define NP2_SD_ROOT    "/sd"
/* The app's own folder, filled and updated by the launcher from the assets in metadata/metadata.json
 * (FONT.BMP, the PC98TEST disk). Read only: a ROM, font or sample file that is not in NP2_DATA_DIR is
 * looked for here. */
#define NP2_APP_DIR    "/sd/apps/nl.nicolaielectronics.pc98"
#define NP2_DATA_DIR   "/sd/pc98"         /* user data: BIOS/FONT ROMs, config file, save states */
#define NP2_FDD_DIR    "/sd/pc98/fdd"     /* default folder for floppy images */
#define NP2_HDD_DIR    "/sd/pc98/hdd"     /* default folder for hard disk images */
#define NP2_CD_DIR     "/sd/pc98/cd"      /* default folder for CD-ROM images (386 engine) */
/* Longest line of NP2_CONFIG that is read (a MAX_PATH path plus its key); longer lines are skipped */
#define NP2_CFG_LINE_MAX (256 + 64)
#define NP2_STATE_DIR  "/sd/pc98/states"  /* save states */
#define NP2_SHOT_DIR   "/sd/pc98/screenshots"
#define NP2_CONFIG     "/sd/pc98/np2.cfg" /* key=value configuration file */

#define NP2_FDD_DRIVES 2 /* drives exposed in the UI (the core supports 4) */
#define NP2_HDD_UNITS  2 /* SASI/IDE units exposed in the UI */
#define NP2_STATE_SLOTS 4

/* ------------------------------------------------------------------------------------------------
 * Emulator lifecycle (emu.c)
 * --------------------------------------------------------------------------------------------- */

/** Initialise the core: loads NP2_CONFIG, creates the emulator task (paused). Requires video_init(). */
esp_err_t emu_init(void);

/** Start or resume emulation. */
void emu_resume(void);

/** Pause emulation; blocks until the emulator task is idle (max ~100 ms). Nested calls are counted. */
void emu_pause(void);

/** True while the emulator task is executing frames. */
bool emu_is_running(void);

/** Hard reset of the emulated machine. Applies pending configuration (model, memory, sound board, HDDs).
 *  Must be called while paused; takes effect immediately. */
void emu_reset(void);

/** Insert a floppy image into drive 0..3 (while paused). Returns ESP_OK on success. */
esp_err_t emu_fdd_insert(int drive, const char* path, bool readonly);
/** Eject the floppy from a drive (while paused). */
void emu_fdd_eject(int drive);
/** Path of the image in a floppy drive, "" when empty. */
const char* emu_fdd_path(int drive);
/** Write buffered hard disk data to the SD card (while paused; e.g. before a restart). Floppy images
 *  in D88 format keep their current track cached until the head moves or the disk is ejected. */
void emu_flush_disks(void);

/** Select a hard disk image for SASI/IDE unit 0..1 ("" = none). Takes effect after emu_reset(). */
esp_err_t emu_hdd_set(int unit, const char* path);
/** Hard disk image currently configured for a unit, "" when none. */
const char* emu_hdd_path(int unit);

/** CD-ROM image (.iso, .cue, .ccd, .mds, .nrg) in the IDE CD-ROM drive, while paused. Only the 386 engine
 *  (PC-9821 models) has a CD-ROM drive; the 286 engine returns ESP_ERR_NOT_SUPPORTED. */
esp_err_t emu_cd_insert(const char* path);
void emu_cd_eject(void);
/** Path of the CD-ROM image, "" when none (or no CD-ROM drive). */
const char* emu_cd_path(void);

/** CPU engine in use: 286 (i286c core, PC-9801 models) or 386 (IA-32 core, PC-9821 models). Selected by the
 *  "cpu" setting when the firmware starts. */
int emu_engine_id(void);

/** Types of blank disk images that emu_create_disk() can create. */
typedef enum {
    EMU_NEWDISK_FDD_2HD = 0, /* blank (unformatted) 2HD floppy, D88 format (.d88); format it with DOS FORMAT */
    EMU_NEWDISK_FDD_2DD,     /* blank 2DD floppy, D88 format (.d88) */
    EMU_NEWDISK_HDD_HDI,     /* SASI hard disk, Anex86 HDI format (.hdi); size_mb is rounded to 5/10/15/20/30/40 */
    EMU_NEWDISK_HDD_NHD,     /* hard disk, T98-Next NHD format (.nhd), 512-byte sectors, size_mb 5..2000 */
    EMU_NEWDISK_HDD_VHD,     /* hard disk, dynamic (sparse) Virtual PC VHD (.vhd), size_mb 5..4000; created instantly */
} emu_newdisk_t;
/** Create a blank disk image. Fails with ESP_ERR_INVALID_STATE when the file already exists. Does not insert it.
 *  May take a few seconds for large hard disk images. */
esp_err_t emu_create_disk(const char* path, emu_newdisk_t type, unsigned size_mb);
/** Save/load the complete machine state to NP2_STATE_DIR/state<slot>.np2 (state<slot>-9821.np2 with the IA-32
 *  engine; the engines cannot load each other's states) while paused. */
esp_err_t emu_state_save(int slot);
esp_err_t emu_state_load(int slot);
/** True when a save state exists for the slot; out_desc (optional) receives a short description. */
bool emu_state_exists(int slot, char* out_desc, size_t desc_len);

/** Send a PC-98 key code (0x00-0x7f, see kbd.h) press/release to the emulated keyboard. */
void emu_key(uint8_t pc98_code, bool pressed);
/** Release all keys that are currently held in the emulated keyboard. */
void emu_release_all_keys(void);
/** True while the emulated keyboard has KANA locked (the key's LED would be on). */
bool emu_kana_locked(void);

typedef struct {
    float    fps_emulated;  /* emulated frames per second (target ~56.4) */
    float    fps_drawn;     /* frames rendered/presented per second */
    float    speed_percent; /* emulation speed relative to real hardware */
    float    cpu_mhz;       /* emulated CPU clock */
    uint32_t frames;        /* total emulated frames */
    uint32_t audio_underruns;
    int      audio_peak; /* highest output sample magnitude (0..32767) since the previous call */
    uint8_t  fdd_access;    /* bit n set: floppy drive n accessed recently */
    uint8_t  hdd_access;    /* bit n set: hard disk n accessed recently */
    float    core_load;     /* 0..1, fraction of real time the emulator task was busy */
    float    draw_load;     /* 0..1, part of core_load spent rendering the screen */
    float    sound_load;    /* 0..1, sound generation on the emulator core */
    float    audio_load;    /* 0..1, sound generation by the audio task (other core) */
    float    game_fps;      /* display page switches per second: the frame rate of a page-flipping game */
    float    mips;          /* million guest instructions per second the interpreter executed (0 unless built
                               with NP2_PROF_INSTS) */
    float    skip_mips;     /* million guest instructions per second fast-forwarded by the idle-loop skip */
} emu_stats_t;

void emu_get_stats(emu_stats_t* out);

/** Developer hook for the debug console and the profiler (callable from any task or interrupt, lock free). */
typedef enum {
    EMU_DBG_GUEST_PC = 0, /* linear address of the instruction the guest CPU is executing */
    EMU_DBG_GUEST_CS,     /* its code segment; bit 16: protected mode, bit 17: virtual 8086 mode */
    EMU_DBG_PEEK,         /* byte of guest physical memory at arg (0xff where no plain RAM is mapped) */
    EMU_DBG_IDLESKIP,     /* arg 0/1: switch the idle-loop skip of the 386 engine off/on; any other arg: only
                             read. Returns the state (0 on the 286 engine, which has none) */
} emu_dbg_t;
uint32_t emu_dbg(emu_dbg_t what, uint32_t arg);

/** Copy of the emulated text VRAM as printable ASCII (80x25, lines separated by '\n'), for debugging. */
size_t emu_dump_text(char* out, size_t len);

/** Machine description string, e.g. "PC-9801VX 80286 9.8 MHz, 640KB+1MB, PC-9801-26K". */
void emu_describe(char* out, size_t len);

/* ------------------------------------------------------------------------------------------------
 * Configuration (cfg.c) - a table of settings shared by the config file loader and the GUI
 * --------------------------------------------------------------------------------------------- */

typedef enum {
    CFG_TYPE_ENUM = 0, /* value is one of values[]; labels[] are shown in the GUI */
    CFG_TYPE_INT,      /* min..max, step */
    CFG_TYPE_BOOL,     /* 0/1 */
} cfg_type_t;

typedef enum {
    CFG_APPLY_LIVE  = 0, /* takes effect immediately (when the menu closes) */
    CFG_APPLY_RESET = 1, /* takes effect at the next emulator reset */
    CFG_APPLY_RESTART = 2, /* takes effect when the firmware restarts (the "cpu" engine selection) */
} cfg_apply_t;

typedef struct {
    const char*        key;     /* key in NP2_CONFIG */
    const char*        label;   /* GUI label */
    const char*        page;    /* GUI page: "Machine", "Sound", "Display", "Input", "System" */
    cfg_type_t         type;
    int                min, max, step;  /* CFG_TYPE_INT */
    const char* const* labels;          /* CFG_TYPE_ENUM: option labels */
    const int*         values;          /* CFG_TYPE_ENUM: option values */
    int                count;           /* CFG_TYPE_ENUM: number of options */
    int                def;             /* default value */
    cfg_apply_t        apply;
    const char*        help;            /* one line of help text for the GUI */
} cfg_item_t;

/** All settings, in display order. */
const cfg_item_t* cfg_items(size_t* out_count);
/** Table entry of a setting, NULL when the key is unknown. */
const cfg_item_t* cfg_find(const char* key);
/** Current value of a setting (by key). */
int  cfg_get(const char* key);
/** Change a setting (by key). Values are clamped/validated. Call while the emulator is paused. */
void cfg_set(const char* key, int value);
/** Label of the current value of a setting, for the GUI. */
const char* cfg_value_label(const cfg_item_t* item, int value, char* buf, size_t len);

/** Load NP2_CONFIG (missing keys keep defaults). Also restores disk paths. */
void cfg_load(void);
/** Write NP2_CONFIG. */
esp_err_t cfg_save(void);
/** Reset all settings to defaults. */
void cfg_defaults(void);
/** Copy the cfg values into the core configuration (np2cfg); called by emu.c before a reset. */
void cfg_apply_to_core(void);
/** True when a setting with CFG_APPLY_RESET changed since the last cfg_apply_to_core(). */
bool cfg_reset_pending(void);
/** True when a setting with CFG_APPLY_RESTART changed since the firmware started (save the settings and
 *  restart to apply it). */
bool cfg_restart_pending(void);

/* Frequently used frontend settings (also available via cfg_get) */
typedef enum { VIDEO_SCALE_1X = 0, VIDEO_SCALE_FIT = 1, VIDEO_SCALE_FULL = 2 } video_scale_t;

/* ------------------------------------------------------------------------------------------------
 * Video (video.c)
 * --------------------------------------------------------------------------------------------- */

/** Initialise PPA, framebuffers and the presenter task. Call after bsp_device_initialize(). */
esp_err_t video_init(void);

/** Begin drawing the GUI: returns a pax buffer for the logical 800x480 landscape screen.
 *  The buffer initially contains the last emulator frame (if keep_background) or black.
 *  While the GUI owns the screen, emulator frames are not presented. */
pax_buf_t* video_gui_begin(bool keep_background);
/** Present the GUI buffer on the display. Can be called repeatedly between begin and end. */
void video_gui_present(void);
/** Hand the screen back to the emulator. */
void video_gui_end(void);

/** Request a full redraw of the emulator screen and borders (e.g. after settings changed). */
void video_invalidate(void);

/** Save the current screen as a 24-bit BMP file. */
esp_err_t video_screenshot(const char* path);

/** Dump the visible 800x480 screen as RGB565 rows via a callback (used by the debug console). */
void video_read_screen(void (*row_cb)(int y, const uint16_t* row, int width, void* ctx), void* ctx);

/** Show a short message in the status area for duration_ms. */
void video_toast(const char* message, uint32_t duration_ms);

/* ------------------------------------------------------------------------------------------------
 * Audio (audio.c)
 * --------------------------------------------------------------------------------------------- */

/** Host output volume 0..100 (applied to the codec). */
void audio_set_volume(int percent);
int  audio_get_volume(void);

/** Debug: record the next ms milliseconds of the audio output (16-bit stereo, after the host volume)
 *  into a WAV file. Blocks until done; frames receives the number of frames written. */
esp_err_t audio_capture(uint32_t ms, const char* path, uint32_t* frames);

/** Debug: 0 renders all sound on the emulator core, 1 (default) renders the YM2608 FM/SSG/rhythm on
 *  the audio task from queued register writes. Takes effect at the next reset of the machine. */
void emu_set_sound_defer(int on);

#ifdef __cplusplus
}
#endif
