/*
 * test_cache.c - the block cache's write ordering, on the build machine.
 *
 *   test_cache IMAGE WORKDIR
 *
 * IMAGE is a fresh FAT volume (run-host.sh makes it with mkfs.fat). The
 * disk is held in memory and every sector write is logged. The test does
 * file work through the VFS (which writes back through bcache.c) and then
 * checks, for the writes that reached the "disk":
 *   1. ordering: within each sync, no FAT sector is written after the
 *      directory sector that holds a new file's entry (FAT before dirent),
 *      and the file's data is written before its entry;
 *   2. crash consistency: the image is rebuilt write by write and after
 *      every write (= a power cut at that moment) fsck.fat -n must find
 *      nothing worse than what FAT-before-entry ordering allows: lost
 *      clusters, clusters past a file's end (an append not yet counted in
 *      its entry), a half-written long name, FAT copies that differ, a
 *      stale free-cluster count. Never an entry pointing at free or
 *      foreign clusters or a chain shorter than the file;
 *   3. eviction: with far more dirty blocks than the cache holds, the
 *      order still holds (sampled fsck runs).
 * With a third argument "exfat" the image is exFAT: the same workload, with
 * fsck.exfat as the judge (it reports clusters in use but marked free,
 * entries pointing at free clusters, bad entry set checksums; clusters
 * marked used that nothing points to are what a power cut may leave).
 * Prints PASS/FAIL lines; exits 1 on failure.
 */
#include "../../fs/fs.h"
#include <stdarg.h>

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

/* ---- a disk in memory that logs its writes --------------------------------------- */
typedef struct { u64 lba; u32 n; u8 *data; int barrier; } wlog;
static u8 *disk, *orig;
static u64 disk_bytes;
static wlog *log_;
static size_t n_log, cap_log;
static int recording;

static void log_add(u64 lba, u32 n, const void *data, int barrier)
{
    if (!recording) return;
    if (n_log == cap_log) { cap_log = cap_log ? cap_log * 2 : 1024; log_ = realloc(log_, cap_log * sizeof *log_); }
    log_[n_log].lba = lba; log_[n_log].n = n; log_[n_log].barrier = barrier;
    log_[n_log].data = data ? malloc((size_t)n * 512) : NULL;
    if (data) memcpy(log_[n_log].data, data, (size_t)n * 512);
    n_log++;
}
static int m_read(blkdev *d, u64 lba, u32 n, void *buf) { (void)d; memcpy(buf, disk + lba * 512, (size_t)n * 512); return 0; }
static int m_write(blkdev *d, u64 lba, u32 n, const void *buf) { (void)d; memcpy(disk + lba * 512, buf, (size_t)n * 512); log_add(lba, n, buf, 0); return 0; }
static int m_flush(blkdev *d) { (void)d; log_add(0, 0, NULL, 1); return 0; }

/* ---- the volume's layout (from the boot sector) ------------------------------------- */
static u32 fat_start, fat_end, data_start, spc;
static void layout(void)
{
    u8 *b = orig;
    u32 reserved = b[14] | b[15] << 8, nfats = b[16], fatsz = b[22] | b[23] << 8;
    u32 root_entries = b[17] | b[18] << 8;
    if (!fatsz) fatsz = b[36] | b[37] << 8 | b[38] << 16 | (u32)b[39] << 24;
    spc = b[13];
    fat_start = reserved; fat_end = reserved + nfats * fatsz;
    data_start = fat_end + (root_entries * 32 + 511) / 512;
}
static int is_fat(u64 lba, u32 n) { return lba < fat_end && lba + n > fat_start; }

