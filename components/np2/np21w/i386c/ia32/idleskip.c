/*
 * Tanmatsu port: exact idle-loop fast-forward.
 *
 * Software that waits for an interrupt often spins in a tiny loop that only reads memory, e.g. the vertical
 * sync wait of master.lib (used by the PC-98 Touhou games):
 *
 *     L:  mov ax, [vsync_count]
 *         cmp ax, [bp+6]
 *         jb  L
 *
 * At a high CPU clock multiplier such a loop is most of what the emulated CPU does, and interpreting it costs
 * the host as much as real work. This module advances the clock by whole iterations at once instead. The
 * result is bit-identical to interpreting every iteration:
 *
 * - A "slice" is one call of exec_allstep(): interrupts are delivered only between slices (pic_irq() in
 *   pccore_exec()), exceptions leave the slice by longjmp, events fire between slices, the DMA path uses
 *   exec_1step(). So inside a slice only the instructions themselves change the machine.
 * - The taken path of every short jump handler (Jcc rel8, JMP rel8) calls idleskip_backjump() for short
 *   backward jumps. The first call for a loop decodes its body [target, jump] with a strict whitelist: a
 *   straight line of instructions that can only read plain RAM and change general registers and flags (no
 *   memory write, stack, segment register, I/O or control flow), whose memory operands use only registers the
 *   body does not write and are served by the generic read path straight from host RAM (no handler, no wait
 *   clock, no fault, no page table access). Then the loop is "armed" with a snapshot of registers and clock.
 * - Armed is cleared at every slice start and by every short conditional jump that is not taken. After
 *   arming, execution continues at the loop head, runs the decoded straight line (which cannot modify its own
 *   code: it writes no memory) and reaches the closing jump. Taken: the hook is called again, exactly one
 *   iteration after the previous call. Not taken: armed is cleared. So "still armed, same loop" at a call
 *   proves that exactly one pure iteration ran since the previous call.
 * - If all general registers and flags are then identical to the snapshot, the loop is at a fixed point:
 *   every further iteration in this slice reads the same RAM (nothing can write it), computes the same values
 *   and costs the same c clocks (the measured difference of CPU_REMCLOCK). The hook is called after the
 *   jump's clock has been subtracted, i.e. at the instruction boundary; the interpreter leaves the slice at
 *   the first boundary with CPU_REMCLOCK <= 0. With R = CPU_REMCLOCK > 0 now, after k more iterations the same
 *   boundary has R - k*c, and every boundary in between has more. So for k = (R - 1) / c all those boundaries
 *   are > 0 and the interpreter would reach this very state with CPU_REMCLOCK = R - k*c: set it and return.
 *
 * Only real mode and virtual 8086 mode with 16-bit code are handled. The 0x90 opcode is NOT whitelisted: this
 * core uses it as a BIOS call hook.
 */

#include "compiler.h"
#include "cpu.h"
#include "ia32.mcr"
#include "idleskip.h"

#if defined(NP2_PROF_INSTS)
extern unsigned long np2prof_insts;
#endif

int np2_idleskip_enable = 1;
UINT8 np2_idleskip_armed;
UINT32 np2_idleskip_slice;
unsigned long np2_idleskip_skips;
unsigned long long np2_idleskip_iters;
unsigned long long np2_idleskip_insts;

typedef struct {
	UINT32	head;		/* linear address of the loop head */
	UINT32	jump;		/* linear address of the closing jump */
	SINT32	remclock;	/* CPU_REMCLOCK at the previous call */
	UINT32	ninst;		/* instructions per iteration */
	UINT32	reg[CPU_REG_NUM];
	UINT32	eflags;
	UINT32	ov;
} IDLECAND;

static IDLECAND cand;

/*
 * Loops found not to qualify: the linear address of the closing jump, direct mapped (0xffffffff: empty; a false
 * hit only means "do not skip"). IDLESKIP_TAKEN() checks it inline, so the hot loops of real code do not even
 * call idleskip_backjump(). The whole table is emptied every IDLESKIP_NEG_LIFETIME slices, so that other code
 * loaded at the same address, or a loop that was rejected for a passing reason (operand page not in the TLB
 * yet), is examined again.
 */
UINT32 np2_idleskip_neg[IDLESKIP_NEG_SIZE] = {
#define	N4_	0xffffffffU, 0xffffffffU, 0xffffffffU, 0xffffffffU
#define	N16_	N4_, N4_, N4_, N4_
	N16_, N16_, N16_, N16_
#undef N16_
#undef N4_
};

void
idleskip_expire(void)
{
	int i;

	for (i = 0; i < IDLESKIP_NEG_SIZE; i++) {
		np2_idleskip_neg[i] = 0xffffffffU;
	}
}

#define	IDLE_MAX_BODY	64	/* bytes from the loop head to the closing jump */

