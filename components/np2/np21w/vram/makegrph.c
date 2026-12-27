#include	"compiler.h"
#include	"cpucore.h"
#include	"pccore.h"
#include	"iocore.h"
#include	"vram.h"
#include	"scrndraw.h"
#include	"dispsync.h"
#include	"makegrph.h"
#include	"makegrph.mcr"
#include	"maketext.h"




#if (!defined(MEMOPTIMIZE)) || (MEMOPTIMIZE == 0)

	UINT32	grph_table[4*256*2];

void makegrph_initialize(void) {

	int		i, j;
	UINT8	bit;
	UINT32	tmp;

	tmp = 0;
	for (i=0; i<256; i++) {
#if defined(BYTESEX_LITTLE)
		for (bit=1; bit<0x10; bit<<=1)
#else
		for (bit=8; bit; bit>>=1)
#endif
		{
			tmp <<= 8;
			if (i & bit) {
				tmp++;
			}
		}
		for (j=0; j<4; j++, tmp<<=1) {
			grph_table[j*512+i*2+1] = tmp;
		}
#if defined(BYTESEX_LITTLE)
		for (; bit; bit<<=1)
#else
		for (bit=0x80; bit & 0xf0; bit>>=1)
#endif
		{
			tmp <<= 8;
			if (i & bit) {
				tmp++;
			}
		}
		for (j=0; j<4; j++, tmp<<=1) {
			grph_table[j*512+i*2+0] = tmp;
		}
	}
}

#elif (MEMOPTIMIZE == 1)

	UINT32	grph_table1[256*2];

void makegrph_initialize(void) {

	int		i;
	UINT8	bit;
	UINT32	tmp;

	tmp = 0;
	for (i=0; i<256; i++) {
#if defined(BYTESEX_LITTLE)
		for (bit=1; bit<0x10; bit<<=1)
#else
		for (bit=8; bit; bit>>=1)
#endif
		{
			tmp <<= 8;
			if (i & bit) {
				tmp++;
			}
		}
		grph_table1[i*2+1] = tmp;
#if defined(BYTESEX_LITTLE)
		for (; bit; bit<<=1)
#else
		for (bit=0x80; bit & 0xf0; bit>>=1)
#endif
		{
			tmp <<= 8;
			if (i & bit) {
				tmp++;
			}
		}
		grph_table1[i*2+0] = tmp;
	}
}

#else

	UINT32	grph_table0[16];

void makegrph_initialize(void) {

	int		i;
	UINT8	bit;
	UINT32	tmp;

	tmp = 0;
	for (i=0; i<16; i++) {
#if defined(BYTESEX_LITTLE)
		for (bit=1; bit<0x10; bit<<=1)
#else
		for (bit=8; bit; bit>>=1)
#endif
		{
			tmp <<= 8;
			if (i & bit) {
				tmp++;
			}
		}
		grph_table0[i] = tmp;
	}
}
#endif


/*
 * Tanmatsu port: line-buffered conversion, and conversion on the other CPU core.
 *
 * The four planes lie a multiple of 32 KB apart (VRAM_B/R/G/E), so the same offset of every plane maps
 * to the same set of a cache with 32 KB ways. The ESP32-P4 L1 data cache has two such ways: reading the
 * planes byte by byte in turn (GRPHDATASET) missed on almost every load, and redrawing a whole
 * 640x400 screen took 17 ms. grphline copies the needed part of a line of each plane (and of the
 * update flags) into local buffers first, one sequential copy per plane, then converts from those.
 * Only the bytes the display shows are converted (MKGRPHCTX.nb: 80 of the TEXTXMAX = 128 bytes of a
 * line on a 640-dot screen).
 * (That is the memory image of the 286 engine. In the 386 engine each plane lies 8 KB further on than
 * the one before, see i386c/cpumem.h: there the planes of a page do not share cache sets. The conversion
 * is the same for both: it takes the plane addresses from VRAM_B/R/G/E and VRAM_STEP.)
 *
 * makegrph() converts at once, as before. makegrph_defer() (NP2_ASYNC_SDRAW) only takes a snapshot of
 * what the conversion needs: the GDC scroll parameters, the update flags of the page (which it clears
 * as makegrph() would) and a copy of the plane bytes the conversion will read (snap: the same walk
 * over the lines, copying instead of converting; a few hundred microseconds for a busy screen, against
 * several milliseconds for the conversion). makegrph_runpending() converts from that snapshot later,
 * on the screen conversion worker of the other core (see scrndraw.c), or at once when the screen is
 * drawn synchronously. The copy is needed because drawscreen runs just before the vsync interrupt:
 * a game that flips pages starts redrawing the page just shown as soon as the interrupt comes, while
 * the worker would still be reading it. Until the job has run, the snapshot and the converted planes
 * must not be touched: the emulator task waits for the worker before it draws the next frame
 * (np2port_sdraw_wait), and makegrph_defer is only called then.
 */
