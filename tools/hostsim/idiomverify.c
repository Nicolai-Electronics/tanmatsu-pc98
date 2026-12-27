/*
 * idiomverify.c - shadow verification of the native idioms of the IA-32 interpreter
 * (np21w/i386c/ia32/idiom.c) against the generic interpreter, inside the host harness.
 *
 *   --idiom-verify N   every Nth call of each idiom matcher (counted per hook) is checked:
 *                        1. snapshot the complete machine state
 *                        2. run the matcher
 *                        3. if it returned 0: the state must be unchanged, bit for bit
 *                        4. if it returned 1: keep the state it produced, put the snapshot back, execute
 *                           the same number of guest instructions with the generic interpreter
 *                           (exec_1step(), idioms off) and compare the two states bit for bit
 *                      A difference is fatal: the first differing bytes are printed, both states are
 *                      written as state dumps (statediff.py) and the program exits with status 1.
 *
 * What a snapshot holds (state_raw_regions() of state.c plus the translation caches), all as raw bytes:
 *   the whole CPU structure i386core (registers, EIP, CPU_PREV_EIP, EFLAGS and the separately kept
 *   overflow flag, segment registers and descriptor caches, control/debug/test registers, the prefix
 *   scratch state cpu_inst, FPU state, CPU_REMCLOCK/CPU_BASECLOCK/clock/TSC), the MSRs, all of mem[]
 *   (conventional memory, text VRAM, both graphics pages, ROM, font), the PEGC VRAM, all extended memory,
 *   every device structure of the state hash (GDC, GRCG, EGC, CRTC, vramop, PIC, PIT, event queue, DMA,
 *   ...), the redraw flags vramupdate[]/tramupdate[], pcstat, the data and code TLB with their
 *   permission tables, the code fetch caches (paging.c and cpu_mem.c), CPU_EIPMASK, and the log of port
 *   accesses (count and running hash).
 * What it does not hold: the instruction counters np2prof_insts and hostsim_steps (the idiom advances both
 *   by its instruction count minus one, which is checked, and that count is what the generic interpreter
 *   is then run for), the idiom statistics, the host side of the sound generators and of the renderer
 *   (surface, converted palettes, sound stream), the settings (np2cfg), the disk image. None of them can
 *   be reached by the instructions of an idiom.
 *
 * The generic interpreter raising an exception during step 4 is fatal as well (the idiom executed
 * instructions that fault).
 */
#include "pccore.h"
#include "iocore.h"
#include "cpucore.h"
#include "idiom.h"
#include "hostsim.h"
#include "hostsim_hooks.h"

extern unsigned long np2prof_insts;
void*                paging_hostsim_state(int i, size_t* len);

/* ------------------------------------------------------------------------------------------------
 * Snapshots
 * --------------------------------------------------------------------------------------------- */

#define CHUNK 4096 /* large regions are compared and restored in pieces of this size */

typedef struct {
    const char* name;
    uint8_t*    ptr;
    size_t      len;
    size_t      off;   /* position in the snapshot buffers */
    bool        paged; /* large: only the pieces the idiom changed are kept as "after" state */
} region_t;

#define MAX_REGIONS 96
static region_t s_reg[MAX_REGIONS];
static size_t   s_nreg, s_total;
static uint8_t* s_before; /* state before the idiom */
static uint8_t* s_after;  /* state after the idiom (paged regions: changed pieces only) */
static uint8_t* s_dirty;  /* one flag per CHUNK of the snapshot buffers */
static void*    s_extmem;
static uint32_t s_extmem_size;

static void region_add(const char* name, void* ptr, size_t len, void* ctx) {
    (void)ctx;
    if (s_nreg == MAX_REGIONS) {
        fprintf(stderr, "hostsim: idiom-verify: too many state regions\n");
        exit(1);
    }
    /* regions start at a multiple of CHUNK in the buffers, so that a piece never spans two regions */
    s_total            = (s_total + CHUNK - 1) & ~(size_t)(CHUNK - 1);
    s_reg[s_nreg++]    = (region_t){.name = name, .ptr = ptr, .len = len, .off = s_total, .paged = len >= 16 * CHUNK};
    s_total           += len;
}

static void regions_init(void) {
    s_nreg  = 0;
    s_total = 0;
    state_raw_regions(region_add, NULL);
    static const char* const pname[] = {"raw.tlb", "raw.tlb_rdflags", "raw.tlb_wrflags", "raw.tlb_codeflags", "raw.codefetch_cache"};
    for (int i = 0; i < 5; i++) {
        size_t len = 0;
        void*  p   = paging_hostsim_state(i, &len);
        if (p != NULL) region_add(pname[i], p, len, NULL);
    }
    region_add("raw.cpu_cf_lin", &cpu_cf_lin, sizeof(cpu_cf_lin), NULL);
    region_add("raw.cpu_cf_bias", &cpu_cf_bias, sizeof(cpu_cf_bias), NULL);
    region_add("raw.cpu_eipmask", &CPU_EIPMASK, sizeof(CPU_EIPMASK), NULL);
    region_add("raw.io_count", &hostsim_io_count, sizeof(hostsim_io_count), NULL);
    region_add("raw.io_hash", hostsim_io_hash, sizeof(hostsim_io_hash), NULL);
    free(s_before);
    free(s_after);
    free(s_dirty);
    s_before = calloc(1, s_total);
    s_after  = calloc(1, s_total);
    s_dirty  = calloc(1, s_total / CHUNK + 1);
    if (!s_before || !s_after || !s_dirty) {
        fprintf(stderr, "hostsim: idiom-verify: out of memory\n");
        exit(1);
    }
    s_extmem      = CPU_EXTMEM;
    s_extmem_size = CPU_EXTMEMSIZE;
}

static void regions_check(void) {
    if (s_nreg == 0 || s_extmem != (void*)CPU_EXTMEM || s_extmem_size != CPU_EXTMEMSIZE) regions_init();
}

static void snap_before(void) {
    for (size_t i = 0; i < s_nreg; i++) memcpy(s_before + s_reg[i].off, s_reg[i].ptr, s_reg[i].len);
}

/* the live state becomes the "after" state, the live state goes back to "before" */
static void snap_after_and_restore(void) {
    for (size_t i = 0; i < s_nreg; i++) {
        const region_t* r = &s_reg[i];
        if (!r->paged) {
            memcpy(s_after + r->off, r->ptr, r->len);
            memcpy(r->ptr, s_before + r->off, r->len);
            continue;
        }
        for (size_t o = 0; o < r->len; o += CHUNK) {
            const size_t n = (r->len - o < CHUNK) ? r->len - o : CHUNK;
            if (memcmp(r->ptr + o, s_before + r->off + o, n) != 0) {
                s_dirty[(r->off + o) / CHUNK] = 1;
                memcpy(s_after + r->off + o, r->ptr + o, n);
                memcpy(r->ptr + o, s_before + r->off + o, n);
            }
        }
    }
}

