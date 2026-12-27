/*
 * emu.c - emulator task, frame pacing and machine control for the Tanmatsu PC-9801 emulator.
 *
 * The Neko Project core is single threaded: every call into it happens either from the emulator
 * task (core 1) or from another task while the emulator task is parked (emu_pause()).
 */
#include "compiler.h"
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "pccore.h"
#include "iocore.h"
#include "cpucore.h"
#include "sound.h"
#include "beep.h"
#include "diskdrv.h"
#include "diskimage/fddfile.h"
#include "dosio.h"
#include "fdd/sxsi.h"
#include "keystat.h"
#include "s98.h"
#include "scrndraw.h"
#include "soundmng.h"
#include "statsave.h"
#include "fdd/newdisk.h"
#include "sysmng.h"
#include "taskmng.h"
#include "timing.h"
#include "np2emu.h"
#include "np2port.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char* TAG = "emu";

#if defined(CPUCORE_IA32)
/* ia32_panic() (IA32_REBOOT_ON_PANIC) formats a 4 KB register dump and resets the machine on this task */
#define EMU_TASK_STACK    24576
#else
#define EMU_TASK_STACK    16384
#endif
#define EMU_TASK_PRIORITY 10
#define EMU_TASK_CORE     1
#define KEYQ_SIZE         256

static TaskHandle_t      s_task;
static SemaphoreHandle_t s_parked_sem;
static volatile int      s_pause_count = 1; /* starts paused */
static volatile bool     s_pause_req   = true;
static volatile bool     s_running     = false;
static bool              s_initialized = false;

/* key event queue: producers on core 0 (input dispatcher, console), consumer = emulator task */
static uint8_t          s_keyq[KEYQ_SIZE];
static volatile uint32_t s_keyq_head, s_keyq_tail;
static portMUX_TYPE     s_keyq_mux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t          s_key_down[16]; /* bitmap of keys currently held (as sent to the core) */

/* statistics */
static volatile uint32_t s_frames_total;
static uint32_t          s_stat_t0_us;
static uint32_t          s_stat_frames, s_stat_drawn;
static uint64_t          s_stat_busy_us;
static emu_stats_t       s_stats;
static portMUX_TYPE      s_stats_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile int64_t  s_fdd_access_us[4];
static volatile int64_t  s_hdd_access_us[4];

/* frame pacing (same algorithm as the np2 SDL port: auto frame skip up to 12 frames) */
#define FRAME_BACKLOG_MAX 12 /* frames behind real time before the backlog is dropped */
/* Auto frame skip draws at least one frame in this many when the emulator is behind. A drawn frame costs
 * the emulator core about 4 ms (a copy of the planes for the conversion on the other core, the text
 * plane); a busy frame of a game takes 20 to 35 ms. Every second frame costs about 6 % of the speed and
 * shows 28 fps at full speed; skipping more gains little and makes the display jerky. */
#define FRAMESKIP_AUTO_MAX 2
static UINT s_framecnt;
static UINT s_waitcnt;
static UINT s_framemax = 1;
static int  s_skip_mode;  /* "frameskip" setting the pacing state belongs to (0 = auto, N = draw 1/N) */
static UINT s_skip_phase; /* fixed frame skip: frames since the last drawn one */

/* ------------------------------------------------------------------------------------------------ */

void np2port_note_fdd_access(uint8_t drive) {
    s_fdd_access_us[drive & 3] = esp_timer_get_time();
}

void np2port_note_hdd_access(uint8_t drive) {
    s_hdd_access_us[drive & 3] = esp_timer_get_time();
}

/* The core keeps the hard disk image files open (buffered). Close them once the disks have been idle
 * for a while, so that what DOS wrote is on the SD card even if the device is switched off without
 * leaving the emulator first. Floppy images are opened per access and need nothing. */
