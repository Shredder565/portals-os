/*
 * probe.c - what is in a partition, said in words a person can decide by:
 * "Windows (NTFS)", "Linux (ext4)", "encrypted with BitLocker", "part of a RAID".
 * Signatures only (offsets and magic numbers as published by each project);
 * nothing is mounted and nothing is written. Whether an NTFS volume holds a
 * Windows is seen by the caller, which can look for its folders (setup_sys.c).
 */
#include "setup.h"

static u16 g16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 g32(const u8 *p) { return g16(p) | (u32)g16(p + 2) << 16; }

typedef struct { const sio *d; u64 first, count, at; u32 n; u8 *b; } win;
/* n bytes at byte offset off of the partition (up to 4 KB, inside one 8-sector window); NULL if not there */
static const u8 *peek(win *w, u64 off, u32 n)
{
    u64 s = off / 512;
    if (s >= w->count || (off + n + 511) / 512 > w->count) return NULL;
    if (w->n && s >= w->at && (off + n + 511) / 512 <= w->at + w->n) return w->b + (off - w->at * 512);
    u32 k = w->count - s > 16 ? 16 : (u32)(w->count - s);
    if (off % 512 + n > k * 512u || w->d->read(w->d->ctx, w->first + s, k, w->b)) { w->n = 0; return NULL; }
    w->at = s; w->n = k;
    return w->b + off % 512;
}
static int is(win *w, u64 off, const char *magic, u32 n) { const u8 *p = peek(w, off, n); return p && !memcmp(p, magic, n); }

static void set(probe *o, u32 fl, const char *fs, const char *what)
{
    int i = 0;
    o->flags = fl;
    for (; fs[i] && i < (int)sizeof o->fs - 1; i++) o->fs[i] = fs[i];
    o->fs[i] = 0;
    for (i = 0; what[i] && i < (int)sizeof o->what - 1; i++) o->what[i] = what[i];
    o->what[i] = 0;
}

/* members of something that spans disks: found at both ends */
static int raid(win *w, probe *o)
{
    static const u8 md[4] = { 0xFC, 0x4E, 0x2B, 0xA9 };
    u64 n = w->count;
    const u8 *p;
    if (((p = peek(w, 0, 4)) && !memcmp(p, md, 4)) || ((p = peek(w, 4096, 4)) && !memcmp(p, md, 4)) ||
        (n > 32 && (p = peek(w, ((n - 16) & ~7ull) * 512, 4)) && !memcmp(p, md, 4)) || (n > 256 && (p = peek(w, ((n & ~127ull) - 128) * 512, 4)) && !memcmp(p, md, 4)))
        { set(o, PC_LINUX | PC_RAID, "Linux RAID", "one disk of a Linux software RAID"); return 1; }
    if (n > 2 && is(w, (n - 2) * 512, "Intel Raid ISM Cfg Sig. ", 24)) { set(o, PC_RAID, "Intel RAID", "one disk of an Intel (firmware) RAID"); return 1; }
    if ((p = peek(w, (n - 1) * 512, 4)) && p[0] == 0xDE && p[1] == 0x11 && p[2] == 0xDE && p[3] == 0x11) { set(o, PC_RAID, "DDF RAID", "one disk of a hardware or firmware RAID"); return 1; }
    for (int i = 0; i < 4; i++) if (is(w, 512ull * (u32)i, "LABELONE", 8) && is(w, 512ull * (u32)i + 24, "LVM2 001", 8)) { set(o, PC_LINUX | PC_RAID, "LVM", "Linux LVM (may belong together with other disks)"); return 1; }
    for (int l = 0; l < 4; l++)                                              /* ZFS: a label's uberblocks (1 KB each), either byte order */
        for (int k = 0; k < 8; k++) {
            u64 lab = l < 2 ? 262144ull * (u32)l : (n * 512 & ~262143ull) - 262144ull * (u32)(4 - l);
            if (n * 512 < 1048576 || !(p = peek(w, lab + 131072 + 1024u * (u32)k, 8))) continue;
            if ((g32(p) == 0x00BAB10C && !g32(p + 4)) || (!g32(p) && p[4] == 0x00 && p[5] == 0xBA && p[6] == 0xB1 && p[7] == 0x0C)) { set(o, PC_LINUX | PC_RAID, "ZFS", "ZFS (may belong together with other disks)"); return 1; }
        }
    return 0;
}

