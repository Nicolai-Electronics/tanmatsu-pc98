/*
 * state.c - the state hash of the host harness, and the state dump it is computed from.
 *
 * The state is described once, as a list of named sections (state_walk()). The same walk
 *   - computes the hashes of a "frame=" or "S" line (state_hash()),
 *   - writes the sections to a file (state_dump(), compared by statediff.py),
 *   - checks that a change of any hashed byte changes the hash (state_selftest()).
 *
 * Sections belong to one of four parts:
 *   cpu  registers, flags, segment registers with their descriptor caches, system/debug/test registers,
 *        MSRs, x87 state, mode flags, the CPU's position in emulated time
 *   mem  the core's first megabyte image mem[] (conventional memory, text VRAM, both graphics pages, ROM
 *        area, HMA, font, ITF ROM), the PEGC VRAM, all extended memory
 *   dev  the registers of the emulated devices: display controllers and palette registers, GRCG/EGC,
 *        interrupt controller, timers and the event queue, DMA, keyboard, system ports, calendar, EMS
 *        mapping, FDC/IDE/SASI/SCSI controllers, FM sound register files
 *   scr  what the renderer made of it: the visible part of the surface, the converted palettes and the
 *        renderer's "needs redrawing" flags. Only when the run draws (not with --no-draw).
 * hash = cpu + mem + dev: what the guest can observe. scr is printed separately.
 *
 * Device structures are hashed from a copy in which the padding bytes are cleared
 * (__builtin_clear_padding) and host pointers are replaced, so the hash depends neither on the layout of
 * the host program nor on bytes the core never writes.
 */
#include "pccore.h"
#include "iocore.h"
#include "cpucore.h"
#include "nevent.h"
#include "keystat.h"
#include "timemng.h"
#include "calendar.h"
#include "vram.h"
#include "scrndraw.h"
#include "palettes.h"
#include "maketext.h"
#include "sound.h"
#include "fmboard.h"
#include "ideio.h"
#include "sasiio.h"
#include "scsiio.h"
#include "cbuspnp.h"
#include "bios.h"
#include "hostsim.h"

/* ------------------------------------------------------------------------------------------------
 * CRC-32C (Castagnoli). The SSE4.2 instruction when the host has it, a table otherwise: both give the
 * same values, so hashes do not depend on the machine.
 * --------------------------------------------------------------------------------------------- */

static uint32_t s_tab[8][256];
static bool     s_crc_hw;
static bool     s_crc_ready;

static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ ((c & 1) ? 0x82f63b78u : 0);
        s_tab[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++) {
        for (int t = 1; t < 8; t++) s_tab[t][i] = (s_tab[t - 1][i] >> 8) ^ s_tab[0][s_tab[t - 1][i] & 0xff];
    }
    __builtin_cpu_init();
    s_crc_hw    = __builtin_cpu_supports("sse4.2") && getenv("HOSTSIM_NO_HWCRC") == NULL;
    s_crc_ready = true;
}

/* raw update (no inversion), table driven */
static uint32_t crc_sw(uint32_t crc, const uint8_t* p, size_t len) {
    while (len >= 8) {
        uint32_t a, b;
        memcpy(&a, p, 4);
        memcpy(&b, p + 4, 4);
        a   ^= crc;
        crc  = s_tab[7][a & 0xff] ^ s_tab[6][(a >> 8) & 0xff] ^ s_tab[5][(a >> 16) & 0xff] ^ s_tab[4][a >> 24] ^
               s_tab[3][b & 0xff] ^ s_tab[2][(b >> 8) & 0xff] ^ s_tab[1][(b >> 16) & 0xff] ^ s_tab[0][b >> 24];
        p   += 8;
        len -= 8;
    }
    while (len--) crc = (crc >> 8) ^ s_tab[0][(crc ^ *p++) & 0xff];
    return crc;
}

__attribute__((target("sse4.2"))) static uint32_t crc_hw(uint32_t crc, const uint8_t* p, size_t len) {
    while (len >= 4) {
        uint32_t v;
        memcpy(&v, p, 4);
        crc  = __builtin_ia32_crc32si(crc, v);
        p   += 4;
        len -= 4;
    }
    while (len--) crc = __builtin_ia32_crc32qi(crc, *p++);
    return crc;
}

/* Large blocks are cut into pieces of 3 * LANE bytes; the three thirds of every piece go to three
 * independent CRCs ("lanes"), which the processor computes at the same time. */
#define LANE 1024

