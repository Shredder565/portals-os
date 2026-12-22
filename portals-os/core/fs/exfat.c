/*
 * exfat.c - exFAT (USB sticks, SD cards), read and write.
 *
 * Layout: main boot region (sectors 0..11: boot sector, extended boot
 * sectors, OEM parameters, checksum sector), backup boot region (12..23),
 * FAT, cluster heap (clusters from 2). The root directory holds the
 * allocation bitmap (0x81), the up-case table (0x82) and the label (0x83).
 * A file or directory is a directory entry set: File (0x85: attributes,
 * times with 10 ms and UTC offset), Stream Extension (0xC0: size, valid
 * data length, first cluster, NoFatChain flag, name hash) and 1..17 File
 * Name entries (0xC1, 15 UTF-16 units each), protected by a checksum.
 * Allocation is the bitmap; the FAT only links clusters of files that are
 * not contiguous (NoFatChain clear). We allocate contiguously when we can
 * (NoFatChain) and turn a file into a FAT chain when it cannot grow in
 * place.
 *
 * A node's id[]: [0] first cluster | ID_NOFAT | ID_PARTIAL (valid data
 * length below the size), [1] first cluster of the directory holding its
 * entry set (NO_ENTRY for the root), [2] index of its File entry there.
 * Directories are addressed by first cluster; how to walk one (NoFatChain,
 * length) is remembered in a small map filled when it is listed.
 *
 * Writes go through the block cache in the same order as FAT
 * (drivers/storage/bcache.c): bitmap and new FAT chain ends (BC_FATNEW),
 * FAT links (BC_META), data (BC_DATA), directory entries (BC_DIR); freeing
 * writes the entries that stop using clusters before the bitmap frees them.
 * VolumeDirty is set in the boot sector before the first change and cleared
 * by sync once everything is on the disk (left alone if it was already set
 * when we mounted, so Windows still checks such a volume).
 */
#include "fs.h"

#define NO_ENTRY   0xFFFFFFFFull
#define EX_EOC     0xFFFFFFFFu
#define T_EOD      0x00
#define T_BITMAP   0x81
#define T_UPCASE   0x82
#define T_LABEL    0x83
#define T_FILE     0x85
#define T_STREAM   0xC0
#define T_NAME     0xC1
#define F_ALLOC    0x01
#define F_NOFAT    0x02
#define ID_NOFAT   (1ull << 32)
#define ID_PARTIAL (1ull << 33)
#define MAX_SET    19                       /* File + Stream + 17 names (255 units) */

typedef struct dmap { struct dmap *next; u32 first, nofat; u64 len; } dmap;

typedef struct {
    blkdev *dev;
    u32 bps, csize, cshift;
    u64 fat_off, heap_off;
    u32 nclusters, root, serial;
    u8  *bitmap;                            /* in memory, written through */
    u32 *bm_cl, bm_ncl;                     /* the bitmap's clusters */
    u32 free_count, next_free;
    u16 *up;                                /* up-case table, 65536 entries */
    char label[34];
    int ro, dirty_set, was_dirty;
    dmap *dm[64];
    u32 walk_first, walk_idx, walk_cl;      /* last chain position looked up */
} exvol;

static u16 rd16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 rd32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u64 rd64(const u8 *p) { return rd32(p) | (u64)rd32(p + 4) << 32; }
static void wr16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void wr32(u8 *p, u32 v) { wr16(p, (u16)v); wr16(p + 2, (u16)(v >> 16)); }
static void wr64(u8 *p, u64 v) { wr32(p, (u32)v); wr32(p + 4, (u32)(v >> 32)); }

static int rd(exvol *v, u64 off, void *b, u32 n) { return bc_read(v->dev, off, b, n) ? VFS_E_IO : 0; }
static int wr(exvol *v, u64 off, const void *b, u32 n, int fl) { return bc_write(v->dev, off, b, n, fl) ? VFS_E_IO : 0; }
static int valid_cl(exvol *v, u32 c) { return c >= 2 && c < v->nclusters + 2; }
static u64 cl_off(exvol *v, u32 c) { return v->heap_off + ((u64)(c - 2) << v->cshift); }
static u32 nclus(exvol *v, u64 bytes) { return (u32)((bytes + v->csize - 1) >> v->cshift); }

/* ---- FAT and bitmap ------------------------------------------------------------- */
static u32 fat_get(exvol *v, u32 c)
{
    u8 p[4];
    if (!valid_cl(v, c) || rd(v, v->fat_off + (u64)c * 4, p, 4)) return EX_EOC;
    return rd32(p);
}
static int fat_set(exvol *v, u32 c, u32 val, int cls)
{
    u8 p[4];
    wr32(p, val);
    return wr(v, v->fat_off + (u64)c * 4, p, 4, cls);
}

static int bm_get(exvol *v, u32 c) { u32 i = c - 2; return v->bitmap[i >> 3] >> (i & 7) & 1; }

/* Set or clear count bits from cluster c in memory and write those bytes back. */
static int bm_range(exvol *v, u32 c, u32 count, int on, int cls)
{
    if (!count) return 0;
    u32 i0 = c - 2, i1 = c - 2 + count - 1;
    for (u32 i = i0; i <= i1; i++) {
        u8 m = (u8)(1u << (i & 7)), was = v->bitmap[i >> 3] & m;
        if (on && !was) { v->bitmap[i >> 3] |= m; v->free_count--; }
        else if (!on && was) { v->bitmap[i >> 3] &= (u8)~m; v->free_count++; }
    }
    for (u32 b = i0 >> 3; b <= i1 >> 3; ) {                    /* the bytes, a bitmap cluster at a time */
        u32 k = b >> v->cshift, in = b & (v->csize - 1), n = v->csize - in, left = (i1 >> 3) - b + 1;
        if (n > left) n = left;
        if (k >= v->bm_ncl) return VFS_E_DISK_CORRUPT;
        int e = wr(v, cl_off(v, v->bm_cl[k]) + in, v->bitmap + b, n, cls);
        if (e) return e;
        b += n;
    }
    return 0;
}

