/*
 * test_ntfscut.c - power cuts while Portals writes NTFS, on the build machine.
 *
 *   test_ntfscut IMAGE WORKDIR safe|full [SEED]
 *
 * IMAGE is a fresh NTFS volume (mkntfs). The disk is held in memory and every
 * write and device flush is logged while file work goes through the VFS; after
 * every single VFS call the whole tree (paths, sizes, contents) is noted. Then
 * the disk is rebuilt as a power cut would have left it:
 *   - after every write (every prefix of the log),
 *   - with that last write torn (only some of its sectors),
 *   - with an arbitrary part of the sectors written since the last device
 *     flush (a disk may reorder what was not flushed), several random choices,
 * and mounted again with fs/ntfs.c. For each of them:
 *   1. the volume must mount read-write (recovered), and be clean afterwards;
 *   2. its tree must be exactly the one after some whole number of operations:
 *      not older than the last completed sync, not newer than the cut;
 *   3. a second power cut in the middle of the recovery (every write of it for
 *      some cuts) must end in the same state;
 *   4. every distinct volume that comes out (equal ones are recognised by a
 *      hash over all clusters in use) is given to ntfscheck.py --clean,
 *      ntfsfix -n and ntfs-3g, whose view of the tree must be the same.
 * Also leaves WORKDIR/pending.img: a volume with a commit that recovery has to
 * finish (run-host.sh lets others change it first: then we must refuse).
 * Prints PASS/FAIL lines; exits 1 on failure.
 */
#include "../../fs/fs.h"
#include "../../fs/ntfs_journal.h"
#include <stdarg.h>
#include <dirent.h>
#include <sys/stat.h>

static int failures;
static void check(int ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("%s ", ok ? "PASS" : "FAIL");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    fflush(stdout);
    if (!ok) failures++;
}

/* ---- the disk ------------------------------------------------------------------------ */
typedef struct { u64 lba; u32 n; u8 *data, *old; } wr_t;       /* data NULL: a flush */
typedef struct { wr_t *w; size_t n, cap; } wlog;
static u8 *disk, *state;
static u64 disk_bytes;
static wlog work, rec;                                          /* the workload's writes; the recovery's */
static int recording;

static void add(wlog *l, u64 lba, u32 n, const void *data, const u8 *old)
{
    if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 1024; l->w = realloc(l->w, l->cap * sizeof *l->w); }
    wr_t *w = &l->w[l->n++];
    w->lba = lba; w->n = n; w->data = w->old = NULL;
    if (data) { w->data = malloc((size_t)n * 512); memcpy(w->data, data, (size_t)n * 512); }
    if (old) { w->old = malloc((size_t)n * 512); memcpy(w->old, old, (size_t)n * 512); }
}
static void clear(wlog *l) { for (size_t i = 0; i < l->n; i++) { free(l->w[i].data); free(l->w[i].old); } l->n = 0; }
static int m_read(blkdev *d, u64 lba, u32 n, void *buf) { memcpy(buf, (u8 *)d->priv + lba * 512, (size_t)n * 512); return 0; }
static int m_write(blkdev *d, u64 lba, u32 n, const void *buf)
{
    u8 *at = (u8 *)d->priv + lba * 512;
    if (d->priv == state) add(&rec, lba, n, buf, at);
    else if (recording) add(&work, lba, n, buf, NULL);
    memcpy(at, buf, (size_t)n * 512);
    return 0;
}
static int m_flush(blkdev *d)
{
    if (d->priv == state) add(&rec, 0, 0, NULL, NULL);
    else if (recording) add(&work, 0, 0, NULL, NULL);
    return 0;
}
static void setup(blkdev *b, const char *name, u8 *mem)
{
    memset(b, 0, sizeof *b);
    strcpy(b->name, name);
    b->sector_size = 512; b->sectors = disk_bytes / 512;
    b->read = m_read; b->write = m_write; b->flush = m_flush; b->priv = mem;
}