/* the bytes of the "after" state of a piece */
static const uint8_t* after_bytes(const region_t* r, size_t o) {
    if (!r->paged || s_dirty[(r->off + o) / CHUNK]) return s_after + r->off + o;
    return s_before + r->off + o;
}

static uint64_t s_calls[3];
static uint64_t s_every;
static uint64_t s_ok_native[IDIOM_KINDS], s_ok_refused[IDIOM_KINDS], s_ok_insts[IDIOM_KINDS];
static bool     s_generic_running;
static int      s_last_hook;

static void cpu_line(const char* what, const I386CORE* c) {
    fprintf(stderr,
            "  %-8s eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x eip=%08x prev_eip=%08x "
            "eflags=%08x ov=%08x remclock=%d\n",
            what, (unsigned)c->s.cpu_regs.reg[0].d, (unsigned)c->s.cpu_regs.reg[1].d, (unsigned)c->s.cpu_regs.reg[2].d,
            (unsigned)c->s.cpu_regs.reg[3].d, (unsigned)c->s.cpu_regs.reg[4].d, (unsigned)c->s.cpu_regs.reg[5].d,
            (unsigned)c->s.cpu_regs.reg[6].d, (unsigned)c->s.cpu_regs.reg[7].d, (unsigned)c->s.cpu_regs.eip.d,
            (unsigned)c->s.cpu_regs.prev_eip.d, (unsigned)c->s.cpu_regs.eflags.d, (unsigned)c->s.cpu_stat.ovflag, (int)c->s.remainclock);
}

/* compares the live state with the "after" state (before_only: with the "before" state). Prints the
 * differences; returns their number (bytes, capped). */
static size_t compare(bool before_only, const char* live_name, const char* snap_name) {
    size_t diffs = 0;
    for (size_t i = 0; i < s_nreg; i++) {
        const region_t* r = &s_reg[i];
        for (size_t o = 0; o < r->len; o += CHUNK) {
            const size_t   n   = (r->len - o < CHUNK) ? r->len - o : CHUNK;
            const uint8_t* ref = before_only ? s_before + r->off + o : after_bytes(r, o);
            if (memcmp(r->ptr + o, ref, n) == 0) continue;
            for (size_t k = 0; k < n; k++) {
                if (r->ptr[o + k] == ref[k]) continue;
                if (diffs < 24) {
                    fprintf(stderr, "  %s+0x%zx: %s=%02x %s=%02x\n", r->name, o + k, live_name, r->ptr[o + k], snap_name, ref[k]);
                }
                diffs++;
            }
        }
    }
    return diffs;
}

static void clear_dirty(void) {
    memset(s_dirty, 0, s_total / CHUNK + 1);
}

static void fail_dumps(void) {
    /* the live state is the generic interpreter's; then the idiom's */
    state_dump("idiom-verify-generic.dump");
    for (size_t i = 0; i < s_nreg; i++) {
        const region_t* r = &s_reg[i];
        for (size_t o = 0; o < r->len; o += CHUNK) {
            const size_t n = (r->len - o < CHUNK) ? r->len - o : CHUNK;
            memcpy(r->ptr + o, after_bytes(r, o), n);
        }
    }
    state_dump("idiom-verify-idiom.dump");
    fprintf(stderr, "hostsim: idiom-verify: state dumps written to idiom-verify-generic.dump and idiom-verify-idiom.dump "
                    "(compare them with statediff.py)\n");
}

static int kind_of(const IDIOM_STAT* before, bool* native) {
    for (int k = 0; k < IDIOM_KINDS; k++) {
        if (np2_idiom_stat[k].entries != before[k].entries) {
            *native = true;
            return k;
        }
        for (int r = 0; r < IDIOM_REASONS; r++) {
            if (np2_idiom_stat[k].refused[r] != before[k].refused[r]) {
                *native = false;
                return k;
            }
        }
    }
    *native = false;
    return -1; /* refused without a statistic (kind switched off) */
}

static int verify(int hook, int (*run)(void)) {
    if (s_generic_running) {
        fprintf(stderr, "hostsim: idiom-verify: an idiom matcher was called while the generic interpreter ran\n");
        exit(1);
    }
    s_last_hook = hook;
    if (++s_calls[hook] % s_every != 0) return run();

    regions_check();
    const unsigned long      insts0 = np2prof_insts;
    const unsigned long long steps0 = hostsim_steps;
    const UINT32             cs     = CPU_CS;
    const UINT32             ip     = CPU_PREV_EIP;
    IDIOM_STAT               stat0[IDIOM_KINDS];
    memcpy(stat0, np2_idiom_stat, sizeof(stat0));
    snap_before();

    const int r = run();
    bool      native;
    const int kind = kind_of(stat0, &native);

    if (!r) {
        if (native || np2prof_insts != insts0 || hostsim_steps != steps0 || compare(true, "now", "before") != 0) {
            fprintf(stderr,
                    "hostsim: idiom-verify: MISMATCH: the %s matcher at %04x:%04x (call %llu of hook %d) returned 0 but "
                    "changed the state (see above)\n",
                    kind >= 0 ? np2_idiom_name[kind] : "?", (unsigned)cs, (unsigned)ip, (unsigned long long)s_calls[hook], hook);
            exit(1);
        }
        if (kind >= 0) s_ok_refused[kind]++;
        return 0;
    }
    if (!native || kind < 0) {
        fprintf(stderr, "hostsim: idiom-verify: a matcher returned 1 without counting an entry\n");
        exit(1);
    }

    const unsigned long      insts1 = np2prof_insts;
    const unsigned long long steps1 = hostsim_steps;
    const unsigned long      n      = insts1 - insts0 + 1; /* guest instructions the idiom executed */
    if (steps1 - steps0 != n - 1) {
        fprintf(stderr, "hostsim: idiom-verify: MISMATCH: an idiom counted %lu instructions but %llu instruction boundaries\n",
                n - 1, steps1 - steps0);
        exit(1);
    }
    static I386CORE     idiom_cpu;
    idiom_cpu = i386core;
    snap_after_and_restore();

    /* the same instructions with the generic interpreter, from the start of the hooked instruction */
    s_generic_running = true;
    hostsim_steps     = steps0;
    CPU_EIP           = CPU_PREV_EIP;
    for (unsigned long i = 0; i < n; i++) exec_1step();
    s_generic_running = false;
    /* exec_1step() advanced the boundary counter once more than the idiom (the main loop had counted the
     * first instruction) and does not count np2prof_insts */
    if (hostsim_steps != steps0 + n) {
        fprintf(stderr, "hostsim: idiom-verify: internal error: the generic interpreter did not execute %lu instructions\n", n);
        exit(1);
    }
    hostsim_steps = steps1;
    np2prof_insts = insts1;

    if (compare(false, "generic", "idiom") != 0) {
        fprintf(stderr,
                "hostsim: idiom-verify: MISMATCH: %s idiom entered at %04x:%04x (call %llu of hook %d), %lu guest "
                "instructions; differences above, CPU state:\n",
                np2_idiom_name[kind], (unsigned)cs, (unsigned)ip, (unsigned long long)s_calls[hook], hook, n);
        cpu_line("before", (const I386CORE*)(s_before + s_reg[0].off));
        cpu_line("idiom", &idiom_cpu);
        cpu_line("generic", &i386core);
        fail_dumps();
        exit(1);
    }
    clear_dirty();
    s_ok_native[kind]++;
    s_ok_insts[kind] += n;
    return 1;
}

