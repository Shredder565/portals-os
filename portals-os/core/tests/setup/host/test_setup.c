/*
 * test_setup.c - host tests of drivers/setup (disktab.c, probe.c, mkfs.c) on disk
 * images in memory: every write is recorded, and for each case the power is cut
 * after every single write - also with the writes since the last flush lost in any
 * combination, as a disk's own cache may do - and the disk looked at again.
 *
 *   test_setup               all checks and the fuzzing
 *   test_setup ntfs|fat FILE FIRST COUNT     format part of an image file (run-host.sh checks it with other tools)
 *   test_setup what FILE     say what is on a disk image (run-host.sh compares)
 */
#define _FILE_OFFSET_BITS 64
#include "../../../drivers/setup/setup.h"
#include <unistd.h>
#include <fcntl.h>

static int checks, fails;
#define OK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- a disk in memory with a log of what was written ---- */
#define SECS (300ull * 2048)
typedef struct { u64 lba; u32 n; int epoch; u8 *old, *new_; } wr;
static u8 *disk;
static wr logw[4096];
static int nlog, epoch, logging;
static u64 lo, hi;                                          /* if hi: writes outside are an error (or the table's sectors) */
static int bad_writes, table_ok;
static int rd(void *c, u64 l, u32 n, void *b) { (void)c; if (l + n > SECS || l + n < l) return -1; memcpy(b, disk + l * 512, n * 512ull); return 0; }
static int wt(void *c, u64 l, u32 n, const void *b)
{
    (void)c;
    if (l + n > SECS || l + n < l) { bad_writes++; return -1; }
    int in = hi && l >= lo && l + n <= hi, tab = table_ok && (l + n <= 34 || l >= SECS - 33);
    if (!in && !tab) { bad_writes++; return -1; }
    if (logging && nlog < 4096) {
        wr *w = &logw[nlog++];
        w->lba = l; w->n = n; w->epoch = epoch;
        w->old = malloc(n * 512ull); w->new_ = malloc(n * 512ull);
        memcpy(w->old, disk + l * 512, n * 512ull); memcpy(w->new_, b, n * 512ull);
    }
    memcpy(disk + l * 512, b, n * 512ull);
    return 0;
}
static int fl(void *c) { (void)c; epoch++; return 0; }
static const sio io = { NULL, rd, wt, fl, SECS };
static void log_clear(void) { for (int i = 0; i < nlog; i++) { free(logw[i].old); free(logw[i].new_); } nlog = 0; epoch = 0; }
static void log_undo(void) { for (int i = nlog - 1; i >= 0; i--) memcpy(disk + logw[i].lba * 512, logw[i].old, logw[i].n * 512ull); }
static void put(int i) { memcpy(disk + logw[i].lba * 512, logw[i].new_, logw[i].n * 512ull); }

static u64 seed = 88172645463325252ull;
static u64 rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }
static void guid(u8 *g) { u64 a = rnd(), b = rnd(); memcpy(g, &a, 8); memcpy(g + 8, &b, 8); }

static int same_list(const disktab *a, const disktab *b)
{
    if (a->kind != b->kind || a->n != b->n) return 0;
    for (int i = 0; i < a->n; i++) if (a->p[i].first != b->p[i].first || a->p[i].last != b->p[i].last || a->p[i].mbr != b->p[i].mbr || memcmp(a->p[i].uniq, b->p[i].uniq, 16) || memcmp(a->p[i].type, b->p[i].type, 16)) return 0;
    return 1;
}

