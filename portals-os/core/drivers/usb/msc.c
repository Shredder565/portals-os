/*
 * msc.c - USB mass storage: bulk-only transport (BOT) with SCSI commands -
 * USB sticks, card readers, external disks (QEMU "-device usb-storage").
 *
 * Each command: a 31-byte command block wrapper (CBW) on bulk OUT, the
 * data on bulk IN or OUT, a 13-byte status wrapper (CSW) on bulk IN. A
 * stalled data or status stage is cleared (CLEAR_FEATURE(HALT)) and the
 * status read again; a broken exchange gets the reset recovery (bulk-only
 * mass storage reset + clear both halts). "Check condition" is followed by
 * REQUEST SENSE; unit attention and "not ready, becoming ready" are retried.
 *
 * Every logical unit with a medium (INQUIRY: direct-access; TEST UNIT
 * READY; READ CAPACITY(10), or (16) for > 2 TB; MODE SENSE for the write
 * protect switch) becomes a kapi block device "usbN": the storage layer
 * reads its partition table and the file systems mount it as the next free
 * drive letter. Reads and writes go in pieces of up to 64 KB, READ(10) /
 * WRITE(10) (READ(16) / WRITE(16) beyond 2^32 sectors).
 *
 * Unplugging: I/O fails at once, and every drive letter on the stick (its
 * partitions are block devices of their own, made by drivers/storage) is
 * removed with kapi's blockdev_remove(). The blockdev_t and our state stay
 * allocated (kapi block devices are never freed); a re-plugged stick is a
 * new block device and gets a drive letter again.
 */
#include "usb.h"
#include "../storage/blk.h"

#pragma weak blk_count
#pragma weak blk_get

typedef struct msc msc;
typedef struct { blockdev_t bd; msc *m; u8 lun; } mlun;
struct msc {
    usb_dev *d;
    usb_ep *in, *out;
    u8 ifnum, nluns;
    volatile int gone;
    u32 tag;
    kevent_t lock;
    mlun *luns[8];
    char name[40];
};
static int n_disks;

static void put32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }
static u32 get32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }

static void reset_recovery(msc *m)
{
    if (m->gone) return;
    usb_control(m->d, USB_RT_CLASS_IF, 0xFF, 0, m->ifnum, NULL, 0);    /* bulk-only mass storage reset */
    usb_clear_halt(m->in);
    usb_clear_halt(m->out);
}

/* One command: 0 = good, 1 = check condition, < 0 = transport error. */
static int bot(msc *m, u8 lun, const u8 *cdb, int cdblen, void *data, u32 len, int in)
{
    u8 cbw[31], csw[13];
    memset(cbw, 0, sizeof cbw);
    u32 tag = ++m->tag;
    put32(cbw, 0x43425355); put32(cbw + 4, tag); put32(cbw + 8, len);
    cbw[12] = in ? 0x80 : 0; cbw[13] = lun; cbw[14] = (u8)cdblen;
    memcpy(cbw + 15, cdb, (u32)cdblen);
    int r = usb_bulk(m->out, cbw, 31, 5000);
    if (r != 31) { if (r != USB_EGONE) reset_recovery(m); return -1; }
    if (len) {
        usb_ep *ep = in ? m->in : m->out;
        r = usb_bulk(ep, data, len, 20000);
        if (r == USB_ESTALL) usb_clear_halt(ep);
        else if (r < 0) { if (r != USB_EGONE) reset_recovery(m); return -1; }
    }
    r = usb_bulk(m->in, csw, 13, 5000);
    if (r == USB_ESTALL) { usb_clear_halt(m->in); r = usb_bulk(m->in, csw, 13, 5000); }
    if (r != 13 || get32(csw) != 0x53425355 || get32(csw + 4) != tag) { if (r != USB_EGONE) reset_recovery(m); return -1; }
    if (csw[12] == 0) return 0;
    if (csw[12] == 1) return 1;
    reset_recovery(m);                                       /* phase error */
    return -1;
}

/* A SCSI command with sense handling: 0 ok, < 0 transport error,
 * > 0 = sense key << 16 | ASC << 8 | ASCQ of the failure. */
static int scsi(msc *m, u8 lun, const u8 *cdb, int n, void *data, u32 len, int in)
{
    int sense = -1;
    for (int tries = 0; tries < 4 && !m->gone; tries++) {
        int r = bot(m, lun, cdb, n, data, len, in);
        if (r <= 0) return r;
        u8 rs[6] = { 0x03, 0, 0, 0, 18, 0 }, s[18];
        memset(s, 0, sizeof s);
        if (bot(m, lun, rs, 6, s, 18, 1)) return -1;
        sense = (s[2] & 15) << 16 | s[12] << 8 | s[13];
        if ((s[2] & 15) == 6) continue;                      /* unit attention (medium changed, reset): again */
        if ((s[2] & 15) == 2 && s[12] == 4) { sleep_ms(100); continue; }   /* becoming ready */
        return sense ? sense : 1;
    }
    return sense;
}

