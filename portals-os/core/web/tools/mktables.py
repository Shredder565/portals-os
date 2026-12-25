#!/usr/bin/env python3
"""mktables.py - writes ../tables.h: the character references of HTML 4 (and a few
later ones) and the upper halves of the single-byte code pages, from Python's own tables."""
import html.entities, os
ent = dict(html.entities.name2codepoint)
ent.update(apos=39, AMP=38, LT=60, GT=62, QUOT=34, COPY=169, REG=174, NewLine=10, Tab=9, excl=33, num=35, dollar=36, percnt=37, lpar=40, rpar=41, ast=42, plus=43,
           comma=44, period=46, sol=47, colon=58, semi=59, equals=61, quest=63, commat=64, lsqb=91, lbrack=91, bsol=92, rsqb=93, rbrack=93, Hat=94, lowbar=95, grave=96,
           lcub=123, lbrace=123, verbar=124, vert=124, rcub=125, rbrace=125, hyphen=0x2010, dash=0x2010, check=0x2713, cross=0x2717, star=0x2606, starf=0x2605,
           phone=0x260E, male=0x2642, female=0x2640, inodot=0x131, nearr=0x2197, searr=0x2198, larrhk=0x21A9, rarrhk=0x21AA, utri=0x25B5, dtri=0x25BF, rtri=0x25B9, ltri=0x25C3,
           utrif=0x25B4, dtrif=0x25BE, rtrif=0x25B8, ltrif=0x25C2, caron=0x2C7, Abreve=0x102, abreve=0x103, Cacute=0x106, cacute=0x107, Ccaron=0x10C, ccaron=0x10D,
           Dcaron=0x10E, dcaron=0x10F, Ecaron=0x11A, ecaron=0x11B, Lstrok=0x141, lstrok=0x142, Nacute=0x143, nacute=0x144, Rcaron=0x158, rcaron=0x159, Sacute=0x15A, sacute=0x15B,
           Zacute=0x179, zacute=0x17A, Zcaron=0x17D, zcaron=0x17E, Zdot=0x17B, zdot=0x17C, ZeroWidthSpace=0x200B, numsp=0x2007, puncsp=0x2008, hairsp=0x200A, half=0xBD, bigstar=0x2605)
rows = sorted((k, v) for k, v in ent.items())
pages = ["cp1252", "cp1250", "cp1251", "cp1253", "cp1254", "iso8859_2", "iso8859_5", "iso8859_7", "iso8859_9", "iso8859_15", "koi8_r", "cp1255", "cp1256"]
with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tables.h"), "w") as f:
    f.write("/* tables.h - written by tools/mktables.py: character references (sorted) and code pages 0x80-0xFF */\n")
    f.write("static const struct { const char *n; unsigned short c; } entity[] = {\n")
    line = "   "
    for k, v in rows:
        t = ' { "%s", %d },' % (k, v)
        if len(line) + len(t) > 170: f.write(line + "\n"); line = "   "
        line += t
    f.write(line + "\n};\nstatic const unsigned short codepage[%d][128] = {\n" % len(pages))
    for p in pages:
        v = []
        for i in range(128, 256):
            try: v.append(ord(bytes([i]).decode(p)))
            except UnicodeDecodeError: v.append(i if p == "cp1252" else 0xFFFD)
        f.write("    { /* %s */\n" % p)
        for i in range(0, 128, 32): f.write("      " + ", ".join(map(str, v[i:i + 32])) + ",\n")
        f.write("    },\n")
    f.write("};\n")
