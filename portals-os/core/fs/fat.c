/*
 * fat.c - FAT12, FAT16 and FAT32, read and write, with long file names.
 *
 * Layout: boot sector (BPB) | reserved (FAT32: FSInfo) | FAT copies |
 * FAT12/16 fixed root directory | data clusters (numbered from 2).
 *
 * A node's id[]: [0] first cluster (0 = empty file; FAT12/16 root = 0),
 * [1] first cluster of the directory holding its entry, [2] index of the
 * short (8.3) entry there, [3] index of its first long-name entry.
 * Directories are addressed by first cluster; FIXED_ROOT means the
 * FAT12/16 root area. All writes go straight to the disk (write-through);
 * only FSInfo's free-cluster count waits for sync.
 */
#include "fs.h"

#define FIXED_ROOT 0
#define NO_ENTRY   0xFFFFFFFFull           /* id[1] of the root directory */
#define ATTR_LFN   0x0F
#define ATTR_VOLUME 0x08
#define ATTR_DIR   0x10

typedef struct {
    blkdev *dev;
    int  type;                             /* 12, 16 or 32 */
    u32  bps, spc, csize;                  /* bytes per sector, sectors per cluster, cluster bytes */
    u32  fat_start, fat_sectors, nfats;
    u32  root_start, root_entries;         /* FAT12/16 fixed root */
    u32  data_start, nclusters, root_cluster;
    u32  fsinfo, free_count, next_free;
    int  fsinfo_dirty;
    u32  serial;
    char label[12];
    u8  *fatwin; u32 fatwin_sec;           /* two cached FAT sectors (FAT12 entries may straddle) */
    u8  *sec; u64 sec_no;                  /* one cached directory sector */
    u8  *cbuf;                             /* one cluster */
    u32  walk_first, walk_idx, walk_cl;    /* last chain position looked up */
} fatvol;

typedef struct {                           /* a directory entry on disk */
    u8  name[11], attr, ntres, ctime_tenth;
    u16 ctime, cdate, adate, cluster_hi, mtime, mdate, cluster_lo;
    u32 size;
} __attribute__((packed)) dirent_t;

static u16 rd16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 rd32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static void wr32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

static int rd(fatvol *v, u64 sec, u32 n, void *buf) { return blk_read(v->dev, sec, n, buf) ? VFS_E_IO : 0; }
static int wr(fatvol *v, u64 sec, u32 n, const void *buf)
{
    if (v->sec_no >= sec && v->sec_no < sec + n) v->sec_no = ~0ull;      /* keep the cache honest */
    if (v->fatwin_sec != ~0u && sec < v->fat_start + v->fat_sectors * v->nfats && sec + n > v->fat_start) v->fatwin_sec = ~0u;
    return blk_write(v->dev, sec, n, buf) ? VFS_E_IO : 0;
}
static u64 cl_sector(fatvol *v, u32 c) { return v->data_start + (u64)(c - 2) * v->spc; }

/* ---- the FAT ---------------------------------------------------------------- */
static u32 eoc_min(fatvol *v) { return v->type == 12 ? 0xFF8 : v->type == 16 ? 0xFFF8 : 0x0FFFFFF8; }
static int is_eoc(fatvol *v, u32 x) { return x >= eoc_min(v) || x < 2; }

static int fat_window(fatvol *v, u32 off, u8 **p)
{
    u32 s = off / v->bps;
    if (v->fatwin_sec != s) {
        u32 n = s + 1 < v->fat_sectors ? 2 : 1;
        if (rd(v, v->fat_start + s, n, v->fatwin)) { v->fatwin_sec = ~0u; return VFS_E_IO; }
        v->fatwin_sec = s;
    }
    *p = v->fatwin + off % v->bps;
    return 0;
}

static u32 fat_off(fatvol *v, u32 c) { return v->type == 12 ? c + c / 2 : v->type == 16 ? c * 2 : c * 4; }

static u32 fat_get(fatvol *v, u32 c)
{
    u8 *p;
    if (c >= v->nclusters + 2 || fat_window(v, fat_off(v, c), &p)) return 0x0FFFFFFF;
    if (v->type == 12) { u16 x = rd16(p); return c & 1 ? x >> 4 : x & 0xFFF; }
    if (v->type == 16) return rd16(p);
    return rd32(p) & 0x0FFFFFFF;
}

