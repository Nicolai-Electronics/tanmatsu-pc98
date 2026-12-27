# PC-98 font (kanji/ANK) for the emulator

The PC-98 has its character set in a font ROM. Without that ROM the np21w core only has a
built-in 8x8 ANK font: Japanese text (kana, kanji) shows up blank or as garbage. Real
`FONT.ROM` dumps are copyrighted. `tools/mkfont.py` builds a replacement from free
(public domain) bitmap fonts.

## Result

| File | Size | SD card location |
|------|------|------------------|
| `FONT.BMP` | 524,350 bytes | `/sd/pc98/FONT.BMP` (folder `pc98/` in the root of the SD card) |

The launcher installs a copy in the app folder (`/sd/apps/nl.nicolaielectronics.pc98/FONT.BMP`); the
emulator uses it when `/sd/pc98/` has no `FONT.BMP`. To use another one, copy it to `/sd/pc98/` and
restart the emulator. The font is loaded only once, at start-up
(`pccore_init()` → `font_load()`), so a PC-98 reset does not reload it.

## How np21w finds fonts

`font_load()` (components/np2/np21w/font/font.c) looks in the data folder (`/sd/pc98/`,
set with `file_setcd()` in emu.c), and for a file that is not there in the app folder
(`file_setappcd()`). Each step only loads the parts that are still missing:

