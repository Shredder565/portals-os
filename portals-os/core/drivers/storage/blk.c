/*
 * blk.c - the list of block devices, and partitions as block devices.
 */
#include "blk.h"

#define MAX_BLK 64
static blkdev *devs[MAX_BLK];
static int n_devs;

int blk_count(void) { return n_devs; }
blkdev *blk_get(int i) { return i >= 0 && i < n_devs ? devs[i] : NULL; }

/* The disk drivers do one request at a time through one bounce buffer. The block cache's lock keeps its own requests
 * apart, but others come around it (setup writes to the disk itself while the cache is being flushed): so every disk
 * has a lock here. Partitions need none, their requests come here again for the disk. */
static void disk_lock(blkdev *d) { if (!d->parent) sg_lock(&d->lk); }
static void disk_unlock(blkdev *d) { if (!d->parent) sg_unlock(&d->lk); }
void blk_hold(int on)
{
    for (int i = 0; i < n_devs; i++) {                       /* (a stick may have come or gone in between) */
        blkdev *d = devs[i];
        if (on && !d->held) { disk_lock(d); d->held = 1; }
        else if (!on && d->held) { d->held = 0; disk_unlock(d); }
    }
}

int blk_read(blkdev *d, u64 lba, u32 count, void *buf)
{
    if (lba + count > d->sectors || lba + count < lba) return -1;
    if (!count) return 0;
    disk_lock(d);
    int r = d->read(d, lba, count, buf);
    disk_unlock(d);
    return r;
}

int blk_write(blkdev *d, u64 lba, u32 count, const void *buf)
{
    if (lba + count > d->sectors || lba + count < lba) return -1;
    if (!count) return 0;
    /* what blk_flush has to do something about: set before (a flush now does not cover this write) and after it */
    for (blkdev *p = d; p; p = p->parent) __atomic_store_n(&p->unflushed, 1, __ATOMIC_SEQ_CST);
    disk_lock(d);
    int r = d->write(d, lba, count, buf);
    disk_unlock(d);
    for (blkdev *p = d; p; p = p->parent) __atomic_store_n(&p->unflushed, 1, __ATOMIC_SEQ_CST);
    return r;
}

/* A device flush takes milliseconds: none if nothing was written since the last one. */
int blk_flush(blkdev *d)
{
    if (!d->flush || !__atomic_exchange_n(&d->unflushed, 0, __ATOMIC_SEQ_CST)) return 0;
    disk_lock(d);
    int r = d->flush(d);
    disk_unlock(d);
    if (r) __atomic_store_n(&d->unflushed, 1, __ATOMIC_SEQ_CST);
    return r;
}

#ifndef KG_HOST
/* ---- the kapi side: export ours, wrap other drivers' block devices ---- */
static int k_read(blockdev_t *bd, u64 lba, u32 n, void *buf) { return blk_read(bd->priv, lba, n, buf); }
static int k_write(blockdev_t *bd, u64 lba, u32 n, const void *buf) { return blk_write(bd->priv, lba, n, buf); }
static int f_read(blkdev *d, u64 lba, u32 n, void *buf) { blockdev_t *b = d->priv; return b->read(b, lba, n, buf) ? -1 : 0; }
static int f_write(blkdev *d, u64 lba, u32 n, const void *buf)
{
    blockdev_t *b = d->priv;
    return b->readonly || !b->write || b->write(b, lba, n, buf) ? -1 : 0;
}

blkdev *blk_of(blockdev_t *bd)
{
    if (bd->read == k_read) return bd->priv;
    for (int i = 0; i < n_devs; i++) if (devs[i]->foreign && devs[i]->priv == bd) return devs[i];
    blkdev *d = sg_malloc(sizeof *d);                 /* e.g. a RAM disk or USB stick from core */
    if (!d) return NULL;
    memcpy(d->name, bd->name, sizeof d->name);
    d->sector_size = bd->sector_size; d->sectors = bd->sectors;
    d->read = f_read; d->write = f_write; d->priv = bd; d->foreign = 1;
    blk_register(d);
    return d;
}

/* Is this the partition we booted from? (For the kernel's drive letters: C:.) */
int blk_is_boot(blockdev_t *bd)
{
    u8 guid[16];
    blkdev *d = bd->read == k_read ? bd->priv : NULL;
    return d && d->parent && sg_boot_part_guid(guid) && !memcmp(guid, d->uniq_guid, 16);
}
#endif

void blk_unregister(blkdev *d)
{
    bc_drop(d);
#ifndef KG_HOST
    blockdev_remove(&d->kapi);
#endif
    for (int i = 0; i < n_devs; i++) if (devs[i] == d) { n_devs--; for (; i < n_devs; i++) devs[i] = devs[i + 1]; break; }
}

int blk_register(blkdev *d)
{
    if (n_devs >= MAX_BLK) return -1;
    devs[n_devs++] = d;
#ifndef KG_HOST
    if (!d->foreign) {
        memcpy(d->kapi.name, d->name, sizeof d->kapi.name);
        d->kapi.sectors = d->sectors; d->kapi.sector_size = d->sector_size;
        d->kapi.read = k_read; d->kapi.write = k_write; d->kapi.priv = d;
        blockdev_register(&d->kapi);
    }
#endif
    sg_log("[storage] %s: %llu sectors of %u bytes (%llu MB)\n", d->name,
           (unsigned long long)d->sectors, d->sector_size,
           (unsigned long long)(d->sectors * d->sector_size >> 20));
    if (!d->parent) part_scan(d);
    return 0;
}