static int fat_set(fatvol *v, u32 c, u32 val)
{
    u8 *p;
    u32 off = fat_off(v, c), s = off / v->bps;
    int e = fat_window(v, off, &p);
    if (e) return e;
    if (v->type == 12) {
        u16 x = rd16(p);
        x = c & 1 ? (u16)((x & 0x000F) | (val & 0xFFF) << 4) : (u16)((x & 0xF000) | (val & 0xFFF));
        p[0] = (u8)x; p[1] = (u8)(x >> 8);
    } else if (v->type == 16) { p[0] = (u8)val; p[1] = (u8)(val >> 8); }
    else wr32(p, (rd32(p) & 0xF0000000) | (val & 0x0FFFFFFF));
    u32 n = s + 1 < v->fat_sectors ? 2 : 1, keep = v->fatwin_sec;
    for (u32 f = 0; f < v->nfats; f++)
        if ((e = blk_write(v->dev, v->fat_start + f * v->fat_sectors + s, n, v->fatwin) ? VFS_E_IO : 0)) break;
    v->fatwin_sec = keep;
    return e;
}

/* Allocate one cluster, linked after prev (0 = none); zeroed if asked. */
static u32 alloc_cluster(fatvol *v, u32 prev, int zero)
{
    u32 c = v->next_free;
    for (u32 i = 0; i < v->nclusters; i++, c++) {
        if (c < 2 || c >= v->nclusters + 2) c = 2;
        if (fat_get(v, c) != 0) continue;
        if (fat_set(v, c, 0x0FFFFFFF)) return 0;
        if (prev && fat_set(v, prev, c)) return 0;
        if (zero) {
            memset(v->cbuf, 0, v->csize);
            if (wr(v, cl_sector(v, c), v->spc, v->cbuf)) return 0;
        }
        v->next_free = c + 1;
        if (v->free_count != ~0u) v->free_count--;
        v->fsinfo_dirty = 1;
        return c;
    }
    return 0;
}

static void free_chain(fatvol *v, u32 c)
{
    for (int guard = 0; c >= 2 && c < v->nclusters + 2 && guard < (int)v->nclusters; guard++) {
        u32 next = fat_get(v, c);
        fat_set(v, c, 0);
        if (v->free_count != ~0u) v->free_count++;
        v->fsinfo_dirty = 1;
        if (is_eoc(v, next)) break;
        c = next;
    }
    v->walk_first = 0;
}

/* The idx-th cluster of the chain starting at first (0 if the chain is shorter).
 * With grow, missing clusters are allocated (zeroed). */
static u32 chain_at(fatvol *v, u32 first, u32 idx, int grow)
{
    u32 c = first, i = 0;
    if (v->walk_first == first && first && v->walk_idx <= idx) { c = v->walk_cl; i = v->walk_idx; }
    while (i < idx) {
        u32 next = fat_get(v, c);
        if (is_eoc(v, next)) {
            if (!grow || !(next = alloc_cluster(v, c, 1))) return 0;
        }
        c = next; i++;
    }
    v->walk_first = first; v->walk_idx = idx; v->walk_cl = c;
    return c;
}

/* ---- directory entries ------------------------------------------------------- */
/* Read or write the idx-th 32-byte entry of a directory. Returns 1 past the end. */
static int dir_entry(fatvol *v, u32 dc, u32 idx, u8 *ent, int write)
{
    u64 sec;
    u32 per_sec = v->bps / 32;
    if (dc == FIXED_ROOT) {
        if (idx >= v->root_entries) return 1;
        sec = v->root_start + idx / per_sec;
    } else {
        u32 per_cl = v->csize / 32, c = chain_at(v, dc, idx / per_cl, 0);
        if (!c) return 1;
        sec = cl_sector(v, c) + (idx % per_cl) / per_sec;
    }
    if (v->sec_no != sec) {
        if (rd(v, sec, 1, v->sec)) { v->sec_no = ~0ull; return VFS_E_IO; }
        v->sec_no = sec;
    }
    u8 *p = v->sec + (idx % per_sec) * 32;
    if (!write) { memcpy(ent, p, 32); return 0; }
    memcpy(p, ent, 32);
    return blk_write(v->dev, sec, 1, v->sec) ? VFS_E_IO : 0;
}

static u8 lfn_checksum(const u8 *name11)
{
    u8 s = 0;
    for (int i = 0; i < 11; i++) s = (u8)(((s & 1) << 7) + (s >> 1) + name11[i]);
    return s;
}

static const u8 lfn_pos[13] = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };

static void short_to_name(const dirent_t *d, char *out)
{
    int o = 0;
    for (int i = 0; i < 8 && d->name[i] != ' '; i++) {
        u8 ch = (i == 0 && d->name[0] == 0x05) ? 0xE5 : d->name[i];
        out[o++] = (char)((d->ntres & 0x08) && ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
    }
    if (d->name[8] != ' ') {
        out[o++] = '.';
        for (int i = 8; i < 11 && d->name[i] != ' '; i++)
            out[o++] = (char)((d->ntres & 0x10) && d->name[i] >= 'A' && d->name[i] <= 'Z' ? d->name[i] + 32 : d->name[i]);
    }
    out[o] = 0;
    /* Bytes >= 0x80 are OEM code page characters: keep the name valid UTF-8. */
    for (int i = 0; i < o; i++) if ((u8)out[i] >= 0x80) out[i] = '_';
}

static void fill_node(fatvol *v, const dirent_t *d, fs_node *n)
{
    n->attr = d->attr & 0x37;
    if (!n->attr) n->attr = VFS_ATTR_NORMAL;
    n->size = d->attr & ATTR_DIR ? 0 : d->size;
    n->ctime = dos_to_filetime(d->cdate, d->ctime, d->ctime_tenth);
    n->atime = dos_to_filetime(d->adate, 0, 0);
    n->mtime = dos_to_filetime(d->mdate, d->mtime, 0);
    n->id[0] = (u32)d->cluster_hi << 16 | d->cluster_lo;
    if (v->type != 32) n->id[0] &= 0xFFFF;
}

static int fat_readdir(void *vol, const fs_node *dir, u64 *pos, vfs_info *info, fs_node *node)
{
    fatvol *v = vol;
    u32 dc = (u32)dir->id[0];
    wchar lfn[264];
    int lfn_len = -1, lfn_first = 0;
    u8 lfn_sum = 0, next_ord = 0;
    for (u32 idx = (u32)*pos; ; idx++) {
        u8 raw[32];
        dirent_t *d = (dirent_t *)raw;
        int e = dir_entry(v, dc, idx, raw, 0);
        if (e == 1 || (!e && raw[0] == 0)) { *pos = idx; return VFS_E_NO_MORE_FILES; }
        if (e) return e;
        if (raw[0] == 0xE5) { lfn_len = -1; continue; }
        if ((d->attr & 0x3F) == ATTR_LFN) {
            u8 ord = raw[0] & 0x3F;
            if (raw[0] & 0x40) {                      /* last part comes first */
                if (ord < 1 || ord > 20) { lfn_len = -1; continue; }
                lfn_len = ord * 13; lfn_sum = raw[13]; lfn_first = (int)idx;
                for (int i = 0; i < 264; i++) lfn[i] = 0;
            } else if (lfn_len < 0 || ord != next_ord || raw[13] != lfn_sum) { lfn_len = -1; continue; }
            next_ord = (u8)(ord - 1);
            for (int i = 0; i < 13; i++) lfn[(ord - 1) * 13 + i] = (wchar)rd16(raw + lfn_pos[i]);
            continue;
        }
        if (d->attr & ATTR_VOLUME || (raw[0] == '.' && (raw[1] == ' ' || raw[1] == '.'))) { lfn_len = -1; continue; }
        int has_lfn = lfn_len > 0 && next_ord == 0 && lfn_checksum(raw) == lfn_sum;
        fill_node(v, d, node);
        node->id[1] = dc; node->id[2] = idx; node->id[3] = has_lfn ? (u32)lfn_first : idx;
        short_to_name(d, info->short_name);
        if (has_lfn) {
            int n = 0;
            while (n < lfn_len && lfn[n] && lfn[n] != 0xFFFF) n++;
            utf16_to_utf8z(lfn, n, info->name, sizeof info->name);
        } else strcpy(info->name, info->short_name);
        info->attr = node->attr; info->size = node->size;
        info->ctime = node->ctime; info->atime = node->atime; info->mtime = node->mtime;
        *pos = idx + 1;
        return 0;
    }
}

/* ---- making names ---------------------------------------------------------- */
static int short_char_ok(u32 c) { return c > ' ' && c < 0x7F && !sg_strchr("\"*+,./:;<=>?[\\]|", (int)c); }

/* Is name already a valid 8.3 name? Then fill name11 and the lower-case flags. */
static int fits_83(const char *name, u8 *name11, u8 *ntres)
{
    memset(name11, ' ', 11);
    *ntres = 0;
    int i = 0, n = 0, upper[2] = {0, 0}, lower[2] = {0, 0}, part = 0;
    if (!strcmp(name, ".") || !strcmp(name, "..")) return 0;
    for (const char *p = name; *p; p++) {
        u8 c = (u8)*p;
        if (c == '.') { if (part || p == name) return 0; part = 1; i = 8; n = 0; continue; }
        if (!short_char_ok(c) || n >= (part ? 3 : 8)) return 0;
        if (c >= 'a' && c <= 'z') { lower[part] = 1; c -= 32; } else if (c >= 'A' && c <= 'Z') upper[part] = 1;
        name11[i++] = c; n++;
    }
    if (name11[0] == ' ' || (part && name11[8] == ' ')) return 0;
    if ((upper[0] && lower[0]) || (upper[1] && lower[1])) return 0;   /* mixed case needs a long name */
    *ntres = (u8)((lower[0] ? 0x08 : 0) | (lower[1] ? 0x10 : 0));
    if (name11[0] == 0xE5) name11[0] = 0x05;
    return 1;
}

static int short_exists(fatvol *v, u32 dc, const u8 *name11)
{
    u8 raw[32];
    for (u32 idx = 0; dir_entry(v, dc, idx, raw, 0) == 0 && raw[0]; idx++)
        if (raw[0] != 0xE5 && (raw[11] & 0x3F) != ATTR_LFN && !memcmp(raw, name11, 11)) return 1;
    return 0;
}

/* Windows-style "LONGFI~1.TXT" for a long name. */
static int make_short(fatvol *v, u32 dc, const char *name, u8 *name11)
{
    const char *dot = sg_strrchr(name, '.');
    if (dot == name) dot = NULL;
    char base[9] = {0}, ext[4] = {0};
    int nb = 0, ne = 0;
    for (const char *p = name; *p && (!dot || p < dot); ) {
        u32 c = utf8_next(&p);
        if (c == ' ' || c == '.') continue;
        if (nb < 8) base[nb++] = (char)(c >= 0x80 ? '_' : short_char_ok(c) ? (char)fs_upcase(c) : '_');
    }
    if (dot) for (const char *p = dot + 1; *p && ne < 3; ) {
        u32 c = utf8_next(&p);
        if (c != ' ') ext[ne++] = (char)(c >= 0x80 ? '_' : short_char_ok(c) ? (char)fs_upcase(c) : '_');
    }
    if (!nb) base[nb++] = '_';
    for (u32 n = 1; n < 1000000; n++) {
        char tail[8];
        int tl = 0;
        for (u32 x = n; x; x /= 10) tail[tl++] = (char)('0' + x % 10);
        int keep = nb < 8 - tl - 1 ? nb : 8 - tl - 1;
        memset(name11, ' ', 11);
        memcpy(name11, base, (size_t)keep);
        name11[keep] = '~';
        for (int i = 0; i < tl; i++) name11[keep + 1 + i] = (u8)tail[tl - 1 - i];
        memcpy(name11 + 8, ext, (size_t)ne);
        if (!short_exists(v, dc, name11)) return 0;
    }
    return VFS_E_FILE_EXISTS;
}

/* Find (or make, by growing the directory) n free consecutive entries. */
static int find_free(fatvol *v, u32 dc, u32 n, u32 *start)
{
    u32 run = 0, first = 0;
    for (u32 idx = 0; ; idx++) {
        u8 raw[32];
        int e = dir_entry(v, dc, idx, raw, 0);
        if (e == 1) {                                     /* past the end: grow */
            if (dc == FIXED_ROOT) return VFS_E_DISK_FULL;
            if (!chain_at(v, dc, idx / (v->csize / 32), 1)) return VFS_E_DISK_FULL;
            idx--;                                        /* look at the same index again */
            continue;
        }
        if (e) return e;
        if (raw[0] == 0 || raw[0] == 0xE5) {
            if (!run++) first = idx;
            if (run == n) { *start = first; return 0; }
        } else run = 0;
    }
}

/* Write a directory entry (plus long-name entries if needed) for name. */
static int write_entry(fatvol *v, u32 dc, const char *name, dirent_t *d, fs_node *out)
{
    u8 name11[11], ntres;
    wchar w[260];
    int wl = utf8_to_utf16z(name, w, 255);
    if (wl <= 0) return wl < 0 ? VFS_E_FILENAME_TOO_LONG : VFS_E_INVALID_NAME;
    int need_lfn = !fits_83(name, name11, &ntres);
    if (!need_lfn && short_exists(v, dc, name11)) return VFS_E_FILE_EXISTS;
    if (need_lfn) {                                     /* "Hello.txt": short name HELLO.TXT if free */
        char up[16];
        int k = 0;
        for (const char *p = name; *p && k < 15; p++) up[k++] = (char)((u8)*p < 0x80 ? fs_upcase((u8)*p) : '?');
        up[k] = 0;
        ntres = 0;
        if (strlen(name) > 12 || !fits_83(up, name11, &ntres) || short_exists(v, dc, name11)) {
            int e = make_short(v, dc, name, name11);
            if (e) return e;
        }
        ntres = 0;
    }
    u32 nl = need_lfn ? (u32)(wl + 12) / 13 : 0, start;
    int e = find_free(v, dc, nl + 1, &start);
    if (e) return e;
    u8 sum = lfn_checksum(name11);
    for (u32 k = 0; k < nl; k++) {                       /* entries in disk order: last part first */
        u32 ord = nl - k;
        u8 raw[32];
        memset(raw, 0, 32);
        raw[0] = (u8)(ord | (k == 0 ? 0x40 : 0));
        raw[11] = ATTR_LFN; raw[13] = sum;
        for (int i = 0; i < 13; i++) {
            int ci = (int)(ord - 1) * 13 + i;
            u16 ch = ci < wl ? w[ci] : ci == wl ? 0 : 0xFFFF;
            raw[lfn_pos[i]] = (u8)ch; raw[lfn_pos[i] + 1] = (u8)(ch >> 8);
        }
        if ((e = dir_entry(v, dc, start + k, raw, 1))) return e;
    }
    memcpy(d->name, name11, 11);
    d->ntres = ntres;
    if ((e = dir_entry(v, dc, start + nl, (u8 *)d, 1))) return e;
    fill_node(v, d, out);
    out->id[1] = dc; out->id[2] = start + nl; out->id[3] = start;
    return 0;
}

static int valid_name(const char *name)
{
    if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) return 0;
    for (const char *p = name; *p; p++)
        if ((u8)*p < 0x20 || sg_strchr("\"*/:<>?\\|", *p)) return 0;
    return 1;
}