__attribute__((target("sse4.2"))) static void crc_hw_lanes(uint32_t c[3], const uint8_t* p, size_t pieces) {
    uint32_t c0 = c[0], c1 = c[1], c2 = c[2];
    for (; pieces; pieces--, p += 3 * LANE) {
        for (size_t i = 0; i < LANE; i += 4) {
            uint32_t v0, v1, v2;
            memcpy(&v0, p + i, 4);
            memcpy(&v1, p + i + LANE, 4);
            memcpy(&v2, p + i + 2 * LANE, 4);
            c0 = __builtin_ia32_crc32si(c0, v0);
            c1 = __builtin_ia32_crc32si(c1, v1);
            c2 = __builtin_ia32_crc32si(c2, v2);
        }
    }
    c[0] = c0;
    c[1] = c1;
    c[2] = c2;
}

static uint32_t crc_update(uint32_t crc, const void* data, size_t len) {
    return s_crc_hw ? crc_hw(crc, data, len) : crc_sw(crc, data, len);
}

/* 32-bit digest of a block of any size */
static uint32_t digest(const void* data, size_t len) {
    const uint8_t* p      = data;
    uint32_t       c[3]   = {0xffffffffu, 0xffffffffu, 0xffffffffu};
    const size_t   pieces = len / (3 * LANE);
    if (pieces) {
        if (s_crc_hw) {
            crc_hw_lanes(c, p, pieces);
        } else {
            for (size_t k = 0; k < pieces; k++) {
                for (int lane = 0; lane < 3; lane++) c[lane] = crc_sw(c[lane], p + k * 3 * LANE + lane * LANE, LANE);
            }
        }
    }
    c[0] = crc_update(c[0], p + pieces * 3 * LANE, len - pieces * 3 * LANE);
    const uint32_t tail[4] = {c[0], c[1], c[2], (uint32_t)len};
    return ~crc_update(0xffffffffu, tail, sizeof(tail));
}

/* ------------------------------------------------------------------------------------------------
 * The walk: every section goes through section()
 * --------------------------------------------------------------------------------------------- */

enum { PART_CPU, PART_MEM, PART_DEV, PART_SCR, PART_COUNT };
static const char* const part_name[PART_COUNT] = {"cpu", "mem", "dev", "scr"};

#define DUMP_MAGIC "HOSTSIM-STATE-1\n"
typedef struct {
    char     name[24];
    uint32_t base; /* address of the first byte (memory sections), 0 otherwise */
    uint32_t len;
} dump_header_t;

typedef struct {
    int         part;
    const char* name;
    void*       src;  /* where the bytes live in the emulator (NULL: computed values) */
    size_t      len;
    size_t      index; /* position in the walk */
    /* a section that the emulator keeps in pieces of piece_len bytes (section_pieces()); 0: one block at src */
    size_t      piece_len;
    void*       piece[3];
} section_t;

typedef void (*section_cb_t)(const section_t* sec, const void* data, uint32_t base, void* ctx);

static struct {
    section_cb_t cb;
    void*        ctx;
    size_t       count;
    int          only; /* walk this part only (-1: all) */
} s_walk = {.only = -1};

static void section(int part, const char* name, void* src, const void* data, size_t len, uint32_t base) {
    const section_t sec = {.part = part, .name = name, .src = src, .len = len, .index = s_walk.count++};
    s_walk.cb(&sec, data, base, s_walk.ctx);
}

/* where byte i of a section lives in the emulator (sections with src != NULL) */
static uint8_t* section_byte(const section_t* sec, size_t i) {
    if (sec->piece_len) return (uint8_t*)sec->piece[i / sec->piece_len] + i % sec->piece_len;
    return (uint8_t*)sec->src + i;
}

#if defined(VRAM_RELOCATED)
/* A section whose bytes the emulator keeps in three pieces of piece_len bytes (planes B, R, G of a graphics
 * page in a core that stores the planes apart, i386c/cpumem.h). It is hashed and dumped as the one block
 * it was when the planes followed each other at a8000: hashes, dumps and their addresses do not depend
 * on where the core keeps the planes. */
static void section_pieces(int part, const char* name, uint8_t* const piece[3], size_t piece_len, uint32_t base) {
    static uint8_t block[3 * 0x8000];
    section_t      sec = {.part = part, .name = name, .src = piece[0], .len = 3 * piece_len, .index = s_walk.count++, .piece_len = piece_len};
    if (3 * piece_len > sizeof(block)) abort();
    for (int i = 0; i < 3; i++) {
        sec.piece[i] = piece[i];
        memcpy(block + (size_t)i * piece_len, piece[i], piece_len);
    }
    s_walk.cb(&sec, block, base, s_walk.ctx);
}
#endif

static bool wanted(int part) {
    return s_walk.only < 0 || s_walk.only == part;
}

/* ---- cpu: values are collected as 32-bit words */

