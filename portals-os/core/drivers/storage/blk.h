/*
 * blk.h - block devices: whole disks (from the drivers) and partitions.
 *
 * A driver fills in a blkdev and calls blk_register(); the block layer
 * reads the partition table (GPT or MBR) and registers one more blkdev per
 * partition. File systems only ever see blkdevs. In the kernel every
 * blkdev (disks and partitions) is also registered with kapi's
 * blockdev_register(), so the kernel's fs_automount() mounts partitions.
 */
#ifndef PORTALS_BLK_H
#define PORTALS_BLK_H
#include "kglue.h"

typedef struct blkdev blkdev;
struct blkdev {
    char name[16];                 /* "vblk0", "ahci0", "nvme0", "vblk0p1" ... */
    u32  sector_size;              /* bytes, usually 512 (NVMe may be 4096) */
    u64  sectors;
    /* Driver functions. buf may be any kernel memory (drivers bounce through
     * their own DMA buffer). Return 0 on success, -1 on a device error. */
    int (*read)(blkdev *d, u64 lba, u32 count, void *buf);
    int (*write)(blkdev *d, u64 lba, u32 count, const void *buf);
    int (*flush)(blkdev *d);
    void *priv;                    /* driver data */
    volatile int unflushed;        /* written since the last device flush (blk.c) */
    /* Partitions only. */
    blkdev *parent;
    u64  start;                    /* first sector on the parent */
    int  part_no;                  /* 1, 2, ... (0 = whole disk) */
    u8   mbr_type;                 /* MBR partition type, 0xEE-free GPT: 0 */
    u8   type_guid[16], uniq_guid[16];   /* GPT only */
    int  held;                     /* blk_hold has it */
    sg_lock_t lk;                  /* whole disks: one request at a time (the drivers have one bounce buffer) */
    char model[48], serial[24];    /* whole disks: what the drive calls itself ("" = it did not say) */
#ifndef KG_HOST
    blockdev_t kapi;               /* how the rest of the kernel sees it (blockdev_register) */
    int  foreign;                  /* wraps a blockdev_t another driver registered */
#endif
};

int     blk_register(blkdev *d);   /* also scans partitions of whole disks */
void    blk_unregister(blkdev *d); /* a partition that is no longer one: its cached blocks are written, its drive letter goes; d stays allocated */
int     blk_count(void);
blkdev *blk_get(int i);
void    blk_hold(int on);          /* S3: no request on any disk until it is let go (same thread) */
int     blk_read(blkdev *d, u64 lba, u32 count, void *buf);    /* bounds-checked */
int     blk_write(blkdev *d, u64 lba, u32 count, const void *buf);
int     blk_flush(blkdev *d);

/* bcache.c: the block cache (write-back, LRU, ordered flushing). Byte
 * offsets and lengths on a blkdev; any alignment. Write flags: a class
 * (the order bc_flush writes them in) plus BC_SYNC (on the disk now, after
 * every lower class). buf NULL writes zeros. 0 = ok, -1 = device error. */
#define BC_FATNEW 0                /* FAT entries of newly allocated clusters (end-of-chain marks) */
#define BC_META 1                  /* other FAT changes (links to new clusters), FSInfo */
#define BC_DATA 2                  /* file contents */
#define BC_DIR  3                  /* directory entries */
#define BC_SYNC 4
int  bc_read(blkdev *d, u64 off, void *buf, u32 len);
int  bc_write(blkdev *d, u64 off, const void *buf, u32 len, int flags);
int  bc_flush(blkdev *d);          /* all dirty blocks of d (NULL = every device), class by class, + device flush */
void bc_drop(blkdev *d);           /* flush and forget d's blocks (unmount) */
u32  bc_dirty_count(void);
void bc_hold(int on);              /* S3: lock everybody out / let them in again (same thread) */
extern u64 bc_hits, bc_misses, bc_writes_out, bc_direct;

/* part.c */
int  part_scan(blkdev *disk);      /* (again: after setup gave a disk's old partitions back) */
blkdev *part_add(blkdev *disk, int no, u64 start, u64 count);   /* a partition's blkdev, not registered yet */      /* number of partitions registered */
u32  blk_crc32(const void *p, u64 n, u32 crc);

#ifndef KG_HOST
blkdev *blk_of(blockdev_t *bd);     /* our blkdev behind a kapi block device (wraps foreign ones) */
int     blk_is_boot(blockdev_t *bd);  /* the partition we booted from? (make it C:) */
#endif
#endif