/* Free clusters from c on, at most want: the length of the run (0 if c is used). */
static u32 free_run(exvol *v, u32 c, u32 want)
{
    u32 n = 0;
    while (n < want && valid_cl(v, c + n) && !bm_get(v, c + n)) n++;
    return n;
}

/* A free run for want clusters: the first one that is long enough, else the
 * longest seen; *got its length (0 = disk full). */
static u32 find_run(exvol *v, u32 want, u32 *got)
{
    u32 best = 0, best_n = 0, c = v->next_free;
    for (u32 seen = 0; seen < v->nclusters; ) {
        if (!valid_cl(v, c)) c = 2;
        u32 i = c - 2;
        if (v->bitmap[i >> 3] == 0xFF && !(i & 7)) { c += 8; seen += 8; continue; }
        if (bm_get(v, c)) { c++; seen++; continue; }
        u32 n = free_run(v, c, want);
        if (n > best_n) { best = c; best_n = n; }
        if (n >= want) break;
        c += n; seen += n;
    }
    *got = best_n;
    if (best) v->next_free = best + best_n;
    return best;
}

/* The idx-th cluster of a chain (0 if there is none). */
static u32 ch_at(exvol *v, u32 first, int nofat, u32 idx)
{
    if (!valid_cl(v, first)) return 0;
    if (nofat) { u64 c = (u64)first + idx; return c < (u64)v->nclusters + 2 ? (u32)c : 0; }
    u32 c = first, i = 0;
    if (v->walk_first == first && v->walk_idx <= idx) { c = v->walk_cl; i = v->walk_idx; }
    for (u32 guard = 0; i < idx; i++, guard++) {
        u32 n = fat_get(v, c);
        if (!valid_cl(v, n) || guard > v->nclusters) return 0;
        c = n;
    }
    v->walk_first = first; v->walk_idx = idx; v->walk_cl = c;
    return c;
}

/* Free `count` clusters of a chain. */
static int free_chain(exvol *v, u32 first, int nofat, u32 count)
{
    v->walk_first = 0;
    if (!valid_cl(v, first) || !count) return 0;
    if (nofat) return bm_range(v, first, count, 0, BC_META);
    u32 c = first;
    int e = 0;
    for (u32 i = 0; i < count && valid_cl(v, c) && !e; i++) {
        u32 next = fat_get(v, c);
        e = bm_range(v, c, 1, 0, BC_META);
        if (!e) e = fat_set(v, c, 0, BC_META);
        c = next;
    }
    return e;
}

/* ---- directories --------------------------------------------------------------- */
static dmap *dm_get(exvol *v, u32 first)
{
    for (dmap *d = v->dm[first & 63]; d; d = d->next) if (d->first == first) return d;
    return NULL;
}
static void dm_set(exvol *v, u32 first, u32 nofat, u64 len)
{
    dmap *d = dm_get(v, first);
    if (!d) {
        if (!(d = sg_malloc(sizeof *d))) return;
        d->first = first; d->next = v->dm[first & 63]; v->dm[first & 63] = d;
    }
    d->nofat = nofat; d->len = len;
}
static void dm_del(exvol *v, u32 first)
{
    for (dmap **pp = &v->dm[first & 63]; *pp; pp = &(*pp)->next)
        if ((*pp)->first == first) { dmap *d = *pp; *pp = d->next; sg_free(d); return; }
}
/* A directory node seen for the first time: remember how to walk it. */
static void dm_note(exvol *v, const fs_node *dir)
{
    u32 first = (u32)dir->id[0];
    if (!dm_get(v, first)) dm_set(v, first, !!(dir->id[0] & ID_NOFAT), dir->size);
}

/* Read or write the idx-th entry of directory `first`: 1 = past its end. */
static int dent(exvol *v, u32 first, u32 idx, u8 *e, int write)
{
    dmap *d = dm_get(v, first);
    int nofat = d ? (int)d->nofat : 0;
    u64 off = (u64)idx * 32;
    if (d && nofat && off >= d->len) return 1;
    u32 c = ch_at(v, first, nofat, (u32)(off >> v->cshift));
    if (!c) return 1;
    u64 at = cl_off(v, c) + (off & (v->csize - 1));
    return write ? wr(v, at, e, 32, BC_DIR) : rd(v, at, e, 32);
}

static u16 set_sum(const u8 *s, u32 bytes)
{
    u16 c = 0;
    for (u32 i = 0; i < bytes; i++) if (i != 2 && i != 3) c = (u16)(((c & 1) ? 0x8000 : 0) + (c >> 1) + s[i]);
    return c;
}

static u16 name_hash(exvol *v, const wchar *w, int n)
{
    u16 h = 0;
    for (int i = 0; i < n; i++) {
        u16 u = v->up[w[i]];
        h = (u16)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (u & 0xFF));
        h = (u16)(((h & 1) ? 0x8000 : 0) + (h >> 1) + (u >> 8));
    }
    return h;
}

