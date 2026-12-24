#!/usr/bin/env python3
"""mkfonts.py OUTDIR - the TrueType fonts Portals ships in C:\\PORTALS\\FONTS.

Copied from the build host's Debian/Ubuntu font packages when they are
installed (nothing is downloaded); only fonts under permissive licences:

  LiberationSans-Regular.ttf, LiberationSans-Bold.ttf   fonts-liberation(2), SIL OFL 1.1
      the UI face: "Segoe UI", "Arial", "Tahoma", "MS Shell Dlg" map to it
  DejaVuSansMono.ttf                                    fonts-dejavu-core, Bitstream Vera licence (+ public domain)
      "Courier New", "Consolas", "Lucida Console"; also the fallback for
      symbols (U+2713 check mark, arrows, box drawing, Greek, Cyrillic...)
  NotoSansCJKjp-Subset.ttf                              fonts-noto-cjk, SIL OFL 1.1
      a small CJK fallback made here: kana, CJK punctuation, full-width
      forms and about 1100 common kanji/hanzi of Noto Sans CJK JP, its CFF
      outlines converted to TrueType quadratics (fontTools cu2qu) because
      our rasteriser reads glyf outlines only. Needs python3-fonttools.
  DejaVuSans-ArabicHebrew.ttf                           fonts-dejavu-core, Bitstream Vera licence (+ public domain)
      the fallback for right-to-left scripts, made here: Arabic (with the
      Persian, Urdu, Kurdish, Uighur... letters), Hebrew with points, ASCII
      and combining marks of DejaVu Sans, with its GSUB/GPOS/GDEF tables
      (joining forms, lam-alef, mark placement). Needs python3-fonttools.

The licence texts go next to them (LICENSE-*.txt). Fonts that are not on
the host are left out (the GUI then falls back to its bitmap font for
those requests). The CJK subset is cached in OUTDIR between builds.
"""
import os, shutil, sys

out = sys.argv[1]
os.makedirs(out, exist_ok=True)

def first(*paths):
    for p in paths:
        if os.path.exists(p):
            return p
    return None