static void stamp(dirent_t *d, int create)
{
    u16 date, time; u8 tenth;
    filetime_to_dos(sg_now_filetime(), &date, &time, &tenth);
    if (create) { d->cdate = date; d->ctime = time; d->ctime_tenth = tenth; }
    d->mdate = date; d->mtime = time; d->adate = date;
}

static int fat_create(void *vol, const fs_node *dir, const char *name, u32 attr, fs_node *out)
{
    fatvol *v = vol;
    if (!valid_name(name)) return VFS_E_INVALID_NAME;
    dirent_t d;
    memset(&d, 0, sizeof d);
    d.attr = (u8)(attr & 0x37);
    stamp(&d, 1);
    u32 dc = (u32)dir->id[0];
    if (attr & VFS_ATTR_DIRECTORY) {
        u32 c = alloc_cluster(v, 0, 1);
        if (!c) return VFS_E_DISK_FULL;
        u8 *dots = v->cbuf;                          /* zeroed by alloc_cluster */
        dirent_t *dot = (dirent_t *)dots, *dotdot = dot + 1;
        *dot = d; memset(dot->name, ' ', 11); dot->name[0] = '.';
        dot->cluster_hi = (u16)(c >> 16); dot->cluster_lo = (u16)c;
        *dotdot = d; memset(dotdot->name, ' ', 11); dotdot->name[0] = dotdot->name[1] = '.';
        u32 parent = dc == v->root_cluster ? 0 : dc;
        dotdot->cluster_hi = (u16)(parent >> 16); dotdot->cluster_lo = (u16)parent;
        if (wr(v, cl_sector(v, c), 1, dots)) return VFS_E_IO;
        d.cluster_hi = (u16)(c >> 16); d.cluster_lo = (u16)c;
        int e = write_entry(v, dc, name, &d, out);
        if (e) free_chain(v, c);
        return e;
    }
    d.attr |= VFS_ATTR_ARCHIVE;
    return write_entry(v, dc, name, &d, out);
}

