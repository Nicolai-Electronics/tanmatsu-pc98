/*
 * hostsim.c - the 386 engine of the Tanmatsu PC-98 emulator as a headless, deterministic host program.
 *
 * Sets the core up like port/emu.c emu_init() does on the device (same settings table: port/cfg.c), then
 * calls pccore_exec() once per emulated frame, delivering key events from a script and printing state
 * hashes, statistics, screenshots and save states at frame boundaries. See README.md.
 *
 * Time points: "frame n" means "after n frames have been emulated since power-on". Key events, hash
 * lines, screenshots and save states of frame n all refer to that moment; a key event of frame n is seen
 * by the frame that is emulated next. A state saved at frame n and loaded again continues at frame n.
 *
 * stdout carries only deterministic output (hash, stats, trace and text lines): two runs with the same
 * arguments print the same bytes. Everything else, including the host timing, goes to stderr.
 */
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include "pccore.h"
#include "iocore.h"
#include "cpucore.h"
#include "sound.h"
#include "dosio.h"
#include "fdd/sxsi.h"
#include "keystat.h"
#include "s98.h"
#include "scrndraw.h"
#include "soundmng.h"
#include "statsave.h"
#include "sysmng.h"
#include "taskmng.h"
#include "vram.h"
#include "np2emu.h"
#include "idiom.h"
#include "hostsim.h"
void np2port_sdraw_wait(void); /* host_port.c: runs a conversion job that --lazydraw holds back */

extern unsigned long np2prof_flips, np2prof_insts;

/* the fast interpreter path (np21w/i386c/ia32/fastexec.c); a core without it still builds */
#if defined(__has_include)
#if __has_include("fastexec.h")
#include "fastexec.h"
#define HOSTSIM_FASTEXEC 1
#endif
#endif

