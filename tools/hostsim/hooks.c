/*
 * hooks.c - what the host harness does at every instruction boundary of the IA-32 interpreter
 * (HOSTSIM_STEP() in np21w/i386c/ia32/cpu.c, see hostsim_hooks.h) and at every port access:
 *
 *   I/O log           every IN/OUT of the machine (direction, width, port, value, emulated clock) is
 *                     folded into a running hash; always on
 *   trace mode        fold the registers (and the port accesses) into a running 64-bit hash, print it
 *                     every N instructions, print one line per instruction and per port access in an
 *                     index range, print the complete state hash at instruction boundaries of a range,
 *                     dump the state at one boundary
 *   opcode histogram  classify the instruction about to be executed
 *   mode statistics   count instructions per CPU mode
 *
 * Nothing here changes the emulated machine. The instruction bytes are read with a private page table
 * walk that touches neither the TLB of the core nor the accessed bits of the guest's page tables, so a
 * run with these options enabled executes exactly what a run without them executes.
 */
#include "cpucore.h"
#include "pccore.h"
#include "iocore.h"
#include "hostsim.h"

unsigned int       hostsim_step_flags;
unsigned long long hostsim_steps;
uint64_t           hostsim_mode_count[4];
const char* const  hostsim_mode_name[4] = {"real", "v86", "prot16", "prot32"};

static inline int cpu_mode(void) {
    if (!CPU_STAT_PM) return 0;
    if (CPU_STAT_VM86) return 1;
    return CPU_STATSAVE.cpu_inst_default.op_32 ? 3 : 2;
}

/* ------------------------------------------------------------------------------------------------
 * Reading guest memory without side effects
 * --------------------------------------------------------------------------------------------- */

static bool peek_phys8(UINT32 addr, UINT8* out) {
    addr &= CPU_ADRSMASK;
    if (addr < 0xa0000) {
        *out = mem[addr];
        return true;
    }
    if (addr < USE_HIMEM) {
        /* text/graphics VRAM is behind access handlers (GRCG, EGC, wait states): never executed, not read */
        if (addr < 0xc0000 || (addr >= 0xe0000 && addr < 0xe8000)) return false;
        *out = (UINT8)memp_read8_codefetch(addr); /* ROM, EMS page frame, BIOS/ITF bank, HMA: plain reads */
        return true;
    }
    if (CPU_EXTMEMBASE != NULL && addr < CPU_EXTLIMIT) {
        *out = CPU_EXTMEMBASE[addr];
        return true;
    }
    return false;
}

static bool peek_phys32(UINT32 addr, UINT32* out) {
    UINT8 b[4];
    for (int i = 0; i < 4; i++) {
        if (!peek_phys8(addr + i, &b[i])) return false;
    }
    *out = b[0] | (b[1] << 8) | (b[2] << 16) | ((UINT32)b[3] << 24);
    return true;
}

/* linear -> physical, like the MMU but without TLB, accessed/dirty bits or faults */
static bool peek_translate(UINT32 lin, UINT32* phys) {
    if (!CPU_STAT_PAGING) {
        *phys = lin;
        return true;
    }
    UINT32 pde, pte;
    if (!peek_phys32((CPU_CR3 & CPU_CR3_PD_MASK) + ((lin >> 22) << 2), &pde) || !(pde & 1)) return false;
    if ((pde & 0x80) && (CPU_CR4 & CPU_CR4_PSE)) {
        *phys = (pde & 0xffc00000) | (lin & 0x003fffff);
        return true;
    }
    if (!peek_phys32((pde & 0xfffff000) + (((lin >> 12) & 0x3ff) << 2), &pte) || !(pte & 1)) return false;
    *phys = (pte & 0xfffff000) | (lin & 0xfff);
    return true;
}

/* Up to max code bytes at CS:EIP (EIP wraps like the interpreter's). Returns the number of bytes read. */
static int peek_code(UINT8* buf, int max) {
    const UINT32 mask  = CPU_STATSAVE.cpu_inst_default.op_32 ? 0xffffffff : 0xffff;
    UINT32       eip   = CPU_EIP;
    UINT32       page  = 1; /* not a page address: forces the first translation */
    UINT32       pbase = 0;
    int          n;
    for (n = 0; n < max; n++, eip++) {
        UINT32 lin = CPU_STAT_CS_BASE + (eip & mask);
        if ((lin & 0xfffff000) != page) {
            if (!peek_translate(lin & 0xfffff000, &pbase)) break;
            page = lin & 0xfffff000;
        }
        if (!peek_phys8(pbase | (lin & 0xfff), &buf[n])) break;
    }
    return n;
}

/* ------------------------------------------------------------------------------------------------
 * Running hashes: two independent 32-bit mixers; each step is a bijection of the state, so one differing
 * value always changes the hash
 * --------------------------------------------------------------------------------------------- */

#define HASH2_INIT {0x811c9dc5u, 0}

static inline void fold(uint32_t h[2], uint32_t v) {
    h[0] = (h[0] ^ v) * 0x01000193u;
    h[1] = (((h[1] << 5) | (h[1] >> 27)) + v) * 0x9e3779b1u;
}

/* ------------------------------------------------------------------------------------------------
 * Trace mode
 * --------------------------------------------------------------------------------------------- */

static struct {
    uint64_t every;     /* print the hash after every this many instructions (0 = never) */
    uint64_t countdown; /* instructions until the next print */
    uint64_t from, to;  /* dump the instructions with from <= index < to */
    uint32_t flags_mask;
    uint32_t h[2];
    FILE*    out;
    /* --step-hash: the complete state hash at boundaries of a range */
    uint64_t sh_from, sh_to, sh_every;
    /* --dump-step: the complete state before one instruction */
    const char* sd_path;
    uint64_t    sd_index;
    bool        sd_done;
} tr;

void hooks_trace_enable(uint64_t every, uint64_t dump_from, uint64_t dump_to, uint32_t flags_mask, FILE* out) {
    const uint32_t init[2] = HASH2_INIT;
    tr.every      = every;
    tr.countdown  = every ? every - (hostsim_steps % every) : 0;
    tr.from       = dump_from;
    tr.to         = dump_to;
    tr.flags_mask = flags_mask;
    tr.h[0]       = init[0];
    tr.h[1]       = init[1];
    tr.out        = out;
    hostsim_step_flags |= HOSTSIM_STEP_TRACE;
}