/* ---- a tree as text: "path size crc" lines, sorted ---------------------------------------- */
typedef struct { char **l; int n, cap; } lines_t;
static void line_add(lines_t *t, const char *path, int dir, u64 size, u32 crc)
{
    if (t->n == t->cap) { t->cap = t->cap ? t->cap * 2 : 256; t->l = realloc(t->l, (size_t)t->cap * sizeof *t->l); }
    char *s = malloc(strlen(path) + 48);
    if (dir) sprintf(s, "%s/", path); else sprintf(s, "%s %llu %08x", path, (unsigned long long)size, crc);
    t->l[t->n++] = s;
}
static int cmpstr(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static char *lines_text(lines_t *t)
{
    qsort(t->l, (size_t)t->n, sizeof *t->l, cmpstr);
    size_t len = 1;
    for (int i = 0; i < t->n; i++) len += strlen(t->l[i]) + 1;
    char *s = malloc(len), *o = s;
    for (int i = 0; i < t->n; i++) { size_t k = strlen(t->l[i]); memcpy(o, t->l[i], k); o += k; *o++ = '\n'; free(t->l[i]); }
    *o = 0;
    free(t->l);
    return s;
}
static int walk_fs(void *vol, const fs_node *dir, const char *prefix, lines_t *out)
{
    u64 pos = 0; vfs_info info; fs_node n;
    int e;
    while (!(e = ntfs_fs.readdir(vol, dir, &pos, &info, &n))) {
        char p[1100];
        snprintf(p, sizeof p, "%s%s%s", prefix, *prefix ? "/" : "", info.name);
        if (n.attr & VFS_ATTR_DIRECTORY) { line_add(out, p, 1, 0, 0); if ((e = walk_fs(vol, &n, p, out))) return e; continue; }
        static u8 buf[1 << 17];
        u32 crc = 0, got; u64 off = 0;
        while (!(e = ntfs_fs.read(vol, &n, off, buf, sizeof buf, &got)) && got) { crc = blk_crc32(buf, got, crc); off += got; }
        if (e || off != n.size) return -1;
        line_add(out, p, 0, off, crc);
    }
    return e == VFS_E_NO_MORE_FILES ? 0 : e;
}
static char *tree_of(void *vol)
{
    lines_t t = { 0 };
    fs_node root;
    ntfs_fs.root(vol, &root);
    if (walk_fs(vol, &root, "", &t)) line_add(&t, "(error while reading the tree)", 1, 0, 0);
    return lines_text(&t);
}
static void walk_host(const char *base, const char *prefix, lines_t *out)
{
    char p[2300], full[4400];
    snprintf(full, sizeof full, "%s/%s", base, prefix);
    DIR *d = opendir(full);
    for (struct dirent *de; d && (de = readdir(d)); ) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        snprintf(p, sizeof p, "%s%s%s", prefix, *prefix ? "/" : "", de->d_name);
        snprintf(full, sizeof full, "%s/%s", base, p);
        struct stat st;
        if (stat(full, &st)) { line_add(out, "(stat failed)", 1, 0, 0); continue; }
        if (S_ISDIR(st.st_mode)) { line_add(out, p, 1, 0, 0); walk_host(base, p, out); continue; }
        static u8 buf[1 << 17];
        u32 crc = 0; u64 off = 0; size_t got;
        FILE *f = fopen(full, "rb");
        while (f && (got = fread(buf, 1, sizeof buf, f)) > 0) { crc = blk_crc32(buf, got, crc); off += got; }
        if (f) fclose(f);
        line_add(out, p, 0, off, crc);
    }
    if (d) closedir(d);
}

