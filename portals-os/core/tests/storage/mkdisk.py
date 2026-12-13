#!/usr/bin/env python3
"""mkdisk.py gpt|mbr DISK FSIMAGE... - put file system images into one disk
image with a partition table. GPT: one "Microsoft basic data" partition
each. MBR: the first three are primary partitions, the rest are logical
partitions inside an extended one (to test the EBR chain). Partitions
start on 1 MiB boundaries. Standard library only."""
import struct, sys, uuid, zlib

S = 512
MIB = 2048                                     # sectors


def align(n):
    return (n + MIB - 1) // MIB * MIB


def gpt(disk, images):
    datas = [open(p, "rb").read() for p in images]
    parts, lba = [], MIB
    for d in datas:
        n = (len(d) + S - 1) // S
        parts.append((lba, lba + n - 1, d))
        lba = align(lba + n)
    total = lba + MIB
    basic = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7")
    entries = b"".join(struct.pack("<16s16sQQQ72s", basic.bytes_le, uuid.uuid4().bytes_le, a, b, 0,
                                   "part{}".format(i).encode("utf-16-le")) for i, (a, b, _) in enumerate(parts))
    entries = entries.ljust(128 * 128, b"\0")
    ecrc = zlib.crc32(entries)
    dguid = uuid.uuid4()

    def header(cur, backup, elba):
        h = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x10000, 92, 0, 0, cur, backup, 34, total - 34,
                        dguid.bytes_le, elba, 128, 128, ecrc)
        return (h[:16] + struct.pack("<I", zlib.crc32(h)) + h[20:]).ljust(S, b"\0")

    with open(disk, "wb") as f:
        f.truncate(total * S)
        mbr = bytearray(S)
        mbr[446:462] = struct.pack("<BBBBBBBBII", 0, 0, 2, 0, 0xEE, 0xFF, 0xFF, 0xFF, 1, min(total - 1, 0xFFFFFFFF))
        mbr[510:512] = b"\x55\xaa"
        f.write(mbr)
        f.write(header(1, total - 1, 2))
        f.write(entries)
        for a, _, d in parts:
            f.seek(a * S); f.write(d)
        f.seek((total - 33) * S); f.write(entries)
        f.write(header(total - 1, 1, total - 33))


def mbr_entry(ptype, start, count):
    return struct.pack("<BBBBBBBBII", 0, 0xFE, 0xFF, 0xFF, ptype, 0xFE, 0xFF, 0xFF, start, count)


def fstype(d):
    return 0x07 if d[3:11] == b"NTFS    " else 0x0C


def mbr(disk, images):
    datas = [open(p, "rb").read() for p in images]
    sizes = [(len(d) + S - 1) // S for d in datas]
    with open(disk, "wb") as f:
        table, lba, writes = [], MIB, []
        for d, n in zip(datas[:3], sizes[:3]):
            table.append(mbr_entry(fstype(d), lba, n)); writes.append((lba, d)); lba = align(lba + n)
        if len(datas) > 3:
            ext_start, ebr = lba, lba
            logical = list(zip(datas[3:], sizes[3:]))
            for i, (d, n) in enumerate(logical):
                data_lba = ebr + MIB                                  # data 1 MiB after its EBR
                nxt = align(data_lba + n)
                e = bytearray(S)
                e[446:462] = mbr_entry(fstype(d), data_lba - ebr, n)
                if i + 1 < len(logical):
                    nn = logical[i + 1][1]
                    e[462:478] = mbr_entry(0x05, nxt - ext_start, MIB + nn)
                e[510:512] = b"\x55\xaa"
                writes.append((ebr, bytes(e))); writes.append((data_lba, d))
                ebr = nxt
            table.append(mbr_entry(0x0F, ext_start, ebr - ext_start))
            lba = ebr
        f.truncate((lba + MIB) * S)
        m = bytearray(S)
        m[440:444] = struct.pack("<I", 0x12345678)
        for i, t in enumerate(table):
            m[446 + 16 * i:462 + 16 * i] = t
        m[510:512] = b"\x55\xaa"
        f.write(m)
        for a, d in writes:
            f.seek(a * S); f.write(d)


if __name__ == "__main__":
    {"gpt": gpt, "mbr": mbr}[sys.argv[1]](sys.argv[2], sys.argv[3:])
