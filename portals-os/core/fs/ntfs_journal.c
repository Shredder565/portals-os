/*
 * ntfs_journal.c - crash safety for NTFS metadata: a physical redo journal.
 *
 * WHY NOT REAL $LogFile RECORDS. NTFS' own log (LFS 1.1/2.0 restart pages,
 * RCRD pages, redo/undo operations, open attribute and dirty page tables)
 * is replayed by Windows without asking when the volume is mounted. A
 * record that Windows reads differently from us would make it damage a good
 * volume, and there is no Windows here to test against. So we never write
 * anything that looks like an LFS record. Instead:
 *
 *   - Before our first change $LogFile is emptied: every byte 0xFF, the
 *     state a freshly formatted volume has and the one ntfs-3g leaves on
 *     every volume it mounts. Windows starts a new log on it. (Only done if
 *     the log was clean, so nothing is lost.)
 *   - While changes are under way the volume's dirty flag is set, as
 *     before: Windows runs chkdsk if it meets the volume in that state.
 *   - Our journal lives inside the body of that empty log. Windows looks
 *     for restart pages only at offset 0 and at the powers of two (512,
 *     1024, 2048, 4096, 8192 ...); those places always stay 0xFF, so to
 *     Windows the log is still an uninitialised one. As soon as Windows
 *     uses the volume it writes its restart pages at 0 and 4096, and our
 *     journal is void: we look at those pages first.
 *   - After every sync the volume is clean and the journal is 0xFF again.
 *
 * HOW IT WORKS. Metadata changes (fs/ntfs.c: MFT records, index blocks,
 * bitmaps) are kept here in memory, per 512-byte sector; the block cache
 * and the disk never see a change that is not committed. One operation
 * (create, write, rename ...) is one nj_begin / nj_end: if it fails halfway
 * all of its changes are taken back. A commit gathers whole operations:
 *     1. file data written so far goes to the disk          flush
 *     2. the new contents of every changed sector go to
 *        the journal, as one transaction of checksummed
 *        blocks (complete = committed)                       flush
 *     3. the changes are written in place: the volume's
 *        dirty flag first                                    flush
 *        then the rest, in bcache's class order              flush
 * so a power cut leaves either a transaction that is not complete (nothing
 * of it is in place) or a complete one (it is written again at the next
 * mount). One transaction at a time: the next one overwrites the journal
 * after the last one is in place. fs/ntfs.c never gives freed clusters to
 * anyone before the freeing is committed and in place, so a replay cannot
 * hit clusters that hold something newer, and a file whose deletion was
 * lost still has its contents.
 *
 * RECOVERY (nj_recover, at mount). The superblock must be ours (checksum,
 * volume serial number), the restart pages still 0xFF, the $Volume record
 * exactly the one we wrote, and every sector of the transaction must now
 * hold either its old contents (CRC in the journal) or its new ones.
 * Anything else means that someone changed the volume after us (chkdsk,
 * ntfs-3g): then nothing is written and the volume stays read-only, dirty.
 *
 * Blocks (4 KB) of $LogFile: 0, 1 and the powers of two are never used, 3
 * is the superblock, transactions start at 5.
 */
#include "ntfs_journal.h"

#define BLK      4096u
#define SEC      512u
#define PER_BLK  7u                            /* sectors in a journal block */
#define HDR      512u
#define SUPER    3u
#define MAX_CAP  16384u                        /* 8 MB of changes in memory */
#define NJ_DEAD  6                             /* class of a sector whose cluster was freed since */

struct nj_sec { u64 sec; u32 oldcrc, op; u8 cls; nj_sec *hnext, *next, *prev; u8 data[SEC]; };
struct nj_undo { nj_undo *next; nj_sec *s; int was_new; u8 cls; u8 data[SEC]; };

typedef struct {                               /* block 3; the rest of it is 0 */
    char magic[8];                             /* "PNTFSJS1" */
    u64 sum;                                   /* FNV-1a of the block with this field 0 */
    u64 id, serial, flag_off, flag_hash;       /* flag_hash: the $Volume record while dirty */
    u32 flag_len, pad;
} super_t;
typedef struct { u64 sec; u32 oldcrc, cls; } ent_t;
typedef struct {                               /* then PER_BLK sectors at 512 */
    char magic[8];                             /* "PNTFSJB1" */
    u64 sum, id, seq;
    u32 index, blocks, count, pad;             /* block index of blocks; entries used here */
    ent_t e[PER_BLK];
} jblock_t;