static int content(win *w, probe *o)
{
    static const u8 bl2go[16] = { 0x3B, 0xD6, 0x67, 0x49, 0x29, 0x2E, 0xD8, 0x4A, 0x83, 0x99, 0xF6, 0xA3, 0x39, 0xE3, 0xD0, 0x01 };
    const u8 *p;
    if (raid(w, o)) return 1;
    if (is(w, 3, "-FVE-FS-", 8) || is(w, 424, (const char *)bl2go, 16)) set(o, PC_WINDOWS | PC_CRYPT | PC_DATA, "BitLocker", "encrypted with BitLocker (Windows)");
    else if (is(w, 0, "LUKS\xBA\xBE", 6)) set(o, PC_LINUX | PC_CRYPT | PC_DATA, "LUKS", "encrypted Linux (LUKS)");
    else if (is(w, 3, "NTFS    ", 8)) set(o, PC_DATA, "NTFS", "files (NTFS)");
    else if (is(w, 3, "EXFAT   ", 8)) set(o, PC_DATA, "exFAT", "files (exFAT)");
    else if (is(w, 3, "ReFS\0\0\0\0", 8)) set(o, PC_WINDOWS | PC_DATA, "ReFS", "files (Windows ReFS)");
    else if (is(w, 82, "FAT32   ", 8)) set(o, PC_DATA, "FAT32", "files (FAT32)");
    else if (is(w, 54, "FAT1", 4) || is(w, 54, "FAT  ", 5)) set(o, PC_DATA, "FAT", "files (FAT)");
    else if ((p = peek(w, 1024 + 0x38, 2)) && g16(p) == 0xEF53) {
        p = peek(w, 1024, 128);
        int ext4 = p && (g32(p + 0x60) & 0x2C0), ext3 = p && (g32(p + 0x5C) & 4);
        set(o, PC_LINUX | PC_DATA, ext4 ? "ext4" : ext3 ? "ext3" : "ext2", ext4 ? "Linux files (ext4)" : ext3 ? "Linux files (ext3)" : "Linux files (ext2)");
    }
    else if (is(w, 65536 + 64, "_BHRfS_M", 8)) set(o, PC_LINUX | PC_DATA, "Btrfs", "Linux files (Btrfs)");
    else if (is(w, 0, "XFSB", 4)) set(o, PC_LINUX | PC_DATA, "XFS", "Linux files (XFS)");
    else if ((p = peek(w, 1024, 4)) && g32(p) == 0xF2F52010) set(o, PC_LINUX | PC_DATA, "F2FS", "Linux files (F2FS)");
    else if (is(w, 4096 - 10, "SWAPSPACE2", 10) || is(w, 4096 - 10, "SWAP-SPACE", 10)) set(o, PC_LINUX, "swap", "Linux swap space");
    else if (is(w, 4096 + 24, "\xC6\x85\x73\xF6\x4E\x1A\x45\xCA\x82\x65\xF5\x7F\x48\xBA\x6D\x81", 16)) set(o, PC_LINUX | PC_RAID, "bcache", "Linux bcache (belongs together with another disk)");
    else if (is(w, 32, "NXSB", 4)) set(o, PC_DATA, "APFS", "macOS files (APFS)");
    else if (is(w, 1024, "H+", 2) || is(w, 1024, "HX", 2)) set(o, PC_DATA, "HFS+", "macOS files (HFS+)");
    else if (is(w, 32769, "CD001", 5)) set(o, PC_DATA, "ISO 9660", "the image of a CD or DVD");
    else return 0;
    return 1;
}
static int blank(win *w)                                                     /* the first 64 KB and a few places further on are zero */
{
    for (int i = 0; i < 16 + 6; i++) {
        u64 off = i < 16 ? 4096ull * (u32)i : (w->count >> 3) * (u32)(i - 15) / 8 * 4096;
        const u8 *p = peek(w, off, w->count - off / 512 < 8 ? 512 : 4096);
        if (!p) return i > 0;
        for (int k = 0; k < (w->count - off / 512 < 8 ? 512 : 4096); k++) if (p[k]) return 0;
    }
    return 1;
}

