#!/usr/bin/env python3
"""mkassets.py - makes src/assets.h: the letters (Liberation Sans, SIL OFL) and icons of the graphical menu, as 4-bit masks.

The result is in the repository; run this only to change them. Needs python3-pil, rsvg-convert, Liberation Sans.
A mask: rows of 4-bit coverage, run-length packed: byte = value << 4 | (count - 1)."""
import io
import os
import subprocess

from PIL import Image, ImageDraw, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
FONT = subprocess.run(["fc-match", "-f", "%{file}", "Liberation Sans:style=Regular"], capture_output=True, text=True, check=True).stdout
EM, ICON = 40, 48
CHARS = [*range(0x20, 0x7F), *range(0xA1, 0x180), 0x2013, 0x2014, 0x2018, 0x2019, 0x201C, 0x201D, 0x2026]
LINE = 'fill="none" stroke="#fff" stroke-width="5" stroke-linecap="round" stroke-linejoin="round"'
ICONS = {
    "SHIELD": f'<path d="M32 8 L52 15 V31 C52 44 43 52 32 57 C21 52 12 44 12 31 V15 Z M23 32 L30 39 L42 25" {LINE}/>',
    "CHIP": f'<rect x="16" y="16" width="32" height="32" rx="6" {LINE}/><path d="M26 16V7M38 16V7M26 57V48M38 57V48M16 26H7M16 38H7M57 26H48M57 38H48" {LINE}/><rect x="27" y="27" width="10" height="10" rx="2" fill="#fff"/>',
    "SLIDERS": f'<path d="M8 18H34M46 18H56M8 32H16M28 32H56M8 46H36M48 46H56" {LINE}/><circle cx="40" cy="18" r="6" {LINE}/><circle cx="22" cy="32" r="6" {LINE}/><circle cx="42" cy="46" r="6" {LINE}/>',
    "WINDOW": f'<rect x="8" y="12" width="48" height="40" rx="6" {LINE}/><path d="M8 24H56" {LINE}/><path d="M16 18H17M24 18H25" {LINE}/>',
    "CLOCK": f'<path d="M14 20 A22 22 0 1 1 10 34 M14 9V21H26 M32 20V33L41 39" {LINE}/>',
    "POWER": f'<path d="M32 8V30M20 16A21 21 0 1 0 44 16" {LINE}/>',
    "LIST": f'<path d="M24 18H54M24 32H54M24 46H54M11 18H12M11 32H12M11 46H12" {LINE}/>',
}


def pack(im):
    px = [min(15, (v * 15 + 127) // 255) for v in im.getdata()]
    out, i = bytearray(), 0
    while i < len(px):
        n = 1
        while i + n < len(px) and px[i + n] == px[i] and n < 16:
            n += 1
        out.append(px[i] << 4 | n - 1)
        i += n
    return out


def main():
    font = ImageFont.truetype(FONT, EM)
    data, glyphs = bytearray(), []
    for c in CHARS:
        ch = chr(c)
        x0, y0, x1, y1 = font.getbbox(ch, anchor="ls")
        im = Image.new("L", (max(1, x1 - x0), max(1, y1 - y0)))
        ImageDraw.Draw(im).text((-x0, -y0), ch, font=font, fill=255, anchor="ls")
        glyphs.append((c, len(data), im.width, im.height, x0, -y0, round(font.getlength(ch) * 16)))
        data += pack(im)
    icons = []
    for name, body in ICONS.items():
        svg = f'<svg xmlns="http://www.w3.org/2000/svg" width="64" height="64" viewBox="0 0 64 64">{body}</svg>'
        png = subprocess.run(["rsvg-convert", "-w", str(ICON), "-h", str(ICON)], input=svg.encode(), capture_output=True, check=True).stdout
        icons.append((name, len(data)))
        data += pack(Image.open(io.BytesIO(png)).getchannel("A"))
    with open(os.path.join(HERE, "..", "src", "assets.h"), "w") as f:
        f.write("/* made by tools/mkassets.py - do not edit. Letters: Liberation Sans (SIL Open Font License 1.1). */\n")
        f.write(f"#define FONT_EM {EM}\n#define ICON_PX {ICON}\n#define NGLYPHS {len(glyphs)}\n")
        f.write("typedef struct { UINT16 ch; UINT16 adv16; UINT32 at; UINT8 w, h; signed char left, top; } Glyph;\n")
        f.write("static const Glyph glyphs[NGLYPHS] = {\n" + "".join(f"{{{c},{a},{o},{w},{h},{x},{y}}},\n" for c, o, w, h, x, y, a in glyphs) + "};\n")
        f.write("enum { ICON_LOGO, " + ", ".join("ICON_" + n for n, _ in icons) + " };\n")
        f.write("static const UINT32 icon_at[] = { 0, " + ", ".join(str(o) for _, o in icons) + " };\n")
        f.write(f"static const UINT8 masks[{len(data)}] = {{\n")
        for i in range(0, len(data), 32):
            f.write(",".join(map(str, data[i:i + 32])) + ",\n")
        f.write("};\n")
    print(len(glyphs), "letters,", len(icons), "icons,", len(data), "bytes")


main()
