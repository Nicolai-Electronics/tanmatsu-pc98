/*
 * np2engine.h - the emulator engines and the dispatcher that selects one of them.
 *
 * The firmware contains two complete builds of the Neko Project 21/W core, each with its own copy of the
 * machine control (emu.c) and settings (cfg.c) code:
 *
 *   "286"  the i286c CPU core with the PC-9801 feature set (fast; V30/80286 software)
 *   "386"  the i386c (IA-32) CPU core with the PC-9821 feature set (slower; 386/486 software, Windows 3.1)
 *
 * Both are compiled from the same sources with a different configuration (compiler.h, NP2_ENGINE_386) and
 * partially linked into one relocatable object each, in which every symbol except the engine table below is
 * made local (see CMakeLists.txt). The two cores therefore never see each other's globals.
 *
 * The shared platform layer (video.c, audio.c, kbd.c, np2port.c, dosio.c) is linked once; the core calls
 * into it directly. Everything else (GUI, console, the shared platform files) reaches the engine through
 * the public np2emu.h API, which dispatch.c forwards to the engine selected by the "cpu" setting at boot.
 * Changing that setting needs a restart of the firmware.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "np2emu.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Values of the "cpu" setting (NP2_CONFIG key "cpu"). */
#define NP2_ENGINE_ID_286 286
#define NP2_ENGINE_ID_386 386

typedef struct {
    int         id;   /* NP2_ENGINE_ID_* */
    const char* name; /* short description for logs and the GUI */

    /* np2emu.h: lifecycle, disks, states, keyboard, information */
    esp_err_t (*init)(void);
    void (*resume)(void);
    void (*pause)(void);
    bool (*is_running)(void);
    void (*reset)(void);
    esp_err_t (*fdd_insert)(int drive, const char* path, bool readonly);
    void (*fdd_eject)(int drive);
    const char* (*fdd_path)(int drive);
    void (*flush_disks)(void);
    esp_err_t (*hdd_set)(int unit, const char* path);
    const char* (*hdd_path)(int unit);
    esp_err_t (*cd_insert)(const char* path);
    void (*cd_eject)(void);
    const char* (*cd_path)(void);
    esp_err_t (*create_disk)(const char* path, emu_newdisk_t type, unsigned size_mb);
    esp_err_t (*state_save)(int slot);
    esp_err_t (*state_load)(int slot);
    bool (*state_exists)(int slot, char* out_desc, size_t desc_len);
    void (*key)(uint8_t pc98_code, bool pressed);
    void (*release_all_keys)(void);
    bool (*kana_locked)(void);
    void (*get_stats)(emu_stats_t* out);
    size_t (*dump_text)(char* out, size_t len);
    void (*describe)(char* out, size_t len);
    uint32_t (*dbg)(emu_dbg_t what, uint32_t arg);

    /* np2emu.h: settings */
    const cfg_item_t* (*cfg_items)(size_t* out_count);
    const cfg_item_t* (*cfg_find)(const char* key);
    int (*cfg_get)(const char* key);
    void (*cfg_set)(const char* key, int value);
    const char* (*cfg_value_label)(const cfg_item_t* item, int value, char* buf, size_t len);
    void (*cfg_load)(void);
    esp_err_t (*cfg_save)(void);
    void (*cfg_defaults)(void);
    void (*cfg_apply_to_core)(void);
    bool (*cfg_reset_pending)(void);
    bool (*cfg_restart_pending)(void);

    /* hooks for the shared platform layer */
    const int32_t* (*pcm_lock)(void); /* audio.c: next chunk of the core's sound stream (32-bit stereo) */
    void (*pcm_unlock)(const int32_t* pcm);
} np2_engine_t;

extern const np2_engine_t np2_engine_286;
extern const np2_engine_t np2_engine_386;

/** The engine in use (selected by emu_init() from the "cpu" setting; the 286 engine before that). */
const np2_engine_t* np2_engine(void);

#ifdef __cplusplus
}
#endif
