#include	"compiler.h"
#include	"cpucore.h"
#include	"pccore.h"
#include	"iocore.h"
#include	"memvram.h"
#include	"vram.h"


// ---- macros

// Tanmatsu port: the plain handlers get the guest address (a8000-bffff, e0000-e7fff) and do not know the
// plane. With VRAM_RELOCATED (i386c/cpumem.h) the byte of page 0 is at mem[VRAM_PLAINBIAS +
// VRAM_PLAINOFS(a)]; otherwise the planes lie at their guest addresses and the macros are the original
// ones. (The GRCG handlers below use LOW15(a) + VRAM_x and need no change.) A handler is only called for
// an access inside one plane: 16-bit ones never at offset 0x7fff.
#if defined(VRAM_RELOCATED)

#define	VRAMPLAIN(p, a)		(mem + (VRAM_PLAINBIAS + ((p) * VRAM_STEP)) + VRAM_PLAINOFS(a))

#define	VRAMRD8(p, a) {												\
	CPU_REMCLOCK -= MEMWAIT_VRAM;									\
	return(*VRAMPLAIN(p, a));										\
}

#define VRAMRD16(p, a) {											\
const UINT8	*vram;													\
	CPU_REMCLOCK -= MEMWAIT_VRAM;									\
	vram = VRAMPLAIN(p, a);											\
	return(LOADINTELWORD(vram));									\
}

#define VRAMWR8(p, a, v) {											\
	CPU_REMCLOCK -= MEMWAIT_VRAM;									\
	*VRAMPLAIN(p, a) = (UINT8)(v);									\
	vramupdate[LOW15(a)] |= (1 << (p));								\
	gdcs.grphdisp |= (1 << (p));									\
}

#define VRAMWR16(p, a, v) {											\
	UINT8	*vram;													\
	CPU_REMCLOCK -= MEMWAIT_VRAM;									\
	vram = VRAMPLAIN(p, a);											\
	STOREINTELWORD(vram, (v));										\
	vramupdate[LOW15(a)] |= (1 << (p));								\
	vramupdate[LOW15((a) + 1)] |= (1 << (p));						\
	gdcs.grphdisp |= (1 << (p));									\
}

#else	// !VRAM_RELOCATED

#define	VRAMRD8(p, a) {												\
	CPU_REMCLOCK -= MEMWAIT_VRAM;									\
	return(mem[(a) + ((p) * VRAM_STEP)]);							\
}

#define VRAMRD16(p, a) {											\
	CPU_REMCLOCK -= MEMWAIT_VRAM;									\
	return(LOADINTELWORD(mem + (a) + ((p) * VRAM_STEP)));			\
}

#define VRAMWR8(p, a, v) {											\
	CPU_REMCLOCK -= MEMWAIT_VRAM;									\
	mem[(a) + ((p) * VRAM_STEP)] = (UINT8)(v);						\
	vramupdate[LOW15(a)] |= (1 << (p));								\
	gdcs.grphdisp |= (1 << (p));									\
}

#define VRAMWR16(p, a, v) {											\
	CPU_REMCLOCK -= MEMWAIT_VRAM;									\
	STOREINTELWORD(mem + (a) + ((p) * VRAM_STEP), (v));				\
	vramupdate[LOW15(a)] |= (1 << (p));								\
	vramupdate[LOW15((a) + 1)] |= (1 << (p));						\
	gdcs.grphdisp |= (1 << (p));									\
}

#endif	// VRAM_RELOCATED


/* Tanmatsu port: RMWWR8/RMWWR16 with the mode register and the tile bytes read once and one load and one
 * store per VRAM byte (the bytes are still updated one by one, in the original order; the original macros
 * reloaded grcg.* after every store, which the compiler cannot prove unnecessary). Same results. */
#define RMWWR8(p, a, v) {											\
	UINT	mask;													\
	UINT	mode;													\
	UINT8	*vram;													\
	CPU_REMCLOCK -= MEMWAIT_GRCG;									\
	mask = (UINT8)~value;											\
	(a) = LOW15((a));												\
	vramupdate[(a)] |= (1 << (p));									\
	gdcs.grphdisp |= (1 << (p));									\
	vram = mem + (a) + ((p) * VRAM_STEP);							\
	mode = grcg.modereg;											\
	if (!(mode & 1)) {												\
		vram[VRAM_B] = (UINT8)((vram[VRAM_B] & mask) | ((v) & grcg.tile[0].b[0]));	\
	}																\
	if (!(mode & 2)) {												\
		vram[VRAM_R] = (UINT8)((vram[VRAM_R] & mask) | ((v) & grcg.tile[1].b[0]));	\
	}																\
	if (!(mode & 4)) {												\
		vram[VRAM_G] = (UINT8)((vram[VRAM_G] & mask) | ((v) & grcg.tile[2].b[0]));	\
	}																\
	if (!(mode & 8)) {												\
		vram[VRAM_E] = (UINT8)((vram[VRAM_E] & mask) | ((v) & grcg.tile[3].b[0]));	\
	}																\
}

