/*
 * fuzz.c - random differential fuzzer: fast interpreter path (np21w/i386c/ia32/fastexec.c) against the
 * generic interpreter. Independent of tools/hostsim/fastfuzz.c; it takes that file's place in the link
 * (same entry point hostsim_fastfuzz(), called by hostsim.c after the last frame). See NOTES.md.
 *
 * Principle
 *   The machine is taken as it is after the frame loop (real mode after power-on, V86 mode with paging
 *   from the stage 1 state). EVERY writable page of the process (the emulator's .data/.bss, the heap, the
 *   extended memory block, the disk image, the C library's data) is copied once ("pristine") and write
 *   protected. A write faults, the SIGSEGV handler notes the page and unprotects it. So after any piece of
 *   emulator code the exact set of modified pages is known, they can be compared and put back cheaply, and
 *   nothing a test does can leak into the next one.
 *
 *   One test = pristine -> set-up(seed, index) -> S0, then
 *     A: generic interpreter only (np2_fastexec_enable = 0), one slice: ia32() until CPU_REMCLOCK <= 0;
 *     B: back to pristine, the same set-up again (it is deterministic), then
 *        "single" tests (clock budget 1 = one instruction): fastexec_test_step(); if it returns 0, every
 *                  byte of the process must be what it was at S0 (minus a list of caches/statistics), and
 *                  the generic interpreter then executes the instruction; if it returns 1 the instruction
 *                  is done;
 *        "slice" tests (budget > 1, instruction sequences and loops): ia32() with np2_fastexec_enable = 1,
 *                  i.e. the real exec_allstep() integration, idle-loop skip included.
 *     Then every page dirtied by A or B is compared: all CPU state, guest memory, VRAM, device state,
 *     np21w's TLB, idle-skip state and counters, instruction counters ... everything except a short list
 *     of excluded symbols (fuzz_excl[]).
 *
 * Environment (hostsim.c has no options for us):
 *   FUZZ_MODE=fast|gg     gg: B is the generic interpreter too (self test: must report 0 differences)
 *   FUZZ_START=<n>        first test index (default 0); --fastfuzz <N> gives the count, --fastfuzz-seed the seed
 *   FUZZ_ONE=<n>          run only test n, verbosely (reproduce)
 *   FUZZ_KIND=<s,q,l>     percentages of single / sequence / loop tests (default 70,20,10)
 *   FUZZ_BUDGET=<n>       override the clock budget of slice tests (minimising)
 *   FUZZ_OUT=<file>       report file (default stderr)
 *   FUZZ_TRACE=1          with FUZZ_ONE: list the instructions the generic interpreter executes
 *   FUZZ_NOEVENT=1        no paging / A20 events in the set-up
 *   FUZZ_MAXREP=<n>       detailed reports per signature (default 2)
 */
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

#include "cpucore.h"
#include "pccore.h"
#include "iocore.h"
#include "hostsim.h"
#include "fastexec.h"
#include "idleskip.h"

bool hostsim_fastfuzz(uint64_t count, uint64_t seed, unsigned vram_percent);
void __real_exit(int code) __attribute__((noreturn));
void __wrap_exit(int code) __attribute__((noreturn));

/* ================================================================================================
 * private state: everything the fuzzer itself changes lives in one mmap()ed block that is not tracked
 * ============================================================================================== */

#define PG 4096u
#define MAXREG 256
#define MAXSYM 8192
#define MAXDIFF 48
#define MAXSIG 512
#define MAXSAVE 3072 /* pages a run may dirty and still be compared */

typedef struct {
    uintptr_t lo, hi;
    uint32_t  pg0;  /* index of its first page */
    uint8_t*  copy; /* pristine contents */
    char      name[40];
} region_t;

typedef struct {
    uintptr_t addr;
    uint32_t  size;
    char      name[44];
} sym_t;

typedef struct {
    uint32_t n;
    uint32_t pi[MAXSAVE];
    uint8_t* data; /* n * PG */
    uint32_t* slot; /* per page: index + 1, 0 = not in the set */
} pageset_t;

typedef struct {
    uintptr_t addr;
    uint8_t   a, b;
} diff_t;

typedef struct {
    char     key[120];
    uint64_t count;
    uint64_t first;
} fsig_t;

enum { K_SINGLE = 0, K_SEQ, K_LOOP };
enum { PH_IDLE = 0, PH_SETUP_A, PH_A, PH_SETUP_B, PH_B, PH_TRACE };

typedef struct {
    uint8_t len, npfx, o66, a67, rep, lock;
    int8_t  seg;
    uint8_t op, op2;
    uint8_t has_modrm, modrm, modrm_pos;
    uint8_t disp_pos, disp_size;
    uint8_t imm_pos;
    uint16_t fmt;
} insn_t;

typedef struct {
    int      kind;
    int      budget;
    uint32_t cs, ip;
    insn_t   first;
    uint8_t  code[64];
    unsigned ncode;
    char     note[200];
} test_t;

typedef struct {
    /* tracker */
    region_t  reg[MAXREG];
    int       nreg;
    uint32_t  npages;
    uint8_t*  pgst;   /* per page: PG_DIRTY, PG_HOT */
    uint32_t* dirty;  /* page indices */
    uint32_t  ndirty;
    uint32_t* hotlist;
    uint32_t  nhot;
    uint32_t* dcount; /* how often a page was dirty (hot page detection) */
    uint8_t** mask;   /* per page: NULL or PG bytes; bit0 = not compared A/B, bit1 = not compared on bail */
    volatile int tracking, in_test, phase;
    jmp_buf   crash_jmp;
    uintptr_t crash_addr, crash_ip;
    int       crash_kind; /* 1 SEGV, 2 alarm, 3 exit() */
    /* symbols */
    sym_t*    sym;
    int       nsym;
    uintptr_t bias;
    /* sets */
    pageset_t setA, setS;
    /* rng */
    uint64_t rng;
    /* config */
    int      mode_gg, verbose, trace, noevent, maxrep;
    int      pct_single, pct_seq;
    int      budget_override;
    int      out;
    uint64_t seed, cur;
    /* results */
    diff_t   diff[MAXDIFF];
    int      ndiff;
    uint64_t ndiff_total;
    fsig_t    sig[MAXSIG];
    int      nsig;
    uint64_t n_tests, n_exec, n_bail, n_zero, n_slice, n_skip, n_big, n_crashA, n_crashB, n_mismatch, n_bailchg, n_gate;
    uint64_t n_kind[3], n_panic;
    uint64_t why[FXW_MAX], n_dev, n_slowp, n_idle, n_event, n_event_exec, n_grcg;
    uint8_t  zero_op[2][256];
    int      pct_vram;
    int      t_event, t_grcg;
    int      msgbox0;
    unsigned long skips0;
    uint64_t pages_total;
    I386STAT cpu0, cpuA, cpuB;
    UINT8    code0[32];
    int      b_exec; /* single test: fast path executed the instruction */
    int      is_v86, is_paging;
    UINT16   warm_seg;
    int      warm_ok;
    unsigned long long why0[FXW_MAX];
    unsigned long long opexec[2][256], opbail[2][256];
    unsigned long long opexec66[2][256];
    /* verified coverage: the bytes at CS:IP were checked against the generated instruction right before the step */
    uint32_t vexec[4][256], vbail[4][256], vdev[4][256], vslow[4][256]; /* [0] one-byte [1] 0F [2] 66 one-byte [3] 66 0F */
    uint32_t vsub[2][256][16];  /* [66][one-byte opcode with ModRM][/r + 8 * register form] */
    uint32_t vsubdev[2][256][16];
    uint64_t n_verified, n_unverified;
    int      extra;
    int      zlog;
    unsigned alarm_s;
    int      t_cswrap;
    UINT32   wrap_ip;
    UINT8    wrap_gen[12], wrap_host[12];
    uint64_t n_cswrap, n_fb, n_fakev86;
} FZ;

static FZ* Z; /* set once, before the snapshot */

#define PG_DIRTY 1
#define PG_HOT   2

/* ---- output without stdio state (stdio buffers are tracked memory) */
static void out(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char* fmt, ...) {
    char    buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 1) n = sizeof(buf) - 1;
    if (n > 0) {
        ssize_t r = write(Z ? Z->out : 2, buf, (size_t)n);
        (void)r;
    }
}

/* ================================================================================================
 * dirty page tracker
 * ============================================================================================== */

static region_t* find_region(uintptr_t a) {
    FZ* z = Z;
    int lo = 0, hi = z->nreg - 1;
    while (lo <= hi) {
        int       m = (lo + hi) / 2;
        region_t* r = &z->reg[m];
        if (a < r->lo) hi = m - 1;
        else if (a >= r->hi) lo = m + 1;
        else return r;
    }
    return NULL;
}

static inline uint8_t* pg_addr(uint32_t pi) {
    FZ* z = Z;
    /* regions are few; pg0 ascending */
    int lo = 0, hi = z->nreg - 1;
    while (lo < hi) {
        int m = (lo + hi + 1) / 2;
        if (z->reg[m].pg0 <= pi) lo = m;
        else hi = m - 1;
    }
    return (uint8_t*)(z->reg[lo].lo + (uintptr_t)(pi - z->reg[lo].pg0) * PG);
}
static inline uint8_t* pg_pristine(uint32_t pi) {
    FZ* z = Z;
    int lo = 0, hi = z->nreg - 1;
    while (lo < hi) {
        int m = (lo + hi + 1) / 2;
        if (z->reg[m].pg0 <= pi) lo = m;
        else hi = m - 1;
    }
    return z->reg[lo].copy + (uintptr_t)(pi - z->reg[lo].pg0) * PG;
}

static void on_fault(int sig, siginfo_t* si, void* ucv) {
    ucontext_t* uc = (ucontext_t*)ucv;
    FZ*         z  = Z;
    uintptr_t   a  = (uintptr_t)si->si_addr;

    if (sig == SIGSEGV && z->tracking && (uc->uc_mcontext.gregs[REG_ERR] & 2)) {
        region_t* r = find_region(a);
        if (r) {
            uint32_t pi = r->pg0 + (uint32_t)((a - r->lo) / PG);
            if (!(z->pgst[pi] & PG_DIRTY)) {
                z->pgst[pi] |= PG_DIRTY;
                z->dirty[z->ndirty++] = pi;
                mprotect((void*)(a & ~(uintptr_t)(PG - 1)), PG, PROT_READ | PROT_WRITE);
                return;
            }
        }
    }
    z->crash_addr = a;
    z->crash_ip   = (uintptr_t)uc->uc_mcontext.gregs[REG_EIP];
    z->crash_kind = (sig == SIGALRM) ? 2 : 1;
    if (z->in_test) longjmp(z->crash_jmp, 1);
    out("fuzz: fatal signal %d outside a test, addr %p ip %p\n", sig, (void*)a, (void*)z->crash_ip);
    _exit(70);
}

void __wrap_exit(int code) {
    FZ* z = Z;
    if (z && z->in_test) {
        z->crash_kind = 3;
        z->crash_addr = (uintptr_t)code;
        longjmp(z->crash_jmp, 1);
    }
    __real_exit(code);
}

/* put every dirty page back to its pristine contents and protect it again */
static void restore_all(void) {
    FZ* z = Z;
    for (uint32_t i = 0; i < z->ndirty; i++) {
        uint32_t pi = z->dirty[i];
        uint8_t* p  = pg_addr(pi);
        memcpy(p, pg_pristine(pi), PG);
        if (!(z->pgst[pi] & PG_HOT)) {
            mprotect(p, PG, PROT_READ);
            z->pgst[pi] &= (uint8_t)~PG_DIRTY;
        }
    }
    z->ndirty = 0;
    for (uint32_t i = 0; i < z->nhot; i++) z->dirty[z->ndirty++] = z->hotlist[i];
}

static void set_clear(pageset_t* s) {
    for (uint32_t i = 0; i < s->n; i++) s->slot[s->pi[i]] = 0;
    s->n = 0;
}
/* copy the dirty pages; returns 0 when there are too many */
static int set_save(pageset_t* s) {
    FZ* z = Z;
    set_clear(s);
    if (z->ndirty > MAXSAVE) return 0;
    for (uint32_t i = 0; i < z->ndirty; i++) {
        uint32_t pi = z->dirty[i];
        s->pi[i] = pi;
        memcpy(s->data + (size_t)i * PG, pg_addr(pi), PG);
        s->slot[pi] = i + 1;
    }
    s->n = z->ndirty;
    return 1;
}

static void diff_page(const uint8_t* a, const uint8_t* b, const uint8_t* m, int bit, uintptr_t addr) {
    FZ* z = Z;
    if (memcmp(a, b, PG) == 0) return;
    for (uint32_t i = 0; i < PG; i++) {
        if (a[i] != b[i] && !(m && (m[i] & bit))) {
            if (z->ndiff < MAXDIFF) {
                z->diff[z->ndiff].addr = addr + i;
                z->diff[z->ndiff].a    = a[i];
                z->diff[z->ndiff].b    = b[i];
                z->ndiff++;
            }
            z->ndiff_total++;
        }
    }
}

/* live state against a saved set (pages not in the set: pristine); bit selects the exclusion mask */
static void compare_with(pageset_t* s, int bit) {
    FZ* z = Z;
    z->ndiff = 0;
    z->ndiff_total = 0;
    for (uint32_t i = 0; i < z->ndirty; i++) {
        uint32_t       pi = z->dirty[i];
        const uint8_t* a  = s->slot[pi] ? s->data + (size_t)(s->slot[pi] - 1) * PG : pg_pristine(pi);
        diff_page(a, pg_addr(pi), z->mask[pi], bit, (uintptr_t)pg_addr(pi));
    }
    for (uint32_t i = 0; i < s->n; i++) {
        uint32_t pi = s->pi[i];
        if (z->pgst[pi] & PG_DIRTY) continue; /* done above */
        diff_page(s->data + (size_t)i * PG, pg_pristine(pi), z->mask[pi], bit, (uintptr_t)pg_addr(pi));
    }
}

static void mask_range(uintptr_t lo, uintptr_t hi, int bits) {
    FZ* z = Z;
    for (uintptr_t a = lo; a < hi; a++) {
        region_t* r = find_region(a);
        if (!r) continue;
        uint32_t pi = r->pg0 + (uint32_t)((a - r->lo) / PG);
        if (!z->mask[pi]) {
            z->mask[pi] = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (z->mask[pi] == MAP_FAILED) _exit(71);
        }
        z->mask[pi][a & (PG - 1)] |= (uint8_t)bits;
    }
}

