/*
 * idiom.c - exact native shortcuts for hot guest loops (Tanmatsu port)
 *
 * CONTRACT of every matcher (idiom_sprite, idiom_tilescan, idiom_vramcopy)
 *
 *  - It is called from the first statement of the generic handler of the first instruction of its
 *    pattern, in exec_allstep() only (np2_idiom_gate), and only when that instruction has no prefix:
 *    CPU_PREV_EIP is the address of the instruction, CPU_EIP is one further, the prefix scratch state
 *    (CPU_STATSAVE.cpu_inst) still equals cpu_inst_default.
 *  - It returns 0 having changed NOTHING (no register, no clock, no TLB entry, no accessed/dirty bit, no
 *    guest memory; only its own statistics), or 1 after executing one or more WHOLE guest instructions
 *    natively and leaving the complete machine state exactly as the generic interpreter leaves it after
 *    the same instructions: all registers, EFLAGS including the bits that are undefined on a real CPU
 *    (they are produced by the interpreter's own flag macros), CPU_EIP, CPU_PREV_EIP (address of the last
 *    instruction executed), the prefix scratch state (untouched: every unit ends with an unprefixed
 *    jump), CPU_REMCLOCK, guest memory and device state.
 *  - Recognition is done ONLY by comparing the code bytes at the current address, read through the
 *    instruction fetch cache (a host pointer to a page of directly readable RAM; never filled here). The
 *    whole pattern must lie in that one 4 KB page. Immediates that the game patches are wildcards and are
 *    read from the code on every entry. Nothing depends on addresses, segments or the identity of a game.
 *  - Clock: a loop iteration runs natively only while CPU_REMCLOCK is larger than the sum of the
 *    CPU_WORKCLOCK values of all its instructions plus the largest memory wait it can incur, so the
 *    interpreter would have executed every one of its instructions (it stops at the first instruction
 *    boundary with CPU_REMCLOCK <= 0). Exactly the interpreter's amounts are subtracted; VRAM handlers
 *    subtract their own wait when they are called, at the same clock value as in the interpreter.
 *  - Memory: an access is done natively only when the interpreter would do it without any side effect on
 *    the fast path: offset inside 64 KB without wrap, in protected (V86) mode a descriptor whose
 *    readable/writable flag is already set and whose limit covers the access, with paging a data TLB hit
 *    with the needed permission (for writes that includes the dirty bit) and no page crossing. Reads come
 *    from plain RAM only (the VRAM copy also reads graphics VRAM through the block's own handler).
 *    Writes go to plain RAM that is not the page the pattern itself lies in, or to graphics VRAM through
 *    exactly the handler the interpreter would call (plain, GRCG, EGC). Everything else (text VRAM, EMS
 *    page frame, ROM, MMIO, 256-colour mapping) stops the idiom at an instruction boundary.
 *  - 16-bit code in real or virtual-8086 mode, CS limit at least 64 KB, direction flag clear. In any
 *    other situation the matcher returns 0.
 *
 * Flags: inside a unit most flag results are dead (overwritten before the unit ends). The native loops
 * do not compute them; on exit the flag-writing instructions of the last unit that are still visible are
 * replayed with the interpreter's macros on the operands they had.
 *
 * Generic handlers and their CPU_WORKCLOCK values (the numbers used below):
 *   LODSB/LODSW       5              instructions/string_inst.c  LODSB_ALXb, LODSW_AXXw
 *   STOSW             3              instructions/string_inst.c  STOSW_YwAX
 *   ROR AX,CL         5 + (CL & 31)  groups.c Grp2_EwCL, instructions/shift_rotate.mcr _WORD_RORCL
 *   MOV r8,r8         2              instructions/data_trans.c MOV_GbEb (PREPART_REG8_EA(.., 2, 5))
 *   MOV [m8],r8       3              instructions/data_trans.c MOV_EbGb
 *   MOV r16,[m16]     5              instructions/data_trans.c MOV_GwEw (PREPART_REG16_EA(.., 2, 5))
 *   MOV [m16],r16     3              instructions/data_trans.c MOV_EwGw
 *   MOV r8,imm8       2              instructions/data_trans.c MOV_CHIb
 *   XCHG r8,r8        3              instructions/data_trans.c XCHG_EbGb
 *   AND AL,imm8       3              instructions/arith.mcr ARITH_INSTRUCTION_2 inst##_ALIb
 *   AND/XOR/OR r8,r8  2              instructions/arith.mcr ARITH_INSTRUCTION_2 inst##_GbEb
 *   ADD r16,imm8      2              groups.c Grp1_EwIb, instructions/arith.mcr inst##_EwIx
 *   CMP [m8],imm8     7              groups.c Grp1_EbIb, instructions/bin_arith.c CMP_EbIb_ext
 *   INC/DEC r16       2              instructions/bin_arith.c INC_BX, DEC_BX
 *   DEC r8            2              groups.c Grp4, instructions/arith.mcr ARITH_INSTRUCTION_1 DEC_Eb
 *   Jcc rel8          7 taken, 2 not instructions/ctrl_trans.c JZ_Jb, JNZ_Jb (JMPSHORT(7), JMPNOP(2, 1))
 *   LOOP rel8         8 taken, 4 not instructions/ctrl_trans.c LOOP_Jb
 *   segment prefix    0              cpu.c exec_allstep (inline), instructions/misc_inst.c Prefix_ES
 */
#include "compiler.h"
#include "cpu.h"
#include "ia32.mcr"
#include "vram.h"
#include "memegc.h"

#include "idiom.h"

int np2_idiom_enable = 1;
UINT32 np2_idiom_gate;
IDIOM_STAT np2_idiom_stat[IDIOM_KINDS];
const char * const np2_idiom_name[IDIOM_KINDS] = {"sprite", "sprite-inner", "sprite-shift", "tilescan", "vramcopy",
	"colmask", "colskip"};
const char * const np2_idiom_reason[IDIOM_REASONS] = {"nomatch", "mode", "df", "clock", "src", "dst", "data"};
/* kinds that may run (bit n = kind n); for measurements */
UINT32 np2_idiom_mask = 0xffffffff;
/* 0 = the idioms reach the graphics VRAM through the accessors only (reference for the direct paths) */
int np2_idiom_egcfast = 1;

#if defined(NP2_HOSTSIM)
int (*np2_idiom_verify)(int hook, int (*run)(void));
#define	IDIOM_RUN(hook, fn)	(__builtin_expect(np2_idiom_verify != NULL, 0) ? (*np2_idiom_verify)(hook, fn) : fn())
#else
#define	IDIOM_RUN(hook, fn)	fn()
#endif

/* The main loop counted the first instruction of an idiom (np2prof_insts, and in the host harness the
 * instruction boundary hostsim_steps); the other n - 1 are added here, so that both counters do not depend
 * on whether idioms run. */
#if defined(NP2_PROF_INSTS)
extern unsigned long np2prof_insts;	/* Tanmatsu port: statistics */
#define	IDIOM_COUNT_PROF(n)	(np2prof_insts += (n) - 1)
#else
#define	IDIOM_COUNT_PROF(n)	((void)0)
#endif
#if defined(NP2_HOSTSIM)
#define	IDIOM_COUNT_INSTS(n)	(IDIOM_COUNT_PROF(n), hostsim_steps += (n) - 1)
#else
#define	IDIOM_COUNT_INSTS(n)	IDIOM_COUNT_PROF(n)
#endif