static uint32_t s_words[512];
static size_t   s_nwords;

static void w32(uint32_t v) {
    if (s_nwords == sizeof(s_words) / sizeof(s_words[0])) abort();
    s_words[s_nwords++] = v;
}

static void w64(uint64_t v) {
    w32((uint32_t)v);
    w32((uint32_t)(v >> 32));
}

static void words_end(const char* name) {
    section(PART_CPU, name, NULL, s_words, s_nwords * 4, 0);
    s_nwords = 0;
}

/* a segment register's hidden part (descriptor cache), field by field: the struct has an unused member
 * (d_pad) that the core fills with whatever was on the host stack */
static void w_desc(const descriptor_t* d) {
    w32(d->u.seg.segbase);
    w32(d->u.seg.limit);
    w32(d->u.seg.c | (d->u.seg.g << 8) | (d->u.seg.wr << 16) | (d->u.seg.ec << 24));
    w32(d->valid | (d->p << 8) | (d->type << 16) | (d->dpl << 24));
    w32(d->rpl | (d->s << 8) | (d->d << 16) | (d->flag << 24));
}

static void walk_cpu(void) {
    const I386STAT*          s          = &i386core.s;
    static const char* const sreg_name[] = {"cpu.es", "cpu.cs", "cpu.ss", "cpu.ds", "cpu.fs", "cpu.gs"};

    for (int i = 0; i < CPU_REG_NUM; i++) w32(s->cpu_regs.reg[i].d);
    words_end("cpu.reg"); /* eax ecx edx ebx esp ebp esi edi */
    w32(CPU_EIP);
    words_end("cpu.eip");
    w32(REAL_EFLAGREG & hostsim_flags_mask); /* with the separately kept overflow flag */
    words_end("cpu.eflags");
    for (int i = 0; i < CPU_SEGREG_NUM; i++) {
        w32(s->cpu_regs.sreg[i]);
        w_desc(&s->cpu_stat.sreg[i]);
        words_end(i < 6 ? sreg_name[i] : "cpu.sreg"); /* selector, base, limit, 3 words of attributes */
    }
    w32(s->cpu_sysregs.ldtr);
    w_desc(&s->cpu_stat.ldtr);
    words_end("cpu.ldtr");
    w32(s->cpu_sysregs.tr);
    w_desc(&s->cpu_stat.tr);
    words_end("cpu.tr");
    w32(s->cpu_sysregs.gdtr_base);
    w32(s->cpu_sysregs.gdtr_limit);
    w32(s->cpu_sysregs.idtr_base);
    w32(s->cpu_sysregs.idtr_limit);
    words_end("cpu.gdtr_idtr"); /* gdtr base, limit, idtr base, limit */
    w32(s->cpu_sysregs.cr0);
    w32(s->cpu_sysregs.cr1);
    w32(s->cpu_sysregs.cr2);
    w32(s->cpu_sysregs.cr3);
    w32(s->cpu_sysregs.cr4);
    w32(s->cpu_sysregs.mxcsr);
    words_end("cpu.cr"); /* cr0..cr4, mxcsr */
    for (int i = 0; i < CPU_DEBUG_REG_NUM; i++) w32(s->cpu_regs.dr[i]);
    for (int i = 0; i < CPU_TEST_REG_NUM; i++) w32(s->cpu_regs.tr[i]);
    words_end("cpu.dr_tr"); /* dr0..dr7, tr0..tr7 */
    w32(s->cpu_stat.adrsmask);
    w32(s->cpu_stat.ss_32 | (s->cpu_stat.trap << 8) | (s->cpu_stat.page_wp << 16) | (s->cpu_stat.protected_mode << 24));
    w32(s->cpu_stat.paging | (s->cpu_stat.vm86 << 8) | (s->cpu_stat.user_mode << 16) | (s->cpu_stat.hlt << 24));
    w32(s->cpu_stat.pde_base);
    w32(s->cpu_stat.ioaddr);
    w32(s->cpu_stat.iolimit);
    w32(s->cpu_inst_default.op_32 | (s->cpu_inst_default.as_32 << 8));
    w32(s->cpu_type | (s->itfbank << 8) | (s->ram_d0 << 16));
    w32(s->cpu_stat.resetreq);
    words_end("cpu.stat"); /* a20 mask, mode flags, page directory, I/O bitmap, default sizes, type, reset request */
    for (size_t i = 0; i < sizeof(i386msr.regs) / sizeof(i386msr.regs[0]); i++) w64(i386msr.regs[i]);
    words_end("cpu.msr");
#if defined(USE_FPU)
    w32(s->fpu_regs.control | (s->fpu_regs.status << 16));
    w32(s->fpu_regs.op | (s->fpu_regs.tag << 16));
    w32(s->fpu_regs.inst.seg);
    w32(s->fpu_regs.inst.offset);
    w32(s->fpu_regs.data.seg);
    w32(s->fpu_regs.data.offset);
    w32(s->fpu_stat.top | (s->fpu_stat.pc << 8) | (s->fpu_stat.rc << 16));
    for (int i = 0; i < FPU_REG_NUM; i++) {
        uint32_t lo, hi;
        memcpy(&lo, s->fpu_stat.reg[i].b, 4);
        memcpy(&hi, s->fpu_stat.reg[i].b + 4, 4);
        w32(lo);
        w32(hi);
        w32(s->fpu_stat.reg[i].b[8] | (s->fpu_stat.reg[i].b[9] << 8));
        w32((uint32_t)s->fpu_stat.tag[i]);
    }
#if defined(USE_MMX)
    w32(s->fpu_stat.mmxenable);
#endif
    words_end("cpu.fpu");
#endif
    /* the CPU's position in emulated time: clock left in this time slice, length of the slice, clock of
     * all earlier slices, time stamp counter. A different cycle count shows here before anywhere else. */
    w32((uint32_t)s->remainclock);
    w32((uint32_t)s->baseclock);
    w32(s->clock);
#if defined(USE_TSC)
    w64(s->cpu_tsc);
#endif
    words_end("cpu.clock"); /* remainclock, baseclock, clock, tsc */
}