/* The entry set at idx (File entry first); *cnt entries. */
static int read_set(exvol *v, u32 dir, u32 idx, u8 *set, u32 *cnt)
{
    int e = dent(v, dir, idx, set, 0);
    if (e) return e == 1 ? VFS_E_DISK_CORRUPT : e;
    u32 sc = set[1];
    if (set[0] != T_FILE || sc < 2 || sc > MAX_SET - 1) return VFS_E_DISK_CORRUPT;
    for (u32 i = 1; i <= sc; i++) {
        e = dent(v, dir, idx + i, set + 32 * i, 0);
        if (e) return e == 1 ? VFS_E_DISK_CORRUPT : e;
    }
    if (set[32] != T_STREAM) return VFS_E_DISK_CORRUPT;
    *cnt = sc + 1;
    return 0;
}

static int write_set(exvol *v, u32 dir, u32 idx, u8 *set, u32 cnt)
{
    wr16(set + 2, set_sum(set, cnt * 32));
    for (u32 i = 0; i < cnt; i++) { int e = dent(v, dir, idx + i, set + 32 * i, 1); if (e) return e == 1 ? VFS_E_DISK_CORRUPT : e; }
    return 0;
}

/* ---- times: local date/time + 10 ms + UTC offset (15-minute steps) ------------- */
static u64 ts_get(const u8 *p, u8 ms10, u8 utc)
{
    u32 t = rd32(p);
    u64 ft = dos_to_filetime((u16)(t >> 16), (u16)t, ms10 < 200 ? ms10 : 0);
    if (ft && (utc & 0x80)) {
        int off = (int)(utc & 0x7F);
        if (off & 0x40) off -= 0x80;
        ft -= (u64)((long long)off * 15 * 60 * 10000000ll);
    }
    return ft;
}
static void ts_put(u64 ft, u8 *p, u8 *ms10, u8 *utc)
{
    u16 date, time; u8 cs;
    filetime_to_dos(ft, &date, &time, &cs);
    wr32(p, (u32)date << 16 | time);
    if (ms10) *ms10 = cs;
    *utc = 0x80;                                            /* UTC, offset 0 */
}

static void set_node(const u8 *set, fs_node *n)
{
    const u8 *st = set + 32;
    u32 attr = rd16(set + 4) & 0x37;
    u64 size = rd64(st + 24), vdl = rd64(st + 8);
    memset(n, 0, sizeof *n);
    n->attr = attr ? attr : VFS_ATTR_NORMAL;
    n->size = size;
    n->ctime = ts_get(set + 8, set[20], set[22]);
    n->mtime = ts_get(set + 12, set[21], set[23]);
    n->atime = ts_get(set + 16, 0, set[24]);
    n->id[0] = rd32(st + 20) | ((st[1] & F_NOFAT) ? ID_NOFAT : 0) | (vdl < size && !(attr & VFS_ATTR_DIRECTORY) ? ID_PARTIAL : 0);
}

static int ex_readdir(void *vol, const fs_node *dir, u64 *pos, vfs_info *info, fs_node *node)
{
    exvol *v = vol;
    u32 df = (u32)dir->id[0];
    dm_note(v, dir);
    u8 set[MAX_SET * 32];
    for (u32 idx = (u32)*pos; ; idx++) {
        int e = dent(v, df, idx, set, 0);
        if (e == 1 || (!e && set[0] == T_EOD)) { *pos = idx; return VFS_E_NO_MORE_FILES; }
        if (e) return e;
        if (set[0] != T_FILE) continue;
        u32 sc = set[1], ok = sc >= 2 && sc <= MAX_SET - 1;
        for (u32 i = 1; ok && i <= sc; i++)
            if (dent(v, df, idx + i, set + 32 * i, 0) || (set[32 * i] & 0xC0) != 0xC0) ok = 0;
        if (!ok || set[32] != T_STREAM || rd16(set + 2) != set_sum(set, (sc + 1) * 32)) continue;
        u32 nl = set[32 + 3];
        if (!nl || (nl + 14) / 15 > sc - 1) continue;
        wchar w[256];
        for (u32 k = 0; k < nl; k++) {
            const u8 *ne = set + 64 + 32 * (k / 15);
            if (ne[0] != T_NAME) ok = 0;
            w[k] = rd16(ne + 2 + 2 * (k % 15));
        }
        if (!ok) continue;
        utf16_to_utf8z(w, (int)nl, info->name, sizeof info->name);
        info->short_name[0] = 0;
        set_node(set, node);
        node->id[1] = df; node->id[2] = idx;
        info->attr = node->attr; info->size = (node->attr & VFS_ATTR_DIRECTORY) ? 0 : node->size;
        info->ctime = node->ctime; info->atime = node->atime; info->mtime = node->mtime;
        *pos = idx + 1 + sc;
        return 0;
    }
}

/* ---- the volume dirty flag -------------------------------------------------------- */
static int mark_dirty(exvol *v)
{
    if (v->ro) return VFS_E_WRITE_PROTECT;
    if (v->dirty_set) return 0;
    u8 f[2];
    if (rd(v, 106, f, 2)) return VFS_E_IO;
    f[0] |= 2;                                              /* VolumeDirty (not covered by the boot checksum) */
    if (wr(v, 106, f, 2, BC_FATNEW | BC_SYNC)) return VFS_E_IO;
    v->dirty_set = 1;
    return 0;
}

/* ---- file data ----------------------------------------------------------------------- */
/* Bytes contiguous on the disk from cluster c (idx-th of the chain, `in` bytes into it), up to len. */
static u32 run_len(exvol *v, u32 first, int nofat, u32 idx, u32 c, u32 in, u32 len)
{
    u32 k = v->csize - in < len ? v->csize - in : len;
    if (nofat) return len;
    u32 last = c, i = idx;
    while (k < len && k < (4u << 20)) {
        u32 n = fat_get(v, last);
        if (n != last + 1) break;
        k += len - k < v->csize ? len - k : v->csize;
        last = n; i++;
    }
    v->walk_first = first; v->walk_idx = i; v->walk_cl = last;
    return k;
}