/* The idioms were validated for the configuration of the port (port/compiler.h). Options that add work
 * to every instruction or memory access of the generic path switch them off. */
#if defined(SUPPORT_CPU_DEBUGREG) || defined(USE_CPU_MODRMPREFETCH) || defined(IA32_INSTRUCTION_TRACE) || \
	defined(ENABLE_TRAP) || defined(USE_LEGACY_MEMORY_ACCESS) || defined(SUPPORT_IA32_HAXM) || \
	defined(SUPPORT_IA32_WHPX) || defined(IA32_CROSS_CHECK) || !defined(USE_CPU_EIPMASK)
#define	IDIOM_SUPPORTED	0
#else
#define	IDIOM_SUPPORTED	1
#endif

#define	REFUSE(kind, reason)	(np2_idiom_stat[kind].refused[reason]++, 0)

/* ------------------------------------------------------------------------------------------------
 * Code
 * --------------------------------------------------------------------------------------------- */

/* Host address of the instruction at CS:ip (ip = CPU_PREV_EIP) when the 'before' bytes in front of it and
 * the 'len' bytes from it on lie in the page of the instruction fetch cache and inside the 64 KB of the
 * code segment, and the instruction behind them still starts below offset 0x10000 (no IP wrap anywhere);
 * else NULL. */
static INLINE const UINT8 *
idiom_code(UINT32 ip, UINT before, UINT len)
{
	UINT32 lin = CPU_STAT_CS_BASE + ip;
	UINT32 pofs = lin & 0xfff;

	if ((lin & ~(UINT32)0xfff) != cpu_cf_lin || pofs < before || pofs + len > 0x1000 ||
	    ip < before || ip + len >= 0x10000)
		return NULL;
	return (const UINT8 *)(cpu_cf_bias + lin);
}

/* 16-bit code in real or virtual-8086 mode whose short jumps cannot leave the CS limit (JMPSHORT) */
static INLINE int
idiom_mode_ok(void)
{
	if (CPU_INST_OP32 || CPU_INST_AS32)
		return 0;
	if (CPU_STAT_PM && !CPU_STAT_VM86)
		return 0;
	if (CPU_STAT_CS_LIMIT < 0xffff || CPU_EIPMASK != 0xffff)
		return 0;
	return 1;
}

/* ------------------------------------------------------------------------------------------------
 * Data windows: one 4 KB page of a segment, resolved without side effects
 * --------------------------------------------------------------------------------------------- */

typedef struct {
	UINT32	lo, hi;		/* segment offsets served: lo <= offset and offset + size <= hi */
	UINT8	*host;		/* plain memory: host address of offset lo; NULL: access through fn */
	UINT32	phys;		/* handler access: physical address of offset lo */
	MEMP_IDIOM_PAGE	fn;	/* handler access: the handlers of the VRAM block */
} IDIOM_WIN;

#define	WIN_INIT(w)		((w)->lo = 1, (w)->hi = 0)
#define	WIN_HAS(w, off, size)	((off) >= (w)->lo && (off) + (size) <= (w)->hi)
#define	WIN_HOST(w, off)	((w)->host + ((off) - (w)->lo))
#define	WIN_PHYS(w, off)	((w)->phys + ((off) - (w)->lo))

/* Resolves the page that holds offset 'off' of segment register idx for accesses of the kind 'write'
 * (cpu_vmemoryread/_w, cpu_vmemorywrite/_w of cpu_mem.mcr and what they call). Returns 0 when an access
 * of 'size' bytes at 'off' cannot be done natively: the interpreter would take a path with side effects
 * (segment check, page table walk, exception), cross the page or the 64 KB of the segment, or reach
 * memory that is neither plain RAM nor graphics VRAM. A plain RAM page that is 'codepage' (host address
 * of the page the pattern lies in) is refused for writes. */
static int
idiom_window(IDIOM_WIN *w, int idx, UINT32 off, UINT size, int write, const UINT8 *codepage)
{
	const descriptor_t *sdp = &CPU_STAT_SREG(idx);
	UINT32 lin, pofs, lo, hi, skip, page;
	UINT8 *host;
	int kind;

	lin = sdp->u.seg.segbase + off;
	pofs = lin & 0xfff;
	if (off >= pofs) {
		lo = off - pofs;	/* offset of the first byte of the page */
		skip = 0;
	} else {
		lo = 0;			/* the page starts in front of offset 0 */
		skip = pofs - off;
	}
	hi = off - pofs + 0x1000;	/* offset behind the last byte of the page */
	if (hi > 0x10000)
		hi = 0x10000;		/* no offset wrap */

	if (CPU_STAT_PM) {
		if (!SEG_IS_VALID(sdp))
			return 0;
		if (!(sdp->flag & (write ? CPU_DESC_FLAG_WRITABLE : CPU_DESC_FLAG_READABLE)))
			return 0;	/* cpu_memoryread_check()/cpu_memorywrite_check() would run */
		if (!(sdp->flag & CPU_DESC_FLAG_WHOLEADR)) {
			/* CHECK_LIMIT_FAST() must hold for every access inside the window */
			if ((SEG_IS_DATA(sdp) && SEG_IS_EXPANDDOWN_DATA(sdp)) || sdp->u.seg.limit == 0xffffffff)
				return 0;
			if (hi - 1 > sdp->u.seg.limit)
				hi = sdp->u.seg.limit + 1;
		}
	}
	if (off < lo || off + size > hi)
		return 0;

	page = lin - pofs;
	host = NULL;
	if (CPU_STAT_PM && CPU_STAT_PAGING) {
		UINT32 paddr;

		if (!tlb_idiom_probe(page, (write ? CPU_PAGE_WRITE_DATA : CPU_PAGE_READ_DATA) | CPU_STAT_USER_MODE,
		    &paddr, &host))
			return 0;
		page = paddr;
	}
	if (host == NULL) {
		kind = memp_idiom_page(page, write, &w->fn);
		if (kind == MEMP_IDIOM_NONE)
			return 0;
		if (kind == MEMP_IDIOM_RAM)
			host = w->fn.host;
	}
	if (host != NULL && write && host == codepage)
		return 0;
	w->lo = lo;
	w->hi = hi;
	w->host = (host != NULL) ? host + skip : NULL;
	w->phys = page + skip;
	return 1;
}

/* host address of the page the pattern lies in (the page of the instruction fetch cache) */
#define	IDIOM_CODEPAGE()	((const UINT8 *)(cpu_cf_bias + cpu_cf_lin))

/* largest wait a VRAM handler subtracts from CPU_REMCLOCK for one access (memvram.c, memegc.c) */
static INLINE SINT32
idiom_maxwait(void)
{
	UINT w = vramop.vramwait;

	if (vramop.grcgwait > w)
		w = vramop.grcgwait;
	return (SINT32)w;
}

/* data result of ROR r16,CL for a count already masked with 31 (_WORD_RORCL): the rotation by 0..15 */
static INLINE UINT
idiom_ror_amount(UINT cl)
{
	return cl ? ((((cl - 1) & 0x0f) + 1) & 0x0f) : 0;
}
#define	ROR16(v, r)	((((v) >> (r)) | ((v) << (16 - (r)))) & 0xffff)