/* ---- symbols (nm of our own executable) */
static const sym_t* sym_find(uintptr_t a) {
    FZ* z = Z;
    int lo = 0, hi = z->nsym - 1, best = -1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (z->sym[m].addr <= a) {
            best = m;
            lo   = m + 1;
        } else hi = m - 1;
    }
    if (best < 0) return NULL;
    if (a >= z->sym[best].addr + (z->sym[best].size ? z->sym[best].size : 1)) return NULL;
    return &z->sym[best];
}
static const sym_t* sym_byname(const char* name) {
    FZ* z = Z;
    for (int i = 0; i < z->nsym; i++)
        if (!strcmp(z->sym[i].name, name)) return &z->sym[i];
    return NULL;
}

static const char* core_field(uint32_t off, char* buf, size_t n) {
    static const char* const rn[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
    static const char* const sn[6] = {"es", "cs", "ss", "ds", "fs", "gs"};
#define FLD(f) (off >= offsetof(I386STAT, f) && off < offsetof(I386STAT, f) + sizeof(((I386STAT*)0)->f))
    if (FLD(cpu_regs.reg)) {
        uint32_t o = off - offsetof(I386STAT, cpu_regs.reg);
        snprintf(buf, n, "%s+%u", rn[o / 4], (unsigned)(o % 4));
    } else if (FLD(cpu_regs.sreg)) {
        uint32_t o = off - offsetof(I386STAT, cpu_regs.sreg);
        snprintf(buf, n, "sel.%s+%u", o / 2 < 6 ? sn[o / 2] : "?", (unsigned)(o % 2));
    } else if (FLD(cpu_regs.eflags)) snprintf(buf, n, "eflags+%u", (unsigned)(off - offsetof(I386STAT, cpu_regs.eflags)));
    else if (FLD(cpu_regs.eip)) snprintf(buf, n, "eip+%u", (unsigned)(off - offsetof(I386STAT, cpu_regs.eip)));
    else if (FLD(cpu_regs.prev_eip)) snprintf(buf, n, "prev_eip+%u", (unsigned)(off - offsetof(I386STAT, cpu_regs.prev_eip)));
    else if (FLD(cpu_regs.prev_esp)) snprintf(buf, n, "prev_esp+%u", (unsigned)(off - offsetof(I386STAT, cpu_regs.prev_esp)));
    else if (FLD(cpu_stat.sreg)) {
        uint32_t o = off - offsetof(I386STAT, cpu_stat.sreg);
        snprintf(buf, n, "desc.%s+%u", o / sizeof(descriptor_t) < 6 ? sn[o / sizeof(descriptor_t)] : "?", (unsigned)(o % sizeof(descriptor_t)));
    } else if (FLD(cpu_stat.ovflag)) snprintf(buf, n, "ovflag+%u", (unsigned)(off - offsetof(I386STAT, cpu_stat.ovflag)));
    else if (FLD(cpu_stat.backout_sp)) snprintf(buf, n, "backout_sp");
    else if (FLD(remainclock)) snprintf(buf, n, "remainclock+%u", (unsigned)(off - offsetof(I386STAT, remainclock)));
    else if (FLD(baseclock)) snprintf(buf, n, "baseclock+%u", (unsigned)(off - offsetof(I386STAT, baseclock)));
    else if (FLD(cpu_inst)) snprintf(buf, n, "cpu_inst+%u", (unsigned)(off - offsetof(I386STAT, cpu_inst)));
    else if (FLD(cpu_stat)) snprintf(buf, n, "cpu_stat+%u", (unsigned)(off - offsetof(I386STAT, cpu_stat)));
    else if (FLD(cpu_sysregs)) snprintf(buf, n, "cpu_sysregs+%u", (unsigned)(off - offsetof(I386STAT, cpu_sysregs)));
    else snprintf(buf, n, "+0x%x", (unsigned)off);
#undef FLD
    return buf;
}

/* name of an address: symbol+offset, guest memory address, or region name */
static const char* addr_name(uintptr_t a, char* buf, size_t n, int coarse) {
    FZ* z = Z;
    if (a >= (uintptr_t)&i386core.s && a < (uintptr_t)&i386core.s + sizeof(i386core.s)) {
        char f[48];
        core_field((uint32_t)(a - (uintptr_t)&i386core.s), f, sizeof(f));
        if (coarse) {
            char* p = strchr(f, '+');
            if (p) *p = 0;
        }
        snprintf(buf, n, "cpu.%s", f);
        return buf;
    }
    if (a >= (uintptr_t)mem && a < (uintptr_t)mem + sizeof(mem)) {
        if (coarse) snprintf(buf, n, "mem[%s]", (a - (uintptr_t)mem) < 0xa0000 ? "ram" : ((a - (uintptr_t)mem) < 0x100000 ? "a0000-fffff" : "vram2+"));
        else snprintf(buf, n, "mem[%05x]", (unsigned)(a - (uintptr_t)mem));
        return buf;
    }
    if (CPU_EXTMEM && a >= (uintptr_t)CPU_EXTMEM && a < (uintptr_t)CPU_EXTMEM + CPU_EXTMEMSIZE) {
        if (coarse) snprintf(buf, n, "extmem");
        else snprintf(buf, n, "extmem[%06x]", (unsigned)(a - (uintptr_t)CPU_EXTMEM + 0x100000));
        return buf;
    }
    const sym_t* s = sym_find(a - z->bias);
    if (s) {
        if (coarse) snprintf(buf, n, "%s", s->name);
        else snprintf(buf, n, "%s+0x%x", s->name, (unsigned)(a - z->bias - s->addr));
        return buf;
    }
    region_t* r = find_region(a);
    if (coarse) snprintf(buf, n, "<%s>", r ? r->name : "?");
    else snprintf(buf, n, "<%s>+0x%lx", r ? r->name : "?", (unsigned long)(r ? a - r->lo : a));
    return buf;
}

/* ================================================================================================
 * tracker set-up: all writable private mappings
 * ============================================================================================== */

static void add_region(uintptr_t lo, uintptr_t hi, const char* name) {
    FZ* z = Z;
    if (hi <= lo) return;
    if (z->nreg >= MAXREG) {
        out("fuzz: too many regions\n");
        _exit(72);
    }
    region_t* r = &z->reg[z->nreg++];
    r->lo = lo;
    r->hi = hi;
    snprintf(r->name, sizeof(r->name), "%s", name);
}

static void tracker_init(void) {
    FZ*   z  = Z;
    FILE* f  = fopen("/proc/self/maps", "r");
    char  line[512];
    uintptr_t tp = (uintptr_t)__builtin_thread_pointer();
    uintptr_t zlo = (uintptr_t)z, zhi = (uintptr_t)z + sizeof(FZ);
    static char mapsbuf[65536]; /* read everything first: fgets must not allocate between lines */
    size_t      len;

    if (!f) _exit(73);
    setvbuf(f, NULL, _IONBF, 0);
    len = fread(mapsbuf, 1, sizeof(mapsbuf) - 1, f);
    fclose(f);
    mapsbuf[len] = 0;
    for (char* p = mapsbuf; *p;) {
        char* e = strchr(p, '\n');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l >= sizeof(line)) l = sizeof(line) - 1;
        memcpy(line, p, l);
        line[l] = 0;
        p = e ? e + 1 : p + l;

        unsigned long lo, hi;
        char          perm[8], name[256] = "";
        if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %255[^\n]", &lo, &hi, perm, name) < 3) continue;
        if (perm[0] != 'r' || perm[1] != 'w' || perm[3] != 'p') continue;
        if (strstr(name, "[stack]") || strstr(name, "[vvar]") || strstr(name, "[vdso]")) continue;
        const char* base = strrchr(name, '/');
        base = base ? base + 1 : (name[0] ? name : "anon");
        /* cut out our own block and the pages of the thread control block (the kernel writes there: rseq) */
        {
            uintptr_t cut[2][2] = {{zlo & ~(uintptr_t)(PG - 1), (zhi + PG - 1) & ~(uintptr_t)(PG - 1)},
                                   {(tp & ~(uintptr_t)(PG - 1)) - PG, (tp & ~(uintptr_t)(PG - 1)) + 2 * PG}};
            uintptr_t seg[4][2];
            int       ns = 1;
            seg[0][0] = lo;
            seg[0][1] = hi;
            for (int c = 0; c < 2; c++) {
                int n0 = ns;
                for (int i = 0; i < n0; i++) {
                    uintptr_t a = seg[i][0], b = seg[i][1];
                    if (cut[c][0] < b && cut[c][1] > a) {
                        seg[i][1] = (cut[c][0] > a) ? cut[c][0] : a;
                        if (cut[c][1] < b && ns < 4) {
                            seg[ns][0] = cut[c][1];
                            seg[ns][1] = b;
                            ns++;
                        }
                    }
                }
            }
            for (int i = 0; i < ns; i++) add_region(seg[i][0], seg[i][1], base);
        }
    }
    /* sort by address */
    for (int i = 1; i < z->nreg; i++) {
        region_t t = z->reg[i];
        int      j = i;
        while (j > 0 && z->reg[j - 1].lo > t.lo) {
            z->reg[j] = z->reg[j - 1];
            j--;
        }
        z->reg[j] = t;
    }
    uint32_t np = 0;
    size_t   total = 0;
    for (int i = 0; i < z->nreg; i++) {
        z->reg[i].pg0 = np;
        np += (uint32_t)((z->reg[i].hi - z->reg[i].lo) / PG);
        total += z->reg[i].hi - z->reg[i].lo;
    }
    z->npages = np;
#define PRIV(n) mmap(NULL, (n), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0)
    z->pgst      = PRIV(np);
    z->dirty     = PRIV((size_t)(np + 16) * 4);
    z->hotlist   = PRIV((size_t)(np + 16) * 4);
    z->dcount    = PRIV((size_t)np * 4);
    z->mask      = PRIV((size_t)np * sizeof(uint8_t*));
    z->setA.slot = PRIV((size_t)np * 4);
    z->setS.slot = PRIV((size_t)np * 4);
    z->setA.data = PRIV((size_t)MAXSAVE * PG);
    z->setS.data = PRIV((size_t)MAXSAVE * PG);
    uint8_t* copy = PRIV(total);
    if (z->pgst == MAP_FAILED || z->dirty == MAP_FAILED || z->mask == MAP_FAILED || z->setA.data == MAP_FAILED ||
        z->setS.data == MAP_FAILED || copy == MAP_FAILED || z->setA.slot == MAP_FAILED || z->setS.slot == MAP_FAILED) {
        out("fuzz: out of memory for the tracker\n");
        _exit(74);
    }
    for (int i = 0; i < z->nreg; i++) {
        z->reg[i].copy = copy;
        copy += z->reg[i].hi - z->reg[i].lo;
    }
}

/* take the pristine copy and protect everything */
static void tracker_arm(void) {
    FZ* z = Z;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_fault;
    sa.sa_flags     = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGALRM, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    for (int i = 0; i < z->nreg; i++) {
        memcpy(z->reg[i].copy, (void*)z->reg[i].lo, z->reg[i].hi - z->reg[i].lo);
    }
    for (int i = 0; i < z->nreg; i++) {
        if (mprotect((void*)z->reg[i].lo, z->reg[i].hi - z->reg[i].lo, PROT_READ) != 0) {
            out("fuzz: mprotect failed for %s\n", z->reg[i].name);
            _exit(75);
        }
    }
    z->ndirty   = 0;
    z->tracking = 1;
}

/* pages dirty in most runs stay writable: no fault, always copied back */
static void promote_hot(uint64_t runs) {
    FZ* z = Z;
    restore_all();
    for (uint32_t pi = 0; pi < z->npages; pi++) {
        if (!(z->pgst[pi] & PG_HOT) && z->dcount[pi] * 10 > runs) {
            z->pgst[pi] |= PG_HOT | PG_DIRTY;
            z->hotlist[z->nhot++] = pi;
            mprotect(pg_addr(pi), PG, PROT_READ | PROT_WRITE);
        }
        z->dcount[pi] = 0;
    }
    z->ndirty = 0;
    for (uint32_t i = 0; i < z->nhot; i++) z->dirty[z->ndirty++] = z->hotlist[i];
}
static void count_dirty(void) {
    FZ* z = Z;
    for (uint32_t i = 0; i < z->ndirty; i++) z->dcount[z->dirty[i]]++;
    z->pages_total += z->ndirty;
}

static void symbols_init(void) {
    FZ*   z = Z;
    char  cmd[64], line[512];
    FILE* p;
    snprintf(cmd, sizeof(cmd), "nm -n -S /proc/%d/exe", (int)getpid());
    p = popen(cmd, "r");
    z->sym = PRIV(sizeof(sym_t) * MAXSYM);
    if (!p || z->sym == MAP_FAILED) {
        out("fuzz: cannot run nm\n");
        _exit(76);
    }
    while (fgets(line, sizeof(line), p)) {
        unsigned long addr, size;
        char          type, name[256];
        if (sscanf(line, "%lx %lx %c %255s", &addr, &size, &type, name) != 4) continue;
        if (!strchr("bBdDcC", type)) continue;
        if (z->nsym >= MAXSYM) break;
        z->sym[z->nsym].addr = addr;
        z->sym[z->nsym].size = (uint32_t)size;
        snprintf(z->sym[z->nsym].name, sizeof(z->sym[z->nsym].name), "%s", name);
        z->nsym++;
    }
    pclose(p);
    const sym_t* m = sym_byname("mem");
    if (!m) {
        out("fuzz: symbol 'mem' not found\n");
        _exit(77);
    }
    z->bias = (uintptr_t)mem - m->addr;
}

/* What is not compared. bit0: between the generic run and the fast run; bit1: across a bail-out. */
static const struct {
    const char* name; /* symbol, or prefix when it ends in '*' */
    int         bits;
    const char* why;
} fuzz_excl[] = {
    {"fx_*", 3, "tables, ftlb and scratch of fastexec.c"},
    {"fastexec_stat_*", 3, "statistics of the fast path"},
    {"np2_fastexec_enable", 3, "the switch itself (the harness sets it)"},
    {"cpu_cf_lin", 3, "instruction fetch cache (a cache; refilled by whoever fetches)"},
    {"cpu_cf_bias", 3, "instruction fetch cache"},
    {"exec_1step_jmpbuf", 3, "setjmp buffer of ia32()"},
};

