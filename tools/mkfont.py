#!/usr/bin/env python3
"""Build a PC-98 character ROM image for np21w (FONT.BMP) from free BDF bitmap fonts.

usage: tools/mkfont.py --ank shnm8x16r.bdf --kanji shnmk16.bdf
                       [--extra-kanji jiskan16-2004-1.bdf.gz ...] [-o FONT.BMP]

Without a font ROM np21w only has its built-in 8x8 ANK font, so Japanese text is unreadable.
Real FONT.ROM dumps are copyrighted; this tool produces the same 16-dot glyph set from
freely licensed fonts (e.g. the public domain Shinonome / jiskan16 fonts, see
tools/README-fonts.md).

Output format: exactly what np21w's font/fontmake.c (makepc98bmp) writes and
font/fontpc98.c (fontpc98_read) loads: a 2048x2048 monochrome BMP, bottom-up, palette
{0: black, 1: white}, glyph pixels black (bit 0).  The image is a grid of 16x16 cells:

    ANK 8x16 code c (0x00-0xff):   x = c * 8,               y = 0
    JIS code (h, l) (0x2121-...):  x = (h - 0x20) * 16,     y = l * 16

The glyph set follows makepc98bmp (np21w built-in replacement font variant):
    ANK 0x20-0x7e, 0xa1-0xdf      JIS X 0201 font (--ank): roman with yen sign, half-width kana
    ANK 0x00-0x1f, 0x80-0x9f,     PC-98 graphic characters from np21w's built-in tables
        0xe0-0xff                 (font/fontdata.res, BSD licensed, part of the emulator core)
    JIS rows 0x21-0x7c            16x16 kanji font (--kanji, JIS X 0208), in the PC-98 (JIS C
                                  6226-1978) code order and only for codes a PC-98 ROM defines
    JIS row 0x2d (NEC row 13) and NEC-selected IBM extensions (rows 0x79-0x7c): looked up by
                                  Unicode in --kanji and the --extra-kanji fonts (JIS X 0213)
    JIS rows 0x29-0x2b (half-width 2-byte characters) and 0x2c24-0x2c6f (NEC box drawing):
                                  np21w's built-in tables
The 8x8 ANK font is not part of FONT.BMP; np21w always uses its built-in one.

Python 3 standard library only.  Input fonts may be gzip compressed (.gz).
"""
import argparse
import gzip
import re
import struct
import sys
import unicodedata
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_FONTDATA = ROOT / "components" / "np2" / "np21w" / "font" / "fontdata.res"

BMP_SIZE = 2048                      # width and height in pixels
BMP_LINE = BMP_SIZE // 8             # bytes per scanline (1 bpp)
BMP_DATA = BMP_LINE * BMP_SIZE       # 524288 bytes of pixel data
CELL = 16

# ---- PC-98 code set rules, ported from np21w font/fontmake.c (BSD-3, NP2 developer team) ----

# Per JIS row 0x22-0x2d: [from, to) ranges of (cell - 0x20) that a PC-98 ROM leaves empty.
PC98_GAPS = {
    0x22: ((0x0f, 0x5f),),
    0x23: ((0x01, 0x10), (0x1a, 0x21), (0x3b, 0x41), (0x5b, 0x5f)),
    0x24: ((0x54, 0x5f),),
    0x25: ((0x57, 0x5f),),
    0x26: ((0x19, 0x21), (0x39, 0x5f)),
    0x27: ((0x22, 0x31), (0x52, 0x5f)),
    0x28: ((0x01, 0x5f),),
    0x29: ((0x01, 0x5f),),
    0x2a: ((0x01, 0x5f),),
    0x2b: ((0x01, 0x5f),),
    0x2c: ((0x01, 0x5f),),
    0x2d: ((0x1f, 0x20), (0x37, 0x3f), (0x5d, 0x5f)),
}
PC98_EMPTY_ROWS = {0x2e, 0x2f, 0x74, 0x75, 0x76, 0x77, 0x78, 0x7d, 0x7e, 0x7f}

