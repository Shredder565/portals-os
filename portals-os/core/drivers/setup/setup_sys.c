/*
 * setup_sys.c - the kernel half of the setup program: system call 0x1E70
 * (setup_abi.h). README.md in this folder has the safety rules; here is where
 * they are enforced, whatever the program does:
 *
 *   - only built-in disks with 512-byte sectors, never the one Portals runs from,
 *     never a member of a RAID / LVM / Storage Spaces / dynamic disk;
 *   - a plan first (what will be erased, in words), then its number to go ahead;
 *     the disk is compared with what the plan saw before anything is written;
 *   - all writes go through dwrite(), which only lets through the sectors of the
 *     new partitions while formatting, and the table's sectors while committing;
 *   - the partition table comes last, second copy first (disktab.c).
 */
#include "../../src/core.h"
#include "../storage/blk.h"
#include "../../fs/vfs.h"
#include "setup.h"
#include "setup_abi.h"

#define E_NOTFOUND 2
#define E_DENIED   5
#define E_NOMEM    8
#define E_IO       31
#define E_PARAM    87
#define E_BUSY     170
#define E_NOMORE   259
#define E_CHANGED  1006                 /* ERROR_FILE_INVALID: not the disk the plan was made for */
#define E_REFUSED  1910

#define ESP_NAME  "Portals EFI system"
#define ROOT_NAME "Portals"
#define PLAN_MS   600000

static sg_lock_t lk;                    /* one caller at a time */

/* what is being done; one at a time */
static struct {
    su_plan p;                          /* id 0: nothing planned */
    u32 pid;
    u64 made;                           /* tick_ms */
    u64 digest;
    blkdev *disk;
    disktab *t;                         /* the new table */
    u64 esp_first, esp_n, root_first, root_n;
    u8  esp_guid[16], root_guid[16];
    int esp_no, root_no;
    int formatted, taken;               /* taken: the disk's old volumes are gone (whole disk) */
    blkdev *esp, *root;
} job;

/* ---- writing: only where we may ---------------------------------------------------------- */
static struct { u64 lo, hi; int table; } may;
static int dread(void *ctx, u64 lba, u32 n, void *b)
{
    blkdev *d = ctx;
    for (; n; ) { u32 k = n > 128 ? 128 : n; if (blk_read(d, lba, k, b)) return -1; lba += k; n -= k; b = (u8 *)b + k * 512; }
    return 0;
}
static int dwrite(void *ctx, u64 lba, u32 n, const void *b)
{
    blkdev *d = ctx;
    u64 e = lba + n;
    int ok = e > lba && e <= d->sectors && ((may.hi > may.lo && lba >= may.lo && e <= may.hi) || (may.table && (e <= 34 || lba >= d->sectors - 33)));
    if (!ok) { kprintf("[setup] STOPPED a write to sector %llu of %s: outside what was agreed\n", lba, d->name); return -1; }
    for (; n; ) { u32 k = n > 128 ? 128 : n; if (blk_write(d, lba, k, b)) return -1; lba += k; n -= k; b = (const u8 *)b + k * 512; }
    return 0;
}
static int dflush(void *ctx) { return blk_flush(ctx); }
static sio io_of(blkdev *d) { return (sio){ .ctx = d, .read = dread, .write = dwrite, .flush = dflush, .sectors = d->sectors }; }