u32 nj_pending;
u64 nj_commits, nj_replays;

static u64 fnv(const void *p, u32 n)
{
    const u8 *b = p;
    u64 h = 0xcbf29ce484222325ull;
    while (n--) { h ^= *b++; h *= 0x100000001b3ull; }
    return h;
}
static int all_ff(const u8 *p, u32 n) { while (n--) if (*p++ != 0xFF) return 0; return 1; }

/* ---- $LogFile (never through the block cache) ------------------------------------- */
static int log_io(njournal *j, u64 off, void *buf, u32 len, int write)
{
    u8 *b = buf;
    while (len) {
        u64 c = off / j->csize, vcn = 0;
        int i = 0;
        for (; i < j->nruns && c >= vcn + j->runs[i].len; i++) vcn += j->runs[i].len;
        if (i == j->nruns) return -1;
        u64 left = (vcn + j->runs[i].len) * j->csize - off;
        u32 k = left < len ? (u32)left : len;
        u64 at = j->runs[i].lcn * j->csize + (off - vcn * j->csize);
        u32 ss = j->dev->sector_size;
        if (at % ss || k % ss) return -1;
        if (write ? blk_write(j->dev, at / ss, k / ss, b) : blk_read(j->dev, at / ss, k / ss, b)) return -1;
        off += k; b += k; len -= k;
    }
    return 0;
}
static int log_blk(njournal *j, u64 blk, void *buf, int write) { return log_io(j, blk * BLK, buf, BLK, write); }

/* The n-th block a transaction may use: not a power of two. */
static u64 tx_block(u64 n)
{
    u64 b = n + 5;                             /* 5 6 7, 9 .. 15, 17 .. */
    for (u64 p = 8; p <= b; p *= 2) b++;
    return b;
}

/* 0xFF everywhere. Where Windows looks: the powers of two first (its restart
 * pages still say "clean" meanwhile), then page 1, then page 0: from then on
 * the log is an uninitialised one. Then the rest, block 3 last - it shows
 * whether we got to the end. */
static int wipe_all(njournal *j)
{
    u32 chunk = 16 * BLK;
    u8 *ff = sg_malloc(chunk);
    if (!ff) return -1;
    memset(ff, 0xFF, chunk);
    int e = 0;
    for (u64 p = 2; p < j->log_blocks && !e; p *= 2) e = log_blk(j, p, ff, 1);
    if (!e) e = blk_flush(j->dev);
    if (!e) e = log_blk(j, 1, ff, 1);
    if (!e) e = blk_flush(j->dev);
    if (!e) e = log_blk(j, 0, ff, 1);
    if (!e) e = blk_flush(j->dev);
    for (u64 hi = j->log_blocks; hi > SUPER + 1 && !e; ) {
        u32 n = hi - (SUPER + 1) < 16 ? (u32)(hi - (SUPER + 1)) : 16;
        hi -= n;
        e = log_io(j, hi * BLK, ff, n * BLK, 1);
    }
    if (!e) e = blk_flush(j->dev);
    if (!e) e = log_blk(j, SUPER, ff, 1);
    if (!e) e = blk_flush(j->dev);
    sg_free(ff);
    return e ? -1 : 0;
}

static int super_ok(njournal *j, super_t *s)
{
    u64 sum = s->sum;
    if (memcmp(s->magic, "PNTFSJS1", 8)) return 0;
    s->sum = 0;
    int ok = fnv(s, BLK) == sum && s->serial == j->serial && s->flag_off == j->flag_off && s->flag_len == j->flag_len;
    s->sum = sum;
    return ok;
}

