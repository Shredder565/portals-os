/*
 * bcache.c - the block cache: write-back, LRU, with ordered flushing.
 *
 * File systems read and write byte ranges of a blkdev through it (see
 * blk.h). The cache keeps 4 KB blocks (BC_BLOCK bytes of the device,
 * block n = bytes n*4096 ...); BC_BLOCKS of them in memory, allocated once.
 *
 * Writes are write-back: a written block is only marked dirty, with a
 * class that says what it holds:
 *     BC_FATNEW  FAT entries of new clusters  (written first: the end of a chain
 *                exists before a link points to it)
 *     BC_META    other FAT changes, FSInfo     (links: highest sector first)
 *     BC_DATA    file contents
 *     BC_DIR     directory entries            (written last)
 * bc_flush() writes all dirty blocks of a device class by class, with a
 * device flush (barrier) between the classes, so on the disk a FAT chain
 * always exists before a directory entry points to it, and the data is
 * there before the entry gives the file its size: if the machine stops in
 * the middle, the worst left behind is a lost cluster chain (fsck frees
 * it), never a directory entry pointing at free or foreign clusters.
 * The class is kept per sector (a 4 KB block may hold the end of the FAT
 * and the start of the root directory), and each phase writes only the
 * sectors of its class. When a dirty block has to leave the cache early
 * (eviction, BC_SYNC) the lower classes are flushed first, so the order
 * still holds.
 *
 * Big transfers of whole blocks that are not in the cache go straight to
 * or from the caller's buffer (file data of BC_DATA class is written
 * through: it carries no ordering duty towards the FAT, and keeping it out
 * of the cache leaves room for the metadata).
 *
 * The VFS flushes every ~2 s (a kernel thread, fs/vfs.c), on
 * FlushFileBuffers and at shutdown. Callers hold the VFS lock; the cache
 * has its own lock too (sg_lock, recursive) for any other user.
 */
#include "blk.h"

#define BC_BLOCK   4096u
#define BC_BLOCKS  1024u                     /* 4 MB */
#define BC_HASH    2048u

typedef struct bc_ent bc_ent;
#define CLEAN 0xFF
#define MAX_SPB 8                            /* sectors per block (512-byte sectors) */
struct bc_ent {
    blkdev *dev;                             /* NULL = free */
    u64 blk;
    u8 *data;
    u8  dirty;                               /* number of dirty sectors */
    u8  cls[MAX_SPB];                        /* class of each dirty sector, CLEAN if clean */
    bc_ent *hnext;                           /* hash chain */
    bc_ent *prev, *next;                     /* LRU list: head = most recently used */
};

static bc_ent *ents;
static bc_ent *hash_tab[BC_HASH];
static bc_ent *lru_head, *lru_tail;
static u32 n_dirty;
static sg_lock_t bc_lk;
static int bc_ready = 0, bc_failed = 0;
u64 bc_hits, bc_misses, bc_writes_out, bc_direct;   /* statistics (shell "cache", tests) */

static u32 hash_of(blkdev *d, u64 blk) { return (u32)(((u64)(uintptr_t)d >> 4) * 31 + blk * 2654435761u) % BC_HASH; }

static int bc_init(void)
{
    if (bc_ready) return 0;
    if (bc_failed) return -1;
    ents = sg_malloc(sizeof(bc_ent) * BC_BLOCKS);
#ifdef KG_HOST
    u8 *mem = ents ? calloc(BC_BLOCKS, BC_BLOCK) : NULL;
#else
    u8 *mem = ents ? (u8 *)page_alloc(BC_BLOCKS * BC_BLOCK / PAGE_SIZE) : NULL;   /* zeroed, < 4 GB */
#endif
    if (!ents || !mem) { sg_free(ents); ents = NULL; bc_failed = 1; return -1; }
    for (u32 i = 0; i < BC_BLOCKS; i++) {
        ents[i].data = mem + (u64)i * BC_BLOCK;
        ents[i].prev = i ? &ents[i - 1] : NULL;
        ents[i].next = i + 1 < BC_BLOCKS ? &ents[i + 1] : NULL;
    }
    lru_head = &ents[0]; lru_tail = &ents[BC_BLOCKS - 1];
    bc_ready = 1;
    return 0;
}

static void lru_unlink(bc_ent *e)
{
    if (e->prev) e->prev->next = e->next; else lru_head = e->next;
    if (e->next) e->next->prev = e->prev; else lru_tail = e->prev;
    e->prev = e->next = NULL;
}
static void lru_front(bc_ent *e)
{
    if (lru_head == e) return;
    lru_unlink(e);
    e->next = lru_head; e->prev = NULL;
    if (lru_head) lru_head->prev = e; else lru_tail = e;
    lru_head = e;
}
static void hash_remove(bc_ent *e)
{
    for (bc_ent **pp = &hash_tab[hash_of(e->dev, e->blk)]; *pp; pp = &(*pp)->hnext)
        if (*pp == e) { *pp = e->hnext; break; }
    e->hnext = NULL;
}
static bc_ent *lookup(blkdev *d, u64 blk)
{
    for (bc_ent *e = hash_tab[hash_of(d, blk)]; e; e = e->hnext) if (e->dev == d && e->blk == blk) return e;
    return NULL;
}