/* The log entry that writes the 8.3 entry name11 (searching from `from`), or -1. */
static long find_entry_write(const char *name11, size_t from)
{
    for (size_t i = from; i < n_log; i++) {
        if (!log_[i].data) continue;
        for (u32 k = 0; k < log_[i].n * 512; k += 32)
            if (!memcmp(log_[i].data + k, name11, 11) && log_[i].data[k + 11] != 0x0F) return (long)i;
    }
    return -1;
}
/* The last write before index `upto` that has these bytes in it, or -1. */
static long find_bytes_write(const u8 *pat, u32 len, size_t from, size_t upto)
{
    long r = -1;
    for (size_t i = from; i < upto && i < n_log; i++) {
        if (!log_[i].data) continue;
        for (u32 k = 0; k + len <= log_[i].n * 512; k++) if (!memcmp(log_[i].data + k, pat, len)) { r = (long)i; break; }
    }
    return r;
}

/* ---- crash replay ------------------------------------------------------------------- */
static const char *workdir;
static int exfat_mode;
static int fsck_ok(const char *img, char *why, size_t whysz)
{
    char cmd[1024];
    if (exfat_mode) {
        snprintf(cmd, sizeof cmd, "fsck.exfat -n '%s' 2>&1", img);
        FILE *p = popen(cmd, "r");
        char line[512];
        int ok = 1;
        why[0] = 0;
        while (p && fgets(line, sizeof line, p)) {
            /* acceptable after a power cut: an appended chain the entry does not count yet */
            if (strstr(line, "ERROR") && !strstr(line, "more clusters are allocated")) {
                ok = 0;
                if (!why[0]) snprintf(why, whysz, "%s", line);
            }
        }
        if (p) pclose(p);
        return ok;
    }
    snprintf(cmd, sizeof cmd, "fsck.fat -n -V '%s' 2>&1", img);
    FILE *p = popen(cmd, "r");
    char line[512];
    int ok = 1;
    why[0] = 0;
    while (p && fgets(line, sizeof line, p)) {
        /* acceptable after a power cut: clusters marked used that nothing points to, a stale free count */
        if (strstr(line, "Reclaimed") || strstr(line, "unused cluster") || strstr(line, "Free cluster summary") ||
            strstr(line, "free clusters") || strstr(line, "Checking") || strstr(line, "Starting") || strstr(line, "fsck.fat") ||
            strstr(line, "files,") || strstr(line, "Leaving") || strstr(line, "Perform changes") || strstr(line, "Auto-") ||
            strstr(line, "should be") || strstr(line, "Free cluster") || strstr(line, "lost") || line[0] == '\n') continue;
        if (strstr(line, "FATs differ but appear to be intact")) continue;   /* FAT copy 2 not yet written */
        if (strstr(line, "Orphaned long file name part")) continue;          /* half a name: fsck drops it, no data lost */
        if (strstr(line, "cluster chain length is >")) continue;            /* appended clusters the entry does not count yet */
        if (strstr(line, "differ") || strstr(line, "Contains a free cluster") || strstr(line, "cluster chain") ||
            strstr(line, "size") || strstr(line, "cross") || strstr(line, "free cluster") || strstr(line, "Bad") ||
            strstr(line, "invalid") || strstr(line, "Orphan") || strstr(line, "dot") || strstr(line, "beyond") ||
            strstr(line, "ends with") || strstr(line, "has a size") || strstr(line, "unterminated")) {
            ok = 0;
            if (!why[0]) snprintf(why, whysz, "%s", line);
        }
    }
    if (p) pclose(p);
    return ok;
}

/* Rebuild the image write by write from `orig`; fsck after every `step`-th write
 * (and the last). Returns the number of bad states found. */