#if defined(NP2_HOSTSIM)
#include <stdio.h>
#include <stdlib.h>
int np2_idleskip_verify;
unsigned long np2_idleskip_verified;
unsigned long np2_idleskip_verify_fail;
static struct {
	SINT32	left;		/* iterations until the prediction is due, 0 = none pending */
	SINT32	remclock;	/* predicted CPU_REMCLOCK */
} idle_vfy;

static void
idle_verify_fail(const char *why)
{
	np2_idleskip_verify_fail++;
	fprintf(stderr, "idleskip verify FAILED: %s (head %08x jump %08x left %d predicted remclock %d actual %d)\n",
	    why, (unsigned)cand.head, (unsigned)cand.jump, (int)idle_vfy.left, (int)idle_vfy.remclock, (int)CPU_REMCLOCK);
	abort();
}
#endif

static int
idle_regs_equal(void)
{
	int i;

	for (i = 0; i < CPU_REG_NUM; i++) {
		if (cand.reg[i] != CPU_REGS_DWORD(i)) {
			return 0;
		}
	}
	return (cand.eflags == CPU_EFLAG) && (cand.ov == (UINT32)CPU_OV);
}

static void
idle_snapshot(void)
{
	int i;

	for (i = 0; i < CPU_REG_NUM; i++) {
		cand.reg[i] = CPU_REGS_DWORD(i);
	}
	cand.eflags = CPU_EFLAG;
	cand.ov = (UINT32)CPU_OV;
}

/*
 * A data read of 'len' bytes at seg:offset: would the generic path (cpu_vmemoryread_b/w) return bytes of host
 * RAM without any side effect? Mirrors cpu_vmemoryread_x (cpu_mem.mcr): real mode has no segment checks; in
 * virtual 8086 mode the descriptor cache must already be marked readable (else the generic path would mark
 * it now) and the access must be inside the limit of a segment that is not expand-down.
 */
static int
idle_operand_is_ram(int seg, UINT32 offset, UINT len)
{
	descriptor_t *sdp;
	UINT32 laddr;
	int ucrw;

	if (offset + len - 1 > 0xffff) {
		return 0;	/* would wrap or fault */
	}
	sdp = &CPU_STAT_SREG(seg);
	laddr = sdp->u.seg.segbase + offset;
	ucrw = CPU_PAGE_READ_DATA;
	if (CPU_STAT_PM) {
		if (!SEG_IS_VALID(sdp) || !(sdp->flag & CPU_DESC_FLAG_READABLE)) {
			return 0;
		}
		if (SEG_IS_DATA(sdp) && SEG_IS_EXPANDDOWN_DATA(sdp)) {
			return 0;
		}
		if (sdp->u.seg.limit < offset + len - 1) {
			return 0;
		}
		ucrw |= CPU_STAT_USER_MODE;
	}
	return cpu_lmemory_peek_ram(laddr, len, ucrw) != NULL;
}

enum {
	IDLE_REJECT = 0,	/* not an idle loop candidate */
	IDLE_OK
};

/*
 * Decode the loop body. 'p' points at the code bytes of the loop head; 'body' bytes of instructions are
 * followed by the two bytes of the closing short jump. All of it is readable host RAM.
 */