static void excl_init(void) {
    FZ* z = Z;
    int ntested = 0;
    for (int i = 0; i < z->nsym; i++) {
        const sym_t* s = &z->sym[i];
        for (size_t k = 0; k < sizeof(fuzz_excl) / sizeof(fuzz_excl[0]); k++) {
            const char* n  = fuzz_excl[k].name;
            size_t      l  = strlen(n);
            int         ok = (n[l - 1] == '*') ? !strncmp(s->name, n, l - 1) : !strcmp(s->name, n);
            if (ok) mask_range(s->addr + z->bias, s->addr + z->bias + s->size, fuzz_excl[k].bits);
        }
        /* "static int tested" of fx_enter_ok(): the one next to fx_segtmpl_ok */
        if (!strncmp(s->name, "tested.", 7)) {
            const sym_t* q = sym_byname("fx_segtmpl_ok");
            if (q && s->addr + 64 > q->addr && s->addr < q->addr + 64) {
                mask_range(s->addr + z->bias, s->addr + z->bias + s->size, 3);
                ntested++;
            }
        }
    }
    /* decode scratch, reloaded from cpu_inst_default at every instruction start */
    mask_range((uintptr_t)&i386core.s.cpu_inst, (uintptr_t)&i386core.s.cpu_inst + sizeof(i386core.s.cpu_inst), 1);
    /* descriptor_t.u.seg.d_pad: load_segreg() copies an uninitialised stack word */
    for (int i = 0; i < CPU_SEGREG_NUM; i++) {
        uintptr_t a = (uintptr_t)&i386core.s.cpu_stat.sreg[i].u.seg.d_pad;
        mask_range(a, a + 4, 1);
    }
    /* ... which exception() copies into its debug trace (cs_desc at 0x48, ss_desc at 0x60 of a 0x78 byte record) */
    {
        const sym_t* s = sym_byname("exception_trace");
        if (s && s->size == 3 * 0x78) {
            for (int i = 0; i < 3; i++) {
                mask_range(s->addr + z->bias + i * 0x78 + 0x4c, s->addr + z->bias + i * 0x78 + 0x50, 3);
                mask_range(s->addr + z->bias + i * 0x78 + 0x64, s->addr + z->bias + i * 0x78 + 0x68, 3);
            }
        } else if (s) {
            mask_range(s->addr + z->bias, s->addr + z->bias + s->size, 3);
        }
    }
    /* padding of the x87 instruction / data pointers (uninitialised stack bytes of the generic x87 code) */
    /* x87 state: the generic x87 code leaves uninitialised stack bytes in the padding of the pointer and
     * register images (seen in generic-against-generic runs); the fast path executes no x87 instruction */
    mask_range((uintptr_t)&i386core.s.fpu_regs, (uintptr_t)&i386core.s.fpu_regs + sizeof(i386core.s.fpu_regs), 1);
    mask_range((uintptr_t)&i386core.s.fpu_stat, (uintptr_t)&i386core.s.fpu_stat + sizeof(i386core.s.fpu_stat), 1);
    (void)ntested;
}

/* ================================================================================================
 * random numbers
 * ============================================================================================== */

static inline uint64_t rnd64(void) {
    FZ* z = Z;
    z->rng ^= z->rng << 13;
    z->rng ^= z->rng >> 7;
    z->rng ^= z->rng << 17;
    return z->rng;
}
static inline UINT32 rnd32(void) {
    return (UINT32)(rnd64() >> 16);
}
static inline UINT32 rndn(UINT32 n) {
    return rnd32() % n;
}
static inline int pct(UINT32 p) {
    return rndn(100) < p;
}
static void rng_seed(uint64_t seed, uint64_t idx) {
    uint64_t x = seed * 0x9e3779b97f4a7c15ull + idx * 0xbf58476d1ce4e5b9ull + 0x94d049bb133111ebull;
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    Z->rng = x ? x : 1;
    for (int i = 0; i < 4; i++) rnd64();
}

static UINT32 interesting(void) {
    static const UINT32 edge[] = {0,      1,      2,      3,      0x7f,       0x80,       0x81,       0xff,       0x100,      0x7ffe,
                                  0x7fff, 0x8000, 0x8001, 0xfffe, 0xffff,     0x10000,    0x7fffffff, 0x80000000, 0x80000001, 0xfffffffe,
                                  0xffffffff, 0x0ffe, 0x0fff, 0x1000, 0x1001, 0xfffc, 0xfffd, 4, 0x1f, 0x20};
    UINT32 r = rnd32();
    switch (rndn(8)) {
        case 0: return edge[rndn(sizeof(edge) / sizeof(edge[0]))];
        case 1: return (r & 0xffff0000) | (edge[rndn(sizeof(edge) / sizeof(edge[0]))] & 0xffff);
        case 2: return r & 0xff;
        case 3: return r & 0xffff;
        default: return r;
    }
}

/* ================================================================================================
 * instruction generator
 * ============================================================================================== */

#define F_M     0x001
#define F_I8    0x002
#define F_IV    0x004
#define F_I16   0x008
#define F_FAR   0x010
#define F_MOFS  0x020
#define F_ENTER 0x040
#define F_G3    0x080
#define F_PFX   0x100

static uint16_t fmt1(unsigned op) {
    if (op < 0x40) {
        switch (op & 7) {
            case 0: case 1: case 2: case 3: return F_M;
            case 4: return F_I8;
            case 5: return F_IV;
            default:
                if (op == 0x26 || op == 0x2e || op == 0x36 || op == 0x3e) return F_PFX;
                return 0;
        }
    }
    if (op < 0x60) return 0;
    switch (op) {
        case 0x62: case 0x63: return F_M;
        case 0x64: case 0x65: case 0x66: case 0x67: return F_PFX;
        case 0x68: return F_IV;
        case 0x69: return F_M | F_IV;
        case 0x6a: return F_I8;
        case 0x6b: return F_M | F_I8;
        case 0x80: case 0x82: case 0x83: return F_M | F_I8;
        case 0x81: return F_M | F_IV;
        case 0x9a: case 0xea: return F_FAR;
        case 0xa0: case 0xa1: case 0xa2: case 0xa3: return F_MOFS;
        case 0xa8: return F_I8;
        case 0xa9: return F_IV;
        case 0xc0: case 0xc1: return F_M | F_I8;
        case 0xc2: case 0xca: return F_I16;
        case 0xc4: case 0xc5: return F_M;
        case 0xc6: return F_M | F_I8;
        case 0xc7: return F_M | F_IV;
        case 0xc8: return F_ENTER;
        case 0xcd: return F_I8;
        case 0xd0: case 0xd1: case 0xd2: case 0xd3: return F_M;
        case 0xd4: case 0xd5: return F_I8;
        case 0xe8: case 0xe9: return F_IV;
        case 0xeb: return F_I8;
        case 0xf0: case 0xf2: case 0xf3: return F_PFX;
        case 0xf6: return F_M | F_G3 | F_I8;
        case 0xf7: return F_M | F_G3 | F_IV;
        case 0xfe: case 0xff: return F_M;
    }
    if (op >= 0x70 && op <= 0x7f) return F_I8;
    if (op >= 0x84 && op <= 0x8f) return F_M;
    if (op >= 0xb0 && op <= 0xb7) return F_I8;
    if (op >= 0xb8 && op <= 0xbf) return F_IV;
    if (op >= 0xd8 && op <= 0xdf) return F_M;
    if (op >= 0xe0 && op <= 0xe7) return F_I8;
    return 0;
}
static uint16_t fmt0f(unsigned op) {
    if (op >= 0x80 && op <= 0x8f) return F_IV;
    switch (op) {
        case 0x06: case 0x08: case 0x09: case 0x0b: case 0x30: case 0x31: case 0x32: case 0x33: case 0xa0: case 0xa1:
        case 0xa2: case 0xa8: case 0xa9: case 0xaa: case 0x77:
            return 0;
        case 0xa4: case 0xac: case 0xba: case 0x70: case 0x71: case 0x72: case 0x73: case 0xc2: case 0xc4: case 0xc5: case 0xc6:
            return F_M | F_I8;
    }
    if (op >= 0xc8 && op <= 0xcf) return 0;
    return F_M;
}

/* parse p into ins (16-bit default sizes) */
static void decode(const UINT8* p, insn_t* ins) {
    unsigned n = 0;
    memset(ins, 0, sizeof(*ins));
    ins->seg = -1;
    for (;;) {
        unsigned op = p[n];
        if (!(fmt1(op) & F_PFX) || n >= 14) break;
        switch (op) {
            case 0x26: ins->seg = CPU_ES_INDEX; break;
            case 0x2e: ins->seg = CPU_CS_INDEX; break;
            case 0x36: ins->seg = CPU_SS_INDEX; break;
            case 0x3e: ins->seg = CPU_DS_INDEX; break;
            case 0x64: ins->seg = CPU_FS_INDEX; break;
            case 0x65: ins->seg = CPU_GS_INDEX; break;
            case 0x66: ins->o66 = 1; break;
            case 0x67: ins->a67 = 1; break;
            case 0xf0: ins->lock = 1; break;
            default: ins->rep = (uint8_t)op; break;
        }
        n++;
    }
    ins->npfx = (uint8_t)n;
    ins->op   = p[n++];
    uint16_t f;
    if (ins->op == 0x0f) {
        ins->op2 = p[n++];
        f = fmt0f(ins->op2);
    } else {
        f = fmt1(ins->op);
    }
    ins->fmt = f;
    unsigned osz = ins->o66 ? 4 : 2;
    if (f & F_M) {
        unsigned m = p[n];
        ins->has_modrm = 1;
        ins->modrm     = (uint8_t)m;
        ins->modrm_pos = (uint8_t)n;
        n++;
        if (!ins->a67) {
            unsigned mod = m >> 6, rm = m & 7;
            if (mod == 1) ins->disp_size = 1;
            else if (mod == 2 || (mod == 0 && rm == 6)) ins->disp_size = 2;
        } else {
            unsigned mod = m >> 6, rm = m & 7;
            if (mod != 3 && rm == 4) {
                unsigned sib = p[n++];
                if (mod == 0 && (sib & 7) == 5) ins->disp_size = 4;
            }
            if (mod == 1) ins->disp_size = 1;
            else if (mod == 2 || (mod == 0 && rm == 5)) ins->disp_size = 4;
        }
        ins->disp_pos = (uint8_t)n;
        n += ins->disp_size;
        if ((f & F_G3) && (m & 0x30)) f &= (uint16_t)~(F_I8 | F_IV);
    }
    if (f & F_MOFS) {
        ins->disp_pos  = (uint8_t)n;
        ins->disp_size = ins->a67 ? 4 : 2;
        n += ins->disp_size;
    }
    ins->imm_pos = (uint8_t)n;
    if (f & F_I8) n += 1;
    if (f & F_IV) n += osz;
    if (f & F_I16) n += 2;
    if (f & F_FAR) n += osz + 2;
    if (f & F_ENTER) n += 3;
    ins->len = (uint8_t)n;
}

static const UINT8 sup1[] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16,
    0x18, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x30, 0x31,
    0x32, 0x33, 0x34, 0x35, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4b,
    0x4c, 0x4d, 0x4e, 0x4f, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f, 0x60, 0x61,
    0x68, 0x69, 0x6a, 0x6b, 0x70, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x7b, 0x7c, 0x7d, 0x7e, 0x7f, 0x80, 0x81,
    0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f, 0x90, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
    0x98, 0x99, 0x9a, 0x9e, 0x9f, 0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf, 0xb0,
    0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6,
    0xc7, 0xc8, 0xc9, 0xca, 0xcb, 0xd0, 0xd1, 0xd2, 0xd3, 0xd7, 0xe0, 0xe1, 0xe2, 0xe3, 0xe8, 0xe9, 0xea, 0xeb, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfc, 0xfd, 0xfe, 0xff};
static const UINT8 boost1[] = {0xf6, 0xf7, 0xf7, 0xfe, 0xff, 0xff, 0xff, 0xc0, 0xc1, 0xc1, 0xd0, 0xd1, 0xd2, 0xd3, 0xd3, 0x80, 0x81, 0x83, 0x69,
                               0x6b, 0xc8, 0xc8, 0xc9, 0x60, 0x61, 0x8f, 0xc4, 0xc5, 0x8c, 0x8e, 0x9a, 0xea, 0xca, 0xcb, 0xc2, 0xc3, 0xa4, 0xa5,
                               0xa6, 0xa7, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf, 0xd7, 0xe0, 0xe1, 0xe2, 0xe3, 0x98, 0x99, 0x86, 0x87, 0x8d, 0x07,
                               0x1f, 0x06, 0x0e, 0x16, 0x1e, 0x9e, 0x9f, 0xc6, 0xc7, 0xa0, 0xa1, 0xa2, 0xa3, 0x88, 0x89, 0x8a, 0x8b, 0xe8, 0xe9};
static const UINT8 sup0f[] = {0x80, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f, 0x90, 0x91, 0x92,
                              0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f, 0xa0, 0xa1, 0xa8, 0xa9, 0xa4, 0xa5,
                              0xac, 0xad, 0xaf, 0xb4, 0xb5, 0xb6, 0xb7, 0xbe, 0xbf, 0xa4, 0xa5, 0xac, 0xad, 0xaf, 0xb6, 0xb7, 0xbe, 0xbf, 0xa3,
                              0xab, 0xb3, 0xbb, 0xba, 0xbc, 0xbd, 0xb2, 0xb0, 0xb1, 0xc0, 0xc1};
static const UINT8 pfxs[] = {0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x26, 0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65, 0x26, 0x2e, 0x36, 0x3e, 0x67, 0xf2, 0xf3, 0xf0};

static int is_ctrl(const insn_t* i) {
    unsigned op = i->op;
    if (op >= 0x70 && op <= 0x7f) return 1;
    if (op >= 0xe0 && op <= 0xe3) return 1;
    if (op >= 0xe8 && op <= 0xeb) return 1;
    if (op >= 0xcc && op <= 0xcf) return 1;
    if (op == 0xc2 || op == 0xc3 || op == 0xca || op == 0xcb || op == 0x9a || op == 0xf4) return 1;
    if (op == 0xff && ((i->modrm >> 3) & 7) >= 2 && ((i->modrm >> 3) & 7) <= 5) return 1;
    if (op == 0x0f && i->op2 >= 0x80 && i->op2 <= 0x8f) return 1;
    return 0;
}

