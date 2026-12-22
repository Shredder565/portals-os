#!/usr/bin/env python3
"""ntfscheck.py IMAGE - an independent consistency check of an NTFS volume
(Portals writes NTFS; ntfs-3g's ntfsfix only looks at a few things and there
is no chkdsk on Linux). Standard library only. Checks:
  - every MFT record in use has valid fixups; $MFTMirr equals $MFT records 0..3;
  - the $MFT bitmap says "in use" exactly for the records in use (16..23 may be
    reserved);
  - clusters: no cluster belongs to two attributes; every cluster in use is set
    in $Bitmap (set but unused clusters are counted as "lost", not an error);
  - every directory's $I30 B-tree: entries sorted (upcase collation), keys
    within their subtree's bounds, all leaves at the same depth, index blocks
    marked in the index's $BITMAP, every entry names an in-use record with the
    same sequence number and a $FILE_NAME of that name in that directory;
  - every in-use file record is named by its parent's index;
  - the volume dirty flag (reported; an error with --clean).
Prints a summary; exit status 1 if anything is wrong."""
import struct, sys

errors, notes = [], []
def err(msg):
    if len(errors) < 40: errors.append(msg)
    else: errors.append(None)

img = open(sys.argv[1], 'rb').read()
want_clean = '--clean' in sys.argv
bps, spc = struct.unpack_from('<HB', img, 11)
spc = 1 << (256 - spc) if spc > 0x80 else spc
cs = bps * spc
total = struct.unpack_from('<Q', img, 40)[0] // spc
mft_lcn, mirr_lcn = struct.unpack_from('<QQ', img, 48)
def size_of(b): return b * cs if b < 128 else 1 << (256 - b)
rec_size, idx_size = size_of(img[64]), size_of(img[68])

def fixup(buf, size, what):
    b = bytearray(buf)
    ofs, cnt = struct.unpack_from('<HH', b, 4)
    usn = b[ofs:ofs + 2]
    for i in range(1, cnt):
        t = i * 512 - 2
        if t + 2 > size: break
        if b[t:t + 2] != usn: err('%s: fixup mismatch in sector %d' % (what, i)); return None
        b[t:t + 2] = b[ofs + 2 * i:ofs + 2 * i + 2]
    return b

def runs(a):
    ro = struct.unpack_from('<H', a, 32)[0]
    p, out, vcn, lcn = ro, [], 0, 0
    while p < len(a) and a[p]:
        h = a[p]; ls, os_ = h & 15, h >> 4; p += 1
        ln = int.from_bytes(a[p:p + ls], 'little'); p += ls
        off = int.from_bytes(a[p:p + os_], 'little', signed=True) if os_ else None; p += os_
        if off is None: out.append((vcn, None, ln))
        else: lcn += off; out.append((vcn, lcn, ln))
        vcn += ln
    return out

def attrs(r):
    p = struct.unpack_from('<H', r, 20)[0]
    while p + 8 <= len(r):
        t, l = struct.unpack_from('<II', r, p)
        if t == 0xFFFFFFFF or l < 16 or p + l > len(r): break
        a = r[p:p + l]
        nl, no = a[9], struct.unpack_from('<H', a, 10)[0]
        name = a[no:no + 2 * nl].decode('utf-16-le', 'replace')
        yield t, name, a
        p += l

def value(a):
    if a[8]: return None
    vl, vo = struct.unpack_from('<IH', a, 16)
    return a[vo:vo + vl]

def read_nonres(a, limit=None):
    size = struct.unpack_from('<Q', a, 48)[0]
    if limit is not None: size = min(size, limit)
    out = bytearray()
    for vcn, lcn, ln in runs(a):
        chunk = bytes(ln * cs) if lcn is None else img[lcn * cs:(lcn + ln) * cs]
        out += chunk
        if len(out) >= size: break
    return bytes(out[:size])

# ---- the MFT ----
rec0 = fixup(img[mft_lcn * cs:mft_lcn * cs + rec_size], rec_size, 'record 0')
mft_data = [a for t, n, a in attrs(rec0) if t == 0x80 and not n][0]
mft_runs = runs(mft_data)
mft = read_nonres(mft_data)
nrec = len(mft) // rec_size
mftbm_attr = [a for t, n, a in attrs(rec0) if t == 0xB0 and not n][0]
mftbm = value(mftbm_attr) if not mftbm_attr[8] else read_nonres(mftbm_attr)
for i in range(4):
    if img[mirr_lcn * cs + i * rec_size:mirr_lcn * cs + (i + 1) * rec_size] != mft[i * rec_size:(i + 1) * rec_size]:
        err('$MFTMirr record %d differs from $MFT' % i)