/* Sectors of block blk that exist on the device (the last block may be short). */
static u32 blk_sectors(blkdev *d, u64 blk, u64 *lba)
{
    u32 spb = BC_BLOCK / d->sector_size;
    *lba = blk * spb;
    if (*lba >= d->sectors) return 0;
    return d->sectors - *lba < spb ? (u32)(d->sectors - *lba) : spb;
}

static u32 spb_of(blkdev *d) { return BC_BLOCK / d->sector_size; }
static int max_cls(bc_ent *e)
{
    int m = -1;
    for (u32 i = 0; i < spb_of(e->dev); i++) if (e->cls[i] != CLEAN && e->cls[i] > m) m = e->cls[i];
    return m;
}

/* Write the dirty sectors of class c (c < 0: all) of a block, in runs. */
static int write_out(bc_ent *e, int c)
{
    u64 lba;
    u32 n = blk_sectors(e->dev, e->blk, &lba), ss = e->dev->sector_size, spb = spb_of(e->dev);
    int err = 0;
    for (u32 i = 0; i < spb; ) {
        if (e->cls[i] == CLEAN || (c >= 0 && e->cls[i] != c)) { i++; continue; }
        u32 j = i;
        while (j < spb && e->cls[j] != CLEAN && (c < 0 || e->cls[j] == c)) j++;
        u32 k = j < n ? j - i : (i < n ? n - i : 0);
        if (k && blk_write(e->dev, lba + i, k, e->data + i * ss)) err = -1;
        for (u32 x = i; x < j; x++) e->cls[x] = CLEAN;
        e->dirty = (u8)(e->dirty - (j - i));
        i = j;
    }
    if (!e->dirty) n_dirty--;
    bc_writes_out++;
    return err;
}
static int has_cls(bc_ent *e, int c)
{
    for (u32 i = 0; i < spb_of(e->dev); i++) if (e->cls[i] == c) return 1;
    return 0;
}

/* Write the dirty blocks of d whose class is below `below` (all: 4), class
 * by class, lowest block first (links: highest first, as chains usually
 * grow upwards), with a device flush after each class. */
static int flush_below(blkdev *d, int below)
{
    int err = 0;
    for (int c = 0; c < below && c <= BC_DIR; c++) {
        int wrote = 0;
        for (;;) {                                       /* lowest block number first (simple selection) */
            bc_ent *best = NULL;
            for (u32 i = 0; i < BC_BLOCKS; i++) {
                bc_ent *e = &ents[i];
                if (e->dirty && (!d || e->dev == d) && has_cls(e, c) && (!best || e->dev < best->dev ||
                    (e->dev == best->dev && (c == BC_META ? e->blk > best->blk : e->blk < best->blk)))) best = e;
            }
            if (!best) break;
            if (write_out(best, c)) err = -1;                    /* (a failed write is dropped, not retried forever) */
            wrote = 1;
        }
        if (wrote) {                                     /* barrier: this class is on the disk before the next */
            if (d) { if (blk_flush(d)) err = -1; }
            else for (int i = 0; i < blk_count(); i++) if (blk_flush(blk_get(i))) err = -1;
        }
    }
    return err;
}

/* A free or least recently used clean block; writes a dirty one out (in order). */
static bc_ent *victim(void)
{
    for (bc_ent *e = lru_tail; e; e = e->prev) if (!e->dev || !e->dirty) return e;
    bc_ent *e = lru_tail;                                /* all dirty: write the oldest */
    if (flush_below(e->dev, max_cls(e)) | write_out(e, -1)) return NULL;
    return e;
}

/* The cached block (read from the disk if `fill`). */
static bc_ent *get(blkdev *d, u64 blk, int fill)
{
    bc_ent *e = lookup(d, blk);
    if (e) { lru_front(e); return e; }
    bc_misses++;
    if (!(e = victim())) return NULL;
    if (e->dev) hash_remove(e);
    e->dev = NULL;
    u64 lba;
    u32 n = blk_sectors(d, blk, &lba);
    if (!n) return NULL;
    if (fill && blk_read(d, lba, n, e->data)) return NULL;
    if (!fill) memset(e->data, 0, BC_BLOCK);
    e->dev = d; e->blk = blk; e->dirty = 0;
    memset(e->cls, CLEAN, sizeof e->cls);
    u32 h = hash_of(d, blk);
    e->hnext = hash_tab[h]; hash_tab[h] = e;
    lru_front(e);
    return e;
}

static int usable(blkdev *d)
{
    return d->sector_size && d->sector_size <= BC_BLOCK && !(BC_BLOCK % d->sector_size) && !bc_init();
}

