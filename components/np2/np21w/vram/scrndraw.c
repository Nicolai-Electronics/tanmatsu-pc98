#include	"compiler.h"
#include	"scrnmng.h"
#include	"pccore.h"
#include	"iocore.h"
#include	"scrndraw.h"
#include	"sdraw.h"
#include	"dispsync.h"
#include	"palettes.h"
#include	"makegrph.h"
#include	"maketext.h"
#ifdef SUPPORT_WAB
#include	"wab/wab.h"
#endif


	UINT8	renewal_line[SURFACE_HEIGHT];
	UINT8	np2_tram[SURFACE_SIZE];
	UINT8	np2_vram[2][SURFACE_SIZE];
	UINT8	redrawpending = 0;

#if defined(NP2_ASYNC_SDRAW)
static UINT8	fd_tok[SURFACE_HEIGHT];			/* fused screen conversion: fd_tx0/fd_tx1 of the row are valid */
static BOOL		fd_tany;						/* some are */
static BOOL		fd_surfok;						/* the surface is one the fused job can write (seen at a draw) */

static void fd_textforget(void) {

	if (fd_tany) {
		fd_tany = FALSE;
		ZeroMemory(fd_tok, sizeof(fd_tok));
	}
}
#endif

/* このバッファはReal Scanlinesが有効な場合にだけ確保する。 */
static UINT8 *scanline_vram = NULL;
static UINT8 *scanline_tram = NULL;
static UINT8 scanline_ready = 0;

BOOL scrndraw_scanline_begin(void) {
#if defined(NP2_ASYNC_SDRAW)
	np2port_sdraw_wait();
#endif
	if (!scanline_vram) {
		scanline_vram = (UINT8 *)_MALLOC(SURFACE_SIZE, "real scanlines");
		if (!scanline_vram) {
			return(FALSE);
		}
	}
	if (!scanline_tram) {
		scanline_tram = (UINT8 *)_MALLOC(SURFACE_SIZE, "real scanlines text");
		if (!scanline_tram) {
			scrndraw_scanline_release();
			return(FALSE);
		}
	}
	ZeroMemory(scanline_vram, SURFACE_SIZE);
	ZeroMemory(scanline_tram, SURFACE_SIZE);
	maketext_scanline_begin();
	scanline_ready = 0;
	return(TRUE);
}

void scrndraw_scanline_capture(UINT y) {
	if (!scanline_vram || y >= SURFACE_HEIGHT) {
		return;
	}
	if (scanline_tram) {
		maketext_scanline_capture(y, scanline_tram + y * SURFACE_WIDTH);
	}
	if ((gdcs.grphdisp & GDCSCRN_ENABLE) && (gdc.mode1 & 0x80)) {
		UINT8 *dst = scanline_vram + y * SURFACE_WIDTH;
		makegrph_scanline(gdcs.disp, y, dst);
		if ((gdc.mode1 & 0x02) && (gdcs.textdisp & GDCSCRN_ENABLE)) {
			maketext_scanline_mono(y, dst);
		}
	}
	renewal_line[y] |= 0x80;
}

void scrndraw_scanline_end(void) {
	if (scanline_vram) {
		scanline_ready = 1;
	}
}

void scrndraw_scanline_release(void) {
	if (scanline_vram) {
		scanline_ready = 0;
		_MFREE(scanline_vram);
		scanline_vram = NULL;
	}
	if (scanline_tram) {
		_MFREE(scanline_tram);
		scanline_tram = NULL;
	}
}



static void updateallline(UINT32 update) {

	UINT	i;

	for (i=0; i<SURFACE_HEIGHT; i+=4) {
		*(UINT32 *)(renewal_line + i) |= update;
	}
}

void scrndraw_updateallline(void) {
	redrawpending = 1;
}

// ----

void scrndraw_initialize(void) {

	scrndraw_scanline_release();

	ZeroMemory(np2_tram, sizeof(np2_tram));
	ZeroMemory(np2_vram, sizeof(np2_vram));
#if defined(NP2_ASYNC_SDRAW)
	fd_textforget();
#endif
	updateallline(0x80808080);
	scrnmng_allflash();
}

void scrndraw_changepalette(void) {

#if defined(SUPPORT_8BPP)
	if (scrnmng_getbpp() == 8) {
		scrnmng_palchanged();
		return;
	}
#endif
	updateallline(0x80808080);
}

