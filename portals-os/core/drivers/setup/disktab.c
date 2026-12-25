/*
 * disktab.c - partition tables: reading them critically, finding free space,
 * and writing a new one so that the disk always has a valid table.
 *
 * We only change tables we fully understand. A GPT counts as understood when
 * both copies are where they belong and say the same, the entries have the
 * usual size and place, no partition overlaps another or lies outside the
 * usable area, and the protective MBR protects (a hybrid MBR - real partitions
 * next to the protective one - is somebody's special set-up). Otherwise t->why
 * says what is wrong and the disk's free space is not offered; the whole disk may
 * still be erased if the user wants that.
 *
 * Existing entries are kept byte for byte; only the slots of the new
 * partitions, the two checksums and nothing else change.
 */
#include "setup.h"

const u8 part_type_esp[16] = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
#ifdef KG_HOST
const u8 portals_part_type[16] = { 'P', 'O', 'R', 'T', 'A', 'L', 'S', 'C', 'O', 'R', 'E', ' ', 'N', 'T', 'F', 'S' };   /* fs/ntfs.c in the kernel */
#endif

static u16 g16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 g32(const u8 *p) { return g16(p) | (u32)g16(p + 2) << 16; }
static u64 g64(const u8 *p) { return g32(p) | (u64)g32(p + 4) << 32; }
static void w16(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void w32(u8 *p, u32 v) { w16(p, v); w16(p + 2, v >> 16); }
static void w64(u8 *p, u64 v) { w32(p, (u32)v); w32(p + 4, (u32)(v >> 32)); }
static u32 crc32(const void *p, u64 n)
{
    const u8 *b = p;
    u32 c = ~0u;
    while (n--) { c ^= *b++; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & -(c & 1)); }
    return ~c;
}
u64 fnv64(const void *p, u64 n, u64 h) { const u8 *b = p; while (n--) h = (h ^ *b++) * 0x100000001B3ull; return h; }
static int zero(const u8 *p, u32 n) { while (n--) if (*p++) return 0; return 1; }
static void say(char *d, const char *s) { int i = 0; for (; s[i] && i < 119; i++) d[i] = s[i]; d[i] = 0; }

/* One copy of the GPT: header at `at`, checked; entries read into ent. 0 = good. *odd: valid, but not laid out as we expect. */
static int copy_read(const sio *d, u64 at, u8 *hdr, u8 *ent, int *odd)
{
    u8 h[512];
    if (d->read(d->ctx, at, 1, hdr)) return -2;
    memcpy(h, hdr, 512);
    u32 hs = g32(h + 12);
    if (memcmp(h, "EFI PART", 8) || hs < 92 || hs > 512) return -1;
    u32 crc = g32(h + 16);
    w32(h + 16, 0);
    if (crc32(h, hs) != crc || g64(h + 24) != at) return -1;
    u64 el = g64(h + 72);
    if (g32(h + 80) != TAB_PARTS || g32(h + 84) != 128) { *odd = 1; return 0; }
    if (el >= d->sectors || el + TAB_ENT_LBAS > d->sectors) return -1;
    if (d->read(d->ctx, el, TAB_ENT_LBAS, ent)) return -2;
    return crc32(ent, TAB_ENT_LBAS * 512) == g32(h + 88) ? 0 : -1;
}

static void list_gpt(disktab *t)
{
    t->n = 0;
    for (int i = 0; i < TAB_PARTS; i++) {
        const u8 *e = t->ent + i * 128;
        if (zero(e, 16)) continue;
        tpart *p = &t->p[t->n++];
        memset(p, 0, sizeof *p);
        p->no = i + 1; p->first = g64(e + 32); p->last = g64(e + 40);
        memcpy(p->type, e, 16); memcpy(p->uniq, e + 16, 16);
        for (int k = 0; k < 36; k++) { u16 c = g16(e + 56 + 2 * k); if (!c) break; p->name[k] = c >= 32 && c < 127 ? (char)c : '?'; }
    }
}

static int read_mbr(const sio *d, disktab *t, const u8 *m)
{
    int logical = 5, any = 0;
    for (int i = 0; i < 4; i++) {
        const u8 *e = m + 446 + 16 * i;
        u32 a = g32(e + 8), n = g32(e + 12);
        if (e[0] & 0x7F) return -1;                                          /* neither "active" nor "not": this is no table */
        if (!e[4]) continue;
        if (!n || (u64)a + n > d->sectors || !a) return -1;
        any = 1;
        if (e[4] == 5 || e[4] == 0x0F || e[4] == 0x85) {
            u32 at = 0;
            u8 b[512];
            for (int g = 0; g < 64 && t->n < TAB_PARTS; g++) {
                if ((u64)a + at >= d->sectors || d->read(d->ctx, (u64)a + at, 1, b) || b[510] != 0x55 || b[511] != 0xAA) break;
                const u8 *l = b + 446;
                u64 s = (u64)a + at + g32(l + 8);
                if (l[4] && g32(l + 12) && s + g32(l + 12) <= d->sectors) t->p[t->n++] = (tpart){ .no = logical++, .first = s, .last = s + g32(l + 12) - 1, .mbr = l[4] };
                if (!l[16 + 4] || !g32(l + 24)) break;
                at = g32(l + 24);
            }
            continue;
        }
        t->p[t->n++] = (tpart){ .no = i + 1, .first = a, .last = (u64)a + n - 1, .mbr = e[4] };
    }
    return any ? 0 : -1;
}