void hooks_step_hash_enable(uint64_t from, uint64_t to, uint64_t every) {
    tr.sh_from  = from;
    tr.sh_to    = to;
    tr.sh_every = every ? every : 1;
}

void hooks_step_dump_enable(uint64_t index, const char* path) {
    tr.sd_index = index;
    tr.sd_path  = path;
    tr.sd_done  = false;
}

bool hooks_step_dump_done(void) {
    return tr.sd_path == NULL || tr.sd_done;
}

static void trace_print(uint64_t n) {
    fprintf(tr.out, "trace n=%llu hash=%08x%08x\n", (unsigned long long)n, (unsigned)tr.h[1], (unsigned)tr.h[0]);
}

void hooks_trace_finish(void) {
    if (hostsim_step_flags & HOSTSIM_STEP_TRACE) {
        fprintf(tr.out, "trace end n=%llu hash=%08x%08x\n", hostsim_steps, (unsigned)tr.h[1], (unsigned)tr.h[0]);
    }
}

static void trace_dump(uint64_t index, UINT32 eflags) {
    UINT8 code[8];
    int   n = peek_code(code, 8);
    char  bytes[3 * 8 + 1];
    for (int i = 0; i < 8; i++) {
        if (i < n) {
            sprintf(bytes + i * 2, "%02x", code[i]);
        } else {
            strcpy(bytes + i * 2, "??");
        }
    }
    fprintf(tr.out,
            "T %llu %04x:%08x eax=%08x ecx=%08x edx=%08x ebx=%08x esp=%08x ebp=%08x esi=%08x edi=%08x efl=%08x "
            "ds=%04x es=%04x ss=%04x fs=%04x gs=%04x %s %s\n",
            (unsigned long long)index, CPU_CS, CPU_EIP, CPU_EAX, CPU_ECX, CPU_EDX, CPU_EBX, CPU_ESP, CPU_EBP, CPU_ESI,
            CPU_EDI, eflags, CPU_DS, CPU_ES, CPU_SS, CPU_FS, CPU_GS, hostsim_mode_name[cpu_mode()], bytes);
}

/* "S" line: everything that can differ, as it is before the instruction with this index executes */
static void step_hash_print(uint64_t index) {
    hostsim_hash_t h;
    char           scr[12];
    state_hash(&h);
    fprintf(tr.out, "S %llu hash=%08x io=%llu iohash=%08x%08x scr=%s trace=%08x%08x cpu=%08x mem=%08x dev=%08x\n",
            (unsigned long long)index, (unsigned)h.all, (unsigned long long)hostsim_io_count, (unsigned)hostsim_io_hash[1],
            (unsigned)hostsim_io_hash[0], hostsim_scr_str(&h, scr), (unsigned)tr.h[1], (unsigned)tr.h[0], (unsigned)h.cpu,
            (unsigned)h.mem, (unsigned)h.dev);
}

static void trace_step(uint64_t index) {
    const UINT32 eflags = REAL_EFLAGREG & tr.flags_mask;
    fold(tr.h, CPU_CS);
    fold(tr.h, CPU_EIP);
    fold(tr.h, CPU_EAX);
    fold(tr.h, CPU_ECX);
    fold(tr.h, CPU_EDX);
    fold(tr.h, CPU_EBX);
    fold(tr.h, CPU_ESP);
    fold(tr.h, CPU_EBP);
    fold(tr.h, CPU_ESI);
    fold(tr.h, CPU_EDI);
    fold(tr.h, eflags);
    fold(tr.h, CPU_DS);
    fold(tr.h, CPU_ES);
    fold(tr.h, CPU_SS);
    fold(tr.h, CPU_FS);
    fold(tr.h, CPU_GS);
    if (index >= tr.from && index < tr.to) trace_dump(index, eflags);
    if (index >= tr.sh_from && index < tr.sh_to && ((index - tr.sh_from) % tr.sh_every == 0 || index == tr.sh_to - 1)) {
        step_hash_print(index);
    }
    if (tr.sd_path != NULL && index == tr.sd_index && !tr.sd_done) {
        if (!state_dump(tr.sd_path)) {
            fprintf(stderr, "hostsim: cannot write %s\n", tr.sd_path);
            exit(1);
        }
        tr.sd_done = true;
    }
    if (tr.every && --tr.countdown == 0) {
        tr.countdown = tr.every;
        trace_print(index + 1);
    }
}

/* ------------------------------------------------------------------------------------------------
 * I/O log: the program is linked with --wrap=iocore_out8 ... --wrap=iocore_inp32, which sends every call
 * of the port dispatcher from another source file here: the CPU's IN/OUT/INS/OUTS instructions
 * (i386c/ia32/cpu_io.c) and the port accesses of the BIOS emulation. What a device does with a value is
 * not visible in the CPU or in memory (palette, FM registers, GDC parameters, IDE data); the log is.
 *
 * Each access folds (direction and width, port, value, emulated clock at the access) into a running
 * hash that is printed in the "frame=" and "S" lines, and in trace mode into the trace hash as well.
 * --------------------------------------------------------------------------------------------- */

uint64_t hostsim_io_count;
uint32_t hostsim_io_hash[2] = HASH2_INIT;

enum { IO_OUT8, IO_OUT16, IO_OUT32, IO_IN8, IO_IN16, IO_IN32 };
static const char* const io_name[] = {"out8", "out16", "out32", "in8", "in16", "in32"};
static const int         io_digits[] = {2, 4, 8, 2, 4, 8};

static inline UINT32 io_clock(void) {
    return (UINT32)(CPU_CLOCK + CPU_BASECLOCK - CPU_REMCLOCK); /* the core's "now" (pccore.h) */
}