# The PC-98 ROM uses the JIS C 6226-1978 order; JIS X 0208-1983/1990 fonts swapped these.
JIS78_SWAPS = (
    (0x3646, 0x7421), (0x4b6a, 0x7422), (0x4d5a, 0x7423), (0x596a, 0x7424),
    (0x724d, 0x3033), (0x7274, 0x3229), (0x695a, 0x3342), (0x5978, 0x3349),
    (0x635e, 0x3376), (0x5e75, 0x3443), (0x6b5d, 0x3452), (0x7074, 0x375b),
    (0x6268, 0x395c), (0x6922, 0x3c49), (0x7057, 0x3f59), (0x6c4d, 0x4128),
    (0x5464, 0x445b), (0x626a, 0x4557), (0x5b6d, 0x456e), (0x5e39, 0x4573),
    (0x6d6e, 0x4676), (0x6a24, 0x4768), (0x5b58, 0x4930), (0x5056, 0x4b79),
    (0x692e, 0x4c79), (0x6446, 0x4f36),
)
JIS78_MAP = {a: b for a, b in JIS78_SWAPS} | {b: a for a, b in JIS78_SWAPS}

# Rows whose characters are NEC/IBM extensions (not JIS X 0208): looked up by Unicode.
NEC_ROWS = {0x2d, 0x79, 0x7a, 0x7b, 0x7c}

# Rows of JIS X 0213 plane 2.  Python's euc_jis_2004 codec also emits JIS X 0212 codes with
# the same 0x8f prefix; those use other rows and must not be taken for plane 2 codes.
JISX0213_PLANE2_ROWS = {0x21, 0x23, 0x24, 0x25, 0x28, 0x2c, 0x2d, 0x2e, 0x2f, *range(0x6e, 0x7f)}


def pc98_defined(jis):
    """True if a PC-98 ROM has a glyph for this JIS code (ispc98jis() in fontmake.c)."""
    row, cell = jis >> 8, jis & 0xff
    if row in PC98_EMPTY_ROWS:
        return False
    if row == 0x4f:
        return cell < 0x54
    if row == 0x7c:
        return cell not in (0x6f, 0x70)
    return not any(lo <= cell - 0x20 < hi for lo, hi in PC98_GAPS.get(row, ()))


def jis_to_sjis(jis):
    """JIS X 0208 code to the two Shift_JIS bytes."""
    row, cell = jis >> 8, jis & 0xff
    s1 = ((row + 1) >> 1) + (0x70 if row <= 0x5e else 0xb0)
    if row & 1:
        s2 = cell + 0x1f + (cell >= 0x60)
    else:
        s2 = cell + 0x7e
    return bytes((s1, s2))


# ---- BDF reader ----

