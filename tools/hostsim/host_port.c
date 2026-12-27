/*
 * host_port.c - platform layer of the Neko Project 21/W core for the host harness.
 *
 * Replaces the device files port/np2port.c, port/video.c, port/audio.c, port/engine.c and port/kbd.c with
 * single threaded, headless equivalents. Everything that depends on time is derived from the emulated
 * frame counter (hostsim_frame); nothing here reads the wall clock, starts a thread or keeps state that
 * differs between two runs.
 *
 * The core is compiled with the device configuration (port/compiler.h), which includes the two options
 * that move work to the other CPU core of the ESP32-P4. Both fall back to the synchronous path here
 * without touching the core:
 *   NP2_ASYNC_SDRAW  np2port_sdraw_submit() reports "no worker": scrndraw.c converts the screen itself.
 *   SOUND_DEFER      np2port_sound_defer is 0 (the device's "dbg snddefer 0"): sound.c renders every
 *                    generator on the calling thread, as the unmodified core does.
 */
#include <malloc.h>
#include <time.h>
#include "commng.h"
#include "fontmng.h"
#include "joymng.h"
#include "mousemng.h"
#include "scrnmng.h"
#include "soundmng.h"
#include "sysmng.h"
#include "taskmng.h"
#include "timemng.h"
#include "cpucore.h"
#include "vram.h"
#include "palettes.h"
#include "makegrph.h"
#include "pccore.h"
#include "iocore.h"
#include "sound.h"
#include "mpu98ii.h"
#include "smpu98.h"
#include "np2emu.h"
#include "hostsim.h"

uint64_t hostsim_frame;
int      hostsim_verbose;
int      hostsim_msgboxes;

/* ---- logging (stubs/esp_log.h) and message boxes of the core */

void hostsim_log(int level, const char* tag, const char* fmt, ...) {
    static const char names[] = "EWID";
    if (level > 1 && level - 1 > hostsim_verbose) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%c (%s) ", names[level > 3 ? 3 : level], tag);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

void np2port_msgbox(const char* title, const char* msg) {
    hostsim_msgboxes++;
    fprintf(stderr, "hostsim: core message at frame %llu: %s: %s\n", (unsigned long long)hostsim_frame,
            title ? title : "", msg ? msg : "");
}

/* ---- heap: memory the core allocates is zeroed, so that no run depends on what the allocator returns
 * (linked with --wrap=malloc --wrap=realloc; calloc and free are the C library's) */

void* __real_malloc(size_t size);
void* __real_realloc(void* ptr, size_t size);

void* __wrap_malloc(size_t size) {
    void* p = __real_malloc(size);
    if (p) memset(p, 0, malloc_usable_size(p));
    return p;
}

void* __wrap_realloc(void* ptr, size_t size) {
    size_t old = ptr ? malloc_usable_size(ptr) : 0;
    void*  p   = __real_realloc(ptr, size);
    if (p) {
        size_t now = malloc_usable_size(p);
        if (now > old) memset((char*)p + old, 0, now - old);
    }
    return p;
}

/* The replaceable C++ allocation functions (the sound chip emulators are C++), by their i386 symbol
 * names: zeroed as well. */
static void* new_zeroed(size_t size) {
    void* p = calloc(1, size ? size : 1);
    if (!p) abort();
    return p;
}
void* _Znwj(size_t size) {
    return new_zeroed(size);
}
void* _Znaj(size_t size) {
    return new_zeroed(size);
}
void _ZdlPv(void* p) {
    free(p);
}
void _ZdaPv(void* p) {
    free(p);
}
void _ZdlPvj(void* p, size_t size) {
    (void)size;
    free(p);
}
void _ZdaPvj(void* p, size_t size) {
    (void)size;
    free(p);
}

/* ---- time: emulated frames at 56.4 Hz, starting at a fixed date */

#define HOSTSIM_EPOCH 789004800 /* 1995-01-01 12:00:00 UTC, a Sunday */

static uint64_t emulated_ms(void) {
    return hostsim_frame * 10000u / HOSTSIM_FRAMES_PER_10S;
}

UINT32 np2port_get_tick_ms(void) {
    return (UINT32)emulated_ms();
}

BRESULT timemng_gettime(_SYSTIME* st) {
    uint64_t  ms = emulated_ms();
    time_t    t  = (time_t)(HOSTSIM_EPOCH + ms / 1000);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    st->year   = (UINT16)(tmv.tm_year + 1900);
    st->month  = (UINT16)(tmv.tm_mon + 1);
    st->week   = (UINT16)tmv.tm_wday;
    st->day    = (UINT16)tmv.tm_mday;
    st->hour   = (UINT16)tmv.tm_hour;
    st->minute = (UINT16)tmv.tm_min;
    st->second = (UINT16)tmv.tm_sec;
    st->milli  = (UINT16)(ms % 1000);
    return SUCCESS;
}

/* ---- sound critical section and deferred rendering: one thread, nothing to exclude */

volatile int np2port_sound_defer = 0; /* render all sound synchronously (see the file comment) */

void np2port_sndcsec_init(void) {
}
void np2port_sndcsec_term(void) {
}
void np2port_sndcsec_enter(void) {
}
void np2port_sndcsec_leave(void) {
}
void np2port_sndrender_enter(void) {
}
void np2port_sndrender_leave(void) {
}
void np2port_sound_wait(void) {
}

/* ---- task manager */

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
    (void)tick;
    return task_avail;
}