static void die(const char* fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void die(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("hostsim: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

/* ------------------------------------------------------------------------------------------------
 * Key script
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    uint64_t frame;
    uint32_t seq;
    uint8_t  data; /* key code, bit 7 = release (as port/emu.c queues them) */
} key_event_t;

static key_event_t* s_keys;
static size_t       s_key_count, s_key_cap, s_key_pos;
static uint8_t      s_key_down[16]; /* keys currently held, as sent to the core (port/emu.c s_key_down) */

static void key_add(uint64_t frame, uint8_t code, bool pressed) {
    if (s_key_count == s_key_cap) {
        s_key_cap = s_key_cap ? s_key_cap * 2 : 256;
        s_keys    = realloc(s_keys, s_key_cap * sizeof(s_keys[0]));
        if (!s_keys) die("out of memory");
    }
    s_keys[s_key_count].frame = frame;
    s_keys[s_key_count].seq   = (uint32_t)s_key_count;
    s_keys[s_key_count].data  = code | (pressed ? 0 : 0x80);
    s_key_count++;
}

static int key_cmp(const void* a, const void* b) {
    const key_event_t* x = a;
    const key_event_t* y = b;
    if (x->frame != y->frame) return x->frame < y->frame ? -1 : 1;
    return x->seq < y->seq ? -1 : (x->seq > y->seq);
}

#define KEY_TAP_FRAMES 6 /* default hold time of "tap" */

static void keys_load(const char* path) {
    FILE* f = fopen(path, "r");
    if (!f) die("cannot open key script %s: %s", path, strerror(errno));
    char     line[256];
    int      lineno = 0;
    uint64_t prev   = 0;
    while (fgets(line, sizeof(line), f)) {
        lineno++;
        char* hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char  frame_s[32], action[16], code_s[16];
        long  held = KEY_TAP_FRAMES;
        char  extra;
        int   n = sscanf(line, "%31s %15s %15s %ld %c", frame_s, action, code_s, &held, &extra);
        if (n <= 0) continue; /* empty line */
        char*    end;
        uint64_t frame = strtoull(frame_s[0] == '+' ? frame_s + 1 : frame_s, &end, 10);
        if (*end != '\0' || end == frame_s || n < 3 || n > 4) die("%s:%d: syntax error", path, lineno);
        if (frame_s[0] == '+') frame += prev; /* relative to the previous line */
        prev                = frame;
        unsigned long code = strtoul(code_s, &end, 16);
        if (*end != '\0' || code >= 0x80) die("%s:%d: bad PC-98 key code '%s' (hex 00..7f)", path, lineno, code_s);
        if (!strcmp(action, "down") && n == 3) {
            key_add(frame, (uint8_t)code, true);
        } else if (!strcmp(action, "up") && n == 3) {
            key_add(frame, (uint8_t)code, false);
        } else if (!strcmp(action, "tap")) {
            if (held < 1) die("%s:%d: tap must hold the key for at least 1 frame", path, lineno);
            key_add(frame, (uint8_t)code, true);
            key_add(frame + (uint64_t)held, (uint8_t)code, false);
        } else {
            die("%s:%d: expected '<frame> down|up <hex code>' or '<frame> tap <hex code> [<frames held>]'", path, lineno);
        }
    }
    fclose(f);
    qsort(s_keys, s_key_count, sizeof(s_keys[0]), key_cmp);
}

/* port/emu.c keyq_drain(): a release is only passed on for a key that is down */
static void key_send(uint8_t data) {
    uint8_t code = data & 0x7f;
    if (data & 0x80) {
        if (s_key_down[code >> 3] & (1 << (code & 7))) {
            s_key_down[code >> 3] &= ~(1 << (code & 7));
            keystat_senddata(data);
        }
    } else {
        s_key_down[code >> 3] |= (1 << (code & 7));
        keystat_senddata(data);
    }
}

static void keys_deliver(uint64_t frame) {
    while (s_key_pos < s_key_count && s_keys[s_key_pos].frame <= frame) {
        key_send(s_keys[s_key_pos].data);
        s_key_pos++;
    }
}

/* ------------------------------------------------------------------------------------------------
 * Frame actions: screenshots, text dumps, save states
 * --------------------------------------------------------------------------------------------- */

typedef struct {
    uint64_t    frame;
    const char* path;
    int         kind;
} action_t;
enum { ACT_SHOT, ACT_STATE, ACT_TEXT, ACT_DUMP };

static action_t s_actions[256];
static size_t   s_action_count;

static void action_add(int kind, const char* arg, bool need_path) {
    if (s_action_count == sizeof(s_actions) / sizeof(s_actions[0])) die("too many --shot/--save-state/--text/--dump-frame options");
    char*    end;
    uint64_t frame = strtoull(arg, &end, 10);
    if (end == arg || (need_path ? (*end != ':' || end[1] == '\0') : (*end != '\0'))) {
        die("bad argument '%s': expected %s", arg, need_path ? "<frame>:<file>" : "<frame>");
    }
    s_actions[s_action_count++] = (action_t){.frame = frame, .path = need_path ? end + 1 : NULL, .kind = kind};
}

static void write_ppm(const char* path) {
    int             w, h;
    const uint16_t* surf = hostsim_surface(&w, &h);
    FILE*           f    = fopen(path, "wb");
    if (!f) die("cannot create %s: %s", path, strerror(errno));
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    uint8_t row[HOSTSIM_SURF_W * 3];
    for (int y = 0; y < h; y++) {
        const uint16_t* p = surf + y * HOSTSIM_SURF_W;
        for (int x = 0; x < w; x++) {
            unsigned r = p[x] >> 11, g = (p[x] >> 5) & 0x3f, b = p[x] & 0x1f;
            row[x * 3]     = (uint8_t)((r << 3) | (r >> 2));
            row[x * 3 + 1] = (uint8_t)((g << 2) | (g >> 4));
            row[x * 3 + 2] = (uint8_t)((b << 3) | (b >> 2));
        }
        fwrite(row, 3, (size_t)w, f);
    }
    if (fclose(f) != 0) die("writing %s failed", path);
}

/* the 80x25 text screen as ASCII (port/emu.c emu_dump_text()) */
static void print_text(uint64_t frame) {
    printf("text frame=%llu\n", (unsigned long long)frame);
    for (int y = 0; y < 25; y++) {
        char line[81];
        int  len = 0;
        for (int x = 0; x < 80; x++) {
            UINT  addr = 0xA0000 + (y * 80 + x) * 2;
            UINT8 lo = mem[addr], hi = mem[addr + 1];
            line[x] = hi ? '#' : ((lo >= 0x20 && lo < 0x7f) ? (char)lo : (lo == 0 ? ' ' : '.'));
            if (line[x] != ' ') len = x + 1;
        }
        line[len] = '\0';
        printf("|%s\n", line);
    }
}

/* ---- save states: the core's statsave file, followed by what the harness itself has to remember */

#define TRAILER_MAGIC   "HOSTSIM1"
#define TRAILER_END     "HSIMEND1"
#define DISK_BLOCK      4096
#define TRAILER_VERSION 3

typedef struct {
    char     magic[8];
    uint32_t version;
    uint32_t disk_block; /* bytes per disk block below */
    uint64_t frame;      /* hostsim_frame */
    uint64_t steps;      /* hostsim_steps */
    uint64_t insts;      /* np2prof_insts, 64 bits */
    uint64_t flips;      /* np2prof_flips, 64 bits */
    uint64_t disk_size;  /* size of the disk image the blocks belong to */
    uint32_t disk_blocks; /* number of {uint32 index, data[disk_block]} records that follow */
    uint32_t audio_acc;
    uint64_t io_count;   /* hostsim_io_count */
    uint32_t io_hash[2]; /* hostsim_io_hash */
    uint8_t  key_down[16];
    /* The core's record of the keys that are held (keystat.c). The core does not save it: after loading a
     * state on the device every key counts as released, and the release of a key that was down when the
     * state was saved never reaches the guest. The harness restores it, so that a loaded state continues
     * exactly like the run it was saved from. */
    uint8_t  keystat[sizeof(KEYSTAT)];
    /* The same for the keyboard interface (io/serial.c: the byte port 0x41 returns, its status and its
     * queue): not in the core's state file either. */
    uint8_t  keybrd[sizeof(_KEYBRD)];
} trailer_t;

static uint64_t s_insts, s_flips; /* totals since power-on */
static unsigned long s_last_insts, s_last_flips;

static void counters_sync(void) {
    s_insts      += (unsigned long)(np2prof_insts - s_last_insts);
    s_flips      += (unsigned long)(np2prof_flips - s_last_flips);
    s_last_insts  = np2prof_insts;
    s_last_flips  = np2prof_flips;
}

static void state_save(const char* path) {
    /* the core keeps the image file open and buffered: close it, so that the memory file is complete
     * (the core opens it again on the next access, as it does after the device's idle flush) */
    sxsi_allflash();
    /* The segment descriptor caches have an unused field (d_pad) that the core fills with whatever was on
     * the host stack. It is never read; clear it so that the same machine state gives the same file. */
    for (int i = 0; i < CPU_SEGREG_NUM; i++) i386core.s.cpu_stat.sreg[i].u.seg.d_pad = 0;
    i386core.s.cpu_stat.ldtr.u.seg.d_pad = 0;
    i386core.s.cpu_stat.tr.u.seg.d_pad   = 0;
    int ret = statsave_save(path);
    if (ret != STATFLAG_SUCCESS) die("statsave_save(%s) failed (%d)", path, ret);

    FILE* f = fopen(path, "rb+");
    if (!f || fseeko(f, 0, SEEK_END) != 0) die("cannot append to %s", path);
    const off_t trailer_pos = ftello(f);
    trailer_t   t;
    memset(&t, 0, sizeof(t));
    memcpy(t.magic, TRAILER_MAGIC, 8);
    t.version    = TRAILER_VERSION;
    t.disk_block = DISK_BLOCK;
    t.frame      = hostsim_frame;
    t.steps      = hostsim_steps;
    t.insts      = s_insts;
    t.flips      = s_flips;
    t.disk_size  = hostvfs_disk_size();
    t.audio_acc  = hostsim_audio_acc;
    t.io_count   = hostsim_io_count;
    t.io_hash[0] = hostsim_io_hash[0];
    t.io_hash[1] = hostsim_io_hash[1];
    memcpy(t.key_down, s_key_down, sizeof(t.key_down));
    memcpy(t.keystat, &keystat, sizeof(t.keystat));
    memcpy(t.keybrd, &keybrd, sizeof(t.keybrd));
    fwrite(&t, sizeof(t), 1, f);
    /* the disk blocks the guest has changed since power-on */
    const uint8_t* pristine = hostvfs_disk_pristine();
    static uint8_t block[DISK_BLOCK];
    for (uint64_t off = 0; off < t.disk_size; off += DISK_BLOCK) {
        size_t len = (t.disk_size - off < DISK_BLOCK) ? (size_t)(t.disk_size - off) : DISK_BLOCK;
        memset(block, 0, sizeof(block));
        if (!hostvfs_disk_read(off, block, len)) die("reading the in-memory disk failed");
        if (memcmp(block, pristine + off, len) != 0) {
            uint32_t index = (uint32_t)(off / DISK_BLOCK);
            fwrite(&index, sizeof(index), 1, f);
            fwrite(block, DISK_BLOCK, 1, f);
            t.disk_blocks++;
        }
    }
    uint64_t pos64 = (uint64_t)trailer_pos;
    fwrite(&pos64, sizeof(pos64), 1, f);
    fwrite(TRAILER_END, 8, 1, f);
    if (fseeko(f, trailer_pos, SEEK_SET) != 0 || fwrite(&t, sizeof(t), 1, f) != 1 || fclose(f) != 0) {
        die("writing %s failed", path);
    }
    if (hostsim_verbose >= 0) {
        fprintf(stderr, "hostsim: saved state %s at frame %llu (%u changed disk blocks)\n", path,
                (unsigned long long)hostsim_frame, (unsigned)t.disk_blocks);
    }
}

/* Reads the harness part of a state file and puts the disk into the saved condition. Called before the
 * machine is initialised (the core opens the disk at reset). */
static void state_load_trailer(const char* path, trailer_t* t) {
    FILE* f = fopen(path, "rb");
    if (!f) die("cannot open state %s: %s", path, strerror(errno));
    uint64_t pos;
    char     end[8];
    if (fseeko(f, -16, SEEK_END) != 0 || fread(&pos, 8, 1, f) != 1 || fread(end, 8, 1, f) != 1 ||
        memcmp(end, TRAILER_END, 8) != 0 || fseeko(f, (off_t)pos, SEEK_SET) != 0 || fread(t, sizeof(*t), 1, f) != 1 ||
        memcmp(t->magic, TRAILER_MAGIC, 8) != 0 || t->disk_block != DISK_BLOCK) {
        die("%s is not a state saved by hostsim --save-state", path);
    }
    if (t->version != TRAILER_VERSION) {
        die("%s was saved by another version of hostsim (state format %u, this is %u): save it again", path,
            (unsigned)t->version, (unsigned)TRAILER_VERSION);
    }
    if (t->disk_size != hostvfs_disk_size()) {
        die("%s was saved with a %llu byte disk image, --hdd has %zu bytes", path, (unsigned long long)t->disk_size,
            hostvfs_disk_size());
    }
    static uint8_t block[DISK_BLOCK];
    for (uint32_t i = 0; i < t->disk_blocks; i++) {
        uint32_t index;
        if (fread(&index, sizeof(index), 1, f) != 1 || fread(block, DISK_BLOCK, 1, f) != 1) die("%s is truncated", path);
        uint64_t off = (uint64_t)index * DISK_BLOCK;
        size_t   len = (t->disk_size - off < DISK_BLOCK) ? (size_t)(t->disk_size - off) : DISK_BLOCK;
        if (off >= t->disk_size || !hostvfs_disk_write(off, block, len)) die("%s: bad disk block", path);
    }
    fclose(f);
}

/* ------------------------------------------------------------------------------------------------
 * main
 * --------------------------------------------------------------------------------------------- */

/* np21w/i386c/ia32/idleskip.c */
extern int                np2_idleskip_enable, np2_idleskip_verify;
extern unsigned long      np2_idleskip_skips, np2_idleskip_verified, np2_idleskip_verify_fail;
extern unsigned long long np2_idleskip_iters, np2_idleskip_insts;

static void usage(FILE* f) {
    fputs(
        "usage: hostsim --hdd <image> [options]\n"
        "  --hdd <image>             hard disk image for IDE unit 1 (HDI, NHD, THD, VHD...); it is never written\n"
        "  --frames <N>              emulate N frames (default 600)\n"
        "  --keys <script>           key script: '<frame> down|up <hex PC-98 code>', '<frame> tap <hex> [<frames>]'\n"
        "  --multiple <M>            CPU clock multiplier (default: the device default, x3)\n"
        "  --set <key>=<value>       any setting of the device's settings table (NP2_CONFIG keys)\n"
        "  --list-settings           print the settings table (key, value, default, allowed values) and exit\n"
        "  --hash-every <K>          print 'frame=<n> insts=<..> flips=<..> hash=<crc32> steps=<..> io=<..>\n"
        "                            iohash=<..> scr=<..>' every K frames (K = 1 to miss nothing)\n"
        "  --hash-parts              add 'cpu=<..> mem=<..> dev=<..>' (the three parts of hash=) to those lines\n"
        "  --dump-frame <frame>:<file>  write everything the hash covers at that frame (see statediff.py)\n"
        "  --hash-selftest           after the run: check that every hashed byte changes the hash\n"
        "  --stats-every <K>         print instructions, page flips and CPU mode shares every K frames\n"
        "  --shot <frame>:<file.ppm> write the screen as shown at that frame (repeatable)\n"
        "  --text <frame>            print the 80x25 text screen at that frame (repeatable)\n"
        "  --save-state <frame>:<file>  save the machine state at that frame (repeatable)\n"
        "  --load-state <file>       start from a state written by --save-state\n"
        "  --ophist <file>           write an opcode histogram of the executed instructions at exit\n"
        "  --idiom-no-vramfast       the idioms reach the graphics VRAM through the accessor functions only\n"
        "  --pchist <file>           write the execution count per linear address of the instructions the\n"
        "                            interpreters executed one by one (idioms and idle-loop skip stay on), most\n"
        "                            executed first, with their code bytes; <file>.mem = the first 640 KB of RAM\n"
        "  --pchist-from <frame>     ... counted from this frame on\n"
        "  --trace-every <N>         print a running hash of the registers every N instructions\n"
        "  --trace-dump <from>:<to>  print one line per instruction for from <= index < to\n"
        "  --trace-flags-mask <hex>  EFLAGS bits that take part in the trace hash, the T lines and the state\n"
        "                            hash (default ffffffff)\n"
        "  --step-hash <from>:<to>[:<every>]  print the state hash before every <every>th instruction of the\n"
        "                            index range (and before the last one): 'S <index> hash=.. io=.. ...'\n"
        "  --dump-step <index>:<file>  write everything the hash covers before that instruction\n"
        "  --wav <file>              write the sound output (16-bit stereo)\n"
        "  --no-idiom                switch the native idioms of the interpreter off (np2_idiom_enable = 0); they\n"
        "                            are off as well whenever a trace, histogram or statistics option is active\n"
        "  --idiom-mask <hex>        idiom kinds that may run (bit 0 sprite, 1 sprite-inner, 2 sprite-shift,\n"
        "                            3 tilescan, 4 vramcopy; default all)\n"
        "  --idiom-verify <N>        check every Nth call of each idiom matcher against the generic interpreter\n"
        "                            (complete state, bit for bit; a difference is fatal); prints a summary\n"
        "  --idiom-stats             print the idiom statistics at the end (stdout)\n"
        "  --idiom-selftest          run the idioms on crafted hostile inputs instead of the frame loop\n"
        "  --nofast                  generic interpreter only (np2_fastexec_enable = 0)\n"
        "  --no-fastdraw             screen conversion with the generic sdraw functions (not the fused line converter)\n"
        "  --flipdraw                take the picture of a program that flips pages at the flip, as the device does,\n"
        "                            and not at the start of the display period (hash= stays the same; scr= and the\n"
        "                            pictures do not: a picture is that of the next frame with the text of this one)\n"
        "  --lazydraw                run every screen conversion job as late as the core allows (the device runs it\n"
        "                            on the other CPU core while the guest goes on): the job must not read anything\n"
        "                            the guest can change meanwhile. Compare --drawlog of a run with and without.\n"
        "                            scr= of the frame lines is then one job behind: do not compare it.\n"
        "  --drawsnap                direct conversion always from a copy of the planes (never from the live planes)\n"
        "  --drawlive                direct conversion from the live planes at every picture whose page is not the\n"
        "                            access page (the device does that only for pictures at a flip): with --lazydraw\n"
        "                            a test of the guards that make the core wait for the job\n"
        "  --drawlog <file>          one line per finished draw: the frame it belongs to and a checksum of the surface\n"
        "  --drawmix <K>             change the screen conversion every K frames (direct, generic, fused from the\n"
        "                            8-bit page, in a fixed irregular order): the screen must not depend on it\n"
        "  --fast-bail <hex,hex,...> first instruction bytes (prefixes included) the fast path leaves to the\n"
        "                            generic interpreter (fastexec_force_bail[]): bisecting a wrong fast handler\n"
        "  --fast-hist <file>        write the instructions the fast path left to the generic interpreter, by\n"
        "                            reason and opcode, at exit\n"
        "  --fastfuzz <N>            after the last frame: N random instructions, fast path against the generic\n"
        "                            interpreter (--fastfuzz-seed <n>, --fastfuzz-vram <percent of iterations with a\n"
        "                            data segment on the graphics VRAM>, --fastfuzz-slice <percent of iterations\n"
        "                            that run several instructions through exec_allstep() instead of one through\n"
        "                            fastexec_test_step(), default 20>); exit status 1 on a mismatch\n"
        "  --no-draw                 do not render the screen (pccore_exec(FALSE)); --shot is not possible\n"
        "  --no-audio                do not pull the sound stream (the core stops rendering when it is full)\n"
        "  --no-idleskip             interpret idle loops iteration by iteration (reference for the idle-loop skip)\n"
        "  --idleskip-verify         do not skip: predict the clock after the skipped iterations, run them, and\n"
        "                            abort if registers change or the clock differs from the prediction\n"
        "  --quiet                   no informational output on stderr\n"
        "  --verbose                 more output on stderr (twice: debug)\n",
        f);
}

static uint64_t arg_u64(const char* opt, const char* s) {
    char*    end;
    uint64_t v = strtoull(s, &end, 0);
    if (end == s || *end != '\0') die("%s: '%s' is not a number", opt, s);
    return v;
}

static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts); /* host timing for the summary on stderr only */
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static bool s_hash_parts;

static void print_hash(uint64_t frame) {
    hostsim_hash_t h;
    char           scr[12];
    counters_sync();
    state_hash(&h);
    printf("frame=%llu insts=%llu flips=%llu hash=%08x steps=%llu io=%llu iohash=%08x%08x scr=%s", (unsigned long long)frame,
           (unsigned long long)s_insts, (unsigned long long)s_flips, (unsigned)h.all, hostsim_steps,
           (unsigned long long)hostsim_io_count, (unsigned)hostsim_io_hash[1], (unsigned)hostsim_io_hash[0],
           hostsim_scr_str(&h, scr));
    if (s_hash_parts) printf(" cpu=%08x mem=%08x dev=%08x", (unsigned)h.cpu, (unsigned)h.mem, (unsigned)h.dev);
    putchar('\n');
    fflush(stdout);
}

#if defined(HOSTSIM_FASTEXEC)
bool hostsim_fastfuzz(uint64_t count, uint64_t seed, unsigned vram_percent); /* fastfuzz.c */
unsigned hostsim_fastfuzz_slice = 20; /* --fastfuzz-slice: percent of the --fastfuzz iterations that are slice tests */
static unsigned hostsim_drawmix; /* --drawmix: frames between changes of the screen conversion; 0: no changes */

/* the screen conversion of a frame under --drawmix: 0 direct, 3 generic, 4 fused from the 8-bit page */
static int drawmix_mode(uint64_t frame) {
    static const uint8_t order[16] = {0, 3, 0, 4, 4, 0, 3, 3, 0, 0, 4, 3, 4, 4, 0, 3};
    uint64_t             step      = frame / hostsim_drawmix;
    return order[(step ^ (step >> 4) * 5) & 15];
}

static const char* const s_fxw_name[FXW_MAX] = {
    [FXW_UNSUP]     = "unsupported opcode/prefix/form",
    [FXW_TLB]       = "data page not in the TLB (page walk)",
    [FXW_PAGECROSS] = "data access crosses a 4 KB page",
    [FXW_LIMIT]     = "offset at the 64 KB segment edge",
    [FXW_CODEPAGE]  = "code page not directly fetchable",
    [FXW_CODEEDGE]  = "instruction crosses page end / IP limit",
    [FXW_DEVICE]    = "device memory in a RAM-only form",
    [FXW_FAULT]     = "instruction raises an exception",
    [FXW_SPECIAL]   = "special case (BIOS hook NOP, 0x457, ...)",
    [FXW_ENTRY]     = "fast path not entered (segment state, EIP)",
    [FXW_FORCED]    = "forced (--fast-bail)",
    [FXW_IDIOM]     = "first instruction of a native idiom",
};

/* fast path counters of this process (they are not part of a save state), to stderr: they would make
 * the stdout of a --nofast run differ */
static void fastexec_report(FILE* f, uint64_t insts) {
    const unsigned long long ex = fastexec_stat_exec, bl = fastexec_stat_bail;
    fprintf(f,
            "hostsim: fast path %s: executed %llu, left to the generic interpreter %llu in real/V86 mode "
            "(coverage %.3f%%), %.3f%% of all %llu instructions; %llu entries, %llu code windows, %llu slow "
            "operand resolutions, %llu device accesses\n",
            np2_fastexec_enable ? "on" : "off", ex, bl, ex + bl ? 100.0 * ex / (ex + bl) : 0.0,
            insts ? 100.0 * ex / insts : 0.0, (unsigned long long)insts, fastexec_stat_enter, fastexec_stat_refill,
            fastexec_stat_slow, fastexec_stat_dev);
    for (int w = 0; w < FXW_MAX; w++) {
        if (fastexec_stat_bailwhy[w])
            fprintf(f, "hostsim:   %-45s %12llu  %6.3f%%\n", s_fxw_name[w], fastexec_stat_bailwhy[w],
                    100.0 * fastexec_stat_bailwhy[w] / (ex + bl));
    }
}

typedef struct {
    unsigned long long n;
    int                why, two, op;
} bailrow_t;

static int bailrow_cmp(const void* a, const void* b) {
    const bailrow_t* x = a;
    const bailrow_t* y = b;
    if (x->n != y->n) return x->n < y->n ? 1 : -1;
    if (x->why != y->why) return x->why - y->why;
    if (x->two != y->two) return x->two - y->two;
    return x->op - y->op;
}

static bool fastexec_write_bails(const char* path) {
    static bailrow_t rows[FXW_MAX * 512];
    size_t           n   = 0;
    const double     tot = (double)(fastexec_stat_exec + fastexec_stat_bail);
    FILE*            f   = fopen(path, "w");
    if (!f) return false;
    fprintf(f, "# fast path: executed %llu, left to the generic interpreter %llu, coverage %.4f%%\n", fastexec_stat_exec,
            fastexec_stat_bail, tot > 0 ? 100.0 * fastexec_stat_exec / tot : 0.0);
    fprintf(f, "# by reason: count, %% of real/V86 instructions offered to the fast path\n");
    for (int w = 0; w < FXW_MAX; w++) {
        fprintf(f, "%12llu %7.4f%%  %s\n", fastexec_stat_bailwhy[w], tot > 0 ? 100.0 * fastexec_stat_bailwhy[w] / tot : 0.0,
                s_fxw_name[w]);
    }
    fprintf(f, "# by opcode (after prefixes): count, %%, opcode\n");
    for (int two = 0; two < 2; two++) {
        for (int op = 0; op < 256; op++) {
            if (fastexec_stat_bailop[two][op]) rows[n++] = (bailrow_t){fastexec_stat_bailop[two][op], 0, two, op};
        }
    }
    qsort(rows, n, sizeof(rows[0]), bailrow_cmp);
    for (size_t i = 0; i < n; i++) {
        fprintf(f, "%12llu %7.4f%%  %s%02X\n", rows[i].n, tot > 0 ? 100.0 * rows[i].n / tot : 0.0, rows[i].two ? "0F " : "",
                (unsigned)rows[i].op);
    }
    fprintf(f, "# by reason and opcode: count, %%, opcode, reason\n");
    n = 0;
    for (int w = 0; w < FXW_MAX; w++) {
        for (int two = 0; two < 2; two++) {
            for (int op = 0; op < 256; op++) {
                if (fastexec_stat_bailwhyop[w][two][op]) rows[n++] = (bailrow_t){fastexec_stat_bailwhyop[w][two][op], w, two, op};
            }
        }
    }
    qsort(rows, n, sizeof(rows[0]), bailrow_cmp);
    for (size_t i = 0; i < n; i++) {
        fprintf(f, "%12llu %7.4f%%  %s%02X  %s\n", rows[i].n, tot > 0 ? 100.0 * rows[i].n / tot : 0.0, rows[i].two ? "0F " : "",
                (unsigned)rows[i].op, s_fxw_name[rows[i].why]);
    }
    return fclose(f) == 0;
}
#endif

int main(int argc, char** argv) {
    const char* hdd        = NULL;
    const char* keys       = NULL;
    const char* load_state = NULL;
    const char* ophist     = NULL;
    const char* pchist     = NULL;
    uint64_t    pchist_from = 0;
    const char* wav        = NULL;
    const char* fast_hist  = NULL;
    const char* fast_bail  = NULL;
    bool        nofast     = false;
    uint64_t    fuzz_count = 0, fuzz_seed = 1, fuzz_vram = 0, fuzz_slice = 20;
    bool        fuzz_failed = false;
    uint64_t    frames = 600, hash_every = 0, stats_every = 0;
    uint64_t    trace_every = 0, dump_from = 0, dump_to = 0;
    uint64_t    sh_from = 0, sh_to = 0, sh_every = 1, sd_index = 0;
    const char* sd_path = NULL;
    bool        selftest = false;
    uint32_t    trace_flags_mask = 0xffffffff;
    long        multiple = 0;
    bool        quiet = false, draw = true, audio = true, trace = false, list_settings = false;
    bool        idiom = true, idiom_stats = false, idiom_selftest = false;
    uint64_t    idiom_verify = 0;
    const char* sets[32];
    int         nsets = 0;

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
#define ARG() ((i + 1 < argc) ? argv[++i] : (die("%s needs an argument", a), (char*)NULL))
        if (!strcmp(a, "--hdd")) hdd = ARG();
        else if (!strcmp(a, "--frames")) frames = arg_u64(a, ARG());
        else if (!strcmp(a, "--keys")) keys = ARG();
        else if (!strcmp(a, "--multiple")) multiple = (long)arg_u64(a, ARG());
        else if (!strcmp(a, "--set")) {
            if (nsets == 32) die("too many --set options");
            sets[nsets++] = ARG();
        } else if (!strcmp(a, "--hash-every")) hash_every = arg_u64(a, ARG());
        else if (!strcmp(a, "--hash-parts")) s_hash_parts = true;
        else if (!strcmp(a, "--hash-selftest")) selftest = true;
        else if (!strcmp(a, "--dump-frame")) action_add(ACT_DUMP, ARG(), true);
        else if (!strcmp(a, "--step-hash")) {
            const char* v = ARG();
            char*       end;
            sh_from = strtoull(v, &end, 0);
            if (end == v || *end != ':') die("--step-hash: expected <from>:<to>[:<every>]");
            v     = end + 1;
            sh_to = strtoull(v, &end, 0);
            if (end == v || (*end != ':' && *end != '\0')) die("--step-hash: expected <from>:<to>[:<every>]");
            sh_every = (*end == ':') ? arg_u64(a, end + 1) : 1;
            if (sh_every == 0) die("--step-hash: <every> must be at least 1");
            trace = true;
        } else if (!strcmp(a, "--dump-step")) {
            const char* v = ARG();
            char*       end;
            sd_index = strtoull(v, &end, 0);
            if (end == v || *end != ':' || end[1] == '\0') die("--dump-step: expected <index>:<file>");
            sd_path = end + 1;
            trace   = true;
        }
        else if (!strcmp(a, "--stats-every")) stats_every = arg_u64(a, ARG());
        else if (!strcmp(a, "--shot")) action_add(ACT_SHOT, ARG(), true);
        else if (!strcmp(a, "--text")) action_add(ACT_TEXT, ARG(), false);
        else if (!strcmp(a, "--save-state")) action_add(ACT_STATE, ARG(), true);
        else if (!strcmp(a, "--load-state")) load_state = ARG();
        else if (!strcmp(a, "--ophist")) ophist = ARG();
        else if (!strcmp(a, "--pchist")) pchist = ARG();
        else if (!strcmp(a, "--pchist-from")) pchist_from = arg_u64(a, ARG());
        else if (!strcmp(a, "--trace-every")) {
            trace_every = arg_u64(a, ARG());
            trace       = true;
        } else if (!strcmp(a, "--trace-dump")) {
            const char* v = ARG();
            char*       end;
            dump_from = strtoull(v, &end, 0);
            if (end == v || *end != ':') die("--trace-dump: expected <from>:<to>");
            dump_to = arg_u64(a, end + 1);
            trace   = true;
        } else if (!strcmp(a, "--trace-flags-mask")) {
            trace_flags_mask = (uint32_t)strtoul(ARG(), NULL, 16);
        } else if (!strcmp(a, "--wav")) wav = ARG();
        else if (!strcmp(a, "--no-idiom")) idiom = false;
        else if (!strcmp(a, "--idiom-mask")) np2_idiom_mask = (UINT32)strtoul(ARG(), NULL, 16);
        else if (!strcmp(a, "--idiom-verify")) {
            idiom_verify = arg_u64(a, ARG());
            if (idiom_verify == 0) die("--idiom-verify: N must be at least 1");
        } else if (!strcmp(a, "--idiom-stats")) idiom_stats = true;
        else if (!strcmp(a, "--idiom-no-vramfast")) np2_idiom_egcfast = 0;
        else if (!strcmp(a, "--idiom-selftest")) idiom_selftest = true;
        else if (!strcmp(a, "--no-draw")) draw = false;
        else if (!strcmp(a, "--nofast")) nofast = true;
        else if (!strcmp(a, "--fast-bail")) fast_bail = ARG();
        else if (!strcmp(a, "--fast-hist")) fast_hist = ARG();
        else if (!strcmp(a, "--fastfuzz")) fuzz_count = arg_u64(a, ARG());
        else if (!strcmp(a, "--fastfuzz-seed")) fuzz_seed = arg_u64(a, ARG());
        else if (!strcmp(a, "--fastfuzz-vram")) fuzz_vram = arg_u64(a, ARG());
        else if (!strcmp(a, "--fastfuzz-slice")) fuzz_slice = arg_u64(a, ARG());
        else if (!strcmp(a, "--no-fastdraw")) { extern volatile int np2port_debug_sdraw; np2port_debug_sdraw = 3; }
        else if (!strcmp(a, "--drawmix")) hostsim_drawmix = (unsigned)arg_u64(a, ARG());
        else if (!strcmp(a, "--lazydraw")) { extern int hostsim_lazydraw; hostsim_lazydraw = 1; }
        else if (!strcmp(a, "--flipdraw")) { extern volatile int np2port_debug_flipdraw; np2port_debug_flipdraw = 1; }
        else if (!strcmp(a, "--drawsnap")) { extern volatile int np2port_debug_sdraw; np2port_debug_sdraw = 5; }
        else if (!strcmp(a, "--drawlive")) { extern volatile int np2port_debug_sdraw; np2port_debug_sdraw = 6; }
        else if (!strcmp(a, "--drawlog")) {
            extern FILE* hostsim_drawlog;
            const char*  path = ARG();
            hostsim_drawlog   = fopen(path, "w");
            if (!hostsim_drawlog) die("cannot create %s: %s", path, strerror(errno));
        }
        else if (!strcmp(a, "--no-audio")) audio = false;
        else if (!strcmp(a, "--no-idleskip")) np2_idleskip_enable = 0;
        else if (!strcmp(a, "--idleskip-verify")) np2_idleskip_verify = 1;
        else if (!strcmp(a, "--list-settings")) list_settings = true;
        else if (!strcmp(a, "--quiet")) quiet = true;
        else if (!strcmp(a, "--verbose")) hostsim_verbose++;
        else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
            usage(stdout);
            return 0;
        } else {
            usage(stderr);
            die("unknown option '%s'", a);
        }
#undef ARG
    }
    if (quiet) hostsim_verbose = -1;