int nj_open(njournal *j, blkdev *dev, u64 serial, u32 csize, nj_run *runs, int nruns, u64 log_size, u64 flag_off, u32 flag_len)
{
    memset(j, 0, sizeof *j);
    j->dev = dev; j->serial = serial; j->csize = csize;
    j->runs = runs; j->nruns = nruns;
    j->flag_off = flag_off; j->flag_len = flag_len;
    u64 bytes = 0;
    for (int i = 0; i < nruns; i++) { if (runs[i].lcn == ~0ull) return -1; bytes += runs[i].len * csize; }
    if (log_size < bytes) bytes = log_size;
    j->log_blocks = bytes / BLK;
    u64 n = 0;
    while (n < MAX_CAP / PER_BLK && tx_block(n) < j->log_blocks) n++;
    j->cap = (u32)n * PER_BLK;
    if (j->cap < 32 * PER_BLK) { j->cap = 0; return 0; }           /* too small to be of use */
    u8 *p = sg_malloc(2 * BLK), *q = sg_malloc(BLK);
    int e = !p || !q || log_io(j, 0, p, 2 * BLK, 0);
    if (!e) {
        int ff0 = all_ff(p, BLK), ff1 = all_ff(p + BLK, BLK), probes = 1, part = 0;
        for (u64 b = 2; b < j->log_blocks && probes && !e; b *= 2) {
            e = log_blk(j, b, q, 0);
            for (u32 o = 0; o < BLK; o += SEC) if (!all_ff(q + o, 4)) probes = 0;
        }
        for (u32 o = 0; o < BLK; o += SEC) if (all_ff(p + o, SEC)) part = 1;
        if (!e) e = log_blk(j, SUPER, q, 0);
        if (ff0 && ff1) {
            if (probes && super_ok(j, (super_t *)q)) { j->state = NJ_OURS; j->id = ((super_t *)q)->id; }
            else { j->state = NJ_EMPTY; j->need_wipe = !probes || !all_ff(q, BLK); }
        } else if (ff1 && part && probes) { j->state = NJ_EMPTY; j->need_wipe = 1; }   /* wipe_all was cut while writing page 0 */
        else { j->state = NJ_WINDOWS; j->need_wipe = 1; }
    }
    sg_free(p); sg_free(q);
    return e ? -1 : 0;
}

/* ---- changed sectors ----------------------------------------------------------------- */
static u32 hs(u64 sec) { return (u32)(sec * 2654435761u >> 7) % NJ_HASH; }
static nj_sec *find(njournal *j, u64 sec)
{
    for (nj_sec *s = j->hash[hs(sec)]; s; s = s->hnext) if (s->sec == sec) return s;
    return NULL;
}
static void drop_sec(njournal *j, nj_sec *s)
{
    for (nj_sec **pp = &j->hash[hs(s->sec)]; *pp; pp = &(*pp)->hnext) if (*pp == s) { *pp = s->hnext; break; }
    if (s->prev) s->prev->next = s->next; else j->list = s->next;
    if (s->next) s->next->prev = s->prev;
    sg_free(s);
    j->count--; nj_pending--;
}
static void drop_all(njournal *j) { while (j->list) drop_sec(j, j->list); }

int nj_read(njournal *j, u64 off, void *buf, u32 len)
{
    if (bc_read(j->dev, off, buf, len)) return -1;
    if (!j->count) return 0;
    u8 *b = buf;
    for (u64 sec = off / SEC; sec * SEC < off + len; sec++) {
        nj_sec *s = find(j, sec);
        if (!s) continue;
        u64 from = sec * SEC < off ? off : sec * SEC, to = (sec + 1) * SEC > off + len ? off + len : (sec + 1) * SEC;
        memcpy(b + (from - off), s->data + (from - sec * SEC), (size_t)(to - from));
    }
    return 0;
}

/* Before the first change of a sector in an operation: remember it. */
static int save_undo(njournal *j, nj_sec *s, int is_new)
{
    if (!j->in_op || (!is_new && s->op == j->op)) return 0;
    nj_undo *u = sg_malloc(sizeof *u);
    if (!u) return -1;
    u->s = s; u->was_new = is_new; u->cls = s->cls;
    if (!is_new) memcpy(u->data, s->data, SEC);
    u->next = j->undo; j->undo = u;
    return 0;
}