typedef struct {
	UINT8			scroll[16];		/* gdc.s.para[GDC_SCROLL ...]: the four scroll areas */
	UINT			pitch;			/* gdc.s.para[GDC_PITCH] */
	UINT			lr;				/* lines per row */
	UINT			mode1;			/* gdc.mode1 */
	UINT			areas;			/* scroll areas in use: 2 with the uPD72020, 4 */
	UINT			vbp;			/* dsync.grph_vbp */
	UINT			ymax;			/* dsync.grphymax */
	UINT			vad;			/* dsync.grphvad */
	UINT			nb;				/* bytes converted per line */
	int				page;
	int				alldraw;
	const UINT8		*upd;			/* the update flags of the page (alldraw: unused) */
	const UINT8		*vram[4];		/* the B, R, G and E planes of the page (0x8000 bytes each) */
	const UINT8		*src[4];		/* the planes the conversion reads: vram, or the snapshot */
} MKGRPHCTX;

static void grph_copyline(UINT8 *dst, const UINT8 *base, UINT off, UINT len) {

	UINT	n;

	n = 0x8000 - off;
	if (n >= len) {
		memcpy(dst, base + off, len);
	}
	else {
		memcpy(dst, base + off, n);
		memcpy(dst + n, base, len - n);
	}
}

/* The bytes of line vc to convert: with dirty = 0 the first nb bytes; otherwise the bytes from the
 * first to the last one whose update flags (upd) have a bit of dirty (a clean byte in between
 * converts to what the converted line already holds). FALSE if there are none. */
static BOOL grphrange(UINT vc, REG8 dirty, const UINT8 *upd, UINT nb, UINT *pfirst, UINT *plast) {

	UINT8	lb[TEXTXMAX] __attribute__((aligned(4)));
	UINT	first;
	UINT	last;

	first = 0;
	last = nb;
	if (dirty) {
		grph_copyline(lb, upd, vc, last);
		while ((first < last) && (!(lb[first] & dirty))) {
			first++;
		}
		if (first == last) {
			return(FALSE);
		}
		while (!(lb[last - 1] & dirty)) {
			last--;
		}
	}
	*pfirst = first;
	*plast = last;
	return(TRUE);
}

#if defined(NP2_ASYNC_SDRAW)
/* the plane snapshot of makegrph_defer: the same addresses as the planes; the stride is not a
 * multiple of 32 KB, so the four planes do not share cache sets */
#define	SNAP_STRIDE		(0x8000 + 64)
static UINT8	snap[4 * SNAP_STRIDE] __attribute__((aligned(64)));

/* The plan of the deferred conversion: for each display line the bytes grphline would convert, found
 * once by makegrph_defer (on the emulator core). With it the snapshot is taken one plane after the
 * other (a line of each plane in turn missed the L1 data cache on every access: the planes share its
 * sets, and the copy of a busy screen took 3 ms), and the conversion on the worker core needs neither
 * the update flags nor a second search for the changed bytes. */