#define HDD_FLUSH_IDLE_US 2000000
static void hdd_idle_flush(int64_t now) {
    static int64_t flushed_at;
    int64_t        last = 0;
    for (int i = 0; i < 4; i++) {
        if (s_hdd_access_us[i] > last) last = s_hdd_access_us[i];
    }
    if (last > flushed_at && now - last > HDD_FLUSH_IDLE_US) {
        sxsi_allflash();
        flushed_at = now;
    }
}

static void keyq_drain(void) {
    while (s_keyq_tail != s_keyq_head) {
        uint8_t data = s_keyq[s_keyq_tail % KEYQ_SIZE];
        s_keyq_tail++;
        uint8_t code = data & 0x7f;
        if (data & 0x80) {
            if (s_key_down[code >> 3] & (1 << (code & 7))) {
                s_key_down[code >> 3] &= ~(1 << (code & 7));
                keystat_senddata(data);
            }
        } else {
            s_key_down[code >> 3] |= (1 << (code & 7));
            keystat_senddata(data);
        }
    }
}

void emu_key(uint8_t pc98_code, bool pressed) {
    if (pc98_code >= 0x80) return;
    portENTER_CRITICAL(&s_keyq_mux);
    if ((s_keyq_head - s_keyq_tail) < KEYQ_SIZE) {
        s_keyq[s_keyq_head % KEYQ_SIZE] = pc98_code | (pressed ? 0 : 0x80);
        s_keyq_head++;
    }
    portEXIT_CRITICAL(&s_keyq_mux);
}

bool emu_kana_locked(void) {
    return keyctrl.kanaref != NKEYREF_NC;
}

void emu_release_all_keys(void) {
    for (int code = 0; code < 0x80; code++) {
        if (s_key_down[code >> 3] & (1 << (code & 7))) {
            emu_key((uint8_t)code, false);
        }
    }
}

/* ------------------------------------------------------------------------------------------------ */