int nj_write(njournal *j, u64 off, const void *buf, u32 len, int cls)
{
    const u8 *b = buf;
    cls &= 7;                                  /* no BC_SYNC: order is the commit's business */
    if (j->failed) return -1;
    while (len) {
        u64 sec = off / SEC;
        u32 in = (u32)(off % SEC), k = SEC - in < len ? SEC - in : len;
        nj_sec *s = find(j, sec);
        int is_new = !s;
        if (!s) {
            if (!(s = sg_malloc(sizeof *s))) return -1;
            if (bc_read(j->dev, sec * SEC, s->data, SEC)) { sg_free(s); return -1; }
            s->sec = sec; s->oldcrc = blk_crc32(s->data, SEC, 0); s->cls = (u8)cls;
        }
        if (save_undo(j, s, is_new)) { if (is_new) sg_free(s); return -1; }
        if (is_new) {
            nj_sec **h = &j->hash[hs(sec)];
            s->hnext = *h; *h = s;
            s->next = j->list; if (j->list) j->list->prev = s;
            j->list = s;
            j->count++; nj_pending++;
        }
        s->op = j->op;
        if (b) { memcpy(s->data + in, b, k); b += k; } else memset(s->data + in, 0, k);
        if (cls > s->cls || s->cls == NJ_DEAD) s->cls = (u8)cls;
        off += k; len -= k;
    }
    return 0;
}

/* These bytes (whole clusters) were freed: changes to them must not get into
 * the journal, or a replay could write them over whatever is there later. */
int nj_forget(njournal *j, u64 off, u64 len)
{
    u64 a = off / SEC, b = (off + len) / SEC;
    for (nj_sec *s = j->list; s; s = s->next) {
        if (s->sec < a || s->sec >= b || s->cls == NJ_DEAD) continue;
        if (save_undo(j, s, 0)) return -1;
        s->op = j->op; s->cls = NJ_DEAD;
    }
    return 0;
}

void nj_begin(njournal *j) { j->in_op = 1; j->op++; }

int nj_end(njournal *j, int ok)
{
    int big = ok && j->count + 64 > j->cap;    /* (room for $Volume's record and its mirror) */
    while (j->undo) {
        nj_undo *u = j->undo;
        j->undo = u->next;
        if (!ok || big) {
            if (u->was_new) drop_sec(j, u->s);
            else { memcpy(u->s->data, u->data, SEC); u->s->cls = u->cls; }
        }
        sg_free(u);
    }
    j->in_op = 0;
    return big ? -1 : 0;
}

void nj_close(njournal *j)
{
    if (j->in_op) nj_end(j, 0);
    drop_all(j);
    sg_free(j->runs);
    j->runs = NULL; j->nruns = 0; j->state = NJ_NONE;
}

/* ---- commit ------------------------------------------------------------------------------ */
/* Write the changed sectors in place through the block cache. */
static int apply(njournal *j)
{
    int e = 0, flags = 0;
    for (nj_sec *s = j->list; s && !e; s = s->next)
        if (s->cls == NJ_FLAG) { e = bc_write(j->dev, s->sec * SEC, s->data, SEC, BC_FATNEW); flags = 1; }
    if (flags && !e) e = bc_flush(j->dev);     /* the dirty flag is on the disk before any other change */
    for (nj_sec *s = j->list; s && !e; s = s->next)
        if (s->cls != NJ_FLAG && s->cls != NJ_DEAD) e = bc_write(j->dev, s->sec * SEC, s->data, SEC, s->cls & 3);
    if (!e) e = bc_flush(j->dev);
    return e ? -1 : 0;
}

static int write_super(njournal *j)
{
    u8 *b = sg_malloc(BLK), *flag = sg_malloc(j->flag_len);
    int e = !b || !flag || nj_read(j, j->flag_off, flag, j->flag_len);
    if (!e) {
        super_t *s = (super_t *)b;
        memcpy(s->magic, "PNTFSJS1", 8);
        u64 id = sg_now_filetime() * 0x9E3779B97F4A7C15ull ^ (u64)(uintptr_t)b ^ j->serial;
        if (id == j->id || !id) id = j->id + 1;
        s->id = j->id = id;
        s->serial = j->serial;
        s->flag_off = j->flag_off; s->flag_len = j->flag_len;
        s->flag_hash = fnv(flag, j->flag_len);
        s->sum = fnv(b, BLK);
        e = log_blk(j, SUPER, b, 1);
    }
    sg_free(b); sg_free(flag);
    return e ? -1 : 0;
}