typedef struct {
	UINT16	vc;						/* address of the line in the planes */
	UINT8	first;					/* bytes first..last-1 of the line are converted */
	UINT8	last;
} GRPHPLAN;

static GRPHPLAN	plan[SURFACE_HEIGHT];
static UINT8	plan_flag[SURFACE_HEIGHT];	/* MAKEGRPH_PLAN_xxx; zero outside plan_y0..plan_y1-1 */
static UINT		plan_y0;
static UINT		plan_y1;

/* grphrange; in the usual case (line does not wrap, word aligned) it looks at four flags at a time */
static BOOL grphrange_plan(UINT vc, REG8 dirty, const UINT8 *upd, UINT nb, UINT *pfirst, UINT *plast) {

#if defined(BYTESEX_LITTLE)
	if ((dirty) && (!((vc | nb) & 3)) && (nb) && ((vc + nb) <= 0x8000)) {
		const UINT32	*w = (const UINT32 *)(upd + vc);
		const UINT32	m = (UINT32)dirty * 0x01010101;
		const UINT		nw = nb >> 2;
		UINT			i;
		UINT			j;
		UINT			pos;
		UINT32			v;

		i = 0;
		while ((i < nw) && (!(w[i] & m))) {
			i++;
		}
		if (i == nw) {
			return(FALSE);
		}
		v = w[i] & m;
		pos = i << 2;
		while (!(v & 0xff)) {
			v >>= 8;
			pos++;
		}
		*pfirst = pos;
		j = nw - 1;
		while (!(w[j] & m)) {
			j--;
		}
		v = w[j] & m;
		pos = (j << 2) + 4;
		while (!(v & 0xff000000)) {
			v <<= 8;
			pos--;
		}
		*plast = pos;
		return(TRUE);
	}
#endif
	return(grphrange(vc, dirty, upd, nb, pfirst, plast));
}

/* notes the bytes of display line liney (line vc of the planes) that grphline would convert */
static BOOL grphline_plan(UINT32 *p, UINT vc, const MKGRPHCTX *c, REG8 dirty, UINT liney) {

	UINT	first;
	UINT	last;

	(void)p;
	if (!grphrange_plan(vc, dirty, c->upd, c->nb, &first, &last)) {
		return(FALSE);
	}
	plan[liney].vc = (UINT16)vc;
	plan[liney].first = (UINT8)first;
	plan[liney].last = (UINT8)last;
	plan_flag[liney] |= MAKEGRPH_PLAN_CONV;
	return(TRUE);
}

/* notes the address of display line liney (line vc of the planes) and whether a byte of it changed:
 * the plan of a direct frame, whose lines are rendered whole (c->upd = NULL: nothing changed) */
static BOOL grphline_dplan(UINT32 *p, UINT vc, const MKGRPHCTX *c, REG8 dirty, UINT liney) {

	UINT	first;
	UINT	last;

	(void)p;
	plan[liney].vc = (UINT16)vc;
	plan[liney].first = 0;
	plan[liney].last = (UINT8)c->nb;
	if ((c->upd == NULL) || (!grphrange_plan(vc, dirty, c->upd, c->nb, &first, &last))) {
		return(FALSE);
	}
	plan_flag[liney] |= MAKEGRPH_PLAN_CONV;
	return(TRUE);
}

/* copies the bytes first..last-1 of the plan's lines that have a flag of mask from the planes into the
 * snapshot, one plane after the other */
static void plan_snapshot(const MKGRPHCTX *c, REG8 mask) {

const UINT8	*s;
	UINT8	*d;
	UINT	i;
	UINT	y;
	UINT	off;
	UINT	len;
	UINT	n;
	UINT	e;
	BOOL	words;

	for (i=0; i<4; i++) {
		s = c->vram[i];
		d = snap + i * SNAP_STRIDE;
		words = (((UINTPTR)s & 3) == 0);
		for (y=plan_y0; y<plan_y1; y++) {
			if (!(plan_flag[y] & mask)) {
				continue;
			}
			off = LOW15(plan[y].vc + plan[y].first);
			len = plan[y].last - plan[y].first;
			n = 0x8000 - off;
			if (n < len) {							/* the line wraps */
				memcpy(d + off, s + off, n);
				memcpy(d, s, len - n);
			}
			else if (words) {						/* whole words: a few bytes more, never past the plane */
				e = (off + len + 3) & ~3U;
				off &= ~3U;
				do {
					*(UINT32 *)(d + off) = *(const UINT32 *)(s + off);
					off += 4;
				} while(off < e);
			}
			else {
				memcpy(d + off, s + off, len);
			}
		}
	}
}
#endif

