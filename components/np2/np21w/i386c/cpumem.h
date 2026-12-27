#ifndef	NP2_I386C_CPUMEM_H__
#define	NP2_I386C_CPUMEM_H__

#ifdef NP2_MEMORY_ASM			// アセンブラ版は 必ずfastcallで
#undef	MEMCALL
#define	MEMCALL	FASTCALL
#endif

#if !defined(MEMCALL)
#define	MEMCALL
#endif

// 000000-0fffff メインメモリ
// 100000-10ffef HMA
// 110000-193fff FONT-ROM/RAM
// 1c0000-1c7fff ITF-ROM BAK
// 1c8000-1dffff EPSON RAM
// 1f8000-1fffff ITF-ROM
// 200000-26dfff graphics VRAM, both pages (Tanmatsu port, see below)
//
// Tanmatsu port: the graphics planes do not live at their guest addresses (0a8000/0b0000/0b8000/0e0000,
// and the same + 1 MB for page 1) any more. There every plane was a multiple of 32 KB away from the
// others, so one in-plane offset mapped all four planes (and both pages) to the same set of the 2-way
// 64 KB L1 data cache of the ESP32-P4: a GRCG/EGC access to four planes could not keep its four lines
// cached. Now the planes follow the old 2 MB image, each 0xa000 (32 KB + 8 KB) behind the plane of the
// previous 32 KB block of guest address space:
//                  page 0            page 1 (+ VRAM_STEP)
//   B  (a8000)   200000-207fff     220000-227fff
//   R  (b0000)   20a000-211fff     22a000-231fff
//   G  (b8000)   214000-21bfff     234000-23bfff
//   E  (e0000)   246000-24dfff     266000-26dfff
// Cache set = (address >> 6) & 511: at every in-plane offset R, G, E are 128, 256, 384 sets behind B
// (0xa000 / 64 = 640, 0x14000 / 64 = 1280, 0x46000 / 64 = 4480; mod 512). The two pages still share
// their sets (VRAM_STEP is a multiple of 32 KB, which VRAMADDRMASKEX and the renderers rely on).
// The bytes a8000-bffff, e0000-e7fff, 1a8000-1bffff and 1e0000-1e7fff of mem[] are unused.
// Nothing the guest sees changes: the handlers of the VRAM blocks (mem/memvram.c, mem/memegc.c) get the
// guest address as before, and they are only called for accesses that lie inside one plane (cpumem.c
// splits accesses that cross a 32 KB block), so nothing depended on which plane follows which.
// Save states keep the old order of the bytes (statsave.c flagsave_mem/flagload_mem).

#define	CPU_MEMREADMAX	0x0a4000
#define	CPU_MEMWRITEMAX	0x0a0000

#define	VRAM_RELOCATED					// the planes are not at their guest addresses
#define	VRAM_BASE	0x200000
#define	VRAM_STEP	0x020000			// page 1 - page 0: one bit, a multiple of 32 KB
#define	VRAM_B		(VRAM_BASE + 0x00000)
#define	VRAM_R		(VRAM_BASE + 0x0a000)
#define	VRAM_G		(VRAM_BASE + 0x14000)
#define	VRAM_E		(VRAM_BASE + 0x46000)
#define	MEMIMAGE_SIZE	(VRAM_BASE + VRAM_STEP + 0x4e000)	// 0x26e000: the end of plane E of page 1

// mem[] offset of the page 0 byte of a guest address a in a8000-bffff / e0000-e7fff (plain access: the
// plane is not known) = VRAM_PLAINBIAS + VRAM_PLAINOFS(a). The planes are 0xa000 apart per 32 KB block
// (blocks 0x15, 0x16, 0x17 and 0x1c), so every block adds 0x2000 to the guest address. Written in two
// parts so that the constant one can go to the address of mem[]: (mem + VRAM_PLAINBIAS)[VRAM_PLAINOFS(a)].
#define	VRAM_PLAINBIAS		(VRAM_B - 0x0a8000 - (0x15 << 13))		// 0x12e000
#define	VRAM_PLAINOFS(a)	((a) + (((a) >> 15) << 13))
#define	VRAM_PLAINADDR(a)	(VRAM_PLAINBIAS + VRAM_PLAINOFS(a))

// The distance of the "second megabyte" of mem[] (the ITF ROM bank at ITF_ADRS = 0f8000 + 1 MB); it used
// to share the name VRAM_STEP with the distance of the display pages.
#define	ITFBANK_STEP	0x100000

