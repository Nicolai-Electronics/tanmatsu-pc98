# Neko Project 21/W PC-98 emulator as an ESP-IDF component.
#
# The emulator core (np21w/, see np21w/LICENSES) is built twice, as two "engines" (see port/np2engine.h):
#   286: i286c CPU core, PC-9801 feature set          (configuration: port/compiler.h)
#   386: i386c (IA-32) CPU core, PC-9821 feature set  (configuration: port/compiler.h with NP2_ENGINE_386)
# Each engine (core + port/emu.c, port/cfg.c, port/engine.c) is compiled as an object library, partially
# linked into one relocatable object and all its symbols except the engine table (np2_engine_286/_386) are
# made local, so the two copies of the core cannot clash or call into each other. The shared platform layer
# (port/dispatch.c, video.c, audio.c, kbd.c, np2port.c, dosio.c) is the component library itself.

set(NP2_CORE_SRCS
    np21w/bios/bios09.c
    np21w/bios/bios0c.c
    np21w/bios/bios12.c
    np21w/bios/bios13.c
    np21w/bios/bios18.c
    np21w/bios/bios19.c
    np21w/bios/bios1a.c
    np21w/bios/bios1b.c
    np21w/bios/bios1c.c
    np21w/bios/bios1f.c
    np21w/bios/bios.c
    np21w/bios/sxsibios.c
    np21w/calendar.c
    np21w/cbus/amd98.c
    np21w/cbus/atapicmd.c
    np21w/cbus/board118.c
    np21w/cbus/board14.c
    np21w/cbus/board26k.c
    np21w/cbus/board86.c
    np21w/cbus/boardmo.c
    np21w/cbus/boardpx.c
    np21w/cbus/boardsb16.c
    np21w/cbus/boardso.c
    np21w/cbus/boardspb.c
    np21w/cbus/boardws.c
    np21w/cbus/boardx2.c
    np21w/cbus/cbuscore.c
    np21w/cbus/cbuspnp.c
    np21w/cbus/cs4231io.c
    np21w/cbus/ct1741io.c
    np21w/cbus/ct1745io.c
    np21w/cbus/gpibio.c
    np21w/cbus/ideio.c
    np21w/cbus/mpu98ii.c
    np21w/cbus/pc9861k.c
    np21w/cbus/pcm86io.c
    np21w/cbus/sasiio.c
    np21w/cbus/scsicmd.c
    np21w/cbus/scsiio.c
    np21w/cbus/smpu98.c
    np21w/codecnv/sjisucs2.c
    np21w/codecnv/tcswap16.c
    np21w/codecnv/ucs2utf8.c
    np21w/codecnv/utf8ucs2.c
    np21w/common/arc.c
    np21w/common/arcunzip.c
    np21w/common/bmpdata.c
    np21w/common/lstarray.c
    np21w/common/_memory.c
    np21w/common/milstr.c
    np21w/common/mimpidef.c
    np21w/common/parts.c
    np21w/common/profile.c
    np21w/common/rect.c
    np21w/common/resize.c
    np21w/common/strres.c
    np21w/common/textfile.c
    np21w/common/wavefile.c
    np21w/debugsub.c
    np21w/diskimage/cd/cdd_ccd.c
    np21w/diskimage/cd/cdd_cue.c
    np21w/diskimage/cd/cdd_iso.c
    np21w/diskimage/cd/cdd_mds.c
    np21w/diskimage/cd/cdd_nrg.c
    np21w/diskimage/cd/cdd_real.c
    np21w/diskimage/cddfile.c
    np21w/diskimage/fddfile.c
    np21w/diskimage/fd/fdd_bkdsk.c
    np21w/diskimage/fd/fdd_d88.c
    np21w/diskimage/fd/fdd_dcp.c
    np21w/diskimage/fd/fdd_nfd.c
    np21w/diskimage/fd/fdd_vfdd.c
    np21w/diskimage/fd/fdd_xdf.c
    np21w/diskimage/img_strres.c
    np21w/fdd/diskdrv.c
    np21w/fdd/fdd_mtr.c
    np21w/fdd/newdisk.c
    np21w/fdd/sxsi.c
    np21w/fdd/sxsicd.c
    np21w/fdd/sxsihdd.c
    np21w/fdd/sxsihdd_nvl.c
    np21w/font/font.c
    np21w/font/fontdata.c
    np21w/font/fontfm7.c
    np21w/font/fontmake.c
    np21w/font/fontpc88.c
    np21w/font/fontpc98.c
    np21w/font/fontv98.c
    np21w/font/fontx1.c
    np21w/font/fontx68k.c
    np21w/generic/cmjasts.c
    np21w/generic/cmndraw.c
    np21w/generic/dipswbmp.c
    np21w/generic/hostdrv.c
    np21w/generic/hostdrvs.c
    np21w/generic/keydisp.c
    np21w/generic/np2info.c
    np21w/generic/softkbd.c
    np21w/generic/unasm.c
    np21w/io/artic.c
    np21w/io/cgrom.c
    np21w/io/cpuio.c
    np21w/io/crtc.c
    np21w/io/dipsw.c
    np21w/io/dmac.c
    np21w/io/egc.c
    np21w/io/emsio.c
    np21w/io/epsonio.c
    np21w/io/fdc.c
    np21w/io/fdd320.c
    np21w/io/gdc.c
    np21w/io/gdc_pset.c
    np21w/io/gdc_sub.c
    np21w/io/iocore.c
    np21w/io/mouseif.c
    np21w/io/necio.c
    np21w/io/nmiio.c
    np21w/io/np2sysp.c
    np21w/io/pci/98graphbridge.c
    np21w/io/pci/cbusbridge.c
    np21w/io/pcidev.c
    np21w/io/pegc.c
    np21w/io/pic.c
    np21w/io/pit.c
    np21w/io/printif.c
    np21w/io/serial.c
    np21w/io/sysport.c
    np21w/io/upd4990.c
    np21w/keystat.c
    np21w/lio/gcircle.c
    np21w/lio/gcopy.c
    np21w/lio/gline.c
    np21w/lio/gpaint.c
    np21w/lio/gpset.c
    np21w/lio/gput1.c
    np21w/lio/groll.c
    np21w/lio/gscreen.c
    np21w/lio/lio.c
    np21w/mem/dmax86.c
    np21w/mem/memegc.c
    np21w/mem/memems.c
    np21w/mem/memepp.c
    np21w/mem/memtram.c
    np21w/mem/memvga.c
    np21w/mem/memvram.c
    np21w/nevent.c
    np21w/pccore.c
    np21w/sound/adpcmc.c
    np21w/sound/adpcmg.c
    np21w/sound/beepc.c
    np21w/sound/beepg.c
    np21w/sound/cs4231c.c
    np21w/sound/cs4231g.c
    np21w/sound/ct1741c.c
    np21w/sound/ct1741g.c
    np21w/sound/fmboard.c
    np21w/sound/getsnd/getsmix.c
    np21w/sound/getsnd/getsnd.c
    np21w/sound/getsnd/getwave.c
    np21w/sound/mamebsd/np2compatible.cpp
    np21w/sound/mamebsd/np2interop.cpp
    np21w/sound/mamebsd/ymfm_adpcm.cpp
    np21w/sound/mamebsd/ymfm_misc.cpp
    np21w/sound/mamebsd/ymfm_opl.cpp
    np21w/sound/mamebsd/ymfm_opm.cpp
    np21w/sound/mamebsd/ymfm_opn.cpp
    np21w/sound/mamebsd/ymfm_opq.cpp
    np21w/sound/mamebsd/ymfm_opz.cpp
    np21w/sound/mamebsd/ymfm_pcm.cpp
    np21w/sound/mamebsd/ymfm_ssg.cpp
    np21w/sound/opl3.c
    np21w/sound/oplgenc.c
    np21w/sound/oplgeng.c
    np21w/sound/opna.c
    np21w/sound/opngenc.c
    np21w/sound/opngeng.c
    np21w/sound/opntimer.c
    np21w/sound/pcm86c.c
    np21w/sound/pcm86g.c
    np21w/sound/pcmmix.c
    np21w/sound/psggenc.c
    np21w/sound/psggeng.c
    np21w/sound/rhythmc.c
    np21w/sound/s98.c
    np21w/sound/sndcsec.c
    np21w/sound/sound.c
    np21w/sound/soundrom.c
    np21w/sound/tms3631c.c
    np21w/sound/tms3631g.c
    np21w/sound/vermouth/midimod.c
    np21w/sound/vermouth/midinst.c
    np21w/sound/vermouth/midiout.c
    np21w/sound/vermouth/midtable.c
    np21w/sound/vermouth/midvoice.c
    np21w/sound/ymzadpcmc.c
    np21w/sound/ymzadpcmg.c
    np21w/statsave.c
    np21w/timing.c
    np21w/trap/inttrap.c
    np21w/trap/steptrap.c
    np21w/vram/dispsync.c
    np21w/vram/makegrex.c
    np21w/vram/makegrph.c
    np21w/vram/maketext.c
    np21w/vram/maketgrp.c
    np21w/vram/palettes.c
    np21w/vram/scrndraw.c
    np21w/vram/scrnsave.c
    np21w/vram/sdraw.c
    np21w/vram/sdrawq16.c
    np21w/vram/vram.c
    np21w/zlib/adler32.c
    np21w/zlib/crc32.c
    np21w/zlib/inffast.c
    np21w/zlib/inflate.c
    np21w/zlib/inftrees.c
    np21w/zlib/zutil.c
)

