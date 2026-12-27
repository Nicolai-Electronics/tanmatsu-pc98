/*
 * Tanmatsu PC-98 - a PC-9801 emulator for the Tanmatsu, based on Neko Project 21/W.
 *
 * Start-up: NVS, board support package (display in RGB565 with two framebuffers), SD card on /sd,
 * video pipeline, emulator core. Afterwards this task becomes the input dispatcher: keyboard events
 * go to the emulated PC-98 keyboard, or to the menu GUI while it is open.
 */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "bsp/device.h"
#include "bsp/display.h"
#include "bsp/input.h"
#include "bsp/led.h"
#include "bsp/power.h"
#include "bsp/rtc.h"
#include "bsp/storage.h"
#include "console.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "gui.h"
#include "np2emu.h"
#include "np2kbd.h"
#include "nvs_flash.h"
#include "pax_fonts.h"
#include "pax_gfx.h"
#include "pax_text.h"

static const char* TAG = "main";

/* Settings changed outside the menu (volume buttons, Meta+B) are written to the SD card once they have
 * not changed for this long, so a burst of volume key presses causes a single write. */
#define CFG_SAVE_DELAY_US 3000000

static QueueHandle_t s_input_queue;
static int64_t       s_cfg_save_due; /* esp_timer time of the pending configuration save, 0 = none */

/* Simple full-screen message used before the GUI is available (and for fatal errors). */
static void splash(const char* title, const char* text) {
    pax_buf_t* pb = video_gui_begin(false);
    pax_background(pb, 0xFF101018);
    pax_draw_text(pb, 0xFFFFFFFF, pax_font_sky_mono, 24, 24, 24, title);
    pax_draw_text(pb, 0xFFC0C0C0, pax_font_sky_mono, 16, 24, 64, text);
    video_gui_present();
}

static esp_err_t mount_sd(void) {
    if (!bsp_storage_get_supported(BSP_STORAGE_TYPE_SDCARD)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    esp_err_t res = bsp_storage_mount(BSP_STORAGE_TYPE_SDCARD, NP2_SD_ROOT);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "SD card mount failed: %s", esp_err_to_name(res));
    }
    return res;
}

/* Volume buttons while the emulator runs: cfg_set() applies the new host volume itself. */
static void change_volume(int delta) {
    cfg_set("volume", cfg_get("volume") + delta);
    s_cfg_save_due = esp_timer_get_time() + CFG_SAVE_DELAY_US;
    char msg[32];
    snprintf(msg, sizeof(msg), "Volume %d%%", cfg_get("volume"));
    video_toast(msg, 1200);
}

/* First unused NP2_SHOT_DIR/shotNNNN.bmp (numbering continues across sessions). */
static bool next_screenshot_path(char* path, size_t len) {
    static unsigned next = 1;
    for (; next <= 9999; next++) {
        struct stat st;
        snprintf(path, len, NP2_SHOT_DIR "/shot%04u.bmp", next);
        if (stat(path, &st) != 0) {
            next++;
            return true;
        }
    }
    path[0] = '\0';
    return false;
}

static void handle_action(kbd_action_t action) {
    switch (action) {
        case KBD_ACTION_MENU:
            gui_menu_run(s_input_queue);
            break;
        case KBD_ACTION_VOLUME_UP:
            change_volume(5);
            break;
        case KBD_ACTION_VOLUME_DOWN:
            change_volume(-5);
            break;
        case KBD_ACTION_SCREENSHOT: {
            char path[64];
            if (next_screenshot_path(path, sizeof(path)) && video_screenshot(path) == ESP_OK) {
                char msg[64];
                snprintf(msg, sizeof(msg), "Saved %s", path + sizeof(NP2_SHOT_DIR)); /* name after the '/' */
                video_toast(msg, 1500);
            } else {
                video_toast("Screenshot failed", 1500);
            }
            break;
        }
        case KBD_ACTION_QUICK_SAVE: {
            emu_pause();
            esp_err_t res = emu_state_save(0);
            emu_resume();
            video_toast(res == ESP_OK ? "State saved (slot 1)" : "Saving state failed", 1500);
            break;
        }
        case KBD_ACTION_QUICK_LOAD: {
            emu_pause();
            esp_err_t res = emu_state_load(0);
            emu_resume();
            video_toast(res == ESP_OK                ? "State loaded (slot 1)"
                        : res == ESP_ERR_NOT_FOUND ? "No state in slot 1"
                                                   : "Loading state failed",
                        1500);
            break;
        }
        case KBD_ACTION_TOGGLE_STATUS:
            cfg_set("status", !cfg_get("status")); /* redraws the screen */
            s_cfg_save_due = esp_timer_get_time() + CFG_SAVE_DELAY_US;
            break;
        default:
            break;
    }
}