/* a random instruction of 16 bytes (the rest is random filler); returns its decoded form */
static void gen_insn(UINT8* p, insn_t* ins, int plain) {
    unsigned n = 0, np;
    UINT32   k = rndn(100);
    np = (k < 62) ? 0 : (k < 86) ? 1 : (k < 95) ? 2 : (k < 98) ? 3 : 4 + rndn(2);
    if (plain && np > 2) np = rndn(3);
    for (unsigned i = 0; i < np; i++) p[n++] = pfxs[rndn(plain ? 18 : sizeof(pfxs))];
    k = rndn(100);
    if (k < 52) p[n++] = sup1[rndn(sizeof(sup1))];
    else if (k < 72) p[n++] = boost1[rndn(sizeof(boost1))];
    else if (k < 84) {
        p[n++] = 0x0f;
        p[n++] = pct(75) ? sup0f[rndn(sizeof(sup0f))] : (UINT8)rnd32();
    } else if (k < 90 && plain) p[n++] = sup1[rndn(sizeof(sup1))];
    else p[n++] = (UINT8)rnd32();
    while (n < 20) p[n++] = (UINT8)rnd32();
    decode(p, ins);
    if (ins->has_modrm) {
        UINT8 m = p[ins->modrm_pos];
        if (pct(30)) m |= 0xc0;
        else if ((m & 0xc0) == 0xc0) m = (UINT8)((m & 0x3f) | (rndn(3) << 6));
        p[ins->modrm_pos] = m;
        decode(p, ins);
    }
    /* immediates and displacements: interesting values more often */
    if (ins->disp_size && pct(40)) {
        UINT32 v = interesting();
        for (unsigned i = 0; i < ins->disp_size; i++) p[ins->disp_pos + i] = (UINT8)(v >> (8 * i));
    }
    if (ins->len > ins->imm_pos && pct(50)) {
        UINT32 v = interesting();
        if (pct(30)) v &= 0x1f;
        for (unsigned i = 0; ins->imm_pos + i < ins->len && i < 4; i++) p[ins->imm_pos + i] = (UINT8)(v >> (8 * i));
    }
    if (ins->op == 0xc8 && pct(85)) p[ins->imm_pos + 2] = (UINT8)(pct(50) ? 0 : rndn(4)); /* ENTER level */
}

/* ================================================================================================
 * guarded access to the machine during the set-up
 * ============================================================================================== */

#define UCRW_R ((int)(CPU_PAGE_READ_DATA | CPU_STAT_USER_MODE))
#define UCRW_W ((int)(CPU_PAGE_WRITE_DATA | CPU_STAT_USER_MODE))

/* all return 0 when the access raised an exception (the machine is then somewhere in its handler) */
static int g_read8(UINT32 lin, UINT8* v) {
    if (setjmp(exec_1step_jmpbuf) != 0) return 0;
    *v = cpu_lmemoryread_b(lin, UCRW_R);
    return 1;
}
static int g_write8(UINT32 lin, UINT8 v) {
    if (setjmp(exec_1step_jmpbuf) != 0) return 0;
    cpu_lmemorywrite_b(lin, v, UCRW_W);
    return 1;
}
static int g_read8_super(UINT32 lin, UINT8* v) {
    if (setjmp(exec_1step_jmpbuf) != 0) return 0;
    *v = cpu_lmemoryread_b(lin, CPU_PAGE_READ_DATA);
    return 1;
}
static int g_fetch(UINT32 ip) {
    if (setjmp(exec_1step_jmpbuf) != 0) return 0;
    (void)cpu_codefetch(ip);
    return 1;
}

static UINT32 pte_addr(UINT32 lin) {
    UINT32 pde;
    if (!CPU_STAT_PAGING) return 0;
    pde = cpu_memoryread_d(CPU_STAT_PDE_BASE + ((lin >> 22) << 2));
    if (!(pde & CPU_PDE_PRESENT) || (pde & CPU_PDE_4M_PAGE_SIZE)) return 0;
    return (pde & CPU_PDE_BASEADDR_MASK) + (((lin >> 12) & 0x3ff) << 2);
}

/* fill the ftlb of the fast path for lin by executing "mov al,[bx]" (and "mov [bx],al") there with the fast
 * path itself. Part of the set-up: A and B both do it. */
static void fz_warm(UINT32 lin, int wr) {
    FZ*      z = Z;
    I386STAT sv;
    UINT16   sel;
    UINT32   off;
    if (!z->warm_ok || lin > 0x10ffef) return;
    if ((CPU_STAT_PM && !CPU_STAT_VM86)) return;
    sv = i386core.s;
    if (lin <= 0xfffff) {
        sel = (UINT16)(lin >> 4);
        off = lin & 15;
    } else {
        sel = 0xffff;
        off = lin - 0xffff0;
    }
    LOAD_SEGREG(CPU_DS_INDEX, sel);
    LOAD_SEGREG(CPU_CS_INDEX, z->warm_seg);
    LOAD_SEGREG(CPU_SS_INDEX, z->warm_seg);
    LOAD_SEGREG(CPU_ES_INDEX, z->warm_seg);
    LOAD_SEGREG(CPU_FS_INDEX, z->warm_seg);
    LOAD_SEGREG(CPU_GS_INDEX, z->warm_seg);
    CPU_BX       = (UINT16)off;
    CPU_EIP      = 0x10;
    CPU_REMCLOCK = 1000;
    (void)fastexec_test_step();
    if (wr && !(CPU_STAT_PM && !CPU_STAT_VM86)) {
        CPU_EIP      = 0x20;
        CPU_REMCLOCK = 1000;
        (void)fastexec_test_step();
    }
    i386core.s = sv;
}

/* ================================================================================================
 * test set-up
 * ============================================================================================== */

static UINT16 pick_seg(int code) {
    UINT32 k = rndn(100);
    if (code) {
        if (k < 80) return (UINT16)(0x6000 + rndn(0x0f00));
        if (k < 86) return (UINT16)(0x6000 + (rndn(15) << 8) + 0xff); /* base ends in ff0: instruction near a page end */
        if (k < 90) return (UINT16)(0x4000 + rndn(0x2000));
        if (k < 92) { static const UINT16 s[] = {0xa800, 0xe800, 0xf800, 0xfd80, 0xffff, 0x0000, 0xc000, 0xa000}; return s[rndn(8)]; }
        if (k < 95) return (UINT16)(0xf000 + rndn(0x1000)); /* crossing 1 MB */
        return (UINT16)rnd32();
    }
    if (k < 42) return (UINT16)(0x4000 + rndn(0x1000));
    if (k < 47) return (UINT16)(0x5000 + rndn(0x1000));
    if (k < 61) { static const UINT16 s[] = {0xa800, 0xb000, 0xb800, 0xe000, 0xa000, 0xa200, 0xa800, 0xb000, 0xa900, 0xafff, 0xa7ff, 0xe400}; return s[rndn(12)]; }
    if (k < 66) { static const UINT16 s[] = {0x4fff, 0x40ff, 0x4ffe, 0x9fff, 0x9ff0, 0xa7f0, 0x9f00, 0x9000}; return s[rndn(8)]; }
    if (k < 71) { static const UINT16 s[] = {0xe800, 0xf000, 0xf800, 0xfd80, 0xc000, 0xd000, 0xd800, 0xc800, 0xe600, 0xcc00}; return s[rndn(10)]; }
    if (k < 77) { static const UINT16 s[] = {0xffff, 0xfff0, 0xff00, 0xfffe, 0xf801, 0xffef}; return s[rndn(6)]; }
    if (k < 83) { static const UINT16 s[] = {0x0000, 0x0040, 0x0045, 0x0001, 0x0030, 0x0060}; return s[rndn(6)]; }
    if (k < 87) return (UINT16)(0x9000 + rndn(0x1000));
    return (UINT16)rnd32();
}

/* an offset inside a 64 KB segment at linear base: plain, at the segment edges, at a page end, special */
static UINT32 pick_off(UINT32 base) {
    UINT32 k = rndn(100);
    if (k < 46) return rndn(0x10000);
    if (k < 58) return 0xffff - rndn(6);
    if (k < 64) return rndn(4);
    if (k < 86) {
        /* linear address at the end of a page */
        UINT32 lin = ((base + rndn(0x10000)) & ~0xfffu) + 0xfff - rndn(5);
        if (pct(15)) lin = (lin & ~0xfffu) + rndn(2); /* ... or at its start */
        return (lin - base) & 0xffff;
    }
    if (k < 92) {
        /* around linear 0x457 (the byte memp_write8 drops) and other low memory */
        static const UINT32 sp[] = {0x457, 0x456, 0x455, 0x454, 0x458, 0x400, 0x4ff, 0x500, 0x3ff, 0x100457, 0x100456};
        return (sp[rndn(11)] - base) & 0xffff;
    }
    return rndn(0x10000) & ~1u;
}

static UINT32 seg_base(int idx) {
    return CPU_STAT_SREG(idx).u.seg.segbase;
}

/* 16-bit effective address of a ModRM instruction with the current registers */
static UINT32 ea16(const insn_t* ins, const UINT8* p, int* defseg) {
    unsigned m = ins->modrm, mod = m >> 6, rm = m & 7;
    UINT32   ea = 0;
    int      ss = 0;
    switch (rm) {
        case 0: ea = CPU_BX + CPU_SI; break;
        case 1: ea = CPU_BX + CPU_DI; break;
        case 2: ea = CPU_BP + CPU_SI; ss = 1; break;
        case 3: ea = CPU_BP + CPU_DI; ss = 1; break;
        case 4: ea = CPU_SI; break;
        case 5: ea = CPU_DI; break;
        case 6: if (mod == 0) ea = 0; else { ea = CPU_BP; ss = 1; } break;
        default: ea = CPU_BX; break;
    }
    if (ins->disp_size == 1) ea += (UINT32)(SINT32)(SINT8)p[ins->disp_pos];
    else if (ins->disp_size == 2) ea += p[ins->disp_pos] | ((UINT32)p[ins->disp_pos + 1] << 8);
    *defseg = ss ? CPU_SS_INDEX : CPU_DS_INDEX;
    return ea & 0xffff;
}

/* change a register (or the displacement) so that the effective address becomes target */
static void steer_ea(const insn_t* ins, UINT8* p, UINT32 target) {
    unsigned m = ins->modrm, mod = m >> 6, rm = m & 7;
    int      ds;
    UINT32   ea    = ea16(ins, p, &ds);
    UINT32   delta = (target - ea) & 0xffff;
    if (ins->disp_size == 2 && (pct(50) || (mod == 0 && rm == 6))) {
        UINT32 d = (p[ins->disp_pos] | ((UINT32)p[ins->disp_pos + 1] << 8)) + delta;
        p[ins->disp_pos]     = (UINT8)d;
        p[ins->disp_pos + 1] = (UINT8)(d >> 8);
        return;
    }
    switch (rm) {
        case 0: if (pct(50)) CPU_BX = (UINT16)(CPU_BX + delta); else CPU_SI = (UINT16)(CPU_SI + delta); break;
        case 1: if (pct(50)) CPU_BX = (UINT16)(CPU_BX + delta); else CPU_DI = (UINT16)(CPU_DI + delta); break;
        case 2: if (pct(50)) CPU_BP = (UINT16)(CPU_BP + delta); else CPU_SI = (UINT16)(CPU_SI + delta); break;
        case 3: if (pct(50)) CPU_BP = (UINT16)(CPU_BP + delta); else CPU_DI = (UINT16)(CPU_DI + delta); break;
        case 4: CPU_SI = (UINT16)(CPU_SI + delta); break;
        case 5: CPU_DI = (UINT16)(CPU_DI + delta); break;
        case 6: CPU_BP = (UINT16)(CPU_BP + delta); break;
        default: CPU_BX = (UINT16)(CPU_BX + delta); break;
    }
}

typedef struct {
    UINT32 lin[16];
    int    n;
} cand_t;
static void cand_add(cand_t* c, UINT32 lin) {
    if (c->n < 16) c->lin[c->n++] = lin;
}

/* make the page of lin known to np21w's TLB the way a user-mode access does; mode 0 none, 1 read, 2 read+write */
static int prime(UINT32 lin, int mode) {
    UINT8 v;
    if (mode == 0) return 1;
    if (!g_read8(lin, &v)) return 0;
    if (mode == 2 && !g_write8(lin, v)) return 0;
    return 1;
}

/* a paging event on the page of lin (V86 with paging only); returns 0 when the set-up must be given up */
static int paging_event(UINT32 lin, char* note, size_t nn) {
    UINT32 pa = pte_addr(lin);
    UINT32 pte, npte;
    UINT8  v;
    int    ev;
    if (!pa) return 1;
    pte = cpu_memoryread_d(pa);
    ev  = (int)rndn(14);
    npte = pte;
    switch (ev) {
        case 0: npte = pte & ~(UINT32)CPU_PTE_WRITABLE; break;
        case 1: npte = pte & ~(UINT32)CPU_PTE_DIRTY; break;
        case 2: npte = pte & ~(UINT32)CPU_PTE_PRESENT; break;
        case 3: npte = pte & ~(UINT32)CPU_PTE_USER_MODE; break;
        case 4: npte = pte & ~(UINT32)(CPU_PTE_ACCESS | CPU_PTE_DIRTY); break;
        case 5: case 6: case 7: case 8: {
            static const UINT32 fr[] = {0xa8000, 0xb0000, 0xb8000, 0xe0000, 0xa0000, 0xa2000, 0xf8000, 0xe8000, 0xc0000, 0xd0000,
                                        0x100000, 0x101000, 0x10f000, 0x110000, 0x200000, 0x00000, 0x01000, 0x9f000, 0x48000, 0x60000,
                                        0x7ff000, 0x800000, 0x1000000, 0xfffff000, 0xa7000, 0xbf000, 0xc8000, 0xe7000};
            npte = (pte & 0xfff) | fr[rndn(sizeof(fr) / sizeof(fr[0]))];
            if (pct(30)) npte = (pte & 0xfff) | ((0x40 + rndn(0x30)) << 12);
            break;
        }
        default: break; /* 9..13: TLB events only */
    }
    snprintf(note, nn, " ev%d@%05x pte %08x->%08x", ev, (unsigned)lin, (unsigned)pte, (unsigned)npte);
    if (npte != pte) cpu_memorywrite_d(pa, npte);
    if (ev <= 8) {
        UINT32 how = rndn(10);
        if (how < 6) tlb_flush_page(lin);       /* INVLPG */
        else if (how < 8) tlb_flush();          /* CR3 reload */
        /* else: stale TLB */
        if (how < 8) {
            /* access again as the guest could: supervisor read for supervisor pages, else user read / write */
            if (ev == 2) return 1;
            if (ev == 3) {
                if (pct(60) && !g_read8_super(lin, &v)) return 0;
                return 1;
            }
            UINT32 a = rndn(10);
            if (a < 4) return prime(lin, 1);
            if (a < 8 && ev != 0) return prime(lin, 2);
        }
        return 1;
    }
    switch (ev) {
        case 9: tlb_flush_page(lin); break;
        case 10: tlb_flush(); break;
        case 11: /* evict: another page with the same TLB index */
            return prime(lin ^ (0x40000u << rndn(2)), 1 + (int)rndn(2));
        case 12: tlb_flush_page(lin); return prime(lin, 1);
        default: fastexec_flush(); break;
    }
    return 1;
}

