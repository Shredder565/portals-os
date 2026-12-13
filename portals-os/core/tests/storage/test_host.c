/*
 * test_host.c - unit tests for the partition code, FAT and NTFS, on the
 * build machine against disk image files (see run-host.sh).
 *
 *   test_host fat  IMAGE EXPECT_DIR   read/write tests on C:, then writes
 *                                     the expected contents of files it made
 *                                     into EXPECT_DIR for mtools to compare
 *   test_host ntfs IMAGE              read-only tests on an NTFS image
 *   test_host parts IMAGE N           expect N partitions with file systems
 */
#include "../../fs/fs.h"
#include <stdarg.h>

blkdev *host_disk(const char *path, u32 sector_size);
static int failures;

static void check(int ok, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    printf("%s ", ok ? "PASS" : "FAIL");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    if (!ok) failures++;
}

static u8 *slurp(const char *path, u64 *size)
{
    vfs_file *f;
    if (vfs_open(path, VFS_READ, VFS_OPEN_EXISTING, 0, &f)) return NULL;
    vfs_info info;
    vfs_fstat(f, &info);
    u8 *buf = malloc(info.size + 1);
    u32 got, total = 0;
    while (!vfs_read(f, buf + total, 7777, &got) && got) total += got;   /* odd chunk size on purpose */
    vfs_close(f);
    buf[total] = 0;
    *size = total;
    return total == info.size ? buf : NULL;
}

static int put(const char *path, const void *data, u32 len)
{
    vfs_file *f;
    int e = vfs_open(path, VFS_READ | VFS_WRITE, VFS_CREATE_ALWAYS, 0, &f);
    if (e && e != VFS_E_ALREADY_EXISTS) return e;
    u32 done;
    e = vfs_write(f, data, len, &done);
    vfs_close(f);
    return e ? e : done == len ? 0 : -1;
}

static void save(const char *dir, const char *name, const void *data, size_t len)
{
    char p[512];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "wb");
    fwrite(data, 1, len, f);
    fclose(f);
}

static int count_dir(const char *path)
{
    vfs_dir *d;
    if (vfs_opendir(path, &d)) return -1;
    vfs_info info;
    int n = 0;
    while (!vfs_readdir(d, &info)) n++;
    vfs_closedir(d);
    return n;
}

/* Known files that run-host.sh put on the image with mtools. */
static void test_known(const char *drive)
{
    char p[256];
    u64 n, crcn;
    snprintf(p, sizeof p, "%s\\TESTDATA\\KNOWN.BIN", drive);
    u8 *data = slurp(p, &n);
    snprintf(p, sizeof p, "%s\\testdata\\known.crc", drive);           /* case-insensitive */
    char *crc = (char *)slurp(p, &crcn);
    check(data && crc && strtoul(crc, NULL, 16) == blk_crc32(data, n, 0), "known file: %llu bytes, crc32 matches",
          (unsigned long long)n);
    snprintf(p, sizeof p, "%s\\TestData\\A long file name with spaces.txt", drive);
    u8 *lfn = slurp(p, &n);
    check(lfn && !strcmp((char *)lfn, "long name contents\n"), "long file name read");
    free(data); free(crc); free(lfn);
}

