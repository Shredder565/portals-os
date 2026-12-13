#!/usr/bin/env python3
"""Make src/font.bin: the glyphs portals-splash draws its text with.

    python3 rust/splash/tools/make-font.py [FONT.ttf] > rust/splash/src/font.bin

Run once by a developer (Pillow); the result is committed, so building the
splash needs no font or Python. Default font: Noto Sans Regular (SIL Open Font
License 1.1), the font of the Portals desktop.

Format (little endian):
    "PSF\\x01"  u16 em_px  u16 ascent  u16 descent  u16 glyph_count  u32 kern_count
    glyph_count x { u32 codepoint, i16 left, i16 top (from the baseline, up),
                    u16 width, u16 height, u16 advance (1/64 px), u32 offset }
    kern_count  x { u32 left_cp, u32 right_cp, i16 adjust (1/64 px) }
    4-bit coverage, two pixels a byte (high nibble first), rows padded to bytes
"""
import os
import struct
import sys

from PIL import Image, ImageDraw, ImageFont

EM = 48
CHARS = ([chr(c) for c in range(0x20, 0x7F)] + [chr(c) for c in range(0xA0, 0x100)]
         + list("‘’“”–—…•"))
FONTS = ["/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
         "/usr/share/fonts/truetype/google-fonts/ofl/opensans/OpenSans[wdth,wght].ttf",
         "/usr/share/fonts/truetype/open-sans/OpenSans-Regular.ttf"]
KERN = [chr(c) for c in range(0x20, 0x7F)] + list("’")


def main():
    paths = sys.argv[1:] or FONTS
    path = next(p for p in paths if os.path.isfile(p))
    font = ImageFont.truetype(path, EM)
    try:
        font.set_variation_by_name("Regular")
    except (OSError, ValueError):
        pass   # not a variable font
    ascent, descent = font.getmetrics()
    glyphs, data = [], bytearray()
    for ch in CHARS:
        adv = round(font.getlength(ch) * 64)
        box = font.getbbox(ch, anchor="ls")
        if box[2] <= box[0] or box[3] <= box[1]:
            glyphs.append((ord(ch), 0, 0, 0, 0, adv, len(data)))
            continue
        w, h = box[2] - box[0], box[3] - box[1]
        img = Image.new("L", (w, h), 0)
        ImageDraw.Draw(img).text((-box[0], -box[1]), ch, font=font, fill=255, anchor="ls")
        off = len(data)
        px = img.load()
        for y in range(h):
            row = [(px[x, y] * 15 + 127) // 255 for x in range(w)]
            if w % 2:
                row.append(0)
            data += bytes((row[i] << 4) | row[i + 1] for i in range(0, len(row), 2))
        glyphs.append((ord(ch), box[0], -box[1], w, h, adv, off))
    kerns = []
    for a in KERN:
        for b in KERN:
            k = round((font.getlength(a + b) - font.getlength(a) - font.getlength(b)) * 64)
            if abs(k) >= 8:
                kerns.append((ord(a), ord(b), k))
    out = bytearray(b"PSF\x01")
    out += struct.pack("<HHHHI", EM, ascent, descent, len(glyphs), len(kerns))
    for g in glyphs:
        out += struct.pack("<IhhHHHI", *g)
    for k in kerns:
        out += struct.pack("<IIh", *k)
    out += data
    sys.stdout.buffer.write(out)


if __name__ == "__main__":
    main()
