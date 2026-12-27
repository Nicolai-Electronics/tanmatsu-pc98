/*
 * fastfuzz.c - differential test of the fast interpreter path (np21w/i386c/ia32/fastexec.c) against the
 * generic interpreter (hostsim --fastfuzz).
 *
 * The machine is taken as it is when the frame loop of the run ends (real mode after power-on, virtual
 * 8086 mode with paging from a game state). Every iteration makes a random CPU state: registers, arithmetic
 * flags, direction flag, clock; the six segment registers point into an arena of plain RAM
 * (0x40000-0x60FFF) or, in --fastfuzz-vram iterations, one or two of them to the graphics VRAM. Then one of
 * two tests:
 *
 * Single instruction test (random instruction bytes at CS:IP)
 *   1. a time slice starts (IDLESKIP_SLICE(), as in exec_1step()); at most one instruction is executed with
 *      fastexec_test_step();
 *   2. if the fast path left it to the generic interpreter: nothing may have changed (CPU state, arena,
 *      GRCG / EGC / vramop state, VRAM in a VRAM iteration, idle-loop skip state and counters);
 *      if it executed it: the state of before is put back, the generic exec_1step() executes the instruction
 *      and everything is compared (I386STAT without the decode scratch cpu_inst and the uninitialised d_pad
 *      of the descriptor caches, arena, device state, VRAM, np2_idleskip_armed and the skip counters).
 *
 * Slice test (--fastfuzz-slice <percent of the iterations>, default 20): several instructions through
 * exec_allstep(), i.e. through fastexec_run() itself. fastexec_test_step() ends the fast loop after every
 * instruction, so a single instruction test never sees what only happens from one instruction to the next:
 * the direct dispatch to the next handler, the code window kept across instructions and across
 * fastexec_run() calls, the refetch when execution leaves the window, a pending device write carried out
 * at the next instruction boundary, prefix state, the clock running out between instructions, the hook in
 * exec_allstep() and the second (skipping) call of idleskip_backjump() for a loop. A slice test
 *   1. builds a chain of instructions that the fast path executes one by one from the random state: random
 *      instructions are written where execution arrives (optionally a small loop closed by a short jump
 *      first: a body of the kind the idle-loop skip accepts, or one that counts), and the chain ends at the
 *      first instruction the fast path leaves to the generic interpreter or that changes a segment
 *      register (so that every access stays inside the arena / the VRAM and neither I/O nor an interrupt
 *      nor a mode change can happen). The idle-loop skip is off while the chain is built;
 *   2. runs the chain again from the start state with the code in place and adds up its clocks: the budget;
 *   3. from the same start state with CPU_REMCLOCK = budget: (C) the chain once more with
 *      fastexec_test_step(), idle-loop skip off; (A) exec_allstep() with the fast path; (B) exec_allstep()
 *      with np2_fastexec_enable = 0. All three end at the same instruction boundary; A and B must agree in
 *      everything including the idle-loop skip state and counters, and C must agree with them in the
 *      machine state and the instruction count (the skip is exact).
 *
 * The generic interpreter only ever executes instructions the fast path executed from the same state, so
 * no I/O, no interrupt and no mode change happens; the machine is not usable afterwards (the arena is
 * overwritten).
 *
 * Not seen by this file: memory outside the arena and the VRAM planes, np21w's TLB, the code-fetch cache
 * (the fast path may refill it for the instruction it then leaves to the generic interpreter: that is the
 * refill the generic fetch of the first opcode byte does), paging events, far control transfers inside a
 * slice. tools/hostsim/fuzz/ (fuzz.c: every byte of the process compared, paging events, slices through
 * ia32()) covers those.
 */
#include <setjmp.h>
#include "cpucore.h"
#include "pccore.h"
#include "iocore.h"
#include "hostsim.h"
#include "vram.h"

#if defined(__has_include)
#if __has_include("fastexec.h")
#include "fastexec.h"
#include "idleskip.h"
#define HOSTSIM_FASTEXEC 1
#endif
#endif

bool hostsim_fastfuzz(uint64_t count, uint64_t seed, unsigned vram_percent);

#if !defined(HOSTSIM_FASTEXEC)
bool hostsim_fastfuzz(uint64_t count, uint64_t seed, unsigned vram_percent) {
    (void)count;
    (void)seed;
    (void)vram_percent;
    fprintf(stderr, "hostsim: --fastfuzz: this core has no fast path\n");
    return false;
}
#else

#define ARENA_LO   0x40000u
#define ARENA_SIZE 0x21000u
#define SEG_CS     0x4000u
/* data segments: 64 KB each, overlapping, all inside the arena */
static const UINT16 s_dseg[8] = {0x5000, 0x5010, 0x5020, 0x5030, 0x5040, 0x5001, 0x4f00, 0x5100};

/* graphics VRAM (device memory): planes B, R, G at A8000-BFFFF, plane E at E0000-E7FFF */
#define VRAM_LO   0xa8000u
#define VRAM_SIZE 0x18000u
#define VRAME_LO  0xe0000u
#define VRAME_SIZE 0x8000u