static void test_fat(const char *expect)
{
    vfs_info info;
    vfs_volinfo vi;
    int e = vfs_volume_info('C', &vi);
    check(e == 0, "C: mounted (%s, label \"%s\")", vi.fs_name, vi.label);
    u64 free0 = vi.free_bytes;
    test_known("C:");

    /* short (8.3) alias of the long name, as Windows makes it */
    check(vfs_stat("C:\\TESTDATA\\ALONGF~1.TXT", &info) == 0, "lookup by short name ALONGF~1.TXT");
    check(vfs_stat("C:\\testdata\\nope.txt", &info) == VFS_E_FILE_NOT_FOUND, "missing file -> ERROR_FILE_NOT_FOUND");
    check(vfs_stat("C:\\nodir\\x.txt", &info) == VFS_E_PATH_NOT_FOUND, "missing dir -> ERROR_PATH_NOT_FOUND");

    /* deep directories */
    check(vfs_mkdir("C:\\New Folder") == 0, "mkdir with a space");
    check(vfs_mkdir("C:\\New Folder\\Sub Dir") == 0 && vfs_mkdir("C:\\new folder\\sub dir\\deeper") == 0 &&
          vfs_mkdir("C:\\New Folder\\Sub Dir\\deeper\\deepest") == 0, "nested mkdir");
    check(vfs_mkdir("C:\\NEW FOLDER") == VFS_E_ALREADY_EXISTS, "mkdir existing -> ERROR_ALREADY_EXISTS");
    const char *hello = "Hello from Portals Core!\r\n";
    check(put("C:\\New Folder\\Sub Dir\\deeper\\deepest\\Hello World.txt", hello, (u32)strlen(hello)) == 0, "write in a deep dir");
    save(expect, "hello.txt", hello, strlen(hello));
    u64 n;
    u8 *back = slurp("c:/new folder/SUB DIR/./deeper/../deeper/deepest/hello world.TXT", &n);
    check(back && n == strlen(hello) && !memcmp(back, hello, n), "read back (slashes, . and .., any case)");
    free(back);

    /* a bigger file written in odd pieces, with seeks and overwrites */
    u32 big = 300000;
    u8 *model = malloc(big);
    u32 x = 12345;
    for (u32 i = 0; i < big; i++) { x = x * 1103515245 + 12345; model[i] = (u8)(x >> 16); }
    vfs_file *f;
    check(vfs_open("C:\\big.bin", VFS_READ | VFS_WRITE, VFS_CREATE_NEW, 0, &f) == 0, "create big.bin");
    u32 done, off = 0;
    while (off < big) { u32 k = big - off < 4093 ? big - off : 4093; vfs_write(f, model + off, k, &done); off += done; }
    for (u32 i = 0; i < 1000; i++) model[150000 + i] ^= 0xFF;
    u64 pos;
    vfs_seek(f, 150000, VFS_SEEK_SET, &pos);
    vfs_write(f, model + 150000, 1000, &done);
    vfs_seek(f, 0, VFS_SEEK_END, &pos);
    check(pos == big, "seek to end = size");
    vfs_close(f);
    back = slurp("C:\\BIG.BIN", &n);
    check(back && n == big && !memcmp(back, model, big), "big file read back (300000 bytes)");
    free(back);
    save(expect, "big.bin", model, big);
    check(put("C:\\Keep This Big File.bin", model, big) == 0, "second copy for mtools to check");

    /* two handles on one file see the same size */
    vfs_file *a, *b;
    vfs_open("C:\\shared.txt", VFS_READ | VFS_WRITE, VFS_CREATE_ALWAYS, 0, &a);
    check(vfs_open("C:\\shared.txt", VFS_READ, VFS_OPEN_ALWAYS, 0, &b) == VFS_E_ALREADY_EXISTS, "OPEN_ALWAYS existing -> 183 + handle");
    vfs_write(a, "abcdef", 6, &done);
    char buf[16] = {0};
    vfs_read(b, buf, 16, &done);
    check(done == 6 && !memcmp(buf, "abcdef", 6), "second handle sees the write");
    check(vfs_delete("C:\\shared.txt") == VFS_E_SHARING_VIOLATION, "delete open file -> sharing violation");
    vfs_close(a); vfs_close(b);

    /* truncate */
    vfs_open("C:\\shared.txt", VFS_READ | VFS_WRITE, VFS_OPEN_EXISTING, 0, &a);
    vfs_truncate(a, 3);
    vfs_truncate(a, 10000);
    vfs_seek(a, 0, VFS_SEEK_SET, NULL);
    u8 *t = calloc(1, 10000);
    vfs_read(a, t, 10000, &done);
    int zeros = 1;
    for (int i = 3; i < 10000; i++) if (t[i]) zeros = 0;
    check(done == 10000 && !memcmp(t, "abc", 3) && zeros, "truncate shrink, then grow with zeros");
    check(vfs_seek(a, -1, VFS_SEEK_SET, NULL) == VFS_E_NEGATIVE_SEEK, "negative seek refused");
    vfs_seek(a, 20000, VFS_SEEK_SET, NULL);                          /* write past the end: gap of zeros */
    vfs_write(a, "Z", 1, &done);
    vfs_fstat(a, &info);
    check(info.size == 20001, "write after a seek past the end");
    vfs_close(a);
    free(t);

    /* many files: the directory grows past one cluster */
    vfs_mkdir("C:\\many");
    int ok = 1;
    for (int i = 0; i < 120; i++) {
        char p[64];
        snprintf(p, sizeof p, "C:\\many\\file number %03d with a long name.txt", i);
        if (put(p, p, (u32)strlen(p))) ok = 0;
    }
    check(ok && count_dir("C:\\many") == 120, "120 long-named files in one directory");
    for (int i = 0; i < 120; i += 2) {
        char p[64];
        snprintf(p, sizeof p, "C:\\many\\FILE NUMBER %03d WITH A LONG NAME.TXT", i);
        if (vfs_delete(p)) ok = 0;
    }
    check(ok && count_dir("C:\\many") == 60, "delete 60 of them");
    back = slurp("C:\\many\\file number 061 with a long name.txt", &n);
    check(back && !strcmp((char *)back, "C:\\many\\file number 061 with a long name.txt"), "survivor intact");
    free(back);

    /* rename and move */
    check(vfs_rename("C:\\many\\file number 001 with a long name.txt", "C:\\New Folder\\moved.txt", 0) == 0, "move file to another dir");
    check(vfs_stat("C:\\New Folder\\moved.txt", &info) == 0 && vfs_stat("C:\\many\\file number 001 with a long name.txt", &info) == 2,
          "moved: new name exists, old is gone");
    check(vfs_rename("C:\\New Folder\\moved.txt", "C:\\New Folder\\MOVED.TXT", 0) == 0, "case-only rename");
    vfs_dir *d;
    vfs_opendir("C:\\New Folder", &d);
    int seen = 0;
    while (!vfs_readdir(d, &info)) if (!strcmp(info.name, "MOVED.TXT")) seen = 1;
    vfs_closedir(d);
    check(seen, "case-only rename shows the new case");
    check(vfs_rename("C:\\many\\file number 003 with a long name.txt", "C:\\New Folder\\MOVED.TXT", 0) == VFS_E_ALREADY_EXISTS,
          "rename onto existing without replace -> 183");
    check(vfs_rename("C:\\many\\file number 003 with a long name.txt", "C:\\New Folder\\MOVED.TXT", 1) == 0, "MoveFileEx replace");
    check(vfs_rename("C:\\New Folder\\Sub Dir", "C:\\Sub Dir Moved", 0) == 0, "move a directory to the root");
    back = slurp("C:\\Sub Dir Moved\\deeper\\deepest\\Hello World.txt", &n);
    check(back && n == strlen(hello), "files inside the moved directory");
    free(back);
    check(vfs_rename("C:\\Sub Dir Moved", "C:\\Sub Dir Moved\\deeper\\x", 0) == VFS_E_INVALID_PARAMETER, "dir into itself refused");
    check(vfs_rename("C:\\Sub Dir Moved", "C:\\New Folder\\Sub Dir", 0) == 0, "and back again");

    /* Unicode, attributes, deletion */
    const char *uni = "C:\\New Folder\\" "\xc3\x9c" "n" "\xc3\xaf" "c" "\xc3\xb6" "d" "\xc3\xa9" " \xe2\x9c\x93.txt";  /* Ünïcödé ✓ */
    check(put(uni, "u", 1) == 0 && vfs_stat("C:\\NEW FOLDER\\" "\xc3\xbc" "N" "\xc3\x8f" "C" "\xc3\x96" "D" "\xc3\x89" " \xe2\x9c\x93.TXT", &info) == 0,
          "Unicode name, case-insensitive (\xc3\x9c/\xc3\xbc)");
    char longp[1024] = "C:\\New Folder\\";
    for (int i = 0; i < 120; i++) strcat(longp, "\xc3\xa9\xe2\x82\xac");     /* 240 UTF-16 units, 600 UTF-8 bytes */
    strcat(longp, ".txt");
    check(put(longp, "x", 1) == 0 && vfs_stat(longp, &info) == 0 && info.size == 1, "244-character non-ASCII name");
    check(vfs_delete(longp) == 0, "and delete it");
    check(vfs_set_attr("C:\\New Folder\\MOVED.TXT", VFS_ATTR_READONLY) == 0 &&
          vfs_delete("C:\\New Folder\\MOVED.TXT") == VFS_E_ACCESS_DENIED, "read-only file cannot be deleted");
    vfs_set_attr("C:\\New Folder\\MOVED.TXT", VFS_ATTR_ARCHIVE);
    check(vfs_rmdir("C:\\many") == VFS_E_DIR_NOT_EMPTY, "rmdir non-empty -> ERROR_DIR_NOT_EMPTY");
    check(vfs_delete("C:\\big.bin") == 0 && vfs_stat("C:\\big.bin", &info) == VFS_E_FILE_NOT_FOUND, "delete file");
    vfs_mkdir("C:\\empty");
    check(vfs_rmdir("C:\\empty") == 0, "rmdir empty");
    check(vfs_stat("C:\\New Folder", &info) == 0 && (info.attr & VFS_ATTR_DIRECTORY) && info.mtime > 0, "dir attributes and time");

    /* free space comes back */
    for (int i = 0; i < 120; i++) {
        char p[64];
        snprintf(p, sizeof p, "C:\\many\\file number %03d with a long name.txt", i);
        vfs_delete(p);
    }
    vfs_rmdir("C:\\many");
    vfs_delete("C:\\shared.txt");
    vfs_volume_info('C', &vi);
    check(free0 - vi.free_bytes <= big + 16 * vi.cluster_size, "free space accounted (%llu bytes still used)",
          (unsigned long long)(free0 - vi.free_bytes));

    /* helpers */
    check(vfs_match("*.TXT", "readme.txt") && vfs_match("a?c*", "ABCdef") && !vfs_match("*.exe", "a.txt") &&
          vfs_match("*.*", "noext") && vfs_match("name.*", "name"), "wildcards");
    char full[256];
    check(!vfs_full_path("C:\\Users\\Me", "..\\Docs\\.\\a.txt", full, sizeof full) && !strcmp(full, "C:\\Users\\Docs\\a.txt") &&
          !vfs_full_path("C:\\Users\\Me", "\\x", full, sizeof full) && !strcmp(full, "C:\\x") &&
          !vfs_full_path("C:\\Users", "D:y", full, sizeof full) && !strcmp(full, "D:\\y"), "GetFullPathName rules");
    check(vfs_sync() == 0, "sync");
}

