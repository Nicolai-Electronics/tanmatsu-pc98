/* hostsim stub of the ESP-IDF header of the same name: log lines go to stderr (errors and warnings always,
 * the rest with --verbose). */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif
void hostsim_log(int level, const char* tag, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
#ifdef __cplusplus
}
#endif

#define ESP_LOGE(tag, ...) hostsim_log(0, (tag), __VA_ARGS__)
#define ESP_LOGW(tag, ...) hostsim_log(1, (tag), __VA_ARGS__)
#define ESP_LOGI(tag, ...) hostsim_log(2, (tag), __VA_ARGS__)
#define ESP_LOGD(tag, ...) hostsim_log(3, (tag), __VA_ARGS__)
#define ESP_LOGV(tag, ...) hostsim_log(3, (tag), __VA_ARGS__)