/* Mark a node's entries (long-name parts and the short entry) deleted. */
static int erase_entries(fatvol *v, const fs_node *n)
{
    for (u32 i = (u32)n->id[3]; i <= (u32)n->id[2]; i++) {
        u8 raw[32];
        int e = dir_entry(v, (u32)n->id[1], i, raw, 0);
        if (!e) { raw[0] = 0xE5; e = dir_entry(v, (u32)n->id[1], i, raw, 1); }
        if (e) return e;
    }
    return 0;
}

static int fat_remove(void *vol, fs_node *n)
{
    fatvol *v = vol;
    if (n->id[1] == NO_ENTRY) return VFS_E_ACCESS_DENIED;
    int e = erase_entries(v, n);
    if (!e && n->id[0]) free_chain(v, (u32)n->id[0]);
    return e;
}

static int fat_rename(void *vol, fs_node *n, const fs_node *newdir, const char *newname)
{
    fatvol *v = vol;
    if (n->id[1] == NO_ENTRY) return VFS_E_ACCESS_DENIED;
    if (!valid_name(newname)) return VFS_E_INVALID_NAME;
    /* Keep the old entries, erase them (so "a.txt" -> "A.TXT" works), write
     * the new ones; if that fails, put the old ones back. */
    u32 first = (u32)n->id[3], count = (u32)(n->id[2] - n->id[3]) + 1;
    u8 saved[21 * 32];
    if (count > 21) return VFS_E_DISK_CORRUPT;
    for (u32 i = 0; i < count; i++) {
        int e = dir_entry(v, (u32)n->id[1], first + i, saved + i * 32, 0);
        if (e) return e;
    }
    fs_node old = *n;
    u32 dc = (u32)newdir->id[0];
    int e = erase_entries(v, &old);
    u8 ent[32];
    memcpy(ent, saved + (count - 1) * 32, 32);
    if (!e) e = write_entry(v, dc, newname, (dirent_t *)ent, n);
    if (e) {
        for (u32 i = 0; i < count; i++) dir_entry(v, (u32)old.id[1], first + i, saved + i * 32, 1);
        *n = old;
        return e;
    }
    if ((n->attr & VFS_ATTR_DIRECTORY) && old.id[1] != dc) {        /* moved: fix its ".." */
        u8 dd[32];
        u32 parent = dc == v->root_cluster ? 0 : dc;
        if (!dir_entry(v, (u32)n->id[0], 1, dd, 0) && dd[0] == '.' && dd[1] == '.') {
            ((dirent_t *)dd)->cluster_hi = (u16)(parent >> 16); ((dirent_t *)dd)->cluster_lo = (u16)parent;
            dir_entry(v, (u32)n->id[0], 1, dd, 1);
        }
    }
    return 0;
}

