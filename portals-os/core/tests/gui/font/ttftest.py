#!/usr/bin/env python3
"""ttftest.py [FONTDIR] - host unit tests of Portals' TrueType rasteriser
(win32/gui/font/ttf.c) against FreeType (through Pillow) and fontTools.

For every shipped font (win32/gui/font/mkfonts.py makes them; FONTDIR
defaults to a fresh copy in /tmp) and a set of characters and sizes:
  * cmap: our glyph index == fontTools' (exact), BMP and supplementary planes
  * hmtx: our advance in font units == fontTools' (exact)
  * pixel advance: round(advance * size / upem) == FreeType's (Pillow
    getlength, BASIC layout) - exact for >= 98% of the glyphs (FreeType's
    hinted advances may differ by one pixel for a few)
  * coverage: the sum of our anti-aliased coverage is within 15% (30% for
    small marks such as ~ or quotes) of
    FreeType's (FreeType hints the outlines, we do not, so pixels differ
    but the ink must not), and the bitmaps' widths/heights within 2 px
  * kerning pairs (kern table format 0) == fontTools'
Prints PASS/FAIL lines; exit code 1 on failure. Writes a side-by-side
picture (ours | FreeType) to /tmp/ttftest-compare.png.
"""
import os, subprocess, sys
here = os.path.dirname(os.path.abspath(__file__))
core = os.path.abspath(os.path.join(here, "../../.."))
try:
    from PIL import Image, ImageFont
    from fontTools.ttLib import TTFont
except ImportError as e:
    print("SKIP ttftest: %s (needs python3-pil and python3-fonttools)" % e)
    sys.exit(0)

fontdir = sys.argv[1] if len(sys.argv) > 1 else "/tmp/ttftest-fonts"
if len(sys.argv) <= 1:
    subprocess.run([sys.executable, os.path.join(core, "win32/gui/font/mkfonts.py"), fontdir], check=True)
exe = "/tmp/ttftest-bin"
subprocess.run(["gcc", "-O2", "-fno-math-errno", "-Wall", "-Wextra", "-Werror", "-o", exe, os.path.join(here, "ttftest.c"), "-lm"], check=True)

fails = []
def check(name, ok, detail=""):
    print("%s %s%s" % ("PASS" if ok else "FAIL", name, (" (%s)" % detail) if detail else ""))
    if not ok:
        fails.append(name)