1. the file in `np2cfg.fontfile` (empty in this port),
2. `FONT.BMP`: 8x16 ANK and 16x16 kanji (np2's own format, written by this tool),
3. `FONT.ROM`: Virtual98 format, 8x8 ANK, 8x16 ANK and kanji (e.g. a real ROM dump),
4. `PC88.FNT`, then `font.tmp` (np2 makes `font.tmp` from a host TrueType font; the
   port has no font renderer, so nothing is made on the device).

The 8x8 ANK font is never part of `FONT.BMP`; np21w then keeps its built-in 8x8 font
(all 256 codes). If you also have a real `FONT.ROM`, `FONT.BMP` takes priority for the
16-dot glyphs. To use the ROM dump for all glyphs, delete `/sd/pc98/FONT.BMP` and put an empty
file named `FONT.BMP` there: it hides the copy in the app folder and loads nothing.

## FONT.BMP format

A 2048x2048 1-bit BMP, stored bottom-up, palette {0: black, 1: white}. Glyph pixels are
black. The image is a grid of 16x16 cells:

- ANK (8x16) code `c`: x = `c * 8`, y = 0
- JIS code (`h`, `l`): x = `(h - 0x20) * 16`, y = `l * 16`; rows 0x29-0x2b are
  half-width and only use the left 8 pixels.

`fontpc98_read()` copies JIS rows 0x21-0x75 and 0x78-0x7f into the CG ROM. Rows
0x76/0x77 hold user-defined characters (gaiji). Programs write those to RAM, so the file
leaves them empty.

## Glyph sources

The tool follows np21w's own generator (`makepc98bmp()` in font/fontmake.c), but takes its
glyphs from BDF fonts instead of a Windows font:

| Codes | Source |
|-------|--------|
| ANK 0x20-0x7e, 0xa1-0xdf | `--ank`: Shinonome `shnm8x16r.bdf` (JIS X 0201: 0x5c = ¥, 0x7e = ‾, half-width kana) |
| ANK 0x00-0x1f, 0x80-0x9f, 0xe0-0xff | PC-98 graphic characters from np21w's built-in tables (`font/fontdata.res`) |
| JIS X 0208 rows 0x21-0x7c | `--kanji`: Shinonome `shnmk16.bdf` (Gothic; `shnmk16min.bdf` is Mincho) |
| NEC row 13 (0x2d21-0x2d7c: ①, Ⅰ, ㍉, ...) and NEC-selected IBM extensions (0x7921-0x7c7e) | looked up by Unicode (via CP932) in `--kanji`, then in the `--extra-kanji` fonts: `jiskan16-2004-1` (JIS X 0213 plane 1) and `jiskan16-2000-2` (plane 2) |
| Half-width 2-byte characters (rows 0x29-0x2b), NEC box drawing (0x2c24-0x2c6f) | np21w's built-in tables |

The mapping copies the PC-98 ROM as np21w models it:

- Kanji use the PC-98's JIS C 6226-1978 code order. The 22 character pairs that JIS X
  0208-1983 swapped, plus the 4 characters it moved to row 0x74, are swapped back. For
  example, 0x3033 shows 鰺 and 0x724d shows 鯵.
- Codes that a PC-98 ROM does not define stay empty, as in np21w's `ispc98jis()`. This
  covers the row 2 symbols added in 1983, the JIS X 0208 box drawing row 8 (the PC-98 has
  its own in row 0x2c), and rows 0x74-0x78 and 0x7d-0x7f.
- Characters missing from all source fonts stay empty: ∑ (0x2d74) and 73 of the 374 IBM
  extension kanji, which are not in JIS X 0213. `mkfont.py` lists them.

## Generating

Python 3 standard library only. The inputs can be plain `.bdf` files or `.bdf.gz` files.
Downloaded archives are untrusted data: extract each into its own empty folder, and run
the tools with `python3 -I`.

```sh
F=~/neko/downloads/fonts
mkdir -p $F/shinonome/src $F/jisx0213/src $F/out
curl -L -o $F/shinonome/xfonts-shinonome_0.9.11.orig.tar.gz \
  http://deb.debian.org/debian/pool/main/x/xfonts-shinonome/xfonts-shinonome_0.9.11.orig.tar.gz
curl -L -o $F/jisx0213/xfonts-jisx0213_0+20040511.orig.tar.gz \
  http://deb.debian.org/debian/pool/main/x/xfonts-jisx0213/xfonts-jisx0213_0+20040511.orig.tar.gz
tar xzf $F/shinonome/xfonts-shinonome_0.9.11.orig.tar.gz -C $F/shinonome/src
tar xzf $F/jisx0213/xfonts-jisx0213_0+20040511.orig.tar.gz -C $F/jisx0213/src

S=$F/shinonome/src/xfonts-shinonome-0.9.11/bdf
J=$F/jisx0213/src/xfonts-jisx0213-0+20040511.orig
python3 -I tools/mkfont.py --ank $S/shnm8x16r.bdf --kanji $S/shnmk16.bdf \
    --extra-kanji $J/jiskan16-2004-1.bdf.gz --extra-kanji $J/jiskan16-2000-2.bdf.gz \
    -o $F/out/FONT.BMP
python3 -I tools/fontverify.py $F/out/FONT.BMP
```

SHA-256 of the archives used:
- `b5527bbd77a4d8df66c938015c3c85f75da488cfd4d3d9366f6563b090b32895` for
  `xfonts-shinonome_0.9.11.orig.tar.gz`
- `da3efbf9b06cb4355b8e9b960b36e61d0e35e1a1f918f07489a1dcb937b18c56` for
  `xfonts-jisx0213_0+20040511.orig.tar.gz`

The `--extra-kanji` fonts are optional. Without them, NEC row 13 and the IBM extensions
stay empty, except for the row-13 math symbols that also exist in JIS X 0208 row 2.
`--fontdata` points to np21w's `fontdata.res`. By default the tool reads the copy in this
repository.

`tools/fontverify.py FONT.BMP [text ...] [--jis 2c24 ...]` checks the file. It is a port
of np21w's loader (`pc98readbmp()`, `pc98ankcpy()`, `pc98knjcpy()`) and of the
text-display addressing. It loads the file into an emulated CG ROM, prints glyph
statistics, and draws the given text (default: `日本語 ｱｲｳ ABC ¥\~ ①Ⅰ㍉`) as ASCII art.
It exits with status 1 if the file is rejected or a requested character is blank.

## Licenses

- **Shinonome (東雲) fonts** 0.9.11, Yasuyuki Furukawa and the /efont/ project
  (http://openlab.ring.gr.jp/efont/shinonome/): **public domain**. The `LICENSE` file says
  that all font data is provided as Public Domain. The authors declare that they will not
  exercise their rights (Japanese law does not allow giving up copyright). Free
  modification, conversion to other formats, embedding and redistribution are allowed.
  There is no warranty.
- **jiskan16-2004-1 / jiskan16-2000-2**, Toshiyuki Imamura and HANATAKA Shinya
  (http://www12.ocn.ne.jp/~imamura/jisx0213.html, based on the X11 public domain fonts
  jiskan16/jisksp16): **public domain**. Anyone may use them without restriction, for
  commercial or non-commercial use, without asking for permission.
- **np21w built-in glyph tables** (`components/np2/np21w/font/fontdata.res`) and the
  mapping rules ported from `fontmake.c`: BSD 3-clause, (c) NP2 developer team. See
  `components/np2/np21w/LICENSES/LICENSE.TXT`.

The generated `FONT.BMP` can therefore be redistributed. Keep the np21w BSD notice with it
if you distribute it outside this project, because it contains the np21w graphic glyphs.
Source URLs, checksums and the original license texts are also recorded in
`~/neko/downloads/fonts/*/SOURCE.txt`.
