
enum {
	GRPHXMAX	= 80,
	GRPHYMAX	= 400
};


#ifdef __cplusplus
extern "C" {
#endif

void makegrph_initialize(void);
void VRAMCALL makegrph(int page, int alldraw);
void makegrph_scanline(int page, UINT y, UINT8 *dst);

/* Tanmatsu port: deferred conversion (see makegrph.c). makegrph_pending() returns the renewal bit
 * of the page waiting for conversion (1 or 2), or 0. makegrph_runpending() converts it and sets
 * that bit, masked with mask, in dirty[] for each changed line.
 * A direct plan (makegrph_defer(.., direct), makegrph_directplan) is for the direct screen conversion
 * of scrndraw.c, which renders whole lines from the planes and does not use np2_vram. */
enum {
	MAKEGRPH_PLAN_CONV	= 1,		/* (part of) the line changed */
	MAKEGRPH_PLAN_MARK	= 2,		/* the line is redrawn: the whole page is */
	MAKEGRPH_PLAN_ROW	= 4			/* direct plan: the planes of the line were copied */
};
void makegrph_defer(int page, int alldraw, int direct);
REG8 makegrph_pending(void);
void makegrph_droppending(void);
REG8 makegrph_pendline(UINT y, UINT *px0, UINT *px1);
void makegrph_runpending(UINT8 *dirty, REG8 mask);
void makegrph_directplan(int page);
BOOL makegrph_pendingdirect(void);
void makegrph_directsnap(const UINT8 *dirty, BOOL live);
void makegrph_setpara(const UINT8 *para);
const UINT8 *makegrph_getpara(void);
REG8 makegrph_directline(UINT y, const UINT8 **rows, UINT8 *tmp);
UINT makegrph_pendingbytes(void);
REG8 makegrph_takestale(REG8 pages);
void makegrph_unstale(REG8 pages, UINT8 *dirty, REG8 mask);

#ifdef __cplusplus
}
#endif

