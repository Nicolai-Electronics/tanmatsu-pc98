/*
 * np2port.c - small platform services required by the Neko Project 21/W core on Tanmatsu:
 * timing, sound critical section, mouse/joystick state, serial/MIDI stubs, system manager hooks,
 * calendar, font manager (no host font renderer: FONT.ROM/FONT.BMP must be provided) and message boxes.
 * Shared by both CPU engines (compiled once, without NP2_ENGINE_386): nothing here may depend on the
 * engine configuration or reference core state; engine-specific hooks live in port/engine.c.
 */
#include "compiler.h"
#include <sys/time.h>
#include <time.h>
#include "commng.h"
#include "fontmng.h"
#include "joymng.h"
#include "mousemng.h"
#include "np2port.h"
#include "scrnmng.h"
#include "sysmng.h"
#include "taskmng.h"
#include "timemng.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/* ---- time */

UINT32 np2port_get_tick_ms(void) {
    return (UINT32)(esp_timer_get_time() / 1000);
}

BRESULT timemng_gettime(_SYSTIME* st) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    time_t    t = tv.tv_sec;
    struct tm tmv;
    localtime_r(&t, &tmv);
    if (tmv.tm_year + 1900 < 2020) {
        /* RTC not set: report a fixed date in the PC-98 era instead of 1970 */
        memset(st, 0, sizeof(*st));
        st->year  = 1995;
        st->month = 1;
        st->day   = 1;
        st->hour  = (UINT16)tmv.tm_hour;
        st->minute = (UINT16)tmv.tm_min;
        st->second = (UINT16)tmv.tm_sec;
        return SUCCESS;
    }
    st->year   = (UINT16)(tmv.tm_year + 1900);
    st->month  = (UINT16)(tmv.tm_mon + 1);
    st->week   = (UINT16)tmv.tm_wday;
    st->day    = (UINT16)tmv.tm_mday;
    st->hour   = (UINT16)tmv.tm_hour;
    st->minute = (UINT16)tmv.tm_min;
    st->second = (UINT16)tmv.tm_sec;
    st->milli  = (UINT16)(tv.tv_usec / 1000);
    return SUCCESS;
}

/* ---- sound critical section (emulator task <-> audio task) */

static SemaphoreHandle_t s_sndcsec;
static StaticSemaphore_t s_sndcsec_buf;
static SemaphoreHandle_t s_sndrender; /* see np2port_sndrender_enter() */
static StaticSemaphore_t s_sndrender_buf;

void np2port_sndcsec_init(void) {
    if (s_sndcsec == NULL) {
        s_sndcsec = xSemaphoreCreateRecursiveMutexStatic(&s_sndcsec_buf);
    }
    if (s_sndrender == NULL) {
        s_sndrender = xSemaphoreCreateRecursiveMutexStatic(&s_sndrender_buf);
    }
}
void np2port_sndcsec_term(void) {
}
void np2port_sndcsec_enter(void) {
    if (s_sndcsec) xSemaphoreTakeRecursive(s_sndcsec, portMAX_DELAY);
}
void np2port_sndcsec_leave(void) {
    if (s_sndcsec) xSemaphoreGiveRecursive(s_sndcsec);
}

/* ---- deferred sound rendering (SOUND_DEFER, see sound/sound.c)
 * The audio task renders the deferred generators and applies their queued register writes; the
 * emulator task applies whatever is still queued when the stream has stopped. This mutex keeps the
 * two apart. It is never taken while the sound critical section is held. */

volatile int np2port_sound_defer = 1;

void emu_set_sound_defer(int on) {
    np2port_sound_defer = on ? 1 : 0;
}

/* created by np2port_sndcsec_init() (sound_create), before the audio task can pull the stream */
void np2port_sndrender_enter(void) {
    if (s_sndrender) xSemaphoreTakeRecursive(s_sndrender, portMAX_DELAY);
}
void np2port_sndrender_leave(void) {
    if (s_sndrender) xSemaphoreGiveRecursive(s_sndrender);
}
void np2port_sound_wait(void) {
    vTaskDelay(1);
}

/* ---- task manager (the frame loop lives in emu.c) */

BOOL task_avail = TRUE;
void taskmng_initialize(void) {
    task_avail = TRUE;
}
void taskmng_exit(void) {
    task_avail = FALSE;
}
void taskmng_rol(void) {
}
BOOL taskmng_sleep(UINT32 tick) {
    vTaskDelay(pdMS_TO_TICKS(tick) ? pdMS_TO_TICKS(tick) : 1);
    return task_avail;
}

/* ---- mouse: relative motion accumulated from the keyboard "mouse mode" */

MOUSEMNGSTAT mousemngstat;
static int              s_mouse_dx, s_mouse_dy;
static volatile uint8_t s_mouse_btn; /* bit0 = left, bit1 = right (1 = pressed) */
static portMUX_TYPE     s_mouse_mux = portMUX_INITIALIZER_UNLOCKED;