static void put_code(UINT32 csbase, UINT32 ip, const UINT8* p, unsigned n, int* ok) {
    for (unsigned i = 0; i < n; i++) {
        if (!g_write8(csbase + ((ip + i) & 0xffff), p[i])) {
            *ok = 0;
            return;
        }
    }
}

/* loop body from the idle-skip whitelist (mostly) */
static unsigned gen_loop_insn(UINT8* p) {
    unsigned n = 0;
    UINT32   k = rndn(100);
    insn_t   ins;
    if (pct(15)) {
        static const UINT8 sp[] = {0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65};
        p[n++] = sp[rndn(6)];
    }
    if (k < 30) p[n++] = (UINT8)((rndn(8) << 3) | (2 + rndn(2)));        /* op G,E */
    else if (k < 45) p[n++] = (UINT8)(0x38 | rndn(4));                   /* CMP */
    else if (k < 55) p[n++] = (UINT8)(0x84 + rndn(2));                   /* TEST E,G */
    else if (k < 70) p[n++] = (UINT8)(0x8a + rndn(2));                   /* MOV G,E */
    else if (k < 76) p[n++] = (UINT8)(0xa0 + rndn(2));                   /* MOV A,moffs */
    else if (k < 80) p[n++] = (UINT8)(0xa8 + rndn(2));                   /* TEST A,imm */
    else if (k < 88) { static const UINT8 g[] = {0x80, 0x81, 0x83}; p[n++] = g[rndn(3)]; }
    else if (k < 92) p[n++] = (UINT8)(0xf6 + rndn(2));
    else if (k < 94) p[n++] = (UINT8)((rndn(8) << 3) | (4 + rndn(2)));   /* op A,imm */
    else {
        /* not in the whitelist */
        static const UINT8 o[] = {0x40, 0x48, 0x43, 0x4b, 0x88, 0x89, 0x90, 0x50, 0x58, 0xf8, 0xf9, 0xfc, 0x98, 0x86, 0xd1, 0xfe, 0xa2, 0xaa, 0xac};
        p[n++] = o[rndn(sizeof(o))];
    }
    for (unsigned i = n; i < n + 8; i++) p[i] = (UINT8)rnd32();
    decode(p, &ins);
    if (ins.has_modrm) {
        UINT8 m = p[ins.modrm_pos];
        if (pct(35)) m |= 0xc0;
        else if ((m & 0xc0) == 0xc0) m = (UINT8)((m & 0x3f) | (rndn(3) << 6));
        if ((ins.op == 0x80 || ins.op == 0x81 || ins.op == 0x83) && pct(60)) m |= 0x38;   /* CMP */
        if ((ins.op == 0xf6 || ins.op == 0xf7) && pct(80)) m &= 0xc7;                      /* TEST */
        p[ins.modrm_pos] = m;
        decode(p, &ins);
    }
    return ins.len;
}

/* random GRCG / EGC / access page state, through the I/O ports (the generic path: memm_vram() and all) */
static void random_vram_state(void) {
    static const UINT8 gm[] = {0x00, 0x80, 0xc0, 0x80, 0xc0, 0x8a, 0xc5, 0x8f, 0xcf, 0x40, 0x81, 0xc8};
    UINT32 k = rndn(100);
    iocore_out8(0x7c, gm[rndn(sizeof(gm))]);
    for (int i = 0; i < 4; i++) iocore_out8(0x7e, (REG8)rnd32());
    if (pct(40)) iocore_out8(0xa6, (REG8)rndn(2));
    if (k < 55) {
        /* EGC: permit the mode change, extended mode on / off, registers */
        iocore_out8(0x6a, 0x07);
        iocore_out8(0x6a, pct(80) ? 0x05 : 0x04);
        if (pct(50)) iocore_out8(0x6a, 0x06);
        for (int i = 0; i < 16; i++) {
            if (pct(75)) {
                REG8 v = (REG8)rnd32();
                if (i == 0x0e && pct(60)) v = (REG8)(rndn(32));     /* bit length, low */
                if (i == 0x0f && pct(80)) v = 0;
                if (i == 0x0c && pct(50)) v &= 0x0f;
                if (i == 0x0d && pct(50)) v &= 0x10;
                iocore_out8(0x4a0 + i, v);
            }
        }
    }
}

/* DIV / IDIV (F6 /6 /7, F7 /6 /7): dividend and divisor at the edge of the quotient range */
static void steer_div(const insn_t* ins, const UINT8* code, UINT32 ealin, int have_ea) {
    unsigned sub = (ins->modrm >> 3) & 7, rm = ins->modrm & 7;
    int      sgn = (sub == 7);
    unsigned bits = (ins->op == 0xf6) ? 8 : (ins->o66 ? 32 : 16);
    uint64_t d, q, r, n;
    static const SINT32 edge[] = {0, 1, -1, 2, -2, 3};
    SINT32   e = edge[rndn(6)];
    (void)code;
    if (bits == 32) d = pct(50) ? interesting() : rnd32();
    else d = (pct(50) ? interesting() : rnd32()) & ((1u << bits) - 1);
    if (d == 0 && pct(90)) d = 1 + rndn(7);
    if (!sgn) {
        uint64_t lim = (bits == 32) ? 0x100000000ull : (1ull << bits);
        q = lim + (uint64_t)(SINT64)e - 1;       /* around the largest quotient */
        if (pct(25)) q = rndn(1000);
        r = d ? rnd32() % d : 0;
        if (pct(30)) r = d ? d - 1 : 0;
        n = q * d + r;
    } else {
        SINT64 sd = (bits == 32) ? (SINT64)(SINT32)d : (bits == 16) ? (SINT64)(SINT16)d : (SINT64)(SINT8)d;
        SINT64 lim = (SINT64)1 << (bits - 1);
        SINT64 sq = (pct(50) ? lim : -lim) + e - (pct(50) ? 1 : 0);
        SINT64 ad = sd < 0 ? -sd : sd;
        SINT64 sr = ad ? (SINT64)(rnd32() % (uint64_t)ad) : 0;
        SINT64 sn;
        if (pct(20)) sq = (SINT64)rndn(1000) - 500;
        sn = sq * sd;
        if (sn < 0) sr = -sr;
        if (pct(25)) sr = 0;
        sn += sr;
        n = (uint64_t)sn;
    }
    if (bits == 8) CPU_AX = (UINT16)n;
    else if (bits == 16) {
        CPU_AX = (UINT16)n;
        CPU_DX = (UINT16)(n >> 16);
    } else {
        CPU_EAX = (UINT32)n;
        CPU_EDX = (UINT32)(n >> 32);
    }
    if ((ins->modrm >> 6) == 3) {
        if (bits == 8) {
            /* AL CL DL BL AH CH DH BH: leave the dividend alone */
            if (rm == 0 || rm == 4 || (bits != 8 && rm == 2)) return;
            if (rm < 4) CPU_STATSAVE.cpu_regs.reg[rm].b.l = (UINT8)d;
            else CPU_STATSAVE.cpu_regs.reg[rm - 4].b.h = (UINT8)d;
        } else {
            if (rm == 0 || rm == 2) return;
            if (bits == 16) CPU_STATSAVE.cpu_regs.reg[rm].w.w = (UINT16)d;
            else CPU_STATSAVE.cpu_regs.reg[rm].d = (UINT32)d;
        }
    } else if (have_ea) {
        for (unsigned b = 0; b < bits / 8; b++) {
            if (((ealin + b) & 0xfff) < (ealin & 0xfff)) break;
            if (!g_write8(ealin + b, (UINT8)(d >> (8 * b)))) return;
        }
    }
}