static uint64_t s_rng;
static inline uint64_t rnd(void) {
    s_rng ^= s_rng << 13;
    s_rng ^= s_rng >> 7;
    s_rng ^= s_rng << 17;
    return s_rng;
}
static inline UINT32 rnd32(void) {
    return (UINT32)(rnd() >> 16);
}
static inline UINT32 rndn(UINT32 n) {
    return rnd32() % n;
}

/* register values: mostly random, often near the interesting edges */
static UINT32 interesting(void) {
    static const UINT32 edge[] = {0,          1,          2,          0x7f,       0x80,       0x81,       0xff,       0x100,
                                  0x7ffe,     0x7fff,     0x8000,     0x8001,     0xfffe,     0xffff,     0x10000,    0x7fffffff,
                                  0x80000000, 0x80000001, 0xfffffffe, 0xffffffff, 0x0ffe,     0x0fff,     0x1000,     0x1001};
    UINT32 r = rnd32();
    switch (rndn(8)) {
        case 0: return edge[rndn(sizeof(edge) / sizeof(edge[0]))];
        case 1: return (r & 0xffff0000) | edge[rndn(14)];
        case 2: return r & 0xff;
        case 3: return r & 0xffff;
        default: return r;
    }
}

static const UINT8 s_op0f[] = {0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
                               0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f,
                               0xa0, 0xa1, 0xa8, 0xa9, 0xa3, 0xa4, 0xa5, 0xab, 0xac, 0xad, 0xaf, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
                               0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf};
static const UINT8 s_segpfx[] = {0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65};

static unsigned gen_insn(UINT8* p) {
    unsigned n = 0;
    UINT32   k = rndn(100);
    if (k < 12) p[n++] = 0x66;
    if (k >= 8 && k < 22) p[n++] = s_segpfx[rndn(6)];
    if (k >= 20 && k < 24) p[n++] = 0x66;
    if (rndn(100) < 12) {
        p[n++] = 0x0f;
        p[n++] = (rndn(8) == 0) ? (UINT8)rnd32() : s_op0f[rndn(sizeof(s_op0f))];
    } else {
        p[n++] = (UINT8)rnd32();
    }
    while (n < 16) p[n++] = (UINT8)rnd32();
    /* shift counts and ENTER levels: small values more often */
    if (rndn(4) == 0) p[3 + rndn(4)] &= 0x1f;
    return n;
}

typedef struct {
    I386STAT s;
} cpusnap_t;

/* state of the graphics memory access handlers (GRCG / EGC latches and shifter, access page) */
typedef struct {
    _EGC    egc;
    _GRCG   grcg;
    _VRAMOP vramop;
} devsnap_t;
static void dev_take(devsnap_t* d) {
    d->egc    = egc;
    d->grcg   = grcg;
    d->vramop = vramop;
}
static void dev_put(const devsnap_t* d) {
    egc    = d->egc;
    grcg   = d->grcg;
    vramop = d->vramop;
}

static void snap_take(cpusnap_t* c) {
    c->s = i386core.s;
}
static void snap_put(const cpusnap_t* c) {
    i386core.s = c->s;
}
/* the comparable part: everything but the decode scratch and the padding word of the descriptor caches */
static void snap_norm(cpusnap_t* c) {
    memset(&c->s.cpu_inst, 0, sizeof(c->s.cpu_inst));
    for (int i = 0; i < CPU_SEGREG_NUM; i++) c->s.cpu_stat.sreg[i].u.seg.d_pad = 0;
}

static void snap_print(const char* tag, const cpusnap_t* c) {
    const I386STAT* s = &c->s;
    fprintf(stderr,
            "  %-7s eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n"
            "          eip=%08x prev_eip=%08x prev_esp=%08x efl=%08x ov=%08x clk=%d backout=%u\n"
            "          es=%04x cs=%04x ss=%04x ds=%04x fs=%04x gs=%04x\n",
            tag, (unsigned)s->cpu_regs.reg[0].d, (unsigned)s->cpu_regs.reg[1].d, (unsigned)s->cpu_regs.reg[2].d,
            (unsigned)s->cpu_regs.reg[3].d, (unsigned)s->cpu_regs.reg[4].d, (unsigned)s->cpu_regs.reg[5].d,
            (unsigned)s->cpu_regs.reg[6].d, (unsigned)s->cpu_regs.reg[7].d, (unsigned)s->cpu_regs.eip.d,
            (unsigned)s->cpu_regs.prev_eip.d, (unsigned)s->cpu_regs.prev_esp.d, (unsigned)s->cpu_regs.eflags.d,
            (unsigned)s->cpu_stat.ovflag, (int)s->remainclock, (unsigned)s->cpu_stat.backout_sp, s->cpu_regs.sreg[0],
            s->cpu_regs.sreg[1], s->cpu_regs.sreg[2], s->cpu_regs.sreg[3], s->cpu_regs.sreg[4], s->cpu_regs.sreg[5]);
    for (int i = 0; i < CPU_SEGREG_NUM; i++) {
        const descriptor_t* d = &s->cpu_stat.sreg[i];
        fprintf(stderr, "          sreg%d base=%08x limit=%08x c=%u g=%u wr=%u ec=%u valid=%u p=%u type=%u dpl=%u rpl=%u s=%u d=%u flag=%u\n",
                i, (unsigned)d->u.seg.segbase, (unsigned)d->u.seg.limit, d->u.seg.c, d->u.seg.g, d->u.seg.wr, d->u.seg.ec,
                d->valid, d->p, d->type, d->dpl, d->rpl, d->s, d->d, d->flag);
    }
}

