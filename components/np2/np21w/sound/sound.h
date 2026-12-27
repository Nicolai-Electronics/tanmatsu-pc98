/**
 * @file	sound.h
 * @brief	Interface of the sound
 */

#pragma once

#ifndef SOUNDCALL
#define	SOUNDCALL
#endif

#if !defined(DISABLE_SOUND)

typedef void (SOUNDCALL * SOUNDCB)(void *hdl, SINT32 *pcm, UINT count);

typedef struct {
	UINT	rate;
	UINT32	hzbase;
	UINT32	clockbase;
	UINT32	minclock;
	UINT32	lastclock;
	UINT	writecount;
} SOUNDCFG;


#ifdef __cplusplus
extern "C" {
#endif

extern	SOUNDCFG	soundcfg;

BRESULT sound_create(UINT rate, UINT ms);
void sound_destroy(void);

void sound_reset(void);
void sound_changeclock(void);
void sound_streamregist(void *hdl, SOUNDCB cbfn);

void sound_sync(void);

const SINT32 *sound_pcmlock(void);
void sound_pcmunlock(const SINT32 *hdl);

/* Tanmatsu port: deferred rendering (see sound.c). A generator registered with
 * sound_streamregist_deferred() is rendered by the task that pulls the stream (sound_pcmlock).
 * Its register setters call sound_defer() first: TRUE means the write was queued with the current
 * stream position and is applied by fn(hdl, a, b, c) when the renderer reaches that position; FALSE
 * means the caller syncs and applies it itself as before. nosync: queue it at the position of the
 * last sync (a setter that would not call sound_sync() first). */
typedef void (*SOUNDDEFERFN)(void *hdl, UINT a, UINT b, UINT c);
#if defined(SOUND_DEFER)
void sound_streamregist_deferred(void *hdl, SOUNDCB cbfn);
BOOL sound_defer(void *hdl, SOUNDDEFERFN fn, UINT a, UINT b, UINT c, BOOL nosync);
#else
#define sound_streamregist_deferred(hdl, cbfn)	sound_streamregist((hdl), (cbfn))
#define sound_defer(hdl, fn, a, b, c, nosync)	(FALSE)
#endif

#if defined(SUPPORT_WAVEREC)
BRESULT sound_recstart(const OEMCHAR *filename);
void sound_recstop(void);
BOOL sound_isrecording(void);
#endif

#ifdef __cplusplus
}
#endif

#else

#define sound_pcmlock()		(NULL)
#define sound_pcmunlock(h)
#define sound_reset()
#define sound_changeclock()
#define sound_sync()
#define sound_streamregist_deferred(hdl, cbfn)
#define sound_defer(hdl, fn, a, b, c, nosync)	(FALSE)

#endif