/* ------------------------------------------------------------------------------------------------
 * A, A2, A3: sprite plane loops. Entered at the LODSW of the inner loop.
 *
 * Inner loop (18 bytes, 10 instructions per word):
 *   L+0   AD            lodsw
 *   L+1   D3 C8         ror  ax,cl
 *   L+3   8A F0         mov  dh,al
 *   L+5   24 ib*        and  al,imm8        or  22 C7  and al,bh
 *   L+7   32 F0         xor  dh,al
 *   L+9   0A C2         or   al,dl
 *   L+11  AB            stosw
 *   L+12  8A D6         mov  dl,dh
 *   L+14  FE CD         dec  ch
 *   L+16  75 EE         jne  L
 *
 * A: row tail of the word-aligned variant (13 or 14 bytes, 6 instructions per row):
 *   L+18  26 88 15      mov  es:[di],dl
 *   L+21  8A D5         mov  dl,ch
 *   L+23  83 C7 ib*     add  di,imm8
 *   L+26  B5 ib*        mov  ch,imm8
 *   L+28  4B            dec  bx             or  FE CB  dec bl
 *   L+29  75 E1         jne  L              or  75 E0
 *
 * A3: shifted variant: row head in front of the inner loop (16 bytes, 9 instructions) and row tail
 * behind it (18 bytes, 10 instructions):
 *   L-16  AC            lodsb
 *   L-15  32 E4         xor  ah,ah
 *   L-13  D3 C8         ror  ax,cl
 *   L-11  8A D4         mov  dl,ah
 *   L-9   86 E0         xchg ah,al
 *   L-7   32 C0         xor  al,al
 *   L-5   AB            stosw
 *   L-4   0A ED         or   ch,ch
 *   L-2   74 12         je   L+18
 *   L+18  AC            lodsb
 *   L+19  32 E4         xor  ah,ah
 *   L+21  D3 C8         ror  ax,cl
 *   L+23  0A C2         or   al,dl
 *   L+25  AB            stosw
 *   L+26  8A D5         mov  dl,ch
 *   L+28  83 C7 ib*     add  di,imm8
 *   L+31  B5 ib*        mov  ch,imm8
 *   L+33  4B            dec  bx
 *   L+34  75 CC         jne  L-16
 *
 * A2: the inner loop alone (any other code around it).
 *
 * (* = wildcard, read from the code on every entry.)
 * --------------------------------------------------------------------------------------------- */

enum { SPR_NONE = 0, SPR_INNER, SPR_TAIL, SPR_HEAD };	/* unit kinds */