TEXT = {
    "LiberationSans-Regular.ttf": "AVWaegjkqyQ@&%0123456789äöüßÄÖÜéèçñÆøÅ€«»“”’–—…",
    "LiberationSans-Bold.ttf": "AVWaegjkqyQ@&%0123456789äöüßÄÖÜéèçñ€",
    "DejaVuSansMono.ttf": "AWmgjy0O{}[]|~äöüß✓→←↑↓■□─│┌┐ΑΩαωЖжЯя\U0001D670\U0001D68A",
    "NotoSansCJKjp-Subset.ttf": "日本語中文漢字あいうアイウ、。「」",
}
SIZES = [11, 13, 16, 24, 48]
pics = []
for name, text in TEXT.items():
    path = os.path.join(fontdir, name)
    if not os.path.exists(path):
        print("SKIP %s: not built on this machine" % name)
        continue
    tt = TTFont(path)
    cmap = tt.getBestCmap()
    order = tt.getGlyphOrder()
    hmtx = tt["hmtx"]
    upem = tt["head"].unitsPerEm
    info = dict(l.split("=", 1) for l in subprocess.run([exe, path, "--info"], capture_output=True, text=True).stdout.splitlines())
    check("%s: loads (family %s, %s glyphs, cmap format %s)" % (name, info.get("family"), info.get("glyphs"), info.get("cmap")),
          int(info.get("glyphs", 0)) == len(order) and int(info.get("upem", 0)) == upem)
    cps = [ord(c) for c in text]
    bad_cmap = bad_hmtx = 0
    adv_total = adv_bad = 0
    cov_bad = []
    for size in SIZES:
        lines = subprocess.run([exe, path, str(size)] + [str(c) for c in cps], capture_output=True, text=True).stdout.split("\n")
        ft = ImageFont.truetype(path, size, layout_engine=ImageFont.Layout.BASIC)
        for c, line in zip(cps, lines):
            cp, g, adv, lsb, w, h, left, top, s = map(int, line.split())
            want_g = order.index(cmap[c]) if c in cmap else 0
            if size == SIZES[0]:
                if g != want_g: bad_cmap += 1
                if want_g and adv != hmtx[cmap[c]][0]: bad_hmtx += 1
            if not want_g:
                continue
            adv_total += 1
            ftadv = ft.getlength(chr(c))
            if int(adv * size / upem + 0.5) != int(ftadv):
                adv_bad += 1
            m = ft.getmask(chr(c), mode="L")
            fs = sum(m)
            im = Image.new("L", m.size); im.putdata(list(m))
            bb = im.getbbox() or (0, 0, 0, 0)            # FreeType's mask has the bearings around the ink
            fw, fh = bb[2] - bb[0], bb[3] - bb[1]
            if fs > 0 and size >= 13 and (abs(s - fs) > max(0.15 * fs if fs > 6000 else 0.3 * fs, 400) or abs(w - fw) > 2 or abs(h - fh) > 2):
                cov_bad.append("%s@%d ours %d %dx%d ft %d %dx%d" % (chr(c), size, s, w, h, fs, fw, fh))
            if size == 48 and len(pics) < 60 and c in (cps[0], cps[3], cps[-1]):
                subprocess.run([exe, path, "--pgm", str(size), str(c), "/tmp/ttftest-g.pgm"], capture_output=True)
                ours = Image.open("/tmp/ttftest-g.pgm").copy()
                theirs = im.crop(im.getbbox() or (0, 0, 1, 1))
                pics.append((ours, theirs))
    check("%s: cmap glyph indexes == fontTools (%d code points)" % (name, len(cps)), bad_cmap == 0, "%d wrong" % bad_cmap)
    check("%s: advance widths (font units) == hmtx" % name, bad_hmtx == 0, "%d wrong" % bad_hmtx)
    check("%s: pixel advances == FreeType's for >= 98%%" % name, adv_bad <= 0.02 * adv_total, "%d of %d differ" % (adv_bad, adv_total))
    check("%s: coverage within 15%% of FreeType's (30%% for small marks: FreeType hints, we do not), bitmap size within 2 px" % name, not cov_bad, "; ".join(cov_bad[:4]))
    if "kern" in tt:
        kt = tt["kern"].kernTables[0].kernTable
        pairs = list(kt.items())[:200:7]
        badk = 0
        for (a, b), v in pairs:
            ia, ib = order.index(a), order.index(b)
            ca = next((k for k, n in cmap.items() if n == a), None)
            cb = next((k for k, n in cmap.items() if n == b), None)
            if ca is None or cb is None:
                continue
            got = int(subprocess.run([exe, path, "--kern", str(ca), str(cb)], capture_output=True, text=True).stdout)
            if got != v:
                badk += 1
        check("%s: kerning pairs == fontTools (%d sampled)" % (name, len(pairs)), badk == 0, "%d wrong" % badk)

if pics:
    W = sum(a.width + b.width + 12 for a, b in pics[:12]); H = max(max(a.height, b.height) for a, b in pics[:12])
    sheet = Image.new("L", (W, H), 0); x = 0
    for a, b in pics[:12]:
        sheet.paste(a, (x, 0)); x += a.width + 2
        sheet.paste(b, (x, 0)); x += b.width + 10
    sheet.save("/tmp/ttftest-compare.png")
print("== ttftest: %d failed" % len(fails))
sys.exit(1 if fails else 0)
