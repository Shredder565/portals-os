#!/usr/bin/env python3
"""mkgpt.py DISK FATIMAGE - wrap a FAT file system image into a GPT disk image
with one EFI System Partition (starting at 1 MiB). Uses only the Python
standard library, so the build needs no partitioning tools.
(Copied from core/tools/mkgpt.py.)"""
import struct, sys, uuid, zlib

SECTOR = 512
ESP_TYPE = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")


def header(cur, backup, first, last, entries_lba, disk_guid, entries_crc):
    h = struct.pack("<8sIIIIQQQQ16sQIII", b"EFI PART", 0x00010000, 92, 0, 0,
                    cur, backup, first, last, disk_guid.bytes_le,
                    entries_lba, 128, 128, entries_crc)
    crc = zlib.crc32(h)
    h = h[:16] + struct.pack("<I", crc) + h[20:]
    return h.ljust(SECTOR, b"\0")


def main():
    disk, fat = sys.argv[1], sys.argv[2]
    data = open(fat, "rb").read()
    if len(data) % SECTOR:
        data += b"\0" * (SECTOR - len(data) % SECTOR)
    start = 2048                                   # 1 MiB alignment
    end = start + len(data) // SECTOR - 1
    total = ((end + 34 + 2047) // 2048) * 2048
    last_usable = total - 34

    entry = struct.pack("<16s16sQQQ72s", ESP_TYPE.bytes_le, uuid.uuid4().bytes_le,
                        start, end, 0, "PORTALS".encode("utf-16-le"))
    entries = entry.ljust(128 * 128, b"\0")
    ecrc = zlib.crc32(entries)
    dguid = uuid.uuid4()

    mbr = bytearray(SECTOR)                        # protective MBR
    mbr[446:462] = struct.pack("<BBBBBBBBII", 0, 0, 2, 0, 0xEE, 0xFF, 0xFF, 0xFF, 1,
                               min(total - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xaa"

    with open(disk, "wb") as f:
        f.truncate(total * SECTOR)
        f.write(mbr)
        f.write(header(1, total - 1, 34, last_usable, 2, dguid, ecrc))
        f.write(entries)
        f.seek(start * SECTOR)
        f.write(data)
        f.seek((total - 33) * SECTOR)
        f.write(entries)
        f.write(header(total - 1, 1, 34, last_usable, total - 33, dguid, ecrc))


if __name__ == "__main__":
    main()
