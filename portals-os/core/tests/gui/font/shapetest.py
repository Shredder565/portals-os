#!/usr/bin/env python3
"""shapetest.py [FONT...] - host tests of Portals' text shaping
(win32/gui/font/bidi.c, shape.c):

  * the bidirectional algorithm against the Unicode conformance files
    BidiTest.txt and BidiCharacterTest.txt (package unicode-data);
  * glyph ids, clusters, offsets and advances against HarfBuzz
    (python3-uharfbuzz) for Arabic, Hebrew and Latin/Greek/Cyrillic text with
    combining marks: words, every Arabic letter in every position with marks,
    and random strings, in DejaVu Sans, the subset font we ship, Liberation
    Sans and, if installed, Amiri (hundreds of contextual lookups);
  * damaged layout tables under AddressSanitizer / UBSan.
"""
import os, random, subprocess, sys
here = os.path.dirname(os.path.abspath(__file__))
src = os.path.abspath(os.path.join(here, "../../../win32/gui/font"))
T = "/tmp/shapetest-%d" % os.getpid()
fail = 0
def check(ok, text):
    global fail
    print(("PASS " if ok else "FAIL ") + text)
    if not ok: fail = 1
if subprocess.call(["gcc", "-g", "-O1", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-Wall", "-Wextra", "-Werror", "-I" + src, "-o", T,
                    os.path.join(here, "shapetest.c"), "-lm"]):
    print("FAIL shapetest: does not compile"); sys.exit(1)
U = "/usr/share/unicode"
if os.path.exists(U + "/BidiTest.txt"):
    r = subprocess.run([T, "bidi", U + "/BidiTest.txt", U + "/BidiCharacterTest.txt"], capture_output=True, text=True)
    check(r.returncode == 0, "bidirectional algorithm: " + ", ".join(r.stdout.split("\n")[:2]) + r.stderr[:500])
else: print("SKIP bidi conformance files (apt-get install unicode-data)")
try: import uharfbuzz as hb
except ImportError:
    print("SKIP comparison with HarfBuzz (python3-uharfbuzz)"); os.unlink(T); sys.exit(fail)

fonts = sys.argv[1:] or [p for p in ("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf",
    "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf", "/usr/share/fonts/opentype/fonts-hosny-amiri/Amiri-Regular.ttf",
    os.path.abspath(os.path.join(here, "../../../out/fonts/DejaVuSans-ArabicHebrew.ttf"))) if os.path.exists(p)]
R = random.Random(7)
AR = """السلام عليكم ورحمة الله وبركاته|بسم الله الرحمن الرحيم|الْحَمْدُ لِلَّهِ رَبِّ الْعَالَمِينَ|مرحبا بالعالم|لا إله إلا الله|الإنسان والآلة والأمل|كتاب جديد عن تاريخ اللغة العربية|مُحَمَّدٌ|شَدَّةٌ وَفَتْحَةٌ|پنجره گفت چرا ژاله|یہ اردو میں لکھا گیا ہے|می‌خواهم|ـــمـــ|ه‍ ‍ه ‍ه‍|لآ لأ لإ لا ﻻ|قال: (نعم) [لا]|السَّلَامُ عَلَيْكُمْ|بِسْمِ ٱللَّهِ ٱلرَّحْمَٰنِ ٱلرَّحِيمِ|ئۆزبېك|ؤ ئ أ إ آ|سْتَخْدِمُونَ""".split("|")
HE = """שלום עולם|בְּרֵאשִׁית בָּרָא אֱלֹהִים אֵת הַשָּׁמַיִם וְאֵת הָאָרֶץ|שָׁלוֹם|עִבְרִית מְנֻקֶּדֶת|יִשְׂרָאֵל|לֹא|אֲנִי|כּתּוֹבֶת (רחוב)|ייִדיש|וְהָאָרֶץ הָיְתָה תֹהוּ""".split("|")
LA = """café|cafe\u0301|e\u0301e\u0300u\u0308|a\u0323\u0302|o\u0302\u0301|x\u0301y\u0302|q\u0323\u0307|n\u0303 N\u0303|A\u030a|s\u0323\u0307|Vie\u0323\u0302t Nam|\u0438\u0306 \u0415\u0308|\u041e\u0301|\u03b1\u0313\u0301|z\u0335|j\u0301|i\u0308\u0301|\u1ecd\u0301""".split("|")
letters = [chr(c) for c in list(range(0x620, 0x640)) + list(range(0x641, 0x64B)) + [0x67E, 0x686, 0x698, 0x6A9, 0x6AF, 0x6CC, 0x6BE, 0x6C1, 0x6D2]]
marks = [chr(c) for c in range(0x64B, 0x653)] + ["\u0670"]
hel, hem = [chr(c) for c in range(0x5D0, 0x5EB)], [chr(c) for c in list(range(0x5B0, 0x5BD)) + [0x5BF, 0x5C1, 0x5C2]]
for a in letters: AR += [a, a + "\u0628", "\u0628" + a, "\u0628" + a + "\u0628", a + R.choice(marks) + "\u0645" + R.choice(marks)]
for _ in range(700):
    AR.append("".join(R.choice(letters) + (R.choice(marks) if R.random() < .3 else "") + ("\u0651" + R.choice(marks[:6]) if R.random() < .1 else "") for _ in range(R.randint(1, 8))))
    HE.append("".join(R.choice(hel) + "".join(R.sample(hem, R.choice([0, 0, 1, 1, 2]))) for _ in range(R.randint(1, 6))))