static void io_event(int kind, UINT port, UINT32 value, UINT32 clk) {
    const UINT32 what = ((UINT32)kind << 16) | (port & 0xffff);
    fold(hostsim_io_hash, what);
    fold(hostsim_io_hash, value);
    fold(hostsim_io_hash, clk);
    hostsim_io_count++;
    if (hostsim_step_flags & HOSTSIM_STEP_TRACE) {
        /* the instruction that is executing (port accesses of the reset code come before instruction 0) */
        const uint64_t index = hostsim_steps ? hostsim_steps - 1 : 0;
        fold(tr.h, what);
        fold(tr.h, value);
        fold(tr.h, clk);
        if (index >= tr.from && index < tr.to) {
            fprintf(tr.out, "IO %llu %s port=%04x val=%0*x clk=%08x\n", (unsigned long long)index, io_name[kind], port & 0xffff,
                    io_digits[kind], (unsigned)value, (unsigned)clk);
        }
    }
}

void IOOUTCALL   __real_iocore_out8(UINT port, REG8 dat);
void IOOUTCALL   __real_iocore_out16(UINT port, REG16 dat);
void IOOUTCALL   __real_iocore_out32(UINT port, UINT32 dat);
REG8 IOINPCALL   __real_iocore_inp8(UINT port);
REG16 IOINPCALL  __real_iocore_inp16(UINT port);
UINT32 IOINPCALL __real_iocore_inp32(UINT port);

void IOOUTCALL __wrap_iocore_out8(UINT port, REG8 dat) {
    io_event(IO_OUT8, port, (UINT8)dat, io_clock());
    __real_iocore_out8(port, dat);
}

void IOOUTCALL __wrap_iocore_out16(UINT port, REG16 dat) {
    io_event(IO_OUT16, port, (UINT16)dat, io_clock());
    __real_iocore_out16(port, dat);
}

void IOOUTCALL __wrap_iocore_out32(UINT port, UINT32 dat) {
    io_event(IO_OUT32, port, dat, io_clock());
    __real_iocore_out32(port, dat);
}

REG8 IOINPCALL __wrap_iocore_inp8(UINT port) {
    const UINT32 clk = io_clock();
    const REG8   dat = __real_iocore_inp8(port);
    io_event(IO_IN8, port, (UINT8)dat, clk);
    return dat;
}

REG16 IOINPCALL __wrap_iocore_inp16(UINT port) {
    const UINT32 clk = io_clock();
    const REG16  dat = __real_iocore_inp16(port);
    io_event(IO_IN16, port, (UINT16)dat, clk);
    return dat;
}

UINT32 IOINPCALL __wrap_iocore_inp32(UINT port) {
    const UINT32 clk = io_clock();
    const UINT32 dat = __real_iocore_inp32(port);
    io_event(IO_IN32, port, dat, clk);
    return dat;
}

/* ------------------------------------------------------------------------------------------------
 * Opcode histogram
 * --------------------------------------------------------------------------------------------- */

enum { FORM_NONE = 0, FORM_REG = 1, FORM_MEM = 2, FORM_UNREADABLE = 3 };

/* histogram key: mode(2) o66(1) a67(1) rep(2) map(1) opcode(8) form(2) reg(3) */
#define KEY_BITS 20
#define KEY(mode, o66, a67, rep, map, op, form, reg)                                                                   \
    (((mode) << 18) | ((o66) << 17) | ((a67) << 16) | ((rep) << 14) | ((map) << 13) | ((op) << 5) | ((form) << 3) | (reg))
#define KEY_MODE(k) (((k) >> 18) & 3)
#define KEY_O66(k)  (((k) >> 17) & 1)
#define KEY_A67(k)  (((k) >> 16) & 1)
#define KEY_REP(k)  (((k) >> 14) & 3)
#define KEY_MAP(k)  (((k) >> 13) & 1)
#define KEY_OP(k)   (((k) >> 5) & 0xff)
#define KEY_FORM(k) (((k) >> 3) & 3)
#define KEY_REG(k)  ((k) & 7)

static uint64_t* oh_count; /* [1 << KEY_BITS] instructions */
static uint64_t* oh_iters; /* [1 << KEY_BITS] iterations of REP string instructions */
static uint64_t  oh_total, oh_unreadable, oh_rep_restarts;
static uint64_t  oh_prefix[256];     /* instructions carrying this prefix byte */
static uint64_t  oh_ea16[3][8];      /* memory operands, 16-bit addressing: [mod][rm] */
static uint64_t  oh_ea32[3][8];      /* memory operands, 32-bit addressing: [mod][rm] (rm 4 = SIB) */
static uint64_t  oh_len[16];         /* instructions by number of prefix bytes */

/* the REP string instruction entered at the previous boundary */
static struct {
    bool   active;
    bool   as32;
    int    zf_check; /* 0: none, 1: REPE (ends on ZF=0), 2: REPNE (ends on ZF=1) */
    UINT32 lin;
    UINT32 count;
    UINT32 key;
} oh_rep;
/* REP string instructions that stopped early (time slice used up, fault): entering one of them again
 * continues the same instruction and is not counted a second time */
static UINT32 oh_pending[4];
static bool   oh_pending_valid[4];
static int    oh_pending_next;

/* opcodes with a ModRM byte: one bit per opcode */
static UINT8 has_modrm[2][256];

static void modrm_range(int map, int from, int to) {
    for (int i = from; i <= to; i++) has_modrm[map][i] = 1;
}

static void modrm_init(void) {
    for (int base = 0x00; base <= 0x38; base += 8) modrm_range(0, base, base + 3); /* ALU Eb,Gb .. Gv,Ev */
    modrm_range(0, 0x62, 0x63);
    has_modrm[0][0x69] = has_modrm[0][0x6b] = 1;
    modrm_range(0, 0x80, 0x8f);
    modrm_range(0, 0xc0, 0xc1);
    modrm_range(0, 0xc4, 0xc7);
    modrm_range(0, 0xd0, 0xd3);
    modrm_range(0, 0xd8, 0xdf);
    modrm_range(0, 0xf6, 0xf7);
    modrm_range(0, 0xfe, 0xff);

    modrm_range(1, 0x00, 0x03);
    has_modrm[1][0x0d] = 1;
    modrm_range(1, 0x10, 0x18);
    has_modrm[1][0x1f] = 1;
    modrm_range(1, 0x20, 0x24);
    has_modrm[1][0x26] = 1;
    modrm_range(1, 0x28, 0x2f);
    modrm_range(1, 0x40, 0x76);
    modrm_range(1, 0x78, 0x7f);
    modrm_range(1, 0x90, 0x9f);
    has_modrm[1][0xa3] = has_modrm[1][0xa4] = has_modrm[1][0xa5] = 1;
    modrm_range(1, 0xab, 0xaf);
    modrm_range(1, 0xb0, 0xb7);
    modrm_range(1, 0xba, 0xc7);
    modrm_range(1, 0xd0, 0xff);
}