/* ---- mouse and joystick: nothing connected, nothing moves (same idle values as port/np2port.c) */

MOUSEMNGSTAT mousemngstat;

UINT8 mousemng_getstat(SINT16* x, SINT16* y, int clear) {
    (void)clear;
    *x = 0;
    *y = 0;
    return 0xa0;
}
UINT8 mousemng_getabspos(int* x, int* y) {
    *x = 0;
    *y = 0;
    return 0xa0;
}
UINT8 mousemng_getabspospixel(int* x, int* y) {
    return mousemng_getabspos(x, y);
}
void mousemng_reset(void) {
}
void mousemng_setautohidecursor(int a) {
    (void)a;
}
int mousemng_getautohidecursor(void) {
    return 0;
}
void mousemng_updateautohidecursor(void) {
}

UINT8 joymng_getstat(void) {
    return 0xff;
}

/* ---- serial / printer / MIDI ports: the "not connected" device of port/np2port.c */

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
    (void)hdl;
}

/* ---- system manager hooks, drive activity, Super MPU (as port/np2port.c and port/engine.c) */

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
void toolwin_fddaccess(UINT8 drv) {
    (void)drv;
}
void toolwin_hddaccess(UINT8 drv) {
    (void)drv;
}

_SMPU98 smpu98;
REG8 IOINPCALL smpu98_i0(UINT port) {
    (void)port;
    return 0xff;
}
REG8 IOINPCALL smpu98_i2(UINT port) {
    (void)port;
    return 0xff;
}
void IOOUTCALL smpu98_o0(UINT port, REG8 dat) {
    (void)port;
    (void)dat;
}
void IOOUTCALL smpu98_o2(UINT port, REG8 dat) {
    (void)port;
    (void)dat;
}

/* ---- font manager: no host font renderer (the core uses its built-in font) */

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

UINT codecnv_utf8tosjis(char* out, UINT outlen, const char* in, UINT inlen) {
    (void)inlen;
    if (outlen == 0) return 0;
    strncpy(out, in, outlen - 1);
    out[outlen - 1] = '\0';
    return (UINT)strlen(out);
}

/* ---- profiling counters of the device port. The cycle counters have no meaning on the host. */

unsigned long np2prof_draw_cyc;
unsigned long np2prof_snd_cyc[2];
unsigned long np2prof_flips; /* display page switches of the guest (io/gdc.c) */
unsigned long np2prof_insts; /* iterations of the interpreter loop exec_allstep() (ia32/cpu.c, NP2_PROF_INSTS) */
unsigned int  np2prof_cycles(void) {
    return 0;
}
int np2prof_core(void) {
    return 0;
}

/* ---- screen: the core draws into a 640x480 RGB565 surface, as on the device (port/video.c) */

static uint16_t s_surface[HOSTSIM_SURF_W * HOSTSIM_SURF_H];
static int      s_surf_w = 640, s_surf_h = 400;
static SCRNSURF s_scrnsurf;

