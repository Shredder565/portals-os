/*
 * ntfs.c - NTFS: reads Windows disks, and writes them carefully.
 *
 * Everything on NTFS is a file described by a record in the MFT (master
 * file table, itself file 0). A record holds attributes: $STANDARD_-
 * INFORMATION (times, attributes), $FILE_NAME, $DATA (the contents) and,
 * for directories, the $I30 index: $INDEX_ROOT (small, inside the record)
 * plus $INDEX_ALLOCATION (4 KB "INDX" blocks on disk) and its $BITMAP.
 * Attribute values are resident (inside the record) or non-resident (data
 * runs: extents of clusters). A node's id[0] and id[1] are its MFT record
 * number. All I/O goes through the block cache.
 *
 * Writing (the "ntfs_write" setting, ntfs_write_mode: off | safe | full,
 * default safe). Metadata changes are crash-safe through a journal of our
 * own (ntfs_journal.c: what it is, and why it is not real $LogFile records):
 * each operation is all or nothing, on the disk and when it fails halfway;
 * after a power cut the next mount finishes the last commit and the volume
 * is clean. For Windows the volume is marked dirty meanwhile ($Volume flags,
 * also in $MFTMirr): it runs chkdsk if it sees such a volume before we do.
 * sync commits, and clears the flag once every change is in place. File
 * data is not journaled: it is on the disk before the commit that makes it
 * part of a file, but overwriting a file in place is not atomic (the same
 * as in Windows). A volume is never written (it stays read-only;
 * ntfs_write_status says why) when: it is dirty and not by us, Windows
 * hibernated it (hiberfil.sys starts with "hibr": fast startup), its
 * $LogFile is not clean (we never replay Windows' journal), $MFTMirr differs
 * from $MFT, $MFT has an attribute list, or the version is not 3.x.
 *   safe: file data (overwrite in place, grow and shrink: runs, initialized
 *         size, resident -> non-resident), times and attributes, new MFT
 *         records ($MFT bitmap; $MFT grows when full), clusters from $Bitmap;
 *         creating, deleting and renaming in folders whose index is only an
 *         $INDEX_ROOT (small folders) when the entry fits in the record.
 *   full: also the $INDEX_ALLOCATION B-tree: insertion with leaf splits and
 *         promotion of a full root into an index block (a small folder
 *         becomes a large one); deletion from leaves, from inner nodes (the
 *         predecessor or successor moves up), and of a leaf's last entry
 *         (it borrows from a sibling leaf through the parent, or merges with
 *         a one-entry sibling and the empty block is freed).
 * Refused per file: compressed, encrypted, sparse files and reparse points,
 * records with an $ATTRIBUTE_LIST, extension records, system files (< 24),
 * hard links (rename), a run list that no longer fits in the record; any
 * index change the mode does not cover, and the rare deletions none of the
 * above can do without leaving an empty index block or an inner node without
 * a key (ERROR_NOT_SUPPORTED).
 *
 * Changes in place are written in the order of the block cache's classes:
 * bitmap bits set (BC_FATNEW), new MFT records (BC_META), records with new
 * sizes/runs and index entries (BC_DIR). The journal makes the order
 * unnecessary for us; it keeps what chkdsk would have to repair small.
 * Freed clusters are not used again before the freeing is committed.
 */
#include "fs.h"
#include "ntfs_journal.h"

typedef struct { u64 vcn, lcn, len; } run_t;          /* lcn ~0: sparse */

typedef struct {
    blkdev *dev;
    u32 bps, csize, rec_size, idx_size;
    u64 total_clusters, serial, free_clusters;
    run_t *mft_runs; int mft_nruns;
    char label[34];
    u8 *rec, *rec2, *idx;                             /* scratch for the read path */
    u64 idx_dir, idx_blk;
    /* writing */
    int writable;                                     /* the checks passed */
    char why[160];                                    /* else: why not */
    u16 *up;                                          /* $UpCase */
    run_t *bm_runs; int bm_nruns;                     /* $Bitmap */
    u64 mirr_lcn; u32 mirr_recs;
    u64 data_hint, mft_hint;
    int dirty_set;                                    /* the volume's dirty flag is on the disk, by us */
    njournal jr;                                      /* metadata changes, crash-safe (ntfs_journal.c) */
    run_t *pend; u32 npend, cappend;                  /* clusters freed but not committed: not to be used yet */
    u64 cut[16]; int ncut;                            /* files whose last cluster lost bytes, not committed */
    int mft_moved;                                    /* mft_runs changed in this operation */
    u8 *fixbuf;                                       /* fixups are applied to a copy */
} ntvol;

int ntfs_write_mode = NTFS_WRITE_SAFE;

static u16 r16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 r32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u64 r64(const u8 *p) { return r32(p) | (u64)r32(p + 4) << 32; }
static void w16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void w32(u8 *p, u32 v) { w16(p, (u16)v); w16(p + 2, (u16)(v >> 16)); }
static void w64(u8 *p, u64 v) { w32(p, (u32)v); w32(p + 4, (u32)(v >> 32)); }
static u32 al8(u32 x) { return (x + 7) & ~7u; }
#define REF(x) ((x) & 0xFFFFFFFFFFFFull)

/* ---- bytes, runs, fixups -------------------------------------------------------- */
/* Metadata changes go into the journal's memory until the next commit; file data (BC_DATA) to the cache. */
static int rd(ntvol *v, u64 off, void *buf, u32 len) { return nj_read(&v->jr, off, buf, len) ? VFS_E_IO : 0; }
static int wr(ntvol *v, u64 off, const void *buf, u32 len, int cls)
{
    if ((cls & 7) == BC_DATA) return bc_write(v->dev, off, buf, len, BC_DATA) ? VFS_E_IO : 0;
    return nj_write(&v->jr, off, buf, len, cls) ? VFS_E_IO : 0;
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

/* Signed little-endian with the fewest bytes. */
static int sbytes(long long x)
{
    int n = 1;
    while (n < 8 && !(x >= -(1ll << (8 * n - 1)) && x < (1ll << (8 * n - 1)))) n++;
    return n;
}

/* Encode runs (no sparse ones) as mapping pairs + terminator: the length, -1 if over max. */
static int encode_runs(const run_t *r, int n, u8 *out, int max)
{
    int o = 0;
    long long prev = 0;
    for (int i = 0; i < n; i++) {
        long long d = (long long)r[i].lcn - prev;
        int ls = sbytes((long long)r[i].len), os = sbytes(d);
        if (o + 1 + ls + os + 1 > max) return -1;
        out[o++] = (u8)(os << 4 | ls);
        for (int k = 0; k < ls; k++) out[o++] = (u8)(r[i].len >> (8 * k));
        for (int k = 0; k < os; k++) out[o++] = (u8)((u64)d >> (8 * k));
        prev = (long long)r[i].lcn;
    }
    out[o++] = 0;
    return o;
}

/* Read or write (buf NULL: zeros) through runs; sparse ranges read as zeros, cannot be written. */
static int io_runs(ntvol *v, const run_t *r, int n, u64 off, u32 len, void *buf, int write, int cls)
{
    u8 *b = buf;
    while (len) {
        u64 vcn = off / v->csize;
        int i = 0;
        while (i < n && !(vcn >= r[i].vcn && vcn < r[i].vcn + r[i].len)) i++;
        u64 run_end = i < n ? (r[i].vcn + r[i].len) * v->csize : off + len;
        u32 k = run_end - off < len ? (u32)(run_end - off) : len;
        if (i == n || r[i].lcn == ~0ull) {
            if (write) return VFS_E_DISK_CORRUPT;
            memset(b, 0, k);
        } else {
            u64 at = r[i].lcn * v->csize + (off - r[i].vcn * v->csize);
            int e = write ? wr(v, at, b, k, cls) : rd(v, at, b, k);
            if (e) return e;
        }
        if (b) b += k;
        off += k; len -= k;
    }
    return 0;
}
static int read_runs(ntvol *v, const run_t *r, int n, u64 off, u32 len, void *buf) { return io_runs(v, r, n, off, len, buf, 0, 0); }

/* Undo / apply the "update sequence" protection of a record or INDX block. */
static int fixup(u8 *b, u32 size)
{
    u16 ofs = r16(b + 4), cnt = r16(b + 6);
    if (ofs + cnt * 2u > size || cnt < 2 || (u32)(cnt - 1) * 512 > size) return -1;
    for (u16 i = 1; i < cnt; i++) {
        u8 *tail = b + i * 512 - 2;
        if (r16(tail) != r16(b + ofs)) return -1;
        tail[0] = b[ofs + i * 2]; tail[1] = b[ofs + i * 2 + 1];
    }
    return 0;
}
static void fixup_apply(u8 *b, u32 size)
{
    u16 ofs = r16(b + 4), cnt = r16(b + 6), usn = (u16)(r16(b + ofs) + 1);
    if (!usn || usn == 0xFFFF) usn = 1;
    w16(b + ofs, usn);
    for (u16 i = 1; i < cnt && (u32)i * 512 <= size; i++) {
        u8 *tail = b + i * 512 - 2;
        b[ofs + i * 2] = tail[0]; b[ofs + i * 2 + 1] = tail[1];
        w16(tail, usn);
    }
}

/* ---- MFT records ------------------------------------------------------------------- */
static int rec_read(ntvol *v, u64 no, u8 *buf)
{
    if (read_runs(v, v->mft_runs, v->mft_nruns, no * v->rec_size, v->rec_size, buf)) return VFS_E_IO;
    if (memcmp(buf, "FILE", 4) || fixup(buf, v->rec_size)) return VFS_E_DISK_CORRUPT;
    return 0;
}

/* Write a record (fixups on a copy; the caller's buffer keeps the new
 * sequence number); records 0..3 also go to $MFTMirr. */
static int rec_write(ntvol *v, u64 no, u8 *rec, int cls)
{
    u8 *t = v->fixbuf;
    memcpy(t, rec, v->rec_size);
    fixup_apply(t, v->rec_size);
    memcpy(rec + r16(rec + 4), t + r16(rec + 4), 2);
    int e = io_runs(v, v->mft_runs, v->mft_nruns, no * v->rec_size, v->rec_size, t, 1, cls);
    if (!e && no < v->mirr_recs) e = wr(v, v->mirr_lcn * v->csize + no * v->rec_size, t, v->rec_size, cls);
    v->idx_dir = ~0ull;
    return e;
}

static u8 *load_record(ntvol *v, u64 no, u8 *buf)
{
    if (rec_read(v, no, buf) || !(r16(buf + 22) & 1)) return NULL;
    return buf;
}

/* ---- attributes ---------------------------------------------------------------------- */
static int name_is(const u8 *a, const char *name)
{
    u8 nl = a[9];
    if (!name) return !nl;
    if (nl != strlen(name)) return 0;
    for (int i = 0; i < nl; i++) if (r16(a + r16(a + 10) + 2 * i) != (u8)name[i]) return 0;
    return 1;
}

/* Find an attribute of a type (and name: NULL = unnamed) in a record. */
static u8 *find_attr(ntvol *v, u8 *rec, u32 type, const char *name)
{
    u8 *a = rec + r16(rec + 20), *end = rec + v->rec_size;
    while (a + 16 <= end && r32(a) != 0xFFFFFFFF) {
        u32 len = r32(a + 4);
        if (len < 16 || a + len > end) break;
        if (r32(a) == type && name_is(a, name)) return a;
        a += len;
    }
    return NULL;
}
/* The next attribute (of a type; 0 = any) after a (NULL = the first). */
static u8 *next_attr(ntvol *v, u8 *rec, u8 *a, u32 type)
{
    u8 *end = rec + v->rec_size;
    a = a ? a + r32(a + 4) : rec + r16(rec + 20);
    while (a + 16 <= end && r32(a) != 0xFFFFFFFF) {
        u32 len = r32(a + 4);
        if (len < 16 || a + len > end) break;
        if (!type || r32(a) == type) return a;
        a += len;
    }
    return NULL;
}

static u8 *resident(u8 *a, u32 *len) { if (len) *len = r32(a + 16); return a + r16(a + 20); }
static int attr_runs(u8 *a, run_t **r, int *n) { return decode_runs(a + r16(a + 32), a + r32(a + 4), r, n); }

/* Change an attribute's length in place (the rest of the record moves). */
static int attr_resize(ntvol *v, u8 *rec, u8 *a, u32 newlen)
{
    u32 used = r32(rec + 24), old = r32(a + 4), pos = (u32)(a - rec);
    if (used - old + newlen > v->rec_size || used < pos + old) return VFS_E_DISK_FULL;
    memmove(a + newlen, a + old, used - pos - old);
    if (newlen > old) memset(a + old, 0, newlen - old);
    else memset(rec + used - old + newlen, 0, old - newlen);
    w32(a + 4, newlen);
    w32(rec + 24, used - old + newlen);
    return 0;
}

static void attr_remove(ntvol *v, u8 *rec, u8 *a)
{
    (void)v;
    u32 used = r32(rec + 24), len = r32(a + 4), pos = (u32)(a - rec);
    memmove(a, a + len, used - pos - len);
    memset(rec + used - len, 0, len);
    w32(rec + 24, used - len);
}

/* Make room for a new attribute after those of the same or lower type; returns it
 * (zeroed; length, type, instance set; the name at name_off). */
static u8 *attr_insert(ntvol *v, u8 *rec, u32 type, const char *name, u32 name_off, u32 len)
{
    u32 used = r32(rec + 24);
    if (used + len > v->rec_size) return NULL;
    u8 *a = rec + r16(rec + 20);
    while (r32(a) != 0xFFFFFFFF && r32(a) <= type) a += r32(a + 4);
    memmove(a + len, a, used - (u32)(a - rec));
    memset(a, 0, len);
    w32(a, type); w32(a + 4, len);
    u16 inst = r16(rec + 40);
    w16(a + 14, inst); w16(rec + 40, (u16)(inst + 1));
    w32(rec + 24, used + len);
    w16(a + 10, (u16)name_off);
    if (name) {
        a[9] = (u8)strlen(name);
        for (int i = 0; name[i]; i++) w16(a + name_off + 2 * i, (u8)name[i]);
    }
    return a;
}

/* ---- reading -------------------------------------------------------------------------- */
/* Fill a node from a record: attributes and times from $STANDARD_INFORMATION, size from $DATA. */
static int node_from_record(ntvol *v, u64 no, fs_node *n)
{
    u8 *rec = load_record(v, no, v->rec2);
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
    u8 *rec = load_record(v, n->id[0], v->rec);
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

/* Is INDX block b of a directory in use (its $I30 $BITMAP bit)? */
static int block_used(ntvol *v, u8 *rec, u32 b)
{
    u8 *bm = find_attr(v, rec, 0xB0, "$I30");
    if (!bm) return 1;
    u8 byte = 0;
    if (!bm[8]) { u32 l; u8 *val = resident(bm, &l); if (b / 8 >= l) return 0; byte = val[b / 8]; }
    else {
        run_t *r; int nr;
        if (b / 8 >= r64(bm + 48) || attr_runs(bm, &r, &nr)) return 0;
        int e = read_runs(v, r, nr, b / 8, 1, &byte);
        sg_free(r);
        if (e) return 0;
    }
    return byte >> (b % 8) & 1;
}

/* pos: high 32 bits = block (0 = $INDEX_ROOT, b + 1 = INDX block b), low 32 = entry number. */
static int nt_readdir(void *vol, const fs_node *dir, u64 *pos, vfs_info *info, fs_node *node)
{
    ntvol *v = vol;
    for (;;) {
        u32 blk = (u32)(*pos >> 32), want = (u32)*pos;
        u8 *rec = load_record(v, dir->id[0], v->rec);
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
                if (!block_used(v, rec, blk - 1)) { *pos = (u64)(blk + 1) << 32; continue; }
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
            if (elen < 16 || (r16(e + 12) & 2)) break;             /* last entry: no key */
            if (k < want) continue;
            u8 *fn = e + 16;
            u64 ref = REF(r64(e));
            *pos = (u64)blk << 32 | (k + 1);
            if (fn[65] == 2 || ref < 16) continue;                 /* DOS-only names, system files */
            utf16_to_utf8z((const wchar *)(fn + 66), fn[64], info->name, sizeof info->name);
            info->short_name[0] = 0;
            /* The name came from the index; everything else from the record
             * (index copies of sizes and times may be stale). */
            if (node_from_record(v, ref, node)) continue;
            info->attr = node->attr; info->size = node->size;
            info->ctime = node->ctime; info->atime = node->atime; info->mtime = node->mtime;
            return 0;
        }
        *pos = (u64)(blk + 1) << 32;                               /* next block */
    }
}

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

/* =========================================================================================
 * Writing
 * ========================================================================================= */
static int pend_add(ntvol *v, u64 lcn, u64 n);
/* The Portals system partition (its GPT type says so, drivers/setup) was formatted by us and is only ever written by us: always "full". */
const u8 portals_part_type[16] = { 'P', 'O', 'R', 'T', 'A', 'L', 'S', 'C', 'O', 'R', 'E', ' ', 'N', 'T', 'F', 'S' };
static int wfull(ntvol *v) { return ntfs_write_mode == NTFS_WRITE_FULL || (ntfs_write_mode == NTFS_WRITE_SAFE && !memcmp(v->dev->type_guid, portals_part_type, 16)); }
static int can_write(ntvol *v) { return v->writable && ntfs_write_mode != NTFS_WRITE_OFF; }
static int nt_can_write(void *vol) { return can_write(vol); }

const char *ntfs_write_status(void *vol)
{
    ntvol *v = vol;
    if (!v->writable) return v->why;
    if (ntfs_write_mode == NTFS_WRITE_OFF) return "read-only (ntfs_write = off)";
    return wfull(v) ? "read-write (ntfs_write = full)" : "read-write (ntfs_write = safe)";
}

/* $Volume's flags (bit 0: dirty), main record and mirror. */
static int set_volume_dirty(ntvol *v, int dirty, int cls)
{
    u8 *rec = sg_malloc(v->rec_size);
    int e = rec ? rec_read(v, 3, rec) : VFS_E_NO_MEMORY;
    u8 *vi = e ? NULL : find_attr(v, rec, 0x70, NULL);
    if (!e && (!vi || vi[8] || r32(vi + 16) < 12)) e = VFS_E_DISK_CORRUPT;
    if (!e) {
        u8 *val = resident(vi, NULL);
        u16 f = r16(val + 10);
        w16(val + 10, (u16)(dirty ? f | 1 : f & ~1));
        e = rec_write(v, 3, rec, cls);
    }
    sg_free(rec);
    return e;
}

/* ---- operations and commits ----------------------------------------------------------------- */
static int begin(ntvol *v) { return can_write(v) ? 0 : VFS_E_WRITE_PROTECT; }

static int write_failed(ntvol *v)
{
    if (v->writable) {
        v->writable = 0;
        strcpy(v->why, "read-only: writing to the disk failed");
        sg_log("[ntfs] %s: a write failed: the volume is read-only from now on\n", v->dev->name);
    }
    return VFS_E_IO;
}

/* Everything changed since the last commit reaches the disk, as one. */
static int commit(ntvol *v)
{
    if (v->jr.failed) return write_failed(v);
    if (v->jr.count && !v->dirty_set) {
        int e = set_volume_dirty(v, 1, NJ_FLAG);
        if (e) return e;
        v->dirty_set = 1;
    }
    if (nj_commit(&v->jr)) return v->jr.failed ? write_failed(v) : VFS_E_NO_MEMORY;
    v->npend = 0;
    v->ncut = 0;
    return 0;
}

/* One operation on the volume: all of its metadata changes or, if it
 * fails, none. If it did not fit next to what was changed before, or found
 * only clusters whose freeing is not committed yet, it is tried again after
 * a commit. */
typedef struct { u64 free_clusters; u32 npend; int tries; } op_t;
static int op_begin(ntvol *v, op_t *o)
{
    if (v->jr.count > v->jr.cap / 2 || v->jr.count > 4096) { int e = commit(v); if (e) return e; }
    o->free_clusters = v->free_clusters; o->npend = v->npend;
    v->mft_moved = 0;
    nj_begin(&v->jr);
    return 0;
}
static int op_end(ntvol *v, op_t *o, int e, int *again)
{
    int big = nj_end(&v->jr, !e);
    *again = 0;
    if (!e && !big) return 0;
    if (big) e = VFS_E_NOT_SUPPORTED;                              /* more than the journal holds */
    v->free_clusters = o->free_clusters; v->npend = o->npend;      /* as it was before */
    v->idx_dir = ~0ull;
    if (v->mft_moved) {
        u8 *rec = load_record(v, 0, v->rec), *d = rec ? find_attr(v, rec, 0x80, NULL) : NULL;
        run_t *r; int n;
        if (!d || attr_runs(d, &r, &n)) return write_failed(v);
        sg_free(v->mft_runs); v->mft_runs = r; v->mft_nruns = n;
    }
    if (v->jr.failed) return write_failed(v);
    if (!o->tries++ && v->jr.count && (big || (e == VFS_E_DISK_FULL && v->npend)) && !commit(v)) *again = 1;
    return e;
}
#define OPERATION(v, node, call) do { \
    op_t o_ = { 0, 0, 0 }; int e_, again_; fs_node *n_ = (node), keep_; \
    if ((e_ = begin(v))) return e_; \
    if (n_) keep_ = *n_; \
    do { \
        if ((e_ = op_begin(v, &o_))) return e_; \
        e_ = op_end(v, &o_, call, &again_); \
        if (e_ && n_) *n_ = keep_; \
    } while (again_); \
    return e_; \
} while (0)