#if defined(HOSTSIM_FASTEXEC)
    if (nofast) np2_fastexec_enable = 0;
    if (fast_bail) {
        const char* p = fast_bail;
        while (*p) {
            char*         end;
            unsigned long v = strtoul(p, &end, 16);
            if (end == p || v > 0xff || (*end != ',' && *end != '\0')) die("--fast-bail: expected <hex>,<hex>,... (00..ff)");
            fastexec_force_bail[v] = 1;
            p = (*end == ',') ? end + 1 : end;
        }
        fastexec_force_bail_sync();
    }
#else
    (void)nofast;
    if (fast_hist || fast_bail || fuzz_count) die("--fast-bail/--fast-hist/--fastfuzz: this core has no fast path");
#endif
    if (fuzz_slice > 100) die("--fastfuzz-slice: expected a percentage (0..100)");
    hostsim_fastfuzz_slice = (unsigned)fuzz_slice;
    hostsim_draw       = draw;
    hostsim_flags_mask = trace_flags_mask;
    if (!draw) {
        for (size_t i = 0; i < s_action_count; i++) {
            if (s_actions[i].kind == ACT_SHOT) die("--shot needs the screen: do not combine it with --no-draw");
        }
    }

    /* file time stamps (save state headers) are converted with localtime() by port/dosio.c */
    setenv("TZ", "UTC", 1);
    tzset();
    if (keys) keys_load(keys);

    /* ---- the disk, and the harness part of the state to load */
    const char* disk_path = NULL;
    if (hdd) {
        disk_path = hostvfs_disk_load(hdd);
        if (!disk_path) return 1;
    }
    trailer_t trailer;
    if (load_state) {
        state_load_trailer(load_state, &trailer);
        hostsim_frame     = trailer.frame;
        hostsim_steps     = trailer.steps;
        s_insts           = trailer.insts;
        s_flips           = trailer.flips;
        hostsim_audio_acc = trailer.audio_acc;
        memcpy(s_key_down, trailer.key_down, sizeof(s_key_down));
    }

    /* ---- machine set-up, as port/emu.c emu_init() does it. The settings come from the device's table
     * (port/cfg.c) with its defaults; no configuration file is read. The directory the core searches for
     * BIOS.ROM, FONT.BMP and other ROM files does not exist: built-in BIOS, built-in font. */
    file_setcd("/hostsim/");
    for (int i = 0; i < nsets; i++) {
        char key[64];
        const char* eq = strchr(sets[i], '=');
        if (!eq || eq == sets[i] || (size_t)(eq - sets[i]) >= sizeof(key)) die("--set: expected <key>=<value>");
        memcpy(key, sets[i], (size_t)(eq - sets[i]));
        key[eq - sets[i]] = '\0';
        if (cfg_find(key) == NULL) die("--set: unknown setting '%s'", key);
        int value = (int)strtol(eq + 1, NULL, 0);
        cfg_set(key, value);
        if (cfg_get(key) != value) die("--set: %d is not a valid value for '%s'", value, key);
    }
    if (list_settings) {
        size_t            count;
        const cfg_item_t* items = cfg_items(&count);
        for (size_t i = 0; i < count; i++) {
            printf("%-18s = %-6d default %-6d ", items[i].key, cfg_get(items[i].key), items[i].def);
            if (items[i].type == CFG_TYPE_ENUM) {
                for (int k = 0; k < items[i].count; k++) {
                    printf("%s%d", k ? "," : "{", items[i].values ? items[i].values[k] : k);
                }
                printf("}");
            } else if (items[i].type == CFG_TYPE_INT) {
                printf("%d..%d", items[i].min, items[i].max);
            } else {
                printf("0|1");
            }
            printf("  %s: %s\n", items[i].page, items[i].label);
        }
        return 0;
    }
    if (disk_path) milstr_ncpy(np2cfg.sasihdd[0], disk_path, MAX_PATH);
    cfg_apply_to_core();
    if (multiple) {
        if (multiple < 1 || multiple > CPU_MULTIPLE_MAX) die("--multiple: 1..%d", CPU_MULTIPLE_MAX);
        np2cfg.multiple = (UINT)multiple;
    }

    keystat_initialize();
    soundmng_initialize();
    sysmng_initialize();
    taskmng_initialize();
    pccore_init();
    S98_init();
    scrndraw_redraw();
    pccore_reset();

    if (load_state) {
        char buf[256];
        int  chk = statsave_check(load_state, buf, sizeof(buf));
        if (chk & ~STATFLAG_DISKCHG) die("state %s is not compatible with this build (0x%x)", load_state, chk);
        int ret = statsave_load(load_state);
        if (ret != STATFLAG_SUCCESS && hostsim_verbose >= 0) {
            fprintf(stderr, "hostsim: statsave_load(%s) returned 0x%x\n", load_state, ret);
        }
        if (ret == STATFLAG_FAILURE) return 1;
        memcpy(&keystat, trailer.keystat, sizeof(keystat));
        memcpy(&keybrd, trailer.keybrd, sizeof(keybrd));
        scrndraw_redraw();
        /* the port accesses of the reset above are not part of the run the state was saved from */
        hostsim_io_count   = trailer.io_count;
        hostsim_io_hash[0] = trailer.io_hash[0];
        hostsim_io_hash[1] = trailer.io_hash[1];
        hostsim_scr_valid  = false; /* the surface has not been drawn yet */
    }
    s_last_insts = np2prof_insts;
    s_last_flips = np2prof_flips;

    if (hostsim_verbose >= 0) {
        fprintf(stderr, "hostsim: %s, %u.%04u MHz x%u, 640 KB + %u MB, sound board 0x%02x at %u Hz, disk %s\n",
                i386cpuid.cpu_brandstring, (unsigned)(pccore.baseclock / 1000000), (unsigned)(pccore.baseclock % 1000000 / 100),
                (unsigned)pccore.multiple, (unsigned)(CPU_EXTMEMSIZE >> 20), (unsigned)pccore.sound, (unsigned)soundcfg.rate,
                hdd ? hdd : "(none)");
    }

    /* ---- instrumentation */
    if (trace) hooks_trace_enable(trace_every, dump_from, dump_to, trace_flags_mask, stdout);
    if (sh_to > sh_from) hooks_step_hash_enable(sh_from, sh_to, sh_every);
    if (sd_path) hooks_step_dump_enable(sd_index, sd_path);
    if (ophist && !hooks_ophist_enable()) die("out of memory");
    if (stats_every) hooks_modes_enable();
    /* The native idioms execute several guest instructions per instruction boundary: every option that
     * looks at single instructions (trace, step hash, opcode histogram, mode statistics) needs them off. */
    if (hostsim_step_flags != 0 && idiom) {
        idiom = false;
        if (hostsim_verbose >= 0) fprintf(stderr, "hostsim: trace/histogram/statistics option active: idioms switched off\n");
    }
    np2_idiom_enable = idiom ? 1 : 0;
    /* after the test above: the address histogram is about what is left to the interpreters with the idioms on */
    if (pchist && !hooks_pchist_enable(pchist_from)) die("out of memory");
    if (idiom_verify) {
        if (!idiom) die("--idiom-verify needs the idioms: not with --no-idiom or a trace/histogram/statistics option");
        idiomverify_enable(idiom_verify);
    }
    if (idiom_selftest) {
        fflush(stdout);
        const int failures = idiomverify_selftest(stdout);
        fflush(stdout);
        return failures ? 1 : 0;
    }
    if (wav && !hostsim_audio_wav_open(wav)) die("cannot create %s: %s", wav, strerror(errno));

    /* ---- the frame loop */
    const uint64_t start = hostsim_frame, end = start + frames;
    uint64_t       stat_insts = s_insts, stat_flips = s_flips, stat_steps = hostsim_steps, stat_modes[4];
    memcpy(stat_modes, hostsim_mode_count, sizeof(stat_modes));
    /* a loaded state continues in the middle of the script: earlier events are part of the state */
    s_key_pos = 0;
    while (s_key_pos < s_key_count && s_keys[s_key_pos].frame < start) s_key_pos++;

    const uint64_t insts_at_start = s_insts, flips_at_start = s_flips;
    const double   t0             = now_seconds();
    for (uint64_t n = start;; n++) {
        /* time point n: n frames have been emulated */
        for (size_t i = 0; i < s_action_count; i++) {
            if (s_actions[i].frame == n) np2port_sdraw_wait(); /* --lazydraw: the picture is complete for these */
        }
        if (n == end) np2port_sdraw_wait();
        for (size_t i = 0; i < s_action_count; i++) {
            if (s_actions[i].frame != n) continue;
            if (s_actions[i].kind == ACT_SHOT) {
                if (n == start) {
                    fprintf(stderr, "hostsim: --shot %llu: no frame has been drawn yet, skipped\n", (unsigned long long)n);
                } else {
                    write_ppm(s_actions[i].path);
                }
            } else if (s_actions[i].kind == ACT_TEXT) {
                print_text(n);
            } else if (s_actions[i].kind == ACT_DUMP) {
                if (!state_dump(s_actions[i].path)) die("cannot write %s", s_actions[i].path);
            }
        }
        if (hash_every && (n % hash_every == 0 || n == end)) print_hash(n);
        if (stats_every && n != start && (n % stats_every == 0 || n == end)) {
            counters_sync();
            uint64_t m[4], total = 0;
            for (int i = 0; i < 4; i++) {
                m[i]   = hostsim_mode_count[i] - stat_modes[i];
                total += m[i];
            }
            if (total == 0) total = 1;
            printf("stats frame=%llu insts=%llu steps=%llu flips=%llu real=%.3f%% v86=%.3f%% prot=%.3f%%\n",
                   (unsigned long long)n, (unsigned long long)(s_insts - stat_insts),
                   (unsigned long long)(hostsim_steps - stat_steps), (unsigned long long)(s_flips - stat_flips),
                   100.0 * m[0] / total, 100.0 * m[1] / total, 100.0 * (m[2] + m[3]) / total);
            fflush(stdout);
            stat_insts = s_insts;
            stat_flips = s_flips;
            stat_steps = hostsim_steps;
            memcpy(stat_modes, hostsim_mode_count, sizeof(stat_modes));
        }
        for (size_t i = 0; i < s_action_count; i++) {
            if (s_actions[i].frame == n && s_actions[i].kind == ACT_STATE) {
                counters_sync();
                state_save(s_actions[i].path);
            }
        }
        if (n == end) break;

        keys_deliver(n);
        if (hostsim_drawmix) {
            extern volatile int np2port_debug_sdraw;
            np2port_debug_sdraw = drawmix_mode(n);
        }
        pccore_exec(draw ? TRUE : FALSE);
        hostsim_frame     = n + 1;
        hostsim_scr_valid = true;
        if (audio) hostsim_audio_frame();
    }
    const double t1 = now_seconds();
    {
        extern FILE* hostsim_drawlog;
        np2port_sdraw_wait();
        if (hostsim_drawlog) fclose(hostsim_drawlog);
        hostsim_drawlog = NULL;
        extern unsigned int np2port_flipstat[4];
        if (np2port_flipstat[0] | np2port_flipstat[1] | np2port_flipstat[2] | np2port_flipstat[3]) {
            fprintf(stderr, "hostsim: --flipdraw: %u pictures made at a page flip, %u frames drawn again (palette or scroll set after "
                            "the flip), %u flips not drawn (GDC queue), %u frames that waited for a flip in vain\n",
                    np2port_flipstat[0], np2port_flipstat[1], np2port_flipstat[2], np2port_flipstat[3]);
        }
        extern uint64_t hostsim_lazy_jobs, hostsim_lazy_live;
        if (hostsim_lazy_jobs) {
            fprintf(stderr, "hostsim: --lazydraw: %llu conversion jobs held back, %llu of them read the planes in place\n",
                    (unsigned long long)hostsim_lazy_jobs, (unsigned long long)hostsim_lazy_live);
        }
    }

