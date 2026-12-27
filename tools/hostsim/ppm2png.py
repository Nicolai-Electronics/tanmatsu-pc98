#!/usr/bin/env python3
"""ppm2png.py - convert the screenshots of hostsim (binary PPM, "P6", 8 bits per channel) to PNG.

usage: ppm2png.py [--scale N] <in.ppm> [<out.png>]
       ppm2png.py [--scale N] <in1.ppm> <in2.ppm> ...   (several inputs: each gets <name>.png next to it)

Python standard library only (zlib, struct).
"""
import struct
import sys
import zlib


def read_ppm(path):
    with open(path, "rb") as f:
        data = f.read()
    # header: magic, width, height, maxval separated by whitespace, '#' comments allowed, then one
    # whitespace byte and the pixels
    pos = 0
    fields = []
    while len(fields) < 4:
        while data[pos:pos + 1].isspace():
            pos += 1
        if data[pos:pos + 1] == b"#":
            while data[pos:pos + 1] not in (b"\n", b""):
                pos += 1
            continue
        start = pos
        while pos < len(data) and not data[pos:pos + 1].isspace():
            pos += 1
        if start == pos:
            raise ValueError("%s: truncated PPM header" % path)
        fields.append(data[start:pos])
    pos += 1
    if fields[0] != b"P6":
        raise ValueError("%s: not a binary PPM (P6) file" % path)
    width, height, maxval = int(fields[1]), int(fields[2]), int(fields[3])
    if maxval != 255:
        raise ValueError("%s: only 8 bits per channel are supported" % path)
    pixels = data[pos:pos + width * height * 3]
    if len(pixels) != width * height * 3:
        raise ValueError("%s: truncated pixel data" % path)
    return width, height, pixels


def scale_up(width, height, pixels, n):
    if n == 1:
        return width, height, pixels
    out = bytearray()
    for y in range(height):
        row = pixels[y * width * 3:(y + 1) * width * 3]
        wide = bytearray()
        for x in range(width):
            wide += row[x * 3:x * 3 + 3] * n
        out += bytes(wide) * n
    return width * n, height * n, bytes(out)


def write_png(path, width, height, pixels):
    def chunk(kind, payload):
        body = kind + payload
        return struct.pack(">I", len(payload)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    raw = bytearray()
    stride = width * 3
    for y in range(height):
        raw.append(0)  # filter type: none
        raw += pixels[y * stride:(y + 1) * stride]
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))  # 8 bit RGB
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 6))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def main(argv):
    args = argv[1:]
    scale = 1
    if len(args) >= 2 and args[0] == "--scale":
        scale = int(args[1])
        args = args[2:]
    if not args or args[0] in ("-h", "--help") or scale < 1:
        sys.stderr.write(__doc__)
        return 2
    if len(args) == 2 and not args[1].lower().endswith(".ppm"):
        jobs = [(args[0], args[1])]
    else:
        jobs = [(a, (a[:-4] if a.lower().endswith(".ppm") else a) + ".png") for a in args]
    for src, dst in jobs:
        width, height, pixels = read_ppm(src)
        width, height, pixels = scale_up(width, height, pixels, scale)
        write_png(dst, width, height, pixels)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