# i286c engine only
set(NP2_CORE_286_SRCS
    np21w/i286c/cpumem.c
    np21w/i286c/i286c_0f.c
    np21w/i286c/i286c_8x.c
    np21w/i286c/i286c.c
    np21w/i286c/i286c_ea.c
    np21w/i286c/i286c_f6.c
    np21w/i286c/i286c_fe.c
    np21w/i286c/i286c_mn.c
    np21w/i286c/i286c_rp.c
    np21w/i286c/i286c_sf.c
    np21w/i286c/v30patch.c
    np21w/mem/dmav30.c
)

# i386c engine only (IA-32 CPU with x87 FPU and MMX; SoftFloat 3 is mostly dropped by --gc-sections)
set(NP2_CORE_386_SRCS
    np21w/i386c/cpucore.c
    np21w/i386c/cpumem.c
    np21w/i386c/ia32/cpu.c
    np21w/i386c/ia32/fastexec.c
    np21w/i386c/ia32/cpu_io.c
    np21w/i386c/ia32/cpu_mem.c
    np21w/i386c/ia32/idleskip.c
    np21w/i386c/ia32/ctrlxfer.c
    np21w/i386c/ia32/debug.c
    np21w/i386c/ia32/exception.c
    np21w/i386c/ia32/groups.c
    np21w/i386c/ia32/ia32.c
    np21w/i386c/ia32/idiom.c
    np21w/i386c/ia32/inst_table.c
    np21w/i386c/ia32/instructions/bin_arith.c
    np21w/i386c/ia32/instructions/bit_byte.c
    np21w/i386c/ia32/instructions/ctrl_trans.c
    np21w/i386c/ia32/instructions/data_trans.c
    np21w/i386c/ia32/instructions/dec_arith.c
    np21w/i386c/ia32/instructions/flag_ctrl.c
    np21w/i386c/ia32/instructions/fpu.c
    np21w/i386c/ia32/instructions/fpu/fpdummy.c
    np21w/i386c/ia32/instructions/fpu/fpemul_softfloat3.cpp
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_add.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_div.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_eq.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_eq_signaling.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_isSignalingNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_le.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_le_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_lt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_lt_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_mul.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_rem.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_roundToInt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_sqrt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_sub.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_f128M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_f16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_f32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_f64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_i32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_i32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_i64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_i64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_ui32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_ui32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_ui64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80M_to_ui64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_add.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_div.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_eq.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_eq_signaling.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_isSignalingNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_le.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_le_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_lt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_lt_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_mul.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_rem.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_roundToInt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_sqrt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_sub.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_f128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_f16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_f32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_f64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_i16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_i32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_i32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_i64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_i64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_ui32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_ui32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_ui64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/extF80_to_ui64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_add.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_div.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_eq.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_eq_signaling.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_isSignalingNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_le.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_le_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_lt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_lt_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_mul.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_mulAdd.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_rem.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_roundToInt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_sqrt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_sub.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_extF80M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_f16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_f32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_f64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_i32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_i32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_i64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_i64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_ui32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_ui32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_ui64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128M_to_ui64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_add.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_div.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_eq.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_eq_signaling.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_isSignalingNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_le.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_le_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_lt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_lt_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_mul.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_mulAdd.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_rem.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_roundToInt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_sqrt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_sub.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_extF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_f16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_f32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_f64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_i32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_i32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_i64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_i64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_ui32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_ui32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_ui64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f128_to_ui64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_add.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_div.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_eq.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_eq_signaling.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_isSignalingNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_le.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_le_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_lt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_lt_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_mul.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_mulAdd.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_rem.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_roundToInt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_sqrt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_sub.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_extF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_extF80M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_f128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_f128M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_f32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_f64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_i32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_i32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_i64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_i64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_ui32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_ui32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_ui64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f16_to_ui64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_add.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_div.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_eq.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_eq_signaling.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_isSignalingNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_le.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_le_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_lt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_lt_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_mul.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_mulAdd.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_rem.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_roundToInt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_sqrt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_sub.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_extF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_extF80M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_f128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_f128M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_f16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_f64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_i32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_i32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_i64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_i64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_ui32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_ui32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_ui64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f32_to_ui64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_add.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_div.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_eq.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_eq_signaling.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_isSignalingNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_le.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_le_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_lt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_lt_quiet.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_mul.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_mulAdd.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_rem.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_roundToInt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_sqrt.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_sub.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_extF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_extF80M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_f128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_f128M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_f16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_f32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_i32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_i32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_i64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_i64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_ui32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_ui32_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_ui64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/f64_to_ui64_r_minMag.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i32_to_extF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i32_to_extF80M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i32_to_f128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i32_to_f128M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i32_to_f16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i32_to_f32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i32_to_f64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i64_to_extF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i64_to_extF80M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i64_to_f128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i64_to_f128M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i64_to_f16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i64_to_f32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/i64_to_f64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_add128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_add256M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_addMagsExtF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_addMagsF128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_addMagsF16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_addMagsF32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_addMagsF64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_approxRecip32_1.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_approxRecipSqrt32_1.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_approxRecipSqrt_1Ks.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_approxRecip_1Ks.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_commonNaNToExtF80UI.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_commonNaNToF128UI.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_commonNaNToF16UI.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_commonNaNToF32UI.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_commonNaNToF64UI.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_countLeadingZeros16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_countLeadingZeros32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_countLeadingZeros64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_countLeadingZeros8.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_eq128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_extF80UIToCommonNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_f128UIToCommonNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_f16UIToCommonNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_f32UIToCommonNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_f64UIToCommonNaN.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_le128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_lt128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_mul128By32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_mul128To256M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_mul64ByShifted32To128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_mul64To128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_mulAddF128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_mulAddF16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_mulAddF32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_mulAddF64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_normRoundPackToExtF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_normRoundPackToF128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_normRoundPackToF16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_normRoundPackToF32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_normRoundPackToF64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_normSubnormalExtF80Sig.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_normSubnormalF128Sig.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_normSubnormalF16Sig.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_normSubnormalF32Sig.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_normSubnormalF64Sig.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_propagateNaNExtF80UI.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_propagateNaNF128UI.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_propagateNaNF16UI.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_propagateNaNF32UI.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_propagateNaNF64UI.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_roundPackToExtF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_roundPackToF128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_roundPackToF16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_roundPackToF32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_roundPackToF64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_roundToI16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_roundToI32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_roundToI64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_roundToUI32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_roundToUI64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shiftRightJam128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shiftRightJam128Extra.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shiftRightJam256M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shiftRightJam32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shiftRightJam64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shiftRightJam64Extra.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shortShiftLeft128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shortShiftRight128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shortShiftRightJam128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shortShiftRightJam128Extra.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shortShiftRightJam64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_shortShiftRightJam64Extra.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_sub128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_sub256M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_subMagsExtF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_subMagsF128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_subMagsF16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_subMagsF32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/s_subMagsF64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/softfloat_raiseFlags.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/softfloat_state.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui32_to_extF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui32_to_extF80M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui32_to_f128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui32_to_f128M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui32_to_f16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui32_to_f32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui32_to_f64.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui64_to_extF80.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui64_to_extF80M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui64_to_f128.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui64_to_f128M.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui64_to_f16.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui64_to_f32.c
    np21w/i386c/ia32/instructions/fpu/softfloat3/ui64_to_f64.c
    np21w/i386c/ia32/instructions/logic_arith.c
    np21w/i386c/ia32/instructions/misc_inst.c
    np21w/i386c/ia32/instructions/mmx/3dnow.c
    np21w/i386c/ia32/instructions/mmx/mmx.c
    np21w/i386c/ia32/instructions/seg_reg.c
    np21w/i386c/ia32/instructions/shift_rotate.c
    np21w/i386c/ia32/instructions/sse/sse.c
    np21w/i386c/ia32/instructions/sse2/sse2.c
    np21w/i386c/ia32/instructions/sse3/sse3.c
    np21w/i386c/ia32/instructions/sse4/sse4_1.c
    np21w/i386c/ia32/instructions/sse4/sse4_2.c
    np21w/i386c/ia32/instructions/sse4a/sse4a.c
    np21w/i386c/ia32/instructions/ssse3/ssse3.c
    np21w/i386c/ia32/instructions/string_inst.c
    np21w/i386c/ia32/instructions/system_inst.c
    np21w/i386c/ia32/interface.c
    np21w/i386c/ia32/paging.c
    np21w/i386c/ia32/resolve.c
    np21w/i386c/ia32/segments.c
    np21w/i386c/ia32/task.c
)