/* the graphics VRAM of both display pages (the second one lives VRAM_STEP higher in mem[]): planes B, R, G,
 * E of page 0, then of page 1, wherever the core keeps them (i386c/cpumem.h) */
#define VRAM_SNAP_SIZE (2 * (VRAM_SIZE + VRAME_SIZE))
_Static_assert(VRAM_SIZE == 3 * 0x8000 && VRAME_SIZE == 0x8000, "four planes of 32 KB");
static const UINT32 vram_plane[4] = {VRAM_B, VRAM_R, VRAM_G, VRAM_E};
static void vram_take(UINT8* b) {
    for (int pg = 0; pg < 2; pg++) {
        for (int pl = 0; pl < 4; pl++, b += 0x8000) memcpy(b, mem + pg * VRAM_STEP + vram_plane[pl], 0x8000);
    }
}
static void vram_put(const UINT8* b) {
    for (int pg = 0; pg < 2; pg++) {
        for (int pl = 0; pl < 4; pl++, b += 0x8000) memcpy(mem + pg * VRAM_STEP + vram_plane[pl], b, 0x8000);
    }
}

static void mem_diff(const char* what, const UINT8* a, const UINT8* b, UINT32 lo, UINT32 size) {
    int shown = 0;
    for (UINT32 i = 0; i < size && shown < 12; i++) {
        if (a[i] != b[i]) {
            fprintf(stderr, "  %s %05x: fast %02x, generic %02x\n", what, (unsigned)(lo + i), a[i], b[i]);
            shown++;
        }
    }
}

/* ---- everything a test can change ---------------------------------------------------------------- */

extern unsigned long np2prof_insts;
extern unsigned      hostsim_fastfuzz_slice; /* hostsim.c: percent of the iterations that are slice tests */

/* idle-loop skip state; the counters are taken relative to idle_mark() */
typedef struct {
    UINT8              armed;
    unsigned long      skips;
    unsigned long long iters, insts;
    unsigned long      pinsts; /* np2prof_insts */
} idlesnap_t;
static idlesnap_t s_idle0;
static void idle_mark(void) {
    s_idle0.skips  = np2_idleskip_skips;
    s_idle0.iters  = np2_idleskip_iters;
    s_idle0.insts  = np2_idleskip_insts;
    s_idle0.pinsts = np2prof_insts;
}
static void idle_take(idlesnap_t* d) {
    d->armed  = np2_idleskip_armed;
    d->skips  = np2_idleskip_skips - s_idle0.skips;
    d->iters  = np2_idleskip_iters - s_idle0.iters;
    d->insts  = np2_idleskip_insts - s_idle0.insts;
    d->pinsts = np2prof_insts - s_idle0.pinsts;
}
static bool idle_same(const idlesnap_t* a, const idlesnap_t* b) {
    return a->armed == b->armed && a->skips == b->skips && a->iters == b->iters && a->insts == b->insts;
}

typedef struct {
    cpusnap_t  cpu;
    devsnap_t  dev;
    idlesnap_t idle;
    UINT8      arena[ARENA_SIZE];
    UINT8      vram[VRAM_SNAP_SIZE]; /* VRAM iterations only */
} full_t;

static void full_take(full_t* f, bool vram) {
    snap_take(&f->cpu);
    dev_take(&f->dev);
    idle_take(&f->idle);
    memcpy(f->arena, mem + ARENA_LO, ARENA_SIZE);
    if (vram) vram_take(f->vram);
}
static void full_put(const full_t* f, bool vram) {
    snap_put(&f->cpu);
    dev_put(&f->dev);
    memcpy(mem + ARENA_LO, f->arena, ARENA_SIZE);
    if (vram) vram_put(f->vram);
}
/* what differs between two results (NULL: nothing); idle: compare the idle-loop skip state too, insts: the
 * instruction count too. Normalises the CPU snapshots. */