void scrnmng_initialize(void) {
}
BRESULT scrnmng_create(int width, int height) {
    (void)width;
    (void)height;
    return SUCCESS;
}
void scrnmng_destroy(void) {
}
void scrnmng_setwidth(int posx, int width) {
    (void)posx;
    if (width > HOSTSIM_SURF_W) width = HOSTSIM_SURF_W;
    if (width < 64) width = 64;
    s_surf_w = width;
}
void scrnmng_setheight(int posy, int height) {
    (void)posy;
    if (height > HOSTSIM_SURF_H) height = HOSTSIM_SURF_H;
    if (height < 64) height = 64;
    s_surf_h = height;
}
/* --drawlog: one line per finished draw with the frame it was made in, a checksum of the surface (surf=) and
 * one of what the graphics of the picture are made from, taken when the draw starts (grph=: the planes of the
 * shown page, the scroll registers, the palette). A run with --flipdraw takes its pictures earlier in the
 * frame: surf= then differs from the run without wherever the text changed in between, grph= does not. */
static uint32_t drawlog_crc(const uint8_t* p, size_t n, uint32_t c) {
    static uint32_t tbl[256];
    if (!tbl[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = (v >> 1) ^ ((v & 1) ? 0xedb88320u : 0);
            tbl[i] = v;
        }
    }
    while (n--) c = tbl[(c ^ *p++) & 0xff] ^ (c >> 8);
    return c;
}
extern FILE*    hostsim_drawlog;
static uint32_t s_draw_grph, s_lazy_grph;
static char     s_draw_dbg[96];
static uint32_t drawlog_grph(void) {
    const UINT8* base = mem + (gdcs.disp ? VRAM_STEP : 0);
    const UINT8* para = makegrph_getpara(); /* the slave GDC's parameters the picture is made with */
    uint32_t     c    = 0xffffffffu;
    c                 = drawlog_crc(base + VRAM_B, 0x8000, c);
    c                 = drawlog_crc(base + VRAM_R, 0x8000, c);
    c                 = drawlog_crc(base + VRAM_G, 0x8000, c);
    c                 = drawlog_crc(base + VRAM_E, 0x8000, c);
    c                 = drawlog_crc(para + GDC_SCROLL, 8, c);
    c                 = drawlog_crc(para + GDC_PITCH, 1, c);
    c                 = drawlog_crc(para + GDC_CSRFORM, 1, c);
    c                 = drawlog_crc((const uint8_t*)np2_pal16, sizeof(np2_pal16), c);
    c                 = drawlog_crc(&gdcs.disp, 1, c);
    c                 = drawlog_crc(&gdc.mode1, 1, c);
    if (getenv("DRAWLOG_DEBUG")) {
        uint32_t p = 0xffffffffu, q;
        p = drawlog_crc(base + VRAM_B, 0x8000, p); p = drawlog_crc(base + VRAM_R, 0x8000, p);
        p = drawlog_crc(base + VRAM_G, 0x8000, p); p = drawlog_crc(base + VRAM_E, 0x8000, p);
        q = drawlog_crc((const uint8_t*)np2_pal16, sizeof(np2_pal16), 0xffffffffu);
        snprintf(s_draw_dbg, sizeof(s_draw_dbg), " planes=%08x pal=%08x scroll=%02x%02x%02x%02x%02x%02x%02x%02x disp=%d", p, q,
                 para[GDC_SCROLL], para[GDC_SCROLL + 1], para[GDC_SCROLL + 2], para[GDC_SCROLL + 3],
                 para[GDC_SCROLL + 4], para[GDC_SCROLL + 5], para[GDC_SCROLL + 6], para[GDC_SCROLL + 7], gdcs.disp);
    }
    return c ^ 0xffffffffu;
}

