/*
 * test_host.c - unit tests for the partition code, FAT and NTFS, on the
 * build machine against disk image files (see run-host.sh).
 *
 *   test_host fat  IMAGE EXPECT_DIR   read/write tests on C:, then writes
 *                                     the expected contents of files it made
 *                                     into EXPECT_DIR for mtools to compare
 *   test_host ntfs IMAGE              read-only tests on an NTFS image
 *   test_host exfat IMAGE EXPECT_DIR  exFAT read/write tests + a random-operation
 *                                     fuzz against a shadow model; the expected
 *                                     tree goes to EXPECT_DIR (compared with a FUSE mount)
 *   test_host ntfsw IMAGE EXPECT_DIR [off|safe|full]  NTFS write tests (same idea)
 *   test_host ntfsro IMAGE WHY [nofiles]  NTFS must mount read-only (dirty/hibernated volume; nofiles: without our known files)
 *   test_host parts IMAGE N           expect N partitions with file systems
 */
#include "../../fs/fs.h"
#include <stdarg.h>
#include <sys/stat.h>

static void mkdir_p(const char *p) { mkdir(p, 0755); }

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
    ntfs_write_mode = NTFS_WRITE_OFF;
    int e = vfs_volume_info('C', &vi);
    check(e == 0 && !strcmp(vi.fs_name, "NTFS") && vi.read_only, "C: is NTFS, read-only with ntfs_write = off (label \"%s\", %llu MB free)",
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

/* ---- random operations against a shadow model -------------------------------------------- */
typedef struct { char path[256]; u8 *data; u32 size; int used; } shadow_t;
#define NSH 48
static shadow_t sh[NSH];
static u32 rng = 1;
static u32 rnd(u32 n) { rng = rng * 1664525u + 1013904223u; return n ? (rng >> 8) % n : 0; }

static int read_all(const char *path, u8 **out, u32 *n)
{
    vfs_file *f;
    int e = vfs_open(path, VFS_READ, VFS_OPEN_EXISTING, 0, &f);
    if (e) return e;
    vfs_info info;
    vfs_fstat(f, &info);
    u8 *b = malloc(info.size + 1);
    u32 got, total = 0;
    while (!(e = vfs_read(f, b + total, 65536, &got)) && got) total += got;
    vfs_close(f);
    *out = b; *n = total;
    return e ? e : total == info.size ? 0 : -1;
}

static int shadow_check(const char *what, int verbose)
{
    int bad = 0;
    for (int i = 0; i < NSH; i++) {
        vfs_info info;
        int e = vfs_stat(sh[i].path, &info);
        if (!sh[i].used) { if (e != VFS_E_FILE_NOT_FOUND) { if (verbose) printf("   %s: %s should not exist (%d)\n", what, sh[i].path, e); bad++; } continue; }
        u8 *b = NULL; u32 n = 0;
        e = read_all(sh[i].path, &b, &n);
        if (e || n != sh[i].size || memcmp(b, sh[i].data, n)) {
            if (verbose && bad < 5) {
                u32 at = 0; while (at < n && at < sh[i].size && b[at] == sh[i].data[at]) at++;
                printf("   %s: %s differs (e=%d, size %u vs %u, first difference at %u)\n", what, sh[i].path, e, n, sh[i].size, at);
            }
            bad++;
        }
        free(b);
    }
    return bad;
}

static void mkdirs_host(const char *dir, const char *rel)
{
    char p[1024], *s;
    snprintf(p, sizeof p, "%s/%s", dir, rel);
    for (s = p + strlen(dir) + 1; (s = strchr(s, '/')); s++) { *s = 0; mkdir_p(p); *s = '/'; }
}

/* ops random create/write/truncate/rename/delete on files under ROOT; the model in memory. */
static void fuzz(const char *root, u32 seed, int ops, const char *expect, u32 maxsize, int tolerant)
{
    static const char *dirs[] = { "", "\\Sub One", "\\Sub One\\Deeper", "\\Zwei \xc3\xa9t\xc3\xa9" };
    static const char *stems[] = { "a", "File", "a much longer file name than eight dot three", "Mixed.Case.Name", "\xc3\x9c" "ber \xe2\x82\xac", "x.dat", "readme.txt", "Z" };
    char p[256];
    rng = seed;
    memset(sh, 0, sizeof sh);
    snprintf(p, sizeof p, "%s", root); vfs_mkdir(p);
    for (int d = 1; d < 4; d++) { snprintf(p, sizeof p, "%s%s", root, dirs[d]); check(vfs_mkdir(p) == 0, "fuzz: mkdir %s", p); }
    for (int i = 0; i < NSH; i++)
        snprintf(sh[i].path, sizeof sh[i].path, "%s%s\\%s %d", root, dirs[i % 4], stems[(i / 4) % 8], i / 32);
    int counts[6] = {0}, fails = 0, maxfail = 3, refused = 0;
    for (int op = 0; op < ops; op++) {
        int i = (int)rnd(NSH), kind = (int)rnd(10), e = 0;
        shadow_t *s = &sh[i];
        if (!s->used || kind < 2) {                                            /* create (or replace) */
            u32 n = rnd(8) == 0 ? rnd(maxsize) : rnd(maxsize / 16 + 1);
            u8 *d = malloc(n + 1);
            for (u32 k = 0; k < n; k++) d[k] = (u8)rnd(256);
            e = put(s->path, d, n);
            if (!e) { free(s->data); s->data = d; s->size = n; s->used = 1; } else free(d);
            counts[0]++;
        } else if (kind < 5) {                                                 /* write somewhere (may extend) */
            u32 off = rnd(s->size + s->size / 4 + 4096), n = rnd(kind == 4 ? maxsize / 4 : 20000) + 1;
            u8 *d = malloc(n);
            for (u32 k = 0; k < n; k++) d[k] = (u8)rnd(256);
            vfs_file *f; u32 done = 0;
            if (!(e = vfs_open(s->path, VFS_READ | VFS_WRITE, VFS_OPEN_EXISTING, 0, &f))) {
                vfs_seek(f, off, VFS_SEEK_SET, NULL);
                e = vfs_write(f, d, n, &done);
                vfs_close(f);
            }
            if (!e) {
                if (off + n > s->size) { s->data = realloc(s->data, off + n); if (off > s->size) memset(s->data + s->size, 0, off - s->size); s->size = off + n; }
                memcpy(s->data + off, d, n);
            }
            free(d); counts[1]++;
        } else if (kind < 7) {                                                 /* truncate */
            u32 n = rnd(3) ? rnd(s->size + 1) : s->size + rnd(100000);
            vfs_file *f;
            if (!(e = vfs_open(s->path, VFS_READ | VFS_WRITE, VFS_OPEN_EXISTING, 0, &f))) { e = vfs_truncate(f, n); vfs_close(f); }
            if (!e) {
                s->data = realloc(s->data, n + 1);
                if (n > s->size) memset(s->data + s->size, 0, n - s->size);
                s->size = n;
            }
            counts[2]++;
        } else if (kind < 9) {                                                 /* rename onto another slot */
            int j = (int)rnd(NSH);
            if (j == i) continue;
            e = vfs_rename(s->path, sh[j].path, 1);
            if (!e) { free(sh[j].data); sh[j].data = s->data; sh[j].size = s->size; sh[j].used = 1; s->data = NULL; s->size = 0; s->used = 0; }
            else if (e == VFS_E_NOT_SUPPORTED) {                               /* the replaced target may be gone */
                vfs_info info;
                if (sh[j].used && vfs_stat(sh[j].path, &info) == VFS_E_FILE_NOT_FOUND) { free(sh[j].data); sh[j].data = NULL; sh[j].size = 0; sh[j].used = 0; }
            }
            counts[3]++;
        } else {                                                               /* delete */
            e = vfs_delete(s->path);
            if (!e) { free(s->data); s->data = NULL; s->size = 0; s->used = 0; }
            counts[4]++;
        }
        if (e == VFS_E_NOT_SUPPORTED && tolerant) { refused++; e = 0; }
        if (e && fails < maxfail) { printf("   fuzz op %d (kind %d) on %s: error %d\n", op, kind, s->path, e); fails++; }
        if (rnd(25) == 0) vfs_sync();
        if (op % 200 == 199) { int bad = shadow_check("fuzz", 1); if (bad) { check(0, "fuzz: model mismatch after %d operations", op + 1); return; } }
    }
    if (tolerant) printf("   fuzz: %d operations refused with ERROR_NOT_SUPPORTED (index changes the mode does not cover)\n", refused);
    int bad = shadow_check("fuzz", 1);
    check(!fails && !bad, "fuzz seed %u: %d operations (%d creates, %d writes, %d truncates, %d renames, %d deletes), files match the model",
          seed, ops, counts[0], counts[1], counts[2], counts[3], counts[4]);
    check(vfs_sync() == 0, "fuzz: sync");
    for (int i = 0; i < NSH; i++) {                                            /* the expected tree for the host */
        if (!sh[i].used) continue;
        char rel[512], *q;
        snprintf(rel, sizeof rel, "%s", sh[i].path + 3);
        for (q = rel; *q; q++) if (*q == '\\') *q = '/';
        mkdirs_host(expect, rel);
        save(expect, rel, sh[i].data, sh[i].size);
    }
    for (int d = 1; d < 4; d++) {
        char rel[512], *q;
        snprintf(rel, sizeof rel, "%s%s/x", root + 3, dirs[d]);
        for (q = rel; *q; q++) if (*q == '\\') *q = '/';
        mkdirs_host(expect, rel);
    }
}

static void test_exfat(const char *expect, int fuzz_ops)
{
    vfs_volinfo vi;
    vfs_info info;
    memset(&vi, 0, sizeof vi);
    check(vfs_volume_info('C', &vi) == 0 && !strcmp(vi.fs_name, "exFAT") && !vi.read_only, "C: is exFAT, writable (label \"%s\", cluster %u)", vi.label, vi.cluster_size);
    u64 free0 = vi.free_bytes;
    test_known("C:");
    check(vfs_stat("C:\\testdata\\nope.txt", &info) == VFS_E_FILE_NOT_FOUND, "missing file -> ERROR_FILE_NOT_FOUND");
    check(vfs_mkdir("C:\\New Folder") == 0 && vfs_mkdir("C:\\New Folder\\Sub Dir") == 0 && vfs_mkdir("C:\\new folder\\sub dir\\deeper") == 0, "nested mkdir");
    check(vfs_mkdir("C:\\NEW FOLDER") == VFS_E_ALREADY_EXISTS, "mkdir existing -> ERROR_ALREADY_EXISTS");
    const char *hello = "Hello from Portals Core on exFAT!\r\n";
    check(put("C:\\New Folder\\Sub Dir\\deeper\\Hello World.txt", hello, (u32)strlen(hello)) == 0, "write in a deep dir");
    save(expect, "hello.txt", hello, strlen(hello));
    u64 n;
    u8 *back = slurp("c:/new folder/SUB DIR/./deeper/../deeper/hello world.TXT", &n);
    check(back && n == strlen(hello) && !memcmp(back, hello, n), "read back (any case)");
    free(back);
    /* a big file: contiguous (NoFatChain), then made fragmented */
    u32 big = 700000;
    u8 *model = malloc(big);
    u32 x = 777;
    for (u32 i = 0; i < big; i++) { x = x * 1103515245 + 12345; model[i] = (u8)(x >> 16); }
    check(put("C:\\big.bin", model, big) == 0, "write 700000 bytes");
    check(put("C:\\blocker.bin", "b", 1) == 0, "a small file right after it");
    vfs_file *f;
    u32 done;
    vfs_open("C:\\big.bin", VFS_READ | VFS_WRITE, VFS_OPEN_EXISTING, 0, &f);
    vfs_seek(f, 0, VFS_SEEK_END, NULL);
    model = realloc(model, big + 300000);
    for (u32 i = 0; i < 300000; i++) model[big + i] = (u8)(i * 13);
    check(vfs_write(f, model + big, 300000, &done) == 0 && done == 300000, "append 300000 bytes (no room: becomes a FAT chain)");
    vfs_close(f);
    big += 300000;
    back = slurp("C:\\BIG.BIN", &n);
    check(back && n == big && !memcmp(back, model, big), "fragmented file reads back");
    free(back);
    save(expect, "big.bin", model, big);
    /* times with 10 ms resolution, attributes */
    u64 t = 133000000001230000ull;                                       /* 2022-06-17 ... .123 */
    check(vfs_set_times("C:\\big.bin", t, t, t) == 0 && vfs_stat("C:\\big.bin", &info) == 0 &&
          info.mtime == t - t % 100000 && info.ctime == t - t % 100000, "times kept to 10 ms (UTC offset field)");
    check(vfs_set_attr("C:\\big.bin", VFS_ATTR_READONLY | VFS_ATTR_ARCHIVE) == 0 && vfs_stat("C:\\big.bin", &info) == 0 &&
          (info.attr & VFS_ATTR_READONLY) && vfs_delete("C:\\big.bin") == VFS_E_ACCESS_DENIED, "read-only attribute");
    vfs_set_attr("C:\\big.bin", VFS_ATTR_ARCHIVE);
    /* many long names: the directory grows past its first cluster */
    vfs_mkdir("C:\\many");
    int ok = 1;
    for (int i = 0; i < 300; i++) {
        char p[128];
        snprintf(p, sizeof p, "C:\\many\\file number %03d with a long name so the set takes several entries.txt", i);
        if (put(p, p, (u32)strlen(p))) ok = 0;
    }
    check(ok && count_dir("C:\\many") == 300, "300 long-named files in one directory (it grows)");
    for (int i = 0; i < 300; i += 2) {
        char p[128];
        snprintf(p, sizeof p, "C:\\many\\FILE NUMBER %03d WITH A LONG NAME SO THE SET TAKES SEVERAL ENTRIES.TXT", i);
        if (vfs_delete(p)) ok = 0;
    }
    check(ok && count_dir("C:\\many") == 150, "delete 150 of them");
    check(vfs_rename("C:\\many\\file number 001 with a long name so the set takes several entries.txt", "C:\\New Folder\\moved.txt", 0) == 0 &&
          vfs_stat("C:\\New Folder\\moved.txt", &info) == 0, "move file to another dir");
    check(vfs_rename("C:\\New Folder\\moved.txt", "C:\\New Folder\\MOVED.TXT", 0) == 0, "case-only rename");
    check(vfs_rename("C:\\New Folder\\Sub Dir", "C:\\Sub Dir Moved", 0) == 0 &&
          (back = slurp("C:\\Sub Dir Moved\\deeper\\Hello World.txt", &n)) && n == strlen(hello), "move a directory");
    free(back);
    check(vfs_rename("C:\\Sub Dir Moved", "C:\\New Folder\\Sub Dir", 0) == 0, "and back");
    const char *uni = "C:\\New Folder\\" "\xc3\x9c" "n" "\xc3\xaf" "c" "\xc3\xb6" "d" "\xc3\xa9" " \xe2\x9c\x93.txt";
    check(put(uni, "u", 1) == 0 && vfs_stat("C:\\NEW FOLDER\\" "\xc3\xbc" "N" "\xc3\x8f" "C" "\xc3\x96" "D" "\xc3\x89" " \xe2\x9c\x93.TXT", &info) == 0,
          "Unicode name, case-insensitive");
    char longp[1024] = "C:\\New Folder\\";
    for (int i = 0; i < 120; i++) strcat(longp, "\xc3\xa9\xe2\x82\xac");
    strcat(longp, ".txt");
    check(put(longp, "x", 1) == 0 && vfs_stat(longp, &info) == 0 && info.size == 1, "244-character name (17 name entries)");
    check(vfs_delete(longp) == 0, "and delete it");
    check(vfs_rmdir("C:\\many") == VFS_E_DIR_NOT_EMPTY, "rmdir non-empty refused");
    for (int i = 1; i < 300; i += 2) {
        char p[128];
        snprintf(p, sizeof p, "C:\\many\\file number %03d with a long name so the set takes several entries.txt", i);
        vfs_delete(p);
    }
    check(vfs_rmdir("C:\\many") == 0, "rmdir after emptying it");
    /* truncate: shrink to nothing, grow with zeros */
    vfs_open("C:\\blocker.bin", VFS_READ | VFS_WRITE, VFS_OPEN_EXISTING, 0, &f);
    vfs_truncate(f, 0);
    vfs_truncate(f, 50000);
    u8 *z = calloc(1, 50000);
    vfs_seek(f, 0, VFS_SEEK_SET, NULL);
    vfs_read(f, z, 50000, &done);
    int zeros = done == 50000;
    for (int i = 0; i < 50000; i++) if (z[i]) zeros = 0;
    check(zeros, "truncate to 0, grow to 50000: zeros");
    vfs_close(f);
    free(z);
    vfs_delete("C:\\blocker.bin");
    check(vfs_sync() == 0, "sync");
    vfs_volume_info('C', &vi);
    check(free0 - vi.free_bytes <= (u64)big + 64 * vi.cluster_size, "free space accounted (%llu bytes used)", (unsigned long long)(free0 - vi.free_bytes));
    free(model);
    if (fuzz_ops) {
        char e2[512];
        snprintf(e2, sizeof e2, "%s/tree", expect);
        mkdir_p(e2);
        fuzz("C:\\FUZZ", 4242, fuzz_ops, e2, 600000, 0);
    }
}

/* ---- NTFS writing --------------------------------------------------------------------- */
static char ntexp[512];
static void expect_file(const char *path, const void *data, u32 len)      /* path on C: -> EXPECT/tree */
{
    char rel[512], *q;
    snprintf(rel, sizeof rel, "tree/%s", path + 3);
    for (q = rel; *q; q++) if (*q == '\\') *q = '/';
    mkdirs_host(ntexp, rel);
    save(ntexp, rel, data, len);
}
static void unexpect(const char *path)
{
    char p[1024], *q;
    snprintf(p, sizeof p, "%s/tree/%s", ntexp, path + 3);
    for (q = p + strlen(ntexp); *q; q++) if (*q == '\\') *q = '/';
    remove(p);
}
static int rewrite(const char *path, u64 off, const void *data, u32 len)
{
    vfs_file *f;
    u32 done;
    int e = vfs_open(path, VFS_READ | VFS_WRITE, VFS_OPEN_EXISTING, 0, &f);
    if (e) return e;
    vfs_seek(f, (long long)off, VFS_SEEK_SET, NULL);
    e = vfs_write(f, data, len, &done);
    vfs_close(f);
    return e ? e : done == len ? 0 : -1;
}
static int resize(const char *path, u64 size)
{
    vfs_file *f;
    int e = vfs_open(path, VFS_READ | VFS_WRITE, VFS_OPEN_EXISTING, 0, &f);
    if (!e) { e = vfs_truncate(f, size); vfs_close(f); }
    return e;
}

static void test_ntfsw(const char *expect, int mode, int fuzz_ops)
{
    snprintf(ntexp, sizeof ntexp, "%s", expect);
    ntfs_write_mode = mode;
    const char *mname = mode == NTFS_WRITE_FULL ? "full" : "safe";
    vfs_volinfo vi;
    vfs_info info;
    memset(&vi, 0, sizeof vi);
    int ve = vfs_volume_info('C', &vi);
    check(ve == 0 && !strcmp(vi.fs_name, "NTFS") && !vi.read_only, "C: is NTFS, writable with ntfs_write = %s", mname);
    test_known("C:");
    /* 1. overwrite in place inside a non-resident file (no size change) */
    u64 n;
    u8 *big = slurp("C:\\TestData\\big.bin", &n), *back = NULL;
    u32 bign = (u32)n;
    big = realloc(big, bign + 400000);
    for (u32 i = 0; i < 4000; i++) big[100000 + i] = (u8)(i * 7);
    check(rewrite("C:\\TestData\\big.bin", 100000, big + 100000, 4000) == 0 && (back = slurp("C:\\TestData\\big.bin", &n)) &&
          n == bign && !memcmp(back, big, bign), "overwrite 4000 bytes in place (non-resident, size unchanged)");
    free(back);
    /* 2. resize within the allocation, then append (new clusters from $Bitmap) */
    check(resize("C:\\TestData\\big.bin", bign - 100) == 0 && resize("C:\\TestData\\big.bin", bign - 50) == 0, "shrink and grow within the allocated clusters");
    memset(big + bign - 100, 0, 50);
    bign -= 50;
    for (u32 i = 0; i < 300000; i++) big[bign + i] = (u8)(i ^ (i >> 8));
    check(rewrite("C:\\TestData\\big.bin", bign, big + bign, 300000) == 0, "append 300000 bytes (clusters from $Bitmap)");
    bign += 300000;
    back = slurp("C:\\TestData\\big.bin", &n);
    check(back && n == bign && !memcmp(back, big, bign), "big file reads back (%u bytes)", bign);
    free(back);
    expect_file("C:\\TestData\\big.bin", big, bign);
    /* 3. a resident file: overwrite, grow resident, grow past the record (non-resident) */
    u8 res[3000];
    for (int i = 0; i < 3000; i++) res[i] = (u8)('a' + i % 26);
    u8 *orig = slurp("C:\\Small\\res.txt", &n);
    check(orig && n == 20, "a small resident file (20 bytes)");
    memcpy(res, orig ? orig : res, 20);
    free(orig);
    check(rewrite("C:\\Small\\res.txt", 5, res + 5, 10) == 0, "overwrite inside a resident $DATA");
    check(rewrite("C:\\Small\\res.txt", 20, res + 20, 280) == 0 && vfs_stat("C:\\Small\\res.txt", &info) == 0 && info.size == 300, "grow it to 300 bytes (still resident)");
    check(rewrite("C:\\Small\\res.txt", 300, res + 300, 2700) == 0 && (back = slurp("C:\\Small\\res.txt", &n)) && n == 3000 && !memcmp(back, res, 3000),
          "grow it to 3000 bytes (becomes non-resident)");
    free(back);
    expect_file("C:\\Small\\res.txt", res, 3000);
    /* 4. creating in a small folder ($INDEX_ROOT only) */
    int made = 0, e = 0;
    for (int i = 0; i < 12 && !e; i++) {
        char p[128], body[64];
        snprintf(p, sizeof p, "C:\\Small\\created %02d.txt", i);
        snprintf(body, sizeof body, "file %d made by Portals\r\n", i);
        e = put(p, body, (u32)strlen(body));
        if (!e) { made++; expect_file(p, body, (u32)strlen(body)); }
    }
    if (mode == NTFS_WRITE_SAFE) check(made >= 3 && (e == 0 || e == VFS_E_NOT_SUPPORTED), "safe: %d files created in a small folder, then %s", made, e ? "refused (the root is full: ERROR_NOT_SUPPORTED)" : "no refusal");
    else check(made == 12 && !e, "full: 12 files created in a once-small folder (it becomes large)");
    check(vfs_mkdir("C:\\Small\\Sub Dir") == 0 || mode == NTFS_WRITE_SAFE, "mkdir in it");
    check(vfs_delete("C:\\Small\\created 00.txt") == 0 && vfs_delete("C:\\Small\\created 01.txt") == 0, "delete two of them");
    unexpect("C:\\Small\\created 00.txt"); unexpect("C:\\Small\\created 01.txt");
    if (vfs_stat("C:\\Small\\Sub Dir", &info)) check(vfs_mkdir("C:\\Small\\Sub Dir") == 0, "mkdir in it (after deleting two files)");
    char body[] = "inside a new folder\r\n";
    check(put("C:\\Small\\Sub Dir\\x.txt", body, sizeof body - 1) == 0, "file in the new folder");
    check(vfs_rename("C:\\Small\\Sub Dir\\x.txt", "C:\\Small\\Sub Dir\\Y.TXT", 0) == 0, "rename inside a folder");
    check(vfs_rename("C:\\Small\\Sub Dir\\Y.TXT", "C:\\Small\\moved.txt", 0) == 0 && vfs_stat("C:\\Small\\moved.txt", &info) == 0 &&
          info.size == sizeof body - 1, "move to another folder");
    expect_file("C:\\Small\\moved.txt", body, sizeof body - 1);
    check(vfs_rmdir("C:\\Small\\Sub Dir") == 0 && vfs_stat("C:\\Small\\Sub Dir", &info) == VFS_E_FILE_NOT_FOUND, "rmdir the emptied folder");
    u64 t = 133000000001234567ull;
    check(vfs_set_times("C:\\Small\\moved.txt", t, t, t) == 0 && vfs_set_attr("C:\\Small\\moved.txt", VFS_ATTR_READONLY | VFS_ATTR_ARCHIVE) == 0 &&
          vfs_stat("C:\\Small\\moved.txt", &info) == 0 && info.mtime == t && (info.attr & VFS_ATTR_READONLY), "times (100 ns) and attributes");
    for (int i = 2; i < made; i++) {
        char p[128], b2[64];
        snprintf(p, sizeof p, "C:\\Small\\created %02d.txt", i);
        snprintf(b2, sizeof b2, "file %d made by Portals\r\n", i);
        back = slurp(p, &n);
        if (!back || n != strlen(b2) || memcmp(back, b2, n)) { check(0, "read back %s", p); }
        free(back);
    }
    /* 5. the root folder is a large index ($INDEX_ALLOCATION) */
    e = put("C:\\Root File.txt", body, sizeof body - 1);
    if (mode == NTFS_WRITE_SAFE) check(e == VFS_E_NOT_SUPPORTED, "safe: creating in the root (a B-tree index) is refused with ERROR_NOT_SUPPORTED");
    else { check(e == 0, "full: create in the root (B-tree insertion)"); expect_file("C:\\Root File.txt", body, sizeof body - 1); }
    /* 6. refusals per file */
    check(rewrite("C:\\TestData\\sparse.bin", 0, "x", 1) == VFS_E_NOT_SUPPORTED, "writing a sparse file is refused");
    back = slurp("C:\\TestData\\sparse.bin", &n);
    check(back && n == 1048576 + 5 && !memcmp(back + 1048576, "tail\n", 5), "the sparse file still reads (%llu bytes)", (unsigned long long)n);
    free(back);
    if (vfs_stat("C:\\TestData\\xattrs.bin", &info) == 0)
        check(rewrite("C:\\TestData\\xattrs.bin", 0, "x", 1) == VFS_E_NOT_SUPPORTED, "writing a file with an $ATTRIBUTE_LIST is refused");
    /* 7. full: hundreds of files (leaf splits, root promotion, $MFT growth), deletes */
    if (mode == NTFS_WRITE_FULL) {
        check(vfs_mkdir("C:\\Lots") == 0, "mkdir C:\\Lots");
        int ok = 1;
        for (int i = 0; i < 400 && ok; i++) {
            char p[160];
            snprintf(p, sizeof p, "C:\\Lots\\%s number %03d with a fairly long name.txt", (i % 3) ? "File" : "Another", (i * 37) % 400);
            if (put(p, p, (u32)strlen(p))) { ok = 0; printf("   create %s failed\n", p); }
        }
        check(ok && count_dir("C:\\Lots") == 400, "400 files in one folder (%d listed)", count_dir("C:\\Lots"));
        int found = 0, refused = 0, deleted = 0;
        for (int i = 0; i < 400; i++) {
            char p[160];
            snprintf(p, sizeof p, "C:\\Lots\\%s number %03d with a fairly long name.txt", (i % 3) ? "File" : "Another", (i * 37) % 400);
            if (!vfs_stat(p, &info) && info.size == strlen(p)) found++;
            if (i % 4 == 0) { int r = vfs_delete(p); if (!r) deleted++; else if (r == VFS_E_NOT_SUPPORTED) refused++; else printf("   delete %s: %d\n", p, r); }
        }
        check(found == 400, "every one found by name (%d)", found);
        check(deleted == 100 && !refused, "delete 100 of them (%d deleted, %d refused)", deleted, refused);
        check(count_dir("C:\\Lots") == 400 - deleted, "the rest are listed");
        /* churn in a big folder: random creates and deletes against a model
         * (splits, rotations, merges, index rebuilds) */
        static u8 present[1500];
        vfs_mkdir("C:\\Churn");
        int churn_ok = 1, nfiles = 0;
        rng = 99;
        for (int op = 0; op < 4000 && churn_ok; op++) {
            int k = (int)rnd(1500);
            char p[160];
            snprintf(p, sizeof p, "C:\\Churn\\%s %04d%s", k % 3 ? "item" : "An item with a longer name", k, k % 7 ? ".txt" : "");
            int r = present[k] ? vfs_delete(p) : put(p, p, (u32)strlen(p));
            if (r) { printf("   churn op %d on %s: %d\n", op, p, r); churn_ok = 0; }
            else { present[k] ^= 1; nfiles += present[k] ? 1 : -1; }
            if (op % 1000 == 999 && count_dir("C:\\Churn") != nfiles) { printf("   churn: %d listed, %d expected\n", count_dir("C:\\Churn"), nfiles); churn_ok = 0; }
        }
        for (int k = 0; k < 1500 && churn_ok; k++) {
            char p[160];
            snprintf(p, sizeof p, "C:\\Churn\\%s %04d%s", k % 3 ? "item" : "An item with a longer name", k, k % 7 ? ".txt" : "");
            if ((vfs_stat(p, &info) == 0) != present[k]) { printf("   churn: %s %s\n", p, present[k] ? "missing" : "should be gone"); churn_ok = 0; }
            else if (present[k] && k % 2) { if (vfs_delete(p)) churn_ok = 0; else { present[k] = 0; nfiles--; } }
            else if (present[k]) expect_file(p, p, (u32)strlen(p));
        }
        check(churn_ok && count_dir("C:\\Churn") == nfiles, "4000 random creates/deletes in one folder, every name found or gone as the model says (%d left)", nfiles);
        for (int i = 0; i < 400; i++) {
            char p[160];
            snprintf(p, sizeof p, "C:\\Lots\\%s number %03d with a fairly long name.txt", (i % 3) ? "File" : "Another", (i * 37) % 400);
            if (!vfs_stat(p, &info)) { u8 *d = slurp(p, &n); if (d) { expect_file(p, d, (u32)n); free(d); } }
        }
        if (fuzz_ops) {
            char e2[512];
            snprintf(e2, sizeof e2, "%s/fuzz", expect);
            mkdir_p(e2);
            fuzz("C:\\FUZZ", 777, fuzz_ops, e2, 400000, 1);
        }
    }
    check(vfs_sync() == 0, "sync (the dirty flag is cleared)");
    free(big);
}

static void test_ntfsro(const char *why, int known)
{
    vfs_volinfo vi;
    memset(&vi, 0, sizeof vi);
    ntfs_write_mode = NTFS_WRITE_FULL;
    int e = vfs_volume_info('C', &vi);
    vfs_file *f;
    check(e == 0 && vi.read_only && vfs_open("C:\\new.txt", VFS_WRITE, VFS_CREATE_NEW, 0, &f) == VFS_E_WRITE_PROTECT,
          "%s: mounted read-only even with ntfs_write = full, writes refused", why);
    if (known) test_known("C:");
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: test_host fat|ntfs|parts IMAGE [EXPECT_DIR|N]\n"); return 2; }
    host_disk(argv[2], 512);
    vfs_init();
    if (!strcmp(argv[1], "fat")) test_fat(argc > 3 ? argv[3] : "/tmp");
    else if (!strcmp(argv[1], "ntfsw")) test_ntfsw(argc > 3 ? argv[3] : "/tmp", argc > 4 && !strcmp(argv[4], "full") ? NTFS_WRITE_FULL : NTFS_WRITE_SAFE, argc > 5 ? atoi(argv[5]) : 0);
    else if (!strcmp(argv[1], "ntfsro")) test_ntfsro(argc > 3 ? argv[3] : "refused", argc <= 4);
    else if (!strcmp(argv[1], "exfat")) test_exfat(argc > 3 ? argv[3] : "/tmp", argc > 4 ? atoi(argv[4]) : 1500);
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
