#!/usr/bin/env python3
"""pngtest.py - the PNG reader for icons (win32/gui/user/png.c) on the build machine: every colour type, bit depth, filter,
interlaced and not, tRNS, against pictures made here; then damaged files under AddressSanitizer."""
import os, random, struct, subprocess, sys, tempfile, zlib
here = os.path.dirname(os.path.abspath(__file__)); d = tempfile.mkdtemp(prefix='pngtest-'); exe = d + '/t'
subprocess.run(['cc', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-w', '-o', exe, here + '/pngtest.c'], check=True)
R = random.Random(3)
def chunk(t, b): return struct.pack('>I', len(b)) + t + b + struct.pack('>I', zlib.crc32(t + b))
CH = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
def make(w, h, typ, bits, lace, trns):
    ch, top = CH[typ], (1 << bits) - 1
    npal = min(1 << bits, 200) if typ == 3 else 0
    pal = [[R.randrange(256) for _ in range(3)] for _ in range(npal)]; al = [R.randrange(256) for _ in range(R.randrange(1, npal + 1))] if typ == 3 and trns else []
    px = [[[R.randrange(npal) if typ == 3 else R.randrange(top + 1) for _ in range(ch)] for _ in range(w)] for _ in range(h)]
    key = px[0][0] if trns and typ in (0, 2) else None
    def argb(p):
        c8 = lambda v: v >> 8 if bits == 16 else v if bits == 8 else v * 255 // top
        if typ == 3: a = al[p[0]] if p[0] < len(al) else 255; r, g, b = pal[p[0]]
        elif typ in (0, 4): r = g = b = c8(p[0]); a = c8(p[1]) if typ == 4 else 0 if p == key else 255
        else: r, g, b = map(c8, p[:3]); a = c8(p[3]) if typ == 6 else 0 if p == key else 255
        return a << 24 | r << 16 | g << 8 | b
    raw = b''; bpp = max(1, bits * ch // 8)
    for x0, y0, dx, dy in ([(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)] if lace else [(0, 0, 1, 1)]):
        if x0 >= w or y0 >= h: continue
        prev = None
        for y in range(y0, h, dy):
            v = [s for x in range(x0, w, dx) for s in px[y][x]]
            if bits == 16: line = b''.join(struct.pack('>H', s) for s in v)
            elif bits == 8: line = bytes(v)
            else: s = ''.join(format(q, f'0{bits}b') for q in v); s += '0' * (-len(s) % 8); line = bytes(int(s[i:i + 8], 2) for i in range(0, len(s), 8))
            prev = prev or bytes(len(line)); f = R.randrange(5); o = bytearray()
            for i, c in enumerate(line):
                a = line[i - bpp] if i >= bpp else 0; b = prev[i]; q = prev[i - bpp] if i >= bpp else 0
                t = a + b - q; pa, pb, pc = abs(t - a), abs(t - b), abs(t - q)
                o.append((c - (0, a, b, (a + b) // 2, a if pa <= pb and pa <= pc else b if pb <= pc else q)[f]) & 255)
            raw += bytes([f]) + bytes(o); prev = line
    z = zlib.compress(raw, R.choice([0, 1, 9])); cut = R.randrange(len(z) + 1)
    out = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, bits, typ, 0, 0, lace)) + chunk(b'gAMA', b'\0\0\xb1\x8f')
    if typ == 3: out += chunk(b'PLTE', bytes(sum(pal, [])))
    if al: out += chunk(b'tRNS', bytes(al))
    if key: out += chunk(b'tRNS', b''.join(struct.pack('>H', s) for s in key))
    return out + chunk(b'IDAT', z[:cut]) + chunk(b'IDAT', z[cut:]) + chunk(b'IEND', b''), [argb(p) for r in px for p in r]
n = bad = 0; files = []
for typ, depths in ((0, (1, 2, 4, 8, 16)), (2, (8, 16)), (3, (1, 2, 4, 8)), (4, (8, 16)), (6, (8, 16))):
    for bits in depths:
        for lace in (0, 1):
            for trns in (0, 1):
                w, h = R.randrange(1, 20), R.randrange(1, 20); f, want = make(w, h, typ, bits, lace, trns)
                p = f'{d}/{n}.png'; open(p, 'wb').write(f); files.append(p); n += 1
                o = subprocess.run([exe, p], stdout=subprocess.PIPE, text=True).stdout.split()
                if o[:2] != [str(w), str(h)] or [int(x, 16) for x in o[2:]] != want: bad += 1; print('FAIL', typ, bits, lace, trns)
r = subprocess.run([exe, '-fuzz', '20000'] + files, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
subprocess.run(['rm', '-rf', d])
print(('FAIL' if bad else 'PASS') + f' png: {n} pictures'); print(('FAIL' if r.returncode else 'PASS') + ' png ' + r.stdout[-600:].strip())
sys.exit(1 if bad or r.returncode else 0)
