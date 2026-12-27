/*
 * idiom.h - exact native shortcuts for hot guest loops (Tanmatsu port)
 *
 * A few loops of real-mode / virtual-8086 game code are executed millions of times per second. An idiom
 * recognises one of them by its code bytes at the instruction the interpreter is about to execute and runs
 * whole iterations natively, leaving the machine exactly as the interpreter would have left it: registers,
 * flags, EIP, clock, guest memory and device state. See idiom.c for the contract and the patterns.
 *
 * A hook is the first statement of the generic handler of the first instruction of a pattern:
 *
 *     if (IDIOM_ENABLED_AND_UNPREFIXED && idiom_xxx()) return;
 *
 * idiom_xxx() returns 0 having changed nothing, or 1 after executing one or more whole guest instructions.
 */
#ifndef IA32_CPU_IDIOM_H__
#define IA32_CPU_IDIOM_H__

#ifdef __cplusplus
extern "C" {
#endif

/* runtime switch: 0 = every hook is a no-op (read when exec_allstep() is entered) */
extern int np2_idiom_enable;
/* 1 while exec_allstep() runs with the idioms enabled, 0 otherwise (single stepping: trap flag, DMA,
 * the instruction after MOV SS; idioms switched off) */
extern UINT32 np2_idiom_gate;

/* Enabled, and the opcode just fetched is the first byte of the instruction: after the fetch of an
 * unprefixed opcode EIP is CPU_PREV_EIP + 1; with a prefix (or a REP loop) it is at least 2 further, and
 * an opcode at offset 0xFFFF of a 16-bit code segment leaves EIP = 0. The gate is 0 or 1. */
#define	IDIOM_ENABLED_AND_UNPREFIXED	(CPU_EIP - CPU_PREV_EIP == np2_idiom_gate)

enum {
	IDIOM_SPRITE = 0,	/* A:  sprite plane loop with its row loop (word-aligned variant) */
	IDIOM_SPRITE_INNER,	/* A2: the bare inner loop of the sprite plane loops */
	IDIOM_SPRITE_SHIFT,	/* A3: sprite plane loop with its row loop (shifted variant: head and tail bytes) */
	IDIOM_TILESCAN,		/* B:  scan over clean tiles */
	IDIOM_VRAMCOPY,		/* C:  word copy inside ES with strides */
	IDIOM_COLMASK,		/* D:  column of masked rows, three bytes wide (word + byte) */
	IDIOM_COLSKIP,		/* E:  column of words that skips zero bytes */
	IDIOM_KINDS
};

enum {
	IDIOM_R_NOMATCH = 0,	/* the first four bytes matched, the rest of the pattern did not */
	IDIOM_R_MODE,		/* not 16-bit real/V86 code, CS limit below 64 KB, pattern not inside one cached code page */
	IDIOM_R_DF,		/* direction flag set */
	IDIOM_R_CLOCK,		/* not enough clock left in the time slice for one iteration */
	IDIOM_R_SRC,		/* source not readable natively (TLB miss, not plain RAM, offset wrap, page end) */
	IDIOM_R_DST,		/* destination not writable natively (TLB miss or dirty bit, own code page, text VRAM, ROM, ...) */
	IDIOM_R_DATA,		/* nothing to skip: the first element does not take the short path (tile scan) */
	IDIOM_REASONS
};

typedef struct {
	UINT64	entries;			/* calls that executed something natively */
	UINT64	iters;				/* innermost loop iterations executed natively */
	UINT64	rows;				/* outer loop iterations (sprite rows) completed natively */
	UINT64	insts;				/* guest instructions executed natively */
	UINT64	refused[IDIOM_REASONS];		/* calls that returned 0, by reason */
} IDIOM_STAT;
extern IDIOM_STAT np2_idiom_stat[IDIOM_KINDS];
extern int np2_idiom_egcfast;		/* direct EGC/GRCG paths inside the idioms (default 1) */
extern UINT32 np2_idiom_mask;		/* bit n = kind n may run (default: all); for measurements */
extern const char * const np2_idiom_name[IDIOM_KINDS];
extern const char * const np2_idiom_reason[IDIOM_REASONS];

/* the pattern matchers proper (idiom.c); called when the four bytes after the opcode match */
int idiom_sprite(void);
int idiom_tilescan(void);
int idiom_vramcopy(void);
int idiom_colskip(void);

/* Host address of the code bytes at CS:EIP (the bytes after the opcode that was just fetched) when four
 * of them lie in the page of the instruction fetch cache, else NULL. No side effects: the cache only
 * holds pages of directly readable RAM and is not filled here. */
STATIC_INLINE const UINT8 *
idiom_code4(void)
{
	UINT32 lin = CPU_CS_DESC.u.seg.segbase + CPU_EIP;

	if ((lin & ~(UINT32)0xfff) != cpu_cf_lin || (lin & 0xfff) > 0xffc)
		return NULL;
	return (const UINT8 *)(cpu_cf_bias + lin);
}

/* first check of every idiom: one 32-bit compare of the four bytes after the opcode (written bytewise:
 * no unaligned load on RV32, and the usual mismatch is decided by the first byte) */
#define	IDIOM_IS4(p, b0, b1, b2, b3) \
	((p)[0] == (b0) && (p)[1] == (b1) && (p)[2] == (b2) && (p)[3] == (b3))

/* LODSW (AD) followed by ROR AX,CL / MOV DH,AL */
STATIC_INLINE int
idiom_lodsw(void)
{
	const UINT8 *p = idiom_code4();

	if (p == NULL)
		return 0;
	if (IDIOM_IS4(p, 0xd3, 0xc8, 0x8a, 0xf0))
		return idiom_sprite();		/* ... or AND AL,DL: the column of masked rows */
	if (IDIOM_IS4(p, 0x0a, 0xe4, 0x74, 0x05))
		return idiom_colskip();		/* OR AH,AH / JE +5 */
	return 0;
}

/* CMP byte [BX],0 (80 3F 00) followed by JE +0x27 */
STATIC_INLINE int
idiom_grp1_ebib(void)
{
	const UINT8 *p = idiom_code4();

	return p != NULL && IDIOM_IS4(p, 0x3f, 0x00, 0x74, 0x27) && idiom_tilescan();
}

/* ES: (26) followed by MOV AX,[SI] / ES: MOV [DI],AX */
STATIC_INLINE int
idiom_prefix_es(void)
{
	const UINT8 *p = idiom_code4();

	return p != NULL && IDIOM_IS4(p, 0x8b, 0x04, 0x26, 0x89) && idiom_vramcopy();
}

#if defined(NP2_HOSTSIM)
/* tools/hostsim --idiom-verify: when set, every matcher is run through this function, which compares its
 * effect with the generic interpreter */
extern int (*np2_idiom_verify)(int hook, int (*run)(void));	/* hook: 0 LODSW, 1 CMP Eb,Ib, 2 ES prefix */
#endif

#ifdef __cplusplus
}
#endif

#endif	/* IA32_CPU_IDIOM_H__ */
