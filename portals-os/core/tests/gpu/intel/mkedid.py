#!/usr/bin/env python3
"""mkedid.py - build the EDID test fixtures (edid/*.hex) from the VESA
E-EDID 1.3/1.4 and CEA-861 layouts. The .hex files are checked in; this
script documents how they were made (run it to regenerate).

  fhd-monitor.hex  256 bytes: EDID 1.3 desktop monitor, 1920x1080@60 (CEA
                   timing 148.5 MHz, 2200x1125), established + standard
                   timings, range limits, name, plus a CEA-861 extension
                   (VICs 16/4/3/2/1, HDMI vendor block, a 1280x720 DTD)
  edp-panel.hex    128 bytes: EDID 1.4 laptop eDP panel, 1920x1080@60
                   (138.78 MHz, 2080x1111), 8 bpc DisplayPort input
  qhd-monitor.hex  128 bytes: EDID 1.4 monitor, 2560x1440@60 CVT-RB
                   (241.5 MHz, 2720x1481), standard timings incl. 1920x1080
"""
import os, sys

def mfg(s):
    v = 0
    for c in s: v = v * 32 + (ord(c) - 64)
    return [v >> 8, v & 255]

def dtd(clk_khz, ha, hfp, hs, hbp, va, vfp, vs, vbp, wmm, hmm, flags=0x1E):
    hb, vb = hfp + hs + hbp, vfp + vs + vbp
    c = clk_khz // 10
    return [c & 255, c >> 8, ha & 255, hb & 255, (ha >> 8) << 4 | (hb >> 8),
            va & 255, vb & 255, (va >> 8) << 4 | (vb >> 8),
            hfp & 255, hs & 255, (vfp & 15) << 4 | (vs & 15),
            (hfp >> 8) << 6 | (hs >> 8) << 4 | (vfp >> 4) << 2 | (vs >> 4),
            wmm & 255, hmm & 255, (wmm >> 8) << 4 | (hmm >> 8), 0, 0, flags]

def text(tag, s):
    b = s.encode()[:13]
    if len(b) < 13: b += b"\n" + b" " * (12 - len(b))
    return [0, 0, 0, tag, 0] + list(b)

def std(w, aspect, hz):          # aspect: 0 16:10, 1 4:3, 2 5:4, 3 16:9
    return [w // 8 - 31, aspect << 6 | (hz - 60)]

def base(name, version, inp, wcm, hcm, feat, est, stds, descs, ext):
    e = [0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0] + mfg("PTL") + [0x34, 0x12, 0x01, 0, 0, 0, 20, 34]
    e += [1, version, inp, wcm, hcm, 120, feat]
    e += [0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54]     # sRGB-like chromaticity
    e += est
    s = [x for t in stds for x in t]
    e += s + [1, 1] * (8 - len(stds))
    for d in descs: e += d
    e += [ext]
    e += [(-sum(e)) & 255]
    assert len(e) == 128, len(e)
    return e

def cea():
    vdb = [0x40 | 5, 0x80 | 16, 4, 3, 2, 1]                   # video data block, VIC 16 native
    vsdb = [0x60 | 5, 0x03, 0x0C, 0x00, 0x10, 0x00]           # HDMI VSDB, physical address 1.0.0.0
    blocks = vdb + vsdb
    e = [0x02, 0x03, 4 + len(blocks), 0x70 | 1] + blocks       # underscan, audio, YCbCr; 1 native DTD
    e += dtd(74250, 1280, 110, 40, 220, 720, 5, 5, 20, 531, 299)
    e += [0] * (127 - len(e))
    e += [(-sum(e)) & 255]
    assert len(e) == 128
    return e

fhd = base("PORTALS FHD", 3, 0x80, 53, 30, 0x0A,
           [0x21, 0x08, 0x00],                                 # 640x480@60, 800x600@60, 1024x768@60
           [std(1280, 2, 60), std(1440, 0, 60), std(1680, 0, 60), std(1280, 3, 60)],
           [dtd(148500, 1920, 88, 44, 148, 1080, 4, 5, 36, 531, 299),
            [0, 0, 0, 0xFD, 0, 56, 76, 30, 83, 17, 0, 10, 32, 32, 32, 32, 32, 32],
            text(0xFC, "PORTALS FHD"), text(0xFF, "FX0001")], 1) + cea()

edp = base("PORTALS EDP", 4, 0xA5, 34, 19, 0x1A, [0, 0, 0], [],
           [dtd(138780, 1920, 48, 32, 80, 1080, 3, 5, 23, 344, 194, 0x18),
            text(0xFE, "PORTALS"), text(0xFE, "PORTALS EDP"), text(0xFC, "PORTALS EDP")], 0)

qhd = base("PORTALS QHD", 4, 0xA5, 60, 34, 0x3A, [0x21, 0x08, 0x00],
           [std(1920, 3, 60), std(1680, 0, 60), std(1280, 2, 60)],
           [dtd(241500, 2560, 48, 32, 80, 1440, 3, 5, 33, 597, 336, 0x1A),
            [0, 0, 0, 0xFD, 0x0A, 48, 75, 0x1E, 0x5A, 26, 0, 10, 32, 32, 32, 32, 32, 32],
            text(0xFC, "PORTALS QHD"), text(0xFF, "QX0001")], 0)

out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "edid")
os.makedirs(out, exist_ok=True)
for name, blob, what in (("fhd-monitor", fhd, "1920x1080@60 desktop monitor, EDID 1.3 + CEA-861 extension"),
                         ("edp-panel", edp, "1920x1080@60 laptop eDP panel, EDID 1.4"),
                         ("qhd-monitor", qhd, "2560x1440@60 CVT-RB monitor, EDID 1.4")):
    for i in range(0, len(blob), 128): assert sum(blob[i:i + 128]) % 256 == 0
    with open(os.path.join(out, name + ".hex"), "w") as f:
        f.write("# %s (%d bytes; made by mkedid.py; every 128-byte block sums to 0)\n" % (what, len(blob)))
        for i in range(0, len(blob), 16):
            f.write(" ".join("%02x" % b for b in blob[i:i + 16]) + "\n")
    print("%s.hex: %d bytes" % (name, len(blob)))