for _ in range(400):
    LA.append("".join(R.choice("aeiouxyznAEIOUXYZNfl\u0433\u0435\u0438\u03b1\u03b5") + "".join(R.sample("\u0300\u0301\u0302\u0303\u0304\u0306\u0307\u0308\u030a\u030c\u0323\u0327\u0328\u0331", R.choice([0, 1, 1, 2]))) for _ in range(R.randint(1, 5))))

for path in fonts:
    blob = hb.Blob.from_file_path(path); face = hb.Face(blob); font = hb.Font(face)
    have = set(face.unicodes)
    name = os.path.basename(path)
    for sc, tag, texts, rtl in (("a", "Arab", AR, 1), ("h", "Hebr", HE, 1), ("l", "Latn", LA, 0)):
        want, inp = [], []
        for t in texts:
            if not all(ord(c) in have or 0x200B <= ord(c) <= 0x200F for c in t): continue
            if sc == "l":                                    # one script a run, as our itemiser cuts them
                kinds = {"Grek" if 0x370 <= ord(c) < 0x400 else "Cyrl" if 0x400 <= ord(c) < 0x530 else "Latn" for c in t if c.isalpha()}
                if len(kinds) > 1: continue
                s = kinds.pop() if kinds else "Latn"
            else: s = tag
            buf = hb.Buffer(); buf.add_codepoints([ord(c) for c in t]); buf.direction = "rtl" if rtl else "ltr"; buf.script = s; buf.language = "x-none"
            hb.shape(font, buf)
            want.append("|".join("%d=%d%s+%d" % (i.codepoint, i.cluster, "@%d,%d" % (p.x_offset, p.y_offset) if p.x_offset or p.y_offset else "", p.x_advance)
                                 for i, p in zip(buf.glyph_infos, buf.glyph_positions)))
            inp.append((t, "%s %d 1 " % (sc, rtl) + " ".join("%x" % ord(c) for c in t)))
        if not inp: continue
        r = subprocess.run([T, "shape", path], input="\n".join(l for _, l in inp) + "\n", capture_output=True, text=True)
        got = r.stdout.split("\n")[:-1]
        bad = [(t, g, w) for (t, _), g, w in zip(inp, got, want) if g != w]
        check(r.returncode == 0 and len(got) == len(want) and not bad, "%s, %s: %d of %d texts shaped exactly like HarfBuzz %s (glyphs, clusters, positions)%s"
              % (name, {"a": "Arabic", "h": "Hebrew", "l": "Latin/Greek/Cyrillic with marks"}[sc], len(want) - len(bad), len(want), hb.version_string(), r.stderr[:800]))
        for t, g, w in bad[:int(os.environ.get("SHAPE_SHOW", "3"))]: print("   %s\n     ours %s\n     hb   %s" % (" ".join("%04X" % ord(c) for c in t), g, w))
    r = subprocess.run([T, "fuzz", path, os.environ.get("SHAPE_FUZZ", "300")], capture_output=True, text=True)
    check(r.returncode == 0 and "fuzz" in r.stdout, "%s: damaged GSUB/GPOS/GDEF under ASan/UBSan: %s%s" % (name, r.stdout.strip(), r.stderr[:1200]))
os.unlink(T)
sys.exit(fail)