/* Commit `n` over the disk as it is, with the power cut everywhere. */
static void cut_everywhere(const char *name, disktab *n, int fresh)
{
    static disktab before, after, now;
    OK(!tab_read(&io, &before), "%s: read", name);
    lo = hi = 0; table_ok = 1; bad_writes = 0;
    log_clear(); logging = 1;
    OK(!tab_commit(&io, n, fresh), "%s: commit", name);
    logging = 0;
    OK(!bad_writes, "%s: %d writes outside the table", name, bad_writes);
    OK(!tab_read(&io, &after) && after.kind == TAB_GPT && !after.damaged && !after.why[0], "%s: the new table: %s", name, after.why);
    int cuts = 0, olds = 0, news = 0, lost = 0;
    for (int k = 0; k <= nlog; k++) {                                       /* k writes were sent */
        int e = k ? logw[k - 1].epoch : 0, first = k;
        while (first > 0 && logw[first - 1].epoch == e) first--;             /* those after the last flush may be lost in any combination */
        int open_ = k - first > 6 ? 6 : k - first;
        for (int m = 0; m < 1 << open_; m++)
            for (int torn = 0; torn < 2; torn++) {                           /* torn: the last one stopped half way */
                if (torn && (!k || logw[k - 1].n < 2)) continue;
                log_undo();
                for (int i = 0; i < first; i++) put(i);
                for (int i = first; i < k; i++) if (!(m >> (i - first) & 1)) put(i);
                if (torn) memcpy(disk + (logw[k - 1].lba + logw[k - 1].n / 2) * 512, logw[k - 1].old + logw[k - 1].n / 2 * 512, (logw[k - 1].n - logw[k - 1].n / 2) * 512ull);
                cuts++;
                if (tab_read(&io, &now)) { lost++; continue; }
                if (same_list(&now, &before)) olds++; else if (same_list(&now, &after)) news++; else lost++;
            }
    }
    log_undo();
    for (int i = 0; i < nlog; i++) put(i);
    OK(!lost, "%s: %d of %d cuts leave neither the old nor the new table", name, lost, cuts);
    OK(olds && news, "%s: old %d new %d", name, olds, news);
    printf("     %-34s %d writes, %d cuts: old table %d, new table %d, neither %d\n", name, nlog, cuts, olds, news, lost);
}

static u64 hash(u64 first, u64 n) { return fnv64(disk + first * 512, n * 512, 0xCBF29CE484222325ull); }
static void noise(u64 first, u64 n) { u64 *p = (u64 *)(disk + first * 512); for (u64 i = 0; i < n * 64; i++) p[i] = rnd(); }

static const u8 t_data[16] = { 0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44, 0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7 };
static const u8 t_msr[16] = { 0x16, 0xE3, 0xC9, 0xE3, 0x5C, 0x0B, 0xB8, 0x4D, 0x81, 0x7D, 0xF9, 0x2D, 0xF0, 0x02, 0x15, 0xAE };

static void commit(disktab *t, int fresh) { table_ok = 1; OK(!tab_commit(&io, t, fresh), "commit"); table_ok = 0; }
static void windows_disk(disktab *t)                          /* ESP, MSR, NTFS, 150 MB free, recovery */
{
    u8 g[16];
    memset(disk, 0, SECS * 512);
    guid(g); tab_new(t, SECS, g);
    guid(g); tab_add(t, part_type_esp, g, 2048, 20 * 2048, "EFI system partition");
    guid(g); tab_add(t, t_msr, g, 21 * 2048, 16 * 2048, "Microsoft reserved partition");
    guid(g); tab_add(t, t_data, g, 37 * 2048, 80 * 2048, "Basic data partition");
    guid(g); tab_add(t, t_data, g, SECS - 21 * 2048, 20 * 2048, "Recovery");
    commit(t, 1);
    for (int i = 0; i < t->n; i++) noise(t->p[i].first, t->p[i].last - t->p[i].first + 1);
}

static void mbr_disk(void)
{
    memset(disk, 0, SECS * 512);
    u8 *e = disk + 446;
    static const u32 p[3][3] = { { 0x07, 2048, 50 * 2048 }, { 0x83, 51 * 2048, 100 * 2048 }, { 0x82, 151 * 2048, 10 * 2048 } };
    for (int i = 0; i < 3; i++) { e[16 * i + 4] = (u8)p[i][0]; memcpy(e + 16 * i + 8, &p[i][1], 4); memcpy(e + 16 * i + 12, &p[i][2], 4); }
    e[0] = 0x80; disk[510] = 0x55; disk[511] = 0xAA;
}

