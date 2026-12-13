/*
 * ntfs.c - NTFS, read-only: lets Portals read Windows disks.
 *
 * Everything on NTFS is a file described by a record in the MFT (master
 * file table, itself file 0). A record holds attributes: $STANDARD_-
 * INFORMATION (times, attributes), $FILE_NAME, $DATA (the contents) and,
 * for directories, the $I30 index: $INDEX_ROOT (small, inside the record)
 * plus $INDEX_ALLOCATION (4 KB "INDX" blocks on disk). Attribute values
 * are resident (inside the record) or non-resident (data runs: extents of
 * clusters). Not supported yet: $ATTRIBUTE_LIST (very fragmented or huge
 * files), compressed and encrypted files, journal replay.
 *
 * A node's id[0] and id[1] are its MFT record number.
 */
#include "fs.h"

typedef struct { u64 vcn, lcn, len; } run_t;          /* lcn ~0: sparse */

typedef struct {
    blkdev *dev;
    u32 bps, csize, rec_size, idx_size;
    u64 total_clusters, serial, free_clusters;
    run_t *mft_runs; int mft_nruns;
    char label[34];
    u8 *rec;  u64 rec_no;                             /* cached MFT record */
    u8 *idx;  u64 idx_dir, idx_blk;                   /* cached INDX block */
    u8 *sec;                                          /* one sector */
} ntvol;

static u16 r16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 r32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u64 r64(const u8 *p) { return r32(p) | (u64)r32(p + 4) << 32; }

/* Read len bytes at byte offset off of the volume. */
static int read_bytes(ntvol *v, u64 off, u32 len, void *buf)
{
    u8 *out = buf;
    while (len) {
        u64 s = off / v->bps;
        u32 in = (u32)(off % v->bps);
        if (in == 0 && len >= v->bps) {                        /* whole sectors straight in */
            u32 n = len / v->bps;
            if (blk_read(v->dev, s, n, out)) return VFS_E_IO;
            out += n * v->bps; off += (u64)n * v->bps; len -= n * v->bps;
            continue;
        }
        if (blk_read(v->dev, s, 1, v->sec)) return VFS_E_IO;
        u32 k = v->bps - in < len ? v->bps - in : len;
        memcpy(out, v->sec + in, k);
        out += k; off += k; len -= k;
    }
    return 0;
}

/* Decode a mapping-pairs array into runs (sg_malloc'ed). */
static int decode_runs(const u8 *p, const u8 *end, run_t **out, int *count)
{
    int n = 0, cap = 16;
    run_t *r = sg_malloc(cap * sizeof *r);
    u64 vcn = 0; long long lcn = 0;
    while (r && p < end && *p) {
        int ls = *p & 15, os = *p >> 4;
        p++;
        if (!ls || ls > 8 || os > 8 || p + ls + os > end) break;
        u64 len = 0; long long off = 0;
        for (int i = 0; i < ls; i++) len |= (u64)p[i] << (8 * i);
        for (int i = 0; i < os; i++) off |= (long long)((u64)p[ls + i] << (8 * i));
        if (os && (p[ls + os - 1] & 0x80)) off |= (long long)(~0ull << (8 * os));   /* sign-extend */
        p += ls + os;
        if (n == cap) {
            run_t *bigger = sg_malloc(cap * 2 * sizeof *r);
            if (bigger) memcpy(bigger, r, cap * sizeof *r);
            sg_free(r); r = bigger; cap *= 2;
            if (!r) break;
        }
        lcn += off;
        r[n++] = (run_t){ vcn, os ? (u64)lcn : ~0ull, len };
        vcn += len;
    }
    *out = r; *count = n;
    return r ? 0 : VFS_E_NO_MEMORY;
}

/* Read from a non-resident value through its runs. */
static int read_runs(ntvol *v, const run_t *r, int n, u64 off, u32 len, void *buf)
{
    u8 *out = buf;
    while (len) {
        u64 vcn = off / v->csize;
        int i = 0;
        while (i < n && !(vcn >= r[i].vcn && vcn < r[i].vcn + r[i].len)) i++;
        u64 run_end = i < n ? (r[i].vcn + r[i].len) * v->csize : off + len;
        u32 k = run_end - off < len ? (u32)(run_end - off) : len;
        if (i == n || r[i].lcn == ~0ull) memset(out, 0, k);   /* sparse (or past the runs) */
        else if (read_bytes(v, r[i].lcn * v->csize + (off - r[i].vcn * v->csize), k, out)) return VFS_E_IO;
        out += k; off += k; len -= k;
    }
    return 0;
}