static const char* full_diff(full_t* a, full_t* b, bool vram, bool idle, bool insts) {
    snap_norm(&a->cpu);
    snap_norm(&b->cpu);
    if (memcmp(&a->cpu.s, &b->cpu.s, sizeof(a->cpu.s)) != 0) return "CPU state";
    if (memcmp(a->arena, b->arena, ARENA_SIZE) != 0) return "memory";
    if (vram && memcmp(a->vram, b->vram, VRAM_SNAP_SIZE) != 0) return "VRAM";
    if (memcmp(&a->dev, &b->dev, sizeof(a->dev)) != 0) return "GRCG / EGC / vramop state";
    if (idle && !idle_same(&a->idle, &b->idle)) return "idle-loop skip state";
    if (insts && a->idle.pinsts != b->idle.pinsts) return "instruction count";
    return NULL;
}
static void idle_print(const char* tag, const idlesnap_t* d) {
    fprintf(stderr, "  %-7s idle skip: armed=%u skips=%lu iterations=%llu instructions=%llu; instructions counted %lu\n", tag, d->armed,
            d->skips, d->iters, d->insts, d->pinsts);
}

static full_t s_s0, s_ra, s_rb, s_rc;
static UINT8  s_insn[16];
static bool   s_vram;
static UINT32 s_ip;
static uint64_t s_vram_iters;

/* a random CPU state at SEG_CS:s_ip (the code bytes are written by the caller) */
static void make_state(unsigned vram_percent) {
    UINT32 ip;
    s_vram = vram_percent && rndn(100) < vram_percent;
    for (int i = 0; i < CPU_REG_NUM; i++) CPU_STATSAVE.cpu_regs.reg[i].d = interesting();
    if (rndn(4) == 0) CPU_STATSAVE.cpu_regs.reg[CPU_ESP_INDEX].d &= 0xffff0003;       /* stack bottom */
    if (rndn(8) == 0) CPU_STATSAVE.cpu_regs.reg[CPU_ESP_INDEX].d |= 0x0000fff0;       /* stack top */
    LOAD_SEGREG(CPU_CS_INDEX, SEG_CS);
    LOAD_SEGREG(CPU_SS_INDEX, s_dseg[rndn(8)]);
    LOAD_SEGREG(CPU_DS_INDEX, s_dseg[rndn(8)]);
    LOAD_SEGREG(CPU_ES_INDEX, s_dseg[rndn(8)]);
    LOAD_SEGREG(CPU_FS_INDEX, s_dseg[rndn(8)]);
    LOAD_SEGREG(CPU_GS_INDEX, s_dseg[rndn(8)]);
    if (s_vram) {
        /* one or two data segments on the graphics VRAM */
        static const UINT16 vseg[4] = {0xa800, 0xb000, 0xafff, 0xa900}; /* + 0xFFFF stays below 0xC0000 */
        if (rndn(2)) LOAD_SEGREG(CPU_ES_INDEX, vseg[rndn(4)]);
        else LOAD_SEGREG(CPU_DS_INDEX, vseg[rndn(4)]);
        if (rndn(4) == 0) LOAD_SEGREG(CPU_ES_INDEX, vseg[rndn(4)]);
        /* offsets inside the 32 KB of a plane (the planes are 0x8000 apart) */
        CPU_STATSAVE.cpu_regs.reg[CPU_ESI_INDEX].d &= 0xffff7fff;
        CPU_STATSAVE.cpu_regs.reg[CPU_EDI_INDEX].d &= 0xffff7fff;
        CPU_STATSAVE.cpu_regs.reg[CPU_EBX_INDEX].d &= 0xffff3fff;
        s_vram_iters++;
    }
    switch (rndn(16)) {
        case 0: ip = (rndn(16) << 12) + 0xff0 + rndn(16); break; /* end of a page */
        case 1: ip = 0xffe0 + rndn(32); break;                    /* end of the segment */
        case 2: ip = rndn(16); break;
        default: ip = rndn(0xfff0); break;
    }
    s_ip         = ip;
    CPU_EIP      = ip;
    CPU_PREV_EIP = rnd32() & 0xffff;
    CPU_FLAGL    = (UINT8)((rnd32() & SZAPC_FLAG) | 0x02);
    CPU_FLAG     = (UINT16)((CPU_FLAG & ~D_FLAG) | ((rndn(4) == 0) ? D_FLAG : 0));
    CPU_OV       = (rndn(2)) ? O_FLAG : 0;
    CPU_REMCLOCK = (SINT32)(1 + rndn(rndn(4) ? 400 : 12));
}

static void print_code(UINT32 ip, unsigned n) {
    fprintf(stderr, "  code %04x:%04x", SEG_CS, (unsigned)ip);
    for (unsigned i = 0; i < n && ip + i <= 0xffff; i++) fprintf(stderr, " %02x", s_s0.arena[(SEG_CS << 4) - ARENA_LO + ip + i]);
    fprintf(stderr, "\n");
}