COPY = [
    ("LiberationSans-Regular.ttf", ["/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf",
                                    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf"],
     "LICENSE-Liberation.txt", ["/usr/share/doc/fonts-liberation2/copyright", "/usr/share/doc/fonts-liberation/copyright"]),
    ("LiberationSans-Bold.ttf", ["/usr/share/fonts/truetype/liberation2/LiberationSans-Bold.ttf",
                                 "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf"], None, None),
    ("DejaVuSansMono.ttf", ["/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf"],
     "LICENSE-DejaVu.txt", ["/usr/share/doc/fonts-dejavu-core/copyright"]),
]
for name, srcs, lic, lsrcs in COPY:
    src = first(*srcs)
    if not src:
        print("   mkfonts: %s not on this machine (apt-get install fonts-liberation2 fonts-dejavu-core); left out" % name)
        continue
    # Liberation 1.x was GPL + font exception: ship only the OFL versions (2.x)
    if lic and "Liberation" in lic:
        text = open(first(*lsrcs)).read() if first(*lsrcs) else ""
        if "OFL" not in text and "Open Font" not in text:
            print("   mkfonts: the Liberation fonts here are not the OFL version; left out")
            continue
    shutil.copyfile(src, os.path.join(out, name))
    if lic and first(*lsrcs):
        shutil.copyfile(first(*lsrcs), os.path.join(out, lic))

cjk = os.path.join(out, "NotoSansCJKjp-Subset.ttf")
src = first("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", "/usr/share/fonts/opentype/noto/NotoSansCJKjp-Regular.otf")
if src and not os.path.exists(cjk):
    try:
        from fontTools.ttLib import TTFont, newTable
        from fontTools import subset
        from fontTools.pens.cu2quPen import Cu2QuPen
        from fontTools.pens.ttGlyphPen import TTGlyphPen
        chars = set(range(0x3000, 0x3100)) | set(range(0xFF01, 0xFF5F)) | set(range(0xFF61, 0xFFA0))
        for r in range(0xB0, 0xB8):              # JIS X 0208 level 1 kanji, first 8 rows (EUC-JP)
            for c in range(0xA1, 0xFF):
                try: chars.add(ord(bytes([r, c]).decode("euc_jp")))
                except Exception: pass
        for r in range(0xB0, 0xB4):              # GB2312 level 1 hanzi, first 4 rows
            for c in range(0xA1, 0xFF):
                try: chars.add(ord(bytes([r, c]).decode("gb2312")))
                except Exception: pass
        for t in "日本語中文漢字简体繁體日本人東京大阪年月日時分秒上下左右前後": chars.add(ord(t))
        f = TTFont(src, fontNumber=0)
        opts = subset.Options(); opts.layout_features = []; opts.name_IDs = ["*"]; opts.notdef_outline = True
        opts.hinting = False; opts.drop_tables += ["GSUB", "GPOS", "GDEF", "BASE", "VORG", "vhea", "vmtx", "DSIG"]
        s = subset.Subsetter(opts); s.populate(unicodes=chars); s.subset(f)
        gs = f.getGlyphSet(); order = f.getGlyphOrder()
        glyf = newTable("glyf"); glyf.glyphOrder = order; glyf.glyphs = {}
        for g in order:
            p = TTGlyphPen(gs); gs[g].draw(Cu2QuPen(p, 1.0, reverse_direction=True)); glyf.glyphs[g] = p.glyph()
        f["glyf"] = glyf; f["loca"] = newTable("loca")
        del f["CFF "]
        m = newTable("maxp"); m.tableVersion = 0x00010000
        for a in ("maxZones", "maxTwilightPoints", "maxStorage", "maxFunctionDefs", "maxInstructionDefs",
                  "maxStackElements", "maxSizeOfInstructions", "maxComponentElements"):
            setattr(m, a, 0)
        m.maxZones = 1; m.numGlyphs = len(order); f["maxp"] = m
        f["post"].formatType = 3.0
        f["head"].glyphDataFormat = 0
        f.sfntVersion = "\x00\x01\x00\x00"
        for rec in f["name"].names:                 # a modified version: its own name (OFL)
            if rec.nameID in (1, 4, 16):
                rec.string = "Noto Sans CJK JP Subset"
            elif rec.nameID in (3, 6):
                rec.string = "NotoSansCJKjp-Subset"
        f.save(cjk)
        lic = first("/usr/share/doc/fonts-noto-cjk/copyright")
        if lic:
            shutil.copyfile(lic, os.path.join(out, "LICENSE-NotoCJK.txt"))
    except Exception as e:  # noqa: BLE001
        print("   mkfonts: no CJK subset (%s)" % e)
        if os.path.exists(cjk):
            os.unlink(cjk)
rtl = os.path.join(out, "DejaVuSans-ArabicHebrew.ttf")
src = first("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf")
if src and not os.path.exists(rtl):
    try:
        from fontTools.ttLib import TTFont
        from fontTools import subset
        f = TTFont(src)
        opts = subset.Options(); opts.hinting = False; opts.notdef_outline = True; opts.name_IDs = ["*"]
        opts.layout_features = ["ccmp", "locl", "isol", "fina", "fin2", "fin3", "medi", "med2", "init", "rlig", "calt", "liga", "mset", "mark", "mkmk", "curs", "kern"]
        opts.drop_tables += ["DSIG", "FFTM", "MATH"]
        s = subset.Subsetter(opts)
        s.populate(unicodes=set(range(0x20, 0x7F)) | {0xA0, 0xAB, 0xBB, 0x25CC} | set(range(0x300, 0x370)) | set(range(0x590, 0x700)) | set(range(0x750, 0x780))
                   | set(range(0x200B, 0x2010)) | set(range(0xFB1D, 0xFE00)) | set(range(0xFE70, 0xFEFF)))
        s.subset(f)
        for rec in f["name"].names:                 # a modified version: its own name
            if rec.nameID in (1, 4, 16):
                rec.string = "DejaVu Sans ArabicHebrew"
            elif rec.nameID in (3, 6):
                rec.string = "DejaVuSans-ArabicHebrew"
        f.save(rtl)
        lic = first("/usr/share/doc/fonts-dejavu-core/copyright")
        if lic:
            shutil.copyfile(lic, os.path.join(out, "LICENSE-DejaVu.txt"))
    except Exception as e:  # noqa: BLE001
        print("   mkfonts: no Arabic and Hebrew font (%s)" % e)
        if os.path.exists(rtl):
            os.unlink(rtl)
total = sum(os.path.getsize(os.path.join(out, n)) for n in os.listdir(out) if n.endswith(".ttf"))
print("   fonts: %s (%d KB)" % (", ".join(sorted(n for n in os.listdir(out) if n.endswith(".ttf"))) or "none", total // 1024))
