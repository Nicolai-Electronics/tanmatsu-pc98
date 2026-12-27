/*
 * compiler.h - Neko Project 21/W core configuration for Tanmatsu (ESP32-P4, RISC-V).
 *
 * This header is force-included (-include compiler.h) into every core and platform source file.
 * It selects the feature set of the engine being compiled (see np2engine.h): the PC-9801 set with the
 * i286c CPU core by default, the PC-9821 set with the IA-32 (i386c) CPU core when NP2_ENGINE_386 is
 * defined. It also maps the Windows-isms used by the np21w sources onto the newlib C library and routes
 * the timing / critical-section hooks to the Tanmatsu platform layer.
 * The shared platform files are compiled without NP2_ENGINE_386 and must not depend on engine features.
 */
#pragma once

#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <setjmp.h>
#include <stdarg.h>
#include <limits.h>
#include <strings.h>

#define BYTESEX_LITTLE
#define OSLANG_UTF8
#define OSLINEBREAK_LF
#define RESOURCE_US

typedef signed int         SINT;
typedef unsigned int       UINT;
typedef signed char        SINT8;
typedef unsigned char      UINT8;
typedef signed short       SINT16;
typedef unsigned short     UINT16;
typedef signed int         SINT32;
typedef unsigned int       UINT32;
typedef signed long long   SINT64;
typedef unsigned long long UINT64;
typedef intptr_t           INTPTR;
typedef uintptr_t          UINTPTR;

#define BRESULT  UINT
#define INLINE   inline
#define FASTCALL
#define CPUCALL
#define MEMCALL

typedef SINT64 FILEPOS;
typedef SINT64 FILELEN;
#define NHD_MAXSIZE  8000
#define NHD_MAXSIZE2 32000

#define OEMCHAR         char
#define OEMTEXT(string) string
#define OEMSPRINTF      sprintf
#define OEMSNPRINTF     snprintf
#define OEMSTRLEN       strlen
#define _T(s)           s
#define TCHAR           char

#define SIZE_VGA

typedef unsigned char BOOL;
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef MAX_PATH
#define MAX_PATH 256
#endif
#ifndef __cplusplus
#ifndef max
#define max(a, b) (((a) > (b)) ? (a) : (b))
#endif
#ifndef min
#define min(a, b) (((a) < (b)) ? (a) : (b))
#endif
#endif
#define ZeroMemory(d, n)    memset((d), 0, (n))
#define CopyMemory(d, s, n) memcpy((d), (s), (n))
#define FillMemory(a, b, c) memset((a), (c), (b))

#define sigjmp_buf           jmp_buf
#define sigsetjmp(env, mask) setjmp(env)
#define siglongjmp(env, val) longjmp(env, val)
/* message boxes of the core (CPU panics, allocation failures, disk errors) go to the log (np2port.c) */
#ifdef __cplusplus
extern "C" {
#endif
void np2port_msgbox(const char* title, const char* msg);
#ifdef __cplusplus
}
#endif
#define msgbox(title, msg) np2port_msgbox((title), (msg))

#include "common.h"
#include "milstr.h"
#include "_memory.h"
#include "rect.h"
#include "lstarray.h"
#include "trace.h"

#ifdef __cplusplus
extern "C" {
#endif
UINT32 np2port_get_tick_ms(void);
void   np2port_sndcsec_init(void);
void   np2port_sndcsec_term(void);
void   np2port_sndcsec_enter(void);
void   np2port_sndcsec_leave(void);
/* deferred sound rendering (SOUND_DEFER, see sound/sound.c) */
int    np2port_sound_playing(void);   /* audio.c: the audio task is pulling the stream */
void   np2port_sndrender_enter(void); /* np2port.c: excludes the two renderers of the deferred group */
void   np2port_sndrender_leave(void);
void   np2port_sound_wait(void);      /* np2port.c: give the audio task time (event queue full) */
extern volatile int np2port_sound_defer; /* np2port.c: 0 disables deferral (console "dbg snddefer") */
#ifdef __cplusplus
}
#endif

#define GETTICK() np2port_get_tick_ms()
#define __ASSERT(s)
#define SPRINTF sprintf
#define STRLEN  strlen