/* Read (write: buf may be NULL = zeros) bytes [off, off+len) of allocated clusters. */
static int data_io(exvol *v, fs_node *n, u64 off, void *buf, u32 len, int write)
{
    u32 first = (u32)n->id[0];
    int nofat = !!(n->id[0] & ID_NOFAT);
    while (len) {
        u32 idx = (u32)(off >> v->cshift), c = ch_at(v, first, nofat, idx);
        if (!c) return VFS_E_DISK_CORRUPT;
        u32 in = (u32)(off & (v->csize - 1)), k = run_len(v, first, nofat, idx, c, in, len);
        if (nofat && (u64)(c - 2) + nclus(v, (u64)in + k) > v->nclusters) return VFS_E_DISK_CORRUPT;
        int e = write ? wr(v, cl_off(v, c) + in, buf, k, BC_DATA) : rd(v, cl_off(v, c) + in, buf, k);
        if (e) return e;
        if (buf) buf = (u8 *)buf + k;
        off += k; len -= k;
    }
    return 0;
}

/* Make sure clusters for `bytes` are allocated (n->size tells how many are now).
 * Contiguous growth keeps NoFatChain; otherwise the file becomes a FAT chain. */
static int ensure_alloc(exvol *v, fs_node *n, u64 bytes)
{
    u32 have = nclus(v, n->size), need = nclus(v, bytes);
    if (need <= have) return 0;
    if (bytes > (u64)v->nclusters << v->cshift || need - have > v->free_count) return VFS_E_DISK_FULL;
    u32 first = (u32)n->id[0];
    int nofat = have ? !!(n->id[0] & ID_NOFAT) : 1;
    u32 prev = have ? ch_at(v, first, nofat, have - 1) : 0;
    if (have && !prev) return VFS_E_DISK_CORRUPT;
    u32 want = need - have, newfirst = have ? first : 0;
    struct { u32 c, n; } runs[64];
    int nruns = 0, e = 0;
    while (want && !e) {
        u32 c = 0, got = 0;
        if (nruns == 64) { e = VFS_E_DISK_FULL; break; }   /* hopelessly fragmented: give up */
        if (prev && (got = free_run(v, prev + 1, want))) c = prev + 1;
        else c = find_run(v, want, &got);
        if (!c || !got) { e = VFS_E_DISK_FULL; break; }
        if (prev && c != prev + 1 && nofat) {              /* cannot stay contiguous: write the chain so far */
            for (u32 x = newfirst; x < prev && !e; x++) e = fat_set(v, x, x + 1, BC_META);
            nofat = 0;
        }
        if (!e) e = bm_range(v, c, got, 1, BC_FATNEW);
        if (!e && !nofat) {
            for (u32 x = c; x + 1 < c + got && !e; x++) e = fat_set(v, x, x + 1, BC_META);
            if (!e) e = fat_set(v, c + got - 1, EX_EOC, BC_FATNEW);
            if (!e && prev) e = fat_set(v, prev, c, BC_META);
        }
        runs[nruns].c = c; runs[nruns].n = got; nruns++;
        if (!newfirst) newfirst = c;
        prev = c + got - 1;
        want -= got;
    }
    v->walk_first = 0;
    if (e) {                                                /* give back what this call took */
        for (int i = 0; i < nruns; i++) bm_range(v, runs[i].c, runs[i].n, 0, BC_META);
        if (have && !(n->id[0] & ID_NOFAT) && prev) fat_set(v, ch_at(v, first, 0, have - 1), EX_EOC, BC_META);
        return e;
    }
    n->id[0] = newfirst | (nofat ? ID_NOFAT : 0) | (n->id[0] & ID_PARTIAL);
    return 0;
}

/* Write size, valid data length, first cluster, attributes and times back. */
static int update_set(exvol *v, fs_node *n, u64 vdl)
{
    if (n->id[1] == NO_ENTRY) return 0;
    u8 set[MAX_SET * 32];
    u32 cnt;
    int e = read_set(v, (u32)n->id[1], (u32)n->id[2], set, &cnt);
    if (e) return e;
    u8 *st = set + 32;
    wr16(set + 4, (u16)((rd16(set + 4) & VFS_ATTR_DIRECTORY) | (n->attr & 0x27)));
    if (n->ctime) ts_put(n->ctime, set + 8, &set[20], &set[22]);
    if (n->mtime) ts_put(n->mtime, set + 12, &set[21], &set[23]);
    if (n->atime) ts_put(n->atime, set + 16, NULL, &set[24]);
    u32 first = (u32)n->id[0];
    st[1] = (u8)(F_ALLOC | (first && (n->id[0] & ID_NOFAT) ? F_NOFAT : 0));
    wr32(st + 20, first);
    wr64(st + 24, n->size);
    wr64(st + 8, vdl);
    return write_set(v, (u32)n->id[1], (u32)n->id[2], set, cnt);
}
static u64 cur_vdl(exvol *v, fs_node *n)
{
    if (!(n->id[0] & ID_PARTIAL)) return n->size;
    u8 set[MAX_SET * 32];
    u32 cnt;
    return read_set(v, (u32)n->id[1], (u32)n->id[2], set, &cnt) ? 0 : rd64(set + 32 + 8);
}

/* A file whose valid data length is below its size (written by another
 * system): zero the rest so every byte up to the size is valid. */
