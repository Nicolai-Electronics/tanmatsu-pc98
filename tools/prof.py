#!/usr/bin/env python3
"""Symbolize a PC sample file from the device profiler (console command "prof").

usage: tools/prof.py prof.bin [build/tanmatsu/application.elf] [--top N]

Prints the functions with the most samples (flat profile) and a per-object/region summary.
"""
import bisect, collections, os, struct, subprocess, sys

NM = os.path.expanduser(
    "~/.espressif/tools/riscv32-esp-elf/esp-15.2.0_20251204/riscv32-esp-elf/bin/riscv32-esp-elf-nm")

def load_symbols(elf):
    out = subprocess.run([NM, "-n", "-S", "-C", elf], capture_output=True, text=True, check=True).stdout
    syms = []
    for line in out.splitlines():
        parts = line.split(None, 3)
        if len(parts) < 3:
            continue
        if len(parts) == 4 and parts[2] in "tTwW":
            addr, size, name = int(parts[0], 16), int(parts[1], 16), parts[3]
        elif len(parts) == 3 and parts[1] in "tTwW":
            addr, size, name = int(parts[0], 16), 0, parts[2]
        else:
            continue
        syms.append((addr, size, name))
    syms.sort()
    return syms

def region(addr):
    if 0x4FF00000 <= addr < 0x50000000:
        return "IRAM"
    if 0x48000000 <= addr < 0x4C000000:
        return "PSRAM (XIP)"
    if 0x40000000 <= addr < 0x44000000:
        return "flash"
    if 0x4FC00000 <= addr < 0x4FD00000:
        return "ROM"
    return "other"

def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    top = 40
    if "--top" in sys.argv:
        top = int(sys.argv[sys.argv.index("--top") + 1])
        args = [a for a in args if a != str(top)]
    if not args:
        print(__doc__)
        return 2
    data = open(args[0], "rb").read()
    elf = args[1] if len(args) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..",
                                                     "build", "tanmatsu", "application.elf")
    pcs = struct.unpack("<%dI" % (len(data) // 4), data[: len(data) // 4 * 4])
    syms = load_symbols(elf)
    addrs = [s[0] for s in syms]
    funcs = collections.Counter()
    regions = collections.Counter()
    for pc in pcs:
        regions[region(pc)] += 1
        i = bisect.bisect_right(addrs, pc) - 1
        name = syms[i][2] if i >= 0 and (syms[i][1] == 0 or pc < syms[i][0] + syms[i][1] + 64) else "?%08x" % pc
        funcs[(name, region(pc))] += 1
    n = len(pcs)
    print("%d samples" % n)
    for r, c in regions.most_common():
        print("  %-12s %5.1f%%" % (r, 100.0 * c / n))
    print()
    for (name, r), c in funcs.most_common(top):
        print("%5.1f%% %6d  %-6s %s" % (100.0 * c / n, c, r.split()[0], name))
    return 0

if __name__ == "__main__":
    sys.exit(main())
