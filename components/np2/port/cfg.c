/*
 * cfg.c - settings table of the Tanmatsu PC-98 emulator.
 *
 * Compiled once per CPU engine. The machine settings differ: the i286c engine (PC-9801) has model,
 * clock and memory keys without prefix, the IA-32 engine (PC-9821) uses "ia32_" keys with its own
 * options and defaults, so switching engines never applies one engine's machine setup to the other.
 * Keys the running engine does not know are kept in NP2_CONFIG (see s_unknown). All other settings
 * (sound, display, input, system) share their keys.
 *
 * One static table describes every user setting (key, GUI label/page/help, type, range or options,
 * default, when it takes effect). The same table drives the GUI settings pages, the NP2_CONFIG
 * key=value file and the translation into the np21w core configuration (np2cfg).
 *
 * Values are stored as offsets from the table defaults: the zero-initialised array therefore means
 * "all defaults", so cfg_get() works before cfg_load() without any initialisation step or race with
 * other tasks (the video presenter polls "scale" and "status").
 *
 * Settings marked CFG_APPLY_RESET are copied into np2cfg only by cfg_apply_to_core(), which emu.c
 * calls before pccore_init()/pccore_reset(). Settings marked CFG_APPLY_LIVE take effect in cfg_set()
 * (core volumes, beep, floppy seek timing, host volume, display redraw); input and system settings
 * are read on demand by their users via cfg_get().
 */
#include "compiler.h"
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#include "pccore.h"
#include "cpucore.h" /* IA-32: CPU type presets (ia32/cpu.h) */
#include "sound.h"
/* pcm86.h (pulled in by fmboard.h) contains a '//' comment ending in a backslash */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wcomment"
#include "fmboard.h"
#pragma GCC diagnostic pop
#include "beep.h"
#include "fdd/sxsi.h"
#include "np2emu.h"
#include "esp_heap_caps.h"
#include "np2engine.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char* TAG = "cfg";

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* Longest accepted line in NP2_CONFIG: a disk path plus its key */
#define LINE_MAX_LEN NP2_CFG_LINE_MAX
static_assert(NP2_CFG_LINE_MAX == MAX_PATH + 64, "NP2_CFG_LINE_MAX must hold a MAX_PATH path and its key");
/* cfg_save() writes here first and renames the file when it is complete */
#define CFG_TMP_PATH NP2_CONFIG ".tmp"

/* ------------------------------------------------------------------------------------------------
 * Option lists of the enum settings (labels and values must have the same length)
 * --------------------------------------------------------------------------------------------- */

#if defined(CPUCORE_IA32)
/* CPU reported to software (CPUID, 486 instructions, FPU presence); the instruction timing is the same
 * for every type. The presets mirror the np21w Windows configuration dialog (SetCpuTypeIndex). */
static const char* const ia32_cpu_labels[] = {"Intel 80386 (no FPU)", "Intel i486SX (no FPU)", "Intel i486DX",
                                              "Intel Pentium", "Intel Pentium MMX", "Intel Pentium II"};
static const int         ia32_cpu_values[] = {0, 1, 2, 3, 4, 5};