/* ---- mem */

static void walk_mem(void) {
    static const struct {
        const char* name;
        uint32_t    from, to;
    } part[] = {
        {"mem.conv", 0x000000, 0x0a0000},   /* conventional memory */
        {"mem.tvram", 0x0a0000, 0x0a8000},  /* text VRAM, attributes, non-volatile switches */
        {"mem.vram0", 0x0a8000, 0x0c0000},  /* graphics page 0, planes B R G */
        {"mem.c0000", 0x0c0000, 0x0e0000},  /* expansion ROM area, EMS page frame */
        {"mem.vram0e", 0x0e0000, 0x0e8000}, /* graphics page 0, plane E */
        {"mem.bios", 0x0e8000, 0x100000},   /* BIOS ROM area */
        {"mem.hma", 0x100000, 0x110000},    /* first 64 KB above 1 MB */
        {"mem.font", 0x110000, 0x1a8000},   /* font ROM image: mem[] offsets from here on, not addresses */
        {"mem.vram1", 0x1a8000, 0x1c0000},  /* graphics page 1, planes B R G */
        {"mem.1c0000", 0x1c0000, 0x1e0000},
        {"mem.vram1e", 0x1e0000, 0x1e8000}, /* graphics page 1, plane E */
        {"mem.1e8000", 0x1e8000, 0x200000}, /* ITF ROM at 0x1f8000 */
    };
    for (size_t i = 0; i < sizeof(part) / sizeof(part[0]); i++) {
#if defined(VRAM_RELOCATED)
        /* This core keeps the graphics planes behind the 2 MB image, apart from each other
         * (i386c/cpumem.h); the bytes at their old places in mem[] are unused. The four sections of the
         * planes keep their names, addresses, sizes and the order of their bytes. */
        const int page = part[i].from >= 0x100000;
        if ((part[i].from & 0xfffff) == 0x0a8000) { /* planes B, R, G */
            uint8_t* const piece[3] = {mem + (page ? VRAM1_B : VRAM0_B), mem + (page ? VRAM1_R : VRAM0_R), mem + (page ? VRAM1_G : VRAM0_G)};
            section_pieces(PART_MEM, part[i].name, piece, 0x8000, part[i].from);
            continue;
        }
        if ((part[i].from & 0xfffff) == 0x0e0000) { /* plane E */
            uint8_t* const e = mem + (page ? VRAM1_E : VRAM0_E);
            section(PART_MEM, part[i].name, e, e, 0x8000, part[i].from);
            continue;
        }
#endif
        section(PART_MEM, part[i].name, mem + part[i].from, mem + part[i].from, part[i].to - part[i].from, part[i].from);
    }
    section(PART_MEM, "vramex", vramex, vramex, sizeof(vramex), 0); /* PEGC (256 colour) VRAM */
    if (CPU_EXTMEM != NULL && CPU_EXTMEMSIZE != 0) {
        section(PART_MEM, "extmem", CPU_EXTMEM, CPU_EXTMEM, CPU_EXTMEMSIZE, 0x100000);
    }
}

/* ---- dev */

static _Alignas(16) uint8_t s_copy[128 * 1024];

