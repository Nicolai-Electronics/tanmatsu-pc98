/*
 * fastexec.c - fast interpreter path of the IA-32 core for 16-bit real-mode and virtual-8086 code
 * (Tanmatsu port).
 *
 * A second, tight interpreter loop that shares the CPU state (i386core) with the generic interpreter
 * of cpu.c / instructions/. exec_allstep() calls fastexec_run() in front of every generic instruction;
 * fastexec_run() executes instructions as long as they are "plain" and returns at the first one that is
 * not ("bail"), with the complete state at that instruction boundary, so the generic code executes it.
 * The generic interpreter is the reference: after every instruction executed here the machine state is
 * the state the generic interpreter would have produced (registers, EIP, CPU_PREV_EIP, flags in the
 * CPU_FLAGL / CPU_OV representation, segment registers and descriptor caches, CPU_REMCLOCK, memory and
 * device state). Not reproduced: the decode scratch CPU_STATSAVE.cpu_inst (the generic loop reloads it
 * from cpu_inst_default at every instruction) and descriptor_t.u.seg.d_pad of a segment register loaded
 * here (the generic load_segreg() copies an uninitialised stack word into it; nothing reads it).
 *
 * Rules of the fast path
 *  - Only real mode or V86 mode with 16-bit default operand and address size, 16-bit stack, CPU_TRAP
 *    clear, EIP <= 0xFFFF and all six segment descriptor caches in the form segdesc_set_default() gives
 *    them (limit 0xFFFF, read/write, DPL = RPL = 3 in V86 mode and 0 in real mode). Never protected mode.
 *  - An instruction never faults here and is never executed half: decode, resolve every memory operand,
 *    only then modify state. Everything that is not plain is left to the generic interpreter: opcodes and
 *    prefix combinations without a handler, pages the generic path would have to walk the page tables
 *    for, accesses that cross a 4 KB page or touch the 64 KB end of a segment, instruction bytes that
 *    cross the page end or the 64 KB IP limit, I/O, interrupts, HLT, CLI/STI/PUSHF/POPF/INT/IRET, MOV SS /
 *    POP SS, REP, the 0x67 and LOCK prefixes, x87, #DE.
 *  - CPU_REMCLOCK, CPU_EIP and CPU_PREV_EIP live in locals of the loop and are written back at every exit
 *    and before every call that can reach device code.
 *
 * Memory
 *  "ftlb": direct-mapped table of 256 linear pages with a read tag, a write tag and a host addend. A page
 *  gets a tag only when the generic path does that access without side effect and without fault, and
 *  only for plain RAM:
 *    paging off: linear page below 0xA0000 (mem[]; identical to memp_read/write*_fast);
 *    paging on:  the data TLB of paging.c holds the page with user-mode permission for the access (for
 *                writes that implies the dirty bit) and a direct host page (TLBF_DIRECT_READ/WRITE).
 *  Everything else that is accessible (VRAM, text RAM, EGC, ROM, HMA, MMIO, extended memory without
 *  paging) is "device memory": the access goes through the physical accessors cpu_memoryread*() /
 *  cpu_memorywrite*() (= memp_*_fast) exactly like the generic path, which dispatch through the live
 *  handler tables. The first 4 KB page never gets a write tag because memp_write8_fast() drops byte
 *  writes to 0x457; that single case is left to the generic interpreter.
 *  With paging the ftlb is a strict subset of the data TLB, so stale-TLB behaviour is the generic one.
 *  Device memory comes in two forms:
 *   - the handlers the game draws with (MOV Eb/Ev,Gb/Gv, MOV Gb/Gv,Eb/Ev, STOSB/W/D) have a variant of their
 *     own: the fourth word of an ftlb entry is a "device tag" (the page, when reads and writes both go to
 *     the accessors; the addend is then physical - linear address). The access is the last thing these
 *     instructions do, so the accessor is called with exactly the state the generic handler has at that
 *     point (clock charged, CPU_EIP behind the instruction, CPU_PREV_EIP at its first byte, CPU_REMCLOCK
 *     written before and reloaded after the call: the VRAM/EGC/text handlers charge memory wait cycles);
 *   - every other handler goes through fx_slow(): a read is done at once into a buffer (it comes before
 *     any state change; CPU_REMCLOCK is written before and reloaded after, EIP is that of the instruction
 *     start, which the read handlers do not look at); the one write of an instruction goes to a buffer
 *     and is carried out at the instruction boundary (fx_dev_flushw from "careful") with the final EIP,
 *     CPU_PREV_EIP and clock. Forms that could not complete this way are left to the generic interpreter.
 *  The device tag caches only "this linear page is not plain RAM" and its physical address, never what the
 *  handler tables point to, so it has the life of the read/write tags (same flush sites).
 *
 * Where the ftlb is flushed (fastexec_flush / fastexec_flush_page) and why this is complete
 *  1. paging.c tlb_init()        - whole TLB cleared: reset (ia32_initreg), tlb_flush_all() = A20 line
 *                                  changes (CPU_A20EN, ia32a20enable), MMIO map changes
 *                                  (memp_mmio_range_add/remove) and state loads all come through here.
 *  2. paging.c tlb_flush()       - CR3 load, CR0/CR4 paging bit changes, task switch.
 *  3. paging.c tlb_flush_page()  - INVLPG: that page only.
 *  4. paging.c tlb_update()      - a data TLB entry is replaced or its permissions change (page walk):
 *                                  the evicted page and the new page; keeps the subset property.
 *  5. ia32.c ia32_setextsize()   - the extended memory block (host pointers) is reallocated.
 *  6. fastexec_run() entry       - "context" = CPU_STAT_PAGING differs from the one the table was filled
 *                                  in (real mode <-> V86 with paging): whole table. A V86 -> ring 0 ->
 *                                  V86 round trip keeps the context and the table (ring 0 changes of the
 *                                  TLB arrive through 1-4).
 *  7. fastexec_flush() also arms the comparison of fastexec_force_bail[] with the copy the dispatch
 *     table was patched from (see below); it does not touch the dispatch tables otherwise.
 *  Not needed: memm_vram()/memm_arch() (handler table swaps): device memory is never cached as a host
 *  pointer, and RAM below 0xA0000 is never remapped. A20: without paging only linear pages below 0xA0000
 *  have host pointers (independent of A20) and device accesses pass the unmasked address to the
 *  accessor, which applies the mask; with paging see 1.
 *
 * Instruction bytes
 *  A host pointer into the current code page, taken from the code-fetch cache of cpu_mem.c (cpu_cf_lin /
 *  cpu_cf_bias). When execution leaves the page, the cache is refilled with cpu_codefetch_slow() - the
 *  call the generic loop makes for the first opcode byte - but only when that call cannot fault and has
 *  no side effect (no paging, or the instruction TLB holds the page for user mode; and the page is
 *  directly readable, memp_codepage()). Otherwise the instruction is left to the generic interpreter.
 *  The "code window" is the range of IP whose bytes lie in that page: the offsets x in 0..0xFFFF with
 *  (CS.base + x) mod 2^32 inside the page, exactly what the generic fetch tests for every byte (a CS base
 *  just below 4 GB wraps; see fx_code_window()). Jumps inside the window continue without a look at the
 *  cache. The window is kept from one fastexec_run() to the next only while the code-fetch cache still
 *  holds that page with the same host bias and CS still has the same base; inside a run it is given up
 *  when the cache is invalidated (cpu_cf_lin changes) and whenever CS is loaded.
 *
 * Dispatch
 *  Threaded: every handler ends with an indirect jump through a table of handler addresses indexed by
 *  the next opcode byte (one table each for the one-byte opcodes, 0F xx, 66 xx and 66 0F xx). The group
 *  opcodes 80/82, 81, 83, FE and D3 dispatch a second time on ModRM >> 3 (mod and /r), so that the
 *  register form and the memory form of every operation have a handler of their own. ES: in front of the
 *  four byte/word MOVs is one handler (L_ES_MOV_...); every other prefix sets state and forces the next
 *  instruction boundary through "careful", which resets it.
 *
 * fastexec_force_bail[] (bisecting a wrong handler)
 *  A non-zero entry for the first byte of an instruction (prefixes included) leaves the instruction to
 *  the generic interpreter. The table is not read per instruction: the entries of the one-byte dispatch
 *  table are patched to L_FORCED instead. It is sampled by fastexec_force_bail_sync() and at the first
 *  fastexec_run() after a fastexec_flush(); set it before the machine starts or call the sync function.
 *
 * Idle-loop skip (idleskip.h)
 *  Taken JMP rel8 and taken Jcc rel8 call idleskip_backjump() for a backward jump of at most 64 bytes
 *  with CPU_EIP, CPU_PREV_EIP and CPU_REMCLOCK written (labels idle_taken / idle_taken_far) and reload
 *  the clock; a not taken Jcc rel8 does IDLESKIP_NOTTAKEN(). No hook in LOOP/JCXZ and the near jumps,
 *  like the generic handlers. IDLESKIP_SLICE() stays in exec_allstep().
 */

#include "compiler.h"
#include "cpu.h"
#include "ia32.mcr"
#include "instructions/shift_rotate.mcr"
#include "inst_table.h"
#include "instructions/data_trans.h"
#include "fastexec.h"
#include "idleskip.h"
#include "idiom.h"

#if !defined(__GNUC__)
#error fastexec.c needs GNU C (labels as values, statement attributes)
#endif

#define	FX_LIKELY(x)	__builtin_expect(!!(x), 1)
#define	FX_UNLIKELY(x)	__builtin_expect(!!(x), 0)
/* hide the value of a pointer from the optimiser so that it stays in one register */
#define	FX_OPAQUE(p)	__asm__ volatile("" : "+r"(p))

int np2_fastexec_enable = 1;
UINT8 fastexec_force_bail[256];
static UINT8 fx_fb_shadow[256];	/* fastexec_force_bail[] as the dispatch table has it */
static UINT8 fx_fb_check;	/* compare the two at the next entry of the loop */

#if defined(NP2_PROF_INSTS)
extern unsigned long np2prof_insts;
#endif

#if defined(NP2_HOSTSIM)
unsigned long long fastexec_stat_exec;
unsigned long long fastexec_stat_bail;
unsigned long long fastexec_stat_bailop[2][256];
unsigned long long fastexec_stat_bailwhy[FXW_MAX];
unsigned long long fastexec_stat_bailwhyop[FXW_MAX][2][256];
unsigned long long fastexec_stat_enter;
unsigned long long fastexec_stat_refill;
unsigned long long fastexec_stat_slow;
unsigned long long fastexec_stat_dev;
static int fx_single;		/* fastexec_test_step(): stop after one instruction */
static int fx_stepped;		/* HOSTSIM_STEP() already done for the current instruction */
static int fx_why;		/* reason of the next bail */
#define	FX_SETWHY(w)	(fx_why = (w))
#else
#define	FX_SETWHY(w)	((void)0)
#endif

/* ---- tables ------------------------------------------------------------------------------------- */

#define	FX_MAXLEN	16	/* no instruction executed here is longer */
#define	FX_MAXPFX	3	/* at most this many prefix bytes */

#define	FX_NOTAG	(~(UINTPTR)0)

/* One block addressed from one base register W = &fx_hot[FXH_MID] (RV32: every hot access is a 12-bit
 * offset from W or from an ftlb entry pointer):
 *   W[op]                dispatch table of the one-byte opcodes
 *   W[-256 + op]         ... of the 0F xx opcodes
 *   W[-512 + 32 * g + (ModRM >> 3)]  second dispatch of the group opcodes 80/82, 81, 83, FE, D3 (g = FXG_...)
 *   W[-768 + op]         ... of the opcodes behind an operand size prefix
 *   W[-1024 + op]        ... of 66 0F xx
 *   W[256 + 4 * i ...]   ftlb entry i: read tag, write tag (linear page number or FX_NOTAG), host addend
 *                        (host address = addend + linear address), device tag: linear page number when
 *                        reads and writes of the page both go to the physical accessors (the addend is
 *                        then physical address - linear address), else FX_NOTAG */
static UINTPTR fx_hot[1024 + 256 + 4 * 256];
#define	FXH_MID		1024
#define	FXH_OPTAB	0
#define	FXH_0F		(-256)
#define	FXH_GRP		(-512)
#define	FXH_66		(-768)
#define	FXH_660F	(-1024)
enum { FXG_80 = 0, FXG_81, FXG_83, FXG_FE, FXG_D3, FXG_N };	/* at most 8 */
#define	FXH_TLB		256
#define	FXE_RTAG	0
#define	FXE_WTAG	1
#define	FXE_ADDEND	2
#define	FXE_DTAG	3
#define	FX_TLBENT(i)	(&fx_hot[FXH_MID + FXH_TLB + 4 * (i)])

/* device pages (out-of-line path only): linear page number, physical page address | FXD_R | FXD_W */
static UINTPTR fx_dtag[256];
static UINT32 fx_dinfo[256];
#define	FXD_R		1
#define	FXD_W		2

/* Second block, addressed from XP = (UINT8 *)&fx_tab + FXT_MID */
typedef struct {
	const UINT16	*eab[256];	/* 16-bit effective address by ModRM byte: base register ... */
	const UINT16	*eai[256];	/* ... and index register (or &zero) */
	UINT8		szpc[512];	/* copy of iflags[] (szpcflag) */
	UINT8		r8b20[256];	/* offset in I386STAT of the byte register of ModRM bits 2-0 */
	UINT8		r8b53[256];	/* ... of ModRM bits 5-3 */
	UINT8		eak[256];	/* displacement: 0 none, 1 disp8, 2 disp16 */
	UINT8		eas[256];	/* default segment: offset of its descriptor in cpu_stat.sreg[] */
	/* state shared between the loop and its out-of-line helpers */
	const UINT8	*ipb;		/* host address of CS:0000 in the current code window */
	UINT32		wlo, whi;	/* IP range [lo, hi) of the current code window */
	UINT32		cfpage;		/* cpu_cf_lin of the current code window (2 = none) */
	UINT32		wbase;		/* CS base the window was made for */
	UINTPTR		wbias;		/* cpu_cf_bias the window was made from */
	UINT32		npfx;		/* prefix bytes of the current instruction */
	UINT32		pendw;		/* size of the pending device write (0 = none) */
	UINT32		pendw_addr;	/* its physical address */
	const UINT32	*segt;		/* descriptor cache words 3-5 of a data ([0..2]) / code ([3..5]) segment in this mode */
	UINT16		zero;
} FXTAB;
static FXTAB fx_tab;
#define	FXT_MID		((ptrdiff_t)(512 * sizeof(void *)))
#define	FXT_OFF(f)	((ptrdiff_t)offsetof(FXTAB, f) - FXT_MID)

#define	FXSEG(idx)	((SINT32)((idx) * sizeof(descriptor_t)))

static UINT8 fx_inited;
static UINT8 fx_ctx_valid;
static UINT8 fx_ctx_paging;	/* CPU_STAT_PAGING the ftlb was filled in */

static UINT8 fx_rdbuf[4];	/* value of a device read */
static UINT8 fx_wrbuf[4];	/* value of the pending device write */
static UINT32 fx_segtmpl[2][2][3];	/* [V86][code]: words 3-5 of a descriptor cache made by load_segreg() */
static UINT8 fx_segtmpl_ok[2];

/* ---- flush -------------------------------------------------------------------------------------- */

void
fastexec_flush(void)
{
	int i;

	for (i = 0; i < 256; i++) {
		FX_TLBENT(i)[FXE_RTAG] = FX_NOTAG;
		FX_TLBENT(i)[FXE_WTAG] = FX_NOTAG;
		FX_TLBENT(i)[FXE_DTAG] = FX_NOTAG;
		fx_dtag[i] = FX_NOTAG;
	}
	fx_fb_check = 1;
}

void
fastexec_force_bail_sync(void)
{
	fx_fb_check = 1;
}

void
fastexec_flush_page(UINT32 laddr)
{
	UINTPTR page = laddr >> 12;
	UINT32 i = (UINT32)page & 0xff;

	if (FX_TLBENT(i)[FXE_RTAG] == page)
		FX_TLBENT(i)[FXE_RTAG] = FX_NOTAG;
	if (FX_TLBENT(i)[FXE_WTAG] == page)
		FX_TLBENT(i)[FXE_WTAG] = FX_NOTAG;
	if (FX_TLBENT(i)[FXE_DTAG] == page)
		FX_TLBENT(i)[FXE_DTAG] = FX_NOTAG;
	if (fx_dtag[i] == page)
		fx_dtag[i] = FX_NOTAG;
}

/* ---- out-of-line memory operand resolution ------------------------------------------------------ */

#define	FXK_SIZE	0x07
#define	FXK_W		0x08	/* write access */
#define	FXK_RMW		0x10	/* read-modify-write (with FXK_W): device memory is read now */
#define	FXK_RAM		0x20	/* plain RAM only; device memory is left to the generic interpreter */

/*
 * Host address for an access of (kind & FXK_SIZE) bytes at linear address lin, or NULL when the
 * instruction has to be left to the generic interpreter (nothing happened then).
 *
 * Device memory: a read is done here and now and the address of the value is returned, so a read from
 * device memory has to be the last operand an instruction resolves (it cannot bail any more after it).
 * A write returns a buffer and is carried out at the end of the instruction (fx_dev_flushw); a
 * read-modify-write reads now into that buffer.
 *
 * pc: host address of the opcode (after the prefixes), pc0: lazy CPU_PREV_EIP; CPU_REMCLOCK is up to date.
 */
static UINT8 *
fx_slow(UINT32 lin, UINT32 kind, const UINT8 *pc, const UINT8 *pc0)
{
	UINT32 size = kind & FXK_SIZE;
	UINT32 off = lin & 0xfff;
	UINTPTR page = lin >> 12;
	UINT32 idx = (UINT32)page & 0xff;
	UINT32 info, pa, v, need;

#if defined(NP2_HOSTSIM)
	fastexec_stat_slow++;
#endif
	if (off + size > 0x1000) {
		FX_SETWHY(FXW_PAGECROSS);
		return NULL;
	}
	need = (kind & FXK_W) ? FXD_W : FXD_R;
	if (fx_dtag[idx] != page || !(fx_dinfo[idx] & need)) {
		UINT8 *rhost, *whost, *direct;
		UINT32 ppage;		/* physical page address */
		UINT32 perm;		/* FXD_R | FXD_W: what the generic path does without a page walk */
		UINT32 dev;

		if (!fx_ctx_paging) {
			ppage = lin & ~(UINT32)0xfff;
			perm = FXD_R | FXD_W;
			rhost = whost = (page < (0xa0000 >> 12)) ? mem + ppage : NULL;
		} else {
			UINT8 *host = NULL;
			UINT32 pr = tlb_fastexec_probe(lin, &ppage, &host);

			perm = pr & (FXD_R | FXD_W);
			rhost = (pr & 4) ? host : NULL;
			whost = (pr & 8) ? host : NULL;
		}
		if (!(perm & need)) {
			FX_SETWHY(FXW_TLB);
			return NULL;
		}
		/* (re)fill slot idx for this page: host pointers for plain RAM, the rest is device memory */
		if (!(perm & FXD_R)) {
			rhost = NULL;
		}
		if (!(perm & FXD_W)) {
			whost = NULL;
		}
		FX_TLBENT(idx)[FXE_ADDEND] =
		    (UINTPTR)((rhost != NULL) ? rhost : whost) - ((UINTPTR)page << 12);
		FX_TLBENT(idx)[FXE_RTAG] = (rhost != NULL) ? page : FX_NOTAG;
		/* no write tag for physical page 0: byte writes to 0x457 need a look (below) */
		FX_TLBENT(idx)[FXE_WTAG] = (whost != NULL && ppage != 0) ? page : FX_NOTAG;
		dev = (((perm & FXD_R) && rhost == NULL) ? FXD_R : 0)
		    | (((perm & FXD_W) && whost == NULL) ? FXD_W : 0);
		fx_dtag[idx] = dev ? page : FX_NOTAG;
		fx_dinfo[idx] = ppage | dev;
		if (dev == (FXD_R | FXD_W)) {
			/* device memory both ways: the loop calls the accessors itself (FX_RES_x_DEV) */
			FX_TLBENT(idx)[FXE_DTAG] = page;
			FX_TLBENT(idx)[FXE_ADDEND] = (UINTPTR)ppage - ((UINTPTR)page << 12);
		} else {
			FX_TLBENT(idx)[FXE_DTAG] = FX_NOTAG;
		}

		direct = (kind & FXK_W) ? whost : rhost;
		if (direct != NULL) {
			if ((kind & FXK_W) && ppage == 0 && size == 1 && off == 0x457) {
				/* memp_write8_fast() drops this byte, a direct write through the TLB does
				 * not: left to the generic code */
				FX_SETWHY(FXW_SPECIAL);
				return NULL;
			}
			return direct + off;
		}
	}

	/* device memory */
	info = fx_dinfo[idx];
	if (kind & FXK_RAM) {
		FX_SETWHY(FXW_DEVICE);
		return NULL;
	}
	pa = (info & ~(UINT32)0xfff) + off;
	if ((kind & (FXK_W | FXK_RMW)) == FXK_W) {
		fx_tab.pendw = size;
		fx_tab.pendw_addr = pa;
		return fx_wrbuf;
	}

	/* the read happens now: this instruction is executed */
#if defined(NP2_HOSTSIM)
	fastexec_stat_dev++;
	if (!fx_stepped) {
		CPU_EIP = (UINT32)((pc - fx_tab.npfx) - fx_tab.ipb);
		CPU_PREV_EIP = (UINT32)(pc0 - fx_tab.ipb);
		HOSTSIM_STEP();
		fx_stepped = 1;
	}
#endif
	CPU_EIP = (UINT32)((pc - fx_tab.npfx) - fx_tab.ipb);
	CPU_PREV_EIP = CPU_EIP;
	switch (size) {
	case 1:
		v = cpu_memoryread(pa);
		break;
	case 2:
		v = cpu_memoryread_w(pa);
		break;
	default:
		v = cpu_memoryread_d(pa);
		break;
	}
	if (kind & FXK_RMW) {
		fx_tab.pendw = size;
		fx_tab.pendw_addr = pa;
		STOREINTELDWORD(fx_wrbuf, v);
		return fx_wrbuf;
	}
	STOREINTELDWORD(fx_rdbuf, v);
	return fx_rdbuf;
}

/* carry out the pending device write; CPU_EIP, CPU_PREV_EIP and CPU_REMCLOCK are up to date */
static void
fx_dev_flushw(void)
{
	UINT32 size = fx_tab.pendw;
	UINT32 pa = fx_tab.pendw_addr;

	fx_tab.pendw = 0;
#if defined(NP2_HOSTSIM)
	fastexec_stat_dev++;
#endif
	switch (size) {
	case 1:
		cpu_memorywrite(pa, fx_wrbuf[0]);
		break;
	case 2:
		cpu_memorywrite_w(pa, LOADINTELWORD(fx_wrbuf));
		break;
	default:
		cpu_memorywrite_d(pa, LOADINTELDWORD(fx_wrbuf));
		break;
	}
}

/* ---- code window -------------------------------------------------------------------------------- */