/* build S0 for the current test (rng seeded by the caller); returns 0 when the set-up hit an exception */
static int setup(test_t* t) {
    FZ*    z = Z;
    UINT8  code[24];
    insn_t ins;
    cand_t c;
    int    ok = 1;
    UINT32 k, selfk = 100;
    char   ev[96] = "";

    memset(t, 0, sizeof(*t));
    c.n = 0;
    k = rndn(100);
    t->kind = (k < (UINT32)z->pct_single) ? K_SINGLE : (k < (UINT32)(z->pct_single + z->pct_seq)) ? K_SEQ : K_LOOP;

    CPU_STATSAVE.cpu_stat.hlt = 0;
    /* ---- registers */
    for (int i = 0; i < CPU_REG_NUM; i++) CPU_STATSAVE.cpu_regs.reg[i].d = interesting();
    if (pct(70)) {
        /* upper halves are zero in most 16-bit code */
        for (int i = 0; i < CPU_REG_NUM; i++)
            if (pct(80)) CPU_STATSAVE.cpu_regs.reg[i].d &= 0xffff;
    }
    k = rndn(100);
    if (k < 12) CPU_SP = (UINT16)rndn(8);
    else if (k < 24) CPU_SP = (UINT16)(0xfff8 + rndn(8));
    else if (k < 60) CPU_SP = (UINT16)(rnd32() & 0xfffe);
    if (pct(85)) CPU_ESP &= 0xffff;

    z->t_cswrap = 0;
    if ((z->extra & 2) && !z->is_v86) {
        /* V86 mode without paging, made from the real-mode machine: PE and VM set the way the core does it.
         * A fault goes to whatever the real-mode IVT is as an IDT: usually a triple fault (test skipped). */
        CPU_CR0 |= CPU_CR0_PE;
        change_pm(1);
        CPU_EFLAG |= VM_FLAG | IOPL_FLAG;
        change_vm(1);
        z->n_fakev86++;
    }
    /* ---- segments (through the generic load: canonical descriptor caches) */
    {
        UINT16 cs = pick_seg(1), ss = pick_seg(0), ds = pick_seg(0), es = pick_seg(0);
        if (pct(25)) ss = ds;
        if (pct(15)) es = ds;
        if (pct(60)) ss = (UINT16)(0x4000 + rndn(0x1800));
        if (z->pct_vram && pct((UINT32)z->pct_vram)) {
            static const UINT16 vs[] = {0xa800, 0xb000, 0xb800, 0xe000, 0xa800, 0xb000, 0xa900, 0xafff, 0xa7ff, 0xa000, 0xa200, 0xa801};
            if (pct(60)) ds = vs[rndn(12)];
            if (pct(60)) es = vs[rndn(12)];
            if (pct(8)) ss = vs[rndn(12)];
        }
        LOAD_SEGREG(CPU_CS_INDEX, cs);
        LOAD_SEGREG(CPU_SS_INDEX, ss);
        LOAD_SEGREG(CPU_DS_INDEX, ds);
        LOAD_SEGREG(CPU_ES_INDEX, es);
        LOAD_SEGREG(CPU_FS_INDEX, pick_seg(0));
        LOAD_SEGREG(CPU_GS_INDEX, pick_seg(0));
        t->cs = cs;
    }
    /* the instruction may write on its own bytes or on the ones behind it */
    z->t_event = z->t_grcg = 0;
    {
        UINT32 k2 = rndn(100);
        if (k2 < 3) LOAD_SEGREG(CPU_SS_INDEX, t->cs);
        else if (k2 < 7) LOAD_SEGREG(CPU_DS_INDEX, t->cs);
        else if (k2 < 9) LOAD_SEGREG(CPU_ES_INDEX, t->cs);
        selfk = k2;
    }
    /* stack pointer at a page end of the stack segment */
    if (pct(8)) CPU_SP = (UINT16)((((seg_base(CPU_SS_INDEX) + rndn(0x10000)) & ~0xfffu) + 0xffc + rndn(8)) - seg_base(CPU_SS_INDEX));

    /* ---- flags */
    CPU_FLAGL = (UINT8)((rnd32() & SZAPC_FLAG) | 0x02);
    CPU_FLAG  = (UINT16)((CPU_FLAG & ~(D_FLAG | I_FLAG)) | (pct(25) ? D_FLAG : 0) | (pct(70) ? I_FLAG : 0));
    {
        static const UINT32 ovv[] = {0, O_FLAG, 0, O_FLAG, 0x8000, 0x80, 0x80000000u, 1};
        CPU_OV = ovv[rndn(8)];
    }
    if (z->is_v86 && pct(8)) CPU_EFLAG = (CPU_EFLAG & ~(UINT32)IOPL_FLAG) | (rndn(4) << 12);

    /* ---- IP */
    k = rndn(100);
    if (k < 10) t->ip = (((seg_base(CPU_CS_INDEX) + rndn(0x10000)) & ~0xfffu) + 0xff0 + rndn(16) - seg_base(CPU_CS_INDEX)) & 0xffff;
    else if (k < 15) t->ip = 0xffe8 + rndn(24);
    else if (k < 18) t->ip = rndn(16);
    else t->ip = rndn(0xffc0);

    if (selfk < 3) CPU_SP = (UINT16)(t->ip + rndn(14));
    if ((z->extra & 4) && !CPU_STAT_PM && t->kind == K_SEQ && pct(40)) {
        /* real mode, CS base just below 4 GB (descriptor cache left over from protected mode): CS:IP wraps
         * to linear page 0. The code starts there and jumps a few bytes back, below the wrap. */
        UINT32 d = 1 + rndn(0xfff), lo = 0x20 + rndn(0x31);   /* above the exception vectors 0-7 */
        CPU_STAT_SREG(CPU_CS_INDEX).u.seg.segbase = 0u - d;
        t->ip = d + lo;
        z->t_cswrap = (int)(1 + rndn(0x28)) | (int)(lo << 8);
        z->n_cswrap++;
        selfk = 100;
    }
    /* ---- graphics hardware state */
    if (pct(z->pct_vram ? 60 : 12)) {
        random_vram_state();
        z->t_grcg = 1;
    }
    /* ---- real mode: A20 */
    if (!z->is_v86 && !z->noevent && pct(12)) {
        int on = (CPU_ADRSMASK == 0xffffffff);
        ia32a20enable(!on);
        snprintf(ev, sizeof(ev), " a20->%d", !on);
    }

    /* ---- the code */
    if (t->kind == K_LOOP) {
        UINT8    body[64];
        unsigned bl = 0, ni = 1 + rndn(3);
        for (unsigned i = 0; i < ni; i++) bl += gen_loop_insn(body + bl);
        if (bl > 48) bl = gen_loop_insn(body);
        k = rndn(100);
        if (k < 40) body[bl] = 0xeb;                             /* JMP rel8 */
        else if (k < 88) body[bl] = (UINT8)(0x70 + rndn(16));    /* Jcc rel8 */
        else if (k < 94) body[bl] = (UINT8)(0xe0 + rndn(4));     /* LOOPx / JCXZ: no idle hook */
        else body[bl] = 0xeb;
        body[bl + 1] = (UINT8)(0 - (bl + 2));
        if (k >= 94) body[bl + 1] = (UINT8)(body[bl + 1] + 1 + rndn(3)); /* not exactly to the head */
        t->ncode = bl + 2;
        /* what follows the loop */
        for (int i = 0; i < 2 && t->ncode < 44; i++) {
            do gen_insn(code, &ins, 1); while (is_ctrl(&ins));
            memcpy(body + t->ncode, code, ins.len);
            t->ncode += ins.len;
        }
        memcpy(t->code, body, t->ncode);
        decode(t->code, &t->first);
        t->budget = (int)(pct(50) ? 60 + rndn(400) : 400 + rndn(4000));
        if (t->ip > 0xff00) t->ip = rndn(0xf000);
    } else {
        unsigned ni = (t->kind == K_SINGLE) ? 1 : 2 + rndn(5);
        for (unsigned i = 0; i < ni && t->ncode < 40; i++) {
            int tries = 0;
            do gen_insn(code, &ins, t->kind == K_SEQ && pct(80)); while (t->kind == K_SEQ && i + 1 < ni && is_ctrl(&ins) && ++tries < 50);
            /* ---- steer the memory operand of this instruction */
            if (!ins.a67) {
                UINT32 base;
                int    ds;
                if (ins.has_modrm && (ins.modrm >> 6) != 3 && pct(75)) {
                    (void)ea16(&ins, code, &ds);
                    base = seg_base(ins.seg >= 0 ? ins.seg : ds);
                    if (selfk >= 3 && selfk < 9 && pct(70)) steer_ea(&ins, code, (t->ip + t->ncode + rndn(12) - 2) & 0xffff);
                    else steer_ea(&ins, code, pick_off(base));
                } else if ((ins.fmt & F_MOFS) && pct(75)) {
                    UINT32 o = pick_off(seg_base(ins.seg >= 0 ? ins.seg : CPU_DS_INDEX));
                    code[ins.disp_pos]     = (UINT8)o;
                    code[ins.disp_pos + 1] = (UINT8)(o >> 8);
                }
                if (ins.op >= 0xa4 && ins.op <= 0xaf && ins.op != 0xa8 && ins.op != 0xa9 && pct(75)) {
                    CPU_SI = (UINT16)pick_off(seg_base(ins.seg >= 0 ? ins.seg : CPU_DS_INDEX));
                    CPU_DI = (UINT16)pick_off(seg_base(CPU_ES_INDEX));
                }
                if (ins.op == 0xd7 && pct(75)) CPU_BX = (UINT16)(pick_off(seg_base(ins.seg >= 0 ? ins.seg : CPU_DS_INDEX)) - CPU_AL);
                if ((ins.op == 0xc8 || ins.op == 0xc9) && pct(60)) CPU_BP = (UINT16)pick_off(seg_base(CPU_SS_INDEX));
            }
            if ((ins.op == 0xf6 || ins.op == 0xf7) && ((ins.modrm >> 3) & 7) >= 6 && pct(65)) {
                int    ds2, have = (!ins.a67 && (ins.modrm >> 6) != 3);
                UINT32 lin2 = 0;
                if (have) {
                    UINT32 ea = ea16(&ins, code, &ds2);
                    lin2 = seg_base(ins.seg >= 0 ? ins.seg : ds2) + ea;
                }
                steer_div(&ins, code, lin2, have);
                if (CPU_STAT_PM && !CPU_STAT_VM86) return 0;
            }
            if (i == 0) t->first = ins;
            memcpy(t->code + t->ncode, code, (i + 1 == ni) ? 20 : ins.len);
            t->ncode += (i + 1 == ni) ? 20 : ins.len;
            /* ---- candidates for the TLB */
            if (!ins.a67) {
                int ds;
                if (ins.has_modrm && (ins.modrm >> 6) != 3) {
                    UINT32 ea = ea16(&ins, code, &ds);
                    cand_add(&c, seg_base(ins.seg >= 0 ? ins.seg : ds) + ea);
                }
                if (ins.fmt & F_MOFS) cand_add(&c, seg_base(ins.seg >= 0 ? ins.seg : CPU_DS_INDEX) + (code[ins.disp_pos] | ((UINT32)code[ins.disp_pos + 1] << 8)));
                if (ins.op >= 0xa4 && ins.op <= 0xaf) {
                    cand_add(&c, seg_base(ins.seg >= 0 ? ins.seg : CPU_DS_INDEX) + CPU_SI);
                    cand_add(&c, seg_base(CPU_ES_INDEX) + CPU_DI);
                }
                if (ins.op == 0xd7) cand_add(&c, seg_base(ins.seg >= 0 ? ins.seg : CPU_DS_INDEX) + ((CPU_BX + CPU_AL) & 0xffff));
                if (ins.op == 0xc8 || ins.op == 0xc9) cand_add(&c, seg_base(CPU_SS_INDEX) + CPU_BP);
            }
        }
        t->budget = (t->kind == K_SINGLE) ? 1 : (int)(2 + rndn(pct(70) ? 40 : 200));
        if (z->t_cswrap) {
            unsigned n = 0, x = (unsigned)z->t_cswrap & 0xff, lo = (unsigned)z->t_cswrap >> 8;
            if (pct(50)) t->code[n++] = (UINT8)(0x40 + rndn(4));    /* INC AX/CX/DX/BX */
            if (pct(30)) t->code[n++] = 0x90;
            t->code[n]     = 0xeb;
            t->code[n + 1] = (UINT8)(0 - (lo + n + 2 + x));
            t->ncode = n + 2 + 8;
            decode(t->code, &t->first);
            t->budget = (int)(12 + rndn(60));
        }
    }
    if (z->budget_override > 0 && t->kind != K_SINGLE) t->budget = z->budget_override;
    /* the stack */
    cand_add(&c, seg_base(CPU_SS_INDEX) + ((CPU_SP - 2) & 0xffff));
    cand_add(&c, seg_base(CPU_SS_INDEX) + CPU_SP);
    if (pct(50)) cand_add(&c, seg_base(CPU_SS_INDEX) + ((CPU_SP - 16) & 0xffff));

    /* ---- write the code (user-mode linear writes: the generic path, page walks included) */
    put_code(seg_base(CPU_CS_INDEX), t->ip, t->code, t->ncode, &ok);
    if (!ok) return 0;

    /* ---- operand values and TLB priming */
    {
        int sparse = pct(10);
        for (int i = c.n - 1; i >= 0; i--) {
            UINT32 lin  = c.lin[i];
            int    mode = sparse ? (int)rndn(3) : (pct(93) ? 2 : 1);
            if (i == 0 && c.n > 2 && pct(35)) {
                /* interesting operand value */
                UINT32 v = interesting(), w = interesting();
                for (int b = 0; b < 6; b++) {
                    if (((lin + b) & 0xfff) < (lin & 0xfff)) break;
                    if (!g_write8(lin + b, (UINT8)(b < 4 ? v >> (8 * b) : w >> (8 * (b - 4))))) return 0;
                }
            }
            if (!prime(lin, mode)) return 0;
            if ((lin & 0xfff) > 0xff8 && mode && !prime(lin + 8, mode)) return 0;
        }
        /* fast-path translations for some of them */
        if (pct(55)) {
            for (int i = 0; i < c.n; i++)
                if (pct(75)) fz_warm(c.lin[i], (int)rndn(2));
        }
        /* events */
        if (z->is_paging && !z->noevent && pct(14) && c.n) {
            UINT32 lin = pct(15) ? seg_base(CPU_CS_INDEX) + t->ip : c.lin[rndn((UINT32)c.n)];
            z->t_event = 1;
            if (!paging_event(lin, ev, sizeof(ev))) return 0;
            if (pct(30)) fz_warm(lin, (int)rndn(2));
        }
        if (pct(6)) fastexec_flush();
        if ((z->extra & 1) && pct(4)) {
            /* fastexec_force_bail[]: some first bytes are left to the generic interpreter */
            unsigned nfb = 1 + rndn(pct(50) ? 3 : 200);
            for (unsigned i = 0; i < nfb; i++) fastexec_force_bail[rndn(256)] = 1;
            if (pct(50)) fastexec_force_bail[t->code[0]] = 1;
            if (pct(70)) fastexec_force_bail_sync(); /* else: picked up at the first run after a flush only */
            else if (pct(50)) fastexec_flush();
            z->n_fb++;
        }
    }

    /* ---- code page: instruction TLB and fetch cache */
    k = rndn(100);
    if (k < 90) {
        if (!g_fetch(t->ip)) return 0;
        if (k < 30) CPU_CODEFETCH_INVALIDATE();
        else if (k < 40) (void)g_fetch((t->ip + 0x1000) & 0xffff);
    }

    /* ---- rarely: states the fast path must refuse */
    if (pct(2)) {
        descriptor_t* sd = &CPU_STAT_SREG(rndn(CPU_SEGREG_NUM));
        switch (rndn(10)) {
            case 0: sd->u.seg.limit = 0xfffe; break;
            case 1: sd->u.seg.limit = 0xfffff; break;
            case 2: sd->u.seg.limit = rndn(0x10000); break;
            case 3: sd->u.seg.wr = 0; break;
            case 4: sd->u.seg.ec = 1; break;
            case 5: sd->flag = (UINT8)rndn(8); break;
            case 6: sd->valid = 0; break;
            case 7: sd->u.seg.segbase += 0x10 * rndn(16); break; /* base != selector * 16: allowed */
            case 8: sd->u.seg.limit = 0xffffffff; break;
            default: sd->u.seg.limit = 0x1ffff; break;
        }
        snprintf(ev + strlen(ev), sizeof(ev) - strlen(ev), " desc");
    }
    if (pct(1)) {
        switch (rndn(4)) {
            case 0: CPU_EFLAG |= T_FLAG; break;
            case 1: CPU_ESP |= 0x10000 << rndn(16); break;
            case 2: CPU_STATSAVE.cpu_regs.reg[CPU_EBP_INDEX].d |= 0x10000 << rndn(16); break;
            default: CPU_STATSAVE.cpu_regs.reg[rndn(8)].d |= 0xffff0000; break;
        }
    }

    CPU_EIP      = t->ip;
    CPU_PREV_EIP = pct(50) ? t->ip : (rnd32() & 0xffff);
    if (pct(4)) CPU_PREV_EIP = rnd32();
    CPU_REMCLOCK = t->budget;
    np2_idleskip_armed = 0;
    if (z->t_cswrap) {
        /* the jump target: what the generic interpreter fetches there (linear address just below 4 GB) and the
         * host bytes at "code window base + IP" (what a window that starts at IP 0 makes of it) */
        UINT32 base = CPU_STAT_CS_BASE, tip = (0u - base) - ((UINT32)z->t_cswrap & 0xff);
        z->wrap_ip = tip;
        for (int i = 0; i < 12; i++) {
            UINT32 lin = base + tip + (UINT32)i;
            z->wrap_gen[i]  = (UINT8)cpu_memoryread(lin);
            z->wrap_host[i] = *((const UINT8*)mem + (ptrdiff_t)(SINT32)lin);
        }
    }
    snprintf(t->note, sizeof(t->note), "%s", ev);
    if (CPU_STAT_PM && !CPU_STAT_VM86) return 0; /* something in the set-up left the mode */
    return 1;
}

/* ================================================================================================
 * reports
 * ============================================================================================== */

static void print_cpu(const char* tag, const I386STAT* s) {
    out("  %-4s eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x\n"
        "       eip=%08x prev_eip=%08x efl=%08x ov=%08x clk=%d  es=%04x cs=%04x ss=%04x ds=%04x fs=%04x gs=%04x\n",
        tag, (unsigned)s->cpu_regs.reg[0].d, (unsigned)s->cpu_regs.reg[1].d, (unsigned)s->cpu_regs.reg[2].d, (unsigned)s->cpu_regs.reg[3].d,
        (unsigned)s->cpu_regs.reg[4].d, (unsigned)s->cpu_regs.reg[5].d, (unsigned)s->cpu_regs.reg[6].d, (unsigned)s->cpu_regs.reg[7].d,
        (unsigned)s->cpu_regs.eip.d, (unsigned)s->cpu_regs.prev_eip.d, (unsigned)s->cpu_regs.eflags.d, (unsigned)s->cpu_stat.ovflag,
        (int)s->remainclock, s->cpu_regs.sreg[0], s->cpu_regs.sreg[1], s->cpu_regs.sreg[2], s->cpu_regs.sreg[3], s->cpu_regs.sreg[4],
        s->cpu_regs.sreg[5]);
}

