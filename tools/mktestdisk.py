#!/usr/bin/env python3
"""mktestdisk.py - build and check PC-98 1.25 MB floppy images (77 cyl x 2 heads x 8 x 1024 bytes).

Build the bootable PC-98 test floppy from tools/testdisk/*.asm (needs yasm):
    tools/mktestdisk.py build [--out DIR]
        -> DIR/PC98TEST.HDM  raw sector image (np21w: any extension except .d88/.fdi/... = raw)
           DIR/PC98TEST.D88  the same disk in D88 format
           DIR/PC98TEST.COM  the test program, also usable under DOS
The disk is a FAT12 file system in the NEC 1.25 MB format (so DOS can read it, e.g. as drive B: under
FreeDOS(98)) holding PC98TEST.COM and README.TXT. The IPL in the boot sector loads PC98TEST.COM
(stored in contiguous sectors) with INT 1Bh and starts it; this works with the built-in BIOS of np21w.

Other commands:
    tools/mktestdisk.py check IMAGE...             verify the geometry, D88 structure, BPB and FAT12
                                                   file system of images, list their files
    tools/mktestdisk.py to-d88 IN OUT              convert a raw 1.25 MB image to D88
    tools/mktestdisk.py data-disk OUT FILE...      FAT12 data disk (raw, or D88 if OUT ends in .d88)
    tools/mktestdisk.py disasm [IMAGE]             disassemble a boot sector (objdump, i8086)
Images handed to "check"/"to-d88" are only read as data.
"""
import argparse
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASM_DIR = os.path.join(ROOT, "tools", "testdisk")

# ---- geometry of the NEC 1.25 MB 2HD format
CYLS, HEADS, SPT, SECTOR = 77, 2, 8, 1024
TOTAL_SECTORS = CYLS * HEADS * SPT          # 1232
RAW_SIZE = TOTAL_SECTORS * SECTOR           # 1261568
N_CODE = 3                                  # sector length code: 128 << 3 = 1024

# ---- FAT12 layout written by this tool (must match the BPB in ipl.asm)
RESERVED, NFATS, SPF, ROOT_ENTRIES, MEDIA = 1, 2, 2, 192, 0xFE
ROOT_SECTORS = ROOT_ENTRIES * 32 // SECTOR  # 6
DATA_START = RESERVED + NFATS * SPF + ROOT_SECTORS  # 11 = cluster 2
CLUSTERS = TOTAL_SECTORS - DATA_START

# ---- D88 format
D88_HEADER = 0x2B0                          # name[17], reserved[9], protect, type, size, 164 track offsets
D88_TRACKS = 164
D88_TYPE_2HD = 0x20
D88_SECHDR = 16                             # C, H, R, N, sectors, density, deleted, status, reserved[5], size

# raw (header-less) image sizes np21w recognises (supportxdf[] in diskimage/fd/fdd_xdf.c)
NP21W_RAW_SIZES = {
    1261568: "1.25 MB 2HD (154 tracks x 8 x 1024)",
    1228800: "1.2 MB 2HC (160 tracks x 15 x 512)",
    1474560: "1.44 MB 2HD (160 tracks x 18 x 512; needs np2cfg.usefd144 = 1)",
    1720320: "DMF (160 tracks x 21 x 512; needs np2cfg.usefd144 = 1)",
    1025024: "2HD 256-byte sectors (154 tracks x 26 x 256)",
    1419264: "2HD 9 sectors (154 tracks x 9 x 1024)",
    655360: "640 KB 2DD (160 tracks x 8 x 512)",
    737280: "720 KB 2DD (160 tracks x 9 x 512)",
}

FAT_DATE = ((1998 - 1980) << 9) | (12 << 5) | 24   # directory time stamps: 1998-12-24 12:00
FAT_TIME = 12 << 11

