/*
 * video.c - display pipeline of the Tanmatsu PC-9801 emulator.
 *
 *  emulator task (core 1)                presenter task (core 0)
 *  scrndraw -> 640x400 RGB565 surface -> PPA rotate (+scale) into the back framebuffer -> flip
 *
 * The ST7701 panel is 480x800 portrait; the device is used in landscape (pax PAX_O_ROT_CW, i.e. a
 * logical (x, y) maps to framebuffer column 479 - y, row x). The PPA rotates the emulator picture by
 * 270 degrees counter-clockwise which is exactly that mapping.
 *
 * Two DPI framebuffers are used (double buffering). The GUI draws into its own PSRAM buffer which is
 * copied into the back framebuffer when presented.
 */
#include "compiler.h"
#include <math.h>
#include <sys/stat.h>
#include "scrnmng.h"
#include "np2emu.h"
#include "np2port.h"
#include "bsp/display.h"
#include "driver/ppa.h"
#include "esp_async_memcpy.h"
#include "esp_attr.h"
#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "pax_fonts.h"
#include "pax_gfx.h"
#include "pax_text.h"

static const char* TAG = "video";

#define LOGICAL_W 800
#define LOGICAL_H 480
#define FB_W      480 /* physical framebuffer width (portrait) */
#define FB_H      800
#define SURF_W    640
#define SURF_H    480

#define NOTIFY_FRAME      (1 << 0)
#define NOTIFY_INVALIDATE (1 << 1)
#define NOTIFY_STATUS     (1 << 2)
#define NOTIFY_GUI        (1 << 3)

static esp_lcd_panel_handle_t s_panel;
static uint16_t*              s_fb[2];
static int                    s_front; /* index of the framebuffer being scanned out */
static size_t                 s_fb_size;
static ppa_client_handle_t    s_ppa;
static TaskHandle_t           s_task;
static SemaphoreHandle_t      s_lock; /* protects framebuffer access between presenter and GUI */

/* emulator surface */
static uint16_t*    s_surface;
static volatile int s_surf_w = 640, s_surf_h = 400;
static SCRNSURF     s_scrnsurf;

/* state */
static volatile bool s_gui_active;
static uint16_t*     s_gui_buf;
static pax_buf_t     s_gui_pax;
static bool          s_gui_pax_init;
static uint8_t       s_border_dirty = 3; /* bit per framebuffer: borders/status need redraw */
static pax_buf_t     s_fb_pax[2];
static char          s_toast[96];
static int64_t       s_toast_until;
static char          s_status_last[2][160];
static volatile int  s_scale_mode = -1;
static volatile bool s_show_status = true;

/* ------------------------------------------------------------------------------------------------
 * scrnmng (called by the emulator core)
 * --------------------------------------------------------------------------------------------- */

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
    if (width > SURF_W) width = SURF_W;
    if (width < 64) width = 64;
    if (width != s_surf_w) {
        s_surf_w = width;
        video_invalidate();
    }
}

void scrnmng_setheight(int posy, int height) {
    (void)posy;
    if (height > SURF_H) height = SURF_H;
    if (height < 64) height = 64;
    if (height != s_surf_h) {
        s_surf_h = height;
        video_invalidate();
    }
}

const SCRNSURF* scrnmng_surflock(void) {
    s_scrnsurf.ptr    = (UINT8*)s_surface;
    s_scrnsurf.xalign = 2;
    s_scrnsurf.yalign = SURF_W * 2;
    s_scrnsurf.width  = s_surf_w;
    s_scrnsurf.height = s_surf_h;
    s_scrnsurf.bpp    = 16;
    s_scrnsurf.extend = 0;
    return &s_scrnsurf;
}

void scrnmng_surfunlock(const SCRNSURF* surf) {
    (void)surf;
    video_emu_frame_ready();
}

RGB16 scrnmng_makepal16(RGB32 pal32) {
    return (RGB16)(((pal32.p.r & 0xf8) << 8) | ((pal32.p.g & 0xfc) << 3) | (pal32.p.b >> 3));
}

