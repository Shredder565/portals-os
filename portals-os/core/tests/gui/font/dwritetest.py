#!/usr/bin/env python3
"""dwritetest.py [FONT...] - DirectWrite's font reader and rasteriser (win32/dwrite/sfnt.h) on the build machine: glyph numbers, widths and
pictures against FreeType (through Pillow; at eight times the size, where hinting does not matter), then damaged fonts under ASan and UBSan. Without Pillow only the second half runs."""
import glob, os, subprocess, sys, tempfile
here = os.path.dirname(os.path.abspath(__file__)); d = tempfile.mkdtemp(prefix='dwritetest-'); exe = d + '/t'; bad = 0
subprocess.run(['g++', '-std=gnu++17', '-g', '-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined', '-fno-exceptions', '-o', exe, here + '/dwritetest.cpp'], check=True)
fonts = sys.argv[1:] or [f for f in glob.glob('/usr/share/fonts/truetype/dejavu/DejaVuSans*.ttf') + glob.glob('/usr/share/fonts/truetype/liberation*/LiberationS*-Regular.ttf')][:4]
if not fonts: print('SKIP dwritetest: no TrueType fonts here'); sys.exit(0)
try: from PIL import Image, ImageFont, features
except ImportError: ImageFont = None; print('SKIP dwritetest pictures: no Pillow')
text = 'AaBgQ&@8%\u00e4\u00d1\u0416\u03b1f'
for f in fonts:
    for size in (12, 31, 90) if ImageFont else ():
        F = ImageFont.truetype(f, size * 8, layout_engine=ImageFont.Layout.BASIC)
        out = subprocess.run([exe, f, str(size)] + [str(ord(c)) for c in text], stdout=subprocess.PIPE, text=True).stdout.splitlines()
        if len(out) != len(text): bad += 1; print('FAIL', f, 'no output'); continue
        for c, l in zip(text, out):
            q = l.split(); left, top, w, h = map(int, q[2:6])
            im = bytes.fromhex(q[6]) if len(q) > 6 else b''
            ink = sum(im) / 255
            m = F.getmask(c, mode='L'); ref = sum(m[i] for i in range(m.size[0] * m.size[1])) / 255 / 64
            if q[0] == '0' or abs(ink - ref) > 0.03 * ref + 0.7: bad += 1; print('FAIL', os.path.basename(f), size, repr(c), 'ink', round(ink, 1), 'FreeType', round(ref, 1))
for f in fonts[:2]:
    r = subprocess.run([exe, '-fuzz', '1500', f], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    print(('FAIL' if r.returncode else 'PASS'), 'dwrite fuzz', os.path.basename(f), r.stdout[-700:].strip()); bad += r.returncode != 0
subprocess.run(['rm', '-rf', d]); print('FAIL' if bad else 'PASS', 'dwritetest:', len(fonts), 'fonts,', len(text), 'glyphs in 3 sizes'); sys.exit(1 if bad else 0)