/*
 * Set up the code window for CS:EIP (CPU_EIP is up to date and <= 0xFFFF): the part of its 4 KB page
 * that lies inside the 64 KB of CS. Returns 0 when the page cannot be fetched through the code-fetch
 * cache without a fault or side effect; the instruction is left to the generic interpreter then.
 *
 * The generic fetch (cpu_codefetch_inline) forms the linear address CS.base + offset modulo 2^32 and
 * looks at its page for every byte, so the window is exactly the set of offsets x in 0..0xFFFF with
 * ((base + x) mod 2^32) inside the page of CS:EIP. With first = (page - base) mod 2^32, the offset of the
 * first byte of the page, that is
 *   [first, first + 0x1000) cut at 0x10000  when the page starts inside the segment: first <= ip. This
 *                                           includes a base so close to 4 GB that base + ip wrapped
 *                                           (then page < base numerically, but first is still a small
 *                                           offset: the offsets below it lie in the page before the wrap);
 *   [0, first + 0x1000 mod 2^32)            when the page starts below CS:0000: first is "negative",
 *                                           i.e. above ip.
 * The window is a function of the page, the CS base and the host bias of the page; fx_loop() keeps it
 * across runs only while all three are unchanged (cfpage, wbase, wbias).
 */
static int
fx_code_window(void)
{
	UINT32 ip = CPU_EIP;
	UINT32 base = CPU_STAT_CS_BASE;
	UINT32 lin = base + ip;
	UINT32 page = lin & ~(UINT32)0xfff;
	UINT32 first, lo, hi;

#if defined(NP2_HOSTSIM)
	fastexec_stat_refill++;
#endif
	if (page != cpu_cf_lin) {
		UINT32 paddr = lin;

		if (CPU_STAT_PAGING) {
			if (!tlb_fastexec_probe_code(lin, &paddr)) {
				fx_tab.cfpage = 2;
				return 0;
			}
			paddr += lin & 0xfff;
		}
		if (memp_codepage(paddr) == NULL) {
			fx_tab.cfpage = 2;
			return 0;
		}
		/* what the generic loop does for the first opcode byte; cannot fault here */
		(void)cpu_codefetch_slow(ip);
		if (page != cpu_cf_lin) {
			fx_tab.cfpage = 2;
			return 0;
		}
	}
	first = page - base;
	/* host address of CS:0000 = host address of the page - first (first taken as a signed number; on a
	 * 32-bit host this is cpu_cf_bias + base, but it is also right for a 64-bit UINTPTR when base + ip
	 * wrapped) */
	fx_tab.ipb = (const UINT8 *)(cpu_cf_bias + (UINTPTR)page - (UINTPTR)(ptrdiff_t)(SINT32)first);
	lo = first;
	if (lo > ip) {
		lo = 0;		/* the page starts below CS:0000 */
	}
	hi = first + 0x1000;
	if (hi > 0x10000) {
		hi = 0x10000;
	}
	fx_tab.wlo = lo;
	fx_tab.whi = hi;
	fx_tab.wbase = base;
	fx_tab.wbias = cpu_cf_bias;
	fx_tab.cfpage = page;
	return 1;
}

/* ---- instruction length (only used close to the end of the code window) ------------------------- */

#define	FL_M	0x10	/* ModRM byte */
#define	FL_I1	0x01	/* imm8 */
#define	FL_IV	0x02	/* imm16 / imm32 by operand size */
#define	FL_I2	0x03	/* imm16 */
#define	FL_FAR	0x04	/* offset16/32 + selector */
#define	FL_I3	0x05	/* imm16 + imm8 */
#define	FL_G3	0x20	/* group 3: immediate only for /0 and /1 */
#define	FL_P	0x40	/* prefix */
#define	FL_X	0x80	/* not an instruction of the fast path */

static const UINT8 fx_len1[256] = {
	/* 00 */ FL_M, FL_M, FL_M, FL_M, FL_I1, FL_IV, 0, 0,
	/* 08 */ FL_M, FL_M, FL_M, FL_M, FL_I1, FL_IV, 0, FL_X,
	/* 10 */ FL_M, FL_M, FL_M, FL_M, FL_I1, FL_IV, 0, FL_X,
	/* 18 */ FL_M, FL_M, FL_M, FL_M, FL_I1, FL_IV, 0, 0,
	/* 20 */ FL_M, FL_M, FL_M, FL_M, FL_I1, FL_IV, FL_P, FL_X,
	/* 28 */ FL_M, FL_M, FL_M, FL_M, FL_I1, FL_IV, FL_P, FL_X,
	/* 30 */ FL_M, FL_M, FL_M, FL_M, FL_I1, FL_IV, FL_P, FL_X,
	/* 38 */ FL_M, FL_M, FL_M, FL_M, FL_I1, FL_IV, FL_P, FL_X,
	/* 40 */ 0, 0, 0, 0, 0, 0, 0, 0,
	/* 48 */ 0, 0, 0, 0, 0, 0, 0, 0,
	/* 50 */ 0, 0, 0, 0, 0, 0, 0, 0,
	/* 58 */ 0, 0, 0, 0, 0, 0, 0, 0,
	/* 60 */ 0, 0, FL_X, FL_X, FL_P, FL_P, FL_P, FL_X,
	/* 68 */ FL_IV, FL_M | FL_IV, FL_I1, FL_M | FL_I1, FL_X, FL_X, FL_X, FL_X,
	/* 70 */ FL_I1, FL_I1, FL_I1, FL_I1, FL_I1, FL_I1, FL_I1, FL_I1,
	/* 78 */ FL_I1, FL_I1, FL_I1, FL_I1, FL_I1, FL_I1, FL_I1, FL_I1,
	/* 80 */ FL_M | FL_I1, FL_M | FL_IV, FL_M | FL_I1, FL_M | FL_I1, FL_M, FL_M, FL_M, FL_M,
	/* 88 */ FL_M, FL_M, FL_M, FL_M, FL_M, FL_M, FL_M, FL_M,
	/* 90 */ 0, 0, 0, 0, 0, 0, 0, 0,
	/* 98 */ 0, 0, FL_FAR, FL_X, FL_X, FL_X, 0, 0,
	/* A0 */ FL_I2, FL_I2, FL_I2, FL_I2, 0, 0, 0, 0,
	/* A8 */ FL_I1, FL_IV, 0, 0, 0, 0, 0, 0,
	/* B0 */ FL_I1, FL_I1, FL_I1, FL_I1, FL_I1, FL_I1, FL_I1, FL_I1,
	/* B8 */ FL_IV, FL_IV, FL_IV, FL_IV, FL_IV, FL_IV, FL_IV, FL_IV,
	/* C0 */ FL_M | FL_I1, FL_M | FL_I1, FL_I2, 0, FL_M, FL_M, FL_M | FL_I1, FL_M | FL_IV,
	/* C8 */ FL_I3, 0, FL_I2, 0, FL_X, FL_X, FL_X, FL_X,
	/* D0 */ FL_M, FL_M, FL_M, FL_M, FL_X, FL_X, FL_X, 0,
	/* D8 */ FL_X, FL_X, FL_X, FL_X, FL_X, FL_X, FL_X, FL_X,
	/* E0 */ FL_I1, FL_I1, FL_I1, FL_I1, FL_X, FL_X, FL_X, FL_X,
	/* E8 */ FL_IV, FL_IV, FL_FAR, FL_I1, FL_X, FL_X, FL_X, FL_X,
	/* F0 */ FL_X, FL_X, FL_X, FL_X, FL_X, 0, FL_M | FL_G3 | FL_I1, FL_M | FL_G3 | FL_IV,
	/* F8 */ 0, 0, FL_X, FL_X, 0, 0, FL_M, FL_M
};

static UINT8
fx_len0f(UINT32 op)
{
	if (op >= 0x80 && op <= 0x8f) return FL_IV;
	if (op >= 0x90 && op <= 0x9f) return FL_M;
	switch (op) {
	case 0xa0: case 0xa1: case 0xa8: case 0xa9:
		return 0;
	case 0xa4: case 0xac: case 0xba:
		return FL_M | FL_I1;
	case 0xa3: case 0xa5: case 0xab: case 0xad: case 0xaf:
	case 0xb3: case 0xb4: case 0xb5: case 0xb6: case 0xb7:
	case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf:
		return FL_M;
	}
	return FL_X;
}

/* Does the instruction at p lie completely inside the avail bytes left in the code window? (0 also for
 * instructions the fast path does not execute.) */
static int
fx_insn_fits(const UINT8 *p, UINT32 avail)
{
	UINT32 n = 0;
	UINT32 osz = 2;
	UINT32 op, f, m;

	for (;;) {
		if (n >= avail || n > FX_MAXPFX) return 0;
		op = p[n++];
		f = fx_len1[op];
		if (!(f & FL_P)) break;
		if (op == 0x66) osz = 4;
	}
	if (op == 0x0f) {
		if (n >= avail) return 0;
		f = fx_len0f(p[n++]);
	}
	if (f & FL_X) return 0;
	if (f & FL_M) {
		if (n >= avail) return 0;
		m = p[n++];
		if (m < 0xc0) {
			if (m >= 0x80) n += 2;
			else if (m >= 0x40) n += 1;
			else if ((m & 7) == 6) n += 2;
		}
		if ((f & FL_G3) && (m & 0x30)) f &= ~7;
	}
	switch (f & 7) {
	case FL_I1:  n += 1; break;
	case FL_IV:  n += osz; break;
	case FL_I2:  n += 2; break;
	case FL_FAR: n += 2 + osz; break;
	case FL_I3:  n += 3; break;
	}
	return n <= avail;
}

/* ---- the loop: helpers ------------------------------------------------------------------------------ */

/* dispatch table of the first instruction byte with fastexec_force_bail[] applied */
static void
fx_apply_force_bail(const void *const *lab1, const void *forced)
{
	UINT32 m;

	for (m = 0; m < 256; m++) {
		fx_fb_shadow[m] = fastexec_force_bail[m];
		fx_hot[FXH_MID + FXH_OPTAB + m] = (UINTPTR)(fx_fb_shadow[m] ? forced : lab1[m]);
	}
	fx_fb_check = 0;
}

static void
fx_init_tables(const void *const *lab1, const void *const *lab0f, const void *const *lab66,
    const void *const *lab660f, const void *const (*labg)[16])
{
	static const UINT8 rb[8] = { CPU_EBX_INDEX, CPU_EBX_INDEX, CPU_EBP_INDEX, CPU_EBP_INDEX,
	    CPU_ESI_INDEX, CPU_EDI_INDEX, CPU_EBP_INDEX, CPU_EBX_INDEX };
	static const UINT8 ri[8] = { CPU_ESI_INDEX, CPU_EDI_INDEX, CPU_ESI_INDEX, CPU_EDI_INDEX,
	    0xff, 0xff, 0xff, 0xff };
	UINT32 m;

	for (m = 0; m < 256; m++) {
		UINT32 mod = m >> 6;
		UINT32 rm = m & 7;

		fx_hot[FXH_MID + FXH_OPTAB + m] = (UINTPTR)lab1[m];
		fx_hot[FXH_MID + FXH_0F + m] = (UINTPTR)lab0f[m];
		fx_hot[FXH_MID + FXH_66 + m] = (UINTPTR)lab66[m];
		fx_hot[FXH_MID + FXH_660F + m] = (UINTPTR)lab660f[m];

		fx_tab.r8b20[m] = (UINT8)((UINT8 *)reg8_b20[m] - (UINT8 *)&i386core.s);
		fx_tab.r8b53[m] = (UINT8)((UINT8 *)reg8_b53[m] - (UINT8 *)&i386core.s);

		fx_tab.eab[m] = &i386core.s.cpu_regs.reg[rb[rm]].w.w;
		fx_tab.eai[m] = (ri[rm] != 0xff) ? &i386core.s.cpu_regs.reg[ri[rm]].w.w : &fx_tab.zero;
		fx_tab.eak[m] = (UINT8)((mod == 3) ? 0 : mod);
		fx_tab.eas[m] = (UINT8)((rm == 2 || rm == 3 || rm == 6) ? FXSEG(CPU_SS_INDEX) : FXSEG(CPU_DS_INDEX));
		if (mod == 0 && rm == 6) {
			/* [disp16] */
			fx_tab.eab[m] = &fx_tab.zero;
			fx_tab.eak[m] = 2;
			fx_tab.eas[m] = (UINT8)FXSEG(CPU_DS_INDEX);
		}
	}
	/* group tables: index = ModRM >> 3 = mod * 8 + /r; labg[g][/r] memory forms, labg[g][8 + /r] register */
	for (m = 0; m < FXG_N * 32; m++) {
		UINT32 g = m >> 5;
		UINT32 i = m & 31;

		fx_hot[FXH_MID + FXH_GRP + m] = (UINTPTR)labg[g][(i >= 24) ? 8 + (i & 7) : (i & 7)];
	}
	for (m = 0; m < 512; m++) {
		fx_tab.szpc[m] = iflags[m];
	}
	fx_tab.zero = 0;
	fx_tab.cfpage = 2;
	fx_tab.npfx = 0;
	fx_tab.pendw = 0;
	fastexec_flush();
	fx_ctx_valid = 0;
	fx_inited = 1;
}

/* The descriptor cache load_segreg() makes in real mode / V86 mode (segdesc_set_default): everything
 * but the base is constant per mode and per code / data. Taken from load_segreg() itself. */
typedef UINT32 __attribute__((may_alias)) fx_u32a;
#define	FXD_WORD(sd, i)	(((fx_u32a *)(sd))[(i)])
typedef char fx_assert_desc[(sizeof(descriptor_t) == 24 && offsetof(descriptor_t, u.seg.segbase) == 0
    && offsetof(descriptor_t, u.seg.limit) == 8 && offsetof(descriptor_t, u.seg.c) == 12
    && offsetof(descriptor_t, valid) == 16 && offsetof(descriptor_t, rpl) == 20) ? 1 : -1];

static int
fx_build_segtmpl(UINT32 vm)
{
	descriptor_t sd;
	UINT16 sreg;
	int c, i;

	for (c = 0; c < 2; c++) {
		memset(&sd, 0, sizeof(sd));
		load_segreg(c ? CPU_CS_INDEX : CPU_DS_INDEX, 0x1234, &sreg, &sd, GP_EXCEPTION);
		if (sreg != 0x1234 || sd.u.seg.segbase != 0x12340 || sd.u.seg.limit != 0xffff
		 || !sd.valid || !sd.p || !sd.s || sd.d || sd.u.seg.ec || !sd.u.seg.wr
		 || sd.u.seg.c != c
		 || (sd.flag & (CPU_DESC_FLAG_READABLE | CPU_DESC_FLAG_WRITABLE | CPU_DESC_FLAG_WHOLEADR))
		    != (CPU_DESC_FLAG_READABLE | CPU_DESC_FLAG_WRITABLE)) {
			return 0;	/* not the descriptor cache this file was written for */
		}
		for (i = 0; i < 3; i++) {
			fx_segtmpl[vm][c][i] = FXD_WORD(&sd, 3 + i);
		}
	}
	fx_segtmpl_ok[vm] = 1;
	return 1;
}

/* From here on the CPU state macros of cpu.h and ia32.mcr go through the register-held pointer S, and
 * the byte flag table through the copy next to the other tables. */
#undef	CPU_STATSAVE
#define	CPU_STATSAVE	(*S)
#undef	CPU_REMCLOCK
#undef	szpcflag
#define	szpcflag	((const UINT8 *)(XP + FXT_OFF(szpc)))

#define	R16(i)		(S->cpu_regs.reg[(i)].w.w)
#define	R32(i)		(S->cpu_regs.reg[(i)].d)
#define	FX_AL		(S->cpu_regs.reg[CPU_EAX_INDEX].b.l)
#define	FX_AH		(S->cpu_regs.reg[CPU_EAX_INDEX].b.h)
#define	FX_CL		(S->cpu_regs.reg[CPU_ECX_INDEX].b.l)
#define	FX_SP		R16(CPU_ESP_INDEX)
#define	FX_SSBASE	(S->cpu_stat.sreg[CPU_SS_INDEX].u.seg.segbase)
#define	FX_SEGBASE(so)	(*(const UINT32 *)((const UINT8 *)&S->cpu_stat.sreg[0].u.seg.segbase + (so)))
#define	FX_DSFIX()	((sego < 0) ? FXSEG(CPU_DS_INDEX) : sego)

#define	XS(f)		(*(UINT32 *)(XP + FXT_OFF(f)))
#define	XT_EAB(m)	(*(const UINT16 *const *)(XP + FXT_OFF(eab) + (m) * sizeof(void *)))
#define	XT_EAI(m)	(*(const UINT16 *const *)(XP + FXT_OFF(eai) + (m) * sizeof(void *)))
#define	XT_EAK(m)	(*(const UINT8 *)(XP + FXT_OFF(eak) + (m)))
#define	XT_EAS(m)	(*(const UINT8 *)(XP + FXT_OFF(eas) + (m)))

/* operand access by size: B = byte, W = word, D = dword */
#define	FX_T_B		UINT8
#define	FX_T_W		UINT16
#define	FX_T_D		UINT32
#define	FX_N_B		1
#define	FX_N_W		2
#define	FX_N_D		4
#define	FX_E_B(m)	(*((UINT8 *)S + *(const UINT8 *)(XP + FXT_OFF(r8b20) + (m))))
#define	FX_G_B(m)	(*((UINT8 *)S + *(const UINT8 *)(XP + FXT_OFF(r8b53) + (m))))
#define	FX_E_W(m)	R16((m) & 7)
#define	FX_G_W(m)	R16(((m) >> 3) & 7)
#define	FX_E_D(m)	R32((m) & 7)
#define	FX_G_D(m)	R32(((m) >> 3) & 7)
#define	FX_ACC_B	FX_AL
#define	FX_ACC_W	R16(CPU_EAX_INDEX)
#define	FX_ACC_D	R32(CPU_EAX_INDEX)
#define	FX_LD_B(p)	((UINT32)*(const UINT8 *)(p))
#define	FX_LD_W(p)	((UINT32)LOADINTELWORD(p))
#define	FX_LD_D(p)	((UINT32)LOADINTELDWORD(p))
#define	FX_ST_B(p, v)	do { *(UINT8 *)(p) = (UINT8)(v); } while (0)
#define	FX_ST_W(p, v)	do { STOREINTELWORD(p, v); } while (0)
#define	FX_ST_D(p, v)	do { STOREINTELDWORD(p, v); } while (0)
#define	FX_IMM_B(p)	FX_LD_B(p)
#define	FX_IMM_W(p)	FX_LD_W(p)
#define	FX_IMM_D(p)	FX_LD_D(p)
/* sign-extended imm8 as an operand of that size */
#define	FX_IMMS_W(p)	((UINT32)(UINT16)(SINT8)*(const UINT8 *)(p))
#define	FX_IMMS_D(p)	((UINT32)(SINT32)(SINT8)*(const UINT8 *)(p))

/* ---- flags ------------------------------------------------------------------------------------------ */

/* The byte and dword operations are the macros of ia32.mcr. The word operations are the same
 * computations with szpflag_w[] (a 64 KB table) replaced by its definition (cpucore.c
 * i386c_initialize): P from the low byte, Z, S. */
#define	FX_SZP16(r)	((szpcflag[(UINT8)(r)] & P_FLAG) | (((r) >> 8) & S_FLAG) | ((r) ? 0 : Z_FLAG))

#define	FXOP_ADD_B(r, d, s)	BYTE_ADD(r, d, s)
#define	FXOP_ADC_B(r, d, s)	BYTE_ADC(r, d, s)
#define	FXOP_SUB_B(r, d, s)	BYTE_SUB(r, d, s)
#define	FXOP_SBB_B(r, d, s)	BYTE_SBB(r, d, s)
#define	FXOP_AND_B(r, d, s)	do { (r) = (d); BYTE_AND(r, s); } while (0)
#define	FXOP_OR_B(r, d, s)	do { (r) = (d); BYTE_OR(r, s); } while (0)
#define	FXOP_XOR_B(r, d, s)	do { (r) = (d); BYTE_XOR(r, s); } while (0)

#define	FX_ARITH_W_TAIL(r, d, s) \
	do { \
		UINT32 _f = ((r) ^ (d) ^ (s)) & A_FLAG; \
		if ((r) & 0xffff0000) { \
			(r) &= 0x0000ffff; \
			_f |= C_FLAG; \
		} \
		CPU_FLAGL = (UINT8)(_f | FX_SZP16(r)); \
	} while (0)
#define	FXOP_ADD_W(r, d, s) \
	do { \
		(r) = (s) + (d); \
		CPU_OV = ((r) ^ (s)) & ((r) ^ (d)) & 0x8000; \
		FX_ARITH_W_TAIL(r, d, s); \
	} while (0)
#define	FXOP_ADC_W(r, d, s) \
	do { \
		(r) = (CPU_FLAGL & C_FLAG) + (s) + (d); \
		CPU_OV = ((r) ^ (s)) & ((r) ^ (d)) & 0x8000; \
		FX_ARITH_W_TAIL(r, d, s); \
	} while (0)
#define	FXOP_SUB_W(r, d, s) \
	do { \
		(r) = (d) - (s); \
		CPU_OV = ((d) ^ (r)) & ((d) ^ (s)) & 0x8000; \
		FX_ARITH_W_TAIL(r, d, s); \
	} while (0)
#define	FXOP_SBB_W(r, d, s) \
	do { \
		(r) = (d) - (s) - (CPU_FLAGL & C_FLAG); \
		CPU_OV = ((d) ^ (r)) & ((d) ^ (s)) & 0x8000; \
		FX_ARITH_W_TAIL(r, d, s); \
	} while (0)
#define	FX_LOGIC_W(r, d, s, op) \
	do { \
		(r) = (d) op (s); \
		CPU_OV = 0; \
		CPU_FLAGL = (UINT8)FX_SZP16(r); \
	} while (0)
#define	FXOP_AND_W(r, d, s)	FX_LOGIC_W(r, d, s, &)
#define	FXOP_OR_W(r, d, s)	FX_LOGIC_W(r, d, s, |)
#define	FXOP_XOR_W(r, d, s)	FX_LOGIC_W(r, d, s, ^)
#define	FX_NEG_W(d, s) \
	do { \
		UINT32 _f; \
		(d) = 0 - (s); \
		CPU_OV = ((d) & (s)) & 0x8000; \
		_f = ((d) ^ (s)) & A_FLAG; \
		if ((d) & 0xffff0000) { \
			(d) &= 0x0000ffff; \
			_f |= C_FLAG; \
		} \
		CPU_FLAGL = (UINT8)(_f | FX_SZP16(d)); \
	} while (0)
/* s: UINT32 variable holding a word */
#define	FX_INC_W(s) \
	do { \
		UINT32 _b = ((s) + 1) & 0xffff; \
		CPU_OV = _b & (_b ^ (s)) & 0x8000; \
		CPU_FLAGL = (UINT8)((CPU_FLAGL & C_FLAG) | ((_b ^ (s)) & A_FLAG) | FX_SZP16(_b)); \
		(s) = _b; \
	} while (0)
#define	FX_DEC_W(s) \
	do { \
		UINT32 _b = ((s) - 1) & 0xffff; \
		CPU_OV = (s) & (_b ^ (s)) & 0x8000; \
		CPU_FLAGL = (UINT8)((CPU_FLAGL & C_FLAG) | ((_b ^ (s)) & A_FLAG) | FX_SZP16(_b)); \
		(s) = _b; \
	} while (0)