void video_emu_frame_ready(void) {
    if (s_task) xTaskNotify(s_task, NOTIFY_FRAME, eSetBits);
}

uint16_t* video_emu_surface(int* pitch_pixels, int* width, int* height) {
    if (pitch_pixels) *pitch_pixels = SURF_W;
    if (width) *width = s_surf_w;
    if (height) *height = s_surf_h;
    return s_surface;
}

void video_emu_set_size(int width, int height) {
    scrnmng_setwidth(0, width);
    scrnmng_setheight(0, height);
}

/* ------------------------------------------------------------------------------------------------
 * geometry
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    int   x, y, w, h; /* logical (landscape) destination rectangle */
    float sx, sy;     /* PPA scale factors */
} emu_rect_t;

#define STATUS_BAR_H 20

static emu_rect_t compute_rect(int mode, int sw, int sh) {
    emu_rect_t r;
    float      sx = 1.0f, sy = 1.0f;
    /* in "fit" mode leave room for the status bar below the picture when it is enabled */
    int avail_h = (mode == VIDEO_SCALE_FIT && s_show_status) ? LOGICAL_H - STATUS_BAR_H : LOGICAL_H;
    if (mode == VIDEO_SCALE_FIT || mode == VIDEO_SCALE_FULL) {
        /* largest 1/16 step that fits (PPA scale resolution is 1/16) */
        int ky = (avail_h * 16) / sh;
        int kx = (LOGICAL_W * 16) / sw;
        if (mode == VIDEO_SCALE_FIT) {
            int k = kx < ky ? kx : ky;
            sx = sy = k / 16.0f;
        } else {
            sx = kx / 16.0f;
            sy = ky / 16.0f;
        }
        if (sx < 1.0f) sx = 1.0f;
        if (sy < 1.0f) sy = 1.0f;
    }
    r.sx = sx;
    r.sy = sy;
    r.w  = (int)(sw * sx);
    r.h  = (int)(sh * sy);
    if (r.w > LOGICAL_W) r.w = LOGICAL_W;
    if (r.h > LOGICAL_H) r.h = LOGICAL_H;
    r.x = (LOGICAL_W - r.w) / 2;
    r.y = r.h <= avail_h ? (avail_h - r.h) / 2 : (LOGICAL_H - r.h) / 2;
    return r;
}

/* ------------------------------------------------------------------------------------------------
 * status bar
 * --------------------------------------------------------------------------------------------- */

static void status_text(char* left, size_t llen, char* right, size_t rlen) {
    emu_stats_t st;
    emu_get_stats(&st);
    char        f1[40], f2[40];
    const char* p1 = emu_fdd_path(0);
    const char* p2 = emu_fdd_path(1);
    const char* n1 = strrchr(p1, '/');
    const char* n2 = strrchr(p2, '/');
    snprintf(f1, sizeof(f1), "%s", p1[0] ? (n1 ? n1 + 1 : p1) : "-");
    snprintf(f2, sizeof(f2), "%s", p2[0] ? (n2 ? n2 + 1 : p2) : "-");
    snprintf(left, llen, "FD1%s %.28s   FD2%s %.28s", (st.fdd_access & 1) ? "*" : ":", f1,
             (st.fdd_access & 2) ? "*" : ":", f2);
    if (!emu_is_running()) {
        snprintf(right, rlen, "PAUSED");
    } else {
        snprintf(right, rlen, "%s%3d%% %2dfps", st.hdd_access ? "HDD  " : "", (int)(st.speed_percent + 0.5f),
                 (int)(st.fps_drawn + 0.5f));
    }
}