static int fill_vdl(exvol *v, fs_node *n)
{
    if (!(n->id[0] & ID_PARTIAL)) return 0;
    u64 vdl = cur_vdl(v, n);
    if (vdl < n->size) { int e = data_io(v, n, vdl, NULL, (u32)(n->size - vdl), 1); if (e) return e; }
    n->id[0] &= ~ID_PARTIAL;
    return 0;
}

static int ex_read(void *vol, fs_node *n, u64 off, void *buf, u32 len, u32 *done)
{
    exvol *v = vol;
    *done = 0;
    if (off >= n->size) return 0;
    if (len > n->size - off) len = (u32)(n->size - off);
    u64 vdl = cur_vdl(v, n);
    u32 valid = off >= vdl ? 0 : (vdl - off < len ? (u32)(vdl - off) : len);
    int e = valid ? data_io(v, n, off, buf, valid, 0) : 0;
    if (e) return e;
    memset((u8 *)buf + valid, 0, len - valid);
    *done = len;
    return 0;
}

static int ex_truncate(void *vol, fs_node *n, u64 size)
{
    exvol *v = vol;
    int e = mark_dirty(v);
    if (!e) e = fill_vdl(v, n);
    if (e) return e;
    if (size > n->size) {                                   /* grow: zeros */
        if ((e = ensure_alloc(v, n, size))) return e;
        for (u64 o = n->size; o < size; ) {
            u32 k = size - o > 0x40000000 ? 0x40000000 : (u32)(size - o);
            if ((e = data_io(v, n, o, NULL, k, 1))) return e;
            o += k;
        }
        n->size = size;
    } else if (size < n->size) {                            /* shrink: the entry first, then free */
        u32 keep = nclus(v, size), have = nclus(v, n->size), first = (u32)n->id[0];
        int nofat = !!(n->id[0] & ID_NOFAT);
        u32 last = keep ? ch_at(v, first, nofat, keep - 1) : 0, cut = 0;
        if (keep && !last) return VFS_E_DISK_CORRUPT;
        if (keep < have) cut = nofat ? last + 1 : fat_get(v, last);
        if (!keep) { cut = first; n->id[0] &= ID_PARTIAL; }
        n->size = size;
        n->mtime = sg_now_filetime();
        n->attr |= VFS_ATTR_ARCHIVE;
        if ((e = update_set(v, n, size))) return e;
        if (keep < have && valid_cl(v, cut)) {
            if (bc_flush(v->dev)) return VFS_E_IO;
            if (!nofat && keep && (e = fat_set(v, last, EX_EOC, BC_META))) return e;
            return free_chain(v, cut, nofat, have - keep);
        }
        return 0;
    }
    n->mtime = sg_now_filetime();
    n->attr |= VFS_ATTR_ARCHIVE;
    return update_set(v, n, n->size);
}

static int ex_write(void *vol, fs_node *n, u64 off, const void *buf, u32 len, u32 *done)
{
    exvol *v = vol;
    *done = 0;
    int e = mark_dirty(v);
    if (!e) e = fill_vdl(v, n);
    if (!e && off > n->size) e = ex_truncate(v, n, off);
    if (!e) e = ensure_alloc(v, n, off + len);
    if (!e) e = data_io(v, n, off, (void *)buf, len, 1);
    if (!e) { *done = len; if (off + len > n->size) n->size = off + len; }
    n->mtime = sg_now_filetime();
    n->attr |= VFS_ATTR_ARCHIVE;
    int e2 = update_set(v, n, n->size);
    return e ? e : e2;
}

/* ---- making entries ---------------------------------------------------------------- */
static int valid_name(const char *name)
{
    if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) return 0;
    for (const char *p = name; *p; p++) if ((u8)*p < 0x20 || sg_strchr("\"*/:<>?\\|", *p)) return 0;
    return 1;
}

/* Grow a directory by one zeroed cluster. */
static int grow_dir(exvol *v, const fs_node *dirnode)
{
    u32 df = (u32)dirnode->id[0];
    dmap *d = dm_get(v, df);
    if (!d) return VFS_E_DISK_CORRUPT;
    fs_node n = *dirnode;
    n.id[0] = df | (d->nofat ? ID_NOFAT : 0);
    if (dirnode->id[1] == NO_ENTRY) {                       /* the root: a FAT chain without an entry */
        u32 have = 0, c = df;
        for (u32 x; valid_cl(v, x = fat_get(v, c)) && have < v->nclusters; c = x) have++;
        n.size = (u64)(have + 1) << v->cshift;
        n.id[0] = df;
    } else n.size = d->len;
    u32 have = nclus(v, n.size);
    if (dirnode->id[1] == NO_ENTRY) {
        u32 got, c = find_run(v, 1, &got);
        if (!c) return VFS_E_DISK_FULL;
        int e = wr(v, cl_off(v, c), NULL, v->csize, BC_DATA | BC_SYNC);
        if (!e) e = bm_range(v, c, 1, 1, BC_FATNEW);
        if (!e) e = fat_set(v, c, EX_EOC, BC_FATNEW);
        if (!e) e = fat_set(v, ch_at(v, df, 0, have - 1), c, BC_META);
        v->walk_first = 0;
        return e;
    }
    int e = ensure_alloc(v, &n, n.size + v->csize);
    if (e) return e;
    u32 c = ch_at(v, (u32)n.id[0], !!(n.id[0] & ID_NOFAT), have);
    if (!c || wr(v, cl_off(v, c), NULL, v->csize, BC_DATA | BC_SYNC)) return VFS_E_IO;
    n.size += v->csize;
    dm_set(v, df, !!(n.id[0] & ID_NOFAT), n.size);
    return update_set(v, &n, n.size);
}