/* Converts line vc of the planes c->src into p (the bytes grphrange chooses). Returns FALSE if
 * nothing was converted. */
static BOOL grphline(UINT32 *p, UINT vc, const MKGRPHCTX *c, REG8 dirty, UINT liney) {

	UINT8	lb[4][TEXTXMAX] __attribute__((aligned(4)));
	UINT	first;
	UINT	last;
	UINT	len;
	UINT	off;
	UINT	i;

	(void)liney;
	if (!grphrange(vc, dirty, c->upd, c->nb, &first, &last)) {
		return(FALSE);
	}
	len = last - first;
	off = LOW15(vc + first);
	grph_copyline(lb[0] + first, c->src[0], off, len);
	grph_copyline(lb[1] + first, c->src[1], off, len);
	grph_copyline(lb[2] + first, c->src[2], off, len);
	grph_copyline(lb[3] + first, c->src[3], off, len);
	p += first * 2;
	for (i=first; i<last; i++, p+=2) {
		GRPHDATASET4(p, lb[0][i], lb[1][i], lb[2][i], lb[3][i]);
	}
	return(TRUE);
}

typedef BOOL (*GRPHLINEFN)(UINT32 *p, UINT vc, const MKGRPHCTX *c, REG8 dirty, UINT liney);

/* Walks the lines of the page described by c and calls fn for each: grphline converts the page into
 * np2_vram[page] and sets dbit in dirty[] for each line that changed (the original set
 * renewal_line); grphline_plan notes what grphline would convert (dirty = NULL). */
static void makegrph_exec(const MKGRPHCTX *c, UINT8 *dirty, REG8 dbit, GRPHLINEFN fn) {

	UINT32	*vm;
	UINT	liney;
	REG8	flag;
	UINT	area;
	UINT	gpos;
	UINT	vad;
	UINT	remain;
	UINT	pitch;
	UINT	mul;

	vm = (UINT32 *)(np2_vram[c->page] + c->vad);
	liney = c->vbp;
	flag = (c->alldraw) ? 0 : ((c->page) ? 2 : 1);
	if (liney >= c->ymax) {
		return;
	}
	for (area=0; ; area++) {
		gpos = (area % c->areas) * 4;
		vad = LOADINTELWORD(c->scroll + gpos + 0);
		vad = LOW15(vad << 1);
		remain = LOADINTELWORD(c->scroll + gpos + 2);
		pitch = c->pitch;
		if (!(remain & (1 << 14))) {
			pitch <<= 1;
		}
		pitch &= 0xfe;
		remain = LOW14(remain) >> 4;
		mul = c->lr;
		while(1) {
			if ((!(liney & 1)) || (!(c->mode1 & 0x10))) {
				if ((*fn)(vm, vad, c, flag, liney) && (dirty)) {
					dirty[liney] |= dbit;
				}
			}
			if ((!flag) && (dirty)) {
				dirty[liney] |= dbit;		/* every line, as before */
			}
			liney++;
			if (liney >= c->ymax) {
				return;
			}
			vm += TEXTXMAX * 2;
			remain--;
			if (!remain) {
				break;
			}
			mul--;
			if (!mul) {
				mul = c->lr;
				vad = LOW15(vad + pitch);
			}
		}
	}
}

/* Fills c from the current GDC and display state. Converts only the shown width; a page last
 * converted at another width is redrawn in full (the bytes past the old width hold old data). */