/* Uncached I/O for devices the cache cannot hold (sector size > 4 KB). */
static int raw_rw(blkdev *d, u64 off, void *buf, u32 len, int write)
{
    u32 ss = d->sector_size;
    u8 *tmp = sg_malloc(ss);
    int err = tmp ? 0 : -1;
    while (!err && len) {
        u64 lba = off / ss;
        u32 in = (u32)(off % ss), k = ss - in < len ? ss - in : len;
        if (!in && k == ss) err = write ? (buf ? blk_write(d, lba, 1, buf) : (memset(tmp, 0, ss), blk_write(d, lba, 1, tmp)))
                                        : blk_read(d, lba, 1, buf);
        else {
            err = blk_read(d, lba, 1, tmp);
            if (!err && write) { if (buf) memcpy(tmp + in, buf, k); else memset(tmp + in, 0, k); err = blk_write(d, lba, 1, tmp); }
            else if (!err) memcpy(buf, tmp + in, k);
        }
        off += k; len -= k; if (buf) buf = (u8 *)buf + k;
    }
    sg_free(tmp);
    return err;
}

int bc_read(blkdev *d, u64 off, void *buf, u32 len)
{
    if (!usable(d)) return raw_rw(d, off, buf, len, 0);
    sg_lock(&bc_lk);
    int err = 0;
    u8 *b = buf;
    while (len && !err) {
        u64 blk = off / BC_BLOCK;
        u32 in = (u32)(off % BC_BLOCK), k = BC_BLOCK - in < len ? BC_BLOCK - in : len;
        bc_ent *e = lookup(d, blk);
        if (!e && !in && len >= 2 * BC_BLOCK) {           /* a run of whole uncached blocks: straight in */
            u32 n = 0;
            while ((u64)(n + 1) * BC_BLOCK <= len && !lookup(d, blk + n) && n < 256) n++;
            u32 spb = BC_BLOCK / d->sector_size;
            if (blk_read(d, blk * spb, n * spb, b)) { err = -1; break; }
            bc_direct++;
            k = n * BC_BLOCK;
        } else {
            if (e) { bc_hits++; lru_front(e); }
            else if (!(e = get(d, blk, 1))) { err = -1; break; }
            memcpy(b, e->data + in, k);
        }
        b += k; off += k; len -= k;
    }
    sg_unlock(&bc_lk);
    return err;
}

int bc_write(blkdev *d, u64 off, const void *buf, u32 len, int flags)
{
    if (!usable(d)) return raw_rw(d, off, (void *)buf, len, 1);
    int cls = flags & 3, sync = flags & BC_SYNC;
    sg_lock(&bc_lk);
    int err = 0;
    const u8 *b = buf;
    while (len && !err) {
        u64 blk = off / BC_BLOCK;
        u32 in = (u32)(off % BC_BLOCK), k = BC_BLOCK - in < len ? BC_BLOCK - in : len;
        bc_ent *e = lookup(d, blk);
        if (!e && !in && len >= BC_BLOCK && cls == BC_DATA && b && !sync) {   /* file data: write through */
            u32 n = 0;
            while ((u64)(n + 1) * BC_BLOCK <= len && !lookup(d, blk + n) && n < 256) n++;
            u32 spb = BC_BLOCK / d->sector_size;
            u64 lba = blk * spb;
            u32 cnt = n * spb;
            if (lba + cnt > d->sectors) cnt = lba < d->sectors ? (u32)(d->sectors - lba) : 0;
            if (blk_write(d, lba, cnt, b)) { err = -1; break; }
            bc_direct++;
            k = n * BC_BLOCK;
        } else {
            if (!e && !(e = get(d, blk, !(in == 0 && k == BC_BLOCK)))) { err = -1; break; }
            if (b) memcpy(e->data + in, b, k); else memset(e->data + in, 0, k);
            if (!e->dirty) n_dirty++;
            for (u32 x = in / d->sector_size; x <= (in + k - 1) / d->sector_size; x++) {
                if (e->cls[x] == CLEAN) { e->cls[x] = (u8)cls; e->dirty++; }
                else if (cls > e->cls[x]) e->cls[x] = (u8)cls;     /* several kinds in one sector: the later class */
            }
            if (sync && (flush_below(d, max_cls(e)) | write_out(e, -1))) err = -1;
        }
        if (b) b += k;
        off += k; len -= k;
    }
    sg_unlock(&bc_lk);
    return err;
}

int bc_flush(blkdev *d)
{
    if (!bc_ready) return d ? blk_flush(d) : 0;
    sg_lock(&bc_lk);
    int err = n_dirty ? flush_below(d, BC_DIR + 1) : 0;
    if (d && blk_flush(d)) err = -1;
    sg_unlock(&bc_lk);
    return err;
}

void bc_drop(blkdev *d)
{
    if (!bc_ready) return;
    sg_lock(&bc_lk);
    flush_below(d, BC_DIR + 1);
    for (u32 i = 0; i < BC_BLOCKS; i++)
        if (ents[i].dev == d) { hash_remove(&ents[i]); ents[i].dev = NULL; }
    sg_unlock(&bc_lk);
}

/* S3: nobody uses the cache (or the disks through it) until it is let go. */
void bc_hold(int on) { if (on) { sg_lock(&bc_lk); blk_hold(1); } else { blk_hold(0); sg_unlock(&bc_lk); } }

u32 bc_dirty_count(void) { return n_dirty; }