const SCRNSURF* scrnmng_surflock(void) {
    if (hostsim_drawlog) s_draw_grph = drawlog_grph();
    s_scrnsurf.ptr    = (UINT8*)s_surface;
    s_scrnsurf.xalign = 2;
    s_scrnsurf.yalign = HOSTSIM_SURF_W * 2;
    s_scrnsurf.width  = s_surf_w;
    s_scrnsurf.height = s_surf_h;
    s_scrnsurf.bpp    = 16;
    s_scrnsurf.extend = 0;
    return &s_scrnsurf;
}
void            np2port_sdraw_wait(void);
static uint64_t s_draw_frame;
static bool     s_draw_late;
void scrnmng_surfunlock(const SCRNSURF* surf) {
    (void)surf;
    if (hostsim_drawlog) {
        uint32_t c = 0xffffffffu;
        for (int y = 0; y < s_surf_h; y++) {
            c = drawlog_crc((const uint8_t*)(s_surface + (size_t)y * HOSTSIM_SURF_W), (size_t)s_surf_w * 2, c);
        }
        fprintf(hostsim_drawlog, "draw frame=%llu size=%dx%d surf=%08x grph=%08x%s\n",
                (unsigned long long)(s_draw_late ? s_draw_frame : hostsim_frame), s_surf_w, s_surf_h, c ^ 0xffffffffu,
                s_draw_late ? s_lazy_grph : s_draw_grph, s_draw_dbg);
    }
}
RGB16 scrnmng_makepal16(RGB32 pal32) {
    return (RGB16)(((pal32.p.r & 0xf8) << 8) | ((pal32.p.g & 0xfc) << 3) | (pal32.p.b >> 3));
}

const uint16_t* hostsim_surface(int* width, int* height) {
    if (width) *width = s_surf_w;
    if (height) *height = s_surf_h;
    return s_surface;
}

/* asynchronous screen conversion (NP2_ASYNC_SDRAW): there is no worker, the core converts synchronously.
 * With --lazydraw there is a "worker" that runs every job as late as the core allows: when the core waits
 * for it (np2port_sdraw_wait) or hands it the next job. Whatever the job reads must therefore still be
 * what it was when the job was made; --drawlog shows it (the surface after every draw). */
int      hostsim_lazydraw;
FILE*    hostsim_drawlog;
uint64_t hostsim_lazy_jobs, hostsim_lazy_live;
static struct {
    void (*fn)(void* sdraw, int maxy);
    uint8_t     job[4096] __attribute__((aligned(16)));
    int         maxy;
    const void* surf;
    bool        pending;
    uint64_t    frame;
} s_lazy;

bool np2port_sdraw_submit(void (*fn)(void* sdraw, int maxy), const void* sdraw, size_t size, int maxy,
                          const void* surf) {
    if (!hostsim_lazydraw || size > sizeof(s_lazy.job)) return false;
    np2port_sdraw_wait(); /* as the device: the previous job is done before the worker takes the next */
    memcpy(s_lazy.job, sdraw, size);
    s_lazy.fn      = fn;
    s_lazy.maxy    = maxy;
    s_lazy.surf    = surf;
    s_lazy.frame   = hostsim_frame;
    s_lazy_grph    = s_draw_grph;
    s_lazy.pending = true;
    hostsim_lazy_jobs++;
    {
        extern UINT8 scrndraw_live; /* np21w/vram/scrndraw.c: the job reads the planes of a page in place */
        if (scrndraw_live) hostsim_lazy_live++;
    }
    return true;
}
volatile int np2port_debug_sdraw; /* device measurement switch (port/video.c); always 0 here */
/* the device takes the picture of a program that flips pages at the flip (np21w/pccore.c); here only with
 * --flipdraw, so that scr= of the reference runs stays what it was */
volatile int np2port_debug_flipdraw;
unsigned int np2port_flipstat[4]; /* np21w/pccore.c: pictures at a flip, frames drawn again, flips not drawn, waits in vain */

/* band buffers of the fused screen conversion: the device copies them to the surface by DMA; here the
 * same two buffers in turn, copied at once */
static uint8_t  s_band[2][16 * HOSTSIM_SURF_W * 2] __attribute__((aligned(64)));
static unsigned s_band_next;
UINT8* np2port_sdraw_band_get(UINT* bytes) {
    *bytes = (UINT)sizeof(s_band[0]);
    return s_band[s_band_next];
}
void np2port_sdraw_band_put(void* dst, const UINT8* band, UINT bytes) {
    if (!bytes) return;
    memcpy(dst, band, bytes);
    memset((void*)band, 0xa5, bytes); /* nothing may rely on what a band held before */
    s_band_next ^= 1;
}
void np2port_sdraw_band_flush(void) {
}

