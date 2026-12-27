/* hostsim stub of the ESP-IDF header of the same name. port/cfg.c asks how much PSRAM is free before it
 * selects the extended memory size: the host reports the 32 MB of the Tanmatsu, so that the configured
 * size is used unchanged, as on the device. */
#pragma once

#include <stddef.h>

#define MALLOC_CAP_SPIRAM   (1 << 10)
#define MALLOC_CAP_INTERNAL (1 << 11)
#define MALLOC_CAP_8BIT     (1 << 2)

#define HOSTSIM_PSRAM_BYTES ((size_t)32 << 20)

static inline size_t heap_caps_get_largest_free_block(unsigned caps) {
    (void)caps;
    return HOSTSIM_PSRAM_BYTES;
}
static inline size_t heap_caps_get_free_size(unsigned caps) {
    (void)caps;
    return HOSTSIM_PSRAM_BYTES;
}