/* Write size, first cluster, attributes and times back to the entry. */
static int fat_update(void *vol, fs_node *n)
{
    fatvol *v = vol;
    if (n->id[1] == NO_ENTRY) return 0;
    u8 raw[32];
    dirent_t *d = (dirent_t *)raw;
    int e = dir_entry(v, (u32)n->id[1], (u32)n->id[2], raw, 0);
    if (e) return e;
    d->attr = (u8)((d->attr & ATTR_DIR) | (n->attr & 0x27));
    if (!(d->attr & ATTR_DIR)) d->size = (u32)n->size;
    d->cluster_hi = (u16)(n->id[0] >> 16); d->cluster_lo = (u16)n->id[0];
    u16 date, time; u8 tenth;                               /* (d is packed: no pointers into it) */
    if (n->ctime) { filetime_to_dos(n->ctime, &date, &time, &tenth); d->cdate = date; d->ctime = time; d->ctime_tenth = tenth; }
    if (n->mtime) { filetime_to_dos(n->mtime, &date, &time, NULL); d->mdate = date; d->mtime = time; }
    if (n->atime) { filetime_to_dos(n->atime, &date, &time, NULL); d->adate = date; }
    return dir_entry(v, (u32)n->id[1], (u32)n->id[2], raw, 1);
}

/* ---- file data ----------------------------------------------------------------- */
static int fat_read(void *vol, fs_node *n, u64 off, void *buf, u32 len, u32 *done)
{
    fatvol *v = vol;
    *done = 0;
    if (off >= n->size) return 0;
    if (len > n->size - off) len = (u32)(n->size - off);
    while (len) {
        u32 c = chain_at(v, (u32)n->id[0], (u32)(off / v->csize), 0);
        if (!c) return VFS_E_DISK_CORRUPT;
        u32 in = (u32)(off % v->csize), k = v->csize - in < len ? v->csize - in : len;
        if (in % v->bps == 0 && k % v->bps == 0) {                    /* whole sectors: straight in */
            if (rd(v, cl_sector(v, c) + in / v->bps, k / v->bps, buf)) return VFS_E_IO;
        } else {
            if (rd(v, cl_sector(v, c), v->spc, v->cbuf)) return VFS_E_IO;
            memcpy(buf, v->cbuf + in, k);
        }
        buf = (u8 *)buf + k; off += k; len -= k; *done += k;
    }
    return 0;
}