# compiled into each engine
set(NP2_ENGINE_PORT_SRCS
    port/emu.c
    port/cfg.c
    port/engine.c
)

# shared by both engines (the component library)
set(NP2_SHARED_SRCS
    np21w/common/milstr.c # string helpers of the core used by dosio.c (each engine has a local copy too)
    port/dispatch.c
    port/dosio.c
    port/np2port.c
    port/video.c
    port/audio.c
    port/kbd.c
)

# include directories of the core, common to both engines (the CPU core directory is added per engine)
set(NP2_CORE_INCLUDE_DIRS
    "port"
    "np21w"
    "np21w/common"
    "np21w/mem"
    "np21w/io"
    "np21w/cbus"
    "np21w/vram"
    "np21w/sound"
    "np21w/sound/vermouth"
    "np21w/sound/getsnd"
    "np21w/generic"
    "np21w/zlib"
    "np21w/fdd"
    "np21w/bios"
    "np21w/font"
    "np21w/lio"
    "np21w/diskimage"
    "np21w/codecnv"
    "np21w/trap"
)

idf_component_register(
    SRCS ${NP2_SHARED_SRCS}
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS
        ${NP2_CORE_INCLUDE_DIRS}
    REQUIRES
        freertos
        esp_timer
        badge-bsp
        pax-gfx
    PRIV_REQUIRES
        esp_lcd
        esp_driver_ppa
        esp_driver_dma
        esp_driver_i2s
        esp_mm
        esp_pm
        log
)