/* Renderer state inside device structures: flags that the guest's writes set and the renderer clears
 * when it draws a frame, and values the renderer latches. They are hashed in the scr part (walk_scr());
 * the dev part sees them masked, so that it does not depend on whether and when frames are drawn. */
static void fix_gdc(void* p) {
    _GDC* g   = p;
    g->clock &= 0x7f; /* bit 7: the renderer has taken over a change of the dot clock */
}

static void fix_gdcs(void* p) {
    _GDCS* g     = p;
    g->textdisp &= GDCSCRN_ENABLE;
    g->grphdisp &= GDCSCRN_ENABLE;
    g->palchange = 0;
}

static void fix_tramflag(void* p) {
    TRAM_T*       t      = p;
    const TRAM_T  frame  = {.timing = t->timing, .count = t->count}; /* the blink counter of pccore.c */
    *t                   = frame;                                    /* the rest belongs to maketext.c */
}

static void fix_cgwindow(void* p) {
    _CGWINDOW* c  = p;
    c->writable  &= 0x7f; /* bit 7: a character was redefined, redraw the text */
}

/* host pointers */
static void fix_egc(void* p) {
    _EGC* e   = p;
    e->inptr  = (UINT8*)(e->inptr ? (intptr_t)(e->inptr - egc.buf) : (intptr_t)-1);
    e->outptr = (UINT8*)(e->outptr ? (intptr_t)(e->outptr - egc.buf) : (intptr_t)-1);
}

static void fix_dmac(void* p) {
    _DMAC* d = p;
    for (int i = 0; i < 8; i++) memset(&d->dmach[i].proc, 0, sizeof(d->dmach[i].proc));
}

/* The event queue: the events that are scheduled (ready and waiting lists) with their clock and flags.
 * Entries of events that are not scheduled keep old values; they are not state (statsave does not save
 * them either). The callbacks are host pointers. */
static void fix_nevent(void* p) {
    _NEVENT*       n   = p;
    static _NEVENT out;
    memset(&out, 0, sizeof(out));
    out.readyevents = n->readyevents;
    out.waitevents  = n->waitevents;
    for (UINT i = 0; i < n->readyevents && i < NEVENT_MAXEVENTS; i++) {
        const NEVENTID id = n->level[i];
        out.level[i]      = id;
        if ((UINT)id < NEVENT_MAXEVENTS) {
            out.item[id].clock = n->item[id].clock;
            out.item[id].flag  = n->item[id].flag;
        }
    }
    for (UINT i = 0; i < n->waitevents && i < NEVENT_MAXEVENTS; i++) {
        const NEVENTID id = n->waitevent[i];
        out.waitevent[i]  = id;
        if ((UINT)id < NEVENT_MAXEVENTS) {
            out.item[id].clock = n->item[id].clock;
            out.item[id].flag  = n->item[id].flag;
        }
    }
    *n = out;
}

/* name, object, fix function or NULL */
#define DEV_LIST(X)                                                                                                    \
    X(pccore, pccore, NULL)                                                                                            \
    X(gdc, gdc, fix_gdc)                                                                                               \
    X(gdcs, gdcs, fix_gdcs)                                                                                            \
    X(grcg, grcg, NULL)                                                                                                \
    X(crtc, crtc, NULL)                                                                                                \
    X(egc, egc, fix_egc)                                                                                               \
    X(vramop, vramop, NULL)                                                                                            \
    X(tramflag, tramflag, fix_tramflag)                                                                                \
    X(cgrom, cgrom, NULL)                                                                                              \
    X(cgwindow, cgwindow, fix_cgwindow)                                                                                \
    X(palevent, palevent, NULL)                                                                                        \
    X(pegc, pegc, NULL)                                                                                                \
    X(pic, pic, NULL)                                                                                                  \
    X(pit, pit, NULL)                                                                                                  \
    X(nevent, g_nevent, fix_nevent)                                                                                    \
    X(dmac, dmac, fix_dmac)                                                                                            \
    X(sysport, sysport, NULL)                                                                                          \
    X(np2sysp, np2sysp, NULL)                                                                                          \
    X(nmiio, nmiio, NULL)                                                                                              \
    X(necio, necio, NULL)                                                                                              \
    X(epsonio, epsonio, NULL)                                                                                          \
    X(artic, artic, NULL)                                                                                              \
    X(calendar, cal, NULL)                                                                                             \
    X(upd4990, uPD4990, NULL)                                                                                          \
    X(keyctrl, keyctrl, NULL)                                                                                          \
    X(keybrd, keybrd, NULL)                                                                                            \
    X(keystat, keystat, NULL)                                                                                          \
    X(rs232c, rs232c, NULL)                                                                                            \
    X(mouseif, mouseif, NULL)                                                                                          \
    X(emsio, emsio, NULL)                                                                                              \
    X(cbuspnp, cbuspnp, NULL)                                                                                          \
    X(biosioemu, biosioemu, NULL)                                                                                      \
    X(fdc, fdc, NULL)                                                                                                  \
    X(ideio, ideio, NULL)                                                                                              \
    X(sasiio, sasiio, NULL)                                                                                            \
    X(scsiio, scsiio, NULL)                                                                                            \
    X(opna0, g_opna[0].s, NULL)                                                                                        \
    X(opna1, g_opna[1].s, NULL)                                                                                        \
    X(opna2, g_opna[2].s, NULL)

