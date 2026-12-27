#!/usr/bin/env python3
"""Load a FONT.BMP the way np21w does and render text from the resulting CG ROM as ASCII art.

usage: tools/fontverify.py FONT.BMP [text ...] [--jis 2d21 ...]

This is an independent check of tools/mkfont.py output: it is a port of np21w's loader
(font/fontpc98.c: pc98readbmp() header checks, pc98ankcpy(), pc98knjcpy() with the same
kanji code ranges as fontpc98_read()) into an emulated 0x84000-byte font ROM, and renders
characters with the address formulas of the text renderer (vram/maketext.c):

    ANK 8x16:  rom[0x80000 + code * 16 + y]
    kanji:     rom[(jis_low << 12) + ((jis_high - 0x20) << 4) + y]   left half,
               same + 0x800                                          right half
               (rows 0x29-0x2b are half-width: left half only)

Text is converted with Python's cp932 codec (Shift_JIS) to PC-98 codes; half-width
characters become ANK codes, '¥' and '‾' map to ANK 0x5c/0x7e as on a PC-98.
Exit status is 1 if the file is rejected or a rendered character is blank.
"""
import argparse
import struct
import sys

FONTMEMORYSIZE = 0x84000
BMPWIDTH = BMPHEIGHT = 2048
BMPLINESIZE = BMPWIDTH // 8
BMPDATASIZE = BMPLINESIZE * BMPHEIGHT
FONTYSIZE = 16

# Kanji ranges (JIS row - 0x20) loaded by fontpc98_read(): level 1, level 2, extensions.
KNJ_RANGES = ((0x01, 0x30), (0x30, 0x56), (0x58, 0x60))

DEFAULT_TEXT = ["日本語", "ｱｲｳ", "ABC", "¥\\~", "①Ⅰ㍉"]


def pc98readbmp(path):
    """Return the pixel data as 1 bpp bottom-up scanlines, like np21w's pc98readbmp().

    Only the 1 bpp path is ported (the format np21w and mkfont.py write)."""
    with open(path, "rb") as f:
        data = f.read()
    if len(data) < 54 or data[:2] != b"BM":
        raise ValueError("not a BMP file")
    offset = struct.unpack_from("<I", data, 10)[0]
    (bisize, width, height, planes, bpp, compression, imagesize,
     _, _, clrused, _) = struct.unpack_from("<IiiHHIIiiII", data, 14)
    if bisize != 40 or planes != 1 or compression != 0:
        raise ValueError("BITMAPINFOHEADER must be 40 bytes, 1 plane, BI_RGB")
    if width != BMPWIDTH or height not in (BMPHEIGHT, -BMPHEIGHT):
        raise ValueError(f"size must be 2048x2048, is {width}x{height}")
    if bpp != 1:
        raise ValueError(f"verifier only handles 1 bpp files (file has {bpp} bpp)")
    if imagesize not in (0, BMPDATASIZE):
        raise ValueError(f"biSizeImage {imagesize} is not 0 or {BMPDATASIZE}")
    if offset < 54 or offset + BMPDATASIZE > len(data):
        raise ValueError("bad bfOffBits or truncated pixel data")
    # np21w ignores the palette of a 1 bpp FONT.BMP and treats bit 0 as a glyph pixel;
    # a palette other than {black, white} would mean the image is drawn inverted.
    if clrused not in (0, 2) or offset < 62 or data[54:57] != b"\0\0\0" \
            or data[58:61] != b"\xff\xff\xff":
        print("warning: palette is not {0: black, 1: white}; np21w ignores it, "
              "glyphs may appear inverted", file=sys.stderr)
    pixels = data[offset:offset + BMPDATASIZE]
    if height < 0:                                   # top-down file: convert to bottom-up
        pixels = b"".join(pixels[y * BMPLINESIZE:(y + 1) * BMPLINESIZE]
                          for y in range(BMPHEIGHT - 1, -1, -1))
    return pixels


def pc98ankcpy(rom, dst, src, first, last):
    """8x16 ANK codes [first, last) from the image to rom[dst...] (16 bytes per code)."""
    for ank in range(first, last):
        p = BMPDATASIZE - BMPLINESIZE + ank
        for y in range(FONTYSIZE):
            rom[dst + y] = ~src[p - y * BMPLINESIZE] & 0xff
        dst += FONTYSIZE


def pc98knjcpy(rom, src, first, last):
    """2-byte characters of JIS rows [first, last) + 0x20 from the image into the ROM."""
    for i in range(first, last):
        p = BMPDATASIZE + (i << 1) - (FONTYSIZE + 1) * BMPLINESIZE
        q = 0x1000 + (i << 4)
        for j in range(1, 0x80):
            for k in range(FONTYSIZE):
                rom[q + k] = ~src[p - k * BMPLINESIZE] & 0xff
                rom[q + 0x800 + k] = ~src[p + 1 - k * BMPLINESIZE] & 0xff
            if j < 0x7f:
                p -= FONTYSIZE * BMPLINESIZE
                q += 0x1000


