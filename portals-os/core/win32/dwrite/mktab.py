#!/usr/bin/env python3
"""mktab.py [UCD_DIR] > dwtab.h - the tables of DirectWrite's text analysis: line breaking classes (LineBreak.txt with the
default resolutions of rule LB1) and scripts, from the Unicode Character Database (Debian: unicode-data)."""
import re, sys
d = sys.argv[1] if len(sys.argv) > 1 else '/usr/share/unicode'
def load(name, default):
    t = [default] * 0x110000
    for l in open(d + '/' + name, encoding='utf-8'):
        m = re.match(r'([0-9A-F]+)(?:\.\.([0-9A-F]+))?\s*;\s*(\w+)', l)
        if m:
            a = int(m[1], 16)
            for c in range(a, int(m[2] or m[1], 16) + 1): t[c] = m[3]
    return t
gc = load('extracted/DerivedGeneralCategory.txt', 'Cn'); ea = load('EastAsianWidth.txt', 'N'); pict = load('emoji/emoji-data.txt', '')
lb = load('LineBreak.txt', 'XX')
for a, b in ((0x3400, 0x4DBF), (0x4E00, 0x9FFF), (0xF900, 0xFAFF), (0x20000, 0x2FFFD), (0x30000, 0x3FFFD), (0x1F000, 0x1FAFF), (0x1FC00, 0x1FFFD)):
    for c in range(a, b + 1):
        if lb[c] == 'XX': lb[c] = 'ID'
for c in range(0x20A0, 0x20D0):
    if lb[c] == 'XX': lb[c] = 'PR'
def wide(c): return ea[c] in 'FWH'
for c in range(0x110000):
    x = lb[c]
    if x in ('AI', 'SG', 'XX'): x = 'AL'
    elif x == 'SA': x = 'CM' if gc[c] in ('Mn', 'Mc') else 'AL'
    elif x == 'CJ': x = 'NS'
    if x == 'OP' and wide(c): x = 'OPW'
    if x == 'CP' and wide(c): x = 'CPW'
    if x == 'QU' and gc[c] == 'Pi': x = 'QUI'
    if x == 'QU' and gc[c] == 'Pf': x = 'QUF'
    if c == 0x25CC: x = 'DC'
    if c == 0x2010: x = 'BAH'                                 # HYPHEN, which rule LB20a names
    lb[c] = x
    if gc[c] == 'Cn' and x == 'ID': lb[c] = 'IDX'             # not assigned yet, kept for pictures (rule LB30b)
names = 'AL BK CR LF NL SP ZW WJ GL CM ZWJ BA BAH HY BB B2 CB CL CP CPW EX IN IS SY NS NU OP OPW PO PR QU QUI QUF ID IDX EB EM H2 H3 JL JV JT HL RI AK AP AS VF VI DC'.split()
bad = set(lb) - set(names)
if bad: sys.exit('classes without a number: %s' % bad)
sc = load('Scripts.txt', 'Zzzz')
# the scripts that are told apart, with their ISO 15924 codes; the others are "other"
S = [('Common', 'Zyyy', 998), ('Latin', 'Latn', 215), ('Greek', 'Grek', 200), ('Cyrillic', 'Cyrl', 220), ('Armenian', 'Armn', 230), ('Hebrew', 'Hebr', 125), ('Arabic', 'Arab', 160), ('Syriac', 'Syrc', 135),
     ('Thaana', 'Thaa', 170), ('Devanagari', 'Deva', 315), ('Bengali', 'Beng', 325), ('Gurmukhi', 'Guru', 310), ('Gujarati', 'Gujr', 320), ('Oriya', 'Orya', 327), ('Tamil', 'Taml', 346), ('Telugu', 'Telu', 340),
     ('Kannada', 'Knda', 345), ('Malayalam', 'Mlym', 347), ('Sinhala', 'Sinh', 348), ('Thai', 'Thai', 352), ('Lao', 'Laoo', 356), ('Tibetan', 'Tibt', 330), ('Myanmar', 'Mymr', 350), ('Georgian', 'Geor', 240),
     ('Hangul', 'Hang', 286), ('Ethiopic', 'Ethi', 430), ('Khmer', 'Khmr', 355), ('Mongolian', 'Mong', 145), ('Hiragana', 'Hira', 410), ('Katakana', 'Kana', 411), ('Bopomofo', 'Bopo', 285), ('Han', 'Hani', 500), ('Other', 'Zzzz', 999)]
num = {n: i for i, (n, _, _) in enumerate(S)}; num['Inherited'] = num['Common']
def table(name, val):
    out = []; last = None
    for c in range(0x110000):
        v = val(c)
        if v != last: out.append(c << 8 | v); last = v
    s = 'static const unsigned int %s[%d] = {   /* first code point << 8 | value; up to the next entry */\n' % (name, len(out)); line = '   '
    for v in out:
        t = ' 0x%x,' % v
        if len(line) + len(t) > 150: s += line + '\n'; line = '   '
        line += t
    return s + line + '\n};\n'
print('/* dwtab.h - written by mktab.py from the Unicode Character Database 15.1.0\n * (Copyright 1991-2023 Unicode, Inc., https://www.unicode.org/license.txt). Do not edit. */')
print('enum { ' + ', '.join('LB_' + n for n in names) + ' };')
li = {n: i for i, n in enumerate(names)}
print(table('uc_lb', lambda c: li[lb[c]]), end='')
print('enum { ' + ', '.join('SC_' + n.upper() for n, _, _ in S) + ', SC_COUNT };')
print('static const struct { char iso[5]; unsigned short num; } uc_script_iso[SC_COUNT] = { ' + ', '.join('{ "%s", %d }' % (a, b) for _, a, b in S) + ' };')
print(table('uc_script', lambda c: num.get(sc[c], num['Common'] if sc[c] == 'Zzzz' else num['Other'])), end='')