/* cnt free consecutive entries in a directory (grows it if needed). A set
 * never straddles a cluster or a 4 KB block, so the cache writes it to the
 * disk in one piece (a power cut cannot leave half a set with a bad checksum). */
static int find_slots(exvol *v, const fs_node *dir, u32 cnt, u32 *start)
{
    u32 df = (u32)dir->id[0], run = 0, first = 0, per = (v->csize < 4096 ? v->csize : 4096) / 32, eod = ~0u;
    for (u32 idx = 0; ; idx++) {
        if (idx % per == 0 && cnt <= per) run = 0;      /* (a set bigger than a tiny cluster has to span) */
        u8 e[32];
        int r = dent(v, df, idx, e, 0);
        if (r == 1) {
            if ((r = grow_dir(v, dir))) return r;
            idx--;
            continue;
        }
        if (r) return r;
        if (e[0] == T_EOD) { if (eod == ~0u) eod = idx; } else eod = ~0u;
        if (!(e[0] & 0x80)) {                               /* end of directory or a deleted entry */
            if (!run++) first = idx;
            if (run == cnt) break;
        } else run = 0;
    }
    /* end-of-directory entries skipped before the set would hide it: make them unused entries */
    for (u32 k = eod; eod != ~0u && k < first; k++) {
        u8 e[32];
        memset(e, 0, 32);
        e[0] = T_FILE & 0x7F;
        int r = dent(v, df, k, e, 1);
        if (r) return r == 1 ? VFS_E_DISK_CORRUPT : r;
    }
    *start = first;
    return 0;
}

/* Build a File + Stream + Name entry set. */
static u32 build_set(exvol *v, u8 *set, const wchar *w, int wl, u32 attr, u64 now)
{
    u32 nn = (u32)(wl + 14) / 15, cnt = 2 + nn;
    memset(set, 0, cnt * 32);
    set[0] = T_FILE; set[1] = (u8)(cnt - 1);
    wr16(set + 4, (u16)attr);
    ts_put(now, set + 8, &set[20], &set[22]);
    ts_put(now, set + 12, &set[21], &set[23]);
    ts_put(now, set + 16, NULL, &set[24]);
    u8 *st = set + 32;
    st[0] = T_STREAM; st[1] = F_ALLOC; st[3] = (u8)wl;
    wr16(st + 4, name_hash(v, w, wl));
    for (u32 k = 0; k < nn; k++) {
        u8 *ne = set + 64 + 32 * k;
        ne[0] = T_NAME;
        for (int i = 0; i < 15 && (int)k * 15 + i < wl; i++) wr16(ne + 2 + 2 * i, w[k * 15 + i]);
    }
    return cnt;
}

static int ex_create(void *vol, const fs_node *dir, const char *name, u32 attr, fs_node *out)
{
    exvol *v = vol;
    if (!valid_name(name)) return VFS_E_INVALID_NAME;
    wchar w[260];
    int wl = utf8_to_utf16z(name, w, 255);
    if (wl <= 0) return wl < 0 ? VFS_E_FILENAME_TOO_LONG : VFS_E_INVALID_NAME;
    int e = mark_dirty(v);
    if (e) return e;
    dm_note(v, dir);
    u8 set[MAX_SET * 32];
    u32 isdir = attr & VFS_ATTR_DIRECTORY;
    u32 cnt = build_set(v, set, w, wl, isdir ? VFS_ATTR_DIRECTORY : (attr & 0x27) | VFS_ATTR_ARCHIVE, sg_now_filetime());
    u32 slot;
    if ((e = find_slots(v, dir, cnt, &slot))) return e;
    u32 c = 0;
    if (isdir) {                                            /* one zeroed cluster, contiguous */
        u32 got;
        if (!(c = find_run(v, 1, &got))) return VFS_E_DISK_FULL;
        if ((e = wr(v, cl_off(v, c), NULL, v->csize, BC_DATA | BC_SYNC)) || (e = bm_range(v, c, 1, 1, BC_FATNEW))) return e;
        u8 *st = set + 32;
        st[1] |= F_NOFAT;
        wr32(st + 20, c);
        wr64(st + 8, v->csize); wr64(st + 24, v->csize);
        dm_set(v, c, 1, v->csize);
    }
    if ((e = write_set(v, (u32)dir->id[0], slot, set, cnt))) {
        if (c) { bm_range(v, c, 1, 0, BC_META); dm_del(v, c); }
        return e;
    }
    set_node(set, out);
    out->id[1] = (u32)dir->id[0]; out->id[2] = slot;
    return 0;
}

/* Mark an entry set deleted (in-use bits off). */
static int erase_set(exvol *v, u32 dir, u32 idx, u32 cnt)
{
    for (u32 i = 0; i < cnt; i++) {
        u8 e[32];
        int r = dent(v, dir, idx + i, e, 0);
        if (!r) { e[0] &= 0x7F; r = dent(v, dir, idx + i, e, 1); }
        if (r) return r == 1 ? VFS_E_DISK_CORRUPT : r;
    }
    return 0;
}