/* opcodes whose ModRM reg field selects the operation */
static bool is_group(int map, int op) {
    if (map == 0) {
        switch (op) {
            case 0x80: case 0x81: case 0x82: case 0x83: case 0x8f: case 0xc0: case 0xc1: case 0xc6: case 0xc7:
            case 0xd0: case 0xd1: case 0xd2: case 0xd3: case 0xf6: case 0xf7: case 0xfe: case 0xff:
                return true;
            default:
                return op >= 0xd8 && op <= 0xdf; /* x87 */
        }
    }
    return op == 0x00 || op == 0x01 || op == 0x18 || op == 0xba || op == 0xc7 || op == 0xae ||
           (op >= 0x71 && op <= 0x73);
}

static bool is_string_op(int map, int op) {
    return map == 0 && ((op >= 0x6c && op <= 0x6f) || (op >= 0xa4 && op <= 0xa7) || (op >= 0xaa && op <= 0xaf));
}

bool hooks_ophist_enable(void) {
    oh_count = calloc((size_t)1 << KEY_BITS, sizeof(uint64_t));
    oh_iters = calloc((size_t)1 << KEY_BITS, sizeof(uint64_t));
    if (!oh_count || !oh_iters) return false;
    modrm_init();
    hostsim_step_flags |= HOSTSIM_STEP_OPHIST;
    return true;
}

static void ophist_finish_rep(UINT32 lin_now) {
    const UINT32 mask  = oh_rep.as32 ? 0xffffffff : 0xffff;
    const UINT32 count = CPU_ECX & mask;
    oh_iters[oh_rep.key] += (oh_rep.count - count) & mask;
    oh_rep.active = false;
    /* the interpreter leaves a REP loop early only with the count not exhausted and the end condition
     * not met; it then points EIP back to the instruction */
    bool stopped = count != 0;
    if (stopped && oh_rep.zf_check) {
        const bool zf = (CPU_FLAGL & Z_FLAG) != 0;
        stopped       = (oh_rep.zf_check == 1) ? zf : !zf;
    }
    if (stopped) {
        (void)lin_now;
        oh_pending[oh_pending_next]       = oh_rep.lin;
        oh_pending_valid[oh_pending_next] = true;
        oh_pending_next                   = (oh_pending_next + 1) & 3;
    }
}

static void ophist_step(void) {
    const UINT32 lin = CPU_STAT_CS_BASE + CPU_EIP;
    if (oh_rep.active) ophist_finish_rep(lin);

    UINT8     code[MAX_PREFIX + 3];
    const int n    = peek_code(code, sizeof(code));
    const int mode = cpu_mode();
    int       o66 = 0, a67 = 0, rep = 0, pos = 0;
    UINT8     prefixes[MAX_PREFIX];
    int       nprefix = 0;

    for (; pos < n && nprefix < MAX_PREFIX; pos++) {
        const UINT8 b = code[pos];
        if (b == 0x66) {
            o66 = 1;
        } else if (b == 0x67) {
            a67 = 1;
        } else if (b == 0xf3) {
            rep = 1;
        } else if (b == 0xf2) {
            rep = 2;
        } else if (b != 0x26 && b != 0x2e && b != 0x36 && b != 0x3e && b != 0x64 && b != 0x65 && b != 0xf0) {
            break;
        }
        prefixes[nprefix++] = b;
    }

    int map = 0, op = 0, form = FORM_NONE, reg = 0;
    if (pos >= n) {
        form = FORM_UNREADABLE; /* code not mapped (the fetch will fault) or more prefixes than allowed */
    } else {
        op = code[pos++];
        if (op == 0x0f) {
            map = 1;
            if (pos >= n) {
                form = FORM_UNREADABLE;
            } else {
                op = code[pos++];
            }
        }
        if (form != FORM_UNREADABLE && has_modrm[map][op]) {
            if (pos >= n) {
                form = FORM_UNREADABLE;
            } else {
                const UINT8 modrm = code[pos];
                const int   mod   = modrm >> 6;
                form              = (mod == 3) ? FORM_REG : FORM_MEM;
                if (is_group(map, op)) reg = (modrm >> 3) & 7;
                /* MOV to/from control, debug and test registers: always register form */
                if (map == 1 && op >= 0x20 && op <= 0x26) form = FORM_REG;
                if (form == FORM_MEM) {
                    const int as32 = CPU_STATSAVE.cpu_inst_default.as_32 ^ a67;
                    (as32 ? oh_ea32 : oh_ea16)[mod][modrm & 7]++;
                }
            }
        }
    }
    if (form == FORM_UNREADABLE) {
        oh_unreadable++;
        map = 0;
        op  = 0;
        reg = 0;
    }
    const UINT32 key = KEY(mode, o66, a67, rep, map, op, form, reg);

    if (rep && form != FORM_UNREADABLE && is_string_op(map, op)) {
        oh_rep.active   = true;
        oh_rep.as32     = (CPU_STATSAVE.cpu_inst_default.as_32 ^ a67) != 0;
        oh_rep.zf_check = (op == 0xa6 || op == 0xa7 || op == 0xae || op == 0xaf) ? rep : 0;
        oh_rep.lin      = lin;
        oh_rep.count    = CPU_ECX & (oh_rep.as32 ? 0xffffffff : 0xffff);
        oh_rep.key      = key;
        for (int i = 0; i < 4; i++) {
            if (oh_pending_valid[i] && oh_pending[i] == lin) {
                oh_pending_valid[i] = false;
                oh_rep_restarts++;
                return; /* the same instruction continues: counted when it started */
            }
        }
    }

    oh_count[key]++;
    oh_total++;
    oh_len[nprefix]++;
    for (int i = 0; i < nprefix; i++) oh_prefix[prefixes[i]]++;
}