/* ---- looking ---------------------------------------------------------------------------------- */
static blkdev *disk_at(u32 k)                                                 /* the k-th whole disk */
{
    for (int i = 0; i < blk_count(); i++) { blkdev *d = blk_get(i); if (d && !d->parent && !k--) return d; }
    return NULL;
}
static blkdev *part_dev(blkdev *disk, u64 first)
{
    for (int i = 0; i < blk_count(); i++) { blkdev *d = blk_get(i); if (d && d->parent == disk && d->start == first) return d; }
    return NULL;
}
static char letter_of(blkdev *d)
{
    for (char c = 'A'; d && c <= 'Z'; c++) { volume_t *v = fs_volume(c); if (v && v->bd == &d->kapi) return c; }
    return 0;
}
static int runs_from(blkdev *disk)
{
    volume_t *v = fs_volume('C');
    blkdev *c = v ? blk_of(v->bd) : NULL;
    while (c && c->parent) c = c->parent;
    return c == disk;
}
static int folder(char l, const char *rest)
{
    char p[64];
    vfs_info vi;
    fmt_snprintf(p, sizeof p, "%c:\\%s", l, rest);
    return l && vfs_stat(p, &vi) == 0;
}
/* A partition in words. */
static void describe(blkdev *disk, const sio *d, const tpart *p, int gpt, su_part *o)
{
    probe pr;
    memset(o, 0, sizeof *o);
    probe_part(d, p->first, p->last - p->first + 1, gpt ? p->type : NULL, p->mbr, &pr);
    o->no = (u32)p->no; o->bytes = (p->last - p->first + 1) * 512; o->offset = p->first * 512;
    memcpy(o->guid, p->uniq, 16);
    strcpy(o->name, p->name); strcpy(o->fs, pr.fs);
    o->letter = letter_of(part_dev(disk, p->first));
    vfs_volinfo vi;
    char label[40] = "";
    if (o->letter && !vfs_volume_info(o->letter, &vi)) { strncpy(label, vi.label, sizeof label - 1); }
    if (!(pr.flags & PC_PORTALS) && folder(o->letter, "Windows\\System32")) { pr.flags |= PC_WINDOWS | PC_DATA; strcpy(pr.what, "Windows: its programs and files"); }
    o->flags = pr.flags;
    if (label[0] && !(pr.flags & (PC_ESP | PC_PORTALS))) fmt_snprintf(o->what, sizeof o->what, "%s, \"%s\"", pr.what, label);
    else strcpy(o->what, pr.what);
    if (gpt && !strcmp(p->name, ESP_NAME) && !memcmp(p->type, part_type_esp, 16)) { strcpy(o->what, "Portals' EFI system partition"); o->flags |= PC_PORTALS; }
}
static void add_text(char *d, u32 size, const char *s)
{
    u32 n = (u32)strlen(d);
    fmt_snprintf(d + n, size - n, "%s%s", n ? ", " : "", s);
}

/* Everything about a disk: its table (t), what is on it and what may be done with it. need: bytes for the files, 0 = not asked */
static void look(blkdev *b, disktab *t, su_disk *o)
{
    sio d = io_of(b);
    probe whole;
    su_part sp;
    tregion r[1];
    memset(o, 0, sizeof *o);
    o->bytes = b->sectors * b->sector_size;
    strcpy(o->name, b->name);
    strcpy(o->model, b->model[0] ? b->model : b->foreign ? "Removable disk" : "Disk"); strcpy(o->serial, b->serial);
    int running = runs_from(b);
    if (running) o->flags |= SUD_RUNNING;
    if (b->foreign || b->sector_size != 512) {
        const char *w = running ? "Portals is running from this disk." : b->foreign ? "Removable disk: this version installs to built-in disks only." : "This disk has 4096-byte sectors, which setup does not support yet.";
        strcpy(o->why_not_whole, w); strcpy(o->why_not_free, w); strcpy(o->table, "?");
        for (int i = 0; i < blk_count(); i++) { blkdev *p = blk_get(i); char l = p && p->parent == b ? letter_of(p) : 0, x[8]; if (l) { fmt_snprintf(x, sizeof x, "%c:", l); add_text(o->what, sizeof o->what, x); } }
        return;
    }
    if (tab_read(&d, t)) { strcpy(o->why_not_whole, "The disk cannot be read."); strcpy(o->why_not_free, "The disk cannot be read."); strcpy(o->table, "?"); return; }
    strcpy(o->table, t->kind == TAB_GPT ? "GPT" : t->kind == TAB_MBR ? "MBR" : t->kind == TAB_NONE ? "none" : "?");
    if (t->damaged) o->flags |= SUD_DAMAGED;
    probe_disk(&d, &whole);
    if (t->kind == TAB_NONE || (whole.flags & PC_RAID)) { o->contents |= whole.flags; add_text(o->what, sizeof o->what, whole.what[0] ? whole.what : "something Portals does not recognise"); }
    for (int i = 0; i < t->n; i++) {
        describe(b, &d, &t->p[i], t->kind == TAB_GPT, &sp);
        o->contents |= sp.flags;
        if (sp.flags & PC_PORTALS) o->flags |= SUD_PORTALS;
        char x[128];
        if (sp.letter) fmt_snprintf(x, sizeof x, "%s (%c:)", sp.what, sp.letter); else strcpy(x, sp.what);
        if (strlen(o->what) + strlen(x) < sizeof o->what - 24) add_text(o->what, sizeof o->what, x);
        else { add_text(o->what, sizeof o->what, "and more"); for (; i < t->n; i++) { describe(b, &d, &t->p[i], t->kind == TAB_GPT, &sp); o->contents |= sp.flags; if (sp.flags & PC_PORTALS) o->flags |= SUD_PORTALS; } }
    }
    if (t->kind == TAB_GPT && !t->n) add_text(o->what, sizeof o->what, "an empty partition table");
    if (running) strcpy(o->why_not_whole, "Portals is running from this disk.");
    else if (t->kind == TAB_ODD) strcpy(o->why_not_whole, t->why);
    else if (o->contents & PC_RAID) strcpy(o->why_not_whole, "The disk belongs together with other disks (RAID, LVM, Storage Spaces ...). Erasing it could destroy the files on all of them.");
    else o->flags |= SUD_WHOLE_OK;
    if (t->why[0]) strcpy(o->why_not_free, t->why);
    else if ((o->contents & PC_RAID) && (o->contents & PC_WINDOWS)) strcpy(o->why_not_free, "The disk belongs to a Windows disk set (dynamic disk or Storage Spaces).");
    else if (o->flags & SUD_PORTALS) strcpy(o->why_not_free, "Portals is already on this disk. Repair it, or remove it first.");
    else if (t->n > TAB_PARTS - 2) strcpy(o->why_not_free, "The partition table is full.");
    else if (!tab_free(t, r, 1)) strcpy(o->why_not_free, "There is no free space. This version does not make other systems' partitions smaller; do that in Windows (Disk Management) first.");
    else { o->flags |= SUD_FREE_OK; o->free_bytes = r[0].count * 512; }
}

