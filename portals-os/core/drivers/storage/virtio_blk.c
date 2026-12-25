/*
 * virtio_blk.c - virtio block devices (QEMU/KVM, modern virtio-pci 1.0+).
 *
 * One split virtqueue, one request at a time: a 3-descriptor chain
 * (header, data, status byte). Completion: the used ring moves; we sleep
 * until the MSI-X interrupt (or poll if there is none).
 */
#include "blk.h"

#define QSIZE 16
#define CHUNK 128                          /* sectors per request (64 KB bounce buffer) */

typedef struct { u64 addr; u32 len; u16 flags, next; } vq_desc;
#define D_NEXT  1
#define D_WRITE 2                          /* device writes this buffer */

typedef struct {
    blkdev blk;
    volatile u8 *common, *notify, *devcfg;
    vq_desc *desc;
    volatile u16 *avail;                   /* flags, idx, ring[QSIZE] */
    volatile u8 *used;                     /* flags, idx, ring of {u32 id, u32 len} */
    u16 avail_idx, used_idx;
    struct { u32 type, reserved; u64 sector; } *hdr;
    volatile u8 *status;
    u8 *bounce;
    u64 bounce_phys, hdr_phys;
    kevent_t ev;
    int irq;                               /* vector, -1 = polled */
    u8 *q; u64 qphys;                      /* desc | avail | used, a page each */
    pm_dev_t pm;
} vblk;

/* common configuration registers */
#define C_DFSEL 0
#define C_DF    4
#define C_GFSEL 8
#define C_GF    12
#define C_MSIX_CONFIG 16
#define C_STATUS 20
#define C_QSEL  22
#define C_QSIZE 24
#define C_QMSIX 26
#define C_QENABLE 28
#define C_QNOTIFY 30
#define C_QDESC 32
#define C_QAVAIL 40
#define C_QUSED 48

static int request(vblk *v, u32 type, u64 sector, u32 bytes)
{
    v->hdr->type = type; v->hdr->reserved = 0; v->hdr->sector = sector;
    *v->status = 0xFF;
    int n = 0;                                        /* chain: header [, data], status */
    v->desc[n++] = (vq_desc){ v->hdr_phys, 16, D_NEXT, 1 };
    if (bytes) v->desc[n++] = (vq_desc){ v->bounce_phys, bytes, (u16)(D_NEXT | (type == 0 ? D_WRITE : 0)), 2 };
    v->desc[n] = (vq_desc){ v->hdr_phys + 16, 1, D_WRITE, 0 };
    v->avail[2 + v->avail_idx % QSIZE] = 0;           /* chain starts at descriptor 0 */
    mb();
    v->avail[1] = ++v->avail_idx;
    mb();
    reg_w16(v->notify, 0, 0);                        /* queue 0 */
    if (!sg_wait_irq(&v->ev, v->irq, *(volatile u16 *)(v->used + 2) != v->used_idx, SG_TIMEOUT)) {
        sg_log("[storage] %s: request timed out\n", v->blk.name);
        return -1;
    }
    v->used_idx++;
    mb();
    return *v->status == 0 ? 0 : -1;
}

static int vb_read(blkdev *d, u64 lba, u32 count, void *buf)
{
    vblk *v = d->priv;
    while (count) {
        u32 n = count < CHUNK ? count : CHUNK;
        if (request(v, 0, lba, n * 512)) return -1;
        memcpy(buf, v->bounce, n * 512);
        buf = (u8 *)buf + n * 512; lba += n; count -= n;
    }
    return 0;
}

static int vb_write(blkdev *d, u64 lba, u32 count, const void *buf)
{
    vblk *v = d->priv;
    while (count) {
        u32 n = count < CHUNK ? count : CHUNK;
        memcpy(v->bounce, buf, n * 512);
        if (request(v, 1, lba, n * 512)) return -1;
        buf = (const u8 *)buf + n * 512; lba += n; count -= n;
    }
    return 0;
}

static int vb_flush(blkdev *d) { return request(d->priv, 4, 0, 0); }

static void vb_irq(int vector, void *ctx) { (void)vector; storage_irqs++; kevent_set(&((vblk *)ctx)->ev); }

/* Map the structure a virtio vendor capability points to. */
static volatile u8 *cap_map(pci_dev_t *pd, u8 cap)
{
    u8 bar = pci_read8(pd, cap + 4);
    u32 off = pci_read32(pd, cap + 8), len = pci_read32(pd, cap + 12);
    if (bar > 5 || !pd->bar[bar] || (pd->bar_flags[bar] & PCI_BAR_IO)) return NULL;
    return map_mmio(pd->bar[bar] + off, len);
}

/* Reset the device and bring it to FEATURES_OK; *flush: it has a write cache to flush. */
static int vb_reset(vblk *v, int *flush)
{
    volatile u8 *c = v->common;
    reg_w8(c, C_STATUS, 0);                                   /* reset */
    sg_wait(reg_r8(c, C_STATUS) == 0, 1000);
    reg_w8(c, C_STATUS, 1 | 2);                               /* ACKNOWLEDGE | DRIVER */
    reg_w32(c, C_DFSEL, 1);
    if (!(reg_r32(c, C_DF) & 1)) { sg_log("[storage] virtio-blk: no VERSION_1\n"); return -1; }
    reg_w32(c, C_DFSEL, 0);
    u32 f0 = reg_r32(c, C_DF) & (1u << 9);                    /* FLUSH, if offered */
    reg_w32(c, C_GFSEL, 0); reg_w32(c, C_GF, f0);
    reg_w32(c, C_GFSEL, 1); reg_w32(c, C_GF, 1);             /* VERSION_1 */
    reg_w8(c, C_STATUS, 1 | 2 | 8);                           /* FEATURES_OK */
    if (!(reg_r8(c, C_STATUS) & 8)) return -1;
    *flush = f0 != 0;
    return 0;
}