static void stats_update(int64_t now_us) {
    uint32_t span = (uint32_t)(now_us - s_stat_t0_us);
    if (span < 1000000) return;
    emu_stats_t st = {0};
    st.fps_emulated  = s_stat_frames * 1000000.0f / span;
    st.fps_drawn     = s_stat_drawn * 1000000.0f / span;
    /* the guest's refresh rate: 56.4 Hz (24 kHz), 70.3 Hz (31 kHz 400 lines), 60.1 Hz (31 kHz 480 lines) */
    float target     = gdc.vclock ? gdc.vclock / 10.0f : 56.42f;
    st.speed_percent = st.fps_emulated * 100.0f / target;
    st.cpu_mhz       = pccore.realclock / 1000000.0f;
    st.frames        = s_frames_total;
    st.audio_underruns = audio_underruns();
    st.audio_peak      = audio_peak();
    st.core_load     = (float)s_stat_busy_us / span;
    {
        extern unsigned long np2prof_draw_cyc;
        extern unsigned long np2prof_snd_cyc[2];
        static unsigned long last_draw, last_snd0, last_snd1;
        const float          cyc_per_span = (float)span * (CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
        unsigned long        d = np2prof_draw_cyc, s0 = np2prof_snd_cyc[0], s1 = np2prof_snd_cyc[1];
        st.draw_load  = (d - last_draw) / cyc_per_span;
        st.sound_load = (s1 - last_snd1) / cyc_per_span;
        st.audio_load = (s0 - last_snd0) / cyc_per_span;
        last_draw = d;
        last_snd0 = s0;
        last_snd1 = s1;
    }
    {
        extern unsigned long np2prof_flips, np2prof_insts;
        static unsigned long last_flips, last_insts;
        unsigned long        f = np2prof_flips, n = np2prof_insts;
        st.game_fps = (f - last_flips) * 1000000.0f / span;
        unsigned long        skipped = 0;
#if defined(NP2_ENGINE_386)
        /* the idle-loop skip (np21w/i386c/ia32/idleskip.c) counts the instructions it fast-forwards in
         * np2prof_insts too, so that the count does not depend on the switch */
        extern unsigned long long np2_idleskip_insts;
        static unsigned long      last_skipped;
        unsigned long             k = (unsigned long)np2_idleskip_insts;
        skipped      = k - last_skipped;
        last_skipped = k;
#endif
        st.mips      = (n - last_insts - skipped) / (float)span;
        st.skip_mips = skipped / (float)span;
        last_flips   = f;
        last_insts   = n;
    }
    for (int i = 0; i < 4; i++) {
        if (now_us - s_fdd_access_us[i] < 300000) st.fdd_access |= 1 << i;
        if (now_us - s_hdd_access_us[i] < 300000) st.hdd_access |= 1 << i;
    }
    portENTER_CRITICAL(&s_stats_mux);
    s_stats = st;
    portEXIT_CRITICAL(&s_stats_mux);
    s_stat_t0_us   = (uint32_t)now_us;
    s_stat_frames  = 0;
    s_stat_drawn   = 0;
    s_stat_busy_us = 0;
}

void emu_get_stats(emu_stats_t* out) {
    portENTER_CRITICAL(&s_stats_mux);
    *out = s_stats;
    portEXIT_CRITICAL(&s_stats_mux);
    int64_t now = esp_timer_get_time();
    out->fdd_access = 0;
    out->hdd_access = 0;
    for (int i = 0; i < 4; i++) {
        if (now - s_fdd_access_us[i] < 300000) out->fdd_access |= 1 << i;
        if (now - s_hdd_access_us[i] < 300000) out->hdd_access |= 1 << i;
    }
}

static inline void run_frame(BOOL draw) {
    int64_t t0 = esp_timer_get_time();
    pccore_exec(draw);
    int64_t t1 = esp_timer_get_time();
    s_stat_busy_us += (uint64_t)(t1 - t0);
    s_stat_frames++;
    if (draw) s_stat_drawn++;
    s_frames_total++;
}

static void pacing_reset(void) {
    timing_reset();
    s_framecnt   = 0;
    s_waitcnt    = 0;
    s_framemax   = 1;
    s_skip_phase = 0;
}

/* Ahead of real time (s_waitcnt set): wait until real time has caught up. Returns true while waiting. */
static bool pacing_wait(void) {
    if (!s_waitcnt) return false;
    if (timing_getcount() >= s_waitcnt) {
        timing_setcount(0);
        s_framecnt = 0;
        s_waitcnt  = 0;
    } else {
        vTaskDelay(1);
    }
    return true;
}

/* Auto frame skip: draw a frame only when we are on time, skip rendering otherwise. */
static void frame_step_auto(void) {
    UINT cnt;
    run_frame(s_framecnt == 0);
    s_framecnt++;
    cnt = timing_getcount();
    if (s_framecnt > cnt) {
        s_waitcnt = s_framecnt;
        if (s_framemax > 1) {
            s_framemax--;
        }
    } else if (s_framecnt >= s_framemax) {
        if (s_framemax < FRAMESKIP_AUTO_MAX) {
            s_framemax++;
        }
        if (cnt >= FRAME_BACKLOG_MAX) {
            timing_reset();
        } else {
            timing_setcount(cnt - s_framecnt);
        }
        s_framecnt = 0;
    }
}

/* Fixed frame skip: draw every skip-th frame; emulation stays paced to real time. */
static void frame_step_fixed(UINT skip) {
    run_frame(s_skip_phase == 0);
    if (++s_skip_phase >= skip) s_skip_phase = 0;
    s_framecnt++;
    UINT cnt = timing_getcount();
    if (s_framecnt > cnt) {
        s_waitcnt = s_framecnt;
    } else if (cnt - s_framecnt >= FRAME_BACKLOG_MAX) {
        /* too slow to catch up: drop the backlog instead of running flat out */
        timing_reset();
        s_framecnt = 0;
    }
}

static void frame_step(void) {
    int mode = cfg_get("frameskip");
    if (mode != s_skip_mode) {
        s_skip_mode = mode;
        pacing_reset();
    }
    if (pacing_wait()) return;
    if (mode >= 1) {
        frame_step_fixed((UINT)mode);
    } else {
        frame_step_auto();
    }
}

static void emu_task(void* arg) {
    (void)arg;
    s_stat_t0_us = (uint32_t)esp_timer_get_time();
    for (;;) {
        if (s_pause_req) {
            np2port_sdraw_wait(); /* let the screen conversion of the last frame finish */
            s_running = false;
            soundmng_stop();
            xSemaphoreGive(s_parked_sem);
            while (s_pause_req) {
                ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            }
            /* resumed */
            pacing_reset();
            s_running = true;
            soundmng_play();
            s_stat_t0_us   = (uint32_t)esp_timer_get_time();
            s_stat_frames  = 0;
            s_stat_drawn   = 0;
            s_stat_busy_us = 0;
        }
        keyq_drain();
        frame_step();
        int64_t now = esp_timer_get_time();
        stats_update(now);
        hdd_idle_flush(now);
    }
}

void emu_pause(void) {
    if (!s_initialized) return;
    bool park = false;
    portENTER_CRITICAL(&s_keyq_mux);
    if (s_pause_count++ == 0) {
        s_pause_req = true;
        park        = true;
    }
    portEXIT_CRITICAL(&s_keyq_mux);
    if (park) {
        xSemaphoreTake(s_parked_sem, portMAX_DELAY);
    }
}

void emu_resume(void) {
    if (!s_initialized) return;
    bool wake = false;
    portENTER_CRITICAL(&s_keyq_mux);
    if (s_pause_count > 0 && --s_pause_count == 0) {
        s_pause_req = false;
        wake        = true;
    }
    portEXIT_CRITICAL(&s_keyq_mux);
    if (wake) {
        xTaskNotifyGive(s_task);
    }
}

bool emu_is_running(void) {
    return s_running;
}

/* ------------------------------------------------------------------------------------------------ */

static void make_dirs(void) {
    const char* dirs[] = {NP2_DATA_DIR, NP2_FDD_DIR, NP2_HDD_DIR, NP2_CD_DIR, NP2_STATE_DIR, NP2_SHOT_DIR};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        struct stat st;
        if (stat(dirs[i], &st) != 0) {
            mkdir(dirs[i], 0777);
        }
    }
}