static int
idle_decode(const UINT8 *p, UINT body, UINT32 *ninst)
{
	/* 16-bit ModRM: which registers form the address (bit n = register index n) */
	static const UINT8 ea_regs[8] = {
		(1 << CPU_EBX_INDEX) | (1 << CPU_ESI_INDEX), (1 << CPU_EBX_INDEX) | (1 << CPU_EDI_INDEX),
		(1 << CPU_EBP_INDEX) | (1 << CPU_ESI_INDEX), (1 << CPU_EBP_INDEX) | (1 << CPU_EDI_INDEX),
		(1 << CPU_ESI_INDEX), (1 << CPU_EDI_INDEX), (1 << CPU_EBP_INDEX), (1 << CPU_EBX_INDEX)
	};
	UINT pos = 0;
	UINT32 n = 0;
	UINT written = 0;	/* general registers the body writes */
	UINT used = 0;		/* general registers its memory operands are addressed with */

	while (pos < body) {
		int seg = -1;
		UINT op, modrm, mod, reg, rm;
		UINT wide;		/* operand size: 1 = word */
		int has_modrm = 0;
		int mem_ok = 0;		/* a memory operand is allowed (it is only read) */
		int dst = -1;		/* general register written: -1 none, else index */
		UINT imm = 0;		/* immediate bytes after ModRM/displacement */
		UINT32 moffs = 0;
		int has_moffs = 0;

		op = p[pos++];
		switch (op) {	/* at most one segment override prefix */
		case 0x26: seg = CPU_ES_INDEX; break;
		case 0x2e: seg = CPU_CS_INDEX; break;
		case 0x36: seg = CPU_SS_INDEX; break;
		case 0x3e: seg = CPU_DS_INDEX; break;
		case 0x64: seg = CPU_FS_INDEX; break;
		case 0x65: seg = CPU_GS_INDEX; break;
		default: break;
		}
		if (seg >= 0) {
			if (pos >= body) {
				return IDLE_REJECT;
			}
			op = p[pos++];
		}
		wide = op & 1;

		if (op < 0x40 && (op & 7) < 6) {
			/* ADD OR ADC SBB AND SUB XOR CMP */
			int is_cmp = ((op & 0x38) == 0x38);
			switch (op & 7) {
			case 0: case 1:		/* Eb,Gb / Ev,Gv */
				has_modrm = 1;
				mem_ok = is_cmp;
				dst = is_cmp ? -1 : -2;		/* -2: the r/m register (mod 3 only) */
				break;
			case 2: case 3:		/* Gb,Eb / Gv,Ev */
				has_modrm = 1;
				mem_ok = 1;
				dst = is_cmp ? -1 : -3;		/* -3: the reg field */
				break;
			default:		/* AL,Ib / AX,Iw */
				imm = wide ? 2 : 1;
				dst = is_cmp ? -1 : CPU_EAX_INDEX;
				break;
			}
		} else if (op == 0x80 || op == 0x81 || op == 0x83) {
			has_modrm = 1;
			imm = (op == 0x81) ? 2 : 1;
			dst = -4;	/* decided by the /r field below */
		} else if (op == 0x84 || op == 0x85) {		/* TEST E,G */
			has_modrm = 1;
			mem_ok = 1;
		} else if (op == 0x8a || op == 0x8b) {		/* MOV G,E */
			has_modrm = 1;
			mem_ok = 1;
			dst = -3;
		} else if (op == 0xa0 || op == 0xa1) {		/* MOV AL/AX,moffs */
			has_moffs = 1;
			dst = CPU_EAX_INDEX;
		} else if (op == 0xa8 || op == 0xa9) {		/* TEST AL/AX,imm */
			imm = wide ? 2 : 1;
		} else if (op == 0xf6 || op == 0xf7) {		/* TEST E,imm (/0 only) */
			has_modrm = 1;
			mem_ok = 1;
			imm = wide ? 2 : 1;
			dst = -5;
		} else {
			return IDLE_REJECT;
		}

		if (has_modrm) {
			if (pos >= body) {
				return IDLE_REJECT;
			}
			modrm = p[pos++];
			mod = modrm >> 6;
			reg = (modrm >> 3) & 7;
			rm = modrm & 7;
			if (dst == -4) {		/* 80/81/83 */
				if (reg == 7) {
					mem_ok = 1;	/* CMP */
					dst = -1;
				} else {
					dst = -2;
				}
			} else if (dst == -5) {		/* F6/F7 */
				if (reg != 0) {
					return IDLE_REJECT;
				}
				dst = -1;
			}
			if (mod == 3) {
				if (dst == -2) {
					dst = wide ? (int)rm : (int)(rm & 3);
				}
			} else {
				UINT32 offset;
				UINT regs;

				if (!mem_ok || dst == -2) {
					return IDLE_REJECT;	/* would write memory */
				}
				regs = ea_regs[rm];
				offset = 0;
				if (mod == 0 && rm == 6) {
					if (pos + 2 > body) {
						return IDLE_REJECT;
					}
					offset = p[pos] | ((UINT32)p[pos + 1] << 8);
					pos += 2;
					regs = 0;
					if (seg < 0) {
						seg = CPU_DS_INDEX;
					}
				} else {
					if (mod == 1) {
						if (pos + 1 > body) {
							return IDLE_REJECT;
						}
						offset = (UINT32)(SINT32)(SINT8)p[pos];
						pos += 1;
					} else if (mod == 2) {
						if (pos + 2 > body) {
							return IDLE_REJECT;
						}
						offset = p[pos] | ((UINT32)p[pos + 1] << 8);
						pos += 2;
					}
					if (regs & (1 << CPU_EBX_INDEX)) offset += CPU_BX;
					if (regs & (1 << CPU_EBP_INDEX)) offset += CPU_BP;
					if (regs & (1 << CPU_ESI_INDEX)) offset += CPU_SI;
					if (regs & (1 << CPU_EDI_INDEX)) offset += CPU_DI;
					offset &= 0xffff;
					if (seg < 0) {
						seg = (regs & (1 << CPU_EBP_INDEX)) ? CPU_SS_INDEX : CPU_DS_INDEX;
					}
				}
				used |= regs;
				if (!idle_operand_is_ram(seg, offset, wide ? 2 : 1)) {
					return IDLE_REJECT;
				}
			}
			if (dst == -3) {
				dst = wide ? (int)reg : (int)(reg & 3);
			}
		} else if (has_moffs) {
			if (pos + 2 > body) {
				return IDLE_REJECT;
			}
			moffs = p[pos] | ((UINT32)p[pos + 1] << 8);
			pos += 2;
			if (!idle_operand_is_ram((seg < 0) ? CPU_DS_INDEX : seg, moffs, wide ? 2 : 1)) {
				return IDLE_REJECT;
			}
		}
		pos += imm;
		if (pos > body) {
			return IDLE_REJECT;
		}
		if (dst >= 0) {
			if (dst == CPU_ESP_INDEX) {
				return IDLE_REJECT;	/* leave the stack pointer alone */
			}
			written |= 1U << dst;
		}
		n++;
	}
	if (pos != body) {
		return IDLE_REJECT;
	}
	/* the closing jump: an unprefixed short jump back to the loop head */
	if (!((p[body] & 0xf0) == 0x70 || p[body] == 0xeb)) {
		return IDLE_REJECT;
	}
	if ((SINT32)(SINT8)p[body + 1] != -(SINT32)(body + 2)) {
		return IDLE_REJECT;
	}
	if (used & written) {
		return IDLE_REJECT;	/* an operand address could change inside or between iterations */
	}
	*ninst = n + 1;
	return IDLE_OK;
}

