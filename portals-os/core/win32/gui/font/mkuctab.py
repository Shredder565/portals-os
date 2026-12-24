#!/usr/bin/env python3
"""mkuctab.py [UNICODE_DIR] > uctab.h - the character properties bidi.c and
shape.c need, packed into small tables, from the Unicode Character Database
(Debian package unicode-data, /usr/share/unicode). Run it again for a newer
Unicode version; the build uses the committed uctab.h."""
import os, sys, unicodedata
U = sys.argv[1] if len(sys.argv) > 1 else "/usr/share/unicode"
def rows(name):
    for l in open(os.path.join(U, name), encoding="utf-8"):
        l = l.split("#")[0].strip()
        if l: yield [x.strip() for x in l.split(";")]
def rng(s):
    a = s.split("..")
    return int(a[0], 16), int(a[-1], 16)
BC = "L R AL EN ES ET AN CS NSM BN B S WS ON LRE LRO RLE RLO PDF LRI RLI FSI PDI".split()
LONG = {"Left_To_Right": "L", "Right_To_Left": "R", "Arabic_Letter": "AL", "European_Terminator": "ET"}
ver = open(os.path.join(U, "BidiTest.txt")).readline().split("-")[1].split(".txt")[0]
cls = ["L"] * 0x110000
for l in open(os.path.join(U, "extracted/DerivedBidiClass.txt")):
    if l.startswith("# @missing:"):
        r, c = l[len("# @missing:"):].split(";"); a, b = rng(r.strip())
        for i in range(a, b + 1): cls[i] = LONG[c.strip()]
for r in rows("extracted/DerivedBidiClass.txt"):
    a, b = rng(r[0])
    for i in range(a, b + 1): cls[i] = r[1]
def runs(v, default):
    out, prev = [], None
    for i, x in enumerate(v):
        if x != prev: out.append((i, x)); prev = x
    return out
def emit(ty, name, vals, comment):
    print("static const %s %s[%d] = {   /* %s */" % (ty, name, len(vals), comment))
    ln = "   "
    for v in vals:
        t = " %s," % v
        if len(ln) + len(t) > 150: print(ln); ln = "   "
        ln += t
    print(ln); print("};")
print("/* uctab.h - written by mkuctab.py from the Unicode Character Database %s\n * (Copyright 1991-2023 Unicode, Inc., https://www.unicode.org/license.txt). Do not edit. */" % ver)
print("enum { " + ", ".join("BC_" + c for c in BC) + " };")
b = runs(cls, None)
emit("unsigned int", "uc_bidi", ["0x%x" % (i << 8 | BC.index(c)) for i, c in b], "first code point << 8 | bidi class; up to the next entry")
# mirrored pairs and brackets
emit("unsigned short", "uc_mirror", [x for r in rows("BidiMirroring.txt") for x in (int(r[0], 16), int(r[1], 16))], "pairs: character, mirror image")
emit("unsigned short", "uc_bracket", [x for r in rows("BidiBrackets.txt") if r[2] in "oc" for x in (int(r[0], 16), int(r[1], 16) | 0)], "pairs: bracket, the bracket it pairs with; opening if it is the smaller one")
opens = {int(r[0], 16) for r in rows("BidiBrackets.txt") if r[2] == "o"}
for r in rows("BidiBrackets.txt"): assert r[2] == "n" or ((int(r[0], 16) < int(r[1], 16)) == (int(r[0], 16) in opens)) or int(r[0], 16) in (0x298D, 0x298E, 0x298F, 0x2990), r
# joining types of the Arabic shaping scripts: U 0, R 1, L 2, D 3, C 4, T 5
J = {}
for r in rows("ArabicShaping.txt"): J[int(r[0], 16)] = "URLDCT".index(r[2])
jt = []
for i in range(0x600, 0x900):
    v = J.get(i)
    if v is None: v = 5 if unicodedata.category(chr(i)) in ("Mn", "Me", "Cf") else 0
    jt.append(v)
emit("unsigned char", "uc_join", [jt[i] | jt[i + 1] << 4 for i in range(0, len(jt), 2)], "U+0600-08FF: two joining types a byte (U, R, L, D, C, T)")
# canonical combining classes, and marks of class 0 as 255
def ccc(i):
    c = chr(i); k = unicodedata.combining(c)
    return k if k else 255 if unicodedata.category(c) in ("Mn", "Me") else 0
C = [ccc(i) if i < 0x0900 or 0x1AB0 <= i < 0x1B00 or 0x1DC0 <= i < 0x1E00 or 0x20D0 <= i < 0x2100 or 0xFE00 <= i < 0xFE30 or i == 0xFB1E else 0 for i in range(0x10000)]
emit("unsigned int", "uc_ccc", ["0x%x" % (i << 8 | c) for i, c in runs(C, None)], "first code point << 8 | combining class (255: a mark of class 0)")
# canonical compositions of the alphabetic scripts below U+2000
comp = []
for i in range(0xC0, 0x2000):
    d = unicodedata.decomposition(chr(i))
    if d and not d.startswith("<"):
        p = [int(x, 16) for x in d.split()]
        if len(p) == 2 and unicodedata.normalize("NFC", chr(p[0]) + chr(p[1])) == chr(i) and not 0x900 <= i < 0x1100: comp.append((p[0], p[1], i))
comp.sort()
emit("unsigned short", "uc_comp", [x for t in comp for x in t], "base, mark, composed character; sorted")
