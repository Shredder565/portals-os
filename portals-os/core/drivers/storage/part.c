/*
 * part.c - partition tables: GPT (behind its protective MBR) and MBR
 * (four primary entries plus the chain of logical partitions inside an
 * extended one). Each partition becomes a blkdev named "<disk>p<n>".
 * A disk that starts with a FAT or NTFS boot sector has no table at all
 * ("superfloppy"); the file systems then mount the whole disk.
 */
#include "blk.h"

u32 blk_crc32(const void *p, u64 n, u32 crc)
{
    const u8 *b = p;
    crc = ~crc;
    while (n--) {
        crc ^= *b++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1));
    }
    return ~crc;
}

static u32 le32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u64 le64(const u8 *p) { return le32(p) | (u64)le32(p + 4) << 32; }

static int part_read(blkdev *d, u64 lba, u32 n, void *buf) { return blk_read(d->parent, d->start + lba, n, buf); }
static int part_write(blkdev *d, u64 lba, u32 n, const void *buf) { return blk_write(d->parent, d->start + lba, n, buf); }
static int part_flush(blkdev *d) { return blk_flush(d->parent); }

blkdev *part_add(blkdev *disk, int no, u64 start, u64 count)
{
    if (!count || start >= disk->sectors || start + count > disk->sectors) return NULL;
    blkdev *p = sg_malloc(sizeof *p);
    if (!p) return NULL;
    char *s = p->name;
    for (const char *t = disk->name; *t && s < p->name + 11; ) *s++ = *t++;
    *s++ = 'p';
    if (no >= 10) *s++ = (char)('0' + no / 10);
    *s++ = (char)('0' + no % 10);
    p->sector_size = disk->sector_size;
    p->sectors = count;
    p->read = part_read; p->write = part_write; p->flush = part_flush;
    p->parent = disk; p->start = start; p->part_no = no;
    return p;
}

/* The table's first copy (lba 1) or its second one (the last sector). */
static int scan_gpt_at(blkdev *disk, u8 *buf, u64 lba)
{
    u32 ss = disk->sector_size;
    if (blk_read(disk, lba, 1, buf) || memcmp(buf, "EFI PART", 8)) return -1;
    u32 hsize = le32(buf + 12), hcrc = le32(buf + 16);
    if (hsize < 92 || hsize > ss) return -1;
    memset(buf + 16, 0, 4);
    if (blk_crc32(buf, hsize, 0) != hcrc) { sg_log("[storage] %s: GPT header checksum wrong\n", disk->name); return -1; }
    u64 table = le64(buf + 72);
    u32 n = le32(buf + 80), esize = le32(buf + 84), tcrc = le32(buf + 88);
    if (esize < 128 || esize > ss || ss % esize || n > 1024) return -1;
    u32 tsecs = (u32)(((u64)n * esize + ss - 1) / ss);
    u8 *tab = sg_malloc((u64)tsecs * ss);
    if (!tab) return -1;
    int found = 0;
    if (blk_read(disk, table, tsecs, tab) == 0 && blk_crc32(tab, (u64)n * esize, 0) == tcrc) {
        for (u32 i = 0; i < n; i++) {
            u8 *e = tab + (u64)i * esize, zero[16] = {0};
            if (!memcmp(e, zero, 16)) continue;               /* unused entry */
            u64 first = le64(e + 32), last = le64(e + 40);
            blkdev *p = part_add(disk, (int)i + 1, first, last - first + 1);
            if (!p) continue;
            memcpy(p->type_guid, e, 16);
            memcpy(p->uniq_guid, e + 16, 16);
            blk_register(p);
            found++;
        }
    } else { sg_log("[storage] %s: GPT partition table unreadable or checksum wrong\n", disk->name); found = -1; }
    sg_free(tab);
    return found;
}
static int scan_gpt(blkdev *disk, u8 *buf, int protective)
{
    int found = scan_gpt_at(disk, buf, 1);
    if (found >= 0 || !protective) return found;
    found = scan_gpt_at(disk, buf, disk->sectors - 1);       /* a power cut while the table was written, a bad sector ... */
    if (found >= 0) sg_log("[storage] %s: the first copy of the partition table is damaged; using the second one\n", disk->name);
    return found;
}

/* A FAT or NTFS boot sector right at sector 0? */
static int is_boot_sector(const u8 *b)
{
    if (b[0] != 0xEB && b[0] != 0xE9) return 0;
    if (!memcmp(b + 3, "NTFS    ", 8)) return 1;
    u16 bps = (u16)(b[11] | b[12] << 8);
    return (bps == 512 || bps == 1024 || bps == 2048 || bps == 4096) && b[13] && b[16] &&
           (!memcmp(b + 54, "FAT", 3) || !memcmp(b + 82, "FAT", 3));
}

static int scan_mbr(blkdev *disk, u8 *buf)
{
    if (blk_read(disk, 0, 1, buf) || buf[510] != 0x55 || buf[511] != 0xAA) return 0;
    u8 tab[64];
    memcpy(tab, buf + 446, 64);
    int found = 0, logical = 5;
    for (int i = 0; i < 4; i++) {
        u8 *e = tab + i * 16, type = e[4];
        u32 start = le32(e + 8), count = le32(e + 12);
        if (!type || !count) continue;
        if (type == 0x05 || type == 0x0F || type == 0x85) {   /* extended: follow the EBR chain */
            u32 ebr = 0;
            for (int guard = 0; guard < 64; guard++) {
                if (blk_read(disk, start + ebr, 1, buf) || buf[510] != 0x55 || buf[511] != 0xAA) break;
                u8 *l = buf + 446, *next = buf + 462;
                blkdev *p = l[4] ? part_add(disk, logical, (u64)start + ebr + le32(l + 8), le32(l + 12)) : NULL;
                u32 nstart = le32(next + 8);
                if (p) { p->mbr_type = l[4]; blk_register(p); found++; logical++; }
                if (!next[4] || !nstart) break;
                ebr = nstart;
            }
            continue;
        }
        blkdev *p = part_add(disk, i + 1, start, count);
        if (p) { p->mbr_type = type; blk_register(p); found++; }
    }
    return found;
}

int part_scan(blkdev *disk)
{
    u8 *buf = sg_malloc(disk->sector_size);
    if (!buf) return 0;
    int found = 0;
    if (blk_read(disk, 0, 1, buf) == 0) {
        int protective = buf[510] == 0x55 && buf[511] == 0xAA && buf[446 + 4] == 0xEE;
        if (protective || !is_boot_sector(buf)) {
            found = scan_gpt(disk, buf, protective);
            if (found >= 0) sg_log("[storage] %s: GPT, %d partition(s)\n", disk->name, found);
            else if (!protective) {
                found = scan_mbr(disk, buf);
                if (found) sg_log("[storage] %s: MBR, %d partition(s)\n", disk->name, found);
            }
        } else sg_log("[storage] %s: no partition table (file system on the whole disk)\n", disk->name);
    }
    sg_free(buf);
    return found < 0 ? 0 : found;
}