static int write_data(fatvol *v, fs_node *n, u64 off, const void *buf, u32 len, u32 *done)
{
    *done = 0;
    while (len) {
        u32 idx = (u32)(off / v->csize), c;
        if (!n->id[0]) {                                              /* empty file: first cluster */
            if (!(c = alloc_cluster(v, 0, 0))) return VFS_E_DISK_FULL;
            n->id[0] = c;
        }
        if (!(c = chain_at(v, (u32)n->id[0], idx, 1))) return VFS_E_DISK_FULL;
        u32 in = (u32)(off % v->csize), k = v->csize - in < len ? v->csize - in : len;
        if (in % v->bps == 0 && k % v->bps == 0) {
            if (wr(v, cl_sector(v, c) + in / v->bps, k / v->bps, buf)) return VFS_E_IO;
        } else {
            if (rd(v, cl_sector(v, c), v->spc, v->cbuf)) return VFS_E_IO;
            if (buf) memcpy(v->cbuf + in, buf, k); else memset(v->cbuf + in, 0, k);
            if (wr(v, cl_sector(v, c), v->spc, v->cbuf)) return VFS_E_IO;
        }
        if (buf) buf = (const u8 *)buf + k;
        off += k; len -= k; *done += k;
        if (off > n->size) n->size = off;
    }
    return 0;
}

static int fat_truncate(void *vol, fs_node *n, u64 size)
{
    fatvol *v = vol;
    if (size > 0xFFFFFFFFull) return VFS_E_DISK_FULL;
    if (size > n->size) {                                             /* grow: zero-fill */
        u8 *zero = sg_malloc(v->csize);
        if (!zero) return VFS_E_NO_MEMORY;
        int e = 0;
        while (!e && n->size < size) {
            u32 k = (u32)(size - n->size < v->csize ? size - n->size : v->csize), got;
            e = write_data(v, n, n->size, zero, k, &got);
        }
        sg_free(zero);
        if (e) return e;
    } else if (n->id[0]) {                                            /* shrink */
        u32 keep = (u32)((size + v->csize - 1) / v->csize);
        if (!keep) { free_chain(v, (u32)n->id[0]); n->id[0] = 0; }
        else {
            u32 last = chain_at(v, (u32)n->id[0], keep - 1, 0);
            if (last) {
                u32 next = fat_get(v, last);
                fat_set(v, last, 0x0FFFFFFF);
                if (!is_eoc(v, next)) free_chain(v, next);
            }
        }
        n->size = size;
    }
    n->mtime = sg_now_filetime();
    n->attr |= VFS_ATTR_ARCHIVE;
    return fat_update(v, n);
}

static int fat_write(void *vol, fs_node *n, u64 off, const void *buf, u32 len, u32 *done)
{
    fatvol *v = vol;
    *done = 0;
    if (off + len > 0xFFFFFFFFull) return VFS_E_DISK_FULL;            /* FAT files stop at 4 GB - 1 */
    if (off > n->size) { int e = fat_truncate(v, n, off); if (e) return e; }
    int e = write_data(v, n, off, buf, len, done);
    n->mtime = sg_now_filetime();
    n->attr |= VFS_ATTR_ARCHIVE;
    int e2 = fat_update(v, n);
    return e ? e : e2;
}

/* ---- the volume -------------------------------------------------------------- */
static int fat_sync(void *vol)
{
    fatvol *v = vol;
    if (v->type != 32 || !v->fsinfo_dirty || !v->fsinfo) return blk_flush(v->dev) ? VFS_E_IO : 0;
    u8 *s = v->cbuf;
    if (rd(v, v->fsinfo, 1, s)) return VFS_E_IO;
    if (rd32(s) == 0x41615252 && rd32(s + 484) == 0x61417272) {
        wr32(s + 488, v->free_count);
        wr32(s + 492, v->next_free);
        if (wr(v, v->fsinfo, 1, s)) return VFS_E_IO;
    }
    v->fsinfo_dirty = 0;
    return blk_flush(v->dev) ? VFS_E_IO : 0;
}

static void fat_root(void *vol, fs_node *out)
{
    fatvol *v = vol;
    memset(out, 0, sizeof *out);
    out->attr = VFS_ATTR_DIRECTORY;
    out->id[0] = v->type == 32 ? v->root_cluster : FIXED_ROOT;
    out->id[1] = NO_ENTRY;
}

