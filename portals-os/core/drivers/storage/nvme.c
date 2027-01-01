/*
 * nvme.c - NVMe SSDs (modern PCs, QEMU "-device nvme").
 *
 * The admin queue pair plus one I/O queue pair, 16 entries each. A
 * completion is seen by its phase bit; we sleep until the MSI-X (or MSI)
 * interrupt, or poll if the controller has neither. Data goes through a 64 KB bounce
 * buffer described by PRP1 + PRP2 (a prebuilt PRP list for > 2 pages).
 * Every active namespace becomes a block device.
 */
#include "blk.h"

#define QD 16
#define BOUNCE 65536
#define R_CAP  0x00
#define R_CC   0x14
#define R_CSTS 0x1C
#define R_AQA  0x24
#define R_ASQ  0x28
#define R_ACQ  0x30

typedef struct { u32 *sq; volatile u32 *cq; u16 tail, head, phase, qid; u64 sq_phys, cq_phys; } nqueue;

typedef struct {
    volatile u8 *regs;
    u32 dstrd;
    nqueue admin, io;
    u16 cid;
    u8 *bounce;
    u64 bounce_phys, prp_list_phys;
    u32 max_bytes;                                 /* MDTS limit, at most BOUNCE */
    kevent_t ev;
    int irq;                                       /* vector, -1 = polled */
    int has_msix;
    u32 timeout;                                   /* ms for "ready" */
    sg_lock_t lk;
    char name[8], model[48], serial[24];
    pm_dev_t pm;
} nctrl;

typedef struct { blkdev blk; nctrl *c; u32 nsid; } nns;

static volatile u32 *doorbell(nctrl *c, u16 qid, int cq) { return (volatile u32 *)(c->regs + 0x1000 + (2 * qid + cq) * (4u << c->dstrd)); }

/* Submit one command (16 dwords; the command id is filled in) and wait. */
static int submit(nctrl *c, nqueue *q, u32 *cmd)
{
    cmd[0] = (cmd[0] & 0xFFFF) | (u32)++c->cid << 16;
    memcpy(q->sq + q->tail * 16, cmd, 64);
    q->tail = (q->tail + 1) % QD;
    mb();
    *doorbell(c, q->qid, 0) = q->tail;
    volatile u32 *e = q->cq + q->head * 4;
    if (!sg_wait_irq(&c->ev, c->irq, ((e[3] >> 16) & 1) == q->phase, SG_TIMEOUT)) { sg_log("[storage] nvme: command timed out\n"); return -1; }
    u32 status = (e[3] >> 17) & 0x7FFF;
    if (++q->head == QD) { q->head = 0; q->phase ^= 1; }
    *doorbell(c, q->qid, 1) = q->head;
    if (status) sg_log("[storage] nvme: command %02x failed, status %x\n", cmd[0] & 0xFF, status);
    return status ? -1 : 0;
}

static void set_prps(nctrl *c, u32 *cmd, u32 bytes)
{
    cmd[6] = (u32)c->bounce_phys; cmd[7] = (u32)(c->bounce_phys >> 32);
    u64 prp2 = bytes <= 4096 ? 0 : bytes <= 8192 ? c->bounce_phys + 4096 : c->prp_list_phys;
    cmd[8] = (u32)prp2; cmd[9] = (u32)(prp2 >> 32);
}

static int rw(nns *ns, int write, u64 lba, u32 n)
{
    u32 cmd[16] = { write ? 0x01u : 0x02u, ns->nsid };
    set_prps(ns->c, cmd, n * ns->blk.sector_size);
    cmd[10] = (u32)lba; cmd[11] = (u32)(lba >> 32); cmd[12] = n - 1;
    sg_lock(&ns->c->lk);
    int r = submit(ns->c, &ns->c->io, cmd);
    sg_unlock(&ns->c->lk);
    return r;
}

static int nv_read(blkdev *d, u64 lba, u32 count, void *buf)
{
    nns *ns = d->priv;
    u32 ss = d->sector_size, max = ns->c->max_bytes / ss;
    int r = 0;
    sg_lock(&ns->c->lk);                              /* the namespaces share the queue and the bounce buffer */
    while (count && !r) {
        u32 n = count < max ? count : max;
        if (rw(ns, 0, lba, n)) { r = -1; break; }
        memcpy(buf, ns->c->bounce, n * ss);
        buf = (u8 *)buf + n * ss; lba += n; count -= n;
    }
    sg_unlock(&ns->c->lk);
    return r;
}

static int nv_write(blkdev *d, u64 lba, u32 count, const void *buf)
{
    nns *ns = d->priv;
    u32 ss = d->sector_size, max = ns->c->max_bytes / ss;
    int r = 0;
    sg_lock(&ns->c->lk);
    while (count && !r) {
        u32 n = count < max ? count : max;
        memcpy(ns->c->bounce, buf, n * ss);
        if (rw(ns, 1, lba, n)) { r = -1; break; }
        buf = (const u8 *)buf + n * ss; lba += n; count -= n;
    }
    sg_unlock(&ns->c->lk);
    return r;
}

