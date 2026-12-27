/*
 * prof.h - statistical (PC sampling) profiler for the emulator core, used from the debug console.
 */
#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Sample the program counter of CPU core `core` (1 = the emulator core, 0 = display, audio and the
 *  other tasks) at hz for ms milliseconds and write the samples (little-endian uint32 addresses) to
 *  path. Symbolize them on the host with tools/prof.py.
 *  With guest_path (emulator core only) the emulated CPU's position is sampled at the same moments:
 *  pairs of uint32 (linear address of the instruction, code segment | protected mode << 16 | V86 << 17). */
esp_err_t prof_run(uint32_t ms, uint32_t hz, int core, const char* path, const char* guest_path,
                   uint32_t* out_samples);

#ifdef __cplusplus
}
#endif