static void reinsert_fdds(void) {
    for (int drv = 0; drv < 4; drv++) {
        if (np2cfg.fddfile[drv][0]) {
            struct stat st;
            if (stat(np2cfg.fddfile[drv], &st) == 0) {
                diskdrv_readyfdd((REG8)drv, np2cfg.fddfile[drv], 0);
            } else {
                ESP_LOGW(TAG, "FDD%d image %s not found", drv + 1, np2cfg.fddfile[drv]);
                np2cfg.fddfile[drv][0] = '\0';
            }
        }
    }
}

esp_err_t emu_init(void) {
    if (s_initialized) return ESP_OK;
    make_dirs();
    file_setcd(NP2_DATA_DIR "/");
    file_setappcd(NP2_APP_DIR "/");

    s_parked_sem = xSemaphoreCreateBinary();
    if (!s_parked_sem) return ESP_ERR_NO_MEM;

    cfg_load();
    cfg_apply_to_core();

    keystat_initialize();
    soundmng_initialize();
    sysmng_initialize();
    taskmng_initialize();
    pccore_init();
    S98_init();
    scrndraw_redraw();
    pccore_reset();
    reinsert_fdds();

    s_initialized = true;
    /* The emulator task parks immediately (s_pause_req is set); it is internal-RAM stack only. */
    BaseType_t ok = xTaskCreatePinnedToCore(emu_task, "emu", EMU_TASK_STACK, NULL, EMU_TASK_PRIORITY, &s_task,
                                            EMU_TASK_CORE);
    if (ok != pdPASS) {
        s_initialized = false;
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_parked_sem, portMAX_DELAY);
    char desc[128];
    emu_describe(desc, sizeof(desc));
    ESP_LOGI(TAG, "Emulator ready: %s", desc);
    return ESP_OK;
}