static int nv_flush(blkdev *d)
{
    nns *ns = d->priv;
    u32 cmd[16] = { 0x00, ns->nsid };
    sg_lock(&ns->c->lk);
    int r = submit(ns->c, &ns->c->io, cmd);
    sg_unlock(&ns->c->lk);
    return r;
}

static void nv_irq(int vector, void *ctx) { (void)vector; storage_irqs++; kevent_set(&((nctrl *)ctx)->ev); }

static int queue_alloc(nqueue *q, u16 qid, u64 *sq_phys, u64 *cq_phys)
{
    q->sq = sg_dma_alloc(QD * 64, sq_phys);
    q->cq = sg_dma_alloc(QD * 16, cq_phys);
    q->sq_phys = *sq_phys; q->cq_phys = *cq_phys;
    q->qid = qid; q->phase = 1;
    return q->sq && q->cq ? 0 : -1;
}

static int identify(nctrl *c, u32 cns, u32 nsid)
{
    u32 cmd[16] = { 0x06, nsid };
    set_prps(c, cmd, 4096);
    cmd[10] = cns;
    return submit(c, &c->admin, cmd);
}

/* Controller off, admin queues empty, controller on. */
static int nv_enable(nctrl *c)
{
    reg_w32(c->regs, R_CC, 0);                                  /* disable, wait until not ready */
    if (!sg_wait(!(reg_r32(c->regs, R_CSTS) & 1), c->timeout)) return -1;
    nqueue *qs[2] = { &c->admin, &c->io };
    for (int i = 0; i < 2; i++) {
        qs[i]->tail = qs[i]->head = 0; qs[i]->phase = 1;
        memset(qs[i]->sq, 0, QD * 64); memset((void *)qs[i]->cq, 0, QD * 16);
    }
    reg_w32(c->regs, R_AQA, (QD - 1) << 16 | (QD - 1));
    reg_w64(c->regs, R_ASQ, c->admin.sq_phys);
    reg_w64(c->regs, R_ACQ, c->admin.cq_phys);
    reg_w32(c->regs, R_CC, 1 | 6u << 16 | 4u << 20);            /* enable; 64-byte SQ, 16-byte CQ entries; 4 KB pages */
    return sg_wait(reg_r32(c->regs, R_CSTS) & 1, c->timeout) ? 0 : -1;
}
static void nv_irq_mask(nctrl *c)
{
    if (c->irq < 0) reg_w32(c->regs, 0x0C, 0xFFFFFFFF);
    else if (!c->has_msix) reg_w32(c->regs, 0x10, 1);
}
static int nv_io_queues(nctrl *c)
{
    u32 cmd[16] = { 0x05 };                                      /* create I/O completion queue 1 */
    cmd[6] = (u32)c->io.cq_phys; cmd[7] = (u32)(c->io.cq_phys >> 32);
    cmd[10] = (QD - 1) << 16 | 1;
    cmd[11] = c->irq >= 0 ? 1 | 2 : 1;                           /* contiguous; interrupts on vector 0 */
    if (submit(c, &c->admin, cmd)) return -1;
    u32 cmd2[16] = { 0x01 };                                     /* create I/O submission queue 1 -> CQ 1 */
    cmd2[6] = (u32)c->io.sq_phys; cmd2[7] = (u32)(c->io.sq_phys >> 32);
    cmd2[10] = (QD - 1) << 16 | 1; cmd2[11] = 1u << 16 | 1;
    return submit(c, &c->admin, cmd2);
}

/* S3 (kapi.h): the VFS holds the disks still, so no command is on its way.
 * A normal shutdown (CC.SHN) writes the drive's cache out. */
static int nv_pm_suspend(void *ctx)
{
    nctrl *c = ctx;
    reg_w32(c->regs, R_CC, (reg_r32(c->regs, R_CC) & ~(3u << 14)) | 1u << 14);
    if (!sg_wait(((reg_r32(c->regs, R_CSTS) >> 2) & 3) == 2, 10000)) return -1;
    return 0;
}
static int nv_pm_resume(void *ctx)
{
    nctrl *c = ctx;
    if (nv_enable(c)) return -1;
    nv_irq_mask(c);
    return nv_io_queues(c);
}

static int unit;