/* ---- report */

static const char* const op1_name[256] = {
    "ADD Eb,Gb", "ADD Ev,Gv", "ADD Gb,Eb", "ADD Gv,Ev", "ADD AL,Ib", "ADD eAX,Iv", "PUSH ES", "POP ES",
    "OR Eb,Gb", "OR Ev,Gv", "OR Gb,Eb", "OR Gv,Ev", "OR AL,Ib", "OR eAX,Iv", "PUSH CS", "(0F)",
    "ADC Eb,Gb", "ADC Ev,Gv", "ADC Gb,Eb", "ADC Gv,Ev", "ADC AL,Ib", "ADC eAX,Iv", "PUSH SS", "POP SS",
    "SBB Eb,Gb", "SBB Ev,Gv", "SBB Gb,Eb", "SBB Gv,Ev", "SBB AL,Ib", "SBB eAX,Iv", "PUSH DS", "POP DS",
    "AND Eb,Gb", "AND Ev,Gv", "AND Gb,Eb", "AND Gv,Ev", "AND AL,Ib", "AND eAX,Iv", "(ES:)", "DAA",
    "SUB Eb,Gb", "SUB Ev,Gv", "SUB Gb,Eb", "SUB Gv,Ev", "SUB AL,Ib", "SUB eAX,Iv", "(CS:)", "DAS",
    "XOR Eb,Gb", "XOR Ev,Gv", "XOR Gb,Eb", "XOR Gv,Ev", "XOR AL,Ib", "XOR eAX,Iv", "(SS:)", "AAA",
    "CMP Eb,Gb", "CMP Ev,Gv", "CMP Gb,Eb", "CMP Gv,Ev", "CMP AL,Ib", "CMP eAX,Iv", "(DS:)", "AAS",
    "INC eAX", "INC eCX", "INC eDX", "INC eBX", "INC eSP", "INC eBP", "INC eSI", "INC eDI",
    "DEC eAX", "DEC eCX", "DEC eDX", "DEC eBX", "DEC eSP", "DEC eBP", "DEC eSI", "DEC eDI",
    "PUSH eAX", "PUSH eCX", "PUSH eDX", "PUSH eBX", "PUSH eSP", "PUSH eBP", "PUSH eSI", "PUSH eDI",
    "POP eAX", "POP eCX", "POP eDX", "POP eBX", "POP eSP", "POP eBP", "POP eSI", "POP eDI",
    "PUSHA", "POPA", "BOUND Gv,Ma", "ARPL Ew,Gw", "(FS:)", "(GS:)", "(o66)", "(a67)",
    "PUSH Iv", "IMUL Gv,Ev,Iv", "PUSH Ib", "IMUL Gv,Ev,Ib", "INSB", "INSW/D", "OUTSB", "OUTSW/D",
    "JO Jb", "JNO Jb", "JB Jb", "JNB Jb", "JZ Jb", "JNZ Jb", "JBE Jb", "JA Jb",
    "JS Jb", "JNS Jb", "JP Jb", "JNP Jb", "JL Jb", "JGE Jb", "JLE Jb", "JG Jb",
    "GRP1 Eb,Ib", "GRP1 Ev,Iv", "GRP1 Eb,Ib", "GRP1 Ev,Ib", "TEST Eb,Gb", "TEST Ev,Gv", "XCHG Eb,Gb", "XCHG Ev,Gv",
    "MOV Eb,Gb", "MOV Ev,Gv", "MOV Gb,Eb", "MOV Gv,Ev", "MOV Ew,Sw", "LEA Gv,M", "MOV Sw,Ew", "POP Ev",
    "NOP", "XCHG eAX,eCX", "XCHG eAX,eDX", "XCHG eAX,eBX", "XCHG eAX,eSP", "XCHG eAX,eBP", "XCHG eAX,eSI",
    "XCHG eAX,eDI",
    "CBW/CWDE", "CWD/CDQ", "CALL Ap", "WAIT", "PUSHF", "POPF", "SAHF", "LAHF",
    "MOV AL,Ob", "MOV eAX,Ov", "MOV Ob,AL", "MOV Ov,eAX", "MOVSB", "MOVSW/D", "CMPSB", "CMPSW/D",
    "TEST AL,Ib", "TEST eAX,Iv", "STOSB", "STOSW/D", "LODSB", "LODSW/D", "SCASB", "SCASW/D",
    "MOV AL,Ib", "MOV CL,Ib", "MOV DL,Ib", "MOV BL,Ib", "MOV AH,Ib", "MOV CH,Ib", "MOV DH,Ib", "MOV BH,Ib",
    "MOV eAX,Iv", "MOV eCX,Iv", "MOV eDX,Iv", "MOV eBX,Iv", "MOV eSP,Iv", "MOV eBP,Iv", "MOV eSI,Iv", "MOV eDI,Iv",
    "GRP2 Eb,Ib", "GRP2 Ev,Ib", "RET Iw", "RET", "LES Gv,Mp", "LDS Gv,Mp", "MOV Eb,Ib", "MOV Ev,Iv",
    "ENTER Iw,Ib", "LEAVE", "RETF Iw", "RETF", "INT3", "INT Ib", "INTO", "IRET",
    "GRP2 Eb,1", "GRP2 Ev,1", "GRP2 Eb,CL", "GRP2 Ev,CL", "AAM Ib", "AAD Ib", "SALC", "XLAT",
    "ESC D8", "ESC D9", "ESC DA", "ESC DB", "ESC DC", "ESC DD", "ESC DE", "ESC DF",
    "LOOPNE Jb", "LOOPE Jb", "LOOP Jb", "JCXZ Jb", "IN AL,Ib", "IN eAX,Ib", "OUT Ib,AL", "OUT Ib,eAX",
    "CALL Jv", "JMP Jv", "JMP Ap", "JMP Jb", "IN AL,DX", "IN eAX,DX", "OUT DX,AL", "OUT DX,eAX",
    "(LOCK)", "INT1", "(REPNE)", "(REP)", "HLT", "CMC", "GRP3 Eb", "GRP3 Ev",
    "CLC", "STC", "CLI", "STI", "CLD", "STD", "GRP4 Eb", "GRP5 Ev",
};