/* ---- single instruction test: 0 = left to the generic interpreter, 1 = executed and compared, -1 = mismatch */
static __attribute__((noinline)) int single_test(uint64_t it, unsigned vram_percent) {
    static volatile int phase;
    const UINT32 slice0 = np2_idleskip_slice;
    int          r, fault;
    const char*  what;

    make_state(vram_percent);
    gen_insn(s_insn);
    for (UINT32 i = 0; i < 16 && s_ip + i <= 0xffff; i++) mem[(SEG_CS << 4) + s_ip + i] = s_insn[i];
    np2_idleskip_armed = 0;
    idle_mark();
    full_take(&s_s0, s_vram);

    /* the fast path: a time slice starts, like in exec_1step() on the generic side */
    phase = 0;
    fault = sigsetjmp(exec_1step_jmpbuf, 1);
    if (fault == 0) {
        IDLESKIP_SLICE();
        r = fastexec_test_step();
    } else if (phase == 0) {
        fprintf(stderr, "fastfuzz %llu: the fast path raised an exception\n", (unsigned long long)it);
        print_code(s_ip, 12);
        snap_print("before", &s_s0.cpu);
        full_put(&s_s0, s_vram);
        np2_idleskip_slice = slice0 + 1;
        return -1;
    } else {
        r = 1; /* not reached: phase 1 has its own sigsetjmp */
    }
    full_take(&s_ra, s_vram);
    if (!r) {
        /* left to the generic interpreter: nothing may have changed */
        np2_idleskip_slice = slice0 + 1;
        what               = NULL;
        if (memcmp(&s_ra.cpu.s, &s_s0.cpu.s, sizeof(s_ra.cpu.s)) != 0) what = "CPU state";
        else if (memcmp(s_ra.arena, s_s0.arena, ARENA_SIZE) != 0) what = "memory";
        else if (s_vram && memcmp(s_ra.vram, s_s0.vram, VRAM_SNAP_SIZE) != 0) what = "VRAM";
        else if (memcmp(&s_ra.dev, &s_s0.dev, sizeof(s_ra.dev)) != 0) what = "GRCG / EGC / vramop state";
        else if (!idle_same(&s_ra.idle, &s_s0.idle) || s_ra.idle.pinsts != 0) what = "idle-loop skip state / instruction count";
        if (what == NULL) return 0;
        fprintf(stderr, "fastfuzz %llu: the fast path changed state although it left the instruction to the generic code: %s%s\n",
                (unsigned long long)it, what, s_vram ? " [VRAM iteration]" : "");
        print_code(s_ip, 12);
        snap_print("before", &s_s0.cpu);
        snap_print("after", &s_ra.cpu);
        mem_diff("mem", s_ra.arena, s_s0.arena, ARENA_LO, ARENA_SIZE);
        if (s_vram) mem_diff("vram (snapshot offset)", s_ra.vram, s_s0.vram, 0, VRAM_SNAP_SIZE);
        idle_print("before", &s_s0.idle);
        idle_print("after", &s_ra.idle);
        full_put(&s_s0, s_vram);
        return -1;
    }

    /* the same instruction from the same state with the generic interpreter */
    full_put(&s_s0, s_vram);
    np2_idleskip_slice = slice0;
    np2_idleskip_armed = 0;
    idle_mark();
    phase = 1;
    fault = sigsetjmp(exec_1step_jmpbuf, 1);
    if (fault == 0) exec_1step();
    full_take(&s_rb, s_vram);
    np2_idleskip_slice = slice0 + 1;

    /* exec_1step() does not count in np2prof_insts: the instruction count is not compared here */
    what = full_diff(&s_ra, &s_rb, s_vram, true, false);
    if (fault != 0 && what == NULL) what = "exception";
    if (what != NULL) {
        fprintf(stderr, "fastfuzz %llu: MISMATCH (%s)%s%s\n", (unsigned long long)it, what,
                fault ? " (the generic interpreter raised an exception)" : "", s_vram ? " [VRAM iteration]" : "");
        print_code(s_ip, 12);
        snap_print("before", &s_s0.cpu);
        snap_print("fast", &s_ra.cpu);
        snap_print("generic", &s_rb.cpu);
        mem_diff("mem", s_ra.arena, s_rb.arena, ARENA_LO, ARENA_SIZE);
        if (s_vram) mem_diff("vram (snapshot offset)", s_ra.vram, s_rb.vram, 0, VRAM_SNAP_SIZE);
        idle_print("fast", &s_ra.idle);
        idle_print("generic", &s_rb.idle);
    }
    /* an exception changed the machine (mode, stack): put the state back for the next iteration */
    if (fault) full_put(&s_s0, s_vram);
    return what ? -1 : 1;
}

/* ---- slice test ------------------------------------------------------------------------------------- */

#define SLICE_MAXINS 48
#define SLICE_BIGCLK 0x100000
#define IDLE_NEG_AGE 4096 /* IDLE_NEG_LIFETIME of idleskip.c: slices after which a negative cache entry expires */

static UINT8    s_mark[0x10000]; /* code bytes of the chain that are fixed */
static UINT16   s_genpos[SLICE_MAXINS * 16 + 64];
static UINT8    s_genval[SLICE_MAXINS * 16 + 64];
static unsigned s_ngen;

static void code_byte(UINT32 pos, UINT8 v) {
    if (pos > 0xffff || s_mark[pos]) return;
    s_mark[pos]        = 1;
    s_genpos[s_ngen]   = (UINT16)pos;
    s_genval[s_ngen++] = v;
    mem[(SEG_CS << 4) + pos] = v;
}