/* ---- types ---- */
static const struct { u8 g[16]; const char *name; u32 fl; } types[] = {
    { { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B }, "EFI system partition", PC_ESP },
    { { 'P', 'O', 'R', 'T', 'A', 'L', 'S', 'C', 'O', 'R', 'E', ' ', 'N', 'T', 'F', 'S' }, "Portals", PC_PORTALS },
    { { 0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D, 0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE }, "Microsoft reserved partition", PC_WINDOWS },
    { { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 }, "Basic data partition", 0 },
    { { 0xA4, 0xBB, 0x94, 0xDE, 0xD1, 0x06, 0x40, 0x4D, 0xA1, 0x6A, 0xBF, 0xD5, 0x01, 0x79, 0xD6, 0xAC }, "Windows recovery partition", PC_WINDOWS },
    { { 0xAA, 0xC8, 0x08, 0x58, 0x8F, 0x7E, 0xE0, 0x42, 0x85, 0xD2, 0xE1, 0xE9, 0x04, 0x34, 0xCF, 0xB3 }, "Windows dynamic disk data", PC_WINDOWS | PC_RAID },
    { { 0xA0, 0x60, 0x9B, 0xAF, 0x31, 0x14, 0x62, 0x4F, 0xBC, 0x68, 0x33, 0x11, 0x71, 0x4A, 0x69, 0xAD }, "Windows dynamic disk", PC_WINDOWS | PC_RAID },
    { { 0x8F, 0xAF, 0x5C, 0xE7, 0x80, 0xF6, 0xEE, 0x4C, 0xAF, 0xA3, 0xB0, 0x01, 0xE5, 0x6E, 0xFC, 0x2D }, "Windows Storage Spaces", PC_WINDOWS | PC_RAID },
    { { 0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4 }, "Linux partition", PC_LINUX },
    { { 0x6D, 0xFD, 0x57, 0x06, 0xAB, 0xA4, 0xC4, 0x43, 0x84, 0xE5, 0x09, 0x33, 0xC8, 0x4B, 0x4F, 0x4F }, "Linux swap", PC_LINUX },
    { { 0x79, 0xD3, 0xD6, 0xE6, 0x07, 0xF5, 0xC2, 0x44, 0xA2, 0x3C, 0x23, 0x8F, 0x2A, 0x3D, 0xF9, 0x28 }, "Linux LVM", PC_LINUX | PC_RAID },
    { { 0x0F, 0x88, 0x9D, 0xA1, 0xFC, 0x05, 0x3B, 0x4D, 0xA0, 0x06, 0x74, 0x3F, 0x0F, 0x84, 0x91, 0x1E }, "Linux RAID", PC_LINUX | PC_RAID },
    { { 0x48, 0x61, 0x68, 0x21, 0x49, 0x64, 0x6F, 0x6E, 0x74, 0x4E, 0x65, 0x65, 0x64, 0x45, 0x46, 0x49 }, "BIOS boot partition", PC_LINUX },
};
const char *part_type_name(const u8 t[16])
{
    for (u32 i = 0; i < sizeof types / sizeof *types; i++) if (!memcmp(types[i].g, t, 16)) return types[i].name;
    return "Partition of an unknown kind";
}

void probe_part(const sio *d, u64 first, u64 count, const u8 *type, u8 mbr, probe *o)
{
    win w = { d, first, count, 0, 0, sg_malloc(16 * 512) };
    memset(o, 0, sizeof *o);
    if (!w.b) return;
    const char *tn = type ? part_type_name(type) : NULL;
    u32 tf = 0;
    for (u32 i = 0; type && i < sizeof types / sizeof *types; i++) if (!memcmp(types[i].g, type, 16)) tf = types[i].fl;
    if (mbr == 0x42) { tf = PC_WINDOWS | PC_RAID; tn = "Windows dynamic disk"; }
    if (!content(&w, o)) {
        if (blank(&w)) set(o, PC_EMPTY, "", "empty");
        else set(o, PC_DATA, "", "something Portals does not recognise");
    }
    /* what the table says it is for goes before what we saw - except encryption and RAID, which matter more */
    char fs[24];
    u32 seen = o->flags;
    memcpy(fs, o->fs, sizeof fs);
    if (tf & PC_ESP) set(o, PC_ESP | (seen & (PC_CRYPT | PC_RAID | PC_EMPTY)), fs, seen & PC_EMPTY ? "EFI system partition (empty)" : "EFI system partition (starts the computer)");
    else if (tf & PC_PORTALS) set(o, PC_PORTALS | PC_DATA, fs, "Portals");
    else if (tf && (seen & (PC_CRYPT | PC_RAID))) o->flags |= tf;
    else if (tf) {
        int own = (tf & PC_WINDOWS) || (seen & PC_EMPTY) || !fs[0];       /* the type tells more than the contents */
        u32 fl = (seen & ~(u32)PC_EMPTY) | tf;
        if (own) set(o, fl, fs, tn); else o->flags = fl;
    }
    sg_free(w.b);
}
void probe_disk(const sio *d, probe *o)
{
    win w = { d, 0, d->sectors, 0, 0, sg_malloc(16 * 512) };
    memset(o, 0, sizeof *o);
    if (!w.b) return;
    if (!content(&w, o) && blank(&w)) set(o, PC_EMPTY, "", "empty");
    sg_free(w.b);
}