static const char* const grp1_name[8] = {"ADD", "OR", "ADC", "SBB", "AND", "SUB", "XOR", "CMP"};
static const char* const grp2_name[8] = {"ROL", "ROR", "RCL", "RCR", "SHL", "SHR", "SAL", "SAR"};
static const char* const grp3_name[8] = {"TEST", "TEST", "NOT", "NEG", "MUL", "IMUL", "DIV", "IDIV"};
static const char* const grp5_name[8] = {"INC", "DEC", "CALL", "CALLF", "JMP", "JMPF", "PUSH", "?"};
static const char* const grp6_name[8] = {"SLDT", "STR", "LLDT", "LTR", "VERR", "VERW", "?", "?"};
static const char* const grp7_name[8] = {"SGDT", "SIDT", "LGDT", "LIDT", "SMSW", "?", "LMSW", "INVLPG"};
static const char* const grp8_name[8] = {"?", "?", "?", "?", "BT", "BTS", "BTR", "BTC"};
static const char* const cc_name[16]  = {"O", "NO", "B", "NB", "Z", "NZ", "BE", "A", "S", "NS", "P", "NP", "L", "GE", "LE", "G"};

static void op_name(char* out, size_t len, int map, int op, int form, int reg) {
    if (form == FORM_UNREADABLE) {
        snprintf(out, len, "(code not readable)");
        return;
    }
    if (map == 0) {
        const char* base = op1_name[op];
        const char* sub  = NULL;
        if (op >= 0x80 && op <= 0x83) sub = grp1_name[reg];
        else if (op == 0xc0 || op == 0xc1 || (op >= 0xd0 && op <= 0xd3)) sub = grp2_name[reg];
        else if (op == 0xf6 || op == 0xf7) sub = grp3_name[reg];
        else if (op == 0xfe || op == 0xff) sub = grp5_name[reg];
        if (sub) {
            snprintf(out, len, "%s%s", sub, strchr(base, ' ') ? strchr(base, ' ') : "");
        } else {
            snprintf(out, len, "%s", base);
        }
        return;
    }
    const char* name = NULL;
    char        tmp[32];
    switch (op) {
        case 0x00: snprintf(tmp, sizeof(tmp), "%s Ew", grp6_name[reg]); name = tmp; break;
        case 0x01: snprintf(tmp, sizeof(tmp), "%s", grp7_name[reg]); name = tmp; break;
        case 0x02: name = "LAR Gv,Ew"; break;
        case 0x03: name = "LSL Gv,Ew"; break;
        case 0x06: name = "CLTS"; break;
        case 0x08: name = "INVD"; break;
        case 0x09: name = "WBINVD"; break;
        case 0x20: name = "MOV Rd,Cd"; break;
        case 0x21: name = "MOV Rd,Dd"; break;
        case 0x22: name = "MOV Cd,Rd"; break;
        case 0x23: name = "MOV Dd,Rd"; break;
        case 0x30: name = "WRMSR"; break;
        case 0x31: name = "RDTSC"; break;
        case 0x32: name = "RDMSR"; break;
        case 0xa0: name = "PUSH FS"; break;
        case 0xa1: name = "POP FS"; break;
        case 0xa2: name = "CPUID"; break;
        case 0xa3: name = "BT Ev,Gv"; break;
        case 0xa4: name = "SHLD Ev,Gv,Ib"; break;
        case 0xa5: name = "SHLD Ev,Gv,CL"; break;
        case 0xa8: name = "PUSH GS"; break;
        case 0xa9: name = "POP GS"; break;
        case 0xab: name = "BTS Ev,Gv"; break;
        case 0xac: name = "SHRD Ev,Gv,Ib"; break;
        case 0xad: name = "SHRD Ev,Gv,CL"; break;
        case 0xaf: name = "IMUL Gv,Ev"; break;
        case 0xb0: name = "CMPXCHG Eb,Gb"; break;
        case 0xb1: name = "CMPXCHG Ev,Gv"; break;
        case 0xb2: name = "LSS Gv,Mp"; break;
        case 0xb3: name = "BTR Ev,Gv"; break;
        case 0xb4: name = "LFS Gv,Mp"; break;
        case 0xb5: name = "LGS Gv,Mp"; break;
        case 0xb6: name = "MOVZX Gv,Eb"; break;
        case 0xb7: name = "MOVZX Gv,Ew"; break;
        case 0xba: snprintf(tmp, sizeof(tmp), "%s Ev,Ib", grp8_name[reg]); name = tmp; break;
        case 0xbb: name = "BTC Ev,Gv"; break;
        case 0xbc: name = "BSF Gv,Ev"; break;
        case 0xbd: name = "BSR Gv,Ev"; break;
        case 0xbe: name = "MOVSX Gv,Eb"; break;
        case 0xbf: name = "MOVSX Gv,Ew"; break;
        case 0xc0: name = "XADD Eb,Gb"; break;
        case 0xc1: name = "XADD Ev,Gv"; break;
        default:
            if (op >= 0x80 && op <= 0x8f) {
                snprintf(tmp, sizeof(tmp), "J%s Jv", cc_name[op & 15]);
            } else if (op >= 0x90 && op <= 0x9f) {
                snprintf(tmp, sizeof(tmp), "SET%s Eb", cc_name[op & 15]);
            } else if (op >= 0x40 && op <= 0x4f) {
                snprintf(tmp, sizeof(tmp), "CMOV%s Gv,Ev", cc_name[op & 15]);
            } else if (op >= 0xc8 && op <= 0xcf) {
                snprintf(tmp, sizeof(tmp), "BSWAP r%d", op & 7);
            } else {
                snprintf(tmp, sizeof(tmp), "0F %02X", op);
            }
            name = tmp;
            break;
    }
    snprintf(out, len, "%s", name);
}