#define	VRAMADDRMASKEX(a)	((a) & (VRAM_STEP | 0x7fff))

#define	VRAM0_B		VRAM_B
#define	VRAM0_R		VRAM_R
#define	VRAM0_G		VRAM_G
#define	VRAM0_E		VRAM_E
#define	VRAM1_B		(VRAM_STEP + VRAM_B)
#define	VRAM1_R		(VRAM_STEP + VRAM_R)
#define	VRAM1_G		(VRAM_STEP + VRAM_G)
#define	VRAM1_E		(VRAM_STEP + VRAM_E)

#define	FONT_ADRS	0x110000
#define	ITF_ADRS	0x1f8000

#define	USE_HIMEM		0x110000

#ifdef __cplusplus
extern "C" {
#endif
	
#if defined(SUPPORT_IA32_HAXM)
extern	UINT8	membase[0x200000];
extern	UINT8	*mem;
#endif
#if defined(SUPPORT_IA32_WHPX)
extern	UINT8	membase[0x200000];
extern	UINT8	*mem;
#endif
#if !defined(SUPPORT_IA32_HAXM) && !defined(SUPPORT_IA32_WHPX)
extern	UINT8	mem[MEMIMAGE_SIZE];
#endif

void MEMCALL memm_arch(UINT type);
void MEMCALL memm_vram(UINT operate);
void MEMCALL memp_mmio_range_add(UINT32 address, UINT32 leng);
void MEMCALL memp_mmio_range_remove(UINT32 address, UINT32 leng);
void MEMCALL memp_mmio_map_reset(void);
/* Tanmatsu port: instruction fetch cache (see cpu_codefetch in ia32/cpu_mem.c): the linear 4 KB page
 * the CPU fetches code from (1 = empty) and the host address bias of that page. Emptied whenever the
 * memory map (memfn0, MMIO map) or the A20 mask changes. */
extern UINT32 cpu_cf_lin;
extern UINTPTR cpu_cf_bias;
#define CPU_CODEFETCH_INVALIDATE()	(cpu_cf_lin = 1)
UINT8 * MEMCALL memp_codepage(UINT32 address);
UINT8 * MEMCALL memp_get_direct_host_page(UINT32 address);
/* Tanmatsu port (ia32/idiom.c): side-effect-free classification of a physical page, see cpumem.c */
enum { MEMP_IDIOM_NONE = 0, MEMP_IDIOM_RAM, MEMP_IDIOM_VRAM };
typedef struct {
	UINT8	*host;						/* MEMP_IDIOM_RAM: host address of the page */
	REG16	(MEMCALL *rd16)(UINT32 address);		/* MEMP_IDIOM_VRAM: the handlers of the block */
	void	(MEMCALL *wr16)(UINT32 address, REG16 value);
	void	(MEMCALL *wr8)(UINT32 address, REG8 value);
} MEMP_IDIOM_PAGE;
int MEMCALL memp_idiom_page(UINT32 page, int write, MEMP_IDIOM_PAGE *out);

REG8 MEMCALL memp_read8(UINT32 address);
REG16 MEMCALL memp_read16(UINT32 address);
UINT32 MEMCALL memp_read32(UINT32 address);
REG8 MEMCALL memp_read8_fast(UINT32 address);
REG16 MEMCALL memp_read16_fast(UINT32 address);
UINT32 MEMCALL memp_read32_fast(UINT32 address);
void MEMCALL memp_write8(UINT32 address, REG8 value);
void MEMCALL memp_write16(UINT32 address, REG16 value);
void MEMCALL memp_write32(UINT32 address, UINT32 value);
void MEMCALL memp_write8_fast(UINT32 address, REG8 value);
void MEMCALL memp_write16_fast(UINT32 address, REG16 value);
void MEMCALL memp_write32_fast(UINT32 address, UINT32 value);
void MEMCALL memp_reads(UINT32 address, void *dat, UINT leng);
void MEMCALL memp_writes(UINT32 address, const void *dat, UINT leng);
PF_UINT8 MEMCALL memp_read8_codefetch(UINT32 address);
PF_UINT16 MEMCALL memp_read16_codefetch(UINT32 address);
PF_UINT32 MEMCALL memp_read32_codefetch(UINT32 address);
PF_UINT8 MEMCALL memp_read8_codefetch_fast(UINT32 address);
PF_UINT16 MEMCALL memp_read16_codefetch_fast(UINT32 address);
PF_UINT32 MEMCALL memp_read32_codefetch_fast(UINT32 address);
PF_UINT8 MEMCALL memp_read8_paging(UINT32 address);
PF_UINT16 MEMCALL memp_read16_paging(UINT32 address);
PF_UINT32 MEMCALL memp_read32_paging(UINT32 address);
PF_UINT8 MEMCALL memp_read8_paging_fast(UINT32 address);
PF_UINT16 MEMCALL memp_read16_paging_fast(UINT32 address);
PF_UINT32 MEMCALL memp_read32_paging_fast(UINT32 address);
void MEMCALL memp_write8_paging(UINT32 address, REG8 value);
void MEMCALL memp_write16_paging(UINT32 address, REG16 value);
void MEMCALL memp_write32_paging(UINT32 address, UINT32 value);
void MEMCALL memp_write8_paging_fast(UINT32 address, REG8 value);
void MEMCALL memp_write16_paging_fast(UINT32 address, REG16 value);
void MEMCALL memp_write32_paging_fast(UINT32 address, UINT32 value);


REG8 MEMCALL meml_read8(UINT32 address);
REG16 MEMCALL meml_read16(UINT32 address);
UINT32 MEMCALL meml_read32(UINT32 address);
void MEMCALL meml_write8(UINT32 address, REG8 dat);
void MEMCALL meml_write16(UINT32 address, REG16 dat);
void MEMCALL meml_write32(UINT32 address, UINT32 dat);
void MEMCALL meml_reads(UINT32 address, void *dat, UINT leng);
void MEMCALL meml_writes(UINT32 address, const void *dat, UINT leng);

REG8 MEMCALL memr_read8(UINT seg, UINT off);
REG16 MEMCALL memr_read16(UINT seg, UINT off);
UINT32 MEMCALL memr_read32(UINT seg, UINT off);
void MEMCALL memr_write8(UINT seg, UINT off, REG8 dat);
void MEMCALL memr_write16(UINT seg, UINT off, REG16 dat);
void MEMCALL memr_write32(UINT seg, UINT off, UINT32 dat);
void MEMCALL memr_reads(UINT seg, UINT off, void *dat, UINT leng);
void MEMCALL memr_writes(UINT seg, UINT off, const void *dat, UINT leng);

#ifdef __cplusplus
}
#endif