static void test_ntfs(void)
{
    vfs_volinfo vi;
    int e = vfs_volume_info('C', &vi);
    check(e == 0 && !strcmp(vi.fs_name, "NTFS") && vi.read_only, "C: is NTFS, read-only (label \"%s\", %llu MB free)",
          vi.label, (unsigned long long)(vi.free_bytes >> 20));
    test_known("C:");
    u64 n;
    u8 *big = slurp("C:\\TestData\\big.bin", &n);
    u64 expect_n; u8 *crc = slurp("C:\\TestData\\big.crc", &expect_n);
    check(big && crc && strtoul((char *)crc, NULL, 16) == blk_crc32(big, n, 0), "non-resident file (%llu bytes) crc32 matches", (unsigned long long)n);
    free(big); free(crc);
    check(count_dir("C:\\Many") == 300, "directory with 300 entries (INDEX_ALLOCATION, %d found)", count_dir("C:\\Many"));
    vfs_info info;
    check(vfs_stat("C:\\many\\FILE 123.TXT", &info) == 0 && info.size == 9, "lookup in a large index, case-insensitive");
    check(vfs_stat("C:\\Deep\\A\\B\\C\\D\\leaf.txt", &info) == 0, "deep path");
    vfs_file *f;
    check(vfs_open("C:\\x.txt", VFS_WRITE, VFS_CREATE_NEW, 0, &f) == VFS_E_WRITE_PROTECT, "write refused (read-only)");
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: test_host fat|ntfs|parts IMAGE [EXPECT_DIR|N]\n"); return 2; }
    host_disk(argv[2], 512);
    vfs_init();
    if (!strcmp(argv[1], "fat")) test_fat(argc > 3 ? argv[3] : "/tmp");
    else if (!strcmp(argv[1], "ntfs")) test_ntfs();
    else if (!strcmp(argv[1], "parts")) {
        int want = argc > 3 ? atoi(argv[3]) : 1, got = 0;
        for (int i = 0; i < 26; i++) if (vfs_drives() & (1u << i)) got++;
        check(got == want, "%d volumes mounted (expected %d)", got, want);
        for (int i = 2; i < 2 + got; i++) { char d[3] = { (char)('A' + i), ':', 0 }; test_known(d); }
    }
    printf("%s: %d failure(s)\n", argv[1], failures);
    return failures != 0;
}
