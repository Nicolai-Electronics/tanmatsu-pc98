# hostsim - the 386 engine as a deterministic host program

`hostsim` is the IA-32 engine of the PC-98 emulator (`components/np2`, Neko Project 21/W core with the
`np21w/i386c` interpreter) compiled natively for a Linux PC. It has no display, no sound output and no
clock: the emulated machine is driven one frame at a time and everything it does depends only on the
command line. Two runs with the same arguments print the same bytes.

It exists to change the interpreter safely:

- compare an optimised interpreter with the original, frame by frame (state hashes) and instruction by
  instruction (trace mode);
- measure what the guest executes: instructions per frame and per display page flip, CPU mode shares,
  opcode histogram;
- look at the screen of any frame (PPM screenshots) and jump to a point of interest (save states).

The core sources are compiled straight from `components/np2`, with the device's source lists, include
directories and `NP2_CORE_FLAGS` read from `components/np2/CMakeLists.txt`, the device's `port/compiler.h`
and `-DNP2_ENGINE_386`. The machine is configured by the device's own settings table (`port/cfg.c`) with
its defaults: i486DX, 2.4576 MHz x3, 640 KB + 7 MB, PC-9801-86 sound board, 22050 Hz, no floppies, the
image given with `--hdd` on IDE unit 1, no BIOS ROM or font files.

## Build

    make -C tools/hostsim -j$(nproc)

Needs `gcc`/`g++` with working `-m32` (32-bit glibc and libstdc++), `make`, `awk`. Nothing else: no CMake,
no ESP-IDF. Objects and the binary go to the directory `O` (default
`/tmp/claude-1000/s/353265190846/scratchpad/hostsim/build`), never into the source tree.

| make variable | meaning |
| --- | --- |
| `O=<dir>` | build directory; the binary is `<dir>/hostsim` |
| `NP2=<dir>` | core to compile: another copy of `components/np2` (a backup, a work tree). Default: `../../components/np2` |
| `OPT=-O1` | replaces the `-O2` of `NP2_CORE_FLAGS` (debugging; `-O0` does not link: SoftFloat relies on its `inline` functions being inlined) |
| `EXTRA_CFLAGS=`, `EXTRA_LDFLAGS=` | appended to the compiler / linker flags |
| `make info` | prints the core directory, the flags and the number of sources |
| `make clean` | removes the build products in `O` |

A reference binary of an unchanged core is built from a copy of the sources:

    cp -a components/np2 /some/dir/np2_ref
    make -C tools/hostsim -j$(nproc) NP2=/some/dir/np2_ref O=/some/dir/build_ref

Compiler flags: `-m32 -msse2 -mfpmath=sse` (ILP32 and IEEE double arithmetic like the RV32 target),
`-std=gnu23` / `-std=gnu++17 -fpermissive -fno-exceptions`, `NP2_CORE_FLAGS`, `-DNP2_ENGINE_386
-DNP2_HOSTSIM -DNP2_PROF_INSTS`.

## Running

    hostsim --hdd <image> [options]

| option | |
| --- | --- |
| `--hdd <image>` | hard disk image for IDE unit 1. The format is chosen by the file name extension, as in the core (`.hdi`, `.nhd`, `.thd`, `.vhd`, ...). The file is read once and never written (see "The disk") |
| `--frames <N>` | number of frames to emulate in this run (default 600) |
| `--keys <script>` | key script, see below |
| `--multiple <M>` | CPU clock multiplier, 1..`CPU_MULTIPLE_MAX` (default: the device default, 3) |
| `--set <key>=<value>` | any setting of the device's settings table (`ia32_cpu`, `ia32_extmem`, `sound_board`, `rate`, ...), validated like on the device |
| `--list-settings` | print the settings table with current values, defaults and allowed values, then exit |
| `--hash-every <K>` | print a state hash line whenever the frame number is a multiple of K, and at the end |
| `--stats-every <K>` | print a statistics line for the frames since the previous one, at multiples of K and at the end |
| `--shot <frame>:<file.ppm>` | write the screen as it is shown at that frame; may be repeated |
| `--text <frame>` | print the 80x25 text screen at that frame as ASCII (kanji and attributes are not shown); may be repeated |
| `--save-state <frame>:<file>` | save the machine state at that frame; may be repeated |
| `--load-state <file>` | start from a state written by `--save-state` (same `--hdd` image) |
| `--ophist <file>` | write an opcode histogram of the instructions executed in this run |
| `--trace-every <N>` | trace mode: print the running register hash every N instructions |
| `--trace-dump <from>:<to>` | trace mode: print one line per instruction with from <= index < to |
| `--trace-flags-mask <hex>` | EFLAGS bits that take part in the trace hash and dump (default `ffffffff`) |
| `--wav <file>` | write the sound output as 16-bit stereo WAV |
| `--no-draw` | do not render the screen (`pccore_exec(FALSE)`); faster, `--shot` is not possible |
| `--no-audio` | do not pull the sound stream |
| `--quiet` | no informational output on stderr |
| `--verbose` | show the informational log messages of the port code; twice: debug messages |