/* ---- the history: the tree after every VFS call ----------------------------------------------- */
typedef struct { char *tree; size_t begun, done; } snap_t;      /* log positions: the call started / returned */
static snap_t *snaps;
static int nsnaps;
static struct { size_t at; int snap; } syncs[8192];            /* from log position at on, snapshot snap is durable */
static int nsyncs;
static size_t call_start;
static blkdev mem;
static void snap(void)
{
    snaps = realloc(snaps, (size_t)(nsnaps + 1) * sizeof *snaps);
    lines_t t = { 0 };
    /* read through the mounted volume (what programs see) */
    vfs_dir *stack[16]; char pre[16][600]; int sp = 0;
    recording = 0;
    vfs_opendir("C:\\", &stack[0]); pre[0][0] = 0;
    while (sp >= 0) {
        vfs_info info;
        if (vfs_readdir(stack[sp], &info)) { vfs_closedir(stack[sp--]); continue; }
        char p[1200], w[1300];
        snprintf(p, sizeof p, "%s%s%s", pre[sp], *pre[sp] ? "/" : "", info.name);
        snprintf(w, sizeof w, "C:\\%s", p);
        if (info.attr & VFS_ATTR_DIRECTORY) {
            line_add(&t, p, 1, 0, 0);
            if (sp == 15 || strlen(p) > 599 || vfs_opendir(w, &stack[sp + 1])) { line_add(&t, "(cannot open a folder)", 1, 0, 0); continue; }
            strcpy(pre[++sp], p);
            continue;
        }
        static u8 buf[1 << 17];
        vfs_file *f; u32 crc = 0, got = 0; u64 off = 0;
        if (vfs_open(w, VFS_READ, VFS_OPEN_EXISTING, 0, &f)) { line_add(&t, "(cannot open a file)", 1, 0, 0); continue; }
        while (!vfs_read(f, buf, sizeof buf, &got) && got) { crc = blk_crc32(buf, got, crc); off += got; }
        vfs_close(f);
        line_add(&t, p, 0, off, crc);
    }
    recording = 1;
    snaps[nsnaps++] = (snap_t){ lines_text(&t), call_start, work.n };
    call_start = work.n;
}
static void synced(void) { if (nsyncs < 8192) { syncs[nsyncs].at = work.n; syncs[nsyncs++].snap = nsnaps - 1; } }

/* ---- the workload --------------------------------------------------------------------------------- */
static u32 rng;
static u32 rnd(u32 n) { rng = rng * 1664525u + 1013904223u; return n ? (rng >> 8) % n : 0; }
static u8 blob[300000];
static int errs, refused;
static int did(int e) { if (e == VFS_E_NOT_SUPPORTED) refused++; else if (e) { if (!errs++) printf("   the first unexpected error: %d in call %d\n", e, nsnaps); } return e; }
static void put(const char *path, u32 len)
{
    vfs_file *f;
    int e = vfs_open(path, VFS_READ | VFS_WRITE, VFS_CREATE_ALWAYS, 0, &f);
    snap();
    if (e && e != VFS_E_ALREADY_EXISTS) { did(e); return; }
    u32 done;
    if (len) { did(vfs_write(f, blob + rnd(1000), len, &done)); snap(); }
    vfs_close(f);
}
static void append(const char *path, u64 at, u32 len)
{
    vfs_file *f; u32 done;
    if (vfs_open(path, VFS_READ | VFS_WRITE, VFS_OPEN_EXISTING, 0, &f)) return;
    if (at == ~0ull) vfs_seek(f, 0, VFS_SEEK_END, NULL); else vfs_seek(f, (long long)at, VFS_SEEK_SET, NULL);
    did(vfs_write(f, blob + rnd(1000), len, &done)); snap();
    vfs_close(f);
}
static void resize(const char *path, u64 size)
{
    vfs_file *f;
    if (vfs_open(path, VFS_READ | VFS_WRITE, VFS_OPEN_EXISTING, 0, &f)) return;
    did(vfs_truncate(f, size)); snap();
    vfs_close(f);
}
/* mkdir, delete, rename, attributes: a sync after each, as the VFS did itself until it left that to its flusher; every
 * fourth goes without one, so that several operations share a commit and only an older state is certain */
static u32 n_changed;
static void changed(int e) { int r = did(e), now = ++n_changed % 4 != 0; if (!r && now) r = did(vfs_sync()); snap(); if (!r && now) synced(); }
static void sync_all(void) { int r = did(vfs_sync()); snap(); if (!r) synced(); }
static void mkd(const char *p) { changed(vfs_mkdir(p)); }
static void del(const char *p) { changed(vfs_delete(p)); }
static void mv(const char *a, const char *b) { changed(vfs_rename(a, b, 1)); }