/* the exception entry of the core is wrapped (Makefile: --wrap=exception): an exception while the generic
 * interpreter repeats the instructions of an idiom means that the idiom executed something that faults */
void CPUCALL __real_exception(int num, int error_code);
void CPUCALL __wrap_exception(int num, int error_code) {
    if (s_generic_running) {
        fprintf(stderr,
                "hostsim: idiom-verify: MISMATCH: the generic interpreter raised exception %d (error code %x) at "
                "%04x:%08x while it repeated the instructions of an idiom (hook %d, call %llu)\n",
                num, (unsigned)error_code, CPU_CS, CPU_PREV_EIP, s_last_hook, (unsigned long long)s_calls[s_last_hook]);
        exit(1);
    }
    __real_exception(num, error_code);
}

void idiomverify_enable(uint64_t every) {
    s_every          = every ? every : 1;
    np2_idiom_verify = verify;
}

void idiomverify_report(FILE* out) {
    uint64_t total = 0;
    for (int k = 0; k < IDIOM_KINDS; k++) {
        fprintf(out, "idiom-verify %-12s native=%llu refused=%llu insts=%llu\n", np2_idiom_name[k],
                (unsigned long long)s_ok_native[k], (unsigned long long)s_ok_refused[k], (unsigned long long)s_ok_insts[k]);
        total += s_ok_native[k] + s_ok_refused[k];
    }
    fprintf(out, "idiom-verify every=%llu calls=%llu,%llu,%llu checked=%llu mismatches=0\n", (unsigned long long)s_every,
            (unsigned long long)s_calls[0], (unsigned long long)s_calls[1], (unsigned long long)s_calls[2],
            (unsigned long long)total);
}

void idiomverify_print_stats(FILE* out) {
    for (int k = 0; k < IDIOM_KINDS; k++) {
        const IDIOM_STAT* s = &np2_idiom_stat[k];
        fprintf(out, "idiom %-12s entries=%llu iters=%llu rows=%llu insts=%llu refused:", np2_idiom_name[k],
                (unsigned long long)s->entries, (unsigned long long)s->iters, (unsigned long long)s->rows,
                (unsigned long long)s->insts);
        for (int r = 0; r < IDIOM_REASONS; r++) {
            fprintf(out, " %s=%llu", np2_idiom_reason[r], (unsigned long long)s->refused[r]);
        }
        fputc('\n', out);
    }
}

/* ------------------------------------------------------------------------------------------------
 * --idiom-selftest: hostile inputs
 *
 * Every case builds a small machine situation on top of the state the harness is in (power-on: real mode;
 * after --load-state of a running game: virtual-8086 mode with paging): one of the patterns at 2000:ip
 * followed by "jmp $", registers, segment registers, a VRAM access mode. From that situation the machine
 * runs twice for the same clock budget, with the idioms on and with them off, and the two final states
 * are compared bit for bit (the regions of the shadow verification, plus the instruction counters). A
 * case passes when the states are equal and, where the case says so, the idiom did run natively
 * (EX_NATIVE), did not run at all (EX_REFUSED, with the refusal reason counted) or the idiom of the
 * complete pattern did not match (EX_NOKIND). With --idiom-verify 1 every matcher call inside the run is
 * checked by the shadow verification as well.
 * --------------------------------------------------------------------------------------------- */

#include "vram.h"
#include "dmac.h"

enum { P_A, P_A_BL, P_A_BH, P_A2, P_A3, P_B, P_C, P_COUNT };
enum { VM_PLAIN, VM_TDW, VM_RMW, VM_EGC, VM_256 };
enum { EX_ANY, EX_NATIVE, EX_REFUSED, EX_NOKIND };

typedef struct {
    const char* name;
    int         kind; /* the idiom of the complete pattern */
    int         len;
    int         wild[3]; /* offsets of the immediates that are read from the code (-1: none) */
    int         skip_lo, skip_hi; /* bytes that are not part of the pattern (filler) */
    UINT8       code[64];
} pattern_t;

#define INNER_IMM 0xad, 0xd3, 0xc8, 0x8a, 0xf0, 0x24, 0x0f, 0x32, 0xf0, 0x0a, 0xc2, 0xab, 0x8a, 0xd6, 0xfe, 0xcd, 0x75, 0xee
#define INNER_BH  0xad, 0xd3, 0xc8, 0x8a, 0xf0, 0x22, 0xc7, 0x32, 0xf0, 0x0a, 0xc2, 0xab, 0x8a, 0xd6, 0xfe, 0xcd, 0x75, 0xee
#define NOP13     0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90

