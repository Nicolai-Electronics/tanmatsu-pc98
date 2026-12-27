# fuzz - random differential fuzzer for fastexec.c (independent check)

Checks the fast interpreter path (`components/np2/np21w/i386c/ia32/fastexec.c`) against the generic np21w
IA-32 interpreter, instruction by instruction and slice by slice, from real machine states.

Files (all in `tools/hostsim/fuzz/`, nothing else in the work tree is modified):

| file      | what |
|-----------|------|
| `fuzz.c`  | the fuzzer; takes the place of `fastfuzz.c` in the link (same entry `hostsim_fastfuzz()`) |
| `Makefile`| builds hostsim with `fuzz.c` into `build-fuzz/fuzz` (reuses the hostsim Makefile and its source lists) |
| `run.sh`  | one fuzz process: `run.sh <tag> <v86|real> <seed> <count> [ENV=value ...]`, report in `fz/<tag>.txt` |
| `cov.py`  | verified opcode coverage of a set of reports against the dispatch tables of `fastexec.c` |

Work directory for reports and private copies: `/tmp/claude-1000/s/353265190846/scratchpad/fastwork/fz/`
(`th04_stage1.sav` = copy of the stage 1 state; `np2-plant/` = core copy with planted bugs, built into
`build-fuzz-plant/`; `np2-fix/` = core copy with the fix for finding 1, built into `build-fuzz-fix/`).

## Build

    make -C tools/hostsim/fuzz -j12                                  # work tree core -> build-fuzz/fuzz
    make -C tools/hostsim/fuzz -j12 O=<abs dir> NP2=<abs np2 copy>    # another core (planted bug, fix)

## Run

    R=tools/hostsim/fuzz/run.sh
    $R v1 v86  1 1000000                      # V86 + paging: stage 1 state (--load-state fz/th04_stage1.sav --frames 2)
    $R r1 real 1 1000000                      # real mode: power-on boot, --multiple 16 --frames 360 (before EMM386)
    $R gg real 1 100000 FUZZ_MODE=gg          # self test: generic against generic, must report 0 differences
    $R one real 304 1 FUZZ_ONE=105 FUZZ_EXTRA=4 FUZZ_KIND=40,50,10 FUZZ_TRACE=1   # reproduce one test, verbosely
    python3 tools/hostsim/fuzz/cov.py components/np2/np21w/i386c/ia32/fastexec.c fz/b3_*.txt

A test is identified by (machine state, seed, index) AND the generator settings: to reproduce a test pass the
same `FUZZ_KIND`, `FUZZ_VRAM` and `FUZZ_EXTRA` the run had (they change what the generator draws).
The disk image is only read (hostsim loads it into memory). `GLIBC_TUNABLES=glibc.pthread.rseq=0` is set by run.sh.

Environment:

| variable | meaning |
|----------|---------|
| `FUZZ_MODE=fast\|gg` | gg: side B is the generic interpreter too |
| `FUZZ_START=n`, `FUZZ_ONE=n` | first index; run one index verbosely (report appended to the file) |
| `FUZZ_KIND=s,q,l` | percentages single / sequence / loop tests (default 70,20,10) |
| `FUZZ_VRAM=p` | p % of the tests put DS/ES (rarely SS) on VRAM / text RAM segments, GRCG/EGC state random in 60 % |
| `FUZZ_EXTRA=bits` | 1: `fastexec_force_bail[]` random in 4 % of the tests; 2: V86 mode WITHOUT paging made from the real-mode machine (change_pm/change_vm); 4: real mode with a CS descriptor-cache base just below 4 GB (finding 1) |
| `FUZZ_BUDGET=n` | clock budget of slice tests (minimising) |
| `FUZZ_TRACE=1` | with FUZZ_ONE: instruction list of the generic interpreter |
| `FUZZ_NOEVENT=1` | no paging / A20 events |
| `FUZZ_ALARM=s` | seconds without progress before a test counts as a host hang (default 60) |
| `FUZZ_ZLOG=1` | log verified single instructions that charge 0 clocks (other than NOP, LES, LDS, LFS, LGS) |
| `FUZZ_MAXREP=n` | detailed reports per signature (default 2) |
| `FUZZ_OUT=file` | report file (set by run.sh) |

## How it works

* Whole-process dirty-page tracking: every writable private mapping of the process (emulator .data/.bss, heap,
  extended memory, disk image, libc data; 28 MB) is copied once and write protected; a write faults, the SIGSEGV
  handler records the page and unprotects it. So every test starts from the pristine machine, the set of pages a
  test changed is known exactly, and compare/restore cost a few dozen pages.