/* What the disk is and what its table says. Any change between the plan and a write shows here. */
static u64 digest(blkdev *b, const disktab *t)
{
    u64 h = 0xCBF29CE484222325ull;
    u8 *s = kmalloc(34 * 512);
    if (!s) return 0;
    h = fnv64(b->model, sizeof b->model, h); h = fnv64(b->serial, sizeof b->serial, h); h = fnv64(&b->sectors, 8, h);
    if (dread(b, 0, 34, s)) h = 0; else h = fnv64(s, 34 * 512, h);
    if (dread(b, b->sectors - 33, 33, s)) h = 0; else h = fnv64(s, 33 * 512, h);
    for (int i = 0; h && t && i < t->n; i++) if (dread(b, t->p[i].first, 1, s)) h = 0; else h = fnv64(s, 512, h);
    kfree(s);
    return h;
}

/* ---- random numbers for the GUIDs and the plan's number ---- */
static u64 rnd(void)
{
    static u64 s;
    u64 r = 0, tsc;
    u32 a = 1, b, c, d, lo, hi;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    if (c >> 30 & 1) __asm__ volatile("rdrand %0" : "=r"(r) : : "cc");
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    tsc = (u64)hi << 32 | lo;
    s += 0x9E3779B97F4A7C15ull ^ r ^ tsc ^ filetime_now();
    u64 z = s;
    z = (z ^ z >> 30) * 0xBF58476D1CE4E5B9ull; z = (z ^ z >> 27) * 0x94D049BB133111EBull;
    return z ^ z >> 31;
}
static void new_guid(u8 g[16])
{
    u64 a = rnd(), b = rnd();
    memcpy(g, &a, 8); memcpy(g + 8, &b, 8);
    g[7] = (u8)((g[7] & 15) | 0x40); g[8] = (u8)((g[8] & 63) | 0x80);
}
static void guid_text(const u8 *g, char *o)
{
    fmt_snprintf(o, 40, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

/* ---- the plan ------------------------------------------------------------------------------------- */
static void size_text(u64 bytes, char *o, u32 n)
{
    u64 mb = bytes >> 20;
    if (mb >= 1024) fmt_snprintf(o, n, "%llu.%llu GB", mb / 1024, mb % 1024 * 10 / 1024); else fmt_snprintf(o, n, "%llu MB", mb);
}
static void line(su_plan *p, const char *verb, const char *what, u64 bytes)
{
    char sz[24];
    size_text(bytes, sz, sizeof sz);
    if (p->lines < SU_LINES) fmt_snprintf(p->line[p->lines++], sizeof p->line[0], "%s: %s, %s", verb, what, sz);
}
static void part_line(su_plan *p, const char *verb, const su_part *s)
{
    char w[140];
    if (s->letter) fmt_snprintf(w, sizeof w, "partition %u, %s (%c:)", s->no, s->what, s->letter);
    else fmt_snprintf(w, sizeof w, "partition %u, %s", s->no, s->what);
    line(p, verb, w, s->bytes);
}

static int abort_job(void);
static u32 plan(su_plan *p)
{
    if (job.p.id && job.formatted && abort_job()) return E_BUSY;
    kfree(job.t);
    memset(&job, 0, sizeof job);
    blkdev *b = disk_at(p->disk);
    disktab *t = kzalloc(sizeof *t);
    su_disk *sd = kzalloc(sizeof *sd);
    su_part sp;
    u32 e = E_NOMEM;
    if (!b || !t || !sd) { e = b ? E_NOMEM : E_NOTFOUND; goto out; }
    look(b, t, sd);
    p->lines = p->erases = 0; p->id = 0;
    sio d = io_of(b);
    e = E_REFUSED;
    if (!fs_volume('C') || b->foreign || b->sector_size != 512 || !sd->table[0] || sd->table[0] == '?') goto out;
    if ((sd->flags & SUD_RUNNING) && p->mode != SUM_ESP) goto out;
    u64 need = (p->need < (200ull << 20) ? 200ull << 20 : p->need) + (256ull << 20), at, n;
    job.digest = digest(b, t);
    if (!job.digest) { e = E_IO; goto out; }
    if (p->mode == SUM_WHOLE || p->mode == SUM_FREE) {
        int whole = p->mode == SUM_WHOLE;
        if (!(sd->flags & (whole ? SUD_WHOLE_OK : SUD_FREE_OK))) goto out;
        for (int i = 0; i < t->n; i++) {
            if (whole && p->lines == SU_LINES - 4) {                         /* more than fit: still say how many and how much */
                u64 rest = 0;
                char w[48];
                int k = i;
                for (; k < t->n; k++) rest += t->p[k].last - t->p[k].first + 1;
                fmt_snprintf(w, sizeof w, "%d more partitions", t->n - i);
                line(p, "ERASED", w, rest * 512);
                break;
            }
            if (p->lines >= SU_LINES - 3) break;
            describe(b, &d, &t->p[i], t->kind == TAB_GPT, &sp);
            part_line(p, whole ? "ERASED" : "KEPT", &sp);
        }
        if (whole && t->kind == TAB_NONE && !(sd->contents & PC_EMPTY)) line(p, "ERASED", sd->what[0] ? sd->what : "what is on the disk", sd->bytes);
        if (whole && !p->lines) line(p, "ERASED", "everything on the disk (it looks empty)", sd->bytes);     /* looks: we did not read all of it */
        if (whole) p->erases = p->lines;
        tregion r[1];
        if (whole) {
            u8 g[16];
            new_guid(g);
            if (tab_new(t, b->sectors, g)) goto small;
        }
        if (!tab_free(t, r, 1)) goto small;
        at = r[0].first; n = r[0].count;
        if (n > 15ull << 31) n = 15ull << 31;
        if (n < ESP_SECTORS + need / 512) goto small;
        new_guid(job.esp_guid); new_guid(job.root_guid);
        job.esp_first = at; job.esp_n = ESP_SECTORS;
        job.root_first = at + ESP_SECTORS; job.root_n = n - ESP_SECTORS;
        job.esp_no = tab_add(t, part_type_esp, job.esp_guid, job.esp_first, job.esp_n, ESP_NAME);
        job.root_no = tab_add(t, portals_part_type, job.root_guid, job.root_first, job.root_n, ROOT_NAME);
        if (job.esp_no < 0 || job.root_no < 0) goto out;
        line(p, "NEW", "Portals' EFI system partition", job.esp_n * 512);
        line(p, "NEW", "the Portals partition (programs, accounts, your files)", job.root_n * 512);
    } else if (p->mode == SUM_REMOVE || p->mode == SUM_ESP) {
        if (t->kind != TAB_GPT || t->why[0]) goto out;
        int keep = 0;
        for (int i = 0; i < t->n; i++) {
            describe(b, &d, &t->p[i], 1, &sp);
            if (!(sp.flags & PC_PORTALS)) { keep++; continue; }
            int is_esp = !memcmp(t->p[i].type, part_type_esp, 16);
            if (is_esp) { job.esp_no = t->p[i].no; job.esp_first = t->p[i].first; job.esp_n = t->p[i].last - t->p[i].first + 1; memcpy(job.esp_guid, t->p[i].uniq, 16); }
            else { job.root_no = t->p[i].no; memcpy(job.root_guid, t->p[i].uniq, 16); }
            if (p->mode == SUM_REMOVE || is_esp) if (p->lines < SU_LINES - 2) part_line(p, "ERASED", &sp);
        }
        p->erases = p->lines;
        if (!p->lines || (p->mode == SUM_ESP && (!job.esp_no || !job.root_no))) { e = E_NOTFOUND; goto out; }
        if (p->mode == SUM_ESP) {
            if (p->lines != 1) goto out;                                      /* two of them: which one? */
            line(p, "NEW", "Portals' EFI system partition, in the same place", job.esp_n * 512);
        } else {
            for (int i = 0; i < t->n; ) {                                      /* tab_del makes the list anew */
                int mine = !memcmp(t->p[i].type, portals_part_type, 16) || (!memcmp(t->p[i].type, part_type_esp, 16) && !strcmp(t->p[i].name, ESP_NAME));
                if (mine) { if (tab_del(t, t->p[i].no)) goto out; } else i++;
            }
            if (t->n != keep) goto out;
            for (int i = 0; i < t->n && p->lines < SU_LINES; i++) { describe(b, &d, &t->p[i], 1, &sp); part_line(p, "KEPT", &sp); }
        }
    } else { e = E_PARAM; goto out; }
    do p->id = rnd(); while (!p->id);
    job.p = *p; job.pid = current_pid(); job.made = tick_ms(); job.disk = b; job.t = t;
    t = NULL;
    kprintf("[setup] plan for %s (%s %s):\n", b->name, b->model, b->serial);
    for (u32 i = 0; i < p->lines; i++) kprintf("[setup]   %s\n", p->line[i]);
    e = 0;
    goto out;
small:
    e = VFS_E_DISK_FULL;
out:
    kfree(t); kfree(sd);
    return e;
}

/* ---- doing it ---------------------------------------------------------------------------------------- */
static int is_disks(blockdev_t *bd, void *ctx)                                /* a volume of this disk (or the disk itself)? */
{
    blkdev *b = ctx;
    if (bd == &b->kapi) return 1;
    for (int i = 0; i < blk_count(); i++) { blkdev *p = blk_get(i); if (p && p->parent == b && bd == &p->kapi) return 1; }
    return 0;
}
static void take_disk(void *ctx)
{
    blkdev *b = ctx;
    for (int i = blk_count() - 1; i >= 0; i--) {
        blkdev *p = blk_get(i);
        if (p && p->parent == b) { blk_unregister(p); p->sectors = 0; }       /* whoever still has it: every access fails now */
    }
    blockdev_remove(&b->kapi);
    bc_drop(b);
}
static int is_ours(blockdev_t *bd, void *ctx) { (void)ctx; return (job.esp && bd == &job.esp->kapi) || (job.root && bd == &job.root->kapi); }
static void take_ours(void *ctx)
{
    (void)ctx;
    blkdev **p[2] = { &job.esp, &job.root };
    for (int i = 0; i < 2; i++) if (*p[i]) { blk_unregister(*p[i]); (*p[i])->sectors = 0; *p[i] = NULL; }
}
static int is_old_esp(blockdev_t *bd, void *ctx) { return bd == &((blkdev *)ctx)->kapi; }
static void take_one(void *ctx) { blkdev *p = ctx; blk_unregister(p); p->sectors = 0; }

static void give_back(void)
{
    if (!job.taken) return;
    part_scan(job.disk);
    blockdev_register(&job.disk->kapi);
    job.taken = 0;
}
static int abort_job(void)
{
    if (vfs_detach(is_ours, take_ours, NULL)) return -1;
    give_back();
    kprintf("[setup] given up: the partition table of %s was not changed\n", job.disk->name);
    kfree(job.t);
    memset(&job, 0, sizeof job);
    return 0;
}

static int save_table(blkdev *b, char *path, u32 size)
{
    u8 *s = kmalloc(67 * 512);
    vfs_file *f = NULL;
    u32 n = 0;
    int e = -1;
    vfs_mkdir("C:\\PORTALS\\SETUP");
    fmt_snprintf(path, size, "C:\\PORTALS\\SETUP\\%s-%llx.bak", b->name, filetime_now() / 10000000);
    if (s && !dread(b, 0, 34, s) && !dread(b, b->sectors - 33, 33, s + 34 * 512)) {
        int r = vfs_open(path, VFS_WRITE, VFS_CREATE_ALWAYS, 0, &f);
        if (!r || (r == VFS_E_ALREADY_EXISTS && f)) {
            e = vfs_write(f, s, 67 * 512, &n) || n != 67 * 512 || vfs_flush(f) ? -1 : 0;
            if (vfs_close(f)) e = -1;
        }
    }
    kfree(s);
    return e ? e : vfs_sync();
}
static int wipe(const sio *d, u64 first, u64 n)                               /* old file systems' marks */
{
    u8 *z = kzalloc(128 * 512);
    int r = z ? 0 : -1;
    for (u64 i = 0; !r && i < 2048; i += 128) if (d->write(d->ctx, first + i, 128, z) || d->write(d->ctx, first + n - 2048 + i, 128, z)) r = -1;
    kfree(z);
    return r;
}
static int format(blkdev *b, u64 first, u64 n, int root)
{
    sio d = io_of(b);
    may.lo = first; may.hi = first + n; may.table = 0;
    int r = wipe(&d, first, n) || (root ? mkfs_ntfs(&d, first, n, "Portals", rnd(), filetime_now()) : mkfs_fat32(&d, first, n, "PORTALS EFI", (u32)rnd())) ? -1 : 0;
    may.lo = may.hi = 0;
    return r;
}
static blkdev *show(blkdev *b, int no, u64 first, u64 n, const u8 *type, const u8 *uniq)
{
    blkdev *p = part_add(b, no, first, n);
    if (!p) return NULL;
    memcpy(p->type_guid, type, 16); memcpy(p->uniq_guid, uniq, 16);
    if (blk_register(p)) { kfree(p); return NULL; }
    return p;
}

static u32 begin(su_step *s)                                                    /* the plan's number, its age, its disk */
{
    if (!job.p.id || s->id != job.p.id || job.pid != current_pid()) return E_PARAM;
    if (!job.formatted && tick_ms() - job.made > PLAN_MS) return E_CHANGED;
    disktab *t = kzalloc(sizeof *t);
    if (!t) return E_NOMEM;
    sio d = io_of(job.disk);
    /* once the volumes are taken and partly overwritten only the table's sectors must be as they were */
    u64 h = tab_read(&d, t) ? 0 : digest(job.disk, job.formatted ? NULL : t);
    kfree(t);
    return h && h == job.digest ? 0 : E_CHANGED;
}

static u32 do_format(su_step *s)
{
    blkdev *b = job.disk;
    u32 e;
    if (job.formatted || job.p.mode == SUM_REMOVE) return E_PARAM;
    e = begin(s);
    if (e) return e;
    if (save_table(b, s->backup, sizeof s->backup)) return VFS_E_WRITE_PROTECT;
    if (job.p.mode == SUM_WHOLE) {
        if (vfs_detach(is_disks, take_disk, b)) return E_BUSY;
        job.taken = 1;
    } else if (job.p.mode == SUM_ESP) {
        blkdev *old = part_dev(b, job.esp_first);
        if (old && vfs_detach(is_old_esp, take_one, old)) return E_BUSY;
    }
    job.digest = digest(b, NULL);
    job.formatted = 1;
    kprintf("[setup] formatting on %s; its partition table is saved in %s\n", b->name, s->backup);
    if (format(b, job.esp_first, job.esp_n, 0) || (job.p.mode != SUM_ESP && format(b, job.root_first, job.root_n, 1)) || !(job.esp = show(b, job.esp_no, job.esp_first, job.esp_n, part_type_esp, job.esp_guid)) ||
        (job.p.mode != SUM_ESP && !(job.root = show(b, job.root_no, job.root_first, job.root_n, portals_part_type, job.root_guid)))) { abort_job(); return E_IO; }
    s->esp = letter_of(job.esp);
    s->root = job.root ? letter_of(job.root) : 0;
    memcpy(s->part_guid, job.root_guid, 16);
    guid_text(job.root_guid, s->part_text);
    if (!s->esp || (job.root && !s->root)) { abort_job(); return E_IO; }
    if (job.p.mode == SUM_ESP) { kfree(job.t); memset(&job, 0, sizeof job); }   /* the table does not change: done */
    return 0;
}

/* ---- the firmware's boot entries ----------------------------------------------------------------- */
static const u8 efi_global[16] = { 0x61, 0xDF, 0xE4, 0x8B, 0xCA, 0x93, 0xD2, 0x11, 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C };
#define NVBR 7                                                                   /* non-volatile, boot services, runtime */

static int our_entry(u32 no, const u8 *esp_guid)                                 /* does Boot<no> start from this partition? */
{
    char nm[12];
    u8 v[512];
    u32 n = sizeof v;
    fmt_snprintf(nm, sizeof nm, "Boot%04X", no);
    if (efi_var_get(nm, efi_global, v, &n, NULL) || n < 8 || n > sizeof v) return 0;
    u32 o = 6;
    while (o + 2 <= n && (v[o] || v[o + 1])) o += 2;
    for (o += 2; o + 4 <= n; ) {                                                /* its device path */
        u32 l = v[o + 2] | (u32)v[o + 3] << 8;
        if (l < 4 || o + l > n || v[o] == 0x7F) return 0;
        if (v[o] == 4 && v[o + 1] == 1 && l == 42 && v[o + 41] == 2 && !memcmp(v + o + 24, esp_guid, 16)) return 1;
        o += l;
    }
    return 0;
}
/* Take our entries for this partition out of BootOrder and away; add: then a new one, first. */
static u32 boot_entry(const tpart *esp, const u8 *guid, int add)
{
    u16 *ord = kzalloc(2 * 514), *nw = ord ? kzalloc(2 * 516) : NULL;
    u32 e = E_NOMEM, n = 0, m = 0, sz = 2 * 512, attr;
    char nm[12];
    if (!nw) goto out;
    e = E_IO;
    u64 st = efi_var_get("BootOrder", efi_global, ord, &sz, &attr);
    if (st == EFI_UNSUPPORTED) { e = VFS_E_NOT_SUPPORTED; goto out; }
    if (st == EFI_NOT_FOUND) sz = 0; else if (st) goto out;
    n = sz / 2;
    if (add) {
        u32 no = 0;
        u8 v[256];
        for (; no < 0x1000; no++) {                                          /* a free number */
            u32 k = sizeof v;
            fmt_snprintf(nm, sizeof nm, "Boot%04X", no);
            if (efi_var_get(nm, efi_global, v, &k, NULL) == EFI_NOT_FOUND) break;
        }
        static const u16 desc[] = u"Portals", file[] = u"\\EFI\\Portals\\portalsboot.efi";
        u32 k = 6;
        u64 count = esp->last - esp->first + 1;
        memset(v, 0, sizeof v);
        v[0] = 1;                                                              /* LOAD_OPTION_ACTIVE */
        memcpy(v + k, desc, sizeof desc); k += sizeof desc;
        u32 dp = k;
        v[k] = 4; v[k + 1] = 1; v[k + 2] = 42;                                /* hard drive node: partition number, start, size, GUID */
        *(u32 *)(v + k + 4) = (u32)esp->no;
        memcpy(v + k + 8, &esp->first, 8); memcpy(v + k + 16, &count, 8); memcpy(v + k + 24, guid, 16);
        v[k + 40] = 2; v[k + 41] = 2; k += 42;
        v[k] = 4; v[k + 1] = 4; v[k + 2] = (u8)(4 + sizeof file); memcpy(v + k + 4, file, sizeof file); k += 4 + sizeof file;
        v[k] = 0x7F; v[k + 1] = 0xFF; v[k + 2] = 4; k += 4;
        v[4] = (u8)(k - dp);
        if (no == 0x1000 || efi_var_set(nm, efi_global, v, k, NVBR)) goto out;
        nw[m++] = (u16)no;
        kprintf("[setup] firmware boot entry %s \"Portals\"\n", nm);
    }
    for (u32 i = 0; i < n; i++) if (!our_entry(ord[i], guid)) nw[m++] = ord[i];
    if (m != n || add) { if (efi_var_set("BootOrder", efi_global, nw, m * 2, NVBR)) goto out; }
    /* the entries themselves, also those the firmware has taken out of the order */
    n = 0;
    for (u32 i = 0; i < 0x200; i++)
        if (!(add && i == nw[0]) && our_entry(i, guid)) { fmt_snprintf(nm, sizeof nm, "Boot%04X", i); if (!efi_var_set(nm, efi_global, NULL, 0, NVBR)) n++; }
    if (n || !add) kprintf("[setup] %u old firmware boot entr%s removed\n", n, n == 1 ? "y" : "ies");
    e = 0;
out:
    kfree(ord); kfree(nw);
    return e;
}

static u32 do_commit(su_step *s)
{
    blkdev *b = job.disk;
    int remove = job.p.id && job.p.mode == SUM_REMOVE;
    char bak[128];
    u32 e = begin(s);
    if (e) return e;
    if (!remove && !job.formatted) return E_PARAM;
    if (remove) {
        blkdev *a = part_dev(b, job.esp_first);
        if (save_table(b, bak, sizeof bak)) return VFS_E_WRITE_PROTECT;
        if (vfs_detach(is_disks, take_disk, b)) return E_BUSY;                /* files open anywhere on it: not now */
        (void)a;
        job.taken = 1;
    } else if (vfs_sync() || blk_flush(b)) return E_IO;                       /* everything the new table leads to is on the disk */
    sio d = io_of(b);
    may.table = 1;
    int r = tab_commit(&d, job.t, job.p.mode == SUM_WHOLE);
    may.table = 0;
    kprintf("[setup] %s: new partition table %s\n", b->name, r ? "COULD NOT BE WRITTEN" : "written");
    if (r) { if (remove) give_back(); return E_IO; }                          /* the disk has the old or the new one (disktab.c) */
    if (remove && job.esp_no) boot_entry(NULL, job.esp_guid, 0);
    if (remove) give_back(); else if (job.taken) blockdev_register(&b->kapi);
    kfree(job.t);
    memset(&job, 0, sizeof job);
    return 0;
}

static u32 do_bootvar(su_step *s)
{
    blkdev *b = disk_at(s->disk);
    if (!b || b->foreign || b->sector_size != 512) return E_PARAM;
    disktab *t = kzalloc(sizeof *t);
    sio d = io_of(b);
    u32 e = E_NOTFOUND;
    if (t && !tab_read(&d, t) && t->kind == TAB_GPT)
        for (int i = 0; i < t->n; i++)
            if (!memcmp(t->p[i].type, part_type_esp, 16) && !strcmp(t->p[i].name, ESP_NAME)) { e = boot_entry(&t->p[i], t->p[i].uniq, 1); break; }
    kfree(t);
    return e;
}
static u32 do_heal(u32 disk)
{
    blkdev *b = disk_at(disk);
    if (!b || b->foreign || b->sector_size != 512) return E_PARAM;
    disktab *t = kzalloc(sizeof *t);
    sio d = io_of(b);
    char bak[128];
    u32 e = E_NOTFOUND;
    int ours = 0;                                                             /* only a disk with a Portals on it */
    if (t && !tab_read(&d, t)) for (int i = 0; i < t->n; i++) ours |= !memcmp(t->p[i].type, portals_part_type, 16);
    if (ours && t->kind == TAB_GPT && t->damaged) {
        if (save_table(b, bak, sizeof bak)) e = VFS_E_WRITE_PROTECT;
        else {
            may.table = 1;
            e = tab_heal(&d, t) ? E_IO : 0;
            may.table = 0;
            kprintf("[setup] %s: the damaged copy of the partition table %s\n", b->name, e ? "could not be repaired" : "was written again");
        }
    }
    kfree(t);
    return e;
}

static u32 one_part(u64 arg, su_part *o)
{
    blkdev *b = disk_at((u32)(arg >> 16));
    u32 i = (u32)(arg & 0xFFFF), e = E_NOMORE;
    if (!b || b->foreign || b->sector_size != 512) return E_NOMORE;
    disktab *t = kzalloc(sizeof *t);
    tregion r[8];
    sio d = io_of(b);
    if (t && !tab_read(&d, t)) {
        if (i < (u32)t->n) { describe(b, &d, &t->p[i], t->kind == TAB_GPT, o); e = 0; }
        else {
            int n = tab_free(t, r, 8);
            i -= (u32)t->n;
            if (i < (u32)n) { memset(o, 0, sizeof *o); o->bytes = r[i].count * 512; o->offset = r[i].first * 512; strcpy(o->what, "free space"); e = 0; }
        }
    }
    kfree(t);
    return e;
}

static u64 sys_setup(u64 op, u64 arg, u64 ubuf, u64 size, u64 a5, u64 a6)
{
    (void)a5; (void)a6;
    if (!kapi_caller_is_elevated()) return E_DENIED;
    static const u16 sizes[] = { sizeof(su_info), sizeof(su_disk), sizeof(su_part), sizeof(su_plan), sizeof(su_step), sizeof(su_step), 0, sizeof(su_step), 0 };
    if (op >= sizeof sizes / sizeof *sizes || size != sizes[op]) return E_PARAM;
    void *b = kzalloc(size ? size : 8);
    if (!b) return E_NOMEM;
    if (size && copy_from_user(b, (void *)ubuf, size)) { kfree(b); return E_PARAM; }
    sg_lock(&lk);
    u32 e = E_PARAM;
    switch (op) {
    case SU_INFO: {
        su_info *o = b;
        u8 sb = 0;
        u32 n = 1;
        memset(o, 0, sizeof *o);
        o->vars = (u32)efirt_ready();
        if (o->vars && !efi_var_get("SecureBoot", efi_global, &sb, &n, NULL)) o->secure_boot = sb;
        o->disk_drives = vfs_drives();
        o->installed = (u32)storage_root_wanted;
        e = 0;
        break;
    }
    case SU_DISKS: {
        blkdev *d = disk_at((u32)arg);
        disktab *t = kzalloc(sizeof *t);
        if (!d) e = E_NOMORE; else if (t) { look(d, t, b); e = 0; } else e = E_NOMEM;
        kfree(t);
        break;
    }
    case SU_PARTS: e = one_part(arg, b); break;
    case SU_PLAN: e = plan(b); break;
    case SU_FORMAT: e = do_format(b); break;
    case SU_COMMIT: e = do_commit(b); break;
    case SU_ABORT: e = !job.p.id || job.pid != current_pid() ? E_PARAM : !job.formatted ? 0 : abort_job() ? E_BUSY : 0; if (!e && job.p.id) { kfree(job.t); memset(&job, 0, sizeof job); } break;
    case SU_BOOTVAR: e = do_bootvar(b); break;
    case SU_HEAL: e = do_heal((u32)arg); break;
    }
    sg_unlock(&lk);
    if (!e && size && copy_to_user((void *)ubuf, b, size)) e = E_PARAM;
    kfree(b);
    return e;
}

static int setup_init(void)
{
    return ksyscall_register(SETUP_SYS, sys_setup);
}
static driver_t setup_driver = { "setup", setup_init, NULL };
KAPI_DRIVER(setup_driver);