/* The slave GDC's parameters for the plans that are made (NULL: gdc.s.para): pccore.c sets the ones the GDC
 * is about to have for a picture it takes at a page flip (gdc_slavepreview), around the draw. */
static const UINT8	*setup_para;

void makegrph_setpara(const UINT8 *para) {

	setup_para = para;
}

const UINT8 *makegrph_getpara(void) {

	return((setup_para != NULL) ? setup_para : gdc.s.para);
}

static void makegrph_setup(MKGRPHCTX *c, int page, int alldraw) {

	static UINT	nb_page[2];
	UINT		nb;
	UINT8		*base;
	int			i;

	const UINT8	*para = (setup_para != NULL) ? setup_para : gdc.s.para;

	CopyMemory(c->scroll, para + GDC_SCROLL, sizeof(c->scroll));
	c->pitch = para[GDC_PITCH];
	c->lr = (para[GDC_CSRFORM] & 0x1f) + 1;
	c->mode1 = gdc.mode1;
	c->areas = (np2cfg.uPD72020) ? 2 : 4;
	c->vbp = dsync.grph_vbp;
	c->ymax = dsync.grphymax;
	c->vad = dsync.grphvad;
	nb = (dsync.scrnxmax + 7) >> 3;
	if ((nb == 0) || (nb > TEXTXMAX)) {
		nb = TEXTXMAX;
	}
	if (nb_page[page & 1] != nb) {
		nb_page[page & 1] = nb;
		alldraw = 1;
	}
	c->nb = nb;
	c->page = page & 1;
	c->alldraw = alldraw;
	c->upd = vramupdate;
	base = mem + ((c->page) ? VRAM_STEP : 0);
	c->vram[0] = base + VRAM_B;
	c->vram[1] = base + VRAM_R;
	c->vram[2] = base + VRAM_G;
	c->vram[3] = base + VRAM_E;
	for (i=0; i<4; i++) {
		c->src[i] = c->vram[i];
	}
}

static void clearupdate(int page) {

	const UINT32	mask = (page) ? 0x02020202 : 0x01010101;
	int				i;

	for (i=0; i<0x8000; i+=4) {
		*(UINT32 *)(vramupdate + i) &= ~mask;
	}
}

#if defined(NP2_ASYNC_SDRAW)
/* np2_vram[page] does not hold the page: direct frames (makegrph_defer) were drawn around it. The next
 * conversion into it is a full one. */
static UINT8		n_stale[2];
#endif

void VRAMCALL makegrph(int page, int alldraw) {

	MKGRPHCTX	c;

#if defined(NP2_ASYNC_SDRAW)
	if (n_stale[page & 1]) {
		n_stale[page & 1] = 0;
		alldraw = 1;
	}
#endif
	makegrph_setup(&c, page, alldraw);
	makegrph_exec(&c, renewal_line, (REG8)((c.page) ? 2 : 1), grphline);
	clearupdate(c.page);
}

#if defined(NP2_ASYNC_SDRAW)
static MKGRPHCTX	pending;
static BOOL			pending_set;
static BOOL			pending_direct;
static UINT8		pending_upd[0x8000] __attribute__((aligned(4)));

static void plan_begin(void) {

	ZeroMemory(plan_flag, sizeof(plan_flag));
	plan_y0 = pending.vbp;
	plan_y1 = pending.ymax;
	if (plan_y1 > SURFACE_HEIGHT) {
		plan_y1 = SURFACE_HEIGHT;
	}
	if (plan_y0 >= plan_y1) {
		plan_y0 = 0;
		plan_y1 = 0;
	}
}

static void plan_markall(void) {

	UINT	y;

	if (pending.alldraw) {
		for (y=plan_y0; y<plan_y1; y++) {
			plan_flag[y] |= MAKEGRPH_PLAN_MARK;		/* every line, as makegrph_exec does */
		}
	}
}