* One test = pristine -> deterministic set-up (seed, index) -> S0, then
  A: generic interpreter only (`np2_fastexec_enable = 0`, `ia32()` until the clock budget is used up);
  B: pristine, the same set-up again, then
  - single tests (budget 1): `fastexec_test_step()`. Return 0: every byte must be what it was at S0
    ("BAIL-CHANGED" otherwise), then the generic interpreter executes the instruction. Return 1: done.
    (An instruction that costs 0 clocks is rerun as a slice.)
  - sequence / loop tests: `ia32()` with the fast path on = the real `exec_allstep()` integration with idle skip.
  Then all pages dirtied by A or B are compared byte by byte ("MISMATCH"): CPU registers, descriptor caches,
  flags, EIP, PREV_EIP, CPU_REMCLOCK, guest RAM, extended memory, VRAM planes and dirty flags, GRCG/EGC/GDC
  state, np21w's TLB, idle-skip state and counters, instruction counters, I/O hash ... everything.
* Not compared (exclusion list `fuzz_excl[]`): `fx_*`, `fastexec_stat_*`, `np2_fastexec_enable`, the code-fetch
  cache `cpu_cf_lin/cpu_cf_bias`, `exec_1step_jmpbuf`; `cpu_inst` (prefix state of the last generic instruction);
  `d_pad` of the six descriptor caches and their copies in `exception_trace` (the generic `load_segreg()` copies
  an uninitialised stack word there); the x87 state (the generic x87 code leaves uninitialised padding; the
  fast path has no x87). Tests in which the generic run ends in a CPU panic -> machine reset are skipped.
* Set-up: random registers (interesting values, upper halves), SP incl. 0..7, 0xFFF8.., page ends; segments
  (scratch RAM, VRAM A800/B000/B800/E000, text RAM, ROM, FFFF/FFF0 = 1 MB line, page-straddling bases, low
  memory), flags incl. DF/IF/OV encodings, IOPL (V86), IP incl. page ends, 0xFFE8.., 0..15; real mode: A20 line
  toggled in 12 %; the instruction: 0-5 prefixes, opcode weighted to the supported set but all 256 first bytes
  and the 0F map, operands steered to segment edges, page ends, 0x457; DIV/IDIV steered to the quotient range
  edge; code written through the generic linear write path; np21w TLB primed read / read+write / not at all;
  ftlb warmed through the fast path itself; V86: paging events on operand/stack/code pages (PTE W/D/P/U/A
  cleared, frame remapped to VRAM/ROM/extended memory/other RAM; INVLPG / CR3 reload / stale; TLB eviction);
  2 % descriptor caches corrupted; 1 % TF / high halves of ESP; self-overlap (stack or data on the code bytes).
  Loop tests: 1-3 instructions of the idle-skip whitelist (6 % others) closed by JMP/Jcc/LOOPx rel8.

## Proof that the fuzzer works

* generic vs generic (`FUZZ_MODE=gg`): V86 100000 tests, real 100000, real+force-bail 100000, real+fake V86
  100000, real+CS wrap 30000: 0 differences each (after the exclusions above were found this way).
* Planted bugs (`fz/np2-plant`, selected with the environment variable `PLANT`, 300000 V86 tests, seed 7):
  PLANT=0 none: 0 mismatches; 1 idle-skip NOTTAKEN hook removed from Jcc rel8: 117; 2 no special case for the
  byte at 0x457: 3; 3 no ftlb flush in tlb_update(): 5065; 4 XLAT charges one clock less when the result is
  0x5A: 9; 5 word operands may cross a page: 207. All found.

## Results (final)

Main runs (reports `fz/v1??.txt`, `fz/r2??.txt`, `fz/b3_*.txt`, `fz/f1.txt`, `fz/r1.txt`; 36 processes, <= 12 at a time):

| machine state | tests | single | sequence | loop | fast executed (single) | bailed, state verified unchanged | slices compared |
|---|---|---|---|---|---|---|---|
| V86 + paging (stage 1) | 16.1 M | 11.23 M | 2.71 M | 2.11 M | 6.43 M | 4.74 M | 4.81 M |
| real mode (DOS boot), incl. 1.8 M as V86 without paging (`FUZZ_EXTRA=2`) | 16.9 M | 11.65 M | 2.94 M | 2.31 M | 7.76 M | 3.71 M | 4.99 M |
| total | 33.0 M | | | | 14.19 M | 8.45 M | 9.80 M |

* MISMATCHES 0, BAIL-CHANGED 0, host crashes in the fast path 0.
* Single tests executed by the fast path with a device memory access: 2.07 M; through `fx_slow()`: 4.98 M;
  after a paging event: 0.74 M (events in 2.2 M V86 tests); GRCG/EGC state randomised in 11.3 M tests; loop
  tests in which the idle skip fired: 0.95 M; `fastexec_force_bail[]` randomised in 0.32 M tests.
* Skipped: 374 k tests where the generic run ended in a CPU panic / reset (mostly triple faults of the synthetic
  V86-without-paging mode), 50 k set-ups given up (exception during the set-up), 21 generic-side host hangs /
  exits (below).
