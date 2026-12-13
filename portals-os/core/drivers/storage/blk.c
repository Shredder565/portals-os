/*
 * blk.c - the list of block devices, and partitions as block devices.
 */
#include "blk.h"

#define MAX_BLK 32
static blkdev *devs[MAX_BLK];
static int n_devs;

int blk_count(void) { return n_devs; }
blkdev *blk_get(int i) { return i >= 0 && i < n_devs ? devs[i] : NULL; }

int blk_read(blkdev *d, u64 lba, u32 count, void *buf)
{
    if (lba + count > d->sectors || lba + count < lba) return -1;
    return count ? d->read(d, lba, count, buf) : 0;
}

int blk_write(blkdev *d, u64 lba, u32 count, const void *buf)
{
    if (lba + count > d->sectors || lba + count < lba) return -1;
    return count ? d->write(d, lba, count, buf) : 0;
}

int blk_flush(blkdev *d) { return d->flush ? d->flush(d) : 0; }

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