/* The plan of a direct frame: the address of every line in the planes and, with takeflags, which lines
 * changed (the update flags of the page are cleared, as makegrph() does). Nothing is copied yet:
 * makegrph_directsnap() does that when the caller knows which lines it draws. */
static void direct_plan(int page, int alldraw, BOOL takeflags) {

	int		i;

	makegrph_setup(&pending, page, alldraw);
	if (!takeflags) {
		pending.alldraw = 0;
		pending.upd = NULL;
	}
	plan_begin();
	if (plan_y0 < plan_y1) {
		makegrph_exec(&pending, NULL, 0, grphline_dplan);
		plan_markall();
	}
	if (takeflags) {
		clearupdate(pending.page);
	}
	for (i=0; i<4; i++) {
		pending.src[i] = snap + i * SNAP_STRIDE;
	}
	pending_direct = TRUE;
	pending_set = TRUE;
	n_stale[pending.page] = 1;
}

/* direct: the frame will be drawn by the direct screen conversion (scrndraw_directmode()), which reads
 * the planes of the lines it draws and leaves np2_vram alone */
void makegrph_defer(int page, int alldraw, int direct) {

	const UINT32	mask = (page & 1) ? 0x02020202 : 0x01010101;
	UINT32			w;
	int				i;

	if (pending_set) {					/* the last one was never drawn: convert it now */
		makegrph_runpending(renewal_line, 0xff);
	}
	if (direct) {
		direct_plan(page, alldraw, TRUE);
		return;
	}
	if (n_stale[page & 1]) {
		n_stale[page & 1] = 0;
		alldraw = 1;
	}
	makegrph_setup(&pending, page, alldraw);
	/* take the update flags of the page and clear them in one pass */
	for (i=0; i<0x8000; i+=4) {
		w = *(UINT32 *)(vramupdate + i);
		*(UINT32 *)(pending_upd + i) = w & mask;
		*(UINT32 *)(vramupdate + i) = w & ~mask;
	}
	pending.upd = pending_upd;
	/* note the bytes the conversion will read and copy them: the game may overwrite them right away */
	plan_begin();
	if (plan_y0 < plan_y1) {
		makegrph_exec(&pending, NULL, 0, grphline_plan);
		plan_markall();
		plan_snapshot(&pending, MAKEGRPH_PLAN_CONV);
	}
	for (i=0; i<4; i++) {
		pending.src[i] = snap + i * SNAP_STRIDE;
	}
	pending_direct = FALSE;
	pending_set = TRUE;
}

/* A direct plan for a frame in which the page did not change (the caller draws lines for another
 * reason: text, palette). Only if nothing is pending. */
void makegrph_directplan(int page) {

	if (!pending_set) {
		direct_plan(page, 0, FALSE);
	}
}

BOOL makegrph_pendingdirect(void) {

	return((pending_set) && (pending_direct));
}

/* Direct plan: the planes of the lines that changed and of those with a flag in dirty[] are what the
 * drawing reads (makegrph_directline). They are copied, unless live: then the drawing reads the planes
 * of the page themselves, and the caller sees to it that nothing writes them until it is done
 * (scrndraw.c, scrndraw_live). */
void makegrph_directsnap(const UINT8 *dirty, BOOL live) {

	UINT	y;
	int		i;

	if ((!pending_set) || (!pending_direct)) {
		return;
	}
	for (y=plan_y0; y<plan_y1; y++) {
		if ((plan_flag[y]) || (dirty[y])) {
			plan_flag[y] |= MAKEGRPH_PLAN_ROW;
		}
	}
	if (live) {
		for (i=0; i<4; i++) {
			pending.src[i] = pending.vram[i];
		}
		for (y=plan_y0; y<plan_y1; y++) {
			if (plan_flag[y] & MAKEGRPH_PLAN_ROW) {
				plan_flag[y] |= MAKEGRPH_PLAN_MARK;		/* as plan_snapshot does */
			}
		}
		return;
	}
	for (i=0; i<4; i++) {
		pending.src[i] = snap + i * SNAP_STRIDE;
	}
	plan_snapshot(&pending, MAKEGRPH_PLAN_ROW);
}