void emu_reset(void) {
    cfg_apply_to_core();
    emu_release_all_keys();
    keyq_drain();
    memset(s_key_down, 0, sizeof(s_key_down));
    keystat_allrelease();
    pccore_cfgupdate();
    pccore_reset();
    scrndraw_redraw();
    video_invalidate();
}

/* ------------------------------------------------------------------------------------------------ */

esp_err_t emu_fdd_insert(int drive, const char* path, bool readonly) {
    if (drive < 0 || drive > 3 || path == NULL || !path[0]) return ESP_ERR_INVALID_ARG;
    struct stat st;
    if (stat(path, &st) != 0) return ESP_ERR_NOT_FOUND;
    diskdrv_setfdd((REG8)drive, path, readonly ? 1 : 0);
    file_cpyname(np2cfg.fddfile[drive], path, MAX_PATH);
    ESP_LOGI(TAG, "FDD%d: %s%s", drive + 1, path, readonly ? " (read-only)" : "");
    return ESP_OK;
}

void emu_fdd_eject(int drive) {
    if (drive < 0 || drive > 3) return;
    diskdrv_setfdd((REG8)drive, NULL, 0);
    fdd_eject((REG8)drive);
    np2cfg.fddfile[drive][0] = '\0';
}

void emu_flush_disks(void) {
    /* closes the hard disk image files; the core reopens them on the next access */
    sxsi_allflash();
}

const char* emu_fdd_path(int drive) {
    if (drive < 0 || drive > 3) return "";
    return np2cfg.fddfile[drive];
}

esp_err_t emu_hdd_set(int unit, const char* path) {
    if (unit < 0 || unit > 1) return ESP_ERR_INVALID_ARG;
    if (path && path[0]) {
        struct stat st;
        if (stat(path, &st) != 0) return ESP_ERR_NOT_FOUND;
        file_cpyname(np2cfg.sasihdd[unit], path, MAX_PATH);
    } else {
        np2cfg.sasihdd[unit][0] = '\0';
    }
    return ESP_OK;
}

const char* emu_hdd_path(int unit) {
    if (unit < 0 || unit > 1) return "";
    return np2cfg.sasihdd[unit];
}

#if defined(SUPPORT_IDEIO)
/* PC-9821 models: IDE units 0/1 are the hard disks, the CD-ROM drive is the secondary master (unit 2) */
#define EMU_CD_UNIT 0x02

esp_err_t emu_cd_insert(const char* path) {
    if (path == NULL || !path[0]) return ESP_ERR_INVALID_ARG;
    struct stat st;
    if (stat(path, &st) != 0) return ESP_ERR_NOT_FOUND;
    if (sxsi_getdevtype(EMU_CD_UNIT) != SXSIDEV_CDROM) return ESP_ERR_NOT_SUPPORTED;
    /* sxsi_devopen() ejects the current disc before it opens the image (ISO/CUE/CCD/MDS/NRG), notifies
     * the IDE controller and sets np2cfg.idecd[]: put the old disc back when the new image fails */
    char old[MAX_PATH];
    milstr_ncpy(old, np2cfg.idecd[EMU_CD_UNIT], MAX_PATH);
    if (sxsi_devopen(EMU_CD_UNIT, path) != SUCCESS) {
        ESP_LOGW(TAG, "CD-ROM image %s could not be opened", path);
        if (old[0] && sxsi_devopen(EMU_CD_UNIT, old) != SUCCESS) {
            ESP_LOGW(TAG, "the previous CD-ROM image %s could not be reopened", old);
        }
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "CD-ROM: %s", path);
    return ESP_OK;
}

void emu_cd_eject(void) {
    if (sxsi_getdevtype(EMU_CD_UNIT) == SXSIDEV_CDROM) {
        sxsi_devopen(EMU_CD_UNIT, NULL);
    }
    np2cfg.idecd[EMU_CD_UNIT][0] = '\0';
}