static UINT8 rasterdraw(SDRAWFN sdrawfn, SDRAW sdraw, int maxy) {

	RGB32		pal[16];
	SINT32		clk;
	PAL1EVENT	*event;
	PAL1EVENT	*eventterm;
	int			nextupdate;
	int			y;

	//TRACEOUT(("rasterdraw: maxy = %d", maxy));
	CopyMemory(pal, palevent.pal, sizeof(pal));
	clk = maxy - 2;
	clk += np2cfg.realpal;
	clk -= 32;
	clk *= gdc.rasterclock;
	event = palevent.event;
	eventterm = event + palevent.events;
	nextupdate = 0;
	for (y=2; y<maxy; y+=2) {
		if (event >= eventterm) {
			break;
		}
		// お弁当はあった？
		if (clk < event->clock) {
			if (!(np2cfg.LCD_MODE & 1)) {
				pal_makeanalog(pal, 0xffff);
			}
			else {
				pal_makeanalog_lcd(pal, 0xffff);
			}
			if (np2cfg.skipline) {
				np2_pal32[0].d = np2_pal32[NP2PAL_SKIP].d;
#if defined(SUPPORT_16BPP)
				np2_pal16[0] = np2_pal16[NP2PAL_SKIP];
#endif
			}
			(*sdrawfn)(sdraw, y);
			nextupdate = y;
			// お弁当を食べる
			while(clk < event->clock) {
				((UINT8 *)pal)[event->color] = event->value;
				event++;
				if (event >= eventterm) {
					break;
				}
			}
		}
		clk -= 2 * gdc.rasterclock;
	}
	if (nextupdate < maxy) {
		if (!(np2cfg.LCD_MODE & 1)) {
			pal_makeanalog(pal, 0xffff);
		}
		else {
			pal_makeanalog_lcd(pal, 0xffff);
		}
		if (np2cfg.skipline) {
			np2_pal32[0].d = np2_pal32[NP2PAL_SKIP].d;
#if defined(SUPPORT_16BPP)
			np2_pal16[0] = np2_pal16[NP2PAL_SKIP];
#endif
		}
		(*sdrawfn)(sdraw, maxy);
	}
	if (palevent.vsyncpal) {
		return(2);
	}
	else if (nextupdate) {
		for (y=0; y<nextupdate; y+=2) {
			*(UINT16 *)(renewal_line + y) |= 0x8080;
		}
		return(1);
	}
	else {
		return(0);
	}
}

#if defined(NP2_ASYNC_SDRAW)
typedef void (*np2port_sdrawfn_t)(void *sdraw, int maxy);
extern BOOL np2port_sdraw_submit(np2port_sdrawfn_t fn, const void *sdraw, size_t size, int maxy, const void *surf);
extern void np2port_sdraw_wait(void);

/* Not 0: the conversion job that the other CPU core may still be running reads the planes of page
 * scrndraw_live - 1 where they are (a direct frame made while that page was shown and the guest's
 * access page was the other one). Nothing may write those planes before the job is done, or the job
 * would draw a picture that is not the one of the moment it was made. Every way to write the planes
 * of a page goes through the access page (memvram.c, memegc.c, the GDC's drawing) or is one of a few
 * others (LIO, which has its own page; the BIOS, a reset and a state load, which fill them): the port
 * that sets the access page and those others call SCRNDRAW_PLANEGUARD() first. The harness tests this
 * with a worker that is always as late as it can be (tools/hostsim --lazydraw). */
UINT8	scrndraw_live;
/* Set by pccore.c while it draws a picture at a page flip: only then is it known that the program will
 * leave the shown page alone for about a frame. A picture made at the start of the display period is of a
 * page that a program which flips pages starts to draw on a moment later: the job would be waited for. */
UINT8	scrndraw_liveok;

void scrndraw_livewait(void) {

	if (scrndraw_live) {
		np2port_sdraw_wait();
		scrndraw_live = 0;
	}
}