/* Direct plan: the flags of line y and, with MAKEGRPH_PLAN_ROW, the bytes of its four planes (rows[];
 * tmp, 4 * TEXTXMAX bytes, holds them if the line wraps around the end of the planes). 0: the line is
 * not part of the graphics screen (it is blank). */
REG8 makegrph_directline(UINT y, const UINT8 **rows, UINT8 *tmp) {

	REG8	f;
	UINT	off;
	UINT	len;
	int		i;

	if ((!pending_set) || (!pending_direct) || (y < plan_y0) || (y >= plan_y1)) {
		return(0);
	}
	f = plan_flag[y];
	if (f & MAKEGRPH_PLAN_ROW) {
		off = LOW15(plan[y].vc);
		len = pending.nb;
		for (i=0; i<4; i++) {
			if ((off + len) <= 0x8000) {
				rows[i] = pending.src[i] + off;
			}
			else {
				grph_copyline(tmp + i * TEXTXMAX, pending.src[i], off, len);
				rows[i] = tmp + i * TEXTXMAX;
			}
		}
	}
	return(f);
}

/* bytes of a line of the pending plan */
UINT makegrph_pendingbytes(void) {

	return((pending_set) ? pending.nb : 0);
}

/* converts the pages (bit 0, bit 1) in full from the planes into np2_vram and sets their bits, masked with
 * mask, in dirty[] for every line; the update flags stay as they are */
void makegrph_unstale(REG8 pages, UINT8 *dirty, REG8 mask) {

	MKGRPHCTX	c;
	int			page;

	for (page=0; page<2; page++) {
		if (pages & (1 << page)) {
			n_stale[page] = 0;
			makegrph_setup(&c, page, 1);
			makegrph_exec(&c, dirty, (REG8)((1 << page) & mask), grphline);
		}
	}
}

/* Those of pages (bit 0, bit 1) whose np2_vram is stale. The caller has them converted in full before
 * it draws: they are not stale any more. */
REG8 makegrph_takestale(REG8 pages) {

	REG8	ret;

	ret = 0;
	if ((pages & 1) && (n_stale[0])) {
		n_stale[0] = 0;
		ret |= 1;
	}
	if ((pages & 2) && (n_stale[1])) {
		n_stale[1] = 0;
		ret |= 2;
	}
	return(ret);
}

/* converts line y of the plan from the snapshot into np2_vram (what grphline does) */
static void plan_convline(UINT y) {

	UINT8	lb[4][TEXTXMAX] __attribute__((aligned(4)));
const UINT8	*s0;
const UINT8	*s1;
const UINT8	*s2;
const UINT8	*s3;
	UINT32	*p;
	UINT	len;
	UINT	off;
	UINT	i;

	len = plan[y].last - plan[y].first;
	off = LOW15(plan[y].vc + plan[y].first);
	if ((off + len) <= 0x8000) {
		s0 = pending.src[0] + off;
		s1 = pending.src[1] + off;
		s2 = pending.src[2] + off;
		s3 = pending.src[3] + off;
	}
	else {
		grph_copyline(lb[0], pending.src[0], off, len);
		grph_copyline(lb[1], pending.src[1], off, len);
		grph_copyline(lb[2], pending.src[2], off, len);
		grph_copyline(lb[3], pending.src[3], off, len);
		s0 = lb[0];
		s1 = lb[1];
		s2 = lb[2];
		s3 = lb[3];
	}
	p = (UINT32 *)(np2_vram[pending.page] + pending.vad);
	p += (y - pending.vbp) * (TEXTXMAX * 2) + plan[y].first * 2;
	for (i=0; i<len; i++, p+=2) {
		GRPHDATASET4(p, s0[i], s1[i], s2[i], s3[i]);
	}
}

void makegrph_droppending(void) {

	pending_set = FALSE;
	pending_direct = FALSE;
}