#if defined(HOSTSIM_FASTEXEC)
    if (fuzz_count) {
        /* the fuzzer needs real mode or V86 mode: leave a protected-mode moment behind */
        for (int tries = 0; tries < 500 && CPU_STAT_PM && !CPU_STAT_VM86; tries++) {
            pccore_exec(FALSE);
            hostsim_frame++;
        }
        fuzz_failed = !hostsim_fastfuzz(fuzz_count, fuzz_seed, (unsigned)fuzz_vram);
    }
#endif

    counters_sync();
    hooks_trace_finish();
    if (idiom_verify) idiomverify_report(stdout);
    if (idiom_stats) idiomverify_print_stats(stdout);
    if (ophist && !hooks_ophist_write(ophist)) die("cannot write %s", ophist);
    if (pchist && !hooks_pchist_write(pchist)) die("cannot write %s", pchist);
    hostsim_audio_wav_close();
    fflush(stdout);
#if defined(HOSTSIM_FASTEXEC)
    if (fast_hist && !fastexec_write_bails(fast_hist)) die("cannot write %s", fast_hist);
#endif

    for (size_t i = 0; i < s_action_count; i++) {
        if (s_actions[i].frame < start || s_actions[i].frame > end) {
            fprintf(stderr, "hostsim: warning: frame %llu of a --shot/--text/--save-state/--dump-frame option was not reached\n",
                    (unsigned long long)s_actions[i].frame);
        }
    }
    if (!hooks_step_dump_done()) {
        fprintf(stderr, "hostsim: warning: instruction %llu of --dump-step was not reached\n", (unsigned long long)sd_index);
    }
    int selftest_failures = 0;
    if (selftest) {
        selftest_failures = state_selftest(stdout);
        fflush(stdout);
    }
    if ((trace || ophist || stats_every) && frames != 0 && hostsim_steps == 0) {
        fprintf(stderr, "hostsim: warning: the interpreter of this build never called HOSTSIM_STEP() "
                        "(core sources without the hook?): no trace, opcode histogram or mode statistics\n");
    }
    if (hostsim_verbose >= 0) {
        const double wall = t1 - t0;
        fprintf(stderr,
                "hostsim: frames %llu..%llu (%llu) in %.2f s = %.1f frames/s (%.0f%% of 56.4 Hz), %.1f M instructions/s; "
                "this run: %llu instructions, %llu page flips; since power-on: %llu instructions, "
                "%llu instruction boundaries, %llu page flips\n",
                (unsigned long long)start, (unsigned long long)end, (unsigned long long)frames, wall,
                wall > 0 ? frames / wall : 0.0, wall > 0 ? frames / wall / 56.4 * 100.0 : 0.0,
                wall > 0 ? (double)(s_insts - insts_at_start) / wall / 1e6 : 0.0,
                (unsigned long long)(s_insts - insts_at_start), (unsigned long long)(s_flips - flips_at_start),
                (unsigned long long)s_insts, (unsigned long long)hostsim_steps, (unsigned long long)s_flips);
        fprintf(stderr, "hostsim: idle-loop skip %s: %lu skips, %llu iterations, %llu instructions skipped; verify: %lu ok, %lu failed\n",
                np2_idleskip_verify ? "verify" : (np2_idleskip_enable ? "on" : "off"), np2_idleskip_skips,
                np2_idleskip_iters, np2_idleskip_insts, np2_idleskip_verified, np2_idleskip_verify_fail);
#if defined(HOSTSIM_FASTEXEC)
        fastexec_report(stderr, s_insts - insts_at_start);
#endif
        if (hostsim_msgboxes) fprintf(stderr, "hostsim: the core reported %d error message(s), see above\n", hostsim_msgboxes);
    }
    return (selftest_failures || fuzz_failed) ? 1 : 0;
}