static int replay(size_t from, size_t to, int step, const char *what)
{
    char img[512], why[512];
    snprintf(img, sizeof img, "%s/replay.img", workdir);
    u8 *state = malloc(disk_bytes);
    memcpy(state, orig, disk_bytes);
    for (size_t i = 0; i < from; i++) if (log_[i].data) memcpy(state + log_[i].lba * 512, log_[i].data, (size_t)log_[i].n * 512);
    int bad = 0, checked = 0;
    for (size_t i = from; i < to; i++) {
        if (!log_[i].data) continue;
        memcpy(state + log_[i].lba * 512, log_[i].data, (size_t)log_[i].n * 512);
        if ((i - from) % (size_t)step && i + 1 < to) continue;
        FILE *f = fopen(img, "wb");
        fwrite(state, 1, disk_bytes, f);
        fclose(f);
        checked++;
        if (!fsck_ok(img, why, sizeof why)) {
            if (!bad) {
                printf("   %s: power cut after write %zu of %zu (sector %llu, %u sectors): fsck.fat says: %s", what, i - from + 1, to - from,
                       (unsigned long long)log_[i].lba, log_[i].n, why);
                char keep[600];
                snprintf(keep, sizeof keep, "cp '%s' '%s/first-bad.img'", img, workdir);
                if (system(keep)) { }
            }
            bad++;
        }
    }
    free(state);
    check(!bad, "%s: %d power-cut points checked with fsck.fat, %d inconsistent", what, checked, bad);
    return bad;
}