static void opkey(const test_t* t, char* buf, size_t n) {
    const insn_t* i = &t->first;
    char          g[16] = "";
    unsigned      op = i->op;
    if (i->has_modrm) {
        int grp = (op >= 0x80 && op <= 0x83) || op == 0xc0 || op == 0xc1 || (op >= 0xd0 && op <= 0xd3) || op == 0xf6 || op == 0xf7 ||
                  op == 0xfe || op == 0xff || (op == 0x0f && i->op2 == 0xba) || op == 0x8c || op == 0x8e;
        snprintf(g, sizeof(g), "%s%s", grp ? (char[]){'/', (char)('0' + ((i->modrm >> 3) & 7)), 0} : "", (i->modrm >> 6) == 3 ? " reg" : " mem");
    }
    snprintf(buf, n, "%s%s%s%s%s%02x%s%s", i->o66 ? "66 " : "", i->a67 ? "67 " : "", i->rep ? "rep " : "", i->lock ? "lock " : "",
             i->seg >= 0 ? "seg " : "", op, op == 0x0f ? (char[]){' ', "0123456789abcdef"[i->op2 >> 4], "0123456789abcdef"[i->op2 & 15], 0} : "", g);
}

/* what = "MISMATCH" / "BAIL-CHANGED" / ...; prints details for the first occurrences of a signature */
static void report(const char* what, const test_t* t) {
    FZ*  z = Z;
    char key[120], ok[40], nm[64];
    char syms[80] = "";
    /* signature: kind, opcode form (single tests), names of the first differing objects */
    for (int i = 0; i < z->ndiff && strlen(syms) < 56; i++) {
        addr_name(z->diff[i].addr, nm, sizeof(nm), 1);
        if (!strstr(syms, nm)) snprintf(syms + strlen(syms), sizeof(syms) - strlen(syms), "%s%s", syms[0] ? "," : "", nm);
    }
    if (t->kind == K_SINGLE) opkey(t, ok, sizeof(ok));
    else snprintf(ok, sizeof(ok), "%s", t->kind == K_SEQ ? "seq" : "loop");
    snprintf(key, sizeof(key), "%s|%s|%s|%s", what, z->is_v86 ? "v86" : "real", ok, syms);
    int si;
    for (si = 0; si < z->nsig; si++)
        if (!strcmp(z->sig[si].key, key)) break;
    if (si == z->nsig) {
        if (z->nsig < MAXSIG) {
            snprintf(z->sig[si].key, sizeof(z->sig[si].key), "%s", key);
            z->sig[si].first = z->cur;
            z->nsig++;
        } else si = MAXSIG - 1;
    }
    z->sig[si].count++;
    if ((int)z->sig[si].count > z->maxrep && !z->verbose) return;

    out("\n=== %s seed=%llu idx=%llu kind=%s budget=%d mode=%s%s sig=[%s]\n", what, (unsigned long long)z->seed, (unsigned long long)z->cur,
        t->kind == K_SINGLE ? "single" : t->kind == K_SEQ ? "seq" : "loop", t->budget, z->is_v86 ? "v86" : "real", z->is_paging ? "+paging" : "",
        key);
    out("  code %04x:%04x:", (unsigned)t->cs, (unsigned)t->ip);
    for (unsigned i = 0; i < (t->ncode < 28 ? t->ncode : 28); i++) out(" %02x", t->code[i]);
    out("   (first insn %u bytes)%s  a20mask=%08x\n", t->first.len, t->note, (unsigned)z->cpu0.cpu_stat.adrsmask);
    print_cpu("S0", &z->cpu0);
    for (int i = 0; i < 6; i++) {
        const descriptor_t* d = &z->cpu0.cpu_stat.sreg[i];
        if (d->u.seg.limit != 0xffff || d->u.seg.segbase != (UINT32)z->cpu0.cpu_regs.sreg[i] << 4 || !d->valid)
            out("       sreg%d base=%08x limit=%08x valid=%u flag=%u wr=%u ec=%u\n", i, (unsigned)d->u.seg.segbase, (unsigned)d->u.seg.limit, d->valid,
                d->flag, d->u.seg.wr, d->u.seg.ec);
    }
    if (z->t_cswrap) {
        out("       cs-wrap: jump target IP %04x = linear %08x; guest bytes there (generic fetch):", (unsigned)z->wrap_ip,
            (unsigned)(z->cpu0.cpu_stat.sreg[CPU_CS_INDEX].u.seg.segbase + z->wrap_ip));
        for (int i = 0; i < 12; i++) out(" %02x", z->wrap_gen[i]);
        out("\n       host bytes at mem%+d (page-0 host pointer + IP - wrap point):", (int)(SINT32)(z->cpu0.cpu_stat.sreg[CPU_CS_INDEX].u.seg.segbase + z->wrap_ip));
        for (int i = 0; i < 12; i++) out(" %02x", z->wrap_host[i]);
        out("\n");
    }
    print_cpu("gen", &z->cpuA);
    print_cpu("fast", &z->cpuB);
    out("  %llu differing bytes%s (generic / fast):\n", (unsigned long long)z->ndiff_total, z->b_exec ? "" : " [fast path bailed or slice]");
    for (int i = 0; i < z->ndiff && i < 24; i++) {
        out("    %-28s %02x / %02x\n", addr_name(z->diff[i].addr, nm, sizeof(nm), 0), z->diff[i].a, z->diff[i].b);
    }
}

static void summary(uint64_t done, double secs) {
    FZ* z = Z;
    static const char* const name[FXW_MAX] = {"unsupported", "tlb", "pagecross", "limit", "codepage", "codeedge", "device", "fault", "special", "entry", "forced"};
    out("\nfuzz summary: mode=%s machine=%s%s seed=%llu tests=%llu (single %llu, seq %llu, loop %llu) in %.1f s (%.0f/s)\n", z->mode_gg ? "gg" : "fast",
        z->is_v86 ? "v86" : "real", z->is_paging ? "+paging" : "", (unsigned long long)z->seed, (unsigned long long)done,
        (unsigned long long)z->n_kind[0], (unsigned long long)z->n_kind[1], (unsigned long long)z->n_kind[2], secs, secs > 0 ? done / secs : 0.0);
    out("  single: fast executed %llu, bailed %llu, zero-clock redo %llu, not offered %llu; slices %llu; set-up given up %llu; too big %llu; panics %llu\n",
        (unsigned long long)z->n_exec, (unsigned long long)z->n_bail, (unsigned long long)z->n_zero, (unsigned long long)z->n_gate,
        (unsigned long long)z->n_slice, (unsigned long long)z->n_skip, (unsigned long long)z->n_big, (unsigned long long)z->n_panic);
    out("  MISMATCHES %llu, BAIL-CHANGED %llu, host crashes: generic %llu, fast %llu; avg dirty pages/run %.1f, hot pages %u\n",
        (unsigned long long)z->n_mismatch, (unsigned long long)z->n_bailchg, (unsigned long long)z->n_crashA, (unsigned long long)z->n_crashB,
        done ? (double)z->pages_total / (2.0 * done) : 0.0, (unsigned)z->nhot);
    out("  single tests executed fast: with a device memory access %llu, through fx_slow %llu, after a paging event %llu (events in %llu tests); "
        "GRCG/EGC state randomised in %llu tests; tests with an idle-loop skip %llu\n",
        (unsigned long long)z->n_dev, (unsigned long long)z->n_slowp, (unsigned long long)z->n_event_exec, (unsigned long long)z->n_event,
        (unsigned long long)z->n_grcg, (unsigned long long)z->n_idle);
    out("  single test bails by reason:");
    for (int w = 0; w < FXW_MAX; w++) out(" %s=%llu", name[w], (unsigned long long)z->why[w]);
    out("\n  zero-clock opcodes:");
    for (int i = 0; i < 512; i++)
        if (z->zero_op[i >> 8][i & 255]) out(" %s%02x", (i >> 8) ? "0f" : "", i & 255);
    out("\n");
    for (int i = 0; i < z->nsig; i++) out("  SIG %8llu x first idx %-10llu %s\n", (unsigned long long)z->sig[i].count, (unsigned long long)z->sig[i].first, z->sig[i].key);
    /* opcode coverage of the single tests */
    {
        int n1 = 0, n2 = 0, n3 = 0, n4 = 0;
        for (int i = 0; i < 256; i++) {
            n1 += z->opexec[0][i] != 0;
            n2 += z->opexec[1][i] != 0;
            n3 += z->opexec66[0][i] != 0;
            n4 += z->opexec66[1][i] != 0;
        }
        out("  opcodes executed by the fast path in single tests: %d one-byte, %d 0F xx, %d 66 xx, %d 66 0F xx\n", n1, n2, n3, n4);
        out("  one-byte never executed fast:");
        for (int i = 0; i < 256; i++)
            if (!z->opexec[0][i] && !z->opexec66[0][i]) out(" %02x", i);
        out("\n  least executed (opcode:count):");
        for (int i = 0; i < 256; i++)
            if (z->opexec[0][i] && z->opexec[0][i] < 200) out(" %02x:%llu", i, z->opexec[0][i]);
        out("\n  0F executed:");
        for (int i = 0; i < 256; i++)
            if (z->opexec[1][i] || z->opexec66[1][i]) out(" %02x:%llu/%llu", i, z->opexec[1][i], z->opexec66[1][i]);
        out("\n  66-prefixed one-byte executed:");
        for (int i = 0; i < 256; i++)
            if (z->opexec66[0][i]) out(" %02x", i);
        out("\n");
        out("  verified single tests %llu (code bytes checked at CS:IP), unverified %llu; extra: cs-wrap tests %llu, force-bail tests %llu, fake V86 %llu\n",
            (unsigned long long)z->n_verified, (unsigned long long)z->n_unverified, (unsigned long long)z->n_cswrap,
            (unsigned long long)z->n_fb, (unsigned long long)z->n_fakev86);
        for (int tb = 0; tb < 4; tb++) {
            static const char* const tn[4] = {"COV1", "COV0F", "COV66", "COV660F"};
            out("  %s (op:executed/bailed/with-device/through-fx_slow):", tn[tb]);
            for (int i = 0; i < 256; i++)
                if (z->vexec[tb][i] || z->vbail[tb][i])
                    out(" %02x:%u/%u/%u/%u", i, (unsigned)z->vexec[tb][i], (unsigned)z->vbail[tb][i], (unsigned)z->vdev[tb][i], (unsigned)z->vslow[tb][i]);
            out("\n");
        }
        for (int o = 0; o < 2; o++) {
            out("  %s (op.sub[m|r]:executed/with-device):", o ? "SUB66" : "SUB1");
            for (int i = 0; i < 256; i++)
                for (int k = 0; k < 16; k++)
                    if (z->vsub[o][i][k]) out(" %02x.%d%c:%u/%u", i, k & 7, k >= 8 ? 'r' : 'm', (unsigned)z->vsub[o][i][k], (unsigned)z->vsubdev[o][i][k]);
            out("\n");
        }
    }
}

/* ================================================================================================
 * the run
 * ============================================================================================== */

/* list what the generic interpreter executes from S0 (diagnostics; uses exec_1step) */
static void trace_generic(const test_t* t) {
    volatile int n = 0;
    out("  trace (generic, exec_1step):\n");
    if (setjmp(exec_1step_jmpbuf) != 0) out("    -- exception --\n");
    while (CPU_REMCLOCK > 0 && n < 400 && !(CPU_STAT_PM && !CPU_STAT_VM86)) {
        UINT32 lin = CPU_STAT_CS_BASE + CPU_EIP;
        out("    %3d %04x:%04x clk=%-5d ax=%04x cx=%04x dx=%04x bx=%04x sp=%04x bp=%04x si=%04x di=%04x fl=%02x ov=%x :", n, CPU_CS, (unsigned)CPU_EIP,
            (int)CPU_REMCLOCK, CPU_AX, CPU_CX, CPU_DX, CPU_BX, CPU_SP, CPU_BP, CPU_SI, CPU_DI, CPU_FLAGL, (unsigned)(CPU_OV != 0));
        for (int i = 0; i < 8; i++) {
            UINT8 b = 0;
            if (CPU_STAT_PAGING) {
                /* peek through the physical accessor when the page is identity mapped; else skip */
                UINT32 pa = pte_addr(lin + i);
                UINT32 pte = pa ? cpu_memoryread_d(pa) : 0;
                if (pte & 1) b = cpu_memoryread((pte & 0xfffff000) + ((lin + i) & 0xfff));
            } else b = cpu_memoryread(lin + i);
            out(" %02x", b);
        }
        out("\n");
        n++;
        exec_1step();
    }
    (void)t;
}

static double now_s(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec * 1e-6;
}

/* host address of physical RAM (no side effect), or NULL */
static const UINT8* phys_host(UINT32 pa) {
    pa &= CPU_ADRSMASK;
    if (pa < 0xa0000) return mem + pa;
    if (pa >= USE_HIMEM && pa < CPU_EXTLIMIT16) return CPU_EXTMEMBASE + pa;
    return NULL;
}
/* are the bytes of the first instruction at CS:IP the generated ones? (page tables read directly: no TLB, no side effect) */
static int code_verified(const test_t* t) {
    UINT32 base = CPU_STAT_CS_BASE;
    if (Z->t_event) return 0; /* stale translations possible */
    for (unsigned i = 0; i < t->first.len; i++) {
        UINT32       lin = base + ((t->ip + i) & 0xffff), pa = lin;
        const UINT8* h;
        if (CPU_STAT_PAGING) {
            const UINT8* ph;
            UINT32       pde, pte;
            ph = phys_host(CPU_STAT_PDE_BASE + ((lin >> 22) << 2));
            if (!ph) return 0;
            pde = LOADINTELDWORD(ph);
            if (!(pde & CPU_PDE_PRESENT) || (pde & CPU_PDE_4M_PAGE_SIZE)) return 0;
            ph = phys_host((pde & CPU_PDE_BASEADDR_MASK) + (((lin >> 12) & 0x3ff) << 2));
            if (!ph) return 0;
            pte = LOADINTELDWORD(ph);
            if (!(pte & CPU_PTE_PRESENT)) return 0;
            pa = (pte & CPU_PTE_BASEADDR_MASK) | (lin & 0xfff);
        }
        h = phys_host(pa);
        if (!h || *h != t->code[i]) return 0;
    }
    return 1;
}
static void count_vop(const test_t* t, int executed, int dev, int slow) {
    FZ*           z = Z;
    const insn_t* i = &t->first;
    int           tab = (i->o66 ? 2 : 0) + (i->op == 0x0f ? 1 : 0);
    unsigned      op = (i->op == 0x0f) ? i->op2 : i->op;
    if (executed) {
        z->vexec[tab][op]++;
        if (dev) z->vdev[tab][op]++;
        if (slow) z->vslow[tab][op]++;
        if (i->op != 0x0f && i->has_modrm) {
            unsigned sub = ((i->modrm >> 3) & 7) + ((i->modrm >> 6) == 3 ? 8 : 0);
            z->vsub[i->o66 ? 1 : 0][op][sub]++;
            if (dev) z->vsubdev[i->o66 ? 1 : 0][op][sub]++;
        }
    } else z->vbail[tab][op]++;
}