static int
sprite_run(void)
{
	const UINT32 ip = CPU_PREV_EIP;
	const UINT8 *code, *t;
	const UINT8 *codepage;
	IDIOM_WIN ws, wd;
	UINT kind, and_bh, dec_bl, tail_len;
	UINT32 si, di, ax, bx, dl, dh, ch;
	UINT rot, mask;
	SINT32 wait, pre, cost, bound_inner, bound_tail, bound_head;
	UINT state, last;
	UINT32 iters, rows, insts;
	UINT reason;
	UINT32 end_ip, tail_jcc_ip;
	UINT32 next_ip, prev_ip;	/* CPU_EIP and CPU_PREV_EIP after the units executed so far */

	/* ---- the pattern */
	code = idiom_code(ip, 0, 18);
	if (code == NULL)
		return REFUSE(IDIOM_SPRITE_INNER, IDIOM_R_MODE);
	if (code[0] != 0xad || !IDIOM_IS4(code + 1, 0xd3, 0xc8, 0x8a, 0xf0) ||
	    !IDIOM_IS4(code + 7, 0x32, 0xf0, 0x0a, 0xc2) || !IDIOM_IS4(code + 11, 0xab, 0x8a, 0xd6, 0xfe) ||
	    code[15] != 0xcd || code[16] != 0x75 || code[17] != 0xee)
		return REFUSE(IDIOM_SPRITE_INNER, IDIOM_R_NOMATCH);
	if (code[5] == 0x24) {
		and_bh = 0;
	} else if (code[5] == 0x22 && code[6] == 0xc7) {
		and_bh = 1;
	} else {
		return REFUSE(IDIOM_SPRITE_INNER, IDIOM_R_NOMATCH);
	}

	kind = IDIOM_SPRITE_INNER;
	dec_bl = 0;
	tail_len = 0;
	t = code + 18;
	if (idiom_code(ip, 0, 18 + 13) != NULL && IDIOM_IS4(t, 0x26, 0x88, 0x15, 0x8a) && t[4] == 0xd5 &&
	    t[5] == 0x83 && t[6] == 0xc7 && t[8] == 0xb5) {
		if (t[10] == 0x4b && t[11] == 0x75 && t[12] == 0xe1) {
			kind = IDIOM_SPRITE;
			tail_len = 13;
		} else if (idiom_code(ip, 0, 18 + 14) != NULL && t[10] == 0xfe && t[11] == 0xcb && t[12] == 0x75 &&
		    t[13] == 0xe0) {
			kind = IDIOM_SPRITE;
			tail_len = 14;
			dec_bl = 1;
		}
	} else if (idiom_code(ip, 16, 18 + 18) != NULL && IDIOM_IS4(t, 0xac, 0x32, 0xe4, 0xd3) &&
	    IDIOM_IS4(t + 4, 0xc8, 0x0a, 0xc2, 0xab) && IDIOM_IS4(t + 8, 0x8a, 0xd5, 0x83, 0xc7) && t[13] == 0xb5 &&
	    t[15] == 0x4b && t[16] == 0x75 && t[17] == 0xcc &&
	    IDIOM_IS4(code - 16, 0xac, 0x32, 0xe4, 0xd3) && IDIOM_IS4(code - 12, 0xc8, 0x8a, 0xd4, 0x86) &&
	    IDIOM_IS4(code - 8, 0xe0, 0x32, 0xc0, 0xab) && IDIOM_IS4(code - 4, 0x0a, 0xed, 0x74, 0x12)) {
		kind = IDIOM_SPRITE_SHIFT;
		tail_len = 18;
	}
	if (!((np2_idiom_mask >> kind) & 1)) {
		if (!((np2_idiom_mask >> IDIOM_SPRITE_INNER) & 1))
			return 0;
		kind = IDIOM_SPRITE_INNER;	/* the row loop is switched off: the inner loop alone */
		tail_len = 0;
	}

	/* ---- the situation */
	if (!idiom_mode_ok())
		return REFUSE(kind, IDIOM_R_MODE);
	if (CPU_FLAG & D_FLAG)
		return REFUSE(kind, IDIOM_R_DF);

	codepage = IDIOM_CODEPAGE();
	WIN_INIT(&ws);
	WIN_INIT(&wd);

	si = CPU_SI;
	di = CPU_DI;
	ax = CPU_AX;
	bx = CPU_BX;
	dl = CPU_DL;
	dh = CPU_DH;
	ch = CPU_CH;
	{
		const UINT cl = CPU_CL & 0x1f;

		rot = idiom_ror_amount(cl);
		mask = and_bh ? CPU_BH : code[6];
		wait = idiom_maxwait();
		/* inner iteration up to and including the STOSW: lodsw, ror, mov, and, xor, or, stosw */
		pre = 5 + (5 + cl) + 2 + (and_bh ? 2 : 3) + 2 + 2 + 3;
		/* ... and with mov, dec, jne taken */
		cost = pre + 2 + 2 + 7;
		bound_inner = cost + wait;
		if (kind == IDIOM_SPRITE) {
			/* mov es:[di],dl / mov dl,ch / add di / mov ch / dec / jne taken; one byte write */
			bound_tail = 3 + 2 + 2 + 2 + 2 + 7 + wait;
		} else {
			/* lodsb / xor / ror / or / stosw / mov / add / mov / dec / jne taken; one word write */
			bound_tail = 5 + 2 + (5 + cl) + 2 + 3 + 2 + 2 + 2 + 2 + 7 + wait;
		}
		/* lodsb / xor / ror / mov / xchg / xor / stosw / or / je taken; one word write */
		bound_head = 5 + 2 + (5 + cl) + 2 + 3 + 2 + 3 + 2 + 7 + wait;
	}
	end_ip = ip + 18 + tail_len;
	tail_jcc_ip = end_ip - 2;

	iters = rows = insts = 0;
	next_ip = prev_ip = ip;
	state = SPR_INNER;
	last = SPR_NONE;
	reason = IDIOM_R_CLOCK;

	for (;;) {
		if (state == SPR_INNER) {
			UINT32 n, a;

			if (CPU_REMCLOCK <= bound_inner) {
				reason = IDIOM_R_CLOCK;
				break;
			}
			if (!WIN_HAS(&ws, si, 2) && (!idiom_window(&ws, CPU_DS_INDEX, si, 2, 0, NULL) || ws.host == NULL)) {
				WIN_INIT(&ws);
				reason = IDIOM_R_SRC;
				break;
			}
			if (!WIN_HAS(&wd, di, 2) && !idiom_window(&wd, CPU_ES_INDEX, di, 2, 1, codepage)) {
				WIN_INIT(&wd);
				reason = IDIOM_R_DST;
				break;
			}
			if (and_bh)
				mask = (bx >> 8) & 0xff;	/* BH: the row tail (dec bx) can change it */
			/* iterations until CH is 0, a window ends or (plain RAM) the clock runs short */
			n = ch ? ch : 256;
			a = (ws.hi - si) >> 1;
			if (a < n)
				n = a;
			a = (wd.hi - di) >> 1;
			if (a < n)
				n = a;
			{
				const UINT8 *sp = WIN_HOST(&ws, si);
				UINT32 w, lo8, k;

				if (wd.host != NULL) {
					UINT8 *dp = WIN_HOST(&wd, di);

					a = (UINT32)(CPU_REMCLOCK - bound_inner - 1) / (UINT32)cost + 1;
					if (a < n)
						n = a;
					k = n;
					do {
						w = LOADINTELWORD(sp);
						sp += 2;
						w = ROR16(w, rot);
						lo8 = w & 0xff;
						a = lo8 & mask;
						w = (w & 0xff00) | a | dl;
						dl = lo8 ^ a;
						STOREINTELWORD(dp, w);
						dp += 2;
					} while (--k);
					ch = (ch - n) & 0xff;
					CPU_REMCLOCK -= (SINT32)n * cost;
					if (ch == 0)
						CPU_REMCLOCK += 5;	/* the last jne is not taken: 2 instead of 7 */
				} else {
					UINT32 pa = WIN_PHYS(&wd, di);

					k = 0;
					for (;;) {
						CPU_REMCLOCK -= pre;
						w = LOADINTELWORD(sp);
						sp += 2;
						w = ROR16(w, rot);
						lo8 = w & 0xff;
						a = lo8 & mask;
						w = (w & 0xff00) | a | dl;
						dl = lo8 ^ a;
						(*wd.fn.wr16)(pa, (REG16)w);
						pa += 2;
						k++;
						ch = (ch - 1) & 0xff;
						if (ch == 0) {
							CPU_REMCLOCK -= 2 + 2 + 2;
							break;
						}
						CPU_REMCLOCK -= 2 + 2 + 7;
						if (k == n || CPU_REMCLOCK <= bound_inner)
							break;
					}
					n = k;
				}
				ax = w;
				dh = dl;
			}
			si = (si + 2 * n) & 0xffff;
			di = (di + 2 * n) & 0xffff;
			iters += n;
			insts += 10 * n;
			last = SPR_INNER;
			prev_ip = ip + 16;		/* jne L */
			if (ch != 0)
				continue;		/* taken: next_ip is still L */
			next_ip = ip + 18;
			if (kind == IDIOM_SPRITE_INNER)
				break;			/* left the loop: the instruction behind the jne is next */
			state = SPR_TAIL;
		} else if (state == SPR_TAIL) {
			if (CPU_REMCLOCK <= bound_tail) {
				reason = IDIOM_R_CLOCK;
				break;
			}
			if (kind == IDIOM_SPRITE) {
				if (!WIN_HAS(&wd, di, 1) && !idiom_window(&wd, CPU_ES_INDEX, di, 1, 1, codepage)) {
					WIN_INIT(&wd);
					reason = IDIOM_R_DST;
					break;
				}
				/* mov es:[di],dl */
				CPU_REMCLOCK -= 3;
				if (wd.host != NULL) {
					*WIN_HOST(&wd, di) = (UINT8)dl;
				} else {
					(*wd.fn.wr8)(WIN_PHYS(&wd, di), (REG8)dl);
				}
				/* mov dl,ch */
				dl = ch;
				/* add di,imm8 */
				{
					UINT32 d = di, s = __CBW(code[18 + 7]), r;

					WORD_ADD(r, d, s);
					di = r & 0xffff;
				}
				/* mov ch,imm8 */
				ch = code[18 + 9];
				CPU_REMCLOCK -= 2 + 2 + 2;
				insts += 6;
			} else {
				UINT32 w;

				if (!WIN_HAS(&ws, si, 1) && (!idiom_window(&ws, CPU_DS_INDEX, si, 1, 0, NULL) || ws.host == NULL)) {
					WIN_INIT(&ws);
					reason = IDIOM_R_SRC;
					break;
				}
				if (!WIN_HAS(&wd, di, 2) && !idiom_window(&wd, CPU_ES_INDEX, di, 2, 1, codepage)) {
					WIN_INIT(&wd);
					reason = IDIOM_R_DST;
					break;
				}
				/* lodsb / xor ah,ah / ror ax,cl / or al,dl */
				w = *WIN_HOST(&ws, si);
				si = (si + 1) & 0xffff;
				w = ROR16(w, rot);
				w |= dl;
				ax = w;
				/* stosw */
				CPU_REMCLOCK -= 5 + 2 + (5 + (SINT32)(CPU_CL & 0x1f)) + 2 + 3;
				if (wd.host != NULL) {
					STOREINTELWORD(WIN_HOST(&wd, di), w);
				} else {
					(*wd.fn.wr16)(WIN_PHYS(&wd, di), (REG16)w);
				}
				di = (di + 2) & 0xffff;
				/* mov dl,ch */
				dl = ch;
				/* add di,imm8 */
				{
					UINT32 d = di, s = __CBW(code[18 + 12]), r;

					WORD_ADD(r, d, s);
					di = r & 0xffff;
				}
				/* mov ch,imm8 */
				ch = code[18 + 14];
				CPU_REMCLOCK -= 2 + 2 + 2;
				insts += 10;
			}
			/* dec bx (dec bl) / jne */
			{
				UINT32 b;

				if (!dec_bl) {
					b = bx;
					WORD_DEC(b);
					bx = b;
				} else {
					b = bx & 0xff;
					BYTE_DEC(b);
					bx = (bx & 0xff00) | b;
				}
				rows++;
				last = SPR_TAIL;
				prev_ip = tail_jcc_ip;
				if (b == 0) {
					CPU_REMCLOCK -= 2 + 2;
					next_ip = end_ip;	/* the rows are done: the instruction behind the jne is next */
					break;
				}
				CPU_REMCLOCK -= 2 + 7;
			}
			if (kind == IDIOM_SPRITE) {
				next_ip = ip;
				state = SPR_INNER;
			} else {
				next_ip = ip - 16;
				state = SPR_HEAD;
			}
		} else {	/* SPR_HEAD (A3) */
			UINT32 w;

			if (CPU_REMCLOCK <= bound_head) {
				reason = IDIOM_R_CLOCK;
				break;
			}
			if (!WIN_HAS(&ws, si, 1) && (!idiom_window(&ws, CPU_DS_INDEX, si, 1, 0, NULL) || ws.host == NULL)) {
				WIN_INIT(&ws);
				reason = IDIOM_R_SRC;
				break;
			}
			if (!WIN_HAS(&wd, di, 2) && !idiom_window(&wd, CPU_ES_INDEX, di, 2, 1, codepage)) {
				WIN_INIT(&wd);
				reason = IDIOM_R_DST;
				break;
			}
			/* lodsb / xor ah,ah / ror ax,cl */
			w = *WIN_HOST(&ws, si);
			si = (si + 1) & 0xffff;
			w = ROR16(w, rot);
			/* mov dl,ah / xchg ah,al / xor al,al */
			dl = w >> 8;
			w = (w & 0xff) << 8;
			ax = w;
			/* stosw */
			CPU_REMCLOCK -= 5 + 2 + (5 + (SINT32)(CPU_CL & 0x1f)) + 2 + 3 + 2 + 3;
			if (wd.host != NULL) {
				STOREINTELWORD(WIN_HOST(&wd, di), w);
			} else {
				(*wd.fn.wr16)(WIN_PHYS(&wd, di), (REG16)w);
			}
			di = (di + 2) & 0xffff;
			/* or ch,ch */
			{
				UINT32 d = ch, s = ch;

				BYTE_OR(d, s);
			}
			CPU_REMCLOCK -= 2;
			insts += 9;
			last = SPR_HEAD;
			prev_ip = ip - 2;
			/* je L+18 */
			if (ch == 0) {
				CPU_REMCLOCK -= 7;
				next_ip = ip + 18;
				state = SPR_TAIL;
			} else {
				CPU_REMCLOCK -= 2;
				next_ip = ip;
				state = SPR_INNER;
			}
		}
	}

	if (insts == 0)
		return REFUSE(kind, reason);

	/* ---- the state the interpreter would have now */
	CPU_AX = (UINT16)ax;
	CPU_BX = (UINT16)bx;
	CPU_DL = (UINT8)dl;
	CPU_DH = (UINT8)dh;
	CPU_CH = (UINT8)ch;
	CPU_SI = (UINT16)si;
	CPU_DI = (UINT16)di;
	if (last == SPR_INNER) {
		/* The flags of the last inner iteration: or al,dl (its result is in AL) and dec ch. The other
		 * units end with flag instructions that were executed with the interpreter's macros above. */
		UINT32 d = ax & 0xff, s = 0, c = (ch + 1) & 0xff;

		BYTE_OR(d, s);
		BYTE_DEC(c);
	}
	CPU_PREV_EIP = prev_ip;
	CPU_EIP = next_ip;
	IDIOM_COUNT_INSTS(insts);
	np2_idiom_stat[kind].entries++;
	np2_idiom_stat[kind].iters += iters;
	np2_idiom_stat[kind].rows += rows;
	np2_idiom_stat[kind].insts += insts;
	return 1;
}

