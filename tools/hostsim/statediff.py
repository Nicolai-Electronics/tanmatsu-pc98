#!/usr/bin/env python3
"""statediff.py - compare two state dumps written by hostsim (--dump-frame, --dump-step).

usage: statediff.py [--limit N] <dump A> <dump B>

A dump holds everything the state hash of hostsim covers, as named sections:

  cpu.*   registers and the rest of the CPU state, as 32-bit words
  mem.*   the core's first megabyte image, by region; vramex (PEGC VRAM); extmem (extended memory)
  dev.*   device registers (padding cleared, host pointers removed)
  scr.*   the rendered surface, the converted palettes and the renderer's redraw flags (not with --no-draw)

For every section that differs this prints the number of differing bytes and the first N differences
(default 16): for memory the address and the bytes of each differing run, for the CPU the name of the
word. Memory addresses are physical addresses below 0x110000 and in extmem; in mem.font and above they
are offsets into the core's mem[] array (graphics page 1 lives at 0x1a8000 and 0x1e0000).

Exit status: 0 identical, 1 different, 2 error. Python standard library only.
"""
import struct
import sys

MAGIC = b"HOSTSIM-STATE-1\n"

SEG_WORDS = ["selector", "base", "limit", "c|g<<8|wr<<16|ec<<24", "valid|p<<8|type<<16|dpl<<24", "rpl|s<<8|d<<16|flag<<24"]
CPU_WORDS = {
    "cpu.reg": ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"],
    "cpu.eip": ["eip"],
    "cpu.eflags": ["eflags"],
    "cpu.es": SEG_WORDS, "cpu.cs": SEG_WORDS, "cpu.ss": SEG_WORDS, "cpu.ds": SEG_WORDS, "cpu.fs": SEG_WORDS,
    "cpu.gs": SEG_WORDS, "cpu.ldtr": SEG_WORDS, "cpu.tr": SEG_WORDS,
    "cpu.gdtr_idtr": ["gdtr_base", "gdtr_limit", "idtr_base", "idtr_limit"],
    "cpu.cr": ["cr0", "cr1", "cr2", "cr3", "cr4", "mxcsr"],
    "cpu.dr_tr": ["dr%d" % i for i in range(8)] + ["tr%d" % i for i in range(8)],
    "cpu.stat": ["a20mask", "ss_32|trap<<8|page_wp<<16|protected_mode<<24", "paging|vm86<<8|user_mode<<16|hlt<<24",
                 "pde_base", "ioaddr", "iolimit", "op_32|as_32<<8", "cpu_type|itfbank<<8|ram_d0<<16", "resetreq"],
    "cpu.clock": ["remainclock", "baseclock", "clock", "tsc_lo", "tsc_hi"],
}


def load(path):
    """Returns the sections of a dump as a list of (name, base address, bytes)."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:len(MAGIC)] != MAGIC:
        raise ValueError("%s is not a hostsim state dump" % path)
    pos = len(MAGIC)
    sections = []
    while pos < len(data):
        if pos + 32 > len(data):
            raise ValueError("%s is truncated" % path)
        name, base, length = struct.unpack_from("<24sII", data, pos)
        pos += 32
        if pos + length > len(data):
            raise ValueError("%s is truncated" % path)
        sections.append((name.rstrip(b"\0").decode("ascii", "replace"), base, data[pos:pos + length]))
        pos += length
    return sections


def diff_section(name, base, a, b, limit):
    """Lines describing the differences of one section."""
    lines = []
    if name.startswith("cpu."):
        names = CPU_WORDS.get(name, [])
        wa = struct.unpack("<%dI" % (len(a) // 4), a[:len(a) // 4 * 4])
        wb = struct.unpack("<%dI" % (len(b) // 4), b[:len(b) // 4 * 4])
        for i, (x, y) in enumerate(zip(wa, wb)):
            if x != y:
                lines.append("  %-28s %08x | %08x" % (names[i] if i < len(names) else "word %d" % i, x, y))
        if len(a) != len(b):
            lines.append("  sizes differ: %d | %d bytes" % (len(a), len(b)))
        return ["%s:" % name] + lines
    n = min(len(a), len(b))
    count = 0
    runs = []
    i = 0
    while i < n:
        if a[i] == b[i]:
            # skip equal bytes quickly
            j = i + 4096
            if a[i:j] == b[i:j]:
                i = j
                continue
            i += 1
            continue
        j = i
        while j < n and a[j] != b[j]:
            j += 1
        count += j - i
        if len(runs) < limit:
            runs.append((i, j))
        i = j
    head = "%s: %d of %d bytes differ" % (name, count, n)
    if len(a) != len(b):
        head += " (sizes differ: %d | %d bytes)" % (len(a), len(b))
    lines.append(head)
    memory = name.startswith("mem.") or name in ("extmem", "vramex")
    for (i, j) in runs:
        shown = min(j, i + 16)
        where = "0x%06x" % (base + i) if memory else "+0x%x" % i
        more = " ... (%d bytes)" % (j - i) if j > shown else ""
        lines.append("  %-10s %s | %s%s" % (where, a[i:shown].hex(), b[i:shown].hex(), more))
    if count and len(runs) == limit:
        lines.append("  ...")
    return lines


def diff(sa, sb, limit=16):
    """Compares two section lists. Returns (lines, number of differing sections)."""
    lines = []
    ndiff = 0
    da = {name: (base, data) for name, base, data in sa}
    db = {name: (base, data) for name, base, data in sb}
    for name, base, data in sa:
        if name not in db:
            lines.append("%s: only in A" % name)
            ndiff += 1
        elif data != db[name][1]:
            lines.extend(diff_section(name, base, data, db[name][1], limit))
            ndiff += 1
    for name, base, data in sb:
        if name not in da:
            lines.append("%s: only in B" % name)
            ndiff += 1
    return lines, ndiff


def main(argv):
    args = argv[1:]
    limit = 16
    if len(args) >= 2 and args[0] == "--limit":
        limit = int(args[1], 0)
        args = args[2:]
    if len(args) != 2:
        sys.stderr.write(__doc__)
        return 2
    try:
        sa, sb = load(args[0]), load(args[1])
    except (OSError, ValueError) as e:
        sys.stderr.write("statediff: %s\n" % e)
        return 2
    lines, ndiff = diff(sa, sb, limit)
    if ndiff == 0:
        print("identical: %d sections, %d bytes" % (len(sa), sum(len(d) for _, _, d in sa)))
        return 0
    print("\n".join(lines))
    print("%d of %d sections differ" % (ndiff, len(sa)))
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