/* Undo the "update sequence" protection of a record or INDX block. */
static int fixup(u8 *b, u32 size)
{
    u16 ofs = r16(b + 4), cnt = r16(b + 6);
    if (ofs + cnt * 2u > size || (u32)(cnt - 1) * 512 > size) return -1;
    for (u16 i = 1; i < cnt; i++) {
        u8 *tail = b + i * 512 - 2;
        if (r16(tail) != r16(b + ofs)) return -1;
        tail[0] = b[ofs + i * 2]; tail[1] = b[ofs + i * 2 + 1];
    }
    return 0;
}

static u8 *load_record(ntvol *v, u64 no)
{
    if (v->rec_no == no) return v->rec;
    v->rec_no = ~0ull;
    if (read_runs(v, v->mft_runs, v->mft_nruns, no * v->rec_size, v->rec_size, v->rec)) return NULL;
    if (memcmp(v->rec, "FILE", 4) || fixup(v->rec, v->rec_size) || !(r16(v->rec + 22) & 1)) return NULL;
    v->rec_no = no;
    return v->rec;
}

/* Find an attribute of a type (and name: NULL = unnamed) in a record. */
static u8 *find_attr(ntvol *v, u8 *rec, u32 type, const char *name)
{
    u8 *a = rec + r16(rec + 20), *end = rec + v->rec_size;
    while (a + 16 <= end && r32(a) != 0xFFFFFFFF) {
        u32 len = r32(a + 4);
        if (len < 16 || a + len > end) break;
        if (r32(a) == type) {
            u8 nl = a[9];
            if (!name && !nl) return a;
            if (name && nl == strlen(name)) {
                int same = 1;
                for (int i = 0; i < nl; i++) if (r16(a + r16(a + 10) + 2 * i) != (u8)name[i]) same = 0;
                if (same) return a;
            }
        }
        a += len;
    }
    return NULL;
}

static u8 *resident(u8 *a, u32 *len) { if (len) *len = r32(a + 16); return a + r16(a + 20); }

static int attr_runs(u8 *a, run_t **r, int *n) { return decode_runs(a + r16(a + 32), a + r32(a + 4), r, n); }

/* Fill a node from a record: attributes and times from $STANDARD_INFORMATION, size from $DATA. */
static int node_from_record(ntvol *v, u64 no, fs_node *n)
{
    u8 *rec = load_record(v, no);
    if (!rec) return VFS_E_DISK_CORRUPT;
    memset(n, 0, sizeof *n);
    n->id[0] = n->id[1] = no;
    u8 *si = find_attr(v, rec, 0x10, NULL);
    if (si && !si[8]) {
        u8 *s = resident(si, NULL);
        n->ctime = r64(s); n->mtime = r64(s + 8); n->atime = r64(s + 24);
        n->attr = r32(s + 32) & 0x27;
    }
    if (r16(rec + 22) & 2) n->attr |= VFS_ATTR_DIRECTORY;
    else {
        u8 *d = find_attr(v, rec, 0x80, NULL);
        if (d) n->size = d[8] ? r64(d + 48) : r32(d + 16);
    }
    if (!n->attr) n->attr = VFS_ATTR_NORMAL;
    return 0;
}

static int nt_read(void *vol, fs_node *n, u64 off, void *buf, u32 len, u32 *done)
{
    ntvol *v = vol;
    *done = 0;
    u8 *rec = load_record(v, n->id[0]);
    if (!rec) return VFS_E_DISK_CORRUPT;
    u8 *a = find_attr(v, rec, 0x80, NULL);
    if (!a) return off ? 0 : (find_attr(v, rec, 0x20, NULL) ? VFS_E_NOT_SUPPORTED : 0);
    if (r16(a + 12) & 0x4001) return VFS_E_NOT_SUPPORTED;          /* compressed or encrypted */
    if (!a[8]) {                                                   /* resident */
        u32 size;
        u8 *val = resident(a, &size);
        if (off >= size) return 0;
        *done = len < size - off ? len : (u32)(size - off);
        memcpy(buf, val + off, *done);
        return 0;
    }
    u64 size = r64(a + 48), init = r64(a + 56);
    if (off >= size) return 0;
    if (len > size - off) len = (u32)(size - off);
    run_t *r; int nr;
    int e = attr_runs(a, &r, &nr);
    if (e) return e;
    u32 valid = off >= init ? 0 : (init - off < len ? (u32)(init - off) : len);
    e = valid ? read_runs(v, r, nr, off, valid, buf) : 0;
    memset((u8 *)buf + valid, 0, len - valid);                     /* beyond "initialized": zeros */
    sg_free(r);
    if (!e) *done = len;
    return e;
}