# Core sources: original Windows code base, keep the build quiet and fast.
# The sources were converted from Shift-JIS to UTF-8; -fexec-charset keeps string literals in Shift-JIS
# (which is what the emulated PC-98 expects).
# ESP-IDF disables jump tables globally (-fno-jump-tables -fno-tree-switch-conversion); the emulator's
# switch-heavy code is much faster with them, and the core is never executed with the cache disabled.
set(NP2_CORE_FLAGS -O2 -w -fexec-charset=cp932 -fno-strict-aliasing -fjump-tables -ftree-switch-conversion
    -Wno-error=implicit-function-declaration -Wno-error=int-conversion -Wno-error=incompatible-pointer-types)
set(NP2_ALL_CORE_SRCS ${NP2_CORE_SRCS} ${NP2_CORE_286_SRCS} ${NP2_CORE_386_SRCS})
list(TRANSFORM NP2_ALL_CORE_SRCS PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/")
set_source_files_properties(${NP2_ALL_CORE_SRCS} PROPERTIES COMPILE_OPTIONS "${NP2_CORE_FLAGS}")
set_source_files_properties(port/dosio.c port/np2port.c PROPERTIES COMPILE_OPTIONS "-O2;-w")
# The fast-path interpreter is one 100 KB function; the L1 instruction cache is 16 KB. -Os makes it 13 % smaller
# and the game measurably faster (about 1.5 %) than -O2.
set(NP2_FX_FLAGS ${NP2_CORE_FLAGS})
list(REMOVE_ITEM NP2_FX_FLAGS -O2)
list(APPEND NP2_FX_FLAGS -Os)
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/np21w/i386c/ia32/fastexec.c PROPERTIES COMPILE_OPTIONS "${NP2_FX_FLAGS}")