// ---- Memory map

#define	MEMM_ARCH(t)		memm_arch(t)
#define	MEMM_VRAM(o)		memm_vram(o)


// ---- Physical Space (DMA)

#define	MEMP_READ8(addr)					\
			memp_read8((addr))
#define	MEMP_READ16(addr)					\
			memp_read16((addr))
#define	MEMP_READ32(addr)					\
			memp_read32((addr))
#define	MEMP_WRITE8(addr, dat)				\
			memp_write8((addr), (dat))
#define	MEMP_WRITE16(addr, dat)				\
			memp_write16((addr), (dat))
#define	MEMP_WRITE32(addr, dat)				\
			memp_write32((addr), (dat))
#define MEMP_READS(addr, dat, leng)			\
			memp_reads((addr), (dat), (leng))
#define MEMP_WRITES(addr, dat, leng)		\
			memp_writes((addr), (dat), (leng))


// ---- Logical Space (BIOS)

#define MEML_READ8(addr)					\
			meml_read8((addr))
#define MEML_READ16(addr)					\
			meml_read16((addr))
#define MEML_READ32(addr)					\
			meml_read32((addr))
#define MEML_WRITE8(addr, dat)				\
			meml_write8((addr), (dat))
#define MEML_WRITE16(addr, dat)				\
			meml_write16((addr), (dat))
#define MEML_WRITE32(addr, dat)				\
			meml_write32((addr), (dat))
#define MEML_READS(addr, dat, leng)			\
			meml_reads((addr), (dat), (leng))
#define MEML_WRITES(addr, dat, leng)		\
			meml_writes((addr), (dat), (leng))

#define	MEMR_READ8(seg, off)				\
			memr_read8((seg), (off))
#define	MEMR_READ16(seg, off)				\
			memr_read16((seg), (off))
#define	MEMR_WRITE8(seg, off, dat)			\
			memr_write8((seg), (off), (dat))
#define	MEMR_WRITE16(seg, off, dat)			\
			memr_write16((seg), (off), (dat))
#define MEMR_READS(seg, off, dat, leng)		\
			memr_reads((seg), (off), (dat), (leng))
#define MEMR_WRITES(seg, off, dat, leng)	\
			memr_writes((seg), (off), (dat), (leng))

#endif	/* !NP2_I386C_CPUMEM_H__ */
