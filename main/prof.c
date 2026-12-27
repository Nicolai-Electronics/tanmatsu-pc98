/*
 * prof.c - statistical profiler: a hardware timer interrupt on one CPU core (normally core 1, the
 * emulator core) records the interrupted program counter (mepc). The samples are written to a file and symbolized on the host.
 */
#include "prof.h"
#include <stdio.h>
#include "driver/gptimer.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "riscv/csr.h"
#include "np2emu.h"

static const char* TAG = "prof";

static uint32_t*         s_buf;
static uint32_t*         s_gbuf; /* guest samples: pairs of (linear PC, code segment and mode) */
static volatile uint32_t s_count;
static uint32_t          s_max;
static gptimer_handle_t  s_timer;
static SemaphoreHandle_t s_done;
static esp_err_t         s_setup_err;
static uint32_t          s_hz;

static bool IRAM_ATTR on_alarm(gptimer_handle_t timer, const gptimer_alarm_event_data_t* edata, void* ctx) {
    (void)timer;
    (void)edata;
    (void)ctx;
    uint32_t n = s_count;
    if (n < s_max) {
        s_buf[n] = (uint32_t)RV_READ_CSR(mepc);
        if (s_gbuf) {
            s_gbuf[2 * n]     = emu_dbg(EMU_DBG_GUEST_PC, 0);
            s_gbuf[2 * n + 1] = emu_dbg(EMU_DBG_GUEST_CS, 0);
        }
        s_count = n + 1;
    }
    return false;
}

/* the timer interrupt is allocated on the core that enables the timer: do that from the sampled core */
static void setup_task(void* arg) {
    (void)arg;
    gptimer_config_t cfg = {
        .clk_src       = GPTIMER_CLK_SRC_DEFAULT,
        .direction     = GPTIMER_COUNT_UP,
        .resolution_hz = 1000000,
    };
    esp_err_t res = gptimer_new_timer(&cfg, &s_timer);
    if (res == ESP_OK) {
        gptimer_event_callbacks_t cbs = {.on_alarm = on_alarm};
        res                           = gptimer_register_event_callbacks(s_timer, &cbs, NULL);
    }
    if (res == ESP_OK) res = gptimer_enable(s_timer);
    if (res == ESP_OK) {
        gptimer_alarm_config_t alarm = {
            .alarm_count                = 1000000 / s_hz,
            .reload_count               = 0,
            .flags.auto_reload_on_alarm = true,
        };
        res = gptimer_set_alarm_action(s_timer, &alarm);
    }
    if (res == ESP_OK) res = gptimer_start(s_timer);
    s_setup_err = res;
    xSemaphoreGive(s_done);
    vTaskDelete(NULL);
}

esp_err_t prof_run(uint32_t ms, uint32_t hz, int core, const char* path, const char* guest_path,
                   uint32_t* out_samples) {
    if (core != 0) core = 1;
    if (hz < 100) hz = 100;
    if (hz > 20000) hz = 20000;
    if (ms > 60000) ms = 60000;
    s_hz  = hz;
    s_max = (uint32_t)((uint64_t)hz * ms / 1000) + 16;
    s_buf = heap_caps_malloc(s_max * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    if (!s_buf) return ESP_ERR_NO_MEM;
    /* the guest's program counter is only meaningful on the emulator core */
    s_gbuf = (guest_path && core == 1) ? heap_caps_malloc(s_max * 2 * sizeof(uint32_t), MALLOC_CAP_SPIRAM) : NULL;
    s_count = 0;
    s_done  = xSemaphoreCreateBinary();
    xTaskCreatePinnedToCore(setup_task, "profsetup", 3072, NULL, 20, NULL, core);
    xSemaphoreTake(s_done, portMAX_DELAY);
    vSemaphoreDelete(s_done);
    esp_err_t res = s_setup_err;
    if (res == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(ms));
        gptimer_stop(s_timer);
        gptimer_disable(s_timer);
    }
    if (s_timer) {
        gptimer_del_timer(s_timer);
        s_timer = NULL;
    }
    uint32_t n = s_count;
    if (res == ESP_OK) {
        FILE* f = fopen(path, "wb");
        if (!f) {
            res = ESP_FAIL;
        } else {
            if (fwrite(s_buf, sizeof(uint32_t), n, f) != n) res = ESP_FAIL;
            fclose(f);
        }
    }
    if (res == ESP_OK && s_gbuf) {
        FILE* f = fopen(guest_path, "wb");
        if (!f) {
            res = ESP_FAIL;
        } else {
            if (fwrite(s_gbuf, 2 * sizeof(uint32_t), n, f) != n) res = ESP_FAIL;
            fclose(f);
        }
    }
    free(s_buf);
    s_buf = NULL;
    free(s_gbuf);
    s_gbuf = NULL;
    if (out_samples) *out_samples = n;
    ESP_LOGI(TAG, "%lu samples -> %s (%s)", (unsigned long)n, path, esp_err_to_name(res));
    return res;
}