static void tables(void)
{
    static disktab t, n, r;
    static tregion f[8];
    u8 g[16];
    /* an empty disk */
    memset(disk, 0, SECS * 512);
    OK(!tab_read(&io, &t) && t.kind == TAB_NONE && !tab_free(&t, f, 8), "empty disk");
    guid(g); tab_new(&n, SECS, g);
    OK(tab_free(&n, f, 8) == 1 && f[0].first == 2048 && f[0].count == SECS - 4096, "free on a new table: %llu %llu", (unsigned long long)f[0].first, (unsigned long long)f[0].count);
    guid(g); OK(tab_add(&n, part_type_esp, g, 2048, ESP_SECTORS, "Portals EFI system") == 1, "add 1");
    guid(g); OK(tab_add(&n, portals_part_type, g, 2048 + ESP_SECTORS, 100 * 2048, "Portals") == 2, "add 2");
    OK(tab_add(&n, t_data, g, 4096, 2048, "x") < 0, "overlap refused");
    OK(tab_add(&n, t_data, g, SECS - 100, 90, "x") < 0, "past the end refused");
    OK(tab_add(&n, t_data, g, 34, ~0ull - 10, "x") < 0, "overflow refused");
    cut_everywhere("whole disk, empty", &n, 1);
    /* over a Windows disk */
    windows_disk(&t);
    cut_everywhere("whole disk, GPT before", &n, 1);
    mbr_disk();
    OK(!tab_read(&io, &t) && t.kind == TAB_MBR && t.n == 3 && t.why[0], "MBR: kind %d n %d", t.kind, t.n);
    cut_everywhere("whole disk, MBR before", &n, 1);

    /* next to Windows: all of it as setup does it, and nothing else touched */
    windows_disk(&t);
    OK(!tab_read(&io, &t) && t.kind == TAB_GPT && !t.why[0] && t.n == 4, "Windows disk: %s", t.why);
    int nf = tab_free(&t, f, 8);
    OK(nf == 1 && f[0].first == 117 * 2048 && f[0].count == SECS - 21 * 2048 - 117 * 2048, "its free space: %d", nf);
    u64 h[4], hm = hash(0, 1);
    static u8 ents[4 * 128];
    for (int i = 0; i < 4; i++) h[i] = hash(t.p[i].first, t.p[i].last - t.p[i].first + 1);
    memcpy(ents, t.ent, sizeof ents);
    n = t;
    guid(g); int a = tab_add(&n, part_type_esp, g, f[0].first, 40 * 2048, "Portals EFI system");
    guid(g); int b = tab_add(&n, portals_part_type, g, f[0].first + 40 * 2048, f[0].count - 40 * 2048, "Portals");
    OK(a == 5 && b == 6, "slots %d %d", a, b);
    lo = f[0].first; hi = lo + 40 * 2048; bad_writes = 0;
    OK(!mkfs_fat32(&io, lo, hi - lo, "PORTALS EFI", 1234), "mkfs_fat32");
    lo = hi; hi = f[0].first + f[0].count;
    OK(!mkfs_ntfs(&io, lo, hi - lo, "Portals", 77, 133000000000000000ull), "mkfs_ntfs");
    OK(!bad_writes, "the formatters stay in their partition (%d outside)", bad_writes);
    OK(!tab_read(&io, &r) && same_list(&r, &t), "before the commit the old table is there");
    cut_everywhere("free space next to Windows", &n, 0);
    for (int i = 0; i < 4; i++) OK(h[i] == hash(t.p[i].first, t.p[i].last - t.p[i].first + 1), "partition %d changed", i + 1);
    OK(hm == hash(0, 1), "the protective MBR changed");
    OK(!tab_read(&io, &r) && r.n == 6 && !memcmp(ents, r.ent, sizeof ents), "the old entries are the same bytes");
    /* and out again */
    n = r;
    OK(!tab_del(&n, 5) && !tab_del(&n, 6) && tab_del(&n, 6) < 0 && n.n == 4, "delete");
    cut_everywhere("remove", &n, 0);
    OK(!tab_read(&io, &r) && same_list(&r, &t) && !memcmp(ents, r.ent, sizeof ents), "after removing: as before");
    for (int i = 0; i < 4; i++) OK(h[i] == hash(t.p[i].first, t.p[i].last - t.p[i].first + 1), "partition %d changed by removing", i + 1);

    /* damage */
    disk[512 + 60] ^= 1;
    OK(!tab_read(&io, &r) && r.damaged == 1 && r.n == 4 && r.why[0] && !tab_free(&r, f, 8), "first copy damaged");
    table_ok = 1;
    OK(!tab_heal(&io, &r) && !tab_read(&io, &r) && !r.damaged && !r.why[0], "healed: %s", r.why);
    disk[(SECS - 33) * 512 + 5] ^= 1;
    OK(!tab_read(&io, &r) && r.damaged == 2 && r.why[0], "second copy damaged");
    OK(!tab_heal(&io, &r) && !tab_read(&io, &r) && !r.damaged && !r.why[0], "healed 2: %s", r.why);
    disk[512 + 60] ^= 1; disk[(SECS - 33) * 512 + 5] ^= 1;
    OK(!tab_read(&io, &r) && r.kind == TAB_ODD && !tab_free(&r, f, 8), "both damaged: hands off");
    disk[512 + 60] ^= 1; disk[(SECS - 33) * 512 + 5] ^= 1;
    disk[446 + 16 + 4] = 0x07; disk[446 + 16 + 9] = 8; disk[446 + 16 + 12] = 100;
    OK(!tab_read(&io, &r) && r.kind == TAB_GPT && r.why[0] && !tab_free(&r, f, 8), "hybrid MBR: no free space offered");
    memset(disk + 446 + 16, 0, 16);
    OK(!tab_read(&io, &r) && !r.why[0], "fine again");
    /* overlapping entries (with right checksums) */
    n = r;
    { u64 v = n.p[2].first - 5; memcpy(n.ent + 2 * 128 + 32, &v, 8); }
    table_ok = 1; tab_commit(&io, &n, 0);
    OK(!tab_read(&io, &r) && r.why[0] && !tab_free(&r, f, 8), "overlap found");
}