#define	FXOP_ADD_D(r, d, s)	DWORD_ADD(r, d, s)
#define	FXOP_ADC_D(r, d, s)	DWORD_ADC(r, d, s)
#define	FXOP_SUB_D(r, d, s)	DWORD_SUB(r, d, s)
#define	FXOP_SBB_D(r, d, s)	DWORD_SBB(r, d, s)
#define	FXOP_AND_D(r, d, s)	do { (r) = (d); DWORD_AND(r, s); } while (0)
#define	FXOP_OR_D(r, d, s)	do { (r) = (d); DWORD_OR(r, s); } while (0)
#define	FXOP_XOR_D(r, d, s)	do { (r) = (d); DWORD_XOR(r, s); } while (0)

/* INC / DEC / NEG / NOT of a UINT32 variable holding an operand of that size */
#define	FX_INC_B(v)	BYTE_INC(v)
#define	FX_DEC_B(v)	BYTE_DEC(v)
#define	FX_INC_D(v)	DWORD_INC(v)
#define	FX_DEC_D(v)	DWORD_DEC(v)
#define	FX_NEG_B(d, s)	BYTE_NEG(d, s)
#define	FX_NEG_D(d, s)	DWORD_NEG(d, s)
#define	FX_NEGX_B(v)	do { UINT32 _d; BYTE_NEG(_d, v); (v) = _d; } while (0)
#define	FX_NEGX_W(v)	do { UINT32 _d; FX_NEG_W(_d, v); (v) = _d; } while (0)
#define	FX_NEGX_D(v)	do { UINT32 _d; DWORD_NEG(_d, v); (v) = _d; } while (0)
#define	FX_NOT_B(v)	BYTE_NOT(v)
#define	FX_NOT_W(v)	WORD_NOT(v)
#define	FX_NOT_D(v)	DWORD_NOT(v)

/* ---- instruction boundary --------------------------------------------------------------------------- */

#define	FX_IP(p)	((UINT32)((const UINT8 *)(p) - ipb))

#if defined(NP2_PROF_INSTS)
#define	FX_COUNT()	(icnt++)
#else
#define	FX_COUNT()	((void)0)
#endif

#if defined(NP2_HOSTSIM)
/* the instruction is going to be executed: instruction boundary hook of the host harness, with the
 * state of the boundary in i386core when the harness looks at it */
#define	FX_COMMIT() \
	do { \
		if (!fx_stepped) { \
			if (FX_UNLIKELY(hostsim_step_flags != 0)) { \
				S->cpu_regs.eip.d = FX_IP(pc - XS(npfx)); \
				S->cpu_regs.prev_eip.d = FX_IP(pc0); \
				S->remainclock = clk; \
			} \
			HOSTSIM_STEP(); \
		} \
		fx_stepped = 0; \
		fastexec_stat_exec++; \
	} while (0)
#define	FX_SINGLE()	do { if (FX_UNLIKELY(fx_single)) goto out; } while (0)
#else
#define	FX_COMMIT()	((void)0)
#define	FX_SINGLE()	((void)0)
#endif

#define	FX_DISPATCH() \
	do { \
		op = *pc; \
		goto *(void *)W[FXH_OPTAB + op]; \
	} while (0)
#define	FX_NEXT() \
	do { \
		if (FX_UNLIKELY(pc >= pclim)) goto careful; \
		FX_DISPATCH(); \
	} while (0)

/* end of an instruction that continues at host address q; c = its clock count */
#define	FX_END(q, c) \
	do { \
		pc0 = pc; \
		pc = (q); \
		FX_COUNT(); \
		clk -= (c); \
		if (FX_UNLIKELY(clk <= 0)) goto out; \
		FX_SINGLE(); \
		FX_NEXT(); \
	} while (0)

/* end of an instruction that jumps to q + disp (q: host address behind the instruction) */
#define	FX_JUMP_REL(q, disp, c) \
	do { \
		const UINT8 *_t = (q) + (SINT32)(disp); \
		pc0 = pc; \
		FX_COUNT(); \
		clk -= (c); \
		if (FX_LIKELY((UINT32)(_t - pstart) < plen)) { \
			pc = _t; \
			if (FX_UNLIKELY(clk <= 0)) goto out; \
			FX_SINGLE(); \
			FX_NEXT(); \
		} \
		pc = ipb + ((FX_IP(q) + (UINT32)(SINT32)(disp)) & 0xffff); \
		goto jump_far; \
	} while (0)

/* The same for JMP rel8 and a taken Jcc rel8, the instructions with the idle-loop hook of idleskip.c:
 * IDLESKIP_TAKEN() of the generic handlers, i.e. idleskip_backjump() when the jump goes at most 64 bytes
 * back, counted from the first byte of the instruction (prefixes included). The test here is on the
 * opcode address and therefore wider by the possible prefixes; idle_taken looks again. */
#define	FX_JUMP_REL8(q, disp, c) \
	do { \
		const UINT8 *_t = (q) + (SINT32)(disp); \
		pc0 = pc; \
		FX_COUNT(); \
		clk -= (c); \
		if (FX_LIKELY((UINT32)(_t - pstart) < plen)) { \
			pc = _t; \
			if (FX_UNLIKELY((UINT32)(pc0 - _t) <= 64 + FX_MAXPFX)) goto idle_taken; \
			if (FX_UNLIKELY(clk <= 0)) goto out; \
			FX_SINGLE(); \
			FX_NEXT(); \
		} \
		pc = ipb + ((FX_IP(q) + (UINT32)(SINT32)(disp)) & 0xffff); \
		goto idle_taken_far; \
	} while (0)

/* end of an instruction that jumps to IP nip inside the same code segment */
#define	FX_JUMP_ABS(nip, c) \
	do { \
		pc0 = pc; \
		pc = ipb + (nip); \
		FX_COUNT(); \
		clk -= (c); \
		goto jump_near; \
	} while (0)

/* end of an instruction that loaded CS: continue at CS:nip */
#define	FX_JUMP_FAR(nip, c) \
	do { \
		pc0 = pc; \
		pc = ipb + (nip); \
		FX_COUNT(); \
		clk -= (c); \
		goto jump_far; \
	} while (0)

#define	FX_BAIL(why)	do { FX_SETWHY(why); goto bail; } while (0)

/* ---- memory operands -------------------------------------------------------------------------------- */

/* ftlb entry of a linear address: the tags and the addend are at _e[FXH_TLB + FXE_...] */
#define	FX_TLBE(lin)	(W + ((((lin) >> 12) & 0xff) << 2))
#define	FX_TAGOF(lin, n)	((UINTPTR)(((lin) + ((n) - 1)) >> 12))
#define	FX_HOST(e, lin)	((UINT8 *)((e)[FXH_TLB + FXE_ADDEND] + (UINTPTR)(lin)))

#define	FX_SLOW(hp, lin, kind) \
	do { \
		S->remainclock = clk; \
		(hp) = fx_slow((lin), (kind), pc, pc0); \
		clk = S->remainclock; \
		pclim = NULL;	/* next boundary: careful (pending device write, changed memory map) */ \
		if (FX_UNLIKELY((hp) == NULL)) goto bail; \
	} while (0)

/* host address for a read of n bytes at linear address lin (see fx_slow for device memory) */
#define	FX_RES_R(hp, lin, n) \
	do { \
		UINTPTR *_e = FX_TLBE(lin); \
		if (FX_LIKELY(_e[FXH_TLB + FXE_RTAG] == FX_TAGOF(lin, n))) (hp) = FX_HOST(_e, lin); \
		else FX_SLOW(hp, lin, (n)); \
	} while (0)
#define	FX_RES_W(hp, lin, n) \
	do { \
		UINTPTR *_e = FX_TLBE(lin); \
		if (FX_LIKELY(_e[FXH_TLB + FXE_WTAG] == FX_TAGOF(lin, n))) (hp) = FX_HOST(_e, lin); \
		else FX_SLOW(hp, lin, (n) | FXK_W); \
	} while (0)
#define	FX_RES_RMW(hp, lin, n) \
	do { \
		UINTPTR *_e = FX_TLBE(lin); \
		if (FX_LIKELY(_e[FXH_TLB + FXE_WTAG] == FX_TAGOF(lin, n))) (hp) = FX_HOST(_e, lin); \
		else FX_SLOW(hp, lin, (n) | FXK_W | FXK_RMW); \
	} while (0)
/* The same for the handlers that have a device memory variant of their own (label ldev): on a device
 * page devpa is the physical address for the accessor and nothing has happened yet. The first access to
 * a page still goes the general way (FX_SLOW), which fills the entry. */
#define	FX_RES_R_DEV(hp, lin, n, ldev) \
	do { \
		UINTPTR *_e = FX_TLBE(lin); \
		UINTPTR _t = FX_TAGOF(lin, n); \
		if (FX_LIKELY(_e[FXH_TLB + FXE_RTAG] == _t)) (hp) = FX_HOST(_e, lin); \
		else if (_e[FXH_TLB + FXE_DTAG] == _t) { \
			devpa = (UINT32)(lin) + (UINT32)_e[FXH_TLB + FXE_ADDEND]; \
			goto ldev; \
		} else FX_SLOW(hp, lin, (n)); \
	} while (0)
#define	FX_RES_W_DEV(hp, lin, n, ldev) \
	do { \
		UINTPTR *_e = FX_TLBE(lin); \
		UINTPTR _t = FX_TAGOF(lin, n); \
		if (FX_LIKELY(_e[FXH_TLB + FXE_WTAG] == _t)) (hp) = FX_HOST(_e, lin); \
		else if (_e[FXH_TLB + FXE_DTAG] == _t) { \
			devpa = (UINT32)(lin) + (UINT32)_e[FXH_TLB + FXE_ADDEND]; \
			goto ldev; \
		} else FX_SLOW(hp, lin, (n) | FXK_W); \
	} while (0)

/* Device memory variant of a handler: the access is the last thing the instruction does. The accessor is
 * called with the state of the generic handler at that point (clock charged, EIP behind the instruction,
 * CPU_PREV_EIP at its first byte); it may change CPU_REMCLOCK (memory wait cycles). q = host address
 * behind the instruction, c = its clock count. */
#if defined(NP2_HOSTSIM)
#define	FX_DEV_STAT()	(fastexec_stat_dev++)
#else
#define	FX_DEV_STAT()	((void)0)
#endif
#define	FX_DEV_PRE(q, c) \
	do { \
		pc0 = pc; \
		pc = (q); \
		FX_COUNT(); \
		FX_DEV_STAT(); \
		clk -= (c); \
		S->cpu_regs.eip.d = FX_IP(pc) & 0xffff; \
		S->cpu_regs.prev_eip.d = FX_IP(pc0 - XS(npfx)); \
		S->remainclock = clk; \
	} while (0)
#define	FX_DEV_CALLW_B(pa, v)	cpu_memorywrite((pa), (REG8)(v))
#define	FX_DEV_CALLW_W(pa, v)	cpu_memorywrite_w((pa), (REG16)(v))
#define	FX_DEV_CALLW_D(pa, v)	cpu_memorywrite_d((pa), (UINT32)(v))
#define	FX_DEV_CALLR_B(pa)	((UINT32)cpu_memoryread(pa))
#define	FX_DEV_CALLR_W(pa)	((UINT32)cpu_memoryread_w(pa))
#define	FX_DEV_CALLR_D(pa)	((UINT32)cpu_memoryread_d(pa))
/* write v, end of the instruction */
#define	FX_DEV_WRITE(Z, v, q, c) \
	do { \
		FX_DEV_PRE(q, c); \
		FX_DEV_CALLW_##Z(devpa, v); \
		clk = S->remainclock; \
		goto dev_done; \
	} while (0)
/* read into the UINT32 variable v; the handler stores it and goes to dev_done */
#define	FX_DEV_READ(Z, v, q, c) \
	do { \
		FX_DEV_PRE(q, c); \
		(v) = FX_DEV_CALLR_##Z(devpa); \
		clk = S->remainclock; \
	} while (0)

/* plain RAM only (instructions that could not complete after a device read) */
#define	FX_RES_R_RAM(hp, lin, n) \
	do { \
		UINTPTR *_e = FX_TLBE(lin); \
		if (FX_LIKELY(_e[FXH_TLB + FXE_RTAG] == FX_TAGOF(lin, n))) (hp) = FX_HOST(_e, lin); \
		else FX_SLOW(hp, lin, (n) | FXK_RAM); \
	} while (0)
#define	FX_RES_W_RAM(hp, lin, n) \
	do { \
		UINTPTR *_e = FX_TLBE(lin); \
		if (FX_LIKELY(_e[FXH_TLB + FXE_WTAG] == FX_TAGOF(lin, n))) (hp) = FX_HOST(_e, lin); \
		else FX_SLOW(hp, lin, (n) | FXK_W | FXK_RAM); \
	} while (0)
/* n bytes (n <= 4096, any) of plain RAM in one page */
#define	FX_RES_R_RANGE(hp, lin, n) \
	do { \
		if (FX_UNLIKELY((((lin) ^ ((lin) + (n) - 1)) >> 12) != 0)) FX_BAIL(FXW_PAGECROSS); \
		FX_RES_R_RAM(hp, lin, 1); \
	} while (0)
#define	FX_RES_W_RANGE(hp, lin, n) \
	do { \
		if (FX_UNLIKELY((((lin) ^ ((lin) + (n) - 1)) >> 12) != 0)) FX_BAIL(FXW_PAGECROSS); \
		FX_RES_W_RAM(hp, lin, 1); \
	} while (0)

/* an operand of n bytes at offset o (<= 0xFFFF) touches the 64 KB end of its segment */
#define	FX_EDGE(o, n)	((n) == 1 ? 0 : ((n) == 2 ? ((o) == k16) : ((o) > k16 - ((n) - 1))))

/* 16-bit effective address of ModRM byte m; q: host address behind the ModRM byte, advanced past the
 * displacement */
#define	FX_EA_OFF(m, q, ea) \
	do { \
		UINT32 _k = XT_EAK(m); \
		(ea) = (UINT32)*XT_EAB(m) + (UINT32)*XT_EAI(m); \
		if (_k) { \
			if (_k == 1) { \
				(ea) += (UINT32)(SINT32)(SINT8)(q)[0]; \
				(q) += 1; \
			} else { \
				(ea) += LOADINTELWORD(q); \
				(q) += 2; \
			} \
		} \
		(ea) &= k16; \
	} while (0)
/* ... and the linear address of an operand of n bytes there */
#define	FX_EA(m, q, ea, lin, n) \
	do { \
		SINT32 _so; \
		FX_EA_OFF(m, q, ea); \
		if (FX_UNLIKELY(FX_EDGE(ea, n))) FX_BAIL(FXW_LIMIT); \
		_so = sego; \
		if (_so < 0) _so = XT_EAS(m); \
		(lin) = FX_SEGBASE(_so) + (ea); \
	} while (0)
/* ... in the segment of an override prefix that is part of the handler (ES: MOV) */
#define	FX_EA_ES(m, q, ea, lin, n) \
	do { \
		FX_EA_OFF(m, q, ea); \
		if (FX_UNLIKELY(FX_EDGE(ea, n))) FX_BAIL(FXW_LIMIT); \
		(lin) = FX_SEGBASE(FXSEG(CPU_ES_INDEX)) + (ea); \
	} while (0)

/* stack: resolve the word that a push writes / a pop reads */
#define	FX_PUSHW_RES(hp, nsp) \
	do { \
		UINT32 _l; \
		(nsp) = ((UINT32)FX_SP - 2) & k16; \
		if (FX_UNLIKELY((nsp) == k16)) FX_BAIL(FXW_LIMIT); \
		_l = FX_SSBASE + (nsp); \
		FX_RES_W(hp, _l, 2); \
	} while (0)
#define	FX_POPW_RES(hp, sp) \
	do { \
		UINT32 _l; \
		(sp) = FX_SP; \
		if (FX_UNLIKELY((sp) == k16)) FX_BAIL(FXW_LIMIT); \
		_l = FX_SSBASE + (sp); \
		FX_RES_R(hp, _l, 2); \
	} while (0)
/* ... a dword (operand size prefix; the stack is a 16-bit one) */
#define	FX_PUSHD_RES(hp, nsp) \
	do { \
		UINT32 _l; \
		(nsp) = ((UINT32)FX_SP - 4) & k16; \
		if (FX_UNLIKELY((nsp) > k16 - 3)) FX_BAIL(FXW_LIMIT); \
		_l = FX_SSBASE + (nsp); \
		FX_RES_W(hp, _l, 4); \
	} while (0)
#define	FX_POPD_RES(hp, sp) \
	do { \
		UINT32 _l; \
		(sp) = FX_SP; \
		if (FX_UNLIKELY((sp) > k16 - 3)) FX_BAIL(FXW_LIMIT); \
		_l = FX_SSBASE + (sp); \
		FX_RES_R(hp, _l, 4); \
	} while (0)
/* CPU_SET_PREV_ESP() ... CPU_CLEAR_PREV_ESP() of the generic handler */
#define	FX_PREV_ESP() \
	do { \
		S->cpu_regs.prev_esp.d = R32(CPU_ESP_INDEX); \
		S->cpu_stat.backout_sp = 0; \
	} while (0)

/* load a segment register in real mode / V86 mode: load_segreg() -> segdesc_set_default(); c = 1 for CS.
 * (d_pad is not written; the generic code copies an uninitialised word there.) */
#define	FX_LOADSEG(idx, sel, c) \
	do { \
		descriptor_t *_sd = &S->cpu_stat.sreg[(idx)]; \
		const UINT32 *_t = *(const UINT32 *const *)(XP + FXT_OFF(segt)) + (c) * 3; \
		UINT32 _s = (UINT16)(sel); \
		S->cpu_regs.sreg[(idx)] = (UINT16)_s; \
		_sd->u.seg.segbase = _s << 4; \
		_sd->u.seg.limit = k16; \
		FXD_WORD(_sd, 3) = _t[0]; \
		FXD_WORD(_sd, 4) = _t[1]; \
		FXD_WORD(_sd, 5) = _t[2]; \
	} while (0)

#define	FX_STRDIR(n)	((S->cpu_regs.eflags.w.w & D_FLAG) ? (UINT32)-(n) : (UINT32)(n))

/* ---- instruction handler templates ---------------------------------------------------------------- */

/* ModRM byte at pc[K] (K = number of opcode bytes), q = host address behind it */
#define	FX_MRM(K) \
	UINT32 m = pc[(K)]; \
	const UINT8 *q = pc + (K) + 1

/* op E,G */
#define	H_E_G(OP, Z, K, CR, CM) \
	{ \
		FX_MRM(K); \
		UINT32 d, s, r; \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			s = FX_G_##Z(m); \
			d = FX_E_##Z(m); \
			FXOP_##OP##_##Z(r, d, s); \
			FX_E_##Z(m) = (FX_T_##Z)r; \
			FX_END(q, CR); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##Z); \
			FX_RES_RMW(hp, lin, FX_N_##Z); \
			FX_COMMIT(); \
			s = FX_G_##Z(m); \
			d = FX_LD_##Z(hp); \
			FXOP_##OP##_##Z(r, d, s); \
			FX_ST_##Z(hp, r); \
			FX_END(q, CM); \
		} \
	}
/* op G,E */
#define	H_G_E(OP, Z, K, CR, CM) \
	{ \
		FX_MRM(K); \
		UINT32 d, s, r; \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			s = FX_E_##Z(m); \
			d = FX_G_##Z(m); \
			FXOP_##OP##_##Z(r, d, s); \
			FX_G_##Z(m) = (FX_T_##Z)r; \
			FX_END(q, CR); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##Z); \
			FX_RES_R(hp, lin, FX_N_##Z); \
			FX_COMMIT(); \
			s = FX_LD_##Z(hp); \
			d = FX_G_##Z(m); \
			FXOP_##OP##_##Z(r, d, s); \
			FX_G_##Z(m) = (FX_T_##Z)r; \
			FX_END(q, CM); \
		} \
	}
/* flags of E op G (CMP: OP = SUB, TEST: OP = AND) */
#define	H_E_G_NS(OP, Z, K, CR, CM) \
	{ \
		FX_MRM(K); \
		UINT32 d, s, r; \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			s = FX_G_##Z(m); \
			d = FX_E_##Z(m); \
			FXOP_##OP##_##Z(r, d, s); \
			(void)r; \
			FX_END(q, CR); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##Z); \
			FX_RES_R(hp, lin, FX_N_##Z); \
			FX_COMMIT(); \
			s = FX_G_##Z(m); \
			d = FX_LD_##Z(hp); \
			FXOP_##OP##_##Z(r, d, s); \
			(void)r; \
			FX_END(q, CM); \
		} \
	}
/* flags of G op E (CMP G,E) */
#define	H_G_E_NS(OP, Z, K, CR, CM) \
	{ \
		FX_MRM(K); \
		UINT32 d, s, r; \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			s = FX_E_##Z(m); \
			d = FX_G_##Z(m); \
			FXOP_##OP##_##Z(r, d, s); \
			(void)r; \
			FX_END(q, CR); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##Z); \
			FX_RES_R(hp, lin, FX_N_##Z); \
			FX_COMMIT(); \
			s = FX_LD_##Z(hp); \
			d = FX_G_##Z(m); \
			FXOP_##OP##_##Z(r, d, s); \
			(void)r; \
			FX_END(q, CM); \
		} \
	}
