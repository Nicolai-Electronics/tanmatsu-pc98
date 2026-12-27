/*
 * revcases.c - hand-written scenario tests for the fast interpreter path (review of the memory model and
 * the control flow around fastexec_run). Takes the place of fastfuzz.c in the link (same entry point
 * hostsim_fastfuzz(), called by hostsim.c after the last frame); nothing else of hostsim is changed.
 *
 * Every (scenario, clock budget) is run in forked children from the same machine state:
 *   A fast path on,  idle skip on      B fast path off, idle skip on
 *   C fast path on,  idle skip off     D fast path off, idle skip off
 * A child sets the scenario up (code bytes, registers), runs two slices of exec_allstep() and reports a hash
 * over the CPU state (without the decode scratch cpu_inst and the d_pad words), mem[] (first megabyte, HMA,
 * both VRAM pages) and the GRCG / EGC / vramop state. A must equal B, C must equal D.
 */
#include <setjmp.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "cpucore.h"
#include "pccore.h"
#include "iocore.h"
#include "hostsim.h"
#include "vram.h"
#include "fastexec.h"
#include "idleskip.h"

bool hostsim_fastfuzz(uint64_t count, uint64_t seed, unsigned vram_percent);

typedef struct {
    int         raw;  /* 1: off is a physical address poked into mem[] */
    UINT16      seg;
    UINT32      off;
    const char* hex;
} blob_t;

typedef struct {
    const char* name;
    int         realonly;
    int         a20; /* -1: as it is */
    UINT16      cs, ip, ds, es, ss;
    UINT16      r[8]; /* ax cx dx bx sp bp si di */
    blob_t      blob[5];
} scen_t;

#define R(ax, cx, dx, bx, sp, bp, si, di) {ax, cx, dx, bx, sp, bp, si, di}