class BdfFont:
    """Monospaced BDF font; glyphs are rasterized on demand into a fixed cell."""

    def __init__(self, path):
        self.path = Path(path)
        opener = gzip.open if self.path.suffix == ".gz" else open
        with opener(self.path, "rt", encoding="latin-1") as f:
            lines = f.read().splitlines()
        props = {}
        self.glyphs = {}
        i = 0
        try:
            while i < len(lines):
                key, _, value = lines[i].partition(" ")
                if key == "STARTCHAR":
                    i = self._read_char(lines, i + 1)
                    continue
                if key in ("FONT_ASCENT", "FONT_DESCENT", "CHARSET_REGISTRY", "CHARSET_ENCODING",
                           "FONTBOUNDINGBOX"):
                    props[key] = value.strip().strip('"')
                i += 1
            fbb = [int(v) for v in props["FONTBOUNDINGBOX"].split()]
            self.ascent = int(props.get("FONT_ASCENT", fbb[1] + fbb[3]))
            self.descent = int(props.get("FONT_DESCENT", -fbb[3]))
        except (KeyError, ValueError, IndexError) as e:
            raise SystemExit(f"{self.path}:{i + 1}: not a valid BDF font ({e!r})")
        self.charset = (props.get("CHARSET_REGISTRY", "").upper(),
                        props.get("CHARSET_ENCODING", ""))
        if not self.glyphs:
            raise SystemExit(f"{self.path}: no glyphs found")

    def _read_char(self, lines, i):
        """Parse one STARTCHAR..ENDCHAR block starting after STARTCHAR; returns next index."""
        code, bbx, rows = None, None, None
        while i < len(lines):
            line = lines[i]
            i += 1
            if line.startswith("ENCODING "):
                code = int(line.split()[1])
            elif line.startswith("BBX "):
                bbx = [int(v) for v in line.split()[1:5]]
            elif line == "BITMAP":
                rows = []
                while i < len(lines) and lines[i] != "ENDCHAR":
                    hexrow = lines[i].strip()
                    rows.append((int(hexrow, 16), len(hexrow) * 4) if hexrow else (0, 0))
                    i += 1
            elif line == "ENDCHAR":
                break
        if code is not None and code >= 0 and bbx and rows is not None:
            self.glyphs[code] = (bbx, rows)
        return i

    def raster(self, code, width, height=CELL):
        """Glyph as `height` ints of `width` bits (MSB = leftmost pixel), or None if absent.

        The glyph is placed on the font baseline; a font smaller than the cell is
        centered vertically."""
        entry = self.glyphs.get(code)
        if entry is None:
            return None
        (w, h, xoff, yoff), rows = entry
        top = (height - (self.ascent + self.descent)) // 2 + self.ascent - (yoff + h)
        out = [0] * height
        mask = (1 << width) - 1
        for r, (value, nbits) in enumerate(rows[:h]):
            y = top + r
            if not 0 <= y < height:
                continue
            # BDF rows are left aligned and padded to whole bytes; shift pixel 0 to `xoff`.
            shift = width - xoff - nbits
            out[y] = (value << shift if shift >= 0 else value >> -shift) & mask
        return out


class KanjiSource:
    """A 16x16 BDF font addressed by JIS code or by Unicode character."""

    def __init__(self, path):
        self.font = BdfFont(path)
        registry, encoding = self.font.charset
        if registry.startswith("JISX0208"):
            self.codec, self.plane = "euc_jp", 1
        elif registry.startswith("JISX0213") and encoding in ("1", "2"):
            self.codec, self.plane = "euc_jis_2004", int(encoding)
        else:
            raise SystemExit(f"{path}: unsupported kanji charset {registry}-{encoding} "
                             "(need JISX0208 or JISX0213 plane 1/2)")

    def by_jis(self, jis):
        """Glyph for a JIS X 0208 code (JIS X 0213 plane 1 is a superset with equal codes)."""
        return self.font.raster(jis, CELL) if self.plane == 1 else None

    def by_char(self, ch):
        try:
            data = ch.encode(self.codec)
        except UnicodeEncodeError:
            return None
        if self.plane == 1 and len(data) == 2 and data[0] >= 0xa1:
            return self.font.raster((data[0] & 0x7f) << 8 | (data[1] & 0x7f), CELL)
        if (self.plane == 2 and len(data) == 3 and data[0] == 0x8f
                and (data[1] & 0x7f) in JISX0213_PLANE2_ROWS):
            return self.font.raster((data[1] & 0x7f) << 8 | (data[2] & 0x7f), CELL)
        return None


# ---- np21w built-in glyph tables ----