/* ---- directories ------------------------------------------------------------- */
/* pos: high 32 bits = block (0 = $INDEX_ROOT, b + 1 = INDX block b), low 32 = entry number. */
static int nt_readdir(void *vol, const fs_node *dir, u64 *pos, vfs_info *info, fs_node *node)
{
    ntvol *v = vol;
    for (;;) {
        u32 blk = (u32)(*pos >> 32), want = (u32)*pos;
        u8 *rec = load_record(v, dir->id[0]);
        if (!rec) return VFS_E_DISK_CORRUPT;
        u8 *entries, *end;
        if (blk == 0) {
            u8 *ir = find_attr(v, rec, 0x90, "$I30");
            if (!ir) return VFS_E_NO_MORE_FILES;
            u32 vlen;
            u8 *val = resident(ir, &vlen), *hdr = val + 16;
            entries = hdr + r32(hdr); end = hdr + r32(hdr + 4);
            if (end > val + vlen) end = val + vlen;
        } else {
            if (v->idx_dir != dir->id[0] || v->idx_blk != blk - 1) {
                u8 *ia = find_attr(v, rec, 0xA0, "$I30");
                if (!ia || !ia[8]) return VFS_E_NO_MORE_FILES;
                u64 size = r64(ia + 48);
                if ((u64)(blk - 1) * v->idx_size >= size) return VFS_E_NO_MORE_FILES;
                run_t *r; int nr;
                if (attr_runs(ia, &r, &nr)) return VFS_E_NO_MEMORY;
                int e = read_runs(v, r, nr, (u64)(blk - 1) * v->idx_size, v->idx_size, v->idx);
                sg_free(r);
                v->idx_dir = ~0ull;
                if (e) return e;
                if (memcmp(v->idx, "INDX", 4) || fixup(v->idx, v->idx_size)) {   /* unused block: skip */
                    *pos = (u64)(blk + 1) << 32;
                    continue;
                }
                v->idx_dir = dir->id[0]; v->idx_blk = blk - 1;
            }
            u8 *hdr = v->idx + 24;
            entries = hdr + r32(hdr); end = hdr + r32(hdr + 4);
            if (end > v->idx + v->idx_size) end = v->idx + v->idx_size;
        }
        /* walk to entry number `want` of this block */
        u8 *e = entries;
        u32 k = 0;
        for (; e + 16 <= end; e += r16(e + 8), k++) {
            u16 elen = r16(e + 8);
            if (elen < 16 || (r32(e + 12) & 2)) break;             /* last entry: no key */
            if (k < want) continue;
            u8 *fn = e + 16;
            u64 ref = r64(e) & 0xFFFFFFFFFFFFull;
            *pos = (u64)blk << 32 | (k + 1);
            if (fn[65] == 2 || ref < 16) continue;                 /* DOS-only names, system files */
            utf16_to_utf8z((const wchar *)(fn + 66), fn[64], info->name, sizeof info->name);
            info->short_name[0] = 0;
            /* The name came from the index; take everything else from the record
             * (index copies of sizes and times may be stale). */
            if (node_from_record(v, ref, node)) continue;
            info->attr = node->attr; info->size = node->size;
            info->ctime = node->ctime; info->atime = node->atime; info->mtime = node->mtime;
            return 0;
        }
        *pos = (u64)(blk + 1) << 32;                               /* next block */
    }
}

/* ---- the volume -------------------------------------------------------------- */
static void nt_root(void *vol, fs_node *out) { node_from_record(vol, 5, out); }