/* ---- the cluster bitmap ($Bitmap) ------------------------------------------------------ */
static int bm_bit(ntvol *v, u64 lcn)
{
    u8 b;
    if (lcn >= v->total_clusters || read_runs(v, v->bm_runs, v->bm_nruns, lcn / 8, 1, &b)) return 1;
    return b >> (lcn % 8) & 1;
}

/* Freed clusters stay out of use until the freeing is committed: until then
 * a power cut brings their old owner back, contents and all. */
static int pend_add(ntvol *v, u64 lcn, u64 n)
{
    if (v->npend == v->cappend) {
        u32 cap = v->cappend ? v->cappend * 2 : 64;
        run_t *p = sg_malloc(cap * sizeof *p);
        if (!p) return -1;
        if (v->npend) memcpy(p, v->pend, v->npend * sizeof *p);
        sg_free(v->pend); v->pend = p; v->cappend = cap;
    }
    v->pend[v->npend++] = (run_t){ 0, lcn, n };
    return 0;
}
/* The end of the freed range lcn is in (0: it is in none); *next: where the next one after lcn starts. */
static u64 pend_end(ntvol *v, u64 lcn, u64 *next)
{
    *next = ~0ull;
    for (u32 i = 0; i < v->npend; i++) {
        if (lcn >= v->pend[i].lcn && lcn < v->pend[i].lcn + v->pend[i].len) return v->pend[i].lcn + v->pend[i].len;
        if (v->pend[i].lcn > lcn && v->pend[i].lcn < *next) *next = v->pend[i].lcn;
    }
    return 0;
}

static int bm_set(ntvol *v, u64 lcn, u64 n, int on, int cls)
{
    u8 buf[512];
    while (n) {
        u64 byte = lcn / 8;
        u64 nbits = lcn % 8 + n;
        u32 nb = nbits > sizeof buf * 8 ? (u32)sizeof buf : (u32)((nbits + 7) / 8);
        int e = read_runs(v, v->bm_runs, v->bm_nruns, byte, nb, buf);
        if (e) return e;
        u64 done = 0;
        for (u64 b = lcn % 8; b < (u64)nb * 8 && done < n; b++, done++) {
            int was = buf[b / 8] >> (b % 8) & 1;
            if (on) { if (!was && v->free_clusters != ~0ull) v->free_clusters--; buf[b / 8] |= (u8)(1 << (b % 8)); }
            else { if (was && v->free_clusters != ~0ull) v->free_clusters++; buf[b / 8] &= (u8)~(1 << (b % 8)); }
        }
        if (!on && (pend_add(v, lcn, done) || nj_forget(&v->jr, lcn * v->csize, done * v->csize))) return VFS_E_NO_MEMORY;
        if ((e = io_runs(v, v->bm_runs, v->bm_nruns, byte, nb, buf, 1, cls))) return e;
        lcn += done; n -= done;
    }
    return 0;
}

/* A free run of up to want clusters, at `at` if that is free (to extend),
 * else the first from the hint on: *got its length (0 = full). Marks it used. */
static u64 alloc_clusters(ntvol *v, u64 at, u64 want, u64 hint, u64 *got)
{
    *got = 0;
    u64 start = ~0ull, n = 0, next;
    if (at && at < v->total_clusters && !bm_bit(v, at) && !pend_end(v, at, &next)) start = at;
    else {
        u8 chunk[512];
        if (hint >= v->total_clusters) hint = 0;
        for (int pass = 0; pass < 2 && start == ~0ull; pass++) {
            u64 pos = pass ? 0 : hint & ~7ull, stop = pass ? hint : v->total_clusters;
            for (; pos < stop && start == ~0ull; pos += sizeof chunk * 8) {
                u32 nb = sizeof chunk;
                if (pos + (u64)nb * 8 > v->total_clusters) nb = (u32)((v->total_clusters - pos + 7) / 8);
                if (read_runs(v, v->bm_runs, v->bm_nruns, pos / 8, nb, chunk)) return 0;
                for (u32 i = 0; i < nb && start == ~0ull; i++) {
                    if (chunk[i] == 0xFF) continue;
                    for (int b = 0; b < 8; b++) {
                        u64 c = pos + i * 8 + b;
                        if (!(chunk[i] >> b & 1) && c < v->total_clusters && !pend_end(v, c, &next)) { start = c; break; }
                    }
                }
            }
        }
    }
    if (start == ~0ull) return 0;
    pend_end(v, start, &next);
    while (n < want && start + n < v->total_clusters && start + n < next && !bm_bit(v, start + n)) n++;
    if (!n || bm_set(v, start, n, 1, BC_FATNEW)) return 0;
    *got = n;
    return start;
}

static void free_runs(ntvol *v, const run_t *r, int n, u64 from_vcn)
{
    for (int i = 0; i < n; i++) {
        if (r[i].lcn == ~0ull || r[i].vcn + r[i].len <= from_vcn) continue;
        u64 skip = from_vcn > r[i].vcn ? from_vcn - r[i].vcn : 0;
        bm_set(v, r[i].lcn + skip, r[i].len - skip, 0, BC_META);
    }
}

/* Grow a run list to `clusters` (appending, merging with the last run). On
 * failure everything this call took is given back. */
static int runs_grow(ntvol *v, run_t **pr, int *pn, u64 clusters, u64 hint)
{
    run_t *r = *pr;
    int n = *pn;
    u64 have = n ? r[n - 1].vcn + r[n - 1].len : 0;
    if (clusters <= have) return 0;
    if (clusters - have > v->total_clusters) return VFS_E_DISK_FULL;
    run_t *nr = sg_malloc((n + 64) * sizeof *nr);
    if (!nr) return VFS_E_NO_MEMORY;
    if (n) memcpy(nr, r, n * sizeof *nr);
    int m = n;
    u64 vcn = have;
    while (vcn < clusters) {
        u64 last = m && nr[m - 1].lcn != ~0ull ? nr[m - 1].lcn + nr[m - 1].len : 0, got;
        u64 lcn = m == n + 63 ? 0 : alloc_clusters(v, last, clusters - vcn, hint, &got);
        if (!lcn) {
            free_runs(v, nr, m, have);
            sg_free(nr);
            return VFS_E_DISK_FULL;
        }
        if (m && last == lcn) nr[m - 1].len += got;
        else nr[m++] = (run_t){ vcn, lcn, got };
        vcn += got;
        hint = lcn + got;
    }
    sg_free(r);
    *pr = nr; *pn = m;
    return 0;
}