target_compile_options(${COMPONENT_LIB} PRIVATE -include compiler.h)

# ------------------------------------------------------------------------------------------------
# Engines
# ------------------------------------------------------------------------------------------------

idf_build_get_property(np2_config_dir CONFIG_DIR)
set(np2_req_libs)
foreach(req freertos esp_timer log badgeteam__badge-bsp robotman2412__pax-gfx esp_hw_support)
    idf_component_get_property(lib ${req} COMPONENT_LIB)
    list(APPEND np2_req_libs ${lib})
endforeach()

# np2_add_engine(<name> SOURCES ... INCLUDE_DIRS ... DEFINES ... HOT_TEXT <patterns> HOT_BSS <patterns>)
#   HOT_TEXT: object file patterns (relative to this directory, without .obj) whose code and constant data go
#             to internal RAM (ESP-IDF .iram1 / .dram1 sections): the CPU interpreter misses the small
#             instruction cache constantly, and a miss to flash/PSRAM costs many cycles.
#   HOT_BSS:  object file patterns whose zero-initialised data stays in internal RAM; all other .bss of the
#             engine (guest memory, VRAM, disk and sound buffers: several MB) goes to PSRAM (.ext_ram.bss).
function(np2_add_engine name)
    cmake_parse_arguments(E "" "" "SOURCES;INCLUDE_DIRS;DEFINES;HOT_TEXT;HOT_BSS" ${ARGN})
    set(objlib np2e_${name})
    add_library(${objlib} OBJECT ${E_SOURCES})
    target_include_directories(${objlib} PRIVATE ${E_INCLUDE_DIRS} ${NP2_CORE_INCLUDE_DIRS} include ${np2_config_dir})
    target_link_libraries(${objlib} PRIVATE ${np2_req_libs})
    target_compile_definitions(${objlib} PRIVATE NP2_ENGINE_SYM=np2_engine_${name} ${E_DEFINES})
    target_compile_options(${objlib} PRIVATE -include compiler.h $<$<COMPILE_LANGUAGE:CXX>:-std=gnu++17 -fpermissive>)

    # linker script for the partial link: only regroups sections, ESP-IDF places them by name
    set(hot_text "")
    set(hot_rodata "")
    set(hot_bss "")
    foreach(p ${E_HOT_TEXT})
        string(APPEND hot_text "        *${objlib}.dir/*${p}.obj(.text .text.* .literal .literal.*)\n")
        string(APPEND hot_rodata "        *${objlib}.dir/*${p}.obj(.rodata .rodata.* .srodata .srodata.*)\n")
    endforeach()
    foreach(p ${E_HOT_BSS})
        string(APPEND hot_bss "        *${objlib}.dir/*${p}.obj(.bss .bss.* .sbss .sbss.* COMMON)\n")
    endforeach()
    set(ldscript ${CMAKE_CURRENT_BINARY_DIR}/np2e_${name}.ld)
    file(WRITE ${ldscript}
        "/* generated by components/np2/CMakeLists.txt: partial link of the ${name} engine */\n"
        "SECTIONS\n{\n"
        "    .iram1.np2e_${name} : {\n${hot_text}    }\n"
        "    .dram1.np2e_${name} : {\n${hot_rodata}    }\n"
        "    .bss.np2e_${name} : {\n${hot_bss}    }\n"
        "    .ext_ram.bss.np2e_${name} : {\n        *(.bss .bss.* .sbss .sbss.* COMMON)\n    }\n"
        "}\n")

    set(raw ${CMAKE_CURRENT_BINARY_DIR}/np2e_${name}_raw.o)
    set(obj ${CMAKE_CURRENT_BINARY_DIR}/np2e_${name}.o)
    set(lib ${CMAKE_CURRENT_BINARY_DIR}/libnp2e_${name}.a)
    add_custom_command(
        OUTPUT ${lib}
        COMMAND ${CMAKE_C_COMPILER} -r -nostdlib -Wl,--force-group-allocation -Wl,-T,${ldscript} -o ${raw} $<TARGET_OBJECTS:${objlib}>
        COMMAND ${CMAKE_OBJCOPY} --keep-global-symbol=np2_engine_${name} ${raw} ${obj}
        COMMAND ${CMAKE_COMMAND} -E rm -f ${lib}
        COMMAND ${CMAKE_AR} rcs ${lib} ${obj}
        DEPENDS $<TARGET_OBJECTS:${objlib}> ${ldscript}
        COMMAND_EXPAND_LISTS
        VERBATIM
        COMMENT "Linking the np2 ${name} engine")
    add_custom_target(np2e_${name}_lib DEPENDS ${lib})
    add_library(np2e_${name}_imported STATIC IMPORTED GLOBAL)
    set_target_properties(np2e_${name}_imported PROPERTIES IMPORTED_LOCATION ${lib})
    add_dependencies(np2e_${name}_imported np2e_${name}_lib)
    # the engine calls the shared platform layer and the dispatcher calls the engine: a link cycle
    target_link_libraries(np2e_${name}_imported INTERFACE ${COMPONENT_LIB})
    target_link_libraries(${COMPONENT_LIB} INTERFACE np2e_${name}_imported)
    add_dependencies(${COMPONENT_LIB} np2e_${name}_lib)
endfunction()

np2_add_engine(286
    SOURCES ${NP2_CORE_SRCS} ${NP2_CORE_286_SRCS} ${NP2_ENGINE_PORT_SRCS}
    INCLUDE_DIRS "np21w/i286c"
    HOT_TEXT np21w/i286c/* np21w/nevent.c np21w/io/pic.c
    HOT_BSS np21w/i286c/i286c.c np21w/i286c/i286c_ea.c np21w/i286c/v30patch.c np21w/nevent.c port/*
)

np2_add_engine(386
    SOURCES ${NP2_CORE_SRCS} ${NP2_CORE_386_SRCS} ${NP2_ENGINE_PORT_SRCS}
    INCLUDE_DIRS "np21w/i386c" "np21w/i386c/ia32" "np21w/i386c/ia32/instructions"
    DEFINES NP2_ENGINE_386 NP2_PROF_INSTS
    HOT_BSS port/* np21w/i386c/ia32/cpu.c np21w/i386c/ia32/ia32.c np21w/i386c/ia32/cpu_mem.c
            np21w/i386c/ia32/paging.c np21w/i386c/ia32/idiom.c np21w/i386c/ia32/fastexec.c np21w/nevent.c
)