REG8 makegrph_pending(void) {

	if (!pending_set) {
		return(0);
	}
	return((REG8)((pending.page) ? 2 : 1));
}

void makegrph_runpending(UINT8 *dirty, REG8 mask) {

	REG8	dbit;
	REG8	f;
	UINT	y;

	if ((pending_set) && (pending_direct)) {
		/* A direct plan that is not drawn directly after all. Its update flags are gone and nothing was
		 * copied: convert the whole page from the planes. Only the emulator core may get here, in the
		 * drawscreen call that made the plan or a later one. */
		MKGRPHCTX	c;

		pending_set = FALSE;
		pending_direct = FALSE;
		n_stale[pending.page] = 0;
		makegrph_setup(&c, pending.page, 1);
		makegrph_exec(&c, dirty, (REG8)(((c.page) ? 2 : 1) & mask), grphline);
		return;
	}
	if (pending_set) {
		pending_set = FALSE;
		dbit = (REG8)(((pending.page) ? 2 : 1) & mask);
		for (y=plan_y0; y<plan_y1; y++) {
			f = plan_flag[y];
			if (f & MAKEGRPH_PLAN_CONV) {
				plan_convline(y);
			}
			if ((f) && (dirty)) {
				dirty[y] |= dbit;
			}
		}
	}
}

/* The same line by line, for a caller that goes on with each line while it is in the cache: converts
 * line y if the plan has it; returns its MAKEGRPH_PLAN_xxx flags and the dots converted (*px0..*px1-1).
 * makegrph_droppending() ends it. */
REG8 makegrph_pendline(UINT y, UINT *px0, UINT *px1) {

	REG8	f;

	if ((!pending_set) || (pending_direct) || (y < plan_y0) || (y >= plan_y1)) {
		return(0);
	}
	f = plan_flag[y];
	if (f & MAKEGRPH_PLAN_CONV) {
		plan_convline(y);
		*px0 = plan[y].first * 8;
		*px1 = plan[y].last * 8;
	}
	return(f);
}
#endif

/*
 * Real Scanlines: 指定した時点のGDCスクロール設定とVRAMから1ラインだけ生成する。
 * 従来のmakegrph()とvramupdate[]には触れない（通常描画への影響を避ける）。
 * 現段階では640x400系の通常16色プレーン表示で使用する。
 */
void makegrph_scanline(int page, UINT y, UINT8 *dst) {
	UINT line, top, lr, i, pos, vad, remain, pitch, delta, vc;
	UINT32 *p;

	ZeroMemory(dst, SURFACE_WIDTH);
	top = dsync.grph_vbp;
	if ((y < top) || (y >= dsync.grphymax)) {
		return;
	}
	line = top;
	lr = (gdc.s.para[GDC_CSRFORM] & 0x1f) + 1;
	/* uPD72020ではスクロール領域0,1だけを反復する。 */
	for (i = 0; (i < 512) && (line < dsync.grphymax); i++) {
		pos = (i & (np2cfg.uPD72020 ? 1 : 3)) * 4;
		vad = LOW15(LOADINTELWORD(gdc.s.para + GDC_SCROLL + pos) << 1);
		remain = LOADINTELWORD(gdc.s.para + GDC_SCROLL + pos + 2);
		pitch = gdc.s.para[GDC_PITCH];
		if (!(remain & (1 << 14))) {
			pitch <<= 1;
		}
		pitch &= 0xfe;
		remain = LOW14(remain) >> 4;
		if (!remain || remain > (dsync.grphymax - line)) {
			remain = dsync.grphymax - line;
		}
		if (y < line + remain) {
			delta = y - line;
			vad = LOW15(vad + (delta / lr) * pitch);
			vc = vad + (page ? VRAM_STEP : 0);
			p = (UINT32 *)dst;
			for (i = 0; i < TEXTXMAX; i++) {
				GRPHDATASET(p, vc);
				vc = (vc & ~0x7fff) | LOW15((vc & 0x7fff) + 1);
				p += 2;
			}
			return;
		}
		line += remain;
	}
}