/* ------------------------------------------------------------------------------------------------
 * D: column of masked rows, three bytes wide ("colmask"). Entered at the LODSW.
 *
 * Even variant (25 bytes, 10 or 11 instructions per row):
 *   L+0   AD            lodsw
 *   L+1   D3 C8         ror  ax,cl
 *   L+3   8A F0         mov  dh,al
 *   L+5   22 C2         and  al,dl
 *   L+7   26 89 05      mov  es:[di],ax
 *   L+10  32 C6         xor  al,dh
 *   L+12  74 04         je   L+18
 *   L+14  26 88 45 02   mov  es:[di+2],al
 *   L+18  83 C7 ib*     add  di,imm8
 *   L+21  FE CD         dec  ch
 *   L+23  75 E7         jne  L
 *
 * Odd variant (25 bytes, 11 instructions per row):
 *   L+7   26 88 05      mov  es:[di],al
 *   L+10  32 C6         xor  al,dh
 *   L+12  86 E0         xchg al,ah
 *   L+14  26 89 45 01   mov  es:[di+1],ax
 *
 * The flags that are visible when a row is complete are those of ADD DI,imm8 and DEC CH; they are
 * replayed for the last row with the interpreter's macros.
 * --------------------------------------------------------------------------------------------- */

static int
colmask_run(void)
{
	const UINT32 ip = CPU_PREV_EIP;
	const UINT8 *code;
	const UINT8 *codepage;
	IDIOM_WIN ws, wd;
	UINT odd, rot;
	UINT32 si, di, di_last, ax, dl, dh, ch;
	UINT32 step;
	SINT32 wait, pre, bound;
	UINT32 iters, insts;
	UINT reason;

	code = idiom_code(ip, 0, 25);
	if (code == NULL)
		return REFUSE(IDIOM_COLMASK, IDIOM_R_MODE);
	if (code[0] != 0xad || !IDIOM_IS4(code + 1, 0xd3, 0xc8, 0x8a, 0xf0) || code[5] != 0x22 || code[6] != 0xc2 ||
	    code[7] != 0x26 || code[10] != 0x32 || code[11] != 0xc6 ||
	    code[18] != 0x83 || code[19] != 0xc7 || !IDIOM_IS4(code + 21, 0xfe, 0xcd, 0x75, 0xe7))
		return REFUSE(IDIOM_COLMASK, IDIOM_R_NOMATCH);
	if (code[8] == 0x89 && code[9] == 0x05 && IDIOM_IS4(code + 12, 0x74, 0x04, 0x26, 0x88) &&
	    code[16] == 0x45 && code[17] == 0x02) {
		odd = 0;
	} else if (code[8] == 0x88 && code[9] == 0x05 && IDIOM_IS4(code + 12, 0x86, 0xe0, 0x26, 0x89) &&
	    code[16] == 0x45 && code[17] == 0x01) {
		odd = 1;
	} else {
		return REFUSE(IDIOM_COLMASK, IDIOM_R_NOMATCH);
	}
	if (!((np2_idiom_mask >> IDIOM_COLMASK) & 1))
		return 0;
	if (!idiom_mode_ok())
		return REFUSE(IDIOM_COLMASK, IDIOM_R_MODE);
	if (CPU_FLAG & D_FLAG)
		return REFUSE(IDIOM_COLMASK, IDIOM_R_DF);

	codepage = IDIOM_CODEPAGE();
	WIN_INIT(&ws);
	WIN_INIT(&wd);
	si = CPU_SI;
	di = CPU_DI;
	ax = CPU_AX;
	dl = CPU_DL;
	dh = CPU_DH;
	ch = CPU_CH;
	di_last = di;
	step = __CBW(code[20]);
	{
		const UINT cl = CPU_CL & 0x1f;

		rot = idiom_ror_amount(cl);
		wait = idiom_maxwait();
		/* lodsw, ror, mov dh,al, and al,dl and the first store */
		pre = 5 + (5 + (SINT32)cl) + 2 + 2 + 3;
		/* the most a row can cost: even variant with the je taken (xor, je, add, dec, jne taken), or
		 * odd variant (xor, xchg, store, add, dec, jne taken): 20 either way; two stores can wait */
		bound = pre + 20 + 2 * wait;
	}
	iters = insts = 0;
	reason = IDIOM_R_CLOCK;

	for (;;) {
		UINT32 w, lo8, a, x;

		if (CPU_REMCLOCK <= bound) {
			reason = IDIOM_R_CLOCK;
			break;
		}
		if (!WIN_HAS(&ws, si, 2) && (!idiom_window(&ws, CPU_DS_INDEX, si, 2, 0, NULL) || ws.host == NULL)) {
			WIN_INIT(&ws);
			reason = IDIOM_R_SRC;
			break;
		}
		/* the three bytes of the row in one page of the destination */
		if (!WIN_HAS(&wd, di, 3) && !idiom_window(&wd, CPU_ES_INDEX, di, 3, 1, codepage)) {
			WIN_INIT(&wd);
			reason = IDIOM_R_DST;
			break;
		}
		w = LOADINTELWORD(WIN_HOST(&ws, si));
		si = (si + 2) & 0xffff;
		w = ROR16(w, rot);
		lo8 = w & 0xff;
		a = lo8 & dl;
		x = a ^ lo8;
		CPU_REMCLOCK -= pre;
		if (!odd) {
			/* mov es:[di],ax / xor al,dh / je / mov es:[di+2],al */
			w = (w & 0xff00) | a;
			if (wd.host != NULL) {
				UINT8 *dp = WIN_HOST(&wd, di);

				STOREINTELWORD(dp, w);
				if (x != 0) {
					dp[2] = (UINT8)x;
				}
			} else {
				UINT32 pa = WIN_PHYS(&wd, di);

				(*wd.fn.wr16)(pa, (REG16)w);
				if (x != 0) {
					CPU_REMCLOCK -= 2 + 2 + 3;
					(*wd.fn.wr8)(pa + 2, (REG8)x);
					CPU_REMCLOCK += 2 + 2 + 3;
				}
			}
			if (x != 0) {
				CPU_REMCLOCK -= 2 + 2 + 3;	/* xor, je not taken, store */
				insts += 11;
			} else {
				CPU_REMCLOCK -= 2 + 7;		/* xor, je taken */
				insts += 10;
			}
			ax = (w & 0xff00) | x;
		} else {
			/* mov es:[di],al / xor al,dh / xchg al,ah / mov es:[di+1],ax */
			ax = (x << 8) | (w >> 8);
			if (wd.host != NULL) {
				UINT8 *dp = WIN_HOST(&wd, di);

				dp[0] = (UINT8)a;
				STOREINTELWORD(dp + 1, ax);
				CPU_REMCLOCK -= 2 + 3 + 3;
			} else {
				UINT32 pa = WIN_PHYS(&wd, di);

				(*wd.fn.wr8)(pa, (REG8)a);
				CPU_REMCLOCK -= 2 + 3 + 3;	/* xor, xchg, store */
				(*wd.fn.wr16)(pa + 1, (REG16)ax);
			}
			insts += 11;
		}
		dh = lo8;
		/* add di,imm8 / dec ch / jne */
		di_last = di;
		di = (di + step) & 0xffff;
		ch = (ch - 1) & 0xff;
		iters++;
		if (ch == 0) {
			CPU_REMCLOCK -= 2 + 2 + 2;
			break;
		}
		CPU_REMCLOCK -= 2 + 2 + 7;
	}

	if (iters == 0)
		return REFUSE(IDIOM_COLMASK, reason);

	CPU_AX = (UINT16)ax;
	CPU_DH = (UINT8)dh;
	CPU_CH = (UINT8)ch;
	CPU_SI = (UINT16)si;
	CPU_DI = (UINT16)di;
	{
		/* the flags of the last row: add di,imm8 and dec ch */
		UINT32 d = di_last, s = step, r, c = (ch + 1) & 0xff;

		WORD_ADD(r, d, s);
		(void)r;
		BYTE_DEC(c);
	}
	CPU_PREV_EIP = ip + 23;				/* the jne */
	CPU_EIP = (ch != 0) ? ip : ip + 25;
	IDIOM_COUNT_INSTS(insts);
	np2_idiom_stat[IDIOM_COLMASK].entries++;
	np2_idiom_stat[IDIOM_COLMASK].iters += iters;
	np2_idiom_stat[IDIOM_COLMASK].rows += iters;
	np2_idiom_stat[IDIOM_COLMASK].insts += insts;
	return 1;
}