static void fat_volinfo(void *vol, vfs_volinfo *o)
{
    fatvol *v = vol;
    strcpy(o->label, v->label);
    strcpy(o->fs_name, v->type == 32 ? "FAT32" : v->type == 16 ? "FAT16" : "FAT12");
    o->serial = v->serial;
    o->cluster_size = v->csize;
    o->total_bytes = (u64)v->nclusters * v->csize;
    if (v->free_count == ~0u) {                                       /* count once, lazily */
        u32 f = 0;
        for (u32 c = 2; c < v->nclusters + 2; c++) if (fat_get(v, c) == 0) f++;
        v->free_count = f;
    }
    o->free_bytes = (u64)v->free_count * v->csize;
}

static void fat_unmount(void *vol)
{
    fatvol *v = vol;
    fat_sync(v);
    sg_free(v->fatwin); sg_free(v->sec); sg_free(v->cbuf); sg_free(v);
}

static int fat_mount(blkdev *dev, void **out)
{
    u8 *b = sg_malloc(dev->sector_size);
    if (!b) return VFS_E_NO_MEMORY;
    if (blk_read(dev, 0, 1, b)) { sg_free(b); return VFS_E_IO; }
    u32 bps = rd16(b + 11), spc = b[13], reserved = rd16(b + 14), nfats = b[16];
    u32 root_entries = rd16(b + 17), total = rd16(b + 19), fatsz = rd16(b + 22);
    if (!total) total = rd32(b + 32);
    if (!fatsz) fatsz = rd32(b + 36);
    int ok = (b[0] == 0xEB || b[0] == 0xE9) && b[510] == 0x55 && b[511] == 0xAA &&
             bps == dev->sector_size && spc && !(spc & (spc - 1)) && reserved && nfats && fatsz && total;
    if (!ok || memcmp(b + 3, "NTFS", 4) == 0) { sg_free(b); return VFS_E_NOT_SUPPORTED; }
    fatvol *v = sg_malloc(sizeof *v);
    if (!v) { sg_free(b); return VFS_E_NO_MEMORY; }
    v->dev = dev; v->bps = bps; v->spc = spc; v->csize = bps * spc;
    v->fat_start = reserved; v->fat_sectors = fatsz; v->nfats = nfats;
    v->root_start = reserved + nfats * fatsz;
    v->root_entries = root_entries;
    v->data_start = v->root_start + (root_entries * 32 + bps - 1) / bps;
    v->nclusters = total > v->data_start ? (total - v->data_start) / spc : 0;
    v->type = v->nclusters < 4085 ? 12 : v->nclusters < 65525 ? 16 : 32;
    v->free_count = ~0u; v->next_free = 2;
    const u8 *ext = b + (v->type == 32 ? 64 : 36);                    /* extended BPB */
    if (ext[2] == 0x29) { v->serial = rd32(ext + 3); memcpy(v->label, ext + 7, 11); }
    for (int i = 10; i >= 0 && (v->label[i] == ' ' || !v->label[i]); i--) v->label[i] = 0;
    if (v->type == 32) {
        v->root_cluster = rd32(b + 44);
        v->fsinfo = rd16(b + 48);
        if (v->fsinfo && v->fsinfo < reserved && !blk_read(dev, v->fsinfo, 1, b) &&
            rd32(b) == 0x41615252 && rd32(b + 484) == 0x61417272) {
            v->free_count = rd32(b + 488);
            v->next_free = rd32(b + 492);
            if (v->free_count > v->nclusters) v->free_count = ~0u;
        } else v->fsinfo = 0;
    }
    if (v->next_free < 2 || v->next_free >= v->nclusters + 2) v->next_free = 2;
    sg_free(b);
    v->fatwin = sg_malloc(2 * bps); v->sec = sg_malloc(bps); v->cbuf = sg_malloc(v->csize);
    v->fatwin_sec = ~0u; v->sec_no = ~0ull;
    if (!v->fatwin || !v->sec || !v->cbuf || v->nclusters < 1 ||
        (v->type == 32 && (v->root_cluster < 2 || v->root_cluster >= v->nclusters + 2))) {
        fat_unmount(v);
        return VFS_E_NOT_SUPPORTED;
    }
    if (v->free_count == ~0u) { vfs_volinfo vi; fat_volinfo(v, &vi); }   /* count free clusters */
    *out = v;
    return 0;
}

const fs_type fat_fs = {
    "FAT", fat_mount, fat_unmount, fat_volinfo, fat_root, fat_readdir, fat_read,
    fat_write, fat_truncate, fat_create, fat_remove, fat_rename, fat_update, fat_sync,
};