/* rasterdraw() without palette events: only set up the analog palette (Tanmatsu) */
static UINT8 rasterpal(int maxy) {

	RGB32		pal[16];

	(void)maxy;
	CopyMemory(pal, palevent.pal, sizeof(pal));
	if (!(np2cfg.LCD_MODE & 1)) {
		pal_makeanalog(pal, 0xffff);
	}
	else {
		pal_makeanalog_lcd(pal, 0xffff);
	}
	if (np2cfg.skipline) {
		np2_pal32[0].d = np2_pal32[NP2PAL_SKIP].d;
#if defined(SUPPORT_16BPP)
		np2_pal16[0] = np2_pal16[NP2PAL_SKIP];
#endif
	}
	return((palevent.vsyncpal) ? 2 : 0);
}
#endif

#if defined(NP2_ASYNC_SDRAW)
/* Tanmatsu port: the screen conversion job (worker core; at once where there is no worker).
 *
 * Generic form: convert the deferred 16-colour graphics page (makegrph_defer) for the whole screen and
 * mark the lines that changed, then run the sdraw function over the screen. For a busy 640x400 screen
 * that moves almost 2 MB through the caches (planes -> np2_vram, np2_vram + np2_tram -> surface, each
 * written line first read from the PSRAM) and took 31 ms. The L2 cache (256 KB) and the PSRAM bus are
 * shared with the emulator core, which lost about 15 ms of its own time per frame drawn to that; a game
 * that flips between two pages has every line redrawn on every frame.
 *
 * Fused form (fuse != 0), for the plain 16-bit functions p_1 (one plane) and p_2 (graphics + text):
 * line by line, render each line that the generic form would write, whole, into a band buffer in
 * internal RAM that the port then copies to the surface by DMA. The surface is not touched through
 * the caches at all (without band buffers the line is written to the surface as before). The dots are
 * those of the generic form. Where no text lies over the graphics (fd_tmask: the character cells of each
 * text plane row that are not blank, found again whenever maketext rewrote the row) the text plane is
 * not read. The graphics come
 *  - direct = 0: from np2_vram, after the changed bytes of the line were converted into it (or from
 *    np2_tram if only text is shown);
 *  - direct = 1: from the four planes (a copy of the lines to draw, makegrph_directsnap), eight dots
 *    with four table loads for the planes and four for the colours. np2_vram is not used, and
 *    makegrph.c converts a page in full before something else uses it. */
typedef struct {
	_SDRAW		sd;
	SDRAWFN		fn;
	REG8		mask;
	UINT8		pend;			/* a deferred graphics page is to be converted */
	UINT8		fuse;			/* 0: generic, 1: p_1, 2: p_2 */
	UINT8		direct;
	UINT8		dbg;			/* np2port_debug_sdraw when the job was made */
} SDRAWJOB;

extern volatile int np2port_debug_sdraw;	/* port/video.c, console "dbg sdraw": 1 skips the conversion job,
											 * 2 only its RGB part, 3 selects the generic form, 4 the fused
											 * form without direct frames, 5 direct frames always from a
											 * copy of the planes, 6 (a test) from the planes in place
											 * whenever the access page is not the shown page */

/* band buffers of the port: np2port_sdraw_band_get() returns one that is free (it waits for one) and the
 * bytes it holds, or NULL if there are none; np2port_sdraw_band_put() copies bytes of it to dst (a
 * multiple of 64, as dst is) in the background; np2port_sdraw_band_flush() waits for all copies. */
extern UINT8 *np2port_sdraw_band_get(UINT *bytes);
extern void np2port_sdraw_band_put(void *dst, const UINT8 *band, UINT bytes);
extern void np2port_sdraw_band_flush(void);

#if defined(BYTESEX_LITTLE) && defined(SUPPORT_16BPP)
#define	SDRAW_FUSE
#define	FD_CELLS	(SURFACE_WIDTH / 8)
static UINT16	fd_palsrc[16];					/* the graphics palette fd_pal2 was made from */
static UINT32	fd_pal2[256];					/* two dots: colours (i & 15), (i >> 4) */
static BOOL		fd_palok;
static UINT32	fd_spread[256];					/* bit (7 - k) of the byte in bit 4k: eight dots of a plane */
static UINT32	fd_tmask[SURFACE_HEIGHT][FD_CELLS / 32];	/* bit c: dots 8c..8c+7 of the text plane row are not blank */
static int		fd_twidth;
static const UINT8	fd_blank[TEXTXMAX];			/* a line of a plane outside the graphics screen */