/* ------------------------------------------------------------------------------------------------
 * E: column of words that skips zero bytes ("colskip"). Entered at the LODSW.
 *
 *   L+0   AD            lodsw
 *   L+1   0A E4         or   ah,ah
 *   L+3   74 05         je   L+10
 *   L+5   26 89 05      mov  es:[di],ax
 *   L+8   EB 07         jmp  L+17
 *   L+10  0A C0         or   al,al
 *   L+12  74 03         je   L+17
 *   L+14  26 88 05      mov  es:[di],al
 *   L+17  83 C7 ib*     add  di,imm8
 *   L+20  E2 EA         loop L
 *
 * 7 or 8 instructions per row. The flags that are visible when a row is complete are those of
 * ADD DI,imm8 (LOOP changes none).
 * --------------------------------------------------------------------------------------------- */

static int
colskip_run(void)
{
	const UINT32 ip = CPU_PREV_EIP;
	const UINT8 *code;
	const UINT8 *codepage;
	IDIOM_WIN ws, wd;
	UINT32 si, di, di_last, ax, cx;
	UINT32 step;
	SINT32 wait, bound;
	UINT32 iters, insts;
	UINT reason;

	code = idiom_code(ip, 0, 22);
	if (code == NULL)
		return REFUSE(IDIOM_COLSKIP, IDIOM_R_MODE);
	if (code[0] != 0xad || !IDIOM_IS4(code + 1, 0x0a, 0xe4, 0x74, 0x05) || !IDIOM_IS4(code + 5, 0x26, 0x89, 0x05, 0xeb) ||
	    !IDIOM_IS4(code + 9, 0x07, 0x0a, 0xc0, 0x74) || !IDIOM_IS4(code + 13, 0x03, 0x26, 0x88, 0x05) ||
	    code[17] != 0x83 || code[18] != 0xc7 || code[20] != 0xe2 || code[21] != 0xea)
		return REFUSE(IDIOM_COLSKIP, IDIOM_R_NOMATCH);
	if (!((np2_idiom_mask >> IDIOM_COLSKIP) & 1))
		return 0;
	if (!idiom_mode_ok())
		return REFUSE(IDIOM_COLSKIP, IDIOM_R_MODE);
	if (CPU_FLAG & D_FLAG)
		return REFUSE(IDIOM_COLSKIP, IDIOM_R_DF);

	codepage = IDIOM_CODEPAGE();
	WIN_INIT(&ws);
	WIN_INIT(&wd);
	si = CPU_SI;
	di = CPU_DI;
	ax = CPU_AX;
	cx = CPU_CX;
	di_last = di;
	step = __CBW(code[19]);
	wait = idiom_maxwait();
	/* the most a row can cost: lodsw, or, je taken, or, je taken, add, loop taken = 5+2+7+2+7+2+8 */
	bound = 33 + wait;
	iters = insts = 0;
	reason = IDIOM_R_CLOCK;

	for (;;) {
		UINT32 w;

		if (CPU_REMCLOCK <= bound) {
			reason = IDIOM_R_CLOCK;
			break;
		}
		if (!WIN_HAS(&ws, si, 2) && (!idiom_window(&ws, CPU_DS_INDEX, si, 2, 0, NULL) || ws.host == NULL)) {
			WIN_INIT(&ws);
			reason = IDIOM_R_SRC;
			break;
		}
		if (!WIN_HAS(&wd, di, 2) && !idiom_window(&wd, CPU_ES_INDEX, di, 2, 1, codepage)) {
			WIN_INIT(&wd);
			reason = IDIOM_R_DST;
			break;
		}
		w = LOADINTELWORD(WIN_HOST(&ws, si));
		si = (si + 2) & 0xffff;
		ax = w;
		if (w & 0xff00) {
			/* lodsw, or ah,ah, je not taken, mov es:[di],ax, jmp */
			CPU_REMCLOCK -= 5 + 2 + 2 + 3;
			if (wd.host != NULL) {
				STOREINTELWORD(WIN_HOST(&wd, di), w);
			} else {
				(*wd.fn.wr16)(WIN_PHYS(&wd, di), (REG16)w);
			}
			CPU_REMCLOCK -= 7;
			insts += 7;
		} else if (w & 0xff) {
			/* lodsw, or ah,ah, je taken, or al,al, je not taken, mov es:[di],al */
			CPU_REMCLOCK -= 5 + 2 + 7 + 2 + 2 + 3;
			if (wd.host != NULL) {
				*WIN_HOST(&wd, di) = (UINT8)w;
			} else {
				(*wd.fn.wr8)(WIN_PHYS(&wd, di), (REG8)w);
			}
			insts += 8;
		} else {
			/* lodsw, or ah,ah, je taken, or al,al, je taken */
			CPU_REMCLOCK -= 5 + 2 + 7 + 2 + 7;
			insts += 7;
		}
		/* add di,imm8 / loop */
		di_last = di;
		di = (di + step) & 0xffff;
		cx = (cx - 1) & 0xffff;
		iters++;
		if (cx == 0) {
			CPU_REMCLOCK -= 2 + 4;
			break;
		}
		CPU_REMCLOCK -= 2 + 8;
	}

	if (iters == 0)
		return REFUSE(IDIOM_COLSKIP, reason);

	CPU_AX = (UINT16)ax;
	CPU_CX = (UINT16)cx;
	CPU_SI = (UINT16)si;
	CPU_DI = (UINT16)di;
	{
		/* the flags of the last row: add di,imm8 */
		UINT32 d = di_last, s = step, r;

		WORD_ADD(r, d, s);
		(void)r;
	}
	CPU_PREV_EIP = ip + 20;				/* the loop */
	CPU_EIP = (cx != 0) ? ip : ip + 22;
	IDIOM_COUNT_INSTS(insts);
	np2_idiom_stat[IDIOM_COLSKIP].entries++;
	np2_idiom_stat[IDIOM_COLSKIP].iters += iters;
	np2_idiom_stat[IDIOM_COLSKIP].rows += iters;
	np2_idiom_stat[IDIOM_COLSKIP].insts += insts;
	return 1;
}