README = """PC-98 TEST DISK
===============

Boot this disk in drive 1 (np21w built-in BIOS is enough) or run PC98TEST.COM from DOS.

Screen: machine info, sound board, text colours/attributes, kana font, secret attribute,
frame counter (GDC VSYNC), VSYNC per RTC second and emulation speed, emulated time,
idle polls per frame, CPU benchmark, VSYNC polling and interrupt status, keyboard test
(last key, shift state, held keys, raw key state map), colour bars 0-F, a white frame
around the 640x400 screen and a white bar moving over a blue strip.

Keys:  B beep          T beep tune      F FM tune (OPN/OPNA)   S SSG tune
       G graphics mode (dashboard / fine patterns without text / graphics off)
       V bar speed (1, 2, 4, 8 pixels per frame)
       C CPU benchmark (16 frames timed by the VSYNC interrupt IRQ2; cycles per frame
         and estimated MHz)
       Ctrl+Q quit to DOS (or reboot when booted from this disk)

Build: tools/mktestdisk.py in the Tanmatsu PC-98 emulator project (yasm sources in
tools/testdisk/).
"""


# ------------------------------------------------------------------------------------------------
# helpers
# ------------------------------------------------------------------------------------------------
def die(msg):
    sys.exit("mktestdisk: " + msg)


def assemble(src, defines=()):
    """Assemble tools/testdisk/<src> with yasm into a flat binary and return its bytes."""
    if not shutil.which("yasm"):
        die("yasm not found")
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "out.bin")
        cmd = ["yasm", "-f", "bin", "-o", out]
        cmd += ["-D%s" % d for d in defines]
        cmd.append(os.path.join(ASM_DIR, src))
        subprocess.run(cmd, check=True)
        with open(out, "rb") as f:
            return f.read()


def dos_name(name):
    """8.3 file name -> 11-byte directory name (upper case, space padded)."""
    base, _, ext = name.upper().rpartition(".") if "." in name else (name.upper(), "", "")
    if not base or len(base) > 8 or len(ext) > 3:
        die("not an 8.3 file name: %s" % name)
    for ch in base + ext:
        if not (ch.isalnum() or ch in "_-$~!#%&@^()"):
            die("invalid character in file name: %s" % name)
    return (base.ljust(8) + ext.ljust(3)).encode("ascii")


