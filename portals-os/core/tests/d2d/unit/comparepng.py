#!/usr/bin/env python3
"""comparepng.py DIR - the PNG files that codectest wrote, read by Python alone (zlib), against the .raw files beside them."""
import glob, struct, sys, zlib
bad = n = 0
for f in sorted(glob.glob(sys.argv[1] + '/*.png')):
    d = open(f, 'rb').read(); at = 8; z = b''; n += 1
    while at < len(d):
        k = struct.unpack('>I', d[at:at + 4])[0]; t, b = d[at + 4:at + 8], d[at + 8:at + 8 + k]
        if zlib.crc32(t + b) != struct.unpack('>I', d[at + 8 + k:at + 12 + k])[0]: bad += 1; print('   FAIL', f, 'checksum of', t)
        if t == b'IHDR': w, h, bits, typ = struct.unpack('>IIBB', b[:10])
        if t == b'IDAT': z += b
        at += k + 12
    ch = {0: 1, 2: 3, 6: 4}[typ]; r = zlib.decompress(z); row = w * ch; prev = bytearray(row); out = b''
    for y in range(h):
        ft = r[y * (row + 1)]; c = bytearray(r[y * (row + 1) + 1:(y + 1) * (row + 1)])
        for i in range(row):
            a = c[i - ch] if i >= ch else 0; u = prev[i]; q = prev[i - ch] if i >= ch else 0
            if ft == 1: p = a
            elif ft == 2: p = u
            elif ft == 3: p = (a + u) // 2
            elif ft == 4: e = a + u - q; p = min((abs(e - a), 0, a), (abs(e - u), 1, u), (abs(e - q), 2, q))[2]
            else: p = 0
            c[i] = c[i] + p & 255
        out += c; prev = c
    if out != open(f[:-3] + 'raw', 'rb').read(): bad += 1; print('   FAIL', f, 'has other pixels')
print('FAIL' if bad or not n else 'PASS', 'd2d PNG writer:', n, 'files read by zlib'); sys.exit(1 if bad or not n else 0)