/* LODSW followed by ROR AX,CL / MOV DH,AL: the sprite plane loops (AND AL,imm8 or AND AL,BH next) or the
 * column of masked rows (AND AL,DL next) */
static int
lodsw_ror_run(void)
{
	const UINT8 *code = idiom_code(CPU_PREV_EIP, 0, 7);

	if (code != NULL && code[5] == 0x22 && code[6] == 0xc2)
		return colmask_run();
	return sprite_run();
}

int
idiom_sprite(void)
{
#if IDIOM_SUPPORTED
	return IDIOM_RUN(0, lodsw_ror_run);
#else
	return 0;
#endif
}

int
idiom_colskip(void)
{
#if IDIOM_SUPPORTED
	return IDIOM_RUN(0, colskip_run);
#else
	return 0;
#endif
}

/* ------------------------------------------------------------------------------------------------
 * B: tile scan. Entered at the CMP; skips tiles whose flag byte is 0 (7 instructions each).
 *
 *   T+0   80 3F 00      cmp  byte [bx],0
 *   T+3   74 27         je   T+44
 *   T+5   ...           (39 bytes: the path of a tile that needs work; not looked at, never executed here)
 *   T+44  83 C7 02      add  di,2
 *   T+47  83 C6 02      add  si,2
 *   T+50  43            inc  bx
 *   T+51  FE CA         dec  dl
 *   T+53  75 C9         jne  T
 *
 * Leaves in front of the CMP of the first tile whose flag is not 0 (the interpreter executes that CMP),
 * or behind the JNE when DL reaches 0.
 * --------------------------------------------------------------------------------------------- */

static int
tilescan_run(void)
{
	const UINT32 ip = CPU_PREV_EIP;
	const UINT8 *code;
	IDIOM_WIN wr;
	UINT32 bx, si, di, dl, total;
	UINT reason;

	code = idiom_code(ip, 0, 55);
	if (code == NULL)
		return REFUSE(IDIOM_TILESCAN, IDIOM_R_MODE);
	if (code[0] != 0x80 || !IDIOM_IS4(code + 1, 0x3f, 0x00, 0x74, 0x27) ||
	    !IDIOM_IS4(code + 44, 0x83, 0xc7, 0x02, 0x83) || !IDIOM_IS4(code + 48, 0xc6, 0x02, 0x43, 0xfe) ||
	    code[52] != 0xca || code[53] != 0x75 || code[54] != 0xc9)
		return REFUSE(IDIOM_TILESCAN, IDIOM_R_NOMATCH);
	if (!((np2_idiom_mask >> IDIOM_TILESCAN) & 1))
		return 0;
	if (!idiom_mode_ok())
		return REFUSE(IDIOM_TILESCAN, IDIOM_R_MODE);

	bx = CPU_BX;
	si = CPU_SI;
	di = CPU_DI;
	dl = CPU_DL;
	total = 0;
	WIN_INIT(&wr);
	reason = IDIOM_R_CLOCK;

	/* one clean tile: cmp 7, je taken 7, add 2, add 2, inc 2, dec 2, jne taken 7 = 29 (the last jne of
	 * the loop is not taken: 2); its only memory access reads plain RAM: no wait */
	for (;;) {
		const UINT8 *p;
		UINT32 n, a, k;

		if (CPU_REMCLOCK <= 29) {
			reason = IDIOM_R_CLOCK;
			break;
		}
		if (!WIN_HAS(&wr, bx, 1) && (!idiom_window(&wr, CPU_DS_INDEX, bx, 1, 0, NULL) || wr.host == NULL)) {
			reason = IDIOM_R_SRC;
			break;
		}
		n = dl ? dl : 256;
		a = wr.hi - bx;
		if (a < n)
			n = a;
		a = (UINT32)(CPU_REMCLOCK - 29 - 1) / 29 + 1;
		if (a < n)
			n = a;
		p = WIN_HOST(&wr, bx);
		for (k = 0; k < n && p[k] == 0; k++)
			;
		if (k != 0) {
			bx = (bx + k) & 0xffff;
			si = (si + 2 * k) & 0xffff;
			di = (di + 2 * k) & 0xffff;
			dl = (dl - k) & 0xff;
			total += k;
			CPU_REMCLOCK -= (SINT32)k * 29;
			if (dl == 0) {
				CPU_REMCLOCK += 5;	/* the last jne is not taken */
				break;
			}
		}
		if (k < n) {
			reason = IDIOM_R_DATA;		/* a tile that needs work */
			break;
		}
	}

	if (total == 0)
		return REFUSE(IDIOM_TILESCAN, reason);

	CPU_BX = (UINT16)bx;
	CPU_SI = (UINT16)si;
	CPU_DI = (UINT16)di;
	CPU_DL = (UINT8)dl;
	{
		/* the flags of the last tile: add si,2 (all flags; it overwrites those of cmp and add di),
		 * inc bx and dec dl (all but the carry) */
		UINT32 d = (si - 2) & 0xffff, src = 2, r;
		UINT32 b = (bx - 1) & 0xffff;
		UINT32 c = (dl + 1) & 0xff;

		WORD_ADD(r, d, src);
		WORD_INC(b);
		BYTE_DEC(c);
	}
	CPU_PREV_EIP = ip + 53;				/* jne T */
	CPU_EIP = (dl != 0) ? ip : ip + 55;
	IDIOM_COUNT_INSTS(7 * total);
	np2_idiom_stat[IDIOM_TILESCAN].entries++;
	np2_idiom_stat[IDIOM_TILESCAN].iters += total;
	np2_idiom_stat[IDIOM_TILESCAN].insts += 7 * total;
	return 1;
}

