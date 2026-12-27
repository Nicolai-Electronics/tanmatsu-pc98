
#ifndef SCRNCALL
#define	SCRNCALL
#endif

enum {
	SURFACE_WIDTH		= 1024,
	SURFACE_HEIGHT		= 800,
	SURFACE_SIZE		= (SURFACE_WIDTH * SURFACE_HEIGHT),

	START_PALORG		= 0x0a,
	START_PAL			= 0x10
};


#ifdef __cplusplus
extern "C" {
#endif

extern	UINT8	renewal_line[SURFACE_HEIGHT];
extern	UINT8	np2_tram[SURFACE_SIZE];
extern	UINT8	np2_vram[2][SURFACE_SIZE];

void scrndraw_initialize(void);
BOOL scrndraw_scanline_begin(void);
void scrndraw_scanline_capture(UINT y);
void scrndraw_scanline_end(void);
void scrndraw_scanline_release(void);
void scrndraw_changepalette(void);
UINT8 scrndraw_draw(UINT8 update);
void scrndraw_redraw(void);
void scrndraw_updateallline(void);
BOOL scrndraw_directmode(void);		/* Tanmatsu port: see scrndraw.c */

/* Tanmatsu port: to be called before the graphics planes of a page are written by another way than
 * through the access page, and before the access page changes (see scrndraw_live in scrndraw.c) */
#if defined(NP2_ASYNC_SDRAW)
extern	UINT8	scrndraw_live;
extern	UINT8	scrndraw_liveok;
void scrndraw_livewait(void);
#define	SCRNDRAW_PLANEGUARD()	do { if (scrndraw_live) { scrndraw_livewait(); } } while(0)
#else
#define	SCRNDRAW_PLANEGUARD()	do { } while(0)
#endif

#ifdef __cplusplus
}
#endif

