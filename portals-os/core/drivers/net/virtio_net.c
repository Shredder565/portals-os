/*
 * virtio_net.c - virtio-net over modern virtio-pci (virtio 1.0+): QEMU, KVM,
 * and most clouds.
 *
 * The device's registers are found through PCI vendor capabilities (common
 * config, notify, device config). Two split virtqueues: 0 receive, 1 send.
 * Every receive buffer is 2 KB (a 12-byte virtio-net header + the frame),
 * all of them handed to the device up front and handed back after use.
 * We ask for no offloads (checksums are done by the stack), only the MAC
 * address and VIRTIO_F_VERSION_1.
 */
#include "netdrv.h"

#define QSIZE   128
#define BUFSZ   2048
#define HDRLEN  12                              /* struct virtio_net_hdr with num_buffers */

typedef struct { u64 addr; u32 len; u16 flags, next; } __attribute__((packed)) vq_desc;
typedef struct {
    u16 size;
    vq_desc *desc;
    volatile u16 *avail;                        /* flags, idx, ring[size] */
    volatile u8 *used;                          /* flags, idx, {u32 id, u32 len}[size] */
    u16 avail_idx, last_used;
    u8 *bufs; u64 bufs_phys;
    volatile u16 *notify;
} vq;

typedef struct {
    volatile u8 *common, *devcfg, *isr;
    int msix;                                   /* 1: MSI-X, no ISR register to read */
    vq rx, tx;
    u32 tx_free;                                /* send slots not in use */
} vnet;

/* common configuration registers */
#define C_DFSELECT 0x00
#define C_DF       0x04
#define C_GFSELECT 0x08
#define C_GF       0x0C
#define C_MSIX     0x10
#define C_STATUS   0x14
#define C_QSELECT  0x16
#define C_QSIZE    0x18
#define C_QMSIX    0x1A
#define C_QENABLE  0x1C
#define C_QNOTIFY  0x1E
#define C_QDESC    0x20
#define C_QDRIVER  0x28
#define C_QDEVICE  0x30

static u16 used_idx(vq *q) { return *(volatile u16 *)(q->used + 2); }

static int setup_queue(vnet *v, int idx, vq *q, volatile u8 *notify_base, u32 notify_mul, int writable, int msix)
{
    volatile u8 *c = v->common;
    ng_wr16(c + C_QSELECT, (u16)idx);
    u16 max = ng_rd16(c + C_QSIZE);
    if (!max) return -1;
    q->size = max < QSIZE ? max : QSIZE;
    ng_wr16(c + C_QSIZE, q->size);
    u64 ring_phys, desc_phys;
    q->desc = ng_dma_alloc(16 * QSIZE, &desc_phys);
    u8 *rings = ng_dma_alloc(4096, &ring_phys);             /* avail at 0, used at 2048 */
    q->bufs = ng_dma_alloc((size_t)BUFSZ * q->size, &q->bufs_phys);
    if (!q->desc || !rings || !q->bufs) return -1;
    q->avail = (volatile u16 *)rings;
    q->used = rings + 2048;
    for (u16 i = 0; i < q->size; i++) {
        q->desc[i].addr = q->bufs_phys + (u64)i * BUFSZ;
        q->desc[i].len = BUFSZ;
        q->desc[i].flags = writable ? 2 : 0;                  /* VIRTQ_DESC_F_WRITE */
    }
    ng_wr32(c + C_QDESC, (u32)desc_phys);       ng_wr32(c + C_QDESC + 4, (u32)(desc_phys >> 32));
    ng_wr32(c + C_QDRIVER, (u32)ring_phys);     ng_wr32(c + C_QDRIVER + 4, (u32)(ring_phys >> 32));
    ng_wr32(c + C_QDEVICE, (u32)(ring_phys + 2048)); ng_wr32(c + C_QDEVICE + 4, (u32)((ring_phys + 2048) >> 32));
    ng_wr16(c + C_QMSIX, msix ? 0 : 0xFFFF);
    q->notify = (volatile u16 *)(notify_base + (u32)ng_rd16(c + C_QNOTIFY) * notify_mul);
    ng_wr16(c + C_QENABLE, 1);
    return 0;
}

static void kick(vq *q, int idx)
{
    mb();
    q->avail[1] = q->avail_idx;
    mb();
    ng_wr16(q->notify, (u16)idx);
}

static void vnet_poll(netif *nif)
{
    vnet *v = nif->drv;
    vq *q = &v->rx;
    int got = 0;
    while (q->last_used != used_idx(q)) {
        mb();
        volatile u8 *e = q->used + 4 + 8 * (q->last_used % q->size);
        u32 id = *(volatile u32 *)e, len = *(volatile u32 *)(e + 4);
        q->last_used++;
        if (id < q->size && len > HDRLEN) net_input(nif, q->bufs + (u64)id * BUFSZ + HDRLEN, (int)(len - HDRLEN));
        q->avail[2 + q->avail_idx % q->size] = (u16)id;       /* give the buffer back */
        q->avail_idx++;
        got++;
    }
    if (got) kick(q, 0);
    /* finished sends */
    while (v->tx.last_used != used_idx(&v->tx)) { v->tx.last_used++; v->tx_free++; }
}