static const scen_t s_scen[] = {
    {"smc-next-ram", 0, -1, 0x4000, 0x100, 0x4000, 0x5000, 0x5000, R(1, 2, 3, 4, 0x1000, 0x300, 0x10, 0x20),
     {{0, 0x4000, 0x100, "C606050143 40 C606050140 2E8036120103 46 41 EBEB"}}},
    {"smc-word-next", 0, -1, 0x4000, 0x100, 0x4000, 0x5000, 0x5000, R(1, 2, 3, 0x4645, 0x1000, 0x300, 0x10, 0x20),
     {{0, 0x4000, 0x100, "C70606014745 4041 C70606014041 891E1401 43 42 4546 EBE8"}}},
    {"code-in-text-vram", 0, -1, 0xa000, 0x100, 0xa000, 0x5000, 0x5000, R(1, 2, 3, 4, 0x1000, 0x300, 0x10, 0x20),
     {{0, 0xa000, 0x100, "B043 88060701 46 40 B040 88060E01 41 C6060E0141 C606070140 EBE5"}}},
    {"a20-hma-code", 1, 1, 0xffff, 0x200, 0xffff, 0x5000, 0x5000, R(1, 2, 3, 4, 0x1000, 0x300, 0x10, 0x20),
     {{1, 0, 0x1001f0, "C606100247 B003 E6F6 41 B002 E6F6 42 45 46 EBED"},
      {1, 0, 0x0001f0, "C606100247 B003 E6F6 43 B002 E6F6 4A 4D 4E EBED"}}},
    {"idle-jmp-self", 0, -1, 0x4000, 0x100, 0x5000, 0x5000, 0x5000, R(1, 2, 3, 4, 0x1000, 0x300, 0x10, 0x20),
     {{0, 0x4000, 0x100, "EBFE"}}},
    {"idle-cmp-loop", 0, -1, 0x4000, 0x100, 0x5000, 0x5000, 0x5000, R(1, 2, 3, 4, 0x1000, 0x300, 0x10, 0x20),
     {{0, 0x4000, 0x100, "A10002 3B4606 72F8 40 EBFE"}, {0, 0x5000, 0x200, "1000"}, {0, 0x5000, 0x306, "2000"}}},
    {"prefixed-jmp-loop", 0, -1, 0x4000, 0x100, 0x5000, 0x5000, 0x5000, R(1, 2, 3, 4, 0x1000, 0x300, 0x10, 0x20),
     {{0, 0x4000, 0x100, "41 2EEBFC"}}},
    {"prefixed-jmp-self", 0, -1, 0x4000, 0x100, 0x5000, 0x5000, 0x5000, R(1, 2, 3, 4, 0x1000, 0x300, 0x10, 0x20),
     {{0, 0x4000, 0x100, "2EEBFD"}}},
    {"jcc-loop-dec", 0, -1, 0x4000, 0x100, 0x5000, 0x5000, 0x5000, R(1, 5, 3, 4, 0x1000, 0x300, 0x10, 0x20),
     {{0, 0x4000, 0x100, "49 75FD 41 EBFA"}}},
    {"ip-wrap", 0, -1, 0x4000, 0xfffc, 0x5000, 0x5000, 0x5000, R(1, 2, 3, 4, 0x1000, 0x300, 0x10, 0x20),
     {{0, 0x4000, 0xfffc, "40414243"}, {0, 0x4000, 0x0000, "4647 E9F7FF"}}},
    {"straddle-wrap", 0, -1, 0x4000, 0xfffd, 0x5000, 0x5000, 0x5000, R(1, 2, 3, 4, 0x1000, 0x300, 0x10, 0x20),
     {{0, 0x4000, 0xfffd, "4142B8"}, {0, 0x4000, 0x0000, "3412 43 EBF8"}}},
    {"vram-grcg-switch", 0, -1, 0x4000, 0x100, 0x5000, 0xa800, 0x5000, R(1, 2, 3, 4, 0x1000, 0x300, 0x400, 0x10),
     {{0, 0x4000, 0x100,
       "B05A 268805 AA 268A25 260005 B0C0 E67C B0A5 E67E E67E E67E E67E 268805 AB 268B1D B000 E67C 4F EBD8"}}},
    {"stack-on-vram", 0, -1, 0x4000, 0x100, 0x5000, 0x5000, 0xa800, R(1, 2, 3, 0x300, 0x200, 0x300, 0x310, 0x20),
     {{0, 0x4000, 0x100, "50 E80A00 5A FF37 8F04 40 EBF4 9090 41 C3"}, {0, 0x5000, 0x300, "7856"}}},
    {"tiny-window", 0, -1, 0x4fff, 0x0, 0x5000, 0x5000, 0x5000, R(1, 2, 3, 4, 0x1000, 0x300, 0x10, 0x20),
     {{0, 0x4fff, 0x0, "40414243464745 2E8B062000 4142 B83412 43 EBEE"}, {0, 0x4fff, 0x20, "CDAB"}}},
    {"vram-movs-rmw", 0, -1, 0x4000, 0x100, 0xa800, 0xa800, 0x5000, R(0x55, 2, 3, 4, 0x1000, 0x300, 0x20, 0x820),
     {{0, 0x4000, 0x100, "A4 A5 8604 FE05 D025 3A04 A6 36A5 AC AE EBEF"}, {0, 0xa800, 0x20, "0123456789ABCDEF"}}},
    {"vram-code-store-ahead", 0, -1, 0xa000, 0x100, 0xa000, 0xa000, 0x5000, R(0x4240, 2, 3, 4, 0x1000, 0x300, 0x10, 0x108),
     {{0, 0xa000, 0x100, "BF0E01 AB 40 89060E01 41 BF1201 46 4242 45 4D AA 43 EBEA"}}},
};
#define NSCEN (sizeof(s_scen) / sizeof(s_scen[0]))

typedef struct {
    uint64_t hash;
    UINT32   eip, cs, exc, fexec, fdev, skips;
    SINT32   rem;
    UINT32   reg[8];
} res_t;