#define RMWWR16_PLANE(ofs, t) {										\
	const UINT	tile_ = (t);										\
	vram[(ofs) + 0] = (UINT8)((vram[(ofs) + 0] & nlo_) | (lo_ & tile_));	\
	vram[(ofs) + 1] = (UINT8)((vram[(ofs) + 1] & nhi_) | (hi_ & tile_));	\
}

#define RMWWR16(p, a, v) {											\
	UINT8	*vram;													\
	UINT	mode;													\
	UINT	lo_, hi_, nlo_, nhi_;									\
	CPU_REMCLOCK -= MEMWAIT_GRCG;									\
	(a) = LOW15((a));												\
	vramupdate[(a) + 0] |= (1 << (p));								\
	vramupdate[(a) + 1] |= (1 << (p));								\
	gdcs.grphdisp |= (1 << (p));									\
	vram = mem + (a) + ((p) * VRAM_STEP);							\
	mode = grcg.modereg;											\
	lo_ = (UINT8)(v);												\
	hi_ = (UINT8)((v) >> 8);										\
	nlo_ = lo_ ^ 0xff;												\
	nhi_ = hi_ ^ 0xff;												\
	if (!(mode & 1)) {												\
		RMWWR16_PLANE(VRAM_B, grcg.tile[0].b[0])					\
	}																\
	if (!(mode & 2)) {												\
		RMWWR16_PLANE(VRAM_R, grcg.tile[1].b[0])					\
	}																\
	if (!(mode & 4)) {												\
		RMWWR16_PLANE(VRAM_G, grcg.tile[2].b[0])					\
	}																\
	if (!(mode & 8)) {												\
		RMWWR16_PLANE(VRAM_E, grcg.tile[3].b[0])					\
	}																\
}


#define TDWWR8(p, a, v) {											\
	UINT8	*vram;													\
	CPU_REMCLOCK -= MEMWAIT_GRCG;									\
	(a) = LOW15(a);													\
	vramupdate[(a)] |= (1 << (p));									\
	gdcs.grphdisp |= (1 << (p));									\
	vram = mem + (a) + ((p) * VRAM_STEP);							\
	if (!(grcg.modereg & 1)) {										\
		vram[VRAM_B] = grcg.tile[0].b[0];							\
	}																\
	if (!(grcg.modereg & 2)) {										\
		vram[VRAM_R] = grcg.tile[1].b[0];							\
	}																\
	if (!(grcg.modereg & 4)) {										\
		vram[VRAM_G] = grcg.tile[2].b[0];							\
	}																\
	if (!(grcg.modereg & 8)) {										\
		vram[VRAM_E] = grcg.tile[3].b[0];							\
	}																\
	(void)(v);														\
}

#define TDWWR16(p, a, v) {											\
	UINT8	*vram;													\
	CPU_REMCLOCK -= MEMWAIT_GRCG;									\
	(a) = LOW15(a);													\
	vramupdate[(a) + 0] |= (1 << (p));								\
	vramupdate[(a) + 1] |= (1 << (p));								\
	gdcs.grphdisp |= (1 << (p));									\
	vram = mem + (a) + ((p) * VRAM_STEP);							\
	if (!(grcg.modereg & 1)) {										\
		vram[VRAM_B + 0] = grcg.tile[0].b[0];						\
		vram[VRAM_B + 1] = grcg.tile[0].b[0];						\
	}																\
	if (!(grcg.modereg & 2)) {										\
		vram[VRAM_R + 0] = grcg.tile[1].b[0];						\
		vram[VRAM_R + 1] = grcg.tile[1].b[0];						\
	}																\
	if (!(grcg.modereg & 4)) {										\
		vram[VRAM_G + 0] = grcg.tile[2].b[0];						\
		vram[VRAM_G + 1] = grcg.tile[2].b[0];						\
	}																\
	if (!(grcg.modereg & 8)) {										\
		vram[VRAM_E + 0] = grcg.tile[3].b[0];						\
		vram[VRAM_E + 1] = grcg.tile[3].b[0];						\
	}																\
	(void)(v);														\
}


#define TCRRD8(p, a) {												\
const UINT8	*vram;													\
	REG8	ret;													\
	CPU_REMCLOCK -= MEMWAIT_GRCG;									\
	vram = mem + LOW15(a) + ((p) * VRAM_STEP);						\
	ret = 0;														\
	if (!(grcg.modereg & 1)) {										\
		ret |= vram[VRAM_B] ^ grcg.tile[0].b[0];					\
	}																\
	if (!(grcg.modereg & 2)) {										\
		ret |= vram[VRAM_R] ^ grcg.tile[1].b[0];					\
	}																\
	if (!(grcg.modereg & 4)) {										\
		ret |= vram[VRAM_G] ^ grcg.tile[2].b[0];					\
	}																\
	if (!(grcg.modereg & 8)) {										\
		ret |= vram[VRAM_E] ^ grcg.tile[3].b[0];					\
	}																\
	return(ret ^ 0xff);												\
}