recs = {}
for no in range(nrec):
    raw = mft[no * rec_size:(no + 1) * rec_size]
    bit = no // 8 < len(mftbm) and (mftbm[no // 8] >> (no % 8)) & 1
    if raw[:4] != b'FILE':
        if bit and not 16 <= no < 24: err('record %d: marked in use but no FILE record' % no)
        continue
    r = fixup(raw, rec_size, 'record %d' % no)
    if r is None: continue
    flags = struct.unpack_from('<H', r, 22)[0]
    inuse = flags & 1
    if inuse and not bit: err('record %d in use but free in the $MFT bitmap' % no)
    if bit and not inuse and not 16 <= no < 24: err('record %d marked in the $MFT bitmap but not in use' % no)
    if inuse: recs[no] = r

# attributes of a file: its base record plus extension records (attribute lists)
ext = {}
for no, r in recs.items():
    b = struct.unpack_from('<Q', r, 32)[0] & 0xFFFFFFFFFFFF
    if b: ext.setdefault(b, []).append(no)
def all_attrs(no):
    out = list(attrs(recs[no]))
    for x in ext.get(no, []): out += list(attrs(recs[x]))
    return out

# ---- $UpCase ----
up_rec = recs[10]
up_raw = read_nonres([a for t, n, a in attrs(up_rec) if t == 0x80 and not n][0])
upcase = struct.unpack('<65536H', up_raw[:131072])
def ukey(name): return [upcase[ord(c)] if ord(c) < 65536 else ord(c) for c in name]
def coll(a, b):
    ua, ub = ukey(a), ukey(b)
    if ua != ub: return -1 if ua < ub else 1
    ea, eb = [ord(c) for c in a], [ord(c) for c in b]
    return (ea > eb) - (ea < eb)

