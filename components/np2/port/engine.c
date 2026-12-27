/*
 * engine.c - the engine table (np2engine.h) and the core-side hooks of one engine build.
 *
 * Compiled once per engine; NP2_ENGINE_SYM names the table (np2_engine_286 / np2_engine_386). It is the only
 * global symbol the partially linked engine object keeps (CMakeLists.txt), so everything referenced here
 * resolves to this engine's own emu.c, cfg.c and core.
 */
#include "compiler.h"
#include "cpucore.h"
#include "pccore.h"
#include "sound.h"
#include "mpu98ii.h"
#include "smpu98.h"
#include "np2emu.h"
#include "np2engine.h"
#include "np2port.h"

#ifndef NP2_ENGINE_SYM
#error "NP2_ENGINE_SYM must be defined by the build (np2_engine_286 / np2_engine_386)"
#endif

/* ---- drive activity (status bar LEDs) */

void toolwin_fddaccess(UINT8 drv) {
    np2port_note_fdd_access(drv);
}
void toolwin_hddaccess(UINT8 drv) {
    np2port_note_hdd_access(drv);
}

/* ---- Super MPU (S-MPU98) is not emulated: I/O reads float high, writes are ignored */

_SMPU98 smpu98;
REG8 IOINPCALL smpu98_i0(UINT port) {
    (void)port;
    return 0xff;
}
REG8 IOINPCALL smpu98_i2(UINT port) {
    (void)port;
    return 0xff;
}
void IOOUTCALL smpu98_o0(UINT port, REG8 dat) {
    (void)port;
    (void)dat;
}
void IOOUTCALL smpu98_o2(UINT port, REG8 dat) {
    (void)port;
    (void)dat;
}

/* ---- sound stream for audio.c */

static const int32_t* engine_pcm_lock(void) {
    return (const int32_t*)sound_pcmlock();
}
static void engine_pcm_unlock(const int32_t* pcm) {
    sound_pcmunlock((const SINT32*)pcm);
}

/* ---- developer hook (np2emu.h): reads the CPU state without locking, for the profiler and the console */

#if defined(CPUCORE_IA32)
extern int np2_idleskip_enable; /* np21w/i386c/ia32/idleskip.c */
#endif

static uint32_t engine_dbg(emu_dbg_t what, uint32_t arg) {
    switch (what) {
#if defined(CPUCORE_IA32)
        case EMU_DBG_GUEST_PC:
            return CPU_STAT_CS_BASE + CPU_PREV_EIP;
        case EMU_DBG_GUEST_CS:
            return CPU_CS | (CPU_STAT_PM ? 0x10000 : 0) | (CPU_STAT_VM86 ? 0x20000 : 0);
        case EMU_DBG_PEEK:
            if (arg < 0xa0000) return mem[arg];
            if (arg >= 0x100000 && arg < 0x100000 + CPU_EXTMEMSIZE && CPU_EXTMEMBASE) return CPU_EXTMEMBASE[arg];
            return 0xff;
        case EMU_DBG_IDLESKIP:
            if (arg <= 1) np2_idleskip_enable = (int)arg;
            return (uint32_t)np2_idleskip_enable;
#else
        case EMU_DBG_GUEST_PC:
            return CS_BASE + CPU_IP;
        case EMU_DBG_GUEST_CS:
            return CPU_CS;
        case EMU_DBG_PEEK:
            return arg < 0xa0000 ? mem[arg] : 0xff;
#endif
        default:
            return 0;
    }
}

/* ---- the table */

const np2_engine_t NP2_ENGINE_SYM = {
#if defined(CPUCORE_IA32)
    .id   = NP2_ENGINE_ID_386,
    .name = "IA-32 (PC-9821)",
#else
    .id   = NP2_ENGINE_ID_286,
    .name = "i286 (PC-9801)",
#endif
    .init              = emu_init,
    .resume            = emu_resume,
    .pause             = emu_pause,
    .is_running        = emu_is_running,
    .reset             = emu_reset,
    .fdd_insert        = emu_fdd_insert,
    .fdd_eject         = emu_fdd_eject,
    .fdd_path          = emu_fdd_path,
    .flush_disks       = emu_flush_disks,
    .hdd_set           = emu_hdd_set,
    .hdd_path          = emu_hdd_path,
    .cd_insert         = emu_cd_insert,
    .cd_eject          = emu_cd_eject,
    .cd_path           = emu_cd_path,
    .create_disk       = emu_create_disk,
    .state_save        = emu_state_save,
    .state_load        = emu_state_load,
    .state_exists      = emu_state_exists,
    .key               = emu_key,
    .release_all_keys  = emu_release_all_keys,
    .kana_locked       = emu_kana_locked,
    .get_stats         = emu_get_stats,
    .dump_text         = emu_dump_text,
    .describe          = emu_describe,
    .dbg               = engine_dbg,
    .cfg_items         = cfg_items,
    .cfg_find          = cfg_find,
    .cfg_get           = cfg_get,
    .cfg_set           = cfg_set,
    .cfg_value_label   = cfg_value_label,
    .cfg_load          = cfg_load,
    .cfg_save          = cfg_save,
    .cfg_defaults      = cfg_defaults,
    .cfg_apply_to_core = cfg_apply_to_core,
    .cfg_reset_pending = cfg_reset_pending,
    .cfg_restart_pending = cfg_restart_pending,
    .pcm_lock          = engine_pcm_lock,
    .pcm_unlock        = engine_pcm_unlock,
};