#define TCRRD16(p, a) {												\
const UINT8	*vram;													\
	REG16	ret;													\
	CPU_REMCLOCK -= MEMWAIT_GRCG;									\
	ret = 0;														\
	vram = mem + LOW15(a) + ((p) * VRAM_STEP);						\
	if (!(grcg.modereg & 1)) {										\
		ret |= LOADINTELWORD(vram + VRAM_B) ^ grcg.tile[0].w;		\
	}																\
	if (!(grcg.modereg & 2)) {										\
		ret |= LOADINTELWORD(vram + VRAM_R) ^ grcg.tile[1].w;		\
	}																\
	if (!(grcg.modereg & 4)) {										\
		ret |= LOADINTELWORD(vram + VRAM_G) ^ grcg.tile[2].w;		\
	}																\
	if (!(grcg.modereg & 8)) {										\
		ret |= LOADINTELWORD(vram + VRAM_E) ^ grcg.tile[3].w;		\
	}																\
	return((UINT16)(~ret));											\
}





// ---- functions

REG8 MEMCALL memvram0_rd8(UINT32 address)	VRAMRD8(0, address)
REG8 MEMCALL memvram1_rd8(UINT32 address)	VRAMRD8(1, address)
REG16 MEMCALL memvram0_rd16(UINT32 address)	VRAMRD16(0, address)
REG16 MEMCALL memvram1_rd16(UINT32 address)	VRAMRD16(1, address)
UINT32 MEMCALL memvram0_rd32(UINT32 address){
	return (UINT32)memvram0_rd16(address)|(memvram0_rd16(address+2)<<16);
}
UINT32 MEMCALL memvram1_rd32(UINT32 address){
	return (UINT32)memvram1_rd16(address)|(memvram1_rd16(address+2)<<16);
}
void MEMCALL memvram0_wr8(UINT32 address, REG8 value)
											VRAMWR8(0, address, value)
void MEMCALL memvram1_wr8(UINT32 address, REG8 value)
											VRAMWR8(1, address, value)
void MEMCALL memvram0_wr16(UINT32 address, REG16 value)
											VRAMWR16(0, address, value)
void MEMCALL memvram1_wr16(UINT32 address, REG16 value)
											VRAMWR16(1, address, value)
void MEMCALL memvram0_wr32(UINT32 address, UINT32 value){
	memvram0_wr16(address, (REG16)value);
	memvram0_wr16(address+2, (REG16)(value >> 16));
}
void MEMCALL memvram1_wr32(UINT32 address, UINT32 value){
	memvram1_wr16(address, (REG16)value);
	memvram1_wr16(address+2, (REG16)(value >> 16));
}

REG8 MEMCALL memtcr0_rd8(UINT32 address)	TCRRD8(0, address)
REG8 MEMCALL memtcr1_rd8(UINT32 address)	TCRRD8(1, address)
REG16 MEMCALL memtcr0_rd16(UINT32 address)	TCRRD16(0, address)
REG16 MEMCALL memtcr1_rd16(UINT32 address)	TCRRD16(1, address)
UINT32 MEMCALL memtcr0_rd32(UINT32 address){
	UINT32 r = (UINT32)memtcr0_rd16(address);
	r |= (UINT32)memtcr0_rd16(address+2) << 16;
	return r;
}
UINT32 MEMCALL memtcr1_rd32(UINT32 address){
	UINT32 r = (UINT32)memtcr1_rd16(address);
	r |= (UINT32)memtcr1_rd16(address+2) << 16;
	return r;
}

void MEMCALL memrmw0_wr8(UINT32 address, REG8 value)
											RMWWR8(0, address, value)
void MEMCALL memrmw1_wr8(UINT32 address, REG8 value)
											RMWWR8(1, address, value)
void MEMCALL memrmw0_wr16(UINT32 address, REG16 value)
											RMWWR16(0, address, value)
void MEMCALL memrmw1_wr16(UINT32 address, REG16 value)
											RMWWR16(1, address, value)
void MEMCALL memrmw0_wr32(UINT32 address, UINT32 value){
	memrmw0_wr16(address, (REG16)value);
	memrmw0_wr16(address+2, (REG16)(value >> 16));
}
void MEMCALL memrmw1_wr32(UINT32 address, UINT32 value){
	memrmw1_wr16(address, (REG16)value);
	memrmw1_wr16(address+2, (REG16)(value >> 16));
}

void MEMCALL memtdw0_wr8(UINT32 address, REG8 value)
											TDWWR8(0, address, value)
void MEMCALL memtdw1_wr8(UINT32 address, REG8 value)
											TDWWR8(1, address, value)
void MEMCALL memtdw0_wr16(UINT32 address, REG16 value)
											TDWWR16(0, address, value)
void MEMCALL memtdw1_wr16(UINT32 address, REG16 value)
											TDWWR16(1, address, value)
void MEMCALL memtdw0_wr32(UINT32 address, UINT32 value){
	memtdw0_wr16(address, (REG16)value);
	memtdw0_wr16(address+2, (REG16)(value >> 16));
}
void MEMCALL memtdw1_wr32(UINT32 address, UINT32 value){
	memtdw1_wr16(address, (REG16)value);
	memtdw1_wr16(address+2, (REG16)(value >> 16));
}