static void draw_status(int fbi, const emu_rect_t* r, bool force) {
    pax_buf_t* pb = &s_fb_pax[fbi];
    char       left[96], right[48], combined[160];
    int64_t    now = esp_timer_get_time();
    bool       toast = now < s_toast_until;
    if (toast) {
        snprintf(left, sizeof(left), "%s", s_toast);
        right[0] = '\0';
    } else if (s_show_status) {
        status_text(left, sizeof(left), right, sizeof(right));
    } else {
        left[0]  = '\0';
        right[0] = '\0';
    }
    snprintf(combined, sizeof(combined), "%s|%s|%d", left, right, r->y);
    if (!force && strcmp(combined, s_status_last[fbi]) == 0) return;
    snprintf(s_status_last[fbi], sizeof(s_status_last[fbi]), "%s", combined);

    /* status line lives in the bottom border when there is room, otherwise it overlays the picture */
    int bar_h = STATUS_BAR_H;
    int bar_y = LOGICAL_H - bar_h;
    if (r->y + r->h <= bar_y) {
        pax_simple_rect(pb, 0xFF000000, 0, bar_y, LOGICAL_W, bar_h);
    } else if (toast) {
        pax_simple_rect(pb, 0xC0000000, 0, bar_y, LOGICAL_W, bar_h);
    } else {
        return; /* no room and nothing important to say */
    }
    if (left[0]) pax_draw_text(pb, toast ? 0xFFFFFF60 : 0xFFB0B0B0, pax_font_sky_mono, 16, 8, bar_y + 2, left);
    if (right[0]) {
        pax_vec2f dims = pax_text_size(pax_font_sky_mono, 16, right);
        pax_draw_text(pb, 0xFFB0B0B0, pax_font_sky_mono, 16, LOGICAL_W - 8 - dims.x, bar_y + 2, right);
    }
    /* the bottom logical rows are the leftmost physical columns: write back all rows (cheap enough) */
    esp_cache_msync(s_fb[fbi], s_fb_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

/* ------------------------------------------------------------------------------------------------
 * presenter
 * --------------------------------------------------------------------------------------------- */

static void flip_to(int fbi) {
    /* draw_bitmap on a framebuffer address only writes back the given rows and switches the
       scan-out buffer at the next refresh */
    int64_t t = esp_timer_get_time();
    esp_lcd_panel_draw_bitmap(s_panel, 0, 0, FB_W, 1, s_fb[fbi]);
    t = esp_timer_get_time() - t;
    if (t > 200000) ESP_LOGW(TAG, "slow flip: %lld us", t);
    s_front = fbi;
}

/* debug switch (console "dbg present 0"): skip presenting emulator frames, to measure their cost */
volatile int video_debug_skip_present;
volatile int np2port_debug_sdraw; /* measurement switch of the screen conversion job (scrndraw.c) */
/* The picture of a program that flips pages is taken at the flip (np21w/pccore.c). Console "dbg flipdraw 0":
 * at the start of the display period, as np2 does. */
volatile int np2port_debug_flipdraw = 1;
unsigned int np2port_flipstat[4]; /* see np21w/pccore.c; console "dbg flipdraw" prints them */

static void present_emu(bool invalidate) {
    if (video_debug_skip_present) return;
    int        back  = s_front ^ 1;
    int        mode  = s_scale_mode;
    int        sw    = s_surf_w;
    int        sh    = s_surf_h;
    emu_rect_t r     = compute_rect(mode, sw, sh);
    static emu_rect_t last_rect[2];

    if (invalidate) {
        s_border_dirty = 3;
    }
    if (memcmp(&last_rect[back], &r, sizeof(r)) != 0) {
        s_border_dirty |= 1 << back;
        last_rect[back] = r;
    }
    if (s_border_dirty & (1 << back)) {
        /* clear everything outside the picture (cheap: borders only) */
        memset(s_fb[back], 0, s_fb_size);
        esp_cache_msync(s_fb[back], s_fb_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        s_border_dirty &= ~(1 << back);
        s_status_last[back][0] = '\0';
    }
    draw_status(back, &r, false);

    ppa_srm_oper_config_t op = {
        .in =
            {
                .buffer         = s_surface,
                .pic_w          = SURF_W,
                .pic_h          = SURF_H,
                .block_w        = (uint32_t)sw,
                .block_h        = (uint32_t)sh,
                .block_offset_x = 0,
                .block_offset_y = 0,
                .srm_cm         = PPA_SRM_COLOR_MODE_RGB565,
            },
        .out =
            {
                .buffer         = s_fb[back],
                .buffer_size    = s_fb_size,
                .pic_w          = FB_W,
                .pic_h          = FB_H,
                .block_offset_x = (uint32_t)(FB_W - r.y - r.h),
                .block_offset_y = (uint32_t)r.x,
                .srm_cm         = PPA_SRM_COLOR_MODE_RGB565,
            },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_270,
        .scale_x        = r.sx,
        .scale_y        = r.sy,
        .mirror_x       = false,
        .mirror_y       = false,
        .rgb_swap       = false,
        .byte_swap      = false,
        .mode           = PPA_TRANS_MODE_BLOCKING,
    };
    int64_t   t_ppa = esp_timer_get_time();
    esp_err_t res = ppa_do_scale_rotate_mirror(s_ppa, &op);
    t_ppa = esp_timer_get_time() - t_ppa;
    if (t_ppa > 200000) ESP_LOGW(TAG, "slow PPA: %lld us (mode %d, %dx%d -> %dx%d)", t_ppa, mode, sw, sh, r.w, r.h);
    if (res != ESP_OK) {
        static int errs;
        if (errs++ < 5) ESP_LOGE(TAG, "PPA SRM failed: %s", esp_err_to_name(res));
        return;
    }
    flip_to(back);
}

static void present_gui(void) {
    int back = s_front ^ 1;
    memcpy(s_fb[back], s_gui_buf, s_fb_size);
    esp_cache_msync(s_fb[back], s_fb_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    flip_to(back);
    s_border_dirty = 3;
}

static void presenter_task(void* arg) {
    (void)arg;
    int64_t last_status = 0;
    for (;;) {
        uint32_t bits = 0;
        xTaskNotifyWait(0, UINT32_MAX, &bits, pdMS_TO_TICKS(250));
        int mode = cfg_get("scale");
        if (mode != s_scale_mode) {
            s_scale_mode = mode;
            bits |= NOTIFY_INVALIDATE;
        }
        s_show_status = cfg_get("status") != 0;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        int64_t t_lock = esp_timer_get_time();
        if (s_gui_active) {
            if (bits & NOTIFY_GUI) present_gui();
        } else {
            int64_t now = esp_timer_get_time();
            bool    status_due = (now - last_status) > 500000;
            if ((bits & (NOTIFY_FRAME | NOTIFY_INVALIDATE)) || status_due) {
                present_emu((bits & NOTIFY_INVALIDATE) != 0);
                if (status_due) last_status = now;
            }
        }
        t_lock = esp_timer_get_time() - t_lock;
        if (t_lock > 200000) ESP_LOGW(TAG, "presenter held the display lock for %lld us", t_lock);
        xSemaphoreGive(s_lock);
    }
}

/* ------------------------------------------------------------------------------------------------
 * public API
 * --------------------------------------------------------------------------------------------- */

esp_err_t video_init(void) {
    size_t                     h_res = 0, v_res = 0;
    bsp_display_color_format_t fmt;
    esp_err_t                  res = bsp_display_get_parameters(&h_res, &v_res, &fmt, NULL);
    if (res != ESP_OK) return res;
    if (h_res != FB_W || v_res != FB_H || fmt != BSP_DISPLAY_COLOR_FORMAT_16_565RGB) {
        ESP_LOGE(TAG, "unexpected display %ux%u fmt %d", (unsigned)h_res, (unsigned)v_res, fmt);
        return ESP_ERR_NOT_SUPPORTED;
    }
    res = bsp_display_get_panel(&s_panel);
    if (res != ESP_OK) return res;
    s_fb_size = FB_W * FB_H * 2;
    /* note: bsp_display_get_framebuffer_n() passes the index as the buffer count, query the panel directly */
    void* fbs[2] = {NULL, NULL};
    res          = esp_lcd_dpi_panel_get_frame_buffer(s_panel, 2, &fbs[0], &fbs[1]);
    if (res != ESP_OK || fbs[0] == NULL || fbs[1] == NULL) {
        ESP_LOGE(TAG, "need 2 framebuffers (%s)", esp_err_to_name(res));
        return ESP_ERR_INVALID_STATE;
    }
    for (int i = 0; i < 2; i++) {
        void* p = fbs[i];
        s_fb[i] = (uint16_t*)p;
        memset(s_fb[i], 0, s_fb_size);
        esp_cache_msync(s_fb[i], s_fb_size, ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        pax_buf_init(&s_fb_pax[i], s_fb[i], FB_W, FB_H, PAX_BUF_16_565RGB);
        pax_buf_reversed(&s_fb_pax[i], false);
        pax_buf_set_orientation(&s_fb_pax[i], PAX_O_ROT_CW);
    }
    s_front = 0;
    flip_to(0);

    s_surface = heap_caps_aligned_calloc(64, SURF_W * SURF_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    s_gui_buf = heap_caps_aligned_calloc(64, FB_W * FB_H, sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (!s_surface || !s_gui_buf) return ESP_ERR_NO_MEM;

    ppa_client_config_t ppa_cfg = {
        .oper_type             = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
    };
    res = ppa_register_client(&ppa_cfg, &s_ppa);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "PPA client: %s", esp_err_to_name(res));
        return res;
    }
    s_lock = xSemaphoreCreateMutex();
    if (xTaskCreatePinnedToCore(presenter_task, "present", 6144, NULL, 6, &s_task, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    res = np2port_sdraw_start();
    if (res != ESP_OK) return res;
    return ESP_OK;
}

pax_buf_t* video_gui_begin(bool keep_background) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_gui_active = true;
    if (keep_background) {
        memcpy(s_gui_buf, s_fb[s_front], s_fb_size);
    } else {
        memset(s_gui_buf, 0, s_fb_size);
    }
    if (!s_gui_pax_init) {
        pax_buf_init(&s_gui_pax, s_gui_buf, FB_W, FB_H, PAX_BUF_16_565RGB);
        pax_buf_reversed(&s_gui_pax, false);
        pax_buf_set_orientation(&s_gui_pax, PAX_O_ROT_CW);
        s_gui_pax_init = true;
    }
    xSemaphoreGive(s_lock);
    return &s_gui_pax;
}

void video_gui_present(void) {
    if (!s_gui_active) return;
    /* synchronous: copy and flip in the caller's context so the GUI sees its frame on screen */
    xSemaphoreTake(s_lock, portMAX_DELAY);
    present_gui();
    xSemaphoreGive(s_lock);
}

void video_gui_end(void) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_gui_active   = false;
    s_border_dirty = 3;
    xSemaphoreGive(s_lock);
    video_invalidate();
}

void video_invalidate(void) {
    if (s_task) xTaskNotify(s_task, NOTIFY_INVALIDATE, eSetBits);
}

void video_toast(const char* message, uint32_t duration_ms) {
    snprintf(s_toast, sizeof(s_toast), "%s", message);
    s_toast_until = esp_timer_get_time() + (int64_t)duration_ms * 1000;
    if (s_task) xTaskNotify(s_task, NOTIFY_STATUS, eSetBits);
}

void video_read_screen(void (*row_cb)(int y, const uint16_t* row, int width, void* ctx), void* ctx) {
    static uint16_t line[LOGICAL_W];
    int64_t         t = esp_timer_get_time();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    t = esp_timer_get_time() - t;
    if (t > 200000) ESP_LOGW(TAG, "video_read_screen waited %lld us for the display lock", t);
    const uint16_t* fb = s_fb[s_front];
    /* the framebuffer may be cached in a dirty state: invalidate is not needed (CPU view is coherent),
       PPA output was invalidated by the driver */
    for (int y = 0; y < LOGICAL_H; y++) {
        int col = FB_W - 1 - y;
        for (int x = 0; x < LOGICAL_W; x++) {
            line[x] = fb[x * FB_W + col];
        }
        row_cb(y, line, LOGICAL_W, ctx);
    }
    xSemaphoreGive(s_lock);
}

esp_err_t video_screenshot(const char* path) {
    int w = s_surf_w, h = s_surf_h;
    FILE* f = fopen(path, "wb");
    if (!f) return ESP_FAIL;
    uint32_t row_bytes = (uint32_t)w * 3;
    uint32_t pad       = (4 - (row_bytes & 3)) & 3;
    uint32_t data_size = (row_bytes + pad) * (uint32_t)h;
    uint8_t  hdr[54]   = {'B', 'M'};
    uint32_t file_size = 54 + data_size;
    memcpy(hdr + 2, &file_size, 4);
    uint32_t v = 54;
    memcpy(hdr + 10, &v, 4);
    v = 40;
    memcpy(hdr + 14, &v, 4);
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    uint16_t planes = 1, bpp = 24;
    memcpy(hdr + 26, &planes, 2);
    memcpy(hdr + 28, &bpp, 2);
    memcpy(hdr + 34, &data_size, 4);
    fwrite(hdr, 1, sizeof(hdr), f);
    uint8_t* row = malloc(row_bytes + pad);
    if (!row) {
        fclose(f);
        return ESP_ERR_NO_MEM;
    }
    memset(row, 0, row_bytes + pad);
    for (int y = h - 1; y >= 0; y--) {
        const uint16_t* src = s_surface + y * SURF_W;
        for (int x = 0; x < w; x++) {
            uint16_t p     = src[x];
            row[x * 3 + 0] = (uint8_t)((p & 0x1f) << 3);
            row[x * 3 + 1] = (uint8_t)(((p >> 5) & 0x3f) << 2);
            row[x * 3 + 2] = (uint8_t)(((p >> 11) & 0x1f) << 3);
        }
        fwrite(row, 1, row_bytes + pad, f);
    }
    free(row);
    fclose(f);
    return ESP_OK;
}

/* ------------------------------------------------------------------------------------------------
 * Asynchronous screen rendering: the emulator core (CPU 1) decides which lines changed and hands the
 * conversion of the 8-bit text/graphics planes to the RGB565 surface (np2 "sdraw" functions, limited by
 * PSRAM bandwidth) to this worker on CPU 0, so that it overlaps with the emulation of the next frame.
 * The core waits for the worker (np2port_sdraw_wait) before it modifies the planes or the palette again.
 * --------------------------------------------------------------------------------------------- */

static TaskHandle_t      s_sdraw_task;
static SemaphoreHandle_t s_sdraw_idle; /* available while no conversion job is pending or running */
static np2port_sdrawfn_t s_sdraw_fn;
static int               s_sdraw_maxy;
static const void*       s_sdraw_surf;
static uint8_t           s_sdraw_job[1536] __attribute__((aligned(8)));

static void sdraw_task(void* arg) {
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        s_sdraw_fn(s_sdraw_job, s_sdraw_maxy);
        scrnmng_surfunlock(s_sdraw_surf);
        xSemaphoreGive(s_sdraw_idle);
    }
}

bool np2port_sdraw_submit(np2port_sdrawfn_t fn, const void* sdraw, size_t size, int maxy, const void* surf) {
    if (!s_sdraw_task || size > sizeof(s_sdraw_job)) return false;
    xSemaphoreTake(s_sdraw_idle, portMAX_DELAY); /* the previous job is done: the worker is ours */
    memcpy(s_sdraw_job, sdraw, size);
    s_sdraw_fn   = fn;
    s_sdraw_maxy = maxy;
    s_sdraw_surf = surf;
    xTaskNotifyGive(s_sdraw_task);
    return true;
}

void np2port_sdraw_wait(void) {
    if (!s_sdraw_idle) return;
    xSemaphoreTake(s_sdraw_idle, portMAX_DELAY);
    xSemaphoreGive(s_sdraw_idle);
}

/* Band buffers of the fused screen conversion (np21w/vram/scrndraw.c): the worker renders some lines into
 * a buffer in internal RAM and the AXI DMA copies them to the surface in the PSRAM. Written with the CPU,
 * every 64 bytes of the surface are first read from the PSRAM into the L2 cache, which both cores share
 * for code and data, and written back later: half a megabyte per frame that pushes the emulator's own
 * data out. The DMA goes around the caches (the driver drops the cache lines of the destination first).
 * Two buffers, used in turn, so that the next band is rendered while the last one is copied. */
#define BAND_COUNT 2
static uint8_t*              s_band[BAND_COUNT];
static size_t                s_band_bytes;
static SemaphoreHandle_t     s_band_free; /* counts the buffers that are not being copied */
static async_memcpy_handle_t s_band_mcp;
static unsigned              s_band_next;
volatile int                 np2port_debug_band = 1; /* console "dbg band 0": no band buffers (CPU writes) */

static bool IRAM_ATTR band_copied(async_memcpy_handle_t mcp, async_memcpy_event_t* event, void* arg) {
    (void)mcp;
    (void)event;
    (void)arg;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_band_free, &woken);
    return woken == pdTRUE;
}

UINT8* np2port_sdraw_band_get(UINT* bytes) {
    if (!s_band_mcp || !np2port_debug_band) return NULL;
    xSemaphoreTake(s_band_free, portMAX_DELAY);
    *bytes = (UINT)s_band_bytes;
    return s_band[s_band_next];
}

void np2port_sdraw_band_put(void* dst, const UINT8* band, UINT bytes) {
    if (bytes) {
        /* copies end in the order they were started, so the buffer after this one is the next to be free */
        s_band_next = (s_band_next + 1) % BAND_COUNT;
        if (esp_async_memcpy(s_band_mcp, dst, (void*)band, bytes, band_copied, NULL) == ESP_OK) return;
        memcpy(dst, band, bytes); /* not expected: the surface and the bands are aligned for the DMA */
    }
    xSemaphoreGive(s_band_free);
}

void np2port_sdraw_band_flush(void) {
    if (!s_band_mcp) return;
    for (int i = 0; i < BAND_COUNT; i++) xSemaphoreTake(s_band_free, portMAX_DELAY);
    for (int i = 0; i < BAND_COUNT; i++) xSemaphoreGive(s_band_free);
}

static void band_start(void) {
    async_memcpy_config_t cfg = ASYNC_MEMCPY_DEFAULT_CONFIG();
    cfg.backlog               = BAND_COUNT + 2;
    cfg.dma_burst_size        = 64;
    s_band_free               = xSemaphoreCreateCounting(BAND_COUNT, BAND_COUNT);
    if (!s_band_free) return;
    /* 16 lines of the surface each, 8 if internal RAM is short */
    for (size_t lines = 16; lines >= 8 && !s_band[0]; lines /= 2) {
        s_band_bytes = lines * SURF_W * sizeof(uint16_t);
        for (int i = 0; i < BAND_COUNT; i++) {
            s_band[i] = heap_caps_aligned_calloc(64, 1, s_band_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
        }
        if (!s_band[BAND_COUNT - 1]) {
            for (int i = 0; i < BAND_COUNT; i++) {
                heap_caps_free(s_band[i]);
                s_band[i] = NULL;
            }
        }
    }
    if (!s_band[0]) {
        ESP_LOGW(TAG, "no internal RAM for the screen band buffers: the surface is written with the CPU");
        return;
    }
    esp_err_t res = esp_async_memcpy_install_gdma_axi(&cfg, &s_band_mcp);
    if (res != ESP_OK) {
        ESP_LOGW(TAG, "no DMA channel for the screen band buffers (%s)", esp_err_to_name(res));
        s_band_mcp = NULL;
        return;
    }
    ESP_LOGI(TAG, "screen band buffers: %d x %u bytes", BAND_COUNT, (unsigned)s_band_bytes);
}

esp_err_t np2port_sdraw_start(void) {
    s_sdraw_idle = xSemaphoreCreateBinary();
    if (!s_sdraw_idle) return ESP_ERR_NO_MEM;
    xSemaphoreGive(s_sdraw_idle);
    if (xTaskCreatePinnedToCore(sdraw_task, "sdraw", 3072, NULL, 7, &s_sdraw_task, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    band_start();
    return ESP_OK;
}