static void fd_palette(void) {

	int		i;
	int		k;

	if (!fd_spread[1]) {
		for (i=0; i<256; i++) {
			for (k=0; k<8; k++) {
				fd_spread[i] |= (UINT32)((i >> (7 - k)) & 1) << (4 * k);
			}
		}
	}
	if ((fd_palok) && (!memcmp(fd_palsrc, np2_pal16 + NP2PAL_GRPH, sizeof(fd_palsrc)))) {
		return;
	}
	CopyMemory(fd_palsrc, np2_pal16 + NP2PAL_GRPH, sizeof(fd_palsrc));
	for (i=0; i<256; i++) {
		fd_pal2[i] = (UINT32)fd_palsrc[i & 15] | ((UINT32)fd_palsrc[i >> 4] << 16);
	}
	fd_palok = TRUE;
}

/* finds the character cells of text plane row q that are not blank */
static void fd_textmask(const UINT8 *q, UINT width, UINT y) {

	UINT32	*tm = fd_tmask[y];
	UINT	c;
	UINT	x;
	UINT32	any;

	ZeroMemory(tm, sizeof(fd_tmask[0]));
	for (c=0, x=0; (x + 8) <= width; c++, x+=8) {
		if (*(const UINT32 *)(q + x) | *(const UINT32 *)(q + x + 4)) {
			tm[c >> 5] |= (UINT32)1 << (c & 31);
		}
	}
	any = 0;
	for (; x<width; x++) {
		any |= q[x];
	}
	if (any) {
		tm[c >> 5] |= (UINT32)1 << (c & 31);
	}
	fd_tok[y] = 1;
	fd_tany = TRUE;
}

/* dots xa..xb-1 of a line from one plane: np2_pal16[p[x] + NP2PAL_GRPH] */
static void fd_plane(UINT16 *d, const UINT8 *p, UINT xa, UINT xb) {

	UINT32	w;

	while ((xa < xb) && (xa & 3)) {
		d[xa] = np2_pal16[p[xa] + NP2PAL_GRPH];
		xa++;
	}
	for (; xa + 4 <= xb; xa += 4) {
		w = *(const UINT32 *)(p + xa);
		if (!(w & 0xf0f0f0f0)) {				/* four graphics colours */
			w |= w >> 4;
			*(UINT32 *)(d + xa) = fd_pal2[w & 0xff];
			*(UINT32 *)(d + xa + 2) = fd_pal2[(w >> 16) & 0xff];
		}
		else {
			d[xa + 0] = np2_pal16[(w & 0xff) + NP2PAL_GRPH];
			d[xa + 1] = np2_pal16[((w >> 8) & 0xff) + NP2PAL_GRPH];
			d[xa + 2] = np2_pal16[((w >> 16) & 0xff) + NP2PAL_GRPH];
			d[xa + 3] = np2_pal16[(w >> 24) + NP2PAL_GRPH];
		}
	}
	for (; xa < xb; xa++) {
		d[xa] = np2_pal16[p[xa] + NP2PAL_GRPH];
	}
}

/* a line of width dots: graphics p (8 bits a dot), text q with its cell mask tm (or NULL) */
static void fd_line(UINT16 *d, const UINT8 *p, const UINT8 *q, const UINT32 *tm, UINT width) {

	UINT	c;
	UINT	x;
	UINT	xe;
	UINT	run;

	if ((q == NULL) || (!(tm[0] | tm[1] | tm[2] | tm[3]))) {
		fd_plane(d, p, 0, width);
		return;
	}
	run = 0;									/* start of the cells without text seen so far */
	for (c=0, x=0; x<width; c++, x+=8) {
		if ((tm[c >> 5] >> (c & 31)) & 1) {
			if (run < x) {
				fd_plane(d, p, run, x);
			}
			xe = x + 8;
			if (xe > width) {
				xe = width;
			}
			run = xe;
			do {
				d[x] = np2_pal16[p[x] + q[x] + NP2PAL_GRPH];
			} while(++x < xe);
			x = xe - 8;
		}
	}
	if (run < width) {
		fd_plane(d, p, run, width);
	}
}