const char* emu_cd_path(void) {
    return np2cfg.idecd[EMU_CD_UNIT];
}
#else
esp_err_t emu_cd_insert(const char* path) {
    (void)path;
    return ESP_ERR_NOT_SUPPORTED;
}
void emu_cd_eject(void) {
}
const char* emu_cd_path(void) {
    return "";
}
#endif

static void state_path(int slot, char* out, size_t len) {
#if defined(CPUCORE_IA32)
    /* the two engines' states are incompatible (different CPU state): separate file names */
    snprintf(out, len, NP2_STATE_DIR "/state%d-9821.np2", slot);
#else
    snprintf(out, len, NP2_STATE_DIR "/state%d.np2", slot);
#endif
}

esp_err_t emu_state_save(int slot) {
    char path[64];
    state_path(slot, path, sizeof(path));
    int64_t t0  = esp_timer_get_time();
    int     ret = statsave_save(path);
    ESP_LOGI(TAG, "save state %s: %d (%lld ms)", path, ret, (esp_timer_get_time() - t0) / 1000);
    if (ret) {
        unlink(path);
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t emu_state_load(int slot) {
    char path[64];
    state_path(slot, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0) return ESP_ERR_NOT_FOUND;
    char buf[256];
    int  chk = statsave_check(path, buf, sizeof(buf));
    if (chk & ~STATFLAG_DISKCHG) {
        ESP_LOGW(TAG, "state %s incompatible (0x%x)", path, chk);
        return ESP_ERR_INVALID_VERSION;
    }
    emu_release_all_keys();
    keyq_drain();
    int ret = statsave_load(path);
    ESP_LOGI(TAG, "load state %s: %d", path, ret);
    scrndraw_redraw();
    video_invalidate();
    return ret ? ESP_FAIL : ESP_OK;
}

bool emu_state_exists(int slot, char* out_desc, size_t desc_len) {
    char path[64];
    state_path(slot, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) != 0) return false;
    if (out_desc && desc_len) {
        struct tm tmv;
        localtime_r(&st.st_mtime, &tmv);
        snprintf(out_desc, desc_len, "%04d-%02d-%02d %02d:%02d, %ld KB", tmv.tm_year + 1900, tmv.tm_mon + 1,
                 tmv.tm_mday, tmv.tm_hour, tmv.tm_min, (long)(st.st_size / 1024));
    }
    return true;
}

/* ------------------------------------------------------------------------------------------------ */

size_t emu_dump_text(char* out, size_t len) {
    size_t pos = 0;
    for (int y = 0; y < 25 && pos + 82 < len; y++) {
        for (int x = 0; x < 80; x++) {
            UINT addr = 0xA0000 + (y * 80 + x) * 2;
            UINT8 lo  = mem[addr];
            UINT8 hi  = mem[addr + 1];
            char  c;
            if (hi == 0) {
                c = (lo >= 0x20 && lo < 0x7f) ? (char)lo : (lo == 0 ? ' ' : '.');
            } else {
                c = '#'; /* kanji / JIS character */
            }
            out[pos++] = c;
        }
        /* trim trailing spaces */
        while (pos > 0 && out[pos - 1] == ' ') pos--;
        out[pos++] = '\n';
    }
    out[pos] = '\0';
    return pos;
}

void emu_describe(char* out, size_t len) {
#if defined(CPUCORE_IA32)
    /* PC-9821 is a build property of this engine; the CPU type is what CPUID reports (cfg "ia32_cpu") */
    const char* model = "PC-9821";
    const char* cpu   = i386cpuid.cpu_brandstring[0] ? i386cpuid.cpu_brandstring : "IA-32";
    while (*cpu == ' ') cpu++;
    int cpu_len = (int)strlen(cpu);
    while (cpu_len > 0 && cpu[cpu_len - 1] == ' ') cpu_len--; /* the brand strings are padded */
#else
    /* the model only selects the BIOS identification (and the EPSON memory map); the i286c core
     * runs as an 80286 for every model (V30 mode would be DIP switch SW3-8) */
    const char* model = "PC-9801VX";
    const char* cpu   = "80286";
    int         cpu_len = 5;
    if (!milstr_cmp(np2cfg.model, "VM")) {
        model = "PC-9801VM";
    } else if (!milstr_cmp(np2cfg.model, "EPSON")) {
        model = "EPSON PC-286";
    }
#endif
    const char* snd;
    switch (np2cfg.SOUND_SW) {
        case 0x00: snd = "no sound board"; break;
        case 0x01: snd = "PC-9801-14"; break;
        case 0x02: snd = "PC-9801-26K"; break;
        case 0x04: snd = "PC-9801-86"; break;
        case 0x06: snd = "PC-9801-26K + 86"; break;
        case 0x08: snd = "PC-9801-118"; break;
        case 0x14: snd = "PC-9801-86 + Chibi-oto"; break;
        case 0x20: snd = "Speak board"; break;
        case 0x40: snd = "Spark board"; break;
        case 0x80: snd = "AMD-98"; break;
        case 0x41: snd = "Sound Blaster 16"; break;
        case 0x44: snd = "PC-9801-86 + SB16"; break;
        case 0x45: snd = "PC-9801-118 + SB16"; break;
        case 0x68: snd = "PC-9801-86 + 118"; break;
        case 0x60: snd = "Mate-X PCM"; break;
        default: snd = "sound board"; break;
    }
    UINT32 clk = np2cfg.baseclock * np2cfg.multiple;
#if defined(CPUCORE_IA32)
    unsigned ext_mb = (unsigned)(CPU_EXTMEMSIZE >> 20); /* what was really allocated at the last reset */
#else
    unsigned ext_mb = (unsigned)np2cfg.EXTMEM;
#endif
    snprintf(out, len, "%s, %.*s %u.%02u MHz, 640 KB + %u MB, %s", model, cpu_len, cpu, (unsigned)(clk / 1000000),
             (unsigned)((clk % 1000000) / 10000), ext_mb, snd);
}

esp_err_t emu_create_disk(const char* path, emu_newdisk_t type, unsigned size_mb) {
    struct stat st;
    if (path == NULL || path[0] == '\0') return ESP_ERR_INVALID_ARG;
    if (stat(path, &st) == 0) return ESP_ERR_INVALID_STATE;
    switch (type) {
        case EMU_NEWDISK_FDD_2HD:
            newdisk_fdd(path, 0x20, "");
            break;
        case EMU_NEWDISK_FDD_2DD:
            newdisk_fdd(path, 0x10, "");
            break;
        case EMU_NEWDISK_HDD_HDI: {
            /* SASI geometry table index (see sxsihdd.c): 5, 10, 15, 20, (20), 30, 40 MB */
            UINT t = 6;
            if (size_mb <= 5) t = 0;
            else if (size_mb <= 10) t = 1;
            else if (size_mb <= 15) t = 2;
            else if (size_mb <= 20) t = 3;
            else if (size_mb <= 30) t = 5;
            newdisk_hdi(path, t);
            break;
        }
        case EMU_NEWDISK_HDD_NHD:
            if (size_mb < 5) size_mb = 5;
            if (size_mb > 2000) size_mb = 2000;
            newdisk_nhd(path, size_mb);
            break;
        case EMU_NEWDISK_HDD_VHD: {
            /* dynamic (sparse) Virtual PC image: only the headers are written, it grows on use */
            int progress = 0, cancel = 0;
            if (size_mb < 5) size_mb = 5;
            if (size_mb > 4000) size_mb = 4000;
            newdisk_vpcvhd_ex(path, size_mb, 1, 0, &progress, &cancel);
            break;
        }
        default:
            return ESP_ERR_INVALID_ARG;
    }
    if (stat(path, &st) != 0 || st.st_size == 0) {
        ESP_LOGE(TAG, "creating disk image %s failed", path);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "created disk image %s (%ld bytes)", path, (long)st.st_size);
    return ESP_OK;
}