static const pattern_t s_pat[P_COUNT] = {
    [P_A]    = {"A(sprite)", IDIOM_SPRITE, 31, {6, 25, 27}, 0, 0,
                {INNER_IMM, 0x26, 0x88, 0x15, 0x8a, 0xd5, 0x83, 0xc7, 0x4c, 0xb5, 0x02, 0x4b, 0x75, 0xe1}},
    [P_A_BL] = {"A(sprite,dec bl)", IDIOM_SPRITE, 32, {6, 25, 27}, 0, 0,
                {INNER_IMM, 0x26, 0x88, 0x15, 0x8a, 0xd5, 0x83, 0xc7, 0x4c, 0xb5, 0x02, 0xfe, 0xcb, 0x75, 0xe0}},
    [P_A_BH] = {"A(sprite,and al,bh)", IDIOM_SPRITE, 31, {25, 27, -1}, 0, 0,
                {INNER_BH, 0x26, 0x88, 0x15, 0x8a, 0xd5, 0x83, 0xc7, 0x4c, 0xb5, 0x02, 0x4b, 0x75, 0xe1}},
    [P_A2]   = {"A2(sprite-inner)", IDIOM_SPRITE_INNER, 18, {6, -1, -1}, 0, 0, {INNER_IMM}},
    [P_A3]   = {"A3(sprite-shift)", IDIOM_SPRITE_SHIFT, 52, {22, 46, 48}, 0, 0,
                {0xac, 0x32, 0xe4, 0xd3, 0xc8, 0x8a, 0xd4, 0x86, 0xe0, 0x32, 0xc0, 0xab, 0x0a, 0xed, 0x74, 0x12,
                 0xad, 0xd3, 0xc8, 0x8a, 0xf0, 0x24, 0xff, 0x32, 0xf0, 0x0a, 0xc2, 0xab, 0x8a, 0xd6, 0xfe, 0xcd, 0x75, 0xee,
                 0xac, 0x32, 0xe4, 0xd3, 0xc8, 0x0a, 0xc2, 0xab, 0x8a, 0xd5, 0x83, 0xc7, 0x4a, 0xb5, 0x01, 0x4b, 0x75, 0xcc}},
    [P_B]    = {"B(tilescan)", IDIOM_TILESCAN, 55, {-1, -1, -1}, 5, 44,
                {0x80, 0x3f, 0x00, 0x74, 0x27, NOP13, NOP13, NOP13,
                 0x83, 0xc7, 0x02, 0x83, 0xc6, 0x02, 0x43, 0xfe, 0xca, 0x75, 0xc9}},
    [P_C]    = {"C(vramcopy)", IDIOM_VRAMCOPY, 14, {8, 11, -1}, 0, 0,
                {0x26, 0x8b, 0x04, 0x26, 0x89, 0x05, 0x83, 0xc6, 0x50, 0x83, 0xc7, 0x50, 0xe2, 0xf2}},
};
/* where execution starts by default: the head of the row loop for A3, the first instruction otherwise */
#define PAT_SPRITE(p) ((p) <= P_A3)

typedef struct {
    int    pat;
    int    entry; /* offset inside the pattern where execution starts */
    UINT16 ip;    /* offset of the pattern in the code segment 2000 */
    UINT16 ds, es;
    UINT16 ax, bx, cx, dx, si, di;
    bool   df;
    int    vmode;
    int    mut; /* offset of a pattern byte that is changed, -1: none */
    UINT8  mut_xor;
    int    imm[3]; /* values for the wildcard immediates, -1: as in the pattern */
    int    tiles;  /* B: 0 all tiles clean, n > 0 every nth needs work, -1 the first one */
    bool   selfmod; /* C: the source is a copy of the loop with other strides, the destination the loop */
    int    expect;
    int    reason;
} tcase_t;

static uint8_t *s_base, *s_init, *s_on;
static unsigned st_runs, st_fail, st_native, st_refused, st_groups;
static unsigned g_runs, g_fail, g_native, g_refused;
static uint64_t g_refused_by[IDIOM_REASONS];
static FILE*    st_out;

static void buf_save(uint8_t* buf) {
    for (size_t i = 0; i < s_nreg; i++) memcpy(buf + s_reg[i].off, s_reg[i].ptr, s_reg[i].len);
}

static void buf_restore(const uint8_t* buf) {
    for (size_t i = 0; i < s_nreg; i++) {
        const region_t* r = &s_reg[i];
        for (size_t o = 0; o < r->len; o += CHUNK) {
            const size_t n = (r->len - o < CHUNK) ? r->len - o : CHUNK;
            if (memcmp(r->ptr + o, buf + r->off + o, n) != 0) memcpy(r->ptr + o, buf + r->off + o, n);
        }
    }
    /* the handler tables of the VRAM blocks follow vramop.operate (as after statsave_load()) */
    MEMM_VRAM(vramop.operate);
}

static size_t buf_compare(const uint8_t* buf, bool print) {
    size_t diffs = 0;
    for (size_t i = 0; i < s_nreg; i++) {
        const region_t* r = &s_reg[i];
        for (size_t o = 0; o < r->len; o += CHUNK) {
            const size_t   n   = (r->len - o < CHUNK) ? r->len - o : CHUNK;
            const uint8_t* ref = buf + r->off + o;
            if (memcmp(r->ptr + o, ref, n) == 0) continue;
            for (size_t k = 0; k < n; k++) {
                if (r->ptr[o + k] == ref[k]) continue;
                if (print && diffs < 12) fprintf(st_out, "    %s+0x%zx: off=%02x on=%02x\n", r->name, o + k, r->ptr[o + k], ref[k]);
                diffs++;
            }
        }
    }
    return diffs;
}

static void poke(UINT16 seg, UINT16 off, const UINT8* bytes, size_t n) {
    segdesc_init(CPU_ES_INDEX, seg, &CPU_STAT_SREG(CPU_ES_INDEX));
    for (size_t i = 0; i < n; i++) cpu_vmemorywrite(CPU_ES_INDEX, (UINT16)(off + i), bytes[i]);
}

static void vmode_set(int vmode) {
    iocore_out8(0x6a, 0x07);                          /* EGC register access permitted */
    iocore_out8(0x6a, vmode == VM_EGC ? 0x05 : 0x04); /* EGC on / off */
    iocore_out8(0x7c, vmode == VM_PLAIN || vmode == VM_256 ? 0x00 : vmode == VM_RMW ? 0xc0 : 0x80);
    iocore_out8(0x7e, 0x5a);
    iocore_out8(0x7e, 0xc3);
    iocore_out8(0x7e, 0x0f);
    iocore_out8(0x7e, 0x99);
    if (vmode == VM_256) {
        iocore_out8(0x6a, 0x21); /* 256-colour mode, when the machine has it */
        if (!(vramop.operate & (1 << VOPBIT_VGA))) {
            vramop.operate |= 1 << VOPBIT_VGA; /* the mapping alone: the 256-colour handlers on the VRAM blocks */
            MEMM_VRAM(vramop.operate);
        }
    } else if (vramop.operate & (1 << VOPBIT_VGA)) {
        vramop.operate &= ~(1 << VOPBIT_VGA);
        MEMM_VRAM(vramop.operate);
    }
}

static uint32_t s_rng;
static UINT8    rnd8(void) {
    s_rng = s_rng * 1664525u + 1013904223u;
    return (UINT8)(s_rng >> 24);
}

/* the part of the situation that is the same for every case: random bytes in the source segment 3000, in
 * the plain destination segment 4000, in the code segment 2000 and in the graphics planes */
static bool base_setup(void) {
    static UINT8 buf[0x10000];
    if (sigsetjmp(exec_1step_jmpbuf, 1) != 0) return false;
    vmode_set(VM_PLAIN);
    static const UINT16 segs[] = {0x2000, 0x3000, 0x4000, 0xa800, 0xb000, 0xb800};
    for (size_t i = 0; i < sizeof(segs) / sizeof(segs[0]); i++) {
        const size_t n = segs[i] >= 0xa000 ? 0x8000 : 0x10000;
        for (size_t k = 0; k < n; k++) buf[k] = rnd8();
        poke(segs[i], 0, buf, n);
    }
    memset(buf, 0, sizeof(buf));
    poke(0x5000, 0, buf, 0x10000); /* tile flags */
    return true;
}