static void nt_volinfo(void *vol, vfs_volinfo *o)
{
    ntvol *v = vol;
    strcpy(o->label, v->label);
    strcpy(o->fs_name, "NTFS");
    o->serial = (u32)v->serial;
    o->cluster_size = v->csize;
    o->total_bytes = v->total_clusters * v->csize;
    if (v->free_clusters == ~0ull) {                               /* count zero bits of $Bitmap once */
        fs_node bm;
        u8 *chunk = sg_malloc(65536);
        u64 used = 0, off = 0;
        if (chunk && !node_from_record(v, 6, &bm)) {
            for (;;) {
                u32 got;
                if (nt_read(v, &bm, off, chunk, 65536, &got) || !got) break;
                for (u32 i = 0; i < got && (off + i) * 8 < v->total_clusters; i++) {
                    u8 b = chunk[i];
                    if ((off + i + 1) * 8 > v->total_clusters) b &= (u8)((1u << (v->total_clusters % 8)) - 1);
                    for (; b; b &= (u8)(b - 1)) used++;          /* count the set bits */
                }
                off += got;
            }
            v->free_clusters = v->total_clusters - used;
        }
        sg_free(chunk);
    }
    o->free_bytes = v->free_clusters == ~0ull ? 0 : v->free_clusters * v->csize;
}

static void nt_unmount(void *vol)
{
    ntvol *v = vol;
    sg_free(v->mft_runs); sg_free(v->rec); sg_free(v->idx); sg_free(v->sec); sg_free(v);
}

static int nt_sync(void *vol) { (void)vol; return 0; }

static int nt_mount(blkdev *dev, void **out)
{
    u8 *b = sg_malloc(dev->sector_size);
    if (!b) return VFS_E_NO_MEMORY;
    if (blk_read(dev, 0, 1, b) || memcmp(b + 3, "NTFS    ", 8)) { sg_free(b); return VFS_E_NOT_SUPPORTED; }
    ntvol *v = sg_malloc(sizeof *v);
    if (!v) { sg_free(b); return VFS_E_NO_MEMORY; }
    v->dev = dev;
    v->bps = r16(b + 11);
    u32 spc = b[13] > 0x80 ? 1u << (256 - b[13]) : b[13];
    v->csize = v->bps * spc;
    v->total_clusters = r64(b + 40) / (spc ? spc : 1);
    signed char cm = (signed char)b[64], ci = (signed char)b[68];
    v->rec_size = cm > 0 ? (u32)cm * v->csize : 1u << -cm;
    v->idx_size = ci > 0 ? (u32)ci * v->csize : 1u << -ci;
    v->serial = r64(b + 72);
    u64 mft_lcn = r64(b + 48);
    sg_free(b);
    v->rec = sg_malloc(v->rec_size); v->idx = sg_malloc(v->idx_size); v->sec = sg_malloc(v->bps);
    v->rec_no = v->idx_dir = v->free_clusters = ~0ull;
    if (v->bps != dev->sector_size || !spc || !v->rec || !v->idx || !v->sec || v->rec_size > 65536 || v->idx_size > 65536)
        goto fail;
    /* Bootstrap: record 0 ($MFT) sits at mft_lcn; its $DATA runs describe the whole MFT. */
    run_t boot_run = { 0, mft_lcn, (v->rec_size + v->csize - 1) / v->csize };
    v->mft_runs = &boot_run; v->mft_nruns = 1;
    u8 *rec = load_record(v, 0), *data = rec ? find_attr(v, rec, 0x80, NULL) : NULL;
    v->mft_runs = NULL;
    if (!data || !data[8] || attr_runs(data, &v->mft_runs, &v->mft_nruns)) goto fail;
    v->rec_no = ~0ull;
    u8 *vol_rec = load_record(v, 3), *vn = vol_rec ? find_attr(v, vol_rec, 0x60, NULL) : NULL;
    if (vn && !vn[8]) { u32 l; u8 *s = resident(vn, &l); utf16_to_utf8z((const wchar *)s, (int)l / 2, v->label, sizeof v->label); }
    fs_node root;
    if (node_from_record(v, 5, &root) || !(root.attr & VFS_ATTR_DIRECTORY)) goto fail;
    *out = v;
    return 0;
fail:
    nt_unmount(v);
    return VFS_E_NOT_SUPPORTED;
}

const fs_type ntfs_fs = {
    "NTFS", nt_mount, nt_unmount, nt_volinfo, nt_root, nt_readdir, nt_read,
    NULL, NULL, NULL, NULL, NULL, NULL, nt_sync,
};
