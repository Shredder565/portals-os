#!/usr/bin/env python3
"""mkres.py OUTDIR - draws gres.ico (32x32 and 16x16, 32-bit with alpha) and
gres.bmp (48x24, 24-bit) for gres.rc. Standard library only."""
import struct, sys, os

out = sys.argv[1]
os.makedirs(out, exist_ok=True)

def icon_dib(n):
    """an orange disc with a white square in the middle, transparent around"""
    rows = []
    for y in range(n - 1, -1, -1):                      # bottom-up
        row = b""
        for x in range(n):
            cx = cy = (n - 1) / 2
            d = ((x - cx) ** 2 + (y - cy) ** 2) ** 0.5
            r = n * 0.45
            if abs(x - cx) <= n * 0.16 and abs(y - cy) <= n * 0.16:
                px = (255, 255, 255, 255)                # BGRA white
            elif d <= r - 0.5:
                px = (26, 115, 232, 255)                 # orange #E8731A
            elif d <= r + 0.5:
                a = int(255 * (r + 0.5 - d))
                px = (26, 115, 232, a)
            else:
                px = (0, 0, 0, 0)
            row += bytes(px)
        rows.append(row)
    xor = b"".join(rows)
    mask_row = ((n + 31) // 32) * 4
    mask = b"\0" * (mask_row * n)                        # alpha decides; AND mask all opaque
    hdr = struct.pack("<IiiHHIIiiII", 40, n, 2 * n, 1, 32, 0, len(xor) + len(mask), 0, 0, 0, 0)
    return hdr + xor + mask

imgs = [icon_dib(32), icon_dib(16)]
ico = struct.pack("<HHH", 0, 1, len(imgs))
off = 6 + 16 * len(imgs)
for n, d in zip((32, 16), imgs):
    ico += struct.pack("<BBBBHHII", n, n, 0, 0, 1, 32, len(d), off)
    off += len(d)
ico += b"".join(imgs)
open(os.path.join(out, "gres.ico"), "wb").write(ico)

w, h = 48, 24
row = b""
rows = []
for y in range(h - 1, -1, -1):
    row = b""
    for x in range(w):
        row += bytes((200, 120, 40)) if (x // 8) % 2 == 0 else bytes((60, 180, 90))   # BGR: blue / green stripes
    row += b"\0" * ((4 - len(row) % 4) % 4)
    rows.append(row)
bits = b"".join(rows)
bmp = struct.pack("<2sIHHI", b"BM", 14 + 40 + len(bits), 0, 0, 54) + struct.pack("<IiiHHIIiiII", 40, w, h, 1, 24, 0, len(bits), 0, 0, 0, 0) + bits
open(os.path.join(out, "gres.bmp"), "wb").write(bmp)