static bool case_setup(const tcase_t* c) {
    const pattern_t* p = &s_pat[c->pat];
    UINT8            code[80];
    if (sigsetjmp(exec_1step_jmpbuf, 1) != 0) return false;
    memcpy(code, p->code, (size_t)p->len);
    for (int i = 0; i < 3; i++) {
        if (c->imm[i] >= 0 && p->wild[i] >= 0) code[p->wild[i]] = (UINT8)c->imm[i];
    }
    if (c->selfmod) {
        UINT8 copy[14];
        memcpy(copy, code, 14);
        copy[8] = copy[11] = 0x06;
        poke(0x2000, 0x3000, copy, 14);
    }
    if (c->mut >= 0) code[c->mut] ^= c->mut_xor;
    code[p->len]     = 0xeb; /* jmp $ */
    code[p->len + 1] = 0xfe;
    poke(0x2000, c->ip, code, (size_t)p->len + 2);
    if (c->pat == P_B && c->tiles != 0) {
        UINT8 flags[320];
        for (int i = 0; i < 320; i++) flags[i] = (c->tiles < 0) ? (i == 0) : ((i % c->tiles) == c->tiles - 1);
        poke(c->ds, c->bx, flags, sizeof(flags));
    }
    vmode_set(c->vmode);
    segdesc_init(CPU_CS_INDEX, 0x2000, &CPU_STAT_SREG(CPU_CS_INDEX));
    segdesc_init(CPU_DS_INDEX, c->ds, &CPU_STAT_SREG(CPU_DS_INDEX));
    segdesc_init(CPU_ES_INDEX, c->es, &CPU_STAT_SREG(CPU_ES_INDEX));
    /* the upper halves of the 32-bit registers are not zero: only the 16-bit views may change */
    CPU_EAX      = 0xa5a50000u | c->ax;
    CPU_EBX      = 0x12340000u | c->bx;
    CPU_ECX      = 0xfedc0000u | c->cx;
    CPU_EDX      = 0x0f0f0000u | c->dx;
    CPU_ESI      = 0x00120000u | c->si;
    CPU_EDI      = 0x00140000u | c->di;
    /* status flags: all clear (a jne/je the run starts at goes the loop's way) */
    CPU_EFLAG    = (CPU_EFLAG & ~(UINT32)(D_FLAG | T_FLAG | 0xd5)) | (c->df ? D_FLAG : 0);
    CPU_OV       = 0;
    CPU_TRAP     = 0;
    dmac.working = 0;
    CPU_EIP      = (UINT16)(c->ip + c->entry);
    CPU_PREV_EIP = CPU_EIP;
    return true;
}

/* Runs the machine for a clock budget. Afterwards the unused member d_pad of the descriptor caches is
 * cleared: load_segreg() copies it from an uninitialised local variable whenever a segment register is
 * loaded in real or virtual-8086 mode (interrupt return of a V86 monitor), so it holds host stack contents
 * that depend on which host functions ran before. The state hash leaves it out for the same reason
 * (state.c, w_desc()). */
static void st_exec(SINT32 budget, int enable) {
    np2_idiom_enable = enable;
    CPU_REMCLOCK     = budget;
    CPU_EXEC();
    for (int i = 0; i < CPU_SEGREG_NUM; i++) CPU_STAT_SREG(i).u.seg.d_pad = 0;
}

static void case_print(const tcase_t* c, SINT32 budget) {
    const pattern_t* p = &s_pat[c->pat];
    fprintf(st_out,
            "    case: %s at 2000:%04x entry+%d ds=%04x es=%04x ax=%04x bx=%04x cx=%04x dx=%04x si=%04x di=%04x df=%d vmode=%d "
            "mut=%d^%02x imm=%d,%d,%d tiles=%d selfmod=%d budget=%d\n",
            p->name, c->ip, c->entry, c->ds, c->es, c->ax, c->bx, c->cx, c->dx, c->si, c->di, c->df, c->vmode, c->mut,
            c->mut_xor, c->imm[0], c->imm[1], c->imm[2], c->tiles, c->selfmod, (int)budget);
}

static void run_case(const tcase_t* c, SINT32 budget) {
    const pattern_t* p = &s_pat[c->pat];
    IDIOM_STAT       st0[IDIOM_KINDS], d[IDIOM_KINDS];
    const char*      why = NULL;

    g_runs++;
    buf_restore(s_base);
    if (!case_setup(c)) {
        why = "the setup raised an exception";
    } else {
        buf_save(s_init);
        buf_restore(s_init);
        memcpy(st0, np2_idiom_stat, sizeof(st0));
        const unsigned long      insts0 = np2prof_insts;
        const unsigned long long steps0 = hostsim_steps;
        st_exec(budget, 1);
        const unsigned long      on_insts = np2prof_insts - insts0;
        const unsigned long long on_steps = hostsim_steps - steps0;
        buf_save(s_on);
        uint64_t native_all = 0, refused_reason = 0, refused_all = 0;
        for (int k = 0; k < IDIOM_KINDS; k++) {
            d[k].entries  = np2_idiom_stat[k].entries - st0[k].entries;
            d[k].insts    = np2_idiom_stat[k].insts - st0[k].insts;
            native_all   += d[k].insts;
            for (int r = 0; r < IDIOM_REASONS; r++) {
                d[k].refused[r]  = np2_idiom_stat[k].refused[r] - st0[k].refused[r];
                refused_all     += d[k].refused[r];
                g_refused_by[r] += d[k].refused[r];
                if (r == c->reason) refused_reason += d[k].refused[r];
            }
        }
        buf_restore(s_init);
        const unsigned long      insts1 = np2prof_insts;
        const unsigned long long steps1 = hostsim_steps;
        st_exec(budget, 0);
        const unsigned long      off_insts = np2prof_insts - insts1;
        const unsigned long long off_steps = hostsim_steps - steps1;
        if (native_all) g_native++;
        else g_refused++;
        if (buf_compare(s_on, false) != 0) why = "the final states differ";
        else if (on_insts != off_insts || on_steps != off_steps) why = "the instruction counts differ";
        else if (c->expect == EX_NATIVE && d[p->kind].insts == 0) why = "expected native execution, the idiom did not run";
        else if (c->expect == EX_REFUSED && native_all != 0) why = "expected a refusal, an idiom ran";
        else if (c->expect == EX_REFUSED && c->reason >= 0 && refused_reason == 0) why = "the expected refusal reason was not counted";
        else if (c->expect == EX_NOKIND && d[p->kind].entries != 0) why = "the changed pattern still matched";
        if (why != NULL) {
            fprintf(st_out, "  FAIL: %s (on: %lu instructions, %llu native; off: %lu instructions; refusals %llu)\n", why, on_insts,
                    (unsigned long long)native_all, off_insts, (unsigned long long)refused_all);
            buf_compare(s_on, true);
        }
    }
    if (why != NULL) {
        if (g_fail < 5) case_print(c, budget);
        if (g_fail == 0 && strcmp(why, "the setup raised an exception") == 0) fprintf(st_out, "  FAIL: %s\n", why);
        g_fail++;
    }
}

