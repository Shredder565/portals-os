/*
 * rtl8168.c - Realtek RTL8168/8111 gigabit Ethernet, the most common
 * on-board NIC of desktop PCs.
 *
 * UNTESTED: QEMU and VirtualBox do not emulate this chip, and it was not
 * tried on real hardware yet. It follows the generic start sequence of
 * Linux's r8169 (reset, unlock config, descriptor rings, RX/TX on) but none
 * of the per-revision fix-ups (PHY/EPHY tables, ASPM, jumbo quirks) that
 * some RTL8168 revisions need; the link relies on the PHY's power-on
 * autonegotiation. Expect to add those with real hardware in hand.
 */
#include "netdrv.h"

#define NRX   64
#define NTX   32
#define BUFSZ 2048
#define OWN   (1u << 31)
#define EOR   (1u << 30)
#define FS    (1u << 29)
#define LS    (1u << 28)

typedef struct { volatile u32 opts1, opts2; volatile u64 addr; } desc;
typedef struct {
    volatile u8 *regs;
    desc *rx, *tx;
    u8 *rxbuf, *txbuf; u64 rxbuf_phys, txbuf_phys;
    u32 rx_next, tx_next;
    u64 rx_phys, tx_phys;
} rtl;

static void r8_poll(netif *nif)
{
    rtl *r = nif->drv;
    for (int n = 0; n < NRX && !(r->rx[r->rx_next].opts1 & OWN); n++) {
        desc *d = &r->rx[r->rx_next];
        u32 st = d->opts1;
        if ((st & FS) && (st & LS) && !(st & (1u << 21)))            /* whole frame, no RES error */
            net_input(nif, r->rxbuf + (u64)r->rx_next * BUFSZ, (int)(st & 0x3FFF) - 4);
        d->opts1 = OWN | (r->rx_next == NRX - 1 ? EOR : 0) | BUFSZ;
        r->rx_next = (r->rx_next + 1) % NRX;
    }
}

static int r8_tx(netif *nif, const void *frame, int len)
{
    rtl *r = nif->drv;
    desc *d = &r->tx[r->tx_next];
    if ((d->opts1 & OWN) || len > BUFSZ) return -1;
    memcpy(r->txbuf + (u64)r->tx_next * BUFSZ, frame, (size_t)len);
    d->opts2 = 0;
    mb();
    d->opts1 = OWN | FS | LS | (r->tx_next == NTX - 1 ? EOR : 0) | (u32)len;
    r->tx_next = (r->tx_next + 1) % NTX;
    mb();
    ng_wr8(r->regs + 0x38, 0x40);                                     /* TPPoll: normal queue */
    return 0;
}

static void r8_irq(int vector, void *ctx)
{
    rtl *r = ((netif *)ctx)->drv;
    u16 isr = ng_rd16(r->regs + 0x3E);
    if (!isr || isr == 0xFFFF) return;                                /* not us */
    ng_wr16(r->regs + 0x3E, isr);
    netdrv_irq(vector, ctx);
}

static void r8_hw_start(rtl *r)
{
    for (int i = 0; i < NRX; i++) {
        r->rx[i].addr = r->rxbuf_phys + (u64)i * BUFSZ;
        r->rx[i].opts1 = OWN | (i == NRX - 1 ? EOR : 0) | BUFSZ;
    }
    for (int i = 0; i < NTX; i++) { r->tx[i].addr = r->txbuf_phys + (u64)i * BUFSZ; r->tx[i].opts1 = 0; }
    r->rx_next = r->tx_next = 0;
    volatile u8 *g = r->regs;
    ng_wr16(g + 0x3C, 0);                                             /* IMR: no interrupts */
    ng_wr8(g + 0x37, 0x10);                                           /* reset */
    for (int i = 0; i < 1000 && (ng_rd8(g + 0x37) & 0x10); i++) udelay(100);
    ng_wr8(g + 0x50, 0xC0);                                           /* unlock config registers */
    ng_wr16(g + 0xDA, BUFSZ - 1);                                     /* RMS: biggest frame */
    ng_wr8(g + 0xEC, 0x3B);                                           /* MTPS */
    ng_wr32(g + 0x20, (u32)r->tx_phys); ng_wr32(g + 0x24, (u32)(r->tx_phys >> 32));
    ng_wr32(g + 0xE4, (u32)r->rx_phys); ng_wr32(g + 0xE8, (u32)(r->rx_phys >> 32));
    ng_wr8(g + 0x37, 0x0C);                                           /* RX + TX on */
    ng_wr32(g + 0x40, 0x03000700);                                    /* TCR: IFG, DMA burst */
    ng_wr32(g + 0x44, 0x0000E70E);                                    /* RCR: broadcast, multicast, us; no threshold */
    ng_wr32(g + 0x08, 0xFFFFFFFF); ng_wr32(g + 0x0C, 0xFFFFFFFF);     /* accept all multicast */
    ng_wr8(g + 0x50, 0x00);                                           /* lock */
}

static void r8_pm_stop(netif *nif) { rtl *r = nif->drv; ng_wr16(r->regs + 0x3C, 0); ng_wr8(r->regs + 0x37, 0); }
static int r8_pm_start(netif *nif)                                    /* untested, as the rest of this file */
{
    rtl *r = nif->drv;
    r8_hw_start(r);
    if (nif->flags & NETIF_IRQ) ng_wr16(r->regs + 0x3C, 0x0001 | 0x0010);
    return 0;
}

int rtl8168_start(pci_dev_t *pci)
{
    int bar = -1;
    for (int i = 0; i < 6 && bar < 0; i++) if (pci->bar[i] && !(pci->bar_flags[i] & PCI_BAR_IO)) bar = i;   /* MMIO (usually BAR2) */
    if (bar < 0) return -1;
    rtl *r = kzalloc(sizeof *r);
    if (!r) return -1;
    pci_enable(pci, 1);
    r->regs = pci_map_regs(pci, bar);
    if (!r->regs) { kfree(r); return -1; }
    r->rx = ng_dma_alloc(NRX * sizeof(desc), &r->rx_phys);
    r->tx = ng_dma_alloc(NTX * sizeof(desc), &r->tx_phys);
    r->rxbuf = ng_dma_alloc((size_t)NRX * BUFSZ, &r->rxbuf_phys);
    r->txbuf = ng_dma_alloc((size_t)NTX * BUFSZ, &r->txbuf_phys);
    if (!r->regs || !r->rx || !r->tx || !r->rxbuf || !r->txbuf) return -1;
    volatile u8 *g = r->regs;
    r8_hw_start(r);

    netif *nif = netdrv_new_if("rtl8168 (untested)", r);
    if (!nif) return -1;
    for (int i = 0; i < 6; i++) nif->mac[i] = ng_rd8(g + i);
    nif->tx = r8_tx;
    nif->poll = r8_poll;
    if (ng_irq_pci(pci, r8_irq, nif, 0)) {
        nif->flags |= NETIF_IRQ;
        ng_wr16(g + 0x3C, 0x0001 | 0x0010);                          /* IMR: receive OK, RX FIFO overflow */
    }
    kprintf("[net] %s: link %s\n", nif->name, (ng_rd8(g + 0x6C) & 2) ? "up" : "down (yet)");
    pci->driver_data = nif;
    netdrv_pm(nif, pci, r8_pm_stop, r8_pm_start);
    netdrv_register(nif);
    return 0;
}