/* a line of cells * 8 dots: graphics from a line of the four planes */
static void fd_line_planes(UINT32 *d, const UINT8 * const *rows, const UINT8 *q, const UINT32 *tm, UINT cells) {

const UINT8	*pb = rows[0];
const UINT8	*pr = rows[1];
const UINT8	*pg = rows[2];
const UINT8	*pe = rows[3];
	UINT	c;
	UINT	k;
	UINT32	v;
	UINT16	*dd;

	if ((q == NULL) || (!(tm[0] | tm[1] | tm[2] | tm[3]))) {
		for (c=0; c<cells; c++, d+=4) {
			v = fd_spread[pb[c]] | (fd_spread[pr[c]] << 1) | (fd_spread[pg[c]] << 2) | (fd_spread[pe[c]] << 3);
			d[0] = fd_pal2[v & 0xff];
			d[1] = fd_pal2[(v >> 8) & 0xff];
			d[2] = fd_pal2[(v >> 16) & 0xff];
			d[3] = fd_pal2[v >> 24];
		}
		return;
	}
	for (c=0; c<cells; c++, d+=4, q+=8) {
		v = fd_spread[pb[c]] | (fd_spread[pr[c]] << 1) | (fd_spread[pg[c]] << 2) | (fd_spread[pe[c]] << 3);
		if (!((tm[c >> 5] >> (c & 31)) & 1)) {
			d[0] = fd_pal2[v & 0xff];
			d[1] = fd_pal2[(v >> 8) & 0xff];
			d[2] = fd_pal2[(v >> 16) & 0xff];
			d[3] = fd_pal2[v >> 24];
		}
		else {
			dd = (UINT16 *)d;
			for (k=0; k<8; k++, v>>=4) {
				dd[k] = np2_pal16[(v & 15) + q[k] + NP2PAL_GRPH];
			}
		}
	}
}

static void sdrawjob_fused(SDRAWJOB *job, int maxy) {

	_SDRAW	*sd = &job->sd;
	UINT8	tmp[4 * TEXTXMAX] __attribute__((aligned(4)));
const UINT8	*rows[4];
const UINT8	*p;
const UINT8	*q;
	UINT8	*band;
	UINT8	*dst;
	UINT8	*row;
	UINT	bandbytes;
	UINT	used;
	UINT	cells;
	int		y;
	UINT	x0;
	UINT	x1;
	REG8	pre;
	REG8	f;
	BOOL	render;
	BOOL	bands;

	fd_palette();
	if (fd_twidth != sd->width) {
		fd_twidth = sd->width;
		fd_textforget();
	}
	bands = FALSE;
	band = NULL;
	bandbytes = 0;
	if ((sd->yalign > 0) && (!(sd->yalign & 63)) && (sd->xbytes <= sd->yalign)) {
		band = np2port_sdraw_band_get(&bandbytes);
		if (band != NULL) {
			bands = TRUE;
			if (bandbytes < (UINT)sd->yalign) {
				np2port_sdraw_band_put(NULL, band, 0);
				band = NULL;
				bands = FALSE;
			}
		}
	}
	cells = (UINT)sd->width >> 3;
	p = sd->src;
	q = (job->fuse == 2) ? sd->src2 : NULL;
	dst = NULL;
	used = 0;
	for (y=sd->y; y<maxy; y++, p+=SURFACE_WIDTH) {
		pre = sd->dirty[y];
		if (job->direct) {
			f = makegrph_directline((UINT)y, rows, tmp);
			render = (pre) || (f & (MAKEGRPH_PLAN_CONV | MAKEGRPH_PLAN_MARK));
			if (!(f & MAKEGRPH_PLAN_ROW)) {
				rows[0] = rows[1] = rows[2] = rows[3] = fd_blank;
			}
		}
		else {
			f = 0;
			if (job->pend) {
				f = makegrph_pendline((UINT)y, &x0, &x1);
			}
			render = (pre) || (f);
		}
		if ((q) && ((pre & 4) || (!fd_tok[y]))) {
			fd_textmask(q, (UINT)sd->width, (UINT)y);
		}
		if (render) {
			row = sd->dst + (y - sd->y) * sd->yalign;
			if (bands) {
				if (band == NULL) {
					band = np2port_sdraw_band_get(&bandbytes);
				}
				if (!used) {
					dst = row;
				}
				row = band + used;
				used += (UINT)sd->yalign;
			}
			if (job->direct) {
				fd_line_planes((UINT32 *)row, rows, q, fd_tmask[y], cells);
			}
			else {
				fd_line((UINT16 *)row, p, q, fd_tmask[y], (UINT)sd->width);
			}
		}
		if ((used) && ((!render) || ((used + (UINT)sd->yalign) > bandbytes))) {
			np2port_sdraw_band_put(dst, band, used);		/* the rows of the band are consecutive lines */
			band = NULL;
			used = 0;
		}
		if (q) {
			q += SURFACE_WIDTH;
		}
	}
	if (used) {
		np2port_sdraw_band_put(dst, band, used);
		band = NULL;
	}
	if (band != NULL) {
		np2port_sdraw_band_put(NULL, band, 0);				/* not used: give it back */
	}
	if (bands) {
		np2port_sdraw_band_flush();
	}
	if (job->pend) {
		makegrph_droppending();
	}
}