def load_fontdata(path):
    """Parse the `const UINT8 name[] = {...};` tables of np21w font/fontdata.res."""
    try:
        text = Path(path).read_text(encoding="latin-1")
    except OSError as e:
        raise SystemExit(f"cannot read np21w font tables: {e}")
    tables = {}
    for m in re.finditer(r"const\s+UINT8\s+(\w+)\s*\[[^\]]*\]\s*=\s*\{(.*?)\};", text, re.S):
        body = re.sub(r"//[^\n]*|/\*.*?\*/", "", m.group(2), flags=re.S)
        tables[m.group(1)] = bytes(int(v, 0) for v in re.findall(r"0[xX][0-9a-fA-F]+|\d+", body))
    sizes = {"fontdata_16": 3 * 32 * 16, "fontdata_29": 94 * 16, "fontdata_2a": 94 * 16,
             "fontdata_2b": 94 * 16, "fontdata_2c": 76 * 16 * 2}
    for name, size in sizes.items():
        if len(tables.get(name, b"")) != size:
            raise SystemExit(f"{path}: table {name} missing or not {size} bytes")
    return tables


# ---- FONT.BMP image ----

class FontImage:
    """2048x2048 1 bpp image, stored top-down in memory; 1 bits are glyph pixels."""

    def __init__(self):
        self.pix = bytearray(BMP_DATA)

    def put(self, x, y, rows, width):
        """Draw a glyph (rows of `width` bits) with its top-left pixel at (x, y)."""
        nbytes = width // 8
        for r, bits in enumerate(rows):
            pos = (y + r) * BMP_LINE + x // 8
            self.pix[pos:pos + nbytes] = bits.to_bytes(nbytes, "big")

    def put_ank(self, code, rows):
        self.put(code * 8, 0, rows, 8)

    def put_jis(self, jis, rows, width=CELL):
        self.put(((jis >> 8) - 0x20) * CELL, (jis & 0xff) * CELL, rows, width)

    def save(self, path):
        palette = bytes((0, 0, 0, 0, 255, 255, 255, 0))
        offset = 14 + 40 + len(palette)
        header = struct.pack("<2sIHHI", b"BM", offset + BMP_DATA, 0, 0, offset)
        info = struct.pack("<IiiHHIIiiII", 40, BMP_SIZE, BMP_SIZE, 1, 1, 0, BMP_DATA, 0, 0, 2, 2)
        with open(path, "wb") as f:
            f.write(header + info + palette)
            # Bottom-up scanlines; inverted because glyph pixels are palette index 0 (black).
            for y in range(BMP_SIZE - 1, -1, -1):
                line = self.pix[y * BMP_LINE:(y + 1) * BMP_LINE]
                f.write(bytes(b ^ 0xff for b in line))


def build(ank, kanji_sources, tables):
    """Fill a FontImage; returns it plus a dict of statistics."""
    img = FontImage()
    stats = {"ank": 0, "ank_missing": [], "kanji": 0, "kanji_missing": [], "builtin": 0}

    # ANK 8x16: JIS X 0201 roman and half-width katakana from the source font.
    for code in list(range(0x20, 0x7f)) + list(range(0xa1, 0xe0)):
        rows = ank.raster(code, 8)
        if rows is None:
            stats["ank_missing"].append(code)
            continue
        img.put_ank(code, rows)
        stats["ank"] += 1

    # ANK 8x16: PC-98 graphic characters (np21w built-in, 32 glyphs per block).
    data16 = tables["fontdata_16"]
    for block, first in enumerate((0x00, 0x80, 0xe0)):
        for n in range(32):
            glyph = data16[(block * 32 + n) * 16:(block * 32 + n + 1) * 16]
            img.put_ank(first + n, list(glyph))
            stats["builtin"] += 1

    # 16x16 kanji and symbols.
    for row in range(0x21, 0x80):
        for cell in range(0x21, 0x7f):
            jis = row << 8 | cell
            if not pc98_defined(jis):
                continue
            if row in NEC_ROWS:
                rows = lookup_char(kanji_sources, jis_to_sjis(jis))
            else:
                src = JIS78_MAP.get(jis, jis)
                rows = next((g for s in kanji_sources if (g := s.by_jis(src))), None)
            if rows is None:
                stats["kanji_missing"].append(jis)
                continue
            img.put_jis(jis, rows)
            stats["kanji"] += 1

    # Half-width 2-byte characters (rows 0x29-0x2b, left half only) and NEC box drawing.
    for row, name in ((0x29, "fontdata_29"), (0x2a, "fontdata_2a"), (0x2b, "fontdata_2b")):
        data = tables[name]
        for n in range(94):
            img.put_jis(row << 8 | (0x21 + n), list(data[n * 16:(n + 1) * 16]), 8)
            stats["builtin"] += 1
    data2c = tables["fontdata_2c"]
    for n in range(76):
        glyph = data2c[n * 32:(n + 1) * 32]
        img.put_jis(0x2c24 + n, [glyph[2 * y] << 8 | glyph[2 * y + 1] for y in range(16)])
        stats["builtin"] += 1
    return img, stats