static uint64_t h64(uint64_t h, const void* p, size_t n) {
    const uint8_t* b = (const uint8_t*)p;
    size_t         i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        memcpy(&v, b + i, 8);
        h = (h ^ v) * 0x9e3779b97f4a7c15ull;
        h ^= h >> 29;
    }
    for (; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

static unsigned hexbytes(const char* s, UINT8* out) {
    unsigned n = 0;
    while (*s) {
        unsigned v;
        if (*s == ' ') {
            s++;
            continue;
        }
        sscanf(s, "%2x", &v);
        out[n++] = (UINT8)v;
        s += 2;
    }
    return n;
}

static void setup(const scen_t* s) {
    UINT8 buf[128];
    CPU_STATSAVE.cpu_stat.hlt = 0;
    if (s->a20 >= 0) CPU_A20EN(s->a20);
    for (unsigned b = 0; b < 5 && s->blob[b].hex; b++) {
        const blob_t* bl = &s->blob[b];
        unsigned      n  = hexbytes(bl->hex, buf);
        if (bl->raw) {
            memcpy(mem + bl->off, buf, n);
        } else {
            LOAD_SEGREG(CPU_FS_INDEX, bl->seg);
            for (unsigned i = 0; i < n; i++) cpu_vmemorywrite(CPU_FS_INDEX, (bl->off + i) & 0xffff, buf[i]);
            if (bl->seg == s->cs) {
                LOAD_SEGREG(CPU_CS_INDEX, bl->seg);
                (void)cpu_codefetch(bl->off & 0xffff);
                (void)cpu_codefetch((bl->off + n - 1) & 0xffff);
            }
        }
    }
    /* the stack page and the data page the scenarios use: known to the TLB as written */
    LOAD_SEGREG(CPU_FS_INDEX, s->ss);
    for (UINT32 o = 0; o < 0x2000; o += 0x800) cpu_vmemorywrite(CPU_FS_INDEX, o, cpu_vmemoryread(CPU_FS_INDEX, o));
    LOAD_SEGREG(CPU_FS_INDEX, s->es);
    for (UINT32 o = 0; o < 0x2000; o += 0x800) cpu_vmemorywrite(CPU_FS_INDEX, o, cpu_vmemoryread(CPU_FS_INDEX, o));
    LOAD_SEGREG(CPU_FS_INDEX, s->ds);
    for (UINT32 o = 0; o < 0x2000; o += 0x800) cpu_vmemorywrite(CPU_FS_INDEX, o, cpu_vmemoryread(CPU_FS_INDEX, o));
    LOAD_SEGREG(CPU_CS_INDEX, s->cs);
    LOAD_SEGREG(CPU_SS_INDEX, s->ss);
    LOAD_SEGREG(CPU_DS_INDEX, s->ds);
    LOAD_SEGREG(CPU_ES_INDEX, s->es);
    LOAD_SEGREG(CPU_FS_INDEX, s->ds);
    LOAD_SEGREG(CPU_GS_INDEX, s->ds);
    for (int i = 0; i < 8; i++) CPU_STATSAVE.cpu_regs.reg[i].d = ((i == CPU_ESP_INDEX) ? 0 : 0x12340000u) | s->r[i];
    CPU_EIP      = s->ip;
    CPU_PREV_EIP = s->ip;
    CPU_FLAGL    = 0x02;
    CPU_FLAG     = (UINT16)(CPU_FLAG & ~(D_FLAG | T_FLAG));
    CPU_OV       = 0;
}

static void child(const scen_t* s, int fast, int idle, SINT32 budget, int fd) {
    static I386STAT     st;
    res_t               r;
    volatile int        slice;
    unsigned long long  e0, d0;
    unsigned long       k0;

    memset(&r, 0, sizeof(r));
    alarm(10);
    if (sigsetjmp(exec_1step_jmpbuf, 1) != 0) {
        r.exc = 100; /* exception while setting up */
        goto report;
    }
    setup(s);
    np2_fastexec_enable = fast;
    np2_idleskip_enable = idle;
    e0                  = fastexec_stat_exec;
    d0                  = fastexec_stat_dev;
    k0                  = np2_idleskip_skips;
    for (slice = 0; slice < 2; slice++) {
        CPU_REMCLOCK = slice ? 37 : budget;
        if (sigsetjmp(exec_1step_jmpbuf, 1) != 0) {
            r.exc = 1 + slice;
            break;
        }
        exec_allstep();
    }
    r.fexec = (UINT32)(fastexec_stat_exec - e0);
    r.fdev  = (UINT32)(fastexec_stat_dev - d0);
    r.skips = (UINT32)(np2_idleskip_skips - k0);
report:
    st = i386core.s;
    memset(&st.cpu_inst, 0, sizeof(st.cpu_inst));
    for (int i = 0; i < CPU_SEGREG_NUM; i++) st.cpu_stat.sreg[i].u.seg.d_pad = 0;
    r.hash = h64(0x1234567, &st, sizeof(st));
    r.hash = h64(r.hash, mem, sizeof(mem));
    r.hash = h64(r.hash, &egc, sizeof(egc));
    r.hash = h64(r.hash, &grcg, sizeof(grcg));
    r.hash = h64(r.hash, &vramop, sizeof(vramop));
    r.eip  = CPU_EIP;
    r.cs   = CPU_CS;
    r.rem  = CPU_REMCLOCK;
    for (int i = 0; i < 8; i++) r.reg[i] = CPU_STATSAVE.cpu_regs.reg[i].d;
    if (write(fd, &r, sizeof(r)) != (ssize_t)sizeof(r)) _exit(3);
    _exit(0);
}

static int run(const scen_t* s, int fast, int idle, SINT32 budget, res_t* r) {
    int   p[2], status = 0;
    pid_t pid;
    if (pipe(p) != 0) return -1;
    fflush(NULL);
    pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        close(p[0]);
        child(s, fast, idle, budget, p[1]);
    }
    close(p[1]);
    ssize_t n = read(p[0], r, sizeof(*r));
    close(p[0]);
    waitpid(pid, &status, 0);
    if (n != (ssize_t)sizeof(*r) || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return -2;
    return 0;
}

static void show(const char* tag, const res_t* r) {
    fprintf(stderr,
            "    %s hash=%016llx cs:eip=%04x:%08x rem=%d exc=%u fastexec=%u dev=%u skips=%u\n"
            "      ax=%08x cx=%08x dx=%08x bx=%08x sp=%08x bp=%08x si=%08x di=%08x\n",
            tag, (unsigned long long)r->hash, (unsigned)r->cs, (unsigned)r->eip, (int)r->rem, (unsigned)r->exc,
            (unsigned)r->fexec, (unsigned)r->fdev, (unsigned)r->skips, (unsigned)r->reg[0], (unsigned)r->reg[1],
            (unsigned)r->reg[2], (unsigned)r->reg[3], (unsigned)r->reg[4], (unsigned)r->reg[5], (unsigned)r->reg[6],
            (unsigned)r->reg[7]);
}

bool hostsim_fastfuzz(uint64_t count, uint64_t seed, unsigned vram_percent) {
    static const SINT32 extra[] = {70, 77, 91, 100, 123, 150, 200, 251, 333, 400, 517, 1000, 3000};
    unsigned long       total = 0, bad = 0, idlediff = 0;
    const int           real = !CPU_STAT_PM;
    (void)count;
    (void)seed;
    (void)vram_percent;

    if (CPU_STAT_PM && !CPU_STAT_VM86) {
        fprintf(stderr, "revcases: protected mode at this frame, nothing to test\n");
        return false;
    }
    fprintf(stderr, "revcases: %s%s\n", real ? "real mode" : "V86", CPU_STAT_PAGING ? ", paging" : "");
    for (unsigned si = 0; si < NSCEN; si++) {
        const scen_t* s = &s_scen[si];
        unsigned      sbad = 0, runs = 0, maxexec = 0, maxdev = 0, maxskips = 0, excs = 0;
        if (s->realonly && !real) continue;
        for (int bi = 0; bi < 64 + (int)(sizeof(extra) / sizeof(extra[0])); bi++) {
            SINT32 budget = (bi < 64) ? bi + 1 : extra[bi - 64];
            res_t  a, b, c, d;
            if (run(s, 1, 1, budget, &a) || run(s, 0, 1, budget, &b) || run(s, 1, 0, budget, &c) || run(s, 0, 0, budget, &d)) {
                fprintf(stderr, "revcases: %s budget %d: a child failed\n", s->name, (int)budget);
                sbad++;
                break;
            }
            runs++;
            if (a.fexec > maxexec) maxexec = a.fexec;
            if (a.fdev > maxdev) maxdev = a.fdev;
            if (a.skips > maxskips) maxskips = a.skips;
            if (b.exc) excs++;
            if (a.hash != b.hash || c.hash != d.hash) {
                sbad++;
                if (sbad <= 3) {
                    fprintf(stderr, "revcases: MISMATCH %s budget %d\n", s->name, (int)budget);
                    show("A fast idle  ", &a);
                    show("B nofast idle", &b);
                    show("C fast       ", &c);
                    show("D nofast     ", &d);
                }
            }
            if (b.hash != d.hash) idlediff++;
        }
        total += runs;
        bad += sbad;
        fprintf(stderr, "revcases: %-22s %3u budgets, %u mismatches; fast path executed up to %u instructions, %u device accesses, "
                        "%u idle skips, %u runs ended by an exception\n",
                s->name, runs, sbad, maxexec, maxdev, maxskips, excs);
    }
    fprintf(stderr, "revcases: %lu (scenario, budget) pairs, %lu mismatches fast vs generic; %lu pairs where the generic run differs "
                    "with/without idle skip (not a fast path matter)\n",
            total, bad, idlediff);
    return bad == 0;
}