def fat12_get(fat, n):
    v = struct.unpack_from("<H", fat, n * 3 // 2)[0]
    return v >> 4 if n & 1 else v & 0xFFF


def fat12_set(fat, n, val):
    off = n * 3 // 2
    v = struct.unpack_from("<H", fat, off)[0]
    v = (v & 0x000F) | (val << 4) if n & 1 else (v & 0xF000) | val
    struct.pack_into("<H", fat, off, v)


# ------------------------------------------------------------------------------------------------
# image construction
# ------------------------------------------------------------------------------------------------
def build_fat_image(boot, files, label):
    """Raw 1.25 MB FAT12 image: boot sector + files (stored contiguously from cluster 2 in the
    given order). Returns (image, {name: first logical sector})."""
    if len(boot) != SECTOR:
        die("boot sector must be %d bytes" % SECTOR)
    if len(files) + 1 > ROOT_ENTRIES:
        die("too many files")
    img = bytearray(b"\xE5" * RAW_SIZE)     # unused sectors look freshly formatted
    img[0:SECTOR] = boot
    fat = bytearray(SPF * SECTOR)
    fat12_set(fat, 0, 0xF00 | MEDIA)
    fat12_set(fat, 1, 0xFFF)
    root = bytearray(ROOT_SECTORS * SECTOR)
    struct.pack_into("<11sB10xHHHI", root, 0, label.upper().ljust(11)[:11].encode("ascii"), 0x08,
                     FAT_TIME, FAT_DATE, 0, 0)
    cluster, locations = 2, {}
    for i, (name, data) in enumerate(files, start=1):
        count = max(1, math.ceil(len(data) / SECTOR))
        if cluster + count - 2 > CLUSTERS:
            die("files do not fit on the disk")
        for c in range(cluster, cluster + count):
            fat12_set(fat, c, c + 1 if c < cluster + count - 1 else 0xFFF)
        lba = DATA_START + cluster - 2
        img[lba * SECTOR:(lba + count) * SECTOR] = data.ljust(count * SECTOR, b"\0")
        struct.pack_into("<11sB10xHHHI", root, i * 32, dos_name(name), 0x20, FAT_TIME, FAT_DATE,
                         cluster if data else 0, len(data))
        if not data:
            fat12_set(fat, cluster, 0)      # empty files own no cluster
        locations[name.upper()] = lba
        cluster += count if data else 0
    for n in range(NFATS):
        off = (RESERVED + n * SPF) * SECTOR
        img[off:off + len(fat)] = fat
    off = (RESERVED + NFATS * SPF) * SECTOR
    img[off:off + len(root)] = root
    return img, locations


def raw_to_d88(raw, title, protect=False):
    """Raw 1.25 MB image -> D88 image (2HD, MFM, 8 sectors of 1024 bytes per track)."""
    if len(raw) != RAW_SIZE:
        die("raw image must be %d bytes (1.25 MB 2HD), got %d" % (RAW_SIZE, len(raw)))
    track_len = SPT * (D88_SECHDR + SECTOR)
    size = D88_HEADER + CYLS * HEADS * track_len
    out = bytearray(size)
    struct.pack_into("<17s9xBBI", out, 0, title.encode("ascii")[:16], 0x10 if protect else 0,
                     D88_TYPE_2HD, size)
    pos = D88_HEADER
    for track in range(CYLS * HEADS):
        struct.pack_into("<I", out, 0x20 + track * 4, pos)
        c, h = divmod(track, HEADS)
        for r in range(1, SPT + 1):
            # density 00h = MFM, deleted 0, status 0, rpm flag 0 (1.2 MB drive speed)
            struct.pack_into("<BBBBHBBB5xH", out, pos, c, h, r, N_CODE, SPT, 0, 0, 0, SECTOR)
            src = (track * SPT + r - 1) * SECTOR
            out[pos + D88_SECHDR:pos + D88_SECHDR + SECTOR] = raw[src:src + SECTOR]
            pos += D88_SECHDR + SECTOR
    return bytes(out)


def d88_to_raw(d88, report):
    """Parse a 1.25 MB D88 image strictly; returns the raw sector image. report(msg) gets errors."""
    if len(d88) < D88_HEADER:
        report("file too small for a D88 header")
        return None
    _name, protect, dtype, size = struct.unpack_from("<17s9xBBI", d88, 0)
    if dtype != D88_TYPE_2HD:
        report("D88 disk type %02Xh is not 2HD (20h)" % dtype)
    if size != len(d88):
        report("D88 size field %d != file size %d" % (size, len(d88)))
    raw = bytearray(RAW_SIZE)
    seen = set()
    for track in range(D88_TRACKS):
        ptr = struct.unpack_from("<I", d88, 0x20 + track * 4)[0]
        if track >= CYLS * HEADS:
            if ptr:
                report("unexpected data for track %d" % track)
            continue
        if not ptr or ptr + D88_SECHDR > len(d88):
            report("track %d missing" % track)
            continue
        c, h = divmod(track, HEADS)
        pos = ptr
        nsec = struct.unpack_from("<H", d88, pos + 4)[0]
        if nsec != SPT:
            report("track %d has %d sectors" % (track, nsec))
        for _ in range(nsec):
            sc, sh, sr, sn, cnt, dens, dele, stat, ssize = struct.unpack_from("<BBBBHBBB5xH", d88, pos)
            if (sc, sh, sn, ssize, dens, dele, stat) != (c, h, N_CODE, SECTOR, 0, 0, 0) or cnt != nsec \
                    or not 1 <= sr <= SPT:
                report("track %d: unexpected sector header C%d H%d R%d N%d size %d density %02Xh"
                       % (track, sc, sh, sr, sn, ssize, dens))
            elif (track, sr) in seen:
                report("track %d: duplicate sector %d" % (track, sr))
            else:
                seen.add((track, sr))
                dst = (track * SPT + sr - 1) * SECTOR
                raw[dst:dst + SECTOR] = d88[pos + D88_SECHDR:pos + D88_SECHDR + SECTOR]
            pos += D88_SECHDR + ssize
    if len(seen) != TOTAL_SECTORS:
        report("%d of %d sectors present" % (len(seen), TOTAL_SECTORS))
    return bytes(raw)


# ------------------------------------------------------------------------------------------------
# checking
# ------------------------------------------------------------------------------------------------
def check_fat(raw, errors):
    """Validate the BPB / FAT12 file system of a raw image; returns a list of (path, size, lba)."""
    bps, spc, res, nfats, rootents, total, media, spf, spt, heads = struct.unpack_from(
        "<HBHBHHBHHH", raw, 0x0B)
    print("  boot sector: jump %02X %02X %02X, OEM %r" % (raw[0], raw[1], raw[2],
                                                      raw[3:11].decode("ascii", "replace")))
    if bps not in (256, 512, 1024, 2048) or spc == 0 or nfats == 0 or spf == 0 or total == 0:
        print("  no FAT12 BIOS parameter block (not a FAT floppy file system)")
        return []
    print("  BPB: %d bytes/sector, %d sectors/cluster, %d reserved, %d FATs x %d sectors, %d root "
          "entries, %d sectors, media %02Xh, %d sectors/track, %d heads"
          % (bps, spc, res, nfats, spf, rootents, total, media, spt, heads))
    if total * bps != len(raw):
        errors.append("BPB size %d x %d != image size %d" % (total, bps, len(raw)))
    fat = raw[res * bps:(res + spf) * bps]
    for n in range(1, nfats):
        if raw[(res + n * spf) * bps:(res + (n + 1) * spf) * bps] != fat:
            errors.append("FAT copy %d differs from FAT 1" % (n + 1))
    if fat[0] != media:
        errors.append("FAT media byte %02Xh != BPB media %02Xh" % (fat[0], media))
    root_off = (res + nfats * spf) * bps
    data_lba = res + nfats * spf + (rootents * 32 + bps - 1) // bps
    nclusters = (total - data_lba) // spc
    if nclusters >= 4085:
        print("  (FAT16 volume, file listing skipped)")
        return []
    used, files = {}, []

    def chain(first, size, path):
        clusters, c = [], first
        while 2 <= c < 0xFF8:
            if c >= nclusters + 2 or c in used or len(clusters) > nclusters:
                errors.append("%s: bad or cross-linked cluster %d" % (path, c))
                return clusters
            used[c] = path
            clusters.append(c)
            c = fat12_get(fat, c)
        if size is not None and len(clusters) != math.ceil(size / (bps * spc)):
            errors.append("%s: %d clusters for %d bytes" % (path, len(clusters), size))
        return clusters

    def walk(entries, prefix):
        for i in range(0, len(entries), 32):
            e = entries[i:i + 32]
            if e[0] == 0:
                break
            if e[0] == 0xE5 or e[11] == 0x0F:
                continue
            name = e[0:8].decode("cp932", "replace").rstrip()
            ext = e[8:11].decode("cp932", "replace").rstrip()
            attr, first, size = e[11], struct.unpack_from("<H", e, 26)[0], struct.unpack_from("<I", e, 28)[0]
            if attr & 0x08:
                print("  volume label: %s" % (name + ext))
                continue
            if name in (".", ".."):
                continue
            path = prefix + name + ("." + ext if ext else "")
            if attr & 0x10:
                sub = b"".join(raw[(data_lba + (c - 2) * spc) * bps:(data_lba + (c - 1) * spc) * bps]
                               for c in chain(first, None, path))
                walk(sub, path + "/")
            else:
                clusters = chain(first, size, path) if size else []
                contiguous = all(b == a + 1 for a, b in zip(clusters, clusters[1:]))
                lba = data_lba + (clusters[0] - 2) * spc if clusters else None
                files.append((path, size, lba, contiguous))

    walk(raw[root_off:root_off + rootents * 32], "")
    print("  %d files, %d of %d clusters used:" % (len(files), len(used), nclusters))
    for path, size, lba, contiguous in files:
        print("    %-24s %8d bytes%s%s" % (path, size, "" if lba is None else "  @ sector %d" % lba,
                                         "" if contiguous else "  (fragmented)"))
    return files


def check_image(path):
    """Print a report for one image; returns True when no structural error was found."""
    with open(path, "rb") as f:
        data = f.read()
    errors = []
    print("%s: %d bytes" % (path, len(data)))
    if path.lower().endswith((".d88", ".d98", ".88d", ".98d")):
        raw = d88_to_raw(data, errors.append)
        if raw is None:
            print("  ERROR: " + errors[0])
            return False
        print("  D88: 2HD, %d tracks x %d sectors x %d bytes" % (CYLS * HEADS, SPT, SECTOR))
    else:
        raw = data
        if len(raw) in NP21W_RAW_SIZES:
            print("  raw image: %s - np21w accepts it by size" % NP21W_RAW_SIZES[len(raw)])
        else:
            errors.append("size matches no raw format of np21w (see fdd_xdf.c)")
    files = check_fat(raw, errors)
    if raw[3:11] == b"PC98TEST" and b"not a boot disk" not in raw[:SECTOR]:
        # our own boot disk: the IPL must load the contiguous PC98TEST.COM
        prog = [f for f in files if f[0] == "PC98TEST.COM"]
        if not prog or not prog[0][3] or prog[0][2] is None:
            errors.append("PC98TEST.COM missing or fragmented")
        else:
            ipl_lba, ipl_count = ipl_load_params(raw)
            want = (prog[0][2], math.ceil(prog[0][1] / SECTOR))
            if (ipl_lba, ipl_count) != want:
                errors.append("IPL loads sectors %d+%d, PC98TEST.COM is at %d+%d"
                              % (ipl_lba, ipl_count, *want))
            else:
                print("  IPL loads PC98TEST.COM: sectors %d..%d" % (ipl_lba, ipl_lba + ipl_count - 1))
    for e in errors:
        print("  ERROR: " + e)
    print("  -> %s" % ("OK" if not errors else "%d error(s)" % len(errors)))
    return not errors


def ipl_load_params(boot):
    """Find the 'lba' and 'count' words of ipl.asm by assembling it with marker values."""
    probe = assemble("ipl.asm", ["PROG_LBA=0x5A5A", "PROG_SECTORS=0xA5A5"])
    off = probe.find(b"\x5A\x5A\xA5\xA5")
    return struct.unpack_from("<HH", boot, off)


# ------------------------------------------------------------------------------------------------
# commands
# ------------------------------------------------------------------------------------------------
def write_disk(raw, out_base, title, also_d88=True):
    with open(out_base + ".HDM", "wb") as f:
        f.write(raw)
    print("wrote %s.HDM" % out_base)
    if also_d88:
        with open(out_base + ".D88", "wb") as f:
            f.write(raw_to_d88(raw, title))
        print("wrote %s.D88" % out_base)


def cmd_build(args):
    os.makedirs(args.out, exist_ok=True)
    prog = assemble("pc98test.asm")
    count = math.ceil(len(prog) / SECTOR)
    ipl = assemble("ipl.asm", ["PROG_LBA=%d" % DATA_START, "PROG_SECTORS=%d" % count])
    files = [("PC98TEST.COM", prog), ("README.TXT", README.replace("\n", "\r\n").encode("ascii"))]
    raw, loc = build_fat_image(ipl, files, "PC98 TEST")
    if loc["PC98TEST.COM"] != DATA_START:
        die("internal error: PC98TEST.COM not at the first data sector")
    print("PC98TEST.COM: %d bytes, %d sectors from logical sector %d" % (len(prog), count, DATA_START))
    with open(os.path.join(args.out, "PC98TEST.COM"), "wb") as f:
        f.write(prog)
    base = os.path.join(args.out, "PC98TEST")
    write_disk(raw, base, "PC98TEST")
    ok = check_image(base + ".HDM") & check_image(base + ".D88")
    with open(base + ".D88", "rb") as f:
        if d88_to_raw(f.read(), die) != bytes(raw):
            die("D88 image does not round-trip")
    return 0 if ok else 1


def cmd_check(args):
    return 0 if all([check_image(p) for p in args.images]) else 1


def cmd_to_d88(args):
    with open(args.input, "rb") as f:
        raw = f.read()
    title = os.path.splitext(os.path.basename(args.input))[0][:16]
    title = "".join(ch if 32 <= ord(ch) < 127 else "_" for ch in title)
    with open(args.output, "wb") as f:
        f.write(raw_to_d88(raw, title))
    print("wrote %s" % args.output)
    return 0 if check_image(args.output) else 1


def cmd_data_disk(args):
    files = []
    for p in args.files:
        with open(p, "rb") as f:
            files.append((os.path.basename(p), f.read()))
    raw, _ = build_fat_image(assemble("ipl.asm", ["NOBOOT"]), files, args.label)
    out = args.output
    data = raw_to_d88(raw, args.label) if out.lower().endswith(".d88") else raw
    with open(out, "wb") as f:
        f.write(data)
    print("wrote %s" % out)
    return 0 if check_image(out) else 1


def cmd_disasm(args):
    if not shutil.which("objdump"):
        die("objdump not found")
    if args.image:
        with open(args.image, "rb") as f:
            data = f.read()
        boot = d88_to_raw(data, print)[:SECTOR] if args.image.lower().endswith(".d88") else data[:SECTOR]
    else:
        boot = assemble("ipl.asm", ["PROG_LBA=%d" % DATA_START, "PROG_SECTORS=7"])
    with tempfile.NamedTemporaryFile(suffix=".bin") as tmp:
        tmp.write(boot)
        tmp.flush()
        # the BPB (03h-3Dh) is data; code starts at 3Eh (after the 2-byte jump at 00h)
        subprocess.run(["objdump", "-D", "-b", "binary", "-mi8086", "--start-address=0x3e",
                        "--stop-address=0x%x" % args.length, tmp.name], check=True)
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("build", help="build PC98TEST.HDM / .D88 / .COM")
    p.add_argument("--out", default="pc98-test", help="output directory (default: ./pc98-test)")
    p.set_defaults(func=cmd_build)
    p = sub.add_parser("check", help="verify and list floppy images")
    p.add_argument("images", nargs="+")
    p.set_defaults(func=cmd_check)
    p = sub.add_parser("to-d88", help="convert a raw 1.25 MB image to D88")
    p.add_argument("input")
    p.add_argument("output")
    p.set_defaults(func=cmd_to_d88)
    p = sub.add_parser("data-disk", help="create a FAT12 data disk with files")
    p.add_argument("--label", default="DATA", help="volume label / D88 title")
    p.add_argument("output", help="image file (.d88 = D88 format, anything else = raw)")
    p.add_argument("files", nargs="+")
    p.set_defaults(func=cmd_data_disk)
    p = sub.add_parser("disasm", help="disassemble the IPL code of a boot sector")
    p.add_argument("image", nargs="?", help="image file (default: freshly assembled ipl.asm)")
    p.add_argument("--length", type=lambda s: int(s, 0), default=0x140, help="end offset (default 0x140)")
    p.set_defaults(func=cmd_disasm)
    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