static int vnet_tx(netif *nif, const void *frame, int len)
{
    vnet *v = nif->drv;
    vq *q = &v->tx;
    if (!v->tx_free) {                                         /* reclaim, then give up */
        while (q->last_used != used_idx(q)) { q->last_used++; v->tx_free++; }
        if (!v->tx_free) return -1;
    }
    if (len + HDRLEN > BUFSZ) return -1;
    u16 slot = q->avail_idx % q->size;                         /* slots are used in order */
    u8 *b = q->bufs + (u64)slot * BUFSZ;
    memset(b, 0, HDRLEN);
    memcpy(b + HDRLEN, frame, (size_t)len);
    q->desc[slot].len = (u32)(len + HDRLEN);
    q->avail[2 + slot] = slot;
    q->avail_idx++;
    v->tx_free--;
    kick(q, 1);
    return 0;
}

/* Interrupt. With legacy INTx (shared) reading the ISR register both
 * acknowledges it and tells whether it was this card. */
static void vnet_irq(int vector, void *ctx)
{
    vnet *v = ((netif *)ctx)->drv;
    if (v->msix || (ng_rd8(v->isr) & 1)) netdrv_irq(vector, ctx);
}

int virtio_net_start(pci_dev_t *pci)
{
    vnet *v = kzalloc(sizeof *v);
    if (!v) return -1;
    pci_enable(pci, 1);

    /* find the configuration structures (vendor-specific capabilities) */
    volatile u8 *notify = NULL;
    u32 notify_mul = 0;
    u8 p = pci_read8(pci, 0x34) & 0xFC;
    for (int n = 0; p && n < 32; n++, p = pci_read8(pci, (u16)(p + 1)) & 0xFC) {
        if (pci_read8(pci, p) != 0x09) continue;
        u8 type = pci_read8(pci, (u16)(p + 3)), bar = pci_read8(pci, (u16)(p + 4));
        u32 off = pci_read32(pci, (u16)(p + 8));
        if (bar > 5 || (pci->bar_flags[bar] & PCI_BAR_IO) || !pci->bar[bar]) continue;
        u8 *base = pci_map_bar(pci, bar);
        if (!base) continue;
        if (type == 1 && !v->common) v->common = base + off;
        if (type == 2 && !notify) { notify = base + off; notify_mul = pci_read32(pci, (u16)(p + 16)); }
        if (type == 3 && !v->isr) v->isr = base + off;
        if (type == 4 && !v->devcfg) v->devcfg = base + off;
    }
    if (!v->common || !notify || !v->devcfg || !v->isr) { kprintf("[net] virtio-net: no modern (1.0) interface\n"); return -1; }

    volatile u8 *c = v->common;
    ng_wr8(c + C_STATUS, 0);                                   /* reset */
    for (int i = 0; i < 100000 && ng_rd8(c + C_STATUS); i++) udelay(1);
    ng_wr8(c + C_STATUS, 1 | 2);                               /* ACKNOWLEDGE | DRIVER */
    ng_wr32(c + C_DFSELECT, 0);
    u32 f0 = ng_rd32(c + C_DF);
    ng_wr32(c + C_DFSELECT, 1);
    u32 f1 = ng_rd32(c + C_DF);
    if (!(f1 & 1)) { kprintf("[net] virtio-net: device lacks VIRTIO_F_VERSION_1\n"); return -1; }
    ng_wr32(c + C_GFSELECT, 0); ng_wr32(c + C_GF, f0 & (1u << 5));     /* VIRTIO_NET_F_MAC */
    ng_wr32(c + C_GFSELECT, 1); ng_wr32(c + C_GF, 1);                  /* VIRTIO_F_VERSION_1 */
    ng_wr8(c + C_STATUS, 1 | 2 | 8);                           /* FEATURES_OK */
    if (!(ng_rd8(c + C_STATUS) & 8)) { kprintf("[net] virtio-net: features refused\n"); return -1; }

    netif *nif = netdrv_new_if("virtio-net", v);
    if (!nif) return -1;
    v->msix = 1;                                               /* until we know better (no interrupt can come yet) */
    int irq = ng_irq_pci(pci, vnet_irq, nif, 1);               /* MSI-X if possible, else INTx */
    v->msix = irq == 2;
    if (irq == 2) ng_wr16(c + C_MSIX, 0xFFFF);                 /* no config-change interrupts */
    if (setup_queue(v, 0, &v->rx, notify, notify_mul, 1, irq == 2) ||
        setup_queue(v, 1, &v->tx, notify, notify_mul, 0, 0)) {
        kprintf("[net] virtio-net: queue setup failed\n");
        return -1;
    }
    v->tx_free = v->tx.size;
    v->tx.avail[0] = 1;                                        /* no interrupts for finished sends */
    for (u16 i = 0; i < v->rx.size; i++) v->rx.avail[2 + i] = i;
    v->rx.avail_idx = v->rx.size;
    ng_wr8(c + C_STATUS, 1 | 2 | 8 | 4);                       /* DRIVER_OK */
    kick(&v->rx, 0);

    for (int i = 0; i < 6; i++) nif->mac[i] = (f0 & (1u << 5)) ? ng_rd8(v->devcfg + i) : (u8)(i ? ng_random() : 0x02);
    nif->tx = vnet_tx;
    nif->poll = vnet_poll;
    if (irq) nif->flags |= NETIF_IRQ;
    pci->driver_data = nif;
    netdrv_register(nif);
    return 0;
}