/* op AL/AX/EAX,imm */
#define	H_A_I(OP, Z, C) \
	{ \
		UINT32 d, s, r; \
		FX_COMMIT(); \
		s = FX_IMM_##Z(pc + 1); \
		d = FX_ACC_##Z; \
		FXOP_##OP##_##Z(r, d, s); \
		FX_ACC_##Z = (FX_T_##Z)r; \
		FX_END(pc + 1 + FX_N_##Z, C); \
	}
#define	H_A_I_NS(OP, Z, C) \
	{ \
		UINT32 d, s, r; \
		FX_COMMIT(); \
		s = FX_IMM_##Z(pc + 1); \
		d = FX_ACC_##Z; \
		FXOP_##OP##_##Z(r, d, s); \
		(void)r; \
		FX_END(pc + 1 + FX_N_##Z, C); \
	}

/* group 1: op E,imm */
#define	FX_GRP1_OPS(Z, r, d, s, sub) \
	switch (sub) { \
	case 0: FXOP_ADD_##Z(r, d, s); break; \
	case 1: FXOP_OR_##Z(r, d, s); break; \
	case 2: FXOP_ADC_##Z(r, d, s); break; \
	case 3: FXOP_SBB_##Z(r, d, s); break; \
	case 4: FXOP_AND_##Z(r, d, s); break; \
	case 6: FXOP_XOR_##Z(r, d, s); break; \
	default: FXOP_SUB_##Z(r, d, s); break;	/* 5 SUB, 7 CMP */ \
	}
#define	H_GRP1_G(Z, K, IMM, IMMN, SUBX, REGX) \
	{ \
		FX_MRM(K); \
		UINT32 d, s, r; \
		UINT32 sub = (SUBX); \
		if (REGX) { \
			FX_COMMIT(); \
			d = FX_E_##Z(m); \
			s = IMM(q); \
			q += (IMMN); \
			FX_GRP1_OPS(Z, r, d, s, sub); \
			if (sub != 7) FX_E_##Z(m) = (FX_T_##Z)r; \
			FX_END(q, 2); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##Z); \
			if (sub == 7) { \
				FX_RES_R(hp, lin, FX_N_##Z); \
				FX_COMMIT(); \
				d = FX_LD_##Z(hp); \
				s = IMM(q); \
				q += (IMMN); \
				FXOP_SUB_##Z(r, d, s); \
				(void)r; \
				FX_END(q, 7); \
			} \
			FX_RES_RMW(hp, lin, FX_N_##Z); \
			FX_COMMIT(); \
			d = FX_LD_##Z(hp); \
			s = IMM(q); \
			q += (IMMN); \
			FX_GRP1_OPS(Z, r, d, s, sub); \
			FX_ST_##Z(hp, r); \
			FX_END(q, 7); \
		} \
	}
#define	H_GRP1(Z, K, IMM, IMMN)	H_GRP1_G(Z, K, IMM, IMMN, (m >> 3) & 7, m >= 0xc0)
/* one handler per /r and operand form (second dispatch, see FX_GROUP): P = label prefix */
#define	H_GRP1_ALL(P, Z, IMM, IMMN) \
P##_M0: H_GRP1_G(Z, 1, IMM, IMMN, 0, 0) \
P##_M1: H_GRP1_G(Z, 1, IMM, IMMN, 1, 0) \
P##_M2: H_GRP1_G(Z, 1, IMM, IMMN, 2, 0) \
P##_M3: H_GRP1_G(Z, 1, IMM, IMMN, 3, 0) \
P##_M4: H_GRP1_G(Z, 1, IMM, IMMN, 4, 0) \
P##_M5: H_GRP1_G(Z, 1, IMM, IMMN, 5, 0) \
P##_M6: H_GRP1_G(Z, 1, IMM, IMMN, 6, 0) \
P##_M7: H_GRP1_G(Z, 1, IMM, IMMN, 7, 0) \
P##_R0: H_GRP1_G(Z, 1, IMM, IMMN, 0, 1) \
P##_R1: H_GRP1_G(Z, 1, IMM, IMMN, 1, 1) \
P##_R2: H_GRP1_G(Z, 1, IMM, IMMN, 2, 1) \
P##_R3: H_GRP1_G(Z, 1, IMM, IMMN, 3, 1) \
P##_R4: H_GRP1_G(Z, 1, IMM, IMMN, 4, 1) \
P##_R5: H_GRP1_G(Z, 1, IMM, IMMN, 5, 1) \
P##_R6: H_GRP1_G(Z, 1, IMM, IMMN, 6, 1) \
P##_R7: H_GRP1_G(Z, 1, IMM, IMMN, 7, 1)
#define	FX_GLABELS(P) \
	{ &&P##_M0, &&P##_M1, &&P##_M2, &&P##_M3, &&P##_M4, &&P##_M5, &&P##_M6, &&P##_M7, \
	  &&P##_R0, &&P##_R1, &&P##_R2, &&P##_R3, &&P##_R4, &&P##_R5, &&P##_R6, &&P##_R7 }
/* first dispatch of a group opcode */
#define	FX_GROUP(g) \
	{ \
		UINT32 _m = pc[1]; \
		goto *(void *)W[FXH_GRP + 32 * (g) + (_m >> 3)]; \
	}

/* MOV E,G / MOV G,E / MOV E,imm */
/* K = offset of the ModRM byte from pc (2 in the handlers that include an ES: prefix), EAM = FX_EA or
 * FX_EA_ES. With a device memory variant: these are the instructions the game draws with. */
#define	H_MOV_E_G(Z, K, EAM) \
	{ \
		__label__ ldev; \
		FX_MRM(K); \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			FX_E_##Z(m) = FX_G_##Z(m); \
			FX_END(q, 2); \
		} else { \
			UINT32 ea, lin, v; \
			UINT8 *hp; \
			EAM(m, q, ea, lin, FX_N_##Z); \
			FX_RES_W_DEV(hp, lin, FX_N_##Z, ldev); \
			FX_COMMIT(); \
			v = FX_G_##Z(m); \
			FX_ST_##Z(hp, v); \
			FX_END(q, 3); \
		ldev: \
			FX_COMMIT(); \
			v = FX_G_##Z(m); \
			FX_DEV_WRITE(Z, v, q, 3); \
		} \
	}
#define	H_MOV_G_E(Z, K, EAM) \
	{ \
		__label__ ldev; \
		FX_MRM(K); \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			FX_G_##Z(m) = FX_E_##Z(m); \
			FX_END(q, 2); \
		} else { \
			UINT32 ea, lin, v; \
			UINT8 *hp; \
			EAM(m, q, ea, lin, FX_N_##Z); \
			FX_RES_R_DEV(hp, lin, FX_N_##Z, ldev); \
			FX_COMMIT(); \
			FX_G_##Z(m) = (FX_T_##Z)FX_LD_##Z(hp); \
			FX_END(q, 5); \
		ldev: \
			FX_COMMIT(); \
			FX_DEV_READ(Z, v, q, 5); \
			FX_G_##Z(m) = (FX_T_##Z)v; \
			goto dev_done; \
		} \
	}
#define	H_MOV_E_I(Z, K) \
	{ \
		FX_MRM(K); \
		UINT32 v; \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			v = FX_IMM_##Z(q); \
			FX_E_##Z(m) = (FX_T_##Z)v; \
			FX_END(q + FX_N_##Z, 2); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##Z); \
			FX_RES_W(hp, lin, FX_N_##Z); \
			FX_COMMIT(); \
			v = FX_IMM_##Z(q); \
			FX_ST_##Z(hp, v); \
			FX_END(q + FX_N_##Z, 7); \
		} \
	}
/* MOVZX / MOVSX G,E: ZD = size of G, ZS = size of E, CONV = conversion of the source value */
#define	H_MOVX(ZD, ZS, K, CONV) \
	{ \
		FX_MRM(K); \
		UINT32 v; \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			v = FX_E_##ZS(m); \
			FX_G_##ZD(m) = (FX_T_##ZD)CONV(v); \
			FX_END(q, 2); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##ZS); \
			FX_RES_R(hp, lin, FX_N_##ZS); \
			FX_COMMIT(); \
			v = FX_LD_##ZS(hp); \
			FX_G_##ZD(m) = (FX_T_##ZD)CONV(v); \
			FX_END(q, 5); \
		} \
	}
#define	FX_CONV_ZX(v)	(v)
#define	FX_CONV_SXB(v)	((UINT32)(SINT32)(SINT8)(v))
#define	FX_CONV_SXW(v)	((UINT32)(SINT32)(SINT16)(v))

/* XCHG E,G */
#define	H_XCHG_E_G(Z, K) \
	{ \
		FX_MRM(K); \
		UINT32 a, b; \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			a = FX_E_##Z(m); \
			b = FX_G_##Z(m); \
			FX_E_##Z(m) = (FX_T_##Z)b; \
			FX_G_##Z(m) = (FX_T_##Z)a; \
			FX_END(q, 3); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##Z); \
			FX_RES_RMW(hp, lin, FX_N_##Z); \
			FX_COMMIT(); \
			a = FX_LD_##Z(hp); \
			b = FX_G_##Z(m); \
			FX_ST_##Z(hp, b); \
			FX_G_##Z(m) = (FX_T_##Z)a; \
			FX_END(q, 5); \
		} \
	}

/* conditional jumps */
#define	H_JCC8(COND) \
	{ \
		FX_COMMIT(); \
		if (COND) { \
			FX_JUMP_REL8(pc + 2, (SINT8)pc[1], 7); \
		} \
		IDLESKIP_NOTTAKEN(); \
		FX_END(pc + 2, 2); \
	}
#define	H_JCC16(COND) \
	{ \
		FX_COMMIT(); \
		if (COND) { \
			FX_JUMP_REL(pc + 4, (SINT16)LOADINTELWORD(pc + 2), 7); \
		} \
		FX_END(pc + 4, 2); \
	}
#define	H_SETCC(COND) \
	{ \
		FX_MRM(2); \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			FX_E_B(m) = (UINT8)((COND) ? 1 : 0); \
			FX_END(q, 2); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, 1); \
			FX_RES_W(hp, lin, 1); \
			FX_COMMIT(); \
			*hp = (UINT8)((COND) ? 1 : 0); \
			FX_END(q, 3); \
		} \
	}

/* PUSH / POP of a segment register (LEN = instruction length) */
#define	H_PUSH_SEG(idx, LEN) \
	{ \
		UINT32 nsp, v; \
		UINT8 *hp; \
		FX_PUSHW_RES(hp, nsp); \
		FX_COMMIT(); \
		v = S->cpu_regs.sreg[(idx)]; \
		FX_ST_W(hp, v); \
		FX_SP = (UINT16)nsp; \
		FX_END(pc + (LEN), 3); \
	}
#define	H_POP_SEG(idx, LEN) \
	{ \
		UINT32 sp, v; \
		UINT8 *hp; \
		FX_POPW_RES(hp, sp); \
		FX_COMMIT(); \
		v = FX_LD_W(hp); \
		FX_PREV_ESP(); \
		FX_SP = (UINT16)(sp + 2); \
		FX_LOADSEG(idx, v, 0); \
		FX_END(pc + (LEN), 5); \
	}
/* LES / LDS / LFS / LGS Gw,Mp */
#define	H_LXS(idx, K) \
	{ \
		FX_MRM(K); \
		UINT32 ea, lin, off, seg; \
		UINT8 *hp; \
		if (m >= 0xc0) FX_BAIL(FXW_FAULT); \
		FX_EA(m, q, ea, lin, 4); \
		FX_RES_R_RANGE(hp, lin, 4); \
		FX_COMMIT(); \
		off = FX_LD_W(hp); \
		seg = FX_LD_W(hp + 2); \
		FX_LOADSEG(idx, seg, 0); \
		FX_G_W(m) = (UINT16)off; \
		FX_END(q, 0); \
	}

/* string instructions without REP */
#define	H_MOVS(Z) \
	{ \
		UINT32 si = R16(CPU_ESI_INDEX); \
		UINT32 di = R16(CPU_EDI_INDEX); \
		UINT32 ls, ld, v, dir; \
		UINT8 *hs, *hd; \
		if (FX_UNLIKELY(FX_EDGE(si, FX_N_##Z) || FX_EDGE(di, FX_N_##Z))) FX_BAIL(FXW_LIMIT); \
		ld = FX_SEGBASE(FXSEG(CPU_ES_INDEX)) + di; \
		ls = FX_SEGBASE(FX_DSFIX()) + si; \
		FX_RES_W(hd, ld, FX_N_##Z); \
		FX_RES_R(hs, ls, FX_N_##Z); \
		FX_COMMIT(); \
		v = FX_LD_##Z(hs); \
		FX_ST_##Z(hd, v); \
		dir = FX_STRDIR(FX_N_##Z); \
		R16(CPU_ESI_INDEX) = (UINT16)(si + dir); \
		R16(CPU_EDI_INDEX) = (UINT16)(di + dir); \
		FX_END(pc + 1, 5); \
	}
#define	H_CMPS(Z) \
	{ \
		UINT32 si = R16(CPU_ESI_INDEX); \
		UINT32 di = R16(CPU_EDI_INDEX); \
		UINT32 ls, ld, d, s, r, dir; \
		UINT8 *hs, *hd; \
		if (FX_UNLIKELY(FX_EDGE(si, FX_N_##Z) || FX_EDGE(di, FX_N_##Z))) FX_BAIL(FXW_LIMIT); \
		ls = FX_SEGBASE(FX_DSFIX()) + si; \
		ld = FX_SEGBASE(FXSEG(CPU_ES_INDEX)) + di; \
		FX_RES_R_RAM(hs, ls, FX_N_##Z); \
		FX_RES_R(hd, ld, FX_N_##Z); \
		FX_COMMIT(); \
		d = FX_LD_##Z(hs); \
		s = FX_LD_##Z(hd); \
		FXOP_SUB_##Z(r, d, s); \
		(void)r; \
		dir = FX_STRDIR(FX_N_##Z); \
		R16(CPU_ESI_INDEX) = (UINT16)(si + dir); \
		R16(CPU_EDI_INDEX) = (UINT16)(di + dir); \
		FX_END(pc + 1, 8); \
	}
#define	H_STOS(Z) \
	{ \
		__label__ ldev; \
		UINT32 di = R16(CPU_EDI_INDEX); \
		UINT32 ld, v; \
		UINT8 *hd; \
		if (FX_UNLIKELY(FX_EDGE(di, FX_N_##Z))) FX_BAIL(FXW_LIMIT); \
		ld = FX_SEGBASE(FXSEG(CPU_ES_INDEX)) + di; \
		FX_RES_W_DEV(hd, ld, FX_N_##Z, ldev); \
		FX_COMMIT(); \
		v = FX_ACC_##Z; \
		FX_ST_##Z(hd, v); \
		R16(CPU_EDI_INDEX) = (UINT16)(di + FX_STRDIR(FX_N_##Z)); \
		FX_END(pc + 1, 3); \
	ldev: \
		FX_COMMIT(); \
		v = FX_ACC_##Z; \
		R16(CPU_EDI_INDEX) = (UINT16)(di + FX_STRDIR(FX_N_##Z)); \
		FX_DEV_WRITE(Z, v, pc + 1, 3); \
	}
#define	H_LODS(Z) \
	{ \
		UINT32 si = R16(CPU_ESI_INDEX); \
		UINT32 ls; \
		UINT8 *hs; \
		if (FX_UNLIKELY(FX_EDGE(si, FX_N_##Z))) FX_BAIL(FXW_LIMIT); \
		ls = FX_SEGBASE(FX_DSFIX()) + si; \
		FX_RES_R(hs, ls, FX_N_##Z); \
		FX_COMMIT(); \
		FX_ACC_##Z = (FX_T_##Z)FX_LD_##Z(hs); \
		R16(CPU_ESI_INDEX) = (UINT16)(si + FX_STRDIR(FX_N_##Z)); \
		FX_END(pc + 1, 5); \
	}
#define	H_SCAS(Z) \
	{ \
		UINT32 di = R16(CPU_EDI_INDEX); \
		UINT32 ld, d, s, r; \
		UINT8 *hd; \
		if (FX_UNLIKELY(FX_EDGE(di, FX_N_##Z))) FX_BAIL(FXW_LIMIT); \
		ld = FX_SEGBASE(FXSEG(CPU_ES_INDEX)) + di; \
		FX_RES_R(hd, ld, FX_N_##Z); \
		FX_COMMIT(); \
		d = FX_ACC_##Z; \
		s = FX_LD_##Z(hd); \
		FXOP_SUB_##Z(r, d, s); \
		(void)r; \
		R16(CPU_EDI_INDEX) = (UINT16)(di + FX_STRDIR(FX_N_##Z)); \
		FX_END(pc + 1, 7); \
	}

/* group 2: shifts and rotates. PFX = BYTE / WORD / DWORD (macros of shift_rotate.mcr) */
#define	FX_SHIFT_1(PFX, sub, d, s) \
	switch (sub) { \
	case 0: PFX##_ROL1(d, s); break; \
	case 1: PFX##_ROR1(d, s); break; \
	case 2: PFX##_RCL1(d, s); break; \
	case 3: PFX##_RCR1(d, s); break; \
	case 5: PFX##_SHR1(d, s); break; \
	case 7: PFX##_SAR1(d, s); break; \
	default: PFX##_SHL1(d, s); break;	/* 4, 6 */ \
	}
#define	FX_SHIFT_N(PFX, sub, d, s, c) \
	switch (sub) { \
	case 0: PFX##_ROLCL(d, s, c); break; \
	case 1: PFX##_RORCL(d, s, c); break; \
	case 2: PFX##_RCLCL(d, s, c); break; \
	case 3: PFX##_RCRCL(d, s, c); break; \
	case 5: PFX##_SHRCL(d, s, c); break; \
	case 7: PFX##_SARCL(d, s, c); break; \
	default: PFX##_SHLCL(d, s, c); break;	/* 4, 6 */ \
	}
/* E,1 */
#define	H_GRP2_1(Z, PFX, K) \
	{ \
		FX_MRM(K); \
		UINT32 d, s; \
		UINT32 sub = (m >> 3) & 7; \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			s = FX_E_##Z(m); \
			FX_SHIFT_1(PFX, sub, d, s); \
			FX_E_##Z(m) = (FX_T_##Z)d; \
			FX_END(q, 2); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##Z); \
			FX_RES_RMW(hp, lin, FX_N_##Z); \
			FX_COMMIT(); \
			s = FX_LD_##Z(hp); \
			FX_SHIFT_1(PFX, sub, d, s); \
			FX_ST_##Z(hp, d); \
			FX_END(q, 7); \
		} \
	}
/* E,CL (IMM = 0) and E,imm8 (IMM = 1) */
#define	H_GRP2_N_G(Z, PFX, K, IMM, SUBX, REGX) \
	{ \
		FX_MRM(K); \
		UINT32 d, s, cl, cc; \
		UINT32 sub = (SUBX); \
		if (REGX) { \
			FX_COMMIT(); \
			if (IMM) { \
				cl = *q++; \
			} else { \
				cl = FX_CL; \
			} \
			cc = cl & 0x1f; \
			s = FX_E_##Z(m); \
			FX_SHIFT_N(PFX, sub, d, s, cl); \
			FX_E_##Z(m) = (FX_T_##Z)d; \
			FX_END(q, 5 + cc); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##Z); \
			FX_RES_RMW(hp, lin, FX_N_##Z); \
			FX_COMMIT(); \
			if (IMM) { \
				cl = *q++; \
			} else { \
				cl = FX_CL; \
			} \
			cc = cl & 0x1f; \
			s = FX_LD_##Z(hp); \
			FX_SHIFT_N(PFX, sub, d, s, cl); \
			FX_ST_##Z(hp, d); \
			FX_END(q, 8 + cc); \
		} \
	}
#define	H_GRP2_N(Z, PFX, K, IMM)	H_GRP2_N_G(Z, PFX, K, IMM, (m >> 3) & 7, m >= 0xc0)
#define	H_GRP2_N_ALL(P, Z, PFX, IMM) \
P##_M0: H_GRP2_N_G(Z, PFX, 1, IMM, 0, 0) \
P##_M1: H_GRP2_N_G(Z, PFX, 1, IMM, 1, 0) \
P##_M2: H_GRP2_N_G(Z, PFX, 1, IMM, 2, 0) \
P##_M3: H_GRP2_N_G(Z, PFX, 1, IMM, 3, 0) \
P##_M4: H_GRP2_N_G(Z, PFX, 1, IMM, 4, 0) \
P##_M5: H_GRP2_N_G(Z, PFX, 1, IMM, 5, 0) \
P##_M6: H_GRP2_N_G(Z, PFX, 1, IMM, 6, 0) \
P##_M7: H_GRP2_N_G(Z, PFX, 1, IMM, 7, 0) \
P##_R0: H_GRP2_N_G(Z, PFX, 1, IMM, 0, 1) \
P##_R1: H_GRP2_N_G(Z, PFX, 1, IMM, 1, 1) \
P##_R2: H_GRP2_N_G(Z, PFX, 1, IMM, 2, 1) \
P##_R3: H_GRP2_N_G(Z, PFX, 1, IMM, 3, 1) \
P##_R4: H_GRP2_N_G(Z, PFX, 1, IMM, 4, 1) \
P##_R5: H_GRP2_N_G(Z, PFX, 1, IMM, 5, 1) \
P##_R6: H_GRP2_N_G(Z, PFX, 1, IMM, 6, 1) \
P##_R7: H_GRP2_N_G(Z, PFX, 1, IMM, 7, 1)
/* SHLD / SHRD E,G,CL (IMM = 0) / E,G,imm8 (IMM = 1); OP = WORD_SHLD ... */
#define	H_SHXD(Z, OP, K, IMM) \
	{ \
		FX_MRM(K); \
		UINT32 d, s, cl; \
		if (m >= 0xc0) { \
			FX_COMMIT(); \
			if (IMM) { \
				cl = *q++; \
			} else { \
				cl = FX_CL; \
			} \
			s = FX_G_##Z(m); \
			d = FX_E_##Z(m); \
			OP(d, s, cl); \
			FX_E_##Z(m) = (FX_T_##Z)d; \
			FX_END(q, 3); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##Z); \
			FX_RES_RMW(hp, lin, FX_N_##Z); \
			FX_COMMIT(); \
			if (IMM) { \
				cl = *q++; \
			} else { \
				cl = FX_CL; \
			} \
			s = FX_G_##Z(m); \
			d = FX_LD_##Z(hp); \
			OP(d, s, cl); \
			FX_ST_##Z(hp, d); \
			FX_END(q, 7); \
		} \
	}

/* one-operand instructions on E inside a group (m, q of the group): INC, DEC, NOT, NEG */
#define	H_UNARY_E_G(Z, OPX, CR, CM, REGX) \
	{ \
		UINT32 v; \
		if (REGX) { \
			FX_COMMIT(); \
			v = FX_E_##Z(m); \
			OPX(v); \
			FX_E_##Z(m) = (FX_T_##Z)v; \
			FX_END(q, CR); \
		} else { \
			UINT32 ea, lin; \
			UINT8 *hp; \
			FX_EA(m, q, ea, lin, FX_N_##Z); \
			FX_RES_RMW(hp, lin, FX_N_##Z); \
			FX_COMMIT(); \
			v = FX_LD_##Z(hp); \
			OPX(v); \
			FX_ST_##Z(hp, v); \
			FX_END(q, CM); \
		} \
	}
#define	H_UNARY_E(Z, OPX, CR, CM)	H_UNARY_E_G(Z, OPX, CR, CM, m >= 0xc0)

/* ---- the loop --------------------------------------------------------------------------------------- */

#if defined(NP2_HOSTSIM)
static void
fx_count_bail(const UINT8 *p, UINT32 avail)
{
	UINT32 n = 0;
	UINT32 op;

	UINT32 why = fx_why;

	fastexec_stat_bail++;
	fastexec_stat_bailwhy[why]++;
	fx_why = FXW_UNSUP;
	while (n < avail && (fx_len1[p[n]] & FL_P) && n < FX_MAXPFX) {
		n++;
	}
	if (n >= avail) {
		return;
	}
	op = p[n];
	if (op == 0x0f) {
		if (n + 1 < avail) {
			fastexec_stat_bailop[1][p[n + 1]]++;
			fastexec_stat_bailwhyop[why][1][p[n + 1]]++;
		}
		return;
	}
	fastexec_stat_bailop[0][op]++;
	fastexec_stat_bailwhyop[why][0][op]++;
}
#endif

static void
fx_loop(void)
{
	static const void *const fx_lab1[256] = {
		&&L_ADD_EbGb, &&L_ADD_EwGw, &&L_ADD_GbEb, &&L_ADD_GwEw,	/* 00 */
		&&L_ADD_ALIb, &&L_ADD_AXIw, &&L_PUSH_ES, &&L_POP_ES,	/* 04 */
		&&L_OR_EbGb, &&L_OR_EwGw, &&L_OR_GbEb, &&L_OR_GwEw,	/* 08 */
		&&L_OR_ALIb, &&L_OR_AXIw, &&L_PUSH_CS, &&L_0F,	/* 0C */
		&&L_ADC_EbGb, &&L_ADC_EwGw, &&L_ADC_GbEb, &&L_ADC_GwEw,	/* 10 */
		&&L_ADC_ALIb, &&L_ADC_AXIw, &&L_PUSH_SS, &&L_UNSUP,	/* 14 */
		&&L_SBB_EbGb, &&L_SBB_EwGw, &&L_SBB_GbEb, &&L_SBB_GwEw,	/* 18 */
		&&L_SBB_ALIb, &&L_SBB_AXIw, &&L_PUSH_DS, &&L_POP_DS,	/* 1C */
		&&L_AND_EbGb, &&L_AND_EwGw, &&L_AND_GbEb, &&L_AND_GwEw,	/* 20 */
		&&L_AND_ALIb, &&L_AND_AXIw, &&L_SEG_ES, &&L_UNSUP,	/* 24 */
		&&L_SUB_EbGb, &&L_SUB_EwGw, &&L_SUB_GbEb, &&L_SUB_GwEw,	/* 28 */
		&&L_SUB_ALIb, &&L_SUB_AXIw, &&L_SEG_CS, &&L_UNSUP,	/* 2C */
		&&L_XOR_EbGb, &&L_XOR_EwGw, &&L_XOR_GbEb, &&L_XOR_GwEw,	/* 30 */
		&&L_XOR_ALIb, &&L_XOR_AXIw, &&L_SEG_SS, &&L_UNSUP,	/* 34 */
		&&L_CMP_EbGb, &&L_CMP_EwGw, &&L_CMP_GbEb, &&L_CMP_GwEw,	/* 38 */
		&&L_CMP_ALIb, &&L_CMP_AXIw, &&L_SEG_DS, &&L_UNSUP,	/* 3C */
		&&L_INC_Rw, &&L_INC_Rw, &&L_INC_Rw, &&L_INC_Rw,	/* 40 */
		&&L_INC_Rw, &&L_INC_Rw, &&L_INC_Rw, &&L_INC_Rw,	/* 44 */
		&&L_DEC_Rw, &&L_DEC_Rw, &&L_DEC_Rw, &&L_DEC_Rw,	/* 48 */
		&&L_DEC_Rw, &&L_DEC_Rw, &&L_DEC_Rw, &&L_DEC_Rw,	/* 4C */
		&&L_PUSH_Rw, &&L_PUSH_Rw, &&L_PUSH_Rw, &&L_PUSH_Rw,	/* 50 */
		&&L_PUSH_Rw, &&L_PUSH_Rw, &&L_PUSH_Rw, &&L_PUSH_Rw,	/* 54 */
		&&L_POP_Rw, &&L_POP_Rw, &&L_POP_Rw, &&L_POP_Rw,	/* 58 */
		&&L_POP_Rw, &&L_POP_Rw, &&L_POP_Rw, &&L_POP_Rw,	/* 5C */
		&&L_PUSHA, &&L_POPA, &&L_UNSUP, &&L_UNSUP,	/* 60 */
		&&L_SEG_FS, &&L_SEG_GS, &&L_OPSIZE, &&L_UNSUP,	/* 64 */
		&&L_PUSH_Iw, &&L_IMUL_GwEwIw, &&L_PUSH_Ib, &&L_IMUL_GwEwIb,	/* 68 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 6C */
		&&L_JO, &&L_JNO, &&L_JC, &&L_JNC,	/* 70 */
		&&L_JZ, &&L_JNZ, &&L_JNA, &&L_JA,	/* 74 */
		&&L_JS, &&L_JNS, &&L_JP, &&L_JNP,	/* 78 */
		&&L_JL, &&L_JNL, &&L_JLE, &&L_JNLE,	/* 7C */
		&&L_GRP1_EbIb, &&L_GRP1_EwIw, &&L_GRP1_EbIb, &&L_GRP1_EwIb,	/* 80 */
		&&L_TEST_EbGb, &&L_TEST_EwGw, &&L_XCHG_EbGb, &&L_XCHG_EwGw,	/* 84 */
		&&L_MOV_EbGb, &&L_MOV_EwGw, &&L_MOV_GbEb, &&L_MOV_GwEw,	/* 88 */
		&&L_MOV_EwSw, &&L_LEA_Gw, &&L_MOV_SwEw, &&L_POP_Ew,	/* 8C */
		&&L_NOP, &&L_XCHG_AXRw, &&L_XCHG_AXRw, &&L_XCHG_AXRw,	/* 90 */
		&&L_XCHG_AXRw, &&L_XCHG_AXRw, &&L_XCHG_AXRw, &&L_XCHG_AXRw,	/* 94 */
		&&L_CBW, &&L_CWD, &&L_CALL_Ap, &&L_UNSUP,	/* 98 */
		&&L_UNSUP, &&L_UNSUP, &&L_SAHF, &&L_LAHF,	/* 9C */
		&&L_MOV_ALOb, &&L_MOV_AXOw, &&L_MOV_ObAL, &&L_MOV_OwAX,	/* A0 */
		&&L_MOVSB, &&L_MOVSW, &&L_CMPSB, &&L_CMPSW,	/* A4 */
		&&L_TEST_ALIb, &&L_TEST_AXIw, &&L_STOSB, &&L_STOSW,	/* A8 */
		&&L_LODSB, &&L_LODSW, &&L_SCASB, &&L_SCASW,	/* AC */
		&&L_MOV_RbIb, &&L_MOV_RbIb, &&L_MOV_RbIb, &&L_MOV_RbIb,	/* B0 */
		&&L_MOV_RbIb, &&L_MOV_RbIb, &&L_MOV_RbIb, &&L_MOV_RbIb,	/* B4 */
		&&L_MOV_RwIw, &&L_MOV_RwIw, &&L_MOV_RwIw, &&L_MOV_RwIw,	/* B8 */
		&&L_MOV_RwIw, &&L_MOV_RwIw, &&L_MOV_RwIw, &&L_MOV_RwIw,	/* BC */
		&&L_GRP2_EbIb, &&L_GRP2_EwIb, &&L_RET_Iw, &&L_RET,	/* C0 */
		&&L_LES, &&L_LDS, &&L_MOV_EbIb, &&L_MOV_EwIw,	/* C4 */
		&&L_ENTER, &&L_LEAVE, &&L_RETF_Iw, &&L_RETF,	/* C8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* CC */
		&&L_GRP2_Eb1, &&L_GRP2_Ew1, &&L_GRP2_EbCL, &&L_GRP2_EwCL,	/* D0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_XLAT,	/* D4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* D8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* DC */
		&&L_LOOPNE, &&L_LOOPE, &&L_LOOP, &&L_JCXZ,	/* E0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* E4 */
		&&L_CALL_Aw, &&L_JMP_Jw, &&L_JMP_Ap, &&L_JMP_Jb,	/* E8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* EC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* F0 */
		&&L_UNSUP, &&L_CMC, &&L_GRP3_Eb, &&L_GRP3_Ew,	/* F4 */
		&&L_CLC, &&L_STC, &&L_UNSUP, &&L_UNSUP,	/* F8 */
		&&L_CLD, &&L_STD, &&L_GRP4, &&L_GRP5_Ew,	/* FC */
	};
	static const void *const fx_lab0f[256] = {
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 00 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 04 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 08 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 0C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 10 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 14 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 18 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 1C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 20 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 24 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 28 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 2C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 30 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 34 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 38 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 3C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 40 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 44 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 48 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 4C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 50 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 54 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 58 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 5C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 60 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 64 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 68 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 6C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 70 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 74 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 78 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 7C */
		&&L0F_JO, &&L0F_JNO, &&L0F_JC, &&L0F_JNC,	/* 80 */
		&&L0F_JZ, &&L0F_JNZ, &&L0F_JNA, &&L0F_JA,	/* 84 */
		&&L0F_JS, &&L0F_JNS, &&L0F_JP, &&L0F_JNP,	/* 88 */
		&&L0F_JL, &&L0F_JNL, &&L0F_JLE, &&L0F_JNLE,	/* 8C */
		&&L0F_SETO, &&L0F_SETNO, &&L0F_SETC, &&L0F_SETNC,	/* 90 */
		&&L0F_SETZ, &&L0F_SETNZ, &&L0F_SETNA, &&L0F_SETA,	/* 94 */
		&&L0F_SETS, &&L0F_SETNS, &&L0F_SETP, &&L0F_SETNP,	/* 98 */
		&&L0F_SETL, &&L0F_SETNL, &&L0F_SETLE, &&L0F_SETNLE,	/* 9C */
		&&L0F_PUSH_FS, &&L0F_POP_FS, &&L_UNSUP, &&L_UNSUP,	/* A0 */
		&&L0F_SHLD_EwGwIb, &&L0F_SHLD_EwGwCL, &&L_UNSUP, &&L_UNSUP,	/* A4 */
		&&L0F_PUSH_GS, &&L0F_POP_GS, &&L_UNSUP, &&L_UNSUP,	/* A8 */
		&&L0F_SHRD_EwGwIb, &&L0F_SHRD_EwGwCL, &&L_UNSUP, &&L0F_IMUL_GwEw,	/* AC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* B0 */
		&&L0F_LFS, &&L0F_LGS, &&L0F_MOVZX_GwEb, &&L0F_MOVZX_GwEw,	/* B4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* B8 */
		&&L_UNSUP, &&L_UNSUP, &&L0F_MOVSX_GwEb, &&L0F_MOVSX_GwEw,	/* BC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* C0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* C4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* C8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* CC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* D0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* D4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* D8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* DC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* E0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* E4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* E8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* EC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* F0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* F4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* F8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* FC */
	};
	static const void *const fx_lab66[256] = {
		&&L_UNSUP, &&L66_ADD_EdGd, &&L_UNSUP, &&L66_ADD_GdEd,	/* 00 */
		&&L_UNSUP, &&L66_ADD_EAXId, &&L_UNSUP, &&L_UNSUP,	/* 04 */
		&&L_UNSUP, &&L66_OR_EdGd, &&L_UNSUP, &&L66_OR_GdEd,	/* 08 */
		&&L_UNSUP, &&L66_OR_EAXId, &&L_UNSUP, &&L66_0F,	/* 0C */
		&&L_UNSUP, &&L66_ADC_EdGd, &&L_UNSUP, &&L66_ADC_GdEd,	/* 10 */
		&&L_UNSUP, &&L66_ADC_EAXId, &&L_UNSUP, &&L_UNSUP,	/* 14 */
		&&L_UNSUP, &&L66_SBB_EdGd, &&L_UNSUP, &&L66_SBB_GdEd,	/* 18 */
		&&L_UNSUP, &&L66_SBB_EAXId, &&L_UNSUP, &&L_UNSUP,	/* 1C */
		&&L_UNSUP, &&L66_AND_EdGd, &&L_UNSUP, &&L66_AND_GdEd,	/* 20 */
		&&L_UNSUP, &&L66_AND_EAXId, &&L66_SEG_ES, &&L_UNSUP,	/* 24 */
		&&L_UNSUP, &&L66_SUB_EdGd, &&L_UNSUP, &&L66_SUB_GdEd,	/* 28 */
		&&L_UNSUP, &&L66_SUB_EAXId, &&L66_SEG_CS, &&L_UNSUP,	/* 2C */
		&&L_UNSUP, &&L66_XOR_EdGd, &&L_UNSUP, &&L66_XOR_GdEd,	/* 30 */
		&&L_UNSUP, &&L66_XOR_EAXId, &&L66_SEG_SS, &&L_UNSUP,	/* 34 */
		&&L_UNSUP, &&L66_CMP_EdGd, &&L_UNSUP, &&L66_CMP_GdEd,	/* 38 */
		&&L_UNSUP, &&L66_CMP_EAXId, &&L66_SEG_DS, &&L_UNSUP,	/* 3C */
		&&L66_INC_Rd, &&L66_INC_Rd, &&L66_INC_Rd, &&L66_INC_Rd,	/* 40 */
		&&L66_INC_Rd, &&L66_INC_Rd, &&L66_INC_Rd, &&L66_INC_Rd,	/* 44 */
		&&L66_DEC_Rd, &&L66_DEC_Rd, &&L66_DEC_Rd, &&L66_DEC_Rd,	/* 48 */
		&&L66_DEC_Rd, &&L66_DEC_Rd, &&L66_DEC_Rd, &&L66_DEC_Rd,	/* 4C */
		&&L66_PUSH_Rd, &&L66_PUSH_Rd, &&L66_PUSH_Rd, &&L66_PUSH_Rd,	/* 50 */
		&&L66_PUSH_Rd, &&L66_PUSH_Rd, &&L66_PUSH_Rd, &&L66_PUSH_Rd,	/* 54 */
		&&L66_POP_Rd, &&L66_POP_Rd, &&L66_POP_Rd, &&L66_POP_Rd,	/* 58 */
		&&L66_POP_Rd, &&L66_POP_Rd, &&L66_POP_Rd, &&L66_POP_Rd,	/* 5C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 60 */
		&&L66_SEG_FS, &&L66_SEG_GS, &&L_UNSUP, &&L_UNSUP,	/* 64 */
		&&L66_PUSH_Id, &&L_UNSUP, &&L66_PUSH_Ib, &&L_UNSUP,	/* 68 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 6C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 70 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 74 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 78 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 7C */
		&&L_UNSUP, &&L66_GRP1_EdId, &&L_UNSUP, &&L66_GRP1_EdIb,	/* 80 */
		&&L_UNSUP, &&L66_TEST_EdGd, &&L_UNSUP, &&L66_XCHG_EdGd,	/* 84 */
		&&L_UNSUP, &&L66_MOV_EdGd, &&L_UNSUP, &&L66_MOV_GdEd,	/* 88 */
		&&L_UNSUP, &&L66_LEA_Gd, &&L_UNSUP, &&L_UNSUP,	/* 8C */
		&&L_UNSUP, &&L66_XCHG_EAXRd, &&L66_XCHG_EAXRd, &&L66_XCHG_EAXRd,	/* 90 */
		&&L66_XCHG_EAXRd, &&L66_XCHG_EAXRd, &&L66_XCHG_EAXRd, &&L66_XCHG_EAXRd,	/* 94 */
		&&L66_CWDE, &&L66_CDQ, &&L_UNSUP, &&L_UNSUP,	/* 98 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 9C */
		&&L_UNSUP, &&L66_MOV_EAXOd, &&L_UNSUP, &&L66_MOV_OdEAX,	/* A0 */
		&&L_UNSUP, &&L66_MOVSD, &&L_UNSUP, &&L66_CMPSD,	/* A4 */
		&&L_UNSUP, &&L66_TEST_EAXId, &&L_UNSUP, &&L66_STOSD,	/* A8 */
		&&L_UNSUP, &&L66_LODSD, &&L_UNSUP, &&L66_SCASD,	/* AC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* B0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* B4 */
		&&L66_MOV_RdId, &&L66_MOV_RdId, &&L66_MOV_RdId, &&L66_MOV_RdId,	/* B8 */
		&&L66_MOV_RdId, &&L66_MOV_RdId, &&L66_MOV_RdId, &&L66_MOV_RdId,	/* BC */
		&&L_UNSUP, &&L66_GRP2_EdIb, &&L_UNSUP, &&L_UNSUP,	/* C0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L66_MOV_EdId,	/* C4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* C8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* CC */
		&&L_UNSUP, &&L66_GRP2_Ed1, &&L_UNSUP, &&L66_GRP2_EdCL,	/* D0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* D4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* D8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* DC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* E0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* E4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* E8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* EC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* F0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L66_GRP3_Ed,	/* F4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* F8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L66_GRP5_Ed,	/* FC */
	};
	static const void *const fx_lab660f[256] = {
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 00 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 04 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 08 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 0C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 10 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 14 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 18 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 1C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 20 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 24 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 28 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 2C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 30 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 34 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 38 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 3C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 40 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 44 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 48 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 4C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 50 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 54 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 58 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 5C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 60 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 64 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 68 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 6C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 70 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 74 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 78 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 7C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 80 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 84 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 88 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 8C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 90 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 94 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 98 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* 9C */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* A0 */
		&&L660F_SHLD_EdGdIb, &&L660F_SHLD_EdGdCL, &&L_UNSUP, &&L_UNSUP,	/* A4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* A8 */
		&&L660F_SHRD_EdGdIb, &&L660F_SHRD_EdGdCL, &&L_UNSUP, &&L660F_IMUL_GdEd,	/* AC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* B0 */
		&&L_UNSUP, &&L_UNSUP, &&L660F_MOVZX_GdEb, &&L660F_MOVZX_GdEw,	/* B4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* B8 */
		&&L_UNSUP, &&L_UNSUP, &&L660F_MOVSX_GdEb, &&L660F_MOVSX_GdEw,	/* BC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* C0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* C4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* C8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* CC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* D0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* D4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* D8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* DC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* E0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* E4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* E8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* EC */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* F0 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* F4 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* F8 */
		&&L_UNSUP, &&L_UNSUP, &&L_UNSUP, &&L_UNSUP,	/* FC */
	};
	static const void *const fx_labg[FXG_N][16] = {
		[FXG_80] = FX_GLABELS(LG80),
		[FXG_81] = FX_GLABELS(LG81),
		[FXG_83] = FX_GLABELS(LG83),
		[FXG_FE] = { &&LGFE_M0, &&LGFE_M1, &&L_GFAULT, &&L_GFAULT, &&L_GFAULT, &&L_GFAULT, &&L_GFAULT, &&L_GFAULT,
			     &&LGFE_R0, &&LGFE_R1, &&L_GFAULT, &&L_GFAULT, &&L_GFAULT, &&L_GFAULT, &&L_GFAULT, &&L_GFAULT },
		[FXG_D3] = FX_GLABELS(LGD3),
	};
	I386STAT *S;
	UINTPTR *W;
	UINT8 *XP;
	const UINT8 *pc, *pc0, *pclim, *ipb, *pstart;
	UINT32 plen, k16, op;
	UINT32 devpa;
	SINT32 clk, sego;
#if defined(NP2_PROF_INSTS)
	UINT32 icnt = 0;
#endif

	if (FX_UNLIKELY(!fx_inited)) {
		fx_init_tables(fx_lab1, fx_lab0f, fx_lab66, fx_lab660f, fx_labg);
	}
	if (FX_UNLIKELY(fx_fb_check)) {
		fx_fb_check = 0;
		if (memcmp(fx_fb_shadow, fastexec_force_bail, sizeof(fx_fb_shadow)) != 0) {
			fx_apply_force_bail(fx_lab1, &&L_FORCED);
		}
	}

	S = &i386core.s;
	FX_OPAQUE(S);
	W = fx_hot + FXH_MID;
	FX_OPAQUE(W);
	XP = (UINT8 *)&fx_tab + FXT_MID;
	FX_OPAQUE(XP);
	k16 = 0xffff;
	FX_OPAQUE(k16);
	sego = -1;
	clk = S->remainclock;

	/* code window: still the one of the last run? Only when the code-fetch cache holds the same page
	 * with the same host bias and CS has the same base (the generic interpreter may have run in between,
	 * with other segments and after a change of the address translation), and EIP is inside it. */
	{
		UINT32 ip = S->cpu_regs.eip.d;

		if (cpu_cf_lin != XS(cfpage) || S->cpu_stat.sreg[CPU_CS_INDEX].u.seg.segbase != XS(wbase)
		    || cpu_cf_bias != fx_tab.wbias || (ip - XS(wlo)) >= (XS(whi) - XS(wlo))) {
			if (!fx_code_window()) {
#if defined(NP2_HOSTSIM)
				fx_why = FXW_CODEPAGE;
				fx_count_bail(NULL, 0);
#endif
				return;
			}
		}
		ipb = fx_tab.ipb;
		pstart = ipb + XS(wlo);
		plen = XS(whi) - XS(wlo);
		pc = ipb + ip;
		pc0 = ipb + S->cpu_regs.prev_eip.d;
	}
	pclim = NULL;
	goto careful;

	/* ---- instruction boundary, slow way -------------------------------------------------------- */
careful:
	{
		UINT32 n = XS(npfx);

		if (n) {
			/* the instruction just executed had prefixes: pc0 is the address of its opcode */
			pc0 -= n;
			XS(npfx) = 0;
		}
		sego = -1;
		if (FX_UNLIKELY(XS(pendw))) {
			S->cpu_regs.eip.d = FX_IP(pc) & 0xffff;
			S->cpu_regs.prev_eip.d = FX_IP(pc0);
			S->remainclock = clk;
			fx_dev_flushw();
			clk = S->remainclock;
			if (clk <= 0) {
				goto done;
			}
		}
		if (FX_UNLIKELY(cpu_cf_lin != XS(cfpage))) {
			goto refetch;	/* the code-fetch cache was invalidated */
		}
	}
careful_edge:
	pclim = pstart + plen - FX_MAXLEN;
	if ((UINTPTR)pc >= (UINTPTR)pclim) {
		UINT32 avail = (UINT32)((pstart + plen) - pc);

		if ((UINT32)(pc - pstart) >= plen) {
			goto refetch;	/* ran off the end of the window */
		}
		if (!fx_insn_fits(pc, avail)) {
			FX_BAIL(FXW_CODEEDGE);
		}
	}
	op = *pc;
	goto *(void *)W[FXH_OPTAB + op];

refetch:
	/* pc = next instruction, outside the code window (or the window is gone) */
	S->cpu_regs.eip.d = FX_IP(pc) & 0xffff;
	S->cpu_regs.prev_eip.d = FX_IP(pc0);
	S->remainclock = clk;
	if (!fx_code_window()) {
#if defined(NP2_HOSTSIM)
		fx_why = FXW_CODEPAGE;
		fx_count_bail(NULL, 0);
#endif
		goto done;
	}
	ipb = fx_tab.ipb;
	pstart = ipb + XS(wlo);
	plen = XS(whi) - XS(wlo);
	pc = ipb + S->cpu_regs.eip.d;
	pc0 = ipb + S->cpu_regs.prev_eip.d;
	goto careful_edge;

dev_done:
	/* after a device memory access at the end of an instruction (FX_DEV_WRITE / FX_DEV_READ): EIP,
	 * CPU_PREV_EIP in i386core are those of this boundary, clk is reloaded */
	if (FX_UNLIKELY(clk <= 0)) goto out;
	FX_SINGLE();
	if (FX_UNLIKELY(cpu_cf_lin != XS(cfpage))) {
		pclim = NULL;
		goto careful;	/* the handler changed the memory map */
	}
	FX_NEXT();

idle_taken:
	/* JMP rel8 / taken Jcc rel8 inside the code window that may close a short loop: pc = target, pc0 =
	 * opcode address of the jump, clock charged */
	{
		UINT32 prev = FX_IP(pc0 - XS(npfx));
		UINT32 nip = FX_IP(pc);

		if ((UINT32)(prev - nip) <= 64) {
			/* IDLESKIP_TAKEN() with its inline look at the negative cache */
			const UINT32 idle_jump = S->cpu_stat.sreg[CPU_CS_INDEX].u.seg.segbase + prev;

			if (np2_idleskip_neg[idle_jump & (IDLESKIP_NEG_SIZE - 1)] != idle_jump) {
				S->cpu_regs.eip.d = nip;
				S->cpu_regs.prev_eip.d = prev;
				S->remainclock = clk;
				idleskip_backjump();
				clk = S->remainclock;
			} else {
				np2_idleskip_armed = 0;
			}
		}
	}
	if (FX_UNLIKELY(clk <= 0)) goto out;
	FX_SINGLE();
	FX_NEXT();
idle_taken_far:
	/* ... to somewhere outside the code window */
	{
		UINT32 prev = FX_IP(pc0 - XS(npfx));
		UINT32 nip = FX_IP(pc);

		if ((UINT32)(prev - nip) <= 64) {
			/* IDLESKIP_TAKEN() with its inline look at the negative cache */
			const UINT32 idle_jump = S->cpu_stat.sreg[CPU_CS_INDEX].u.seg.segbase + prev;

			if (np2_idleskip_neg[idle_jump & (IDLESKIP_NEG_SIZE - 1)] != idle_jump) {
				S->cpu_regs.eip.d = nip;
				S->cpu_regs.prev_eip.d = prev;
				S->remainclock = clk;
				idleskip_backjump();
				clk = S->remainclock;
			} else {
				np2_idleskip_armed = 0;
			}
		}
	}
	goto jump_far;

jump_near:
	/* end of an instruction that set pc = ipb + new IP */
	if (FX_LIKELY((UINT32)(pc - pstart) < plen)) {
		if (FX_UNLIKELY(clk <= 0)) goto out;
		FX_SINGLE();
		FX_NEXT();
	}
jump_far:
	/* ... to somewhere outside the code window, or CS changed */
	if (clk <= 0) goto out;
	FX_SINGLE();
	{
		UINT32 n = XS(npfx);

		if (n) {
			pc0 -= n;
			XS(npfx) = 0;
		}
		sego = -1;
		if (FX_UNLIKELY(XS(pendw))) {
			S->cpu_regs.eip.d = FX_IP(pc) & 0xffff;
			S->cpu_regs.prev_eip.d = FX_IP(pc0);
			S->remainclock = clk;
			fx_dev_flushw();
			clk = S->remainclock;
			if (clk <= 0) {
				goto done;
			}
		}
	}
	goto refetch;

out:
	/* after a completed instruction: pc = next instruction, pc0 = opcode address of the completed one */
	pc0 -= XS(npfx);
	XS(npfx) = 0;
	S->cpu_regs.eip.d = FX_IP(pc) & 0xffff;
	S->cpu_regs.prev_eip.d = FX_IP(pc0);
	S->remainclock = clk;
	if (FX_UNLIKELY(XS(pendw))) {
		fx_dev_flushw();
	}
	goto done;

bail:
	/* the instruction at pc (behind its prefixes) is left to the generic interpreter; nothing of it
	 * has been executed */
	pc -= XS(npfx);
	XS(npfx) = 0;
	XS(pendw) = 0;
#if defined(NP2_HOSTSIM)
	fx_count_bail(pc, (UINT32)((pstart + plen) - pc));
#endif
	S->cpu_regs.eip.d = FX_IP(pc) & 0xffff;
	S->cpu_regs.prev_eip.d = FX_IP(pc0);
	S->remainclock = clk;
done:
#if defined(NP2_PROF_INSTS)
	np2prof_insts += icnt;
#endif
	return;

	/* ---- prefixes ------------------------------------------------------------------------------ */
L_SEG_ES:
	{
		UINT32 o2 = pc[1];

		if (o2 == 0x89) goto L_ES_MOV_EwGw;
		if (o2 == 0x8b) {
			/* idiom.c: ES: MOV AX,[SI] / ES: MOV [DI],AX starts the VRAM word copy (idiom_prefix_es) */
			if (FX_UNLIKELY(pc[2] == 0x04 && pc[3] == 0x26 && pc[4] == 0x89) && np2_idiom_enable) FX_BAIL(FXW_IDIOM);
			goto L_ES_MOV_GwEw;
		}
		if (o2 == 0x88) goto L_ES_MOV_EbGb;
		if (o2 == 0x8a) goto L_ES_MOV_GbEb;
	}
	sego = FXSEG(CPU_ES_INDEX); goto prefix;
L_SEG_CS: sego = FXSEG(CPU_CS_INDEX); goto prefix;
L_SEG_SS: sego = FXSEG(CPU_SS_INDEX); goto prefix;
L_SEG_DS: sego = FXSEG(CPU_DS_INDEX); goto prefix;
L_SEG_FS: sego = FXSEG(CPU_FS_INDEX); goto prefix;
L_SEG_GS: sego = FXSEG(CPU_GS_INDEX); goto prefix;
prefix:
	pc++;
	pclim = NULL;		/* next boundary through "careful" */
	if (FX_UNLIKELY(++XS(npfx) > FX_MAXPFX)) FX_BAIL(FXW_UNSUP);
	op = *pc;
	goto *(void *)W[FXH_OPTAB + op];

L66_SEG_ES: sego = FXSEG(CPU_ES_INDEX); goto prefix66;
L66_SEG_CS: sego = FXSEG(CPU_CS_INDEX); goto prefix66;
L66_SEG_SS: sego = FXSEG(CPU_SS_INDEX); goto prefix66;
L66_SEG_DS: sego = FXSEG(CPU_DS_INDEX); goto prefix66;
L66_SEG_FS: sego = FXSEG(CPU_FS_INDEX); goto prefix66;
L66_SEG_GS: sego = FXSEG(CPU_GS_INDEX); goto prefix66;
L_OPSIZE:
prefix66:
	pc++;
	pclim = NULL;
	if (FX_UNLIKELY(++XS(npfx) > FX_MAXPFX)) FX_BAIL(FXW_UNSUP);
	op = *pc;
	goto *(void *)W[FXH_66 + op];

L_0F:
	op = pc[1];
	goto *(void *)W[FXH_0F + op];
L66_0F:
	op = pc[1];
	goto *(void *)W[FXH_660F + op];

L_UNSUP:
	FX_BAIL(FXW_UNSUP);
L_FORCED:
	/* fastexec_force_bail[] counts for the first byte of an instruction only */
	if (XS(npfx)) {
		goto *fx_lab1[op];
	}
	FX_BAIL(FXW_FORCED);

	/* ---- one-byte opcodes, 16-bit operands ------------------------------------------------------ */
L_ADD_EbGb: H_E_G(ADD, B, 1, 2, 7)
L_ADD_GbEb: H_G_E(ADD, B, 1, 2, 7)
L_ADD_ALIb: H_A_I(ADD, B, 2)
L_ADD_EwGw: H_E_G(ADD, W, 1, 2, 7)
L_ADD_GwEw: H_G_E(ADD, W, 1, 2, 7)
L_ADD_AXIw: H_A_I(ADD, W, 2)
L66_ADD_EdGd: H_E_G(ADD, D, 1, 2, 7)
L66_ADD_GdEd: H_G_E(ADD, D, 1, 2, 7)
L66_ADD_EAXId: H_A_I(ADD, D, 2)
L_OR_EbGb: H_E_G(OR, B, 1, 2, 7)
L_OR_GbEb: H_G_E(OR, B, 1, 2, 7)
L_OR_ALIb: H_A_I(OR, B, 3)
L_OR_EwGw: H_E_G(OR, W, 1, 2, 7)
L_OR_GwEw: H_G_E(OR, W, 1, 2, 7)
L_OR_AXIw: H_A_I(OR, W, 3)
L66_OR_EdGd: H_E_G(OR, D, 1, 2, 7)
L66_OR_GdEd: H_G_E(OR, D, 1, 2, 7)
L66_OR_EAXId: H_A_I(OR, D, 3)
L_ADC_EbGb: H_E_G(ADC, B, 1, 2, 7)
L_ADC_GbEb: H_G_E(ADC, B, 1, 2, 7)
L_ADC_ALIb: H_A_I(ADC, B, 2)
L_ADC_EwGw: H_E_G(ADC, W, 1, 2, 7)
L_ADC_GwEw: H_G_E(ADC, W, 1, 2, 7)
L_ADC_AXIw: H_A_I(ADC, W, 2)
L66_ADC_EdGd: H_E_G(ADC, D, 1, 2, 7)
L66_ADC_GdEd: H_G_E(ADC, D, 1, 2, 7)
L66_ADC_EAXId: H_A_I(ADC, D, 2)
L_SBB_EbGb: H_E_G(SBB, B, 1, 2, 7)
L_SBB_GbEb: H_G_E(SBB, B, 1, 2, 7)
L_SBB_ALIb: H_A_I(SBB, B, 2)
L_SBB_EwGw: H_E_G(SBB, W, 1, 2, 7)
L_SBB_GwEw: H_G_E(SBB, W, 1, 2, 7)
L_SBB_AXIw: H_A_I(SBB, W, 2)
L66_SBB_EdGd: H_E_G(SBB, D, 1, 2, 7)
L66_SBB_GdEd: H_G_E(SBB, D, 1, 2, 7)
L66_SBB_EAXId: H_A_I(SBB, D, 2)
L_AND_EbGb: H_E_G(AND, B, 1, 2, 7)
L_AND_GbEb: H_G_E(AND, B, 1, 2, 7)
L_AND_ALIb: H_A_I(AND, B, 3)
L_AND_EwGw: H_E_G(AND, W, 1, 2, 7)
L_AND_GwEw: H_G_E(AND, W, 1, 2, 7)
L_AND_AXIw: H_A_I(AND, W, 3)
L66_AND_EdGd: H_E_G(AND, D, 1, 2, 7)
L66_AND_GdEd: H_G_E(AND, D, 1, 2, 7)
L66_AND_EAXId: H_A_I(AND, D, 3)
L_SUB_EbGb: H_E_G(SUB, B, 1, 2, 7)
L_SUB_GbEb: H_G_E(SUB, B, 1, 2, 7)
L_SUB_ALIb: H_A_I(SUB, B, 2)
L_SUB_EwGw: H_E_G(SUB, W, 1, 2, 7)
L_SUB_GwEw: H_G_E(SUB, W, 1, 2, 7)
L_SUB_AXIw: H_A_I(SUB, W, 2)
L66_SUB_EdGd: H_E_G(SUB, D, 1, 2, 7)
L66_SUB_GdEd: H_G_E(SUB, D, 1, 2, 7)
L66_SUB_EAXId: H_A_I(SUB, D, 2)
L_XOR_EbGb: H_E_G(XOR, B, 1, 2, 7)
L_XOR_GbEb: H_G_E(XOR, B, 1, 2, 7)
L_XOR_ALIb: H_A_I(XOR, B, 3)
L_XOR_EwGw: H_E_G(XOR, W, 1, 2, 7)
L_XOR_GwEw: H_G_E(XOR, W, 1, 2, 7)
L_XOR_AXIw: H_A_I(XOR, W, 3)
L66_XOR_EdGd: H_E_G(XOR, D, 1, 2, 7)
L66_XOR_GdEd: H_G_E(XOR, D, 1, 2, 7)
L66_XOR_EAXId: H_A_I(XOR, D, 3)
L_CMP_EbGb: H_E_G_NS(SUB, B, 1, 2, 5)
L_CMP_GbEb: H_G_E_NS(SUB, B, 1, 2, 5)
L_CMP_ALIb: H_A_I_NS(SUB, B, 2)
L_CMP_EwGw: H_E_G_NS(SUB, W, 1, 2, 5)
L_CMP_GwEw: H_G_E_NS(SUB, W, 1, 2, 5)
L_CMP_AXIw: H_A_I_NS(SUB, W, 2)
L66_CMP_EdGd: H_E_G_NS(SUB, D, 1, 2, 5)
L66_CMP_GdEd: H_G_E_NS(SUB, D, 1, 2, 5)
L66_CMP_EAXId: H_A_I_NS(SUB, D, 2)

L_PUSH_ES: H_PUSH_SEG(CPU_ES_INDEX, 1)
L_PUSH_CS: H_PUSH_SEG(CPU_CS_INDEX, 1)
L_PUSH_SS: H_PUSH_SEG(CPU_SS_INDEX, 1)
L_PUSH_DS: H_PUSH_SEG(CPU_DS_INDEX, 1)
L_POP_ES: H_POP_SEG(CPU_ES_INDEX, 1)
L_POP_DS: H_POP_SEG(CPU_DS_INDEX, 1)

L_INC_Rw:
	{
		UINT32 i = op & 7;
		UINT32 v;
		FX_COMMIT();
		v = R16(i);
		FX_INC_W(v);
		R16(i) = (UINT16)v;
		FX_END(pc + 1, 2);
	}
L_DEC_Rw:
	{
		UINT32 i = op & 7;
		UINT32 v;
		FX_COMMIT();
		v = R16(i);
		FX_DEC_W(v);
		R16(i) = (UINT16)v;
		FX_END(pc + 1, 2);
	}
L_PUSH_Rw:
	{
		UINT32 nsp, v;
		UINT8 *hp;
		FX_PUSHW_RES(hp, nsp);
		FX_COMMIT();
		v = R16(op & 7);
		FX_ST_W(hp, v);
		FX_SP = (UINT16)nsp;
		FX_END(pc + 1, 3);
	}
L_POP_Rw:
	{
		UINT32 sp, v;
		UINT8 *hp;
		FX_POPW_RES(hp, sp);
		FX_COMMIT();
		v = FX_LD_W(hp);
		FX_SP = (UINT16)(sp + 2);
		R16(op & 7) = (UINT16)v;	/* POP SP: the value read */
		FX_END(pc + 1, 5);
	}
L_PUSHA:
	{
		UINT32 sp = FX_SP;
		UINT32 lin;
		UINT8 *hp;
		if (sp < 16) FX_BAIL(FXW_LIMIT);
		lin = FX_SSBASE + sp - 16;
		FX_RES_W_RANGE(hp, lin, 16);
		FX_COMMIT();
		FX_PREV_ESP();
		FX_ST_W(hp + 14, R16(CPU_EAX_INDEX));
		FX_ST_W(hp + 12, R16(CPU_ECX_INDEX));
		FX_ST_W(hp + 10, R16(CPU_EDX_INDEX));
		FX_ST_W(hp + 8, R16(CPU_EBX_INDEX));
		FX_ST_W(hp + 6, sp);
		FX_ST_W(hp + 4, R16(CPU_EBP_INDEX));
		FX_ST_W(hp + 2, R16(CPU_ESI_INDEX));
		FX_ST_W(hp + 0, R16(CPU_EDI_INDEX));
		FX_SP = (UINT16)(sp - 16);
		FX_END(pc + 1, 17);
	}
L_POPA:
	{
		UINT32 sp = FX_SP;
		UINT32 lin;
		UINT8 *hp;
		if (sp > 0x10000 - 16) FX_BAIL(FXW_LIMIT);
		lin = FX_SSBASE + sp;
		FX_RES_R_RANGE(hp, lin, 16);
		FX_COMMIT();
		FX_PREV_ESP();
		R16(CPU_EDI_INDEX) = (UINT16)FX_LD_W(hp + 0);
		R16(CPU_ESI_INDEX) = (UINT16)FX_LD_W(hp + 2);
		R16(CPU_EBP_INDEX) = (UINT16)FX_LD_W(hp + 4);
		R16(CPU_EBX_INDEX) = (UINT16)FX_LD_W(hp + 8);
		R16(CPU_EDX_INDEX) = (UINT16)FX_LD_W(hp + 10);
		R16(CPU_ECX_INDEX) = (UINT16)FX_LD_W(hp + 12);
		R16(CPU_EAX_INDEX) = (UINT16)FX_LD_W(hp + 14);
		FX_SP = (UINT16)(sp + 16);
		FX_END(pc + 1, 19);
	}
L_PUSH_Iw:
	{
		UINT32 nsp, v;
		UINT8 *hp;
		FX_PUSHW_RES(hp, nsp);
		FX_COMMIT();
		v = FX_IMM_W(pc + 1);
		FX_ST_W(hp, v);
		FX_SP = (UINT16)nsp;
		FX_END(pc + 3, 3);
	}
L_PUSH_Ib:
	{
		UINT32 nsp, v;
		UINT8 *hp;
		FX_PUSHW_RES(hp, nsp);
		FX_COMMIT();
		v = FX_IMMS_W(pc + 1);
		FX_ST_W(hp, v);
		FX_SP = (UINT16)nsp;
		FX_END(pc + 2, 3);
	}
L_IMUL_GwEwIw:
L_IMUL_GwEwIb:
	{
		FX_MRM(1);
		SINT32 res;
		SINT16 src, dst;
		UINT32 c = 21;
		if (m >= 0xc0) {
			FX_COMMIT();
			src = (SINT16)FX_E_W(m);
		} else {
			UINT32 ea, lin;
			UINT8 *hp;
			FX_EA(m, q, ea, lin, 2);
			FX_RES_R(hp, lin, 2);
			FX_COMMIT();
			src = (SINT16)FX_LD_W(hp);
			c = 24;
		}
		if (op == 0x69) {
			dst = (SINT16)FX_IMM_W(q);
			q += 2;
		} else {
			dst = (SINT16)(SINT8)*q;
			q += 1;
		}
		WORD_IMUL(res, dst, src);
		FX_G_W(m) = (UINT16)res;
		FX_END(q, c);
	}

L_JO:   H_JCC8(CC_O)
L_JNO:  H_JCC8(CC_NO)
L_JC:   H_JCC8(CC_C)
L_JNC:  H_JCC8(CC_NC)
L_JZ:   H_JCC8(CC_Z)
L_JNZ:  H_JCC8(CC_NZ)
L_JNA:  H_JCC8(CC_NA)
L_JA:   H_JCC8(CC_A)
L_JS:   H_JCC8(CC_S)
L_JNS:  H_JCC8(CC_NS)
L_JP:   H_JCC8(CC_P)
L_JNP:  H_JCC8(CC_NP)
L_JL:   H_JCC8(CC_L)
L_JNL:  H_JCC8(CC_NL)
L_JLE:  H_JCC8(CC_LE)
L_JNLE: H_JCC8(CC_NLE)

L_GRP1_EbIb:
	/* idiom.c: CMP byte [BX],0 / JE +0x27 starts the tile scan (idiom_grp1_ebib) */
	if (FX_UNLIKELY(pc[1] == 0x3f) && pc[2] == 0x00 && pc[3] == 0x74 && pc[4] == 0x27 && np2_idiom_enable) FX_BAIL(FXW_IDIOM);
	FX_GROUP(FXG_80)
L_GRP1_EwIw: FX_GROUP(FXG_81)
L_GRP1_EwIb: FX_GROUP(FXG_83)
H_GRP1_ALL(LG80, B, FX_IMM_B, 1)
H_GRP1_ALL(LG81, W, FX_IMM_W, 2)
H_GRP1_ALL(LG83, W, FX_IMMS_W, 1)

L_TEST_EbGb: H_E_G_NS(AND, B, 1, 2, 7)
L_TEST_EwGw: H_E_G_NS(AND, W, 1, 2, 7)
L_XCHG_EbGb: H_XCHG_E_G(B, 1)
L_XCHG_EwGw: H_XCHG_E_G(W, 1)
L_MOV_EbGb: H_MOV_E_G(B, 1, FX_EA)
L_MOV_EwGw: H_MOV_E_G(W, 1, FX_EA)
L_MOV_GbEb: H_MOV_G_E(B, 1, FX_EA)
L_MOV_GwEw: H_MOV_G_E(W, 1, FX_EA)
	/* ES: MOV as one instruction: pc = address of the prefix (how the game reaches the graphics VRAM) */
L_ES_MOV_EbGb: H_MOV_E_G(B, 2, FX_EA_ES)
L_ES_MOV_EwGw: H_MOV_E_G(W, 2, FX_EA_ES)
L_ES_MOV_GbEb: H_MOV_G_E(B, 2, FX_EA_ES)
L_ES_MOV_GwEw: H_MOV_G_E(W, 2, FX_EA_ES)
L_MOV_EwSw:
	{
		FX_MRM(1);
		UINT32 idx = (m >> 3) & 7;
		if (idx >= CPU_SEGREG_NUM) FX_BAIL(FXW_FAULT);
		if (m >= 0xc0) {
			FX_COMMIT();
			FX_E_W(m) = S->cpu_regs.sreg[idx];
			FX_END(q, 2);
		} else {
			UINT32 ea, lin, v;
			UINT8 *hp;
			FX_EA(m, q, ea, lin, 2);
			FX_RES_W(hp, lin, 2);
			FX_COMMIT();
			v = S->cpu_regs.sreg[idx];
			FX_ST_W(hp, v);
			FX_END(q, 3);
		}
	}
L_LEA_Gw:
	{
		FX_MRM(1);
		UINT32 ea;
		if (m >= 0xc0) FX_BAIL(FXW_FAULT);
		FX_EA_OFF(m, q, ea);
		FX_COMMIT();
		FX_G_W(m) = (UINT16)ea;
		FX_END(q, 2);
	}
L_MOV_SwEw:
	{
		FX_MRM(1);
		UINT32 idx = (m >> 3) & 7;
		UINT32 v;
		/* CS: #UD; SS: the generic code also executes the next instruction; 6, 7: #UD */
		if (idx == CPU_CS_INDEX || idx == CPU_SS_INDEX || idx >= CPU_SEGREG_NUM) FX_BAIL(FXW_SPECIAL);
		if (m >= 0xc0) {
			FX_COMMIT();
			v = FX_E_W(m);
			FX_LOADSEG(idx, v, 0);
			FX_END(q, 2);
		} else {
			UINT32 ea, lin;
			UINT8 *hp;
			FX_EA(m, q, ea, lin, 2);
			FX_RES_R(hp, lin, 2);
			FX_COMMIT();
			v = FX_LD_W(hp);
			FX_LOADSEG(idx, v, 0);
			FX_END(q, 5);
		}
	}
L_POP_Ew:
	{
		FX_MRM(1);
		UINT32 sp, v, ls;
		UINT8 *hs;
		sp = FX_SP;
		if (FX_UNLIKELY(sp == k16)) FX_BAIL(FXW_LIMIT);
		ls = FX_SSBASE + sp;
		if (m >= 0xc0) {
			FX_RES_R(hs, ls, 2);
			FX_COMMIT();
			v = FX_LD_W(hs);
			FX_PREV_ESP();
			FX_SP = (UINT16)(sp + 2);
			FX_E_W(m) = (UINT16)v;	/* POP SP: the value read */
			FX_END(q, 5);
		} else {
			UINT32 ea, lin;
			UINT8 *hp;
			FX_EA(m, q, ea, lin, 2);
			FX_RES_R_RAM(hs, ls, 2);
			FX_RES_W(hp, lin, 2);
			FX_COMMIT();
			v = FX_LD_W(hs);
			FX_PREV_ESP();
			FX_SP = (UINT16)(sp + 2);
			FX_ST_W(hp, v);
			FX_END(q, 5);
		}
	}
L_NOP:
	{
		/* in the BIOS areas this is the hook into the emulator's own BIOS */
		UINT32 adrs = ((FX_IP(pc) - XS(npfx)) & 0xffff) + ((UINT32)S->cpu_regs.sreg[CPU_CS_INDEX] << 4);
		if (FX_UNLIKELY((adrs >= 0xc8000 && adrs < 0xd8000) || (adrs >= 0xf8000 && adrs < 0x100000))) {
			FX_BAIL(FXW_SPECIAL);
		}
		FX_COMMIT();
		FX_END(pc + 1, 0);
	}
L_XCHG_AXRw:
	{
		UINT32 i = op & 7;
		UINT32 a;
		FX_COMMIT();
		a = R16(CPU_EAX_INDEX);
		R16(CPU_EAX_INDEX) = R16(i);
		R16(i) = (UINT16)a;
		FX_END(pc + 1, 3);
	}
L_CBW:
	FX_COMMIT();
	R16(CPU_EAX_INDEX) = (UINT16)(SINT16)(SINT8)FX_AL;
	FX_END(pc + 1, 2);
L_CWD:
	FX_COMMIT();
	R16(CPU_EDX_INDEX) = (UINT16)((R16(CPU_EAX_INDEX) & 0x8000) ? 0xffff : 0);
	FX_END(pc + 1, 2);
L_CALL_Ap:
	{
		UINT32 nip = FX_LD_W(pc + 1);
		UINT32 ncs = FX_LD_W(pc + 3);
		UINT32 sp = FX_SP;
		UINT32 lin, rip;
		UINT8 *hp;
		if (sp < 4) FX_BAIL(FXW_LIMIT);
		lin = FX_SSBASE + sp - 4;
		FX_RES_W_RANGE(hp, lin, 4);
		FX_COMMIT();
		rip = FX_IP(pc + 5) & 0xffff;
		FX_ST_W(hp + 2, S->cpu_regs.sreg[CPU_CS_INDEX]);
		FX_ST_W(hp, rip);
		FX_SP = (UINT16)(sp - 4);
		FX_LOADSEG(CPU_CS_INDEX, ncs, 1);
		FX_JUMP_FAR(nip, 13);
	}
L_SAHF:
	FX_COMMIT();
	CPU_FLAGL = (UINT8)((FX_AH & SZAPC_FLAG) | 0x2);
	FX_END(pc + 1, 2);
L_LAHF:
	FX_COMMIT();
	FX_AH = (UINT8)((CPU_FLAGL & SZAPC_FLAG) | 0x2);
	FX_END(pc + 1, 2);
L_MOV_ALOb:
	{
		UINT32 lin = FX_SEGBASE(FX_DSFIX()) + FX_LD_W(pc + 1);
		UINT8 *hp;
		FX_RES_R(hp, lin, 1);
		FX_COMMIT();
		FX_AL = *hp;
		FX_END(pc + 3, 5);
	}
L_MOV_AXOw:
	{
		UINT32 off = FX_LD_W(pc + 1);
		UINT32 lin;
		UINT8 *hp;
		if (FX_UNLIKELY(off == k16)) FX_BAIL(FXW_LIMIT);
		lin = FX_SEGBASE(FX_DSFIX()) + off;
		FX_RES_R(hp, lin, 2);
		FX_COMMIT();
		R16(CPU_EAX_INDEX) = (UINT16)FX_LD_W(hp);
		FX_END(pc + 3, 5);
	}
L_MOV_ObAL:
	{
		UINT32 lin = FX_SEGBASE(FX_DSFIX()) + FX_LD_W(pc + 1);
		UINT8 *hp;
		FX_RES_W(hp, lin, 1);
		FX_COMMIT();
		*hp = FX_AL;
		FX_END(pc + 3, 3);
	}
L_MOV_OwAX:
	{
		UINT32 off = FX_LD_W(pc + 1);
		UINT32 lin, v;
		UINT8 *hp;
		if (FX_UNLIKELY(off == k16)) FX_BAIL(FXW_LIMIT);
		lin = FX_SEGBASE(FX_DSFIX()) + off;
		FX_RES_W(hp, lin, 2);
		FX_COMMIT();
		v = R16(CPU_EAX_INDEX);
		FX_ST_W(hp, v);
		FX_END(pc + 3, 3);
	}
L_MOVSB: H_MOVS(B)
L_MOVSW: H_MOVS(W)
L_CMPSB: H_CMPS(B)
L_CMPSW: H_CMPS(W)
L_TEST_ALIb: H_A_I_NS(AND, B, 3)
L_TEST_AXIw: H_A_I_NS(AND, W, 3)
L_STOSB: H_STOS(B)
L_STOSW: H_STOS(W)
L_LODSB: H_LODS(B)
L_LODSW:
	/* idiom.c: LODSW / ROR AX,CL / MOV DH,AL and LODSW / OR AH,AH / JE +5 start the sprite and column loops
	 * (idiom_lodsw) */
	if (FX_UNLIKELY(pc[1] == 0xd3 || pc[1] == 0x0a)) {
		if (((pc[1] == 0xd3 && pc[2] == 0xc8 && pc[3] == 0x8a && pc[4] == 0xf0) ||
		     (pc[1] == 0x0a && pc[2] == 0xe4 && pc[3] == 0x74 && pc[4] == 0x05)) && np2_idiom_enable) FX_BAIL(FXW_IDIOM);
	}
	H_LODS(W)
L_SCASB: H_SCAS(B)
L_SCASW: H_SCAS(W)
L_MOV_RbIb:
	FX_COMMIT();
	FX_E_B(op & 7) = pc[1];
	FX_END(pc + 2, 2);
L_MOV_RwIw:
	FX_COMMIT();
	R16(op & 7) = (UINT16)FX_IMM_W(pc + 1);
	FX_END(pc + 3, 2);
L_GRP2_EbIb: H_GRP2_N(B, BYTE, 1, 1)
L_GRP2_EwIb: H_GRP2_N(W, WORD, 1, 1)
L_GRP2_Eb1:  H_GRP2_1(B, BYTE, 1)
L_GRP2_Ew1:  H_GRP2_1(W, WORD, 1)
L_GRP2_EbCL: H_GRP2_N(B, BYTE, 1, 0)
L_GRP2_EwCL: FX_GROUP(FXG_D3)
H_GRP2_N_ALL(LGD3, W, WORD, 0)
L_RET_Iw:
L_RET:
	{
		UINT32 sp, nip;
		UINT8 *hp;
		FX_POPW_RES(hp, sp);
		FX_COMMIT();
		nip = FX_LD_W(hp);
		FX_PREV_ESP();
		sp += 2;
		if (op == 0xc2) sp += FX_LD_W(pc + 1);
		FX_SP = (UINT16)sp;
		FX_JUMP_ABS(nip, 11);
	}
L_LES: H_LXS(CPU_ES_INDEX, 1)
L_LDS: H_LXS(CPU_DS_INDEX, 1)
L_MOV_EbIb: H_MOV_E_I(B, 1)
L_MOV_EwIw: H_MOV_E_I(W, 1)
L_ENTER:
	{
		UINT32 dimsize = FX_LD_W(pc + 1);
		UINT32 nsp, v;
		UINT8 *hp;
		if (pc[3] & 0x1f) FX_BAIL(FXW_UNSUP);	/* nesting level > 0 */
		FX_PUSHW_RES(hp, nsp);
		FX_COMMIT();
		FX_PREV_ESP();
		v = R16(CPU_EBP_INDEX);
		FX_ST_W(hp, v);
		R16(CPU_EBP_INDEX) = (UINT16)nsp;
		FX_SP = (UINT16)(nsp - dimsize);
		FX_END(pc + 4, 11);
	}
L_LEAVE:
	{
		UINT32 bp = R16(CPU_EBP_INDEX);
		UINT32 lin;
		UINT8 *hp;
		if (FX_UNLIKELY(bp == k16)) FX_BAIL(FXW_LIMIT);
		lin = FX_SSBASE + bp;
		FX_RES_R(hp, lin, 2);
		FX_COMMIT();
		FX_PREV_ESP();
		FX_SP = (UINT16)(bp + 2);
		R16(CPU_EBP_INDEX) = (UINT16)FX_LD_W(hp);
		FX_END(pc + 1, 4);
	}
L_RETF_Iw:
L_RETF:
	{
		UINT32 sp = FX_SP;
		UINT32 lin, nip, ncs;
		UINT8 *hp;
		if (sp > 0x10000 - 4) FX_BAIL(FXW_LIMIT);
		lin = FX_SSBASE + sp;
		FX_RES_R_RANGE(hp, lin, 4);
		FX_COMMIT();
		nip = FX_LD_W(hp);
		ncs = FX_LD_W(hp + 2);
		FX_PREV_ESP();
		sp += 4;
		if (op == 0xca) sp += FX_LD_W(pc + 1);
		FX_SP = (UINT16)sp;
		FX_LOADSEG(CPU_CS_INDEX, ncs, 1);
		FX_JUMP_FAR(nip, 15);
	}
L_XLAT:
	{
		UINT32 ea = (UINT32)R16(CPU_EBX_INDEX) + FX_AL;
		UINT32 lin;
		UINT8 *hp;
		if (ea > 0xffff) FX_BAIL(FXW_LIMIT);
		lin = FX_SEGBASE(FX_DSFIX()) + ea;
		FX_RES_R(hp, lin, 1);
		FX_COMMIT();
		FX_AL = *hp;
		FX_END(pc + 1, 5);
	}
L_LOOPNE:
	{
		UINT32 cx;
		FX_COMMIT();
		cx = (R16(CPU_ECX_INDEX) - 1) & 0xffff;
		R16(CPU_ECX_INDEX) = (UINT16)cx;
		if (cx != 0 && CC_NZ) {
			FX_JUMP_REL(pc + 2, (SINT8)pc[1], 8);
		}
		FX_END(pc + 2, 4);
	}
L_LOOPE:
	{
		UINT32 cx;
		FX_COMMIT();
		cx = (R16(CPU_ECX_INDEX) - 1) & 0xffff;
		R16(CPU_ECX_INDEX) = (UINT16)cx;
		if (cx != 0 && CC_Z) {
			FX_JUMP_REL(pc + 2, (SINT8)pc[1], 8);
		}
		FX_END(pc + 2, 4);
	}
L_LOOP:
	{
		UINT32 cx;
		FX_COMMIT();
		cx = (R16(CPU_ECX_INDEX) - 1) & 0xffff;
		R16(CPU_ECX_INDEX) = (UINT16)cx;
		if (cx != 0) {
			FX_JUMP_REL(pc + 2, (SINT8)pc[1], 8);
		}
		FX_END(pc + 2, 4);
	}
L_JCXZ:
	FX_COMMIT();
	if (R16(CPU_ECX_INDEX) == 0) {
		FX_JUMP_REL(pc + 2, (SINT8)pc[1], 8);
	}
	FX_END(pc + 2, 4);
L_CALL_Aw:
	{
		UINT32 nsp, rip;
		UINT8 *hp;
		SINT32 disp;
		FX_PUSHW_RES(hp, nsp);
		FX_COMMIT();
		FX_PREV_ESP();
		/* the displacement first: the push may overwrite the bytes of this instruction */
		disp = (SINT16)LOADINTELWORD(pc + 1);
		rip = FX_IP(pc + 3) & k16;
		FX_ST_W(hp, rip);
		FX_SP = (UINT16)nsp;
		FX_JUMP_REL(pc + 3, disp, 7);
	}
L_JMP_Jw:
	FX_COMMIT();
	FX_JUMP_REL(pc + 3, (SINT16)LOADINTELWORD(pc + 1), 7);
L_JMP_Ap:
	{
		UINT32 nip = FX_LD_W(pc + 1);
		UINT32 ncs = FX_LD_W(pc + 3);
		FX_COMMIT();
		FX_LOADSEG(CPU_CS_INDEX, ncs, 1);
		FX_JUMP_FAR(nip, 11);
	}
L_JMP_Jb:
	FX_COMMIT();
	FX_JUMP_REL8(pc + 2, (SINT8)pc[1], 7);
L_CMC:
	FX_COMMIT();
	CPU_FLAGL ^= C_FLAG;
	FX_END(pc + 1, 2);
L_CLC:
	FX_COMMIT();
	CPU_FLAGL &= ~C_FLAG;
	FX_END(pc + 1, 2);
L_STC:
	FX_COMMIT();
	CPU_FLAGL |= C_FLAG;
	FX_END(pc + 1, 2);
L_CLD:
	FX_COMMIT();
	S->cpu_regs.eflags.w.w &= ~D_FLAG;
	FX_END(pc + 1, 2);
L_STD:
	FX_COMMIT();
	S->cpu_regs.eflags.w.w |= D_FLAG;
	FX_END(pc + 1, 2);

	/* ---- groups 3, 4, 5 ----------------------------------------------------------------------- */
L_GRP3_Eb:
	{
		FX_MRM(1);
		switch ((m >> 3) & 7) {
		case 0:
		case 1:		/* TEST Eb,Ib */
			{
				UINT32 d, s;
				if (m >= 0xc0) {
					FX_COMMIT();
					d = FX_E_B(m);
					s = *q++;
					BYTE_AND(d, s);
					FX_END(q, 2);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 1);
					FX_RES_R(hp, lin, 1);
					FX_COMMIT();
					d = *hp;
					s = *q++;
					BYTE_AND(d, s);
					FX_END(q, 6);
				}
			}
		case 2:		/* NOT */
			H_UNARY_E(B, FX_NOT_B, 2, 5)
		case 3:		/* NEG */
			H_UNARY_E(B, FX_NEGX_B, 2, 7)
		case 4:		/* MUL AL */
			{
				UINT32 res;
				UINT8 src, dst;
				UINT32 c = 13;
				if (m >= 0xc0) {
					FX_COMMIT();
					src = FX_E_B(m);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 1);
					FX_RES_R(hp, lin, 1);
					FX_COMMIT();
					src = *hp;
					c = 16;
				}
				dst = FX_AL;
				BYTE_MUL(res, dst, src);
				R16(CPU_EAX_INDEX) = (UINT16)res;
				FX_END(q, c);
			}
		case 5:		/* IMUL AL */
			{
				SINT32 res;
				SINT8 src, dst;
				UINT32 c = 13;
				if (m >= 0xc0) {
					FX_COMMIT();
					src = (SINT8)FX_E_B(m);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 1);
					FX_RES_R(hp, lin, 1);
					FX_COMMIT();
					src = (SINT8)*hp;
					c = 16;
				}
				dst = (SINT8)FX_AL;
				BYTE_IMUL(res, dst, src);
				R16(CPU_EAX_INDEX) = (UINT16)res;
				FX_END(q, c);
			}
		case 6:		/* DIV AL */
			{
				UINT32 src, tmp;
				UINT32 c = 17;
				if (m >= 0xc0) {
					src = FX_E_B(m);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 1);
					FX_RES_R_RAM(hp, lin, 1);
					src = *hp;
					c = 25;
				}
				tmp = R16(CPU_EAX_INDEX);
				if (src == 0 || tmp >= (src << 8)) FX_BAIL(FXW_FAULT);	/* #DE */
				FX_COMMIT();
				FX_AL = (UINT8)(tmp / src);
				FX_AH = (UINT8)(tmp % src);
				if (i386cpuid.cpu_family <= 4) {
					CPU_FLAGL ^= A_FLAG;
				}
				FX_END(q, c);
			}
		default:	/* IDIV AL */
			{
				SINT32 src, tmp, r;
				UINT32 c = 17;
				if (m >= 0xc0) {
					src = (SINT8)FX_E_B(m);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 1);
					FX_RES_R_RAM(hp, lin, 1);
					src = (SINT8)*hp;
					c = 25;
				}
				tmp = (SINT16)R16(CPU_EAX_INDEX);
				if (src == 0) FX_BAIL(FXW_FAULT);
				r = (SINT16)(tmp / src);
				if (((r + 0x80) & 0xff00) != 0) FX_BAIL(FXW_FAULT);
				FX_COMMIT();
				FX_AL = (UINT8)(SINT8)r;
				FX_AH = (UINT8)(tmp % src);
				if (i386cpuid.cpu_family <= 4) {
					CPU_FLAGL ^= A_FLAG;
				}
				FX_END(q, c);
			}
		}
	}
L_GRP3_Ew:
	{
		FX_MRM(1);
		switch ((m >> 3) & 7) {
		case 0:
		case 1:		/* TEST Ew,Iw */
			{
				UINT32 d, s, r;
				if (m >= 0xc0) {
					FX_COMMIT();
					d = FX_E_W(m);
					s = FX_IMM_W(q);
					FXOP_AND_W(r, d, s);
					(void)r;
					FX_END(q + 2, 2);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 2);
					FX_RES_R(hp, lin, 2);
					FX_COMMIT();
					d = FX_LD_W(hp);
					s = FX_IMM_W(q);
					FXOP_AND_W(r, d, s);
					(void)r;
					FX_END(q + 2, 6);
				}
			}
		case 2:		/* NOT */
			H_UNARY_E(W, FX_NOT_W, 2, 5)
		case 3:		/* NEG */
			H_UNARY_E(W, FX_NEGX_W, 2, 7)
		case 4:		/* MUL AX */
			{
				UINT32 res;
				UINT16 src, dst;
				UINT32 c = 21;
				if (m >= 0xc0) {
					FX_COMMIT();
					src = FX_E_W(m);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 2);
					FX_RES_R(hp, lin, 2);
					FX_COMMIT();
					src = (UINT16)FX_LD_W(hp);
					c = 24;
				}
				dst = R16(CPU_EAX_INDEX);
				WORD_MUL(res, dst, src);
				R16(CPU_EAX_INDEX) = (UINT16)res;
				R16(CPU_EDX_INDEX) = (UINT16)(res >> 16);
				FX_END(q, c);
			}
		case 5:		/* IMUL AX */
			{
				SINT32 res;
				SINT16 src, dst;
				UINT32 c = 21;
				if (m >= 0xc0) {
					FX_COMMIT();
					src = (SINT16)FX_E_W(m);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 2);
					FX_RES_R(hp, lin, 2);
					FX_COMMIT();
					src = (SINT16)FX_LD_W(hp);
					c = 24;
				}
				dst = (SINT16)R16(CPU_EAX_INDEX);
				WORD_IMUL(res, dst, src);
				R16(CPU_EAX_INDEX) = (UINT16)(res & 0xffff);
				R16(CPU_EDX_INDEX) = (UINT16)(res >> 16);
				FX_END(q, c);
			}
		case 6:		/* DIV AX */
			{
				UINT32 src, tmp;
				UINT32 c = 17;
				if (m >= 0xc0) {
					src = FX_E_W(m);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 2);
					FX_RES_R_RAM(hp, lin, 2);
					src = FX_LD_W(hp);
					c = 25;
				}
				tmp = ((UINT32)R16(CPU_EDX_INDEX) << 16) + R16(CPU_EAX_INDEX);
				if (src == 0 || tmp >= (src << 16)) FX_BAIL(FXW_FAULT);	/* #DE */
				FX_COMMIT();
				R16(CPU_EAX_INDEX) = (UINT16)(tmp / src);
				R16(CPU_EDX_INDEX) = (UINT16)(tmp % src);
				if (i386cpuid.cpu_family <= 4) {
					CPU_FLAGL ^= A_FLAG;
				}
				FX_END(q, c);
			}
		default:	/* IDIV AX */
			{
				SINT32 src, tmp, r;
				UINT32 c = 17;
				if (m >= 0xc0) {
					src = (SINT16)FX_E_W(m);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 2);
					FX_RES_R_RAM(hp, lin, 2);
					src = (SINT16)FX_LD_W(hp);
					c = 25;
				}
				tmp = (SINT32)(((UINT32)R16(CPU_EDX_INDEX) << 16) + (UINT32)R16(CPU_EAX_INDEX));
				if (src == 0 || tmp == INT_MIN) FX_BAIL(FXW_FAULT);
				r = tmp / src;
				if ((((UINT32)r + 0x8000) & 0xffff0000) != 0) FX_BAIL(FXW_FAULT);
				FX_COMMIT();
				R16(CPU_EAX_INDEX) = (UINT16)(SINT16)r;
				R16(CPU_EDX_INDEX) = (UINT16)(tmp % src);
				if (i386cpuid.cpu_family <= 4) {
					CPU_FLAGL ^= A_FLAG;
				}
				FX_END(q, c);
			}
		}
	}
L_GRP4: FX_GROUP(FXG_FE)
LGFE_M0: { FX_MRM(1); H_UNARY_E_G(B, FX_INC_B, 2, 5, 0) }
LGFE_M1: { FX_MRM(1); H_UNARY_E_G(B, FX_DEC_B, 2, 5, 0) }
LGFE_R0: { FX_MRM(1); H_UNARY_E_G(B, FX_INC_B, 2, 5, 1) }
LGFE_R1: { FX_MRM(1); H_UNARY_E_G(B, FX_DEC_B, 2, 5, 1) }
L_GFAULT:
	FX_BAIL(FXW_FAULT);
L_GRP5_Ew:
	{
		FX_MRM(1);
		switch ((m >> 3) & 7) {
		case 0:
			H_UNARY_E(W, FX_INC_W, 2, 5)
		case 1:
			H_UNARY_E(W, FX_DEC_W, 2, 5)
		case 2:		/* CALL Ew */
			{
				UINT32 nsp, nip, rip;
				UINT32 c = 7;
				UINT8 *hp;
				if (m >= 0xc0) {
					FX_PUSHW_RES(hp, nsp);
					FX_COMMIT();
					nip = FX_E_W(m);
				} else {
					UINT32 ea, lin;
					UINT8 *hs;
					FX_EA(m, q, ea, lin, 2);
					FX_PUSHW_RES(hp, nsp);
					FX_RES_R(hs, lin, 2);
					FX_COMMIT();
					nip = FX_LD_W(hs);
					c = 11;
				}
				FX_PREV_ESP();
				rip = FX_IP(q) & k16;
				FX_ST_W(hp, rip);
				FX_SP = (UINT16)nsp;
				FX_JUMP_ABS(nip, c);
			}
		case 3:		/* CALL far Ep */
			{
				UINT32 ea, lin, sp, ls, nip, ncs, rip;
				UINT8 *hp, *hs;
				if (m >= 0xc0) FX_BAIL(FXW_FAULT);
				FX_EA(m, q, ea, lin, 4);
				sp = FX_SP;
				if (sp < 4) FX_BAIL(FXW_LIMIT);
				ls = FX_SSBASE + sp - 4;
				FX_RES_R_RANGE(hs, lin, 4);
				FX_RES_W_RANGE(hp, ls, 4);
				FX_COMMIT();
				nip = FX_LD_W(hs);
				ncs = FX_LD_W(hs + 2);
				rip = FX_IP(q) & k16;
				FX_ST_W(hp + 2, S->cpu_regs.sreg[CPU_CS_INDEX]);
				FX_ST_W(hp, rip);
				FX_SP = (UINT16)(sp - 4);
				FX_LOADSEG(CPU_CS_INDEX, ncs, 1);
				FX_JUMP_FAR(nip, 16);
			}
		case 4:		/* JMP Ew */
			{
				UINT32 nip;
				if (m >= 0xc0) {
					FX_COMMIT();
					nip = FX_E_W(m);
					FX_JUMP_ABS(nip, 7);
				} else {
					UINT32 ea, lin;
					UINT8 *hs;
					FX_EA(m, q, ea, lin, 2);
					FX_RES_R(hs, lin, 2);
					FX_COMMIT();
					nip = FX_LD_W(hs);
					FX_JUMP_ABS(nip, 11);
				}
			}
		case 5:		/* JMP far Ep */
			{
				UINT32 ea, lin, nip, ncs;
				UINT8 *hs;
				if (m >= 0xc0) FX_BAIL(FXW_FAULT);
				FX_EA(m, q, ea, lin, 4);
				FX_RES_R_RANGE(hs, lin, 4);
				FX_COMMIT();
				nip = FX_LD_W(hs);
				ncs = FX_LD_W(hs + 2);
				FX_LOADSEG(CPU_CS_INDEX, ncs, 1);
				FX_JUMP_FAR(nip, 11);
			}
		case 6:		/* PUSH Ew */
			{
				UINT32 nsp, v;
				UINT8 *hp;
				if (m >= 0xc0) {
					FX_PUSHW_RES(hp, nsp);
					FX_COMMIT();
					v = FX_E_W(m);
					FX_ST_W(hp, v);
					FX_SP = (UINT16)nsp;
					FX_END(q, 2);
				} else {
					UINT32 ea, lin;
					UINT8 *hs;
					FX_EA(m, q, ea, lin, 2);
					FX_PUSHW_RES(hp, nsp);
					FX_RES_R(hs, lin, 2);
					FX_COMMIT();
					v = FX_LD_W(hs);
					FX_ST_W(hp, v);
					FX_SP = (UINT16)nsp;
					FX_END(q, 5);
				}
			}
		default:
			FX_BAIL(FXW_FAULT);
		}
	}

	/* ---- 0F xx, 16-bit operands --------------------------------------------------------------- */
L0F_JO:   H_JCC16(CC_O)
L0F_JNO:  H_JCC16(CC_NO)
L0F_JC:   H_JCC16(CC_C)
L0F_JNC:  H_JCC16(CC_NC)
L0F_JZ:   H_JCC16(CC_Z)
L0F_JNZ:  H_JCC16(CC_NZ)
L0F_JNA:  H_JCC16(CC_NA)
L0F_JA:   H_JCC16(CC_A)
L0F_JS:   H_JCC16(CC_S)
L0F_JNS:  H_JCC16(CC_NS)
L0F_JP:   H_JCC16(CC_P)
L0F_JNP:  H_JCC16(CC_NP)
L0F_JL:   H_JCC16(CC_L)
L0F_JNL:  H_JCC16(CC_NL)
L0F_JLE:  H_JCC16(CC_LE)
L0F_JNLE: H_JCC16(CC_NLE)
L0F_SETO:   H_SETCC(CC_O)
L0F_SETNO:  H_SETCC(CC_NO)
L0F_SETC:   H_SETCC(CC_C)
L0F_SETNC:  H_SETCC(CC_NC)
L0F_SETZ:   H_SETCC(CC_Z)
L0F_SETNZ:  H_SETCC(CC_NZ)
L0F_SETNA:  H_SETCC(CC_NA)
L0F_SETA:   H_SETCC(CC_A)
L0F_SETS:   H_SETCC(CC_S)
L0F_SETNS:  H_SETCC(CC_NS)
L0F_SETP:   H_SETCC(CC_P)
L0F_SETNP:  H_SETCC(CC_NP)
L0F_SETL:   H_SETCC(CC_L)
L0F_SETNL:  H_SETCC(CC_NL)
L0F_SETLE:  H_SETCC(CC_LE)
L0F_SETNLE: H_SETCC(CC_NLE)
L0F_PUSH_FS: H_PUSH_SEG(CPU_FS_INDEX, 2)
L0F_POP_FS:  H_POP_SEG(CPU_FS_INDEX, 2)
L0F_PUSH_GS: H_PUSH_SEG(CPU_GS_INDEX, 2)
L0F_POP_GS:  H_POP_SEG(CPU_GS_INDEX, 2)
L0F_SHLD_EwGwIb: H_SHXD(W, WORD_SHLD, 2, 1)
L0F_SHLD_EwGwCL: H_SHXD(W, WORD_SHLD, 2, 0)
L0F_SHRD_EwGwIb: H_SHXD(W, WORD_SHRD, 2, 1)
L0F_SHRD_EwGwCL: H_SHXD(W, WORD_SHRD, 2, 0)
L0F_IMUL_GwEw:
	{
		FX_MRM(2);
		SINT32 res;
		SINT16 src, dst;
		UINT32 c = 21;
		if (m >= 0xc0) {
			FX_COMMIT();
			src = (SINT16)FX_E_W(m);
		} else {
			UINT32 ea, lin;
			UINT8 *hp;
			FX_EA(m, q, ea, lin, 2);
			FX_RES_R(hp, lin, 2);
			FX_COMMIT();
			src = (SINT16)FX_LD_W(hp);
			c = 27;
		}
		dst = (SINT16)FX_G_W(m);
		WORD_IMUL(res, dst, src);
		FX_G_W(m) = (UINT16)res;
		FX_END(q, c);
	}
L0F_LFS: H_LXS(CPU_FS_INDEX, 2)
L0F_LGS: H_LXS(CPU_GS_INDEX, 2)
L0F_MOVZX_GwEb: H_MOVX(W, B, 2, FX_CONV_ZX)
L0F_MOVZX_GwEw: H_MOVX(W, W, 2, FX_CONV_ZX)
L0F_MOVSX_GwEb: H_MOVX(W, B, 2, FX_CONV_SXB)
L0F_MOVSX_GwEw: H_MOVX(W, W, 2, FX_CONV_ZX)

	/* ---- operand size prefix: 32-bit operands -------------------------------------------------- */
L66_INC_Rd:
	{
		UINT32 i = op & 7;
		UINT32 v;
		FX_COMMIT();
		v = R32(i);
		DWORD_INC(v);
		R32(i) = v;
		FX_END(pc + 1, 2);
	}
L66_DEC_Rd:
	{
		UINT32 i = op & 7;
		UINT32 v;
		FX_COMMIT();
		v = R32(i);
		DWORD_DEC(v);
		R32(i) = v;
		FX_END(pc + 1, 2);
	}
L66_PUSH_Rd:
	{
		UINT32 nsp, v;
		UINT8 *hp;
		FX_PUSHD_RES(hp, nsp);
		FX_COMMIT();
		v = R32(op & 7);
		FX_ST_D(hp, v);
		FX_SP = (UINT16)nsp;
		FX_END(pc + 1, 3);
	}
L66_POP_Rd:
	{
		UINT32 sp, v;
		UINT8 *hp;
		FX_POPD_RES(hp, sp);
		FX_COMMIT();
		v = FX_LD_D(hp);
		FX_SP = (UINT16)(sp + 4);
		R32(op & 7) = v;	/* POP ESP: the value read */
		FX_END(pc + 1, 5);
	}
L66_PUSH_Id:
	{
		UINT32 nsp, v;
		UINT8 *hp;
		FX_PUSHD_RES(hp, nsp);
		FX_COMMIT();
		v = FX_IMM_D(pc + 1);
		FX_ST_D(hp, v);
		FX_SP = (UINT16)nsp;
		FX_END(pc + 5, 3);
	}
L66_PUSH_Ib:
	{
		UINT32 nsp, v;
		UINT8 *hp;
		FX_PUSHD_RES(hp, nsp);
		FX_COMMIT();
		v = FX_IMMS_D(pc + 1);
		FX_ST_D(hp, v);
		FX_SP = (UINT16)nsp;
		FX_END(pc + 2, 3);
	}
L66_GRP1_EdId: H_GRP1(D, 1, FX_IMM_D, 4)
L66_GRP1_EdIb: H_GRP1(D, 1, FX_IMMS_D, 1)
L66_TEST_EdGd: H_E_G_NS(AND, D, 1, 2, 7)
L66_XCHG_EdGd: H_XCHG_E_G(D, 1)
L66_MOV_EdGd: H_MOV_E_G(D, 1, FX_EA)
L66_MOV_GdEd: H_MOV_G_E(D, 1, FX_EA)
L66_LEA_Gd:
	{
		FX_MRM(1);
		UINT32 ea;
		if (m >= 0xc0) FX_BAIL(FXW_FAULT);
		FX_EA_OFF(m, q, ea);
		FX_COMMIT();
		FX_G_D(m) = ea;
		FX_END(q, 2);
	}
L66_XCHG_EAXRd:
	{
		UINT32 i = op & 7;
		UINT32 a;
		FX_COMMIT();
		a = R32(CPU_EAX_INDEX);
		R32(CPU_EAX_INDEX) = R32(i);
		R32(i) = a;
		FX_END(pc + 1, 3);
	}
L66_CWDE:
	FX_COMMIT();
	R32(CPU_EAX_INDEX) = (UINT32)(SINT32)(SINT16)R16(CPU_EAX_INDEX);
	FX_END(pc + 1, 2);
L66_CDQ:
	FX_COMMIT();
	R32(CPU_EDX_INDEX) = (R32(CPU_EAX_INDEX) & 0x80000000) ? 0xffffffff : 0;
	FX_END(pc + 1, 2);
L66_MOV_EAXOd:
	{
		UINT32 off = FX_LD_W(pc + 1);
		UINT32 lin;
		UINT8 *hp;
		if (FX_UNLIKELY(FX_EDGE(off, 4))) FX_BAIL(FXW_LIMIT);
		lin = FX_SEGBASE(FX_DSFIX()) + off;
		FX_RES_R(hp, lin, 4);
		FX_COMMIT();
		R32(CPU_EAX_INDEX) = FX_LD_D(hp);
		FX_END(pc + 3, 5);
	}
L66_MOV_OdEAX:
	{
		UINT32 off = FX_LD_W(pc + 1);
		UINT32 lin, v;
		UINT8 *hp;
		if (FX_UNLIKELY(FX_EDGE(off, 4))) FX_BAIL(FXW_LIMIT);
		lin = FX_SEGBASE(FX_DSFIX()) + off;
		FX_RES_W(hp, lin, 4);
		FX_COMMIT();
		v = R32(CPU_EAX_INDEX);
		FX_ST_D(hp, v);
		FX_END(pc + 3, 3);
	}
L66_MOVSD: H_MOVS(D)
L66_CMPSD: H_CMPS(D)
L66_TEST_EAXId: H_A_I_NS(AND, D, 3)
L66_STOSD: H_STOS(D)
L66_LODSD: H_LODS(D)
L66_SCASD: H_SCAS(D)
L66_MOV_RdId:
	FX_COMMIT();
	R32(op & 7) = FX_IMM_D(pc + 1);
	FX_END(pc + 5, 2);
L66_GRP2_EdIb: H_GRP2_N(D, DWORD, 1, 1)
L66_GRP2_Ed1:  H_GRP2_1(D, DWORD, 1)
L66_GRP2_EdCL: H_GRP2_N(D, DWORD, 1, 0)
L66_MOV_EdId: H_MOV_E_I(D, 1)
L66_GRP3_Ed:
	{
		FX_MRM(1);
		switch ((m >> 3) & 7) {
		case 0:
		case 1:		/* TEST Ed,Id */
			{
				UINT32 d, s;
				if (m >= 0xc0) {
					FX_COMMIT();
					d = FX_E_D(m);
					s = FX_IMM_D(q);
					DWORD_AND(d, s);
					FX_END(q + 4, 2);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 4);
					FX_RES_R(hp, lin, 4);
					FX_COMMIT();
					d = FX_LD_D(hp);
					s = FX_IMM_D(q);
					DWORD_AND(d, s);
					FX_END(q + 4, 6);
				}
			}
		case 2:		/* NOT */
			H_UNARY_E(D, FX_NOT_D, 2, 5)
		case 3:		/* NEG */
			H_UNARY_E(D, FX_NEGX_D, 2, 7)
		case 4:		/* MUL EAX */
			{
				UINT32 res, src, dst;
				UINT32 c = 21;
				if (m >= 0xc0) {
					FX_COMMIT();
					src = FX_E_D(m);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 4);
					FX_RES_R(hp, lin, 4);
					FX_COMMIT();
					src = FX_LD_D(hp);
					c = 24;
				}
				dst = R32(CPU_EAX_INDEX);
				DWORD_MUL(res, dst, src);
				R32(CPU_EAX_INDEX) = res;
				R32(CPU_EDX_INDEX) = CPU_OV;
				FX_END(q, c);
			}
		case 5:		/* IMUL EAX */
			{
				SINT64 res;
				SINT32 src, dst;
				UINT32 c = 21;
				if (m >= 0xc0) {
					FX_COMMIT();
					src = (SINT32)FX_E_D(m);
				} else {
					UINT32 ea, lin;
					UINT8 *hp;
					FX_EA(m, q, ea, lin, 4);
					FX_RES_R(hp, lin, 4);
					FX_COMMIT();
					src = (SINT32)FX_LD_D(hp);
					c = 24;
				}
				dst = (SINT32)R32(CPU_EAX_INDEX);
				DWORD_IMUL(res, dst, src);
				R32(CPU_EAX_INDEX) = (UINT32)res;
				R32(CPU_EDX_INDEX) = (UINT32)(res >> 32);
				FX_END(q, c);
			}
		default:	/* DIV / IDIV EAX: 64-bit division, generic */
			FX_BAIL(FXW_UNSUP);
		}
	}
L66_GRP5_Ed:
	{
		FX_MRM(1);
		switch ((m >> 3) & 7) {
		case 0:
			H_UNARY_E(D, DWORD_INC, 2, 5)
		case 1:
			H_UNARY_E(D, DWORD_DEC, 2, 5)
		case 6:		/* PUSH Ed */
			{
				UINT32 nsp, v;
				UINT8 *hp;
				if (m >= 0xc0) {
					FX_PUSHD_RES(hp, nsp);
					FX_COMMIT();
					v = FX_E_D(m);
					FX_ST_D(hp, v);
					FX_SP = (UINT16)nsp;
					FX_END(q, 2);
				} else {
					UINT32 ea, lin;
					UINT8 *hs;
					FX_EA(m, q, ea, lin, 4);
					FX_PUSHD_RES(hp, nsp);
					FX_RES_R(hs, lin, 4);
					FX_COMMIT();
					v = FX_LD_D(hs);
					FX_ST_D(hp, v);
					FX_SP = (UINT16)nsp;
					FX_END(q, 5);
				}
			}
		default:
			FX_BAIL(FXW_UNSUP);
		}
	}
L660F_SHLD_EdGdIb: H_SHXD(D, DWORD_SHLD, 2, 1)
L660F_SHLD_EdGdCL: H_SHXD(D, DWORD_SHLD, 2, 0)
L660F_SHRD_EdGdIb: H_SHXD(D, DWORD_SHRD, 2, 1)
L660F_SHRD_EdGdCL: H_SHXD(D, DWORD_SHRD, 2, 0)
L660F_IMUL_GdEd:
	{
		FX_MRM(2);
		SINT64 res;
		SINT32 src, dst;
		UINT32 c = 21;
		if (m >= 0xc0) {
			FX_COMMIT();
			src = (SINT32)FX_E_D(m);
		} else {
			UINT32 ea, lin;
			UINT8 *hp;
			FX_EA(m, q, ea, lin, 4);
			FX_RES_R(hp, lin, 4);
			FX_COMMIT();
			src = (SINT32)FX_LD_D(hp);
			c = 27;
		}
		dst = (SINT32)FX_G_D(m);
		DWORD_IMUL(res, dst, src);
		FX_G_D(m) = (UINT32)res;
		FX_END(q, c);
	}
L660F_MOVZX_GdEb: H_MOVX(D, B, 2, FX_CONV_ZX)
L660F_MOVZX_GdEw: H_MOVX(D, W, 2, FX_CONV_ZX)
L660F_MOVSX_GdEb: H_MOVX(D, B, 2, FX_CONV_SXB)
L660F_MOVSX_GdEw: H_MOVX(D, W, 2, FX_CONV_SXW)
}

/* ---- entry ------------------------------------------------------------------------------------------ */

#undef	CPU_STATSAVE
#define	CPU_STATSAVE	i386core.s
#undef	szpcflag
#define	szpcflag	iflags

#if defined(NP2_HOSTSIM)
/* the word flag computations of this file against the macros of ia32.mcr (szpflag_w[]) */
static void
fx_selftest(void)
{
	static const UINT16 val[] = { 0, 1, 2, 3, 0x0f, 0x10, 0x7f, 0x80, 0x81, 0xfe, 0xff, 0x100, 0x101,
	    0x0fff, 0x1000, 0x1234, 0x7ffe, 0x7fff, 0x8000, 0x8001, 0xa5a5, 0xfffe, 0xffff };
	UINT8 fl0 = CPU_FLAGL;
	UINT32 ov0 = CPU_OV;
	UINT32 i, j, c, k, n = 0;

	for (i = 0; i < 0x10000; i++) {
		if (((UINT8)FX_SZP16(i)) != szpflag_w[i]) {
			fprintf(stderr, "fastexec selftest: SZP16(%04x)\n", (unsigned)i);
			abort();
		}
	}
	for (i = 0; i < NELEMENTS(val); i++) {
		for (j = 0; j < NELEMENTS(val); j++) {
			for (c = 0; c < 2; c++) {
				for (k = 0; k < 11; k++) {
					UINT32 d = val[i], s = val[j];
					UINT32 r1 = 0, r2 = 0, o1, o2;
					UINT8 f1, f2;

					CPU_FLAGL = (UINT8)(c | 0x54);
					CPU_OV = 0x1234;
					switch (k) {
					case 0: WORD_ADD(r1, d, s); break;
					case 1: WORD_ADC(r1, d, s); break;
					case 2: WORD_SUB(r1, d, s); break;
					case 3: WORD_SBB(r1, d, s); break;
					case 4: r1 = d; WORD_AND(r1, s); break;
					case 5: r1 = d; WORD_OR(r1, s); break;
					case 6: r1 = d; WORD_XOR(r1, s); break;
					case 7: WORD_NEG(r1, s); break;
					case 8: r1 = d; WORD_INC(r1); break;
					case 9: r1 = d; WORD_DEC(r1); break;
					default: r1 = d; break;
					}
					f1 = CPU_FLAGL;
					o1 = CPU_OV;
					CPU_FLAGL = (UINT8)(c | 0x54);
					CPU_OV = 0x1234;
					switch (k) {
					case 0: FXOP_ADD_W(r2, d, s); break;
					case 1: FXOP_ADC_W(r2, d, s); break;
					case 2: FXOP_SUB_W(r2, d, s); break;
					case 3: FXOP_SBB_W(r2, d, s); break;
					case 4: FXOP_AND_W(r2, d, s); break;
					case 5: FXOP_OR_W(r2, d, s); break;
					case 6: FXOP_XOR_W(r2, d, s); break;
					case 7: FX_NEG_W(r2, s); break;
					case 8: r2 = d; FX_INC_W(r2); break;
					case 9: r2 = d; FX_DEC_W(r2); break;
					default: r2 = d; break;
					}
					f2 = CPU_FLAGL;
					o2 = CPU_OV;
					if ((UINT16)r1 != (UINT16)r2 || f1 != f2 || (o1 != 0) != (o2 != 0) || o1 != o2) {
						fprintf(stderr, "fastexec selftest: op %u d=%04x s=%04x c=%u: "
						    "%04x/%02x/%x != %04x/%02x/%x\n", (unsigned)k, (unsigned)d,
						    (unsigned)s, (unsigned)c, (unsigned)r1, f1, (unsigned)o1,
						    (unsigned)r2, f2, (unsigned)o2);
						abort();
					}
					n++;
				}
			}
		}
	}
	CPU_FLAGL = fl0;
	CPU_OV = ov0;
}
#endif

/* May the fast path run from the current state? (see "Rules of the fast path") */
static int
fx_enter_ok(void)
{
	I386STAT *S = &i386core.s;
	const descriptor_t *sd;
	const UINT32 *t;
	UINT32 vm, x;

	if (S->cpu_stat.protected_mode && !S->cpu_stat.vm86) {
		return -1;		/* protected mode proper: not ours, not counted */
	}
#if defined(NP2_HOSTSIM)
	{
		static int tested;

		if (!tested) {
			tested = 1;
			fx_selftest();
		}
	}
#endif
	if (S->cpu_inst_default.op_32 | S->cpu_inst_default.as_32 | S->cpu_stat.trap | S->cpu_stat.ss_32) {
		return 0;
	}
	if ((S->cpu_regs.eflags.d & T_FLAG) || S->cpu_regs.eip.d > 0xffff) {
		return 0;
	}
#if defined(SUPPORT_CPU_DEBUGREG)
	if (S->cpu_stat.bp | S->cpu_stat.bp_ev) {
		return 0;
	}
#endif
#if defined(IA32_SUPPORT_DEBUG_REGISTER)
	if (CPU_DR7 & 0xff) {
		return 0;
	}
#endif
	if (insttable_1byte[0][0xbc] != MOV_SPIw) {
		return 0;		/* option "MOV SP delays interrupts" */
	}
	vm = S->cpu_stat.vm86 ? 1 : 0;
	if (FX_UNLIKELY(!fx_segtmpl_ok[vm])) {
		if (!fx_build_segtmpl(vm)) {
			return 0;
		}
	}
	t = &fx_segtmpl[vm][0][0];

	/* CS and SS: descriptor caches as load_segreg() makes them */
	sd = &S->cpu_stat.sreg[CPU_CS_INDEX];
	x = (sd->u.seg.limit ^ 0xffff) | (FXD_WORD(sd, 3) ^ t[3]) | (FXD_WORD(sd, 4) ^ t[4]) | (FXD_WORD(sd, 5) ^ t[5]);
	sd = &S->cpu_stat.sreg[CPU_SS_INDEX];
	x |= (sd->u.seg.limit ^ 0xffff) | (FXD_WORD(sd, 3) ^ t[0]) | (FXD_WORD(sd, 4) ^ t[1]) | (FXD_WORD(sd, 5) ^ t[2]);
	if (vm) {
		/* V86 mode: the generic memory access checks validity, access rights and limit of every
		 * segment; real mode checks nothing */
		static const UINT8 dseg[4] = { CPU_ES_INDEX, CPU_DS_INDEX, CPU_FS_INDEX, CPU_GS_INDEX };
		int i;

		for (i = 0; i < 4; i++) {
			sd = &S->cpu_stat.sreg[dseg[i]];
			x |= (sd->u.seg.limit ^ 0xffff) | (FXD_WORD(sd, 3) ^ t[0]) | (FXD_WORD(sd, 4) ^ t[1])
			    | (FXD_WORD(sd, 5) ^ t[2]);
		}
	}
	if (x) {
		return 0;
	}
	fx_tab.segt = t;

	/* the ftlb belongs to one translation context */
	if (FX_UNLIKELY(!fx_ctx_valid || fx_ctx_paging != S->cpu_stat.paging)) {
		fastexec_flush();
		fx_ctx_paging = S->cpu_stat.paging;
		fx_ctx_valid = 1;
	}
	return 1;
}

void
fastexec_run(void)
{
	int r = fx_enter_ok();

	if (r > 0) {
#if defined(NP2_HOSTSIM)
		fastexec_stat_enter++;
#endif
		fx_loop();
		return;
	}
#if defined(NP2_HOSTSIM)
	if (r == 0) {
		fastexec_stat_bail++;
		fastexec_stat_bailwhy[FXW_ENTRY]++;
	}
#endif
}

#if defined(NP2_HOSTSIM)
/* One instruction through fx_loop() (FX_SINGLE() leaves the loop at every instruction end). See fastexec.h
 * for what this entry cannot show. It does not start a time slice: the caller does IDLESKIP_SLICE() when
 * it compares with exec_1step() / exec_allstep(), which do. */
int
fastexec_test_step(void)
{
	unsigned long long n = fastexec_stat_exec;

	if (fx_enter_ok() <= 0) {
		return 0;
	}
	fx_single = 1;
	fx_loop();
	fx_single = 0;
	return fastexec_stat_exec != n;
}
#endif