typedef struct {
    UINT8       family, model, stepping;
    UINT32      feature, feature_ecx, feature_ex, feature_ex_ecx, eflags_mask, brandid;
    const char* brandstring;
} cpu_preset_t;
#define CPU_PRESET(X)                                                                                                  \
    {CPU_##X##_FAMILY,           CPU_##X##_MODEL,        CPU_##X##_STEPPING,         CPU_FEATURES_##X,                 \
     CPU_FEATURES_ECX_##X,       CPU_FEATURES_EX_##X,    CPU_FEATURES_EX_ECX_##X,    CPU_EFLAGS_MASK_##X,              \
     CPU_BRAND_ID_##X,           CPU_BRAND_STRING_##X}
static const cpu_preset_t s_cpu_presets[] = {
    CPU_PRESET(80386), CPU_PRESET(I486SX), CPU_PRESET(I486DX), CPU_PRESET(PENTIUM), CPU_PRESET(MMX_PENTIUM),
    CPU_PRESET(PENTIUM_II),
};

static const char* const ia32_clock_labels[] = {"2.4576 MHz", "1.9968 MHz"};
static const int         ia32_clock_values[] = {0, 1};

/* x3 = 7.37 MHz: the IA-32 interpreter needs ~1.5x the host time per instruction of the i286c core */
#define NP2_IA32_DEFAULT_MULTIPLE 3
static const char* const ia32_multiple_labels[] = {"x1", "x2", "x3", "x4", "x5", "x6", "x8", "x10", "x12", "x16"};
static const int         ia32_multiple_values[] = {1, 2, 3, 4, 5, 6, 8, 10, 12, 16};

/* Extended memory is allocated from PSRAM at every reset (ia32_setextsize); cfg_apply_to_core() lowers
 * the value when not enough PSRAM is free. */
static const char* const ia32_extmem_labels[] = {"None", "1 MB", "2 MB", "3 MB", "4 MB", "6 MB", "7 MB", "8 MB"};
static const int         ia32_extmem_values[] = {0, 1, 2, 3, 4, 6, 7, 8};
#else
/* np2cfg.model strings, indexed by the "model" value. The model selects the BIOS identification and
 * (EPSON) the memory map and character set; with the i286c core the CPU is an 80286 in all cases
 * (V30 mode would be DIP switch SW3-8, which is not exposed). */
static const char* const model_core[]   = {"VX", "VM", "EPSON"};
static const char* const model_labels[] = {"PC-9801VX", "PC-9801VM", "EPSON PC-286"};
static const int         model_values[] = {0, 1, 2};
#endif

/* "cpu": the engine (np2engine.h), read by dispatch.c at start-up */
static const char* const cpu_labels[] = {"80286 / V30 (PC-9801, fast)", "IA-32 (PC-9821)"};
static const int         cpu_values[] = {NP2_ENGINE_ID_286, NP2_ENGINE_ID_386};

#if !defined(CPUCORE_IA32)
static const char* const clock_labels[] = {"2.4576 MHz", "1.9968 MHz"};
static const int         clock_values[] = {0, 1};

static const char* const multiple_labels[] = {"x1", "x2", "x4", "x5", "x6", "x8", "x10", "x12", "x16", "x20"};
static const int         multiple_values[] = {1, 2, 4, 5, 6, 8, 10, 12, 16, 20};

static const char* const extmem_labels[] = {"None", "1 MB", "2 MB", "3 MB", "4 MB", "6 MB", "8 MB", "13 MB"};
static const int         extmem_values[] = {0, 1, 2, 3, 4, 6, 8, 13}; /* the i286c core limits EXTMEM to 13 */
#endif

/* np2cfg.SOUND_SW = SOUNDID_* (pccore.h); every entry has a case in fmboard_reset() and its board
 * implementation (cbus/board*.c, amd98.c; OPL3 through the BSD ymfm core) is compiled in. */
static const char* const sound_board_labels[] = {
    "None",
    "PC-9801-14",
    "PC-9801-26K",
    "PC-9801-86",
    "PC-9801-26K + 86",
    "PC-9801-86 + Chibi-oto",
    "PC-9801-118",
    "Speak board",
    "Spark board",
    "AMD-98",
    "Sound Blaster 16",
    "PC-9801-86 + Sound Blaster 16",
    "PC-9801-118 + Sound Blaster 16",
    "PC-9801-86 + 118",
    "Mate-X PCM",
};
static const int sound_board_values[] = {
    SOUNDID_NONE,
    SOUNDID_PC_9801_14,
    SOUNDID_PC_9801_26K,
    SOUNDID_PC_9801_86,
    SOUNDID_PC_9801_86_26K,
    SOUNDID_PC_9801_86_ADPCM,
    SOUNDID_PC_9801_118,
    SOUNDID_SPEAKBOARD,
    SOUNDID_SPARKBOARD,
    SOUNDID_AMD98,
    SOUNDID_SB16,
    SOUNDID_PC_9801_86_SB16,
    SOUNDID_PC_9801_118_SB16,
    SOUNDID_PC_9801_86_118,
    SOUNDID_MATE_X_PCM,
};

static const char* const rate_labels[] = {"11025 Hz", "22050 Hz", "44100 Hz"};
static const int         rate_values[] = {11025, 22050, 44100};

static const char* const buffer_ms_labels[] = {"40 ms", "60 ms", "80 ms", "100 ms", "150 ms", "200 ms", "250 ms"};
static const int         buffer_ms_values[] = {40, 60, 80, 100, 150, 200, 250};

static const char* const beep_vol_labels[] = {"Off", "Low", "Medium", "High"};
static const int         beep_vol_values[] = {0, 1, 2, 3};

static const char* const scale_labels[] = {"1:1", "Fit (keep aspect)", "Full screen (stretch)"};
static const int         scale_values[] = {VIDEO_SCALE_1X, VIDEO_SCALE_FIT, VIDEO_SCALE_FULL};

static const char* const frameskip_labels[] = {"Auto", "Draw every frame", "Draw 1/2", "Draw 1/3", "Draw 1/4"};
static const int         frameskip_values[] = {0, 1, 2, 3, 4};

static const char* const kbd_layout_labels[] = {"US (as printed)", "PC-98 JIS (positional)"};
static const int         kbd_layout_values[] = {0, 1};

static const char* const arrows_labels[] = {"Cursor keys", "Numpad 8/4/6/2", "Joystick", "Mouse"};
static const int         arrows_values[] = {0, 1, 2, 3};

static const char* const space_keys_labels[] = {"All Space", "NFER / Space / XFER"};
static const int         space_keys_values[] = {0, 1};

#define CHECK_OPTIONS(n) static_assert(COUNT(n##_labels) == COUNT(n##_values), #n ": labels/values mismatch")
CHECK_OPTIONS(cpu);
#if defined(CPUCORE_IA32)
CHECK_OPTIONS(ia32_cpu);
CHECK_OPTIONS(ia32_clock);
CHECK_OPTIONS(ia32_multiple);
CHECK_OPTIONS(ia32_extmem);
static_assert(COUNT(s_cpu_presets) == COUNT(ia32_cpu_values), "ia32_cpu: presets/values mismatch");
#else
CHECK_OPTIONS(model);
CHECK_OPTIONS(clock);
CHECK_OPTIONS(multiple);
CHECK_OPTIONS(extmem);
#endif
CHECK_OPTIONS(sound_board);
CHECK_OPTIONS(rate);
CHECK_OPTIONS(buffer_ms);
CHECK_OPTIONS(beep_vol);
CHECK_OPTIONS(scale);
CHECK_OPTIONS(frameskip);
CHECK_OPTIONS(kbd_layout);
CHECK_OPTIONS(arrows);
CHECK_OPTIONS(space_keys);
#if !defined(CPUCORE_IA32)
static_assert(COUNT(model_core) == COUNT(model_values), "model: core strings/values mismatch");
#endif

/* ------------------------------------------------------------------------------------------------
 * The settings table
 * --------------------------------------------------------------------------------------------- */

/* Table indices, in display order */
enum {
    IDX_CPU,
    IDX_MODEL, /* IA-32 engine: the CPU type */
    IDX_CLOCK,
    IDX_MULTIPLE,
    IDX_EXTMEM,
    IDX_FDD_MOTOR,
    IDX_SOUND_BOARD,
    IDX_RATE,
    IDX_BUFFER_MS,
    IDX_VOLUME,
    IDX_VOL_FM,
    IDX_VOL_SSG,
    IDX_VOL_ADPCM,
    IDX_VOL_PCM,
    IDX_VOL_RHYTHM,
    IDX_BEEP_VOL,
    IDX_SCALE,
    IDX_STATUS,
    IDX_FRAMESKIP,
    IDX_FLIPDRAW,
    IDX_KBD_LAYOUT,
    IDX_ARROWS,
    IDX_SPACE_KEYS,
    IDX_MOUSE_SPEED,
    IDX_AUTOSAVE,
    IDX_COUNT
};

#define ENUM_ITEM(k, lbl, pg, d, ap, hlp)                                                                              \
    {.key    = #k,                                                                                                     \
     .label  = lbl,                                                                                                    \
     .page   = pg,                                                                                                     \
     .type   = CFG_TYPE_ENUM,                                                                                          \
     .labels = k##_labels,                                                                                             \
     .values = k##_values,                                                                                             \
     .count  = COUNT(k##_values),                                                                                      \
     .def    = d,                                                                                                      \
     .apply  = ap,                                                                                                     \
     .help   = hlp}
#define INT_ITEM(k, lbl, pg, lo, hi, st, d, ap, hlp)                                                                   \
    {.key   = #k,                                                                                                      \
     .label = lbl,                                                                                                     \
     .page  = pg,                                                                                                      \
     .type  = CFG_TYPE_INT,                                                                                            \
     .min   = lo,                                                                                                      \
     .max   = hi,                                                                                                      \
     .step  = st,                                                                                                      \
     .def   = d,                                                                                                       \
     .apply = ap,                                                                                                      \
     .help  = hlp}
#define BOOL_ITEM(k, lbl, pg, d, ap, hlp)                                                                              \
    {.key   = #k,                                                                                                      \
     .label = lbl,                                                                                                     \
     .page  = pg,                                                                                                      \
     .type  = CFG_TYPE_BOOL,                                                                                           \
     .min   = 0,                                                                                                       \
     .max   = 1,                                                                                                       \
     .step  = 1,                                                                                                       \
     .def   = d,                                                                                                       \
     .apply = ap,                                                                                                      \
     .help  = hlp}

#define VOL_ITEM(k, lbl, d, hlp) INT_ITEM(k, lbl, "Sound", 0, 128, 4, d, CFG_APPLY_LIVE, hlp)

static const cfg_item_t s_items[IDX_COUNT] = {
    /* Machine */
    [IDX_CPU]      = ENUM_ITEM(cpu, "CPU engine", "Machine", NP2_ENGINE_ID_286, CFG_APPLY_RESTART,
                               "IA-32 runs 386+ and PC-9821 software, but slower"),
#if defined(CPUCORE_IA32)
    [IDX_MODEL]    = ENUM_ITEM(ia32_cpu, "CPU type", "Machine", 2, CFG_APPLY_RESET,
                               "CPU reported to software; 386/486SX have no FPU"),
    [IDX_CLOCK]    = ENUM_ITEM(ia32_clock, "Base clock", "Machine", 0, CFG_APPLY_RESET,
                               "2.4576 MHz = 5/10 MHz family, 1.9968 MHz = 8 MHz family"),
    [IDX_MULTIPLE] = ENUM_ITEM(ia32_multiple, "CPU clock", "Machine", NP2_IA32_DEFAULT_MULTIPLE, CFG_APPLY_RESET,
                               "Clock multiplier; high values run below 100% speed"),
    [IDX_EXTMEM]   = ENUM_ITEM(ia32_extmem, "Extended memory", "Machine", 7, CFG_APPLY_RESET,
                               "Memory above 1 MB (XMS/EMS, Windows, DOS extenders)"),
#else
    [IDX_MODEL]    = ENUM_ITEM(model, "Model", "Machine", 0, CFG_APPLY_RESET,
                               "Machine type (BIOS ID); the CPU is always an 80286"),
    [IDX_CLOCK]    = ENUM_ITEM(clock, "Base clock", "Machine", 0, CFG_APPLY_RESET,
                               "2.4576 MHz = 5/10 MHz family, 1.9968 MHz = 8 MHz family"),
    [IDX_MULTIPLE] = ENUM_ITEM(multiple, "CPU clock", "Machine", 4, CFG_APPLY_RESET,
                               "Clock multiplier; high values may run below 100% speed"),
    [IDX_EXTMEM]   = ENUM_ITEM(extmem, "Extended memory", "Machine", 3, CFG_APPLY_RESET,
                               "Memory above 1 MB, used by EMS/XMS drivers"),
#endif
    [IDX_FDD_MOTOR] = BOOL_ITEM(fdd_motor, "Real floppy seek timing", "Machine", 0, CFG_APPLY_LIVE,
                                "Slower, realistic floppy seeks (no seek sound)"),

    /* Sound */
    [IDX_SOUND_BOARD] = ENUM_ITEM(sound_board, "Sound board", "Sound", SOUNDID_PC_9801_86, CFG_APPLY_RESET,
                                  "Most games support the PC-9801-26K or -86"),
    [IDX_RATE]        = ENUM_ITEM(rate, "Sample rate", "Sound", 22050, CFG_APPLY_RESET,
                                  "Higher rates sound better but cost host CPU time"),
    [IDX_BUFFER_MS]   = ENUM_ITEM(buffer_ms, "Audio buffer", "Sound", 80, CFG_APPLY_RESET,
                                  "Increase if the sound crackles; lower = less delay"),
    [IDX_VOLUME]      = INT_ITEM(volume, "Volume", "Sound", 0, 100, 5, 60, CFG_APPLY_LIVE,
                                 "Speaker/headphone output volume"),
    [IDX_VOL_FM]      = VOL_ITEM(vol_fm, "FM volume", 64, "FM synthesis level (OPN/OPNA/OPL3)"),
    [IDX_VOL_SSG]     = VOL_ITEM(vol_ssg, "SSG volume", 64, "SSG square wave channel level"),
    [IDX_VOL_ADPCM]   = VOL_ITEM(vol_adpcm, "ADPCM volume", 64, "OPNA ADPCM sample channel level"),
    [IDX_VOL_PCM]     = VOL_ITEM(vol_pcm, "PCM volume", 64, "PC-9801-86 PCM level"),
    [IDX_VOL_RHYTHM]  = VOL_ITEM(vol_rhythm, "Rhythm volume", 128, "OPNA rhythm (drum) sound source level"),
    [IDX_BEEP_VOL]    = ENUM_ITEM(beep_vol, "Beep volume", "Sound", 3, CFG_APPLY_LIVE, "Volume of the built-in beeper"),

    /* Display */
    [IDX_SCALE]     = ENUM_ITEM(scale, "Scaling", "Display", VIDEO_SCALE_FIT, CFG_APPLY_LIVE,
                                "How the PC-98 picture is scaled to the screen"),
    [IDX_STATUS]    = BOOL_ITEM(status, "Status bar", "Display", 1, CFG_APPLY_LIVE,
                                "Show frame rate, speed and drive activity"),
    [IDX_FRAMESKIP] = ENUM_ITEM(frameskip, "Frame skip", "Display", 0, CFG_APPLY_LIVE,
                                "Auto skips drawing when emulation falls behind"),
    [IDX_FLIPDRAW]  = BOOL_ITEM(flip_draw, "Draw at page flip", "Display", 1, CFG_APPLY_LIVE,
                                "Faster with games that flip pages; turn off if the picture is wrong"),

    /* Input */
    [IDX_KBD_LAYOUT]  = ENUM_ITEM(kbd_layout, "Keyboard layout", "Input", 0, CFG_APPLY_LIVE,
                                  "US: symbols as printed; JIS: keys by position"),
    [IDX_ARROWS]      = ENUM_ITEM(arrows, "Arrow keys", "Input", 0, CFG_APPLY_LIVE,
                                  "What the arrow keys control in the emulator"),
    [IDX_SPACE_KEYS]  = ENUM_ITEM(space_keys, "Space bar", "Input", 0, CFG_APPLY_LIVE,
                                  "Use the outer space bar segments as NFER/XFER"),
    [IDX_MOUSE_SPEED] = INT_ITEM(mouse_speed, "Mouse speed", "Input", 1, 10, 1, 4, CFG_APPLY_LIVE,
                                 "Pointer speed when the arrow keys move the mouse"),

    /* System */
    [IDX_AUTOSAVE] = BOOL_ITEM(autosave, "Auto save/resume", "System", 0, CFG_APPLY_LIVE,
                               "Save the state on exit and resume it at start-up"),
};

/* Persisted disk paths (not in the table): key, destination in np2cfg */
typedef struct {
    const char* key;
    char*       path; /* MAX_PATH bytes */
} disk_key_t;

static const disk_key_t s_disk_keys[] = {
    {"fdd0", np2cfg.fddfile[0]},
    {"fdd1", np2cfg.fddfile[1]},
#if defined(SUPPORT_IDEIO)
    /* the IDE disks of the 386 engine and the SASI disks of the 286 engine (hdd0/hdd1) use separate keys */
    {"ide0", np2cfg.sasihdd[0]},
    {"ide1", np2cfg.sasihdd[1]},
    {"cd", np2cfg.idecd[2]},
#else
    {"hdd0", np2cfg.sasihdd[0]},
    {"hdd1", np2cfg.sasihdd[1]},
#endif
};
static_assert(NP2_FDD_DRIVES == 2 && NP2_HDD_UNITS == 2, "update s_disk_keys");

/* ------------------------------------------------------------------------------------------------
 * State
 * --------------------------------------------------------------------------------------------- */

static int  s_delta[IDX_COUNT];           /* value - default */
static bool s_core_live;                  /* cfg_apply_to_core() ran, the core exists */
static int  s_applied[IDX_COUNT];         /* values at the last cfg_apply_to_core() */

/* key=value lines of NP2_CONFIG this engine does not know (settings of the other engine, newer versions):
 * kept and written back by cfg_save(), so switching engines does not lose them */
#define UNKNOWN_MAX 4096
static char   s_unknown[UNKNOWN_MAX];
static size_t s_unknown_len;
static char s_applied_hdd[NP2_HDD_UNITS][MAX_PATH];

/* cfg_save() can be called from the main task (menu, volume keys) and the console task at the same
 * time; both write the same temporary file. Created by cfg_load(), which emu_init() calls first. */
static SemaphoreHandle_t s_save_lock;
static StaticSemaphore_t s_save_lock_buf;

static inline int value_of(int idx) {
    return s_items[idx].def + s_delta[idx];
}

static int find_index(const char* key) {
    if (key == NULL) return -1;
    for (int i = 0; i < IDX_COUNT; i++) {
        if (strcmp(s_items[i].key, key) == 0) return i;
    }
    return -1;
}

/* Validate a value for an item. Enum values must be one of values[]; ints are clamped and snapped to
 * the step grid; bools are normalised to 0/1. Returns false when the value cannot be used. */
static bool normalise(const cfg_item_t* it, int value, int* out) {
    switch (it->type) {
        case CFG_TYPE_ENUM:
            for (int i = 0; i < it->count; i++) {
                if (it->values[i] == value) {
                    *out = value;
                    return true;
                }
            }
            return false;
        case CFG_TYPE_INT: {
            if (value < it->min) value = it->min;
            if (value > it->max) value = it->max;
            int step = it->step > 0 ? it->step : 1;
            int v    = it->min + ((value - it->min + step / 2) / step) * step;
            *out     = v > it->max ? v - step : v;
            return true;
        }
        case CFG_TYPE_BOOL:
            *out = value != 0;
            return true;
    }
    return false;
}

/* Store a value; returns true when the stored value changed. */
static bool store(int idx, int value) {
    int v;
    if (!normalise(&s_items[idx], value, &v)) {
        ESP_LOGW(TAG, "invalid value %d for %s", value, s_items[idx].key);
        return false;
    }
    if (v == value_of(idx)) return false;
    s_delta[idx] = v - s_items[idx].def;
    return true;
}

/* Push the core sound volumes from np2cfg into the generators. Called while the emulator task is
 * paused; the renderer and sound locks keep the audio task from rendering with half-updated volumes
 * (it renders the deferred generators under the former, see sound.c). */
static void update_core_volumes(void) {
    np2cfg.vol_fm     = (UINT8)value_of(IDX_VOL_FM);
    np2cfg.vol_ssg    = (UINT8)value_of(IDX_VOL_SSG);
    np2cfg.vol_adpcm  = (UINT8)value_of(IDX_VOL_ADPCM);
    np2cfg.vol_pcm    = (UINT8)value_of(IDX_VOL_PCM);
    np2cfg.vol_rhythm = (UINT8)value_of(IDX_VOL_RHYTHM);
    np2port_sndrender_enter();
    SNDCSEC_ENTER;
    fmboard_updatevolume();
    SNDCSEC_LEAVE;
    np2port_sndrender_leave();
}

/* Make a changed CFG_APPLY_LIVE setting effective. Before the core exists, cfg_apply_to_core() and
 * pccore_init() pick the values up instead. */
/* video.c: 1 lets the core make the picture of a program that flips display pages at the flip (and without
 * copying the planes), 0 at the start of the vertical blanking as np2 does; setting "flip_draw". */
extern volatile int np2port_debug_flipdraw;

static void apply_live(int idx) {
    if (!s_core_live || s_items[idx].apply != CFG_APPLY_LIVE) return;
    int v = value_of(idx);
    switch (idx) {
        case IDX_FDD_MOTOR:
            np2cfg.MOTOR = (UINT8)v; /* read by fddmtr_seek() on every seek */
            break;
        case IDX_VOLUME:
            audio_set_volume(v);
            break;
        case IDX_VOL_FM:
        case IDX_VOL_SSG:
        case IDX_VOL_ADPCM:
        case IDX_VOL_PCM:
        case IDX_VOL_RHYTHM:
            update_core_volumes();
            break;
        case IDX_BEEP_VOL:
            np2cfg.BEEP_VOL = (UINT8)v;
            beep_setvol((UINT)v);
            break;
        case IDX_SCALE:
        case IDX_STATUS:
        case IDX_FRAMESKIP:
            video_invalidate();
            break;
        case IDX_FLIPDRAW:
            np2port_debug_flipdraw = v ? 1 : 0; /* np21w/pccore.c reads it at the end of every frame */
            break;
        default:
            break; /* input/system settings are read on demand through cfg_get() */
    }
}

/* ------------------------------------------------------------------------------------------------
 * Table access
 * --------------------------------------------------------------------------------------------- */

const cfg_item_t* cfg_items(size_t* out_count) {
    if (out_count) *out_count = IDX_COUNT;
    return s_items;
}

const cfg_item_t* cfg_find(const char* key) {
    int idx = find_index(key);
    return idx < 0 ? NULL : &s_items[idx];
}

int cfg_get(const char* key) {
    int idx = find_index(key);
    if (idx < 0) {
        ESP_LOGW(TAG, "cfg_get: unknown key '%s'", key ? key : "(null)");
        return 0;
    }
    return value_of(idx);
}

void cfg_set(const char* key, int value) {
    int idx = find_index(key);
    if (idx < 0) {
        ESP_LOGW(TAG, "cfg_set: unknown key '%s'", key ? key : "(null)");
        return;
    }
    if (store(idx, value)) apply_live(idx);
}

const char* cfg_value_label(const cfg_item_t* item, int value, char* buf, size_t len) {
    if (item == NULL) return "";
    const char* label = NULL;
    switch (item->type) {
        case CFG_TYPE_ENUM:
            for (int i = 0; i < item->count; i++) {
                if (item->values[i] == value) {
                    label = item->labels[i];
                    break;
                }
            }
            if (label && buf && len && item == &s_items[IDX_MULTIPLE]) {
                /* show the resulting CPU clock for the current base clock, e.g. "x4 (9.83 MHz)" */
                UINT32 base = value_of(IDX_CLOCK) ? PCBASECLOCK20 : PCBASECLOCK25;
                UINT32 cmhz = (base * (UINT32)value + 5000) / 10000;
                snprintf(buf, len, "%s (%u.%02u MHz)", label, (unsigned)(cmhz / 100), (unsigned)(cmhz % 100));
                return buf;
            }
            break;
        case CFG_TYPE_BOOL:
            label = value ? "On" : "Off";
            break;
        case CFG_TYPE_INT:
            break;
    }
    if (buf == NULL || len == 0) return label ? label : "";
    if (label) {
        snprintf(buf, len, "%s", label);
    } else if (strcmp(item->key, "volume") == 0) {
        snprintf(buf, len, "%d%%", value);
    } else {
        snprintf(buf, len, "%d", value);
    }
    return buf;
}

/* ------------------------------------------------------------------------------------------------
 * Defaults and core configuration
 * --------------------------------------------------------------------------------------------- */

void cfg_defaults(void) {
    for (int i = 0; i < IDX_COUNT; i++) {
        if (store(i, s_items[i].def)) apply_live(i);
    }
}

#if defined(CPUCORE_IA32)
/* The PC-9821 machine setup of the IA-32 engine: CPU identity, extended memory and the fixed choices
 * that need no ROM files (built-in BIOS, IDE without IDE BIOS ROM, CD-ROM drive on the secondary master). */
static void apply_ia32_machine(void) {
    const cpu_preset_t* p = &s_cpu_presets[value_of(IDX_MODEL)];
    np2cfg.cpu_family         = p->family;
    np2cfg.cpu_model          = p->model;
    np2cfg.cpu_stepping       = p->stepping;
    np2cfg.cpu_feature        = p->feature;
    np2cfg.cpu_feature_ecx    = p->feature_ecx;
    np2cfg.cpu_feature_ex     = p->feature_ex;
    np2cfg.cpu_feature_ex_ecx = p->feature_ex_ecx;
    np2cfg.cpu_eflags_mask    = p->eflags_mask;
    np2cfg.cpu_brandid        = p->brandid;
    milstr_ncpy(np2cfg.cpu_vendor, CPU_VENDOR_INTEL, (int)sizeof(np2cfg.cpu_vendor));
    milstr_ncpy(np2cfg.cpu_brandstring, p->brandstring, (int)sizeof(np2cfg.cpu_brandstring));
    np2cfg.cpu_vendor_o[0]      = '\0'; /* no user overrides of the CPUID strings */
    np2cfg.cpu_brandstring_o[0] = '\0';
    np2cfg.fpu_type             = FPU_TYPE_SOFTFLOAT; /* the only x87 emulator built (SoftFloat 3) */

    /* Extended memory: pccore_reset() mallocs it (ia32_setextsize frees the old block first). A smaller
     * block always fits into the old one. A larger one may not, because other allocations can sit next
     * to the old block: free it now and measure. This is safe because cfg_apply_to_core() only runs
     * right before pccore_reset(), with the emulator stopped. The block must fit into one free region,
     * and 1 MB of PSRAM must stay free for the rest of the system. emu_describe() reports the size that
     * was really allocated. */
    unsigned want = (unsigned)value_of(IDX_EXTMEM);
    if (want > (unsigned)(CPU_EXTMEMSIZE >> 20)) {
        if (CPU_EXTMEMSIZE != 0) CPU_SETEXTSIZE(0);
        size_t   largest  = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
        size_t   total    = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
        unsigned by_block = largest > 4096 ? (unsigned)((largest - 4096) >> 20) : 0; /* + heap overhead */
        unsigned by_total = total > (1u << 20) ? (unsigned)((total - (1u << 20)) >> 20) : 0;
        unsigned fit      = by_block < by_total ? by_block : by_total;
        if (want > fit) {
            ESP_LOGW(TAG, "only %u MB of extended memory fit in the free PSRAM (%u MB selected)", fit, want);
            want = fit;
        }
    }
    np2cfg.EXTMEM = (UINT16)want;

    milstr_ncpy(np2cfg.model, "VX", (int)sizeof(np2cfg.model)); /* PC-9821 identity is a build property */
    np2cfg.memcheckspeed = 8; /* the BIOS memory count at boot runs 8x faster */
    np2cfg.usebios       = 1;
    np2cfg.idebios       = 0; /* the built-in BIOS serves INT 1Bh for IDE disks: no IDE.ROM needed */
    np2cfg.autoidebios   = 1;
    np2cfg.idetype[0]    = SXSIDEV_HDD;
    np2cfg.idetype[1]    = SXSIDEV_HDD;
    np2cfg.idetype[2]    = SXSIDEV_CDROM;
    np2cfg.idetype[3]    = SXSIDEV_NC;
    np2cfg.sasihdd[2][0] = '\0';
    np2cfg.sasihdd[3][0] = '\0';
    np2cfg.idecd[3][0]   = '\0';
    np2cfg.useasynccd    = 0; /* asynchronous CD/HD access needs host threads (Windows only) */
    np2cfg.useasynchd    = 0;
    np2cfg.usecdecc      = 1;
    np2cfg.usepegcplane  = 1; /* PEGC 256-colour plane mode */
    np2cfg.usepci        = 0; /* PCI is only for Windows 95/98 drivers */
}
#endif

void cfg_apply_to_core(void) {
    np2cfg.baseclock = value_of(IDX_CLOCK) ? PCBASECLOCK20 : PCBASECLOCK25;
    np2cfg.multiple  = (UINT)value_of(IDX_MULTIPLE);
    np2cfg.SOUND_SW  = (UINT8)value_of(IDX_SOUND_BOARD);
#if defined(CPUCORE_IA32)
    apply_ia32_machine();
#else
    np2cfg.EXTMEM = (UINT8)value_of(IDX_EXTMEM);
    milstr_ncpy(np2cfg.model, model_core[value_of(IDX_MODEL)], (int)sizeof(np2cfg.model));
#endif

    /* A different rate or buffer needs a new sound stream: pccore_reset() recreates it when
     * soundrenewal is set. The first call precedes pccore_init(), which creates the stream itself. */
    UINT32 rate  = (UINT32)value_of(IDX_RATE);
    UINT16 delay = (UINT16)value_of(IDX_BUFFER_MS);
    if (s_core_live && (np2cfg.samplingrate != rate || np2cfg.delayms != delay)) {
        soundrenewal = 1;
    }
    np2cfg.samplingrate = rate;
    np2cfg.delayms      = delay;

    np2cfg.MOTOR      = (UINT8)value_of(IDX_FDD_MOTOR);
    np2port_debug_flipdraw = value_of(IDX_FLIPDRAW) ? 1 : 0;
    np2cfg.BEEP_VOL   = (UINT8)value_of(IDX_BEEP_VOL);
    np2cfg.vol_fm     = (UINT8)value_of(IDX_VOL_FM);
    np2cfg.vol_ssg    = (UINT8)value_of(IDX_VOL_SSG);
    np2cfg.vol_adpcm  = (UINT8)value_of(IDX_VOL_ADPCM);
    np2cfg.vol_pcm    = (UINT8)value_of(IDX_VOL_PCM);
    np2cfg.vol_rhythm = (UINT8)value_of(IDX_VOL_RHYTHM);

    /* Fixed core settings: the PC-98 clock follows the host time (so it stays correct when the
     * emulation runs slower or faster than real time), and 1.44 MB floppy images are accepted. */
    np2cfg.calendar = 1;
    np2cfg.usefd144 = 1;

    for (int i = 0; i < IDX_COUNT; i++) {
        s_applied[i] = value_of(i);
    }
    for (int i = 0; i < NP2_HDD_UNITS; i++) {
        milstr_ncpy(s_applied_hdd[i], np2cfg.sasihdd[i], MAX_PATH);
    }
    s_core_live = true;
}

bool cfg_restart_pending(void) {
#if defined(CPUCORE_IA32)
    return value_of(IDX_CPU) != NP2_ENGINE_ID_386;
#else
    return value_of(IDX_CPU) != NP2_ENGINE_ID_286;
#endif
}

bool cfg_reset_pending(void) {
    if (!s_core_live) return false;
    for (int i = 0; i < IDX_COUNT; i++) {
        if (s_items[i].apply == CFG_APPLY_RESET && value_of(i) != s_applied[i]) return true;
    }
    /* emu_hdd_set() changes np2cfg.sasihdd directly; the core only opens the images at reset */
    for (int i = 0; i < NP2_HDD_UNITS; i++) {
        if (strcmp(s_applied_hdd[i], np2cfg.sasihdd[i]) != 0) return true;
    }
    return false;
}

/* ------------------------------------------------------------------------------------------------
 * Config file
 * --------------------------------------------------------------------------------------------- */

static char* trim(char* s) {
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
    return s;
}

/* Strict integer parser: decimal, or hexadecimal with a 0x prefix; the whole string must be used. */
static bool parse_int(const char* s, int* out) {
    int   base = (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) ? 16 : 10;
    char* end;
    errno  = 0;
    long v = strtol(s, &end, base);
    if (end == s || *end != '\0' || errno == ERANGE) return false;
    *out = (int)v;
    return true;
}

static void parse_line(char* line) {
    char* s = trim(line);
    if (*s == '\0' || *s == '#' || *s == ';') return;
    char* eq = strchr(s, '=');
    if (eq == NULL) return;
    *eq         = '\0';
    char* key   = trim(s);
    char* value = trim(eq + 1);

    for (int i = 0; i < COUNT(s_disk_keys); i++) {
        if (strcmp(key, s_disk_keys[i].key) == 0) {
            if (strlen(value) < MAX_PATH) {
                milstr_ncpy(s_disk_keys[i].path, value, MAX_PATH);
            } else {
                ESP_LOGW(TAG, "%s: path too long, ignored", key);
            }
            return;
        }
    }

    int idx = find_index(key);
    if (idx < 0) {
        /* keep unknown keys (other engine, other versions) for cfg_save() */
        size_t need = strlen(key) + strlen(value) + 2;
        if (s_unknown_len + need < UNKNOWN_MAX) {
            s_unknown_len += (size_t)sprintf(s_unknown + s_unknown_len, "%s=%s\n", key, value);
        }
        return;
    }
    int v;
    if (!parse_int(value, &v)) {
        ESP_LOGW(TAG, "%s: '%s' is not a number, ignored", key, value);
        return;
    }
    if (store(idx, v)) apply_live(idx);
}

void cfg_load(void) {
    if (s_save_lock == NULL) s_save_lock = xSemaphoreCreateMutexStatic(&s_save_lock_buf);
    cfg_defaults();
    s_unknown_len = 0;
    s_unknown[0]  = '\0';
    const char* path = NP2_CONFIG;
    FILE*       f    = fopen(path, "r");
    if (f == NULL) {
        /* cfg_save() may have been interrupted between removing the old file and the rename */
        path = CFG_TMP_PATH;
        f    = fopen(path, "r");
    }
    if (f == NULL) {
        ESP_LOGI(TAG, "%s not found, using defaults", NP2_CONFIG);
        return;
    }
    char line[LINE_MAX_LEN];
    bool first = true;
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        if (n == sizeof(line) - 1 && line[n - 1] != '\n') {
            /* overlong line: skip the rest of it and ignore it */
            int c;
            while ((c = fgetc(f)) != EOF && c != '\n') {
            }
            first = false;
            continue;
        }
        char* p = line;
        if (first && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
            p += 3; /* UTF-8 byte order mark written by some editors */
        }
        first = false;
        parse_line(p);
    }
    fclose(f);
    ESP_LOGI(TAG, "loaded %s", path);
}

/* Comment line describing a setting and its accepted values, for people editing the file */
static void write_item_comment(FILE* f, const cfg_item_t* it) {
    fprintf(f, "# %s: ", it->label);
    switch (it->type) {
        case CFG_TYPE_ENUM:
            for (int i = 0; i < it->count; i++) {
                fprintf(f, "%s%d=%s", i ? ", " : "", it->values[i], it->labels[i]);
            }
            break;
        case CFG_TYPE_INT:
            fprintf(f, "%d..%d", it->min, it->max);
            if (it->step > 1) fprintf(f, " (step %d)", it->step);
            break;
        case CFG_TYPE_BOOL:
            fputs("0=Off, 1=On", f);
            break;
    }
    fputc('\n', f);
}

static esp_err_t save_file(void) {
    FILE* f = fopen(CFG_TMP_PATH, "w");
    if (f == NULL) {
        mkdir(NP2_DATA_DIR, 0777);
        f = fopen(CFG_TMP_PATH, "w");
    }
    if (f == NULL) {
        ESP_LOGE(TAG, "cannot create %s: %s", CFG_TMP_PATH, strerror(errno));
        return ESP_FAIL;
    }

    fputs("# Tanmatsu PC-98 emulator settings, written by the emulator.\n"
          "# Format: key=value; lines starting with '#' or ';' are comments, unknown keys are ignored.\n",
          f);
    const char* page = NULL;
    for (int i = 0; i < IDX_COUNT; i++) {
        const cfg_item_t* it = &s_items[i];
        if (page == NULL || strcmp(page, it->page) != 0) {
            page = it->page;
            fprintf(f, "\n# ---- %s\n", page);
        }
        write_item_comment(f, it);
        fprintf(f, "%s=%d\n", it->key, value_of(i));
    }
    fputs("\n# ---- Disk images (full paths, empty = none)\n", f);
    for (int i = 0; i < COUNT(s_disk_keys); i++) {
        fprintf(f, "%s=%s\n", s_disk_keys[i].key, s_disk_keys[i].path);
    }
    if (s_unknown_len) {
        fputs("\n# ---- Settings of the other CPU engine\n", f);
        fwrite(s_unknown, 1, s_unknown_len, f);
    }

    bool ok = !ferror(f) && fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok      = (fclose(f) == 0) && ok;
    if (!ok) {
        ESP_LOGE(TAG, "writing %s failed", CFG_TMP_PATH);
        remove(CFG_TMP_PATH);
        return ESP_FAIL;
    }

    /* FAT cannot rename onto an existing file: remove the old file and retry */
    if (rename(CFG_TMP_PATH, NP2_CONFIG) != 0) {
        remove(NP2_CONFIG);
        if (rename(CFG_TMP_PATH, NP2_CONFIG) != 0) {
            ESP_LOGE(TAG, "cannot rename %s: %s", CFG_TMP_PATH, strerror(errno));
            return ESP_FAIL;
        }
    }
    ESP_LOGI(TAG, "saved %s", NP2_CONFIG);
    return ESP_OK;
}

esp_err_t cfg_save(void) {
    if (s_save_lock) xSemaphoreTake(s_save_lock, portMAX_DELAY);
    esp_err_t res = save_file();
    if (s_save_lock) xSemaphoreGive(s_save_lock);
    return res;
}
