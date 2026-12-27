#ifdef __cplusplus
extern "C" {
#endif

/* Tanmatsu port: GRPHDATASET4 converts one byte of each of the four planes (given as values) to eight
 * 4-bit pixels; GRPHDATASET reads them from VRAM. makegrph.c converts from line buffers with the
 * former (see grphline there). Each plane argument is evaluated once. */

#if (!defined(MEMOPTIMIZE)) || (MEMOPTIMIZE == 0)

extern	UINT32	grph_table[4*256*2];

#define GRPHDATASET4(d, b, r, g, e) {				\
	UINT dat;										\
	UINT32 l32, r32;								\
	dat = (b);										\
	l32 = grph_table[dat*2 + 0*0x200 + 0];			\
	r32 = grph_table[dat*2 + 0*0x200 + 1];			\
	dat = (r);										\
	l32 += grph_table[dat*2 + 1*0x200 + 0];			\
	r32 += grph_table[dat*2 + 1*0x200 + 1];			\
	dat = (g);										\
	l32 += grph_table[dat*2 + 2*0x200 + 0];			\
	r32 += grph_table[dat*2 + 2*0x200 + 1];			\
	dat = (e);										\
	l32 += grph_table[dat*2 + 3*0x200 + 0];			\
	r32 += grph_table[dat*2 + 3*0x200 + 1];			\
	(d)[0] = l32;									\
	(d)[1] = r32;									\
}

#elif (MEMOPTIMIZE == 1)						// for Mac

extern	UINT32	grph_table1[256*2];

#define GRPHDATASET4(d, b, r, g, e) {				\
	UINT dat;										\
	UINT32 l32, r32;								\
	dat = (b);										\
	l32 = grph_table1[dat*2 + 0];					\
	r32 = grph_table1[dat*2 + 1];					\
	dat = (r);										\
	l32 += grph_table1[dat*2 + 0] << 1;				\
	r32 += grph_table1[dat*2 + 1] << 1;				\
	dat = (g);										\
	l32 += grph_table1[dat*2 + 0] << 2;				\
	r32 += grph_table1[dat*2 + 1] << 2;				\
	dat = (e);										\
	l32 += grph_table1[dat*2 + 0] << 3;				\
	r32 += grph_table1[dat*2 + 1] << 3;				\
	(d)[0] = l32;									\
	(d)[1] = r32;									\
}

#else											// for ARM

extern	UINT32	grph_table0[16];

#define GRPHDATASET4(d, b, r, g, e) {				\
	UINT dat;										\
	UINT32 l32, r32;								\
	dat = (b);										\
	l32 = grph_table0[dat >> 4];					\
	r32 = grph_table0[dat & 15];					\
	dat = (r);										\
	l32 += grph_table0[dat >> 4] << 1;				\
	r32 += grph_table0[dat & 15] << 1;				\
	dat = (g);										\
	l32 += grph_table0[dat >> 4] << 2;				\
	r32 += grph_table0[dat & 15] << 2;				\
	dat = (e);										\
	l32 += grph_table0[dat >> 4] << 3;				\
	r32 += grph_table0[dat & 15] << 3;				\
	(d)[0] = l32;									\
	(d)[1] = r32;									\
}

#endif

#define GRPHDATASET(d, a)							\
	GRPHDATASET4((d), mem[(a) + VRAM_B], mem[(a) + VRAM_R],	\
	             mem[(a) + VRAM_G], mem[(a) + VRAM_E])

#ifdef __cplusplus
}
#endif