static int ex_remove(void *vol, fs_node *n)
{
    exvol *v = vol;
    if (n->id[1] == NO_ENTRY) return VFS_E_ACCESS_DENIED;
    int e = mark_dirty(v);
    u8 set[MAX_SET * 32];
    u32 cnt;
    if (!e) e = read_set(v, (u32)n->id[1], (u32)n->id[2], set, &cnt);
    if (!e) e = erase_set(v, (u32)n->id[1], (u32)n->id[2], cnt);
    if (e) return e;
    u32 first = rd32(set + 32 + 20);
    int nofat = !!(set[33] & F_NOFAT);
    u64 size = rd64(set + 32 + 24);
    if (rd16(set + 4) & VFS_ATTR_DIRECTORY) {
        dmap *d = dm_get(v, first);
        if (d) { size = d->len; nofat = (int)d->nofat; }
        dm_del(v, first);
    }
    if (!valid_cl(v, first) || !size) return 0;
    if (bc_flush(v->dev)) return VFS_E_IO;                  /* the entries go before the clusters are free */
    return free_chain(v, first, nofat, nclus(v, size));
}

static int ex_rename(void *vol, fs_node *n, const fs_node *newdir, const char *newname)
{
    exvol *v = vol;
    if (n->id[1] == NO_ENTRY) return VFS_E_ACCESS_DENIED;
    if (!valid_name(newname)) return VFS_E_INVALID_NAME;
    wchar w[260];
    int wl = utf8_to_utf16z(newname, w, 255);
    if (wl <= 0) return wl < 0 ? VFS_E_FILENAME_TOO_LONG : VFS_E_INVALID_NAME;
    int e = mark_dirty(v);
    u8 old[MAX_SET * 32], set[MAX_SET * 32];
    u32 ocnt, cnt;
    if (!e) e = read_set(v, (u32)n->id[1], (u32)n->id[2], old, &ocnt);
    if (e) return e;
    dm_note(v, newdir);
    cnt = build_set(v, set, w, wl, 0, 0);
    memcpy(set + 2, old + 2, 30);                           /* attributes and times */
    u8 *st = set + 32;
    memcpy(st + 1, old + 32 + 1, 2);                        /* flags */
    memcpy(st + 6, old + 32 + 6, 26);                       /* valid length, first cluster, size */
    set[1] = (u8)(cnt - 1);
    /* Old entries off the disk first: a power cut loses the name, never doubles it. */
    e = erase_set(v, (u32)n->id[1], (u32)n->id[2], ocnt);
    if (!e && bc_flush(v->dev)) e = VFS_E_IO;
    u32 slot = 0;
    if (!e) e = find_slots(v, newdir, cnt, &slot);
    if (!e) e = write_set(v, (u32)newdir->id[0], slot, set, cnt);
    if (e) { write_set(v, (u32)n->id[1], (u32)n->id[2], old, ocnt); return e; }
    n->id[1] = (u32)newdir->id[0]; n->id[2] = slot;
    return 0;
}

static int ex_update(void *vol, fs_node *n)
{
    exvol *v = vol;
    if (n->id[1] == NO_ENTRY) return 0;
    int e = mark_dirty(v);
    if (e) return e;
    if (n->attr & VFS_ATTR_DIRECTORY) {                     /* keep the directory's own allocation */
        dmap *d = dm_get(v, (u32)n->id[0]);
        if (d) { fs_node m = *n; m.size = d->len; m.id[0] = (u32)n->id[0] | (d->nofat ? ID_NOFAT : 0); return update_set(v, &m, m.size); }
    }
    return update_set(v, n, cur_vdl(v, n));
}

/* ---- the volume ------------------------------------------------------------------------ */
static int ex_sync(void *vol)
{
    exvol *v = vol;
    if (v->ro) return 0;
    if (bc_flush(v->dev)) return VFS_E_IO;
    if (v->dirty_set) {
        u8 f[8];
        if (rd(v, 106, f, 7)) return VFS_E_IO;
        if (!v->was_dirty) f[0] &= (u8)~2;
        f[6] = (u8)(v->nclusters ? (u64)(v->nclusters - v->free_count) * 100 / v->nclusters : 0);   /* PercentInUse (byte 112) */
        if (wr(v, 106, f, 2, BC_FATNEW) || wr(v, 112, f + 6, 1, BC_FATNEW) || bc_flush(v->dev)) return VFS_E_IO;
        v->dirty_set = 0;
    }
    return 0;
}

static void ex_root(void *vol, fs_node *out)
{
    exvol *v = vol;
    memset(out, 0, sizeof *out);
    out->attr = VFS_ATTR_DIRECTORY;
    out->id[0] = v->root;
    out->id[1] = NO_ENTRY;
}

static void ex_volinfo(void *vol, vfs_volinfo *o)
{
    exvol *v = vol;
    strcpy(o->label, v->label);
    strcpy(o->fs_name, "exFAT");
    o->serial = v->serial;
    o->cluster_size = v->csize;
    o->total_bytes = (u64)v->nclusters * v->csize;
    o->free_bytes = (u64)v->free_count * v->csize;
}

static int ex_can_write(void *vol) { return !((exvol *)vol)->ro; }

static void ex_unmount(void *vol)
{
    exvol *v = vol;
    ex_sync(v);
    bc_drop(v->dev);
    for (int i = 0; i < 64; i++) while (v->dm[i]) { dmap *d = v->dm[i]; v->dm[i] = d->next; sg_free(d); }
    sg_free(v->bitmap); sg_free(v->bm_cl); sg_free(v->up); sg_free(v);
}

/* Read a whole small system file (bitmap, up-case table) that has a FAT chain. */
static u8 *read_sysfile(exvol *v, u32 first, u64 len, u32 **clusters, u32 *ncl)
{
    u32 n = nclus(v, len);
    u8 *buf = sg_malloc((size_t)n << v->cshift);
    u32 *cl = sg_malloc((n ? n : 1) * sizeof *cl);
    if (!buf || !cl) { sg_free(buf); sg_free(cl); return NULL; }
    u32 c = first;
    for (u32 i = 0; i < n; i++) {
        if (!valid_cl(v, c) || rd(v, cl_off(v, c), buf + ((u64)i << v->cshift), v->csize)) { sg_free(buf); sg_free(cl); return NULL; }
        cl[i] = c;
        u32 next = fat_get(v, c);
        c = next == 0 ? c + 1 : next;                       /* contiguous without a chain */
    }
    if (clusters) *clusters = cl; else sg_free(cl);
    if (ncl) *ncl = n;
    return buf;
}