/* Put a run list into a non-resident attribute (it may grow in the record). */
static int attr_set_runs(ntvol *v, u8 *rec, u8 *a, const run_t *r, int n)
{
    u8 enc[1024];
    int el = encode_runs(r, n, enc, (int)sizeof enc);
    if (el < 0) return VFS_E_DISK_FULL;
    u32 ro = r16(a + 32);
    int e = attr_resize(v, rec, a, al8(ro + (u32)el));
    if (e) return e;
    memcpy(a + ro, enc, (size_t)el);
    u64 clusters = n ? r[n - 1].vcn + r[n - 1].len : 0;
    w64(a + 24, clusters ? clusters - 1 : ~0ull);                  /* highest VCN (-1 when empty) */
    w64(a + 40, clusters * v->csize);
    return 0;
}

/* ---- MFT records: allocation, $MFT growth --------------------------------------------- */
static void format_record(ntvol *v, u8 *rec, u64 no, u16 seq)
{
    memset(rec, 0, v->rec_size);
    memcpy(rec, "FILE", 4);
    u16 cnt = (u16)(v->rec_size / 512 + 1);
    w16(rec + 4, 0x30); w16(rec + 6, cnt);
    w16(rec + 16, seq);
    u16 ao = (u16)al8(0x30 + 2 * cnt);
    w16(rec + 20, ao);
    w32(rec + ao, 0xFFFFFFFF);
    w32(rec + 24, ao + 8u);
    w32(rec + 28, v->rec_size);
    w32(rec + 44, (u32)no);
}

static int mft_bitmap_io(ntvol *v, u8 *rec0, u64 byte, u8 *b, int write)
{
    u8 *bma = find_attr(v, rec0, 0xB0, NULL);
    if (!bma) return VFS_E_DISK_CORRUPT;
    if (!bma[8]) {                                                 /* resident (tiny volumes) */
        u32 l; u8 *val = resident(bma, &l);
        if (byte >= l) return VFS_E_DISK_FULL;
        if (!write) { *b = val[byte]; return 0; }
        val[byte] = *b;
        return rec_write(v, 0, rec0, BC_FATNEW);
    }
    if (byte >= r64(bma + 48)) return VFS_E_DISK_FULL;
    run_t *r; int n;
    int e = attr_runs(bma, &r, &n);
    if (!e) e = io_runs(v, r, n, byte, 1, b, write, BC_FATNEW);
    sg_free(r);
    return e;
}

/* Make $MFT bigger: its spare allocation, else 16 more records' worth of
 * clusters. New records are formatted (not in use) and on the disk before
 * record 0 counts them. */
static int mft_extend(ntvol *v, u8 *rec0)
{
    u8 *a = find_attr(v, rec0, 0x80, NULL), *bma = find_attr(v, rec0, 0xB0, NULL);
    if (!a || !a[8] || !bma || !bma[8] || r64(a + 16)) return VFS_E_NOT_SUPPORTED;
    u64 size = r64(a + 48), alloc = r64(a + 40);
    if (size + v->rec_size > alloc) {
        run_t *r; int n;
        int e = attr_runs(a, &r, &n);
        if (e) return e;
        u64 want = ((u64)16 * v->rec_size + v->csize - 1) / v->csize, have = alloc / v->csize;
        if ((e = runs_grow(v, &r, &n, have + want, v->mft_hint))) { sg_free(r); return e; }
        if ((e = attr_set_runs(v, rec0, a, r, n))) { free_runs(v, r, n, have); sg_free(r); return e; }
        sg_free(v->mft_runs);
        v->mft_runs = r; v->mft_nruns = n;
        v->mft_moved = 1;
        a = find_attr(v, rec0, 0x80, NULL);
        bma = find_attr(v, rec0, 0xB0, NULL);
        alloc = r64(a + 40);
    }
    u64 newsize = alloc / v->rec_size * v->rec_size;
    u64 nrec = newsize / v->rec_size, bmneed = ((nrec + 63) / 64) * 8;
    if (bmneed > r64(bma + 40)) return VFS_E_NOT_SUPPORTED;      /* the $MFT bitmap would have to grow */
    u8 *t = sg_malloc(v->rec_size);
    if (!t) return VFS_E_NO_MEMORY;
    int e = 0;
    for (u64 no = size / v->rec_size; no < nrec && !e; no++) {
        format_record(v, t, no, 1);
        e = rec_write(v, no, t, BC_META);
    }
    sg_free(t);
    if (e) return e;
    u64 bmsize = r64(bma + 48);
    if (bmneed > bmsize) {                                         /* zero the bitmap's new bytes */
        run_t *r; int n;
        if ((e = attr_runs(bma, &r, &n))) return e;
        e = io_runs(v, r, n, bmsize, (u32)(bmneed - bmsize), NULL, 1, BC_FATNEW);
        sg_free(r);
        if (e) return e;
        w64(bma + 48, bmneed); w64(bma + 56, bmneed);
    }
    w64(a + 48, newsize); w64(a + 56, newsize);
    return rec_write(v, 0, rec0, BC_META);
}

/* A free MFT record (>= 24): its number and sequence number; marked used in the $MFT bitmap. */
static int mft_alloc(ntvol *v, u64 *out, u16 *seq)
{
    u8 *rec0 = sg_malloc(v->rec_size), *t = sg_malloc(v->rec_size);
    int e = rec0 && t ? rec_read(v, 0, rec0) : VFS_E_NO_MEMORY;
    for (int tries = 0; !e && tries < 2; tries++) {
        u8 *a = find_attr(v, rec0, 0x80, NULL);
        if (!a || !a[8]) { e = VFS_E_DISK_CORRUPT; break; }
        u64 nrec = r64(a + 48) / v->rec_size;
        for (u64 no = 24; no < nrec && !e; no++) {
            u8 b;
            if ((e = mft_bitmap_io(v, rec0, no / 8, &b, 0))) break;
            if (b == 0xFF) { no |= 7; continue; }
            if (b >> (no % 8) & 1) continue;
            int r = rec_read(v, no, t);
            if (!r && (r16(t + 22) & 1)) continue;                 /* in use though the bitmap says free: leave it */
            u16 s = r ? 1 : r16(t + 16);
            b |= (u8)(1 << (no % 8));
            if ((e = mft_bitmap_io(v, rec0, no / 8, &b, 1))) break;
            *out = no; *seq = s ? s : 1;
            sg_free(rec0); sg_free(t);
            return 0;
        }
        if (!e && !tries) e = mft_extend(v, rec0);
    }
    sg_free(rec0); sg_free(t);
    return e ? e : VFS_E_DISK_FULL;
}

static int mft_free(ntvol *v, u64 no)
{
    u8 *rec0 = sg_malloc(v->rec_size);
    int e = rec0 ? rec_read(v, 0, rec0) : VFS_E_NO_MEMORY;
    u8 b;
    if (!e) e = mft_bitmap_io(v, rec0, no / 8, &b, 0);
    if (!e) { b &= (u8)~(1 << (no % 8)); e = mft_bitmap_io(v, rec0, no / 8, &b, 1); }
    sg_free(rec0);
    return e;
}