static void fuzz(int rounds)
{
    static disktab t;
    static u8 save[68 * 512];
    static tregion f[8];
    static probe p;
    windows_disk(&t);
    memcpy(save, disk, 34 * 512); memcpy(save + 34 * 512, disk + (SECS - 34) * 512, 34 * 512);
    lo = hi = 0; table_ok = 0; bad_writes = 0;
    int free_seen = 0;
    static const char *magics[] = { "NTFS    ", "-FVE-FS-", "LUKS\xBA\xBE", "LABELONE", "LVM2 001", "_BHRfS_M", "XFSB", "NXSB", "EFI PART", "FAT32   ", "\x53\xEF", "\xFC\x4E\x2B\xA9" };
    for (int i = 0; i < rounds; i++) {
        memcpy(disk, save, 34 * 512); memcpy(disk + (SECS - 34) * 512, save + 34 * 512, 34 * 512);
        int mode = (int)(rnd() % 4);
        for (int k = 1 + (int)(rnd() % 8); k--; ) {
            u64 at = rnd() % (68 * 512);
            u8 *q = at < 34 * 512 ? disk + at : disk + (SECS - 34) * 512 + at - 34 * 512;
            if (mode == 3 && at >= 34 * 512) continue;
            *q = (u8)rnd();
        }
        if (mode) {                                                               /* sizes and places in the entries, checksums made right again */
            for (int k = 0; k < 3; k++) { u64 v = rnd() >> (rnd() % 64); memcpy(disk + 1024 + rnd() % 8 * 128 + 32 + rnd() % 2 * 8, &v, 8); }
            if (mode == 2) { u64 v = rnd() >> (rnd() % 64); memcpy(disk + 512 + 24 + rnd() % 9 * 8, &v, 8); }
            u32 c = ~0u;
            u8 *h = disk + 512;
            for (int k = 0; k < 16384; k++) { c ^= disk[1024 + k]; for (int b = 0; b < 8; b++) c = c >> 1 ^ (0xEDB88320u & -(c & 1)); }
            c = ~c; memcpy(h + 88, &c, 4); memset(h + 16, 0, 4); c = ~0u;
            for (int k = 0; k < 92; k++) { c ^= h[k]; for (int b = 0; b < 8; b++) c = c >> 1 ^ (0xEDB88320u & -(c & 1)); }
            c = ~c; memcpy(h + 16, &c, 4);
            if (rnd() & 1) {                                                      /* the second copy to match */
                u8 *h2 = disk + (SECS - 1) * 512;
                memcpy(disk + (SECS - 33) * 512, disk + 1024, 16384); memcpy(h2, h, 512);
                u64 v = SECS - 1; memcpy(h2 + 24, &v, 8); v = 1; memcpy(h2 + 32, &v, 8); v = SECS - 33; memcpy(h2 + 72, &v, 8);
                memset(h2 + 16, 0, 4); c = ~0u;
                for (int k = 0; k < 92; k++) { c ^= h2[k]; for (int b = 0; b < 8; b++) c = c >> 1 ^ (0xEDB88320u & -(c & 1)); }
                c = ~c; memcpy(h2 + 16, &c, 4);
            }
        }
        if (tab_read(&io, &t)) continue;
        int n = tab_free(&t, f, 8);
        for (int k = 0; k < n; k++) {
            free_seen++;
            if (f[k].first < 34 || f[k].first + f[k].count > SECS - 33 || f[k].first % 2048 || !f[k].count) { OK(0, "round %d: bad free space", i); return; }
            for (int j = 0; j < t.n; j++) if (f[k].first <= t.p[j].last && t.p[j].first < f[k].first + f[k].count) { OK(0, "round %d: free space %llu+%llu over partition %d", i, (unsigned long long)f[k].first, (unsigned long long)f[k].count, t.p[j].no); return; }
        }
        for (int j = 0; j < t.n && j < 6; j++) if (t.p[j].last < SECS && t.p[j].first <= t.p[j].last) probe_part(&io, t.p[j].first, t.p[j].last - t.p[j].first + 1, t.p[j].type, t.p[j].mbr, &p);
        /* probe: random signatures at random places of random small partitions */
        u64 a = 40 * 2048 + rnd() % 1000, c = 1 + (rnd() % 3 ? rnd() % 4000 : rnd() % 8);
        const char *m = magics[rnd() % (sizeof magics / sizeof *magics)];
        static const u32 at[] = { 0, 3, 24, 82, 512, 536, 1024, 1080, 4096, 65600, 131072 };
        memcpy(disk + a * 512 + at[rnd() % 11], m, strlen(m));
        probe_part(&io, a, c, NULL, (u8)rnd(), &p);
        if (strlen(p.what) >= sizeof p.what || strlen(p.fs) >= sizeof p.fs) { OK(0, "strings"); return; }
    }
    OK(!bad_writes, "reading and judging wrote %d times", bad_writes);
    OK(free_seen > rounds / 100, "free space seen only %d times", free_seen);
    printf("     fuzz: %d rounds, free space offered %d times\n", rounds, free_seen);
}