#define SUPPORT_UTF8
#define SUPPORT_SJIS
#define SUPPORT_ANK
#define SUPPORT_16BPP
#define SUPPORT_NORMALDISP
/* 1 = "desktop RISC" trade-off: small lookup tables that fit the 64 KB L1 data cache */
#define MEMOPTIMIZE  1
#define SOUND_CRITICAL
#define SOUNDRESERVE 100
/* beep PCM event ring buffer: 64K entries (the default 1M entries would use 6 MB of PSRAM) */
#define BEEPDATACOUNT 0x10000
/* convert the text/graphics planes to RGB565 on the other CPU core (video.c) */
#define NP2_ASYNC_SDRAW
/* render the YM2608 FM/SSG/rhythm generators on the audio task (other CPU core) from a queue of
 * timestamped register writes instead of on the emulator core (sound/sound.c) */
#define SOUND_DEFER
/* Features common to both engines */
#define SUPPORT_CRT15KHZ
#define SUPPORT_LARGE_HDD
#define SUPPORT_SASI
#define SUPPORT_SCSI
#define SUPPORT_HOSTDRV
#define SUPPORT_STATSAVE
#define SUPPORT_KAI_IMAGES
#define SUPPORT_VPCVHD
#define SUPPORT_FAST_MEMORYCHECK
#define SUPPORT_ZLIB
#define SUPPORT_SOUND_SB16

#if defined(NP2_ENGINE_386)
/* Engine "386": PC-9821 with the IA-32 CPU core (i386c) */
#define CPUCORE_IA32
#define IA32_REBOOT_ON_PANIC /* a CPU panic logs the registers and resets the machine instead of exit() */
#define SUPPORT_MOVSP_IRQ_DELAY
#define SUPPORT_PC9821
#define SUPPORT_CRT31KHZ
#define SUPPORT_PC9801_119
#define SUPPORT_PEGC
#define SUPPORT_IDEIO
#define SUPPORT_PCI
#define SUPPORT_LARGE_MEMORY
#define BIOS_IO_EMULATION
/* x87 FPU: Berkeley SoftFloat 3 (exact 80-bit). The DOSBox FPUs (GPL, host double) are not built: the
 * ESP32-P4 has no double-precision FPU, so they are not faster here and SoftFloat 3 is exact. */
#define USE_FPU
#define SUPPORT_FPU_SOFTFLOAT3
#define USE_MMX /* Pentium MMX / II CPU types; SSE/3DNow! are not built (stubs) */
#define USE_TSC
#define USE_FASTPAGING
#define USE_VME
/* interpreter options, chosen by instruction counts on RV32 (USE_CPU_MODRMPREFETCH costs ~11%) */
#define USE_CPU_EIPMASK
#define USE_CPU_DIRECTREG
#define USE_CPU_PLATFORMINT
#define USE_CPU_INLINEINST
#else
/* Engine "286": PC-9801 with the V30 / 80286 CPU core (i286c) */
/* inline the conventional memory fast path of the i286c memory accessors (i286c.h) */
#define NP2_INLINE_MEMFAST
#endif

/* OPL3 via the BSD-licensed ymfm core only (the GPL MAME and non-commercial fmgen cores are not shipped) */
#define USE_MAME
#define USE_MAME_BSD

#define SCREEN_BPP 16

/* calling-convention hooks (empty on non-x86) and Windows-style types used by the core */
#define IOINPCALL
#define IOOUTCALL
#define __fastcall
#define __cdecl
#define VRAMCALL
#define SCRNCALL
#define DMACCALL
typedef signed int         INT;
typedef signed int         INT32;
typedef unsigned char      BYTE;
typedef signed short       INT16;
typedef signed char        INT8;
typedef signed long long   INT64;
typedef unsigned int       DWORD;
typedef unsigned short     WORD;
#define INFINITE 0xFFFFFFFF

#define SNDCSEC_INIT  np2port_sndcsec_init()
#define SNDCSEC_TERM  np2port_sndcsec_term()
#define SNDCSEC_ENTER np2port_sndcsec_enter()
#define SNDCSEC_LEAVE np2port_sndcsec_leave()

/* Things the core picks up from win9x/compiler.h and the Win32 API */
#define TEXT(s)          s
#define CPU_MULTIPLE_MAX 2048
#define VK_PAUSE         0x13
static inline short GetKeyState(int vk) {
    (void)vk;
    return 0;
}
typedef struct {
    int dummy[4];
} MOUSEMNGSTAT;
extern MOUSEMNGSTAT mousemngstat;
typedef struct {
    int width, height, extend, multiple;
} SCRNSTAT;
extern SCRNSTAT scrnstat;
#if defined(SUPPORT_LARGE_MEMORY)
#define MEMORY_MAXSIZE 4000
#else
#define MEMORY_MAXSIZE 230
#endif
#define _countof(a)    (sizeof(a) / sizeof((a)[0]))
#define _tcscpy        strcpy
#define _tcslen        strlen