typedef struct {
    UINT32   key;
    uint64_t count;
    uint64_t iters;
} oh_row_t;

static int row_cmp(const void* a, const void* b) {
    const oh_row_t* x = a;
    const oh_row_t* y = b;
    if (x->count != y->count) return x->count < y->count ? 1 : -1;
    return x->key < y->key ? -1 : (x->key > y->key);
}

static const char* const form_name[4] = {"-", "reg", "mem", "?"};
static const char* const rep_name[3]  = {"-", "F3", "F2"};

static void print_rows(FILE* f, oh_row_t* rows, size_t n, bool full) {
    qsort(rows, n, sizeof(rows[0]), row_cmp);
    uint64_t cum = 0;
    if (full) {
        fprintf(f, "#      count       %%    cum%%  mode   o66 a67 rep opcode form /r  instruction             rep iterations\n");
    } else {
        fprintf(f, "#      count       %%    cum%%  opcode form /r  instruction             rep iterations\n");
    }
    for (size_t i = 0; i < n; i++) {
        const UINT32 k = rows[i].key;
        char         name[40], opc[8], regs[4];
        op_name(name, sizeof(name), KEY_MAP(k), KEY_OP(k), KEY_FORM(k), KEY_REG(k));
        snprintf(opc, sizeof(opc), KEY_MAP(k) ? "0F %02X" : "%02X", KEY_OP(k));
        if (KEY_FORM(k) != FORM_UNREADABLE && has_modrm[KEY_MAP(k)][KEY_OP(k)] && is_group(KEY_MAP(k), KEY_OP(k))) {
            snprintf(regs, sizeof(regs), "/%d", KEY_REG(k));
        } else {
            strcpy(regs, "-");
        }
        cum += rows[i].count;
        fprintf(f, "%12llu %7.3f %7.3f  ", (unsigned long long)rows[i].count, 100.0 * rows[i].count / oh_total,
                100.0 * cum / oh_total);
        if (full) {
            fprintf(f, "%-6s %-3s %-3s %-3s ", hostsim_mode_name[KEY_MODE(k)], KEY_O66(k) ? "66" : "-",
                    KEY_A67(k) ? "67" : "-", rep_name[KEY_REP(k)]);
        }
        fprintf(f, "%-6s %-4s %-3s %-23s", opc, form_name[KEY_FORM(k)], regs, name);
        if (rows[i].iters) fprintf(f, " %llu", (unsigned long long)rows[i].iters);
        fputc('\n', f);
    }
}

bool hooks_ophist_write(const char* path) {
    if (!oh_count) return false;
    if (oh_rep.active) ophist_finish_rep(0); /* the last instruction of the run */
    FILE* f = fopen(path, "w");
    if (!f) return false;

    const size_t nkeys = (size_t)1 << KEY_BITS;
    size_t       used  = 0;
    for (size_t k = 0; k < nkeys; k++) used += oh_count[k] != 0;
    oh_row_t* rows = calloc(used ? used : 1, sizeof(oh_row_t));
    oh_row_t* agg  = calloc(used ? used : 1, sizeof(oh_row_t));
    if (!rows || !agg) {
        fclose(f);
        return false;
    }
    size_t   n = 0, nagg = 0;
    uint64_t by_mode[4] = {0}, by_form[4] = {0}, iters_total = 0, rep_insts = 0;
    for (size_t k = 0; k < nkeys; k++) {
        if (!oh_count[k]) continue;
        rows[n].key   = (UINT32)k;
        rows[n].count = oh_count[k];
        rows[n].iters = oh_iters[k];
        n++;
        by_mode[KEY_MODE(k)] += oh_count[k];
        by_form[KEY_FORM(k)] += oh_count[k];
        iters_total          += oh_iters[k];
        if (KEY_REP(k) && is_string_op(KEY_MAP(k), KEY_OP(k))) rep_insts += oh_count[k];
        /* the same opcode over all modes and prefixes */
        const UINT32 akey = KEY(0, 0, 0, 0, KEY_MAP(k), KEY_OP(k), KEY_FORM(k), KEY_REG(k));
        size_t       j;
        for (j = 0; j < nagg; j++) {
            if (agg[j].key == akey) break;
        }
        if (j == nagg) {
            agg[nagg++].key = akey;
        }
        agg[j].count += oh_count[k];
        agg[j].iters += oh_iters[k];
    }
    if (oh_total == 0) oh_total = 1; /* nothing executed: avoid dividing by zero below */

    fprintf(f, "# hostsim opcode histogram\n");
    fprintf(f, "# instructions executed: %llu (instruction boundaries seen: %llu)\n", (unsigned long long)(n ? oh_total : 0),
            (unsigned long long)((n ? oh_total : 0) + oh_rep_restarts));
    fprintf(f, "#   a REP string instruction counts once, whatever its repeat count; it was entered again %llu times\n"
               "#   after a time slice ended or a fault (not counted). REP string instructions: %llu, iterations: %llu\n",
            (unsigned long long)oh_rep_restarts, (unsigned long long)rep_insts, (unsigned long long)iters_total);
    fprintf(f, "# by CPU mode:");
    for (int i = 0; i < 4; i++) {
        fprintf(f, " %s %llu (%.3f%%)", hostsim_mode_name[i], (unsigned long long)by_mode[i], 100.0 * by_mode[i] / oh_total);
    }
    fprintf(f, "\n# by operand form: no ModRM %llu (%.3f%%), register %llu (%.3f%%), memory %llu (%.3f%%), unreadable %llu\n",
            (unsigned long long)by_form[FORM_NONE], 100.0 * by_form[FORM_NONE] / oh_total,
            (unsigned long long)by_form[FORM_REG], 100.0 * by_form[FORM_REG] / oh_total,
            (unsigned long long)by_form[FORM_MEM], 100.0 * by_form[FORM_MEM] / oh_total,
            (unsigned long long)oh_unreadable);
    fprintf(f, "# columns: mode = real / v86 / prot16 / prot32 (protected mode, default operand size of CS);\n"
               "#   o66, a67 = operand / address size prefix present; rep = F3 / F2 prefix; form = ModRM mod 3 (reg) or\n"
               "#   memory operand (mem), '-' for opcodes without ModRM; /r = ModRM reg field of group opcodes\n");

    fprintf(f, "\n## 1. by mode, prefixes, opcode and operand form (%zu rows)\n", n);
    print_rows(f, rows, n, true);
    fprintf(f, "\n## 2. by opcode and operand form, all modes and prefixes together (%zu rows)\n", nagg);
    print_rows(f, agg, nagg, false);

    fprintf(f, "\n## 3. prefixes (instructions carrying the prefix byte)\n#      count       %%  prefix\n");
    static const UINT8 pfx[]      = {0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65, 0x66, 0x67, 0xf0, 0xf2, 0xf3};
    static const char* pfx_name[] = {"ES:", "CS:", "SS:", "DS:", "FS:", "GS:", "operand size", "address size",
                                     "LOCK", "REPNE", "REP/REPE"};
    for (size_t i = 0; i < sizeof(pfx); i++) {
        fprintf(f, "%12llu %7.3f  %02X %s\n", (unsigned long long)oh_prefix[pfx[i]], 100.0 * oh_prefix[pfx[i]] / oh_total,
                pfx[i], pfx_name[i]);
    }
    fprintf(f, "#      count       %%  number of prefix bytes\n");
    for (int i = 0; i <= MAX_PREFIX; i++) {
        if (oh_len[i]) {
            fprintf(f, "%12llu %7.3f  %d\n", (unsigned long long)oh_len[i], 100.0 * oh_len[i] / oh_total, i);
        }
    }

    static const char* const ea16_name[8] = {"[BX+SI]", "[BX+DI]", "[BP+SI]", "[BP+DI]", "[SI]", "[DI]", "[BP]", "[BX]"};
    static const char* const ea32_name[8] = {"[EAX]", "[ECX]", "[EDX]", "[EBX]", "[SIB]", "[EBP]", "[ESI]", "[EDI]"};
    static const char* const disp_name[2][3] = {{"", "+disp8", "+disp16"}, {"", "+disp8", "+disp32"}};
    fprintf(f, "\n## 4. memory operands by addressing form (%% of all instructions)\n#      count       %%  form\n");
    for (int as32 = 0; as32 < 2; as32++) {
        for (int mod = 0; mod < 3; mod++) {
            for (int rm = 0; rm < 8; rm++) {
                const uint64_t c = (as32 ? oh_ea32 : oh_ea16)[mod][rm];
                if (!c) continue;
                const char* name = (as32 ? ea32_name : ea16_name)[rm];
                if (mod == 0 && ((!as32 && rm == 6) || (as32 && rm == 5))) {
                    name = as32 ? "[disp32]" : "[disp16]";
                }
                fprintf(f, "%12llu %7.3f  %s %s%s\n", (unsigned long long)c, 100.0 * c / oh_total, as32 ? "a32" : "a16",
                        name, disp_name[as32][mod]);
            }
        }
    }
    free(rows);
    free(agg);
    return fclose(f) == 0;
}

