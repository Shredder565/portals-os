/*
 * host_glue.c - run the block layer and file systems on the build machine:
 * a disk image file becomes a blkdev ("file0"). Used by test_host.c.
 */
#include "../../drivers/storage/blk.h"
#include <time.h>

u64 sg_now_filetime(void) { return ((u64)time(NULL) + 11644473600ull) * 10000000ull; }
int sg_boot_part_guid(u8 guid[16]) { (void)guid; return 0; }

typedef struct { blkdev blk; FILE *f; } fileblk;

static int f_read(blkdev *d, u64 lba, u32 n, void *buf)
{
    FILE *f = ((fileblk *)d->priv)->f;
    return fseeko(f, (off_t)(lba * d->sector_size), SEEK_SET) || fread(buf, d->sector_size, n, f) != n ? -1 : 0;
}

static int f_write(blkdev *d, u64 lba, u32 n, const void *buf)
{
    FILE *f = ((fileblk *)d->priv)->f;
    return fseeko(f, (off_t)(lba * d->sector_size), SEEK_SET) || fwrite(buf, d->sector_size, n, f) != n ? -1 : 0;
}

static int f_flush(blkdev *d) { return fflush(((fileblk *)d->priv)->f) ? -1 : 0; }

blkdev *host_disk(const char *path, u32 sector_size)
{
    static int unit;
    fileblk *fb = calloc(1, sizeof *fb);
    if (!(fb->f = fopen(path, "r+b"))) { perror(path); exit(2); }
    fseeko(fb->f, 0, SEEK_END);
    snprintf(fb->blk.name, sizeof fb->blk.name, "file%d", unit++);
    fb->blk.sector_size = sector_size;
    fb->blk.sectors = (u64)ftello(fb->f) / sector_size;
    fb->blk.read = f_read; fb->blk.write = f_write; fb->blk.flush = f_flush;
    fb->blk.priv = fb;
    blk_register(&fb->blk);
    return &fb->blk;
}