/* Tell it where the queue is. */
static int vb_queue(vblk *v)
{
    volatile u8 *c = v->common;
    reg_w16(c, C_QSEL, 0);
    if (reg_r16(c, C_QSIZE) < QSIZE) return -1;
    reg_w16(c, C_QSIZE, QSIZE);
    memset(v->q, 0, 3 * 4096);
    v->avail_idx = v->used_idx = 0;
    reg_w64(c, C_QDESC, v->qphys);
    reg_w64(c, C_QAVAIL, v->qphys + 4096);
    reg_w64(c, C_QUSED, v->qphys + 8192);
    return 0;
}

static void vb_irq_on(vblk *v)
{
    volatile u8 *c = v->common;
    if (v->irq < 0) return;
    reg_w16(c, C_MSIX_CONFIG, 0xFFFF);                         /* no config-change interrupts */
    reg_w16(c, C_QMSIX, 0);
    if (reg_r16(c, C_QMSIX) != 0) v->irq = -1;                 /* device refused: poll */
}

static void vb_go(vblk *v)
{
    reg_w16(v->common, C_QENABLE, 1);
    reg_w8(v->common, C_STATUS, 1 | 2 | 8 | 4);               /* DRIVER_OK */
}

/* S3 (kapi.h): the VFS holds the disks still, so no request is on its way. */
static int vb_pm_suspend(void *ctx)
{
    vblk *v = ctx;
    if (v->blk.flush && v->blk.flush(&v->blk)) return -1;
    reg_w8(v->common, C_STATUS, 0);
    return 0;
}
static int vb_pm_resume(void *ctx)
{
    vblk *v = ctx;
    int flush;
    if (vb_reset(v, &flush) || vb_queue(v)) return -1;
    vb_irq_on(v);
    vb_go(v);
    return 0;
}

static int unit;

static int virtio_blk_probe(pci_dev_t *pd)
{
    if (pd->vendor_id != 0x1AF4 || (pd->device_id != 0x1001 && pd->device_id != 0x1042)) return -1;
    vblk *v = sg_malloc(sizeof *v);
    if (!v) return -1;
    pci_enable(pd, 1);
    pci_write16(pd, 4, pci_read16(pd, 4) | 0x400);           /* legacy INTx off: MSI or polling */
    u32 notify_mult = 0;
    u16 qnotify_off;
    for (u8 c = sg_pci_cap(pd, 0x09, 0); c; c = sg_pci_cap(pd, 0x09, c)) {
        switch (pci_read8(pd, c + 3)) {
        case 1: v->common = cap_map(pd, c); break;
        case 2: v->notify = cap_map(pd, c); notify_mult = pci_read32(pd, c + 16); break;
        case 4: v->devcfg = cap_map(pd, c); break;
        }
    }
    if (!v->common || !v->notify || !v->devcfg) {
        sg_log("[storage] virtio-blk %02x:%02x: legacy-only device, not supported\n", pd->bus, pd->dev);
        sg_free(v);
        return -1;
    }
    volatile u8 *c = v->common;
    int f0;
    if (vb_reset(v, &f0)) goto fail;
    u64 qphys;
    u8 *q = sg_dma_alloc(3 * 4096, &qphys);                    /* desc | avail | used, a page each */
    v->bounce = sg_dma_alloc(CHUNK * 512, &v->bounce_phys);
    if (!q || !v->bounce) goto fail;
    v->q = q; v->qphys = qphys;
    if (vb_queue(v)) goto fail;
    v->desc = (vq_desc *)q;
    v->avail = (volatile u16 *)(q + 4096);
    v->used = q + 8192;
    v->hdr = (void *)(q + 2048);                               /* header + status byte live in the desc page */
    v->hdr_phys = qphys + 2048;
    v->status = q + 2048 + 16;
    qnotify_off = reg_r16(c, C_QNOTIFY);
    v->notify += (u32)qnotify_off * notify_mult;
    kevent_init(&v->ev, 0, 0);
    v->irq = sg_pci_cap(pd, 0x11, 0) ? sg_irq_setup(pd, vb_irq, v) : -1;     /* MSI-X entry 0: the queue */
    vb_irq_on(v);
    vb_go(v);

    blkdev *b = &v->blk;
    fmt_snprintf(b->name, sizeof b->name, "vblk%d", unit++);
    strcpy(b->model, "Virtual disk (virtio)");
    b->sector_size = 512;                                      /* virtio sectors are always 512 bytes */
    b->sectors = reg_r64(v->devcfg, 0);
    b->read = vb_read; b->write = vb_write;
    b->flush = f0 ? vb_flush : NULL;
    b->priv = v;
    sg_log("[storage] virtio-blk at %02x:%02x.%x, %s\n", pd->bus, pd->dev, pd->fn, v->irq >= 0 ? "MSI-X" : "polled");
    v->pm = (pm_dev_t){ .name = b->name, .pci = pd, .order = PM_STORAGE, .suspend = vb_pm_suspend, .resume = vb_pm_resume, .ctx = v };
    pm_register(&v->pm);
    blk_register(b);
    return 0;
fail:
    reg_w8(c, C_STATUS, 128);                                 /* FAILED */
    sg_log("[storage] virtio-blk %02x:%02x: initialisation failed\n", pd->bus, pd->dev);
    return -1;
}

static driver_t virtio_blk_driver = { "virtio-blk", NULL, virtio_blk_probe };
KAPI_DRIVER(virtio_blk_driver);