/* Can a frame with these planes shown (the bit of scrndraw_draw) be drawn directly from the planes? */
static BOOL fd_directok(REG8 bit) {

	if (((np2port_debug_sdraw) && (np2port_debug_sdraw != 5) && (np2port_debug_sdraw != 6)) || (!fd_surfok) ||
		(scanline_ready)) {
		return(FALSE);
	}
	if ((!(bit & 3)) || ((bit & 3) == 3)) {			/* one graphics page */
		return(FALSE);
	}
	if (gdc.mode1 & (0x02 | 0x10)) {				/* monochrome; every other line */
		return(FALSE);
	}
#if defined(SUPPORT_PC9821)
	if (gdc.analog & 2) {
		return(FALSE);
	}
#endif
#if defined(SUPPORT_CRT15KHZ)
	if (gdc.crt15khz & 2) {
		return(FALSE);
	}
#endif
	if ((!(((gdc.analog & 3) != 1) || (palevent.events >= PALEVENTMAX))) && (palevent.events != 0)) {
		return(FALSE);								/* palette changes within the frame: not a job */
	}
	return(TRUE);
}
#endif	/* BYTESEX_LITTLE && SUPPORT_16BPP */

/* A draw that reads np2_vram: a page that direct frames left stale is converted first. pccore.c does that
 * already for a frame it knows not to be direct (it then has the page converted in full); this is for
 * a frame that was to be direct when the page was (not) converted and is not when it is drawn. */
static void scrndraw_unstale(REG8 bit, UINT8 *dirty) {

	REG8	st;

	st = makegrph_takestale((REG8)(bit & 3));
	if (!st) {
		return;
	}
#if defined(SUPPORT_PC9821)
	if (gdc.analog & 2) {
		st |= 0x80;
	}
#endif
	if ((st & 0x80) || (gdc.mode1 & 2)) {
		/* np2_vram is not makegrph's here: have the page made again for the next frame */
		if (st & 1) {
			gdcs.grphdisp |= GDCSCRN_ALLDRAW;
		}
		if (st & 2) {
			gdcs.grphdisp |= (GDCSCRN_ALLDRAW << 1);
		}
		return;
	}
	makegrph_unstale(st, dirty, bit);
}

/* the planes scrndraw_draw would show now */
static REG8 scrndraw_shown(void) {

	REG8	bit;

	bit = 0x00;
	if (gdc.mode1 & 0x80) {
		if (gdcs.grphdisp & GDCSCRN_ENABLE) {
#if defined(SUPPORT_PC9821)
			if ((gdc.analog & 6) == 6) {
				bit |= 0x01;
			}
			else
#endif
			bit |= (1 << gdcs.disp);
		}
		if (gdcs.textdisp & GDCSCRN_ENABLE) {
			bit |= 4;
		}
	}
	return(bit);
}

/* Will the screen, as it is set up now, be drawn by the direct conversion? pccore.c asks before it has
 * the graphics page converted: makegrph_defer(.., direct). */
BOOL scrndraw_directmode(void) {

#if defined(SDRAW_FUSE)
	return(fd_directok(scrndraw_shown()));
#else
	return(FALSE);
#endif
}

static void sdrawjob_run(void *arg, int maxy) {

	SDRAWJOB	*job = (SDRAWJOB *)arg;

	if (job->dbg == 1) {				/* measurement: no conversion at all */
		if (job->pend) {
			makegrph_droppending();
		}
		return;
	}
#if defined(SDRAW_FUSE)
	if (job->fuse) {
		sdrawjob_fused(job, maxy);
		return;
	}
#endif
	fd_textforget();					/* this draw takes the text flags without looking at the rows */
	if (job->pend) {
		makegrph_runpending(job->sd.dirty, job->mask);
	}
	if (job->dbg == 2) {				/* measurement: planes to 8 bit only */
		return;
	}
	(*job->fn)(&job->sd, maxy);
}
#endif