/* ---- names and the $I30 index B-tree -------------------------------------------------- */
/* COLLATION_FILE_NAME: upper-cased ($UpCase), then exact as the tie-break. */
static int fn_cmp(ntvol *v, const u8 *a, const u8 *b)
{
    u32 la = a[64], lb = b[64];
    for (u32 i = 0; i < la && i < lb; i++) {
        u16 x = v->up[r16(a + 66 + 2 * i)], y = v->up[r16(b + 66 + 2 * i)];
        if (x != y) return x < y ? -1 : 1;
    }
    if (la != lb) return la < lb ? -1 : 1;
    for (u32 i = 0; i < la; i++) {
        u16 x = r16(a + 66 + 2 * i), y = r16(b + 66 + 2 * i);
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

#define IE_NODE 1
#define IE_END  2
#define MAXDEPTH 8

typedef struct {
    u8 *buf;                     /* level 0: the directory's record; deeper: an INDX block */
    u64 vcn;                     /* ~0 = the root */
    u32 eoff;                    /* offset of the entry we went down through / found / insert before */
} ilevel;

typedef struct {
    ntvol *v;
    u64 dir;
    u8 *drec;
    run_t *ia_runs; int ia_nruns;
    u32 vcn_size;
    int depth;
    ilevel p[MAXDEPTH];
} ictx;

static u8 *ix_root_attr(ictx *c) { return find_attr(c->v, c->drec, 0x90, "$I30"); }
static u8 *ix_base(ictx *c, int l) { return c->p[l].vcn == ~0ull ? c->drec : c->p[l].buf; }
static u8 *ix_hdr(ictx *c, int l)
{
    if (c->p[l].vcn == ~0ull) { u8 *ir = ix_root_attr(c); return ir ? resident(ir, NULL) + 16 : NULL; }
    return c->p[l].buf + 24;
}
static int ix_large(ictx *c) { u8 *ir = ix_root_attr(c); return ir && (resident(ir, NULL)[16 + 12] & 1); }

static void ix_close(ictx *c)
{
    for (int i = 0; i < MAXDEPTH; i++) { if (c->p[i].buf != c->drec) sg_free(c->p[i].buf); c->p[i].buf = NULL; }
    sg_free(c->drec); sg_free(c->ia_runs);
    c->drec = NULL; c->ia_runs = NULL;
}

static int ix_load_runs(ictx *c)
{
    sg_free(c->ia_runs); c->ia_runs = NULL; c->ia_nruns = 0;
    u8 *ia = find_attr(c->v, c->drec, 0xA0, "$I30");
    if (!ia) return 0;
    if (!ia[8] || r64(ia + 16)) return VFS_E_DISK_CORRUPT;
    return attr_runs(ia, &c->ia_runs, &c->ia_nruns);
}

static int ix_open(ntvol *v, u64 dir, ictx *c)
{
    memset(c, 0, sizeof *c);
    c->v = v; c->dir = dir;
    c->vcn_size = v->idx_size >= v->csize ? v->csize : 512;
    if (!(c->drec = sg_malloc(v->rec_size))) return VFS_E_NO_MEMORY;
    int e = rec_read(v, dir, c->drec);
    if (!e && (!(r16(c->drec + 22) & 2) || !ix_root_attr(c) || find_attr(v, c->drec, 0x20, NULL))) e = VFS_E_NOT_SUPPORTED;
    if (!e) {
        u8 *ir = ix_root_attr(c);
        if (ir[8] || r32(resident(ir, NULL)) != 0x30 || r32(resident(ir, NULL) + 4) != 1) e = VFS_E_NOT_SUPPORTED;
    }
    if (!e) e = ix_load_runs(c);
    c->p[0].vcn = ~0ull; c->p[0].buf = c->drec;
    return e;
}

static int ix_read_block(ictx *c, u64 vcn, u8 *buf)
{
    ntvol *v = c->v;
    if (read_runs(v, c->ia_runs, c->ia_nruns, vcn * c->vcn_size, v->idx_size, buf)) return VFS_E_IO;
    if (memcmp(buf, "INDX", 4) || fixup(buf, v->idx_size) || r64(buf + 16) != vcn) return VFS_E_DISK_CORRUPT;
    return 0;
}
static int ix_write_block(ictx *c, u64 vcn, u8 *buf, int cls)
{
    ntvol *v = c->v;
    u8 *t = v->fixbuf;
    memcpy(t, buf, v->idx_size);
    fixup_apply(t, v->idx_size);
    memcpy(buf + r16(buf + 4), t + r16(buf + 4), 2);
    int e = io_runs(v, c->ia_runs, c->ia_nruns, vcn * c->vcn_size, v->idx_size, t, 1, cls);
    v->idx_dir = ~0ull;
    return e;
}
static int ix_write_level(ictx *c, int l, int cls)
{
    if (c->p[l].vcn == ~0ull) return rec_write(c->v, c->dir, c->drec, cls);
    return ix_write_block(c, c->p[l].vcn, c->p[l].buf, cls);
}

/* Load an INDX block as level l of the path. */
static int ix_level(ictx *c, int l, u64 vcn)
{
    if (l >= MAXDEPTH || !c->ia_runs) return VFS_E_DISK_CORRUPT;
    if (!c->p[l].buf && !(c->p[l].buf = sg_malloc(c->v->idx_size))) return VFS_E_NO_MEMORY;
    c->p[l].vcn = vcn;
    return ix_read_block(c, vcn, c->p[l].buf);
}

/* Walk from the root to where key is (*found = 1) or would go (a leaf). */
static int ix_find(ictx *c, const u8 *key, int *found)
{
    ntvol *v = c->v;
    *found = 0;
    c->depth = 0;
    for (int l = 0; l < MAXDEPTH; l++) {
        u8 *h = ix_hdr(c, l), *base = ix_base(c, l);
        if (!h) return VFS_E_DISK_CORRUPT;
        u8 *e = h + r32(h), *end = h + r32(h + 4);
        for (;;) {
            if (e + 16 > end || r16(e + 8) < 16) return VFS_E_DISK_CORRUPT;
            u16 fl = r16(e + 12);
            int cmp = (fl & IE_END) ? -1 : fn_cmp(v, key, e + 16);
            if (cmp > 0) { e += r16(e + 8); continue; }
            c->p[l].eoff = (u32)(e - base);
            c->depth = l + 1;
            if (cmp == 0) { *found = 1; return 0; }
            if (!(fl & IE_NODE)) return 0;
            int r = ix_level(c, l + 1, r64(e + r16(e + 8) - 8));
            if (r) return r;
            break;
        }
    }
    return VFS_E_DISK_CORRUPT;
}

/* Room left in a level's node. */
static u32 ix_room(ictx *c, int l)
{
    if (c->p[l].vcn == ~0ull) return c->v->rec_size - r32(c->drec + 24);
    u8 *h = ix_hdr(c, l);
    return r32(h + 8) - r32(h + 4);
}

/* Insert a built entry at offset off of level l's node (which has room). */
static int ix_put(ictx *c, int l, u32 off, const u8 *ent, u32 len)
{
    u8 *h = ix_hdr(c, l), *base = ix_base(c, l);
    if (c->p[l].vcn == ~0ull) {
        u8 *ir = ix_root_attr(c);
        u32 vlen = r32(ir + 16), hoff = (u32)(h - c->drec);
        u32 used_end = hoff + r32(h + 4);
        int e = attr_resize(c->v, c->drec, ir, r16(ir + 20) + vlen + len);
        if (e) return e;
        ir = ix_root_attr(c); h = c->drec + hoff;
        w32(ir + 16, vlen + len);
        memmove(c->drec + off + len, c->drec + off, used_end - off);
        memcpy(c->drec + off, ent, len);
        w32(h + 4, r32(h + 4) + len); w32(h + 8, r32(h + 8) + len);
        return 0;
    }
    u32 used_end = (u32)(h - base) + r32(h + 4);
    memmove(base + off + len, base + off, used_end - off);
    memcpy(base + off, ent, len);
    w32(h + 4, r32(h + 4) + len);
    return 0;
}

/* Take the entry at off out of level l's node. */
static void ix_cut(ictx *c, int l, u32 off)
{
    u8 *h = ix_hdr(c, l), *base = ix_base(c, l);
    u32 len = r16(base + off + 8), used_end = (u32)(h - base) + r32(h + 4);
    memmove(base + off, base + off + len, used_end - off - len);
    memset(base + used_end - len, 0, len);
    w32(h + 4, r32(h + 4) - len);
    if (c->p[l].vcn == ~0ull) {
        w32(h + 8, r32(h + 8) - len);
        u8 *ir = ix_root_attr(c);
        u32 vlen = r32(ir + 16);
        w32(ir + 16, vlen - len);
        attr_resize(c->v, c->drec, ir, r16(ir + 20) + vlen - len);
    }
}

/* A new INDX block for this directory: its VCN (bitmap bit set; the allocation grows if needed). */
static int ix_new_block(ictx *c, u64 *vcn_out)
{
    ntvol *v = c->v;
    u8 *ia = find_attr(v, c->drec, 0xA0, "$I30"), *bm = find_attr(v, c->drec, 0xB0, "$I30");
    if (!ia || !bm || bm[8]) return VFS_E_NOT_SUPPORTED;
    u32 bl; u8 *bv = resident(bm, &bl);
    u64 nblocks = r64(ia + 48) / v->idx_size, b = 0;
    for (; b < nblocks; b++) if (!(b / 8 < bl && (bv[b / 8] >> (b % 8) & 1))) break;
    if (b == nblocks) {                                            /* $INDEX_ALLOCATION grows by one block */
        if (b / 8 >= bl) {                                         /* and its bitmap by 8 bytes */
            int e = attr_resize(v, c->drec, bm, al8(r16(bm + 20) + bl + 8));
            if (e) return e;
            bm = find_attr(v, c->drec, 0xB0, "$I30");
            w32(bm + 16, bl + 8);
            ia = find_attr(v, c->drec, 0xA0, "$I30");
        }
        run_t *r; int n;
        int e = attr_runs(ia, &r, &n);
        if (e) return e;
        u64 have = n ? r[n - 1].vcn + r[n - 1].len : 0, need = ((b + 1) * v->idx_size + v->csize - 1) / v->csize;
        if ((e = runs_grow(v, &r, &n, need, v->data_hint))) { sg_free(r); return e; }
        if ((e = attr_set_runs(v, c->drec, ia, r, n))) { free_runs(v, r, n, have); sg_free(r); return e; }
        sg_free(r);
        ia = find_attr(v, c->drec, 0xA0, "$I30");
        w64(ia + 48, (b + 1) * v->idx_size); w64(ia + 56, (b + 1) * v->idx_size);
        if ((e = ix_load_runs(c))) return e;
        bm = find_attr(v, c->drec, 0xB0, "$I30");
    }
    bv = resident(bm, &bl);
    bv[b / 8] |= (u8)(1 << (b % 8));
    *vcn_out = b * v->idx_size / c->vcn_size;
    return 0;
}

static void ix_format_block(ictx *c, u8 *buf, u64 vcn, int nonleaf)
{
    ntvol *v = c->v;
    memset(buf, 0, v->idx_size);
    memcpy(buf, "INDX", 4);
    u16 cnt = (u16)(v->idx_size / 512 + 1);
    w16(buf + 4, 0x28); w16(buf + 6, cnt);
    w64(buf + 16, vcn);
    u32 eo = al8(0x28 + 2 * cnt) - 24;
    w32(buf + 24, eo); w32(buf + 28, eo);
    w32(buf + 32, v->idx_size - 24);
    buf[36] = (u8)(nonleaf ? 1 : 0);
}

/* Fill an empty block with entries [from, to) and an end entry (subnode sub if has_sub). */
static void ix_fill(u8 *blk, const u8 *from, const u8 *to, int has_sub, u64 sub)
{
    u8 *h = blk + 24, *o = h + r32(h);
    memcpy(o, from, (size_t)(to - from));
    o += to - from;
    memset(o, 0, has_sub ? 24 : 16);
    w16(o + 8, has_sub ? 24 : 16);
    w16(o + 12, (u16)(IE_END | (has_sub ? IE_NODE : 0)));
    if (has_sub) w64(o + 16, sub);
    o += has_sub ? 24 : 16;
    w32(h + 4, (u32)(o - h));
}

/* A directory with only an $INDEX_ROOT gets an empty $INDEX_ALLOCATION and $BITMAP. */
static int ix_make_large(ictx *c)
{
    ntvol *v = c->v;
    if (find_attr(v, c->drec, 0xA0, "$I30")) return 0;
    u8 *ia = attr_insert(v, c->drec, 0xA0, "$I30", 0x40, 0x48 + 8);
    if (!ia) return VFS_E_DISK_FULL;
    ia[8] = 1;
    w16(ia + 32, 0x48);
    w64(ia + 24, ~0ull);
    u8 *bm = attr_insert(v, c->drec, 0xB0, "$I30", 0x18, 0x20 + 8);
    if (!bm) return VFS_E_DISK_FULL;
    w32(bm + 16, 8); w16(bm + 20, 0x20);
    return ix_load_runs(c);
}

/* The root is full: its entries move into a new block; the root keeps an
 * end entry pointing at it. The path gains a level. */
static int ix_promote_root(ictx *c)
{
    ntvol *v = c->v;
    if (c->depth >= MAXDEPTH) return VFS_E_NOT_SUPPORTED;
    u8 *h = ix_hdr(c, 0);
    u32 hoff = (u32)(h - c->drec), first_off = (u32)(h + r32(h) - c->drec), n = r32(h + 4) - r32(h);
    u8 *save = sg_malloc(n), *blk = sg_malloc(v->idx_size), *spare = c->p[c->depth].buf;
    if (!spare) spare = c->p[c->depth].buf = sg_malloc(v->idx_size);
    if (!save || !blk || !spare) { sg_free(save); sg_free(blk); return VFS_E_NO_MEMORY; }
    memcpy(save, c->drec + first_off, n);
    int nonleaf = 0, e;
    for (u8 *x = save; x < save + n; x += r16(x + 8)) if (r16(x + 12) & IE_NODE) nonleaf = 1;
    /* first the root shrinks to one end entry (room for the new attributes) */
    u8 *ir = ix_root_attr(c);
    u32 vlen = 16 + 16 + 24;
    if ((e = attr_resize(v, c->drec, ir, r16(ir + 20) + vlen))) goto out;
    ir = ix_root_attr(c); h = c->drec + hoff;
    w32(ir + 16, vlen);
    w32(h, 16); w32(h + 4, 16 + 24); w32(h + 8, 16 + 24); h[12] = 1;
    u8 *end_e = h + 16;
    memset(end_e, 0, 24);
    w16(end_e + 8, 24); w16(end_e + 12, IE_END | IE_NODE);
    u64 vcn;
    if ((e = ix_make_large(c)) || (e = ix_new_block(c, &vcn))) goto out;
    h = ix_hdr(c, 0); end_e = h + 16;
    w64(end_e + 16, vcn);
    ix_format_block(c, blk, vcn, nonleaf);
    u8 *bh = blk + 24;
    u32 bfirst = 24 + r32(bh);
    if (r32(bh) + n > r32(bh + 8)) { e = VFS_E_DISK_CORRUPT; goto out; }
    memcpy(blk + bfirst, save, n);
    w32(bh + 4, r32(bh) + n);
    /* the block on the disk before the root points at it */
    if ((e = ix_write_block(c, vcn, blk, BC_DIR))) goto out;
    if ((e = rec_write(v, c->dir, c->drec, BC_DIR))) goto out;
    /* the path: root -> new block -> the old deeper levels */
    for (int l = c->depth; l > 1; l--) c->p[l] = c->p[l - 1];
    c->p[1].buf = spare;
    memcpy(c->p[1].buf, blk, v->idx_size);
    c->p[1].vcn = vcn;
    c->p[1].eoff = c->p[0].eoff - first_off + bfirst;
    c->p[0].eoff = (u32)(end_e - c->drec);
    c->depth++;
out:
    sg_free(save); sg_free(blk);
    return e;
}

static int ix_insert_at(ictx *c, int l, const u8 *ent, u32 len);

/* Level l (a block) is full: split it around its middle entry, which moves up. */
static int ix_split(ictx *c, int l, const u8 *ent, u32 len)
{
    ntvol *v = c->v;
    u8 *buf = c->p[l].buf, *h = buf + 24;
    u64 myvcn = c->p[l].vcn;
    u32 first = 24 + r32(h), used = 24 + r32(h + 4), at = c->p[l].eoff;
    u32 tot = used - first + len;
    u8 *all = sg_malloc(tot), *left = sg_malloc(v->idx_size);
    if (!all || !left) { sg_free(all); sg_free(left); return VFS_E_NO_MEMORY; }
    memcpy(all, buf + first, at - first);                          /* every entry with the new one in place */
    memcpy(all + (at - first), ent, len);
    memcpy(all + (at - first) + len, buf + at, used - at);
    u8 *last = all;
    while (!(r16(last + 12) & IE_END)) last += r16(last + 8);
    u8 *m = NULL;                                                  /* the middle entry: never the first or the end */
    for (u8 *x = all + r16(all + 8); x < last; x += r16(x + 8)) { m = x; if ((u32)(x - all) >= (u32)(last - all) / 2) break; }
    int e = 0;
    if (!m) { e = VFS_E_DISK_CORRUPT; goto out; }
    int nonleaf = buf[36] & 1, msub = r16(m + 12) & IE_NODE;
    u64 newvcn;
    if ((e = ix_new_block(c, &newvcn))) goto out;
    /* smaller keys go to the new block, ending with m's subnode */
    ix_format_block(c, left, newvcn, nonleaf);
    ix_fill(left, all, m, msub, msub ? r64(m + r16(m + 8) - 8) : 0);
    if (r32(left + 28) > r32(left + 32)) { e = VFS_E_DISK_CORRUPT; goto out; }
    /* the rest stays here */
    u8 *rstart = m + r16(m + 8);
    u32 rlen = (u32)(all + tot - rstart);
    memset(buf + first, 0, used - first);
    memcpy(buf + first, rstart, rlen);
    w32(h + 4, first - 24 + rlen);
    /* m goes up, pointing at the new block */
    u32 klen = r16(m + 10), mlen = al8(16 + klen) + 8;
    u8 up[1024];
    if (mlen > sizeof up) { e = VFS_E_DISK_CORRUPT; goto out; }
    memset(up, 0, mlen);
    memcpy(up, m, 16 + klen);
    w16(up + 8, (u16)mlen); w16(up + 12, IE_NODE);
    w64(up + mlen - 8, newvcn);
    /* order: the new block, the directory record (index allocation and
     * bitmap), the parent naming it, then this block */
    if ((e = ix_write_block(c, newvcn, left, BC_DIR))) goto out;
    if (l - 1 > 0 && (e = rec_write(v, c->dir, c->drec, BC_DIR))) goto out;
    if ((e = ix_insert_at(c, l - 1, up, mlen))) goto out;
    e = ix_write_block(c, myvcn, buf, BC_DIR);
out:
    sg_free(all); sg_free(left);
    return e;
}

/* Put an entry at the path's position on level l: in place, by splitting, or by promoting the root. */
static int ix_insert_at(ictx *c, int l, const u8 *ent, u32 len)
{
    if (ix_room(c, l) >= len) {
        int e = ix_put(c, l, c->p[l].eoff, ent, len);
        if (!e) e = ix_write_level(c, l, BC_DIR);
        return e;
    }
    if (!wfull(c->v)) return VFS_E_NOT_SUPPORTED;
    if (l == 0) {
        int e = ix_promote_root(c);                                /* the old root's entries are now level 1 */
        return e ? e : ix_insert_at(c, 1, ent, len);
    }
    return ix_split(c, l, ent, len);
}

static u32 make_entry(u8 *ent, u64 ref, const u8 *key, u32 klen)
{
    u32 len = al8(16 + klen);
    memset(ent, 0, len);
    w64(ent, ref); w16(ent + 8, (u16)len); w16(ent + 10, (u16)klen);
    memcpy(ent + 16, key, klen);
    return len;
}

/* Add key (a $FILE_NAME value) for record ref to directory dir. dry: only check that it can be done. */
static int ix_add(ntvol *v, u64 dir, const u8 *key, u32 klen, u64 ref, int dry)
{
    ictx c;
    int e = ix_open(v, dir, &c), found;
    if (!e && ix_large(&c) && !wfull(v)) e = VFS_E_NOT_SUPPORTED;
    if (!e) e = ix_find(&c, key, &found);
    if (!e && found) e = VFS_E_FILE_EXISTS;
    u8 ent[1024];
    u32 len = make_entry(ent, ref, key, klen);
    if (!e && dry && !wfull(v) && ix_room(&c, c.depth - 1) < len) e = VFS_E_NOT_SUPPORTED;
    if (!e && !dry) e = ix_insert_at(&c, c.depth - 1, ent, len);
    ix_close(&c);
    return e;
}

/* Entries of a node: the first, the last before the end entry, and how many. */
static u32 ix_count(u8 *h, u8 **first, u8 **last)
{
    u32 n = 0;
    u8 *x = h + r32(h);
    *first = x; *last = NULL;
    while (!(r16(x + 12) & IE_END)) { *last = x; x += r16(x + 8); n++; }
    return n;
}
static u8 *ix_end_entry(u8 *h) { u8 *x = h + r32(h); while (!(r16(x + 12) & IE_END)) x += r16(x + 8); return x; }

/* Mark INDX block vcn free in the directory's $I30 bitmap (in drec, not written here). */
static void ix_free_block(ictx *c, u64 vcn)
{
    u8 *bm = find_attr(c->v, c->drec, 0xB0, "$I30");
    if (!bm || bm[8]) return;
    u32 bl; u8 *bv = resident(bm, &bl);
    u64 b = vcn * c->vcn_size / c->v->idx_size;
    if (b / 8 < bl) bv[b / 8] &= (u8)~(1 << (b % 8));
}

/* The only entry of leaf level l (at its eoff) must go and the leaf would be
 * empty: borrow an entry from a sibling leaf through the parent (rotation),
 * or merge with a sibling leaf that has one entry (the parent loses the
 * separator; it must keep one unless it is the root). */
static int ix_rm_alone(ictx *c, int l, int dry)
{
    int pl = l - 1, sl = l + 1;
    if (pl < 0 || sl >= MAXDEPTH) return VFS_E_NOT_SUPPORTED;
    u8 *P = ix_base(c, pl), *ph = ix_hdr(c, pl), *S = P + c->p[pl].eoff;
    if (!(r16(S + 12) & IE_NODE) || r64(S + r16(S + 8) - 8) != c->p[l].vcn) return VFS_E_DISK_CORRUPT;
    u8 *prev = NULL, *f0, *l0;
    for (u8 *x = ph + r32(ph); x < S; x += r16(x + 8)) prev = x;
    u8 *next = (r16(S + 12) & IE_END) ? NULL : S + r16(S + 8);
    u32 preal = ix_count(ph, &f0, &l0);
    for (int side = 0; side < 2; side++) {
        u8 *sep = side == 0 ? S : prev, *sibent = side == 0 ? next : prev;
        if (!sep || !sibent || !(r16(sibent + 12) & IE_NODE) || (r16(sep + 12) & IE_END)) continue;
        u64 svcn = r64(sibent + r16(sibent + 8) - 8);
        int e = ix_level(c, sl, svcn);
        if (e) return e;
        u8 *B = c->p[sl].buf, *bh = B + 24, *first, *last;
        if (B[36] & 1) continue;                                   /* the sibling is not a leaf */
        u32 n = ix_count(bh, &first, &last);
        u32 seplen = r16(sep + 8), sepoff = (u32)(sep - P), sklen = r16(sep + 10);
        u8 down[1024], up[1024];
        if (sklen + 16 > sizeof down) return VFS_E_DISK_CORRUPT;
        u32 dlen = make_entry(down, r64(sep), sep + 16, sklen);    /* the separator, as a leaf entry */
        if (n >= 2) {                                              /* rotation */
            u8 *mv = side == 0 ? first : last;
            u32 klen = r16(mv + 10), uplen = al8(16 + klen) + 8, mvoff = (u32)(mv - B);
            if (uplen > sizeof up) return VFS_E_DISK_CORRUPT;
            if (uplen > seplen && ix_room(c, pl) < uplen - seplen) continue;
            if (dry) return 0;
            memset(up, 0, uplen);
            memcpy(up, mv, 16 + klen);
            w16(up + 8, (u16)uplen); w16(up + 12, IE_NODE);
            w64(up + uplen - 8, r64(sep + seplen - 8));
            u32 lfirst = 24 + r32(c->p[l].buf + 24);
            ix_cut(c, l, c->p[l].eoff);
            if ((e = ix_put(c, l, lfirst, down, dlen))) return e;
            ix_cut(c, pl, sepoff);
            if ((e = ix_put(c, pl, sepoff, up, uplen))) return e;
            ix_cut(c, sl, mvoff);
            if ((e = ix_write_level(c, l, BC_DIR)) || (e = ix_write_level(c, pl, BC_DIR))) return e;
            return ix_write_level(c, sl, BC_DIR);
        }
        if (n == 1) {                                              /* merge with the sibling */
            if (pl > 0 && preal <= 1) continue;                    /* the parent would have no key left */
            if (dry) return 0;
            u64 lvcn = c->p[l].vcn;
            if (side == 0) {                                       /* sibling := [separator, its entry] */
                if ((e = ix_put(c, sl, (u32)(first - B), down, dlen))) return e;
                if ((e = ix_write_level(c, sl, BC_DIR))) return e;
                ix_cut(c, pl, sepoff);
            } else {                                               /* sibling := [its entry, separator]; S points at it */
                u8 *end = ix_end_entry(bh);
                if ((e = ix_put(c, sl, (u32)(end - B), down, dlen))) return e;
                if ((e = ix_write_level(c, sl, BC_DIR))) return e;
                u32 soff = (u32)(S - P) - seplen;
                ix_cut(c, pl, sepoff);
                u8 *s2 = ix_base(c, pl) + soff;
                w64(s2 + r16(s2 + 8) - 8, svcn);
            }
            ix_free_block(c, lvcn);                                /* the emptied leaf is no longer used */
            if ((e = ix_write_level(c, pl, BC_DIR))) return e;
            return pl ? rec_write(c->v, c->dir, c->drec, BC_DIR) : 0;
        }
    }
    return VFS_E_NOT_SUPPORTED;
}

/* ---- rebuilding a whole index (the fallback for deletions) ---- */
typedef struct { u8 *buf; u32 len, cap, n; u32 *off; u32 offcap; u64 *vcns; u32 nv, vcap; } elist;

static int el_add(elist *l, const u8 *e, u32 len)
{
    if (l->len + len > l->cap) {
        u32 cap = (l->cap ? l->cap * 2 : 65536) + len;
        u8 *b = sg_malloc(cap);
        if (!b) return VFS_E_NO_MEMORY;
        if (l->len) memcpy(b, l->buf, l->len);
        sg_free(l->buf); l->buf = b; l->cap = cap;
    }
    if (l->n == l->offcap) {
        u32 cap = l->offcap ? l->offcap * 2 : 256;
        u32 *o = sg_malloc(cap * sizeof *o);
        if (!o) return VFS_E_NO_MEMORY;
        if (l->n) memcpy(o, l->off, l->n * sizeof *o);
        sg_free(l->off); l->off = o; l->offcap = cap;
    }
    memcpy(l->buf + l->len, e, len);
    l->off[l->n++] = l->len;
    l->len += len;
    return 0;
}
static void el_free(elist *l) { sg_free(l->buf); sg_free(l->off); sg_free(l->vcns); }

/* In-order walk below an index header: every entry as a leaf entry, but skip; blocks seen into l->vcns. */
static int ix_collect(ictx *c, u8 *h, int depth, const u8 *skip, u64 skipref, elist *l)
{
    if (depth >= MAXDEPTH) return VFS_E_DISK_CORRUPT;
    for (u8 *x = h + r32(h); ; x += r16(x + 8)) {
        u16 fl = r16(x + 12);
        if (fl & IE_NODE) {
            u64 vcn = r64(x + r16(x + 8) - 8);
            u8 *blk = sg_malloc(c->v->idx_size);
            int e = blk ? ix_read_block(c, vcn, blk) : VFS_E_NO_MEMORY;
            if (!e && l->nv == l->vcap) {
                u32 cap = l->vcap ? l->vcap * 2 : 64;
                u64 *vv = sg_malloc(cap * sizeof *vv);
                if (!vv) e = VFS_E_NO_MEMORY;
                else { if (l->nv) memcpy(vv, l->vcns, l->nv * sizeof *vv); sg_free(l->vcns); l->vcns = vv; l->vcap = cap; }
            }
            if (!e) { l->vcns[l->nv++] = vcn; e = ix_collect(c, blk + 24, depth + 1, skip, skipref, l); }
            sg_free(blk);
            if (e) return e;
        }
        if (fl & IE_END) return 0;
        if (!fn_cmp(c->v, skip, x + 16) && REF(r64(x)) == REF(skipref)) continue;
        u8 ent[1024];
        u32 kl = r16(x + 10);
        if (kl + 16 > sizeof ent) return VFS_E_DISK_CORRUPT;
        int e = el_add(l, ent, make_entry(ent, r64(x), x + 16, kl));
        if (e) return e;
    }
}

/* Remove key/ref by rebuilding the index: everything fits in the root -> a
 * small index again ($INDEX_ALLOCATION and $BITMAP go); else packed new
 * blocks, a level at a time, until a level fits in the root. */
static int ix_rebuild(ictx *c, const u8 *skip, u64 skipref)
{
    ntvol *v = c->v;
    elist cur = { 0 }, up = { 0 };
    int e = ix_collect(c, ix_hdr(c, 0), 0, skip, skipref, &cur);
    u8 *ir = ix_root_attr(c), *blk = sg_malloc(v->idx_size);
    if (!e && !blk) e = VFS_E_NO_MEMORY;
    u32 voff = ir ? r16(ir + 20) : 0, oldalen = ir ? r32(ir + 4) : 0, used = r32(c->drec + 24);
    if (!e && !ir) e = VFS_E_DISK_CORRUPT;
    run_t *oldruns = NULL; int noldruns = 0;
    if (!e && used - oldalen + voff + 32 + cur.len + 16 <= v->rec_size) {
        /* small again: the root holds them all */
        u8 *ia = find_attr(v, c->drec, 0xA0, "$I30");
        if (ia && ia[8]) attr_runs(ia, &oldruns, &noldruns);
        u8 hdr16[16];
        memcpy(hdr16, resident(ir, NULL), 16);
        if ((e = attr_resize(v, c->drec, ir, voff + 32 + cur.len + 16))) goto out;
        ir = ix_root_attr(c);
        u8 *val = resident(ir, NULL), *h = val + 16;
        w32(ir + 16, 32 + cur.len + 16);
        memcpy(val, hdr16, 16);
        memset(h, 0, 16 + cur.len + 16);
        w32(h, 16); w32(h + 4, 16 + cur.len + 16); w32(h + 8, 16 + cur.len + 16);
        memcpy(h + 16, cur.buf, cur.len);
        w16(h + 16 + cur.len + 8, 16); w16(h + 16 + cur.len + 12, IE_END);
        u8 *a;
        if ((a = find_attr(v, c->drec, 0xA0, "$I30"))) attr_remove(v, c->drec, a);
        if ((a = find_attr(v, c->drec, 0xB0, "$I30"))) attr_remove(v, c->drec, a);
        if (!(e = rec_write(v, c->dir, c->drec, BC_DIR)) && oldruns) {
            free_runs(v, oldruns, noldruns, 0);
        }
        goto out;
    }
    /* packed blocks, bottom up, in new blocks (the old tree stays valid on the
     * disk until the root switches; then its blocks are freed) */
    elist oldv = { 0 };
    oldv.vcns = cur.vcns; oldv.nv = cur.nv; cur.vcns = NULL; cur.nv = cur.vcap = 0;
    int nonleaf = 0;
    u64 last_child = 0;
    while (!e) {
        u32 eo = al8(0x28 + 2 * (v->idx_size / 512 + 1)) - 24;
        u32 avail = v->idx_size - 24 - eo - 24, target = avail * 7 / 8;
        u32 i = 0;
        up.len = up.n = 0;
        while (i < cur.n && !e) {
            u32 start = i, size = 0;
            while (i < cur.n) {
                u32 len = (i + 1 < cur.n ? cur.off[i + 1] : cur.len) - cur.off[i];
                if (size + len > target && i > start) break;
                size += len; i++;
            }
            if (i == cur.n - 1) {                                  /* a separator needs something after it */
                if (i - start >= 2) i--;
                else i = cur.n;
            }
            u64 vcn;
            if ((e = ix_new_block(c, &vcn))) break;
            ix_format_block(c, blk, vcn, nonleaf);
            u8 *sep = i < cur.n ? cur.buf + cur.off[i] : NULL;
            u64 sub = nonleaf ? (sep ? r64(sep + r16(sep + 8) - 8) : last_child) : 0;
            ix_fill(blk, cur.buf + cur.off[start], sep ? sep : cur.buf + cur.len, nonleaf, sub);
            if (r32(blk + 28) > r32(blk + 32)) { e = VFS_E_DISK_CORRUPT; break; }
            if ((e = ix_write_block(c, vcn, blk, BC_DIR))) break;
            if (sep) {                                             /* it goes up, pointing at this block */
                u8 ent[1024];
                u32 kl = r16(sep + 10), len = al8(16 + kl) + 8;
                memset(ent, 0, len);
                memcpy(ent, sep, 16 + kl);
                w16(ent + 8, (u16)len); w16(ent + 12, IE_NODE);
                w64(ent + len - 8, vcn);
                if ((e = el_add(&up, ent, len))) break;
                i++;
            } else last_child = vcn;
        }
        if (e) break;
        elist t = cur; cur = up; up = t;                           /* the separators are the next level */
        nonleaf = 1;
        ir = ix_root_attr(c);
        if (r32(c->drec + 24) - r32(ir + 4) + voff + 32 + cur.len + 24 <= v->rec_size) break;
    }
    if (!e) {
        for (u32 k = 0; k < oldv.nv; k++) ix_free_block(c, oldv.vcns[k]);
        u8 hdr16[16];
        ir = ix_root_attr(c);
        memcpy(hdr16, resident(ir, NULL), 16);
        if (!(e = attr_resize(v, c->drec, ir, voff + 32 + cur.len + 24))) {
            ir = ix_root_attr(c);
            u8 *val = resident(ir, NULL), *h = val + 16, *end;
            w32(ir + 16, 32 + cur.len + 24);
            memcpy(val, hdr16, 16);
            memset(h, 0, 16 + cur.len + 24);
            w32(h, 16); w32(h + 4, 16 + cur.len + 24); w32(h + 8, 16 + cur.len + 24); h[12] = 1;
            memcpy(h + 16, cur.buf, cur.len);
            end = h + 16 + cur.len;
            w16(end + 8, 24); w16(end + 12, IE_END | IE_NODE); w64(end + 16, last_child);
            e = rec_write(v, c->dir, c->drec, BC_DIR);
        }
    }
    el_free(&oldv);
out:
    sg_free(oldruns); sg_free(blk);
    el_free(&cur); el_free(&up);
    return e;
}

/* Remove the entry for key/ref from directory dir. dry: only check that it can be done. */
static int ix_del(ntvol *v, u64 dir, const u8 *key, u64 ref, int dry)
{
    ictx c;
    int e = ix_open(v, dir, &c), found = 0;
    if (!e && ix_large(&c) && !wfull(v)) e = VFS_E_NOT_SUPPORTED;
    if (!e) e = ix_find(&c, key, &found);
    if (!e && !found) e = VFS_E_FILE_NOT_FOUND;
    int l = c.depth - 1;
    u8 *ent = e ? NULL : ix_base(&c, l) + c.p[l].eoff;
    if (!e && REF(r64(ent)) != REF(ref)) e = VFS_E_DISK_CORRUPT;
    if (!e && !(r16(ent + 12) & IE_NODE)) {                         /* in a leaf */
        u8 *h = ix_hdr(&c, l);
        int alone = h + r32(h) == ent && (r16(ent + r16(ent + 8) + 12) & IE_END);
        if (alone && l > 0) e = ix_rm_alone(&c, l, dry);           /* the leaf would be empty */
        else if (!dry) { ix_cut(&c, l, c.p[l].eoff); e = ix_write_level(&c, l, BC_DIR); }
        if (e == VFS_E_NOT_SUPPORTED && wfull(v)) e = dry ? 0 : ix_rebuild(&c, key, ref);
    } else if (!e) {
        /* inner node: the predecessor (rightmost of the left subtree) or the
         * successor (leftmost of the right subtree) takes its place - from a
         * leaf that keeps an entry */
        e = VFS_E_NOT_SUPPORTED;
        for (int side = 0; side < 2 && e == VFS_E_NOT_SUPPORTED; side++) {
            u8 *from = side == 0 ? ent : ent + r16(ent + 8);       /* whose subnode we go down into */
            if (!(r16(from + 12) & IE_NODE)) continue;
            int d = l + 1, r = ix_level(&c, d, r64(from + r16(from + 8) - 8));
            u8 *pick = NULL, *h = NULL;
            while (!r) {
                u8 *first, *last;
                h = c.p[d].buf + 24;
                u32 n = ix_count(h, &first, &last);
                u8 *down = side == 0 ? ix_end_entry(h) : first;
                if (r16(down + 12) & IE_NODE) {
                    if (d + 1 >= MAXDEPTH) { r = VFS_E_DISK_CORRUPT; break; }
                    r = ix_level(&c, d + 1, r64(down + r16(down + 8) - 8));
                    d++;
                    continue;
                }
                pick = n >= 2 ? (side == 0 ? last : first) : NULL;
                break;
            }
            if (r) { e = r; break; }
            if (!pick) continue;
            u32 klen = r16(pick + 10), nlen = al8(16 + klen) + 8, olen = r16(ent + 8);
            u8 up[1024];
            if (nlen > sizeof up) { e = VFS_E_DISK_CORRUPT; break; }
            if (nlen > olen && ix_room(&c, l) < nlen - olen) continue;
            e = 0;
            if (dry) break;
            memset(up, 0, nlen);
            memcpy(up, pick, 16 + klen);
            w16(up + 8, (u16)nlen); w16(up + 12, IE_NODE);
            w64(up + nlen - 8, r64(ent + olen - 8));
            u32 poff = (u32)(pick - c.p[d].buf);
            ix_cut(&c, l, c.p[l].eoff);
            if ((e = ix_put(&c, l, c.p[l].eoff, up, nlen)) || (e = ix_write_level(&c, l, BC_DIR))) break;
            ix_cut(&c, d, poff);
            e = ix_write_level(&c, d, BC_DIR);
        }
        if (e == VFS_E_NOT_SUPPORTED && wfull(v)) e = dry ? 0 : ix_rebuild(&c, key, ref);
    }
    ix_close(&c);
    return e;
}

/* Refresh the copy of times, sizes and attributes in an index entry (in place). */
static int ix_update_dup(ntvol *v, u64 dir, const u8 *key, u64 ref, const u8 *dup52)
{
    ictx c;
    int e = ix_open(v, dir, &c), found = 0;
    if (!e) e = ix_find(&c, key, &found);
    if (!e && found) {
        int l = c.depth - 1;
        u8 *ent = ix_base(&c, l) + c.p[l].eoff;
        if (REF(r64(ent)) == REF(ref) && memcmp(ent + 16 + 8, dup52, 52)) {
            memcpy(ent + 16 + 8, dup52, 52);
            e = ix_write_level(&c, l, BC_DIR);
        }
    }
    ix_close(&c);
    return e;
}

/* ---- the file's own record -------------------------------------------------------------- */
static u64 rec_ref(const u8 *rec, u64 no) { return no | (u64)r16(rec + 16) << 48; }

/* Is this a record we may change? */
static int rec_ok(ntvol *v, u8 *rec, u64 no)
{
    if (no < 24) return VFS_E_ACCESS_DENIED;
    if (!(r16(rec + 22) & 1) || r64(rec + 32)) return VFS_E_DISK_CORRUPT;
    if (find_attr(v, rec, 0x20, NULL)) return VFS_E_NOT_SUPPORTED;                /* $ATTRIBUTE_LIST */
    u8 *si = find_attr(v, rec, 0x10, NULL);
    if (!si || si[8] || r32(si + 16) < 48) return VFS_E_DISK_CORRUPT;
    if (r32(resident(si, NULL) + 32) & 0x4E00) return VFS_E_NOT_SUPPORTED;       /* sparse, reparse, compressed, encrypted */
    return 0;
}

/* Times in $STANDARD_INFORMATION: bit 1 creation, 2 modification, 4 MFT change, 8 access. */
static void si_touch(ntvol *v, u8 *rec, int which, u64 t)
{
    u8 *s = resident(find_attr(v, rec, 0x10, NULL), NULL);
    if (which & 1) w64(s, t);
    if (which & 2) w64(s + 8, t);
    if (which & 4) w64(s + 16, t);
    if (which & 8) w64(s + 24, t);
}

/* The index copies of this file's times, sizes and attributes follow the record. */
static void refresh_dups(ntvol *v, u8 *rec, u64 no)
{
    u8 *s = resident(find_attr(v, rec, 0x10, NULL), NULL);
    u8 *d = find_attr(v, rec, 0x80, NULL);
    u8 dup[52];
    memset(dup, 0, sizeof dup);
    memcpy(dup, s, 32);                                            /* creation, modification, MFT change, access */
    if (d) {
        u64 size = d[8] ? r64(d + 48) : r32(d + 16), alloc = d[8] ? r64(d + 40) : al8(r32(d + 16));
        w64(dup + 32, alloc); w64(dup + 40, size);
    }
    w32(dup + 48, (r32(s + 32) & 0x0000FFFF) | ((r16(rec + 22) & 2) ? 0x10000000 : 0));
    u8 key[600];
    for (u8 *fn = next_attr(v, rec, NULL, 0x30); fn; fn = next_attr(v, rec, fn, 0x30)) {
        u32 kl; u8 *k = resident(fn, &kl);
        if (kl > sizeof key) continue;
        memcpy(key, k, kl);
        ix_update_dup(v, REF(r64(k)), key, rec_ref(rec, no), dup);
    }
}

/* ---- file data ------------------------------------------------------------------------------ */
/* Turn a resident $DATA into a non-resident one with room for `need` bytes. */
static int to_nonresident(ntvol *v, u8 *rec, u8 *a, u64 need)
{
    u32 vlen; u8 *val = resident(a, &vlen);
    u8 *copy = sg_malloc(vlen + 1);
    if (!copy) return VFS_E_NO_MEMORY;
    memcpy(copy, val, vlen);
    run_t *r = NULL; int n = 0;
    u64 bytes = need > vlen ? need : vlen, clusters = (bytes + v->csize - 1) / v->csize;
    int e = runs_grow(v, &r, &n, clusters ? clusters : 1, v->data_hint);
    if (!e && vlen) e = io_runs(v, r, n, 0, vlen, copy, 1, BC_DATA);
    u8 enc[1024];
    int el = e ? 0 : encode_runs(r, n, enc, (int)sizeof enc);
    if (!e && el < 0) e = VFS_E_DISK_FULL;
    u32 aoff = (u32)(a - rec);
    if (!e) e = attr_resize(v, rec, a, al8(0x40 + (u32)el));
    if (e) { if (r) free_runs(v, r, n, 0); sg_free(r); sg_free(copy); return e; }
    a = rec + aoff;
    u16 inst = r16(a + 14), flags = r16(a + 12);
    memset(a + 8, 0, r32(a + 4) - 8);
    a[8] = 1;
    w16(a + 10, 0x40); w16(a + 12, flags); w16(a + 14, inst);
    w16(a + 32, 0x40);
    u64 cl = r[n - 1].vcn + r[n - 1].len;
    w64(a + 24, cl - 1); w64(a + 40, cl * v->csize); w64(a + 48, vlen); w64(a + 56, vlen);
    memcpy(a + 0x40, enc, (size_t)el);
    v->data_hint = r[n - 1].lcn + r[n - 1].len;
    sg_free(r); sg_free(copy);
    return 0;
}

/* Load a file's record for a data change: its $DATA (made if missing). */
static int data_begin(ntvol *v, fs_node *n, u8 *rec, u8 **pa)
{
    int e = begin(v);
    if (!e) e = rec_read(v, n->id[0], rec);
    if (!e) e = rec_ok(v, rec, n->id[0]);
    if (e) return e;
    if (r16(rec + 22) & 2) return VFS_E_ACCESS_DENIED;
    u8 *a = find_attr(v, rec, 0x80, NULL);
    if (!a) {                                                      /* no $DATA at all: an empty resident one */
        if (!(a = attr_insert(v, rec, 0x80, NULL, 0x18, 24))) return VFS_E_DISK_FULL;
        w16(a + 20, 0x18);
    }
    if (r16(a + 12)) return VFS_E_NOT_SUPPORTED;                   /* compressed / encrypted / sparse */
    if (a[8] && (r64(a + 16) || r16(a + 34))) return VFS_E_NOT_SUPPORTED;
    *pa = a;
    return 0;
}

/* Set the size of $DATA (zeros when it grows). */
static int data_resize(ntvol *v, u8 *rec, u8 *a, u64 size)
{
    if (!a[8]) {
        u32 vlen = r32(a + 16);
        if (size <= vlen || size <= v->rec_size / 2) {
            if (size == vlen) return 0;
            u32 aoff = (u32)(a - rec);
            if (!attr_resize(v, rec, a, al8(r16(a + 20) + (u32)size))) {
                a = rec + aoff;
                if (size > vlen) memset(a + r16(a + 20) + vlen, 0, (u32)size - vlen);
                w32(a + 16, (u32)size);
                return 0;
            }
        }
        int e = to_nonresident(v, rec, a, size);
        if (e) return e;
        a = find_attr(v, rec, 0x80, NULL);
    }
    u64 alloc = r64(a + 40), init = r64(a + 56);
    if (size > alloc) {
        run_t *r; int n;
        int e = attr_runs(a, &r, &n);
        if (e) return e;
        u64 have = alloc / v->csize;
        if ((e = runs_grow(v, &r, &n, (size + v->csize - 1) / v->csize, v->data_hint))) { sg_free(r); return e; }
        if ((e = attr_set_runs(v, rec, a, r, n))) { free_runs(v, r, n, have); sg_free(r); return e; }
        a = find_attr(v, rec, 0x80, NULL);
        v->data_hint = r[n - 1].lcn + r[n - 1].len;
        sg_free(r);
    }
    w64(a + 48, size);
    if (init > size) w64(a + 56, size);
    return 0;
}

/* Clusters past the (shrunk) size: cut them from the run list; *freed / *from to free them later. */
static int data_trim(ntvol *v, u8 *rec, run_t **freed, int *nfreed, u64 *from)
{
    *freed = NULL; *nfreed = 0;
    u8 *a = find_attr(v, rec, 0x80, NULL);
    if (!a || !a[8]) return 0;
    u64 keep = (r64(a + 48) + v->csize - 1) / v->csize, alloc = r64(a + 40) / v->csize;
    if (keep >= alloc) return 0;
    run_t *r; int n;
    int e = attr_runs(a, &r, &n);
    if (e) return e;
    run_t *kept = sg_malloc((n + 1) * sizeof *kept);
    if (!kept) { sg_free(r); return VFS_E_NO_MEMORY; }
    int m = 0;
    for (int i = 0; i < n && r[i].vcn < keep; i++) {
        kept[m] = r[i];
        if (kept[m].vcn + kept[m].len > keep) kept[m].len = keep - kept[m].vcn;
        m++;
    }
    e = attr_set_runs(v, rec, a, kept, m);
    sg_free(kept);
    if (e) { sg_free(r); return e; }
    *freed = r; *nfreed = n; *from = keep;
    return 0;
}

static int do_write(void *vol, fs_node *n, u64 off, const void *buf, u32 len, u32 *done)
{
    ntvol *v = vol;
    *done = 0;
    u8 *rec = sg_malloc(v->rec_size), *a;
    if (!rec) return VFS_E_NO_MEMORY;
    int e = data_begin(v, n, rec, &a);
    u64 oldsize = 0;
    if (!e) {
        oldsize = a[8] ? r64(a + 48) : r32(a + 16);
        if (off + len > oldsize) e = data_resize(v, rec, a, off + len);
    }
    if (!e) {
        a = find_attr(v, rec, 0x80, NULL);
        if (!a[8]) memcpy(resident(a, NULL) + off, buf, len);
        else {
            u64 init = r64(a + 56);
            run_t *r; int nr;
            e = attr_runs(a, &r, &nr);
            for (u64 z = init; !e && z < off; ) {                  /* the gap up to here reads as zeros: make it so */
                u32 k = off - z > 0x10000000 ? 0x10000000 : (u32)(off - z);
                e = io_runs(v, r, nr, z, k, NULL, 1, BC_DATA);
                z += k;
            }
            if (!e) e = io_runs(v, r, nr, off, len, (void *)buf, 1, BC_DATA);
            if (!e && off + len > init) w64(a + 56, off + len);
            if (!e) sg_free(r);
        }
    }
    if (!e) {
        si_touch(v, rec, 2 | 4, sg_now_filetime());
        u8 *s = resident(find_attr(v, rec, 0x10, NULL), NULL);
        w32(s + 32, r32(s + 32) | VFS_ATTR_ARCHIVE);
        e = rec_write(v, n->id[0], rec, BC_DIR);
    }
    if (!e) {
        *done = len;
        if (off + len > oldsize) refresh_dups(v, rec, n->id[0]);
        node_from_record(v, n->id[0], n);
    }
    sg_free(rec);
    return e;
}

static int do_truncate(void *vol, fs_node *n, u64 size)
{
    ntvol *v = vol;
    u8 *rec = sg_malloc(v->rec_size), *a;
    if (!rec) return VFS_E_NO_MEMORY;
    int e = data_begin(v, n, rec, &a);
    run_t *freed = NULL; int nfreed = 0; u64 from = 0;
    if (!e) e = data_resize(v, rec, a, size);
    if (!e) e = data_trim(v, rec, &freed, &nfreed, &from);
    if (!e) {
        si_touch(v, rec, 2 | 4, sg_now_filetime());
        e = rec_write(v, n->id[0], rec, BC_DIR);
    }
    if (!e && freed) free_runs(v, freed, nfreed, from);
    sg_free(freed);
    if (!e) { refresh_dups(v, rec, n->id[0]); node_from_record(v, n->id[0], n); }
    sg_free(rec);
    return e;
}

/* ---- names ---------------------------------------------------------------------------------- */
static int valid_name(const char *name)
{
    if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) return 0;
    for (const char *p = name; *p; p++) if ((u8)*p < 0x20 || sg_strchr("\"*/:<>?\\|", *p)) return 0;
    return 1;
}

/* A $FILE_NAME value (Win32 namespace). */
static u32 make_fn(u8 *k, u64 parent_ref, const wchar *w, int wl, u64 t, u32 flags, u64 alloc, u64 size)
{
    u32 len = 66 + 2 * (u32)wl;
    memset(k, 0, len);
    w64(k, parent_ref);
    w64(k + 8, t); w64(k + 16, t); w64(k + 24, t); w64(k + 32, t);
    w64(k + 40, alloc); w64(k + 48, size);
    w32(k + 56, flags);
    k[64] = (u8)wl; k[65] = 1;
    for (int i = 0; i < wl; i++) w16(k + 66 + 2 * i, w[i]);
    return len;
}

/* The directory's own reference (record | sequence) and its security id. */
static int dir_info(ntvol *v, u64 dir, u64 *ref, u32 *secid)
{
    u8 *rec = sg_malloc(v->rec_size);
    int e = rec ? rec_read(v, dir, rec) : VFS_E_NO_MEMORY;
    if (!e && (!(r16(rec + 22) & 1) || !(r16(rec + 22) & 2))) e = VFS_E_PATH_NOT_FOUND;
    if (!e) {
        *ref = rec_ref(rec, dir);
        u8 *si = find_attr(v, rec, 0x10, NULL);
        *secid = si && !si[8] && r32(si + 16) >= 72 ? r32(resident(si, NULL) + 52) : 0;
    }
    sg_free(rec);
    return e;
}

static int do_create(void *vol, const fs_node *dir, const char *name, u32 attr, fs_node *out)
{
    ntvol *v = vol;
    if (!valid_name(name)) return VFS_E_INVALID_NAME;
    wchar w[260];
    int wl = utf8_to_utf16z(name, w, 255);
    if (wl <= 0) return wl < 0 ? VFS_E_FILENAME_TOO_LONG : VFS_E_INVALID_NAME;
    int isdir = !!(attr & VFS_ATTR_DIRECTORY);
    u64 pref; u32 secid;
    int e = begin(v);
    if (!e) e = dir_info(v, dir->id[0], &pref, &secid);
    if (e) return e;
    u64 now = sg_now_filetime();
    u32 fattr = isdir ? 0 : ((attr & 0x27) | VFS_ATTR_ARCHIVE);
    u8 key[600];
    u32 klen = make_fn(key, pref, w, wl, now, fattr | (isdir ? 0x10000000 : 0), 0, 0);
    if ((e = ix_add(v, dir->id[0], key, klen, 0, 1))) return e;    /* can it be done? */
    u64 no; u16 seq;
    if ((e = mft_alloc(v, &no, &seq))) return e;
    u8 *rec = sg_malloc(v->rec_size), *prec = sg_malloc(v->rec_size);
    if (!rec || !prec) { sg_free(rec); sg_free(prec); mft_free(v, no); return VFS_E_NO_MEMORY; }
    format_record(v, rec, no, seq);
    w16(rec + 18, 1);
    w16(rec + 22, (u16)(1 | (isdir ? 2 : 0)));
    u8 *si = attr_insert(v, rec, 0x10, NULL, 0x18, 24 + 72);
    w32(si + 16, 72); w16(si + 20, 0x18);
    u8 *s = si + 0x18;
    w64(s, now); w64(s + 8, now); w64(s + 16, now); w64(s + 24, now);
    w32(s + 32, fattr);
    w32(s + 52, secid);
    u8 *fn = attr_insert(v, rec, 0x30, NULL, 0x18, al8(24 + klen));
    w32(fn + 16, klen); w16(fn + 20, 0x18); fn[22] = 1;           /* indexed */
    memcpy(fn + 0x18, key, klen);
    if (isdir) {                                                   /* an empty $I30 root, like the parent's */
        u8 *pir = rec_read(v, dir->id[0], prec) ? NULL : find_attr(v, prec, 0x90, "$I30");
        u8 *ir = attr_insert(v, rec, 0x90, "$I30", 0x18, 0x20 + 48);
        w32(ir + 16, 48); w16(ir + 20, 0x20);
        u8 *val = ir + 0x20;
        if (pir && !pir[8]) memcpy(val, resident(pir, NULL), 16);
        else {
            w32(val, 0x30); w32(val + 4, 1); w32(val + 8, v->idx_size);
            val[12] = (u8)(v->idx_size >= v->csize ? v->idx_size / v->csize : v->idx_size / 512);
        }
        w32(val + 16, 16); w32(val + 20, 32); w32(val + 24, 32); val[28] = 0;
        w16(val + 32 + 8, 16); w16(val + 32 + 12, IE_END);
    } else {
        u8 *d = attr_insert(v, rec, 0x80, NULL, 0x18, 24);
        w16(d + 20, 0x18);
    }
    sg_free(prec);
    e = rec_write(v, no, rec, BC_META);                  /* on the disk before the index names it */
    if (!e) e = ix_add(v, dir->id[0], key, klen, rec_ref(rec, no), 0);
    if (e) {                                                       /* undo: the record is not used */
        w16(rec + 22, 0);
        rec_write(v, no, rec, BC_META);
        mft_free(v, no);
    }
    sg_free(rec);
    if (!e) e = node_from_record(v, no, out);
    return e;
}

/* Remove (or check that we can remove) every index entry naming this record. */
static int unlink_names(ntvol *v, u8 *rec, u64 no, int dry)
{
    u8 key[600];
    for (u8 *fn = next_attr(v, rec, NULL, 0x30); fn; fn = next_attr(v, rec, fn, 0x30)) {
        u32 kl; u8 *k = resident(fn, &kl);
        if (kl > sizeof key) return VFS_E_DISK_CORRUPT;
        memcpy(key, k, kl);
        int e = ix_del(v, REF(r64(k)), key, rec_ref(rec, no), dry);
        if (e) return e;
    }
    return 0;
}

static int do_remove(void *vol, fs_node *n)
{
    ntvol *v = vol;
    u8 *rec = sg_malloc(v->rec_size);
    if (!rec) return VFS_E_NO_MEMORY;
    int e = begin(v);
    if (!e) e = rec_read(v, n->id[0], rec);
    if (!e) e = rec_ok(v, rec, n->id[0]);
    if (!e) e = unlink_names(v, rec, n->id[0], 1);
    if (!e) e = unlink_names(v, rec, n->id[0], 0);
    if (!e) {
        for (u8 *a = next_attr(v, rec, NULL, 0); a; a = next_attr(v, rec, a, 0)) {
            if (!a[8]) continue;
            run_t *r; int nr;
            if (!attr_runs(a, &r, &nr)) { free_runs(v, r, nr, 0); sg_free(r); }
        }
        w16(rec + 22, 0);
        u16 seq = (u16)(r16(rec + 16) + 1);
        w16(rec + 16, seq ? seq : 1);
        e = rec_write(v, n->id[0], rec, BC_META);
        if (!e) e = mft_free(v, n->id[0]);
    }
    sg_free(rec);
    return e;
}

static int do_rename(void *vol, fs_node *n, const fs_node *newdir, const char *newname)
{
    ntvol *v = vol;
    if (!valid_name(newname)) return VFS_E_INVALID_NAME;
    wchar w[260];
    int wl = utf8_to_utf16z(newname, w, 255);
    if (wl <= 0) return wl < 0 ? VFS_E_FILENAME_TOO_LONG : VFS_E_INVALID_NAME;
    u8 *rec = sg_malloc(v->rec_size);
    if (!rec) return VFS_E_NO_MEMORY;
    u64 pref; u32 secid;
    int e = begin(v);
    if (!e) e = rec_read(v, n->id[0], rec);
    if (!e) e = rec_ok(v, rec, n->id[0]);
    if (!e) e = dir_info(v, newdir->id[0], &pref, &secid);
    int names = 0;
    u8 *fn0 = NULL;
    for (u8 *fn = e ? NULL : next_attr(v, rec, NULL, 0x30); fn; fn = next_attr(v, rec, fn, 0x30)) {
        if (resident(fn, NULL)[65] != 2) { names++; if (!fn0) fn0 = fn; }
    }
    if (!e && names != 1) e = VFS_E_NOT_SUPPORTED;                  /* hard links */
    u8 key[600];
    u32 klen = 0;
    if (!e) {
        u8 *old = resident(fn0, NULL);
        klen = make_fn(key, pref, w, wl, 0, r32(old + 56), r64(old + 40), r64(old + 48));
        memcpy(key + 8, old + 8, 32);
        e = unlink_names(v, rec, n->id[0], 1);
        if (!e) e = ix_add(v, newdir->id[0], key, klen, 0, 1);
    }
    if (!e) e = unlink_names(v, rec, n->id[0], 0);
    if (!e) {
        u8 *fn;
        while ((fn = find_attr(v, rec, 0x30, NULL))) attr_remove(v, rec, fn);
        fn = attr_insert(v, rec, 0x30, NULL, 0x18, al8(24 + klen));
        if (!fn) e = VFS_E_DISK_FULL;
        else {
            w32(fn + 16, klen); w16(fn + 20, 0x18); fn[22] = 1;
            memcpy(fn + 0x18, key, klen);
            si_touch(v, rec, 4, sg_now_filetime());
            e = rec_write(v, n->id[0], rec, BC_META);
        }
    }
    if (!e) e = ix_add(v, newdir->id[0], key, klen, rec_ref(rec, n->id[0]), 0);
    sg_free(rec);
    return e;
}

static int do_update(void *vol, fs_node *n)
{
    ntvol *v = vol;
    u8 *rec = sg_malloc(v->rec_size);
    if (!rec) return VFS_E_NO_MEMORY;
    int e = begin(v);
    if (!e) e = rec_read(v, n->id[0], rec);
    if (!e) e = rec_ok(v, rec, n->id[0]);
    if (!e) {
        u8 *s = resident(find_attr(v, rec, 0x10, NULL), NULL);
        w32(s + 32, (r32(s + 32) & ~0x27u) | (n->attr & 0x27));
        if (n->ctime) w64(s, n->ctime);
        if (n->mtime) w64(s + 8, n->mtime);
        if (n->atime) w64(s + 24, n->atime);
        w64(s + 16, sg_now_filetime());
        e = rec_write(v, n->id[0], rec, BC_DIR);
    }
    if (!e) refresh_dups(v, rec, n->id[0]);
    sg_free(rec);
    return e;
}

/* What the VFS calls: the same, each as one operation. */
static int nt_write(void *vol, fs_node *n, u64 off, const void *buf, u32 len, u32 *done)
{
    ntvol *v = vol;
    *done = 0;
    /* A file cut in the middle of a cluster since the last commit: the bytes
     * behind the cut are the old file's until then. */
    for (int i = 0; i < v->ncut; i++) if (v->cut[i] == n->id[0]) { int e = commit(v); if (e) return e; break; }
    OPERATION(v, n, do_write(vol, n, off, buf, len, done));
}
static int truncate_op(void *vol, fs_node *n, u64 size) { OPERATION((ntvol *)vol, n, do_truncate(vol, n, size)); }
static int nt_truncate(void *vol, fs_node *n, u64 size)
{
    ntvol *v = vol;
    int cuts = size < n->size && size % v->csize, e = truncate_op(vol, n, size);
    if (!e && cuts) { if (v->ncut == 16) e = commit(v); else v->cut[v->ncut++] = n->id[0]; }
    return e;
}
static int nt_create(void *vol, const fs_node *dir, const char *name, u32 attr, fs_node *out) { OPERATION((ntvol *)vol, NULL, do_create(vol, dir, name, attr, out)); }
static int nt_remove(void *vol, fs_node *n) { OPERATION((ntvol *)vol, n, do_remove(vol, n)); }
static int nt_rename(void *vol, fs_node *n, const fs_node *newdir, const char *newname) { OPERATION((ntvol *)vol, n, do_rename(vol, n, newdir, newname)); }
static int nt_update(void *vol, fs_node *n) { OPERATION((ntvol *)vol, n, do_update(vol, n)); }

/* ---- the volume -------------------------------------------------------------------------------- */
static int nt_sync(void *vol)
{
    ntvol *v = vol;
    if (!v->dirty_set && (!v->jr.count || !v->writable)) return v->bm_runs && bc_flush(v->dev) ? VFS_E_IO : 0;
    int e = commit(v);
    if (!e && v->dirty_set) {                                      /* every change is in place: the volume is clean */
        if (!(e = set_volume_dirty(v, 0, NJ_FLAG)) && nj_commit(&v->jr)) {
            if (v->jr.failed) e = write_failed(v);
            else { set_volume_dirty(v, 1, NJ_FLAG); e = VFS_E_NO_MEMORY; }
        }
        if (!e) { v->dirty_set = 0; if (nj_wipe(&v->jr)) e = write_failed(v); }
    }
    return e;
}

static void nt_unmount(void *vol)
{
    ntvol *v = vol;
    nt_sync(v);
    nj_close(&v->jr);
    bc_drop(v->dev);
    sg_free(v->pend);
    sg_free(v->mft_runs); sg_free(v->bm_runs); sg_free(v->up);
    sg_free(v->rec); sg_free(v->rec2); sg_free(v->idx); sg_free(v->fixbuf); sg_free(v);
}

/* Find $LogFile and $Volume by the boot sector alone, and finish what a
 * power cut interrupted - before anything else is read: even $MFT's own
 * record may be half written. Fills v->why if the volume may not be written. */
static void journal_open(ntvol *v)
{
    u8 *rec = sg_malloc(v->rec_size), *a = NULL;
    run_t *r = NULL; int n = 0;
    u64 recs = v->mft_runs[0].len * v->csize / v->rec_size, at = v->mft_runs[0].lcn * v->csize + 3 * v->rec_size;
    if (rec && recs >= 4 && !rec_read(v, 2, rec)) a = find_attr(v, rec, 0x80, NULL);
    if (a && a[8] && !r64(a + 16) && !attr_runs(a, &r, &n)) {
        nj_run *lr = sg_malloc((n + 1) * sizeof *lr);
        for (int i = 0; lr && i < n; i++) lr[i] = (nj_run){ r[i].lcn, r[i].len };
        if (lr && nj_open(&v->jr, v->dev, v->serial, v->csize, lr, n, r64(a + 48), at, v->rec_size)) { nj_close(&v->jr); v->jr.dev = v->dev; }
    }
    sg_free(r); sg_free(rec);
    if (v->jr.state != NJ_OURS) return;
    u64 replays = nj_replays;
    int e = nj_recover(&v->jr, ntfs_write_mode != NTFS_WRITE_OFF);
    if (e == 1) strcpy(v->why, "read-only: Portals was interrupted, and the volume was changed by another system since (run chkdsk in Windows)");
    else if (e == 2) strcpy(v->why, "read-only: Portals was interrupted here; recovery needs writing (ntfs_write is off)");
    else if (e < 0) strcpy(v->why, "read-only: Portals was interrupted here, and recovery failed (disk error)");
    else {
        v->dirty_set = e == 0;
        /* now everything is consistent (the first MFT run and record 3 are where they were): the volume is clean again */
        if (e == 0 && nt_sync(v)) strcpy(v->why, "read-only: Portals was interrupted here, and recovery failed (disk error)");
        else if (e == 3 && nj_wipe(&v->jr)) strcpy(v->why, "read-only: Portals was interrupted here, and recovery failed (disk error)");
        else sg_log("[ntfs] %s: recovered after a power cut or crash (%s)\n", v->dev->name,
                    nj_replays != replays ? "the last changes were written again" : "nothing was half done");
    }
}

/* Is $LogFile clean (empty, or a restart area saying so)? */
static int logfile_clean(ntvol *v, char *why)
{
    if (v->jr.state == NJ_EMPTY || v->jr.state == NJ_OURS) return 1;
    fs_node lf;
    u8 *pg = sg_malloc(4096);
    u32 got = 0;
    int ok = 0;
    if (pg && !node_from_record(v, 2, &lf) && !nt_read(v, &lf, 0, pg, 4096, &got) && got == 4096) {
        int empty = 1;
        for (int i = 0; i < 4096 && empty; i++) if (pg[i] != 0xFF) empty = 0;
        if (empty) ok = 1;
        else if (!memcmp(pg, "RSTR", 4)) {
            u16 ra = r16(pg + 0x18);
            u32 psize = r32(pg + 0x10);
            if (psize >= 512 && psize <= 4096 && !fixup(pg, psize) && ra + 16u <= psize) {
                const u8 *a = pg + ra;
                if (r16(a + 0x0C) == 0xFFFF || (r16(a + 0x0E) & 2)) ok = 1;   /* no client in use, or "volume is clean" */
                else strcpy(why, "read-only: $LogFile is not clean (Windows did not shut down cleanly; no journal replay here)");
            } else strcpy(why, "read-only: the $LogFile restart page is damaged");
        } else if (!memcmp(pg, "CHKD", 4)) strcpy(why, "read-only: chkdsk marked $LogFile (run chkdsk in Windows)");
        else strcpy(why, "read-only: $LogFile is in an unknown state");
    } else strcpy(why, "read-only: cannot read $LogFile");
    sg_free(pg);
    return ok;
}

/* May this volume be written? Fills v->why if not. */
static void check_writable(ntvol *v)
{
    u8 *rec = sg_malloc(v->rec_size), *mir = sg_malloc(v->rec_size);
    if (!rec || !mir || v->why[0]) goto out;
    strcpy(v->why, "read-only");
    u8 *vi = !rec_read(v, 3, rec) ? find_attr(v, rec, 0x70, NULL) : NULL;
    if (!vi || vi[8] || r32(vi + 16) < 12) { strcpy(v->why, "read-only: no $VOLUME_INFORMATION"); goto out; }
    u8 *val = resident(vi, NULL);
    if (val[8] != 3) { strcpy(v->why, "read-only: the NTFS version is not 3.x"); goto out; }
    if (r16(val + 10) & 1) { strcpy(v->why, "read-only: the volume is marked dirty (run chkdsk in Windows)"); goto out; }
    if (rec_read(v, 0, rec) || find_attr(v, rec, 0x20, NULL)) { strcpy(v->why, "read-only: $MFT has an attribute list"); goto out; }
    u8 *mr = load_record(v, 1, v->rec2), *md = mr ? find_attr(v, mr, 0x80, NULL) : NULL;
    run_t *r; int n;
    if (!md || !md[8] || attr_runs(md, &r, &n)) { strcpy(v->why, "read-only: bad $MFTMirr"); goto out; }
    v->mirr_lcn = n ? r[0].lcn : 0;
    v->mirr_recs = (u32)(r64(md + 48) / v->rec_size);
    if (v->mirr_recs > 4) v->mirr_recs = 4;
    if (!n || r[0].len * v->csize < (u64)v->mirr_recs * v->rec_size) v->mirr_recs = 0;
    sg_free(r);
    if (v->mirr_recs < 4) { strcpy(v->why, "read-only: $MFTMirr is too small"); goto out; }
    for (u32 i = 0; i < v->mirr_recs; i++)
        if (rd(v, v->mirr_lcn * v->csize + i * v->rec_size, mir, v->rec_size) ||
            read_runs(v, v->mft_runs, v->mft_nruns, (u64)i * v->rec_size, v->rec_size, rec) || memcmp(rec, mir, v->rec_size)) {
            strcpy(v->why, "read-only: $MFTMirr differs from $MFT (run chkdsk)"); goto out;
        }
    if (!logfile_clean(v, v->why)) goto out;
    if (v->jr.state == NJ_NONE) { strcpy(v->why, "read-only: $LogFile is too small or unusable for our journal"); goto out; }
    fs_node root, node;
    vfs_info *info = sg_malloc(sizeof *info);
    u64 pos = 0;
    nt_root(v, &root);
    while (info && !nt_readdir(v, &root, &pos, info, &node)) {
        if (!fs_name_eq(info->name, "hiberfil.sys")) continue;
        u8 magic[4] = { 0, 0, 0, 0 };
        u32 got;
        if (!nt_read(v, &node, 0, magic, 4, &got) && got == 4 &&
            (magic[0] | 32) == 'h' && (magic[1] | 32) == 'i' && (magic[2] | 32) == 'b' && (magic[3] | 32) == 'r') {
            strcpy(v->why, "read-only: Windows is hibernated on it (hiberfil.sys; turn off fast startup)");
            sg_free(info);
            goto out;
        }
    }
    sg_free(info);
    u8 *br = load_record(v, 6, rec), *bd = br ? find_attr(v, br, 0x80, NULL) : NULL;
    if (!bd || !bd[8] || attr_runs(bd, &v->bm_runs, &v->bm_nruns) || r64(bd + 48) * 8 < v->total_clusters) { strcpy(v->why, "read-only: bad $Bitmap"); goto out; }
    fs_node upn;
    v->up = sg_malloc(65536 * 2);
    u32 got = 0;
    if (!v->up || node_from_record(v, 10, &upn) || upn.size < 131072 || nt_read(v, &upn, 0, v->up, 131072, &got) || got != 131072) {
        strcpy(v->why, "read-only: cannot read $UpCase"); goto out;
    }
    for (int i = 0; i < 65536; i++) v->up[i] = r16((u8 *)&v->up[i]);
    v->writable = 1;
out:
    sg_free(rec); sg_free(mir);
}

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
    v->mirr_lcn = r64(b + 56);
    sg_free(b);
    v->rec = sg_malloc(v->rec_size); v->rec2 = sg_malloc(v->rec_size); v->idx = sg_malloc(v->idx_size);
    v->fixbuf = sg_malloc(v->rec_size > v->idx_size ? v->rec_size : v->idx_size);
    v->idx_dir = v->free_clusters = ~0ull;
    if (v->bps != dev->sector_size || !spc || !v->rec || !v->rec2 || !v->idx || !v->fixbuf ||
        v->rec_size > 65536 || v->idx_size > 65536 || v->rec_size < 512 || v->idx_size < 512)
        goto fail;
    /* Bootstrap: records 0..3 ($MFT, $MFTMirr, $LogFile, $Volume) sit at mft_lcn;
     * $MFT's $DATA runs describe the whole MFT. */
    run_t boot_run = { 0, mft_lcn, (4 * v->rec_size + v->csize - 1) / v->csize };
    v->jr.dev = dev;
    v->mft_runs = &boot_run; v->mft_nruns = 1;
    v->mirr_recs = 4;                                              /* checked in check_writable */
    journal_open(v);
    u8 *rec = load_record(v, 0, v->rec), *data = rec ? find_attr(v, rec, 0x80, NULL) : NULL;
    v->mft_runs = NULL;
    if (!data || !data[8] || attr_runs(data, &v->mft_runs, &v->mft_nruns)) goto fail;
    if (!v->mft_nruns || v->mft_runs[0].len < boot_run.len) v->jr.state = NJ_NONE;
    u8 *vol_rec = load_record(v, 3, v->rec), *vn = vol_rec ? find_attr(v, vol_rec, 0x60, NULL) : NULL;
    if (vn && !vn[8]) { u32 l; u8 *s = resident(vn, &l); utf16_to_utf8z((const wchar *)s, (int)l / 2, v->label, sizeof v->label); }
    fs_node root;
    if (node_from_record(v, 5, &root) || !(root.attr & VFS_ATTR_DIRECTORY)) goto fail;
    v->mft_hint = mft_lcn;
    v->data_hint = mft_lcn + v->total_clusters / 8;
    check_writable(v);
    if (!v->writable) sg_log("[ntfs] %s: %s\n", dev->name, v->why);
    *out = v;
    return 0;
fail:
    nt_unmount(v);
    return VFS_E_NOT_SUPPORTED;
}