def lookup_char(sources, sjis):
    """Glyph for a Shift_JIS (CP932) NEC/IBM extension character, searched by Unicode."""
    try:
        ch = sjis.decode("cp932")
    except UnicodeDecodeError:
        return None
    candidates = [ch]
    compat = unicodedata.normalize("NFKC", ch)
    if len(compat) == 1 and compat != ch:
        candidates.append(compat)          # e.g. U+FFE2 FULLWIDTH NOT SIGN -> U+00AC
    for c in candidates:
        for s in sources:
            rows = s.by_char(c)
            if rows:
                return rows
    return None


def main():
    ap = argparse.ArgumentParser(description="Build an np21w FONT.BMP from free BDF fonts.")
    ap.add_argument("--ank", required=True,
                    help="8x16 JIS X 0201 BDF font (roman + half-width kana), e.g. shnm8x16r.bdf")
    ap.add_argument("--kanji", required=True,
                    help="16x16 JIS X 0208 BDF font, e.g. shnmk16.bdf")
    ap.add_argument("--extra-kanji", action="append", default=[], metavar="BDF",
                    help="additional 16x16 JIS X 0208/0213 BDF font for NEC row 13 and the "
                         "NEC-selected IBM extensions (repeatable), e.g. jiskan16-2004-1.bdf.gz")
    ap.add_argument("--fontdata", default=str(DEFAULT_FONTDATA),
                    help="np21w font/fontdata.res with the built-in PC-98 graphic glyphs "
                         "(default: %(default)s)")
    ap.add_argument("-o", "--output", default="FONT.BMP", help="output file (default: %(default)s)")
    args = ap.parse_args()

    ank = BdfFont(args.ank)
    if ank.charset[0] != "JISX0201.1976":
        print(f"warning: {args.ank} is {ank.charset[0]}, expected JISX0201.1976 "
              "(0x5c should be the yen sign, 0xa1-0xdf half-width kana)", file=sys.stderr)
    sources = [KanjiSource(args.kanji)] + [KanjiSource(p) for p in args.extra_kanji]
    tables = load_fontdata(args.fontdata)

    img, stats = build(ank, sources, tables)
    img.save(args.output)

    def codes(lst):
        shown = " ".join(f"{c:x}" for c in lst[:24])
        return shown + (" ..." if len(lst) > 24 else "")

    print(f"wrote {args.output} ({Path(args.output).stat().st_size} bytes)")
    print(f"  ANK glyphs from {Path(args.ank).name}: {stats['ank']}")
    print(f"  16x16 glyphs from kanji fonts: {stats['kanji']}")
    print(f"  glyphs from np21w built-in tables: {stats['builtin']}")
    if stats["ank_missing"]:
        print(f"  ANK codes without glyph (left blank): {codes(stats['ank_missing'])}")
    if stats["kanji_missing"]:
        print(f"  JIS codes without glyph (left blank, {len(stats['kanji_missing'])}): "
              f"{codes(stats['kanji_missing'])}")


if __name__ == "__main__":
    main()