void
idleskip_backjump(void)
{
	UINT32 head, jump, body;
	SINT32 rem, c, k;
	UINT32 n;
	UINT idx;

	if (!np2_idleskip_enable) {
		return;
	}
	jump = CPU_STAT_CS_BASE + CPU_PREV_EIP;
	idx = jump & (IDLESKIP_NEG_SIZE - 1);
	if (np2_idleskip_neg[idx] == jump) {	/* for callers that do not use IDLESKIP_TAKEN() */
		np2_idleskip_armed = 0;
		return;
	}
	head = CPU_STAT_CS_BASE + CPU_EIP;
	rem = CPU_REMCLOCK;

	if (np2_idleskip_armed && cand.jump == jump && cand.head == head) {
		/* exactly one pure iteration since the previous call */
		c = cand.remclock - rem;
#if defined(NP2_HOSTSIM)
		if (idle_vfy.left > 0) {
			if (!idle_regs_equal()) {
				idle_verify_fail("registers changed");
			}
			if (--idle_vfy.left == 0) {
				if (rem != idle_vfy.remclock) {
					idle_verify_fail("clock differs");
				}
				np2_idleskip_verified++;
			}
			cand.remclock = rem;
			return;
		}
#endif
		if (c > 0 && idle_regs_equal()) {
			if (rem > c) {
				k = (rem - 1) / c;
#if defined(NP2_HOSTSIM)
				if (np2_idleskip_verify) {
					idle_vfy.left = k;
					idle_vfy.remclock = rem - k * c;
					cand.remclock = rem;
					return;
				}
#endif
				rem -= k * c;
				CPU_REMCLOCK = rem;
				np2_idleskip_skips++;
				np2_idleskip_iters += (UINT32)k;
				np2_idleskip_insts += (unsigned long long)(UINT32)k * cand.ninst;
#if defined(NP2_PROF_INSTS)
				np2prof_insts += (unsigned long)((UINT32)k * cand.ninst);
#endif
			}
			cand.remclock = rem;
			return;
		}
		/* pure, but not (yet) a fixed point */
		idle_snapshot();
		cand.remclock = rem;
		return;
	}

#if defined(NP2_HOSTSIM)
	if (idle_vfy.left > 0) {
		idle_verify_fail("another loop closed while a prediction was pending");
	}
#endif
	/* a new candidate */
	np2_idleskip_armed = 0;
	if (rem <= 0) {
		return;
	}
	body = jump - head;
	if ((CPU_STAT_PM && !CPU_STAT_VM86)
	 || CPU_STATSAVE.cpu_inst_default.op_32 || CPU_STATSAVE.cpu_inst_default.as_32
	 || body > IDLE_MAX_BODY
	 || (head & ~(UINT32)0xfff) != cpu_cf_lin
	 || ((jump + 1) & ~(UINT32)0xfff) != cpu_cf_lin
	 || idle_decode((const UINT8 *)(cpu_cf_bias + head), body, &n) != IDLE_OK) {
		np2_idleskip_neg[idx] = jump;
		return;
	}
	cand.head = head;
	cand.jump = jump;
	cand.ninst = n;
	cand.remclock = rem;
	idle_snapshot();
	np2_idleskip_armed = 1;
}

#if defined(NP2_HOSTSIM)
/* called by the harness when a slice ends, so that a pending prediction that never came due is an error */
void
idleskip_verify_slice_end(void)
{
	if (idle_vfy.left > 0) {
		idle_verify_fail("the slice ended before the predicted iterations ran");
	}
}
#endif