# ---- clusters ----
owner = {}
bitmap = read_nonres([a for t, n, a in attrs(recs[6]) if t == 0x80 and not n][0])
used = 0
for no, r in recs.items():
    if struct.unpack_from('<Q', r, 32)[0]: continue      # extension records belong to their base
    for t, n, a in all_attrs(no):
        if not a[8]: continue
        for vcn, lcn, ln in runs(a):
            if lcn is None: continue
            for c in range(lcn, lcn + ln):
                if c in owner and owner[c] != (no, t, n):
                    err('cluster %d used by record %d (%x %s) and record %d' % (c, no, t, n, owner[c][0])); break
                owner[c] = (no, t, n)
                if c >= total or not (bitmap[c // 8] >> (c % 8)) & 1: err('cluster %d of record %d (%x) is free in $Bitmap' % (c, no, t)); break
setbits = sum(bin(x).count('1') for x in bitmap[:(total + 7) // 8])
lost = setbits - len(owner) - (1 if 0 not in owner else 0)
notes.append('%d clusters in use, %d set in $Bitmap but unused' % (len(owner), max(lost, 0)))

# ---- directories ----
named = {}
def fn_parse(k):
    parent = struct.unpack_from('<Q', k, 0)[0]
    nl, ns = k[64], k[65]
    return parent, k[66:66 + 2 * nl].decode('utf-16-le', 'surrogatepass'), ns

def entries(buf, hoff):
    eo, il = struct.unpack_from('<II', buf, hoff)
    p, out = hoff + eo, []
    while p < hoff + il:
        ref, el, kl, fl = struct.unpack_from('<QHHH', buf, p)
        if el < 16: err('bad index entry length'); break
        sub = struct.unpack_from('<Q', buf, p + el - 8)[0] if fl & 1 else None
        key = buf[p + 16:p + 16 + kl] if not fl & 2 else None
        out.append((ref, key, sub, fl))
        if fl & 2: break
        p += el
    return out

ndirs = nentries = 0
for no, r in recs.items():
    if not struct.unpack_from('<H', r, 22)[0] & 2: continue
    al = {(t, n): a for t, n, a in attrs(r)}
    if (0x90, '$I30') not in al: continue
    ndirs += 1
    ir = value(al[(0x90, '$I30')])
    ia = al.get((0xA0, '$I30'))
    ibm = al.get((0xB0, '$I30'))
    ibits = (value(ibm) if not ibm[8] else read_nonres(ibm)) if ibm else b''
    ia_runs = runs(ia) if ia else []
    ia_size = struct.unpack_from('<Q', ia, 48)[0] if ia else 0
    vsize = cs if idx_size >= cs else 512
    seen_blocks = set()
    leaf_depths = set()
    def block(vcn):
        off = vcn * vsize
        if off + idx_size > ia_size: err('dir %d: subnode VCN %d past $INDEX_ALLOCATION' % (no, vcn)); return None
        b = (off // idx_size)
        if not (b // 8 < len(ibits) and (ibits[b // 8] >> (b % 8)) & 1): err('dir %d: index block %d in use but free in its $BITMAP' % (no, b))
        raw = bytearray()
        for v0, lcn, ln in ia_runs:
            for c in range(ln):
                if (v0 + c) * cs >= off and (v0 + c) * cs < off + idx_size: raw += img[(lcn + c) * cs:(lcn + c + 1) * cs]
        if len(raw) < idx_size:                           # index blocks smaller than a cluster
            for v0, lcn, ln in ia_runs:
                if v0 * cs <= off < (v0 + ln) * cs:
                    start = lcn * cs + (off - v0 * cs); raw = bytearray(img[start:start + idx_size])
        if raw[:4] != b'INDX': err('dir %d: block at VCN %d is not INDX' % (no, vcn)); return None
        bb = fixup(raw, idx_size, 'dir %d INDX %d' % (no, vcn))
        if bb is not None and struct.unpack_from('<Q', bb, 16)[0] != vcn: err('dir %d: INDX VCN field wrong' % no)
        seen_blocks.add(b)
        return bb
    def walk(ents, lo, hi, depth):
        global nentries
        prev = None
        for ref, key, sub, fl in ents:
            name = None
            if key is not None:
                nentries += 1
                parent, name, ns = fn_parse(key)
                if prev is not None and coll(prev, name) >= 0: err('dir %d: %r not after %r' % (no, name, prev))
                if lo is not None and coll(lo, name) >= 0: err('dir %d: %r below its subtree bound %r' % (no, name, lo))
                if hi is not None and coll(name, hi) >= 0: err('dir %d: %r above its subtree bound %r' % (no, name, hi))
                rn, seq = ref & 0xFFFFFFFFFFFF, ref >> 48
                if parent & 0xFFFFFFFFFFFF != no: err('dir %d: entry %r has parent %d' % (no, name, parent & 0xFFFFFFFFFFFF))
                t = recs.get(rn)
                if t is None: err('dir %d: entry %r names record %d, which is not in use' % (no, name, rn))
                else:
                    if struct.unpack_from('<H', t, 16)[0] != seq: err('dir %d: entry %r: sequence %d, record has %d' % (no, name, seq, struct.unpack_from('<H', t, 16)[0]))
                    fns = [fn_parse(value(a)) for tt, n, a in all_attrs(rn) if tt == 0x30]
                    if not any(f[1] == name and f[0] & 0xFFFFFFFFFFFF == no for f in fns): err('dir %d: entry %r: record %d has no such $FILE_NAME' % (no, name, rn))
                    named.setdefault(rn, set()).add((no, name))
            if sub is not None:
                bb = block(sub)
                if bb is not None: walk(entries(bb, 24), prev if prev is not None else lo, name if name is not None else hi, depth + 1)
            elif fl & 2: leaf_depths.add(depth)
            if name is not None: prev = name
        return
    walk(entries(ir, 16), None, None, 0)
    if len(leaf_depths) > 1: err('dir %d: leaves at different depths %s' % (no, sorted(leaf_depths)))
    if ia:
        nb = ia_size // idx_size
        for b in range(nb):
            if b // 8 < len(ibits) and (ibits[b // 8] >> (b % 8)) & 1 and b not in seen_blocks:
                notes.append('dir %d: index block %d marked used but not reachable' % (no, b))

for no, r in recs.items():
    if no < 16 or struct.unpack_from('<Q', r, 32)[0]: continue
    for t, n, a in all_attrs(no):
        if t != 0x30: continue
        parent, name, ns = fn_parse(value(a))
        if (parent & 0xFFFFFFFFFFFF, name) not in named.get(no, set()):
            err('record %d: name %r is not in the index of directory %d' % (no, name, parent & 0xFFFFFFFFFFFF))

vi = value([a for t, n, a in attrs(recs[3]) if t == 0x70][0])
dirty = struct.unpack_from('<H', vi, 10)[0] & 1
if dirty:
    (err if want_clean else notes.append)('the volume is marked dirty')

errors = [e for e in errors if e is not None] + (['... more errors'] if None in errors else [])
print('ntfscheck: %d records in use, %d directories, %d index entries; %s' % (len(recs), ndirs, nentries, '; '.join(notes[:4])))
for e in errors: print('  ERROR', e)
print('ntfscheck:', 'OK' if not errors else '%d problem(s)' % len(errors))
sys.exit(1 if errors else 0)