static int rw_cdb(u8 *c, int write, u64 lba, u32 n)
{
    memset(c, 0, 16);
    if (lba + n > 0xFFFFFFFFull) {
        c[0] = write ? 0x8A : 0x88;
        for (int i = 0; i < 8; i++) c[2 + i] = (u8)(lba >> (56 - 8 * i));
        for (int i = 0; i < 4; i++) c[10 + i] = (u8)(n >> (24 - 8 * i));
        return 16;
    }
    c[0] = write ? 0x2A : 0x28;
    for (int i = 0; i < 4; i++) c[2 + i] = (u8)(lba >> (24 - 8 * i));
    c[7] = (u8)(n >> 8); c[8] = (u8)n;
    return 10;
}

static int msc_io(blockdev_t *bd, u64 lba, u32 count, void *buf, int write)
{
    mlun *l = bd->priv;
    msc *m = l->m;
    if (m->gone || kmutex_lock(&m->lock)) return -1;
    u32 ss = bd->sector_size, per = 65536 / ss;
    int r = 0;
    while (count && !r) {
        if (m->gone) { r = -1; break; }
        u32 n = count < per ? count : per;
        u8 cdb[16];
        int cl = rw_cdb(cdb, write, lba, n), s = scsi(m, l->lun, cdb, cl, buf, n * ss, !write);
        if (s) {
            if (!m->gone) klog("usb", "%s: %s of %u sectors at %llu failed (%d)\n", bd->name, write ? "write" : "read", n, lba, s);
            r = -1;
        }
        buf = (u8 *)buf + (u64)n * ss; lba += n; count -= n;
    }
    kmutex_unlock(&m->lock);
    return r;
}
static int msc_read(blockdev_t *bd, u64 lba, u32 count, void *buf) { return msc_io(bd, lba, count, buf, 0); }
static int msc_write(blockdev_t *bd, u64 lba, u32 count, const void *buf) { return msc_io(bd, lba, count, (void *)buf, 1); }

/* Is block device b this disk, or a partition the storage layer made of it? */
static int on_disk(blockdev_t *b, blockdev_t *disk)
{
    if (b == disk) return 1;
    if (!blk_count || !blk_get) return 0;
    for (int i = 0; i < blk_count(); i++) {
        blkdev *p = blk_get(i);
        if (!p) break;
        if (&p->kapi != b) continue;
        while (p->parent) p = p->parent;
        return p->foreign && p->priv == disk;
    }
    return 0;
}

/* Is this block device (or the disk it is a partition of) a USB one? (usb.c, before S3) */
int usb_msc_is(blockdev_t *b, void *ctx)
{
    (void)ctx;
    if (b->read == msc_read) return 1;
    for (int i = 0; blk_count && blk_get && i < blk_count(); i++) {
        blkdev *p = blk_get(i);
        if (!p) break;
        if (&p->kapi != b) continue;
        while (p->parent) p = p->parent;
        return p->foreign && ((blockdev_t *)p->priv)->read == msc_read;
    }
    return 0;
}

static void remove_volumes(blockdev_t *disk)
{
    for (int i = 0; blk_count && blk_get && i < blk_count(); i++) {
        blkdev *p = blk_get(i);
        if (!p) break;
        if (p->parent && on_disk(&p->kapi, disk)) blockdev_remove(&p->kapi);
    }
    blockdev_remove(disk);
}