/* The caller has put the $Volume record (dirty bit set, class NJ_FLAG) into
 * the changes if this is the first commit since the volume was clean. */
int nj_commit(njournal *j)
{
    if (j->failed) return -1;
    if (bc_flush(j->dev)) goto fail;                               /* file data first */
    if (!j->count) return 0;
    if (j->need_wipe) { if (wipe_all(j)) goto fail; j->need_wipe = 0; }
    if (!j->open) { if (write_super(j)) goto fail; j->open = 1; j->seq = 0; j->used_blocks = 0; }
    u32 live = 0;
    for (nj_sec *s = j->list; s; s = s->next) live += s->cls != NJ_DEAD;
    if (!live) { drop_all(j); return 0; }
    u32 blocks = (live + PER_BLK - 1) / PER_BLK;
    if (blocks * PER_BLK > j->cap) goto fail;
    u32 batch = 16, nb = 0;
    u8 *buf = sg_malloc(batch * BLK);
    if (!buf) return -1;                                           /* nothing written yet: may be tried again */
    int e = 0;
    j->seq++;
    nj_sec *s = j->list;
    u64 first = 0;
    for (u32 i = 0; i < blocks && !e; i++) {
        u64 at = tx_block(i);
        if (nb && (nb == batch || at != first + nb)) { e = log_io(j, first * BLK, buf, nb * BLK, 1); nb = 0; }
        if (!nb) first = at;
        u8 *b = buf + nb++ * BLK;
        memset(b, 0, BLK);
        jblock_t *h = (jblock_t *)b;
        memcpy(h->magic, "PNTFSJB1", 8);
        h->id = j->id; h->seq = j->seq; h->index = i; h->blocks = blocks;
        for (; s && h->count < PER_BLK; s = s->next) {
            if (s->cls == NJ_DEAD) continue;
            h->e[h->count].sec = s->sec; h->e[h->count].oldcrc = s->oldcrc; h->e[h->count].cls = s->cls;
            memcpy(b + HDR + h->count * SEC, s->data, SEC);
            h->count++;
        }
        h->sum = fnv(b, BLK);
    }
    if (!e && nb) e = log_io(j, first * BLK, buf, nb * BLK, 1);
    sg_free(buf);
    if (blocks > j->used_blocks) j->used_blocks = blocks;
    if (e || blk_flush(j->dev)) goto fail;                         /* committed */
    if (apply(j)) goto fail;
    drop_all(j);
    nj_commits++;
    return 0;
fail:
    j->failed = 1;                                                 /* the changes stay in memory: reads are consistent */
    return -1;
}

int nj_wipe(njournal *j)
{
    if (!j->open) return 0;
    u32 chunk = 16;
    u8 *ff = sg_malloc(chunk * BLK);
    if (!ff) return -1;
    memset(ff, 0xFF, chunk * BLK);
    int e = 0;
    for (u32 i = 0; i < j->used_blocks && !e; ) {
        u64 first = tx_block(i);
        u32 n = 1;
        while (n < chunk && i + n < j->used_blocks && tx_block(i + n) == first + n) n++;
        e = log_io(j, first * BLK, ff, n * BLK, 1);
        i += n;
    }
    if (!e) e = log_blk(j, SUPER, ff, 1);
    if (!e) e = blk_flush(j->dev);
    sg_free(ff);
    if (e) { j->failed = 1; return -1; }
    j->open = 0;
    return 0;
}

/* ---- recovery ------------------------------------------------------------------------------- */
static int block_ok(njournal *j, jblock_t *h, u32 index)
{
    if (memcmp(h->magic, "PNTFSJB1", 8) || h->id != j->id || h->index != index || !h->blocks ||
        h->blocks > j->cap / PER_BLK || index >= h->blocks || !h->count || h->count > PER_BLK) return 0;
    u64 sum = h->sum;
    h->sum = 0;
    int ok = fnv(h, BLK) == sum;
    h->sum = sum;
    return ok;
}

