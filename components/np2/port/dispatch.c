/*
 * dispatch.c - forwards the public emulator API (np2emu.h) to the engine selected at boot.
 *
 * See np2engine.h. The engine is chosen once, in emu_init(), from the "cpu" key of NP2_CONFIG (read here
 * directly, before any engine has loaded its settings). Until then the 286 engine answers, which only
 * matters for cfg_get() calls of the video presenter during start-up (they return defaults).
 */
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "np2emu.h"
#include "np2engine.h"

static const char* TAG = "engine";

static const np2_engine_t* s_engine = &np2_engine_286;

const np2_engine_t* np2_engine(void) {
    return s_engine;
}

static char* trim_blanks(char* s) {
    while (*s == ' ' || *s == '\t') s++;
    char* e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = '\0';
    return s;
}

/* The "cpu" value in NP2_CONFIG, or the default (286) when the file or the key is missing. Uses the
 * same rules as cfg_load() in cfg.c (the .tmp fallback, the byte order mark, overlong lines skipped,
 * strict decimal or 0x hex numbers, the last valid line wins), so the engine started here always
 * matches the "cpu" setting that engine then loads. */
static int configured_engine(void) {
    FILE* f = fopen(NP2_CONFIG, "r");
    if (f == NULL) f = fopen(NP2_CONFIG ".tmp", "r"); /* cfg_save() interrupted before its rename */
    if (f == NULL) return NP2_ENGINE_ID_286;
    char line[NP2_CFG_LINE_MAX];
    bool first = true;
    int  id    = NP2_ENGINE_ID_286;
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        if (n == sizeof(line) - 1 && line[n - 1] != '\n') {
            int c;
            while ((c = fgetc(f)) != EOF && c != '\n') {
            }
            first = false;
            continue;
        }
        char* p = line;
        if (first && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;
        first = false;
        p     = trim_blanks(p);
        if (*p == '#' || *p == ';') continue;
        char* eq = strchr(p, '=');
        if (eq == NULL) continue;
        *eq = '\0';
        if (strcmp(trim_blanks(p), "cpu") != 0) continue;
        char* v    = trim_blanks(eq + 1);
        int   base = (v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) ? 16 : 10;
        char* end;
        errno  = 0;
        long x = strtol(v, &end, base);
        if (end == v || *end != '\0' || errno == ERANGE) continue;
        if (x == NP2_ENGINE_ID_286 || x == NP2_ENGINE_ID_386) id = (int)x; /* cfg.c ignores other values too */
    }
    fclose(f);
    return id;
}

int emu_engine_id(void) {
    return s_engine->id;
}

esp_err_t emu_init(void) {
    s_engine = configured_engine() == NP2_ENGINE_ID_386 ? &np2_engine_386 : &np2_engine_286;
    ESP_LOGI(TAG, "using the %s engine", s_engine->name);
    return s_engine->init();
}

void emu_resume(void) {
    s_engine->resume();
}
void emu_pause(void) {
    s_engine->pause();
}
bool emu_is_running(void) {
    return s_engine->is_running();
}
void emu_reset(void) {
    s_engine->reset();
}
esp_err_t emu_fdd_insert(int drive, const char* path, bool readonly) {
    return s_engine->fdd_insert(drive, path, readonly);
}
void emu_fdd_eject(int drive) {
    s_engine->fdd_eject(drive);
}
const char* emu_fdd_path(int drive) {
    return s_engine->fdd_path(drive);
}
void emu_flush_disks(void) {
    s_engine->flush_disks();
}
esp_err_t emu_hdd_set(int unit, const char* path) {
    return s_engine->hdd_set(unit, path);
}
const char* emu_hdd_path(int unit) {
    return s_engine->hdd_path(unit);
}
esp_err_t emu_cd_insert(const char* path) {
    return s_engine->cd_insert(path);
}
void emu_cd_eject(void) {
    s_engine->cd_eject();
}
const char* emu_cd_path(void) {
    return s_engine->cd_path();
}
esp_err_t emu_create_disk(const char* path, emu_newdisk_t type, unsigned size_mb) {
    return s_engine->create_disk(path, type, size_mb);
}
esp_err_t emu_state_save(int slot) {
    return s_engine->state_save(slot);
}
esp_err_t emu_state_load(int slot) {
    return s_engine->state_load(slot);
}
bool emu_state_exists(int slot, char* out_desc, size_t desc_len) {
    return s_engine->state_exists(slot, out_desc, desc_len);
}
void emu_key(uint8_t pc98_code, bool pressed) {
    s_engine->key(pc98_code, pressed);
}
void emu_release_all_keys(void) {
    s_engine->release_all_keys();
}
bool emu_kana_locked(void) {
    return s_engine->kana_locked();
}
void emu_get_stats(emu_stats_t* out) {
    s_engine->get_stats(out);
}

uint32_t emu_dbg(emu_dbg_t what, uint32_t arg) {
    return s_engine->dbg(what, arg);
}
size_t emu_dump_text(char* out, size_t len) {
    return s_engine->dump_text(out, len);
}
void emu_describe(char* out, size_t len) {
    s_engine->describe(out, len);
}

const cfg_item_t* cfg_items(size_t* out_count) {
    return s_engine->cfg_items(out_count);
}
const cfg_item_t* cfg_find(const char* key) {
    return s_engine->cfg_find(key);
}
int cfg_get(const char* key) {
    return s_engine->cfg_get(key);
}
void cfg_set(const char* key, int value) {
    s_engine->cfg_set(key, value);
}
const char* cfg_value_label(const cfg_item_t* item, int value, char* buf, size_t len) {
    return s_engine->cfg_value_label(item, value, buf, len);
}
void cfg_load(void) {
    s_engine->cfg_load();
}
esp_err_t cfg_save(void) {
    return s_engine->cfg_save();
}
void cfg_defaults(void) {
    s_engine->cfg_defaults();
}
void cfg_apply_to_core(void) {
    s_engine->cfg_apply_to_core();
}
bool cfg_reset_pending(void) {
    return s_engine->cfg_reset_pending();
}
bool cfg_restart_pending(void) {
    return s_engine->cfg_restart_pending();
}

/* audio.c */
const int32_t* np2port_pcm_lock(void) {
    return s_engine->pcm_lock();
}
void np2port_pcm_unlock(const int32_t* pcm) {
    s_engine->pcm_unlock(pcm);
}
