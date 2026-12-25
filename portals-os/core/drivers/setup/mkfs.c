/*
 * mkfs.c - the formatters: NTFS 3.1 (4 KB clusters, 1 KB file records) for the
 * Portals partition, FAT32 for its EFI system partition.
 *
 * NTFS layout, in clusters:
 *     0         $Boot (2)
 *     2         the $MFT's own bitmap, large enough that it never has to move
 *     ...       $MFT, with room for a few thousand files at first
 *     ...       $LogFile (all FF: "nothing to replay", as after a clean format)
 *     ...       $AttrDef, $UpCase, $Secure:$SDS, $Bitmap, the root folder's index
 *     middle    $MFTMirr
 *     last sector: the copy of the boot sector
 * Files made later lie behind the first eighth of the volume (fs/ntfs.c), so the
 * $MFT can grow in one piece.
 *
 * The root folder has no security id: the kernel then applies its own rules per
 * folder (src/se.c, kept in the registry), the same as on the other file
 * systems, instead of one descriptor for everything. The metadata files have the
 * usual ones ($Secure ids 0x100, 0x101).
 */
#include "setup.h"

static void w16(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void w32(u8 *p, u32 v) { w16(p, v); w16(p + 2, v >> 16); }
static void w64(u8 *p, u64 v) { w32(p, (u32)v); w32(p + 4, (u32)(v >> 32)); }
static u32 r32(const u8 *p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

/* ---- a stretch of the disk, written in 64 KB pieces ------------------------------------ */
#define CHUNK 128u
static int fill(const sio *d, u64 lba, u64 n, int byte, u8 *tmp)
{
    memset(tmp, byte, CHUNK * 512);
    for (; n; ) { u32 k = n > CHUNK ? CHUNK : (u32)n; if (d->write(d->ctx, lba, k, tmp)) return -1; lba += k; n -= k; }
    return 0;
}
static int put(const sio *d, u64 lba, const u8 *p, u64 bytes)               /* bytes: a multiple of 512 */
{
    for (u64 n = bytes / 512; n; ) { u32 k = n > CHUNK ? CHUNK : (u32)n; if (d->write(d->ctx, lba, k, p)) return -1; lba += k; p += (u64)k * 512; n -= k; }
    return 0;
}

/* ==== NTFS ================================================================================== */
#define CS   4096u                      /* cluster */
#define SPC  8u
#define REC  1024u

typedef struct mk {
    const sio *d;
    u64 base, now, serial;
    u64 clusters;
    u64 bm_lcn, bm_cl, bm_alloc;        /* the $MFT's bitmap */
    u64 mft_lcn, mft_cl; u32 nrec;
    u64 log_lcn, log_cl, attr_lcn, up_lcn, sds_lcn, sds_cl, map_lcn, map_cl, root_lcn, mirr_lcn;
    u64 sds_size;
    u8 *rec, *tmp;
    u32 pos; u16 id;
} mk;

/* ---- a file record, attribute by attribute (types ascending) ---- */
static void rec_begin(mk *m, u32 no, u16 seq, u16 links, u16 flags)
{
    u8 *r = m->rec;
    memset(r, 0, REC);
    memcpy(r, "FILE", 4);
    w16(r + 4, 48); w16(r + 6, 3);                                        /* update sequence array: 1 + 2 sectors */
    w16(r + 16, seq); w16(r + 18, links); w16(r + 20, 56); w16(r + 22, flags);
    w32(r + 28, REC);
    w32(r + 44, no);
    m->pos = 56; m->id = 0;
}
static u8 *attr_head(mk *m, u32 type, const char *name, u32 hsize, int nonres)
{
    u8 *a = m->rec + m->pos;
    int nl = 0;
    while (name && name[nl]) nl++;
    w32(a, type);
    a[8] = (u8)nonres; a[9] = (u8)nl;
    w16(a + 10, hsize);
    w16(a + 14, m->id++);
    for (int i = 0; i < nl; i++) w16(a + hsize + 2 * i, (u8)name[i]);
    return a;
}
static u32 up8(u32 v) { return (v + 7) & ~7u; }
/* a resident attribute; returns where its value goes */
static u8 *attr_res(mk *m, u32 type, const char *name, u32 len, int indexed)
{
    u8 *a = attr_head(m, type, name, 24, 0);
    u32 vo = up8(24 + 2u * a[9]), total = up8(vo + len);
    w32(a + 4, total); w32(a + 16, len); w16(a + 20, vo); a[22] = (u8)indexed;
    m->pos += total;
    return a + vo;
}
static u32 put_run(u8 *p, u64 len, s64 delta, int hole)
{
    u32 l = 1, o = 0;
    while (len >> (8 * l - 1)) l++;                                       /* lengths are signed: the top bit stays 0 */
    if (!hole) { o = 1; while (o < 8 && (delta < -(1ll << (8 * o - 1)) || delta >= 1ll << (8 * o - 1))) o++; }
    p[0] = (u8)(o << 4 | l);
    for (u32 i = 0; i < l; i++) p[1 + i] = (u8)(len >> (8 * i));
    for (u32 i = 0; i < o; i++) p[1 + l + i] = (u8)((u64)delta >> (8 * i));
    return 1 + l + o;
}
static void attr_nonres(mk *m, u32 type, const char *name, u64 lcn, u64 cl, u64 size, int hole)
{
    u8 *a = attr_head(m, type, name, 64, 1);
    u32 ro = up8(64 + 2u * a[9]);
    w64(a + 24, cl ? cl - 1 : ~0ull);
    w16(a + 32, ro);
    w64(a + 40, cl * CS); w64(a + 48, size); w64(a + 56, hole ? 0 : size);
    u32 n = cl ? put_run(a + ro, cl, (s64)lcn, hole) : 0;
    u32 total = up8(ro + n + 1);
    w32(a + 4, total);
    m->pos += total;
}
static void std_info(mk *m, u32 attrs, u32 secid)
{
    u8 *v = attr_res(m, 0x10, NULL, 72, 0);
    for (int i = 0; i < 4; i++) w64(v + 8 * i, m->now);
    w32(v + 32, attrs);
    w32(v + 52, secid);
}
static u32 file_name(mk *m, u8 *v, const char *name, u64 alloc, u64 size, u32 attrs)   /* $FILE_NAME's value in the root folder; its length */
{
    u32 n = 0;
    w64(v, 5ull | 5ull << 48);
    for (int i = 0; i < 4; i++) w64(v + 8 + 8 * i, m->now);
    w64(v + 40, alloc); w64(v + 48, size); w32(v + 56, attrs);
    while (name[n]) { w16(v + 66 + 2 * n, (u8)name[n]); n++; }
    v[64] = (u8)n; v[65] = 3;                                             /* a Win32 name that is also a valid DOS name */
    return 66 + 2 * n;
}
static void name_attr(mk *m, const char *name, u64 alloc, u64 size, u32 attrs)
{
    u32 n = 0;
    while (name[n]) n++;
    file_name(m, attr_res(m, 0x30, NULL, 66 + 2 * n, 1), name, alloc, size, attrs);
}
static void fixup(u8 *b, u32 size, u32 usa)
{
    w16(b + usa, 1);
    for (u32 s = 1; s * 512 <= size; s++) { memcpy(b + usa + 2 * s, b + s * 512 - 2, 2); w16(b + s * 512 - 2, 1); }
}
static int rec_end(mk *m, u32 no)
{
    u8 *r = m->rec;
    w32(r + m->pos, 0xFFFFFFFF);
    w32(r + 24, m->pos + 8);
    w16(r + 40, m->id);
    fixup(r, REC, 48);
    if (m->d->write(m->d->ctx, m->base + m->mft_lcn * SPC + no * 2, 2, r)) return -1;
    return no < 4 ? m->d->write(m->d->ctx, m->base + m->mirr_lcn * SPC + no * 2, 2, r) : 0;
}

/* ---- the root folder's one index block ---- */
typedef struct { const char *name; u32 no; u64 alloc, size; u32 attrs; } rent;
#define A_HS 6u                         /* hidden, system */
#define A_DIR 0x10000000u               /* $FILE_NAME: a folder */
#define A_VIEW 0x20000000u              /* ... an index of something else */

static int root_index(mk *m, const rent *e, int n)
{
    u8 *b = m->tmp;
    memset(b, 0, CS);
    memcpy(b, "INDX", 4);
    w16(b + 4, 40); w16(b + 6, 9);
    u32 p = 64;
    for (int i = 0; i < n; i++) {
        u32 kl = file_name(m, b + p + 16, e[i].name, e[i].alloc, e[i].size, e[i].attrs), len = up8(16 + kl);
        w64(b + p, e[i].no | (u64)(e[i].no ? e[i].no : 1) << 48);
        w16(b + p + 8, len); w16(b + p + 10, kl);
        p += len;
    }
    w16(b + p + 8, 16); w16(b + p + 12, 2);                              /* the end entry */
    p += 16;
    w32(b + 24, 40); w32(b + 28, p - 24); w32(b + 32, CS - 24);
    fixup(b, CS, 40);
    return m->d->write(m->d->ctx, m->base + m->root_lcn * SPC, SPC, b);
}

/* ---- $Secure: two descriptors, their stream and its two indexes ---- */
static u32 sd_make(u8 *s, u32 mask)                                       /* O:BA G:BA D:(SY mask)(BA mask) */
{
    static const u8 sy[12] = { 1, 1, 0, 0, 0, 0, 0, 5, 18, 0, 0, 0 }, ba[16] = { 1, 2, 0, 0, 0, 0, 0, 5, 32, 0, 0, 0, 0x20, 2, 0, 0 };
    memset(s, 0, 0x68);
    s[0] = 1; w16(s + 2, 0x8004);
    w32(s + 4, 0x48); w32(s + 8, 0x58); w32(s + 16, 0x14);
    u8 *a = s + 0x14;
    a[0] = 2; w16(a + 2, 0x34); w16(a + 4, 2);
    w16(a + 8 + 2, 0x14); w32(a + 12, mask); memcpy(a + 16, sy, 12);
    w16(a + 28 + 2, 0x18); w32(a + 32, mask); memcpy(a + 36, ba, 16);
    memcpy(s + 0x48, ba, 16); memcpy(s + 0x58, ba, 16);
    return 0x68;
}
static u32 sd_hash(const u8 *s, u32 n) { u32 h = 0; for (u32 i = 0; i + 4 <= n; i += 4) h = r32(s + i) + (h << 3 | h >> 29); return h; }
static int secure(mk *m)
{
    struct { u32 hash, id, len; u64 off; } e[2];
    u8 *b = m->tmp;
    memset(b, 0, CS);
    u64 off = 0;
    for (int i = 0; i < 2; i++) {
        u8 *p = b + off;
        u32 n = sd_make(p + 20, i ? 0x0012019F : 0x00120089);             /* read, read + write */
        e[i].hash = sd_hash(p + 20, n); e[i].id = 0x100 + (u32)i; e[i].off = off; e[i].len = n + 20;
        w32(p, e[i].hash); w32(p + 4, e[i].id); w64(p + 8, off); w32(p + 16, e[i].len);
        off += (e[i].len + 15) & ~15u;
    }
    m->sds_size = 0x40000 + off;
    if (m->d->write(m->d->ctx, m->base + m->sds_lcn * SPC, SPC, b)) return -1;
    if (m->d->write(m->d->ctx, m->base + (m->sds_lcn + 0x40000 / CS) * SPC, SPC, b)) return -1;     /* the mirror, 256 KB later */
    rec_begin(m, 9, 9, 1, 1 | 8);
    std_info(m, A_HS, 0x101);
    name_attr(m, "$Secure", 0, 0, A_HS | A_VIEW);
    attr_nonres(m, 0x80, "$SDS", m->sds_lcn, m->sds_cl, m->sds_size, 0);
    int first = e[0].hash <= e[1].hash ? 0 : 1;
    for (int ix = 0; ix < 2; ix++) {                                      /* $SDH by hash, $SII by id */
        u32 el = ix ? 0x28 : 0x30, kl = ix ? 4 : 8, len = 16 + 16 + 2 * el + 16;
        u8 *v = attr_res(m, 0x90, ix ? "$SII" : "$SDH", len, 0);
        w32(v + 4, ix ? 0x10 : 0x12); w32(v + 8, CS); v[12] = 1;
        w32(v + 16, 16); w32(v + 20, len - 16); w32(v + 24, len - 16);
        for (int k = 0; k < 2; k++) {
            int i = ix ? k : first ^ k;
            u8 *p = v + 32 + (u32)k * el, *q = p + 16;
            w16(p, 16 + kl); w16(p + 2, 20); w16(p + 8, el); w16(p + 10, kl);
            if (!ix) { w32(q, e[i].hash); q += 4; }
            w32(q, e[i].id); q += 4;
            w32(q, e[i].hash); w32(q + 4, e[i].id); w64(q + 8, e[i].off); w32(q + 16, e[i].len);
            if (!ix) { q[20] = 'I'; q[22] = 'I'; }
        }
        u8 *p = v + 32 + 2 * el;
        w16(p + 8, 16); w16(p + 12, 2);
    }
    return rec_end(m, 9);
}

/* ---- $AttrDef ---- */
static void attrdef(u8 *b)
{
    static const struct { const char *n; u32 type, coll, flags; s64 min, max; } t[] = {
        { "$STANDARD_INFORMATION", 0x10, 0, 0x40, 0x30, 0x48 }, { "$ATTRIBUTE_LIST", 0x20, 0, 0x80, 0, -1 }, { "$FILE_NAME", 0x30, 0, 0x42, 0x44, 0x242 },
        { "$OBJECT_ID", 0x40, 0, 0x40, 0, 0x100 }, { "$SECURITY_DESCRIPTOR", 0x50, 0, 0x80, 0, -1 }, { "$VOLUME_NAME", 0x60, 0, 0x40, 2, 0x100 },
        { "$VOLUME_INFORMATION", 0x70, 0, 0x40, 0xC, 0xC }, { "$DATA", 0x80, 0, 0, 0, -1 }, { "$INDEX_ROOT", 0x90, 0, 0x40, 0, -1 },
        { "$INDEX_ALLOCATION", 0xA0, 0, 0x80, 0, -1 }, { "$BITMAP", 0xB0, 0, 0x80, 0, -1 }, { "$REPARSE_POINT", 0xC0, 0, 0x80, 0, 0x4000 },
        { "$EA_INFORMATION", 0xD0, 0, 0x40, 8, 8 }, { "$EA", 0xE0, 0, 0, 0, 0x10000 }, { "$LOGGED_UTILITY_STREAM", 0x100, 0, 0x80, 0, 0x10000 },
    };
    memset(b, 0, CS);
    for (u32 i = 0; i < sizeof t / sizeof *t; i++) {
        u8 *p = b + i * 160;
        for (int k = 0; t[i].n[k]; k++) w16(p + 2 * k, (u8)t[i].n[k]);
        w32(p + 128, t[i].type); w32(p + 136, t[i].coll); w32(p + 140, t[i].flags); w64(p + 144, (u64)t[i].min); w64(p + 152, (u64)t[i].max);
    }
}
#define ATTRDEF_SIZE 2560u

static int bitmap(mk *m)                                                  /* the volume's $Bitmap, 64 KB at a time */
{
    const struct { u64 a, n; } used[] = { { 0, 2 }, { m->bm_lcn, m->bm_cl }, { m->mft_lcn, m->mft_cl }, { m->log_lcn, m->log_cl }, { m->attr_lcn, 1 }, { m->up_lcn, 32 },
        { m->sds_lcn, m->sds_cl }, { m->map_lcn, m->map_cl }, { m->root_lcn, 1 }, { m->mirr_lcn, 1 }, { m->clusters, m->map_cl * CS * 8 - m->clusters } };    /* the last: past the end */
    u32 step = CHUNK * 512;
    for (u64 off = 0; off < m->map_cl * CS; off += step) {
        u32 len = m->map_cl * CS - off > step ? step : (u32)(m->map_cl * CS - off);
        memset(m->tmp, 0, step);
        for (u32 i = 0; i < sizeof used / sizeof *used; i++) {
            u64 a = used[i].a, z = a + used[i].n, lo = off * 8, hi = (off + len) * 8;
            if (a < lo) a = lo;
            if (z > hi) z = hi;
            while (a < z) {
                if (!(a & 7) && z - a >= 8) { u64 k = (z - a) / 8; memset(m->tmp + (a - lo) / 8, 0xFF, k); a += k * 8; }
                else { m->tmp[(a - lo) / 8] |= (u8)(1 << (a & 7)); a++; }
            }
        }
        if (put(m->d, m->base + (m->map_lcn * CS + off) / 512, m->tmp, len)) return -1;
    }
    return 0;
}

int mkfs_ntfs(const sio *d, u64 first, u64 count, const char *label, u64 serial, u64 now)
{
    mk M, *m = &M;
    memset(m, 0, sizeof *m);
    if (count < 64 * 2048 || first + count > d->sectors || first + count < first || count >> 32 >= 0x10000) return -1;      /* 64 MB at least */
    m->d = d; m->base = first; m->now = now; m->serial = serial;
    u64 secs = count - 1;                                                  /* the last sector holds the boot sector's copy */
    m->clusters = secs / SPC;
    if (m->clusters >> 32) return -1;                                      /* 16 TB: 4 KB clusters end there */
    u64 mb = count / 2048;
    m->nrec = mb < 1024 ? 1024 : mb > 32768 ? 32768 : (u32)mb & ~7u;       /* files there is room for at once */
    m->bm_alloc = mb < 1024 ? 32768 : mb > 32768 ? 1048576 : mb * 32;      /* bytes: 8 files each */
    m->bm_cl = (m->bm_alloc + CS - 1) / CS;
    m->mft_cl = (m->nrec * REC + CS - 1) / CS;
    m->nrec = (u32)(m->mft_cl * CS / REC);
    m->log_cl = (mb < 400 ? 2 : mb > 6400 ? 32 : mb / 200) * 1048576 / CS;
    m->sds_cl = 0x40000 / CS + 1;
    m->map_cl = ((m->clusters + 7) / 8 + CS - 1) / CS;
    u64 at = 2;
    m->bm_lcn = at; at += m->bm_cl;
    m->mirr_lcn = m->clusters / 2;
    m->mft_lcn = at; at += m->mft_cl;
    /* the rest behind the part the $MFT grows into */
    at = m->clusters / 8 > at ? m->clusters / 8 : at;
    m->attr_lcn = at; at += 1; m->root_lcn = at; at += 1; m->up_lcn = at; at += 32; m->sds_lcn = at; at += m->sds_cl; m->map_lcn = at; at += m->map_cl; m->log_lcn = at; at += m->log_cl;
    if (at >= m->mirr_lcn) return -1;
    m->rec = sg_malloc(REC); m->tmp = sg_malloc(CHUNK * 512);
    u16 *up = sg_malloc(131072);
    int r = -1;
    if (!m->rec || !m->tmp || !up) goto out;

    /* nothing old may look like part of the new volume: the start, the tables */
    if (fill(d, first, 16, 0, m->tmp) || fill(d, first + count - 8, 8, 0, m->tmp)) goto out;
    if (fill(d, first + m->bm_lcn * SPC, m->bm_cl * SPC, 0, m->tmp) || fill(d, first + m->log_lcn * SPC, m->log_cl * SPC, 0xFF, m->tmp)) goto out;
    /* the $MFT: empty records first, 64 KB at a time */
    for (u32 no = 0; no < m->nrec; no += 64) {
        for (u32 k = 0; k < 64; k++) {
            u8 *p = m->tmp + k * REC;
            memset(p, 0, REC);
            if (no + k >= m->nrec) continue;
            memcpy(p, "FILE", 4);
            w16(p + 4, 48); w16(p + 6, 3); w16(p + 16, 1); w16(p + 20, 56); w32(p + 24, 64); w32(p + 28, REC); w32(p + 44, no + k);
            w32(p + 56, 0xFFFFFFFF);
            fixup(p, REC, 48);
        }
        u32 k = m->nrec - no > 64 ? 64 : m->nrec - no;
        if (put(d, first + m->mft_lcn * SPC + no * 2, m->tmp, (u64)k * REC)) goto out;
    }
    memset(m->tmp, 0, CS);
    m->tmp[0] = m->tmp[1] = 0xFF;                                          /* records 0..15 are taken */
    if (d->write(d->ctx, first + m->bm_lcn * SPC, SPC, m->tmp)) goto out;
    attrdef(m->tmp);
    if (d->write(d->ctx, first + m->attr_lcn * SPC, SPC, m->tmp)) goto out;
    setup_upcase(up);
    if (put(d, first + m->up_lcn * SPC, (u8 *)up, 131072)) goto out;
    if (bitmap(m) || secure(m)) goto out;

    u64 bmsize = ((u64)m->nrec / 8 + 7) & ~7ull, mapsize = ((m->clusters + 7) / 8 + 7) & ~7ull, bad = m->clusters * CS;
    /* 0 $MFT */
    rec_begin(m, 0, 1, 1, 1); std_info(m, A_HS, 0x100); name_attr(m, "$MFT", m->mft_cl * CS, m->mft_cl * CS, A_HS);
    attr_nonres(m, 0x80, NULL, m->mft_lcn, m->mft_cl, (u64)m->nrec * REC, 0);
    attr_nonres(m, 0xB0, NULL, m->bm_lcn, m->bm_cl, bmsize, 0);
    if (rec_end(m, 0)) goto out;
    rec_begin(m, 1, 1, 1, 1); std_info(m, A_HS, 0x100); name_attr(m, "$MFTMirr", CS, CS, A_HS); attr_nonres(m, 0x80, NULL, m->mirr_lcn, 1, CS, 0);
    if (rec_end(m, 1)) goto out;
    rec_begin(m, 2, 2, 1, 1); std_info(m, A_HS, 0x100); name_attr(m, "$LogFile", m->log_cl * CS, m->log_cl * CS, A_HS); attr_nonres(m, 0x80, NULL, m->log_lcn, m->log_cl, m->log_cl * CS, 0);
    if (rec_end(m, 2)) goto out;
    /* 3 $Volume */
    rec_begin(m, 3, 3, 1, 1); std_info(m, A_HS, 0x101); name_attr(m, "$Volume", 0, 0, A_HS);
    { u32 n = 0; while (label[n] && n < 32) n++; u8 *v = attr_res(m, 0x60, NULL, 2 * n, 0); for (u32 i = 0; i < n; i++) w16(v + 2 * i, (u8)label[i]); }
    { u8 *v = attr_res(m, 0x70, NULL, 12, 0); v[8] = 3; v[9] = 1; }
    attr_res(m, 0x80, NULL, 0, 0);
    if (rec_end(m, 3)) goto out;
    rec_begin(m, 4, 4, 1, 1); std_info(m, A_HS, 0x100); name_attr(m, "$AttrDef", CS, ATTRDEF_SIZE, A_HS); attr_nonres(m, 0x80, NULL, m->attr_lcn, 1, ATTRDEF_SIZE, 0);
    if (rec_end(m, 4)) goto out;
    /* 5 the root folder */
    rec_begin(m, 5, 5, 1, 1 | 2); std_info(m, A_HS, 0); name_attr(m, ".", 0, 0, A_HS | A_DIR);
    {
        u8 *v = attr_res(m, 0x90, "$I30", 16 + 16 + 24, 0);
        w32(v, 0x30); w32(v + 4, 1); w32(v + 8, CS); v[12] = 1;
        w32(v + 16, 16); w32(v + 20, 40); w32(v + 24, 40); v[28] = 1;     /* everything is in the block at VCN 0 */
        w16(v + 32 + 8, 24); w16(v + 32 + 12, 3);
        attr_nonres(m, 0xA0, "$I30", m->root_lcn, 1, CS, 0);
        v = attr_res(m, 0xB0, "$I30", 8, 0);
        v[0] = 1;
    }
    if (rec_end(m, 5)) goto out;
    rec_begin(m, 6, 6, 1, 1); std_info(m, A_HS, 0x100); name_attr(m, "$Bitmap", m->map_cl * CS, mapsize, A_HS); attr_nonres(m, 0x80, NULL, m->map_lcn, m->map_cl, mapsize, 0);
    if (rec_end(m, 6)) goto out;
    rec_begin(m, 7, 7, 1, 1); std_info(m, A_HS, 0x100); name_attr(m, "$Boot", 2 * CS, 2 * CS, A_HS); attr_nonres(m, 0x80, NULL, 0, 2, 2 * CS, 0);
    if (rec_end(m, 7)) goto out;
    rec_begin(m, 8, 8, 1, 1); std_info(m, A_HS, 0x100); name_attr(m, "$BadClus", 0, 0, A_HS); attr_res(m, 0x80, NULL, 0, 0); attr_nonres(m, 0x80, "$Bad", 0, m->clusters, bad, 1);
    if (rec_end(m, 8)) goto out;
    rec_begin(m, 10, 10, 1, 1); std_info(m, A_HS, 0x100); name_attr(m, "$UpCase", 131072, 131072, A_HS); attr_nonres(m, 0x80, NULL, m->up_lcn, 32, 131072, 0);
    if (rec_end(m, 10)) goto out;
    rec_begin(m, 11, 11, 1, 1 | 2); std_info(m, A_HS, 0x101); name_attr(m, "$Extend", 0, 0, A_HS | A_DIR);
    { u8 *v = attr_res(m, 0x90, "$I30", 48, 0); w32(v, 0x30); w32(v + 4, 1); w32(v + 8, CS); v[12] = 1; w32(v + 16, 16); w32(v + 20, 32); w32(v + 24, 32); w16(v + 40, 16); w16(v + 44, 2); }
    if (rec_end(m, 11)) goto out;
    for (u32 no = 12; no < 16; no++) {                                     /* kept free for NTFS itself */
        rec_begin(m, no, (u16)no, 0, 1); std_info(m, A_HS, 0x101); attr_res(m, 0x80, NULL, 0, 0);
        if (rec_end(m, no)) goto out;
    }
    const rent root[] = {
        { "$AttrDef", 4, CS, ATTRDEF_SIZE, A_HS }, { "$BadClus", 8, 0, 0, A_HS }, { "$Bitmap", 6, m->map_cl * CS, mapsize, A_HS }, { "$Boot", 7, 2 * CS, 2 * CS, A_HS },
        { "$Extend", 11, 0, 0, A_HS | A_DIR }, { "$LogFile", 2, m->log_cl * CS, m->log_cl * CS, A_HS }, { "$MFT", 0, m->mft_cl * CS, (u64)m->nrec * REC, A_HS }, { "$MFTMirr", 1, CS, CS, A_HS },
        { "$Secure", 9, 0, 0, A_HS | A_VIEW }, { "$UpCase", 10, 131072, 131072, A_HS }, { "$Volume", 3, 0, 0, A_HS }, { ".", 5, 0, 0, A_HS | A_DIR },
    };
    if (root_index(m, root, sizeof root / sizeof *root)) goto out;

    if (d->flush && d->flush(d->ctx)) goto out;
    /* the boot sector last: until then nobody takes this for a volume */
    u8 *b = m->tmp;
    memset(b, 0, 512);
    b[0] = 0xEB; b[1] = 0x52; b[2] = 0x90; memcpy(b + 3, "NTFS    ", 8);
    w16(b + 11, 512); b[13] = SPC; b[21] = 0xF8; w16(b + 24, 63); w16(b + 26, 255); w32(b + 28, (u32)first);
    w32(b + 36, 0x00800080); w64(b + 40, secs); w64(b + 48, m->mft_lcn); w64(b + 56, m->mirr_lcn);
    b[64] = 0xF6; b[68] = 1; w64(b + 72, m->serial);
    b[84] = 0xF4; b[85] = 0xEB; b[86] = 0xFD;                              /* (an old BIOS that starts this: halt) */
    b[510] = 0x55; b[511] = 0xAA;
    if (d->write(d->ctx, first + count - 1, 1, b) || d->write(d->ctx, first, 1, b) || (d->flush && d->flush(d->ctx))) goto out;
    r = 0;
out:
    sg_free(m->rec); sg_free(m->tmp); sg_free(up);
    return r;
}

/* ==== FAT32 ===================================================================================== */
int mkfs_fat32(const sio *d, u64 first, u64 count, const char *label, u32 serial)
{
    if (count < 34 * 2048 || count > 32ull * 1024 * 2048 || first + count > d->sectors || first + count < first) return -1;
    u32 n = (u32)count, spc = n <= 260u * 2048 ? 1 : n <= 8u * 1024 * 2048 ? 8 : 16, rsvd = 32;
    u32 fat = 1;
    for (int i = 0; i < 20; i++) {                                         /* sectors per FAT: grows until everything fits */
        u32 cl = (n - rsvd - 2 * fat) / spc, need = ((cl + 2) * 4 + 511) / 512;
        if (need <= fat) break;
        fat = need;
    }
    u32 cl = (n - rsvd - 2 * fat) / spc;
    if (cl < 65525) return -1;                                             /* fewer clusters would make it FAT16 */
    u8 *b = sg_malloc(CHUNK * 512);
    if (!b) return -1;
    int r = -1;
    if (fill(d, first, rsvd + 2ull * fat + spc, 0, b)) goto out;           /* reserved sectors, both FATs, the root folder */
    /* the root folder: the volume's name */
    memset(b, 0, 512);
    memset(b, ' ', 11);
    for (int i = 0; i < 11 && label[i]; i++) b[i] = (u8)(label[i] >= 'a' && label[i] <= 'z' ? label[i] - 32 : label[i]);
    b[11] = 0x08;
    if (d->write(d->ctx, first + rsvd + 2ull * fat, 1, b)) goto out;
    memset(b, 0, 512);
    w32(b, 0x0FFFFFF8); w32(b + 4, 0x0FFFFFFF); w32(b + 8, 0x0FFFFFFF);    /* cluster 2: the root folder */
    if (d->write(d->ctx, first + rsvd, 1, b) || d->write(d->ctx, first + rsvd + fat, 1, b)) goto out;
    memset(b, 0, 512);
    w32(b, 0x41615252); w32(b + 484, 0x61417272); w32(b + 488, cl - 1); w32(b + 492, 3); w32(b + 508, 0xAA550000);
    if (d->write(d->ctx, first + 1, 1, b) || d->write(d->ctx, first + 7, 1, b)) goto out;
    if (d->flush && d->flush(d->ctx)) goto out;
    memset(b, 0, 512);
    b[0] = 0xEB; b[1] = 0x58; b[2] = 0x90; memcpy(b + 3, "PORTALS ", 8);
    w16(b + 11, 512); b[13] = (u8)spc; w16(b + 14, rsvd); b[16] = 2; b[21] = 0xF8; w16(b + 24, 63); w16(b + 26, 255); w32(b + 28, (u32)first); w32(b + 32, n);
    w32(b + 36, fat); w32(b + 44, 2); w16(b + 48, 1); w16(b + 50, 6); b[64] = 0x80; b[66] = 0x29; w32(b + 67, serial);
    memset(b + 71, ' ', 11);
    for (int i = 0; i < 11 && label[i]; i++) b[71 + i] = (u8)(label[i] >= 'a' && label[i] <= 'z' ? label[i] - 32 : label[i]);
    memcpy(b + 82, "FAT32   ", 8);
    b[90] = 0xF4; b[91] = 0xEB; b[92] = 0xFD; b[510] = 0x55; b[511] = 0xAA;
    if (d->write(d->ctx, first + 6, 1, b) || d->write(d->ctx, first, 1, b) || (d->flush && d->flush(d->ctx))) goto out;
    r = 0;
out:
    sg_free(b);
    return r;
}
