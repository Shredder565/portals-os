/*
 * ktest.c - the storage self-test that runs inside the kernel (QEMU).
 *
 * Expects (see run-qemu.sh): C: = the boot partition (has \PORTALS),
 * D: = the FAT32 partition of the test disk with \TESTDATA\KNOWN.BIN and
 * KNOWN.CRC, E: = its NTFS partition with the same files. Reads them,
 * writes files on D: that the host checks afterwards with fsck.fat and
 * mtools, and prints PASS/FAIL lines.
 */
#include "../../../fs/vfs.h"

static int fails;
static void check(int ok, const char *what, const char *detail)
{
    kprintf("%s %s%s%s\n", ok ? "PASS" : "FAIL", what, detail ? ": " : "", detail ? detail : "");
    if (!ok) fails++;
}

static u8 *slurp(const char *path, u32 *size)
{
    vfs_file *f;
    vfs_info info;
    if (vfs_open(path, VFS_READ, VFS_OPEN_EXISTING, 0, &f)) return NULL;
    vfs_fstat(f, &info);
    u8 *buf = kmalloc(info.size + 1);
    u32 got = 0;
    if (buf) vfs_read(f, buf, (u32)info.size, &got);
    vfs_close(f);
    if (!buf || got != info.size) return NULL;
    buf[got] = 0;
    *size = got;
    return buf;
}

static u32 hex(const u8 *s) { u32 v = 0; for (; *s; s++) { int c = *s | 32; if (c >= '0' && c <= '9') v = v * 16 + (u32)(c - '0'); else if (c >= 'a' && c <= 'f') v = v * 16 + (u32)(c - 'a' + 10); else break; } return v; }

static void known_file(char drive)
{
    char p[64], what[64];
    u32 n, cn;
    fmt_snprintf(p, sizeof p, "%c:\\TestData\\known.bin", drive);
    u8 *data = slurp(p, &n);
    fmt_snprintf(p, sizeof p, "%c:\\TESTDATA\\KNOWN.CRC", drive);
    u8 *crc = slurp(p, &cn);
    char detail[64];
    fmt_snprintf(detail, sizeof detail, "%u bytes, crc32 %08x", n, data ? blk_crc32(data, n, 0) : 0);
    fmt_snprintf(what, sizeof what, "%c: known file checksum", drive);
    check(data && crc && hex(crc) == blk_crc32(data, n, 0), what, detail);
}

void ktest_main(void)
{
    for (int i = 0; i < blk_count(); i++) {
        blkdev *d = blk_get(i);
        kprintf("STORAGE disk %s: %llu sectors x %u bytes%s\n", d->name, d->sectors, d->sector_size, d->parent ? " (partition)" : "");
    }
    vfs_init();
    vfs_volinfo vi;
    vfs_info info;
    check(vfs_volume_info('C', &vi) == 0 && vfs_stat("C:\\PORTALS", &info) == 0, "C: is the boot partition", vi.fs_name);
    check(vfs_volume_info('D', &vi) == 0 && !strcmp(vi.fs_name, "FAT32"), "D: is the test disk's FAT32 partition", vi.label);
    known_file('D');
    if (vfs_volume_info('E', &vi) == 0) {
        check(!strcmp(vi.fs_name, "NTFS"), "E: is the test disk's NTFS partition", vi.label);
        known_file('E');
    }

    /* write: a text file and 1 MB of a pattern the host can recompute */
    check(vfs_mkdir("D:\\Portals Wrote This") == 0 && vfs_mkdir("D:\\Portals Wrote This\\Sub Folder") == 0, "mkdir", NULL);
    const char *text = "Hello from Portals Core!\r\n";
    vfs_file *f;
    u32 done;
    int e = vfs_open("D:\\Portals Wrote This\\Hello From Portals Core.txt", VFS_WRITE, VFS_CREATE_NEW, 0, &f);
    if (!e) { e = vfs_write(f, text, (u32)strlen(text), &done); vfs_close(f); }
    check(!e && done == strlen(text), "write a long-named text file", NULL);
    u32 big = 1 << 20, x = 1;
    u8 *pat = kmalloc(big);
    for (u32 i = 0; i < big; i++) { x = x * 1103515245u + 12345u; pat[i] = (u8)(x >> 16); }
    e = vfs_open("D:\\Portals Wrote This\\Sub Folder\\pattern.bin", VFS_READ | VFS_WRITE, VFS_CREATE_ALWAYS, 0, &f);
    for (u32 off = 0; !e && off < big; off += 65536) e = vfs_write(f, pat + off, 65536, &done);
    if (f) vfs_close(f);
    check(!e, "write 1 MB", NULL);
    u32 n;
    u64 t0 = tick_ms();
    u8 *back = slurp("d:\\portals wrote this\\SUB FOLDER\\PATTERN.BIN", &n);
    char ms[32];
    fmt_snprintf(ms, sizeof ms, "%llu ms", tick_ms() - t0);
    check(back && n == big && !memcmp(back, pat, big), "read 1 MB back (through the disk driver)", ms);
    check(vfs_rename("D:\\Portals Wrote This\\Hello From Portals Core.txt", "D:\\Portals Wrote This\\Sub Folder\\Hello Again.txt", 0) == 0 &&
          vfs_stat("D:\\Portals Wrote This\\Sub Folder\\hello again.txt", &info) == 0 && info.size == strlen(text), "rename / move", NULL);
    e = vfs_open("D:\\Portals Wrote This\\Hello From Portals Core.txt", VFS_WRITE, VFS_CREATE_NEW, 0, &f);
    if (!e) { e = vfs_write(f, text, (u32)strlen(text), &done); vfs_close(f); }
    vfs_open("D:\\temp.tmp", VFS_WRITE, VFS_CREATE_ALWAYS, 0, &f);
    vfs_close(f);
    check(!e && vfs_delete("D:\\temp.tmp") == 0, "create and delete", NULL);
    check(vfs_sync() == 0, "sync (FSInfo + device flush)", NULL);
    char irqs[32];
    fmt_snprintf(irqs, sizeof irqs, "%llu handled", storage_irqs);
    extern int shim_irqs;
    if (shim_irqs) check(storage_irqs > 0, "disk interrupts (MSI / MSI-X) complete commands", irqs);
    else check(storage_irqs == 0, "no interrupts available: drivers polled", irqs);
    kprintf("STORAGE-TEST DONE failures=%d\n", fails);
}