`stdout` carries only reproducible output: `frame=`, `stats`, `trace`, `T` and `text` lines. Informational
messages and the host timing (frames per second of wall time) go to `stderr`.

### Frame numbers

"Frame n" is the moment at which n frames have been emulated since power-on. Hash lines, statistics,
screenshots, text dumps and save states of frame n describe that moment. A key event of frame n is
delivered at that moment, before the next frame is emulated (the way `port/emu.c` drains its key queue at
the start of a frame). A state saved at frame n and loaded with `--load-state` continues at frame n with
the same frame numbers, instruction counts and page flip counts as the run it was saved from.

One frame is one call of `pccore_exec()`, i.e. one display frame of the emulated machine (56.4 Hz).

### Output lines

    frame=5400 insts=105886472 flips=229 hash=8ed71edc

`insts`: instructions executed since power-on (the counter `np2prof_insts`, one per iteration of the
interpreter loop `exec_allstep()`). `flips`: display page switches since power-on (`np2prof_flips`, writes
to I/O port 0xA4 that change the displayed page; a game that double-buffers flips once per game frame).
`hash`: CRC-32 over

- the CPU: general registers, EIP, EFLAGS, segment registers with their descriptor caches, LDTR, TR, GDTR,
  IDTR, CR0-CR4, debug and test registers, MSRs, x87 state, the mode flags, and the CPU's position in
  emulated time (clock counters, time stamp counter);
- memory: the core's first-megabyte array `mem[]` (conventional memory, text VRAM, both graphics pages with
  all planes, the ROM area, HMA, font and ITF ROM), the PEGC VRAM and all extended memory.

Host pointers and padding are left out. Device state outside the CPU and memory (palette, timers, sound
chips, disk position) is not hashed directly; a difference there shows up as soon as it reaches the CPU or
memory.

    stats frame=6000 insts=13490252 steps=13495331 flips=251 real=0.000% v86=94.842% prot=5.158%

Values for the frames since the previous `stats` line (or since the start of the run). `steps` counts
instruction boundaries (calls of `HOSTSIM_STEP()`); it is slightly larger than `insts` because it also
counts instructions executed by the single-step path `exec_1step()` (used while a DMA transfer is running
or the trap flag is set). The percentages are the share of instruction boundaries in real mode, virtual
8086 mode and protected mode.

### Key scripts

One event per line, `#` starts a comment:

    <frame> down <hex PC-98 key code>
    <frame> up   <hex PC-98 key code>
    <frame> tap  <hex PC-98 key code> [<frames held>]      # down, then up after that many frames (default 6)

A frame number may be written `+N`: N frames after the previous line. Key codes are PC-98 keyboard codes:
`1C` Return, `00` Esc, `34` Space, `29` Z, `2A` X, `3A` up, `3B` left, `3C` right, `3D` down. Events are
passed to the core like `port/emu.c` does (`keystat_senddata()`; a release is only sent for a key that is
down). With `--load-state`, events before the loaded frame are skipped.