/* loop bodies: read-only instructions the idle-loop skip accepts, and some that change registers */
static const struct {
    UINT8 n;
    UINT8 b[4];
} s_body[] = {
    {3, {0xa1, 0x00, 0x02}},       /* mov ax,[0200] */
    {3, {0x3b, 0x46, 0x06}},       /* cmp ax,[bp+6] */
    {2, {0x8b, 0x07}},             /* mov ax,[bx] */
    {2, {0x3a, 0x04}},             /* cmp al,[si] */
    {2, {0x85, 0xc0}},             /* test ax,ax */
    {3, {0x3d, 0x34, 0x12}},       /* cmp ax,1234 */
    {3, {0x26, 0x8a, 0x05}},       /* mov al,es:[di] */
    {3, {0x80, 0x3c, 0x00}},       /* cmp byte [si],0 */
    {4, {0xf6, 0x06, 0x10, 0x02}}, /* test byte [0210],imm8 (the immediate is the next byte) */
    {2, {0x8a, 0x0f}},             /* mov cl,[bx] */
    {1, {0x49}},                   /* dec cx */
    {1, {0x40}},                   /* inc ax */
    {2, {0x01, 0xd8}},             /* add ax,bx */
    {1, {0x46}},                   /* inc si */
    {2, {0x88, 0x05}},             /* mov [di],al */
    {3, {0x26, 0x88, 0x05}},       /* mov es:[di],al */
    {1, {0xaa}},                   /* stosb */
    {1, {0xac}},                   /* lodsb */
};
static const UINT8 s_close[] = {0xeb, 0xeb, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7c, 0x7d, 0x7e, 0x7f, 0xe2, 0xe0, 0xe1, 0xe3};

static bool segs_changed(void) {
    for (int i = 0; i < CPU_SEGREG_NUM; i++)
        if (CPU_STATSAVE.cpu_regs.sreg[i] != s_s0.cpu.s.cpu_regs.sreg[i]) return true;
    return false;
}