static int nvme_probe(pci_dev_t *pd)
{
    if (pd->class_code != 1 || pd->subclass != 8 || pd->prog_if != 2) return -1;
    u64 size = pd->bar_size[0], bar = pd->bar[0];
    if (!bar || (pd->bar_flags[0] & PCI_BAR_IO)) return -1;
    pci_enable(pd, 1);
    pci_write16(pd, 4, pci_read16(pd, 4) | 0x400);           /* legacy INTx off: MSI or polling */
    nctrl *c = sg_malloc(sizeof *c);
    if (!c) return -1;
    c->regs = map_mmio(bar, size < 0x2000 ? 0x2000 : size);
    if (!c->regs || !pci_answers(pd, c->regs)) return -1;
    u64 cap = reg_r64(c->regs, R_CAP);
    c->dstrd = (cap >> 32) & 0xF;
    c->timeout = (u32)((cap >> 24) & 0xFF) * 500 + 500;
    int ctrl = unit++;

    u64 asq, acq, isq, icq;
    if (queue_alloc(&c->admin, 0, &asq, &acq) || queue_alloc(&c->io, 1, &isq, &icq)) goto fail;
    c->bounce = sg_dma_alloc(BOUNCE, &c->bounce_phys);
    u64 *prp = sg_dma_alloc(4096, &c->prp_list_phys);
    if (!c->bounce || !prp) goto fail;
    for (int i = 1; i < BOUNCE / 4096; i++) prp[i - 1] = c->bounce_phys + (u64)i * 4096;
    if (nv_enable(c)) goto fail;
    /* Interrupts: MSI-X (all entries -> one vector), else MSI (unmask
     * vector 0 with INTMC), else polled (mask all with INTMS). */
    kevent_init(&c->ev, 0, 0);
    int has_msix = c->has_msix = sg_pci_cap(pd, 0x11, 0) != 0;
    c->irq = sg_irq_setup(pd, nv_irq, c);
    nv_irq_mask(c);

    if (identify(c, 1, 0)) goto fail;                            /* controller */
    char model[41];
    memcpy(model, c->bounce + 24, 40); model[40] = 0;
    for (int i = 39; i >= 0 && model[i] == ' '; i--) model[i] = 0;
    memcpy(c->model, model, 41);
    for (int i = 0, k = 0; i < 20; i++) { char ch = (char)c->bounce[4 + i]; if (ch > ' ' && ch < 127) c->serial[k++] = ch; }
    u8 mdts = c->bounce[77];
    u64 mps_min = 4096ull << ((cap >> 48) & 0xF);
    c->max_bytes = BOUNCE;
    if (mdts && (mps_min << mdts) < BOUNCE) c->max_bytes = (u32)(mps_min << mdts);
    sg_log("[storage] NVMe at %02x:%02x.%x: \"%s\", %s\n", pd->bus, pd->dev, pd->fn, model,
           c->irq < 0 ? "polled" : has_msix ? "MSI-X" : "MSI");

    if (nv_io_queues(c)) goto fail;
    fmt_snprintf(c->name, sizeof c->name, "nvme%d", ctrl);
    c->pm = (pm_dev_t){ .name = c->name, .pci = pd, .order = PM_STORAGE, .suspend = nv_pm_suspend, .resume = nv_pm_resume, .ctx = c };
    pm_register(&c->pm);

    if (identify(c, 2, 0)) goto fail;                            /* active namespace list */
    u32 nsids[16];
    memcpy(nsids, c->bounce, sizeof nsids);
    for (int i = 0; i < 16 && nsids[i]; i++) {
        if (identify(c, 0, nsids[i])) continue;
        u8 *id = c->bounce;
        u64 nsze = *(u64 *)id;
        u32 lbaf = *(u32 *)(id + 128 + 4 * (id[26] & 0xF));
        u32 ss = 1u << ((lbaf >> 16) & 0xFF);
        if (!nsze || ss < 512 || ss > 4096 || (lbaf & 0xFFFF)) continue;   /* metadata formats: not supported */
        nns *ns = sg_malloc(sizeof *ns);
        if (!ns) break;
        fmt_snprintf(ns->blk.name, sizeof ns->blk.name, i ? "nvme%dn%u" : "nvme%d", ctrl, nsids[i]);
        memcpy(ns->blk.model, c->model, sizeof c->model); memcpy(ns->blk.serial, c->serial, sizeof c->serial);
        ns->c = c; ns->nsid = nsids[i];
        ns->blk.sector_size = ss; ns->blk.sectors = nsze;
        ns->blk.read = nv_read; ns->blk.write = nv_write; ns->blk.flush = nv_flush;
        ns->blk.priv = ns;
        blk_register(&ns->blk);
    }
    return 0;
fail:
    sg_log("[storage] NVMe at %02x:%02x.%x: initialisation failed (CSTS %x)\n", pd->bus, pd->dev, pd->fn,
           c->regs ? reg_r32(c->regs, R_CSTS) : 0);
    return -1;
}

static driver_t nvme_driver = { "nvme", NULL, nvme_probe };
KAPI_DRIVER(nvme_driver);