* Bail reasons of the single tests: unsupported 4.46 M, code page not fetchable 1.78 M, code edge 0.72 M,
  fault 0.27 M, tlb 0.26 M, device 0.21 M, limit 0.16 M, page cross 0.16 M, forced 0.05 M, special 0.04 M.
* Verified coverage (`cov.py` over `fz/b3_*.txt`, 6.9 M single tests whose code bytes were checked at CS:IP):
  every handler of the four dispatch tables was executed: 203/203 one-byte opcodes (min 6 k executions each),
  47/47 0F xx (min 2.3 k), 96/96 with 66 (min 1.5 k), 9/9 66 0F (min 1.4 k); every /r of the groups 80-83, C0, C1,
  D0-D3, F6, F7, FE, FF, 8C, 8E, 8F, C6, C7 in register and memory form, the memory forms also on device memory;
  no opcode whose table entry is L_UNSUP was ever executed by the fast path. The only instructions that charge
  0 clocks are NOP, LES, LDS, LFS, LGS (same in the generic interpreter).

### Finding 1 (reproduced; fast path wrong; low severity)

`fx_code_window()`, fastexec.c:465: `lo = (page > base) ? page - base : 0;` - when CS.base + IP wraps past 4 GB
(real mode with a CS descriptor-cache base above 0xFFFF0000, e.g. left over from protected mode; `fx_enter_ok()`
checks limit and attributes of CS but not its base) the page of the wrapped linear address is numerically below
the base, so the window is taken to start at IP 0 although the page starts at IP (page - base) mod 2^32. A short
backward jump to an IP below the wrap point stays "inside the window" and the fast path decodes host bytes in
front of the page (for linear page 0: in front of the guest RAM array `mem[]`), the generic interpreter fetches
linear 0xFFFFFFxx.

    tools/hostsim/fuzz/run.sh one real 304 1 FUZZ_ONE=105 FUZZ_EXTRA=4 FUZZ_KIND=40,50,10 FUZZ_TRACE=1
    # CS=6CAD base=FFFFFFBF, EIP=0072 (linear 00000031): EB AF = JMP 0023 (linear FFFFFFE2)
    # generic executes 00 00 / 00 00 / 00 00 / 90 / CB (RETF -> E100:E100); fast decodes mem[-30..]: 00 00 / 02 00 ...
    # -> EAX, ESP, CS, EIP, flags and a VRAM byte differ

`FUZZ_EXTRA=4`, real mode, seed 304, 30000 tests (11971 with such a CS): 5695 mismatches; generic vs generic: 0;
with the fix below in a private copy (`fz/np2-fix`, `build-fuzz-fix`): 0.

    lo = page - base;        /* IP of the first byte of the page, modulo 2^32 */
    if (lo > ip) lo = 0;     /* the page starts below CS:0000 */

**Status: fixed in the work tree** (`fx_code_window()` now computes the window from
`first = (page - base) mod 2^32`: `lo = first > ip ? 0 : first`, `hi = min(first + 0x1000, 0x10000)`, and the
window is only kept across `fastexec_run()` calls while the code page, the CS base and the host bias are the
ones it was made from). Reruns with the fixed core (`build-fuzz`, reports `fz/x1_*.txt`, `fz/w2_*.txt`):
the reproduction above: 0 mismatches; `FUZZ_EXTRA=4` seed 304, 30000 tests (11971 with such a CS): 0
(before: 5695); seed 305, 200000 tests: 0; `wtools/fuzz2.sh` (10 processes, V86 seeds 501-505 and real mode
seeds 511-515 with `FUZZ_VRAM`, `FUZZ_EXTRA=1/2/4`): 4.75 M tests, 0 MISMATCH, 0 BAIL-CHANGED.

### Generic-side observations (not the fast path)

* `load_segreg()` (real / V86) copies an uninitialised stack word into `d_pad` of the descriptor cache (and from
  there into `exception_trace`); the x87 code leaves uninitialised padding in the FPU state. Generic vs generic
  is therefore not bit-identical in these bytes; they are excluded. The fast path never writes `d_pad`.
* "HOST-HANG in phase A": a single generic instruction / exception loop can run for more than a minute of host
  time (REP string instruction with a 32-bit count; exceptions that charge no clock through a garbage IVT).
* "HOST-EXIT in phase A": `cbus/ideio.c` calls `exit(1)` on an unknown IDE command written by a random OUT.
* `8F /1../7`, `C6 /1../7`, `C7 /1../7` are executed like /0 by the generic interpreter (and by the fast path).

## Not covered

Protected mode proper (the fast path does not run there); the non-hostsim (device, RV32) build of fastexec.c;
hardware interrupts / nevent events arriving inside a slice (slices are run with `ia32()` alone); x87 state;
the content of the code-fetch cache (only its effect inside a slice); A20 changes in the V86+paging state; 4 MB
pages, global pages, CR0.WP; other machine configurations (CPU model, memory size, sound boards); slices longer
than 4400 clocks; state loads and extended-memory resizing (flush sites checked by reading only).
