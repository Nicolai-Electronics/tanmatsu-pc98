/*
 * audio.c - sound output of the Tanmatsu PC-9801 emulator (np2 soundmng implementation).
 *
 * The core renders FM/PSG/PCM/beep into a 32-bit stereo stream. An audio task on core 0 pulls one
 * chunk at a time from the engine in use (np2port_pcm_lock() -> sound_pcmlock(), which also renders whatever
 * the emulator task has not rendered yet), converts it to 16-bit with saturation and host volume and writes
 * it to the I2S channel of the ES8156 codec. The blocking I2S write paces the task.
 *
 * The stream is only rendered while the emulator task runs: the core calls soundmng_play() at the end
 * of pccore_reset() and statsave_load(), which other tasks execute while the emulator is paused, so
 * soundmng_play() is ignored unless the emulator is running. s_stream_lock keeps the audio task out of
 * the stream while it is stopped or destroyed (a new sample rate frees and reallocates the buffer).
 */
#include "compiler.h"
#include <stdio.h>
#include <string.h>
#include "soundmng.h"
#include "np2emu.h"
#include "np2port.h"
#include "bsp/audio.h"
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char* TAG = "audio";

#define AUDIO_TASK_PRIORITY 8
#define MAX_CHUNK           4096 /* frames */

static i2s_chan_handle_t s_i2s;
static SemaphoreHandle_t s_i2s_lock;
static SemaphoreHandle_t s_stream_lock; /* held by the audio task while it uses the core's stream */
static TaskHandle_t      s_task;
static volatile bool     s_opened;
static volatile bool     s_playing;
static volatile UINT     s_samples; /* frames per chunk */
static volatile UINT     s_rate;
static int16_t*          s_out;
static volatile uint32_t s_underruns;
static volatile int32_t  s_peak; /* highest output sample magnitude since the last audio_peak() */
static volatile int      s_volume = 60;
static volatile int32_t  s_gain   = 256; /* 8.8 fixed point software gain */
static int16_t* volatile s_cap;          /* audio_capture() buffer, filled by the audio task */
static volatile uint32_t s_cap_len;      /* frames recorded */
static volatile uint32_t s_cap_max;      /* frames wanted */