void np2port_sdraw_wait(void) {
    if (!s_lazy.pending) return;
    s_lazy.pending = false;
    s_lazy.fn(s_lazy.job, s_lazy.maxy);
    s_draw_frame = s_lazy.frame;
    s_draw_late  = true;
    scrnmng_surfunlock((const SCRNSURF*)s_lazy.surf);
    s_draw_late = false;
}

/* frontend calls of port/cfg.c */
void video_invalidate(void) {
}
void audio_set_volume(int percent) {
    (void)percent;
}

/* ---- sound: same chunk size as port/audio.c; the stream is pulled by hostsim_audio_frame() */

#define MAX_CHUNK 4096 /* frames */

static UINT  s_samples; /* frames per chunk */
static UINT  s_rate;
static bool  s_playing;
static FILE* s_wav;
static uint32_t s_wav_frames;
uint32_t     hostsim_audio_acc;

void soundmng_initialize(void) {
}
void soundmng_deinitialize(void) {
}
UINT soundmng_create(UINT rate, UINT ms) {
    UINT s       = rate * ms / (2 * 1000);
    UINT samples = 256;
    while (s > samples && samples < MAX_CHUNK) {
        samples <<= 1;
    }
    s_rate    = rate;
    s_samples = samples;
    return samples;
}
void soundmng_destroy(void) {
    s_playing = false;
    s_samples = 0;
}
void soundmng_play(void) {
    s_playing = true;
}
void soundmng_stop(void) {
    s_playing = false;
}
int np2port_sound_playing(void) {
    return s_playing;
}

static void put_le(uint8_t* p, uint32_t v, int bytes) {
    for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void wav_header(FILE* f, uint32_t rate, uint32_t frames) {
    uint8_t h[44];
    memcpy(h, "RIFF", 4);
    put_le(h + 4, 36 + frames * 4, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    put_le(h + 16, 16, 4);
    put_le(h + 20, 1, 2); /* PCM */
    put_le(h + 22, 2, 2); /* stereo */
    put_le(h + 24, rate, 4);
    put_le(h + 28, rate * 4, 4);
    put_le(h + 32, 4, 2);
    put_le(h + 34, 16, 2);
    memcpy(h + 36, "data", 4);
    put_le(h + 40, frames * 4, 4);
    fwrite(h, 1, sizeof(h), f);
}

bool hostsim_audio_wav_open(const char* path) {
    s_wav = fopen(path, "wb");
    if (!s_wav) return false;
    s_wav_frames = 0;
    wav_header(s_wav, 22050, 0); /* rewritten on close */
    return true;
}

void hostsim_audio_wav_close(void) {
    if (!s_wav) return;
    fseek(s_wav, 0, SEEK_SET);
    wav_header(s_wav, s_rate ? s_rate : 22050, s_wav_frames);
    fclose(s_wav);
    s_wav = NULL;
}

/* One emulated frame of audio output at 56.4 Hz: rate / 56.4 frames. The device's audio task takes one
 * chunk of s_samples frames from the core whenever the codec has played the previous one; this does the
 * same against emulated time (100% speed, no underruns). */
void hostsim_audio_frame(void) {
    if (!s_playing || s_samples == 0 || s_rate == 0) return;
    hostsim_audio_acc += s_rate * 10;
    const uint32_t chunk = s_samples * HOSTSIM_FRAMES_PER_10S;
    while (hostsim_audio_acc >= chunk) {
        hostsim_audio_acc -= chunk;
        const SINT32* pcm = sound_pcmlock();
        if (pcm == NULL) continue;
        if (s_wav) {
            static uint8_t out[MAX_CHUNK * 4];
            for (UINT i = 0; i < s_samples * 2; i++) {
                SINT32 v = pcm[i];
                if (v > 32767) v = 32767;
                if (v < -32768) v = -32768;
                put_le(out + i * 2, (uint32_t)v, 2);
            }
            fwrite(out, 4, s_samples, s_wav);
            s_wav_frames += s_samples;
        }
        sound_pcmunlock(pcm);
    }
}
