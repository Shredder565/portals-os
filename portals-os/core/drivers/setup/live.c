/*
 * live.c - C: in memory, when Portals runs from a CD or a live ISO.
 *
 * Portals keeps its programs, fonts, registry and the users' files on C:.
 * Started from read-only media there is none, so we make one: a RAM disk
 * with our own NTFS on it, filled with the files boot.c read through the
 * firmware (ramdisk.c). Memory is only taken for what is written (64 KB at
 * a time). Everything on it is gone when the computer is switched off, and
 * no disk of the computer is ever C: in this mode (devices.c).
 */
#include "setup.h"
#include "../storage/blk.h"
#include "../../fs/vfs.h"
#include "core.h"
#include "../../fs/fs.h"

#define CHUNK_SECT 128                                              /* 64 KB */
static u8 **chunks;
static u64 n_chunks, used, limit;

static int ram_io(u64 lba, u32 n, u8 *buf, int write)
{
    while (n) {
        u64 c = lba / CHUNK_SECT;
        u32 at = (u32)(lba % CHUNK_SECT), k = CHUNK_SECT - at < n ? CHUNK_SECT - at : n;
        if (c >= n_chunks) return -1;
        if (write && !chunks[c]) {
            if (used >= limit) return -1;                           /* leave memory for the programs */
            u64 p = page_alloc(CHUNK_SECT * 512 / 4096);
            if (!p) return -1;
            chunks[c] = phys_to_virt(p);
            used++;
        }
        if (write) memcpy(chunks[c] + at * 512, buf, k * 512ull);
        else if (chunks[c]) memcpy(buf, chunks[c] + at * 512, k * 512ull);
        else memset(buf, 0, k * 512ull);
        lba += k; n -= k; buf += k * 512ull;
    }
    return 0;
}
static int d_read(blkdev *d, u64 lba, u32 n, void *buf) { (void)d; return ram_io(lba, n, buf, 0); }
static int d_write(blkdev *d, u64 lba, u32 n, const void *buf) { (void)d; return ram_io(lba, n, (u8 *)buf, 1); }
static int d_flush(blkdev *d) { (void)d; return 0; }
static int s_read(void *c, u64 lba, u32 n, void *buf) { (void)c; return ram_io(lba, n, buf, 0); }
static int s_write(void *c, u64 lba, u32 n, const void *buf) { (void)c; return ram_io(lba, n, (u8 *)buf, 1); }

static blkdev disk;
int live_is_disk(blockdev_t *bd) { return bd == &disk.kapi; }       /* devices.c: the only C: there can be */

static int put(const rd_file *f)
{
    char path[80];
    fmt_snprintf(path, sizeof path, "C:%s", f->name);
    vfs_file *v;
    int e = vfs_open(path, VFS_WRITE, VFS_CREATE_ALWAYS, VFS_ATTR_NORMAL, &v);
    if (e && e != VFS_E_ALREADY_EXISTS) { kprintf("[live] %s: error %d\n", path, e); return -1; }
    u32 done = 0;
    int r = 0;
    for (u64 o = 0; !r && o < f->size; o += done) {
        u32 k = f->size - o > 1u << 20 ? 1u << 20 : (u32)(f->size - o);
        if ((e = vfs_write(v, f->data + o, k, &done)) || !done) r = -1;
    }
    if (r) kprintf("[live] %s: error %d while writing\n", path, e);
    if (vfs_close(v)) r = -1;
    return r;
}

/* After the drivers, before the first fs_automount (main.c). */
void live_init(void)
{
    if (!boot.live) return;
    u64 mem = (u64)mm_free_pages() * PAGE_SIZE;
    u64 size = mem / 2;                                             /* what C: may take of the memory */
    if (size > 4ull << 30) size = 4ull << 30;
    size &= ~0xFFFFFull;
    if (size < ramdisk_bytes() * 5 / 4 + (32u << 20)) {
        kprintf("[live] not enough memory for a C: drive (%llu MB free); the desktop is reduced to its basics\n", mem >> 20);
        return;
    }
    n_chunks = size / (CHUNK_SECT * 512);
    limit = n_chunks;
    if (!(chunks = kzalloc(n_chunks * sizeof *chunks))) return;
    sio d = { NULL, s_read, s_write, NULL, size / 512 };
    if (mkfs_ntfs(&d, 0, d.sectors, "Portals (live)", rdtsc_(), filetime_now())) { kprintf("[live] C: could not be made\n"); return; }
    strcpy(disk.name, "ram0");
    strcpy(disk.model, "Memory");
    memcpy(disk.type_guid, portals_part_type, 16);                  /* ours: the NTFS driver may write everything (fs/ntfs.c wfull) */
    disk.sector_size = 512; disk.sectors = d.sectors;
    disk.read = d_read; disk.write = d_write; disk.flush = d_flush;
    blk_register(&disk);
    fs_automount();
    volume_t *c = fs_volume('C');
    if (!c || !live_is_disk(c->bd)) { kprintf("[live] C: could not be mounted\n"); return; }
    static const char *const dirs[] = { "C:\\PORTALS", "C:\\PORTALS\\APPS", "C:\\PORTALS\\SYSTEM", "C:\\PORTALS\\FONTS", "C:\\PORTALS\\SYSWOW64" };
    for (int i = 0; i < 5; i++) { int e = vfs_mkdir(dirs[i]); if (e) kprintf("[live] %s: error %d\n", dirs[i], e); }
    int n = 0, bad = 0;
    const rd_file *f;
    for (size_t i = 0; (f = ramdisk_get(i)); i++) if (f->data) { if (put(f)) bad++; else n++; }
    kprintf("[live] C: is in memory (up to %llu MB): %d files copied%s. Nothing on it outlives this session.\n", size >> 20, n, bad ? ", SOME COULD NOT BE" : "");
}