void app_main(void) {
    gpio_install_isr_service(0); /* may already be installed by the BSP */

    esp_err_t res = nvs_flash_init();
    if (res == ESP_ERR_NVS_NO_FREE_PAGES || res == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        res = nvs_flash_init();
    }
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "NVS init failed: %s", esp_err_to_name(res));
    }

    const bsp_configuration_t bsp_configuration = {
        .display =
            {
                .requested_color_format = BSP_DISPLAY_COLOR_FORMAT_16_565RGB,
                .num_fbs                = 2,
            },
    };
    res = bsp_device_initialize(&bsp_configuration);
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "BSP init failed: %s", esp_err_to_name(res));
        return;
    }
    /* The WiFi/BLE radio is not used: keep it powered down */
    bsp_power_set_radio_state(BSP_POWER_RADIO_STATE_OFF);
    bsp_led_set_mode(true);
    /* System time from the coprocessor RTC: PC-98 calendar and file time stamps */
    if (bsp_rtc_update_time() != ESP_OK) {
        ESP_LOGW(TAG, "could not read the RTC");
    }

    ESP_ERROR_CHECK(bsp_input_get_queue(&s_input_queue));

    res = video_init();
    if (res != ESP_OK) {
        ESP_LOGE(TAG, "video init failed: %s", esp_err_to_name(res));
        return;
    }
    splash("Tanmatsu PC-98", "Mounting SD card...");

    console_start();

    while (mount_sd() != ESP_OK) {
        splash("Tanmatsu PC-98",
               "No SD card found.\n\nInsert a FAT formatted SD card with a pc98 folder\n"
               "(see README) and press any key to retry.");
        bsp_input_event_t ev;
        xQueueReceive(s_input_queue, &ev, portMAX_DELAY);
        if (ev.type == INPUT_EVENT_TYPE_NAVIGATION && ev.args_navigation.key == BSP_INPUT_NAVIGATION_KEY_ESC) {
            bsp_device_restart_to_launcher();
        }
    }
    splash("Tanmatsu PC-98", "Starting emulator...");

    res = emu_init();
    if (res != ESP_OK) {
        char msg[96];
        snprintf(msg, sizeof(msg), "Emulator initialisation failed: %s", esp_err_to_name(res));
        splash("Tanmatsu PC-98", msg);
        return;
    }
    audio_set_volume(cfg_get("volume")); /* cfg_load() runs before the core exists: apply it now */
    video_gui_end();

    /* Resume the auto-saved machine state (setting "autosave"), then run. On the first start (no disk
     * configured) the menu opens so the user can pick a disk; it pauses/resumes the emulator itself. */
    gui_autosave_resume();
    emu_resume();
    console_set_ready(true);
    if (gui_first_run()) {
        gui_menu_run(s_input_queue);
    }

    for (;;) {
        TickType_t timeout = portMAX_DELAY;
        if (s_cfg_save_due) {
            int64_t left_us = s_cfg_save_due - esp_timer_get_time();
            timeout         = left_us > 0 ? pdMS_TO_TICKS(left_us / 1000) + 1 : 0;
        }
        bsp_input_event_t ev;
        if (xQueueReceive(s_input_queue, &ev, timeout) == pdTRUE) {
            kbd_action_t action = kbd_handle_event(&ev);
            if (action != KBD_ACTION_NONE) {
                handle_action(action);
            }
        }
        if (s_cfg_save_due && esp_timer_get_time() >= s_cfg_save_due) {
            s_cfg_save_due = 0;
            /* only reads the settings and disk paths; the emulator can keep running */
            if (cfg_save() != ESP_OK) {
                video_toast("Saving the settings failed", 2000);
            }
        }
    }
}