`th04_stage1.keys` boots "Touhou 4: Lotus Land Story" (English patched HDI) with the default machine and
plays the first minute of stage 1: Return on the title menu (frame 3920), Return on the character select
(4300), Return on the shot type select (4500), then Z held from frame 5340 with small left/right movements
until frame 9040. Stage 1 starts at frame 5324 (first page flip of the stage's game loop). The frame
numbers only fit the default clock multiplier.

### Screenshots

`--shot` writes what the core's own screen renderer (`scrndraw`) produced for that frame, 640x400 pixels,
converted from the RGB565 surface the device uses. Convert to PNG with

    tools/hostsim/ppm2png.py shot.ppm                 # writes shot.png
    tools/hostsim/ppm2png.py [--scale 2] a.ppm out.png

(Python standard library only.)

### The disk

The image file is copied into memory at start; the emulated disk is that copy. The file is never opened
for writing, every run starts from the same disk contents, and several runs can use one image at the same
time. What the guest writes (Lotus Land Story writes its score/configuration file while starting) is lost
at exit, except that `--save-state` stores the changed disk blocks in the state file and `--load-state`
puts them back.

### Save states

A state file is the core's own `statsave` file followed by a block of harness data: frame number,
instruction and flip counters, the keys that are held, and the disk blocks that differ from the image.
Loading a state and continuing reproduces the hashes of the uninterrupted run exactly.

- State files belong to one build of the core. A core whose saved structures differ (new or reordered
  fields in the CPU state, for example) cannot load them; start such a comparison from power-on instead.
- They are not interchangeable with the device's save states: 64-bit members are aligned differently on
  i386 and RV32, and the harness block is not known to the device.
- The sound output after `--load-state` is not sample-identical to the uninterrupted run (the fill level of
  the stream buffer and the phase of the generators are not part of the core's state file). Nothing the
  guest can observe is affected.

## Workflows

### Compare two builds

Build the reference and the candidate into two directories and run both with the same arguments:

    make -C tools/hostsim -j NP2=/some/dir/np2_ref O=/some/dir/build_ref
    make -C tools/hostsim -j                       O=/some/dir/build_new

    ARGS="--hdd game.hdi --keys tools/hostsim/th04_stage1.keys --frames 9000 --hash-every 50 --quiet"
    /some/dir/build_ref/hostsim $ARGS > ref.txt
    /some/dir/build_new/hostsim $ARGS > new.txt
    cmp ref.txt new.txt && echo identical

Identical output means: after every 50th frame both builds had the same CPU state, the same memory
contents, the same instruction count and the same number of page flips. The first differing line gives the
frame range in which the builds part; `--hash-every 1` narrows it to one frame.

The hash includes the CPU's clock counters. An interpreter that charges a different number of clock cycles
for an instruction therefore differs from the first frame on, even if it computes the same results (the
guest runs a different number of instructions per frame). That is intended: with identical cycle counts the
optimised interpreter is a drop-in replacement, and everything else can be compared exactly.

If one of the two cores has no instruction counter (`np2prof_insts`) or flip counter, its `insts=`/`flips=`
fields are 0; compare the frame and hash fields only:

    diff <(cut -d' ' -f1,4 ref.txt) <(cut -d' ' -f1,4 new.txt)

### Find the first diverging instruction (trace mode)

In trace mode the harness folds CS, EIP, EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI, EFLAGS, DS, ES, SS, FS and
GS into a running 64-bit hash at every instruction boundary:

    hostsim ... --trace-every 1000000
    trace n=104000000 hash=c1a36becdba71d2b        # hash over the boundaries 0 .. n-1
    ...
    trace end n=111876170 hash=398d91b64ae85e67

    hostsim ... --trace-dump 104000000:104000003
    T 104000000 1ad8:0000177e eax=0000ff06 ecx=00000000 edx=00000010 ebx=00003ed0 esp=00000ff4 ebp=00000ffc esi=00125892 edi=00140015 efl=00027202 ds=315d es=a800 ss=3d39 fs=8b7c gs=b000 v86 803c007436803c01
    T 104000001 1ad8:00001781 ...

A `T` line shows the state before the instruction with that index is executed: index, CS:EIP, registers,
EFLAGS, segment registers, CPU mode (`real`, `v86`, `prot16`, `prot32`) and the next 8 code bytes (`??`
where the code is not mapped). The index counts instruction boundaries since power-on (`steps`).

`first_divergence.py` does the search:

    tools/hostsim/first_divergence.py /some/dir/build_ref/hostsim /some/dir/build_new/hostsim -- \
        --hdd game.hdi --keys tools/hostsim/th04_stage1.keys --frames 9000

It runs both binaries with `--trace-every` (default 1000000, `--every N` to change), stops them at the
first differing hash, runs them again with `--trace-dump` for that bracket and prints the last identical
instruction lines and the first pair that differs:

    register trace differs between instruction 32000000 and 33000000
      same  T 32961805 1029:00002ea3 eax=00000000 ... v86 86e032c0ab0aed74
      A     T 32961806 1029:00002ea5 eax=00000000 ...
      B     T 32961806 1029:00002ea5 eax=00000001 ...
    first difference before instruction 32961806 (differs: eax)
    -> instruction 32961805 at 1029:00002ea3, or an interrupt/exception taken after it, behaved differently

Notes:

- The running hash never forgets: once the registers differed at one boundary, all later trace lines
  differ, even if the state converges again. State hashes (`--hash-every`) show whether a difference
  lasts.
- The trace sees registers and flags. A wrong value written to memory or to an I/O port appears in the
  trace when it is read back or changes a branch; `--hash-every 1` shows the frame in which memory starts
  to differ.
- Flags that an instruction leaves undefined (for example AF after a shift) are compared as well. If the
  optimised interpreter deliberately computes them differently, mask them out on both sides with
  `--trace-flags-mask` (for example `fffff7ef` ignores AF and OF).
- Trace hashes of two runs are comparable when both start at the same point: both from power-on, or both
  from the same state file. The index of an instruction is the same in both cases.
- Trace mode, the opcode histogram and the mode statistics are switched on at run time. They do not change
  what is emulated: the hashes of a run are the same with and without them.

### Opcode histogram

    hostsim --hdd game.hdi --keys tools/hostsim/th04_stage1.keys --load-state th04_stage1.sav \
            --frames 3000 --ophist ophist.txt

The file has four sections, each sorted by count with a percentage and (for the first two) a cumulative
percentage:

1. by CPU mode (`real`, `v86`, `prot16`, `prot32`), operand size prefix, address size prefix, REP prefix,
   opcode (first byte, second byte of `0F` opcodes), operand form (`reg`: ModRM with mod = 3, `mem`: memory
   operand, `-`: no ModRM byte) and the `/reg` field of group opcodes (80 81 82 83 8F C0 C1 C6 C7 D0-D3
   D8-DF F6 F7 FE FF, 0F 00, 0F 01, 0F BA, ...);
2. the same without mode and prefixes: one row per opcode and operand form;
3. prefix bytes and number of prefix bytes per instruction;
4. memory operands by addressing form (16-bit and 32-bit ModRM encodings).

A REP string instruction is one instruction, whatever its repeat count; its iterations are summed in the
last column and in the header. The interpreter leaves a REP instruction when its time slice ends and
enters it again later; that is not counted as a new instruction (the header says how often it happened).

The instruction bytes are read by a decoder in the harness that walks the guest's page tables itself, so
taking the histogram does not touch the TLB, the accessed bits or anything else in the emulated machine.

### Statistics for a game

    hostsim --hdd game.hdi --keys tools/hostsim/th04_stage1.keys --load-state th04_stage1.sav \
            --frames 3000 --stats-every 500

`insts / flips` of a line is the number of guest instructions per game frame, `flips / K` the game's frame
rate relative to the display's 56.4 Hz.

## How determinism is achieved

- Time: the only clock is the frame counter. `GETTICK()` returns `frame * 10000 / 564` ms; the calendar
  (`timemng_gettime()`, read by the emulated RTC) starts at 1995-01-01 12:00:00 and advances with the frame
  counter. Nothing reads the host's clock except the speed summary on stderr.
- One thread: the screen conversion worker (`NP2_ASYNC_SDRAW`) and deferred sound rendering (`SOUND_DEFER`)
  are compiled in as on the device, but the host port answers "no worker" and sets `np2port_sound_defer`
  to 0, so the core takes its synchronous paths.
- Memory: `malloc`/`realloc` (linker `--wrap`) and C++ `operator new` return zeroed memory. The run is
  clean under `valgrind` (no use of uninitialised values).
- Files: the disk lives in memory (see above); its time stamp is constant; the core's search directory
  for ROM and font files does not exist; no configuration file is read.
- Sound: the stream is pulled at exactly the rate of emulated time (`rate / 56.4` samples per frame in
  chunks of the device's size), which is a device running at 100% speed.

Checked with repeated runs, with and without address space randomisation, with a different environment and
working directory, and with `--no-draw` / `--no-audio` (which do not change the hashes).

## The hook in the interpreter

The harness needs two lines in the core, both in `np21w/i386c/ia32/cpu.c` and both inside
`#if defined(NP2_HOSTSIM)` (the device build does not define it):

    exec_1step():    HOSTSIM_STEP();     first statement
    exec_allstep():  HOSTSIM_STEP();     top of the instruction loop, after the np2prof_insts counter

`HOSTSIM_STEP()` is defined in `tools/hostsim/hostsim_hooks.h`, which the host build force-includes into
every file. It increments the boundary counter and calls `hostsim_step()` when trace mode, the histogram
or the mode statistics are enabled.

Contract for an interpreter that is to be compared:

- `HOSTSIM_STEP()` runs exactly once before each instruction is fetched, also when a REP string
  instruction that ran out of clock is entered again and when an instruction is restarted after a fault.
- At that point the architectural state in `i386core` is current: `CPU_EIP`, the general registers, the
  segment registers and their descriptor caches, `CPU_EFLAG`/`CPU_OV`. An interpreter that caches EIP or
  registers in locals, or evaluates flags lazily, must write them back before the hook when
  `hostsim_step_flags` is non-zero (it may skip that when it is zero: then only the counter is needed).
- `np2prof_insts` keeps counting one per instruction of the main loop.

## Differences from the device

- The host port (`host_port.c`, `host_vfs.c`) replaces `port/np2port.c`, `video.c`, `audio.c`, `kbd.c`,
  `engine.c`, `dispatch.c` and `emu.c`. `port/cfg.c` and `port/dosio.c` are the device's files, compiled
  with stub ESP-IDF headers (`stubs/`).
- `CopyMemory()` is `memmove()` on the host (it is `memcpy()` in `port/compiler.h`): `sound/sound.c`
  `streamnext()` copies overlapping ranges, which glibc does not define.
- Structure layout: i386 aligns 64-bit members to 4 bytes, RV32 to 8. This does not change what the
  emulated machine does, only the layout of save state files.
- The frame loop always runs at 100% emulated speed with no frame skip and no host load; behaviour that
  depends on the device being too slow (audio underruns, skipped frames) does not exist here.
- Host speed says little about device speed: the ratio between instructions differs between x86 and
  RV32. Instruction counts, cycle counts and the opcode histogram carry over exactly.

## Files

| file | |
| --- | --- |
| `Makefile` | host build |
| `hostsim.c` | command line, frame loop, state hash, key script, screenshots, save states |
| `host_port.c` | platform layer of the core: time, screen surface, sound stream, stubs |
| `host_vfs.c` | the in-memory disk |
| `hooks.c` | instruction boundary hook: trace hash and dump, opcode histogram, mode counters |
| `hostsim_hooks.h`, `hostsim_pre.h` | force-included into the core for the host build |
| `hostsim.h` | interfaces between the harness files |
| `stubs/` | minimal ESP-IDF / FreeRTOS headers for `port/cfg.c` |
| `ppm2png.py` | screenshot converter |
| `first_divergence.py` | finds the first diverging instruction of two builds |
| `th04_stage1.keys` | key script: Lotus Land Story from power-on into stage 1 |