int tab_read(const sio *d, disktab *t)
{
    u8 m[512], h2[512], *e2 = sg_malloc(TAB_ENT_LBAS * 512);
    memset(t, 0, sizeof *t);
    t->sectors = d->sectors;
    if (!e2) return -1;
    int r = -1;
    if (d->sectors < 4096 || d->read(d->ctx, 0, 1, m)) goto out;
    int sig = m[510] == 0x55 && m[511] == 0xAA, prot = 0, real = 0, odd = 0;
    if (sig) for (int i = 0; i < 4; i++) { u8 ty = m[446 + 16 * i + 4]; if (ty == 0xEE) prot = 1; else if (ty) real = 1; }
    int c1 = copy_read(d, 1, t->hdr, t->ent, &odd), c2 = -1;
    u64 last = d->sectors - 1;
    if (c1 == -2) goto out;
    if (c1 == 0 && !odd && g64(t->hdr + 32) != last && g64(t->hdr + 32) < d->sectors) {
        say(t->why, "The second copy of the partition table is not at the end of the disk (was the disk copied from a smaller one?).");
        last = g64(t->hdr + 32);
    }
    c2 = copy_read(d, last, h2, e2, &odd);
    if (c2 == -2) goto out;
    r = 0;
    if (c1 && c2) {
        if (prot) { t->kind = TAB_ODD; say(t->why, "The disk has a GPT partition table, but both copies of it are damaged."); goto out; }
        /* no GPT. An MBR table? (A file system's boot sector ends in 55 AA too.) */
        int fsboot = !memcmp(m + 3, "NTFS    ", 8) || !memcmp(m + 3, "EXFAT   ", 8) || !memcmp(m + 54, "FAT", 3) || !memcmp(m + 82, "FAT", 3) || !memcmp(m + 3, "-FVE-FS-", 8);
        if (sig && real && !fsboot && read_mbr(d, t, m) == 0) { t->kind = TAB_MBR; say(t->why, "The disk has an old (MBR) partition table. Portals needs a GPT one to use free space."); }
        else { t->kind = TAB_NONE; t->n = 0; say(t->why, "The disk has no partition table."); }
        goto out;
    }
    t->kind = TAB_GPT;
    if (odd) { t->kind = TAB_ODD; say(t->why, "The partition table has an unusual layout."); goto out; }
    if (c1) { memcpy(t->hdr, h2, 512); memcpy(t->ent, e2, TAB_ENT_LBAS * 512); t->damaged = 1; }
    else if (c2) t->damaged = 2;
    memcpy(t->disk_guid, t->hdr + 56, 16);
    t->first_usable = g64(t->hdr + 40); t->last_usable = g64(t->hdr + 48);
    list_gpt(t);
    if (t->why[0]) goto out;
    if (t->damaged) say(t->why, "One of the two copies of the partition table is damaged (\"Repair start-up\" can write it again).");
    else if (memcmp(t->ent, e2, TAB_ENT_LBAS * 512) || memcmp(t->hdr + 40, h2 + 40, 32)) say(t->why, "The two copies of the partition table are different.");
    else if (!prot) say(t->why, "The partition table is not protected against old programs (no protective MBR).");
    else if (real) say(t->why, "The disk has a hybrid partition table (GPT and MBR at the same time).");
    else if (g64(t->hdr + 72) != 2 || t->first_usable < 34 || t->last_usable > d->sectors - 34 || t->first_usable > t->last_usable) say(t->why, "The partition table has an unusual layout.");
    for (int i = 0; i < t->n && !t->why[0]; i++) {
        const tpart *a = &t->p[i];
        if (a->first < t->first_usable || a->last > t->last_usable || a->first > a->last) say(t->why, "A partition lies outside the area the table allows.");
        for (int k = 0; k < i; k++) if (a->first <= t->p[k].last && t->p[k].first <= a->last) say(t->why, "Two partitions overlap.");
    }
out:
    sg_free(e2);
    return r;
}