void np2port_mouse_move(int dx, int dy) {
    portENTER_CRITICAL(&s_mouse_mux);
    s_mouse_dx += dx;
    s_mouse_dy += dy;
    portEXIT_CRITICAL(&s_mouse_mux);
}
void np2port_mouse_buttons(bool left, bool right) {
    s_mouse_btn = (left ? 1 : 0) | (right ? 2 : 0);
}
UINT8 mousemng_getstat(SINT16* x, SINT16* y, int clear) {
    portENTER_CRITICAL(&s_mouse_mux);
    int dx = s_mouse_dx, dy = s_mouse_dy;
    if (dx > 127) dx = 127;
    if (dx < -128) dx = -128;
    if (dy > 127) dy = 127;
    if (dy < -128) dy = -128;
    if (clear) {
        s_mouse_dx -= dx;
        s_mouse_dy -= dy;
    }
    portEXIT_CRITICAL(&s_mouse_mux);
    *x = (SINT16)dx;
    *y = (SINT16)dy;
    UINT8 ret = 0xa0;
    if (s_mouse_btn & 1) ret &= ~0x80;
    if (s_mouse_btn & 2) ret &= ~0x20;
    return ret;
}
UINT8 mousemng_getabspos(int* x, int* y) {
    *x = 0;
    *y = 0;
    return mousemng_getstat(&(SINT16){0}, &(SINT16){0}, 0);
}
UINT8 mousemng_getabspospixel(int* x, int* y) {
    return mousemng_getabspos(x, y);
}
void mousemng_reset(void) {
    s_mouse_dx  = 0;
    s_mouse_dy  = 0;
    s_mouse_btn = 0;
}
void mousemng_setautohidecursor(int a) {
    (void)a;
}
int mousemng_getautohidecursor(void) {
    return 0;
}
void mousemng_updateautohidecursor(void) {
}

/* ---- joystick (PC-9801-26K/86 joystick port), active low: up, down, left, right, trig1, trig2 */

static volatile uint8_t s_joy = 0xff;

void np2port_joy_set(uint8_t state_active_low) {
    s_joy = state_active_low;
}
UINT8 joymng_getstat(void) {
    return s_joy;
}

/* ---- serial / printer / MIDI ports: present but not connected to anything
 *
 * The core expects a device object: several paths (MPU-PC98II output at E0D0h/E0D2h, the IEEE printer
 * strobe) call it without a NULL check. Like the "null" device of the desktop ports, this one discards
 * writes, reads nothing and reports the idle line state. */

static UINT nc_read(COMMNG self, UINT8* data) {
    (void)self;
    (void)data;
    return 0;
}
static UINT nc_write(COMMNG self, UINT8 data) {
    (void)self;
    (void)data;
    return 0;
}
static UINT nc_writeretry(COMMNG self) {
    (void)self;
    return 1;
}
static void nc_block(COMMNG self) {
    (void)self;
}
static UINT nc_lastwritesuccess(COMMNG self) {
    (void)self;
    return 1;
}
static UINT8 nc_getstat(COMMNG self) {
    (void)self;
    return 0xf0;
}
static UINT8 nc_isimm(COMMNG self) {
    (void)self;
    return 0;
}
static INTPTR nc_msg(COMMNG self, UINT msg, INTPTR param) {
    (void)self;
    (void)msg;
    (void)param;
    return 0;
}
static void nc_release(COMMNG self) {
    (void)self;
}

static _COMMNG s_com_nc = {
    .connect            = COMCONNECT_OFF,
    .read               = nc_read,
    .write              = nc_write,
    .writeretry         = nc_writeretry,
    .beginblocktranster = nc_block,
    .endblocktranster   = nc_block,
    .lastwritesuccess   = nc_lastwritesuccess,
    .getstat            = nc_getstat,
    .isimm              = nc_isimm,
    .msg                = nc_msg,
    .release            = nc_release,
};

COMMNG commng_create(UINT device, BOOL onReset) {
    (void)device;
    (void)onReset;
    return &s_com_nc;
}
void commng_destroy(COMMNG hdl) {
    (void)hdl; /* the shared null device is never freed */
}

/* ---- system manager hooks */

UINT           sys_updates;
SYSMNGMISCINFO sys_miscinfo;
SCRNSTAT       scrnstat;

void sysmng_updatecaption(UINT8 flag) {
    (void)flag;
}
void sysmng_workclockreset(void) {
}
void atapi_dataread_asyncwait(int wait) {
    (void)wait;
}

/* ---- font manager: no host font renderer on the device */

void* fontmng_create(int size, UINT type, const char* fontface) {
    (void)size;
    (void)type;
    (void)fontface;
    return NULL;
}
void fontmng_destroy(void* hdl) {
    (void)hdl;
}
FNTDAT fontmng_get(void* hdl, const char* string) {
    (void)hdl;
    (void)string;
    return NULL;
}

/* ---- misc symbols referenced by optional devices */

UINT codecnv_utf8tosjis(char* out, UINT outlen, const char* in, UINT inlen) {
    (void)inlen;
    if (outlen == 0) return 0;
    strncpy(out, in, outlen - 1);
    out[outlen - 1] = '\0';
    return (UINT)strlen(out);
}

/* ---- profiling counters (CPU cycles), read by emu.c stats */
#include "esp_cpu.h"
unsigned long np2prof_draw_cyc;   /* screen rendering (drawscreen) on the emulator core */
unsigned long np2prof_snd_cyc[2]; /* sound generation per CPU core */
unsigned long np2prof_flips;      /* display page switches of the guest: the frames a page-flipping game shows */
unsigned long np2prof_insts;      /* executed guest instructions (IA-32 core, builds with NP2_PROF_INSTS only) */
unsigned int np2prof_cycles(void) {
    return (unsigned int)esp_cpu_get_cycle_count();
}
int np2prof_core(void) {
    return esp_cpu_get_core_id();
}

/* ---- message boxes of the core (compiler.h msgbox): CPU panics, allocation and disk errors ---- */

#include "esp_log.h"

void np2port_msgbox(const char* title, const char* msg) {
    ESP_LOGE("np2", "%s: %s", title ? title : "", msg ? msg : "");
}