def load_rom(path):
    """Emulated CG ROM filled from the file like fontpc98_read() (16-dot parts only)."""
    src = pc98readbmp(path)
    rom = bytearray(FONTMEMORYSIZE)
    pc98ankcpy(rom, 0x80000, src, 0x00, 0x80)
    pc98ankcpy(rom, 0x80800, src, 0x80, 0x100)
    for first, last in KNJ_RANGES:
        pc98knjcpy(rom, src, first, last)
    return rom


def glyph_ank(rom, code):
    """8-pixel wide rows of an ANK character."""
    return [(rom[0x80000 + code * 16 + y], 8) for y in range(16)]


def glyph_jis(rom, jis):
    """Rows of a 2-byte character as (bits, width): 16 wide, or 8 for rows 0x29-0x2b."""
    addr = ((jis & 0x7f) << 12) + (((jis >> 8) - 0x20) << 4)
    if 0x29 <= jis >> 8 <= 0x2b:
        return [(rom[addr + y], 8) for y in range(16)]
    return [(rom[addr + y] << 8 | rom[addr + 0x800 + y], 16) for y in range(16)]


def sjis_to_jis(s1, s2):
    """Shift_JIS byte pair to JIS code."""
    row = (s1 - (0x70 if s1 < 0xa0 else 0xb0)) * 2 - (s2 < 0x9f)
    cell = s2 - (0x1f if s2 < 0x80 else 0x20 if s2 < 0x9f else 0x7e)
    return row << 8 | cell


def char_glyph(rom, ch):
    """(label, rows) for one character of text."""
    if ch in "¥‾":
        code = 0x5c if ch == "¥" else 0x7e
        return f"ANK {code:02x}", glyph_ank(rom, code)
    data = ch.encode("cp932")
    if len(data) == 1:
        return f"ANK {data[0]:02x}", glyph_ank(rom, data[0])
    jis = sjis_to_jis(data[0], data[1])
    return f"JIS {jis:04x}", glyph_jis(rom, jis)


def render(glyphs):
    """Print glyphs side by side; returns False if any glyph is blank."""
    ok = True
    for label, rows in glyphs:
        if not any(bits for bits, _ in rows):
            print(f"  {label}: BLANK")
            ok = False
    print("  " + " ".join(label.ljust(rows[0][1]) for label, rows in glyphs))
    for y in range(16):
        line = []
        for _, rows in glyphs:
            bits, width = rows[y]
            line.append("".join("#" if bits >> (width - 1 - x) & 1 else "." for x in range(width)))
        print("  " + " ".join(line))
    return ok


def stats(rom):
    """Print how many glyphs of each loaded range are non-blank."""
    ank = sum(1 for code in range(256) if any(bits for bits, _ in glyph_ank(rom, code)))
    print(f"non-blank ANK 8x16 glyphs: {ank}/256")
    names = ("rows 0x21-0x4f (symbols, kana, level 1)", "rows 0x50-0x75 (level 2)",
             "rows 0x78-0x7f (extensions)")
    for name, (first, last) in zip(names, KNJ_RANGES):
        n = sum(1 for ku in range(first, last) for cell in range(0x21, 0x7f)
                if any(bits for bits, _ in glyph_jis(rom, (ku + 0x20) << 8 | cell)))
        print(f"non-blank 2-byte glyphs, {name}: {n}")


def parse_code(text):
    """argparse type for --jis: hex ANK code 00-ff or JIS code 2121-7f7e."""
    try:
        code = int(text, 16)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not a hex code: {text}")
    if code >= 0x100 and not (0x21 <= code >> 8 <= 0x7f and 0x21 <= code & 0xff <= 0x7e):
        raise argparse.ArgumentTypeError(f"not an ANK (00-ff) or JIS (2121-7f7e) code: {text}")
    return code


def main():
    ap = argparse.ArgumentParser(description="Verify an np21w FONT.BMP by rendering text.")
    ap.add_argument("font", help="FONT.BMP to check")
    ap.add_argument("text", nargs="*", help=f"text to render (default: {' '.join(DEFAULT_TEXT)})")
    ap.add_argument("--jis", nargs="*", default=[], metavar="CODE", type=parse_code,
                    help="also render raw JIS codes (hex, e.g. 2c24) or ANK codes (00-ff)")
    args = ap.parse_args()

    try:
        rom = load_rom(args.font)
    except (OSError, ValueError) as e:
        print(f"{args.font}: rejected: {e}")
        return 1
    print(f"{args.font}: accepted by the np21w loader logic")
    stats(rom)

    ok = True
    for text in args.text or DEFAULT_TEXT:
        print(f"\n\"{text}\"")
        try:
            glyphs = [char_glyph(rom, ch) for ch in text]
        except UnicodeEncodeError as e:
            print(f"  cannot encode in Shift_JIS: {e}")
            ok = False
            continue
        ok &= render(glyphs)
    if args.jis:
        print("\nraw codes")
        ok &= render([(f"ANK {c:02x}", glyph_ank(rom, c)) if c < 0x100 else
                      (f"JIS {c:04x}", glyph_jis(rom, c)) for c in args.jis])
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