static void lun_init(msc *m, u8 lun)
{
    u8 b[192], cdb[16];
    memset(cdb, 0, sizeof cdb);
    cdb[0] = 0x12; cdb[4] = 36;                                /* INQUIRY */
    if (scsi(m, lun, cdb, 6, b, 36, 1)) { klog("usb", "device %d: LUN %d: no INQUIRY answer\n", m->d->id, lun); return; }
    int type = b[0] & 0x1F;
    char vp[26];
    int k = 0;
    for (int i = 8; i < 32; i++) { if (i == 16 && k && vp[k - 1] != ' ') vp[k++] = ' '; if (b[i] >= 32 && b[i] < 127 && !(b[i] == ' ' && k && vp[k - 1] == ' ')) vp[k++] = (char)b[i]; }
    while (k && vp[k - 1] == ' ') k--;
    vp[k] = 0;
    if (type != 0 && type != 0x0E) { klog("usb", "device %d: LUN %d: \"%s\" is SCSI type %d (only disks for now)\n", m->d->id, lun, vp, type); return; }
    int ready = 0;
    for (int t = 0; t < 30 && !ready && !m->gone; t++) {     /* TEST UNIT READY, up to 3 s */
        memset(cdb, 0, sizeof cdb);
        int s = scsi(m, lun, cdb, 6, NULL, 0, 0);
        if (s == 0) ready = 1;
        else if (s < 0 || (s >> 16) != 2 || ((s >> 8) & 0xFF) == 0x3A) break;   /* error, or no medium */
        else sleep_ms(100);
    }
    if (!ready) { klog("usb", "device %d: LUN %d \"%s\": no medium\n", m->d->id, lun, vp); return; }
    memset(cdb, 0, sizeof cdb);
    cdb[0] = 0x25;                                             /* READ CAPACITY(10) */
    if (scsi(m, lun, cdb, 10, b, 8, 1)) { klog("usb", "device %d: READ CAPACITY failed\n", m->d->id); return; }
    u64 last = be32(b);
    u32 bs = be32(b + 4);
    if (last == 0xFFFFFFFFull) {                               /* READ CAPACITY(16) */
        memset(cdb, 0, sizeof cdb);
        cdb[0] = 0x9E; cdb[1] = 0x10; cdb[13] = 32;
        if (scsi(m, lun, cdb, 16, b, 32, 1)) return;
        last = (u64)be32(b) << 32 | be32(b + 4);
        bs = be32(b + 8);
    }
    if (bs < 512 || bs > 4096 || (bs & (bs - 1))) { klog("usb", "device %d: sector size %u not supported\n", m->d->id, bs); return; }
    int wp = 0;
    memset(cdb, 0, sizeof cdb);
    cdb[0] = 0x1A; cdb[2] = 0x3F; cdb[4] = 192;                /* MODE SENSE(6): write protect */
    memset(b, 0, 4);
    if (scsi(m, lun, cdb, 6, b, 192, 1) == 0) wp = (b[2] & 0x80) != 0;
    mlun *l = kzalloc(sizeof *l);
    if (!l) return;
    l->m = m; l->lun = lun;
    fmt_snprintf(l->bd.name, sizeof l->bd.name, "usb%d", n_disks++);
    l->bd.sectors = last + 1; l->bd.sector_size = bs; l->bd.readonly = wp;
    l->bd.read = msc_read; l->bd.write = msc_write; l->bd.priv = l;
    m->luns[m->nluns++] = l;
    klog("usb", "device %d: mass storage %s: \"%s\", %llu sectors of %u bytes (%llu MB)%s\n", m->d->id, l->bd.name, vp,
         l->bd.sectors, bs, (l->bd.sectors * bs) >> 20, wp ? ", write-protected" : "");
}

static int msc_probe(usb_dev *d, usb_iface *i)
{
    if (i->cls != 8 || i->proto != 0x50 || (i->sub != 6 && i->sub != 5 && i->sub != 2)) return -1;
    usb_ep *in = usb_find_ep(i, USB_EP_BULK, 1), *out = usb_find_ep(i, USB_EP_BULK, 0);
    if (!in || !out) return -1;
    msc *m = kzalloc(sizeof *m);
    if (!m) return -1;
    m->d = d; m->in = in; m->out = out; m->ifnum = i->num;
    kmutex_init(&m->lock);
    i->drvdata = m;
    u8 maxlun = 0;
    if (usb_control(d, USB_DIR_IN | USB_RT_CLASS_IF, 0xFE, 0, i->num, &maxlun, 1) < 1 || maxlun > 7) maxlun = 0;
    for (int lun = 0; lun <= maxlun && !m->gone; lun++) lun_init(m, (u8)lun);
    for (int k = 0; k < m->nluns; k++) blockdev_register(&m->luns[k]->bd);   /* partitions, file system, drive letter */
    return 0;
}

static void msc_disconnect(usb_dev *d, usb_iface *i)
{
    (void)d;
    msc *m = i->drvdata;
    if (!m) return;
    m->gone = 1;
    kmutex_lock(&m->lock);                                     /* an I/O in progress fails quickly now */
    for (int k = 0; k < m->nluns; k++) {
        remove_volumes(&m->luns[k]->bd);
        klog("usb", "%s removed\n", m->luns[k]->bd.name);
    }
    m->d = NULL; m->in = m->out = NULL;
    kmutex_unlock(&m->lock);
    i->drvdata = NULL;                                         /* m stays: the block devices point at it */
}

static void msc_describe(usb_dev *d, usb_iface *i, char *buf, int size)
{
    (void)d;
    msc *m = i->drvdata;
    int o = fmt_snprintf(buf, (size_t)size, "mass storage");
    for (int k = 0; m && k < m->nluns && o < size; k++) {
        blockdev_t *bd = &m->luns[k]->bd;
        o += fmt_snprintf(buf + o, (size_t)(size - o), " %s %lluMB", bd->name, (bd->sectors * bd->sector_size) >> 20);
        for (char c = 'C'; c <= 'Z' && o < size; c++) {
            volume_t *v = fs_volume(c);
            if (v && on_disk(v->bd, bd)) o += fmt_snprintf(buf + o, (size_t)(size - o), " %c:", c);
        }
    }
}

const usb_class usb_msc_class = { "msc", msc_probe, msc_disconnect, msc_describe };