int tab_free(const disktab *t, tregion *r, int max)
{
    int n = 0;
    if (t->kind != TAB_GPT || t->why[0]) return 0;
    u64 at = t->first_usable;
    while (at <= t->last_usable) {
        u64 next = t->last_usable + 1, skip = 0;                             /* the partition that begins next, or the one we are in */
        for (int i = 0; i < t->n; i++) {
            if (t->p[i].first <= at && t->p[i].last >= at) { skip = t->p[i].last + 1; break; }
            if (t->p[i].first > at && t->p[i].first < next) next = t->p[i].first;
        }
        if (skip) { at = skip; continue; }
        u64 a = (at + TAB_ALIGN - 1) / TAB_ALIGN * TAB_ALIGN, z = next / TAB_ALIGN * TAB_ALIGN;
        if (z > a) {
            tregion x = { a, z - a };
            int k = -1;
            if (n < max) k = n++;
            else if (max && r[max - 1].count < x.count) k = max - 1;         /* the smallest one gives way */
            if (k >= 0) { for (; k > 0 && r[k - 1].count < x.count; k--) r[k] = r[k - 1]; r[k] = x; }
        }
        at = next;
    }
    return n;
}

/* ---- a new table ----------------------------------------------------------------------- */
int tab_new(disktab *t, u64 sectors, const u8 guid[16])
{
    memset(t, 0, sizeof *t);
    if (sectors < 4096) return -1;
    t->kind = TAB_GPT; t->sectors = sectors;
    t->first_usable = 34; t->last_usable = sectors - 34;
    memcpy(t->disk_guid, guid, 16);
    u8 *h = t->hdr;
    memcpy(h, "EFI PART", 8);
    w32(h + 8, 0x00010000); w32(h + 12, 92);
    w64(h + 40, t->first_usable); w64(h + 48, t->last_usable);
    memcpy(h + 56, guid, 16);
    w32(h + 80, TAB_PARTS); w32(h + 84, 128);
    return 0;
}
int tab_add(disktab *t, const u8 type[16], const u8 uniq[16], u64 first, u64 count, const char *name)
{
    u64 last = first + count - 1;
    if (t->kind != TAB_GPT || !count || last < first || first < t->first_usable || last > t->last_usable) return -1;
    for (int i = 0; i < t->n; i++) if (first <= t->p[i].last && t->p[i].first <= last) return -1;
    for (int i = 0; i < TAB_PARTS; i++) {
        u8 *e = t->ent + i * 128;
        if (!zero(e, 128)) continue;
        memcpy(e, type, 16); memcpy(e + 16, uniq, 16);
        w64(e + 32, first); w64(e + 40, last);
        for (int k = 0; k < 35 && name[k]; k++) w16(e + 56 + 2 * k, (u8)name[k]);
        list_gpt(t);
        return i + 1;
    }
    return -1;
}
int tab_del(disktab *t, int no)
{
    if (t->kind != TAB_GPT || no < 1 || no > TAB_PARTS || zero(t->ent + (no - 1) * 128, 16)) return -1;
    memset(t->ent + (no - 1) * 128, 0, 128);
    list_gpt(t);
    return 0;
}

static void header(const disktab *t, u8 *h, int second)
{
    memcpy(h, t->hdr, 512);
    u64 last = t->sectors - 1;
    w64(h + 24, second ? last : 1); w64(h + 32, second ? 1 : last);
    w64(h + 72, second ? last - TAB_ENT_LBAS : 2);
    w32(h + 88, crc32(t->ent, TAB_ENT_LBAS * 512));
    w32(h + 16, 0);
    w32(h + 16, crc32(h, g32(h + 12)));
}
static int flush(const sio *d) { return d->flush ? d->flush(d->ctx) : 0; }
static int copy_write(const sio *d, const disktab *t, int second)
{
    u8 h[512];
    header(t, h, second);
    u64 last = t->sectors - 1;
    /* the entries first; until the header is there this copy is invalid and the other one counts */
    if (d->write(d->ctx, second ? last - TAB_ENT_LBAS : 2, TAB_ENT_LBAS, t->ent) || flush(d)) return -1;
    return d->write(d->ctx, second ? last : 1, 1, h) || flush(d) ? -1 : 0;
}
int tab_commit(const sio *d, disktab *t, int fresh)
{
    if (t->kind != TAB_GPT || t->sectors != d->sectors) return -1;
    if (copy_write(d, t, 1) || copy_write(d, t, 0)) return -1;
    if (fresh) {
        u8 m[512];
        memset(m, 0, 512);
        u8 *e = m + 446;
        e[2] = 2; e[4] = 0xEE; e[5] = e[6] = e[7] = 0xFF;
        w32(e + 8, 1); w32(e + 12, t->sectors - 1 > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)(t->sectors - 1));
        m[510] = 0x55; m[511] = 0xAA;
        if (d->write(d->ctx, 0, 1, m) || flush(d)) return -1;
    }
    return 0;
}
int tab_heal(const sio *d, disktab *t)
{
    if (t->kind != TAB_GPT || !t->damaged || t->sectors != d->sectors || g64(t->hdr + (t->damaged == 1 ? 24 : 32)) != d->sectors - 1) return -1;
    int r = copy_write(d, t, t->damaged == 2);
    if (!r) t->damaged = 0;
    return r;
}