static void count_op(const test_t* t, int executed) {
    FZ* z = Z;
    const insn_t* i = &t->first;
    if (executed) {
        if (i->op == 0x0f) (i->o66 ? z->opexec66 : z->opexec)[1][i->op2]++;
        else (i->o66 ? z->opexec66 : z->opexec)[0][i->op]++;
    } else {
        if (i->op == 0x0f) z->opbail[1][i->op2]++;
        else z->opbail[0][i->op]++;
    }
}

bool hostsim_fastfuzz(uint64_t count, uint64_t seed, unsigned vram_percent) {
    (void)vram_percent;
    const char* e;
    uint64_t    start = 0, one = 0;
    int         have_one = 0;

    if (CPU_STAT_PM && !CPU_STAT_VM86) {
        fprintf(stderr, "fuzz: the CPU is in protected mode at this frame\n");
        return false;
    }
    if (hostsim_step_flags != 0) {
        fprintf(stderr, "fuzz: cannot be combined with trace / histogram options\n");
        return false;
    }
    Z = mmap(NULL, sizeof(FZ), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (Z == MAP_FAILED) return false;
    FZ* z = Z;
    z->out = 2;
    if ((e = getenv("FUZZ_OUT")) != NULL) {
        z->out = open(e, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (z->out < 0) z->out = 2;
    }
    z->mode_gg    = (e = getenv("FUZZ_MODE")) != NULL && !strcmp(e, "gg");
    z->pct_single = 70;
    z->pct_seq    = 20;
    if ((e = getenv("FUZZ_KIND")) != NULL) {
        int a = 70, b = 20, c = 10;
        sscanf(e, "%d,%d,%d", &a, &b, &c);
        z->pct_single = a;
        z->pct_seq    = b;
    }
    if ((e = getenv("FUZZ_START")) != NULL) start = strtoull(e, NULL, 0);
    if ((e = getenv("FUZZ_ONE")) != NULL) {
        one = strtoull(e, NULL, 0);
        have_one = 1;
        start = one;
        count = 1;
        z->verbose = 1;
    }
    if ((e = getenv("FUZZ_BUDGET")) != NULL) z->budget_override = atoi(e);
    z->trace   = getenv("FUZZ_TRACE") != NULL;
    z->noevent = getenv("FUZZ_NOEVENT") != NULL;
    z->maxrep  = (e = getenv("FUZZ_MAXREP")) != NULL ? atoi(e) : 2;
    z->pct_vram = (e = getenv("FUZZ_VRAM")) != NULL ? atoi(e) : 0;
    z->extra    = (e = getenv("FUZZ_EXTRA")) != NULL ? atoi(e) : 0;
    z->alarm_s  = (e = getenv("FUZZ_ALARM")) != NULL ? (unsigned)atoi(e) : 60;
    z->zlog     = getenv("FUZZ_ZLOG") != NULL;
    z->seed    = seed;
    z->is_v86  = CPU_STAT_VM86 ? 1 : 0;
    z->is_paging = CPU_STAT_PAGING ? 1 : 0;
    (void)have_one;

    /* ---- machine preparation (before the snapshot): no pending halt, scratch RAM with random contents,
     * the warm-up code */
    CPU_STATSAVE.cpu_stat.hlt = 0;
    np2_idleskip_verify = 0;
    rng_seed(0x5eed, 0);
    z->warm_seg = 0x7f00;
    if (setjmp(exec_1step_jmpbuf) != 0) {
        fprintf(stderr, "fuzz: exception while preparing the scratch memory\n");
        return false;
    }
    for (UINT32 a = 0x40000; a < 0x80000; a++) cpu_lmemorywrite_b(a, (UINT8)rnd32(), UCRW_W);
    {
        static const UINT8 w1[] = {0x8a, 0x07}, w2[] = {0x88, 0x07};
        UINT32 b = (UINT32)z->warm_seg << 4;
        for (int i = 0; i < 2; i++) {
            cpu_lmemorywrite_b(b + 0x10 + i, w1[i], UCRW_W);
            cpu_lmemorywrite_b(b + 0x20 + i, w2[i], UCRW_W);
        }
        I386STAT sv = i386core.s;
        LOAD_SEGREG(CPU_CS_INDEX, z->warm_seg);
        (void)cpu_codefetch(0x10);
        LOAD_SEGREG(CPU_DS_INDEX, 0x4000);
        LOAD_SEGREG(CPU_SS_INDEX, 0x4000);
        LOAD_SEGREG(CPU_ES_INDEX, 0x4000);
        LOAD_SEGREG(CPU_FS_INDEX, 0x4000);
        LOAD_SEGREG(CPU_GS_INDEX, 0x4000);
        CPU_BX = 0x100;
        CPU_EIP = 0x10;
        CPU_REMCLOCK = 1000;
        CPU_EFLAG &= ~(UINT32)T_FLAG;
        (void)cpu_lmemoryread_b(0x40100, UCRW_R);
        z->warm_ok = fastexec_test_step();
        i386core.s = sv;
        CPU_CODEFETCH_INVALIDATE();
    }
    memcpy(z->why0, fastexec_stat_bailwhy, sizeof(z->why0));
    z->msgbox0 = hostsim_msgboxes;
    z->skips0 = np2_idleskip_skips;

    symbols_init();
    tracker_init();
    excl_init();
    out("fuzz: %s%s, seed %llu, tests %llu..%llu, mode %s, kinds %d/%d/%d, %d regions, %u pages (%u MB) tracked, warm-up %s, a20mask %08x\n",
        z->is_v86 ? "V86" : "real mode", z->is_paging ? " with paging" : "", (unsigned long long)seed, (unsigned long long)start,
        (unsigned long long)(start + count), z->mode_gg ? "gg" : "fast", z->pct_single, z->pct_seq, 100 - z->pct_single - z->pct_seq, z->nreg,
        (unsigned)z->npages, (unsigned)(z->npages / 256), z->warm_ok ? "ok" : "NOT AVAILABLE", (unsigned)CPU_ADRSMASK);
    if (getenv("FUZZ_REGIONS")) {
        for (int i = 0; i < z->nreg; i++) out("  region %08lx-%08lx %s\n", (unsigned long)z->reg[i].lo, (unsigned long)z->reg[i].hi, z->reg[i].name);
    }
    tracker_arm();

    static test_t  T; /* tracked memory, but rebuilt by every set-up */
    test_t* volatile t = &T;
    volatile uint64_t idx;
    double  t0 = now_s();
    volatile uint64_t done = 0;

    for (idx = start; idx < start + count; idx++) {
        z->cur = idx;
        if ((done & 0xff) == 0) alarm(z->alarm_s);
        if (done == 3000 || done == 20000) promote_hot(done == 3000 ? 6000 : 34000);
        done++;
        if (setjmp(z->crash_jmp) != 0) {
            /* host crash, hang or exit() inside a test */
            int ph = z->phase;
            z->in_test = 0;
            test_t tc = *t;
            restore_all();
            set_clear(&z->setA);
            set_clear(&z->setS);
            if (ph == PH_A || ph == PH_SETUP_A || ph == PH_SETUP_B) z->n_crashA++;
            else z->n_crashB++;
            if (ph == PH_B || z->n_crashA <= 20 || z->verbose) {
                out("\n=== HOST-%s in phase %s seed=%llu idx=%llu addr=%p host-ip=%p (exe+0x%lx) kind=%d budget=%d\n",
                    z->crash_kind == 2 ? "HANG" : z->crash_kind == 3 ? "EXIT" : "CRASH",
                    ph == PH_A ? "A(generic)" : ph == PH_B ? "B(fast)" : "set-up", (unsigned long long)z->seed, (unsigned long long)idx,
                    (void*)z->crash_addr, (void*)z->crash_ip, (unsigned long)(z->crash_ip - z->bias), tc.kind, tc.budget);
                out("  code %04x:%04x:", (unsigned)tc.cs, (unsigned)tc.ip);
                for (unsigned i = 0; i < 20; i++) out(" %02x", tc.code[i]);
                out("\n");
                print_cpu("S0", &z->cpu0);
            }
            if (z->crash_kind == 2) alarm(z->alarm_s);
            continue;
        }
        z->in_test = 1;
        z->b_exec  = 0;

        /* ---- A: the generic interpreter */
        z->phase = PH_SETUP_A;
        rng_seed(seed, idx);
        if (!setup(t)) {
            z->n_skip++;
            z->in_test = 0;
            restore_all();
            continue;
        }
        z->cpu0 = i386core.s;
        z->n_kind[t->kind]++;
        z->phase = PH_A;
        np2_fastexec_enable = 0;
        ia32();
        z->cpuA = i386core.s;
        count_dirty();
        if (hostsim_msgboxes != z->msgbox0) {
            /* CPU panic -> machine reset (IA32_REBOOT_ON_PANIC): files are reopened, not a CPU test any more */
            z->n_panic++;
            z->in_test = 0;
            restore_all();
            continue;
        }
        if (!set_save(&z->setA)) {
            z->n_big++;
            z->in_test = 0;
            restore_all();
            continue;
        }
        restore_all();

        if (z->verbose && z->trace) {
            z->phase = PH_TRACE;
            rng_seed(seed, idx);
            setup(t);
            trace_generic(t);
            restore_all();
        }

        /* ---- B */
        z->phase = PH_SETUP_B;
        rng_seed(seed, idx);
        if (!setup(t)) {
            out("fuzz: idx %llu: the set-up is not deterministic (second run failed)\n", (unsigned long long)idx);
            z->in_test = 0;
            restore_all();
            set_clear(&z->setA);
            continue;
        }
        z->phase = PH_B;
        if (z->mode_gg) {
            np2_fastexec_enable = 0;
            ia32();
        } else if (t->kind == K_SINGLE) {
            int gate = !CPU_TRAP && !dmac.working && CPU_REMCLOCK > 0 && (!CPU_STAT_PM || CPU_STAT_VM86);
            if (!gate) {
                z->n_gate++;
                np2_fastexec_enable = 1;
                ia32();
            } else {
                int r;
                np2_fastexec_enable = 1;
                if (!set_save(&z->setS)) {
                    out("fuzz: idx %llu: set-up dirtied too many pages\n", (unsigned long long)idx);
                }
                unsigned long long wb[FXW_MAX], dev0 = fastexec_stat_dev, slow0 = fastexec_stat_slow;
                int ver = code_verified(t);
                memcpy(wb, fastexec_stat_bailwhy, sizeof(wb));
                r = fastexec_test_step();
                if (ver) {
                    z->n_verified++;
                    count_vop(t, r != 0, fastexec_stat_dev != dev0, fastexec_stat_slow != slow0);
                } else z->n_unverified++;
                for (int w = 0; w < FXW_MAX; w++) z->why[w] += fastexec_stat_bailwhy[w] - wb[w];
                if (r) {
                    if (fastexec_stat_dev != dev0) z->n_dev++;
                    if (fastexec_stat_slow != slow0) z->n_slowp++;
                    if (z->t_event) z->n_event_exec++;
                }
                if (r == 0) {
                    z->n_bail++;
                    count_op(t, 0);
                    compare_with(&z->setS, 2);
                    if (z->ndiff_total) {
                        z->n_bailchg++;
                        z->cpuB = i386core.s;
                        report("BAIL-CHANGED", t);
                    }
                    np2_fastexec_enable = 0;
                    ia32();
                } else if (CPU_REMCLOCK <= 0) {
                    z->n_exec++;
                    z->b_exec = 1;
                    count_op(t, 1);
                    np2_idleskip_slice++; /* IDLESKIP_SLICE() of the slice the instruction belongs to (armed is 0 at S0) */
                } else {
                    /* an instruction that costs no clock: the slice goes on; run it as a slice instead */
                    z->n_zero++;
                    z->zero_op[t->first.op == 0x0f][t->first.op == 0x0f ? t->first.op2 : t->first.op] = 1;
                    if (z->zlog && ver && t->first.op != 0x90 && t->first.op != 0xc4 && t->first.op != 0xc5 &&
                        !(t->first.op == 0x0f && (t->first.op2 == 0xb4 || t->first.op2 == 0xb5)))
                        out("ZERO-CLOCK idx=%llu op=%02x %02x clk=%d (verified code)\n", (unsigned long long)idx, t->first.op, t->first.op2, (int)CPU_REMCLOCK);
                    set_clear(&z->setS);
                    restore_all();
                    rng_seed(seed, idx);
                    setup(t);
                    np2_fastexec_enable = 1;
                    ia32();
                }
                set_clear(&z->setS);
            }
        } else {
            z->n_slice++;
            np2_fastexec_enable = 1;
            ia32();
        }
        z->cpuB = i386core.s;
        count_dirty();
        if (np2_idleskip_skips != z->skips0) z->n_idle++;
        if (z->t_event) z->n_event++;
        if (z->t_grcg) z->n_grcg++;
        compare_with(&z->setA, 1);
        if (z->ndiff_total) {
            z->n_mismatch++;
            report("MISMATCH", t);
        } else if (z->verbose) {
            out("idx %llu: no difference (kind %d, budget %d, fast executed %d)%s\n", (unsigned long long)idx, t->kind, t->budget, z->b_exec, t->note);
            out("  code %04x:%04x:", (unsigned)t->cs, (unsigned)t->ip);
            for (unsigned i = 0; i < 20; i++) out(" %02x", t->code[i]);
            out("\n");
            print_cpu("S0", &z->cpu0);
            print_cpu("gen", &z->cpuA);
            print_cpu("fast", &z->cpuB);
        }
        z->in_test = 0;
        restore_all();
        set_clear(&z->setA);
        z->n_tests++;
    }
    alarm(0);
    z->tracking = 0;
    restore_all();
    for (int i = 0; i < z->nreg; i++) mprotect((void*)z->reg[i].lo, z->reg[i].hi - z->reg[i].lo, PROT_READ | PROT_WRITE);
    summary(done, now_s() - t0);
    return z->n_mismatch == 0 && z->n_bailchg == 0 && z->n_crashB == 0;
}
