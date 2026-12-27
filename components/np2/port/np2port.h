/*
 * np2port.h - internal interface between the np2 platform layer files in port/.
 * Do not include np21w core headers here: this header is used from both sides.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* np2port.c */
void np2port_mouse_move(int dx, int dy);
void np2port_mouse_buttons(bool left, bool right);
void np2port_joy_set(uint8_t state_active_low); /* bit0 up, 1 down, 2 left, 3 right, 4 trig1, 5 trig2 */

/* emu.c */
void np2port_note_fdd_access(uint8_t drive);
void np2port_note_hdd_access(uint8_t drive);

/* video.c - called by the emulator task (scrnmng) */
void     video_emu_frame_ready(void);     /* a complete frame was rendered into the surface */
uint16_t* video_emu_surface(int* pitch_pixels, int* width, int* height);
void     video_emu_set_size(int width, int height);

/* video.c - asynchronous screen rendering on the other core (see scrndraw.c, NP2_ASYNC_SDRAW) */
typedef void (*np2port_sdrawfn_t)(void* sdraw, int maxy);
bool      np2port_sdraw_submit(np2port_sdrawfn_t fn, const void* sdraw, size_t size, int maxy, const void* surf);
void      np2port_sdraw_wait(void);
esp_err_t np2port_sdraw_start(void);

/* dispatch.c - the sound stream of the engine in use (audio.c) */
const int32_t* np2port_pcm_lock(void);
void           np2port_pcm_unlock(const int32_t* pcm);

/* audio.c */
uint32_t audio_underruns(void);
int      audio_peak(void);
void     audio_set_paused(bool paused);

#ifdef __cplusplus
}
#endif