static void group_end(const char* name, bool want_native, bool want_refused) {
    const char* verdict = "ok";
    if (g_fail) verdict = "FAIL";
    else if (want_native && g_native == 0) verdict = "FAIL (no case ran natively)";
    else if (want_refused && g_refused == 0) verdict = "FAIL (no case was refused)";
    if (strcmp(verdict, "ok") != 0 && g_fail == 0) g_fail = 1;
    fprintf(st_out, "selftest %-46s runs=%-5u equal=%-5u with-native=%-5u without=%-5u refusals:", name, g_runs, g_runs - g_fail,
            g_native, g_refused);
    for (int r = 0; r < IDIOM_REASONS; r++) {
        if (g_refused_by[r]) fprintf(st_out, " %s=%llu", np2_idiom_reason[r], (unsigned long long)g_refused_by[r]);
    }
    fprintf(st_out, "  %s\n", verdict);
    fflush(st_out);
    st_runs    += g_runs;
    st_fail    += g_fail;
    st_native  += g_native;
    st_refused += g_refused;
    st_groups++;
    g_runs = g_fail = g_native = g_refused = 0;
    memset(g_refused_by, 0, sizeof(g_refused_by));
}

static tcase_t case_default(int pat) {
    tcase_t c = {.pat = pat, .entry = 0, .ip = 0x1100, .ds = 0x3000, .es = 0x4000, .ax = 0x1234, .bx = 5, .cx = 0x0204,
                 .dx = 0x5aa5, .si = 0x0100, .di = 0x0200, .df = false, .vmode = VM_PLAIN, .mut = -1, .mut_xor = 0,
                 .imm = {-1, -1, -1}, .tiles = 0, .selfmod = false, .expect = EX_ANY, .reason = -1};
    if (pat == P_B) {
        c.ds = 0x5000;
        c.bx = 0x0100;
        c.dx = 0x5a40; /* DL: 64 tiles */
        c.tiles = 9;
    }
    if (pat == P_C) {
        c.cx = 0x0040;
        c.di = 0x0900;
    }
    return c;
}