static void workload(int full)
{
    char p[300], q[300];
    vfs_info have_dir;                                            /* (run-host.sh makes it: "safe" cannot create in a large root folder) */
    if (vfs_stat("C:\\Dir", &have_dir)) mkd("C:\\Dir");
    mkd("C:\\Dir\\Sub");
    put("C:\\Dir\\small.txt", 100);                               /* resident */
    put("C:\\Dir\\big.bin", 70000);                               /* clusters */
    sync_all();
    append("C:\\Dir\\small.txt", ~0ull, 300);
    append("C:\\Dir\\small.txt", ~0ull, 5000);                    /* resident -> clusters */
    append("C:\\Dir\\big.bin", ~0ull, 33333);
    resize("C:\\Dir\\big.bin", 5000);                             /* cut in the middle of a cluster ... */
    append("C:\\Dir\\big.bin", 6000, 3000);                       /* ... and written behind the cut */
    sync_all();
    resize("C:\\Dir\\big.bin", 200000);
    append("C:\\Dir\\big.bin", 150000, 1000);                     /* a gap that must read as zeros */
    put("C:\\Dir\\big.bin", 40000);                               /* emptied and written again */
    del("C:\\Dir\\small.txt");                                    /* its clusters are free: ... */
    put("C:\\Dir\\reuse1.bin", 9000); put("C:\\Dir\\reuse2.bin", 90000);   /* ... who gets them? */
    sync_all();
    mv("C:\\Dir\\big.bin", "C:\\Dir\\Sub\\moved to another folder.bin");
    mv("C:\\Dir\\reuse1.bin", "C:\\Dir\\reuse2.bin");             /* replaces */
    changed(vfs_set_attr("C:\\Dir\\reuse2.bin", VFS_ATTR_READONLY));
    changed(vfs_set_attr("C:\\Dir\\reuse2.bin", VFS_ATTR_ARCHIVE));
    if (full) {
        /* a folder that outgrows its root and splits; the MFT grows; much of it in one commit */
        mkd("C:\\Many");
        for (int i = 0; i < 90; i++) { snprintf(p, sizeof p, "C:\\Many\\a file with a rather long name to fill the index %03d.txt", (i * 37) % 90); put(p, i % 7 ? 40 : 3000); if (i % 30 == 29) sync_all(); }
        for (int i = 0; i < 90; i++) if (i % 5) { snprintf(p, sizeof p, "C:\\Many\\a file with a rather long name to fill the index %03d.txt", i); if (i % 4 == 2) resize(p, 0); else if (i % 4) del(p); }
        for (int i = 0; i < 30; i++) { snprintf(p, sizeof p, "C:\\Many\\a file with a rather long name to fill the index %03d.txt", i * 5 % 90); snprintf(q, sizeof q, "C:\\Dir\\Sub\\m%02d", i); if (i < 18 && i % 6 == 0) mv(p, q); }
        sync_all();
    }
    /* random work */
    for (int i = 0; i < (full ? 220 : 120); i++) {
        snprintf(p, sizeof p, "C:\\%s\\r%02u%s", rnd(2) ? "Dir" : "Dir\\Sub", rnd(full ? 24 : 5), rnd(2) ? ".dat" : "");
        snprintf(q, sizeof q, "C:\\%s\\r%02u.dat", rnd(2) ? "Dir" : "Dir\\Sub", rnd(full ? 24 : 5));
        vfs_info info;
        int have = !vfs_stat(p, &info);
        switch (rnd(9)) {
        case 0: case 1: case 2: put(p, rnd(4) ? rnd(3000) : rnd(60000)); break;
        case 3: if (have) append(p, ~0ull, 1 + rnd(20000)); break;
        case 4: if (have) resize(p, rnd((u32)info.size + 1)); break;
        case 5: if (have) append(p, info.size + rnd(9000), 1 + rnd(9000)); break;
        case 6: if (have) del(p); break;
        case 7: if (have && strcmp(p, q)) mv(p, q); break;
        case 8: sync_all(); break;
        }
    }
    sync_all();
}