/* ---- image files, for the checks with other tools ---- */
static int frd(void *c, u64 l, u32 n, void *b) { memset(b, 0, n * 512ull); return pread(*(int *)c, b, n * 512ull, (off_t)(l * 512)) < 0 ? -1 : 0; }
static int fwt(void *c, u64 l, u32 n, const void *b) { return pwrite(*(int *)c, b, n * 512ull, (off_t)(l * 512)) == (ssize_t)(n * 512ull) ? 0 : -1; }

int main(int argc, char **argv)
{
    if (argc >= 3) {
        int fd = open(argv[2], O_RDWR);
        if (fd < 0) return 2;
        sio f = { &fd, frd, fwt, NULL, (u64)lseek(fd, 0, SEEK_END) / 512 };
        if (!strcmp(argv[1], "ntfs")) return mkfs_ntfs(&f, strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), "Portals", 0x1122334455667788ull, 134100000000000000ull) ? 1 : 0;
        if (!strcmp(argv[1], "fat")) return mkfs_fat32(&f, strtoull(argv[3], 0, 0), strtoull(argv[4], 0, 0), "PORTALS EFI", 0xCAFE1234) ? 1 : 0;
        static disktab t;
        static probe p;
        if (tab_read(&f, &t)) return 1;
        printf("%s", t.kind == TAB_GPT ? "GPT" : t.kind == TAB_MBR ? "MBR" : t.kind == TAB_NONE ? "none" : "odd");
        probe_disk(&f, &p);
        if (t.kind == TAB_NONE) printf(" %s", p.what);
        for (int i = 0; i < t.n; i++) { probe_part(&f, t.p[i].first, t.p[i].last - t.p[i].first + 1, t.kind == TAB_GPT ? t.p[i].type : NULL, t.p[i].mbr, &p); printf("; %d %s%s", t.p[i].no, p.what, p.flags & PC_CRYPT ? " [crypt]" : p.flags & PC_RAID ? " [raid]" : ""); }
        printf("%s\n", t.why[0] ? " !" : "");
        return 0;
    }
    disk = calloc(1, SECS * 512);
    tables();
    log_clear();
    fuzz(argc > 1 ? atoi(argv[1]) : 100000);
    free(disk);
    printf("%s setup host: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails != 0;
}