/* The security descriptor of a file: its security id ($STANDARD_INFORMATION) looked up in
 * $Secure's $SDS stream (entries: hash, id, offset, length, then the self-relative
 * descriptor; 16-byte aligned; every 256 KB block is followed by its mirror). */
static int nt_get_security(void *vol, const fs_node *n, u8 *buf, u32 max, u32 *len)
{
    ntvol *v = vol;
    u8 *rec = sg_malloc(v->rec_size);
    run_t *r = NULL; int nr = 0;
    if (!rec) return VFS_E_NO_MEMORY;
    int e = rec_read(v, n->id[0], rec);
    u32 secid = 0;
    if (!e) {
        u8 *si = find_attr(v, rec, 0x10, NULL);
        if (si && !si[8] && r32(si + 16) >= 72) secid = r32(resident(si, NULL) + 52);
        if (!secid) {                                              /* NTFS 1.2 style: a $SECURITY_DESCRIPTOR attribute */
            u8 *sa = find_attr(v, rec, 0x50, NULL);
            u32 sl;
            if (sa && !sa[8]) { u8 *val = resident(sa, &sl); if (sl <= max) { memcpy(buf, val, sl); *len = sl; sg_free(rec); return 0; } }
            e = VFS_E_NOT_SUPPORTED;
        }
    }
    if (!e) e = rec_read(v, 9, rec);
    u8 *a = e ? NULL : find_attr(v, rec, 0x80, "$SDS");
    if (!e && (!a || !a[8])) e = VFS_E_NOT_SUPPORTED;
    u64 size = 0;
    if (!e) { size = r64(a + 56); e = attr_runs(a, &r, &nr); }
    if (!e) {
        e = VFS_E_FILE_NOT_FOUND;
        u8 h[20];
        for (u64 off = 0; off + 20 <= size && off < (64u << 20); ) {
            if (read_runs(v, r, nr, off, 20, h)) { e = VFS_E_IO; break; }
            u32 elen = r32(h + 16);
            if (elen >= 20 && elen < 0x40000 && r64(h + 8) == off) {
                if (r32(h + 4) == secid) {
                    u32 sl = elen - 20;
                    if (sl > max) e = VFS_E_NO_MEMORY;
                    else { e = read_runs(v, r, nr, off + 20, sl, buf) ? VFS_E_IO : 0; *len = sl; }
                    break;
                }
                off += (elen + 15) & ~15ull;
            } else {                                               /* end of this block: skip its mirror */
                u64 blk = off / 0x40000 + 1;
                if (blk & 1) blk++;
                off = blk * 0x40000;
            }
        }
    }
    sg_free(r);
    sg_free(rec);
    return e;
}

const fs_type ntfs_fs = {
    "NTFS", nt_mount, nt_unmount, nt_volinfo, nt_root, nt_readdir, nt_read,
    nt_write, nt_truncate, nt_create, nt_remove, nt_rename, nt_update, nt_sync, nt_can_write, nt_get_security,
};