static int ex_mount(blkdev *dev, void **out)
{
    u8 *b = sg_malloc(dev->sector_size * 12);
    if (!b) return VFS_E_NO_MEMORY;
    if (blk_read(dev, 0, 1, b) || memcmp(b + 3, "EXFAT   ", 8)) { sg_free(b); return VFS_E_NOT_SUPPORTED; }
    u32 bshift = b[108], cshift = b[109];
    int ok = b[0] == 0xEB && b[1] == 0x76 && b[2] == 0x90 && rd16(b + 510) == 0xAA55 &&
             bshift >= 9 && bshift <= 12 && (1u << bshift) == dev->sector_size && bshift + cshift <= 25 &&
             (b[110] == 1 || b[110] == 2) && b[105] == 1;
    for (int i = 11; i < 64 && ok; i++) if (b[i]) ok = 0;
    if (ok) {                                               /* boot region checksum (sector 11) */
        u32 bps = 1u << bshift;
        if (blk_read(dev, 0, 12, b)) ok = 0;
        u32 cs = 0;
        for (u32 i = 0; ok && i < 11 * bps; i++)
            if (i != 106 && i != 107 && i != 112) cs = ((cs & 1) ? 0x80000000u : 0) + (cs >> 1) + b[i];
        if (ok && rd32(b + 11 * bps) != cs) { sg_log("[exfat] %s: boot region checksum mismatch\n", dev->name); ok = 0; }
    }
    exvol *v = ok ? sg_malloc(sizeof *v) : NULL;
    if (!v) { sg_free(b); return ok ? VFS_E_NO_MEMORY : VFS_E_NOT_SUPPORTED; }
    v->dev = dev;
    v->bps = 1u << bshift; v->cshift = bshift + cshift; v->csize = 1u << v->cshift;
    v->fat_off = (u64)rd32(b + 80) << bshift;
    v->heap_off = (u64)rd32(b + 88) << bshift;
    v->nclusters = rd32(b + 92);
    v->root = rd32(b + 96);
    v->serial = rd32(b + 100);
    u16 flags = rd16(b + 106);
    v->was_dirty = !!(flags & 2);
    v->ro = b[110] != 1 || (flags & 1);                     /* TexFAT / second FAT active: read-only */
    v->next_free = 2;
    u64 vol_len = rd64(b + 72);
    sg_free(b);
    if (!valid_cl(v, v->root) || vol_len > dev->sectors || v->heap_off + ((u64)v->nclusters << v->cshift) > vol_len * v->bps) {
        sg_free(v); return VFS_E_NOT_SUPPORTED;
    }
    dm_set(v, v->root, 0, 0);
    /* The root's special entries: bitmap, up-case table, label. */
    u32 bm_first = 0, up_first = 0;
    u64 bm_len = 0, up_len = 0;
    u8 e[32];
    for (u32 idx = 0; dent(v, v->root, idx, e, 0) == 0 && e[0] != T_EOD && idx < 4096; idx++) {
        if (e[0] == T_BITMAP && !(e[1] & 1)) { bm_first = rd32(e + 20); bm_len = rd64(e + 24); }
        else if (e[0] == T_UPCASE) { up_first = rd32(e + 20); up_len = rd64(e + 24); }
        else if (e[0] == T_LABEL && e[1] <= 11) utf16_to_utf8z((const wchar *)(e + 2), e[1], v->label, sizeof v->label);
    }
    int fail = !bm_first || bm_len < (v->nclusters + 7) / 8 || !up_first || !up_len || up_len > 131072;
    if (!fail) v->bitmap = read_sysfile(v, bm_first, bm_len, &v->bm_cl, &v->bm_ncl);
    u8 *upr = fail ? NULL : read_sysfile(v, up_first, up_len, NULL, NULL);
    v->up = sg_malloc(65536 * 2);
    if (fail || !v->bitmap || !upr || !v->up) { sg_free(upr); ex_unmount(v); return VFS_E_NOT_SUPPORTED; }
    u32 ch = 0;                                             /* expand the (compressed) up-case table */
    for (u64 i = 0; i + 1 < up_len && ch < 65536; i += 2) {
        u16 x = rd16(upr + i);
        if (x == 0xFFFF && i + 3 < up_len) {
            u32 skip = rd16(upr + i + 2);
            for (u32 k = 0; k < skip && ch < 65536; k++, ch++) v->up[ch] = (u16)ch;
            i += 2;
        } else v->up[ch++] = x;
    }
    for (; ch < 65536; ch++) v->up[ch] = (u16)ch;
    sg_free(upr);
    v->free_count = 0;
    for (u32 c = 2; c < v->nclusters + 2; c++) if (!bm_get(v, c)) v->free_count++;
    if (v->was_dirty) sg_log("[exfat] %s: the volume was not cleanly unmounted (it stays marked for checking)\n", dev->name);
    *out = v;
    return 0;
}

const fs_type exfat_fs = {
    "exFAT", ex_mount, ex_unmount, ex_volinfo, ex_root, ex_readdir, ex_read,
    ex_write, ex_truncate, ex_create, ex_remove, ex_rename, ex_update, ex_sync, ex_can_write,
    NULL,                                   /* no security descriptors on exFAT */
};
