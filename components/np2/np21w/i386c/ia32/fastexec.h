/*
 * fastexec.h - fast interpreter path of the IA-32 core for 16-bit real-mode and virtual-8086 code
 * (Tanmatsu port). See fastexec.c.
 */

#ifndef IA32_CPU_FASTEXEC_H__
#define IA32_CPU_FASTEXEC_H__

#ifdef __cplusplus
extern "C" {
#endif

extern int np2_fastexec_enable;	/* runtime switch, default 1; 0 = generic interpreter only */

/* Execute instructions until CPU_REMCLOCK <= 0 or the next instruction is not one for the fast path;
 * returns at that instruction boundary with the complete CPU state in i386core. */
void fastexec_run(void);

/* drop all cached address translations */
void fastexec_flush(void);
/* drop the cached translation of the page of one linear address */
void fastexec_flush_page(UINT32 laddr);

/* Implemented in paging.c (they need the TLB internals). Both only look, they never walk the page
 * tables and change nothing.
 *
 * tlb_fastexec_probe: what the data TLB holds for the page of laddr, for user-mode data access:
 *   bit 0 readable, bit 1 writable (dirty bit set), bit 2 / bit 3: reads / writes of that page go straight
 *   to host memory at *host (page base); otherwise through the physical accessors at *ppage (page base).
 *   0 = the generic path would walk the page tables.
 * tlb_fastexec_probe_code: non-zero when the instruction TLB holds the page for user-mode code fetch;
 *   *ppage = physical page base. */
UINT32 tlb_fastexec_probe(UINT32 laddr, UINT32 *ppage, UINT8 **host);
UINT32 tlb_fastexec_probe_code(UINT32 laddr, UINT32 *ppage);

/* Debugging aid: a non-zero entry for the FIRST byte of an instruction (prefixes included) leaves every
 * instruction that starts with that byte to the generic interpreter. The table is sampled, not read per
 * instruction (no cost in the loop): changes take effect with fastexec_force_bail_sync(), and at the
 * latest at the first fastexec_run() after the next fastexec_flush(). */
extern UINT8 fastexec_force_bail[256];
void fastexec_force_bail_sync(void);

#if defined(NP2_HOSTSIM)
/* fuzzer: at most ONE instruction through the same code; 1 = executed, 0 = left to the generic
 * interpreter (nothing changed except, possibly, the code-fetch cache cpu_cf_lin / cpu_cf_bias, which is
 * refilled the way the generic fetch of that instruction's first byte refills it).
 * The loop is left after every instruction, so this entry does not exercise what happens from one
 * instruction to the next inside fastexec_run(): the direct dispatch, the code window kept across
 * instructions and runs, the refetch, the pending device write carried out at the next boundary, prefix
 * state, the clock running out, the second call of the idle-loop hook. A test of the fast path also has
 * to run instruction sequences through exec_allstep() with np2_fastexec_enable on and off (hostsim
 * --fastfuzz does both; tools/hostsim/fuzz compares the whole process). */
int fastexec_test_step(void);

extern unsigned long long fastexec_stat_exec;	/* instructions executed by the fast path */
extern unsigned long long fastexec_stat_bail;	/* real-mode / V86 instructions left to the generic interpreter */
extern unsigned long long fastexec_stat_bailop[2][256];	/* bail-outs by first opcode byte ([1]: second byte after 0F) */

/* why an instruction was left to the generic interpreter (index of fastexec_stat_bailwhy) */
enum {
	FXW_UNSUP = 0,		/* opcode / prefix combination without a fast handler */
	FXW_TLB,		/* data page not in the TLB with the needed permission (the generic path walks) */
	FXW_PAGECROSS,		/* data access crosses a 4 KB page */
	FXW_LIMIT,		/* offset at the 64 KB edge of the segment */
	FXW_CODEPAGE,		/* code page not fetchable through the code-fetch cache */
	FXW_CODEEDGE,		/* instruction bytes cross the page end or the 64 KB IP limit */
	FXW_DEVICE,		/* device memory in a form that needs plain RAM */
	FXW_FAULT,		/* the instruction raises an exception (#DE, #UD, ...) */
	FXW_SPECIAL,		/* BIOS hook NOP, write to 0x457, MOV SS, ... */
	FXW_ENTRY,		/* fast path not entered: segment state not canonical, EIP > 0xFFFF, ... */
	FXW_FORCED,		/* fastexec_force_bail[] */
	FXW_IDIOM,		/* first instruction of a native idiom (idiom.c): the generic handler has the hook */
	FXW_MAX
};
extern unsigned long long fastexec_stat_bailwhy[FXW_MAX];
extern unsigned long long fastexec_stat_bailwhyop[FXW_MAX][2][256];	/* the same, by reason and opcode */
extern unsigned long long fastexec_stat_enter;	/* fastexec_run() calls that entered the loop */
extern unsigned long long fastexec_stat_refill;	/* code window set-ups */
extern unsigned long long fastexec_stat_slow;	/* out-of-line memory operand resolutions */
extern unsigned long long fastexec_stat_dev;	/* device memory accesses */
#endif

#ifdef __cplusplus
}
#endif

#endif	/* !IA32_CPU_FASTEXEC_H__ */