/* ---- clusters in use: the hash that recognises equal volumes ------------------------------------------ */
static u32 le32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }
static u64 image_hash(const u8 *im)
{
    u32 cs = (u32)(im[11] | im[12] << 8) * im[13], rs = im[64] < 128 ? im[64] * cs : 1u << (256 - im[64]);
    const u8 *r = im + (u64)le32(im + 48) * cs + 6 * rs, *a = r + (r[20] | r[21] << 8);
    while (le32(a) != 0x80) a += le32(a + 4);
    const u8 *m = a + (a[32] | a[33] << 8);
    int ls = m[0] & 15, os = m[0] >> 4;
    u64 lcn = 0;
    for (int i = 0; i < os; i++) lcn |= (u64)m[1 + ls + i] << (8 * i);      /* $Bitmap: one run on these volumes */
    const u8 *bm = im + lcn * cs;
    u64 h = 0xcbf29ce484222325ull;
    for (u64 c = 0; c < disk_bytes / cs; c++) {
        if (!(bm[c / 8] >> (c % 8) & 1)) continue;
        h = (h ^ c) * 0x100000001b3ull;
        for (u32 i = 0; i < cs; i += 8) { u64 w; memcpy(&w, im + c * cs + i, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    }
    return h;
}

static int image_dirty(const u8 *im)                            /* $Volume's flag, in $MFT and the same in $MFTMirr */
{
    u32 cs = (u32)(im[11] | im[12] << 8) * im[13], rs = im[64] < 128 ? im[64] * cs : 1u << (256 - im[64]);
    const u8 *r = im + (u64)le32(im + 48) * cs + 3 * rs, *a = r + (r[20] | r[21] << 8);
    if (memcmp(r, im + (u64)le32(im + 56) * cs + 3 * rs, rs)) return 0;
    while (le32(a) != 0x70) a += le32(a + 4);
    return a[(a[20] | a[21] << 8) + 10] & 1;
}

/* ---- one power cut -------------------------------------------------------------------------------------- */
static const char *workdir;
static int n_cuts, n_replayed, n_bad, n_double, n_distinct, n_tools_bad, saved_pending;
static u64 *seen; static int nseen;
static blkdev cut;

static void bad(const char *what, size_t at, const char *kind)
{
    if (n_bad++ < 3) {
        printf("   cut after write %zu of %zu (%s): %s\n", at + 1, work.n, kind, what);
        char p[600];
        snprintf(p, sizeof p, "%s/first-bad-ntfs.img", workdir);
        FILE *f = n_bad == 1 ? fopen(p, "wb") : NULL;
        if (f) { fwrite(state, 1, disk_bytes, f); fclose(f); }
    }
}

static void tools(const char *tree)
{
    char img[500], cmd[1600], line[600];
    snprintf(img, sizeof img, "%s/cut.img", workdir);
    FILE *f = fopen(img, "wb");
    fwrite(state, 1, disk_bytes, f);
    fclose(f);
    n_distinct++;
    int ok = 1;
    snprintf(cmd, sizeof cmd, "python3 -I ntfscheck.py '%s' --clean 2>&1", img);
    FILE *p = popen(cmd, "r");
    char first[600] = "";
    while (fgets(line, sizeof line, p)) if (strstr(line, "ERROR") && !*first) snprintf(first, sizeof first, "%s", line);
    if (pclose(p)) { ok = 0; if (n_tools_bad < 3) printf("   ntfscheck.py: %s", first); }
    snprintf(cmd, sizeof cmd, "ntfsfix -n '%s' 2>&1", img);
    p = popen(cmd, "r");
    first[0] = 0;
    while (fgets(line, sizeof line, p)) if (strcasestr(line, "dirty") || strcasestr(line, "corrupt") || strcasestr(line, "error") || strcasestr(line, "fail") || strcasestr(line, "mismatch")) snprintf(first, sizeof first, "%s", line);
    if (pclose(p) || *first) { ok = 0; if (n_tools_bad < 3) printf("   ntfsfix -n: %s", first); }
    snprintf(cmd, sizeof cmd, "ntfs-3g -o ro '%s' '%s/cut.mnt' 2>&1", img, workdir);
    if (system(cmd)) { ok = 0; if (n_tools_bad < 3) printf("   ntfs-3g cannot mount it\n"); }
    else {
        char mnt[600];
        snprintf(mnt, sizeof mnt, "%s/cut.mnt", workdir);
        lines_t t = { 0 };
        walk_host(mnt, "", &t);
        char *s = lines_text(&t);
        if (strcmp(s, tree)) {
            ok = 0;
            if (n_tools_bad < 3) {
                char fa[600]; snprintf(fa, sizeof fa, "%s/tree.ntfs3g", workdir); FILE *o = fopen(fa, "w"); fputs(s, o); fclose(o);
                snprintf(fa, sizeof fa, "%s/tree.ours", workdir); o = fopen(fa, "w"); fputs(tree, o); fclose(o);
                printf("   ntfs-3g sees another tree (tree.ntfs3g, tree.ours)\n");
            }
        }
        free(s);
        snprintf(cmd, sizeof cmd, "umount '%s' 2>/dev/null || fusermount -u '%s'", mnt, mnt);
        if (system(cmd)) printf("   cannot unmount\n");
    }
    if (!ok) n_tools_bad++;
}

/* Mount `state`: the tree (malloc'd), NULL if it is not writable or not clean afterwards. */
static char *recover(char *why, size_t n)
{
    void *vol;
    clear(&rec);
    setup(&cut, "cut", state);
    if (ntfs_fs.mount(&cut, &vol)) { snprintf(why, n, "does not mount"); return NULL; }
    char *t = tree_of(vol);
    if (!ntfs_fs.can_write(vol)) { snprintf(why, n, "%s", ntfs_write_status(vol)); free(t); t = NULL; }
    ntfs_fs.unmount(vol);
    return t;
}
static void undo_recovery(size_t keep)
{
    while (rec.n > keep) { wr_t *w = &rec.w[--rec.n]; if (w->data) memcpy(state + w->lba * 512, w->old, (size_t)w->n * 512); free(w->data); free(w->old); }
}

static void one_cut(size_t at, const char *kind, int again)
{
    char why[300];
    n_cuts++;
    if (!saved_pending && n_cuts > 200 && image_dirty(state)) {
        /* for run-host.sh: a cut that recovery has to finish */
        u8 *copy = malloc(disk_bytes);
        memcpy(copy, state, disk_bytes);
        u64 r0 = nj_replays; size_t n0;
        char *t = recover(why, sizeof why);
        n0 = rec.n;
        free(t);
        undo_recovery(0);
        /* and it must be in the middle of the changes in place: with a damaged journal it cannot be finished */
        int half = 0;
        for (u64 o = 0; t && nj_replays > r0 && n0 > 16 && o < disk_bytes; o += 512)
            if (!memcmp(state + o, "PNTFSJB1", 8)) {
                state[o + 2000] ^= 0x55;
                char *t3 = recover(why, sizeof why);
                half = !t3;
                free(t3);
                undo_recovery(0);
                state[o + 2000] ^= 0x55;
                break;
            }
        t = NULL;
        if (half) {
            char p[600];
            snprintf(p, sizeof p, "%s/pending.img", workdir);
            FILE *f = fopen(p, "wb"); fwrite(copy, 1, disk_bytes, f); fclose(f);
            saved_pending = 1;
        }
        free(t);
        undo_recovery(0);
        if (memcmp(copy, state, disk_bytes)) bad("test bug: undo", at, kind);
        free(copy);
    }
    u64 r0 = nj_replays;
    char *t = recover(why, sizeof why);
    int replayed = nj_replays != r0;
    n_replayed += replayed;
    if (!t) { bad(why, at, kind); undo_recovery(0); return; }
    int from = 0, to = 0, k;
    for (int i = 0; i < nsyncs && syncs[i].at <= at + 1; i++) from = syncs[i].snap;
    while (to + 1 < nsnaps && snaps[to + 1].begun <= at) to++;
    for (k = from; k <= to; k++) if (!strcmp(snaps[k].tree, t)) break;
    if (k > to) {
        snprintf(why, sizeof why, "the tree is none of those after operation %d .. %d", from, to);
        if (!n_bad) {
            char fa[600]; snprintf(fa, sizeof fa, "%s/tree.cut", workdir); FILE *o = fopen(fa, "w"); fputs(t, o); fclose(o);
            snprintf(fa, sizeof fa, "%s/tree.from", workdir); o = fopen(fa, "w"); fputs(snaps[from].tree, o); fclose(o);
            snprintf(fa, sizeof fa, "%s/tree.to", workdir); o = fopen(fa, "w"); fputs(snaps[to].tree, o); fclose(o);
        }
        bad(why, at, kind);
    }
    u64 h = image_hash(state);
    int known = 0;
    for (int i = 0; i < nseen && !known; i++) known = seen[i] == h;
    if (!known) { seen = realloc(seen, (size_t)(nseen + 1) * sizeof *seen); seen[nseen++] = h; tools(t); }
    /* the power fails again during the recovery */
    size_t total = rec.n;
    if (again && total) {
        wlog first = rec;                                       /* keep its writes */
        memset(&rec, 0, sizeof rec);
        for (size_t stop = total; stop-- > 0; ) {
            /* take back write `stop`: the disk as after the writes before it */
            wr_t *w = &first.w[stop];
            if (!w->data) continue;
            memcpy(state + w->lba * 512, w->old, (size_t)w->n * 512);
            char *t2 = recover(why, sizeof why);
            n_double++;
            if (!t2) bad(why, at, "and again in the recovery");
            else if (strcmp(t, t2)) bad("another tree after a second cut", at, kind);
            else if (image_hash(state) != h) {                  /* same tree; the flag record's sequence number may differ */
                u64 h2 = image_hash(state); int kn = 0;
                for (int i = 0; i < nseen && !kn; i++) kn = seen[i] == h2;
                if (!kn && n_distinct < 100000) { seen = realloc(seen, (size_t)(nseen + 1) * sizeof *seen); seen[nseen++] = h2; tools(t2); }
            }
            free(t2);
            undo_recovery(0);
        }
        clear(&rec);
        rec = first;
        for (size_t i = 0; i < rec.n; i++) { free(rec.w[i].data); free(rec.w[i].old); }   /* already taken back */
        rec.n = 0;
    }
    undo_recovery(0);
    free(t);
}

static void replay(const u8 *orig)
{
    state = malloc(disk_bytes);
    memcpy(state, orig, disk_bytes);
    size_t barrier = 0;                                         /* writes before it are on the disk for sure */
    int nw = 0;
    for (size_t i = 0; i < work.n; i++) {
        wr_t *w = &work.w[i];
        if (!w->data) { barrier = i + 1; continue; }
        nw++;
        /* a. every sector written since the last flush made it or not, at random */
        for (int v = 0; v < 2; v++) {
            wlog und = { 0 };
            for (size_t k = barrier; k < i; k++) {              /* take back some of the window's sectors: need the older contents */
                wr_t *x = &work.w[k];
                if (!x->data) continue;
                add(&und, x->lba, x->n, x->data, state + x->lba * 512);
            }
            /* rebuild the window from its start: old contents first (backwards), then a random choice */
            static u8 *base; static size_t base_at = ~(size_t)0; static u64 base_sum;
            (void)base_sum;
            if (base_at != barrier) {                           /* the disk at the last flush */
                if (!base) { base = malloc(disk_bytes); memcpy(base, orig, disk_bytes); base_at = 0; }
                for (size_t k = base_at; k < barrier; k++) if (work.w[k].data) memcpy(base + work.w[k].lba * 512, work.w[k].data, (size_t)work.w[k].n * 512);
                base_at = barrier;
            }
            for (size_t k = barrier; k <= i; k++) if (work.w[k].data) memcpy(state + work.w[k].lba * 512, base + work.w[k].lba * 512, (size_t)work.w[k].n * 512);
            u32 keep = v ? 20 : 80;                             /* percent */
            for (size_t k = barrier; k <= i; k++)
                for (u32 s = 0; work.w[k].data && s < work.w[k].n; s++)
                    if (rnd(100) < keep) memcpy(state + (work.w[k].lba + s) * 512, work.w[k].data + s * 512, 512);
            one_cut(i, "sectors since the last flush in any order", 0);
            for (size_t k = barrier; k <= i; k++) if (work.w[k].data) memcpy(state + work.w[k].lba * 512, base + work.w[k].lba * 512, (size_t)work.w[k].n * 512);
            for (size_t k = barrier; k < i; k++) if (work.w[k].data) memcpy(state + work.w[k].lba * 512, work.w[k].data, (size_t)work.w[k].n * 512);
            clear(&und); free(und.w);
        }
        /* b. the last write torn */
        if (w->n > 1) {
            u8 *old = malloc((size_t)w->n * 512);
            memcpy(old, state + w->lba * 512, (size_t)w->n * 512);
            u32 half = 1 + rnd(w->n - 1);
            memcpy(state + w->lba * 512, w->data, (size_t)half * 512);
            one_cut(i, "last write torn", 0);
            memcpy(state + w->lba * 512, old, (size_t)w->n * 512);
            free(old);
        }
        /* c. the prefix */
        memcpy(state + w->lba * 512, w->data, (size_t)w->n * 512);
        one_cut(i, "every write up to here", nw % 11 == 0);
    }
}

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: test_ntfscut IMAGE WORKDIR safe|full [SEED]\n"); return 2; }
    workdir = argv[2];
    int full = !strcmp(argv[3], "full");
    rng = argc > 4 ? (u32)atoi(argv[4]) : 1;
    ntfs_write_mode = full ? NTFS_WRITE_FULL : NTFS_WRITE_SAFE;
    char mnt[600];
    snprintf(mnt, sizeof mnt, "%s/cut.mnt", workdir);
    mkdir(mnt, 0755);
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    fseek(f, 0, SEEK_END); disk_bytes = (u64)ftell(f); fseek(f, 0, SEEK_SET);
    disk = malloc(disk_bytes);
    u8 *orig = malloc(disk_bytes);
    if (fread(disk, 1, disk_bytes, f) != disk_bytes) return 2;
    fclose(f);
    memcpy(orig, disk, disk_bytes);
    for (u32 i = 0, x = 7; i < sizeof blob; i++) { x = x * 1103515245 + 12345; blob[i] = (u8)(x >> 16); }

    setup(&mem, "mem0", disk);
    blk_register(&mem);
    vfs_init();
    vfs_volinfo vi;
    int ve = vfs_volume_info('C', &vi);
    check(!ve && !strcmp(vi.fs_name, "NTFS") && !vi.read_only, "NTFS mounted read-write (%s, %u bytes per cluster)", argv[3], vi.cluster_size);
    recording = 1;
    snap(); synced();
    workload(full);
    recording = 0;
    size_t writes = 0;
    for (size_t i = 0; i < work.n; i++) writes += work.w[i].data != NULL;
    check(!errs, "workload: %d operations, %d syncs, %llu commits, %zu disk writes, %zu flushes (%d refused in this mode)", nsnaps, nsyncs,
          (unsigned long long)nj_commits, writes, work.n - writes, refused);
    replay(orig);
    check(!n_bad, "%d power cuts (every write, torn, reordered between flushes): each volume mounts read-write with a whole number of operations (%d replays, %d bad)", n_cuts, n_replayed, n_bad);
    check(!n_bad && n_double > 100, "%d second power cuts during a recovery: the same state again", n_double);
    check(!n_tools_bad, "%d distinct volumes: ntfscheck.py --clean, ntfsfix -n and ntfs-3g (same tree) agree on every one (%d bad)", n_distinct, n_tools_bad);
    check(saved_pending, "a volume with an unfinished commit saved for the refusal tests");
    f = fopen(argv[1], "wb"); fwrite(disk, 1, disk_bytes, f); fclose(f);
    printf("ntfscut: %d failure(s)\n", failures);
    return failures != 0;
}
