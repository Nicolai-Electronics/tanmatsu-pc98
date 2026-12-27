/*
 * Tanmatsu port: exact idle-loop fast-forward for the IA-32 interpreter. See idleskip.c.
 */

#ifndef IA32_CPU_IDLESKIP_H__
#define IA32_CPU_IDLESKIP_H__

#ifdef __cplusplus
extern "C" {
#endif

extern int np2_idleskip_enable;            /* runtime switch, default 1 */
extern UINT8 np2_idleskip_armed;           /* a candidate loop is armed and only its pure body ran since */
extern UINT32 np2_idleskip_slice;          /* counts entries of exec_allstep(); ages the negative cache */
#define	IDLESKIP_NEG_SIZE	64
extern UINT32 np2_idleskip_neg[IDLESKIP_NEG_SIZE];	/* closing jumps (linear address) found not to qualify */
extern unsigned long np2_idleskip_skips;        /* fast-forwards applied */
extern unsigned long long np2_idleskip_iters;   /* loop iterations skipped */
extern unsigned long long np2_idleskip_insts;   /* guest instructions skipped (also added to np2prof_insts) */
#if defined(NP2_HOSTSIM)
extern int np2_idleskip_verify;            /* predict instead of skipping and check the prediction */
extern unsigned long np2_idleskip_verified;
extern unsigned long np2_idleskip_verify_fail;
#endif

void idleskip_backjump(void);
void idleskip_expire(void);

#define	IDLESKIP_NEG_LIFETIME	4096	/* slices after which rejected loops are examined again (power of 2) */

/* start of a time slice: exec_allstep() entry, and every exec_1step() (trap flag, DMA, debugger paths) */
#if defined(NP2_HOSTSIM)
void idleskip_verify_slice_end(void);
#define	IDLESKIP_SLICE() \
do { \
	idleskip_verify_slice_end(); \
	np2_idleskip_armed = 0; \
	if (!(++np2_idleskip_slice & (IDLESKIP_NEG_LIFETIME - 1))) { \
		idleskip_expire(); \
	} \
} while (/*CONSTCOND*/ 0)
#else
#define	IDLESKIP_SLICE() \
do { \
	np2_idleskip_armed = 0; \
	if (!(++np2_idleskip_slice & (IDLESKIP_NEG_LIFETIME - 1))) { \
		idleskip_expire(); \
	} \
} while (/*CONSTCOND*/ 0)
#endif

/* in a short jump handler, after JMPSHORT(): a short backward jump closes a loop */
#define	IDLESKIP_TAKEN() \
do { \
	if ((UINT32)(CPU_PREV_EIP - CPU_EIP) <= 64) { \
		const UINT32 idle_jump_ = CPU_STAT_CS_BASE + CPU_PREV_EIP; \
		if (np2_idleskip_neg[idle_jump_ & (IDLESKIP_NEG_SIZE - 1)] != idle_jump_) { \
			idleskip_backjump(); \
		} else { \
			np2_idleskip_armed = 0;	/* a loop known not to qualify (most loops of real code) */ \
		} \
	} \
} while (/*CONSTCOND*/ 0)

/* in a short conditional jump handler, not taken: the loop (if it was one) is left */
#define	IDLESKIP_NOTTAKEN() \
do { \
	np2_idleskip_armed = 0; \
} while (/*CONSTCOND*/ 0)

#ifdef __cplusplus
}
#endif

#endif	/* IA32_CPU_IDLESKIP_H__ */