int
idiom_tilescan(void)
{
#if IDIOM_SUPPORTED
	return IDIOM_RUN(1, tilescan_run);
#else
	return 0;
#endif
}

/* ------------------------------------------------------------------------------------------------
 * C: word copy inside ES with strides (a column of VRAM words from one place to another). Entered at
 * the ES prefix of the first instruction.
 *
 *   V+0   26 8B 04      mov  ax,es:[si]
 *   V+3   26 89 05      mov  es:[di],ax
 *   V+6   83 C6 ib*     add  si,imm8
 *   V+9   83 C7 ib*     add  di,imm8
 *   V+12  E2 F2         loop V
 *
 * Source and destination are plain RAM or graphics VRAM; VRAM is read and written through the handlers of
 * its block (plain, GRCG, EGC), one call per word, at the clock value the interpreter has at that point.
 * --------------------------------------------------------------------------------------------- */

static int
vramcopy_run(void)
{
	const UINT32 ip = CPU_PREV_EIP;
	const UINT8 *code, *codepage;
	IDIOM_WIN ws, wd;
	UINT32 si, di, ax, cx, total, imm_s, imm_d;
	SINT32 bound;
	UINT reason;
	int patcopy;
	UINT32 direct = 0;

	code = idiom_code(ip, 0, 14);
	if (code == NULL)
		return REFUSE(IDIOM_VRAMCOPY, IDIOM_R_MODE);
	if (code[0] != 0x26 || !IDIOM_IS4(code + 1, 0x8b, 0x04, 0x26, 0x89) || code[5] != 0x05 || code[6] != 0x83 ||
	    code[7] != 0xc6 || code[9] != 0x83 || code[10] != 0xc7 || code[12] != 0xe2 || code[13] != 0xf2)
		return REFUSE(IDIOM_VRAMCOPY, IDIOM_R_NOMATCH);
	if (!((np2_idiom_mask >> IDIOM_VRAMCOPY) & 1))
		return 0;
	if (!idiom_mode_ok())
		return REFUSE(IDIOM_VRAMCOPY, IDIOM_R_MODE);

	codepage = IDIOM_CODEPAGE();
	imm_s = __CBW(code[8]);
	imm_d = __CBW(code[11]);
	si = CPU_SI;
	di = CPU_DI;
	ax = CPU_AX;
	cx = CPU_CX;
	total = 0;
	WIN_INIT(&ws);
	WIN_INIT(&wd);
	/* one word: mov 5, mov 3, add 2, add 2, loop taken 8 = 20 (the last loop is not taken: 4); a read and a
	 * write that can both wait */
	bound = 20 + 2 * idiom_maxwait();
	reason = IDIOM_R_CLOCK;
	/* the EGC in the state in which a word read and a word write are a copy through the pattern register
	 * (memegc.c egc_patcopy): stays so as long as nothing but egc_patcopy() touches the EGC */
	patcopy = np2_idiom_egcfast && egc_patcopy_ready();

	for (;;) {
		if (CPU_REMCLOCK <= bound) {
			reason = IDIOM_R_CLOCK;
			break;
		}
		if (!WIN_HAS(&ws, si, 2) && !idiom_window(&ws, CPU_ES_INDEX, si, 2, 0, NULL)) {
			WIN_INIT(&ws);
			reason = IDIOM_R_SRC;
			break;
		}
		if (!WIN_HAS(&wd, di, 2) && !idiom_window(&wd, CPU_ES_INDEX, di, 2, 1, codepage)) {
			WIN_INIT(&wd);
			reason = IDIOM_R_DST;
			break;
		}
		if (patcopy && ws.host == NULL && wd.host == NULL && ws.fn.rd16 == memegc_rd16 && wd.fn.wr16 == memegc_wr16 &&
		    !((WIN_PHYS(&ws, si) | WIN_PHYS(&wd, di)) & 1)) {
			/* mov ax,es:[si] / mov es:[di],ax as one copy through the pattern register */
			CPU_REMCLOCK -= 5 + 3;
			ax = egc_patcopy(WIN_PHYS(&ws, si), WIN_PHYS(&wd, di)) & 0xffff;
			direct++;
		} else {
			patcopy = 0;
			/* mov ax,es:[si] */
			CPU_REMCLOCK -= 5;
			if (ws.host != NULL) {
				ax = LOADINTELWORD(WIN_HOST(&ws, si));
			} else {
				ax = (*ws.fn.rd16)(WIN_PHYS(&ws, si)) & 0xffff;
			}
			/* mov es:[di],ax */
			CPU_REMCLOCK -= 3;
			if (wd.host != NULL) {
				STOREINTELWORD(WIN_HOST(&wd, di), ax);
			} else {
				(*wd.fn.wr16)(WIN_PHYS(&wd, di), (REG16)ax);
			}
		}
		/* add si,imm8 / add di,imm8 / loop */
		si = (si + imm_s) & 0xffff;
		di = (di + imm_d) & 0xffff;
		cx = (cx - 1) & 0xffff;
		total++;
		if (cx == 0) {
			CPU_REMCLOCK -= 2 + 2 + 4;
			break;
		}
		CPU_REMCLOCK -= 2 + 2 + 8;
	}

	if (total == 0)
		return REFUSE(IDIOM_VRAMCOPY, reason);

	CPU_AX = (UINT16)ax;
	CPU_CX = (UINT16)cx;
	CPU_SI = (UINT16)si;
	CPU_DI = (UINT16)di;
	{
		/* the flags of the last add di,imm8 (it overwrites those of add si; loop leaves them alone) */
		UINT32 d = (di - imm_d) & 0xffff, src = imm_d, r;

		WORD_ADD(r, d, src);
	}
	CPU_PREV_EIP = ip + 12;				/* loop V */
	CPU_EIP = (cx != 0) ? ip : ip + 14;
	IDIOM_COUNT_INSTS(5 * total);
	np2_idiom_stat[IDIOM_VRAMCOPY].entries++;
	np2_idiom_stat[IDIOM_VRAMCOPY].iters += total;
	np2_idiom_stat[IDIOM_VRAMCOPY].rows += direct;		/* here: words copied by egc_patcopy() */
	np2_idiom_stat[IDIOM_VRAMCOPY].insts += 5 * total;
	return 1;
}

int
idiom_vramcopy(void)
{
#if IDIOM_SUPPORTED
	return IDIOM_RUN(2, vramcopy_run);
#else
	return 0;
#endif
}