static int put(const char *path, const void *data, u32 len)
{
    vfs_file *f;
    int e = vfs_open(path, VFS_READ | VFS_WRITE, VFS_CREATE_ALWAYS, 0, &f);
    if (e && e != VFS_E_ALREADY_EXISTS) return e;
    u32 done;
    e = len ? vfs_write(f, data, len, &done) : 0;
    vfs_close(f);
    return e;
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: test_cache IMAGE WORKDIR [exfat]\n"); return 2; }
    workdir = argv[2];
    exfat_mode = argc > 3 && !strcmp(argv[3], "exfat");
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 2; }
    fseek(f, 0, SEEK_END);
    disk_bytes = (u64)ftell(f);
    fseek(f, 0, SEEK_SET);
    disk = malloc(disk_bytes); orig = malloc(disk_bytes);
    if (fread(disk, 1, disk_bytes, f) != disk_bytes) return 2;
    fclose(f);
    memcpy(orig, disk, disk_bytes);
    if (!exfat_mode) layout();

    static blkdev mem;
    strcpy(mem.name, "mem0");
    mem.sector_size = 512; mem.sectors = disk_bytes / 512;
    mem.read = m_read; mem.write = m_write; mem.flush = m_flush;
    blk_register(&mem);
    vfs_init();
    vfs_volinfo vi;
    memset(&vi, 0, sizeof vi);
    int vierr = vfs_volume_info('C', &vi);
    check(vierr == 0, "volume mounted (%s, %u bytes per cluster)", vi.fs_name, vi.cluster_size);
    vfs_sync();
    memcpy(orig, disk, disk_bytes);                            /* the state the log starts from */
    recording = 1;

    /* 1. a new file with data: FAT, then data, then the entry */
    static u8 data[20000];
    for (u32 i = 0; i < sizeof data; i++) data[i] = (u8)(i * 7 + 3);
    memcpy(data, "PORTALS-DATA-MARK", 17);
    size_t s1 = n_log;
    put("C:\\FILE1.TXT", data, sizeof data);
    if (exfat_mode) {                                           /* data before the entry set naming it */
        static const u8 uname[] = { 'F', 0, 'I', 0, 'L', 0, 'E', 0, '1', 0, '.', 0, 'T', 0, 'X', 0, 'T', 0 };
        vfs_sync();
        long namew = find_bytes_write(uname, sizeof uname, s1, n_log);
        long dataw = find_bytes_write((const u8 *)"PORTALS-DATA-MARK", 17, s1, n_log);
        check(namew >= 0 && dataw >= 0 && dataw < namew, "file data written before its directory entry set (#%ld < #%ld)",
              dataw - (long)s1, namew - (long)s1);
    } else {
    u64 writes_before_sync = 0;                                 /* (file data of whole blocks goes straight out) */
    for (size_t i = s1; i < n_log; i++) if (log_[i].data && (log_[i].lba < data_start || find_entry_write("FILE1   TXT", i) == (long)i)) writes_before_sync++;
    vfs_sync();
    size_t e1 = n_log;
    check(writes_before_sync == 0, "write-back: no FAT or directory sector reached the disk before sync (%llu did)", (unsigned long long)writes_before_sync);
    long dirw = find_entry_write("FILE1   TXT", s1);
    long lastfat = -1;
    for (size_t i = s1; i < e1; i++) if (log_[i].data && is_fat(log_[i].lba, log_[i].n)) lastfat = (long)i;
    long dataw = find_bytes_write((const u8 *)"PORTALS-DATA-MARK", 17, s1, e1);
    int barrier_between = 0;
    for (long i = lastfat; i >= 0 && i < dirw; i++) if (log_[i].barrier) barrier_between = 1;
    check(dirw > 0 && lastfat >= 0 && lastfat < dirw && barrier_between,
          "FAT written (and flushed) before the directory entry (last FAT write #%ld, entry #%ld)", lastfat - (long)s1, dirw - (long)s1);
    check(dataw >= 0 && dataw < dirw, "file data written before the directory entry (#%ld < #%ld)", dataw - (long)s1, dirw - (long)s1);
    }

    /* 2. folders, many files (the directory grows), append, truncate, rename, delete */
    vfs_mkdir("C:\\DIR");
    vfs_mkdir("C:\\DIR\\SUB");
    for (int i = 0; i < 40; i++) {
        char p[64];
        snprintf(p, sizeof p, "C:\\DIR\\a file with a long name %02d.txt", i);
        put(p, data, 300 + 97 * (u32)i);
        if (i % 10 == 9) vfs_sync();
    }
    vfs_file *g;
    vfs_open("C:\\FILE1.TXT", VFS_READ | VFS_WRITE, VFS_OPEN_EXISTING, 0, &g);
    vfs_seek(g, 0, VFS_SEEK_END, NULL);
    u32 done;
    vfs_write(g, data, 9000, &done);
    vfs_close(g);
    vfs_sync();
    vfs_open("C:\\FILE1.TXT", VFS_READ | VFS_WRITE, VFS_OPEN_EXISTING, 0, &g);
    vfs_truncate(g, 1000);
    vfs_close(g);
    vfs_rename("C:\\DIR\\a file with a long name 05.txt", "C:\\DIR\\SUB\\moved.txt", 0);
    for (int i = 10; i < 30; i++) {
        char p[64];
        snprintf(p, sizeof p, "C:\\DIR\\a file with a long name %02d.txt", i);
        vfs_delete(p);
    }
    vfs_sync();
    size_t e2 = n_log;
    replay(0, e2, 1, "create/mkdir/append/truncate/rename/delete");

    /* 3. eviction: thousands of small files = more dirty blocks than the cache holds */
    size_t s3 = n_log;
    vfs_mkdir("C:\\MANY");
    int ok = 1;
    for (int i = 0; i < 1500 && ok; i++) {
        char p[64];
        snprintf(p, sizeof p, "C:\\MANY\\F%04d.BIN", i);
        if (put(p, data + i, 200)) ok = 0;
    }
    size_t mid3 = n_log;
    vfs_sync();
    size_t e3 = n_log;
    check(ok, "1500 small files written");
    check(mid3 > s3, "the cache had to write back before sync (evictions: %zu writes)", mid3 - s3);
    replay(s3, e3, (int)((e3 - s3) / 60 + 1), "eviction under pressure");

    /* and the final image is clean and complete */
    FILE *o = fopen(argv[1], "wb");
    fwrite(disk, 1, disk_bytes, o);
    fclose(o);
    extern u64 bc_hits, bc_misses, bc_writes_out, bc_direct;
    printf("   cache: %llu hits, %llu misses, %llu blocks written back, %llu direct transfers; %zu disk writes logged\n",
           (unsigned long long)bc_hits, (unsigned long long)bc_misses, (unsigned long long)bc_writes_out,
           (unsigned long long)bc_direct, n_log);
    printf("cache: %d failure(s)\n", failures);
    return failures != 0;
}