typedef struct {
    const char* name;
    void*       ptr;
    size_t      size;
    void (*clear_padding)(void* copy);
    void (*fix)(void* copy);
} devdesc_t;

#define DEV_CLEAR(name_, obj_, fix_)                                                                                   \
    static void clear_##name_(void* copy) {                                                                            \
        __builtin_clear_padding((__typeof__(obj_)*)copy);                                                              \
    }                                                                                                                  \
    _Static_assert(sizeof(obj_) <= sizeof(s_copy), "s_copy is too small for " #name_);
DEV_LIST(DEV_CLEAR)

#define DEV_ENTRY(name_, obj_, fix_) {"dev." #name_, &(obj_), sizeof(obj_), clear_##name_, fix_},
static const devdesc_t s_devs[] = {DEV_LIST(DEV_ENTRY)};
#define DEV_COUNT (sizeof(s_devs) / sizeof(s_devs[0]))

/* the bytes of a device structure as they are hashed */
static void dev_copy(const devdesc_t* d, const void* from) {
    memcpy(s_copy, from, d->size);
    d->clear_padding(s_copy);
    if (d->fix) d->fix(s_copy);
}

static void walk_dev(void) {
    for (size_t i = 0; i < DEV_COUNT; i++) {
        dev_copy(&s_devs[i], s_devs[i].ptr);
        section(PART_DEV, s_devs[i].name, s_devs[i].ptr, s_copy, s_devs[i].size, 0);
    }
}

/* ---- raw regions (idiomverify.c): every byte of the machine state as it lies in memory, unmasked: the
 * whole CPU structure (with the prefix scratch state, CPU_PREV_EIP, the raw overflow flag, statistics),
 * the memory images, every device structure of DEV_LIST, the redraw flags of the renderer */
void state_raw_regions(state_raw_cb_t cb, void* ctx) {
    cb("raw.i386core", &i386core, sizeof(i386core), ctx);
    cb("raw.i386msr", &i386msr, sizeof(i386msr), ctx);
    cb("raw.mem", mem, sizeof(mem), ctx);
    cb("raw.vramex", vramex, sizeof(vramex), ctx);
    if (CPU_EXTMEM != NULL && CPU_EXTMEMSIZE != 0) cb("raw.extmem", CPU_EXTMEM, CPU_EXTMEMSIZE, ctx);
    for (size_t i = 0; i < DEV_COUNT; i++) cb(s_devs[i].name, s_devs[i].ptr, s_devs[i].size, ctx);
    cb("raw.vramupdate", vramupdate, sizeof(vramupdate), ctx);
    cb("raw.tramupdate", tramupdate, sizeof(tramupdate), ctx);
    cb("raw.pcstat", &pcstat, sizeof(pcstat), ctx);
}

/* ---- scr */

static void walk_scr(void) {
    int             w, h;
    const uint16_t* surf = hostsim_surface(&w, &h);
    /* the visible rows, without the unused columns of the 640 pixel wide surface */
    static uint16_t visible[HOSTSIM_SURF_W * HOSTSIM_SURF_H];
    for (int y = 0; y < h; y++) memcpy(visible + (size_t)y * w, surf + (size_t)y * HOSTSIM_SURF_W, (size_t)w * 2);
    section(PART_SCR, "scr.surface", NULL, visible, (size_t)w * h * 2, 0);
    section(PART_SCR, "scr.pal32", np2_pal32, np2_pal32, sizeof(np2_pal32), 0);
    section(PART_SCR, "scr.pal16", np2_pal16, np2_pal16, sizeof(np2_pal16), 0);
    /* what the guest's writes marked for redrawing */
    section(PART_SCR, "scr.vramupdate", vramupdate, vramupdate, sizeof(vramupdate), 0);
    section(PART_SCR, "scr.tramupdate", tramupdate, tramupdate, sizeof(tramupdate), 0);
    /* the renderer state that walk_dev() masks */
    const uint8_t flags[16] = {gdcs.textdisp,        gdcs.grphdisp,      gdcs.palchange,   gdc.clock,
                               cgwindow.writable,    pcstat.screenupdate, tramflag.renewal, tramflag.gaiji,
                               tramflag.curdisp,     tramflag.curdisplast, tramflag.blink,  tramflag.blinkdisp,
                               (uint8_t)tramflag.curpos, (uint8_t)(tramflag.curpos >> 8)};
    section(PART_SCR, "scr.flags", NULL, flags, sizeof(flags), 0);
}

uint32_t hostsim_flags_mask = 0xffffffffu; /* EFLAGS bits that are compared (--trace-flags-mask) */
bool hostsim_draw      = true; /* the run renders the screen (not --no-draw) */
bool hostsim_scr_valid = true; /* false between --load-state and the first frame rendered after it */

static bool scr_available(void) {
    return hostsim_draw && hostsim_scr_valid;
}

static void state_walk(section_cb_t cb, void* ctx) {
    if (!s_crc_ready) crc_init();
    s_walk.cb    = cb;
    s_walk.ctx   = ctx;
    s_walk.count = 0;
    if (wanted(PART_CPU)) walk_cpu();
    if (wanted(PART_MEM)) walk_mem();
    if (wanted(PART_DEV)) walk_dev();
    if (wanted(PART_SCR) && scr_available()) walk_scr();
}

/* ------------------------------------------------------------------------------------------------
 * Hash
 * --------------------------------------------------------------------------------------------- */

static void hash_cb(const section_t* sec, const void* data, uint32_t base, void* ctx) {
    (void)base;
    uint32_t*      part = ctx; /* [PART_COUNT] raw CRC states */
    const uint32_t d    = digest(data, sec->len);
    part[sec->part]     = crc_update(part[sec->part], &d, 4);
}

void state_hash(hostsim_hash_t* out) {
    uint32_t part[PART_COUNT];
    for (int i = 0; i < PART_COUNT; i++) part[i] = 0xffffffffu;
    state_walk(hash_cb, part);
    out->cpu              = ~part[PART_CPU];
    out->mem              = ~part[PART_MEM];
    out->dev              = ~part[PART_DEV];
    out->scr              = ~part[PART_SCR];
    out->has_scr          = scr_available();
    const uint32_t all[3] = {out->cpu, out->mem, out->dev};
    out->all              = ~crc_update(0xffffffffu, all, sizeof(all));
}

const char* hostsim_scr_str(const hostsim_hash_t* h, char buf[12]) {
    if (h->has_scr) {
        snprintf(buf, 12, "%08x", (unsigned)h->scr);
    } else {
        strcpy(buf, "-");
    }
    return buf;
}

/* ------------------------------------------------------------------------------------------------
 * Dump
 * --------------------------------------------------------------------------------------------- */

static void dump_cb(const section_t* sec, const void* data, uint32_t base, void* ctx) {
    FILE*         f = ctx;
    dump_header_t h;
    memset(&h, 0, sizeof(h));
    snprintf(h.name, sizeof(h.name), "%s", sec->name);
    h.base = base;
    h.len  = (uint32_t)sec->len;
    fwrite(&h, sizeof(h), 1, f);
    fwrite(data, 1, sec->len, f);
}

bool state_dump(const char* path) {
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    fwrite(DUMP_MAGIC, 1, sizeof(DUMP_MAGIC) - 1, f);
    state_walk(dump_cb, f);
    return fclose(f) == 0;
}

/* ------------------------------------------------------------------------------------------------
 * Self test: changing a hashed byte must change the hash
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    section_t sec[160];
    size_t    count;
} seclist_t;

static void list_cb(const section_t* sec, const void* data, uint32_t base, void* ctx) {
    (void)data;
    (void)base;
    seclist_t* l = ctx;
    if (l->count < sizeof(l->sec) / sizeof(l->sec[0])) l->sec[l->count++] = *sec;
}

static uint32_t part_hash(int part) {
    uint32_t crc[PART_COUNT];
    for (int i = 0; i < PART_COUNT; i++) crc[i] = 0xffffffffu;
    s_walk.only = part;
    state_walk(hash_cb, crc);
    s_walk.only = -1;
    return ~crc[part];
}

/* flips one byte, looks whether the hash of its part changes, restores it */
static bool poke(uint8_t* p, int part, uint32_t ref) {
    *p ^= 0xff;
    const uint32_t h = part_hash(part);
    *p ^= 0xff;
    return h != ref;
}

/* Returns the number of failures; prints a report to f. */
int state_selftest(FILE* f) {
    static seclist_t list;
    hostsim_hash_t   before, after;
    uint32_t         ref[PART_COUNT];
    int              failures = 0;
    list.count                = 0;
    state_walk(list_cb, &list);
    state_hash(&before);
    for (int i = 0; i < PART_COUNT; i++) ref[i] = part_hash(i);
    if (ref[PART_CPU] != before.cpu || ref[PART_MEM] != before.mem || ref[PART_DEV] != before.dev) {
        fprintf(f, "selftest: FAIL: two hashes of the same state differ\n");
        failures++;
    }

    /* cpu: every byte of the saved CPU structure. The bytes that do not change the hash are listed: they
     * are padding or fields that only matter inside an instruction (see README.md). */
    {
        uint8_t* p       = (uint8_t*)&i386core.s;
        size_t   covered = 0, start = 0;
        bool     in_gap  = false;
        fprintf(f, "selftest: cpu: bytes of i386core.s that are not hashed:");
        for (size_t i = 0; i <= sizeof(i386core.s); i++) {
            const bool hit = i < sizeof(i386core.s) && poke(p + i, PART_CPU, ref[PART_CPU]);
            covered       += hit;
            if (!hit && !in_gap && i < sizeof(i386core.s)) {
                start  = i;
                in_gap = true;
            } else if ((hit || i == sizeof(i386core.s)) && in_gap) {
                fprintf(f, " %zu..%zu", start, i - 1);
                in_gap = false;
            }
        }
        fprintf(f, "\nselftest: cpu: %zu of %zu bytes of i386core.s change the cpu hash\n", covered, sizeof(i386core.s));
        if (!poke((uint8_t*)&i386msr.regs[0], PART_CPU, ref[PART_CPU])) {
            fprintf(f, "selftest: FAIL: MSR 0 does not change the cpu hash\n");
            failures++;
        }
    }

    /* mem, dev, scr: bytes of every section that is hashed from emulator memory (all bytes of small
     * sections, about 256 evenly spaced ones of large sections) */
    for (size_t s = 0; s < list.count; s++) {
        const section_t* sec = &list.sec[s];
        if (sec->part == PART_CPU || sec->src == NULL) continue;
        const devdesc_t* dev = NULL;
        for (size_t i = 0; i < DEV_COUNT; i++) {
            if (sec->part == PART_DEV && s_devs[i].ptr == sec->src) dev = &s_devs[i];
        }
        /* which bytes are expected to count: all, except padding and what the fix functions remove */
        static uint8_t expect[sizeof(s_copy)];
        if (dev) {
            memset(s_copy, 0xff, dev->size);
            dev->clear_padding(s_copy);
            if (dev->fix) dev->fix(s_copy);
            memcpy(expect, s_copy, dev->size);
        }
        const size_t step  = sec->len <= 4096 ? 1 : (sec->len / 256) | 1;
        size_t       poked = 0, changed = 0, bad = 0;
        for (size_t i = 0; i < sec->len; i += (i + step < sec->len || i == sec->len - 1) ? step : sec->len - 1 - i) {
            const bool hit = poke(section_byte(sec, i), sec->part, ref[sec->part]);
            poked++;
            changed += hit;
            if (!hit && (!dev || expect[i] != 0)) {
                if (bad++ < 4) fprintf(f, "selftest: FAIL: %s+0x%zx does not change the %s hash\n", sec->name, i, part_name[sec->part]);
            }
        }
        fprintf(f, "selftest: %-16s %8zu bytes, %5zu poked, %5zu change the %s hash%s\n", sec->name, sec->len, poked, changed,
                part_name[sec->part], bad ? "  FAIL" : (changed < poked ? "  (rest: padding, host pointers, renderer flags)" : ""));
        failures += bad != 0;
    }
    if (scr_available()) {
        /* the surface is hashed from a copy of its visible part: first and last visible pixel */
        int       w, h;
        uint16_t* surf = (uint16_t*)hostsim_surface(&w, &h);
        const bool ok  = poke((uint8_t*)surf, PART_SCR, ref[PART_SCR]) &&
                         poke((uint8_t*)(surf + (size_t)(h - 1) * HOSTSIM_SURF_W + (w - 1)), PART_SCR, ref[PART_SCR]) &&
                         poke(&gdcs.grphdisp, PART_SCR, ref[PART_SCR]);
        fprintf(f, "selftest: scr.surface, scr.flags: %s\n", ok ? "change the scr hash" : "FAIL");
        failures += !ok;
    }
    state_hash(&after);
    if (before.all != after.all || before.cpu != after.cpu || before.mem != after.mem || before.dev != after.dev ||
        before.scr != after.scr) {
        fprintf(f, "selftest: FAIL: the state was not restored\n");
        failures++;
    }
    fprintf(f, "selftest: %s\n", failures ? "FAILED" : "ok");
    return failures;
}
