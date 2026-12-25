#!/usr/bin/env python3
"""mkcab.py - makes cabinets for the tests: stored, MSZIP and LZX (a simple encoder: verbatim, aligned and stored blocks, repeated
offsets, translated x86 calls), split over several files on request. cabextract, where it is installed, checks the encoder."""
import struct, zlib, random

def csum(b, s=0):
    n = len(b) // 4
    for i in range(n): s ^= struct.unpack_from('<I', b, 4 * i)[0]
    t, v = b[4 * n:], 0
    if len(t) > 2: v |= t[0] << 16; t = t[1:]
    if len(t) > 1: v |= t[0] << 8; t = t[1:]
    if t: v |= t[0]
    return s ^ v

class Bits:                                                     # 16-bit little-endian words, bits from the top
    def __init__(s): s.o = bytearray(); s.v = 0; s.n = 0
    def put(s, v, n):
        while n:
            k = min(n, 16 - s.n); s.v = s.v << k | (v >> (n - k)) & ((1 << k) - 1); s.n += k; n -= k
            if s.n == 16: s.o += struct.pack('<H', s.v); s.v = s.n = 0
    def align(s, always=False):
        if s.n: s.put(0, 16 - s.n)
        elif always: s.put(0, 16)

def lengths(freq, limit):
    """code lengths of a complete prefix code no longer than limit"""
    import heapq
    use = [i for i, f in enumerate(freq) if f]
    if not use: return [0] * len(freq)
    if len(use) == 1: use.append((use[0] + 1) % len(freq))        # a code of one symbol would be incomplete
    f = {i: max(freq[i], 1) for i in use}
    while True:
        h = [(f[i], i, (i,)) for i in use]; heapq.heapify(h); l = dict.fromkeys(use, 0); c = len(freq)
        while len(h) > 1:
            a, b = heapq.heappop(h), heapq.heappop(h); c += 1
            for i in a[2] + b[2]: l[i] += 1
            heapq.heappush(h, (a[0] + b[0], c, a[2] + b[2]))
        if max(l.values()) <= limit: return [l.get(i, 0) for i in range(len(freq))]
        f = {i: v // 2 + 1 for i, v in f.items()}

def codes(l):
    c, nxt, out = 0, {}, [None] * len(l)
    for n in range(1, 17):
        c = (c + sum(x == n - 1 for x in l if n > 1)) << 1; nxt[n] = c
    for n in range(1, 17):
        for i, x in enumerate(l):
            if x == n: out[i] = (nxt[n], n); nxt[n] += 1
    return out

SLOTS = {15: 30, 16: 32, 17: 34, 18: 36, 19: 38, 20: 42, 21: 50}
BASE = [0, 1, 2, 3]; EX = [0, 0, 0, 0]
while len(BASE) < 51: e = min((len(BASE) >> 1) - 1, 17); BASE.append(BASE[-1] + (1 << EX[-1])); EX.append(e)

def lzx(data, wbits, seed=1, intel=False):
    """the data as LZX, one string per 32 KB"""
    R = random.Random(seed); W = 1 << wbits; nm = 256 + 8 * SLOTS[wbits]
    raw = data
    if intel:                                                   # what the decoder undoes: relative targets of E8 become absolute
        d = bytearray(data)
        for f in range(0, len(d), 32768):
            n = min(32768, len(d) - f); i = 0
            while i < n - 10:
                if d[f + i] == 0xE8:
                    v = struct.unpack_from('<i', d, f + i + 1)[0]; at = f + i
                    if -at <= v < len(d): struct.pack_into('<i', d, f + i + 1, v + at if v + at < len(d) else v - len(d)) if v + at < len(d) else struct.pack_into('<i', d, f + i + 1, v - len(d))
                    i += 5
                else: i += 1
        data = bytes(d)
    pm, pl = [0] * nm, [0] * 249; r = [1, 1, 1]; out = []; b = Bits(); b.put(1 if intel else 0, 1)
    if intel: b.put(len(data) >> 16, 16); b.put(len(data) & 0xFFFF, 16)
    tab = {}; pos = 0; plan = []                                 # blocks: a kind and a length, not tied to the frames
    left = len(data)
    while left: n = min(left, R.choice([1, 77, 5000, 32768, 40001, 100000])); plan.append((R.choice([1, 2, 2, 1, 3]), n)); left -= n
    toks = []
    def flush():
        b.align(); out.append(bytes(b.o)); b.o = bytearray()
    for kind, n in plan:
        end = pos + n
        if kind == 3:
            b.put(3, 3); b.put(n >> 8, 16); b.put(n & 255, 8); b.align(True); b.o += struct.pack('<III', *r); odd = n & 1
            while pos < end:
                k = min(end - pos, 32768 - pos % 32768); b.o += data[pos:pos + k]
                for q in range(pos, pos + k): tab[data[q:q + 3]] = q
                pos += k
                if pos == end and odd: b.o += b'\0'
                if pos % 32768 == 0 or pos == len(data): flush()
            continue
        t = []; q = pos
        while q < end:                                          # greedy matches from a table of the last place of three bytes
            lim = min(end, (q // 32768 + 1) * 32768) - q; best = 0; off = 0
            for o in r + [q - tab.get(data[q:q + 3], -1)]:
                if 0 < o <= min(q, W - 3) and lim >= 2:
                    m = 0
                    while m < min(lim, 257) and data[q + m] == data[q + m - o]: m += 1
                    if m > best: best, off = m, o
            if best >= (2 if off in r else 3):
                if off in r: s = r.index(off); v = None; r[0], r[s] = r[s], r[0]
                else:
                    f = off + 2; s = max(i for i in range(len(BASE) - 1) if BASE[i] <= f); v = f - BASE[s]; r[:] = [off, r[0], r[1]]
                L = best - 2; h = min(L, 7); t.append((256 + s * 8 + h, L - 7 if h == 7 else None, s, v, best))
                for k in range(q, q + best): tab[data[k:k + 3]] = k
                q += best
            else: t.append((data[q], None, 0, None, 1)); tab[data[q:q + 3]] = q; q += 1
        fm, fl, fa = [0] * nm, [0] * 249, [1] * 8
        for m, l, s, v, k in t:
            fm[m] += 1
            if l is not None: fl[l] += 1
            if v is not None and EX[s] >= 3: fa[v & 7] += 1
        lm, ll, la = lengths(fm, 16), lengths(fl, 16), lengths(fa, 7)
        b.put(kind, 3); b.put(n >> 8, 16); b.put(n & 255, 8)
        if kind == 2:
            for x in la: b.put(x, 3)
        def tree(old, new, a, z):
            ops = []; i = a
            while i < z:
                k = i
                while k < z and new[k] == 0 and k - i < 51: k += 1
                if k - i >= 20: ops.append((18, k - i - 20, 5)); i = k; continue
                if k - i >= 4: k = min(k, i + 19); ops.append((17, k - i - 4, 4)); i = k; continue
                k = i
                while k < z and new[k] == new[i] and k - i < 5: k += 1
                if k - i >= 4: ops.append((19, k - i - 4, 1)); ops.append(((old[i] - new[i]) % 17, None, 0)); i = k; continue
                ops.append(((old[i] - new[i]) % 17, None, 0)); i += 1
            f = [0] * 20
            for s, _, _ in ops: f[s] += 1
            p = lengths(f, 15); c = codes(p)
            for x in p: b.put(x, 4)
            for s, v, w in ops:
                b.put(*c[s])
                if w: b.put(v, w)
        tree(pm, lm, 0, 256); tree(pm, lm, 256, nm); tree(pl, ll, 0, 249); pm, pl = lm, ll
        cm, cl, ca = codes(lm), codes(ll), codes(la)
        for m, l, s, v, k in t:
            b.put(*cm[m])
            if l is not None: b.put(*cl[l])
            if v is not None and EX[s]:
                if kind == 2 and EX[s] >= 3: b.put(v >> 3, EX[s] - 3); b.put(*ca[v & 7])
                else: b.put(v, EX[s])
            pos += k
            if pos % 32768 == 0 or pos == len(data): flush()
    return out

def blocks(data, method, seed=1):
    f = [data[i:i + 32768] for i in range(0, len(data), 32768)]
    if method == 0: return 0, [(x, len(x)) for x in f]
    if method == 1:
        out, h = [], b''
        for x in f:
            z = zlib.compressobj(9, zlib.DEFLATED, -15, 9, zlib.Z_DEFAULT_STRATEGY, h) if h else zlib.compressobj(9, zlib.DEFLATED, -15)
            out.append((b'CK' + z.compress(x) + z.flush(), len(x))); h = x
        return 1, out
    w, intel = method
    return 3 | w << 8, [(x, len(y)) for x, y in zip(lzx(data, w, seed, intel), f)]

def cabinet(files, method=1, seed=1, sums=True):
    """files: [(name, bytes)] -> the cabinet, all files in one folder"""
    data = b''.join(b for _, b in files); comp, bl = blocks(data, method, seed)
    fl, at = b'', 0
    for n, b in files: fl += struct.pack('<IIHHHH', len(b), at, 0, 0x5A21, 0x6000, 0x20) + n.encode() + b'\0'; at += len(b)
    off = 36 + 8 + len(fl); body = b''
    for c, n in bl: h = struct.pack('<HH', len(c), n); body += struct.pack('<I', csum(h, csum(c)) if sums else 0) + h + c
    return struct.pack('<4sIIIIIBBHHHHH', b'MSCF', 0, off + len(body), 0, 44, 0, 3, 1, 1, len(files), 0, 0x1234, 0) + struct.pack('<IHH', off, len(bl), comp) + fl + body