/* 0 = no usable chain, 1 = compared, -1 = mismatch; *ninst: instructions of the chain */
static __attribute__((noinline)) int slice_test(uint64_t it, unsigned vram_percent, unsigned* ninst, unsigned* skipped) {
    static volatile int phase;
    static unsigned     want, n, nuse; /* static: they live across the sigsetjmp()s */
    static SINT32       budget, total;
    const UINT32 slice0     = np2_idleskip_slice;
    const int    idle_en    = np2_idleskip_enable;
    const int    fast_en    = np2_fastexec_enable;
    const bool   loop       = rndn(3) == 0;
    int          fault;
    const char*  what;
    const char*  who;

    make_state(vram_percent);
    if (rndn(4)) s_ip = rndn(0xff00); /* mostly away from the 64 KB end */
    CPU_EIP      = s_ip;
    CPU_REMCLOCK = SLICE_BIGCLK;
    np2_idleskip_armed = 0;
    idle_mark();
    full_take(&s_s0, s_vram);
    s_ngen = 0;

    /* ---- 1. the chain: code is written where execution arrives */
    np2_idleskip_enable = 0;
    if (loop) {
        UINT32   p  = s_ip;
        unsigned nb = rndn(4);
        for (unsigned k = 0; k < nb; k++) {
            unsigned b = rndn(sizeof(s_body) / sizeof(s_body[0]));
            for (unsigned i = 0; i < s_body[b].n; i++) code_byte(p++, s_body[b].b[i]);
        }
        code_byte(p, s_close[rndn(sizeof(s_close))]);
        code_byte(p + 1, (UINT8)(s_ip - (p + 2)));
        want = 3 + rndn(SLICE_MAXINS - 3);
    } else {
        want = 2 + rndn(14);
    }
    phase = 0;
    fault = sigsetjmp(exec_1step_jmpbuf, 1);
    if (fault != 0) {
        who = (phase == 0) ? "the fast path raised an exception while the chain was built" : "the fast path raised an exception in the chain";
        goto broken;
    }
    for (n = 0; n < want; n++) {
        UINT32 ip = CPU_EIP;
        gen_insn(s_insn);
        for (UINT32 i = 0; i < 16; i++) code_byte(ip + i, s_insn[i]);
        if (!fastexec_test_step()) break;
        if (segs_changed()) break;
    }
    /* the start state with all the code in place */
    for (unsigned i = 0; i < s_ngen; i++) {
        s_s0.arena[(SEG_CS << 4) - ARENA_LO + s_genpos[i]] = s_genval[i];
        s_mark[s_genpos[i]]                                = 0;
    }

    /* ---- 2. the chain again from that state: its length and its clocks */
    phase = 1;
    full_put(&s_s0, s_vram);
    nuse   = 0;
    budget = 0;
    total  = 0;
    for (unsigned k = 0; k < n; k++) {
        SINT32 c0 = CPU_REMCLOCK;
        if (!fastexec_test_step()) break;
        if (segs_changed()) break;
        total += c0 - CPU_REMCLOCK;
        if (c0 != CPU_REMCLOCK) {
            /* the slice ends behind the last instruction that costs clocks */
            nuse   = k + 1;
            budget = total;
        }
    }
    if (nuse == 0 || budget <= 0) {
        full_put(&s_s0, s_vram);
        np2_idleskip_enable = idle_en;
        return 0;
    }
    *ninst = nuse;
    s_s0.cpu.s.remainclock = budget;

    /* ---- 3. C: the chain, one instruction at a time, idle-loop skip off */
    full_put(&s_s0, s_vram);
    np2_idleskip_armed = 0;
    idle_mark();
    for (unsigned k = 0; k < nuse; k++) {
        if (!fastexec_test_step() || (k + 1 < nuse && CPU_REMCLOCK <= 0)) {
            who = "the chain did not repeat (fastexec_test_step is not deterministic)";
            goto broken;
        }
    }
    full_take(&s_rc, s_vram);
    np2_idleskip_enable = idle_en;

    /* ---- A: exec_allstep() with the fast path. The slice numbers of A and B are chosen so that every
     * entry of the negative cache of idleskip.c is expired in both (also those A makes): the skip counters
     * of the two runs are then comparable. */
    phase = 2;
    full_put(&s_s0, s_vram);
    np2_idleskip_slice  = slice0 + IDLE_NEG_AGE;
    np2_idleskip_armed  = 0;
    np2_fastexec_enable = 1;
    idle_mark();
    fault = sigsetjmp(exec_1step_jmpbuf, 1);
    if (fault == 0) exec_allstep();
    full_take(&s_ra, s_vram);
    if (fault != 0) {
        who = "exec_allstep() with the fast path raised an exception";
        goto broken;
    }

    /* ---- B: exec_allstep(), generic interpreter only */
    phase = 3;
    full_put(&s_s0, s_vram);
    np2_idleskip_slice  = slice0 + 2 * IDLE_NEG_AGE + 1;
    np2_idleskip_armed  = 0;
    np2_fastexec_enable = 0;
    idle_mark();
    fault = sigsetjmp(exec_1step_jmpbuf, 1);
    if (fault == 0) exec_allstep();
    full_take(&s_rb, s_vram);
    np2_fastexec_enable = fast_en;
    if (fault != 0) {
        who = "exec_allstep() with the generic interpreter raised an exception";
        goto broken;
    }
    *skipped = (unsigned)s_ra.idle.skips;

    what = full_diff(&s_ra, &s_rb, s_vram, true, true);
    who  = "exec_allstep() with the fast path against exec_allstep() without";
    if (what == NULL) {
        what = full_diff(&s_rc, &s_ra, s_vram, false, true);
        who  = "single-stepped fast path against exec_allstep() with the fast path";
    }
    if (what == NULL) return 1;
    fprintf(stderr, "fastfuzz %llu: SLICE MISMATCH (%s): %s; %u instructions, budget %d%s%s\n", (unsigned long long)it, what, who, nuse,
            (int)budget, loop ? " [loop]" : "", s_vram ? " [VRAM iteration]" : "");
    goto report;

broken:
    what = NULL;
    fprintf(stderr, "fastfuzz %llu: SLICE FAILED: %s%s%s\n", (unsigned long long)it, who, loop ? " [loop]" : "", s_vram ? " [VRAM iteration]" : "");
    for (unsigned i = 0; i < s_ngen; i++) s_mark[s_genpos[i]] = 0;
report:
    print_code(s_ip, 24);
    snap_print("before", &s_s0.cpu);
    if (what != NULL) {
        snap_print("single", &s_rc.cpu);
        snap_print("fast", &s_ra.cpu);
        snap_print("generic", &s_rb.cpu);
        mem_diff("mem (fast, generic)", s_ra.arena, s_rb.arena, ARENA_LO, ARENA_SIZE);
        mem_diff("mem (single, fast)", s_rc.arena, s_ra.arena, ARENA_LO, ARENA_SIZE);
        if (s_vram) mem_diff("vram (fast, generic; snapshot offset)", s_ra.vram, s_rb.vram, 0, VRAM_SNAP_SIZE);
        if (s_vram) mem_diff("vram (single, fast; snapshot offset)", s_rc.vram, s_ra.vram, 0, VRAM_SNAP_SIZE);
        idle_print("single", &s_rc.idle);
        idle_print("fast", &s_ra.idle);
        idle_print("generic", &s_rb.idle);
    }
    full_put(&s_s0, s_vram);
    np2_idleskip_enable = idle_en;
    np2_fastexec_enable = fast_en;
    return -1;
}

