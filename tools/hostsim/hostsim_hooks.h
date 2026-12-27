/*
 * hostsim_hooks.h - instruction boundary hook of the host harness (tools/hostsim).
 *
 * Force-included (after port/compiler.h) into every source file of the host build; the device build
 * never sees it. The CPU interpreter calls HOSTSIM_STEP() once at every instruction boundary, inside
 * "#if defined(NP2_HOSTSIM)":
 *
 *     np21w/i386c/ia32/cpu.c  exec_allstep()  top of the instruction loop
 *     np21w/i386c/ia32/cpu.c  exec_1step()    first statement
 *
 * Contract for an interpreter that is compared with another one (see README.md, "trace mode"):
 *  - HOSTSIM_STEP() is executed exactly once before each instruction is fetched, also when a REP string
 *    instruction that ran out of clock is entered again, and when an instruction is entered again after a
 *    fault.
 *  - At that point the architectural state in i386core (CPU_EIP, the general registers, the segment
 *    registers, CPU_EFLAG / CPU_OV) is up to date. An interpreter that keeps registers, EIP or lazily
 *    evaluated flags elsewhere has to write them back first when hostsim_step_flags is non-zero.
 *
 * Cost when nothing is enabled: one 64-bit increment and one predictable branch per instruction.
 */
#pragma once

#if defined(NP2_HOSTSIM)

#ifdef __cplusplus
extern "C" {
#endif

/* what hostsim_step() has to do; 0 = nothing (the usual case: the call is skipped) */
enum {
    HOSTSIM_STEP_TRACE  = 1 << 0, /* fold the registers into the trace hash, print dump lines */
    HOSTSIM_STEP_OPHIST = 1 << 1, /* decode the instruction for the opcode histogram */
    HOSTSIM_STEP_MODES  = 1 << 2, /* count instructions per CPU mode (--stats-every) */
    HOSTSIM_STEP_PCHIST = 1 << 3, /* count the interpreted instructions per linear address (--pchist); leaves the idioms on */
};

extern unsigned int       hostsim_step_flags;
extern unsigned long long hostsim_steps; /* instruction boundaries since power-on = index of the next one */

void hostsim_step(void);

#ifdef __cplusplus
}
#endif

#define HOSTSIM_STEP()                                                                                                 \
    do {                                                                                                               \
        if (__builtin_expect(hostsim_step_flags != 0, 0)) hostsim_step();                                              \
        hostsim_steps++;                                                                                               \
    } while (0)

/* port/compiler.h maps CopyMemory() to memcpy(). sound/sound.c streamnext() uses it to move the rest of
 * the sound stream buffer down over its start: overlapping ranges. That works with the forward copying
 * memcpy of the device's C library and is undefined with glibc. The host build uses memmove(), which
 * does what the device does. */
#undef CopyMemory
#define CopyMemory(d, s, n) memmove((d), (s), (n))

#endif /* NP2_HOSTSIM */