UINT8 scrndraw_draw(UINT8 redraw) {

	UINT8		ret;
const SCRNSURF	*surf;
const SDRAWFN	*sdrawfn;
	_SDRAW		sdraw;
	UINT8		bit;
	int			i;
	int			height;
#if defined(NP2_ASYNC_SDRAW)
	BOOL		async;
	BOOL		simple;
	REG8		pend;
#endif
	

	if (redraw || redrawpending) {
		updateallline(0x80808080);
		redrawpending = 0;
	}
#if defined(SUPPORT_IA32_HAXM)
	gdcs.grphdisp |= GDCSCRN_ALLDRAW2;
#endif
#if defined(SUPPORT_IA32_WHPX)
	gdcs.grphdisp |= GDCSCRN_ALLDRAW2;
#endif

	ret = 0;
#ifdef SUPPORT_WAB
	if(np2wab.relay & 0x3){
		np2wab_drawframe(); 
		if(!np2wabwnd.multiwindow){
			// XXX: ウィンドウアクセラレータ動作中は内蔵グラフィックを描画しない
			ret = 1;
			return(ret);
		}
	}
#endif
	surf = scrnmng_surflock();
	if (surf == NULL) {
		goto sddr_exit1;
	}
#if defined(SUPPORT_PC9821)
	if (gdc.analog & 2) {
		sdrawfn = sdraw_getproctblex(surf);
	}
	else
#endif
	sdrawfn = sdraw_getproctbl(surf);
	if (sdrawfn == NULL) {
		goto sddr_exit2;
	}
	
	bit = 0x00;
	if (gdc.mode1 & 0x80) {						// ver0.28
		if (gdcs.grphdisp & GDCSCRN_ENABLE) {
#if defined(SUPPORT_PC9821)
			if ((gdc.analog & 6) == 6) {
				bit |= 0x01;
			}
			else
#endif
			bit |= (1 << gdcs.disp);
		}
		if (gdcs.textdisp & GDCSCRN_ENABLE) {
			bit |= 4;
		}
		else if (gdc.mode1 & 2) {
			//bit = 0; // nothing to do
		}
	}
	bit |= 0x80;
#if defined(NP2_ASYNC_SDRAW)
	/* The screen is converted on the other core unless palette raster effects or real scanlines are
	 * active. A deferred graphics page is converted by that job when it is shown, else now. */
	simple = (gdc.mode1 & 0x02) || ((gdc.analog & 3) != 1) || (palevent.events >= PALEVENTMAX);
	async = (!scanline_ready) && (simple || (palevent.events == 0));
	pend = makegrph_pending();
	if ((pend) && ((!async) || (!(bit & pend)))) {
		makegrph_runpending(renewal_line, 0xff);
		pend = 0;
	}
#endif
	for (i=0; i<SURFACE_HEIGHT; i++) {
		sdraw.dirty[i] = renewal_line[i] & bit;
		if (sdraw.dirty[i]) {
			renewal_line[i] &= ~bit;
		}
	}
	height = surf->height;
	do {
#if defined(SUPPORT_PC9821)
		if (gdc.analog & 2) {
			break;
		}
#endif
#if defined(SUPPORT_CRT15KHZ)
		if (gdc.crt15khz & 2) {
			sdrawfn += 12;
			height >>= 1;
			break;
		}
#endif
		if (gdc.mode1 & 0x10) {
			sdrawfn += 4;
			if (np2cfg.skipline) {
				sdrawfn += 4;
			}
		}
	} while(0);
	switch(bit & 7) {
		case 1:								// grph1
			sdrawfn += 2;
			sdraw.src = scanline_ready ? scanline_vram : np2_vram[0];
			break;

		case 2:								// grph2
			sdrawfn += 2;
			sdraw.src = scanline_ready ? scanline_vram : np2_vram[1];
			break;

		case 4:								// text
			sdrawfn += 1;
			sdraw.src = scanline_ready ? scanline_tram : np2_tram;
			break;

		case 5:								// text + grph1
			sdrawfn += 3;
			sdraw.src = scanline_ready ? scanline_vram : np2_vram[0];
			sdraw.src2 = scanline_ready ? scanline_tram : np2_tram;
			break;

		case 6:								// text + grph2
			sdrawfn += 3;
			sdraw.src = scanline_ready ? scanline_vram : np2_vram[1];
			sdraw.src2 = scanline_ready ? scanline_tram : np2_tram;
			break;
	}
	sdraw.dst = surf->ptr;
	sdraw.width = surf->width;
	sdraw.xbytes = surf->xalign * surf->width;
	sdraw.y = 0;
	sdraw.xalign = surf->xalign;
	sdraw.yalign = surf->yalign;
#if defined(NP2_ASYNC_SDRAW)
	/* Tanmatsu: render on the other CPU core unless palette raster effects are active */
	if (async) {
		if (!simple) {
			ret = rasterpal(height);
		}
		{
			SDRAWJOB		job;
			const SDRAWFN	*base = sdraw_getproctbl(surf);

			job.fn = *sdrawfn;
			job.mask = bit;
			job.fuse = 0;
			job.direct = 0;
			job.dbg = (UINT8)np2port_debug_sdraw;
			scrndraw_live = 0;				/* the last job is done (drawscreen waited for it) */
#if defined(SDRAW_FUSE)
			/* the plain functions of a 16-bit surface (never those of the 256-colour, interlace,
			 * skipline or 15 kHz tables): one plane, or graphics + text */
			fd_surfok = (base != NULL) && (surf->bpp == 16) && (surf->xalign == 2) &&
						(surf->width > 0) && (surf->width <= SURFACE_WIDTH) && (!(surf->width & 7));
			if ((fd_surfok) && ((job.dbg == 0) || (job.dbg >= 4))) {
				if (*sdrawfn == base[1]) {
					job.fuse = 1;
				}
				else if (*sdrawfn == base[3]) {
					job.fuse = 2;
				}
			}
			/* Direct from the planes, if the graphics page is shown by such a function. A direct plan
			 * that cannot be drawn so (the screen changed after it was made) is converted now. */
			if ((job.fuse) && ((job.dbg == 0) || (job.dbg >= 5)) && (fd_directok(bit)) &&
				((!pend) || (makegrph_pendingdirect()))) {
				const int	page = (bit & 2) ? 1 : 0;
				/* A picture made at a page flip, and the guest draws on the other page: the job
				 * reads the planes of the shown page where they are, nothing is copied. */
				const BOOL	live = (((job.dbg == 0) && (scrndraw_liveok)) || (job.dbg == 6)) &&
									(gdcs.access != page);

				if (!pend) {
					makegrph_directplan(page);
				}
				if ((makegrph_pendingdirect()) && (makegrph_pendingbytes() * 8 >= (UINT)surf->width)) {
					makegrph_directsnap(sdraw.dirty, live);
					pend = 1;
					job.direct = 1;
					if (live) {
						scrndraw_live = (UINT8)(1 + page);
					}
				}
			}
#endif
			if (!job.direct) {
				if (makegrph_pendingdirect()) {
					makegrph_runpending(sdraw.dirty, bit);
					pend = makegrph_pending();
				}
				scrndraw_unstale(bit, sdraw.dirty);
			}
			job.pend = (pend) ? 1 : 0;
			job.sd = sdraw;
			if (np2port_sdraw_submit(sdrawjob_run, &job, sizeof(job), height, surf)) {
				return(ret);		/* the worker unlocks the surface when it is done */
			}
			sdrawjob_run(&job, height);		/* no worker: the same job, at once */
			scrndraw_live = 0;
		}
		goto sddr_exit2;
	}
#endif
#if defined(NP2_ASYNC_SDRAW)
	fd_textforget();
	scrndraw_unstale(bit, sdraw.dirty);
#endif
	if ((gdc.mode1 & 0x02) || ((gdc.analog & 3) != 1) || (palevent.events >= PALEVENTMAX)) {
		(*(*sdrawfn))(&sdraw, height);
	}
	else {
		ret = rasterdraw(*sdrawfn, &sdraw, height);
	}

sddr_exit2:
	scrnmng_surfunlock(surf);

sddr_exit1:
	scanline_ready = 0;
	return(ret);
}

void scrndraw_redraw(void) {
#if defined(NP2_ASYNC_SDRAW)
	np2port_sdraw_wait();
#endif

	scrnmng_allflash();
	pal_change(1);
	dispsync_renewalmode();
	scrndraw_updateallline();
	pcstat.screenupdate = 1;
	//scrndraw_draw(1);
}