/* the arena: random contents, known to the TLB (data pages written, code pages fetched) */
static __attribute__((noinline)) bool prepare_arena(unsigned vram_percent) {
    UINT8* const arena = mem + ARENA_LO;

    CPU_STATSAVE.cpu_stat.hlt = 0;
    for (UINT32 i = 0; i < ARENA_SIZE; i++) arena[i] = (UINT8)rnd32();
    if (sigsetjmp(exec_1step_jmpbuf, 1) != 0) {
        fprintf(stderr, "hostsim: --fastfuzz: exception while preparing the arena (not mapped as plain memory?)\n");
        return false;
    }
    for (UINT32 a = ARENA_LO; a < ARENA_LO + ARENA_SIZE; a += 0x1000) {
        UINT8 v;
        LOAD_SEGREG(CPU_DS_INDEX, (UINT16)(a >> 4));
        v = (UINT8)cpu_vmemoryread(CPU_DS_INDEX, 0x10);
        cpu_vmemorywrite(CPU_DS_INDEX, 0x10, (REG8)(v ^ 0xff));
        if (mem[a + 0x10] != (UINT8)(v ^ 0xff)) {
            fprintf(stderr, "hostsim: --fastfuzz: linear %05x is not physical %05x\n", (unsigned)a, (unsigned)a);
            return false;
        }
        LOAD_SEGREG(CPU_CS_INDEX, (UINT16)(a >> 4));
        (void)cpu_codefetch(0x20);
    }
    if (vram_percent) {
        /* graphics VRAM pages into the TLB too (reads and writes go to the access handlers) */
        for (UINT32 a = VRAM_LO; a < VRAM_LO + VRAM_SIZE; a += 0x1000) {
            UINT8 v;
            LOAD_SEGREG(CPU_DS_INDEX, (UINT16)(a >> 4));
            v = (UINT8)cpu_vmemoryread(CPU_DS_INDEX, 0x10);
            cpu_vmemorywrite(CPU_DS_INDEX, 0x10, v);
        }
    }
    return true;
}

bool hostsim_fastfuzz(uint64_t count, uint64_t seed, unsigned vram_percent) {
    uint64_t executed = 0, bailed = 0, mismatches = 0;
    uint64_t slices = 0, slice_empty = 0, slice_insts = 0, slice_skips = 0, slice_bad = 0;
    unsigned long long why0[FXW_MAX];
    const unsigned slice_percent = hostsim_fastfuzz_slice;

    if (CPU_STAT_PM && !CPU_STAT_VM86) {
        fprintf(stderr, "hostsim: --fastfuzz: the CPU is in protected mode at this frame, nothing to test\n");
        return false;
    }
    if (hostsim_step_flags != 0) {
        fprintf(stderr, "hostsim: --fastfuzz cannot be combined with trace, histogram or mode statistics\n");
        return false;
    }
    if (np2_idleskip_verify) {
        fprintf(stderr, "hostsim: --fastfuzz cannot be combined with --idleskip-verify\n");
        return false;
    }
    s_rng = seed * 0x9e3779b97f4a7c15ull + 0x1234567ull;
    if (s_rng == 0) s_rng = 1;
    s_vram_iters = 0;
    memcpy(why0, fastexec_stat_bailwhy, sizeof(why0));
    if (!prepare_arena(vram_percent)) return false;

    for (uint64_t it = 0; it < count; it++) {
        if (slice_percent && rndn(100) < slice_percent) {
            unsigned ninst = 0, skipped = 0;
            int      r = slice_test(it, vram_percent, &ninst, &skipped);
            if (r == 0) {
                slice_empty++;
            } else if (r > 0) {
                slices++;
                slice_insts += ninst;
                slice_skips += skipped;
            } else {
                /* a wrong slice may have run code that was never checked: the machine is not trusted any more */
                slice_bad++;
                mismatches++;
                break;
            }
        } else {
            int r = single_test(it, vram_percent);
            if (r == 0) bailed++;
            else if (r > 0) executed++;
            else mismatches++;
            if (mismatches >= 20) break;
        }
    }

    fprintf(stderr, "hostsim: fastfuzz (%s%s): %llu executed by the fast path and compared, %llu left to the generic interpreter, "
                    "%llu on VRAM segments, %llu mismatches\n",
            CPU_STAT_VM86 ? "V86" : "real mode", CPU_STAT_PAGING ? ", paging" : "", (unsigned long long)executed,
            (unsigned long long)bailed, (unsigned long long)s_vram_iters, (unsigned long long)mismatches);
    fprintf(stderr, "hostsim: fastfuzz slices (exec_allstep with the fast path, without it, and single-stepped): %llu compared with "
                    "%llu instructions, %llu idle-loop skips in them, %llu without a usable chain, %llu mismatches\n",
            (unsigned long long)slices, (unsigned long long)slice_insts, (unsigned long long)slice_skips, (unsigned long long)slice_empty,
            (unsigned long long)slice_bad);
    {
        static const char* const name[FXW_MAX] = {"unsupported", "tlb", "pagecross", "limit", "codepage", "codeedge",
                                                  "device",      "fault", "special", "entry",
                                                  "forced",      "idiom"};
        fprintf(stderr, "hostsim: fastfuzz bails:");
        for (int w = 0; w < FXW_MAX; w++) fprintf(stderr, " %s=%llu", name[w], fastexec_stat_bailwhy[w] - why0[w]);
        fprintf(stderr, "\n");
    }
    return mismatches == 0;
}
#endif
