#!/usr/bin/env python3
"""ntfsprep.py dirty|logfile|journal IMAGE - make an NTFS image Portals must refuse to
write: "dirty" sets the dirty flag in $Volume ($MFT and $MFTMirr); "logfile"
puts a restart page with a client in use (not clean) at the start of $LogFile;
"journal" damages the first block of our own journal in $LogFile (fs/ntfs_journal.c)."""
import struct, sys
mode, path = sys.argv[1], sys.argv[2]
f = open(path, 'r+b'); img = bytearray(f.read())
bps, spc = struct.unpack_from('<HB', img, 11); cs = bps * spc
mft, mirr = struct.unpack_from('<QQ', img, 48)
rs = img[64] * cs if img[64] < 128 else 1 << (256 - img[64])
def rec_off(base, n): return base * cs + n * rs
def attr(off, typ):
    p = off + struct.unpack_from('<H', img, off + 20)[0]
    while True:
        t, l = struct.unpack_from('<II', img, p)
        if t == 0xFFFFFFFF: return None
        if t == typ: return p
        p += l
if mode == 'dirty':
    for base in (mft, mirr):
        a = attr(rec_off(base, 3), 0x70)
        vo = struct.unpack_from('<H', img, a + 20)[0]
        fl = struct.unpack_from('<H', img, a + vo + 10)[0]
        struct.pack_into('<H', img, a + vo + 10, fl | 1)
elif mode == 'logfile':
    a = attr(rec_off(mft, 2), 0x80)
    ro = struct.unpack_from('<H', img, a + 32)[0]; h = img[a + ro]
    ls, os_ = h & 15, h >> 4
    lcn = int.from_bytes(img[a + ro + 1 + ls:a + ro + 1 + ls + os_], 'little', signed=True)
    pg = bytearray(4096)
    pg[0:4] = b'RSTR'
    struct.pack_into('<HHQIIHHH', pg, 4, 0x1E, 9, 0, 4096, 4096, 0x30, 1, 1)
    struct.pack_into('<QHHHH', pg, 0x30, 0x1234, 1, 0xFFFF, 0, 0)      # a client in use, not clean
    usn = 1
    struct.pack_into('<H', pg, 0x1E, usn)
    for i in range(1, 9):
        t = i * 512 - 2
        pg[0x1E + 2 * i:0x20 + 2 * i] = pg[t:t + 2]
        struct.pack_into('<H', pg, t, usn)
    img[lcn * cs:lcn * cs + 4096] = pg
elif mode == 'journal':
    i = img.find(b'PNTFSJB1')
    assert i > 0 and i % 4096 == 0
    img[i + 2000] ^= 0x55
f.seek(0); f.write(img); f.close()
