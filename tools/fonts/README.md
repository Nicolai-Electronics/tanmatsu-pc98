# Public-domain source fonts for FONT.BMP

`tools/mkfont.py` builds the emulator's `FONT.BMP` from these fonts (see `tools/README-fonts.md`).
They are copied unchanged from the Debian source archives below. Only the license texts were
converted from EUC-JP to UTF-8. The fonts are not compiled into the firmware.

| File | Font | Used as |
|---|---|---|
| `shinonome/shnm8x16r.bdf` | Shinonome Gothic 8x16, JIS X 0201 | `--ank` |
| `shinonome/shnmk16.bdf` | Shinonome Gothic 16x16, JIS X 0208 | `--kanji` |
| `jisx0213/jiskan16-2004-1.bdf.gz` | jiskan16-2004, JIS X 0213 plane 1 | `--extra-kanji` |
| `jisx0213/jiskan16-2000-2.bdf.gz` | jiskan16-2000, JIS X 0213 plane 2 | `--extra-kanji` |

## Sources

- **Shinonome (東雲) 0.9.11**, Yasuyuki Furukawa and the Electronic Font Open Laboratory (/efont/),
  http://openlab.ring.gr.jp/efont/shinonome/. Files `bdf/shnm8x16r.bdf` and `bdf/shnmk16.bdf` of
  http://deb.debian.org/debian/pool/main/x/xfonts-shinonome/xfonts-shinonome_0.9.11.orig.tar.gz
  (SHA-256 `b5527bbd77a4d8df66c938015c3c85f75da488cfd4d3d9366f6563b090b32895`).
- **jiskan16 2004-1 / 2000-2**, Toshiyuki Imamura and HANATAKA Shinya,
  http://www12.ocn.ne.jp/~imamura/jisx0213.html. Files of
  http://deb.debian.org/debian/pool/main/x/xfonts-jisx0213/xfonts-jisx0213_0+20040511.orig.tar.gz
  (SHA-256 `da3efbf9b06cb4355b8e9b960b36e61d0e35e1a1f918f07489a1dcb937b18c56`).

SHA-256 of the files:

```
26eae5a2a057c5756b26f6343f235c0967996e6c1316eff38b94ccc31396d078  shinonome/shnm8x16r.bdf
9965accd5bdbe03bf9395b8dd26dfa4465f4ffa6e9f447c5cb8258644fa1f468  shinonome/shnmk16.bdf
d79a57b81d3626414cb207eafec8d7b94fc2e7efabb5dce9d3ae58416e82ea3d  jisx0213/jiskan16-2004-1.bdf.gz
14d5db8001d4f289df98ce1371f782e81add21281bf4b7f8cd7041cb1c6306cd  jisx0213/jiskan16-2000-2.bdf.gz
```

## Licenses

Both are public domain; modification, conversion, embedding and redistribution are allowed.
- Shinonome: `shinonome/LICENSE`. Japanese law does not allow giving up copyright, so the authors
  listed in `shinonome/AUTHORS` declare that they will not exercise their rights.
- jiskan16: `jisx0213/LICENSE`, the statement of the upstream page.