static void audio_task(void* arg) {
    (void)arg;
    for (;;) {
        UINT samples = s_samples;
        if (!s_opened || samples == 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        size_t bytes    = samples * 2 * sizeof(int16_t);
        bool   rendered = false;
        xSemaphoreTake(s_stream_lock, portMAX_DELAY);
        if (s_playing) {
            const int32_t* src = np2port_pcm_lock();
            if (src) {
                int32_t gain = s_gain;
                int32_t peak = 0;
                for (UINT i = 0; i < samples * 2; i++) {
                    int32_t v = (src[i] * gain) >> 8;
                    if (v > 32767) v = 32767;
                    if (v < -32768) v = -32768;
                    s_out[i] = (int16_t)v;
                    int32_t m = v < 0 ? -v : v;
                    if (m > peak) peak = m;
                }
                if (peak > s_peak) s_peak = peak;
                np2port_pcm_unlock(src);
                rendered = true;
                int16_t* cap = s_cap;
                if (cap) {
                    uint32_t n = s_cap_max - s_cap_len;
                    if (n > samples) n = samples;
                    memcpy(cap + s_cap_len * 2, s_out, n * 2 * sizeof(int16_t));
                    s_cap_len += n;
                }
            } else {
                s_underruns++;
            }
        }
        xSemaphoreGive(s_stream_lock);
        if (!rendered) {
            memset(s_out, 0, bytes);
        }
        size_t written = 0;
        if (s_i2s) {
            xSemaphoreTake(s_i2s_lock, portMAX_DELAY);
            i2s_channel_write(s_i2s, s_out, bytes, &written, pdMS_TO_TICKS(500));
            xSemaphoreGive(s_i2s_lock);
        } else {
            vTaskDelay(pdMS_TO_TICKS(samples * 1000 / (s_rate ? s_rate : 22050)));
        }
    }
}

static void ensure_task(void) {
    if (s_task) return;
    if (!s_i2s_lock) {
        s_i2s_lock = xSemaphoreCreateMutex();
    }
    if (!s_stream_lock) {
        s_stream_lock = xSemaphoreCreateMutex();
    }
    if (!s_out) {
        s_out = heap_caps_malloc(MAX_CHUNK * 2 * sizeof(int16_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (bsp_audio_get_i2s_handle(&s_i2s) != ESP_OK) {
        s_i2s = NULL;
    }
    xTaskCreatePinnedToCore(audio_task, "audio", 4096, NULL, AUDIO_TASK_PRIORITY, &s_task, 0);
}

/* ---- np2 soundmng interface */

void soundmng_initialize(void) {
    ensure_task();
    bsp_audio_set_amplifier(true);
    audio_set_volume(s_volume);
}

void soundmng_deinitialize(void) {
}

UINT soundmng_create(UINT rate, UINT ms) {
    ensure_task();
    UINT s       = rate * ms / (2 * 1000);
    UINT samples = 256;
    while (s > samples && samples < MAX_CHUNK) {
        samples <<= 1;
    }
    s_opened = false;
    /* the I2S clock can only be changed while the channel is disabled */
    if (s_i2s) {
        xSemaphoreTake(s_i2s_lock, portMAX_DELAY);
        i2s_channel_disable(s_i2s);
        if (bsp_audio_set_rate(rate) != ESP_OK) {
            ESP_LOGW(TAG, "failed to set sample rate %u", rate);
        }
        i2s_channel_enable(s_i2s);
        xSemaphoreGive(s_i2s_lock);
    }
    s_rate    = rate;
    s_samples = samples;
    s_opened  = true;
    ESP_LOGI(TAG, "sound stream: %u Hz, %u frames per chunk", rate, samples);
    return samples;
}

/* Stop rendering; returns when the audio task no longer uses the stream. */
static void stream_stop(void) {
    if (s_stream_lock) xSemaphoreTake(s_stream_lock, portMAX_DELAY);
    s_playing = false;
    if (s_stream_lock) xSemaphoreGive(s_stream_lock);
}

void soundmng_destroy(void) {
    stream_stop();
    s_opened = false;
}

void soundmng_play(void) {
    if (emu_is_running()) s_playing = true;
}

void soundmng_stop(void) {
    stream_stop();
}

int np2port_sound_playing(void) {
    return s_playing;
}

static void put_le(uint8_t* p, uint32_t v, int bytes) {
    for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> (8 * i));
}

esp_err_t audio_capture(uint32_t ms, const char* path, uint32_t* frames) {
    uint32_t rate = s_rate ? s_rate : 22050;
    if (ms > 30000) ms = 30000;
    uint32_t max = rate * ms / 1000;
    int16_t* buf = heap_caps_malloc(max * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!buf) return ESP_ERR_NO_MEM;
    s_cap_len = 0;
    s_cap_max = max;
    s_cap     = buf;
    /* the audio task fills it while the stream plays; give up if it stops */
    uint32_t waited = 0;
    while (s_cap_len < max && waited < ms + 2000) {
        vTaskDelay(pdMS_TO_TICKS(50));
        waited += 50;
    }
    s_cap = NULL;
    vTaskDelay(pdMS_TO_TICKS(50)); /* the audio task may still be copying into buf */
    uint32_t n   = s_cap_len;
    esp_err_t res = ESP_OK;
    FILE*     f   = fopen(path, "wb");
    if (!f) {
        res = ESP_FAIL;
    } else {
        uint8_t h[44];
        memcpy(h, "RIFF", 4);
        put_le(h + 4, 36 + n * 4, 4);
        memcpy(h + 8, "WAVEfmt ", 8);
        put_le(h + 16, 16, 4);
        put_le(h + 20, 1, 2);        /* PCM */
        put_le(h + 22, 2, 2);        /* stereo */
        put_le(h + 24, rate, 4);
        put_le(h + 28, rate * 4, 4); /* bytes per second */
        put_le(h + 32, 4, 2);        /* block align */
        put_le(h + 34, 16, 2);       /* bits */
        memcpy(h + 36, "data", 4);
        put_le(h + 40, n * 4, 4);
        if (fwrite(h, 1, sizeof(h), f) != sizeof(h) || fwrite(buf, 4, n, f) != n) res = ESP_FAIL;
        fclose(f);
    }
    free(buf);
    if (frames) *frames = n;
    return res;
}

/* ---- frontend interface */

uint32_t audio_underruns(void) {
    return s_underruns;
}

int audio_peak(void) {
    int p  = (int)s_peak;
    s_peak = 0;
    return p;
}

void audio_set_paused(bool paused) {
    if (paused) {
        stream_stop();
    } else {
        soundmng_play();
    }
}

void audio_set_volume(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    s_volume = percent;
    /* codec volume curve is logarithmic; map 0..100 to the BSP range and mute at 0 */
    bsp_audio_set_volume(percent == 0 ? 0.0f : 40.0f + percent * 0.6f);
    s_gain = percent == 0 ? 0 : 256;
}

int audio_get_volume(void) {
    return s_volume;
}