/* No complete transaction: then either the newest one never got that far (its
 * sectors are all old), or it is the one before, in place long ago (all new).
 * Some of each: the journal was damaged after it was written. */
static int half_done(njournal *j, u8 *b)
{
    u64 top = 0;
    u32 olds = 0, news = 0;
    for (int pass = 0; pass < 2; pass++)
        for (u32 i = 0; i < j->cap / PER_BLK; i++) {
            u8 cur[SEC];
            if (log_blk(j, tx_block(i), b, 0)) return -1;
            jblock_t *h = (jblock_t *)b;
            if (!block_ok(j, h, i)) continue;
            if (!pass) { if (h->seq > top) top = h->seq; continue; }
            for (u32 k = 0; h->seq == top && k < h->count; k++) {
                if (bc_read(j->dev, h->e[k].sec * SEC, cur, SEC)) return -1;
                int is_new = !memcmp(cur, b + HDR + k * SEC, SEC), is_old = blk_crc32(cur, SEC, 0) == h->e[k].oldcrc;
                if (is_new && !is_old) news++;
                if (is_old && !is_new) olds++;
            }
        }
    return olds && news;
}

int nj_recover(njournal *j, int may_write)
{
    if (j->state != NJ_OURS) return 0;
    u8 *b = sg_malloc(BLK), *flag = sg_malloc(j->flag_len), cur[SEC];
    int r = -1, foreign = 0;
    u32 blocks = 0, i = 0;
    u64 seq = 0, flag_hash;
    if (!b || !flag || log_blk(j, SUPER, b, 0) || !super_ok(j, (super_t *)b)) goto out;
    flag_hash = ((super_t *)b)->flag_hash;
    j->op++;
    /* the transaction, if there is a complete one: into the changed sectors */
    for (;; i++) {
        if (blocks && i == blocks) break;
        if (log_blk(j, tx_block(i), b, 0)) goto out;
        jblock_t *h = (jblock_t *)b;
        if (!block_ok(j, h, i) || (i && (h->seq != seq || h->blocks != blocks))) { blocks = 0; break; }
        blocks = h->blocks; seq = h->seq;
        for (u32 k = 0; k < h->count; k++) {
            const u8 *neu = b + HDR + k * SEC;
            if (nj_write(j, h->e[k].sec * SEC, neu, SEC, (int)h->e[k].cls)) goto out;
            if (bc_read(j->dev, h->e[k].sec * SEC, cur, SEC)) goto out;
            nj_sec *s = find(j, h->e[k].sec);
            s->oldcrc = h->e[k].oldcrc;
            if (memcmp(cur, neu, SEC) && blk_crc32(cur, SEC, 0) != s->oldcrc) foreign = 1;
        }
    }
    if (!blocks) {                                                 /* incomplete: nothing of it is in place */
        drop_all(j);
        if ((foreign = half_done(j, b)) < 0) goto out;
    }
    /* the $Volume record must be ours: as we wrote it, or part of this transaction */
    if (nj_read(j, j->flag_off, flag, j->flag_len)) goto out;
    int flag_in_tx = find(j, j->flag_off / SEC) != NULL;
    if (!flag_in_tx && fnv(flag, j->flag_len) != flag_hash && blocks) foreign = 1;
    if (foreign) { r = 1; goto out; }
    j->open = 1; j->seq = seq + 1;
    for (i = 0; i < j->cap / PER_BLK; i++) {                       /* what nj_wipe has to clean: also of a half-written one */
        if (log_blk(j, tx_block(i), b, 0)) goto out;
        if (!all_ff(b, BLK)) j->used_blocks = i + 1;
    }
    j->need_wipe = 0;
    if (!may_write) { r = 2; j->failed = 1; goto keep; }
    if (blocks) {
        if (apply(j)) goto keep;
        drop_all(j);
        nj_replays++;
    }
    j->state = NJ_EMPTY;
    r = fnv(flag, j->flag_len) == flag_hash ? 0 : 3;               /* 3: not marked dirty by us (any more) */
    goto keep;
out:
    if (r) drop_all(j);
keep:
    if (r < 0) j->failed = 1;
    sg_free(b); sg_free(flag);
    return r;
}