int idiomverify_selftest(FILE* out) {
    static const UINT8  cls[]  = {0, 1, 15, 16, 17, 31, 32, 255};
    static const UINT8  xors[] = {0x01, 0x02, 0x80};
    static const SINT32 small[] = {1, 2, 10, 20};
    const int           saved_enable = np2_idiom_enable;
    char                name[96];

    st_out = out;
    regions_init();
    s_base = malloc(s_total);
    s_init = malloc(s_total);
    s_on   = malloc(s_total);
    if (!s_base || !s_init || !s_on) {
        fprintf(out, "idiom-selftest: out of memory\n");
        return 1;
    }
    s_rng = 0x1234567;
    if (!base_setup()) {
        fprintf(out, "idiom-selftest: the common setup raised an exception\n");
        return 1;
    }
    buf_save(s_base);
    fprintf(out, "idiom-selftest: %s, paging %s, %zu state bytes compared per run, shadow verification %s\n",
            CPU_STAT_PM ? (CPU_STAT_VM86 ? "virtual-8086 mode" : "protected mode") : "real mode", CPU_STAT_PAGING ? "on" : "off",
            s_total, np2_idiom_verify ? "on" : "off");

    /* ---- rotation counts, inner counts, row counts */
    for (int pat = P_A; pat <= P_A3; pat++) {
        static const UINT8  chs[] = {0, 1, 3};
        static const UINT16 bxs[] = {0, 1, 2, 0x0101, 0xf005};
        for (size_t i = 0; i < sizeof(cls); i++) {
            for (size_t j = 0; j < sizeof(chs); j++) {
                for (size_t k = 0; k < sizeof(bxs) / sizeof(bxs[0]); k++) {
                    tcase_t c = case_default(pat);
                    c.cx      = (UINT16)((chs[j] << 8) | cls[i]);
                    c.bx      = bxs[k];
                    run_case(&c, 150);
                    run_case(&c, 6000);
                    c.vmode = VM_RMW;
                    c.es    = 0xa800;
                    run_case(&c, 6000);
                }
            }
        }
        snprintf(name, sizeof(name), "%s CL x CH x BX", s_pat[pat].name);
        group_end(name, true, false);
    }

    /* ---- SI and DI at the end of the segment and of a page */
    for (int pat = P_A; pat <= P_A3; pat++) {
        static const UINT16 sis[] = {0xfffe, 0xffff, 0x0fff, 0x0ffe, 0x0100};
        static const UINT16 dis[] = {0xfffe, 0xffff, 0x1fff, 0x1ffe, 0x0200};
        for (size_t i = 0; i < 5; i++) {
            for (size_t j = 0; j < 5; j++) {
                tcase_t c = case_default(pat);
                c.si      = sis[i];
                c.di      = dis[j];
                c.cx      = 0x0503;
                run_case(&c, 4000);
                c.es = 0xa800;
                run_case(&c, 4000);
                /* segments that do not start at a page boundary: the page that holds the end of the
                 * segment continues behind it */
                c.ds = 0x3001;
                c.es = 0x4003;
                run_case(&c, 4000);
                c.ds = 0x30ff;
                c.es = 0x3fff;
                run_case(&c, 4000);
            }
        }
        snprintf(name, sizeof(name), "%s SI/DI at segment and page ends", s_pat[pat].name);
        group_end(name, true, false);
    }

    /* ---- direction flag */
    for (int pat = P_A; pat < P_COUNT; pat++) {
        tcase_t c = case_default(pat);
        c.df      = true;
        if (PAT_SPRITE(pat)) {
            c.expect = EX_REFUSED;
            c.reason = IDIOM_R_DF;
        } else {
            c.expect = EX_NATIVE; /* B and C have no string instruction */
        }
        if (pat == P_A3) c.entry = 16;
        run_case(&c, 3000);
    }
    group_end("direction flag set (all patterns)", true, true);

    /* ---- destinations */
    for (int pat = P_A; pat < P_COUNT; pat++) {
        if (pat == P_B) continue;
        static const struct {
            UINT16 es, di;
            int    vmode, expect, reason;
        } dst[] = {
            {0x4000, 0x0200, VM_PLAIN, EX_NATIVE, -1},           /* plain RAM */
            {0x2000, 0x1140, VM_PLAIN, EX_REFUSED, IDIOM_R_DST}, /* the page of the code itself */
            {0x2000, 0x0fc0, VM_PLAIN, EX_NATIVE, -1},           /* the page in front of it, running into it */
            {0xa000, 0x0200, VM_PLAIN, EX_REFUSED, IDIOM_R_DST}, /* text VRAM */
            {0xa200, 0x0200, VM_PLAIN, EX_REFUSED, IDIOM_R_DST}, /* text attributes */
            {0xe800, 0x0200, VM_PLAIN, EX_REFUSED, IDIOM_R_DST}, /* ROM */
            {0xfd80, 0x0200, VM_PLAIN, EX_REFUSED, IDIOM_R_DST}, /* ROM */
            {0xc000, 0x0200, VM_PLAIN, EX_ANY, -1},              /* EMS page frame / option ROM area */
            {0x0000, 0x0440, VM_PLAIN, EX_ANY, -1},              /* page 0 (address 0457 is write protected) */
            {0xffff, 0x0200, VM_PLAIN, EX_ANY, -1},              /* above 1 MB */
            {0xa800, 0x0200, VM_PLAIN, EX_NATIVE, -1},           /* graphics VRAM, plain */
            {0xb000, 0x7f00, VM_PLAIN, EX_NATIVE, -1},           /* ... running from one plane into the next */
            {0xb800, 0x7f00, VM_PLAIN, EX_NATIVE, -1},           /* ... running out of the last plane block */
            {0xe000, 0x0200, VM_PLAIN, EX_ANY, -1},              /* the fourth plane */
            {0xa800, 0x0200, VM_TDW, EX_NATIVE, -1},             /* GRCG TDW */
            {0xa800, 0x0200, VM_RMW, EX_NATIVE, -1},             /* GRCG RMW */
            {0xa800, 0x0200, VM_EGC, EX_NATIVE, -1},             /* EGC */
            {0xa800, 0x0200, VM_256, EX_REFUSED, IDIOM_R_DST},   /* 256-colour mapping */
        };
        for (size_t i = 0; i < sizeof(dst) / sizeof(dst[0]); i++) {
            tcase_t c = case_default(pat);
            c.es      = dst[i].es;
            c.di      = dst[i].di;
            c.vmode   = dst[i].vmode;
            c.expect  = dst[i].expect;
            c.reason  = dst[i].reason;
            c.cx      = (pat == P_C) ? 0x0100 : 0x0603;
            c.bx      = 0x0040;
            if (c.es == 0x2000 && c.di == 0x1140) {
                /* few enough rows / words to stay inside the page of the code */
                c.bx = 8;
                if (pat == P_C) c.cx = 0x0020;
            }
            if (pat == P_C) {
                /* the source lies in ES as well: 256 bytes in front of the destination, or (own code
                 * segment) outside the page of the code; a refusal can name either of the two */
                c.si = (c.es == 0x2000) ? 0x4000 : (UINT16)(c.di - 0x0100);
                if (c.es != 0x2000) c.reason = -1;
            }
            if (pat == P_A3) c.entry = 16;
            run_case(&c, 5000);
        }
        snprintf(name, sizeof(name), "%s destinations", s_pat[pat].name);
        group_end(name, true, true);
    }

    /* ---- sources that are not plain RAM */
    for (int pat = P_A; pat <= P_B; pat++) {
        static const UINT16 dss[] = {0xa800, 0xa000, 0xfd80};
        for (size_t i = 0; i < 3; i++) {
            tcase_t c = case_default(pat);
            c.ds      = dss[i];
            c.tiles   = 0;
            c.expect  = EX_REFUSED;
            c.reason  = IDIOM_R_SRC;
            if (pat == P_A3) c.entry = 16;
            run_case(&c, 3000);
        }
    }
    group_end("source in VRAM, text VRAM, ROM (A.., B)", false, true);

    /* ---- C: self-modification: the loop copies other strides over itself */
    {
        tcase_t c = case_default(P_C);
        c.es      = 0x2000;
        c.si      = 0x3000;
        c.di      = c.ip;
        c.imm[0] = c.imm[1] = 0x02;
        c.cx                = 40;
        c.selfmod           = true;
        c.expect            = EX_REFUSED;
        c.reason            = IDIOM_R_DST;
        run_case(&c, 3000);
        /* the sprite loops storing over their own code */
        for (int pat = P_A; pat <= P_A3; pat++) {
            tcase_t s = case_default(pat);
            s.es      = 0x2000;
            s.di      = (UINT16)(s.ip + (pat == P_A3 ? 16 : 0) + 4);
            s.expect  = EX_REFUSED; /* the first store destroys the loop: one refusal, for the destination
                                     * or (paging: first touch of the source page) for the source */
            if (pat == P_A3) s.entry = 16;
            run_case(&s, 3000);
        }
    }
    group_end("writes into the loop's own code", false, true);

    /* ---- every clock budget: the idiom has to stop where the interpreter stops */
    {
        static const struct {
            int    pat;
            UINT16 es;
            int    vmode, max;
        } sw[] = {
            {P_A, 0x4000, VM_PLAIN, 420},  {P_A, 0xa800, VM_RMW, 420},   {P_A_BL, 0xa800, VM_TDW, 300}, {P_A_BH, 0x4000, VM_PLAIN, 300},
            {P_A2, 0x4000, VM_PLAIN, 300}, {P_A2, 0xa800, VM_EGC, 300},  {P_A3, 0x4000, VM_PLAIN, 480}, {P_A3, 0xa800, VM_PLAIN, 480},
            {P_B, 0x4000, VM_PLAIN, 260},  {P_C, 0x4000, VM_PLAIN, 200}, {P_C, 0xa800, VM_PLAIN, 200},  {P_C, 0xa800, VM_EGC, 200},
        };
        for (size_t i = 0; i < sizeof(sw) / sizeof(sw[0]); i++) {
            tcase_t c = case_default(sw[i].pat);
            c.es      = sw[i].es;
            c.vmode   = sw[i].vmode;
            if (sw[i].pat == P_A3) c.entry = 16;
            for (SINT32 b = 1; b <= sw[i].max; b++) run_case(&c, b);
            snprintf(name, sizeof(name), "%s es=%04x vmode=%d budgets 1..%d", s_pat[sw[i].pat].name, sw[i].es, sw[i].vmode, sw[i].max);
            group_end(name, true, true);
        }
    }

    /* ---- a budget smaller than one iteration */
    for (int pat = P_A; pat < P_COUNT; pat++) {
        for (size_t i = 0; i < sizeof(small) / sizeof(small[0]); i++) {
            tcase_t c = case_default(pat);
            c.tiles   = 0;
            c.expect  = EX_REFUSED;
            c.reason  = IDIOM_R_CLOCK;
            if (pat == P_A3) c.entry = 16;
            run_case(&c, small[i]);
        }
    }
    group_end("budget smaller than one iteration", false, true);

    /* ---- one byte of the pattern changed */
    for (int pat = P_A; pat < P_COUNT; pat++) {
        const pattern_t* p = &s_pat[pat];
        for (int off = 0; off < p->len; off++) {
            if (off >= p->skip_lo && off < p->skip_hi) continue;
            const bool wild = (off == p->wild[0] || off == p->wild[1] || off == p->wild[2]);
            for (size_t i = 0; i < sizeof(xors); i++) {
                tcase_t c = case_default(pat);
                c.mut     = off;
                c.mut_xor = xors[i];
                c.expect  = wild ? EX_NATIVE : EX_NOKIND;
                if (pat == P_A3) c.entry = 16;
                run_case(&c, 1500);
            }
        }
        snprintf(name, sizeof(name), "%s one byte changed (%d bytes x 3)", p->name, p->len - (p->skip_hi - p->skip_lo));
        group_end(name, pat != P_B, true);
    }

    /* ---- B: tile pointer, count and the other registers at their ends */
    {
        static const UINT16 bxs[]   = {0, 1, 0x0ffe, 0xfffe, 0xffff, 0x0100};
        static const UINT8  dls[]   = {0, 1, 2, 0x80};
        static const int    tiles[] = {0, 3, -1, 7};
        static const UINT16 sds[][2] = {{0x0010, 0x0020}, {0xfffe, 0xffff}, {0xffff, 0xfffe}};
        for (size_t i = 0; i < 6; i++) {
            for (size_t j = 0; j < 4; j++) {
                for (size_t k = 0; k < 4; k++) {
                    for (size_t m = 0; m < 3; m++) {
                        tcase_t c = case_default(P_B);
                        c.bx      = bxs[i];
                        c.dx      = (UINT16)(0x7700 | dls[j]);
                        c.tiles   = tiles[k];
                        c.si      = sds[m][0];
                        c.di      = sds[m][1];
                        run_case(&c, 9000);
                        run_case(&c, 100);
                        c.ds = 0x4ff1; /* not page aligned; the flags lie in the segment 5000 that follows */
                        run_case(&c, 9000);
                    }
                }
            }
        }
        group_end("B(tilescan) BX x DL x tiles x SI/DI", true, true);
    }

    /* ---- C: count, pointers, strides */
    {
        static const UINT16 cxs[]    = {0, 1, 2, 300};
        static const UINT16 sds[][2] = {{0x0100, 0x0900}, {0xfffe, 0x0200}, {0x0200, 0xffff}, {0x0fff, 0x1fff}, {0x0300, 0x0301}, {0x0301, 0x0300}};
        static const int    imms[][2] = {{0x50, 0x50}, {0xb0, 0xb0}, {0x00, 0x00}, {0x01, 0x01}, {0x02, 0x7f}, {0x80, 0x02}};
        static const UINT16 ess[]    = {0x4000, 0xa800, 0x3ff1};
        for (size_t i = 0; i < 4; i++) {
            for (size_t j = 0; j < 6; j++) {
                for (size_t k = 0; k < 6; k++) {
                    for (size_t m = 0; m < 3; m++) {
                        tcase_t c = case_default(P_C);
                        c.cx      = cxs[i];
                        c.si      = sds[j][0];
                        c.di      = sds[j][1];
                        c.imm[0]  = imms[k][0];
                        c.imm[1]  = imms[k][1];
                        c.es      = ess[m];
                        run_case(&c, 9000);
                    }
                }
            }
        }
        group_end("C(vramcopy) CX x SI/DI x strides x RAM/VRAM", true, false);
    }

    /* ---- the pattern at the end of a page and of the code segment; execution entering in its middle */
    for (int pat = P_A; pat < P_COUNT; pat++) {
        const pattern_t* p = &s_pat[pat];
        const UINT16     ips[] = {(UINT16)(0x2000 - p->len + 6), (UINT16)(0x2000 - 3), (UINT16)(0x2000 - p->len), (UINT16)(0x10000 - p->len),
                                  (UINT16)(0x10000 - p->len - 1), (UINT16)(0x10000 - p->len - 2), (UINT16)(0x10000 - p->len + 3), 0x0000};
        for (size_t i = 0; i < sizeof(ips) / sizeof(ips[0]); i++) {
            tcase_t c = case_default(pat);
            c.ip      = ips[i];
            c.si      = 0x4100; /* away from the code */
            if (pat == P_A3) c.entry = 16;
            run_case(&c, 3000);
        }
        for (int e = 1; e < p->len; e++) {
            /* entries at instruction boundaries only */
            static const UINT8 starts[P_COUNT][24] = {
                [P_A]    = {1, 3, 5, 7, 9, 11, 12, 14, 16, 18, 21, 23, 26, 28, 29},
                [P_A_BL] = {1, 3, 5, 7, 9, 11, 12, 14, 16, 18, 21, 23, 26, 28, 30},
                [P_A_BH] = {1, 3, 5, 7, 9, 11, 12, 14, 16, 18, 21, 23, 26, 28, 29},
                [P_A2]   = {1, 3, 5, 7, 9, 11, 12, 14, 16},
                [P_A3]   = {1, 3, 5, 7, 9, 11, 12, 14, 17, 19, 21, 28, 30, 34, 35, 37, 39, 41, 42, 44, 47, 49, 50},
                [P_B]    = {3, 5, 44, 47, 50, 51, 53},
                [P_C]    = {3, 6, 9, 12},
            };
            bool is_start = false;
            for (int q = 0; q < 24; q++) is_start |= (starts[pat][q] == e);
            if (!is_start) continue;
            tcase_t c = case_default(pat);
            c.entry   = e;
            if (PAT_SPRITE(pat)) c.cx = 0x0604; /* enough iterations left after the first touch of the pages */
            c.expect = EX_NATIVE;
            run_case(&c, 3000);
        }
        snprintf(name, sizeof(name), "%s at page/segment ends, entered mid-loop", p->name);
        group_end(name, true, false);
    }

    np2_idiom_enable = saved_enable;
    fprintf(out, "idiom-selftest: %u groups, %u runs (each: idioms on and off from the same state, final states compared), "
                 "%u with native execution, %u without, %u FAILED\n",
            st_groups, st_runs, st_native, st_refused, st_fail);
    return st_fail ? 1 : 0;
}
