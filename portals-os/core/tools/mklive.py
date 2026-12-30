#!/usr/bin/env python3
"""mklive.py CORE.EFI FOLDER OUT.EFI - Portals Core with its files inside, for the live ISO.

FOLDER is laid out like the disk (PORTALS/APPS/..., PORTALS/STARTUP.TXT). The files become a PE section ".live"
(format: src/ramdisk.c, from_image), so the firmware loads them together with the kernel and nothing has to be found on
the stick or CD afterwards. Only the standard library: also run by the ISO's build (config/hooks/normal/9080-*).
"""
import os, struct, sys


def main():
    core, folder, out = sys.argv[1:]
    d = bytearray(open(core, "rb").read())
    names = []
    for top, dirs, fs in os.walk(folder):
        dirs.sort()
        for f in sorted(fs):
            p = os.path.join(top, f)
            n = "\\" + os.path.relpath(p, folder).replace(os.sep, "\\")
            if len(n.encode()) > 63:
                sys.exit("mklive: name too long: " + n)
            names.append((n, p))
    head, body, at = b"PORTLIVE" + struct.pack("<Q", len(names)), [], 16 + 80 * len(names)
    for n, p in names:
        data = open(p, "rb").read()
        head += struct.pack("<64sQQ", n.encode(), len(data), at)
        data += bytes(16 - len(data) % 16)                  # at least one 0 after each file
        body.append(data)
        at += len(data)
    blob = head + b"".join(body)

    pe = struct.unpack_from("<I", d, 0x3C)[0]
    assert d[pe:pe + 4] == b"PE\0\0" and struct.unpack_from("<H", d, pe + 24)[0] == 0x20B, "not a PE32+ file"
    n, = struct.unpack_from("<H", d, pe + 6)
    opt, = struct.unpack_from("<H", d, pe + 20)
    salign, falign = struct.unpack_from("<II", d, pe + 24 + 32)
    simage, sheaders = struct.unpack_from("<II", d, pe + 24 + 56)
    row = pe + 24 + opt + 40 * n
    first = min(struct.unpack_from("<I", d, pe + 24 + opt + 40 * i + 20)[0] or 1 << 30 for i in range(n))
    if row + 40 > min(sheaders, first) or any(d[row:row + 40]):
        sys.exit("mklive: no room for one more section header")
    # COFF symbols at the end of the file would be in the way of nobody, but the header must not point into our data
    raw = (len(d) + falign - 1) // falign * falign
    d += bytes(raw - len(d))
    va = (simage + salign - 1) // salign * salign
    rawsize = (len(blob) + falign - 1) // falign * falign
    struct.pack_into("<8sIIIIIIHHI", d, row, b".live", len(blob), va, rawsize, raw, 0, 0, 0, 0, 0x40000040)   # initialised data, read
    struct.pack_into("<H", d, pe + 6, n + 1)
    struct.pack_into("<I", d, pe + 24 + 56, (va + len(blob) + salign - 1) // salign * salign)
    struct.pack_into("<I", d, pe + 24 + 64, 0)              # the checksum (nobody checks it for an EFI program)
    with open(out, "wb") as f:
        f.write(d + blob + bytes(rawsize - len(blob)))
    print("mklive: %d files, %d KB -> %s (%d KB)" % (len(names), len(blob) // 1024, out, (len(d) + rawsize) // 1024))


main()