/* ------------------------------------------------------------------------------------------------ */

void hooks_modes_enable(void) {
    hostsim_step_flags |= HOSTSIM_STEP_MODES;
}

static uint32_t* s_pchist;
static uint64_t  s_pchist_from;
#define PCHIST_SIZE 0x200000u

bool hooks_pchist_enable(uint64_t from_frame) {
    s_pchist = calloc(PCHIST_SIZE, sizeof(uint32_t));
    if (s_pchist == NULL) return false;
    s_pchist_from = from_frame;
    hostsim_step_flags |= HOSTSIM_STEP_PCHIST;
    return true;
}

/* lines "<linear address> <count> <mode: r|v|p> <16 code bytes when the address is in conventional memory>",
 * most executed first; <path>.mem gets the first 640 KB of the guest RAM */
static int pchist_cmp(const void* a, const void* b) {
    const uint32_t x = s_pchist[*(const uint32_t*)a], y = s_pchist[*(const uint32_t*)b];
    return x < y ? 1 : x > y ? -1 : 0;
}

bool hooks_pchist_write(const char* path) {
    uint32_t  n   = 0;
    uint32_t* idx = malloc(PCHIST_SIZE * sizeof(uint32_t));
    if (idx == NULL) return false;
    for (uint32_t i = 0; i < PCHIST_SIZE; i++) {
        if (s_pchist[i]) idx[n++] = i;
    }
    qsort(idx, n, sizeof(uint32_t), pchist_cmp);
    FILE* f = fopen(path, "w");
    if (f == NULL) return false;
    for (uint32_t i = 0; i < n; i++) {
        fprintf(f, "%06x %u", (unsigned)idx[i], (unsigned)s_pchist[idx[i]]);
        if (idx[i] < 0xa0000 - 16) {
            fputc(' ', f);
            for (int j = 0; j < 16; j++) fprintf(f, "%02x", mem[idx[i] + j]);
        }
        fputc('\n', f);
    }
    free(idx);
    if (fclose(f) != 0) return false;
    char mp[1024];
    snprintf(mp, sizeof(mp), "%s.mem", path);
    f = fopen(mp, "wb");
    if (f == NULL) return false;
    fwrite(mem, 1, 0xa0000, f);
    return fclose(f) == 0;
}

void hostsim_step(void) {
    const unsigned flags = hostsim_step_flags;
    if (flags & HOSTSIM_STEP_PCHIST) {
        if (hostsim_frame >= s_pchist_from) {
            const UINT32 lin = CPU_STAT_SREGBASE(CPU_CS_INDEX) + CPU_EIP;
            if (lin < PCHIST_SIZE) s_pchist[lin]++;
        }
    }
    if (flags & HOSTSIM_STEP_MODES) hostsim_mode_count[cpu_mode()]++;
    if (flags & HOSTSIM_STEP_TRACE) trace_step(hostsim_steps);
    if (flags & HOSTSIM_STEP_OPHIST) ophist_step();
}
