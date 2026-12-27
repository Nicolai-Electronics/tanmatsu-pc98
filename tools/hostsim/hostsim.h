/*
 * hostsim.h - internal interface between the files of the host harness.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* ---- host_port.c: platform layer of the core (replaces port/np2port.c, video.c, audio.c, engine.c) */

/* The clock of the harness: emulated frames completed since power-on. GETTICK() and the PC-98 calendar
 * are derived from it; nothing reads the wall clock. */
extern uint64_t hostsim_frame;
#define HOSTSIM_FRAMES_PER_10S 564 /* the 56.4 Hz the core itself assumes (calendar.c) */

extern int hostsim_verbose; /* 0: errors and warnings, 1: info, 2: debug */
extern int hostsim_msgboxes; /* message boxes of the core so far (CPU panics, disk errors) */

/* The 640x480 RGB565 surface the core draws into, and the part of it in use (640x400 for most modes). */
#define HOSTSIM_SURF_W 640
#define HOSTSIM_SURF_H 480
const uint16_t* hostsim_surface(int* width, int* height);

/* Sound consumer: pulls the core's stream at the nominal rate of one emulated frame, like the device's
 * audio task does at 100% speed. */
extern uint32_t hostsim_audio_acc; /* pacing remainder (part of the saved state) */
void hostsim_audio_frame(void);
bool hostsim_audio_wav_open(const char* path);
void hostsim_audio_wav_close(void);

/* ---- host_vfs.c: the hard disk image lives in memory; the file given by the user is only read */

/* Loads an image file. Returns the path to give to the core (a virtual name with the extension of the
 * image, which the core uses to detect the format), or NULL on error. */
const char* hostvfs_disk_load(const char* host_path);
/* The current contents of the disk and the pristine image it started from (same size). */
size_t         hostvfs_disk_size(void);
const uint8_t* hostvfs_disk_pristine(void);
bool           hostvfs_disk_read(uint64_t offset, void* buf, size_t len);
bool           hostvfs_disk_write(uint64_t offset, const void* buf, size_t len);

/* ---- state.c: the state hash and the state dump */

typedef struct {
    uint32_t all; /* cpu + mem + dev: the "hash=" field */
    uint32_t cpu, mem, dev;
    uint32_t scr; /* surface, palettes and redraw flags of the renderer; valid if has_scr */
    bool     has_scr;
} hostsim_hash_t;

extern uint32_t hostsim_flags_mask; /* EFLAGS bits that take part in the state hash and the trace (--trace-flags-mask) */
extern bool hostsim_draw;      /* the run renders the screen (not --no-draw) */
extern bool hostsim_scr_valid; /* a frame has been rendered since the start / since --load-state */

void state_hash(hostsim_hash_t* out);
/* the "scr=" field: 8 hex digits, or "-" when nothing was rendered */
const char* hostsim_scr_str(const hostsim_hash_t* h, char buf[12]);
/* writes every section the hash covers to a file (see statediff.py) */
bool state_dump(const char* path);
/* checks that changing a hashed byte changes the hash; prints a report, returns the number of failures */
int state_selftest(FILE* out);

/* every byte of the machine state as it lies in memory (CPU structure, memory images, device structures,
 * redraw flags), for snapshots that are compared bit for bit */
typedef void (*state_raw_cb_t)(const char* name, void* ptr, size_t len, void* ctx);
void state_raw_regions(state_raw_cb_t cb, void* ctx);

/* ---- idiomverify.c: shadow verification of the native idioms (np21w/i386c/ia32/idiom.c) */

/* --idiom-verify N: every Nth call of each idiom matcher is checked against the generic interpreter */
void idiomverify_enable(uint64_t every);
/* prints what was verified (stdout: deterministic) */
void idiomverify_report(FILE* out);
/* --idiom-selftest: hostile inputs; returns the number of failures */
int idiomverify_selftest(FILE* out);
/* the idiom statistics of the core */
void idiomverify_print_stats(FILE* out);

/* ---- hooks.c: instruction boundary hook (hostsim_hooks.h) and the log of port accesses */

extern uint64_t hostsim_mode_count[4]; /* instructions per CPU mode: real, V86, 16-bit protected, 32-bit protected */
extern const char* const hostsim_mode_name[4];

extern uint64_t hostsim_io_count;   /* port accesses since power-on */
extern uint32_t hostsim_io_hash[2]; /* running hash of (direction, width, port, value, clock) of each of them */

void hooks_trace_enable(uint64_t every, uint64_t dump_from, uint64_t dump_to, uint32_t flags_mask, FILE* out);
void hooks_step_hash_enable(uint64_t from, uint64_t to, uint64_t every); /* needs hooks_trace_enable() */
void hooks_step_dump_enable(uint64_t index, const char* path);           /* needs hooks_trace_enable() */
bool hooks_step_dump_done(void);
void hooks_trace_finish(void);
bool hooks_ophist_enable(void);
bool hooks_ophist_write(const char* path);
/* --pchist: executions per linear address (below 2 MB) of the instructions the interpreters execute one by one
 * from frame <from> on; the native idioms and the idle-loop skip stay on and are not in it */
bool hooks_pchist_enable(uint64_t from_frame);
bool hooks_pchist_write(const char* path);
void hooks_modes_enable(void);
